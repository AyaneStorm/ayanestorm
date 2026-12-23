/**
 * asrProbeLighting.glsl
 * A surface's ambient and reflections from the probes around it, the sky where none reach.
 * Included by asrSceneLighting.glsl. A pass calls findProbes() before it shades; without it
 * everything comes from the sky.
 */
#include "asrProbes.glsl"
layout(set = 1, binding = 24) uniform texture2D probeAtlas;

const float PROBE_BEHIND_START = 0.3; // metres past what a probe sees that its light starts to fade

// Reflections: the cells' blend weight from which probes replace the sky wholly. Low, so that
// metal indoors does not show the sky through the walls.
const float PROBE_FULL = 0.1;
// Ambient: the probes' part of the weight of all the cells blended, those without a probe counting
// as open sky, from which they replace the sky wholly; and the least that weight counts for.
const float PROBE_COVER = 0.5;
const float PROBE_COVER_LEAST = 0.2;

const uint PROBE_MANUAL_MOST = 4u; // manual probes at a point

uint gProbeSlots[4u + PROBE_MANUAL_MOST]; // manual ones first
float gProbeShares[4u + PROBE_MANUAL_MOST]; // of the reflections
float gProbeAmbientShares[4u + PROBE_MANUAL_MOST];
uint gProbeCount = 0u;
uint gProbeManual = 0u; // how many are manual
vec3 gProbePoint;
float gProbeSky = 1.0; // the sky's share of the reflections
float gProbeSkyAmbient = 1.0; // and of the ambient
bool gProbeInBox = false; // in a manual box, whose walls keep the sky out
float gAmbientOcclusion = 1.0; // the ambient's share reaching the point past what is near it: set by the resolve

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

// The manual probes whose volumes hold a point. Returns their share of its light: all of it in
// a box, with a sharp edge as in OpenGL, since creators fit boxes to walls; less towards a
// sphere's edge.
float findManualProbes(ProbesRef probes, vec3 point)
{
    const ivec3 cell = ivec3(floor((point - probes.gridOrigin.xyz) / PROBE_CELL));
    if (any(lessThan(cell, ivec3(0))) || any(greaterThanEqual(cell, PROBE_GRID)))
    {
        return 0.0;
    }
    uvec2 left = probes.manual[(cell.z * PROBE_GRID.y + cell.y) * PROBE_GRID.x + cell.x];
    float total = 0.0;
    float cover = 0.0;
    uint boxes = 0u; // a bit per entry taken that is a box
    while ((left.x | left.y) != 0u)
    {
        const uint word = left.x != 0u ? 0u : 1u;
        const uint slot = word * 32u + uint(findLSB(left[word]));
        left[word] &= left[word] - 1u;
        const vec4 at = vec4(point, 1.0);
        const vec3 q = vec3(dot(probes.volumes[slot * 4u], at), dot(probes.volumes[slot * 4u + 1u], at), dot(probes.volumes[slot * 4u + 2u], at));
        const vec4 kind = probes.volumes[slot * 4u + 3u];
        const bool full = gProbeCount == PROBE_MANUAL_MOST;
        if (full && (kind.x != PROBE_BOX || bitCount(boxes) == int(PROBE_MANUAL_MOST)))
        {
            continue; // past the most, only a box still counts, in a sphere's place
        }
        float share;
        if (kind.x == PROBE_BOX)
        {
            const float inner = 1.0 - max(max(abs(q.x), abs(q.y)), abs(q.z));
            if (inner <= 0.0)
            {
                continue;
            }
            share = max(inner, 0.001);
            cover = 1.0;
        }
        else
        {
            const float d = length(q);
            if (d >= 1.0)
            {
                continue;
            }
            share = min(2.0 - 2.0 * d, 1.0) / max(d * kind.z, 0.001);
            cover += share * max(kind.z, 1.0) * 4.0;
        }
        uint entry = gProbeCount;
        if (full)
        {
            entry = uint(findLSB(~boxes));
            total -= gProbeShares[entry];
        }
        else
        {
            ++gProbeCount;
        }
        boxes |= kind.x == PROBE_BOX ? 1u << entry : 0u;
        gProbeSlots[entry] = slot;
        gProbeShares[entry] = share;
        gProbeAmbientShares[entry] = kind.y;
        total += share;
    }
    gProbeInBox = boxes != 0u;
    cover = min(cover, 1.0);
    for (uint i = 0u; i < gProbeCount; ++i)
    {
        gProbeShares[i] *= cover / max(total, 1e-6);
        gProbeAmbientShares[i] *= gProbeShares[i];
    }
    gProbeManual = gProbeCount;
    return cover;
}

