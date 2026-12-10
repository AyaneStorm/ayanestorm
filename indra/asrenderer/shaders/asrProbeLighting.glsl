/**
 * asrProbeLighting.glsl
 * A surface's ambient and reflections from the probes around it, the sky where none reach.
 * Included by asrSceneLighting.glsl. A pass calls findProbes() before it shades; without it
 * everything comes from the sky.
 */
#include "asrProbes.glsl"
layout(set = 1, binding = 24) uniform texture2D probeAtlas;

const float PROBE_BEHIND_START = 0.5; // metres past what a probe sees that its light starts to fade
const float PROBE_BEHIND_FADE = 2.0;  // and over how many it goes

uint gProbeSlots[4];
float gProbeShares[4];
uint gProbeCount = 0u;
float gProbeSky = 1.0; // the sky's share

// How much of a point, `distance` metres from a probe, it can see: filtered over the four
// capture texels around, as one alone would show its square.
float probeSees(ProbeWorkRef work, uint slot, vec3 d, float distance)
{
    const uint face = probeFaceOf(d);
    const vec3 p = probeFacePlace(face, d);
    const vec2 at = (p.xy / p.z * 0.5 + 0.5) * float(PROBE_FACE) - 0.5;
    const ivec2 low = ivec2(floor(at));
    const vec2 part = at - vec2(low);
    float seen = 0.0;
    for (int i = 0; i < 4; ++i)
    {
        const ivec2 corner = ivec2(i & 1, i >> 1);
        const uvec2 texel = uvec2(clamp(low + corner, ivec2(0), ivec2(int(PROBE_FACE) - 1)));
        const float stored = uintBitsToFloat(work.surfaces[probeSurfaceWord(slot, 2u, face, texel)]);
        const vec2 share = mix(1.0 - part, part, vec2(corner));
        const float open = stored <= 0.0 ? 1.0 : 1.0 - clamp((distance - stored - PROBE_BEHIND_START) / PROBE_BEHIND_FADE, 0.0, 1.0);
        seen += share.x * share.y * open;
    }
    return seen;
}

void findProbes(vec3 point, vec3 normal)
{
    gProbeCount = 0u;
    gProbeSky = 1.0;
    ViewRef view = ViewRef(push.view);
    if (view.probes == 0ul || view.debugView == DEBUG_VIEW_NO_PROBES)
    {
        return;
    }
    ProbesRef probes = ProbesRef(view.probes);
    const ivec3 cell = ivec3(floor((point - probes.gridOrigin.xyz) / PROBE_CELL));
    if (any(lessThan(cell, ivec3(0))) || any(greaterThanEqual(cell, PROBE_GRID)))
    {
        return;
    }
    const uint entry = probes.grid[(cell.z * PROBE_GRID.y + cell.y) * PROBE_GRID.x + cell.x];
    ProbeWorkRef work = ProbeWorkRef(probes.work);
    float total = 0.0;
    for (uint i = 0u; i < 4u; ++i)
    {
        const uint slot = (entry >> (i * 8u)) & 0xFFu;
        if (slot == PROBE_NONE)
        {
            break;
        }
        const vec3 from = point + normal * 0.25 - probes.positions[slot].xyz;
        const float distance = length(from);
        float share = 1.0 - smoothstep(PROBE_RADIUS * 0.6, PROBE_RADIUS, distance);
        if (share > 0.0)
        {
            share *= probeSees(work, slot, from / max(distance, 1e-3), distance);
            gProbeSlots[gProbeCount] = slot;
            gProbeShares[gProbeCount] = share;
            ++gProbeCount;
            total += share;
        }
    }
    const float scale = 1.0 / max(total, 1.0);
    for (uint i = 0u; i < gProbeCount; ++i)
    {
        gProbeShares[i] *= scale;
    }
    gProbeSky = 1.0 - min(total, 1.0);
}

// ambientIrradiance() as the surface receives it.
vec3 probeAmbient(vec3 normal)
{
    vec3 ambient = gProbeSky > 0.0 ? ambientIrradiance(normal) * gProbeSky : vec3(0.0);
    if (gProbeCount > 0u)
    {
        ProbeWorkRef work = ProbeWorkRef(ProbesRef(ViewRef(push.view).probes).work);
        float y[9];
        shBasis(normal, y);
        for (uint i = 0u; i < gProbeCount; ++i)
        {
            vec3 light = vec3(0.0);
            for (uint b = 0u; b < 9u; ++b)
            {
                light += work.harmonics[gProbeSlots[i] * 9u + b].rgb * y[b];
            }
            ambient += max(light, vec3(0.0)) * gProbeShares[i];
        }
    }
    return ambient;
}

// The probes' radiance towards `direction`, `sky` being the sky's.
vec3 probeReflection(vec3 direction, float glossiness, vec3 sky)
{
    vec3 color = sky * gProbeSky;
    if (gProbeCount == 0u)
    {
        return color;
    }
    const float level = clamp((1.0 - glossiness) * float(PROBE_LEVELS - 1u), 0.0, float(PROBE_LEVELS - 1u));
    const uint low = uint(level);
    const float part = level - float(low);
    const vec2 size = vec2(PROBE_TILE * uvec2(PROBE_TILES_ACROSS, PROBE_SLOTS / PROBE_TILES_ACROSS));
    for (uint i = 0u; i < gProbeCount; ++i)
    {
        // Sampler 0 is linear and clamped (UISampler::LinearClamp).
        vec3 light = textureLod(sampler2D(probeAtlas, samplers[0]), probeLevelPlace(gProbeSlots[i], low, direction) / size, 0.0).rgb;
        if (part > 0.0)
        {
            light = mix(light, textureLod(sampler2D(probeAtlas, samplers[0]), probeLevelPlace(gProbeSlots[i], low + 1u, direction) / size, 0.0).rgb, part);
        }
        color += light * (gProbeShares[i] / max(ExposureRef(ViewRef(push.view).exposure).exposure, 1e-20)); // stored exposed
    }
    return color;
}
