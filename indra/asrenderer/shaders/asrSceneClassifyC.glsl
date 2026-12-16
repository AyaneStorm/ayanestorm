/**
 * asrSceneClassifyC.glsl
 * Marks which material kinds each 8 by 8 tile of the visibility buffer holds, and adds the
 * tile to each of those kinds' lists. The resolve then runs once per kind, each over only its
 * tiles with a shader made for that kind, so one GPU wave never mixes the sky, terrain and
 * surfaces' code (Nanite's material classification, SIGGRAPH 2021). A mixed tile is resolved
 * once per kind it holds, each pass taking only its pixels. The dispatch counts start at 0
 * (filled before this pass).
 */
#version 460
#extension GL_GOOGLE_include_directive : require
#include "asrSceneCommon.glsl"

layout(local_size_x = 8, local_size_y = 8) in;

layout(set = 1, binding = 0, r32ui) uniform readonly uimage2D visibility;

shared uint sharedKinds;

#include "asrScenePixelKind.glsl"

void main()
{
    ViewRef view = ViewRef(push.view);
    if (gl_LocalInvocationIndex == 0u)
    {
        sharedKinds = 0u;
    }
    barrier();
    const ivec2 pixel = ivec2(gl_GlobalInvocationID.xy);
    if (pixel.x < int(view.pixelSize.x) && pixel.y < int(view.pixelSize.y))
    {
        atomicOr(sharedKinds, 1u << pixelKind(view, pixel));
    }
    barrier();
    if (gl_LocalInvocationIndex != 0u)
    {
        return;
    }
    ResolveTilesRef tiles = ResolveTilesRef(view.resolveTiles);
    const uint capacity = tileCapacity(view);
    const uint packed = gl_WorkGroupID.x | (gl_WorkGroupID.y << 16);
    for (uint kind = 0u; kind < RESOLVE_KINDS; ++kind)
    {
        if ((sharedKinds & (1u << kind)) != 0u)
        {
            const uint slot = atomicAdd(tiles.dispatches[kind * 4u + 3u], 1u);
            tiles.tiles[kind * capacity + slot] = packed;
            // The largest slot sets the grid: full rows of RESOLVE_DISPATCH_WIDTH, the last
            // one partial, which the resolve skips past the count.
            atomicMax(tiles.dispatches[kind * 4u], min(slot + 1u, RESOLVE_DISPATCH_WIDTH));
            atomicMax(tiles.dispatches[kind * 4u + 1u], slot / RESOLVE_DISPATCH_WIDTH + 1u);
            atomicMax(tiles.dispatches[kind * 4u + 2u], 1u);
        }
    }
}
