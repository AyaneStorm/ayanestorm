/**
 * asrShadowShiftV.glsl
 * A quad over each shadow view's map, an instance per view: a cascade's whole layer, a local
 * map's square in its layer. See asrShadowShiftF.glsl. A view not due this frame
 * (GpuSceneView::shadowDue), or not filled, gets none: its map stays as drawn.
 */
#version 460
#extension GL_GOOGLE_include_directive : require
#extension GL_ARB_shader_viewport_layer_array : require
#include "asrSceneCommon.glsl"

layout(location = 0) flat out uint vary_view;

void main()
{
    ViewRef view = ViewRef(push.view);
    ShadowViewsRef shadows = ShadowViewsRef(view.shadowViews);
    const uint v = uint(gl_InstanceIndex);
    const uint corner = uint(gl_VertexIndex % 6); // two triangles: (0,0) (1,0) (0,1), (0,1) (1,0) (1,1)
    const vec2 at = vec2(float(corner == 1u || corner == 4u || corner == 5u), float(corner == 2u || corner == 3u || corner == 5u));
    bool due = ((shadowDueOf(view) & shadowViewSet(shadows)) & (1u << v)) != 0u;
    const ShadowView shadow = shadows.views[v];
    if (due && shadow.rect[2] != 0u && (shadows.movingViews & (1u << v)) == 0u && (shadows.drawn[0] & (1u << v)) != 0u)
    {
        // A local map with no moving caster last frame and no dirty tile now: its working map
        // is its cache already (the store copied it there), so nothing is copied.
        uint dirty = 0u;
        for (uint row = 0u; row < SHADOW_TILES; ++row)
        {
            dirty |= shadows.dirty[v * SHADOW_TILES + row];
        }
        due = dirty != 0u;
    }
    const float layer = view.shadowResolution;
    const vec2 low = shadow.rect[2] != 0u ? vec2(shadow.rect[0], shadow.rect[1]) / layer * 2.0 - 1.0 : vec2(-1.0);
    const vec2 high = shadow.rect[2] != 0u ? (vec2(shadow.rect[0], shadow.rect[1]) + float(shadow.rect[2])) / layer * 2.0 - 1.0 : vec2(1.0);
    gl_Position = due ? vec4(mix(low, high, at), 0.0, 1.0) : vec4(0.0, 0.0, 0.0, 1.0);
    gl_Layer = int(shadow.layer);
    vary_view = v;
}
