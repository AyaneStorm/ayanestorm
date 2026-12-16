/**
 * asrSceneMacOIT.glsl
 * Mac OIT, the viewer's own order-independent transparency (asmacoit.cpp,
 * asMacOITCaptureF.glsl), rebuilt for the native renderer: the same keys, moments, weights
 * and resolve, with atomics where OpenGL 4.1 had none. Included by one fragment shader per
 * pass, which defines MACOIT_PASS:
 *
 *   KEYS   0: every blended fragment counts itself, widens the pixel's farthest depth, and
 *          inserts its key into the pixel's MACOIT_LAYERS sorted slots by a chain of
 *          atomicMin. A key equal in depth to a slot's is the same layer: the slot keeps the
 *          smaller and the other goes, as peeling strictly behind each layer gives. So one
 *          pass finds exactly the layers the K peel passes of the OpenGL version find.
 *   TAIL   1: only where a pixel has more than MACOIT_LAYERS fragments, and drawn at all only
 *          when one does: every layer fragment behind layer K-2 adds its optical depth and
 *          four power moments, over the pixel's own [layer K-2, farthest] range, by
 *          additive blending.
 *   COLOR  2: each fragment is weighted by the transmittance in front of it: exact for the
 *          K nearest layers, from the moments behind them. Adds colour times weight, the
 *          weight and the optical depth, by additive blending, and reports texture feedback.
 *
 * Fragments never write depth, and the opaque depth hides what is behind it before any
 * of this runs. The resolve (asrSceneMacOITResolveC.glsl) normalizes and composites.
 */
#extension GL_GOOGLE_include_directive : require
#extension GL_EXT_nonuniform_qualifier : require
#include "asrSceneCommon.glsl"

layout(early_fragment_tests) in;

layout(set = 0, binding = 0) uniform texture2D textures[65536];
layout(set = 0, binding = 1) uniform sampler samplers[4];
#include "asrAtmosphere.glsl" // the air in front of each layer
#include "asrWaterShared.glsl" // or the water, when the eye is under it (every pass: its alpha)
#if MACOIT_PASS == 2
#define ASR_LOCAL_LIGHTS
#include "asrShadow.glsl" // before the lighting: local lights read asr_shadow_local()
#include "asrSceneLighting.glsl"
#endif

layout(location = 0) in vec2 vary_uv;
layout(location = 1) flat in uint vary_texture;
layout(location = 2) flat in vec4 vary_color;
layout(location = 3) in vec3 vary_normal;
layout(location = 4) in vec3 vary_toCamera;
layout(location = 5) flat in uint vary_material;
layout(location = 6) in vec2 vary_faceUV;
layout(location = 7) in vec4 vary_tangent;
layout(location = 8) flat in uint vary_rank;

#if MACOIT_PASS == 2
layout(set = 1, binding = 4, rgba32f) uniform readonly image2D macoitMoments; // optical depth * (z, z^2, z^3, z^4)
layout(set = 1, binding = 5, r32f) uniform readonly image2D macoitTailDepth;  // optical depth behind layer K-2
#endif
#if MACOIT_PASS != 0
layout(location = 0) out vec4 macoit_target0;
layout(location = 1) out vec4 macoit_target1;
#endif

// The offset of GpuSceneCounts::macoitTailSeen, which the gate reads.
const uint64_t MACOIT_TAIL_SEEN_OFFSET = 832ul;
layout(buffer_reference, std430) buffer TailSeenRef { uint value; };

// The moments are blended toward this bias vector, which keeps the Hankel matrix positive
// definite in finite precision: Mac OIT's ASRenderMacOITMomentBias default.
const float MACOIT_MOMENT_BIAS = 5.0e-7;
// Weight given to the query point itself in the moment bound: the paper's recommended value.
const float MACOIT_OVERESTIMATION = 0.25;

