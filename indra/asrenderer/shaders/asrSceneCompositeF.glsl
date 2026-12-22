/**
 * asrSceneCompositeF.glsl
 * The scene colour into the window, at the world view's place in it: push.list holds that
 * offset, x low, y high, as the viewport does.
 *
 * Scene colour is linear light. It is exposed (the sky's exposure times RenderExposure),
 * tone mapped by RenderTonemapType, mixed back with the exposed colour by RenderTonemapMix
 * as LL does, and encoded to sRGB for the window. Debug colour views go through untouched.
 * With push.phase's COMPOSITE_DISPLAYED, the antialiasing pass did all that already, and the
 * image is only sharpened, by COMPOSITE_SHARPNESS_SHIFT's 8 bits (asrscene.h).
 */
#version 460
#extension GL_GOOGLE_include_directive : require
#include "asrSceneCommon.glsl"

layout(set = 1, binding = 9, rgba16f) uniform readonly image2D sceneColor;
layout(set = 1, binding = 19, rgba16f) uniform readonly image2D bloom;

#include "asrBloom.glsl"
#include "asrDisplay.glsl"

const uint COMPOSITE_DISPLAYED = 1u;
const uint COMPOSITE_SHARPNESS_SHIFT = 8u;

layout(location = 0) out vec4 frag_color;

vec3 linearAt(ivec2 pixel, ivec2 last)
{
    return srgbToLinear(imageLoad(sceneColor, clamp(pixel, ivec2(0), last)).rgb);
}

// AMD FidelityFX CAS, sharpening only, as OpenGL's CASF.glsl runs it (CAS_BETTER_DIAGONALS and
// CAS_SLOW): a pixel is pushed away from its four neighbours, less where the 3x3 around it
// already spans much of the range. Linear light in and out.
//
// Copyright (c) 2020 Advanced Micro Devices, Inc. All rights reserved.
// Permission is hereby granted, free of charge, to any person obtaining a copy of this software
// and associated documentation files (the "Software"), to deal in the Software without
// restriction, including without limitation the rights to use, copy, modify, merge, publish,
// distribute, sublicense, and/or sell copies of the Software, and to permit persons to whom the
// Software is furnished to do so, subject to the following conditions:
// The above copyright notice and this permission notice shall be included in all copies or
// substantial portions of the Software.
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED, INCLUDING
// BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND
// NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM,
// DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
// OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
vec3 sharpen(ivec2 pixel, ivec2 last, float sharpness)
{
    const vec3 a = linearAt(pixel + ivec2(-1, -1), last);
    const vec3 b = linearAt(pixel + ivec2(0, -1), last);
    const vec3 c = linearAt(pixel + ivec2(1, -1), last);
    const vec3 d = linearAt(pixel + ivec2(-1, 0), last);
    const vec3 e = linearAt(pixel, last);
    const vec3 f = linearAt(pixel + ivec2(1, 0), last);
    const vec3 g = linearAt(pixel + ivec2(-1, 1), last);
    const vec3 h = linearAt(pixel + ivec2(0, 1), last);
    const vec3 i = linearAt(pixel + ivec2(1, 1), last);
    // The cross's range plus the whole square's: twice as large as a range.
    vec3 lowest = min(min(min(d, e), f), min(b, h));
    lowest += min(lowest, min(min(a, c), min(g, i)));
    vec3 highest = max(max(max(d, e), f), max(b, h));
    highest += max(highest, max(max(a, c), max(g, i)));
    const vec3 amount = sqrt(clamp(min(lowest, 2.0 - highest) / max(highest, vec3(1e-6)), 0.0, 1.0));
    const vec3 w = amount * (-1.0 / mix(8.0, 5.0, sharpness));
    // Never past what the cross holds: a dark hair strand on a bright wall went under 0, one
    // channel before another, and showed black and blue dots (user, 22 December 2026).
    const vec3 darkest = min(min(min(d, e), f), min(b, h));
    const vec3 brightest = max(max(max(d, e), f), max(b, h));
    return clamp(((b + d + f + h) * w + e) / (1.0 + 4.0 * w), darkest, brightest);
}

void main()
{
    const ivec2 pixel = ivec2(gl_FragCoord.xy) - ivec2(push.list & 0xFFFFu, push.list >> 16);
    const vec3 color = imageLoad(sceneColor, pixel).rgb;
    ViewRef view = ViewRef(push.view);
    if ((push.phase & COMPOSITE_DISPLAYED) != 0u)
    {
        const uint sharpness = (push.phase >> COMPOSITE_SHARPNESS_SHIFT) & 0xFFu;
        frag_color = vec4(sharpness == 0u ? color : linearToSrgb(sharpen(pixel, ivec2(view.pixelSize) - 1, float(sharpness) / 255.0)), 1.0);
        return;
    }
    const uint debugView = view.debugView;
    // The views that leave one thing out are the image as usual; the others are colour codes.
    if (debugView != 0u && debugView != DEBUG_VIEW_NO_OCCLUSION && debugView != DEBUG_VIEW_NO_ENVIRONMENT &&
        debugView != DEBUG_VIEW_NO_HIGHLIGHT && debugView != DEBUG_VIEW_NO_CONTACT && debugView != DEBUG_VIEW_NO_PROBES &&
        debugView != DEBUG_VIEW_NO_PROBE_AMBIENT && debugView != DEBUG_VIEW_NO_PROBE_REFLECTION)
    {
        frag_color = vec4(color, 1.0); // colours meant as they are
        return;
    }
    frag_color = vec4(displayedColor(view, pixel, color), 1.0);
}
