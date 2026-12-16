/**
 * asrWater.glsl
 * SL water seen from above (water study, batch W1), included by asrSceneResolve.glsl under
 * ASR_WATER so it lights with the resolve's own functions. No geometry: each pixel's ray meets
 * the flat water planes (a 3 x 3 grid of regions around the camera's, the camera region's height
 * beyond it), and where the water is nearer than the opaque surface it is shaded over it.
 *
 * Phase 0 copies the lit image, which phase 1 refracts. The shading follows OpenGL's
 * waterF.glsl and waterV.glsl term by term, so EEP water keeps its look: the three scrolled
 * normal layers, its Fresnel factors from fresnel_scale and fresnel_offset, the refraction
 * offset by scale_above with its shore fade and depth test, and waterFogF.glsl's fog over what
 * is seen through the water. The fog's colour is lit by the sky and sun above the water, so
 * night water darkens; reflections are the planar one (W2) at the camera region's height, the
 * probes and the sky elsewhere.
 *
 * The default (non-classic) shading is adapted from Sierra Water by Rehan and the Sierra Water
 * contributors (https://patch.gg/rehan/sierra-water), with thanks for their fine work: the
 * per-colour measured loss through the water and the sun's loss down to the bed
 * (lake-optics.js, here scaled by the EEP fog density), and the exact air-water Fresnel
 * (filmFresnel, optics.js). Its licence:
 *
 * MIT License. Copyright (c) 2026 Rehan and Sierra Water contributors
 * Permission is hereby granted, free of charge, to any person obtaining a copy of this
 * software and associated documentation files (the 'Software'), to deal in the Software
 * without restriction, including without limitation the rights to use, copy, modify, merge,
 * publish, distribute, sublicense, and/or sell copies of the Software, and to permit persons
 * to whom the Software is furnished to do so, subject to the following conditions:
 * The above copyright notice and this permission notice shall be included in all copies or
 * substantial portions of the Software.
 * THE SOFTWARE IS PROVIDED 'AS IS', WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED,
 * INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR
 * PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE
 * FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR
 * OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER
 * DEALINGS IN THE SOFTWARE.
 */
layout(set = 1, binding = 28, rgba16f) uniform writeonly image2D refractionCopy;
layout(set = 1, binding = 29) uniform texture2D refractionImage;
// The ripple grid (RIPPLE_SIZE in asratmosphere.h): x the height now, y the step before, in
// metres. A world cell lives at its index modulo the size; steps go A to B, then B to A
// (one image of two layers: Metal names textures only up to index 30).
layout(set = 1, binding = 30, rgba32f) uniform image3D ripples; // layer 0: A, 1: B

const int RIPPLE_SIZE = 256;
const float RIPPLE_CELL = 0.25;          // metres
const float RIPPLE_COURANT2 = 0.09;      // (speed x step / cell)^2: 2.7 m/s at 120 steps a second
const float RIPPLE_DAMPING = 0.996;      // per step: a wake fades over a few seconds
const float RIPPLE_DEPTH = 0.06;         // metres a source pushes the water down at its centre
const float RIPPLE_SLOPE_SCALE = 1.5;    // ripple slopes into the EEP wave normals
const float WAVE_SCATTER_SLOPE = 4.0;    // wave slope toward the eye at which the light through is full
const float WAVE_SCATTER_SUN = 0.5;      // the sun's light through a wave, looking against it
const float WAVE_SCATTER_SKY = 0.3;      // the sky's light through a wave

const float PLANAR_SHIFT_SCALE = 0.3;    // the waves' shift of the planar reflection, of their reflected ray's: the EEP normal maps are steep
const float PLANAR_SHIFT_MAX = 0.03;     // uv: its largest
#ifdef ASR_WATER_CLASSIC
const float PLANAR_MIRROR = 1.0;
#else
const float PLANAR_MIRROR = 0.88;        // Sierra Water's mirror, a little darker than the scene
#endif

const float WATER_FOG_LIGHT_CLAMP = 0.3; // LLSettingsVOWater::WATER_FOG_LIGHT_CLAMP
const uint WATER_NO_TEXTURE = 0xFFFFFFFFu; // NO_SKY_TEXTURE
const uint WATER_SPECTRUM_SLOT = 65535u;   // asratmosphere.h: the wave spectrum's slopes, bindless
const uint WATER_FOCUS_SLOT = 65534u;      // asratmosphere.h: the light its short band focuses
const int WAVE_FOCUS_SIZE = 256;

// The water height over a world point.
float waterHeightAt(AtmosphereRef a, vec2 xy)
{
    const vec2 cell = floor((xy - a.waterGrid.xy) / a.waterGrid.z);
    if (any(lessThan(cell, vec2(0.0))) || any(greaterThanEqual(cell, vec2(3.0))))
    {
        return a.waterGrid.w;
    }
    const uint i = uint(cell.y) * 3u + uint(cell.x);
    return a.waterHeights[i >> 2][i & 3u];
}

// How far along the ray the nearest water seen from above lies, or -1; its height.
float waterHit(AtmosphereRef a, vec3 camera, vec3 direction, out float height)
{
    float best = -1.0;
    height = 0.0;
    if (direction.z >= 0.0)
    {
        return best;
    }
    for (uint i = 0u; i < 10u; ++i)
    {
        const float h = i < 9u ? a.waterHeights[i >> 2][i & 3u] : a.waterGrid.w;
        if (camera.z <= h)
        {
            continue;
        }
        // The water is a sphere about the sky's planet centre (camera height above sea level
        // plus the planet's radius, both km), so it meets the sky's horizon exactly; a flat
        // plane left the sky's ground showing as a band below it. Written so that the huge
        // radius cancels without float error: c = D^2 - r^2 = (D - r)(D + r).
        const float centre = (a.absorptionExtinction.w + a.rayleighScattering.w) * 1000.0;
        const float above = camera.z - h;
        const float c = above * (2.0 * centre - above);
        const float b = direction.z * centre;
        const float disc = b * b - c;
        if (disc < 0.0)
        {
            continue; // above the sea's horizon
        }
        const float t = c / (-b + sqrt(disc));
        if ((best >= 0.0 && t >= best) || abs(waterHeightAt(a, camera.xy + direction.xy * t) - h) > 1e-3)
        {
            continue;
        }
        best = t;
        height = h;
    }
    return best;
}

vec3 waveLayer(ivec2 pixel, AtmosphereRef a, vec2 uv, vec2 uvDx, vec2 uvDy);

// The long wave layers' slope at a world point (waterV.glsl's big and second little wave).
vec4 spectrumSlopes(ivec2 pixel, vec2 p, float length_, vec2 dx, vec2 dy);

// The waves' slope at a world point, unfiltered: Sierra's spectrum when there is one (its two
// bands, as caustics.js moves the bed's light with both), else the EEP layers.
vec2 causticSlope(ivec2 pixel, AtmosphereRef w, vec2 xy)
{
#ifndef ASR_WATER_CLASSIC
    if (w.waterSpectrum != 0ul)
    {
        const vec2 along = w.windRipple.zw;
        const vec2 across = vec2(-along.y, along.x);
        const vec2 p = mat2(along.x, across.x, along.y, across.y) * xy;
        const vec2 s = (spectrumSlopes(pixel, p, 26.4, vec2(0.0), vec2(0.0)).rg + spectrumSlopes(pixel, p, 5.82, vec2(0.0), vec2(0.0)).ba) *
                       ((0.55 + 0.75 * w.windStrength) / 0.35); // undoes CAUSTIC_STRENGTH, meant for the steeper maps
        return along * s.x + across * s.y;
    }
#endif
    xy.x += (cos(xy.x * 0.08) + sin(xy.y * 0.02)) * 6.0;
    const vec3 a = waveLayer(pixel, w, xy * 0.04 + w.waterWaves.xy * 0.055, vec2(0.0), vec2(0.0));
    const vec3 b = waveLayer(pixel, w, xy * vec2(0.1, 0.2) + w.waterWaves.xy * 0.1, vec2(0.0), vec2(0.0));
    return a.xy / max(a.z, 0.2) + 0.6 * b.xy / max(b.z, 0.2);
}

// Caustics (after Sierra Water's receiver-space caustics, caustics.js): the sun refracted
// by the waves above a bed point at this depth lands displaced by the wave slope; where
// neighbouring rays converge the bed is brighter, where they spread darker. The light kept
// is 1 / |det J| of that mapping, J from the slope's change across 25 cm at the entry point.
const float CAUSTIC_BEND = 0.25;     // ray tilt per unit of normal slope (1 - 1/1.333)
const float CAUSTIC_STRENGTH = 0.35; // the normal maps' slopes are steeper than the water's
float causticFocus(ivec2 pixel, AtmosphereRef w, vec2 bed, float depth, vec3 sunDown)
{
    const vec2 entry = bed + sunDown.xy / sunDown.z * depth;
    const float e = 0.25;
    const vec2 s0 = causticSlope(pixel, w, entry);
    const vec2 sx = (causticSlope(pixel, w, entry + vec2(e, 0.0)) - s0) / e;
    const vec2 sy = (causticSlope(pixel, w, entry + vec2(0.0, e)) - s0) / e;
    const float k = CAUSTIC_BEND * CAUSTIC_STRENGTH * min(depth, 4.0);
    const float det = (1.0 + k * sx.x) * (1.0 + k * sy.y) - k * sx.y * k * sy.x;
    return clamp(1.0 / max(abs(det), 0.25), 0.0, 4.0);
}

