/**
 * asrBloom.glsl
 * Where bloom's levels sit in their atlas, and filtered reads inside one level. The atlas is
 * read through the storage binding (19), so the passes that write it can read it too: the
 * includer declares `bloom` before including this. Layout as asrscene.h's bloomAtlas*().
 */

const uint BLOOM_LEVELS = 6u;   // asrscene.h
const uint BLOOM_UP = 0x100u;
const uint GLOW_EXTRACT = 0x200u;
const uint GLOW_HORIZONTAL = 0x400u;
const uint GLOW_VERTICAL = 0x800u;
const uint GLOW_HDR = 0x1000u;

ivec2 bloomLevelSize(ivec2 scene, uint level)
{
    const int divisor = 2 << level;
    return max((scene + divisor - 1) / divisor, ivec2(1));
}

// Level 0 on the left, the others down a column to its right.
ivec2 bloomLevelOrigin(ivec2 scene, uint level)
{
    if (level == 0u)
    {
        return ivec2(0);
    }
    ivec2 origin = ivec2(bloomLevelSize(scene, 0u).x, 0);
    for (uint below = 1u; below < level; ++below)
    {
        origin.y += bloomLevelSize(scene, below).y;
    }
    return origin;
}

// A texel of a level, clamped to its edge so no level bleeds into the next.
vec3 bloomTexel(ivec2 origin, ivec2 size, ivec2 texel)
{
    return imageLoad(bloom, origin + clamp(texel, ivec2(0), size - 1)).rgb;
}

// Bilinear, at p in the level's texels (texel centres at i + 0.5).
vec3 bloomBilinear(ivec2 origin, ivec2 size, vec2 p)
{
    const vec2 f = p - 0.5;
    const ivec2 i = ivec2(floor(f));
    const vec2 w = f - vec2(i);
    const vec3 top = mix(bloomTexel(origin, size, i), bloomTexel(origin, size, i + ivec2(1, 0)), w.x);
    const vec3 bottom = mix(bloomTexel(origin, size, i + ivec2(0, 1)), bloomTexel(origin, size, i + ivec2(1, 1)), w.x);
    return mix(top, bottom, w.y);
}

// Glow extraction and the final composite must use the same display transform.
// ACES, Hill's fit (MJP's BakingLab ACES.hlsl), as LL's tonemapUtilF.glsl has it.
// sRGB => XYZ => D65_2_D60 => AP1 => RRT_SAT
const mat3 ACES_INPUT = mat3(0.59719, 0.07600, 0.02840, 0.35458, 0.90834, 0.13383, 0.04823, 0.01566, 0.83777);
// ODT_SAT => XYZ => D60_2_D65 => sRGB
const mat3 ACES_OUTPUT = mat3(1.60475, -0.10208, -0.00327, -0.53108, 1.10813, -0.07276, -0.07367, -0.00605, 1.07602);

vec3 toneMapACES(vec3 color)
{
    color = ACES_INPUT * color;
    const vec3 a = color * (color + 0.0245786) - 0.000090537;
    const vec3 b = color * (0.983729 * color + 0.4329510) + 0.238081;
    return clamp(ACES_OUTPUT * (a / b), 0.0, 1.0);
}

// Khronos PBR Neutral (github.com/KhronosGroup/ToneMapping), as LL has it.
vec3 toneMapPBRNeutral(vec3 color)
{
    const float startCompression = 0.8 - 0.04;
    const float desaturation = 0.15;
    const float x = min(color.r, min(color.g, color.b));
    const float offset = x < 0.08 ? x - 6.25 * x * x : 0.04;
    color -= offset;
    const float peak = max(color.r, max(color.g, color.b));
    if (peak < startCompression)
    {
        return color;
    }
    const float d = 1.0 - startCompression;
    const float newPeak = 1.0 - d * d / (peak + d - startCompression);
    color *= newPeak / peak;
    const float g = 1.0 - 1.0 / (desaturation * (peak - newPeak) + 1.0);
    return mix(color, vec3(newPeak), g);
}

// AgX (Troy Sobotka), base look, with the published polynomial fit of its contrast curve
// (Benjamin Wrensch's minimal AgX). Bright saturated colours keep their hue as they reach
// white, where ACES shifts them.
vec3 toneMapAgX(vec3 color)
{
    const mat3 inset = mat3(0.842479062253094, 0.0423282422610123, 0.0423756549057051,
                            0.0784335999999992, 0.878468636469772, 0.0784336,
                            0.0792237451477643, 0.0791661274605434, 0.879142973793104);
    const mat3 outset = mat3(1.19687900512017, -0.0528968517574562, -0.0529716355144438,
                             -0.0980208811401368, 1.15190312990417, -0.0980434501171241,
                             -0.0990297440797205, -0.0989611768448433, 1.15107367264116);
    const float minEv = -12.47393;
    const float maxEv = 4.026069;
    vec3 x = inset * color;
    x = clamp(log2(max(x, vec3(1e-10))), minEv, maxEv);
    x = (x - minEv) / (maxEv - minEv);
    const vec3 x2 = x * x;
    const vec3 x4 = x2 * x2;
    x = 15.5 * x4 * x2 - 40.14 * x4 * x + 31.96 * x4 - 6.868 * x2 * x + 0.4298 * x2 + 0.1191 * x - 0.00232;
    // The curve gives display values: back to linear light, as the other mappers return.
    x = outset * x;
    return pow(clamp(x, 0.0, 1.0), vec3(2.2));
}

vec3 displayColor(ViewRef view, vec3 color)
{
    // Scene colour is pre-exposed by the sky's exposure where it is drawn; RenderExposure on top.
    const vec3 exposed = max(color, vec3(0.0)) * view.userExposure;
    vec3 mapped = exposed;
    if (view.toneMapper == TONE_MAPPER_PBR_NEUTRAL)
    {
        mapped = toneMapPBRNeutral(exposed);
    }
    else if (view.toneMapper == TONE_MAPPER_ACES)
    {
        mapped = toneMapACES(exposed);
    }
    else if (view.toneMapper == TONE_MAPPER_AGX)
    {
        mapped = toneMapAgX(exposed);
    }
    return linearToSrgb(mix(exposed, mapped, view.toneMix));
}
