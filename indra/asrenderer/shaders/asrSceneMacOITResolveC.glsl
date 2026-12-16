/**
 * asrSceneMacOITResolveC.glsl
 * Mac OIT's resolve, as asMacOITResolveF.glsl: with T = exp(-sum of optical depth), the
 * exact total transmittance,
 *
 *   rgb = (sum c*w / sum w) * (1 - T) + lit.rgb * T
 *   a   = sum glow + lit.a * T
 *
 * When at most MACOIT_LAYERS layers cover a pixel, every weight is exact and this equals
 * sorted blending. It runs only over the tiles the keys pass listed (none on a frame without
 * blended fragments) and composites in place over the opaque image in the scene colour: a
 * pixel no blended fragment reached is left as it is. asrSceneMacOITClearC.glsl then puts
 * back the state and the sums of the same tiles (audit F3).
 */
#version 460
#extension GL_GOOGLE_include_directive : require
#include "asrSceneCommon.glsl"

layout(local_size_x = 8, local_size_y = 8) in;

layout(set = 1, binding = 6, rgba16f) uniform readonly image2D macoitColor;   // sum c*w, sum glow
layout(set = 1, binding = 7, rg32f) uniform readonly image2D macoitWeights;   // sum w, sum optical depth
layout(set = 1, binding = 9, rgba16f) uniform image2D sceneColor;             // the opaque image, then the result

void main()
{
    MacOITStateRef state = MacOITStateRef(push.macoit);
    uint tile;
    if (!macoitDispatchTile(state, gl_WorkGroupID.xy, tile))
    {
        return;
    }
    const uint across = macoitTilesAcross();
    const ivec2 texel = ivec2(uvec2(tile % across, tile / across) * RESOLVE_GROUP_SIZE + gl_LocalInvocationID.xy);
    ViewRef view = ViewRef(push.view);
    if (texel.x >= int(view.pixelSize.x) || texel.y >= int(view.pixelSize.y))
    {
        return;
    }
    const uint pixel = uint(texel.y) * uint(view.pixelSize.x) + uint(texel.x);
    if (state.words[macoitCountWord(pixel)] == 0u)
    {
        return;
    }

    // The tile list and counts cover both sides of the water. Skip a side with no cover.
    const vec2 weightDepth = imageLoad(macoitWeights, texel).rg;
    if (weightDepth.y == 0.0)
    {
        return;
    }
    const vec4 opaque = imageLoad(sceneColor, texel);
    const vec4 colorGlow = imageLoad(macoitColor, texel);
    const float transmittance = exp(-weightDepth.y);
    const vec3 transparent = weightDepth.x > 0.0 ? colorGlow.rgb * ((1.0 - transmittance) / weightDepth.x) : vec3(0.0);
    imageStore(sceneColor, texel, vec4(max(transparent, vec3(0.0)) + opaque.rgb * transmittance, max(colorGlow.a, 0.0) + opaque.a * transmittance));
}