// `normal`: the surface's own, before maps.
void findProbes(vec3 point, vec3 normal)
{
    gProbeCount = 0u;
    gProbeManual = 0u;
    gProbeInBox = false;
    gProbePoint = point;
    gProbeSky = 1.0;
    gProbeSkyAmbient = 1.0;
    ViewRef view = ViewRef(push.view);
    if (view.probes == 0ul || view.debugView == DEBUG_VIEW_NO_PROBES)
    {
        return;
    }
    ProbesRef probes = ProbesRef(view.probes);
    const float automatic = 1.0 - findManualProbes(probes, point + normal * 0.1);
    if (automatic <= 0.0)
    {
        gProbeSky = 0.0;
        gProbeSkyAmbient = 0.0;
        return;
    }
    // Blended between four of the eight cells around, the corners of the tetrahedron the point
    // is in: from the low corner to the high one, along the axes by how far along them the
    // point is. Nothing jumps where a cell ends, and it costs half of all eight.
    const vec3 place = (point - probes.gridOrigin.xyz) / PROBE_CELL - 0.5;
    const ivec3 low = ivec3(floor(place));
    const vec3 part = place - vec3(low);
    const uint most = part.x >= part.y && part.x >= part.z ? 0u : part.y >= part.z ? 1u : 2u;
    const uint least = part.z <= part.x && part.z <= part.y ? 2u : part.y <= part.x ? 1u : 0u;
    // All equal: most is 0 and least 2. Otherwise they differ, and the third axis is left.
    const uint middle = 3u - most - least;
    const vec4 cornerShares = vec4(1.0 - part[most], part[most] - part[middle], part[middle] - part[least], part[least]);
    ivec3 corner = ivec3(0);
    ProbeWorkRef work = ProbeWorkRef(probes.work);
    float total = 0.0; // the probes' weight
    float whole = 0.0; // every cell's, had it a probe seeing the point
    for (int i = 0; i < 4; ++i)
    {
        if (i > 0)
        {
            corner[i == 1 ? most : i == 2 ? middle : least] = 1;
        }
        const ivec3 cell = low + corner;
        float share = cornerShares[i];
        if (share <= 0.0)
        {
            continue;
        }
        const bool inside = all(greaterThanEqual(cell, ivec3(0))) && all(lessThan(cell, PROBE_GRID));
        const uint slot = inside ? probes.grid[(cell.z * PROBE_GRID.y + cell.y) * PROBE_GRID.x + cell.x] : PROBE_NONE;
        // A cell without a probe counts from its middle.
        const vec3 stands = slot != PROBE_NONE ? probes.positions[slot].xyz : probes.gridOrigin.xyz + (vec3(cell) + 0.5) * PROBE_CELL;
        const vec3 from = point + normal * 0.25 - stands;
        const float distance = length(from);
        // A probe behind the surface (under a floor, inside a wall) sees its other side.
        // Gradual over every angle: a narrow change drew edges between the probes' colors
        // across faces (viewer, 10 December 2026).
        const vec3 d = from / max(distance, 1e-3);
        const float facing = max(0.5 - 0.5 * dot(normal, d), 0.0);
        share *= facing * facing;
        whole += share;
        if (slot == PROBE_NONE || share <= 0.0)
        {
            continue;
        }
        share *= probeSees(work, slot, d, distance);
        gProbeSlots[gProbeCount] = slot;
        gProbeShares[gProbeCount] = share;
        ++gProbeCount;
        total += share;
    }
    const float scale = automatic / max(total, PROBE_FULL);
    const float cover = min(total / (PROBE_COVER * max(whole, PROBE_COVER_LEAST)), 1.0);
    const float ambientScale = automatic * cover / max(total, 1e-6);
    for (uint i = gProbeManual; i < gProbeCount; ++i)
    {
        gProbeAmbientShares[i] = gProbeShares[i] * ambientScale;
        gProbeShares[i] *= scale;
    }
    gProbeSky = automatic * (1.0 - min(total / PROBE_FULL, 1.0));
    gProbeSkyAmbient = automatic * (1.0 - cover);
}