// How much of the caustics' contrast a bed this deep keeps: none at the waterline, full to 2 m,
// then falling as the focused light spreads (42% at 5 m, 18% at 8 m), never a sudden edge.
float causticDepthFade(float bedDepth)
{
    return smoothstep(0.05, 0.4, bedDepth) * exp(-max(bedDepth - 2.0, 0.0) / 3.5);
}

// A ray's point on the plane at height h, for the texture steps one pixel over.
vec2 planePoint(vec3 camera, vec3 direction, float h, vec2 fallback)
{
    return direction.z < -1e-6 ? camera.xy + direction.xy * ((h - camera.z) / direction.z) : fallback;
}

// One of the normal map's layers, blended with the day cycle's next map.
vec3 waveLayer(ivec2 pixel, AtmosphereRef a, vec2 uv, vec2 uvDx, vec2 uvDy)
{
    vec3 n = sampleBits(pixel, a.waterNormalTexture, uv, uvDx, uvDy).xyz * 2.0 - 1.0;
    if (a.waterBlend > 0.0)
    {
        n = mix(n, sampleBits(pixel, a.waterNormalTextureNext, uv, uvDx, uvDy).xyz * 2.0 - 1.0, a.waterBlend);
    }
    return n;
}

// The wave spectrum's slopes (rg: the 26.4 m band, ba: the 5.82 m band) at world metres `p`
// in the wind's frame, with `dx`, `dy` the footprint of a pixel there.
vec4 spectrumSlopes(ivec2 pixel, vec2 p, float length_, vec2 dx, vec2 dy)
{
    return sampleBits(pixel, WATER_SPECTRUM_SLOT | (1u << 28), p / length_, dx / length_, dy / length_); // UISampler::LinearWrap
}

// Sierra Water's surfaceWind() (optics.js), its open lake (reach 1, full exposure): the long
// band's slope, the short band over it shifted by the long one, a rotated finer band down to a
// metre, the crossing chop, and the rare steep ridges where crossing seas align. longSlope is
// the long waves alone, for the sun's glitter path. `amount` is the wind's.
vec2 surfaceWind(ivec2 pixel, vec2 p, vec2 dx, vec2 dy, float amount, out vec2 longSlope)
{
    vec2 macro = spectrumSlopes(pixel, p, 26.4, dx, dy).rg;
    const vec2 q = p + 0.16 * macro;
    vec2 micro = spectrumSlopes(pixel, q, 5.82, dx, dy).ba;
    const mat2 rotation = mat2(0.891, 0.454, -0.454, 0.891);
    const vec2 fine = spectrumSlopes(pixel, rotation * (q + 0.061 * micro), 0.962, rotation * dx, rotation * dy).ba;
    const mat2 chop = mat2(0.2079, 0.9781, -0.9781, 0.2079);
    const vec2 bent = q + 0.124 * micro + 0.016 * fine;
    // Their crossing waves' phase across the open basin, constants dropped: sheared and turned,
    // read 2.05 levels blurrier (their bias).
    const mat2 shear = mat2(2.3, 0.0, 1.32, 1.24);
    const vec2 channel = chop * (shear * bent);
    const vec4 crossing = spectrumSlopes(pixel, channel, 26.4, chop * (shear * dx) * 4.14, chop * (shear * dy) * 4.14);
    const vec2 groupTilt = micro;
    micro += 0.802 * transpose(chop) * crossing.ba;
    macro *= 0.73 * vec2(0.95, 1.05);
    vec2 secondary = transpose(chop) * crossing.rg;
    secondary.y += 0.5544 * secondary.x;
    macro += secondary * vec2(0.6505, 0.3109) * vec2(0.855, 1.254) - 0.449 * macro;
    longSlope = (macro + groupTilt * 0.14) * amount * 0.879;
    vec2 ripples = (0.468 * micro + transpose(rotation) * fine * 0.456) * 0.855;
    const float ridges = smoothstep(0.0114, 0.0324, dot(ripples, ripples));
    ripples += ridges * ripples * vec2(0.13, 0.31);
    return (macro + ripples) * amount;
}

// The eye depth of the opaque surface at a pixel; 0 for the sky.
// The world cell of a grid texel inside the window centred on a camera cell.
vec2 rippleWorldCell(ivec2 texel, vec2 cameraCell)
{
    const vec2 low = cameraCell - float(RIPPLE_SIZE / 2);
    return low + mod(vec2(texel) - low, float(RIPPLE_SIZE));
}

float rippleHeight(bool fromA, ivec2 texel)
{
    texel &= RIPPLE_SIZE - 1;
    return imageLoad(ripples, ivec3(texel, fromA ? 0 : 1)).x;
}

// A cell's heights before a step; a frame's first step reads cells new to the window as flat.
vec2 rippleState(AtmosphereRef w, bool fromA, ivec2 texel, vec2 cell, uint stepIndex)
{
    if (stepIndex == 0u && any(greaterThan(abs(cell + 0.5 - w.rippleCells.zw), vec2(float(RIPPLE_SIZE / 2) - 1.0))))
    {
        return vec2(0.0);
    }
    texel &= RIPPLE_SIZE - 1;
    return imageLoad(ripples, ivec3(texel, fromA ? 0 : 1)).xy;
}

// One wave equation step (phases 2 and up): cells new to the window start flat, the window's
// border holds the water flat, and sources crossing the water push it down.
void rippleStep(AtmosphereRef w, ivec2 texel, uint stepIndex)
{
    const bool fromA = (stepIndex & 1u) == 0u;
    const vec2 cell = rippleWorldCell(texel, w.rippleCells.xy);
    const vec2 fromWindow = abs(cell + 0.5 - w.rippleCells.xy);
    const vec2 state = rippleState(w, fromA, texel, cell, stepIndex);
    float next = 0.0;
    if (all(lessThan(fromWindow, vec2(float(RIPPLE_SIZE / 2) - 1.0))))
    {
        float sum = 0.0;
        for (int k = 0; k < 4; ++k)
        {
            const ivec2 o = ivec2(k == 0 ? 1 : k == 1 ? -1 : 0, k == 2 ? 1 : k == 3 ? -1 : 0);
            sum += rippleState(w, fromA, texel + o, cell + vec2(o), stepIndex).x;
        }
        next = (2.0 * state.x - state.y + RIPPLE_COURANT2 * (sum - 4.0 * state.x)) * RIPPLE_DAMPING;
    }
    const vec2 xy = (cell + 0.5) * RIPPLE_CELL;
    const float height = waterHeightAt(w, xy);
    for (uint i = 0u; i < min(w.rippleSourceCount, 16u); ++i)
    {
        const vec4 s = w.rippleSources[i];
        const float dz = s.z - height;
        const float r2 = s.w * s.w - dz * dz;
        const float d2 = dot(xy - s.xy, xy - s.xy);
        if (r2 > 0.0 && d2 < r2)
        {
            const float f = 1.0 - d2 / r2;
            next = min(next, mix(next, -RIPPLE_DEPTH * f, 0.5 * f));
        }
    }
    next = clamp(next, -0.5, 0.5);
    if (fromA)
    {
        imageStore(ripples, ivec3(texel, 1), vec4(next, state.x, 0.0, 0.0));
    }
    else
    {
        imageStore(ripples, ivec3(texel, 0), vec4(next, state.x, 0.0, 0.0));
    }
}

// The ripples' slope at a world point (bilinear heights, central differences), fading out
// towards the window's edge.
vec2 rippleSlope(AtmosphereRef w, vec2 xy)
{
    const vec2 g = xy / RIPPLE_CELL - 0.5;
    const vec2 edge = abs(g + 0.5 - (w.rippleCells.xy + 0.5)) / float(RIPPLE_SIZE / 2);
    const float fade = 1.0 - smoothstep(0.7, 0.95, max(edge.x, edge.y));
    if (fade <= 0.0)
    {
        return vec2(0.0);
    }
    const ivec2 i = ivec2(floor(g));
    const vec2 f = g - floor(g);
    float h[4][4];
    for (int y = 0; y < 4; ++y)
    {
        for (int x = 0; x < 4; ++x)
        {
            h[y][x] = rippleHeight(true, i + ivec2(x - 1, y - 1));
        }
    }
    // Central-difference slopes at the four texels around the point, then bilinear.
    vec2 s00 = vec2(h[1][2] - h[1][0], h[2][1] - h[0][1]);
    vec2 s10 = vec2(h[1][3] - h[1][1], h[2][2] - h[0][2]);
    vec2 s01 = vec2(h[2][2] - h[2][0], h[3][1] - h[1][1]);
    vec2 s11 = vec2(h[2][3] - h[2][1], h[3][2] - h[1][2]);
    const vec2 s = mix(mix(s00, s10, f.x), mix(s01, s11, f.x), f.y);
    return s * (0.5 / RIPPLE_CELL) * fade;
}