// Log-distance depth, 0 at the near plane and 1 at the far end of the view. Uniform
// relative precision. 1 / w is the distance along the view axis.
// The share of a layer's cover that reaches an eye under the water: 1 for a layer in the
// water; above it, what the flat surface's Fresnel lets through inside Snell's window and
// nothing past it, where the surface mirrors. Every pass scales the layer's alpha by it, so
// its keys, tail and colour agree. Sets `surface` to the water's surface over the eye
// (-1e9 without water; the eye is under the water when below it).
float macoitWaterThrough(out float surface)
{
    AtmosphereRef water = AtmosphereRef(ViewRef(push.view).atmosphere);
    const vec3 eye = ViewRef(push.view).camera.xyz;
    surface = water.waterGrid.z > 0.0 ? waterSurfaceAt(water, eye.xy) : -1e9;
    const vec3 direction = -normalize(vary_toCamera);
    if (eye.z >= surface)
    {
        // From above, a layer under the surface (hair, leaves in the water) is seen through it:
        // what the surface lets in, as for the bed below.
        const float c = -direction.z;
        if (c <= 1e-4 || (eye.z - surface) / c >= length(vary_toCamera))
        {
            return 1.0;
        }
        const float ct = sqrt(max(0.0, 1.0 - (1.0 - c * c) / (1.333 * 1.333)));
        const float fs = (c - 1.333 * ct) / max(0.001, c + 1.333 * ct);
        const float fp = (1.333 * c - ct) / max(0.001, 1.333 * c + ct);
        return 1.0 - 0.5 * (fs * fs + fp * fp);
    }
    if (direction.z <= 1e-4 || (surface - eye.z) / direction.z >= length(vary_toCamera))
    {
        return 1.0;
    }
    const float c = direction.z;
    const float ct = sqrt(max(0.0, 1.0 - 1.333 * 1.333 * (1.0 - c * c)));
    const float fs = (1.333 * c - ct) / max(0.001, 1.333 * c + ct);
    const float fp = (c - 1.333 * ct) / max(0.001, c + 1.333 * ct);
    return ct > 0.001 ? 1.0 - 0.5 * (fs * fs + fp * fp) : 0.0;
}

float macoitDepth01()
{
    ViewRef view = ViewRef(push.view);
    const float nearClip = view.projection.z;
    const float farClip = view.farClip > 0.0 ? view.farClip : 65536.0;
    const float distanceAlong = 1.0 / gl_FragCoord.w;
    // A ranked layer is one key step nearer per rank: coplanar layers (makeup, decals) keep
    // the viewer's order through the keys, the tail and the colour pass alike, as the rank
    // orders them in the raster (scenePosition()). Unranked ties stay ties (audit M11).
    const float rankOffset = float(vary_rank) / MACOIT_DEPTH_SCALE;
    return clamp(log2(distanceAlong / nearClip) / log2(max(farClip / nearClip, 2.0)) - rankOffset, 0.0, 1.0);
}

uint macoitDepthBits(float depth01)
{
    return uint(depth01 * MACOIT_DEPTH_SCALE + 0.5);
}

uint macoitKey(uint depthBits, float alpha)
{
    return ((depthBits << 8u) | uint(clamp(alpha, 0.0, 1.0) * 255.0 + 0.5)) + MACOIT_KEY_BIAS;
}

// The tail's moment coordinate: the pixel's [anchor, farthest] range mapped to [-1, 1].
float macoitTailCoordinate(float depth01, float anchor01, float far01)
{
    return 2.0 * clamp((depth01 - anchor01) / max(far01 - anchor01, 1.0e-7), 0.0, 1.0) - 1.0;
}

uint macoitPixel()
{
    return uint(gl_FragCoord.y) * uint(ViewRef(push.view).pixelSize.x) + uint(gl_FragCoord.x);
}

vec4 surfaceColor(out vec2 uvDx, out vec2 uvDy, out float textureAlpha)
{
    uvDx = dFdx(vary_uv);
    uvDy = dFdy(vary_uv);
    const uint slot = vary_texture & 0xFFFFFu;
    const uint samplerIndex = (vary_texture >> 28) & 3u;
    const bool linearColor = (MaterialsRef(push.materials).items[vary_material].flags & MATERIAL_FLAG_LINEAR_COLOR) != 0u;
    // Explicit gradients in every pass: the tail fetches its alpha after divergent rejections, and
    // Metal picks a slightly different mip from implicit derivatives than from these.
    const vec4 texel = textureGrad(sampler2D(textures[nonuniformEXT(slot)], samplers[nonuniformEXT(samplerIndex)]), vary_uv, uvDx, uvDy);
    textureAlpha = texel.a;
    return tintBaseColor(texel, vary_color, linearColor);
}

