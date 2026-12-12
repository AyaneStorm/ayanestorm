/**
 * asrLights.glsl
 * Local lights: point lights and projectors (asrlights.h), lighting a surface as OpenGL's
 * deferred light shaders do for legacy materials (multiPointLightF.glsl, spotLightF.glsl,
 * deferredUtil.glsl), line for line. OpenGL's light values are display values: the sum is
 * divided by the exposure, as emissive colours are (shadeLegacy()), so a lamp looks the same
 * on screen at any hour.
 *
 * Needs `textures` and `samplers` declared, and LegacySurface / legacyHighlight()
 * (asrSceneLighting.glsl): included by it where ASR_LOCAL_LIGHTS is defined.
 */

const uint LIGHT_MAX = 1024u;  // asrlights.h
const uint LIGHT_WORDS = LIGHT_MAX / 32u;
const uint LIGHT_TILE = 32u;
const uint LIGHT_BINS = 64u;
const float LIGHT_BIN_NEAR = 0.25;
const float LIGHT_BINS_PER_OCTAVE = 5.0;
const uint LIGHT_EYES = 4u;
const uint LIGHT_PROJECTOR = 1u;
const uint LIGHT_MINE = 2u;
const uint LIGHT_NO_EYE_SPEC = 4u;

struct Light // GpuLight
{
    vec4 position; // centre, reach
    vec4 color;    // linear, falloff
    vec4 origin;   // projector apex, ambiance
    vec4 forward;  // where it shines, focus
    vec4 up;       // near clip
    vec4 frustum;  // tan(fov / 2), aspect, range
    uint texture;
    uint flags;
    uint shadowView;  // GpuLight::shadowView: 0 for none
    uint shadowPlace; // GpuLight::shadowPlace
};
const uint LIGHT_SHADOW_RESET = 1u << 31;

layout(buffer_reference, std430) readonly buffer LightsRef // GpuLights
{
    uint count;
    uint tilesX;
    uint tilesY;
    uint eyeCount;
    uint64_t masks;
    uint shadowCount;
    uint pad;
    vec4 eyes[LIGHT_EYES];
    uint bins[LIGHT_BINS];
    Light lights[];
};

layout(buffer_reference, std430) buffer LightMasksRef { uint words[]; };

uint lightBinOf(float along)
{
    if (along <= LIGHT_BIN_NEAR)
    {
        return 0u;
    }
    return uint(min(1.0 + floor(log2(along / LIGHT_BIN_NEAR) * LIGHT_BINS_PER_OCTAVE), float(LIGHT_BINS - 1u)));
}

#ifdef ASR_LOCAL_LIGHTS // the shading; without it, only the data (asrLightTilesC.glsl)

// The pixel being shaded: its tile, its depth bin, its world point. findLocalLights() first.
bool gLightsOn = false;
uint gLightTile = 0u;
uint gLightBin = 0u;
vec3 gLightPoint = vec3(0.0);

void findLocalLights(vec2 pixel, vec3 point)
{
    ViewRef view = ViewRef(push.view);
    gLightsOn = view.lights != 0ul && LightsRef(view.lights).count != 0u;
    if (!gLightsOn)
    {
        return;
    }
    LightsRef lights = LightsRef(view.lights);
    const uvec2 tile = min(uvec2(max(pixel, vec2(0.0))) / LIGHT_TILE, uvec2(lights.tilesX - 1u, lights.tilesY - 1u));
    gLightTile = tile.y * lights.tilesX + tile.x;
    gLightBin = lightBinOf(-dot(view.viewRows[2].xyz, point - view.camera.xyz));
    gLightPoint = point;
}

// calcLegacyDistanceAttenuation(): d is the distance over the reach.
float legacyAttenuation(float d, float falloff)
{
    float a = 1.0 - clamp((d + falloff) / (1.0 + falloff), 0.0, 1.0);
    return a * a * 2.0;
}

// My Lights' "no eye highlights": 0 inside an eye sphere, smooth from 75% to 100% of its radius.
float eyeSpecularScale(LightsRef lights, vec3 point)
{
    float scale = 1.0;
    for (uint i = 0u; i < min(lights.eyeCount, LIGHT_EYES); ++i)
    {
        const vec4 eye = lights.eyes[i];
        scale = min(scale, smoothstep(0.75, 1.0, length(point - eye.xyz) / max(eye.w, 1e-6)));
    }
    return scale;
}

