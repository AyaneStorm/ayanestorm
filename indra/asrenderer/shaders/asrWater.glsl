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
 * offset by scale_above with a depth test, and waterFogF.glsl's fog over what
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
// asrWaterWakeC.glsl finishes in layer A. World cells wrap at the grid size.
layout(set = 1, binding = 30, rgba32f) uniform readonly image3D ripples;
// The planar reflection as drawn: asrProbes.glsl's PlanarRef.
layout(set = 1, binding = 35) uniform texture2D planarColorImage;
layout(set = 1, binding = 36) uniform texture2D planarNormalImage;
layout(set = 1, binding = 37) uniform texture2D planarDistanceImage;

const int RIPPLE_SIZE = 256;
const float RIPPLE_CELL = 0.25;          // metres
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
const uint WATER_WHITECAP_SLOT = 65533u;   // asratmosphere.h: each band's lasting crest foam

#include "asrWaterShared.glsl" // the water's height, waves and medium, shared with Mac OIT
#include "asrScenePixelKind.glsl"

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
        const vec2 p = windFrame(w, xy);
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
// bands: the long and short bands' share over this bed (waveBandsOverBed()).
vec2 surfaceWind(ivec2 pixel, vec2 p, vec2 dx, vec2 dy, float amount, vec2 bands, out vec2 longSlope)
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
    longSlope = (macro + groupTilt * 0.14) * amount * 0.879 * bands.x;
    vec2 ripples = (0.468 * micro + transpose(rotation) * fine * 0.456) * 0.855;
    const float ridges = smoothstep(0.0114, 0.0324, dot(ripples, ripples));
    ripples += ridges * ripples * vec2(0.13, 0.31);
    return (macro * bands.x + ripples * bands.y) * amount;
}

// Quadratic B-spline slopes stay continuous across cell edges. The same nine
// samples filter the foam and height, including at the world-space wrap.
vec4 rippleSurface(AtmosphereRef w, vec2 xy)
{
    if (w.rippleActive == 0u)
    {
        return vec4(0.0);
    }
    const vec2 g = xy / RIPPLE_CELL - 0.5;
    const vec2 edge = abs(g + 0.5 - w.rippleCells.xy) / float(RIPPLE_SIZE / 2);
    const float fade = 1.0 - smoothstep(0.7, 0.95, max(edge.x, edge.y));
    if (fade <= 0.0)
    {
        return vec4(0.0);
    }
    const ivec2 i = ivec2(floor(g + 0.5));
    const vec2 f = g - vec2(i);
    const vec2 lo = 0.5 - f, hi = 0.5 + f;
    const vec3 wx = vec3(0.5 * lo.x * lo.x, 0.75 - f.x * f.x, 0.5 * hi.x * hi.x);
    const vec3 wy = vec3(0.5 * lo.y * lo.y, 0.75 - f.y * f.y, 0.5 * hi.y * hi.y);
    const vec3 dx = vec3(-lo.x, -2.0 * f.x, hi.x);
    const vec3 dy = vec3(-lo.y, -2.0 * f.y, hi.y);
    vec4 surface = vec4(0.0);
    for (int y = 0; y < 3; ++y)
    {
        for (int x = 0; x < 3; ++x)
        {
            const vec4 water = imageLoad(ripples, ivec3((i + ivec2(x, y) - 1) & 255, 0));
            surface += water.rrba * vec4(dx[x] * wy[y], wx[x] * dy[y], vec2(wx[x] * wy[y]));
        }
    }
    return vec4(surface.xy / RIPPLE_CELL, surface.zw) * fade;
}

// The impact grid persists independently of the faster hull and avatar
// solver. One lookup rejects empty cells before filtering the foam.
float impactFoam(AtmosphereRef w, vec2 xy)
{
    if (w.impactLayer == 0u)
        return 0.0;
    const vec2 g = xy / RIPPLE_CELL;
    const vec2 d = abs(g - w.impactCells.xy);
    const float edge = max(d.x, d.y);
    if (edge >= 126.0)
        return 0.0;
    SpectrumRef s = SpectrumRef(w.waterSpectrum);
    const ivec2 cell = ivec2(floor(g));
    const float a = uintBitsToFloat(s.impacts[impactIndex(cell, w.impactLayer)]);
    if (a < 0.005)
        return 0.0;
    const vec2 f = fract(g) - 0.5;
    const ivec2 stepTo = ivec2(sign(f));
    const float b = uintBitsToFloat(s.impacts[impactIndex(cell + ivec2(stepTo.x, 0), w.impactLayer)]);
    const float c = uintBitsToFloat(s.impacts[impactIndex(cell + ivec2(0, stepTo.y), w.impactLayer)]);
    const float e = uintBitsToFloat(s.impacts[impactIndex(cell + stepTo, w.impactLayer)]);
    const float mass = mix(mix(a, b, abs(f.x)), mix(c, e, abs(f.x)), abs(f.y));
    // Keep the dilute fringe in the simulation so it can drift and collect,
    // but show bubbles only in the dense strip next to the contact.
    return min(1.0, mass * 1.65) * smoothstep(0.14, 0.47, mass) * (1.0 - smoothstep(94.0, 126.0, edge));
}

