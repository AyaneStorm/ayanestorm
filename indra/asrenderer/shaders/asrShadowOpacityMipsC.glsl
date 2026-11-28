/**
 * asrShadowOpacityMipsC.glsl
 * The sun opacity map's levels 1 to SHADOW_OPACITY_LEVELS, into one atlas per cascade
 * (shadowOpacityAtlas() in asrSceneCommon.glsl), so shadowOpacity() reads a wide penumbra
 * from the level whose texel matches it: with a few taps of the full map, a leaf canopy
 * high above showed its texel stairs over again (28 November).
 *
 * Each level stores the optical depth that lets through the MEAN of its texels'
 * transmissions (filtering light, not optical depth, which darkens half covered edges), and
 * the mean depth of its casters weighted by their optical depth, as level 0 does.
 *
 * A workgroup per 32 by 32 tile of one cascade: every level from shared memory in one
 * dispatch, reading each texel of the map once.
 */
#version 460
#extension GL_GOOGLE_include_directive : require
#extension GL_EXT_samplerless_texture_functions : require
#include "asrSceneCommon.glsl"

layout(set = 1, binding = 22) uniform texture2DArray sunOpacity;
layout(set = 1, binding = 24, rg16f) uniform writeonly image2DArray opacityAtlas;

layout(local_size_x = 16, local_size_y = 16) in;

// Per texel of the level being built: mean transmission, summed optical depth, summed
// optical depth times depth (level 0 sums, so the mean depth stays weighted by them).
shared vec3 sLevel[16 * 16];

const uint64_t OPACITY_MIP_TILES_OFFSET = 2076ul; // GpuSceneCounts::opacityMipTiles
layout(buffer_reference, std430, buffer_reference_align = 4) buffer OpacityMipTilesRef { uint count; };

void store(uint level, uvec2 texel, uint layer, uint resolution, vec3 v)
{
    const float optical = -log(max(v.x, SHADOW_OPACITY_MIN_TRANSMISSION));
    const float depth = v.y > 0.0 ? v.z / v.y : 0.0;
    const uvec2 origin = shadowOpacityAtlasOrigin(level, resolution);
    imageStore(opacityAtlas, ivec3(origin + texel, layer), vec4(optical, optical * depth, 0.0, 0.0));
}