#define projectorImage(bits) sampler2D(textures[nonuniformEXT((bits) & 0xFFFFFu)], samplers[nonuniformEXT(((bits) >> 28) & 3u)])

vec4 projectorTexel(uint bits, vec2 uv, float lod)
{
    vec4 texel = textureLod(projectorImage(bits), uv, lod);
    texel.rgb = srgbToLinear(texel.rgb);
    return texel;
}

// getTexture2DLodDiffuse() and texture2DLodSpecular(): edges faded as the image blurs.
vec4 projectorEdged(uint bits, vec2 uv, float lod, float lods, bool specular)
{
    vec4 texel = projectorTexel(bits, uv, lod);
    const vec2 inside = vec2(0.5) - abs(uv - vec2(0.5));
    float d = min(inside.x, inside.y);
    if (specular)
    {
        d *= min(1.0, d * (lods - lod));
    }
    const float edge = lods > 0.0 ? 0.25 * min(lod / (lods * 0.5), 1.0) : 0.0; // a 1x1 image has no blur
    return texel * (edge > 0.0 ? clamp(d / edge, 0.0, 1.0) : 1.0);
}

// A local light on a PBR surface, per unit of intensity, as OpenGL's pbrPunctual() in
// multiPointLightF.glsl and spotLightF.glsl: diffuse (1 - F) * 0.96 base (1 - metallic) / pi
// and the highlight, eye-masked, their sum times n.l clamped to 10 before the intensity. 0 on
// faces turned away. A projector's direct light and ambiance share it.
// base is surfaceAlbedo(): base colour * (1 - metallic).
vec3 pbrLocalResponse(LegacySurface s, vec3 base, vec3 toCamera, vec3 l, bool highlights, float eyeScale)
{
    const float nl = dot(s.normal, l);
    if (nl <= 0.0)
    {
        return vec3(0.0);
    }
    const vec3 diffuseColor = base * 0.96;
    const float vh = clamp(dot(toCamera, normalize(l + toCamera)), 0.0, 1.0);
    const vec3 f0 = pbrF0(s);
    const vec3 fresnel = f0 + (vec3(1.0) - f0) * pow(1.0 - vh, 5.0);
    vec3 response = (vec3(1.0) - fresnel) * diffuseColor * (nl / ATMOSPHERE_PI);
    if (highlights)
    {
        response += pbrHighlight(s, toCamera, l, vec3(eyeScale)); // n.l included
    }
    return clamp(response, vec3(0.0), vec3(10.0));
}

// One point light on a legacy surface, in display values.
vec3 pointLight(Light light, LegacySurface s, vec3 base, vec3 toCamera, bool highlights, float eyeScale)
{
    const vec3 lv = light.position.xyz - gLightPoint;
    const float dist = length(lv) / light.position.w;
    if (dist > 1.0)
    {
        return vec3(0.0);
    }
    const vec3 l = normalize(lv);
    const float nl = dot(s.normal, l);
    if (nl <= 0.0)
    {
        return vec3(0.0);
    }
    const float atten = legacyAttenuation(dist, light.color.w);
    if (s.pbr)
    {
        // multiPointLightF.glsl: intensity 3.25 times the colour.
        return light.color.rgb * (atten * 3.25) * pbrLocalResponse(s, base, toCamera, l, highlights, eyeScale);
    }
    vec3 color = light.color.rgb * (nl * atten) * base;
    if (s.glossiness > 0.0 && highlights)
    {
        // legacyHighlight() divides by pi, its light being our irradiance: OpenGL's is not.
        color += surfaceHighlight(s, toCamera, l, light.color.rgb * (atten * ATMOSPHERE_PI)) * eyeScale;
    }
    return color;
}