// Sierra Water, water.js propellerWash and hullWater. Air scatters light
// below the surface. Only islands of bubbles obscure the reflections.
vec4 wakeFoam(AtmosphereRef w, ivec2 pixel, vec4 wake, float impact, vec2 xy, vec2 dx, vec2 dy,
              vec2 slope, vec3 ray, float depth, vec3 light, inout vec3 refracted)
{
    if (max(impact, max(wake.b, wake.a)) <= 0.002 || w.waterFroth == WATER_NO_TEXTURE)
        return vec4(0.0);

    const float column = min(depth, 0.24 / max(0.54, -ray.z));
    const vec2 q = xy + 0.096 * wake.xy;
    const mat2 turn = mat2(0.82, 0.57, -0.57, 0.82) * 0.41;
    // Let contact flecks linger. A passing wake keeps its usual scrolling.
    const float rate = max(wake.b, wake.a) > 0.002 ? 1.0 : 0.5;
    const float driftTime = rate * w.spectrumClock;
    const vec2 at = turn * (q + ray.xy * (0.5 * column)) - 0.026 * driftTime;
    const vec2 uv = q * 0.87 + 0.038 * rate * slope + vec2(-0.025, 0.013) * driftTime;
    const vec3 cloud = sampleBits(pixel, w.waterFroth, at, turn * dx * 1.79, turn * dy * 1.79).rgb - 0.5;
    const vec3 film = sampleBits(pixel, w.waterFroth, uv, dx * 0.87, dy * 0.87).rgb - 0.5;
    const float flocs = max(0.0, 1.0 + 2.44 * cloud.r + 2.34 * cloud.b + 1.12 * film.b);
    const float tau = 2.43 * wake.a * column * flocs;
    refracted = mix(refracted, light * vec3(0.298, 0.391, 0.366), tau / (1.0 + tau));

    // Thin impact wash lets the water show through. Keep the stronger
    // wake coverage when a boat passes through the same patch.
    const float grain = 0.49 * cloud.r + 0.45 * cloud.g + 0.54 * film.g + 0.24 * film.b;
    const float islands = 0.895 * wake.b + 0.22 * wake.a + grain;
    const float trail = smoothstep(0.19, 0.71, islands) * smoothstep(0.027, 0.33, wake.b + 0.145 * wake.a);
    const float wash = smoothstep(0.19, 0.71, 0.895 * impact + grain) * smoothstep(0.027, 0.33, impact);
    const float density = max(trail, 0.54 * wash);
    const vec3 bubbles = light * vec3(0.79, 0.87, 0.864) * (0.614 + 0.68 * film.b + 0.34 * cloud.g);
    return vec4(bubbles, density * (0.785 + 0.39 * film.g));
}

const float SHORE_FOAM_SCALE = 5.0; // repeats of the froth texture per metre at the shore
const float SHORE_CALM = 0.15;      // what is left of the waves at the waterline
const float SHORE_CLIMB_MAX = 0.25; // metres above the water the run-up can reach (shoreRunUp)

// The shore foam's slow surge, shared by the water side and the run-up so they meet.
float shoreSurge(float clock, vec2 xy)
{
    return 0.5 + 0.5 * sin(1.7 * clock + dot(xy, vec2(0.47, 0.33))
                           + 0.7 * sin(dot(xy, vec2(-0.74, 0.59)) - 1.1 * clock));
}

// The shore lace, the same on the water and on the sand so they meet without a seam. The
// waves push it to and fro (their slope, from the shared wave field, so the sand side moves
// too), and two reads of the froth at unrelated scales and angles hide its tiling.
// carry: 1 on the water, easing to 0 up the sand, where the lace settles and drifts slowly.
// rgb: the grain, a: the lace.
vec4 shoreGrain(AtmosphereRef w, ivec2 pixel, vec2 xy, vec2 dx, vec2 dy, float carry)
{
    // The slow drift stays the same everywhere: a clock scaled per pixel shears the lace apart.
    const float clock = w.spectrumClock;
    const float e = 0.25;
    const vec2 slope = vec2(spectrumHeight(w, xy + vec2(e, 0.0)) - spectrumHeight(w, xy - vec2(e, 0.0)),
                            spectrumHeight(w, xy + vec2(0.0, e)) - spectrumHeight(w, xy - vec2(0.0, e))) / (2.0 * e);
    const vec2 p = xy + 1.6 * carry * slope; // metres the waves carry the foam
    // A coarse read (one repeat about 1.2 m, turned) first: it warps the fine read and sets how
    // dense the lace is, so the fine swirls neither line up nor repeat in step.
    const mat2 turn = mat2(0.80, 0.60, -0.60, 0.80);
    const float scaleB = SHORE_FOAM_SCALE * 0.17;
    const vec2 uvB = turn * (p * scaleB) + vec2(-0.004, 0.003) * clock + vec2(0.37, 0.71);
    const vec3 b = sampleBits(pixel, w.waterFroth, uvB, turn * (dx * scaleB), turn * (dy * scaleB)).rgb;
    const vec2 warp = (b.rg - 0.5) * 0.45; // in fine repeats
    const vec2 uvA = p * SHORE_FOAM_SCALE + vec2(0.018, -0.024) * clock + warp;
    const vec3 a = sampleBits(pixel, w.waterFroth, uvA, dx * SHORE_FOAM_SCALE, dy * SHORE_FOAM_SCALE).rgb;
    const vec3 grain = mix(a, b, 0.4);
    // Dense bubble clusters where the coarse read is bright, thin streaks where it is dark.
    const float density = smoothstep(0.2, 0.7, dot(b, vec3(0.32, 0.45, 0.23)));
    const float threshold = mix(0.58, 0.30, density);
    const float lace = smoothstep(threshold, threshold + 0.3, dot(a, vec3(0.32, 0.45, 0.23))) * (0.45 + 0.55 * density);
    return vec4(grain, lace);
}

const float SHORE_RUN_PERIOD = 10.0; // seconds between run-ups at a shore point
const float SHORE_FOAM_LIFE = 2.0;   // foam left on the sand fades to 1/e in this, gone in about 6 s