void main()
{
    const uint resolution = uint(textureSize(sunOpacity, 0).x);
    const uint layer = gl_WorkGroupID.z;
    const uvec2 local = gl_LocalInvocationID.xy;

    // Only tiles a visible pixel can read (GpuShadowViews::receivers, this frame's): the whole
    // map cost 0.51 ms on the M4. Receivers mark SHADOW_RECEIVER_REACH around a point, but a
    // tap of level 5 reaches further, so a tile is built when a marked tile is within
    // OPACITY_LEVELS_REACH of it. Mac OIT layers mark their clusters' bounds, and a read
    // redirected into a finer cascade marks that one over SHADOW_OPACITY_REACH (audit S8).
    const float OPACITY_LEVELS_REACH = 64.0; // texels: level 5's bump (1.5 of its texels) and the widest tap offset
    ShadowViewsRef shadows = ShadowViewsRef(ViewRef(push.view).shadowViews);
    const float tile = float(resolution) / float(SHADOW_TILES);
    const vec2 low = vec2(gl_WorkGroupID.xy * 32u) - OPACITY_LEVELS_REACH;
    const vec2 high = vec2(gl_WorkGroupID.xy * 32u + 32u) + OPACITY_LEVELS_REACH;
    const int firstRow = max(int(floor(low.y / tile)), 0);
    const int lastRow = min(int(ceil(high.y / tile)) - 1, int(SHADOW_TILES) - 1);
    const uint columns = shadowTileBits(low.x, high.x, tile);
    bool read = false;
    for (int row = firstRow; row <= lastRow && !read; ++row)
    {
        read = (shadows.receivers[layer * SHADOW_TILES + uint(row)] & columns) != 0u;
    }
    // Reads of the next coarser cascade inside this one's window come from this map
    // (shadowOpacityRedirect()): the tile is built too when that cascade has receivers within
    // SHADOW_OPACITY_REACH of it, in that cascade's texels (shadowFinePlace() backwards; audit
    // S8). Here once per tile: marking it from each pixel doubled the receivers pass on the M4.
    const uint coarser = layer + 1u;
    if (!read && coarser < min(shadows.count, SHADOW_CASCADES) && (shadows.deep & (1u << layer)) == 0u)
    {
        const float scale = shadows.views[coarser].lightDirection.w / shadows.views[layer].lightDirection.w;
        const vec2 from = shadows.views[coarser].viewProjection[3].xy;
        const vec2 to = shadows.views[layer].viewProjection[3].xy;
        const float size = float(resolution);
        const vec2 lowClip = (vec2(gl_WorkGroupID.xy * 32u) / size * 2.0 - 1.0 - to) / scale + from;
        const vec2 highClip = (vec2(gl_WorkGroupID.xy * 32u + 32u) / size * 2.0 - 1.0 - to) / scale + from;
        const vec2 coarseLow = (lowClip * 0.5 + 0.5) * size - SHADOW_OPACITY_REACH;
        const vec2 coarseHigh = (highClip * 0.5 + 0.5) * size + SHADOW_OPACITY_REACH;
        const int coarseFirst = max(int(floor(coarseLow.y / tile)), 0);
        const int coarseLast = min(int(ceil(coarseHigh.y / tile)) - 1, int(SHADOW_TILES) - 1);
        const uint coarseColumns = shadowTileBits(coarseLow.x, coarseHigh.x, tile);
        for (int row = coarseFirst; row <= coarseLast && !read && coarseColumns != 0u; ++row)
        {
            read = (shadows.receivers[coarser * SHADOW_TILES + uint(row)] & coarseColumns) != 0u;
        }
    }
    if (!read)
    {
        return; // the whole workgroup, before any barrier
    }
    if (push.phase != 0u && gl_LocalInvocationIndex == 0u)
    {
        atomicAdd(OpacityMipTilesRef(push.output_counts + OPACITY_MIP_TILES_OFFSET).count, 1u);
    }

    // Level 1: each thread its 2 by 2 of level 0.
    const ivec2 source = ivec2(gl_WorkGroupID.xy * 32u + local * 2u);
    vec3 sum = vec3(0.0);
    for (int i = 0; i < 4; ++i)
    {
        const vec2 t = texelFetch(sunOpacity, ivec3(source + ivec2(i & 1, i >> 1), layer), 0).rg;
        sum += vec3(exp(-t.x), t.x, t.y);
    }
    vec3 v = vec3(sum.x * 0.25, sum.yz);
    store(1u, gl_WorkGroupID.xy * 16u + local, layer, resolution, v);
    sLevel[local.y * 16u + local.x] = v;

    // Levels 2 and up: the first quarter of the threads, then a quarter of those...
    uint width = 16u;
    for (uint level = 2u; level <= SHADOW_OPACITY_LEVELS; ++level)
    {
        barrier();
        width /= 2u;
        const bool builds = all(lessThan(local, uvec2(width)));
        if (builds)
        {
            const uint a = local.y * 2u * 16u + local.x * 2u;
            const vec3 s = sLevel[a] + sLevel[a + 1u] + sLevel[a + 16u] + sLevel[a + 17u];
            v = vec3(s.x * 0.25, s.yz);
            store(level, gl_WorkGroupID.xy * width + local, layer, resolution, v);
        }
        barrier();
        if (builds)
        {
            // Packed at the top left, as level 1 was: every read of this level came before the barrier.
            sLevel[local.y * 16u + local.x] = v;
        }
    }
}