#if MACOIT_PASS == 2
// One of the material's other maps reporting its need, as sampleMap() would: a hidden layer
// skips the sample but keeps the map streamed as when seen.
void mapFeedback(MaterialMap map, vec2 faceDx, vec2 faceDy)
{
    const vec2 uvDx = vec2(dot(map.uvRow0.xy, faceDx), dot(map.uvRow1.xy, faceDx));
    const vec2 uvDy = vec2(dot(map.uvRow0.xy, faceDy), dot(map.uvRow1.xy, faceDy));
    // As main() reports the base map: not from helpers, nor from outside the view.
    if (!gl_HelperInvocation && all(greaterThanEqual(gl_FragCoord.xy, vec2(0.0))) && all(lessThan(gl_FragCoord.xy, ViewRef(push.view).pixelSize.xy)))
    {
        giveFeedback(ivec2(gl_FragCoord.xy), map.texture & 0xFFFFFu, uvDx, uvDy);
    }
}

// One of the material's other maps, through its own UV transform, reporting its need.
vec4 sampleMap(MaterialMap map, vec2 faceDx, vec2 faceDy)
{
    mapFeedback(map, faceDx, faceDy);
    const vec2 uv = vec2(dot(map.uvRow0, vec3(vary_faceUV, 1.0)), dot(map.uvRow1, vec3(vary_faceUV, 1.0)));
    const vec2 uvDx = vec2(dot(map.uvRow0.xy, faceDx), dot(map.uvRow1.xy, faceDx));
    const vec2 uvDy = vec2(dot(map.uvRow0.xy, faceDy), dot(map.uvRow1.xy, faceDy));
    const uint slot = map.texture & 0xFFFFFu;
    const uint samplerIndex = (map.texture >> 28) & 3u;
    return textureGrad(sampler2D(textures[nonuniformEXT(slot)], samplers[nonuniformEXT(samplerIndex)]), uv, uvDx, uvDy);
}
#endif

#if MACOIT_PASS == 2
// Moment-Based Order-Independent Transparency (Muenstermann, Krumpen, Klein, Peters, 2018),
// as asMacOITMomentsF.glsl: the Hamburger bound on the fraction of the optical depth lying in
// front of z, from the biased moments b1 = E[z], b2 = E[z^2] and the LDL^T factors.
float macoitAbsorbanceFraction(float z, float b1, float b2, float l21, float invD11, float invD22)
{
    vec3 c = vec3(1.0, z, z * z);
    c.y -= b1;
    c.z -= b2 + l21 * c.y;
    c.y *= invD11;
    c.z *= invD22;
    c.y -= l21 * c.z;
    c.x -= c.y * b1 + c.z * b2;

    const float invC2 = 1.0 / c.z;
    const float p = c.y * invC2;
    const float q = c.x * invC2;
    const float r = sqrt(max(0.25 * p * p - q, 0.0));
    const float z1 = -0.5 * p - r;
    const float z2 = -0.5 * p + r;

    const float f0 = MACOIT_OVERESTIMATION;
    const float f1 = z1 < z ? 1.0 : 0.0;
    const float f2 = z2 < z ? 1.0 : 0.0;
    const float f01 = (f1 - f0) / (z1 - z);
    const float f12 = (f2 - f1) / (z2 - z1);
    const float f012 = (f12 - f01) / (z2 - z);
    const float p2 = f012;
    const float p1 = f01 - f012 * (z + z1);
    const float p0 = f0 - f01 * z + f012 * z * z1;
    const float fraction = p0 + p1 * b1 + p2 * b2;
    // Coincident support points divide by zero; a NaN maps to nothing in front.
    return fraction > 0.0 ? min(fraction, 1.0) : 0.0;
}

// Source-over transmittance of everything in front of a surface: exact through the layers in
// front of it, and behind all of them, the moment estimate relative to the last layer, so the
// layers' own optical depth is never counted twice. The OpenGL version's merge pass did the
// per-pixel part once; here only tail fragments, which are few, pay for it.
// Split in two so the exact part runs before lighting (a zero product skips it: hidden behind an
// opaque layer) and the moment part only for fragments behind all the layers.
float macoitKeyedTransmittance(MacOITStateRef state, uint pixel, uint depthBits, out bool beyond)
{
    beyond = false;
    float transmittance = 1.0;
    for (uint k = 0u; k < MACOIT_LAYERS; ++k)
    {
        const uint key = state.words[macoitKeyWord(pixel, k)];
        if (depthBits <= macoitKeyDepth(key))
        {
            return transmittance;
        }
        transmittance *= macoitKeyTransmittance(key);
        if (transmittance <= 0.0)
        {
            return 0.0; // behind an opaque layer: nothing further changes it
        }
    }
    beyond = true;
    return transmittance;
}

