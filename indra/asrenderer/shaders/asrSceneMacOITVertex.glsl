/**
 * asrSceneMacOITVertex.glsl
 * Vertices of Mac OIT's three passes: blended clusters from the cull's blended lists, drawn as
 * the visibility pass draws its own, with what the fragments need to find their colour.
 * Included by asrSceneMacOITV.glsl (keys and tail: alpha only) and asrSceneMacOITLitV.glsl
 * (colour, MACOIT_LIT 1: also the normal and tangent it is lit with).
 */
#include "asrSceneCommon.glsl"

invariant gl_Position; // see scenePosition()

layout(location = 0) out vec2 vary_uv;
layout(location = 1) flat out uint vary_texture;
layout(location = 2) flat out vec4 vary_color;
layout(location = 3) out vec3 vary_normal;   // world
layout(location = 4) out vec3 vary_toCamera; // world, for two-sided faces
layout(location = 5) flat out uint vary_material;
layout(location = 6) out vec2 vary_faceUV;    // before the material's transforms: its other maps take their own
layout(location = 7) out vec4 vary_tangent;   // world; w: the bitangent's sign
layout(location = 9) flat out uint vary_instance; // for shadowFollow()
layout(location = 8) flat out uint vary_rank; // the face's layer rank: coplanar layers keep their order (audit M11)

#if MACOIT_LIT
// As the resolve: the tangent goes with the instance rows, a flipped instance swaps the bitangent.
vec4 tangentOf(Instance instance, vec3 objectTangent, uint tangentWord, float jointSide)
{
    const float handedness = (((tangentWord & 0x10000u) != 0u) != ((instance.flags & INSTANCE_FLIPPED) != 0u) ? -1.0 : 1.0) * jointSide;
    return vec4(dot(instance.rows[0].xyz, objectTangent), dot(instance.rows[1].xyz, objectTangent), dot(instance.rows[2].xyz, objectTangent),
                handedness);
}
#endif

void main()
{
    ViewRef view = ViewRef(push.view);
    const uint entry = view.listBase[push.list] + uint(gl_InstanceIndex);
    const uint triangle = uint(gl_VertexIndex) / 3u;
    const ListEntry visible = ListRef(push.visible).items[entry];
    const Cluster cluster = ClustersRef(push.clusters).items[visible.cluster];
    vary_uv = vec2(0.0);
    vary_texture = 0u;
    vary_color = vec4(0.0);
    vary_normal = vec3(0.0, 0.0, 1.0);
    vary_toCamera = vec3(0.0, 0.0, 1.0);
    vary_material = 0u;
    vary_faceUV = vec2(0.0);
    vary_tangent = vec4(1.0, 0.0, 0.0, 1.0);
    vary_rank = 0u;
    vary_instance = 0u;
    if (triangle >= cluster.triangles)
    {
        gl_Position = vec4(0.0, 0.0, 0.0, 1.0);
        return;
    }

    const Instance instance = InstancesRef(push.instances).items[visible.instance];
    vary_instance = visible.instance;
    uint corner = uint(gl_VertexIndex) % 3u;
    if ((instance.flags & INSTANCE_FLIPPED) != 0u && corner != 0u)
    {
        corner = 3u - corner;
    }
    const uint vertex = clusterVertex(cluster.indices, cluster.triangles, triangle * 3u + corner);
    const vec3 packed = packedPosition(cluster.positions, vertex);
    // The same position and rank as the visibility pass, so coplanar surfaces order the same way.
    gl_Position = scenePosition(view, instance, packed);
    vary_toCamera = view.camera.xyz - transformPoint(instance.rows, packed);

    const Material material = MaterialsRef(push.materials).items[instance.material];
    WordsRef attributes = WordsRef(cluster.attributes);
#if MACOIT_LIT
    // Lit as the resolve lights opaque surfaces: skinned normals turn with the palette.
    vec3 objectNormal = attributeNormal(attributes.words[vertex * 4u]);
    // Only normal maps and bump read the tangent: the rest keep the default above.
    const bool tangentUsed = (material.flags & (MATERIAL_FLAG_NORMAL_MAP | MATERIAL_FLAG_BUMP_BRIGHTNESS | MATERIAL_FLAG_BUMP_DARKNESS)) != 0u;
    if ((instance.flags & INSTANCE_SKINNED) != 0u)
    {
        const Binding binding = BindingsRef(view.skinTables[SKIN_TABLE_BINDINGS]).items[instance.binding];
        objectNormal = skinNormal(view, binding, vertex, objectNormal);
        if (tangentUsed)
        {
            const uint tangentWord = attributes.words[vertex * 4u + 1u];
            const vec4 skinned = skinTangent(view, binding, vertex, attributeNormal(tangentWord));
            vary_tangent = tangentOf(instance, skinned.xyz, tangentWord, skinned.w);
        }
    }
    else if (tangentUsed)
    {
        const uint tangentWord = attributes.words[vertex * 4u + 1u];
        vary_tangent = tangentOf(instance, attributeNormal(tangentWord), tangentWord, 1.0);
    }
    vary_normal = worldNormalOf(instance, objectNormal);
#endif
    vary_material = instance.material;
    vary_rank = (instance.flags >> INSTANCE_RANK_SHIFT) & INSTANCE_RANK_MAX;
    const vec2 faceUV = vertexFaceUV(material, attributes, vertex, packed);
    vary_faceUV = faceUV;
    vary_uv = vec2(dot(material.uvRow0, vec3(faceUV, 1.0)), dot(material.uvRow1, vec3(faceUV, 1.0)));
    vary_texture = material.texture;
    vary_color = material.color;
}
