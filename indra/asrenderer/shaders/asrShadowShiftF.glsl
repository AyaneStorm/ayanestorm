/**
 * asrShadowShiftF.glsl
 * The static cache into the working map, each texel taken from where its world texel was in
 * last frame's window (the cascade scrolled by origin - previousOrigin), and empty depth in
 * the tiles the fit marked dirty: static casters are drawn there next. Strips that scrolled
 * into view are always dirty, so every texel read is inside the cache.
 */
#version 460
#extension GL_GOOGLE_include_directive : require
#extension GL_EXT_samplerless_texture_functions : require
#include "asrSceneCommon.glsl"

layout(set = 1, binding = 8) uniform texture2DArray shadowCache;

layout(location = 0) flat in uint vary_view;

void main()
{
    ViewRef view = ViewRef(push.view);
    ShadowViewsRef shadows = ShadowViewsRef(view.shadowViews);
    const uint v = vary_view;
    const ShadowView shadow = shadows.views[v];
    const int layer = int(shadow.layer);
    const ivec2 texel = ivec2(gl_FragCoord.xy);
    if (view.shadowUpdate == 0u || (shadows.drawn[0] & (1u << v)) == 0u)
    {
        // Between updates, or a view this update's pool left out (layoutShadows()): the cache
        // as it is, under this frame's moving casters. Dirty marks wait for the next update.
        // Never drawn yet, its cache holds nothing: no shadow.
        gl_FragDepth = shadow.valid == 0u ? 0.0 : texelFetch(shadowCache, ivec3(texel, layer), 0).r;
        return;
    }
    // A local map's tiles are its square's; it never scrolls (origin stays 0).
    const ivec2 corner = ivec2(shadow.rect[0], shadow.rect[1]);
    const uvec2 tile = uvec2(vec2(texel - corner) * (float(SHADOW_TILES) / shadowViewSize(shadow, view.shadowResolution)));
    if ((shadows.dirty[v * SHADOW_TILES + tile.y] & (1u << tile.x)) != 0u)
    {
        gl_FragDepth = 0.0; // the side away from the light: nothing cast
        return;
    }
    const ivec2 from = texel + shadow.origin - shadow.previousOrigin;
    gl_FragDepth = texelFetch(shadowCache, ivec3(from, layer), 0).r;
}
