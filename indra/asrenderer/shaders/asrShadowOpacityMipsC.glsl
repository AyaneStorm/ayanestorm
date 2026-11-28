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
    // OPACITY_LEVELS_REACH of it. A pixel no receiver marks (transparent ones, as for moving
    // casters) may read levels left from an earlier frame.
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
    if (!read)
    {
        return; // the whole workgroup, before any barrier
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
