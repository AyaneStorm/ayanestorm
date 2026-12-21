/**
 * asrAntialias.glsl
 * @author chanayane@firestorm
 * The scene colour turned into display values, then antialiased by SMAA 1x. Four programs:
 *   AA_TONE     bloom, tone mapping and glow, over the scene colour in place. With AA_COPY
 *               also into an 8-bit copy, which the next three read.
 *   AA_EDGES    where neighbours differ in colour.
 *   AA_WEIGHTS  the shape of each edge, and how much of a neighbour covers each pixel.
 *   AA_BLEND    the neighbours blended into the edge pixels only: the others keep the full
 *               precision AA_TONE left there.
 * The composite sharpens and shows the result.
 *
 * Edges, weights and blend are ported from SMAA.hlsl, y down as its Direct3D version:
 *
 * Copyright (C) 2013 Jorge Jimenez (jorge@iryoku.com)
 * Copyright (C) 2013 Jose I. Echevarria (joseignacioechevarria@gmail.com)
 * Copyright (C) 2013 Belen Masia (bmasia@unizar.es)
 * Copyright (C) 2013 Fernando Navarro (fernandn@microsoft.com)
 * Copyright (C) 2013 Diego Gutierrez (diegog@unizar.es)
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * this software and associated documentation files (the "Software"), to deal in
 * the Software without restriction, including without limitation the rights to
 * use, copy, modify, merge, publish, distribute, sublicense, and/or sell copies
 * of the Software, and to permit persons to whom the Software is furnished to
 * do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software. As clarification, there
 * is no requirement that the copyright notice and permission be included in
 * binary distributions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */
#version 460
#extension GL_GOOGLE_include_directive : require
#extension GL_EXT_nonuniform_qualifier : require
#include "asrSceneCommon.glsl"

layout(local_size_x = 8, local_size_y = 8) in;

// push.phase: the quality, 0 low to 3 ultra, as RenderFSAASamples. push.list, for AA_WEIGHTS:
// the area table's texture slot, and the search table's in the high half.

#if defined(AA_TONE)

layout(set = 1, binding = 9, rgba16f) uniform image2D sceneColor;
layout(set = 1, binding = 19, rgba16f) uniform readonly image2D bloom;
#ifdef AA_COPY
layout(set = 1, binding = 31, rgba8) uniform writeonly image2D displayCopy;
#endif
#include "asrBloom.glsl"
#include "asrDisplay.glsl"

void main()
{
    const ivec2 pixel = ivec2(gl_GlobalInvocationID.xy);
    ViewRef view = ViewRef(push.view);
    if (any(greaterThanEqual(pixel, ivec2(view.pixelSize))))
    {
        return;
    }
    const vec4 shown = vec4(clamp(displayedColor(view, pixel, imageLoad(sceneColor, pixel).rgb), 0.0, 1.0), 1.0);
    imageStore(sceneColor, pixel, shown);
#ifdef AA_COPY
    imageStore(displayCopy, pixel, shown);
#endif
}

#elif defined(AA_EDGES)

layout(set = 1, binding = 31, rgba8) uniform readonly image2D displayCopy;
layout(set = 1, binding = 33, rg8) uniform writeonly image2D edgesOut;

const float THRESHOLDS[4] = float[4](0.15, 0.1, 0.1, 0.05);
const float LOCAL_CONTRAST = 2.0; // SMAA_LOCAL_CONTRAST_ADAPTATION_FACTOR

ivec2 sLast;

vec3 colorAt(ivec2 pixel)
{
    return imageLoad(displayCopy, clamp(pixel, ivec2(0), sLast)).rgb;
}

float difference(vec3 a, vec3 b)
{
    const vec3 t = abs(a - b);
    return max(max(t.r, t.g), t.b);
}

// SMAAColorEdgeDetectionPS: x an edge on the pixel's left side, y on its top.
vec2 findEdges(ivec2 p)
{
    const vec3 c = colorAt(p);
    const vec3 left = colorAt(p + ivec2(-1, 0));
    const vec3 top = colorAt(p + ivec2(0, -1));
    const vec2 delta = vec2(difference(c, left), difference(c, top));
    const vec2 edges = step(vec2(THRESHOLDS[min(push.phase, 3u)]), delta);
    if (edges.x + edges.y == 0.0)
    {
        return vec2(0.0);
    }
    // An edge next to a much stronger one is dropped: the eye sees only the strong one.
    vec2 strongest = max(delta, vec2(difference(c, colorAt(p + ivec2(1, 0))), difference(c, colorAt(p + ivec2(0, 1)))));
    strongest = max(strongest, vec2(difference(left, colorAt(p + ivec2(-2, 0))), difference(top, colorAt(p + ivec2(0, -2)))));
    return edges * step(vec2(max(strongest.x, strongest.y)), LOCAL_CONTRAST * delta);
}