// The same lace a little above the waterline. Run-ups climb the sand at a steady rhythm (their
// phase drifting along the shore); each leaves its foam behind to fade slowly, and the next
// adds to what is left. No state is needed: from the rhythm, a pixel knows when the water
// last left it, and the earlier run-ups are a geometric sum. A height limit reaches farther
// on gentle banks and barely past the line on steep ones.
float shoreRunUp(AtmosphereRef w, ivec2 pixel, float above, vec2 xy, vec2 dx, vec2 dy)
{
    const float clock = w.spectrumClock;
    const float low = 0.01;                                              // always wet below this
    const float rise = 0.06 + 0.04 * clamp(w.windStrength, 0.0, 1.0);   // run-up height above it
    if (above >= low + rise || w.waterFroth == WATER_NO_TEXTURE)       // low + rise < SHORE_CLIMB_MAX
        return 0.0;
    const float omega = 6.2831853 / SHORE_RUN_PERIOD;
    const float theta = omega * clock + dot(xy, vec2(0.21, 0.13)) + 0.8 * sin(dot(xy, vec2(-0.17, 0.29)));
    // The water covers this height while sin(theta) > level; it last drew back at thetaEnd.
    const float level = clamp(2.0 * (max(above, 0.0) - low) / rise - 1.0, -1.0, 1.0);
    const bool covered = sin(theta) > level;
    const float thetaEnd = 3.14159265 - asin(level);
    const float since = mod(theta - thetaEnd, 6.2831853) / omega; // seconds since it drew back
    const float decay = exp(-SHORE_RUN_PERIOD / SHORE_FOAM_LIFE);
    const float left = exp(-since / SHORE_FOAM_LIFE) / (1.0 - decay); // this and every earlier run-up
    const float amount = covered || level <= -1.0 ? 1.0 : min(left, 1.0);

    // Carried by the waves only at the line (to meet the water side), settled on the sand.
    const float atLine = 1.0 - smoothstep(0.0, low, above);
    const vec4 shore = shoreGrain(w, pixel, xy, dx, dy, SHORE_CALM * atLine);
    // The band turns transparent all the way from the waterline to its limit: over only its
    // upper half, a band a few pixels wide still ended in a hard line (user, 17 Dec 2026).
    const float height = max(above, 0.0) / (low + rise);
    const float top = (1.0 - height) * (1.0 - height);
    // At the line, the water side's pulse (shoreFoam), so the two meet.
    const float pulse = mix(1.0, 0.62 + 0.38 * shoreSurge(clock, xy), atLine);
    // Fading foam thins and dims together: the weakest lace goes first, as bubbles pop.
    const float thin = smoothstep(1.0 - amount, 1.0 - amount + 0.25, shore.a);
    return 0.72 * shore.a * mix(thin, 1.0, atLine) * (0.3 + 0.7 * amount) * top * pulse;
}

// Sierra Water's swashLine, adapted to arbitrary terrain. Move the front
// along depth contours. The same thin film spreads farther on gentle banks.
float shoreFoam(AtmosphereRef w, ivec2 pixel, float depth, vec2 xy, vec2 dx, vec2 dy)
{
    if (depth >= 0.22 || w.waterFroth == WATER_NO_TEXTURE)
        return 0.0;

    const float clock = w.spectrumClock;
    const float surge = shoreSurge(clock, xy);
    // Pushed as the calmed waves are (main(): calm), so as little at the line as on the sand.
    const vec4 shore = shoreGrain(w, pixel, xy, dx, dy, mix(SHORE_CALM, 1.0, smoothstep(0.02, 0.6, depth)));
    const vec3 grain = shore.rgb;
    const float front = 0.022 + (0.046 + 0.045 * w.windStrength) * surge + 0.032 * (grain.r - 0.5);
    // Only the shared lace reaches the sand. The moving rim ends just short of it.
    const float rim = smoothstep(0.0, 0.01, depth) * (1.0 - smoothstep(0.004, 0.026, abs(depth - front)));
    const float lace = shore.a;
    const float wash = 1.0 - smoothstep(front, front + 0.09, depth);
    // No fade at the waterline: shoreRunUp carries the same lace on above it, without a seam.
    return (0.20 * rim + 0.72 * wash * lace) * (0.62 + 0.38 * surge);
}

// The eye depth of the opaque surface at a pixel; 0 for the sky.
float opaqueDepth(ViewRef view, ivec2 pixel)
{
    const float stored = texelFetch(sampler2D(depthImage, samplers[SHADOW_GATHER_SAMPLER]), pixel, 0).r;
    return stored > 0.0 ? view.projection.z / stored : 0.0;
}

// A submerged object hides the bed. Leaving full waves over it cuts its straight
// silhouette into the surrounding calm water. Estimate the missing bed from terrain
// a quarter metre to either side at the surface, enough to span a leg.
float hiddenBedDepth(ViewRef view, ivec2 pixel, float waterDepth, float drop)
{
    const float pixelsPerMetre = 0.5 * view.pixelSize.x * view.projection.x / max(waterDepth, 1e-4);
    const int stride = max(1, int(round(0.25 * pixelsPerMetre)));
    float sum = 0.0;
    float count = 0.0;
    for (int side = -1; side <= 1; side += 2)
    {
        const ivec2 at = pixel + ivec2(side * stride, 0);
        if (at.x < 0 || at.x >= int(view.pixelSize.x) || pixelKind(view, at) != RESOLVE_KIND_TERRAIN)
        {
            continue;
        }
        // Vertical drop per metre of eye depth changes across a rolled view.
        const float sideDrop = drop - float(side * stride) * 2.0 * view.pixelSize.z * view.viewRows[0].z / view.projection.x;
        const float depth = opaqueDepth(view, at) * sideDrop - waterDepth * drop;
        if (depth > 0.0)
        {
            sum += depth;
            count += 1.0;
        }
    }
    return count > 0.0 ? sum / count : 0.6;
}

