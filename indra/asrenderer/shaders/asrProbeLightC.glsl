/**
 * asrProbeLightC.glsl
 * A probe's light (slot push.list) from its captured surfaces and the sky as it is now, by
 * push.phase: 0 to PROBE_LEVELS - 1, the reflections' level; PROBE_LEVELS, the harmonics.
 *
 * The sun's shadow is found in the capture itself, not the shadow maps: those follow the
 * camera, so a room behind it would be lit by a sun its walls hide.
 */
#version 460
#extension GL_GOOGLE_include_directive : require
#extension GL_EXT_nonuniform_qualifier : require
#include "asrSceneCommon.glsl"
layout(local_size_x = 8, local_size_y = 8) in;
layout(set = 0, binding = 0) uniform texture2D textures[65536];
layout(set = 0, binding = 1) uniform sampler samplers[4];
layout(set = 1, binding = 23, rgba16f) uniform image2D probeAtlasOut;
#include "asrAtmosphere.glsl"
#include "asrSceneLighting.glsl"

const int SHADOW_STEPS = 14;
const float SHADOW_FIRST = 0.4;  // metres
const float SHADOW_GROWTH = 1.35;

// Whether the light reaches a point (relative to the probe): a step towards it that lies
// behind what the probe sees has crossed a surface.
float probeShadow(ProbeWorkRef work, uint slot, vec3 point, vec3 toLight)
{
    float along = SHADOW_FIRST;
    for (int i = 0; i < SHADOW_STEPS; ++i)
    {
        const vec3 at = point + toLight * along;
        const float distance = length(at);
        const float stored = uintBitsToFloat(work.surfaces[probeSurfaceAt(slot, at) + 2u * PROBE_PLANE_WORDS]);
        if (stored > 0.0 && distance > stored + 0.2 + 0.03 * distance)
        {
            return 0.0;
        }
        along *= SHADOW_GROWTH;
    }
    return 1.0;
}

// rgb: radiance; a: 1 where a surface is seen, 0 for the sky.
vec4 radianceTowards(Atmosphere a, ProbeWorkRef work, uint slot, vec3 direction)
{
    const uint word = probeSurfaceAt(slot, direction);
    const float distance = uintBitsToFloat(work.surfaces[word + 2u * PROBE_PLANE_WORDS]);
    if (distance <= 0.0)
    {
        const vec3 sky = direction.z > 0.0 ? environmentSky(a, direction) : ambientIrradiance(direction) * (1.0 / ATMOSPHERE_PI);
        return vec4(sky, 0.0);
    }
    const vec3 base = srgbToLinear(unpackUnorm4x8(work.surfaces[word]).rgb);
    const vec4 packed = unpackUnorm4x8(work.surfaces[word + PROBE_PLANE_WORDS]);
    const vec3 normal = normalize(packed.xyz * 2.0 - 1.0);
    ExposureRef e = ExposureRef(ViewRef(push.view).exposure);
    const vec3 point = direction * distance + normal * 0.1;
    vec2 shadow = vec2(0.0);
    if (dot(normal, e.sunDirection) > 0.0)
    {
        shadow.x = probeShadow(work, slot, point, e.sunDirection);
    }
    if (dot(normal, e.moonDirection) > 0.0)
    {
        shadow.y = probeShadow(work, slot, point, e.moonDirection);
    }
    const vec3 lit = base * surfaceIrradiance(ambientIrradiance(normal), normal, shadow) * (1.0 / ATMOSPHERE_PI);
    return vec4(mix(lit, base / max(e.exposure, 1e-20), packed.a), 1.0);
}

// A level's texels around a direction, filtered.
vec4 levelTowards(uint slot, uint level, vec3 direction)
{
    const vec2 at = probeLevelPlace(slot, level, direction) - 0.5;
    const ivec2 low = ivec2(floor(at));
    const vec2 part = at - vec2(low);
    return mix(mix(imageLoad(probeAtlasOut, low), imageLoad(probeAtlasOut, low + ivec2(1, 0)), part.x),
               mix(imageLoad(probeAtlasOut, low + ivec2(0, 1)), imageLoad(probeAtlasOut, low + ivec2(1, 1)), part.x), part.y);
}

