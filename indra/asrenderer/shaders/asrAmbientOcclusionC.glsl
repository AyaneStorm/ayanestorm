/**
 * asrAmbientOcclusionC.glsl
 * How much of the ambient reaches each opaque pixel past the surfaces near it, from the depth:
 * the visibility bitmask (Therrien, Levesque and Gilet 2023) over slices of the hemisphere, as
 * the OpenGL renderer's VBAO (asGTAOCommonF.glsl, derived from Intel's XeGTAO, MIT licence).
 * An endless thickness gives GTAO.
 *
 * push.phase 0 measures, 1 blurs along x (occlusion into scratch), 2 along y (and back). All
 * of it in every frame, with no history: the noise repeats every 4 by 4 cells, and the blur's
 * window is a multiple of 4 cells wide, so each result averages the same 16 patterns. At half
 * resolution a cell stands for its 2 by 2 pixels' first one; the resolve blends the cells by
 * depth (asrSceneResolve.glsl's ambientOcclusion()).
 */
#version 460
#extension GL_GOOGLE_include_directive : require
#extension GL_EXT_samplerless_texture_functions : require
#include "asrSceneCommon.glsl"

layout(local_size_x = 8, local_size_y = 8) in;

layout(set = 1, binding = 3) uniform texture2D depthImage;
layout(set = 1, binding = 25, rg8) uniform readonly image2D surfaceNormals;
layout(set = 1, binding = 26, r8) uniform image2D occlusionImage;
layout(set = 1, binding = 27, r8) uniform image2D occlusionScratch;

layout(buffer_reference, std430) readonly buffer PyramidRef { float values[]; };

const float PI = 3.14159265358979;
const float HALF_PI = 0.5 * PI;
const uint SECTORS = 32u;
const uint LEVEL_MOST = 5u;
const float RADIUS_SCALE = 1.457;       // XeGTAO's: the search reaches past the radius set,
const float FALLOFF = 0.615;            // and counts less over this last share of its reach
const float SAMPLE_POWER = 2.0;         // samples gather towards the point
const float LEVEL_OFFSET = 3.3;         // depth levels: see XeGTAO's mip sampling offset
const float SCREEN_REACH = 0.25;        // of the image's height, at most: a snapshot tile's overlap
const float REACH_NONE = 2.0;           // pixels: below this nothing is measured,
const float REACH_FULL = 6.0;           // and the occlusion fades in up to this
const float BLUR_DEPTH_TOLERANCE = 0.015; // of the distance

ViewRef gView;
ivec2 gSize;    // pixels
uint gCell;     // pixels a cell is wide

float storedDepth(ivec2 pixel)
{
    return texelFetch(depthImage, pixel, 0).r;
}

// A cell's distance along the view, 0 for the sky.
float cellDistance(ivec2 cell)
{
    const float stored = storedDepth(min(cell * int(gCell), gSize - 1));
    return stored > 0.0 ? gView.projection.z / stored : 0.0;
}

// In the view's space: x right, y up, looking down -z.
vec3 viewPosition(vec2 pixel, float along)
{
    const vec2 ndc = pixel * gView.pixelSize.zw * 2.0 - 1.0 - gView.centre.xy;
    return vec3(ndc.x * along / gView.projection.x, -ndc.y * along / gView.projection.y, -along);
}

float fastAcos(float value)
{
    const float x = abs(value);
    const float result = (-0.156583 * x + HALF_PI) * sqrt(max(0.0, 1.0 - x));
    return value >= 0.0 ? result : PI - result;
}

// A slice's hemisphere runs from n - pi/2 to n + pi/2; its light counts by
// cos(theta - n) * |sin(theta)|, GTAO's measure. This is that measure's integral from 0.
float sliceIntegral(float theta, float n, vec2 sinCosN)
{
    const float arc = (sinCosN.y + 2.0 * theta * sinCosN.x - cos(2.0 * theta - n)) * 0.25;
    return theta >= 0.0 ? arc : -arc;
}

// The sectors from u0 to u1. Both ends rounded: a span under half a sector, as a flat floor's
// samples graze the edge with, counts as nothing.
uint sectorBits(float u0, float u1)
{
    const uint first = uint(round(clamp(u0, 0.0, 1.0) * float(SECTORS)));
    const uint last = uint(round(clamp(u1, 0.0, 1.0) * float(SECTORS)));
    if (last <= first)
    {
        return 0u;
    }
    const uint count = last - first;
    return count >= SECTORS ? 0xFFFFFFFFu : ((1u << count) - 1u) << first;
}