float opaqueDepth(ViewRef view, ivec2 pixel)
{
    const float stored = texelFetch(sampler2D(depthImage, samplers[SHADOW_GATHER_SAMPLER]), pixel, 0).r;
    return stored > 0.0 ? view.projection.z / stored : 0.0;
}

const uint WATER_PHASE_REFLECTION = 0x100u; // push.phase: the planar reflection's light

// The wave spectrum (Sierra Water, spectrum.js; asratmosphere.h): advanced, transformed by
// rows then columns (one workgroup of 64 a line, a 128-point FFT in shared memory), then its
// slopes, which the device copies into the last bindless slot and filters into mips.
const uint WATER_PHASE_SPECTRUM = 0x200u; // + 0 rows, + 1 columns, + 2 slopes
const int SPECTRUM_N = 128;
const vec2 SPECTRUM_LENGTHS = vec2(26.4, 5.82);

layout(buffer_reference, std430) buffer SpectrumRef
{
    vec4 seeds[SPECTRUM_N * SPECTRUM_N];  // each band's complex amplitude
    vec2 field[SPECTRUM_N * SPECTRUM_N];  // band 0 real, band 1 imaginary
    uvec2 slopes[SPECTRUM_N * SPECTRUM_N]; // half floats: band 0 xy, band 1 xy
    uint focus[WAVE_FOCUS_SIZE * WAVE_FOCUS_SIZE / 4]; // bytes: the focused light
};

shared vec2 spectrumLine[SPECTRUM_N];

// Both bands' heights at a mode and time packed in one complex value: each band's field is
// H(k) = (A(k, t) + conj(A(-k, t))) / 2, real by symmetry, so one transform carries the two.
vec2 spectrumAdvance(SpectrumRef s, ivec2 at, float clock)
{
    const vec2 modes = vec2((at + SPECTRUM_N / 2) % SPECTRUM_N - SPECTRUM_N / 2);
    if (dot(modes, modes) >= float(SPECTRUM_N * SPECTRUM_N) * 0.45 * 0.45)
    {
        return vec2(0.0);
    }
    const vec2 k = (6.283185307 * length(modes)) / SPECTRUM_LENGTHS;
    const vec2 omega = sqrt(9.81 * k + 0.000074 * k * k * k);
    const vec4 a = s.seeds[at.y * SPECTRUM_N + at.x];
    const ivec2 back = (ivec2(SPECTRUM_N) - at) % SPECTRUM_N;
    const vec4 b = s.seeds[back.y * SPECTRUM_N + back.x];
    const vec2 c = cos(omega * clock), si = sin(omega * clock);
    const vec2 re = 0.5 * ((a.xz + b.xz) * c + (a.yw + b.yw) * si);
    const vec2 im = 0.5 * ((a.yw - b.yw) * c - (a.xz - b.xz) * si);
    return vec2(re.x - im.y, im.x + re.y);
}

uint bitReverse7(uint i)
{
    return bitfieldReverse(i) >> 25;
}

// The inverse transform of spectrumLine, in place: radix 2, the input in bit-reversed order.
void spectrumTransform(uint thread)
{
    for (uint m = 2u; m <= uint(SPECTRUM_N); m <<= 1)
    {
        const uint half_ = m >> 1;
        const uint j = thread % half_;
        const uint i0 = (thread / half_) * m + j;
        const float angle = 6.283185307 * float(j) / float(m);
        const vec2 w = vec2(cos(angle), sin(angle));
        const vec2 u = spectrumLine[i0];
        const vec2 x = spectrumLine[i0 + half_];
        const vec2 v = vec2(x.x * w.x - x.y * w.y, x.x * w.y + x.y * w.x);
        barrier();
        spectrumLine[i0] = u + v;
        spectrumLine[i0 + half_] = u - v;
        barrier();
    }
}

void spectrumPhase(AtmosphereRef w, uint step)
{
    if (w.waterSpectrum == 0ul)
    {
        return;
    }
    SpectrumRef s = SpectrumRef(w.waterSpectrum);
    const uint thread = gl_LocalInvocationIndex; // 64 a workgroup
    const int line = int(gl_WorkGroupID.x);
    if (step == 3u)
    {
        // dive.js gather: the light the short band focuses, from the change of its slopes over
        // 0.145 m, a byte a texel over its 5.82 m tile, four texels a thread.
        const ivec2 q = ivec2(gl_GlobalInvocationID.xy);
        if (q.x >= WAVE_FOCUS_SIZE / 4 || q.y >= WAVE_FOCUS_SIZE)
        {
            return;
        }
        const float force = 0.55 + 0.75 * w.windStrength;
        const vec2 offset = vec2(0.145, 0.126) / SPECTRUM_LENGTHS.y;
        uint packed = 0u;
        for (int k = 0; k < 4; ++k)
        {
            const vec2 v = (vec2(q.x * 4 + k, q.y) + 0.5) / float(WAVE_FOCUS_SIZE);
            const vec2 a = sampleBits(q, WATER_SPECTRUM_SLOT | (1u << 28), v, vec2(0.0), vec2(0.0)).ba;
            const vec2 b = sampleBits(q, WATER_SPECTRUM_SLOT | (1u << 28), v + offset, vec2(0.0), vec2(0.0)).ba;
            const float gain = smoothstep(0.024, 0.38, force * dot(b - a, vec2(1.0, 0.7)));
            packed |= uint(round(gain * 255.0)) << (8 * k);
        }
        s.focus[q.y * (WAVE_FOCUS_SIZE / 4) + q.x] = packed;
        return;
    }
    if (step == 2u)
    {
        // Slopes by central differences, as spectrum.js's derivatives pass (its 1.1 gain
        // included), per metre of world: band 0 then band 1.
        const ivec2 p = ivec2(gl_GlobalInvocationID.xy);
        if (p.x >= SPECTRUM_N || p.y >= SPECTRUM_N)
        {
            return;
        }
        const ivec2 x0 = ivec2((p.x + SPECTRUM_N - 1) % SPECTRUM_N, p.y), x1 = ivec2((p.x + 1) % SPECTRUM_N, p.y);
        const ivec2 y0 = ivec2(p.x, (p.y + SPECTRUM_N - 1) % SPECTRUM_N), y1 = ivec2(p.x, (p.y + 1) % SPECTRUM_N);
        const vec2 dx = s.field[x0.y * SPECTRUM_N + x0.x] - s.field[x1.y * SPECTRUM_N + x1.x];
        const vec2 dy = s.field[y0.y * SPECTRUM_N + y0.x] - s.field[y1.y * SPECTRUM_N + y1.x];
        const vec2 k = 1.1 * float(SPECTRUM_N) / SPECTRUM_LENGTHS;
        s.slopes[p.y * SPECTRUM_N + p.x] = uvec2(packHalf2x16(vec2(dx.x, dy.x) * k.x), packHalf2x16(vec2(dx.y, dy.y) * k.y));
        return;
    }
    for (uint h = 0u; h < 2u; ++h)
    {
        const uint i = thread + h * 64u;
        const ivec2 at = step == 0u ? ivec2(i, line) : ivec2(line, i);
        const vec2 value = step == 0u ? spectrumAdvance(s, at, w.spectrumClock) : s.field[at.y * SPECTRUM_N + at.x];
        spectrumLine[bitReverse7(i)] = value;
    }
    barrier();
    spectrumTransform(thread);
    for (uint h = 0u; h < 2u; ++h)
    {
        const uint i = thread + h * 64u;
        const ivec2 at = step == 0u ? ivec2(i, line) : ivec2(line, i);
        s.field[at.y * SPECTRUM_N + at.x] = spectrumLine[i];
    }
}