// Limit the bend at a surface crossing. A sample on the waterline can move
// zero pixels. Away from it, allow half a pixel per pixel of separation.
// Check the path too: a bed pixel can otherwise pull the seam out sideways
// even when the leg itself has stopped moving there.
float contactBend(ViewRef view, ivec2 pixel, vec2 offset, float behind, float waterDepth, float drop)
{
    const vec2 span = offset * view.pixelSize.xy;
    const float reach = length(span);
    if (reach < 0.5)
        return 1.0;

    const float pixelsPerMetre = 0.5 * view.pixelSize.y * view.projection.y / max(waterDepth, 1e-4);
    const vec2 dropStep = 2.0 * view.pixelSize.zw * vec2(-view.viewRows[0].z / view.projection.x,
                                                         view.viewRows[1].z / view.projection.y);
    float limit = reach;
    // Work back from the displaced sample. When a tap finds the seam,
    // concentrate the remaining taps inside the shortened span.
    for (int i = 4; i >= 0; --i)
    {
        const ivec2 delta = ivec2(round(span * (float(i) * 0.25 * limit / reach)));
        const ivec2 at = clamp(pixel + delta, ivec2(0), ivec2(view.pixelSize.xy) - 1);
        const float depth = i == 0 ? behind : opaqueDepth(view, at);
        // Each tap has its own eye ray. Measure its height against the same
        // water plane, including when the camera rolls.
        const vec2 stepPixels = vec2(at - pixel);
        const float gap = abs(depth * (drop + dot(stepPixels, dropStep)) - waterDepth * drop);
        const float allowed = 0.5 * (length(stepPixels) + gap * pixelsPerMetre);
        if (depth > 0.0 && allowed < limit && pixelKind(view, at) == RESOLVE_KIND_SURFACE)
            limit = allowed;
    }
    return limit / reach;
}

const uint WATER_PHASE_REFLECTION = 0x100u; // push.phase: the planar reflection's light

// The wave spectrum (Sierra Water, spectrum.js; asratmosphere.h): advanced, transformed by
// rows then columns (one workgroup of 64 a line, a 128-point FFT in shared memory), then its
// slopes, which the device copies into the last bindless slot and filters into mips.
const uint WATER_PHASE_SPECTRUM = 0x200u; // + 0 rows, + 1 columns, + 2 slopes
shared vec4 spectrumLine[SPECTRUM_N]; // the heights, then the crest compression

// Both bands' heights at a mode and time packed in one complex value: each band's field is
// H(k) = (A(k, t) + conj(A(-k, t))) / 2, real by symmetry, so one transform carries the two.
// Then |k| H(k), packed the same: its transform is the divergence of Tessendorf's choppy
// displacement -i k/|k| H, which squeezes the surface where it is high (whitecaps).
vec4 spectrumAdvance(SpectrumRef s, ivec2 at, float clock)
{
    const vec2 modes = vec2((at + SPECTRUM_N / 2) % SPECTRUM_N - SPECTRUM_N / 2);
    if (dot(modes, modes) >= float(SPECTRUM_N * SPECTRUM_N) * 0.45 * 0.45)
    {
        return vec4(0.0);
    }
    const vec2 k = (6.283185307 * length(modes)) / SPECTRUM_LENGTHS;
    const vec2 omega = sqrt(9.81 * k + 0.000074 * k * k * k);
    const vec4 a = s.seeds[at.y * SPECTRUM_N + at.x];
    const ivec2 back = (ivec2(SPECTRUM_N) - at) % SPECTRUM_N;
    const vec4 b = s.seeds[back.y * SPECTRUM_N + back.x];
    const vec2 c = cos(omega * clock), si = sin(omega * clock);
    const vec2 re = 0.5 * ((a.xz + b.xz) * c + (a.yw + b.yw) * si);
    const vec2 im = 0.5 * ((a.yw - b.yw) * c - (a.xz - b.xz) * si);
    return vec4(re.x - im.y, im.x + re.y, k.x * re.x - k.y * im.y, k.x * im.x + k.y * re.y);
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
        const vec4 u = spectrumLine[i0];
        const vec4 x = spectrumLine[i0 + half_];
        const vec4 v = vec4(x.xz * w.x - x.yw * w.y, x.xz * w.y + x.yw * w.x).xzyw; // both lanes times w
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
        if ((p.x & 3) == 0)
        {
            // Whitecaps (Tessendorf): the choppy surface folds where its Jacobian 1 - lambda
            // sum|k|H falls toward zero. Foam is born there and lasts a few seconds; the tile
            // repeats, so it stays on the crest that broke. Calm wind gives none. The long
            // band only (the shading's gust patches hide its repeat), four texels a thread.
            const float dt = clamp(s.whitecapClocks.y - s.whitecapClocks.x, 0.0, 0.1);
            const float lambda = SPECTRUM_HEIGHT_SCALE * (0.55 + 0.75 * w.windStrength) * smoothstep(0.3, 0.6, w.windStrength); // Beaufort 3 (~3.5 m/s) starts scattered whitecaps
            const float keep = exp(-dt / 2.5);
            const uint at = uint(p.y * SPECTRUM_N + p.x);
            const uint old = s.whitecap[at >> 2];
            uint packed = 0u;
            for (uint e = 0u; e < 4u; ++e)
            {
                const float before = float((old >> (8u * e)) & 0xFFu) / 255.0;
                const float cover = max(before * keep, smoothstep(0.15, 0.35, s.compression[at + e].x * lambda));
                packed |= uint(round(cover * 255.0)) << (8u * e);
            }
            s.whitecap[at >> 2] = packed;
        }
        return;
    }
    if (step == 0u && line == 0 && thread == 0u)
    {
        s.whitecapClocks = vec2(s.whitecapClocks.y, w.spectrumClock); // read by step 2 after its barrier
    }
    for (uint h = 0u; h < 2u; ++h)
    {
        const uint i = thread + h * 64u;
        const ivec2 at = step == 0u ? ivec2(i, line) : ivec2(line, i);
        const int t = at.y * SPECTRUM_N + at.x;
        const vec4 value = step == 0u ? spectrumAdvance(s, at, w.spectrumClock) : vec4(s.field[t], s.compression[t]);
        spectrumLine[bitReverse7(i)] = value;
    }
    barrier();
    spectrumTransform(thread);
    for (uint h = 0u; h < 2u; ++h)
    {
        const uint i = thread + h * 64u;
        const ivec2 at = step == 0u ? ivec2(i, line) : ivec2(line, i);
        s.field[at.y * SPECTRUM_N + at.x] = spectrumLine[i].xy;
        s.compression[at.y * SPECTRUM_N + at.x] = spectrumLine[i].zw;
    }
}

