/**
 * @author chanayane@firestorm
 * A 20 Hz waterline for visible static solids. Clear the destination,
 * stamp triangle intersections, then replace each stamp with aged foam.
 */
#version 460
#extension GL_GOOGLE_include_directive : require
#include "asrSceneCommon.glsl"
#include "asrSceneCounts.glsl"
layout(set = 0, binding = 1) uniform sampler samplers[4];
#include "asrAtmosphere.glsl"
#include "asrWaterShared.glsl"

layout(local_size_x = 8, local_size_y = 8) in;
const float CELL = 0.25;

vec3 impactVertex(Instance inst, Cluster cluster, uint corner)
{
    const uint vertex = clusterVertex(cluster.indices, cluster.triangles, corner);
    return transformPoint(inst.rows, packedPosition(cluster.positions, vertex));
}

// Cross the two edges from the lone vertex on one side of the water.
// Clip to the grid before stepping so a large wall has bounded cost.
void stamp(AtmosphereRef w, SpectrumRef s, vec3 a, vec3 b, vec3 c, float level, uint flags)
{
    a.z -= level;
    b.z -= level;
    c.z -= level;
    const bvec3 above = greaterThan(vec3(a.z, b.z, c.z), vec3(0.0));
    if (all(above) || !any(above))
        return;
    vec3 n = cross(b - a, c - a);
    const float horizontal = length(n.xy);
    // Only a nearly flat face (under ~3 degrees) is passed over. Gentle slopes, a rock's
    // rounded foot, still wash, weaker by the force's steepness term below (was ~16 degrees:
    // a rock's shallow front had no foam while its steep side did; user, 17 Dec 2026).
    if (horizontal < 1e-8 || horizontal < 0.05 * abs(n.z))
        return;
    if ((flags & INSTANCE_FLIPPED) != 0u)
        n = -n;
    float facing = -dot(n.xy / horizontal, w.windRipple.zw);
    if ((flags & INSTANCE_DOUBLE_SIDED) != 0u)
        facing = abs(facing);
    // The short waves arrive from a spread of directions. A face parallel
    // to the main swell still catches those, especially on narrow posts.
    const float force = (0.12 + 0.88 * smoothstep(-0.8, 0.9, facing)) * horizontal / length(n);

    const vec3 v = above.y == above.z ? a : (above.x == above.z ? b : c);
    const vec3 u = above.y == above.z ? b : a;
    const vec3 t = above.x == above.y ? b : c;
    const vec2 p = mix(v.xy, u.xy, v.z / (v.z - u.z)) / CELL - w.impactCells.xy;
    const vec2 q = mix(v.xy, t.xy, v.z / (v.z - t.z)) / CELL - w.impactCells.xy;
    const vec2 delta = q - p;
    const vec2 inv = 1.0 / mix(delta, vec2(1e-7), lessThan(abs(delta), vec2(1e-7)));
    const vec2 lo = (-128.0 - p) * inv;
    const vec2 hi = (128.0 - p) * inv;
    const vec2 nearT = min(lo, hi), farT = max(lo, hi);
    const float start = max(0.0, max(nearT.x, nearT.y));
    const float end = min(1.0, min(farT.x, farT.y));
    if (start > end)
        return;
    const int steps = max(1, int(ceil(max(abs(delta.x), abs(delta.y)) * (end - start) * 1.5)));
    for (int j = 0; j <= steps; ++j)
    {
        const ivec2 offset = ivec2(floor(p + mix(start, end, float(j) / float(steps)) * delta));
        if (all(lessThan(uvec2(offset + 128), uvec2(256))))
        {
            const ivec2 cell = ivec2(w.impactCells.xy) + offset;
            // Same result for a subdivided wall and a single large face.
            atomicMax(s.impacts[impactIndex(cell, w.impactLayer)], floatBitsToUint(force));
        }
    }
}