// The planar reflection's light, a texel of it (asrProbes.glsl's PlanarRef): its surface lit
// as the screen lights one (the main view's shadow maps, the sky's and probes' ambient), seen
// through the air between the water and it. Written over its color and normal, exposed.
void lightReflection(ViewRef view, uvec2 texel)
{
    ProbesRef probes = ProbesRef(view.probes);
    const uvec2 size = planarSize(view);
    if (probes.planar == 0ul || any(greaterThanEqual(texel, size)))
    {
        return;
    }
    PlanarRef planar = PlanarRef(probes.planar);
    const uint count = size.x * size.y;
    const uint i = texel.y * size.x + texel.x;
    const float distance = uintBitsToFloat(planar.words[i + 2u * count]);
    if (distance <= 0.0)
    {
        return;
    }
    const float height = probes.gridOrigin.w;
    const vec2 uv = (vec2(texel) + 0.5) / vec2(size);
    vec3 direction = viewDirection(view, uv * 2.0 - 1.0);
    direction.z = -direction.z; // from the mirrored eye
    const vec3 point = planarEye(view, height) + direction * distance;
    const vec3 base = srgbToLinear(unpackUnorm4x8(planar.words[i]).rgb);
    const vec4 packed = unpackUnorm4x8(planar.words[i + count]);
    const vec3 normal = normalize(packed.xyz * 2.0 - 1.0);
    const vec2 shadow = sunMoonShadow(point - view.camera.xyz, normal, -direction);
    findProbes(point, normal);
    gAmbientOcclusion = 1.0;
    const vec3 irradiance = surfaceIrradiance(probeAmbient(normal), normal, shadow);
    ExposureRef e = ExposureRef(view.exposure);
    const float exposure = max(e.exposure, 1e-20);
    vec3 lit = mix(base * irradiance * (1.0 / ATMOSPHERE_PI), base / exposure, packed.a);
    // The air from the water to the surface; the water's own shading adds the eye's side.
    const float toWater = max(view.camera.z - height, 0.0) / max(direction.z, 1e-4);
    lit = applyAerial(loadAtmosphere(view.atmosphere), lit, uv, max(distance - toWater, 0.0));
    lit = min(lit * exposure, vec3(60000.0));
    planar.words[i] = packHalf2x16(lit.rg);
    planar.words[i + count] = packHalf2x16(vec2(lit.b, 1.0));
}

// The planar reflection where the water shows it, filtered: rgb radiance, a its cover (0 where
// it holds nothing: the sky).
vec4 planarReflection(ViewRef view, vec2 uv)
{
    ProbesRef probes = ProbesRef(view.probes);
    PlanarRef planar = PlanarRef(probes.planar);
    const uvec2 size = planarSize(view);
    const uint count = size.x * size.y;
    const vec2 at = clamp(uv, vec2(0.0), vec2(1.0)) * vec2(size) - 0.5;
    const ivec2 low = ivec2(floor(at));
    const vec2 part = at - vec2(low);
    vec4 sum = vec4(0.0);
    for (uint k = 0u; k < 4u; ++k)
    {
        const ivec2 t = clamp(low + ivec2(k & 1u, k >> 1), ivec2(0), ivec2(size) - 1);
        const float weight = ((k & 1u) != 0u ? part.x : 1.0 - part.x) * ((k >> 1) != 0u ? part.y : 1.0 - part.y);
        const uint i = uint(t.y) * size.x + uint(t.x);
        if (uintBitsToFloat(planar.words[i + 2u * count]) > 0.0)
        {
            sum += weight * vec4(unpackHalf2x16(planar.words[i]), unpackHalf2x16(planar.words[i + count]).x, 1.0);
        }
    }
    sum.rgb /= max(ExposureRef(view.exposure).exposure, 1e-20);
    return sum;
}

// ---- The view below the water (Sierra Water, MIT: dive.js underWindow, waterline.js) ----

const uint WATER_PHASE_UNDER = 0x300u; // push.phase: after phase 1, over its shading
const float WATER_LENS = 0.204;        // their portRadius: the lens the waterline crosses, metres
const float WATERLINE_SPAN = 4.5;      // pixels either side of the line the film blends over

// The waves' height at a world point: both spectrum bands, bilinear, as the shading scales them.
float spectrumHeight(AtmosphereRef w, vec2 xy)
{
#ifndef ASR_WATER_CLASSIC
    if (w.waterSpectrum != 0ul)
    {
        SpectrumRef s = SpectrumRef(w.waterSpectrum);
        const vec2 along = w.windRipple.zw;
        const vec2 across = vec2(-along.y, along.x);
        const vec2 p = mat2(along.x, across.x, along.y, across.y) * xy;
        float h = 0.0;
        for (int band = 0; band < 2; ++band)
        {
            const vec2 at = p / SPECTRUM_LENGTHS[band] * float(SPECTRUM_N) - 0.5;
            const ivec2 low = ivec2(floor(at));
            const vec2 part = at - vec2(low);
            for (int k = 0; k < 4; ++k)
            {
                const ivec2 t = (low + ivec2(k & 1, k >> 1)) & (SPECTRUM_N - 1);
                const vec2 f = s.field[t.y * SPECTRUM_N + t.x];
                h += ((k & 1) != 0 ? part.x : 1.0 - part.x) * ((k >> 1) != 0 ? part.y : 1.0 - part.y) * (band == 0 ? f.x : f.y);
            }
        }
        return h * PLANAR_MIRROR * (0.55 + 0.75 * w.windStrength);
    }
#endif
    return 0.0;
}

// The water's surface over a point, with the waves.
float waterSurfaceAt(AtmosphereRef w, vec2 xy)
{
    return waterHeightAt(w, xy) + spectrumHeight(w, xy);
}

// The lens point's height for a pixel: the eye moved along the camera's up by the row's place.
float lensHeight(ViewRef view, vec2 ndc)
{
    return view.camera.z - ndc.y * WATER_LENS * view.viewRows[1].z;
}

vec3 fleckHash(vec3 p)
{
    p = fract(p * vec3(0.1031, 0.1030, 0.0973));
    p += dot(p, p.yxz + 33.33);
    return fract((p.xxy + p.yxx) * p.zyx);
}

// Specks floating in the water (dive.js fleck()): one per cell of a grid `scale` cells a metre,
// the ray walked through 8 cells, each speck a small disc fading with distance, drifting with
// the wind and sinking slowly.
float fleck(vec3 eye, vec3 drift, vec3 direction, float dist, float scale)
{
    const vec3 eye0 = eye - drift;
    float t = 0.0;
    float bits = 0.0;
    for (int i = 0; i < 8; ++i)
    {
        const vec3 pos = (eye0 + direction * t) * scale;
        const vec3 cell = floor(pos);
        const vec3 seed = fleckHash(cell);
        const vec3 orb = (cell + 0.08 + 0.84 * seed) / scale - eye0;
        const float along = dot(orb, direction);
        const float d = length(orb - direction * along);
        const float rad = (0.00058 + 0.00182 * seed.y) * (1.0 + 0.27 * t);
        bits += (1.0 - smoothstep(0.16 * rad, rad, d)) * smoothstep(0.04, 0.6, along) * (1.0 - smoothstep(dist * 0.95, dist, along)) /
                (1.0 + 0.85 * along * along);
        const vec3 steps = (step(vec3(0.0), direction) - fract(pos)) / (direction + vec3(1e-5));
        t += max(1e-4, min(steps.x, min(steps.y, steps.z)) / scale + 1e-5);
    }
    return bits;
}