// One projector on a legacy surface, in display values (spotLightF.glsl).
vec3 projectorLight(Light light, LegacySurface s, vec3 base, vec3 toCamera, bool highlights, float eyeScale)
{
    const vec3 fromCentre = gLightPoint - light.position.xyz;
    const float dist = length(fromCentre) / light.position.w;
    const vec3 forward = light.forward.xyz;
    const vec3 up = light.up.xyz;
    const vec3 right = cross(forward, up);
    const vec3 fromApex = gLightPoint - light.origin.xyz;
    const float depth = dot(fromApex, forward);
    const float nearClip = light.up.w;
    if (dist >= 1.0 || depth < nearClip) // clipProjectedLightVars(): clipped lights nothing
    {
        return vec3(0.0);
    }
    const float atten = legacyAttenuation(dist, light.color.w);
    if (atten <= 0.0)
    {
        return vec3(0.0);
    }
    const float tanHalf = light.frustum.x;
    const vec2 uv = vec2(dot(fromApex, right) / (depth * tanHalf * light.frustum.y), dot(fromApex, up) / (depth * tanHalf)) * 0.5 + 0.5;
    const bool inside = all(greaterThan(uv, vec2(0.0))) && all(lessThan(uv, vec2(1.0)));
    const bool reflects = !s.pbr && s.envIntensity > 0.0; // the legacy reflection ray can hit the image from outside it
    const vec3 l = normalize(-fromApex);
    const float nl = dot(s.normal, l);
    // Nothing to light: no image size, no shadow lookup.
    if (!reflects && (!inside || (s.pbr && nl <= 0.0)))
    {
        return vec3(0.0);
    }
    const float lods = log2(float(max(textureSize(projectorImage(light.texture), 0).x, 1)));
    const float ambiance = light.origin.w;
    const float focus = light.forward.w;
    const float range = max(light.frustum.z, 1e-4);
    // Its map (batch B), as spotLightF.glsl: the direct light, highlight and reflection are
    // shadowed, the ambiance is not, so ambiance alone needs no lookup.
    const bool needsShadow = light.shadowView != 0u && ((inside && nl > 0.0) || reflects);
    const float shadow = needsShadow ? asr_shadow_local(light.shadowView, gLightPoint - ViewRef(push.view).camera.xyz, s.normal, l) : 1.0;

    if (s.pbr)
    {
        // spotLightF.glsl: one pbrPunctual() response for the direct light and the ambiance,
        // both at 3.25 times their colour.
        const vec3 response = pbrLocalResponse(s, base, toCamera, l, highlights, eyeScale);
        const float lod = clamp((dot(fromCentre, forward) - focus) / range, 0.0, 1.0) * lods;
        const vec4 texel = projectorEdged(light.texture, uv, lod, lods, false);
        vec3 lit = light.color.rgb * texel.rgb * (texel.a * shadow * atten);
        if (ambiance > 0.0)
        {
            // getProjectedLightAmbiance(), nothing lit (spotLightF.glsl passes 0), at the
            // image's smallest level, faded in a circle.
            vec4 smallest = projectorTexel(light.texture, uv, lods);
            const vec2 centred = uv - vec2(0.5);
            smallest *= clamp((0.25 - dot(centred, centred)) / 0.25, 0.0, 1.0);
            const float ambient = min(((nl * 0.5 + 0.5) + 1.0 + (nl * nl * 0.5 + 0.5)) * ambiance * atten, 1.0);
            lit += light.color.rgb * smallest.rgb * (smallest.a * ambient);
        }
        return lit * 3.25 * response;
    }

    vec3 color = vec3(0.0);
    vec3 dlit = vec3(0.0);
    if (inside)
    {
        float ambient = 0.0;
        float lit = 0.0;
        if (nl > 0.0)
        {
            lit = nl * atten;
            // getProjectedLightDiffuseColor(): blurred away from the focus.
            const float lod = clamp((dot(fromCentre, forward) - focus) / range, 0.0, 1.0) * lods;
            const vec4 texel = projectorEdged(light.texture, uv, lod, lods, false);
            dlit = light.color.rgb * texel.rgb * texel.a * shadow;
            color = dlit * lit * base;
            ambient += (nl * 0.5 + 0.5) * ambiance;
        }
        // getProjectedLightAmbiance(), at the image's smallest level, faded in a circle.
        vec4 texel = projectorTexel(light.texture, uv, lods);
        const vec2 centred = uv - vec2(0.5);
        texel *= clamp((0.25 - dot(centred, centred)) / 0.25, 0.0, 1.0);
        ambient += ambiance + (nl * nl * 0.5 + 0.5) * ambiance;
        ambient = min(ambient * atten, 1.0 - lit);
        color += base * (ambient * light.color.rgb * texel.rgb * texel.a) * max(dot(-l, s.normal), 0.0); // OpenGL's sign, as it is
    }
    if (s.glossiness > 0.0 && highlights)
    {
        // Clamped to 1, as OpenGL's speccol.
        color += clamp(surfaceHighlight(s, toCamera, l, dlit * (atten * ATMOSPHERE_PI)) * eyeScale, vec3(0.0), vec3(1.0));
    }
    if (s.envIntensity > 0.0)
    {
        // The reflection's ray onto the projector's near plane, and the image seen there.
        const vec3 reflected = reflect(-toCamera, s.normal);
        const vec3 planePoint = light.origin.xyz + forward * (nearClip + 0.01);
        const float ds = dot(reflected, forward);
        if (ds < 0.0)
        {
            const vec3 hit = gLightPoint + reflected * (dot(planePoint - gLightPoint, forward) / ds);
            const vec3 hitApex = hit - light.origin.xyz;
            const float hitDepth = dot(hitApex, forward);
            if (hitDepth > nearClip)
            {
                const vec2 st = vec2(dot(hitApex, right) / (hitDepth * tanHalf * light.frustum.y), dot(hitApex, up) / (hitDepth * tanHalf)) * 0.5 + 0.5;
                if (all(greaterThan(st, vec2(0.0))) && all(lessThan(st, vec2(1.0))))
                {
                    color += light.color.rgb * projectorEdged(light.texture, st, (1.0 - s.glossiness) * (lods * 0.6), lods, true).rgb * shadow * s.envIntensity;
                }
            }
        }
    }
    return color;
}

