/**
 * asrProbeCullC.glsl
 * What one probe captures: every static instance's clusters, listed once per cube face they
 * can show on. Blended, HUD, skinned and moving content is left out.
 */
#version 460
#extension GL_GOOGLE_include_directive : require
#include "asrSceneCommon.glsl"
#include "asrProbes.glsl"
layout(local_size_x = 64) in;

const float SMALLEST = 0.5 / float(PROBE_FACE); // radius over distance: under half a texel

void main()
{
    ViewRef view = ViewRef(push.view);
    const uint id = gl_GlobalInvocationID.x;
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
    if (distance > PROBE_FAR || radius < distance * SMALLEST)
    {
        return;
    }
    // The LOD the screen would show four times as far, about a capture texel's size
    // (geometryAtDistance() in asrSceneCullC.glsl).
    const float ratio = 4.0 * distance * view.projection.w / (instance.lod.w <= 0.0 ? radius : instance.lod.w);
    while (geometry.coarser != 0u && (geometry.clusterCount == 0u || ratio > geometry.coarserAt))
    {
        const Geometry coarser = geometries.items[geometry.coarser];
        if (coarser.clusterCount == 0u && geometry.clusterCount != 0u)
        {
            break;
        }
        geometry = coarser;
    }
    for (uint i = 0u; i < geometry.clusterCount; ++i)
    {
        const uint clusterId = geometry.firstCluster + i;
        const Cluster cluster = ClustersRef(push.clusters).items[clusterId];
        const vec3 center = transformPoint(instance.rows, cluster.center) - probes.capture.xyz;
        const float r = cluster.radius * scale;
        const float away = length(center);
        if (r < away * SMALLEST || away - r > PROBE_FAR)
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
            const uint at = atomicAdd(work.instanceCount, 1u);
            if (at >= PROBE_LIST)
            {
                atomicAdd(work.instanceCount, 0xFFFFFFFFu);
                return;
            }
            work.vertexCount = 192u; // a full cluster's 64 triangles; the vertex shader drops those past its own
            work.list[at] = uvec2(id | face << SHADOW_VIEW_SHIFT, clusterId);
        }
    }
}