// What a ray from the eye below the water sees: Snell's window or the bed, the light lost on
// the way, and the water's own light scattered in, with shafts where the waves focus the sun.
vec3 underwaterColour(ViewRef view, AtmosphereRef w, ivec2 pixel, vec3 eye, vec3 direction, float surface)
{
    ExposureRef e = ExposureRef(view.exposure);
    const Atmosphere atmosphere = loadAtmosphere(view.atmosphere);
    const float exposure = max(e.exposure, 1e-20);
    const vec3 up = vec3(0.0, 0.0, 1.0);
    const float sunDownCos = sqrt(max(1.0 - (1.0 - e.sunDirection.z * e.sunDirection.z) / (1.333 * 1.333), 0.04));
    const vec3 sunDown = vec3(-e.sunDirection.xy / 1.333, -sunDownCos); // the sun's travel below the water
    const float sunUp = smoothstep(0.0, 0.15, e.sunDirection.z);
    const bool waves = w.waterNormalTexture != WATER_NO_TEXTURE || w.waterSpectrum != 0ul;

    const float along = dot(direction, -view.viewRows[2].xyz);
    const float behind = opaqueDepth(view, pixel);
    const float tOpaque = behind > 0.0 ? behind / max(along, 1e-4) : 1e6;
    const float tSurface = direction.z > 1e-4 ? (surface - eye.z) / direction.z : 1e6;
    const float t = min(min(tOpaque, tSurface), 1e3);
    const float lakeLoss = w.waterFog.w * 0.0202;
    // Sierra's values are display values for a day's light: times the sun's light / pi here.
    // `light` is their daylight (0 at night), `shelf` their shallow sandy water: they take it
    // from the bed's depth under the eye, unknown here, so from the eye's depth plus a metre.
    const vec3 sunScale = e.sunLight * (1.0 / ATMOSPHERE_PI);
    const float light = sunUp;
    const float shelf = clamp((4.6 - (surface - eye.z + 1.0)) / 3.6, 0.0, 1.0);
    bool scenery = false; // a surface under the water, not the surface's underside

    vec3 base;
    if (tSurface < tOpaque)
    {
        // Snell's window (underWindow): the world above through the waves inside the critical
        // angle, the water's own reflection outside it, their Fresnel between.
        const vec3 hit = eye + direction * tSurface;
        const vec3 n = waves ? normalize(vec3(causticSlope(pixel, w, hit.xy) * CAUSTIC_STRENGTH, 1.0)) : up;
        const float c = clamp(dot(direction, n), 0.0, 1.0);
        const float ct = sqrt(max(0.0, 1.0 - 1.333 * 1.333 * (1.0 - c * c)));
        const float fs = (1.333 * c - ct) / max(0.001, 1.333 * c + ct);
        const float fp = (c - 1.333 * ct) / max(0.001, c + 1.333 * ct);
        const float f = mix(1.0, 0.5 * (fs * fs + fp * fp), smoothstep(0.001, 0.103, ct));
        vec3 outside = vec3(0.0);
        if (ct > 0.001)
        {
            const vec3 exitRay = refract(direction, -n, 1.333);
            const vec4 clip = view.viewProjection * vec4(hit + exitRay * 36.0, 1.0);
            const vec2 at = clip.w > 1e-4 ? clip.xy / clip.w * 0.5 + 0.5 : vec2(-1.0);
            const float rim = max(abs(at.x - 0.5), abs(at.y - 0.5));
            const float inside = 1.0 - smoothstep(0.441, 0.5, rim);
            const vec3 sky = environmentSky(atmosphere, exitRay);
            outside = sky;
            if (inside > 0.0)
            {
                const vec3 seen = textureLod(sampler2D(refractionImage, samplers[SHADOW_GATHER_SAMPLER]), at, 0.0).rgb / exposure;
                outside = mix(sky, seen, inside);
            }
        }
        // Reflected down (underWindow's bedColor where their mirror finds nothing: no mirror of the
        // bed here): the water's body, plus the warm return from sunlit shallows toward the sun.
        const vec3 r = reflect(direction, n);
        const vec3 soft = mix(vec3(0.018, 0.052, 0.063), vec3(0.133, 0.136, 0.058), shelf);
        const vec3 bedColour = sunScale * (vec3(0.006, 0.053, 0.066) + soft * light * (0.278 + 0.63 * pow(clamp(dot(-r, e.sunDirection), 0.0, 1.0), 9.0)));
        base = mix(outside, bedColour, f);
        // Forward scatter under the surface and the flash at the edge of total reflection.
        const float back = clamp(dot(direction, -refract(-e.sunDirection, up, 0.7502)), 0.0, 1.0);
        const float flash = clamp(dot(direction, -refract(-e.sunDirection, n, 0.7502)), 0.0, 1.0);
        const float silver = pow(back, 10.0) * (0.106 + 0.77 * (1.0 - ct) * (1.0 - ct)) + 0.33 * pow(flash, 114.0);
        base += sunScale * light * vec3(1.01, 0.969, 0.655) * silver * mix(0.32, 1.18, smoothstep(0.45, 0.81, c));
    }
    else
    {
        // The bed or anything under the water: its sunlight lost on the way down, and caustics.
        const vec3 point = eye + direction * t;
        const float bedDepth = max(surface - point.z, 0.0);
        base = texelFetch(sampler2D(refractionImage, samplers[SHADOW_GATHER_SAMPLER]), pixel, 0).rgb / exposure;
        scenery = true;
#ifndef ASR_WATER_CLASSIC
        const float shade = sunMoonShadow(point - view.camera.xyz, up, -direction).x;
        const float causticFade = causticDepthFade(bedDepth) * sunUp * shade;
        if (causticFade > 0.0 && waves)
        {
            base *= mix(1.0, causticFocus(pixel, w, point.xy, bedDepth, -sunDown), causticFade);
        }
#endif
    }

    // The water between (dive.js gather, for a clear lake: no silt, hull, wake, inlet or rapids).
    const float depth = min(36.0, t);
    const float h = max(0.0, surface - (eye.z + direction.z * depth));
    const vec3 sunRay = -refract(-e.sunDirection, up, 0.7502);
    const vec2 refraction = sunRay.xy / max(0.001, sunRay.z);
    const float scatteringCosine = clamp(dot(direction, sunRay), -1.0, 1.0);
    const float forward = max(0.0, scatteringCosine);
    // Their lake loss (lake-optics.js) scaled by the EEP fog density as the shading above does:
    // turbidity 1 is their clear lake.
    const float turbidity = lakeLoss / 0.353;
    const vec3 lakeAbsorption = vec3(0.298, 0.058, 0.044);
    const vec3 lakeExtinction = lakeAbsorption + 0.22;
    const float incoming = h * mix(1.193, 1.0 / max(sunRay.z, 0.05), light);
    const vec3 tau = (lakeAbsorption * (depth + incoming) + 0.22 * depth + 0.03 * h) * turbidity;
    const vec3 beta = lakeExtinction * turbidity;
    const float point = 0.5 + 0.5 * direction.z;
    vec3 ambient = mix(vec3(0.0014, 0.017, 0.028), vec3(0.006, 0.074, 0.094), point * point) * (0.41 + 0.59 * light);
    // Shafts: the light the waves focus where each step's sunlight entered the water, read from
    // the focus image at the footprint of a step, so the steps cannot alias. Sierra takes 8
    // steps, whose footprint blurs the shafts away; 32 keep them visible as rays (their sum
    // scaled back to 8 steps' worth).
    const int SHAFT_STEPS = 32;
    const float stepShare = 1.0 / float(SHAFT_STEPS);
    float shafts = 0.0;
    const float travel = min(depth, 12.0);
    const float start = max(0.0, surface - eye.z);
    const vec2 travelXY = direction.xy - refraction * direction.z;
    const vec2 entry = eye.xy + start * refraction;
    const vec2 windAlong = w.windRipple.zw;
    const vec2 windAcross = vec2(-windAlong.y, windAlong.x);
    const mat2 toWind = mat2(windAlong.x, windAcross.x, windAlong.y, windAcross.y) / SPECTRUM_LENGTHS.y;
    const float pitch = length(travelXY) * travel * stepShare / SPECTRUM_LENGTHS.y * float(WAVE_FOCUS_SIZE);
    const float footprint = max(1.0, 0.25 * pitch) / float(WAVE_FOCUS_SIZE); // their level, as texel steps
    float weight = exp(-0.147 * travel * 0.5 * stepShare);
    const float transmission = weight * weight;
    for (int i = 0; i < SHAFT_STEPS; ++i)
    {
        const vec2 foot = entry + travelXY * ((float(i) + 0.5) * travel * stepShare);
        shafts += (waves ? sampleBits(pixel, WATER_FOCUS_SLOT | (1u << 28), toWind * foot, vec2(footprint, 0.0), vec2(0.0, footprint)).r : 0.5) * weight;
        weight *= transmission;
    }
    shafts *= 8.0 * stepShare;
    // Unresolved distant shafts merge into the blue-green water column.
    const float distant = 0.84 * smoothstep(3.0, 13.0, depth) * (1.0 - 0.49 * forward);
    shafts = mix(shafts, 1.51, 0.79 * distant);
    ambient += vec3(0.002, 0.017, 0.028) * distant * light;
    const vec3 scatter = ambient + light * vec3(0.095, 0.205, 0.196) * (0.24 + 0.76 * forward) * (shafts * 0.195 + 0.91 * pow(forward, 9.0));
    const vec3 T = exp(-tau);
    const vec3 veil = 1.0 - exp(-beta * depth);
    // The eye adapts below the split view; the floor's diffuse return is warmer in shallows.
    const float adapt = light * smoothstep(0.095, 0.73, start);
    const float skin = scenery ? 0.0 : smoothstep(0.05, 0.76, direction.z);
    const float bounce = mix(0.26, 1.43, shelf) * (1.0 - 0.36 * smoothstep(2.0, 11.0, depth)) * (1.0 - 0.90 * skin);
    const vec3 tint = mix(vec3(1.0), vec3(1.34, 1.103, 0.721), bounce * adapt);
    // Relative Henyey-Greenstein lobe, g 0.575.
    const float hg = 0.669375 * pow(1.330625 - 1.15 * scatteringCosine, -1.5);
    const vec3 flux = mix(vec3(0.038, 0.077, 0.092), vec3(0.15, 0.139, 0.064), bounce);
    const float roof = smoothstep(-0.01, 0.64, direction.z);
    const vec3 broad = flux * (0.288 * hg + 0.221) * (0.235 + 0.185 * shafts) + flux * 0.248 * roof * (0.64 + 0.34 * hg);
    vec3 result = base * T * mix(vec3(1.0), tint, 0.74) + sunScale * (scatter * tint * veil + broad * adapt * (1.0 - exp(-min(11.0, depth) * 0.264)));
    result *= 1.0 + (0.473 + 0.34 * skin) * adapt;    // Their specks, two grid sizes, brighter toward the sun.
    const vec3 drift = vec3(windAlong * (0.05 * w.spectrumClock), -0.013 * w.spectrumClock);
    const float dust = fleck(eye, drift, direction, depth, 3.21) + fleck(eye, drift, direction, depth, 6.7);
    result += sunScale * vec3(0.368, 0.467, 0.342) * dust * (0.36 + 0.91 * forward) * (0.35 + 0.65 * light);
    return result;
}

