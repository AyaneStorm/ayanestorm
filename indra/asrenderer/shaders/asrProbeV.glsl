/**
 * asrProbeV.glsl
 * A probe's capture: asrProbeCullC.glsl's clusters, each entry on its cube face's layer. Or
 * its shadow maps (push.phase PROBE_CULL_SHADOWS), a layer each. Or the water's planar
 * reflection (PROBE_CULL_PLANAR), one layer.
 */
#version 460
#extension GL_GOOGLE_include_directive : require
#extension GL_ARB_shader_viewport_layer_array : require
#include "asrSceneCommon.glsl"
#include "asrProbes.glsl"

layout(location = 0) out vec2 vary_uv;
layout(location = 1) out vec3 vary_normal;
layout(location = 2) out vec3 vary_fromProbe;
layout(location = 3) flat out uint vary_material;
layout(location = 4) out vec2 vary_region; // terrain: region metres
layout(location = 5) flat out uint vary_masked;
layout(location = 6) out float vary_above; // planar reflection: metres above the water

void main()
{
    ProbesRef probes = ProbesRef(ViewRef(push.view).probes);
    ProbeWorkRef work = ProbeWorkRef(probes.work);
    const uvec2 entry = work.list[uint(gl_InstanceIndex)];
    const uint face = entry.x >> SHADOW_VIEW_SHIFT;
    const Instance instance = InstancesRef(push.instances).items[entry.x & SHADOW_INSTANCE_MASK];
    const Cluster cluster = ClustersRef(push.clusters).items[entry.y];
    const uint triangle = uint(gl_VertexIndex) / 3u;
    gl_Layer = int(face);
    vary_uv = vec2(0.0);
    vary_normal = vec3(0.0, 0.0, 1.0);
    vary_fromProbe = vec3(1.0);
    vary_material = instance.material;
    vary_masked = (instance.flags & INSTANCE_MASKED) != 0u ? 1u : 0u; // only masked faces test alpha, as on screen
    vary_region = vec2(0.0);
    vary_above = 1.0;
    if (triangle >= cluster.triangles)
    {
        gl_Position = vec4(0.0, 0.0, 0.0, 1.0);
        return;
    }
    const uint vertex = clusterVertex(cluster.indices, cluster.triangles, uint(gl_VertexIndex));
    const vec3 packed = packedPosition(cluster.positions, vertex);
    const bool planar = push.phase == PROBE_CULL_PLANAR;
    const float height = probes.gridOrigin.w;
    ViewRef view = ViewRef(push.view);
    const vec3 eye = planar ? planarEye(view, height) : probes.capture.xyz;
    const vec3 world = transformPoint(instance.rows, packed);
    vary_fromProbe = world - eye;
    const bool shadows = push.phase == PROBE_CULL_SHADOWS; // cast from both sides
    if (!shadows && (instance.flags & INSTANCE_DOUBLE_SIDED) == 0u)
    {
        // The back of a one-sided face is not there, as on screen. Told here from the corners:
        // half the cube's faces are mirrored, so the winding on them says nothing.
        vec3 corners[3];
        for (uint i = 0u; i < 3u; ++i)
        {
            const uint corner = clusterVertex(cluster.indices, cluster.triangles, triangle * 3u + i);
            corners[i] = transformPoint(instance.rows, packedPosition(cluster.positions, corner)) - eye;
        }
        const float turned = (instance.flags & INSTANCE_FLIPPED) != 0u ? -1.0 : 1.0; // a mirrored instance
        if (turned * dot(cross(corners[1] - corners[0], corners[2] - corners[0]), corners[0]) >= 0.0)
        {
            gl_Position = vec4(0.0, 0.0, 0.0, 1.0);
            return;
        }
    }
    if (shadows)
    {
        gl_Position = vec4(probeShadowPlace(probeShadowLight(face), vary_fromProbe), 1.0);
    }
    else if (planar)
    {
        // The point mirrored by the water, seen by the main view: it lands where the water
        // showing it is. What is under the water is cut by the fragment.
        const vec3 relative = vec3(world.xy - view.camera.xy, 2.0 * height - world.z - view.camera.z);
        gl_Position = view.viewProjection * vec4(relative, 0.0) + view.viewProjection * vec4(view.camera.xyz, 1.0);
        vary_above = world.z - height;
    }
    else
    {
        const vec3 p = probeFacePlace(face, vary_fromProbe);
        gl_Position = vec4(p.xy, probes.capture.w, p.z); // reversed depth, as every scene pass
    }

    const Material material = MaterialsRef(push.materials).items[instance.material];
    WordsRef attributes = WordsRef(cluster.attributes);
    vary_normal = worldNormalOf(instance, attributeNormal(attributes.words[vertex * 4u]));
    const vec2 faceUV = vertexFaceUV(material, attributes, vertex, packed);
    if (material.mapping == MATERIAL_TERRAIN)
    {
        vary_uv = faceUV;
        vary_region = (packed * material.planarScale + material.planarOffset).xy;
    }
    else
    {
        vary_uv = vec2(dot(material.uvRow0, vec3(faceUV, 1.0)), dot(material.uvRow1, vec3(faceUV, 1.0)));
    }
}
