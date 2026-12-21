/**
 * asrSceneLighting.glsl
 * Surface shading shared by the resolve and every Mac OIT layer, so opaque and blended
 * surfaces light alike. Included after asrSceneCommon.glsl and asrAtmosphere.glsl.
 *
 * LL's legacy materials follow OpenGL's deferred path (softenLightF.glsl, materialF.glsl):
 * normalized Blinn-Phong for the sun and moon with OpenGL's Fresnel and shadowing terms, its
 * glossy and legacy environment terms, and the emissive mix. OpenGL's light values are
 * radiance-like (a white card facing the sun shows the sun's colour), ours are irradiance in
 * the sun's units, so its sunlight is ours over pi. The
 * environment is the probes around (asrProbeLighting.glsl) and the sky where none reach: the
 * sky's radiance in the reflected direction, going over to the ambient's for low glossiness,
 * as a probe's rough levels do.
 */
#include "asrProbeLighting.glsl"

// OpenGL's RenderSpecularExponent: the Blinn-Phong exponent is glossiness squared times this.
const float LEGACY_SPECULAR_EXPONENT = 368.0;

// What a legacy material gives the shading, from its maps.
struct LegacySurface
{
    vec4 diffuse;  // sRGB colour; alpha unused here
    vec3 normal;   // world, facing the camera's side for two-sided faces
    vec3 specular; // linear
    float glossiness;
    float envIntensity;
    float emissive; // 0 lit, 1 its own colour unlit
    vec2 shadow;    // the sun's and the moon's share reaching it: sunMoonShadow()
    bool pbr;       // glTF metallic-roughness: specular and glossiness unused (audit M1)
    float metallic;
    float roughness; // perceptual, 0 to 1
    float normalVariance; // mapVariance(): legacy highlights and reflections widen by it
};

// How far a filtered normal map's texels disagree inside the pixel: averaged normals come out
// shorter (Toksvig, "Mipmapping Normal Maps", 2005). Normal maps keep all three channels
// (chooseTextureFormat() gives BC5 to two-channel images only), so the length is there to read.
// Nothing for a map seen from close by, where a short normal is its author's or compression's.
float mapVariance(MaterialMap map, vec2 faceDx, vec2 faceDy, vec3 mapped)
{
    const vec2 size = vec2(textureSize(sampler2D(textures[nonuniformEXT(map.texture & 0xFFFFFu)], samplers[0]), 0));
    const vec2 stepX = vec2(dot(map.uvRow0.xy, faceDx), dot(map.uvRow1.xy, faceDx)) * size;
    const vec2 stepY = vec2(dot(map.uvRow0.xy, faceDy), dot(map.uvRow1.xy, faceDy)) * size;
    const float texels = sqrt(max(dot(stepX, stepX), dot(stepY, stepY)));
    const float filtered = clamp(texels - 1.0, 0.0, 1.0); // from one texel a pixel to two
    const float kept = clamp(length(mapped), 0.1, 1.0);
    return filtered * max((1.0 - kept) / kept - 0.005, 0.0); // 8-bit rounding alone shortens by that
}

// A GGX surface's perceptual roughness, widened by it: alpha squared grows by twice the
// variance, as Toksvig's exponent does.
float widenedRoughness(float roughness, float normalVariance)
{
    const float alpha = roughness * roughness;
    return sqrt(sqrt(min(alpha * alpha + 2.0 * normalVariance, 1.0)));
}

// A surface's diffuse albedo, linear: a metal has none.
vec3 surfaceAlbedo(LegacySurface s)
{
    const vec3 base = srgbToLinear(s.diffuse.rgb);
    return s.pbr ? base * (1.0 - s.metallic) : base;
}

// glTF's reflectance at normal incidence: 4% for a dielectric, the base colour for a metal.
vec3 pbrF0(LegacySurface s)
{
    return mix(vec3(0.04), srgbToLinear(s.diffuse.rgb), s.metallic);
}