// The planar reflection's light, a texel of it (asrProbes.glsl's PlanarRef): its surface lit
// as the screen lights one (the main view's shadow maps, the sky's and probes' ambient), seen
// through the air between the water and it. Written exposed.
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
    const float distance = texelFetch(planarDistanceImage, ivec2(texel), 0).r;
    if (distance <= 0.0)
    {
        planar.words[i] = planar.words[i + count] = 0u; // no cover
        return;
    }
    const float height = probes.gridOrigin.w;
    const vec2 uv = (vec2(texel) + 0.5) / vec2(size);
    vec3 direction = viewDirection(view, uv * 2.0 - 1.0);
    direction.z = -direction.z; // from the mirrored eye
    const vec3 point = planarEye(view, height) + direction * distance;
    const vec3 base = srgbToLinear(texelFetch(planarColorImage, ivec2(texel), 0).rgb);
    const vec4 packed = texelFetch(planarNormalImage, ivec2(texel), 0);
    const vec3 normal = normalize(packed.xyz * 2.0 - 1.0);
    const vec2 shadow = sunMoonShadow(point - view.camera.xyz, normal, -direction) * cloudShade(point - view.camera.xyz);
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
        sum += weight * vec4(unpackHalf2x16(planar.words[i]), unpackHalf2x16(planar.words[i + count])); // zeros without cover
    }
    sum.rgb /= max(ExposureRef(view.exposure).exposure, 1e-20);
    return sum;
}

// ---- The view below the water (Sierra Water, MIT: dive.js underWindow, waterline.js) ----

const uint WATER_PHASE_UNDER = 0x300u; // push.phase: after phase 1, over its shading
const float WATER_LENS = 0.204;        // their portRadius: the lens the waterline crosses, metres
const float WATERLINE_SPAN = 4.5;      // pixels either side of the line the film blends over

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
    // As underwaterMedium(): Sierra's display values times the sun's light / pi, their daylight,
    // their shallow sandy water from the eye's depth plus a metre.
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
        // The bed's own sun shadow, as the resolve lit it (its true normal: looked up again
        // with `up` on a slope, the fine cascade shadowed the bed near the eye).
        const float shade = screenSunShadow(pixel).x;
        const float causticFade = causticDepthFade(bedDepth) * sunUp * shade;
        if (causticFade > 0.0 && waves)
        {
            base *= mix(1.0, causticFocus(pixel, w, point.xy, bedDepth, -sunDown), causticFade);
        }
