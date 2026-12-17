/**
 * asrSceneVisibilityVertex.glsl
 * Vertices of the visibility pass. An instance of the draw is one visible cluster, and
 * vertices are read from memory, so one draw covers everything in a list. A cluster
 * smaller than its list's size collapses its spare triangles to a point. Masked surfaces
 * define MASKED, and also pass on what their fragments need to find holes.
 *
 * SHADOW: the shadow draw. An entry of a shadow list is one cluster in one shadow view, its
 * view above SHADOW_VIEW_SHIFT, and the vertex goes to that view's layer, so one draw fills
 * every cascade. Nothing but depth is written.
 */
#extension GL_GOOGLE_include_directive : require
#ifdef SHADOW
#extension GL_ARB_shader_viewport_layer_array : require
#endif
#include "asrSceneCommon.glsl"

invariant gl_Position; // see scenePosition()

#ifndef SHADOW
layout(location = 0) flat out uint vary_visibility;
#else
const int SHADOW_CLIP_PLANES = 5; // a local map's frustum sides and near plane
out float gl_ClipDistance[SHADOW_CLIP_PLANES];
#endif
#ifdef MASKED
layout(location = 1) out vec2 vary_uv;
layout(location = 2) flat out uint vary_texture;
layout(location = 3) flat out vec2 vary_alpha; // the material's alpha, and its cutoff
#ifdef SHADOW
layout(location = 4) flat out uint vary_layer; // the cascade drawn: its share of the texture demand
#endif
#endif

void main()
{
    ViewRef view = ViewRef(push.view);
    const uint triangle = uint(gl_VertexIndex) / 3u;
#ifdef SHADOW
    // Where the layout job placed this list (drawShadow()): static, or moving after the store.
    ShadowViewsRef shadows =ShadowViewsRef(view.shadowViews);
    const uint entry = shadows.listStart[(push.phase != SHADOW_DRAW_STATIC ? LISTS : 0u) + push.list] + uint(gl_InstanceIndex);
    const ListEntry visible = ListRef(view.shadowLists).items[entry];
    const uint instanceIndex = visible.instance & SHADOW_INSTANCE_MASK;
    const ShadowView shadow = shadows.views[visible.instance >> SHADOW_VIEW_SHIFT];
    gl_Layer = int(shadow.layer);
    for (int i = 0; i < SHADOW_CLIP_PLANES; ++i)
    {
        gl_ClipDistance[i] = 1.0;
    }
#else
    const uint entry = view.listBase[push.list] + uint(gl_InstanceIndex);
    const ListEntry visible = ListRef(push.visible).items[entry];
    const uint instanceIndex = visible.instance;
    vary_visibility = (entry << 6) | triangle;
#endif
    const Cluster cluster = ClustersRef(push.clusters).items[visible.cluster];
#ifdef MASKED
    vary_uv = vec2(0.0);
    vary_texture = 0u;
    vary_alpha = vec2(0.0);
#ifdef SHADOW
    vary_layer = shadow.layer;
#endif
#endif
    if (triangle >= cluster.triangles)
    {
        gl_Position = vec4(0.0, 0.0, 0.0, 1.0);
        return;
    }

    const Instance instance = InstancesRef(push.instances).items[instanceIndex];
    uint corner = uint(gl_VertexIndex) % 3u;
    if ((instance.flags & INSTANCE_FLIPPED) != 0u && corner != 0u)
    {
        corner = 3u - corner;
    }
    const uint vertex = clusterIndex(cluster.indices, triangle * 3u + corner);
    const vec3 packed = terrainMorphed(cluster.positions, vertex, packedPosition(cluster.positions, vertex), view, instance);
#ifdef SHADOW
    gl_Position = shadowPosition(view, shadow.viewProjection, instance, packed);
    if (shadow.rect[2] != 0u)
    {
        // A local map: clipped to its frustum's sides and its near plane (depth clamp would
        // flatten what lies between the light and that plane, the light's own prim, onto it),
        // then moved into its square of the layer.
        const vec4 clip = gl_Position;
        gl_ClipDistance[0] = clip.w - clip.x;
        gl_ClipDistance[1] = clip.w + clip.x;
        gl_ClipDistance[2] = clip.w - clip.y;
        gl_ClipDistance[3] = clip.w + clip.y;
        gl_ClipDistance[4] = clip.w - clip.z;
        const float layer = view.shadowResolution;
        const float share = float(shadow.rect[2]) / layer;
        const vec2 centre = (2.0 * vec2(shadow.rect[0], shadow.rect[1]) + float(shadow.rect[2])) / layer - 1.0;
        gl_Position.xy = clip.xy * share + centre * clip.w;
    }
#else
    gl_Position = scenePosition(view, instance, packed);
#endif

#ifdef MASKED
    const Material material = MaterialsRef(push.materials).items[instance.material];
    WordsRef attributes = WordsRef(cluster.attributes);
    const vec3 faceUV = vec3(vertexFaceUV(material, attributes, vertex, packed), 1.0);
    vary_uv = vec2(dot(material.uvRow0, faceUV), dot(material.uvRow1, faceUV));
    vary_texture = material.texture;
    vary_alpha = vec2(material.color.a, material.alphaCutoff);
#ifdef SHADOW
    if ((instance.flags & INSTANCE_BLENDED) != 0u)
    {
        // asrShadowAlpha.glsl: a fullbright face's colour alpha does not thin its shadow.
        vary_alpha.x = (material.flags & MATERIAL_FLAG_FULLBRIGHT) != 0u ? 1.0 : vary_alpha.x;
        vary_alpha.y = -1.0; // blended: no cutoff
    }
    else
    {
        // Masked, as asrSceneMaskedF.glsl shows it: a texel is there, fully opaque, where its
        // texture alpha reaches cutoff / colour alpha. Above 1 nothing is shown.
        vary_alpha = vec2(1.0, material.alphaCutoff / max(material.color.a, 1e-6));
    }
    // Temporary avatar shadow test. Keep the geometry and ignore its alpha holes.
    if (view.debugView == 21u && (instance.flags & INSTANCE_SKINNED) != 0u)
    {
        vary_alpha = vec2(1.0, 0.0);
    }
#endif
#endif
}
