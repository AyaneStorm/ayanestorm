/**
 * asrShadowReceiversC.glsl
 * Which shadow map tiles this frame's visible pixels read: from the final depth, each pixel
 * finds the cascade asr_shadow_sun() will read for it and marks the tiles its filter can
 * reach (GpuShadowViews::receivers). The moving cull then draws a moving caster into a
 * cascade only where its footprint touches a marked tile: an avatar whose shadow no visible
 * surface reads in that cascade is not drawn there. A workgroup gathers its marks in shared
 * memory, then adds them with one atomic per word.
 *
 * Mac OIT's layers are not in the depth: the camera cull marks their clusters' bounds
 * before this pass (markBlendedReceivers() in asrSceneCullC.glsl).
 */
#version 460
#extension GL_GOOGLE_include_directive : require
#extension GL_EXT_samplerless_texture_functions : require
#include "asrSceneCommon.glsl"

layout(local_size_x = 16, local_size_y = 16) in;

layout(set = 1, binding = 3) uniform texture2D depthImage;

// Texels around the point a lookup can read: SHADOW_RECEIVER_REACH, the widest search or
// filter and the normal offset. The cascade is the one asr_shadow_sun() reads: chosen by depth
// along the view, the next one outside its usable window, and over the split blend both.

shared uint sMask[SHADOW_CASCADES * SHADOW_TILES];

// Marks the tiles of cascade i a lookup at this point reads; false outside its usable window.
bool markCascade(ShadowViewsRef shadows, uint i, vec3 relative, float size)
{
    const vec4 clip = shadows.views[i].viewProjection * vec4(relative, 1.0);
    const vec2 texel = (clip.xy * 0.5 + 0.5) * size;
    const vec2 inside = min(texel, vec2(size) - texel) - SHADOW_FILTER_MARGIN; // as shadowPlace()
    if (min(inside.x, inside.y) < 0.0 || clip.z < 0.0)
    {
        return false;
    }
    const float tile = size / float(SHADOW_TILES);
    const uint columns = shadowTileBits(texel.x - SHADOW_RECEIVER_REACH, texel.x + SHADOW_RECEIVER_REACH, tile);
    const int first = max(int(floor((texel.y - SHADOW_RECEIVER_REACH) / tile)), 0);
    const int last = min(int(ceil((texel.y + SHADOW_RECEIVER_REACH) / tile)) - 1, int(SHADOW_TILES) - 1);
    for (int row = first; row <= last; ++row)
    {
        atomicOr(sMask[i * SHADOW_TILES + uint(row)], columns);
    }
    return true;
}

void main()
{
    ViewRef view = ViewRef(push.view);
    ShadowViewsRef shadows = ShadowViewsRef(view.shadowViews);
    for (uint word = gl_LocalInvocationIndex; word < SHADOW_CASCADES * SHADOW_TILES; word += 256u)
    {
        sMask[word] = 0u;
    }
    barrier();

    const uint count = view.shadowCascades == 0u ? 0u : min(shadows.count, SHADOW_CASCADES);
    const ivec2 pixel = ivec2(gl_GlobalInvocationID.xy);
    const float depth = count != 0u && all(lessThan(vec2(pixel), view.pixelSize.xy)) ? texelFetch(depthImage, pixel, 0).r : 0.0;
    if (depth > 0.0)
    {
        // Back to the camera's space, as the cull's pyramid test projects (reversed depth is
        // near / distance), then to world directions, relative to the camera.
        const float along = view.projection.z / depth;
        const vec2 uv = (vec2(pixel) + 0.5) * view.pixelSize.zw;
        const vec3 eye = vec3((uv.x * 2.0 - 1.0) * along / view.projection.x, (1.0 - uv.y * 2.0) * along / view.projection.y, -along);
        const vec3 relative = eye.x * view.viewRows[0].xyz + eye.y * view.viewRows[1].xyz + eye.z * view.viewRows[2].xyz;
        const float size = view.shadowResolution;
        const float distance = dot(relative, normalize(view.planes[4].xyz)); // as asr_shadow_sun()
        uint i = 0u;
        while (i + 1u < count && distance >= shadows.splits[i])
        {
            ++i;
        }
        for (; i < count && distance < shadows.splits[count - 1u]; ++i)
        {
            if (!markCascade(shadows, i, relative, size))
            {
                continue; // outside its usable window: the next one is read
            }
            const float start = i == 0u ? 0.0 : shadows.splits[i - 1u];
            if (i + 1u < count && distance > mix(shadows.splits[i], start, SHADOW_SPLIT_BLEND))
            {
                markCascade(shadows, i + 1u, relative, size); // blended into the next one
            }
            break;
        }
    }
    barrier();

    for (uint word = gl_LocalInvocationIndex; word < SHADOW_CASCADES * SHADOW_TILES; word += 256u)
    {
        if (sMask[word] != 0u)
        {
            atomicOr(shadows.receivers[word], sMask[word]);
        }
    }
}