// The moment estimate behind the last layer, as a factor on macoitKeyedTransmittance().
float macoitTailTransmittance(MacOITStateRef state, uint pixel, float depth01)
{
    const ivec2 texel = ivec2(gl_FragCoord.xy);
    const float m0 = imageLoad(macoitTailDepth, texel).r;
    if (m0 <= 0.0)
    {
        return 1.0;
    }
    const vec4 b = mix(imageLoad(macoitMoments, texel) / m0, vec4(0.0, 0.375, 0.0, 0.375), MACOIT_MOMENT_BIAS);
    const float d11 = b.y - b.x * b.x;
    const float invD11 = 1.0 / d11;
    const float l21D11 = b.z - b.x * b.y;
    const float l21 = l21D11 * invD11;
    const float d22 = (b.w - b.y * b.y) - l21D11 * l21;
    const float invD22 = 1.0 / d22;

    const float anchor01 = macoitKeyDepth01(state.words[macoitKeyWord(pixel, MACOIT_LAYERS - 2u)]);
    const float last01 = macoitKeyDepth01(state.words[macoitKeyWord(pixel, MACOIT_LAYERS - 1u)]);
    const float far01 = uintBitsToFloat(state.words[macoitFarthestWord(pixel)]);
    const float lastFraction = macoitAbsorbanceFraction(macoitTailCoordinate(last01, anchor01, far01), b.x, b.y, l21, invD11, invD22);
    const float fraction = macoitAbsorbanceFraction(macoitTailCoordinate(depth01, anchor01, far01), b.x, b.y, l21, invD11, invD22);
    return exp(-m0 * max(fraction - lastFraction, 0.0));
}
#endif

