/**
 * asrTextureMipC.glsl
 * One mip of a texture being compressed, from the one before it: a 2x2 box, as the linear
 * blit makes the mips of an uncompressed texture. view is the larger mip, instances the
 * smaller one, list the larger one's width and height (see asrEncodeCommon.glsl).
 * geometries holds textureDecodeMask(): the channels holding sRGB-encoded colour, averaged
 * in linear light and encoded again, as an sRGB blit does. The others are plain averages.
 */
#version 460
#extension GL_GOOGLE_include_directive : require
#include "asrEncodeCommon.glsl"

layout(local_size_x = 8, local_size_y = 8) in;

// The exact sRGB curves, as the hardware's sRGB formats use them.
vec4 decodeSrgb(vec4 c)
{
    return mix(c / 12.92, pow((c + 0.055) / 1.055, vec4(2.4)), greaterThan(c, vec4(0.04045)));
}

vec4 encodeSrgb(vec4 c)
{
    return mix(c * 12.92, 1.055 * pow(c, vec4(1.0 / 2.4)) - 0.055, greaterThan(c, vec4(0.0031308)));
}

void main()
{
    const uvec2 size = encodeSize();
    const uvec2 next = max(size / 2u, uvec2(1u));
    const uvec2 at = gl_GlobalInvocationID.xy;
    if (at.x >= next.x || at.y >= next.y)
    {
        return;
    }
    EncodeTexelsRef source = EncodeTexelsRef(push.view);
    EncodeWordsRef target = EncodeWordsRef(push.instances);
    const uint mask = uint(push.geometries);
    const bvec4 decode = bvec4((mask & 1u) != 0u, (mask & 2u) != 0u, (mask & 4u) != 0u, (mask & 8u) != 0u);
    vec4 sum = vec4(0.0);
    for (uint i = 0u; i < 4u; ++i)
    {
        const uvec2 from = min(at * 2u + uvec2(i & 1u, i >> 1), size - 1u);
        const vec4 texel = unpackUnorm4x8(source.texels[from.y * size.x + from.x]);
        sum += mix(texel, decodeSrgb(texel), decode);
    }
    sum *= 0.25;
    target.words[at.y * next.x + at.x] = packUnorm4x8(mix(sum, encodeSrgb(sum), decode));
}
