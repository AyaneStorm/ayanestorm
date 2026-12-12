/**
 * asrSceneCompositeF.glsl
 * The scene colour into the window, at the world view's place in it: push.list holds that
 * offset, x low, y high, as the viewport does.
 *
 * Scene colour is linear light. It is exposed (the sky's exposure times RenderExposure),
 * tone mapped by RenderTonemapType, mixed back with the exposed colour by RenderTonemapMix
 * as LL does, and encoded to sRGB for the window. Debug colour views go through untouched.
 */
#version 460
#extension GL_GOOGLE_include_directive : require
#include "asrSceneCommon.glsl"

layout(set = 1, binding = 9, rgba16f) uniform readonly image2D sceneColor;
layout(set = 1, binding = 19, rgba16f) uniform readonly image2D bloom;

#include "asrBloom.glsl"
#include "asrEdgeAA.glsl"

layout(location = 0) out vec4 frag_color;

void main()
{
    const ivec2 pixel = ivec2(gl_FragCoord.xy) - ivec2(push.list & 0xFFFFu, push.list >> 16);
    vec3 color = imageLoad(sceneColor, pixel).rgb;
    ViewRef view = ViewRef(push.view);
    const uint debugView = view.debugView;
    // The views that leave one thing out are the image as usual; the others are colour codes.
    if (debugView != 0u && debugView != DEBUG_VIEW_NO_OCCLUSION && debugView != DEBUG_VIEW_NO_ENVIRONMENT &&
        debugView != DEBUG_VIEW_NO_HIGHLIGHT && debugView != DEBUG_VIEW_NO_CONTACT && debugView != DEBUG_VIEW_NO_PROBES &&
        debugView != DEBUG_VIEW_NO_PROBE_AMBIENT && debugView != DEBUG_VIEW_NO_PROBE_REFLECTION)
    {
        frag_color = vec4(color, 1.0); // colours meant as they are
        return;
    }
    if (push.phase != 0u)
    {
        color = edgeAA(pixel, ivec2(view.pixelSize), color);
    }
    if (view.bloomStrength > 0.0)
    {
        // Bloom moves a share of the light into the chain's mean.
        const ivec2 scene = ivec2(view.pixelSize);
        const vec3 spread = bloomBilinear(ivec2(0), bloomLevelSize(scene, 0u), (vec2(pixel) + 0.5) * 0.5);
        color = color * (1.0 - view.bloomStrength) + spread * (1.0 / float(BLOOM_LEVELS));
    }
    vec3 displayed = displayColor(view, color);
    if (view.glowStrength > 0.0)
    {
        // As glowcombineF, add authored glow after tone mapping and gamma correction.
        const ivec2 scene = ivec2(view.pixelSize);
        displayed += bloomBilinear(bloomLevelOrigin(scene, 1u), bloomLevelSize(scene, 1u), (vec2(pixel) + 0.5) * 0.25);
    }
    frag_color = vec4(displayed, 1.0);
}
