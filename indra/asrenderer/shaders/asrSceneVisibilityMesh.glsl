/**
 * asrSceneVisibilityMesh.glsl
 * The visibility and shadow draws as a mesh shader, where the GPU has one: a workgroup is one
 * list entry (one cluster), each of its listed vertices is read and transformed once, and its
 * triangles are given by the cluster's local corners (clusterLocal() in asrSceneCommon.glsl).
 * Same positions, outputs and variants as asrSceneVisibilityVertex.glsl, which GPUs without
 * mesh shaders draw. MASKED and SHADOW come from the build (CMakeLists.txt).
 *
 * The camera's late lists start after the early ones (their firstInstance in GpuSceneCounts):
 * the draw pushes phase 1 for those, 0 for the early ones.
 */
#version 460
#extension GL_EXT_mesh_shader : require
#extension GL_GOOGLE_include_directive : require
#include "asrSceneCommon.glsl"
#include "asrSceneCounts.glsl"

layout(local_size_x = 64) in; // CLUSTER_MAX_VERTICES and CLUSTER_MAX_TRIANGLES
layout(triangles, max_vertices = 64, max_primitives = 64) out;

#ifdef SHADOW
const int SHADOW_CLIP_PLANES = 5; // a local map's frustum sides and near plane
out gl_MeshPerVertexEXT
{
    invariant vec4 gl_Position;
    float gl_ClipDistance[SHADOW_CLIP_PLANES];
} gl_MeshVerticesEXT[];
#else
out gl_MeshPerVertexEXT
{
    invariant vec4 gl_Position; // see scenePosition()
} gl_MeshVerticesEXT[];
layout(location = 0) perprimitiveEXT flat out uint vary_visibility[];
#endif
#ifdef MASKED
layout(location = 1) out vec2 vary_uv[];
layout(location = 2) flat out uint vary_texture[];
layout(location = 3) flat out vec2 vary_alpha[]; // the material's alpha, and its cutoff
#ifdef SHADOW
layout(location = 4) flat out uint vary_layer[]; // the cascade drawn: its share of the texture demand
#endif
#endif