// The depth a sample reads: coarser levels farther away, which keep the farthest depth.
float sampleDepth(PyramidRef pyramid, ivec2 pixel, float pixelsAway)
{
    const uint level = uint(clamp(floor(log2(max(pixelsAway, 1.0)) - LEVEL_OFFSET + 0.5), 0.0, float(min(LEVEL_MOST, gView.pyramidLevels))));
    if (level == 0u)
    {
        return storedDepth(pixel);
    }
    const uvec2 at = uvec2(pixel) >> level;
    return pyramid.values[gView.pyramidOffset[level - 1u] + at.y * pyramidLevelSize(uint(gSize.x), level) + at.x];
}

float measure(ivec2 cell)
{
    const ivec2 pixel = min(cell * int(gCell), gSize - 1);
    const float stored = storedDepth(pixel);
    if (stored <= 0.0)
    {
        return 1.0; // the sky
    }
    // Slightly nearer, so the surface's own depth steps do not hide it.
    const float along = gView.projection.z / stored * 0.9992;
    const vec2 at = vec2(pixel) + 0.5;
    const float pixelMetres = 2.0 * along / (gView.projection.y * gView.pixelSize.y);
    const float reach = min(gView.aoRadius * RADIUS_SCALE / pixelMetres, SCREEN_REACH * gView.whole.w); // pixels
    if (reach < REACH_NONE)
    {
        return 1.0;
    }
    const float radius = reach * pixelMetres; // metres
    const vec3 position = viewPosition(at, along);
    const vec3 toEye = normalize(-position);
    const vec2 packedNormal = imageLoad(surfaceNormals, pixel).rg * 2.0 - 1.0;
    const vec3 worldNormal = octahedralDecode(packedNormal.x, packedNormal.y);
    const vec3 normal = vec3(dot(gView.viewRows[0].xyz, worldNormal), dot(gView.viewRows[1].xyz, worldNormal), dot(gView.viewRows[2].xyz, worldNormal));

    const uint slices = gView.aoLayout & 0xFFu;
    const uint steps = (gView.aoLayout >> 8) & 0xFFu;
    // Jimenez's GTAO noise: 16 directions and 4 offsets over 4 by 4 cells.
    const float turn = float((((cell.x + cell.y) & 3) << 2) + (cell.x & 3)) / 16.0;
    const float shift = float((cell.y - cell.x) & 3) / 4.0;
    const float nearest = 1.3 / reach;
    PyramidRef pyramid = PyramidRef(push.pyramid);

    float open = 0.0;
    float whole = 0.0;
    for (uint slice = 0u; slice < slices; ++slice)
    {
        const float phi = (float(slice) + turn) * PI / float(slices);
        const vec2 across = vec2(cos(phi), sin(phi)); // y up
        const vec3 direction = vec3(across, 0.0);
        const vec3 ortho = direction - dot(direction, toEye) * toEye;
        const vec3 axis = normalize(cross(ortho, toEye));
        const vec3 projected = normal - axis * dot(normal, axis);
        const float projectedLength = length(projected);
        const float cosN = clamp(dot(projected, toEye) / max(projectedLength, 1e-6), 0.0, 1.0);
        const float n = sign(dot(ortho, projected)) * fastAcos(cosN);
        const vec2 sinCosN = vec2(sin(n), cos(n));
        const float start = sliceIntegral(n - HALF_PI, n, sinCosN);
        const float total = max(sinCosN.y + n * sinCosN.x, 1e-6);
        uint hidden = 0u;
        for (uint s = 0u; s < steps; ++s)
        {
            const float jitter = fract(shift + float(slice + s * steps) * 0.6180339887498948);
            const float share = pow((float(s) + jitter) / float(steps), SAMPLE_POWER) + nearest;
            const vec2 offset = share * reach * vec2(across.x, -across.y);
            const float away = share * reach;
            for (int side = 0; side < 2; ++side)
            {
                const ivec2 there = ivec2(floor(side == 0 ? at + offset : at - offset));
                if (any(lessThan(there, ivec2(0))) || any(greaterThanEqual(there, gSize)))
                {
                    continue; // off screen: nothing is known
                }
                const float deep = sampleDepth(pyramid, there, away);
                if (deep <= 0.0)
                {
                    continue; // the sky
                }
                const vec3 delta = viewPosition(vec2(there) + 0.5, gView.projection.z / deep) - position;
                const float distance = max(length(delta), 1e-6);
                const float weight = clamp((radius - distance) / (FALLOFF * radius), 0.0, 1.0);
                if (weight <= 0.0)
                {
                    continue;
                }
                // The sample is a slab aoThickness deep: it hides what lies between its front
                // and its back. Angles are from the eye, positive on side 0.
                float front = fastAcos(clamp(dot(delta, toEye) / distance, -1.0, 1.0));
                float back = fastAcos(clamp(dot(normalize(delta - toEye * gView.aoThickness), toEye), -1.0, 1.0));
                if (side == 1)
                {
                    front = -front;
                    back = -back;
                }
                front = clamp(front, n - HALF_PI, n + HALF_PI);
                back = clamp(back, n - HALF_PI, n + HALF_PI);
                const float u0 = (sliceIntegral(front, n, sinCosN) - start) / total;
                const float u1 = mix(u0, (sliceIntegral(back, n, sinCosN) - start) / total, weight);
                hidden |= sectorBits(min(u0, u1), max(u0, u1));
            }
        }
        const float share = projectedLength * total;
        open += share * (1.0 - float(bitCount(hidden)) / float(SECTORS));
        whole += share;
    }
    const float visible = whole > 0.0 ? open / whole : 1.0;
    return mix(1.0, pow(visible, gView.aoPower), smoothstep(REACH_NONE, REACH_FULL, reach));
}