// A direction's as seen from the middle of a manual probe whose surroundings stand on its
// volume's edge (parallax correction).
vec3 probeParallax(ProbesRef probes, uint slot, vec3 direction)
{
    vec3 q, ray; // in the volume's own space
    for (uint i = 0u; i < 3u; ++i)
    {
        const vec4 row = probes.volumes[slot * 4u + i];
        q[i] = dot(row, vec4(gProbePoint, 1.0));
        ray[i] = dot(row.xyz, direction);
    }
    float along;
    if (probes.volumes[slot * 4u + 3u].x == PROBE_BOX)
    {
        const vec3 steep = max(abs(ray), vec3(1e-6));
        const vec3 sides = (1.0 - q * sign(ray)) / steep;
        along = min(min(sides.x, sides.y), sides.z);
    }
    else
    {
        const float a = max(dot(ray, ray), 1e-9);
        const float b = dot(q, ray);
        along = (sqrt(max(b * b - a * (dot(q, q) - 1.0), 0.0)) - b) / a;
    }
    return gProbePoint + direction * max(along, 0.01) - probes.positions[slot].xyz;
}

// ambientIrradiance() as the surface receives it.
vec3 probeAmbient(vec3 normal)
{
    ViewRef view = ViewRef(push.view);
    const vec3 sky = ambientIrradiance(normal);
    if (gProbeCount == 0u || view.debugView == DEBUG_VIEW_NO_PROBE_AMBIENT)
    {
        gSkyOpenness = gAmbientOcclusion;
        return sky * gAmbientOcclusion;
    }
    ExposureRef e= ExposureRef(view.exposure);
    ProbeWorkRef work = ProbeWorkRef(ProbesRef(view.probes).work);
    float y[9];
    shBasis(normal, y);
    vec3 ambient = vec3(0.0);
    for (uint i = 0u; i < gProbeCount; ++i)
    {
        vec3 light = vec3(0.0);
        for (uint b = 0u; b < 9u; ++b)
        {
            const uvec2 packed = work.harmonics[gProbeSlots[i] * 9u + b];
            light += vec3(unpackHalf2x16(packed.x), unpackHalf2x16(packed.y).x) * y[b];
        }
        ambient += max(light, vec3(0.0)) * gProbeAmbientShares[i];
    }
    // Stored exposed: a probe not lit again yet when the exposure jumps (the sun moved
    // by hand) keeps its brightness on screen, where its old light would flash.
    ambient = sky * gProbeSkyAmbient + ambient / max(e.exposure, 1e-20);
    // Where that is darker than the open sky, a share of the sky's is kept: ASRendererProbeAmbient.
    // Not in a box: its creator placed it to say what light the room has.
    if (!gProbeInBox)
    {
        ambient = max(ambient, mix(ambient, sky, e.ambient[1].w));
    }
    const vec3 luminance = vec3(0.2126, 0.7152, 0.0722);
    gSkyOpenness = min(dot(ambient, luminance) / max(dot(sky, luminance), 1e-20), 1.0) * gAmbientOcclusion;
    return ambient * gAmbientOcclusion;
}

// The probes' radiance towards `direction`, `sky` being the sky's.
vec3 probeReflection(vec3 direction, float glossiness, vec3 sky)
{
    if (gProbeCount == 0u || ViewRef(push.view).debugView == DEBUG_VIEW_NO_PROBE_REFLECTION)
    {
        return sky;
    }
    vec3 color = sky * gProbeSky;
    const float level = clamp((1.0 - glossiness) * float(PROBE_LEVELS - 1u), 0.0, float(PROBE_LEVELS - 1u));
    const uint low = uint(level);
    const float part = level - float(low);
    const vec2 size = vec2(PROBE_TILE * uvec2(PROBE_TILES_ACROSS, PROBE_SLOTS / PROBE_TILES_ACROSS));
    for (uint i = 0u; i < gProbeCount; ++i)
    {
        const vec3 towards = i < gProbeManual ? probeParallax(ProbesRef(ViewRef(push.view).probes), gProbeSlots[i], direction) : direction;
        // Sampler 0 is linear and clamped (UISampler::LinearClamp).
        vec3 light = textureLod(sampler2D(probeAtlas, samplers[0]), probeLevelPlace(gProbeSlots[i], low, towards) / size, 0.0).rgb;
        if (part > 0.0)
        {
            light = mix(light, textureLod(sampler2D(probeAtlas, samplers[0]), probeLevelPlace(gProbeSlots[i], low + 1u, towards) / size, 0.0).rgb, part);
        }
        color += light * (gProbeShares[i] / max(ExposureRef(ViewRef(push.view).exposure).exposure, 1e-20)); // stored exposed
    }
    return color;
}