void main()
{
    // The first row is exact. Skip padding in the last row before fetching a list entry.
    const uint list = push.list & 0xFFu;
    const uint part = push.list >> 8;
    const uint inPart = gl_WorkGroupID.y * MESH_ROW + gl_WorkGroupID.x;
    const uint group = part * MESH_PART + inPart; // its place in the list
#ifdef SHADOW
    const uint drawPhase = 2u + push.phase; // static, moving
#else
    const uint drawPhase = push.phase; // early, late
#endif
    if (gl_WorkGroupID.y != 0u && inPart >= CountsRef(push.output_counts).meshDraws[(drawPhase * LISTS + list) * MESH_PARTS + part].entries)
    {
        SetMeshOutputsEXT(0u, 0u);
        return;
    }
    ViewRef view = ViewRef(push.view);
    const uint thread = gl_LocalInvocationIndex;
#ifdef SHADOW
    // Where the layout job placed this list (drawShadow()): static, or moving after the store.
    ShadowViewsRef shadows = ShadowViewsRef(view.shadowViews);
    const uint entry = shadows.listStart[(push.phase != SHADOW_DRAW_STATIC ? LISTS : 0u) + list] + group;
    const ListEntry visible = ListRef(view.shadowLists).items[entry];
    const uint instanceIndex = visible.instance & SHADOW_INSTANCE_MASK;
    const ShadowView shadow = shadows.views[visible.instance >> SHADOW_VIEW_SHIFT];
#else
    const uint first = push.phase != 0u ? CountsRef(push.output_counts).late[list].firstInstance : 0u;
    const uint entry = view.listBase[list] + first + group;
    const ListEntry visible = ListRef(push.visible).items[entry];
    const uint instanceIndex = visible.instance;
#endif
    const Cluster cluster = ClustersRef(push.clusters).items[visible.cluster];
    const uint listed = clusterVertexCount(cluster.indices, cluster.triangles);
    SetMeshOutputsEXT(listed, cluster.triangles);
    const Instance instance = InstancesRef(push.instances).items[instanceIndex];

    if (thread < listed)
    {
        const uint vertex = clusterListed(cluster.indices, cluster.triangles, thread);
        const vec3 packed = terrainMorphed(cluster.positions, vertex, packedPosition(cluster.positions, vertex), view, instance);
#ifdef SHADOW
        vec4 position = shadowPosition(view, shadow.viewProjection, instance, packed);
        for (int i = 0; i < SHADOW_CLIP_PLANES; ++i)
        {
            gl_MeshVerticesEXT[thread].gl_ClipDistance[i] = 1.0;
        }
        if (shadow.rect[2] != 0u)
        {
            // A local map: clipped to its frustum's sides and its near plane, then moved into
            // its square of the layer (see asrSceneVisibilityVertex.glsl).
            const vec4 clip = position;
            gl_MeshVerticesEXT[thread].gl_ClipDistance[0] = clip.w - clip.x;
            gl_MeshVerticesEXT[thread].gl_ClipDistance[1] = clip.w + clip.x;
            gl_MeshVerticesEXT[thread].gl_ClipDistance[2] = clip.w - clip.y;
            gl_MeshVerticesEXT[thread].gl_ClipDistance[3] = clip.w + clip.y;
            gl_MeshVerticesEXT[thread].gl_ClipDistance[4] = clip.w - clip.z;
            const float layer = view.shadowResolution;
            const float share = float(shadow.rect[2]) / layer;
            const vec2 centre = (2.0 * vec2(shadow.rect[0], shadow.rect[1]) + float(shadow.rect[2])) / layer - 1.0;
            position.xy = clip.xy * share + centre * clip.w;
        }
        gl_MeshVerticesEXT[thread].gl_Position = position;
#else
        gl_MeshVerticesEXT[thread].gl_Position = scenePosition(view, instance, packed);
#endif

#ifdef MASKED
        const Material material = MaterialsRef(push.materials).items[instance.material];
        WordsRef attributes = WordsRef(cluster.attributes);
        const vec3 faceUV = vec3(vertexFaceUV(material, attributes, vertex, packed), 1.0);
        vary_uv[thread] = vec2(dot(material.uvRow0, faceUV), dot(material.uvRow1, faceUV));
        vary_texture[thread] = material.texture;
        vec2 alpha = vec2(material.color.a, material.alphaCutoff);
#ifdef SHADOW
        vary_layer[thread] = shadow.layer;
        if ((instance.flags & INSTANCE_BLENDED) != 0u)
        {
            // asrShadowAlpha.glsl: a fullbright face's colour alpha does not thin its shadow.
            alpha.x = (material.flags & MATERIAL_FLAG_FULLBRIGHT) != 0u ? 1.0 : alpha.x;
            alpha.y = -1.0; // blended: no cutoff
        }
        else
        {
            // Masked, as asrSceneMaskedF.glsl shows it.
            alpha = vec2(1.0, material.alphaCutoff / max(material.color.a, 1e-6));
        }
#endif
        vary_alpha[thread] = alpha;
#endif
    }

    if (thread < cluster.triangles)
    {
        const uint at = thread * 3u;
        uvec3 corners = uvec3(clusterLocal(cluster.indices, at), clusterLocal(cluster.indices, at + 1u), clusterLocal(cluster.indices, at + 2u));
        if ((instance.flags & INSTANCE_FLIPPED) != 0u)
        {
            corners = corners.xzy; // as the vertex path's corner 3 - c
        }
        gl_PrimitiveTriangleIndicesEXT[thread] = corners;
#ifdef SHADOW
        gl_MeshPrimitivesEXT[thread].gl_Layer = int(shadow.layer);
#else
        vary_visibility[thread] = (entry << 6) | thread;
#endif
    }
}
