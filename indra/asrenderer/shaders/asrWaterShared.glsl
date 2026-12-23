/**
 * asrWaterShared.glsl
 * The water's pieces every pass below the water needs: its height, the waves' frame and
 * heights, and the water between the eye and a point seen under it. Included by asrWater.glsl
 * (the water pass) and asrSceneMacOIT.glsl (blended layers seen from below the water), so
 * both see one water. Needs asrAtmosphere.glsl (AtmosphereRef) and the scene's ExposureRef.
 *
 * underwaterMedium() is Sierra Water's underwater gather (dive.js, MIT, credited in
 * asrWater.glsl's header) for a clear lake: no silt, hull, wake, inlet or rapids.
 */
#ifndef ASR_WATER_SHARED_GLSL
#define ASR_WATER_SHARED_GLSL

const int WAVE_FOCUS_SIZE = 256;
const int SPECTRUM_N = 128;
const vec2 SPECTRUM_LENGTHS = vec2(26.4, 5.82);
const float SPECTRUM_HEIGHT_SCALE = 0.88; // the waves' heights as the shading scales their slopes

// The wave spectrum's work buffer (asratmosphere.h).
layout(buffer_reference, std430) buffer SpectrumRef
{
    vec4 seeds[SPECTRUM_N * SPECTRUM_N];  // each band's complex amplitude
    vec2 field[SPECTRUM_N * SPECTRUM_N];  // band 0 real, band 1 imaginary
    uvec2 slopes[SPECTRUM_N * SPECTRUM_N]; // half floats: band 0 xy, band 1 xy
    uint focus[WAVE_FOCUS_SIZE * WAVE_FOCUS_SIZE / 4]; // bytes: the focused light
    uint impacts[2 * 256 * 256]; // contact strength, then persistent foam
    vec2 compression[SPECTRUM_N * SPECTRUM_N]; // sum |k| H: band 0 real, band 1 imaginary (Tessendorf's Jacobian)
    uint whitecap[SPECTRUM_N * SPECTRUM_N / 4]; // R8 texels, four per uint: the long band's lasting crest foam
    vec2 whitecapClocks; // the spectrum clock at the previous advance, then at this one
};

uint impactIndex(ivec2 cell, uint layer)
{
    const uvec2 at = uvec2(cell) & 255u;
    return (layer - 1u) * 65536u + at.y * 256u + at.x;
}

// A world point in the waves' frame, metres: turned to their direction (the first wind's, then
// fixed: advanceRipples()).
vec2 windFrame(AtmosphereRef w, vec2 xy)
{
    const vec2 along = w.windRipple.zw;
    return vec2(dot(along, xy), dot(vec2(-along.y, along.x), xy));
}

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

// Water shows where the camera is above it and the view meets it: a surface below its
// level (seen through it), or a sky pixel looking below the horizon over the open sea.
bool waterShown(ViewRef view, vec3 point)
{
    AtmosphereRef water = AtmosphereRef(view.atmosphere);
    if (water.waterGrid.z <= 0.0 || view.camera.z < waterHeightAt(water, view.camera.xy))
    {
        return false;
    }
    return point.z < waterHeightAt(water, point.xy);
}

// The bed around the camera (asratmosphere.h WaterBed, baked by bakeWaterBed()): per cell
// the depth, the long waves' delay (Sierra Water's shoal.js) and its x and y slopes.
layout(buffer_reference, std430) readonly buffer WaterBedRef { uvec2 cells[]; };
const int WATER_BED_SIZE = 128;
const float WATER_BED_SPACING = 2.0;
const float WATER_BED_DEEP = 64.0; // the depth off the bed: deeper than any wave feels

// Bilinear: depth, delay, d delay / dx, d delay / dy; deep and unbent off the bed.
vec4 waterBedAt(AtmosphereRef a, vec2 xy)
{
    const vec2 g = (xy - a.waterBedOrigin) / WATER_BED_SPACING;
    const ivec2 i = ivec2(floor(g));
    if (a.waterBed == 0ul || any(lessThan(i, ivec2(0))) || any(greaterThanEqual(i, ivec2(WATER_BED_SIZE - 1))))
    {
        return vec4(WATER_BED_DEEP, 0.0, 0.0, 0.0);
    }
    WaterBedRef bed = WaterBedRef(a.waterBed);
    const int at = i.y * WATER_BED_SIZE + i.x;
    const uvec2 c00 = bed.cells[at], c10 = bed.cells[at + 1];
    const uvec2 c01 = bed.cells[at + WATER_BED_SIZE], c11 = bed.cells[at + WATER_BED_SIZE + 1];
    const vec4 v00 = vec4(unpackHalf2x16(c00.x), unpackHalf2x16(c00.y));
    const vec4 v10 = vec4(unpackHalf2x16(c10.x), unpackHalf2x16(c10.y));
    const vec4 v01 = vec4(unpackHalf2x16(c01.x), unpackHalf2x16(c01.y));
    const vec4 v11 = vec4(unpackHalf2x16(c11.x), unpackHalf2x16(c11.y));
    const vec2 f = g - vec2(i);
    vec4 v = mix(mix(v00, v10, f.x), mix(v01, v11, f.x), f.y);
    // The last 16 m of the bed fade to deep water, so its edge leaves no seam in the waves.
    const vec2 edge = min(g, vec2(WATER_BED_SIZE - 1) - g) / 8.0;
    v.x = mix(WATER_BED_DEEP, v.x, smoothstep(0.0, 1.0, min(edge.x, edge.y)));
    return v;
}