// Phase 0x300: wet pixels take the view below the water; within the span of the waterline the
// dry shading (phase 1's, this pixel's own) and the wet blend by the lens's coverage, with the
// film's dark underside and silver rim (waterline.js meniscus).
void underwaterPhase(ViewRef view, ivec2 pixel)
{
    AtmosphereRef w = AtmosphereRef(view.atmosphere);
    if (w.waterGrid.z <= 0.0)
    {
        return;
    }
    const vec3 camera = view.camera.xyz;
    const float surface = waterSurfaceAt(w, camera.xy);
    if (camera.z >= surface + 1.0)
    {
        return;
    }
    const vec2 uv = (vec2(pixel) + 0.5) * view.pixelSize.zw;
    const vec2 ndc = uv * 2.0 - 1.0;
    const float lens = lensHeight(view, ndc);
    const float perPixel = 2.0 * WATER_LENS * abs(view.viewRows[1].z) * view.pixelSize.w;
    const float signedPixels = (lens - surface) / max(perPixel, 1e-6); // > 0 dry
    if (signedPixels >= WATERLINE_SPAN)
    {
        return;
    }
    const vec3 direction = viewDirection(view, ndc);
    const vec3 eye = vec3(camera.xy, min(lens, surface - 1e-3));
    const vec3 wetColour = underwaterColour(view, w, pixel, eye, direction, surface);
    const float exposure = max(ExposureRef(view.exposure).exposure, 1e-20);
    vec3 shown = wetColour;
    if (signedPixels > -WATERLINE_SPAN)
    {
        const float wet = clamp(0.5 - 0.5 * signedPixels / WATERLINE_SPAN, 0.0, 1.0);
        const vec3 dry = imageLoad(sceneColor, pixel).rgb / exposure;
        const vec3 mixed = mix(dry, wetColour, wet);
        const float transition = 1.0 - abs(2.0 * wet - 1.0);
        const float dark = smoothstep(0.20, 0.64, wet) * (1.0 - smoothstep(0.64, 0.98, wet));
        const float silver = smoothstep(0.025, 0.245, wet) * (1.0 - smoothstep(0.245, 0.535, wet));
        const vec3 sky = environmentSky(loadAtmosphere(view.atmosphere), normalize(vec3(direction.xy, max(direction.z, 0.05))));
        const vec3 film = mixed * (1.0 - 0.64 * dark) +
                          silver * (0.105 * sky + vec3(0.024, 0.032, 0.029) * (ExposureRef(view.exposure).sunLight / ATMOSPHERE_PI));
        shown = mix(mixed, film, smoothstep(0.014, 0.47, transition));
    }
    imageStore(sceneColor, pixel, vec4(min(shown * exposure, vec3(60000.0)), 0.0));
}