// One row of groups per opaque list, with the late entries after the early ones.
void contacts(ViewRef view, AtmosphereRef w, SpectrumRef s)
{
    const uint list = gl_WorkGroupID.y;
    CountsRef counts = CountsRef(push.output_counts);
    const uint count = counts.early[list].instanceCount + counts.late[list].instanceCount;
    for (uint i = gl_WorkGroupID.x * 64u + gl_LocalInvocationIndex; i < count; i += gl_NumWorkGroups.x * 64u)
    {
        const ListEntry item = ListRef(push.visible).items[view.listBase[list] + i];
        const Instance inst = InstancesRef(push.instances).items[item.instance];
        if ((inst.flags & (INSTANCE_MOVING | INSTANCE_SKINNED | INSTANCE_BOUND | INSTANCE_HUD)) != 0u)
            continue;
        const Cluster cluster = ClustersRef(push.clusters).items[item.cluster];
        const vec3 centre = transformPoint(inst.rows, cluster.center);
        const vec3 extent = cluster.radius * vec3(length(inst.rows[0].xyz), length(inst.rows[1].xyz), length(inst.rows[2].xyz));
        const float level = waterHeightAt(w, centre.xy);
        if (abs(centre.z - level) > extent.z ||
            any(greaterThan(abs(centre.xy - w.impactCells.xy * CELL), extent.xy + 32.0)))
            continue;
        if (MaterialsRef(push.materials).items[inst.material].mapping == MATERIAL_TERRAIN)
            continue;
        for (uint j = 0u; j < cluster.triangles * 3u; j += 3u)
            stamp(w, s, impactVertex(inst, cluster, j), impactVertex(inst, cluster, j + 1u),
                  impactVertex(inst, cluster, j + 2u), level, inst.flags);
    }
}

float history(AtmosphereRef w, SpectrumRef s, ivec2 cell)
{
    if (any(greaterThanEqual(uvec2(cell - ivec2(w.impactCells.zw) + 128), uvec2(256))))
        return 0.0;
    return uintBitsToFloat(s.impacts[impactIndex(cell, 3u - w.impactLayer)]);
}

void main()
{
    ViewRef view = ViewRef(push.view);
    AtmosphereRef w = AtmosphereRef(view.atmosphere);
    SpectrumRef s = SpectrumRef(w.waterSpectrum);
    if (push.phase == 1u)
    {
        contacts(view, w, s);
        return;
    }
    const ivec2 cell = ivec2(w.impactCells.xy) + ivec2(gl_GlobalInvocationID.xy) - 128;
    const uint dst = impactIndex(cell, w.impactLayer);
    if (push.phase == 0u)
    {
        s.impacts[dst] = 0u;
        return;
    }

    // Conservative four-neighbour spread with a small downwind drift.
    // The stencil weights sum to one before decay. Pockets collect wash
    // from several faces, and exposed crests replenish it in pulses.
    const float spread = 0.075;
    const vec2 drift = w.windRipple.zw * (0.009 + 0.024 * w.windStrength);
    const float previous = history(w, s, cell);
    float foam = (1.0 - 4.0 * spread) * previous
               + (spread - drift.x) * history(w, s, cell + ivec2(1, 0))
               + (spread + drift.x) * history(w, s, cell - ivec2(1, 0))
               + (spread - drift.y) * history(w, s, cell + ivec2(0, 1))
               + (spread + drift.y) * history(w, s, cell - ivec2(0, 1));
    foam *= 0.90;
    const float hit = uintBitsToFloat(s.impacts[dst]);
    if (hit > 0.0)
    {
        const vec2 xy = (vec2(cell) + 0.5) * CELL;
        const float crest = smoothstep(-0.005, 0.045, spectrumHeight(w, xy));
        const float energy = (0.16 + 0.74 * w.windStrength) * (0.18 + 0.82 * crest);
        foam += hit * energy * (1.0 - foam);
    }
    // Slow the whole response together so the steady width stays the same.
    s.impacts[dst] = floatBitsToUint(mix(previous, foam, 0.5));
}
