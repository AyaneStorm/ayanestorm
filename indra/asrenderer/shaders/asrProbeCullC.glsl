/**
 * asrProbeCullC.glsl
 * What one probe captures: every static instance's clusters, listed once per cube face they
 * can show on, or per shadow map it can cast in (push.phase PROBE_CULL_SHADOWS). Blended, HUD, skinned and moving content is left out.
 */
#version 460
#extension GL_GOOGLE_include_directive : require
#include "asrSceneCommon.glsl"
#include "asrSceneCounts.glsl"
#include "asrProbes.glsl"
layout(local_size_x = 64) in;

const float SMALLEST = 0.5 / float(PROBE_FACE); // radius over distance: under half a texel

// A cluster drawn on a layer: a cube face or a shadow map.
void append(ProbeWorkRef work, uint id, uint layer, uint clusterId)
{
    const uint at = atomicAdd(work.instanceCount, 1u);
    if (at >= PROBE_LIST)
    {
        atomicAdd(work.instanceCount, TAKE_BACK);
        turnAway(CountsRef(push.output_counts), DROP_PROBE, layer, at, PROBE_LIST, id, clusterId);
        return;
    }
    work.list[at] = uvec2(id | layer << SHADOW_VIEW_SHIFT, clusterId);
}

void main()
{
    ViewRef view = ViewRef(push.view);
    const uint id = gl_GlobalInvocationID.x;
    if (id == 0u) // one thread alone writes it
    {
        // A full cluster's 64 triangles; the vertex shader drops those past its own.
        ProbeWorkRef(ProbesRef(view.probes).work).vertexCount = 192u;
    }
    if (id >= view.instanceEnd)
    {
        return;
    }
    const Instance instance = InstancesRef(push.instances).items[id];
    if (instance.geometry == 0u ||
        (instance.flags & (INSTANCE_SKINNED | INSTANCE_BOUND | INSTANCE_BLENDED | INSTANCE_HUD | INSTANCE_MOVING | INSTANCE_SHADOW_TWIN)) != 0u)
    {
        return;
    }
    ProbesRef probes = ProbesRef(view.probes);
    ProbeWorkRef work = ProbeWorkRef(probes.work);
    GeometriesRef geometries = GeometriesRef(push.geometries);
    Geometry geometry = geometries.items[instance.geometry];
    const float scale = sqrt(dot(instance.rows[0].xyz, instance.rows[0].xyz) + dot(instance.rows[1].xyz, instance.rows[1].xyz) +
                             dot(instance.rows[2].xyz, instance.rows[2].xyz));
    const float radius = geometry.radius * scale;
    const float distance = max(length(vec3(instance.rows[0].w, instance.rows[1].w, instance.rows[2].w) - probes.capture.xyz) - radius, 0.0);
    const bool shadows = push.phase == PROBE_CULL_SHADOWS;
    // Half a texel of the near shadow map; of the far one for casters past the near one's surroundings.
    const float smallestCaster = probeShadowReach(distance > 2.0 * probeShadowReach(0u) ? 1u : 0u) / float(PROBE_SHADOW_SIZE);
    if (shadows ? distance > PROBE_SHADOW_DEPTH || radius < smallestCaster
                : distance > PROBE_FAR || radius < distance * SMALLEST)
    {
        return;
    }
    // The LOD the screen would show four times as far, about a capture texel's size
    // (geometryAtDistance() in asrSceneCullC.glsl), whatever the viewer's LOD factor: only the
    // ground's own size holds that, so there it cancels out.
    const float ratio = 4.0 * distance * (instance.lod.w <= 0.0 ? 1.0 / radius : view.projection.w / instance.lod.w);
    while (geometry.coarser != 0u && (geometry.clusterCount == 0u || ratio > geometry.coarserAt))
    {
        const Geometry coarser = geometries.items[geometry.coarser];
        if (coarser.clusterCount == 0u && geometry.clusterCount != 0u)
        {
            break;
        }
        geometry = coarser;
    }
    const bool oneSided = (instance.flags & INSTANCE_DOUBLE_SIDED) == 0u;
    const vec3 from = cameraInPacked(instance, probes.capture.xyz);
    for (uint i = 0u; i < geometry.clusterCount; ++i)
    {
        const uint clusterId = geometry.firstCluster + i;
        const Cluster cluster = ClustersRef(push.clusters).items[clusterId];
        const vec3 center = transformPoint(instance.rows, cluster.center) - probes.capture.xyz;
        const float r = cluster.radius * scale;
        const float away = length(center);
        if (shadows)
        {
            for (uint map = 0u; map < PROBE_SHADOW_MAPS; ++map)
            {
                const float reach = probeShadowReach(map);
                const vec3 light = probeShadowLight(map);
                const vec3 q = probeShadowPlace(map, light, center);
                // Beside the map, under half a texel, or behind everything it shades.
                if (max(abs(q.x), abs(q.y)) * reach - r > reach || r * float(PROBE_SHADOW_SIZE) < reach ||
                    dot(center, light) + r < -2.0 * reach || light.z < -0.1)
                {
                    continue;
                }
                append(work, id, map, clusterId);
            }
            continue;
        }
        if (r < away * SMALLEST || away - r > PROBE_FAR || (oneSided && facesAway(cluster.cone, cluster.center, cluster.radius, from)))
        {
            continue;
        }
        for (uint face = 0u; face < 6u; ++face)
        {
            const vec3 p = probeFacePlace(face, center);
            if (p.z + r < 0.0 || max(abs(p.x), abs(p.y)) > p.z + r * 1.4143) // the face's four sides are at 45 degrees
            {
                continue;
            }
            append(work, id, face, clusterId);
        }
    }
}