float loadSource(ivec2 cell, bool across)
{
    return across ? imageLoad(occlusionImage, cell).r : imageLoad(occlusionScratch, cell).r;
}

// Along one axis, keeping to the cell's own plane so nothing crosses a silhouette.
float blur(ivec2 cell, ivec2 size, bool across)
{
    const float centre = loadSource(cell, across);
    const float along = cellDistance(cell);
    if (along <= 0.0)
    {
        return centre;
    }
    const ivec2 axis = across ? ivec2(1, 0) : ivec2(0, 1);
    const float ahead = cellDistance(min(cell + axis, size - 1)) - along;
    const float behind = along - cellDistance(max(cell - axis, ivec2(0)));
    const float slope = abs(ahead) < abs(behind) ? ahead : behind;
    const float tolerance = BLUR_DEPTH_TOLERANCE * along;
    const int reach = int((gView.aoLayout >> 16) & 0xFFu);
    float sum = centre;
    float weights = 1.0;
    for (int i = 1; i <= reach; ++i)
    {
        const float spatial = i == reach ? 0.5 : 1.0; // the ends half: 2 * reach cells in all
        for (int side = -1; side <= 1; side += 2)
        {
            const ivec2 at = cell + axis * (i * side);
            if (any(lessThan(at, ivec2(0))) || any(greaterThanEqual(at, size)))
            {
                continue;
            }
            const float there = cellDistance(at);
            const float off = (there - (along + slope * float(i * side))) / tolerance;
            const float w = there > 0.0 ? spatial * exp(-off * off) : 0.0;
            sum += w * loadSource(at, across);
            weights += w;
        }
    }
    return sum / weights;
}

void main()
{
    gView = ViewRef(push.view);
    gSize = ivec2(gView.pixelSize.xy);
    gCell = (gView.aoLayout & AO_HALF) != 0u ? 2u : 1u;
    const ivec2 size = (gSize + int(gCell) - 1) / int(gCell); // cells
    const ivec2 cell = ivec2(gl_GlobalInvocationID.xy);
    if (any(greaterThanEqual(cell, size)))
    {
        return;
    }
    if (push.phase == 0u)
    {
        imageStore(occlusionImage, cell, vec4(measure(cell)));
    }
    else if (push.phase == 1u)
    {
        imageStore(occlusionScratch, cell, vec4(blur(cell, size, true)));
    }
    else
    {
        imageStore(occlusionImage, cell, vec4(blur(cell, size, false)));
    }
}