void main()
{
    const ivec2 pixel = ivec2(gl_GlobalInvocationID.xy);
    sLast = ivec2(ViewRef(push.view).pixelSize) - 1;
    if (any(greaterThan(pixel, sLast)))
    {
        return;
    }
    imageStore(edgesOut, pixel, vec4(findEdges(pixel), 0.0, 0.0));
}

#elif defined(AA_WEIGHTS)

layout(set = 0, binding = 0) uniform texture2D textures[65536];
layout(set = 0, binding = 1) uniform sampler samplers[4];
layout(set = 1, binding = 32, rgba8) uniform writeonly image2D weightsOut;
layout(set = 1, binding = 34) uniform texture2D edgesImage;

// The presets' settings, low to ultra. Low and medium look for neither diagonals nor corners.
const int SEARCH_STEPS[4] = int[4](4, 8, 16, 32);
const int DIAGONAL_STEPS[4] = int[4](0, 0, 8, 16);
const float CORNER_KEPT = 0.75;             // 1 - SMAA_CORNER_ROUNDING / 100
const float AREA_MAX_DISTANCE = 16.0;
const float AREA_MAX_DISTANCE_DIAG = 20.0;
const vec2 AREA_PIXEL = 1.0 / vec2(160.0, 560.0);
const vec2 SEARCH_SIZE = vec2(66.0, 33.0);
const vec2 SEARCH_PACKED_SIZE = vec2(64.0, 16.0); // the table is cropped

vec2 sTexel; // one pixel, in texture coordinates
uint sQuality;

// Filtered: a read between pixels tells several edges apart in one go.
vec2 edgesAt(vec2 uv)
{
    return textureLod(sampler2D(edgesImage, samplers[0]), uv, 0.0).rg;
}

vec2 edgesAt(vec2 uv, vec2 offset)
{
    return edgesAt(uv + offset * sTexel);
}

vec2 areaTable(vec2 uv)
{
    return textureLod(sampler2D(textures[push.list & 0xFFFFu], samplers[0]), uv, 0.0).rg;
}

float searchTable(vec2 uv)
{
    return textureLod(sampler2D(textures[push.list >> 16], samplers[0]), uv, 0.0).r;
}

// Both edges of a filtered read a quarter pixel off.
vec2 decodeDiagonal(vec2 e)
{
    e.r = e.r * abs(5.0 * e.r - 5.0 * 0.75);
    return round(e);
}

vec4 decodeDiagonal(vec4 e)
{
    e.rb = e.rb * abs(5.0 * e.rb - 5.0 * 0.75);
    return round(e);
}

// SMAASearchDiag1 and, with `both`, SMAASearchDiag2. x: the distance, y: whether the line went on.
vec2 searchDiagonal(vec2 uv, vec2 direction, bool both, out vec2 e)
{
    vec2 at = uv + (both ? vec2(0.25 * sTexel.x, 0.0) : vec2(0.0));
    float steps = -1.0;
    float on = 1.0;
    e = vec2(0.0);
    const float last = float(DIAGONAL_STEPS[sQuality] - 1);
    while (steps < last && on > 0.9)
    {
        at += sTexel * direction;
        steps += 1.0;
        e = edgesAt(at);
        e = both ? decodeDiagonal(e) : e;
        on = dot(e, vec2(0.5));
    }
    return vec2(steps, on);
}

vec2 areaDiagonal(vec2 distances, vec2 e)
{
    vec2 uv = AREA_PIXEL * (AREA_MAX_DISTANCE_DIAG * e + distances) + 0.5 * AREA_PIXEL;
    uv.x += 0.5; // diagonals are the table's second half
    return areaTable(uv);
}

