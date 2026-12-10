/**
 * asrProbeLightC.glsl
 * A probe's light (slot push.list) from its captured surfaces and the sky as it is now, by
 * push.phase: 0 to PROBE_LEVELS - 1, the reflections' level; PROBE_LEVELS, the harmonics; + 1,
 * a capture's blurred distances; + 2, its sunlight, from shadow maps drawn around the probe
 * (the screen's follow the camera: a room behind it would be lit through its walls).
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

// How much of a light (0 the sun, 1 the moon) reaches a surface `point` metres from the probe:
// from the light's near map, its far one past that, all of it past both.
float probeShadow(ProbeWorkRef work, uint light, vec3 point, vec3 normal)
{
    const vec3 toLight = probeShadowLight(light * 2u);
    for (uint map = light * 2u; map < light * 2u + 2u; ++map)
    {
        const float size = 2.0 * probeShadowReach(map) / float(PROBE_SHADOW_SIZE); // a texel, metres
        const vec3 q = probeShadowPlace(map, toLight, point + (normal + toLight * 0.5) * size);
        if (max(abs(q.x), abs(q.y)) > 0.97)
        {
            continue;
        }
        const vec2 at = (q.xy * 0.5 + 0.5) * float(PROBE_SHADOW_SIZE) - 0.5;
        const uvec2 low = uvec2(floor(at));
        const vec2 part = at - vec2(low);
        vec4 open;
        for (uint i = 0u; i < 4u; ++i)
        {
            open[i] = uintBitsToFloat(work.surfaces[probeShadowWord(map, low + uvec2(i & 1u, i >> 1))]) <= q.z ? 1.0 : 0.0;
        }
        return mix(mix(open.x, open.y, part.x), mix(open.z, open.w, part.x), part.y);
    }
    return 1.0;
}

// The shadow maps just drawn, told to the slot's surfaces: `texel` runs over the six faces,
// one under another.
void shadeSurface(ProbeWorkRef work, uint slot, uvec2 texel)
{
    const uint face = texel.y / PROBE_FACE;
    const uvec2 at = uvec2(texel.x, texel.y % PROBE_FACE);
    const uint word = probeSurfaceWord(slot, 0u, face, at);
    const float distance = uintBitsToFloat(work.surfaces[word + 2u * PROBE_PLANE_WORDS]);
    if (distance <= 0.0)
    {
        return;
    }
    // probeFacePlace() the other way round.
    const uint axis = face >> 1;
    const vec2 p = (vec2(at) + 0.5) / float(PROBE_FACE) * 2.0 - 1.0;
    vec3 direction;
    direction[axis] = (face & 1u) != 0u ? -1.0 : 1.0;
    direction[(axis + 1u) % 3u] = p.x;
    direction[(axis + 2u) % 3u] = p.y;
    const vec3 point = normalize(direction) * distance;
    const vec3 normal = normalize(unpackUnorm4x8(work.surfaces[word + PROBE_PLANE_WORDS]).xyz * 2.0 - 1.0);
    const uint sun = uint(probeShadow(work, 0u, point, normal) * 15.0 + 0.5);
    const uint moon = uint(probeShadow(work, 1u, point, normal) * 15.0 + 0.5);
    work.surfaces[word] = (work.surfaces[word] & 0xFFFFFFu) | sun << 24 | moon << 28;
}

vec3 groundRadiance();

// rgb: radiance; a: 1 where a surface is seen, 0 for the sky.
vec4 radianceTowards(Atmosphere a, ProbeWorkRef work, uint slot, vec3 direction)
{
    const uint word = probeSurfaceAt(slot, direction);
    const float distance = uintBitsToFloat(work.surfaces[word + 2u * PROBE_PLANE_WORDS]);
    if (distance <= 0.0)
    {
        const vec3 sky = direction.z > 0.0 ? environmentSky(a, direction) : groundRadiance();
        return vec4(sky, 0.0);
    }
    const vec3 base = srgbToLinear(unpackUnorm4x8(work.surfaces[word]).rgb);
    const vec4 packed = unpackUnorm4x8(work.surfaces[word + PROBE_PLANE_WORDS]);
    const vec3 normal = normalize(packed.xyz * 2.0 - 1.0);
    ExposureRef e = ExposureRef(ViewRef(push.view).exposure);
    const uint reaching = work.surfaces[word] >> 24; // shadeSurface()
    const vec2 shadow = vec2(reaching & 15u, reaching >> 4) / 15.0;
    const vec3 lit = base * surfaceIrradiance(ambientIrradiance(normal), normal, shadow) * (1.0 / ATMOSPHERE_PI);
    return vec4(mix(lit, base / max(e.exposure, 1e-20), packed.a), 1.0);
}

// The radiance of the ground where the capture shows none: as the sky's ambient has it
// (asrAtmosphereExposureC.glsl), so a probe seeing nothing lights as the open sky does.
vec3 groundRadiance()
{
    ExposureRef e = ExposureRef(ViewRef(push.view).exposure);
    return (e.skyIrradiance + e.sunLight * max(e.sunDirection.z, 0.0) + e.moonLight * max(e.moonDirection.z, 0.0)) * (BOUNCE_ALBEDO / ATMOSPHERE_PI);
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

shared vec3 sharedSums[64][9];
shared float sharedTotals[64];

// From level 0, whose texels are each surface or sky. The blurred levels mix them, and only
// the surfaces' share is divided: from those, a bright opening in a dark wall came out a
// third too dark. One workgroup shares the texels out.
void harmonics(ProbeWorkRef work, uint slot)
{
    const uint size = PROBE_LEVEL0;
    const uint inner = size - 2u; // without the border
    const uvec2 origin = probeLevelOrigin(slot, 0u);
    const uint thread = gl_LocalInvocationIndex;
    const float surfaceScale = 1.0 / max(ExposureRef(ViewRef(push.view).exposure).ambient[0].w, 1e-3);
    vec3 sums[9];
    for (int b = 0; b < 9; ++b)
    {
        sums[b] = vec3(0.0);
    }
    float total = 0.0;
    for (uint i = thread; i < inner * inner; i += 64u)
    {
        const uvec2 texelAt = uvec2(i % inner, i / inner) + 1u;
        const vec3 d = probeTexelDirection(texelAt, size);
        const float spread = abs(d.x) + abs(d.y) + abs(d.z);
        const float angle = spread * spread * spread; // a texel's solid angle, up to a factor
        const vec4 texel = imageLoad(probeAtlasOut, ivec2(origin + texelAt));
        // Readers scale the ambient by ambient[0].w; surfaces here already hold it.
        const vec3 light = texel.rgb * (texel.a > 0.5 ? surfaceScale : 1.0);
        float basis[9];
        shBasis(d, basis);
        for (int b = 0; b < 9; ++b)
        {
            sums[b] += light * basis[b] * angle;
        }
        total += angle;
    }
    sharedTotals[thread] = total;
    for (int b = 0; b < 9; ++b)
    {
        sharedSums[thread][b] = sums[b];
    }
    barrier();
    if (thread != 0u)
    {
        return;
    }
    for (uint other = 1u; other < 64u; ++other)
    {
        total += sharedTotals[other];
        for (int b = 0; b < 9; ++b)
        {
            sums[b] += sharedSums[other][b];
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
        harmonics(work, slot); // dispatched as one workgroup
        return;
    }
    if (level == PROBE_LEVELS + 1u)
    {
        blurDepths(work, slot, gl_GlobalInvocationID.xy);
        return;
    }
    if (level == PROBE_LEVELS + 2u)
    {
        shadeSurface(work, slot, gl_GlobalInvocationID.xy);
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