#endif
    }

    // The water between (dive.js gather, for a clear lake: no silt, hull, wake, inlet or rapids).
    const float depth = min(36.0, t);
    const vec3 sunRay = -refract(-e.sunDirection, up, 0.7502);
    const vec2 refraction = sunRay.xy / max(0.001, sunRay.z);
    const float forward = max(0.0, dot(direction, sunRay));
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
    const float pitch = length(travelXY) * travel * stepShare / SPECTRUM_LENGTHS.y * float(WAVE_FOCUS_SIZE);
    const float footprint = max(1.0, 0.25 * pitch) / float(WAVE_FOCUS_SIZE); // their level, as texel steps
    float weight = exp(-0.147 * travel * 0.5 * stepShare);
    const float transmission = weight * weight;
    for (int i = 0; i < SHAFT_STEPS; ++i)
    {
        const vec2 foot = entry + travelXY * ((float(i) + 0.5) * travel * stepShare);
        shafts += (waves ? sampleBits(pixel, WATER_FOCUS_SLOT | (1u << 28), windFrame(w, foot) / SPECTRUM_LENGTHS.y, vec2(footprint, 0.0), vec2(0.0, footprint)).r : 0.5) * weight;
        weight *= transmission;
    }
    shafts *= 8.0 * stepShare;
    const WaterMedium medium = underwaterMedium(w, e, eye, direction, t, surface, scenery, shafts);
    vec3 result = (base * medium.kept + medium.added) * medium.gain;
    // Their specks, two grid sizes, brighter toward the sun. A lake has no current: they drift
    // as dive.js's still-water drift (2.8 and 4.7 cm/s) and rise 1.3 cm/s, never with the wind.
    // Under waves the water itself circles once a period, the circles shrinking with depth as
    // exp(-k depth) (deep-water orbits): the long band's, 26.4 m (k 0.238, 4.1 s), about 7 cm
    // across at the surface in a fresh wind, along the waves' direction.
    const float orbitK = 6.2831853 / SPECTRUM_LENGTHS.x;
    const float orbitPhase = sqrt(9.81 * orbitK) * w.spectrumClock;
    const float orbit = 0.035 * (0.55 + 0.75 * w.windStrength) * exp(-orbitK * max(surface - eye.z, 0.0));
    const vec3 drift = vec3(0.028, 0.047, -0.013) * w.spectrumClock + orbit * vec3(w.windRipple.zw * cos(orbitPhase), sin(orbitPhase));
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
    if (pixel.x >= int(view.pixelSize.x) || pixel.y >= int(view.pixelSize.y))
    {
        return;
    }
    if (view.debugView == 18u) // DEBUG_VIEW_WAKE_HEIGHTS, asrscenegraph.h
    {
        // One square per cell, +Y up. Display the signed height in layer A directly.
        // The soft compression keeps sub-millimetre arms visible beside the hull.
        AtmosphereRef grid = AtmosphereRef(view.atmosphere);
        const vec2 size = view.pixelSize.xy;
        const vec2 delta = (vec2(pixel) + 0.5 - 0.5 * size) * vec2(1.0, -1.0);
        const ivec2 offset = ivec2(floor(delta * (float(RIPPLE_SIZE) / min(size.x, size.y))));
        float shade = 0.0;
        if (all(lessThan(uvec2(offset + RIPPLE_SIZE / 2), uvec2(RIPPLE_SIZE))))
        {
            const ivec2 cell = (ivec2(grid.rippleCells.xy) + offset) & (RIPPLE_SIZE - 1);
            const float h = grid.rippleActive == 0u ? 0.0 : imageLoad(ripples, ivec3(cell, 0)).r;
            shade = 0.5 + 0.5 * h / (0.001 + abs(h));
        }
        imageStore(sceneColor, pixel, vec4(vec3(shade), 0.0));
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
            // Dry pixels keep the real eye, lifted only out of the water. Starting them from the
            // lens height (up to WATER_LENS off the eye) moved the waterline and mis-shaded the
            // shallows, flipping as waves crossed the 1 m test above (user, 17 Dec 2026).
            camera.z = max(camera.z, waterHeightAt(w, camera.xy) + 1e-3);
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
    const bool excluded = texelFetch(sampler2D(refractionImage, samplers[SHADOW_GATHER_SAMPLER]), pixel, 0).a > 0.5;
    if ((behind > 0.0 && behind <= waterDepth) || excluded)
    {
#ifndef ASR_WATER_CLASSIC
        // Terrain in front of the water: the shore lace carries on a little above the waterline
        // (shoreRunUp). Only here, so the run-up can never hide water that is drawn.
        if (!excluded && behind > 0.0 && behind < 200.0 * along && pixelKind(view, pixel) == RESOLVE_KIND_TERRAIN)
        {
            const vec3 eye = view.camera.xyz;
            const vec3 ground = eye + direction * (behind / max(along, 1e-4));
            // From the flat level the water is drawn at (waterHit), so the band starts exactly at
            // the visible line: from the wave surface, waves taller than the band hid it.
            const float above = ground.z - waterHeightAt(w, ground.xy);
            if (above > -0.05 && above < SHORE_CLIMB_MAX)
            {
                const vec2 step = 2.0 * view.pixelSize.zw;
                const vec2 gDx = planePoint(eye, viewDirection(view, ndc + vec2(step.x, 0.0)), ground.z, ground.xy + vec2(1e3)) - ground.xy;
                const vec2 gDy = planePoint(eye, viewDirection(view, ndc + vec2(0.0, step.y)), ground.z, ground.xy + vec2(1e3)) - ground.xy;
                const float run = shoreRunUp(w, pixel, above, ground.xy, gDx, gDy);
                if (run > 0.0)
                {
                    const vec3 up = vec3(0.0, 0.0, 1.0);
                    const float exposure = max(ExposureRef(view.exposure).exposure, 1e-20);
                    // Looked up a little above the sand: at the surface the terrain shadowed itself
                    // and the lace came out dark.
                    const vec2 shadow = sunMoonShadow(ground + 0.15 * up - eye, up, -direction) * cloudShade(ground - eye);
                    findProbes(ground, up);
                    findLocalLights(vec2(pixel), ground);
                    gAmbientOcclusion = 1.0;
                    const vec3 irradiance = surfaceIrradiance(probeAmbient(up), up, shadow);
                    // The aerial veil is linear in colour: veiling the foam alone keeps the mix right.
                    const vec3 foam = applyAerial(loadAtmosphere(view.atmosphere),
                                                  irradiance * (vec3(0.82, 0.88, 0.86) / ATMOSPHERE_PI),
                                                  uv, behind / max(along, 1e-4));
                    const vec3 shown = mix(imageLoad(sceneColor, pixel).rgb, foam * exposure, run);
                    imageStore(sceneColor, pixel, vec4(min(shown, vec3(60000.0)), 0.0));
                }
            }
        }
#endif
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
    float whitecap = 0.0; // the crests' lasting foam, joins the impact wash (wakeFoam)
    if (spectral)
    {
        // Sierra Water's waves (spectrum.js, optics.js) in the wind's frame, stronger with it.
        const vec2 along = w.windRipple.zw;
        const vec2 across = vec2(-along.y, along.x);
        const mat2 toWind = mat2(along.x, across.x, along.y, across.y);
        const float amount = 0.55 + 0.75 * w.windStrength;
        vec2 longSlope;
        // Over the bed (Sierra Water's shoal.js): the waves lose their slope as they feel the
        // bottom, and arrive late where it slows them, so their crests turn to the shore and
        // close up. The delay shifts the along-wind coordinate; its slope joins the chain rule.
        const vec4 bed = waterBedAt(w, point.xy);
        vec2 p = windFrame(w, point.xy);
        p.x += bed.y;
        const vec2 bands = waveBandsOverBed(bed.x);
        const vec2 s = surfaceWind(pixel, p, toWind * xyDx, toWind * xyDy, amount, bands, longSlope);
        {
            // Whitecaps where the long band's crests fold; the bed calms them as it calms the
            // slopes. The short band's 5.82 m tile repeated as a visible grid, so it gives none,
            // and gust patches (the froth at ~100 m, turned off the wind frame) break the
            // long band's 26.4 m repeat, as real whitecaps gather where the wind gusts.
            const vec2 dxw = toWind * xyDx, dyw = toWind * xyDy;
            const float far = sampleBits(pixel, WATER_WHITECAP_SLOT | (1u << 28), p / 26.4, dxw / 26.4, dyw / 26.4).r;
            float gust = 1.0;
            if (w.waterFroth != WATER_NO_TEXTURE)
            {
                const mat2 turn = mat2(0.6, 0.8, -0.8, 0.6) / 97.0;
                gust = smoothstep(0.42, 0.62, sampleBits(pixel, w.waterFroth, turn * p, turn * dxw, turn * dyw).r);
            }
            whitecap = far * bands.x * gust;
        }
        wave1 = wave2 = wave3 = vec3(along * s.x + across * s.y + bed.zw * s.x, 1.0);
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
        const vec2 windUv = windFrame(w, point.xy) / 1.5 - vec2(w.windRipple.x, 0.0);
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

#ifndef ASR_WATER_CLASSIC
    // Waves calm down in the last half metre of depth: the bed takes their energy. Full ripples
    // to the waterline made the shore look and its foam restless (user, 17 Dec 2026).
    // If even the nearest surface is deep, the bed cannot calm these waves.
    const float drop = -direction.z / max(along, 1e-4);
    const float nearestDepth = (behind - waterDepth) * drop;
    float shoreBedDepth = 0.6;
    if (behind > 0.0 && nearestDepth < 0.6)
    {
        shoreBedDepth = pixelKind(view, pixel) == RESOLVE_KIND_TERRAIN
            ? nearestDepth : hiddenBedDepth(view, pixel, waterDepth, drop);
        const float calm = mix(SHORE_CALM, 1.0, smoothstep(0.02, 0.6, shoreBedDepth));
        wave1.xy *= calm;
        wave2.xy *= calm;
        wave3.xy *= calm;
    }
#endif
    // Ripples and wakes tilt every layer, so they reach the Fresnel factors as the waves do.
    const vec4 wake = rippleSurface(w, point.xy);
    const vec3 ripple = vec3(-wake.xy * RIPPLE_SLOPE_SCALE, 0.0);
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

    // Keep a single refracted colour sample. Only its coordinates ease into
    // the waterline, so no straight copy is blended over the bent image.
    const float dist = t;
    vec2 distorted = clamp(uv + waver.xy * w.waterShade.y / max(sqrt(dist), 1.0) * 2.0, vec2(0.0), vec2(0.999));
    // An offset landing on what is in front of the water (a body standing in it) is drawn
    // back toward the pixel until it lands in the water: snapping straight to the pixel drew
    // the unbent body beside the bent one (user, 16 Dec 2026). The opposite offset is tried
    // too: shrinking alone ended on the pixel itself just under the surface, a thin band of
    // straight outline where a leg leaves the water (user, 17 Dec 2026).
    vec2 offset = distorted - uv;
#ifndef ASR_WATER_CLASSIC
    offset *= contactBend(view, pixel, offset, behind, waterDepth, drop);
#endif
    float seenDepth = behind;
    const float shares[4] = float[4](1.0, -1.0, 0.5, -0.5);
    for (int i = 0; i < 5; ++i)
    {
#ifndef ASR_WATER_CLASSIC
        // Only a rejected lookup needs the other side checked.
        if (i == 1)
            offset *= contactBend(view, pixel, -offset, behind, waterDepth, drop);
#endif
        const vec2 tried = i < 4 ? clamp(uv + offset * shares[i], vec2(0.0), vec2(0.999)) : uv;
        const ivec2 triedPixel = min(ivec2(tried * view.pixelSize.xy), ivec2(view.pixelSize.xy) - 1);
        const float depthThere = i < 4 ? opaqueDepth(view, triedPixel) : behind;
        if (i == 4 || !(depthThere > 0.0 && depthThere < waterDepth - 0.05))
        {
            distorted = tried;
            seenDepth = depthThere;
            break;
        }
    }
    const float exposure = max(e.exposure, 1e-20);
    const vec3 through = textureLod(sampler2D(refractionImage, samplers[SHADOW_GATHER_SAMPLER]), distorted, 0.0).rgb / exposure;

    // Lighting at the surface: the sun and moon past the shadow maps, the sky, local lights.
    const vec2 clouds = cloudShade(relative);
    const vec2 unclouded = sunMoonShadow(relative, up, toCamera); // the sun's glint has its own clouds, below
    const vec2 shadow = unclouded * clouds;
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
    // Caustics on a bed 5 cm to 8 m down, in the sun, fading out as the sun sets. Under a
    // caster above the water the bed is shaded where the bent ray meets the surface
    // (asrSceneResolve.glsl's storeSunShadow()), not under the surface point's own shadow.
    const vec2 bentAcross = e.sunDirection.xy / 1.333;
    const vec3 bentSun = vec3(bentAcross, sqrt(max(1.0 - dot(bentAcross, bentAcross), 0.04)));
    float causticFade = causticDepthFade(bedDepth) * smoothstep(0.0, 0.15, e.sunDirection.z);
    if (causticFade > 0.0 && below < 1e3)
    {
        const float rise = -direction.z * below;
        causticFade *= clouds.x * asr_shadow_sun(relative + direction * below + bentSun * (rise / bentSun.z), vec3(0.0));
    }
    if (causticFade > 0.0 && (w.waterNormalTexture != WATER_NO_TEXTURE || w.waterSpectrum != 0ul))
    {
        const vec3 sunDown = vec3(-e.sunDirection.xy / 1.333, -sunDownCos);
        kept *= mix(1.0, causticFocus(pixel, w, point.xy + direction.xy * below, bedDepth, -sunDown), causticFade);
    }
#endif
    // The water's body scatters the light of the column along the ray under the surface, each
    // part lit by the bent sun: the surface point's own shadow laid a second copy of a
    // caster's shadow where the straight ray meets the water, apart from the bed's (user,
    // 18 December 2026). Three points down the first 8 m, each looked up where its bent ray
    // meets the surface (as the bed's, storeSunShadow()).
    vec3 fogIrradiance = irradiance;
    if (e.sunDirection.z > 0.0 && below > 0.0)
    {
        const vec2 across = e.sunDirection.xy / 1.333;
        const vec3 bent = vec3(across, sqrt(max(1.0 - dot(across, across), 0.04)));
        const float reach = min(below, 8.0);
        float column = 0.0;
        for (int i = 0; i < 3; ++i)
        {
            const float t = reach * (float(i) + 0.5) / 3.0;
            column += asr_shadow_sun(relative + direction * t + bent * (-direction.z * t / bent.z), vec3(0.0));
        }
        fogIrradiance = surfaceIrradiance(probeAmbient(up), up, vec2(column / 3.0 * clouds.x, shadow.y));
    }
    const vec3 fogLight = w.waterFog.rgb * fogIrradiance * (1.0 / ATMOSPHERE_PI);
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
    vec3 refracted = through * kept + fogLight * veil + waveLight * facing;
    // Test the refracted hit before clamping its path to 10 cm.
    float swash = 0.0;
    float filmCover = 1.0;
#ifndef ASR_WATER_CLASSIC
    // Taken where the refraction looks (seenDepth, its pixel), not at the pixel: a leg's
    // pixels showing the bent bed missed the shallow tint and kept the leg's straight outline
    // (user, 17 Dec 2026).
    const ivec2 seenPixel = min(ivec2(distorted * view.pixelSize.xy), ivec2(view.pixelSize.xy) - 1);
    const float shoreDepth = (seenDepth - waterDepth) * es / max(along, 1e-4);
    if (shoreDepth > 0.0 && shoreDepth < 3.0 && pixelKind(view, seenPixel) == RESOLVE_KIND_TERRAIN)
    {
        // Let the bed show through the thin edge. Shallow scattering keeps
        // the region's water colour and fades back to the lake optics.
        const float shallow = 1.0 - smoothstep(0.55, 3.0, shoreDepth);
        const float tint = shallow * smoothstep(0.0, 0.7, shoreDepth) * min(kd / 16.0, 1.0);
        refracted += fogLight * vec3(0.32, 0.54, 0.23) * tint;
        refracted = mix(refracted, through, 0.7 * (1.0 - smoothstep(0.0, 0.65, shoreDepth)));
    }
    // Foam and film meet the run-up at the actual waterline. Refraction can
    // sample dry sand there, dropping both and opening a gap along the bank.
    filmCover = smoothstep(0.0, 0.055, shoreBedDepth);
    swash = shoreFoam(w, pixel, shoreBedDepth, point.xy, xyDx, xyDy);
#endif
    const float impact = max(impactFoam(w, point.xy + 0.14 * wavef.xy), whitecap);
    const vec4 froth = wakeFoam(w, pixel, wake, impact, point.xy, xyDx, xyDy, wavef.xy, direction,
                                below, irradiance / ATMOSPHERE_PI, refracted);
    const float foam = froth.a;

    // The reflection: probes and the sky at the waves' angle, as blurred as blur_multiplier.
    const float gloss = clamp(1.0 - w.waterShade.w, 0.0, 1.0);
    // A ray the waves send downward meets the next wave and goes up again: at grazing angles
    // most do, and lit by the ambient instead they drew a grey band along the horizon.
    vec3 reflected = reflect(direction, waveIbl);
    reflected.z = abs(reflected.z);
    const vec3 ambient = ambientIrradiance(reflected) * (1.0 / ATMOSPHERE_PI);
    // With the EEP clouds: a calm sea under a cloud bank showed a clear sky's gradient (user, 22 Dec 2026).
    const vec3 sky = cloudedSky(atmosphere, reflected, environmentSky(atmosphere, reflected), 2.0 / (view.pixelSize.x * view.projection.x));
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
    s.normalVariance = 0.0;
    s.envIntensity = 0.0;
    s.emissive = 0.0;
    s.shadow = shadow;
    s.pbr = true;
    s.metallic = 1.0;
    const float baseAlpha = w.waterShade.w * w.waterShade.w; // roughness squared, as the BRDF's alpha
    const float alpha = mix(clamp(sqrt(baseAlpha * baseAlpha + 2.0 * slopeVariance), 2e-3, 1.0), 0.72, foam);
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
            // sun took the whole path away (user, 16 Dec 2026). The cover before EEP's horizon
            // fade, as the sky's disc uses: the faded cover tends to 0 at the horizon, and a
            // setting sun hidden in the sky still shone on the sea (user, 18 Dec 2026). Squared.
            const float clear = 1.0 - min(shape.cover / hit.fade, 1.0);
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
        const float sunShadow = e.sunDirection.z > 0.0 ? unclouded.x : 1.0;
        glints += min(pbrHighlight(s, toCamera, sunPoint, e.sunLight * sunShadow * sunNorm * sunNorm), e.sunLight * 10.0);
        glints += min(pbrHighlight(s, toCamera, e.moonDirection, e.moonLight * shadow.y), e.moonLight * 10.0);
        glints += localLights(s, toCamera, true);
    }

    vec3 shown = mix(refracted, radiance, reflectShare) + glints;
    shown = mix(through, shown, filmCover);
    shown = mix(shown, irradiance * (vec3(0.82, 0.88, 0.86) / ATMOSPHERE_PI), swash);
    // Opaque bubbles replace the transmitted and reflected light with diffuse white.
    shown = mix(shown, froth.rgb, foam);
    shown = applyAerial(atmosphere, shown, uv, dist);
    imageStore(sceneColor, pixel, vec4(min(shown * exposure, vec3(60000.0)), 0.0));
}