// Debug view 17: the lights listed for the pixel's cell, and how many of them reach it.
vec2 localLightCounts()
{
    if (!gLightsOn)
    {
        return vec2(0.0);
    }
    LightsRef lights = LightsRef(ViewRef(push.view).lights);
    const uint range = lights.bins[gLightBin];
    const uint begin = range & 0xFFFFu;
    const uint end = range >> 16;
    LightMasksRef masks = LightMasksRef(lights.masks);
    vec2 counts = vec2(0.0);
    for (uint index = begin; index < end; ++index)
    {
        if ((masks.words[gLightTile * LIGHT_WORDS + index / 32u] & (1u << (index & 31u))) != 0u)
        {
            counts.x += 1.0;
            const vec4 sphere = lights.lights[index].position;
            counts.y += distance(sphere.xyz, gLightPoint) <= sphere.w ? 1.0 : 0.0;
        }
    }
    return counts;
}

// Every local light reaching the pixel, on a legacy surface: what to add to its lit colour,
// in the sun's units before exposure.
vec3 localLights(LegacySurface s, vec3 toCamera, bool highlights)
{
    if (!gLightsOn)
    {
        return vec3(0.0);
    }
    ViewRef view = ViewRef(push.view);
    LightsRef lights = LightsRef(view.lights);
    const uint range = lights.bins[gLightBin];
    const uint begin = range & 0xFFFFu;
    const uint end = range >> 16;
    if (begin >= end)
    {
        return vec3(0.0);
    }
    LightMasksRef masks = LightMasksRef(lights.masks);
    const vec3 base = surfaceAlbedo(s);
    const float eyes = lights.eyeCount != 0u ? eyeSpecularScale(lights, gLightPoint) : 1.0;
    vec3 sum = vec3(0.0);
    for (uint word = begin / 32u; word <= (end - 1u) / 32u; ++word)
    {
        const uint first = word * 32u;
        uint bits = masks.words[gLightTile * LIGHT_WORDS + word];
        bits &= begin > first ? ~0u << (begin - first) : ~0u;
        bits &= end < first + 32u ? (1u << (end - first)) - 1u : ~0u;
        while (bits != 0u)
        {
            const uint index = first + uint(findLSB(bits));
            bits &= bits - 1u;
            const Light light = lights.lights[index];
            const float eyeScale = (light.flags & LIGHT_NO_EYE_SPEC) != 0u ? eyes : 1.0;
            sum += (light.flags & LIGHT_PROJECTOR) != 0u ? projectorLight(light, s, base, toCamera, highlights, eyeScale)
                                                         : pointLight(light, s, base, toCamera, highlights, eyeScale);
        }
    }
    // OpenGL's classic mode scales this by 0.9: left with RenderDisableVintageMode's step 2 decision.
    return max(sum, vec3(0.0)) / max(ExposureRef(view.exposure).exposure, 1e-20);
}

#endif // ASR_LOCAL_LIGHTS
// (end of asrLights.glsl)