// SMAACalculateDiagWeights.
vec2 diagonalWeights(vec2 uv, vec2 e)
{
    vec2 weights = vec2(0.0);
    vec4 d = vec4(0.0);
    vec2 end;
    if (e.r > 0.0)
    {
        d.xz = searchDiagonal(uv, vec2(-1.0, 1.0), false, end);
        d.x += float(end.y > 0.9);
    }
    d.yw = searchDiagonal(uv, vec2(1.0, -1.0), false, end);
    if (d.x + d.y > 2.0)
    {
        const vec4 coords = vec4(-d.x + 0.25, d.x, d.y, -d.y - 0.25) * sTexel.xyxy + uv.xyxy;
        vec4 c = vec4(edgesAt(coords.xy, vec2(-1.0, 0.0)), edgesAt(coords.zw, vec2(1.0, 0.0)));
        c.yxwz = decodeDiagonal(c.xyzw);
        vec2 crossing = 2.0 * c.xz + c.yw;
        crossing = mix(crossing, vec2(0.0), greaterThanEqual(d.zw, vec2(0.9))); // the line's end was not found
        weights += areaDiagonal(d.xy, crossing);
    }

    d.xz = searchDiagonal(uv, vec2(-1.0, -1.0), true, end);
    d.yw = vec2(0.0);
    if (edgesAt(uv, vec2(1.0, 0.0)).r > 0.0)
    {
        d.yw = searchDiagonal(uv, vec2(1.0, 1.0), true, end);
        d.y += float(end.y > 0.9);
    }
    if (d.x + d.y > 2.0)
    {
        const vec4 coords = vec4(-d.x, -d.x, d.y, d.y) * sTexel.xyxy + uv.xyxy;
        const vec4 c = vec4(edgesAt(coords.xy, vec2(-1.0, 0.0)).g, edgesAt(coords.xy, vec2(0.0, -1.0)).r,
                            edgesAt(coords.zw, vec2(1.0, 0.0)).gr);
        vec2 crossing = 2.0 * c.xz + c.yw;
        crossing = mix(crossing, vec2(0.0), greaterThanEqual(d.zw, vec2(0.9)));
        weights += areaDiagonal(d.xy, crossing).gr;
    }
    return weights;
}

// SMAASearchLength: how far the last step went past the line's end, from its filtered edges.
float searchLength(vec2 e, float side)
{
    const vec2 scale = (SEARCH_SIZE * vec2(0.5, -1.0) + vec2(-1.0, 1.0)) / SEARCH_PACKED_SIZE;
    const vec2 bias = (SEARCH_SIZE * vec2(side, 1.0) + vec2(0.5, -0.5)) / SEARCH_PACKED_SIZE;
    return searchTable(scale * e + bias);
}

float searchOffset(vec2 e, float side)
{
    return -(255.0 / 127.0) * searchLength(e, side) + 3.25;
}

// SMAASearchXLeft and SMAASearchXRight: `way` -1 or 1.
float searchAcross(vec2 uv, float end, float way)
{
    vec2 e = vec2(0.0, 1.0);
    while ((end - uv.x) * way > 0.0 && e.g > 0.8281 && e.r == 0.0)
    {
        e = edgesAt(uv);
        uv.x += way * 2.0 * sTexel.x;
    }
    return uv.x - way * sTexel.x * searchOffset(e, way < 0.0 ? 0.0 : 0.5);
}

// SMAASearchYUp and SMAASearchYDown.
float searchDown(vec2 uv, float end, float way)
{
    vec2 e = vec2(1.0, 0.0);
    while ((end - uv.y) * way > 0.0 && e.r > 0.8281 && e.g == 0.0)
    {
        e = edgesAt(uv);
        uv.y += way * 2.0 * sTexel.y;
    }
    return uv.y - way * sTexel.y * searchOffset(e.gr, way < 0.0 ? 0.0 : 0.5);
}

vec2 areaOf(vec2 distances, float e1, float e2)
{
    const vec2 at = AREA_MAX_DISTANCE * round(4.0 * vec2(e1, e2)) + distances;
    return areaTable(AREA_PIXEL * at + 0.5 * AREA_PIXEL);
}

// What a corner keeps of each side's blending, so squares stay square.
vec2 cornerRounding(vec2 d)
{
    const vec2 nearer = step(d.xy, d.yx);
    return CORNER_KEPT * nearer / (nearer.x + nearer.y);
}