#if MACOIT_PASS == 1
// The tail: rejected on count and depth before any texture read, most fragments never sample.
// Gradients first, while the whole quad runs; the alpha fetch then uses them explicitly.
void main()
{
    const vec2 uvDx = dFdx(vary_uv);
    const vec2 uvDy = dFdy(vary_uv);
    if (gl_HelperInvocation)
    {
        return; // helpers only lend derivatives; their buffer reads are not suppressed
    }
    if (!all(greaterThanEqual(gl_FragCoord.xy, vec2(0.0))) || !all(lessThan(gl_FragCoord.xy, ViewRef(push.view).pixelSize.xy)))
    {
        discard; // never form a physical buffer address for a pixel outside this view
    }
    const uint pixel = macoitPixel();
    MacOITStateRef state = MacOITStateRef(push.macoit);
    if (state.words[macoitCountWord(pixel)] <= MACOIT_LAYERS)
    {
        discard; // no tail here
    }
    const float depth01 = macoitDepth01();
    const uint depthBits = macoitDepthBits(depth01);
    const uint anchor = state.words[macoitKeyWord(pixel, MACOIT_LAYERS - 2u)];
    if (depthBits <= macoitKeyDepth(anchor))
    {
        discard; // at or in front of layer K-2: exact, not in the moments
    }
    // Alpha alone: sampled alpha times tint alpha, as tintBaseColor() gives it, and what of it
    // reaches an eye under the water (as the other passes).
    float surface;
    const uint slot = vary_texture & 0xFFFFFu;
    const uint samplerIndex = (vary_texture >> 28) & 3u;
    const float alpha = clamp(textureGrad(sampler2D(textures[nonuniformEXT(slot)], samplers[nonuniformEXT(samplerIndex)]), vary_uv, uvDx, uvDy).a
                              * vary_color.a, 0.0, 1.0) * macoitWaterThrough(surface);
    if (alpha < MACOIT_MIN_LAYER_ALPHA)
    {
        discard; // not a layer
    }
    const float opticalDepth = macoitOpticalDepth(alpha);
    const float z = macoitTailCoordinate(depth01, macoitKeyDepth01(anchor), uintBitsToFloat(state.words[macoitFarthestWord(pixel)]));
    const float z2 = z * z;
    macoit_target0 = opticalDepth * vec4(z, z2, z2 * z, z2 * z2);
    macoit_target1 = vec4(opticalDepth, 0.0, 0.0, 0.0);
}
#else
void main()
{
    vec2 uvDx;
    vec2 uvDy;
    float textureAlpha;
    vec4 color = surfaceColor(uvDx, uvDy, textureAlpha);
    const float depth01 = macoitDepth01();
    const uint depthBits = macoitDepthBits(depth01);
    const uint pixel = macoitPixel();
    MacOITStateRef state = MacOITStateRef(push.macoit);
#if MACOIT_PASS == 2
    // The exact transmittance in front, before lighting: behind an opaque layer it is zero and
    // the shading below is skipped. Read only for a real fragment inside the view.
    float front = 1.0;
    bool beyond = false;
    const bool inView = !gl_HelperInvocation && all(greaterThanEqual(gl_FragCoord.xy, vec2(0.0)))
                        && all(lessThan(gl_FragCoord.xy, ViewRef(push.view).pixelSize.xy));
    if (inView && color.a > 0.0)
    {
        front = macoitKeyedTransmittance(state, pixel, depthBits, beyond);
    }
    // Lit as opaque surfaces are, only here: the first two passes need alpha alone. A face seen
    // from behind (two-sided) turns its normal to the camera, as the resolve does.
    // Every derivative first, while the whole quad runs: a hole in a hair card still helps its
    // neighbours' derivatives, but skips the shading below (every sample there has its own gradients).
    const vec3 face = cross(dFdx(vary_toCamera), dFdy(vary_toCamera)); // the triangle's own face
    const vec2 faceDx = dFdx(vary_faceUV);
    const vec2 faceDy = dFdy(vary_faceUV);
    const Material material = MaterialsRef(push.materials).items[vary_material];
    const bool fullbright = (material.flags & MATERIAL_FLAG_FULLBRIGHT) != 0u;
    // Fullbright with no environment term: shadeLegacy() shows none of the lit colour nor a
    // reflection, so lights, probes, normal and specular maps go unused.
    const bool lightless = fullbright && ((material.flags & MATERIAL_FLAG_PBR) != 0u || material.envIntensity <= 0.0);
    if (color.a > 0.0 && front <= 0.0)
    {
        // Hidden: weight zero below, but the maps stay streamed as when the layer is seen.
        if (!lightless && (material.flags & MATERIAL_FLAG_NORMAL_MAP) != 0u)
        {
            mapFeedback(material.maps[MATERIAL_MAP_NORMAL], faceDx, faceDy);
        }
        if (!lightless && (material.flags & MATERIAL_FLAG_SPECULAR_MAP) != 0u)
        {
            mapFeedback(material.maps[MATERIAL_MAP_SPECULAR], faceDx, faceDy);
        }
        if (material.maps[MATERIAL_MAP_EMISSIVE].texture != 0u)
        {
            mapFeedback(material.maps[MATERIAL_MAP_EMISSIVE], faceDx, faceDy);
        }
    }
    else if (color.a > 0.0) // what the alpha test below keeps
    {
        vec3 normal = normalize(vary_normal);
        normal = dot(normal, vary_toCamera) < 0.0 ? -normal : normal;
        const vec3 seen = dot(face, vary_toCamera) < 0.0 ? -face : face; // the side seen
        // Offset along the surface's own normal, before maps; fullbright shows no lit colour.
        const vec2 shadow = fullbright ? vec2(1.0) : sunMoonShadow(-vary_toCamera, normal, seen);
        if (!lightless)
        {
            findProbes(ViewRef(push.view).camera.xyz - vary_toCamera, normal);
            findLocalLights(gl_FragCoord.xy, ViewRef(push.view).camera.xyz - vary_toCamera);
        }
        vec4 normalSample = vec4(0.5, 0.5, 1.0, 1.0);
        vec4 specularSample = vec4(1.0);
        if (lightless)
        {
            // nothing reads the normal or the specular terms
        }
        else if ((material.flags & MATERIAL_FLAG_NORMAL_MAP) != 0u)
        {
            normalSample = sampleMap(material.maps[MATERIAL_MAP_NORMAL], faceDx, faceDy);
            normalSample.a = (material.flags & MATERIAL_FLAG_BUMP_IMAGE) != 0u ? 1.0 : normalSample.a; // a bump image's alpha is height
            normal = applyNormalMap(normal, vary_tangent.xyz, vary_tangent.w, normalSample.xyz * 2.0 - 1.0);
        }
        else if ((material.flags & (MATERIAL_FLAG_BUMP_BRIGHTNESS | MATERIAL_FLAG_BUMP_DARKNESS)) != 0u)
        {
            const vec3 bump = legacyBumpNormal(vary_texture, vary_uv, uvDx, uvDy, (material.flags & MATERIAL_FLAG_BUMP_DARKNESS) != 0u);
            normal = applyNormalMap(normal, vary_tangent.xyz, vary_tangent.w, bump * 2.0 - 1.0);
        }
        if (!lightless && (material.flags & MATERIAL_FLAG_SPECULAR_MAP) != 0u)
        {
            specularSample = sampleMap(material.maps[MATERIAL_MAP_SPECULAR], faceDx, faceDy);
        }
        LegacySurface surface;
        surface.diffuse = color;
        surface.normal = normal;
        surface.specular = srgbToLinear(specularSample.rgb * material.specular.rgb);
        surface.glossiness = material.specular.a * normalSample.a;
        surface.envIntensity = material.envIntensity * specularSample.a;
        surface.emissive = fullbright ? 1.0 : 0.0; // blended: alpha is cover, never a mask
        surface.shadow = shadow;
        surface.pbr = (material.flags & MATERIAL_FLAG_PBR) != 0u;
        surface.metallic = clamp(material.metallic * specularSample.b, 0.0, 1.0);
        surface.roughness = clamp(material.roughness * specularSample.g, 0.0, 1.0);
        if (surface.pbr)
        {
            gAmbientOcclusion *= specularSample.r; // ORM's authored occlusion, on the ambient only
            surface.specular = vec3(0.0);
            surface.glossiness = 0.0;
            surface.envIntensity = 0.0;
        }
        // Emissive glass keeps its coverage. OIT applies the layer weight once below.
        vec3 emission = material.emissive.rgb;
        if (material.maps[MATERIAL_MAP_EMISSIVE].texture != 0u)
        {
            emission *= srgbToLinear(sampleMap(material.maps[MATERIAL_MAP_EMISSIVE], faceDx, faceDy).rgb);
        }
        color.rgb = shadeLegacy(loadAtmosphere(ViewRef(push.view).atmosphere), surface, normalize(vary_toCamera), emission);
        if (ViewRef(push.view).debugView == DEBUG_VIEW_ALPHA_MODE)
        {
            color.rgb = vec3(0.9, 0.1, 0.1) / max(ExposureRef(ViewRef(push.view).exposure).exposure, 1e-20); // blended, at its own alpha, shown as is
        }
        else
        {
            // The layer's own air, or its water when the eye is under it (the water pass's
            // underwaterMedium(), as the opaque scene gets): the weights then count it at the
            // layer's alpha, as the resolve counts the opaque surface's at full cover.
            float surface;
            const float through = macoitWaterThrough(surface);
            const vec3 eye = ViewRef(push.view).camera.xyz;
            if (eye.z < surface)
            {
                // Sierra's shafts sum stands at its mean (1): a layer has no ray march of its own.
                const float t = length(vary_toCamera);
                const vec3 direction = -vary_toCamera / max(t, 1e-6);
                const float tSurface = direction.z > 1e-4 ? (surface - eye.z) / direction.z : 1e6;
                const WaterMedium m = underwaterMedium(AtmosphereRef(ViewRef(push.view).atmosphere), ExposureRef(ViewRef(push.view).exposure), eye,
                                                       direction, min(t, tSurface), surface, tSurface >= t, 1.0);
                color.rgb = (color.rgb * m.kept + m.added) * m.gain;
                color.a *= through;
            }
            else if (surface > -1e8 && eye.z - vary_toCamera.z < surface)
            {
                // Eye above, layer under the surface: the water's medium from where the ray
                // enters it down to the layer, then the air above, as the bed is shaded.
                const float t = length(vary_toCamera);
                const vec3 direction = -vary_toCamera / max(t, 1e-6);
                const float tSurface = (eye.z - surface) / max(-direction.z, 1e-4);
                const vec3 entry = eye + direction * tSurface;
                const WaterMedium m = underwaterMedium(AtmosphereRef(ViewRef(push.view).atmosphere), ExposureRef(ViewRef(push.view).exposure), entry,
                                                       direction, t - tSurface, surface, true, 1.0);
                color.rgb = applyAerial(loadAtmosphere(ViewRef(push.view).atmosphere), (color.rgb * m.kept + m.added) * m.gain,
                                        gl_FragCoord.xy * ViewRef(push.view).pixelSize.zw, tSurface);
                color.a *= through;
            }
            else
            {
                color.rgb = applyAerial(loadAtmosphere(ViewRef(push.view).atmosphere), color.rgb, gl_FragCoord.xy * ViewRef(push.view).pixelSize.zw,
                                        length(vary_toCamera));
            }
        }
    }
#endif
    // Pre-exposed, as the opaque image it blends over.
    color.rgb = min(color.rgb * ExposureRef(ViewRef(push.view).exposure).exposure, vec3(60000.0));
    // Helpers must participate in the derivatives above, but can lie outside the viewport.
    // Their ordinary buffer reads are not suppressed like atomic writes: stop before OIT.
    if (gl_HelperInvocation)
    {
        return;
    }
    const vec2 extent = ViewRef(push.view).pixelSize.xy;
    if (!all(greaterThanEqual(gl_FragCoord.xy, vec2(0.0))) || !all(lessThan(gl_FragCoord.xy, extent)))
    {
        return; // never form a physical buffer address for a pixel outside this view
    }
#if MACOIT_PASS == 0
    float surface;
    color.a *= macoitWaterThrough(surface); // as the colour pass scales it
#endif
    const float alpha = clamp(color.a, 0.0, 1.0);
    if (alpha <= 0.0)
    {
        discard; // not a fragment: no count, no optical depth
    }

#if MACOIT_PASS == 0
    const uint before = atomicAdd(state.words[macoitCountWord(pixel)], 1u);
    if (before == 0u)
    {
        // The pixel's first fragment lists its tile for the resolve, once per tile.
        const uvec2 tileXY = uvec2(gl_FragCoord.xy) / RESOLVE_GROUP_SIZE;
        const uint tile = tileXY.y * macoitTilesAcross() + tileXY.x;
        if (atomicOr(state.words[macoitTileFlagWord(tile)], 1u) == 0u)
        {
            state.words[macoitTileListWord(atomicAdd(state.words[macoitListedWord()], 1u))] = tile;
        }
    }
    if (before == MACOIT_LAYERS)
    {
        // Many pixels find a tail together: even identical writes to this shared flag must be atomic.
        atomicOr(TailSeenRef(push.output_counts + MACOIT_TAIL_SEEN_OFFSET).value, 1u);
    }
    atomicMax(state.words[macoitFarthestWord(pixel)], floatBitsToUint(depth01));
    if (alpha < MACOIT_MIN_LAYER_ALPHA)
    {
        return; // counted, but too faint to be a layer
    }
    uint key = macoitKey(depthBits, alpha);
    for (uint k = 0u; k < MACOIT_LAYERS; ++k)
    {
        const uint previous = atomicMin(state.words[macoitKeyWord(pixel, k)], key);
        if (previous == MACOIT_EMPTY_KEY || macoitKeyDepth(previous) == macoitKeyDepth(key))
        {
            return; // an empty slot taken, or the same layer: the smaller key stays
        }
        key = max(previous, key); // the one this slot let go goes on behind it
    }
#else
    // A hidden layer still adds its optical depth: total coverage is unchanged.
    float transmission = front > 0.0 ? front * (beyond ? macoitTailTransmittance(state, pixel, depth01) : 1.0) : 0.0;
    float weight = alpha * transmission;
    // Legacy emissive vertices carry glow instead of the face tint's opacity
    // (LLFace and asMacOITEmissiveF). Texture holes and foreground layers still mask it.
    float glowAlpha = (material.flags & MATERIAL_FLAG_PBR) != 0u ? alpha : textureAlpha;
    macoit_target0 = vec4(max(color.rgb, vec3(0.0)) * weight, material.glow * glowAlpha * transmission);
    macoit_target1 = vec4(weight, macoitOpticalDepth(alpha), 0.0, 0.0);
    giveFeedback(ivec2(gl_FragCoord.xy), vary_texture & 0xFFFFFu, uvDx, uvDy);
#endif
}
#endif