void main()
{
    ViewRef view = ViewRef(push.view);
    const ivec2 pixel = ivec2(gl_GlobalInvocationID.xy);
    if (push.phase == WATER_PHASE_UNDER)
    {
        if (pixel.x < int(view.pixelSize.x) && pixel.y < int(view.pixelSize.y))
        {
            underwaterPhase(view, pixel);
        }
        return;
    }
    if (push.phase >= WATER_PHASE_SPECTRUM)
    {
        spectrumPhase(AtmosphereRef(view.atmosphere), push.phase - WATER_PHASE_SPECTRUM);
        return;
    }
    if (push.phase == WATER_PHASE_REFLECTION)
    {
        lightReflection(view, uvec2(pixel));
        return;
    }
    if (push.phase >= 2u)
    {
        if (pixel.x < RIPPLE_SIZE && pixel.y < RIPPLE_SIZE)
        {
            rippleStep(AtmosphereRef(view.atmosphere), pixel, push.phase - 2u);
        }
        return;
    }
    if (pixel.x >= int(view.pixelSize.x) || pixel.y >= int(view.pixelSize.y))
    {
        return;
    }
    if (push.phase == 0u)
    {
        imageStore(refractionCopy, pixel, vec4(imageLoad(sceneColor, pixel).rgb, 0.0)); // alpha: the exclusion mask
        return;
    }

    AtmosphereRef w = AtmosphereRef(view.atmosphere);
    if (w.waterGrid.z <= 0.0)
    {
        return;
    }
    const vec2 uv = (vec2(pixel) + 0.5) * view.pixelSize.zw;
    const vec2 ndc = uv * 2.0 - 1.0;
    const vec3 direction = viewDirection(view, ndc);
    vec3 camera = view.camera.xyz;
    {
        // Near the surface the waterline lens splits the view (Sierra Water, waterline.js): wet
        // pixels are underwaterPhase()'s, dry ones are seen from the lens point above the water.
        const float surface = waterSurfaceAt(w, camera.xy);
        if (camera.z < surface + 1.0)
        {
            const float lens = lensHeight(view, ndc);
            if (lens < surface)
            {
                return;
            }
            camera.z = max(lens, waterHeightAt(w, camera.xy) + 1e-3);
        }
    }
    float height;
    const float t = waterHit(w, camera, direction, height);
    if (t < 0.0)
    {
        return;
    }
    const vec3 forward = -view.viewRows[2].xyz;
    const float along = dot(direction, forward);
    const float waterDepth = t * along; // eye depth of the water here
    const float behind = opaqueDepth(view, pixel);
    if ((behind > 0.0 && behind <= waterDepth) || texelFetch(sampler2D(refractionImage, samplers[SHADOW_GATHER_SAMPLER]), pixel, 0).a > 0.5)
    {
        return; // the opaque surface is in front, or an exclusion face (asrWaterExclusionF.glsl)
    }

    const vec3 point = camera + direction * t;
    const vec3 relative = point - view.camera.xyz; // from the real eye, the lens may lift it
    const vec3 up = vec3(0.0, 0.0, 1.0);
    const vec3 toCamera = -direction;
    ExposureRef e = ExposureRef(view.exposure);
    const Atmosphere atmosphere = loadAtmosphere(view.atmosphere);

    // waterV.glsl's wave coordinates, and their steps one pixel over for the mips.
    const vec2 step = 2.0 * view.pixelSize.zw;
    const vec2 xyDx = planePoint(camera, viewDirection(view, ndc + vec2(step.x, 0.0)), height, point.xy + vec2(1e3)) - point.xy;
    const vec2 xyDy = planePoint(camera, viewDirection(view, ndc + vec2(0.0, step.y)), height, point.xy + vec2(1e3)) - point.xy;
    vec2 v = point.xy;
    v.x += (cos(v.x * 0.08) + sin(v.y * 0.02)) * 6.0;
    const vec2 bigWave = v * 0.04 + w.waterWaves.xy * 0.055;
    const vec2 littleWave1 = v * vec2(0.45, 0.9) + w.waterWaves.zw * 0.13;
    const vec2 littleWave2 = v * vec2(0.1, 0.2) + w.waterWaves.xy * 0.1;
    vec3 wave1 = up;
    vec3 wave2 = up;
    vec3 wave3 = up;
#ifdef ASR_WATER_CLASSIC
    const bool spectral = false;
#else
    const bool spectral = w.waterSpectrum != 0ul;
#endif
    float spectralVariance = 0.0;
    if (spectral)
    {
        // Sierra Water's waves (spectrum.js, optics.js) in the wind's frame, stronger with it.
        const vec2 along = w.windRipple.zw;
        const vec2 across = vec2(-along.y, along.x);
        const mat2 toWind = mat2(along.x, across.x, along.y, across.y);
        const float amount = 0.55 + 0.75 * w.windStrength;
        vec2 longSlope;
        const vec2 s = surfaceWind(pixel, toWind * point.xy, toWind * xyDx, toWind * xyDy, amount, longSlope);
        wave1 = wave2 = wave3 = vec3(along * s.x + across * s.y, 1.0);
        // What the mips averaged away, as roughness: the bands' mean square slope (0.081 and
        // 0.051 RMS) as the footprint covers more of the short band's texels.
        const float texels = max(length(xyDx), length(xyDy)) * (float(SPECTRUM_N) / 5.82);
        spectralVariance = 0.0092 * amount * amount * smoothstep(0.5, 8.0, log2(max(texels, 1.0)) + 0.5);
    }
    else if (w.waterNormalTexture != WATER_NO_TEXTURE)
    {
        wave1 = waveLayer(pixel, w, bigWave, xyDx * 0.04, xyDy * 0.04);
        wave2 = waveLayer(pixel, w, littleWave1, xyDx * vec2(0.45, 0.9), xyDy * vec2(0.45, 0.9));
        wave3 = waveLayer(pixel, w, littleWave2, xyDx * vec2(0.1, 0.2), xyDy * vec2(0.1, 0.2));
    }
    // Wind ripples (advanceRipples()): the same map in the wind's frame, 1.5 m a repeat,
    // scrolled downwind; its slopes, turned back to the world, roughen the small layers.
    float windVariance = 0.0;
    if (!spectral && w.waterNormalTexture != WATER_NO_TEXTURE && w.windStrength > 0.0)
    {
        const vec2 along = w.windRipple.zw;
        const vec2 across = vec2(-along.y, along.x);
        const mat2 toWind = mat2(along.x, across.x, along.y, across.y) / 1.5; // rows: along, across
        const vec2 windUv = toWind * point.xy - vec2(w.windRipple.x, 0.0);
        const vec3 n = waveLayer(pixel, w, windUv, toWind * xyDx, toWind * xyDy);
        const vec2 slope = (along * n.x + across * n.y) * w.windStrength;
        wave2.xy += slope;
        wave3.xy += slope;
        const float l = length(n);
        windVariance = max((1.0 - l) / max(l, 1e-3), 0.0) * w.windStrength * w.windStrength;
    }
    // The wave slopes the mips averaged away, as roughness (Toksvig): a filtered normal is
    // shorter the more its texels disagreed. Far water then shows the sun as a wide glitter
    // path, as the sea does, instead of a mirror's thin line (the ocean BRDF idea of
    // Bruneton, Neyret and Holzschuch 2010).
    float slopeVariance = 0.0;
    {
        const vec3 lengths = vec3(length(wave1), length(wave2), length(wave3));
        const vec3 variance = max((1.0 - lengths) / max(lengths, vec3(1e-3)), vec3(0.0));
        slopeVariance = dot(variance, vec3(1.0, 0.16, 0.36)) * 0.25 + windVariance; // the layers' weights in wavef, squared
    }
    if (spectral)
    {
        slopeVariance = spectralVariance; // its slopes are not unit normals
    }

    // Ripples and wakes tilt every layer, so they reach the Fresnel factors as the waves do.
    const vec3 ripple = vec3(-rippleSlope(w, point.xy) * RIPPLE_SLOPE_SCALE, 0.0);
    wave1 += ripple;
    wave2 += ripple;
    wave3 += ripple;
    vec3 wavef = (wave1 + wave2 * 0.4 + wave3 * 0.6) * 0.5;

    // calculateFresnelFactors(): its view vector runs from the eye to the water.
    const float fresnelScale = w.waterNormalScale.w;
    const float fresnelOffset = w.waterShade.x;
    vec3 df3 = max(vec3(0.0), vec3(dot(direction, wave1), dot(direction, (wave2 + wave3) * 0.5), dot(direction, wave3)) * fresnelScale + fresnelOffset);
    df3 *= df3;
    df3 *= df3; // as OpenGL's calculateFresnelFactors()
    const vec2 df2 = max(vec2(0.0), vec2(df3.x + df3.y + df3.z, dot(direction, wavef) * fresnelScale + fresnelOffset));

    const vec3 waver = wavef * 3.0;
    vec3 waveIbl = wavef * w.waterNormalScale.xyz;
    waveIbl.z *= 2.0;
    // A normal scale of 0 (some presets) leaves no vector to normalise: its NaN drew the
    // water and its bloom white (user, 16 Dec 2026). Flat water then.
    waveIbl = dot(waveIbl, waveIbl) > 1e-12 ? normalize(waveIbl) : up;
    if (spectral)
    {
        waveIbl = normalize(wavef); // Sierra's normal: its slopes over a flat plane, no EEP scale
    }
    const float vdu = clamp(-dot(direction, up) * 2.0, 0.0, 1.0);
    wavef = normalize(wavef);

    // The refraction: the lit image offset by the waves, less so near the shore (within a
    // metre of depth), never pulling in what is in front of the water.
    const float dist = t;
    const float fade = behind > 0.0 ? clamp((behind - waterDepth) / 10.0, 0.0, 1.0) : 1.0;
    vec2 distorted = clamp(uv + waver.xy * w.waterShade.y / max(sqrt(dist), 1.0) * 2.0, vec2(0.0), vec2(0.999));
    distorted = mix(uv, distorted, min(1.0, fade * 10.0));
    const ivec2 distortedPixel = min(ivec2(distorted * view.pixelSize.xy), ivec2(view.pixelSize.xy) - 1);
    float seenDepth = opaqueDepth(view, distortedPixel);
    if (seenDepth > 0.0 && seenDepth < waterDepth - 0.05)
    {
        distorted = uv;
        seenDepth = behind;
    }
    const float exposure = max(e.exposure, 1e-20);
    const vec3 through = textureLod(sampler2D(refractionImage, samplers[SHADOW_GATHER_SAMPLER]), distorted, 0.0).rgb / exposure;

    // Lighting at the surface: the sun and moon past the shadow maps, the sky, local lights.
    const vec2 shadow = sunMoonShadow(relative, up, toCamera);
    findProbes(point, up);
    findLocalLights(vec2(pixel), point);
    gAmbientOcclusion = 1.0;
    const vec3 irradiance = surfaceIrradiance(probeAmbient(up), up, shadow);

    // waterFogF.glsl over the path below the surface, with the eye above it (e0 = 0); its
    // colour lit as a white surface facing up would be.
    const float kd = w.waterFog.w;
    const float ks = 1.0 / max(e.sunDirection.z, WATER_FOG_LIGHT_CLAMP);
    const float es = -direction.z;
    const float below = seenDepth > 0.0 ? max((seenDepth - waterDepth) / max(along, 1e-4), 0.1) : 1e6;
    const float t2 = kd + ks * es;
    const float inScatter = pow(min(-kd / t2 * (pow(0.98, t2 * below) - 1.0), 1.0), 1.0 / 1.7);
    // Light kept along the path, per colour (Sierra Water, MIT, lake-optics.js): measured
    // absorption plus beam loss, red lost about twice as fast as green and blue, shaped to
    // the EEP density's mean loss (0.98^kd a metre: kd = 16 is near the measured lake). The
    // sunlight reaching the bed loses its absorption on the way down as well.
    const vec3 lakeShape = vec3(1.467, 0.787, 0.748);
    const vec3 lakeAbsorbShape = vec3(0.844, 0.164, 0.125);
    const float lakeLoss = kd * 0.0202;
    const float sunDownCos = sqrt(max(1.0 - (1.0 - e.sunDirection.z * e.sunDirection.z) / (1.333 * 1.333), 0.04));
    const float bedDepth = min(below, 1e3) * es;
#ifdef ASR_WATER_CLASSIC
    const vec3 kept = vec3(pow(0.98, below * kd)); // classic EEP mode: waterFogF.glsl exactly
#else
    vec3 kept = exp(-lakeLoss * (lakeShape * below + lakeAbsorbShape * bedDepth / sunDownCos));
    // Caustics on a bed 5 cm to 8 m down, in the sun, fading out as the sun sets.
    const float causticFade = causticDepthFade(bedDepth) * smoothstep(0.0, 0.15, e.sunDirection.z) * shadow.x;
    if (causticFade > 0.0 && (w.waterNormalTexture != WATER_NO_TEXTURE || w.waterSpectrum != 0ul))
    {
        const vec3 sunDown = vec3(-e.sunDirection.xy / 1.333, -sunDownCos);
        kept *= mix(1.0, causticFocus(pixel, w, point.xy + direction.xy * below, bedDepth, -sunDown), causticFade);
    }
#endif
    const vec3 fogLight = w.waterFog.rgb * irradiance * (1.0 / ATMOSPHERE_PI);
    // Light through the waves: a wave side tilted toward the eye is thin water lit through,
    // brighter in the fog's colour, and most against the sun; the troughs between stay dark.
    // Without it every wave had the same colour and the water looked flat (user, 16 Dec 2026).
    const float facing = clamp(dot(wavef.xy, normalize(toCamera.xy + vec2(1e-6))) * WAVE_SCATTER_SLOPE, 0.0, 1.0);
    const float againstSun = pow(max(0.0, dot(e.sunDirection, -toCamera)), 4.0);
    const vec3 waveLight = w.waterFog.rgb * (e.sunLight * shadow.x * againstSun * WAVE_SCATTER_SUN + irradiance * WAVE_SCATTER_SKY) * (1.0 / ATMOSPHERE_PI);
#ifdef ASR_WATER_CLASSIC
    const float veil = inScatter;
#else
    // Sierra Water: only the trip to the eye adds a veil, as the light lost along it.
    const float veil = 1.0 - exp(-lakeLoss * min(below, 1e3));
#endif
    const vec3 refracted = through * kept + fogLight * veil + waveLight * facing;

    // The reflection: probes and the sky at the waves' angle, as blurred as blur_multiplier.
    const float gloss = clamp(1.0 - w.waterShade.w, 0.0, 1.0);
    // A ray the waves send downward meets the next wave and goes up again: at grazing angles
    // most do, and lit by the ambient instead they drew a grey band along the horizon.
    vec3 reflected = reflect(direction, waveIbl);
    reflected.z = abs(reflected.z);
    const vec3 ambient = ambientIrradiance(reflected) * (1.0 / ATMOSPHERE_PI);
    const vec3 sky = environmentSky(atmosphere, reflected);
    // The probes hold no water: round their horizon they blur the sky into their dark ground,
    // which grazing water reflected as a grey band along the horizon (user, 16 Dec 2026). Near
    // the horizon the reflection is the sky's own.
    const float probeShare = smoothstep(0.02, 0.12, reflected.z);
    const vec3 fallback = mix(ambient, sky, gloss);
    vec3 reflectedLight;
    ProbesRef probesNow = ProbesRef(view.probes);
    if (probesNow.planar != 0ul && abs(height - probesNow.gridOrigin.w) < 0.01)
    {
        // The planar reflection (W2), where the waves' reflected ray lands in it: its
        // direction mirrored is a main view ray, and the shift from this pixel's own ray is the
        // waves' distortion. Where it holds nothing it is the sky: the probes would show again
        // what it already shows, blurred and in the wrong place.
        vec2 at;
#ifdef ASR_WATER_CLASSIC
        const vec4 waved = view.viewProjection * vec4(reflected.xy, -reflected.z, 0.0);
        const vec4 flat_ = view.viewProjection * vec4(direction, 0.0);
        vec2 shift = waved.w > 1e-6 && flat_.w > 1e-6 ? (waved.xy / waved.w - flat_.xy / flat_.w) * (0.5 * PLANAR_SHIFT_SCALE) : vec2(0.0);
        shift *= min(1.0, PLANAR_SHIFT_MAX / max(length(shift), 1e-6));
        at = uv + shift;
#else
        // Sierra Water's lookup (water.js): a point 36 m along the waves' reflected ray, seen
        // through the mirror camera, so the waves move it as much as they turn the ray.
        const vec3 far_ = point - camera + vec3(reflected.xy, max(reflected.z, 0.006)) * 36.0;
        const vec4 clip = view.viewProjection * vec4(far_.xy, 2.0 * (height - camera.z) - far_.z, 0.0) + view.viewProjection * vec4(camera, 1.0);
        at = clip.w > 1e-4 ? clip.xy / clip.w * 0.5 + 0.5 : uv;
#endif
        const vec4 planar = planarReflection(view, at);
        // Outside the image, the sky (their rim fade); their mirror is a little darker.
        const float rim = max(abs(at.x - 0.5), abs(at.y - 0.5));
        const float inside = 1.0 - smoothstep(0.441, 0.5, rim);
        reflectedLight = planar.rgb * (PLANAR_MIRROR * inside) + fallback * (1.0 - planar.a * inside);
    }
    else
    {
        reflectedLight = mix(fallback, probeReflection(reflected, gloss, fallback), probeShare);
    }
#ifdef ASR_WATER_CLASSIC
    const vec3 radiance = reflectedLight * df2.y;
    const float reflectShare = min(1.0, df2.x);
#else
    // Sierra Water's filmFresnel (optics.js): the exact air-water Fresnel, its two
    // polarizations averaged, at the wave normal: about 2% looking down, all at grazing.
    const vec3 radiance = reflectedLight;
    const float fv = clamp(dot(toCamera, normalize(waveIbl)), 0.0, 1.0);
    const float ft = sqrt(0.43722 + 0.56278 * fv * fv);
    const float frs = (fv - 1.333 * ft) / (fv + 1.333 * ft);
    const float frp = (ft - 1.333 * fv) / (ft + 1.333 * fv);
    const float reflectShare = 0.5 * (frs * frs + frp * frp);
#endif

    // The sun's and moon's glints, as pbrPunctual() on a metal of white colour; held to 10
    // times the light, as its clamp. Not flattened with distance as OpenGL's (that narrowed
    // the sun's path to a line): the filtered slopes widen it instead (slopeVariance).
    LegacySurface s;
#ifdef ASR_WATER_CLASSIC
    s.diffuse = vec4(1.0);
#else
    // Water's own reflectance as the metal's colour (Sierra Water's directSun: Schlick from
    // 0.0204): 2% of the sun looking down, all of it at grazing. A white metal reflected all
    // of it at every angle, white blotches over the noon water (user, 16 Dec 2026).
    s.diffuse = vec4(vec3(0.0204), 1.0);
#endif
    s.normal = normalize(wavef);
    s.specular = vec3(0.0);
    s.glossiness = 0.0;
    s.envIntensity = 0.0;
    s.emissive = 0.0;
    s.shadow = shadow;
    s.pbr = true;
    s.metallic = 1.0;
    const float baseAlpha = w.waterShade.w * w.waterShade.w; // roughness squared, as the BRDF's alpha
    const float alpha = clamp(sqrt(baseAlpha * baseAlpha + 2.0 * slopeVariance), 2e-3, 1.0);
    s.roughness = sqrt(alpha);
    // The sun is a disc, not a point (Karis 2013, sphere lights): lit from the disc's point
    // nearest the reflected ray, so at grazing angles too its path is as wide as the disc the
    // sky draws (widening the lobe instead narrowed it to a fifth near the horizon: user,
    // 16 Dec 2026); the wider lobe's energy rescaled by (alpha / alpha')^2.
    const float sunCos = clamp(atmosphere.sunCosRadius, -1.0, 1.0);
    const float sunAngle = acos(sunCos);
    const vec3 mirrored = reflect(-toCamera, s.normal);
    const float toward = dot(mirrored, e.sunDirection);
    vec3 sunPoint = mirrored;
    if (toward < sunCos)
    {
        const vec3 side = mirrored - e.sunDirection * toward;
        const float sideLength = length(side);
        sunPoint = sideLength > 1e-6 ? e.sunDirection * sunCos + side / sideLength * sqrt(max(0.0, 1.0 - sunCos * sunCos)) : e.sunDirection;
    }
    // Only the disc's part above the horizon shines: a setting sun's lower half is behind the
    // sea, and its reflection was a whole disc (user, 16 Dec 2026).
    float sunShown = 1.0;
    if (sunPoint.z < 0.0)
    {
        sunPoint = normalize(vec3(sunPoint.xy, 0.0) + vec3(0.0, 0.0, 1e-6));
        sunShown = dot(sunPoint, e.sunDirection) >= sunCos ? 1.0 : 0.0;
    }
    // EEP's clouds hide the sun's reflection as the sky hides its disc (asrSceneResolve.glsl:
    // the same cover, the same (1 - cover)^7), looked up where this pixel's reflection meets
    // them: a sun behind clouds shone on the water anyway (user, 16 Dec 2026).
    if (atmosphere.cloudScale > 0.0 && sunShown > 0.0)
    {
        const CloudHit hit = cloudHit(atmosphere, sunPoint);
        if (hit.fade > 0.0)
        {
            const CloudShape shape = cloudShape(atmosphere, hit, vec2(0.0), vec2(0.0), false);
            // Gentler than the sky's disc rule ((1 - cover / fade)^7): thin clouds before a low
            // sun took the whole path away (user, 16 Dec 2026). The cover as EEP fades it to
            // the horizon, squared: only thick cloud hides the reflection.
            const float clear = 1.0 - min(shape.cover, 1.0);
            sunShown *= clear * clear;
        }
    }
    const float sunNorm = alpha / min(1.0, alpha + 0.5 * sunAngle) * sunShown;
    vec3 glints = vec3(0.0);
    if (view.debugView != DEBUG_VIEW_NO_HIGHLIGHT)
    {
        // A sun whose centre has set, its top still showing: the shadow lookup counts the
        // water as turned away from it (in shadow), and the glint vanished at elevation -0.01
        // with the disc still in the sky (user, 16 Dec 2026). e.sunLight sets over the disc.
        const float sunShadow = e.sunDirection.z > 0.0 ? shadow.x : 1.0;
        glints += min(pbrHighlight(s, toCamera, sunPoint, e.sunLight * sunShadow * sunNorm * sunNorm), e.sunLight * 10.0);
        glints += min(pbrHighlight(s, toCamera, e.moonDirection, e.moonLight * shadow.y), e.moonLight * 10.0);
        glints += localLights(s, toCamera, true);
    }

    vec3 shown = mix(refracted, radiance, reflectShare) + glints;
    shown = applyAerial(atmosphere, shown, uv, dist);
    imageStore(sceneColor, pixel, vec4(min(shown * exposure, vec3(60000.0)), 0.0));
}
