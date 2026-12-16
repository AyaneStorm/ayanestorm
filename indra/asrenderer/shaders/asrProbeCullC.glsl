/**
 * asrProbeCullC.glsl
 * What one probe captures: every static instance's clusters, listed once per cube face they
 * can show on, or per shadow map it can cast in (push.phase PROBE_CULL_SHADOWS), or for the
 * water's planar reflection (PROBE_CULL_PLANAR). Blended, HUD, skinned and moving content is left out.
 */
#version 460
#extension GL_GOOGLE_include_directive : require
#include "asrSceneCommon.glsl"
#include "asrSceneCounts.glsl"
#include "asrProbes.glsl"
layout(local_size_x = 64) in;

const float SMALLEST = 0.5 / float(PROBE_FACE); // radius over distance: under half a texel

const float CASTER = 0.25;    // metres, a shadow caster's least radius
const float LOD_SCALE = 0.35; // a viewer LOD factor of 3 (lodScale() in asrworld.cpp)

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

// The water's planar reflection: what the main view sees mirrored by the water plane, above
// it, at the LOD the screen would show twice as far (half its texels across).
void planarCull(ViewRef view, ProbesRef probes, ProbeWorkRef work, Instance instance, Geometry geometry, uint id, float scale, float radius)
{
    const float height = probes.gridOrigin.w;
    const vec3 origin = vec3(instance.rows[0].w, instance.rows[1].w, instance.rows[2].w);
    const vec3 mirrored = vec3(origin.xy, 2.0 * height - origin.z);
    if (origin.z + radius < height || !insideView(view, mirrored, radius))
    {
        return;
    }
    GeometriesRef geometries = GeometriesRef(push.geometries);
    const float size = instance.lod.w <= 0.0 ? radius : instance.lod.w;
    const float ratio = 2.0 * max(distance(mirrored, view.camera.xyz) - radius, 0.0) * view.projection.w / size;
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
    const vec3 from = cameraInPacked(instance, planarEye(view, height));
    for (uint i = 0u; i < geometry.clusterCount; ++i)
    {
        const uint clusterId = geometry.firstCluster + i;
        const Cluster cluster = ClustersRef(push.clusters).items[clusterId];
        const vec3 center = transformPoint(instance.rows, cluster.center);
        const float r = cluster.radius * scale;
        if (center.z + r < height || (oneSided && facesAway(cluster.cone, cluster.center, cluster.radius, from)) ||
            !insideFrustum(view, vec3(center.xy, 2.0 * height - center.z), r))
        {
            continue;
        }
        append(work, id, 0u, clusterId);
    }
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
    if (push.phase == PROBE_CULL_PLANAR)
    {
        planarCull(view, probes, work, instance, geometry, id, scale, radius);
        return;
    }
    const float distance = max(length(vec3(instance.rows[0].w, instance.rows[1].w, instance.rows[2].w) - probes.capture.xyz) - radius, 0.0);
    const bool shadows = push.phase == PROBE_CULL_SHADOWS;
    // Under two texels across, or under three of the shadow map.
    if (shadows ? distance > PROBE_SHADOW_DEPTH || radius < CASTER : distance > PROBE_FAR || radius < distance * SMALLEST * 2.0)
    {
        return;
    }
    // The LOD the screen would show four times as far, about a capture texel's size
    // (geometryAtDistance() in asrSceneCullC.glsl), at one LOD factor whatever the viewer's:
    // the ground's own size holds the viewer's, so there it cancels out.
    const bool ground = MaterialsRef(push.materials).items[instance.material].mapping == MATERIAL_TERRAIN;
    const float ratio = 4.0 * distance * (ground ? view.projection.w : LOD_SCALE) / (instance.lod.w <= 0.0 ? radius : instance.lod.w);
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
    // A light set, or lost in the other one, casts nothing: the moon by day.
    ExposureRef e = ExposureRef(view.exposure);
    const float sun = dot(e.sunLight, vec3(1.0));
    const float moon = dot(e.moonLight, vec3(1.0));
    const bool lights[2] = bool[2](sun > moon * 0.02 && probeShadowLight(0u).z > -0.1, moon > sun * 0.02 && probeShadowLight(1u).z > -0.1);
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
                const vec3 light = probeShadowLight(map);
                const vec3 q = probeShadowPlace(light, center);
                // Beside the map, under half a texel, or behind everything it shades.
                if (!lights[map] || max(abs(q.x), abs(q.y)) * PROBE_SHADOW_REACH - r > PROBE_SHADOW_REACH ||
                    r * float(PROBE_SHADOW_SIZE) < PROBE_SHADOW_REACH || dot(center, light) + r < -2.0 * PROBE_SHADOW_REACH)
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