// Cook-Torrance with GGX and Smith visibility, as glTF's reference BRDF and OpenGL's pbrPunctual():
// `light` is the irradiance on a surface facing it.
vec3 pbrHighlight(LegacySurface s, vec3 toCamera, vec3 lightDirection, vec3 light)
{
    const float nl = dot(s.normal, lightDirection);
    if (nl <= 0.0)
    {
        return vec3(0.0);
    }
    const vec3 h = normalize(lightDirection + toCamera);
    const float nv = clamp(abs(dot(s.normal, toCamera)), 1e-4, 1.0);
    const float nh = clamp(dot(s.normal, h), 0.0, 1.0);
    const float vh = clamp(dot(toCamera, h), 0.0, 1.0);
    const float alpha = max(s.roughness * s.roughness, 2e-3);
    const float a2 = alpha * alpha;
    const float d = nh * nh * (a2 - 1.0) + 1.0;
    const float ndf = a2 / (ATMOSPHERE_PI * d * d);
    const float gv = nl * sqrt(nv * nv * (1.0 - a2) + a2);
    const float gl = nv * sqrt(nl * nl * (1.0 - a2) + a2);
    const float visibility = 0.5 / max(gv + gl, 1e-6);
    const vec3 f0 = pbrF0(s);
    const vec3 fresnel = f0 + (vec3(1.0) - f0) * pow(1.0 - vh, 5.0);
    return fresnel * (ndf * visibility * nl) * light;
}

// Split-sum environment response (Karis' analytic fit): what share of the environment a
// rough surface reflects at this angle.
vec3 pbrEnvironmentBrdf(LegacySurface s, float nv)
{
    const vec4 c0 = vec4(-1.0, -0.0275, -0.572, 0.022);
    const vec4 c1 = vec4(1.0, 0.0425, 1.04, -0.04);
    const vec4 r = s.roughness * c0 + c1;
    const float a004 = min(r.x * r.x, exp2(-9.28 * nv)) * r.x + r.y;
    const vec2 ab = vec2(-1.04, 1.04) * a004 + r.zw;
    return pbrF0(s) * ab.x + ab.y;
}

// OpenGL's lightFunc table (LLPipeline::createLUTBuffers()), computed in place.
// The normals the pixel averages widen it (Toksvig 2005).
float legacyBlinnPhong(float nh, float glossiness, float normalVariance)
{
    const float authored = glossiness * glossiness * LEGACY_SPECULAR_EXPONENT;
    const float n = authored / (1.0 + authored * normalVariance);
    return pow(nh, n) * ((n + 2.0) * (n + 4.0)) / (8.0 * ATMOSPHERE_PI * (exp2(-n * 0.5) + n));
}

// A light's highlight, as softenLightF.glsl's: `light` is its irradiance on a surface facing it.
vec3 legacyHighlight(LegacySurface s, vec3 toCamera, vec3 lightDirection, vec3 light)
{
    const vec3 h = normalize(lightDirection + toCamera);
    const float nl = dot(s.normal, lightDirection);
    const float nh = dot(s.normal, h);
    if (nl <= 0.0 || nh <= 0.0)
    {
        return vec3(0.0);
    }
    const float nv = max(dot(s.normal, toCamera), 0.0);
    const float vh = max(dot(toCamera, h), 1e-4);
    const float lit = min(nl * 6.0, 1.0);
    const float fresnel = pow(1.0 - vh, 5.0) * 0.4 + 0.5;
    const float shadowing = max(0.0, min(2.0 * nh * nv / vh, 2.0 * nh * nl / vh));
    const float scale = fresnel * legacyBlinnPhong(nh, s.glossiness, s.normalVariance) * shadowing / (nh * nl);
    // OpenGL: lit * scol * sunlight * spec, its sunlight being our irradiance over pi.
    return lit * scale * light * (1.0 / ATMOSPHERE_PI) * s.specular;
}

// A light's highlight on either kind of surface.
vec3 surfaceHighlight(LegacySurface s, vec3 toCamera, vec3 lightDirection, vec3 light)
{
    return s.pbr ? pbrHighlight(s, toCamera, lightDirection, light) : legacyHighlight(s, toCamera, lightDirection, light);
}

#ifdef ASR_LOCAL_LIGHTS
#include "asrLights.glsl"
#endif

// The sky's radiance towards `direction`, as the ambient was measured.
vec3 environmentSky(Atmosphere a, vec3 direction)
{
    return twilightSky(a, ExposureRef(ViewRef(push.view).exposure).twilightBand, direction);
}