vec4 blendingWeights(vec2 pixel)
{
    const vec2 uv = pixel * sTexel;
    vec4 weights = vec4(0.0);
    vec2 e = edgesAt(uv);
    const float reach = 2.0 * float(SEARCH_STEPS[sQuality]);
    const bool shapes = DIAGONAL_STEPS[sQuality] != 0;
    if (e.g > 0.0) // an edge on top
    {
        if (shapes)
        {
            weights.rg = diagonalWeights(uv, e);
        }
        if (weights.r + weights.g == 0.0)
        {
            const vec4 start = uv.xyxy + vec4(-0.25, -0.125, 1.25, -0.125) * sTexel.xyxy;
            const float left = searchAcross(start.xy, start.x - reach * sTexel.x, -1.0);
            const float right = searchAcross(start.zw, start.z + reach * sTexel.x, 1.0);
            const float y = uv.y - 0.25 * sTexel.y; // between two edges: one read tells them apart
            const vec2 d = abs(round(vec2(left, right) / sTexel.x - pixel.x));
            weights.rg = areaOf(sqrt(d), edgesAt(vec2(left, y)).r, edgesAt(vec2(right, y), vec2(1.0, 0.0)).r);
            if (shapes)
            {
                const vec2 rounding = cornerRounding(d);
                vec2 factor = vec2(1.0);
                factor.x -= rounding.x * edgesAt(vec2(left, uv.y), vec2(0.0, 1.0)).r;
                factor.x -= rounding.y * edgesAt(vec2(right, uv.y), vec2(1.0, 1.0)).r;
                factor.y -= rounding.x * edgesAt(vec2(left, uv.y), vec2(0.0, -2.0)).r;
                factor.y -= rounding.y * edgesAt(vec2(right, uv.y), vec2(1.0, -2.0)).r;
                weights.rg *= clamp(factor, 0.0, 1.0);
            }
        }
        else
        {
            e.r = 0.0; // a diagonal has both edges: done
        }
    }
    if (e.r > 0.0) // an edge on the left
    {
        const vec4 start = uv.xyxy + vec4(-0.125, -0.25, -0.125, 1.25) * sTexel.xyxy;
        const float top = searchDown(start.xy, start.y - reach * sTexel.y, -1.0);
        const float bottom = searchDown(start.zw, start.w + reach * sTexel.y, 1.0);
        const float x = uv.x - 0.25 * sTexel.x;
        const vec2 d = abs(round(vec2(top, bottom) / sTexel.y - pixel.y));
        weights.ba = areaOf(sqrt(d), edgesAt(vec2(x, top)).g, edgesAt(vec2(x, bottom), vec2(0.0, 1.0)).g);
        if (shapes)
        {
            const vec2 rounding = cornerRounding(d);
            vec2 factor = vec2(1.0);
            factor.x -= rounding.x * edgesAt(vec2(uv.x, top), vec2(1.0, 0.0)).g;
            factor.x -= rounding.y * edgesAt(vec2(uv.x, bottom), vec2(1.0, 1.0)).g;
            factor.y -= rounding.x * edgesAt(vec2(uv.x, top), vec2(-2.0, 0.0)).g;
            factor.y -= rounding.y * edgesAt(vec2(uv.x, bottom), vec2(-2.0, 1.0)).g;
            weights.ba *= clamp(factor, 0.0, 1.0);
        }
    }
    return weights;
}

void main()
{
    const ivec2 pixel = ivec2(gl_GlobalInvocationID.xy);
    const vec2 size = ViewRef(push.view).pixelSize.xy;
    if (any(greaterThanEqual(pixel, ivec2(size))))
    {
        return;
    }
    sTexel = 1.0 / size;
    sQuality = min(push.phase, 3u);
    imageStore(weightsOut, pixel, blendingWeights(vec2(pixel) + 0.5));
}

#elif defined(AA_BLEND)

layout(set = 1, binding = 9, rgba16f) uniform writeonly image2D sceneColor;
layout(set = 1, binding = 31, rgba8) uniform readonly image2D displayCopy;
layout(set = 1, binding = 32, rgba8) uniform readonly image2D weightsImage;

// SMAANeighborhoodBlendingPS. Its two filtered reads, each between the pixel and one
// neighbour, are the same mixes written out; mixed in linear light, as OpenGL's.
void main()
{
    const ivec2 pixel = ivec2(gl_GlobalInvocationID.xy);
    const ivec2 last = ivec2(ViewRef(push.view).pixelSize) - 1;
    if (any(greaterThan(pixel, last)))
    {
        return;
    }
    const vec4 own = imageLoad(weightsImage, pixel);
    const float right = pixel.x < last.x ? imageLoad(weightsImage, pixel + ivec2(1, 0)).a : 0.0;
    const float below = pixel.y < last.y ? imageLoad(weightsImage, pixel + ivec2(0, 1)).g : 0.0;
    const float above = own.x;
    const float left = own.z;
    if (right + below + above + left < 1e-5)
    {
        return;
    }
    const bool across = max(right, left) > max(below, above);
    const vec2 weights = across ? vec2(right, left) : vec2(below, above); // after, before
    const ivec2 axis = across ? ivec2(1, 0) : ivec2(0, 1);
    const vec3 center = imageLoad(displayCopy, pixel).rgb;
    const vec3 after = imageLoad(displayCopy, min(pixel + axis, last)).rgb;
    const vec3 before = imageLoad(displayCopy, max(pixel - axis, ivec2(0))).rgb;
    const vec3 blended = (srgbToLinear(mix(center, after, weights.x)) * weights.x + srgbToLinear(mix(center, before, weights.y)) * weights.y)
                         / (weights.x + weights.y);
    imageStore(sceneColor, pixel, vec4(linearToSrgb(blended), 1.0));
}

#endif
