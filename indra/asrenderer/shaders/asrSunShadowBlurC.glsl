/**
 * asrSunShadowBlurC.glsl
 * The maps' shadow on screen, blurred where asr_shadow_sun() took its disc: the disc's taps turn
 * once per shadow texel, a still grain on near edges (close-up, 1 December 2026). Finer
 * texels under the disc move smoothly with the casters, so the grain is hidden here rather than
 * by coarser texels. Two passes, along x (push.phase 0, screen into blur) then y (1, blur back
 * into screen); each pixel's radius was set by the shadow pass (asrSceneResolve.glsl's
 * storeSunShadow()), 0 for pixels to keep. Neighbours count by a Gaussian of their distance
 * and by how near their depth lies to the pixel's own plane, so no shadow crosses a silhouette.
 */
#version 460
#extension GL_GOOGLE_include_directive : require
#include "asrSceneCommon.glsl"

layout(local_size_x = 8, local_size_y = 8) in;

layout(set = 0, binding = 1) uniform sampler samplers[4];
layout(set = 1, binding = 3) uniform texture2D depthImage;
layout(set = 1, binding = 21, rg8) uniform image2D sunShadowScreen;
layout(set = 1, binding = 22, rg8) uniform image2D sunShadowBlur;

const float BLUR_DEPTH_TOLERANCE = 0.01; // of the distance: 1 cm at 1 m

// Distance from the camera along the view, 0 for the sky.
float viewDistance(ivec2 pixel)
{
    const float stored = texelFetch(sampler2D(depthImage, samplers[0]), pixel, 0).r;
    return stored > 0.0 ? ViewRef(push.view).projection.z / stored : 0.0;
}

vec2 loadSource(ivec2 pixel, bool across)
{
    return across ? imageLoad(sunShadowScreen, pixel).rg : imageLoad(sunShadowBlur, pixel).rg;
}

void main()
{
    ViewRef view = ViewRef(push.view);
    const ivec2 pixel = ivec2(gl_GlobalInvocationID.xy);
    const ivec2 size = ivec2(view.pixelSize.xy);
    if (pixel.x >= size.x || pixel.y >= size.y)
    {
        return;
    }
    const bool across = push.phase == 0u;
    const ivec2 axis = across ? ivec2(1, 0) : ivec2(0, 1);
    const vec2 centre = loadSource(pixel, across);
    const float radius = centre.y * SUN_SHADOW_BLUR_MAX;
    const float depth = radius > 0.0 ? viewDistance(pixel) : 0.0;
    vec2 result = centre;
    if (depth > 0.0)
    {
        // The pixel's plane along the axis: the gentler of its two one-sided slopes, so a
        // silhouette beside it does not tilt it.
        const float ahead = viewDistance(min(pixel + axis, size - 1)) - depth;
        const float behind = depth - viewDistance(max(pixel - axis, ivec2(0)));
        const float slope = abs(ahead) < abs(behind) ? ahead : behind;
        const float tolerance = BLUR_DEPTH_TOLERANCE * depth;
        const float sigma = 0.5 * radius;
        float sum = centre.x;
        float weights = 1.0;
        const int reach = int(ceil(radius));
        for (int i = 1; i <= reach; ++i)
        {
            const float spatial = exp(-float(i * i) / (2.0 * sigma * sigma));
            for (int side = -1; side <= 1; side += 2)
            {
                const ivec2 at = pixel + axis * (i * side);
                if (any(lessThan(at, ivec2(0))) || any(greaterThanEqual(at, size)))
                {
                    continue;
                }
                const float there = viewDistance(at);
                const float off = (there - (depth + slope * float(i * side))) / tolerance;
                const float w = there > 0.0 ? spatial * exp(-off * off) : 0.0;
                sum += w * loadSource(at, across).x;
                weights += w;
            }
        }
        result.x = sum / weights;
    }
    if (across)
    {
        imageStore(sunShadowBlur, pixel, vec4(result, 0.0, 0.0));
    }
    else
    {
        imageStore(sunShadowScreen, pixel, vec4(result, 0.0, 0.0));
    }
}