// A diffuse surface lit: its sRGB colour as albedo, so it reflects albedo / pi of its light.
vec3 lightSurface(vec3 srgbColor, vec3 normal, vec2 shadow)
{
    vec3 lit = srgbToLinear(srgbColor) * surfaceIrradiance(probeAmbient(normal), normal, shadow) * (1.0 / ATMOSPHERE_PI);
#ifdef ASR_LOCAL_LIGHTS
    // Terrain: diffuse only, as OpenGL's has no specular there.
    LegacySurface s;
    s.diffuse = vec4(srgbColor, 1.0);
    s.normal = normal;
    s.specular = vec3(0.0);
    s.glossiness = 0.0;
    s.envIntensity = 0.0;
    s.emissive = 0.0;
    s.shadow = shadow;
    s.pbr = false;
    s.metallic = 0.0;
    s.roughness = 1.0;
    s.normalVariance = 0.0;
    lit += localLights(s, vec3(0.0, 0.0, 1.0), false);
#endif
    return lit;
}

// A legacy surface lit, in the sun's units before exposure.
vec3 shadeLegacy(Atmosphere a, LegacySurface s, vec3 toCamera, vec3 emission)
{
    ExposureRef e = ExposureRef(ViewRef(push.view).exposure);
    const uint debugView = ViewRef(push.view).debugView;
    const bool highlights = debugView != DEBUG_VIEW_NO_HIGHLIGHT;
    const bool environment = debugView != DEBUG_VIEW_NO_ENVIRONMENT;
    const vec3 base = srgbToLinear(s.diffuse.rgb);
    // Emissive: its own colour, shown as OpenGL shows an unlit colour, the same on screen in
    // any light: so before exposure, over it.
    vec3 color = base / max(e.exposure, 1e-20);

    const vec3 reflected = reflect(-toCamera, s.normal);
    // The environment looking along the reflection: the sky above, the ground's bounce below
    // (the ambient's own lower half), and over to the ambient as glossiness drops. Never the
    // sun or moon: legacyHighlight() has them, shadowed; here they shone through everything.
    const vec3 ambient = ambientIrradiance(reflected) * (1.0 / ATMOSPHERE_PI);
    const vec3 sky = reflected.z > 0.0 ? environmentSky(a, reflected) : ambient;
    if (s.emissive < 1.0) // fully emissive shows none of the lit colour: its shadow may be left unfiltered
    {
        vec3 lit = surfaceAlbedo(s) * surfaceIrradiance(probeAmbient(s.normal), s.normal, s.shadow) * (1.0 / ATMOSPHERE_PI);
        if ((s.pbr || s.glossiness > 0.0) && highlights)
        {
            lit += surfaceHighlight(s, toCamera, e.sunDirection, e.sunLight * s.shadow.x);
            lit += surfaceHighlight(s, toCamera, e.moonDirection, e.moonLight * s.shadow.y);
        }
#ifdef ASR_LOCAL_LIGHTS
        lit += localLights(s, toCamera, highlights);
#endif
        if (s.pbr)
        {
            if (environment)
            {
                // The prefiltered environment at this roughness, weighted by the split-sum BRDF,
                // with the same specular occlusion as legacy gloss.
                const float smoothness = 1.0 - s.roughness;
                const float facing = clamp(dot(toCamera, s.normal), 1e-4, 1.0);
                vec3 glossy = probeReflection(reflected, smoothness, mix(ambient, sky, smoothness));
                glossy *= clamp(pow(facing + gAmbientOcclusion, exp2(16.0 * smoothness - 17.0)) - 1.0 + gAmbientOcclusion, 0.0, 1.0);
                lit += glossy * pbrEnvironmentBrdf(s, facing);
            }
        }
        else if (s.glossiness > 0.0 && environment)
        {
            // applyGlossEnv(): the glossy environment, its fake energy conservation measured on
            // the exposed colour, as OpenGL's colours are near display values.
            // Averaged normals blur it; its strength stays the authored glossiness's.
            const float smoothness = s.normalVariance > 0.0 ? 1.0 - widenedRoughness(1.0 - s.glossiness, s.normalVariance) : s.glossiness;
            vec3 glossy = probeReflection(reflected, smoothness, mix(ambient, sky, smoothness));
            // Specular occlusion (Lagarde 2014): a blurred reflection dims as the ambient does, a
            // sharp one hardly. The sharp environment below never: already half as bright.
            const float facing = clamp(dot(toCamera, s.normal), 0.0, 1.0);
            glossy *= clamp(pow(facing + gAmbientOcclusion, exp2(16.0 * s.glossiness - 17.0)) - 1.0 + gAmbientOcclusion, 0.0, 1.0);
            float fresnel = clamp(1.0 - dot(toCamera, s.normal), 0.3, 1.0);
            fresnel *= fresnel * s.glossiness;
            const vec3 exposed = clamp(lit * e.exposure, 0.0, 1.0);
            lit += glossy * 0.5 * s.specular * fresnel * (vec3(1.0) - exposed) * 0.5;
        }
        color = mix(lit, color, s.emissive);
    }

    if (s.envIntensity > 0.0 && environment)
    {
        // applyLegacyEnv().
        float fresnel = 1.0 - dot(toCamera, s.normal);
        fresnel = min(fresnel * fresnel + s.envIntensity, 1.0);
        color = mix(color, probeReflection(reflected, 1.0, sky) * (s.envIntensity * fresnel) * 0.5, s.envIntensity);
    }
    // glTF emission adds light independently of albedo, shadows and the legacy emissive mask.
    return color + emission / max(e.exposure, 1e-20);
}

