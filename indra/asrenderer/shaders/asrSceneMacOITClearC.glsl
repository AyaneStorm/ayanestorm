/**
 * asrSceneMacOITClearC.glsl
 * @author chanayane@firestorm
 * After Mac OIT's resolve, over the same listed tiles: puts every pixel the frame touched back
 * to empty, its state and its four sums. After initialization, the next frame loads them as
 * they are (audit F3). A separate pass lets Metal bind RG32F weights for write-only access.
 */
#version 460
#extension GL_GOOGLE_include_directive : require
#include "asrSceneCommon.glsl"

layout(local_size_x = 8, local_size_y = 8) in;

layout(set = 1, binding = 4, rgba32f) uniform writeonly image2D macoitMoments;
layout(set = 1, binding = 5, r32f) uniform writeonly image2D macoitTailDepth;
layout(set = 1, binding = 6, rgba16f) uniform writeonly image2D macoitColor;
layout(set = 1, binding = 7, rg32f) uniform writeonly image2D macoitWeights;

void main()
{
    MacOITStateRef state = MacOITStateRef(push.macoit);
    uint tile;
    if (!macoitDispatchTile(state, gl_WorkGroupID.xy, tile))
    {
        return;
    }
    if (gl_LocalInvocationIndex == 0u)
    {
        state.words[macoitTileFlagWord(tile)] = 0u;
    }
    const uint across = macoitTilesAcross();
    const ivec2 texel = ivec2(uvec2(tile % across, tile / across) * RESOLVE_GROUP_SIZE + gl_LocalInvocationID.xy);
    ViewRef view = ViewRef(push.view);
    if (texel.x >= int(view.pixelSize.x) || texel.y >= int(view.pixelSize.y))
    {
        return;
    }
    const uint pixel = uint(texel.y) * uint(view.pixelSize.x) + uint(texel.x);
    const uint count = state.words[macoitCountWord(pixel)];
    if (count == 0u)
    {
        return;
    }

    // The colour pass draws only where the count is not 0, and the tail pass only where it
    // passed MACOIT_LAYERS: all the pixels the next frame's sums must find at 0.
    imageStore(macoitColor, texel, vec4(0.0));
    imageStore(macoitWeights, texel, vec4(0.0));
    if (count > MACOIT_LAYERS)
    {
        imageStore(macoitMoments, texel, vec4(0.0));
        imageStore(macoitTailDepth, texel, vec4(0.0));
    }
    for (uint k = 0u; k < MACOIT_LAYERS; ++k)
    {
        state.words[macoitKeyWord(pixel, k)] = MACOIT_EMPTY_KEY;
    }
    state.words[macoitFarthestWord(pixel)] = 0u;
    state.words[macoitCountWord(pixel)] = 0u;
}
