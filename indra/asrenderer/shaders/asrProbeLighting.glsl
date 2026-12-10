/**
 * asrProbeLighting.glsl
 * A surface's ambient and reflections from the probes around it, the sky where none reach.
 * Included by asrSceneLighting.glsl. A pass calls findProbes() before it shades; without it
 * everything comes from the sky.
 */
#include "asrProbes.glsl"
layout(set = 1, binding = 24) uniform texture2D probeAtlas;

const float PROBE_BEHIND_START = 0.3; // metres past what a probe sees that its light starts to fade

const float PROBE_FULL = 0.1; // the cells' blend weight from which probes replace the sky wholly

uint gProbeSlots[8];
float gProbeShares[8];
uint gProbeCount = 0u;
float gProbeSky = 1.0; // the sky's share

// How much of a point, `distance` metres from a probe, it can see, from the blurred distances
// around that direction and their spread (Chebyshev's bound, as in dynamic diffuse global
// illumination, Majercik 2019): a wall hides what is behind it, a post or a chair barely does.
// With sharp distances everything near a probe cast streaks on the ground.
float probeSees(ProbeWorkRef work, uint slot, vec3 d, float distance)
{
    const vec2 at = 1.0 + (probeOctahedral(d) * 0.5 + 0.5) * float(PROBE_DEPTH - 2u) - 0.5;
    const uvec2 low = uvec2(floor(at));
    const vec2 part = at - vec2(low);
    const uint first = slot * PROBE_DEPTH * PROBE_DEPTH + low.y * PROBE_DEPTH + low.x;
    const vec2 moments = mix(mix(work.depths[first], work.depths[first + 1u], part.x),
                             mix(work.depths[first + PROBE_DEPTH], work.depths[first + PROBE_DEPTH + 1u], part.x), part.y);
    const float past = min(distance, PROBE_DEPTH_FAR) - moments.x - PROBE_BEHIND_START;
    if (past <= 0.0)
    {
        return 1.0;
    }
    const float spread = max(moments.y - moments.x * moments.x, 0.0);
    const float open = spread / (spread + past * past);
    return open * open * open;
}

// `normal`: the surface's own, before maps.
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
    // Blended between the eight cells around, by the distance to their middles, so nothing
    // jumps where a cell ends.
    const vec3 place = (point - probes.gridOrigin.xyz) / PROBE_CELL - 0.5;
    const ivec3 low = ivec3(floor(place));
    const vec3 part = place - vec3(low);
    ProbeWorkRef work = ProbeWorkRef(probes.work);
    float total = 0.0;
    for (int i = 0; i < 8; ++i)
    {
        const ivec3 corner = ivec3(i & 1, (i >> 1) & 1, i >> 2);
        const ivec3 cell = low + corner;
        if (any(lessThan(cell, ivec3(0))) || any(greaterThanEqual(cell, PROBE_GRID)))
        {
            continue;
        }
        const uint slot = probes.grid[(cell.z * PROBE_GRID.y + cell.y) * PROBE_GRID.x + cell.x];
        const vec3 shares = mix(1.0 - part, part, vec3(corner));
        float share = shares.x * shares.y * shares.z;
        if (slot != PROBE_NONE && share > 0.0)
        {
            const vec3 from = point + normal * 0.25 - probes.positions[slot].xyz;
            const float distance = length(from);
            // A probe behind the surface (under a floor, inside a wall) sees its other side.
            // Gradual over every angle: a narrow change drew edges between the probes' colors
            // across faces (viewer, 10 December 2026).
            const vec3 d = from / max(distance, 1e-3);
            const float facing = max(0.5 - 0.5 * dot(normal, d), 0.0);
            share *= facing * facing;
            if (share <= 0.0)
            {
                continue;
            }
            share *= probeSees(work, slot, d, distance);
            gProbeSlots[gProbeCount] = slot;
            gProbeShares[gProbeCount] = share;
            ++gProbeCount;
            total += share;
        }
    }
    const float scale = 1.0 / max(total, PROBE_FULL);
    for (uint i = 0u; i < gProbeCount; ++i)
    {
        gProbeShares[i] *= scale;
    }
    gProbeSky = 1.0 - min(total / PROBE_FULL, 1.0);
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
            // Stored exposed: a probe not lit again yet when the exposure jumps (the sun moved
            // by hand) keeps its brightness on screen, where its old light would flash.
            ambient += max(light, vec3(0.0)) * (gProbeShares[i] / max(ExposureRef(ViewRef(push.view).exposure).exposure, 1e-20));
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