// LL's brightness and darkness bumps: OpenGL makes a mipmapped normal map from the colour
// texture's luminance (normgenF.glsl, RenderNormalMapScale 64). Here the same normal is worked
// out where it is shaded, from the texture the face already shows: no texture per bumped image.
// The heights come from the mip being sampled, their steps scaled back to full-size texels, so a
// far face keeps OpenGL's slopes as its mipmapped map would. Returns the map's value (0 to 1).
const float LEGACY_BUMP_NORMAL_SCALE = 64.0;

float legacyBumpHeight(uint slot, uint samplerIndex, vec2 uv, float lod, bool darkness)
{
    const vec3 c = textureLod(sampler2D(textures[nonuniformEXT(slot)], samplers[nonuniformEXT(samplerIndex)]), uv, lod).rgb;
    const float l = dot(c, vec3(0.2995, 0.5875, 0.1145));
    return darkness ? 1.0 - l : l;
}

vec3 legacyBumpNormal(uint bits, vec2 uv, vec2 uvDx, vec2 uvDy, bool darkness)
{
    const uint slot = bits & 0xFFFFFu;
    const uint samplerIndex = (bits >> 28) & 3u;
    const vec2 size = vec2(textureSize(sampler2D(textures[nonuniformEXT(slot)], samplers[nonuniformEXT(samplerIndex)]), 0));
    const float footprint = max(length(uvDx * size), length(uvDy * size));
    const float lod = max(log2(max(footprint, 1e-6)), 0.0);
    const float texels = exp2(floor(lod)); // full-size texels per texel of the level read
    const vec2 step = texels / size;
    const float c = legacyBumpHeight(slot, samplerIndex, uv, lod, darkness);
    // normgenF.glsl: luminance steps times 512 over one full-size texel.
    const float scaler = 512.0 / texels;
    const float s = LEGACY_BUMP_NORMAL_SCALE;
    const vec3 right = vec3(s, 0.0, (legacyBumpHeight(slot, samplerIndex, uv + vec2(step.x, 0.0), lod, darkness) - c) * scaler);
    const vec3 left = vec3(-s, 0.0, (legacyBumpHeight(slot, samplerIndex, uv - vec2(step.x, 0.0), lod, darkness) - c) * scaler);
    const vec3 up = vec3(0.0, -s, (legacyBumpHeight(slot, samplerIndex, uv - vec2(0.0, step.y), lod, darkness) - c) * scaler);
    const vec3 down = vec3(0.0, s, (legacyBumpHeight(slot, samplerIndex, uv + vec2(0.0, step.y), lod, darkness) - c) * scaler);
    return normalize(cross(right, down) + cross(down, left) + cross(left, up) + cross(up, right)) * 0.5 + 0.5;
}

// A material's tangent-space normal map turned into the world. `tangent` is the world
// tangent, `handedness` the bitangent's sign, both as the vertex carries them.
vec3 applyNormalMap(vec3 normal, vec3 tangent, float handedness, vec3 mapped)
{
    // A mesh without tangents (zero, or along the normal) keeps its normal: no NaN reaches bloom.
    const vec3 along = tangent - normal * dot(normal, tangent);
    if (dot(along, along) < 1e-8)
    {
        return normal;
    }
    const vec3 t = normalize(along);
    const vec3 b = handedness * cross(normal, t);
    const vec3 result = mapped.x * t + mapped.y * b + mapped.z * normal;
    return dot(result, result) > 1e-8 ? normalize(result) : normal;
}
