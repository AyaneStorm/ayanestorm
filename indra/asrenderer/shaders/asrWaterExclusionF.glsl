/**
 * asrWaterExclusionF.glsl
 * Marks the water's refraction copy (alpha, unused by the refraction) where an exclusion face
 * is in front of the scene's opaque depth, as LL's exclusion mask with its depth test. Blended
 * surfaces are not in that depth, so water still shows through glass. Both sides draw.
 * Author: chanayane@firestorm
 */
#version 460
#extension GL_GOOGLE_include_directive : require
#extension GL_EXT_samplerless_texture_functions : require
#include "asrSceneCommon.glsl"

layout(set = 1, binding = 3) uniform texture2D depthImage;

layout(location = 0) out vec4 outMask;

void main()
{
    // Reversed depth: nearer is larger.
    if (gl_FragCoord.z < texelFetch(depthImage, ivec2(gl_FragCoord.xy), 0).r)
    {
        discard;
    }
    outMask = vec4(0.0, 0.0, 0.0, 1.0);
}