// How much of a wave band's slope survives over a bed this deep. tanh(kh), the shallow-water
// share of its speed squared for the band's peak wavelength (spectrum.js: 4.6 m, 0.96 m),
// only bites in the last half metre; SL's long wading shelves still rolled like open water
// (user, 18 Dec 2026). Sheltered shallows: half at 1.5 m, a quarter at 0.5 m, open water by 6 m.
vec2 waveBandsOverBed(float depth)
{
    const float h = max(depth, 0.0);
    const vec2 k = 6.2831853 / vec2(4.6, 0.96);
    const float sheltered = mix(h / (h + 1.5), 1.0, smoothstep(2.0, 6.0, h));
    return min(tanh(k * h), vec2(sheltered));
}

// The waves' height at a world point: both spectrum bands, bilinear, as the shading scales them.
float spectrumHeight(AtmosphereRef w, vec2 xy)
{
#ifndef ASR_WATER_CLASSIC
    if (w.waterSpectrum != 0ul)
    {
        SpectrumRef s = SpectrumRef(w.waterSpectrum);
        const vec2 p = windFrame(w, xy);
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
        return h * SPECTRUM_HEIGHT_SCALE * (0.55 + 0.75 * w.windStrength);
    }
#endif
    return 0.0;
}

// The water's surface over a point, with the waves.
float waterSurfaceAt(AtmosphereRef w, vec2 xy)
{
    return waterHeightAt(w, xy) + spectrumHeight(w, xy);
}

// The water between an eye below the surface and what it sees `t` metres along `direction`:
// seen = colour * kept + added, then all times gain (the eye's adaptation). `scenery`: a
// surface under the water (not the surface's underside); `shafts`: Sierra's sum of the focused
// light along the ray (their 8 weighted steps' worth), before their distant merge.
struct WaterMedium
{
    vec3 kept;
    vec3 added;
    float gain;
};

WaterMedium underwaterMedium(AtmosphereRef w, ExposureRef e, vec3 eye, vec3 direction, float t, float surface, bool scenery, float shafts)
{
    const vec3 up = vec3(0.0, 0.0, 1.0);
    const float light = smoothstep(0.0, 0.15, e.sunDirection.z); // their daylight
    // Their values are display values for a day's light: times the sun's light / pi here.
    const vec3 sunScale = e.sunLight * (1.0 / ATMOSPHERE_PI);
    // Their shallow sandy water: from the bed's depth under the eye, unknown here, so from the
    // eye's depth plus a metre.
    const float shelf = clamp((4.6 - (surface - eye.z + 1.0)) / 3.6, 0.0, 1.0);
    const float depth = min(36.0, t);
    const float h = max(0.0, surface - (eye.z + direction.z * depth));
    const vec3 sunRay = -refract(-e.sunDirection, up, 0.7502);
    const float scatteringCosine = clamp(dot(direction, sunRay), -1.0, 1.0);
    const float forward = max(0.0, scatteringCosine);
    // Their lake loss (lake-optics.js), scaled by the EEP fog density: turbidity 1 is their
    // clear lake, near EEP density 17.
    const float turbidity = w.waterFog.w * 0.0202 / 0.353;
    const vec3 lakeAbsorption = vec3(0.298, 0.058, 0.044);
    const vec3 lakeExtinction = lakeAbsorption + 0.22;
    const float incoming = h * mix(1.193, 1.0 / max(sunRay.z, 0.05), light);
    const vec3 tau = (lakeAbsorption * (depth + incoming) + 0.22 * depth + 0.03 * h) * turbidity;
    const vec3 beta = lakeExtinction * turbidity;
    const float point = 0.5 + 0.5 * direction.z;
    vec3 ambient = mix(vec3(0.0014, 0.017, 0.028), vec3(0.006, 0.074, 0.094), point * point) * (0.41 + 0.59 * light);
    // Unresolved distant shafts merge into the blue-green water column.
    const float distant = 0.84 * smoothstep(3.0, 13.0, depth) * (1.0 - 0.49 * forward);
    shafts = mix(shafts, 1.51, 0.79 * distant);
    ambient += vec3(0.002, 0.017, 0.028) * distant * light;
    const vec3 scatter = ambient + light * vec3(0.095, 0.205, 0.196) * (0.24 + 0.76 * forward) * (shafts * 0.195 + 0.91 * pow(forward, 9.0));
    const vec3 T = exp(-tau);
    const vec3 veil = 1.0 - exp(-beta * depth);
    // The eye adapts below the split view; the floor's diffuse return is warmer in shallows.
    const float adapt = light * smoothstep(0.095, 0.73, max(0.0, surface - eye.z));
    const float skin = scenery ? 0.0 : smoothstep(0.05, 0.76, direction.z);
    const float bounce = mix(0.26, 1.43, shelf) * (1.0 - 0.36 * smoothstep(2.0, 11.0, depth)) * (1.0 - 0.90 * skin);
    const vec3 tint = mix(vec3(1.0), vec3(1.34, 1.103, 0.721), bounce * adapt);
    // Relative Henyey-Greenstein lobe, g 0.575.
    const float hg = 0.669375 * pow(1.330625 - 1.15 * scatteringCosine, -1.5);
    const vec3 flux = mix(vec3(0.038, 0.077, 0.092), vec3(0.15, 0.139, 0.064), bounce);
    const float roof = smoothstep(-0.01, 0.64, direction.z);
    const vec3 broad = flux * (0.288 * hg + 0.221) * (0.235 + 0.185 * shafts) + flux * 0.248 * roof * (0.64 + 0.34 * hg);
    WaterMedium m;
    m.kept = T * mix(vec3(1.0), tint, 0.74);
    m.added = sunScale * (scatter * tint * veil + broad * adapt * (1.0 - exp(-min(11.0, depth) * 0.264)));
    m.gain = 1.0 + (0.473 + 0.34 * skin) * adapt;
    return m;
}

#endif // ASR_WATER_SHARED_GLSL