void harmonics(ProbeWorkRef work, uint slot)
{
    const uint level = 3u;
    const uint size = PROBE_LEVEL0 >> level;
    const uvec2 origin = probeLevelOrigin(slot, level);
    ExposureRef e = ExposureRef(ViewRef(push.view).exposure);
    vec3 sums[9];
    for (int b = 0; b < 9; ++b)
    {
        sums[b] = vec3(0.0);
    }
    float total = 0.0;
    for (uint y = 1u; y + 1u < size; ++y)
    {
        for (uint x = 1u; x + 1u < size; ++x)
        {
            const vec3 d = probeTexelDirection(uvec2(x, y), size);
            const float spread = abs(d.x) + abs(d.y) + abs(d.z);
            const float angle = spread * spread * spread; // a texel's solid angle, up to a factor
            const vec4 texel = imageLoad(probeAtlasOut, ivec2(origin + uvec2(x, y)));
            // Readers scale the ambient by ambient[0].w; surfaces here already hold it.
            const vec3 light = texel.rgb * mix(1.0, 1.0 / max(e.ambient[0].w, 1e-3), texel.a);
            float basis[9];
            shBasis(d, basis);
            for (int b = 0; b < 9; ++b)
            {
                sums[b] += light * basis[b] * angle;
            }
            total += angle;
        }
    }
    for (int b = 0; b < 9; ++b)
    {
        // Radiance to irradiance, per band (Ramamoorthi and Hanrahan 2001).
        const float band = b == 0 ? ATMOSPHERE_PI : b < 4 ? 2.0 * ATMOSPHERE_PI / 3.0 : ATMOSPHERE_PI / 4.0;
        work.harmonics[slot * 9u + uint(b)] = vec4(sums[b] * (band * 4.0 * ATMOSPHERE_PI / total), 0.0);
    }
}

// A new capture's distances over a wide cone, 8 rings of 8 evenly over its disc.
void blurDepths(ProbeWorkRef work, uint slot, uvec2 texel)
{
    const vec3 direction = probeTexelDirection(texel, PROBE_DEPTH);
    const vec3 side = normalize(cross(direction, abs(direction.z) < 0.9 ? vec3(0.0, 0.0, 1.0) : vec3(1.0, 0.0, 0.0)));
    const vec3 up = cross(side, direction);
    vec2 sum = vec2(0.0);
    for (int i = 0; i < 64; ++i)
    {
        const float turn = float(i) * 2.399963; // the golden angle
        const float radius = 0.35 * sqrt((float(i) + 0.5) / 64.0);
        const vec3 d = direction + (side * cos(turn) + up * sin(turn)) * radius;
        const float stored = uintBitsToFloat(work.surfaces[probeSurfaceAt(slot, d) + 2u * PROBE_PLANE_WORDS]);
        const float distance = stored <= 0.0 ? PROBE_DEPTH_FAR : min(stored, PROBE_DEPTH_FAR);
        sum += vec2(distance, distance * distance);
    }
    work.depths[slot * PROBE_DEPTH * PROBE_DEPTH + texel.y * PROBE_DEPTH + texel.x] = sum / 64.0;
}

void main()
{
    ViewRef view = ViewRef(push.view);
    ProbeWorkRef work = ProbeWorkRef(ProbesRef(view.probes).work);
    const uint slot = push.list;
    const uint level = push.phase;
    if (level == PROBE_LEVELS)
    {
        if (gl_GlobalInvocationID.xy == uvec2(0u))
        {
            harmonics(work, slot);
        }
        return;
    }
    if (level == PROBE_LEVELS + 1u)
    {
        blurDepths(work, slot, gl_GlobalInvocationID.xy);
        return;
    }
    const uint size = PROBE_LEVEL0 >> level;
    const uvec2 texel = gl_GlobalInvocationID.xy;
    if (any(greaterThanEqual(texel, uvec2(size))))
    {
        return;
    }
    const vec3 direction = probeTexelDirection(texel, size);
    vec4 color;
    if (level == 0u)
    {
        const Atmosphere a = loadAtmosphere(view.atmosphere);
        color = radianceTowards(a, work, slot, direction);
        // Exposed, as a night's radiance is below what half floats keep; readers divide it out.
        color.rgb = min(color.rgb * ExposureRef(view.exposure).exposure, vec3(60000.0));
    }
    else
    {
        // The finer level, blurred over this one's texels.
        const vec3 side = normalize(cross(direction, abs(direction.z) < 0.9 ? vec3(0.0, 0.0, 1.0) : vec3(1.0, 0.0, 0.0)));
        const vec3 up = cross(side, direction);
        const float radius = 2.5 / float(size - 2u);
        color = levelTowards(slot, level - 1u, direction) * 2.0;
        for (int i = 0; i < 8; ++i)
        {
            const float turn = float(i) * ATMOSPHERE_PI * 0.25;
            const vec3 d = normalize(direction + (side * cos(turn) + up * sin(turn)) * radius * ((i & 1) != 0 ? 1.4 : 0.7));
            color += levelTowards(slot, level - 1u, d);
        }
        color *= 0.1;
    }
    imageStore(probeAtlasOut, ivec2(probeLevelOrigin(slot, level) + texel), color);
}
