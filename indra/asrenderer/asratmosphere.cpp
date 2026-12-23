/**
 * @file asratmosphere.cpp
 * asratmosphere.cpp
 * See asratmosphere.h. The Earth values are those of Hillaire's 2020 sample code
 * (SkyAtmosphereCommon.cpp, MIT licence, Copyright Epic Games, Inc.).
 * @author chanayane@ayanestorm
 *
 * $LicenseInfo:firstyear=2026&license=viewerlgpl$
 * AyaneStorm Viewer Source Code
 * Copyright (C) 2026, Ayane Lyla
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation;
 * version 2.1 of the License only.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301  USA
 *
 * $/LicenseInfo$
 */
#include "asratmosphere.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

namespace asr
{

namespace
{
// Keeps the camera above the ground sphere, so rays never start inside the planet. The
// sample offsets by the same amount (PLANET_RADIUS_OFFSET).
constexpr float GROUND_OFFSET = 0.01f; // km

void set3(float out[3], float x, float y, float z)
{
    out[0] = x;
    out[1] = y;
    out[2] = z;
}

void packProfile(float out[3][4], const AtmosphereProfile& profile)
{
    for (uint32_t i = 0; i < 2; ++i)
    {
        const AtmosphereLayer& layer = profile.layers[i];
        out[i][0] = layer.expTerm;
        out[i][1] = layer.expScale;
        out[i][2] = layer.linearTerm;
        out[i][3] = layer.constantTerm;
    }
    out[2][0] = profile.layers[0].width;
    out[2][1] = out[2][2] = out[2][3] = 0.f;
}
} // namespace

SkyInput earthSky()
{
    SkyInput sky;
    sky.bottomRadius = 6360.f;
    sky.topRadius = 6460.f;
    sky.rayleigh.layers[1].expTerm = 1.f;
    sky.rayleigh.layers[1].expScale = -1.f / 8.f;
    sky.mie.layers[1].expTerm = 1.f;
    sky.mie.layers[1].expScale = -1.f / 1.2f;
    // Ozone: a tent peaking at 25 km, rising from 10 km and gone at 40 km.
    sky.absorption.layers[0].width = 25.f;
    sky.absorption.layers[0].linearTerm = 1.f / 15.f;
    sky.absorption.layers[0].constantTerm = -2.f / 3.f;
    sky.absorption.layers[1].linearTerm = -1.f / 15.f;
    sky.absorption.layers[1].constantTerm = 8.f / 3.f;
    set3(sky.rayleighScattering, 0.005802f, 0.013558f, 0.033100f);
    set3(sky.mieScattering, 0.003996f, 0.003996f, 0.003996f);
    set3(sky.mieExtinction, 0.00444f, 0.00444f, 0.00444f);
    set3(sky.absorptionExtinction, 0.00065f, 0.001881f, 0.000085f);
    sky.mieG = 0.8f;
    set3(sky.groundAlbedo, 0.f, 0.f, 0.f);
    sky.multipleScattering = 1.f;
    // Mid-morning, so a test that sets nothing sees a lit sky.
    const float elevation = 0.6f;
    set3(sky.sunDirection, std::cos(elevation) * 0.6f, std::cos(elevation) * 0.8f, std::sin(elevation));
    sky.sunAngularRadius = 0.5f * 0.505f * 3.14159265f / 180.f; // the sample's disc
    set3(sky.sunIlluminance, 1.f, 1.f, 1.f);
    sky.seaLevel = 20.f; // SL's default water height
    return sky;
}

void fillAtmosphere(GpuAtmosphere& out, const SkyInput& sky, float cameraZ, float drawDistance)
{
    out = GpuAtmosphere{};
    std::copy(sky.rayleighScattering, sky.rayleighScattering + 3, out.rayleighScattering);
    std::copy(sky.mieScattering, sky.mieScattering + 3, out.mieScattering);
    std::copy(sky.mieExtinction, sky.mieExtinction + 3, out.mieExtinction);
    std::copy(sky.absorptionExtinction, sky.absorptionExtinction + 3, out.absorptionExtinction);
    std::copy(sky.groundAlbedo, sky.groundAlbedo + 3, out.groundAlbedo);
    std::copy(sky.sunDirection, sky.sunDirection + 3, out.sunDirection);
    std::copy(sky.sunIlluminance, sky.sunIlluminance + 3, out.sunIlluminance);
    out.bottomRadius = sky.bottomRadius;
    out.topRadius = std::max(sky.topRadius, sky.bottomRadius + 2.f * GROUND_OFFSET);
    out.mieG = std::clamp(sky.mieG, -0.999f, 0.999f);
    out.multipleScattering = sky.multipleScattering;
    out.sunCosRadius = std::cos(sky.sunAngularRadius);
    // Inside the atmosphere: SL cameras never leave it, and the tables assume it.
    const float height = (cameraZ - sky.seaLevel) * 0.001f;
    out.cameraHeight = std::clamp(height, GROUND_OFFSET, out.topRadius - out.bottomRadius - GROUND_OFFSET);
    packProfile(out.profiles[0], sky.rayleigh);
    packProfile(out.profiles[1], sky.mie);
    packProfile(out.profiles[2], sky.absorption);

    out.sunTexture = sky.sunTexture;
    out.sunTextureRadius = sky.sunTextureRadius;
    std::copy(sky.sunUp, sky.sunUp + 3, out.sunUp);
    out.moonTexture = sky.moonTexture;
    std::copy(sky.moonDirection, sky.moonDirection + 3, out.moonDirection);
    std::copy(sky.moonUp, sky.moonUp + 3, out.moonUp);
    std::copy(sky.moonIlluminance, sky.moonIlluminance + 3, out.moonIlluminance);
    out.moonAngularRadius = sky.moonAngularRadius;
    out.moonNormalTexture = sky.moonNormalTexture;
    out.moonSphere = sky.moonSphere ? 1u : 0u;
    // Where the sphere is lit from, by its phase: from behind the moon at new (theta pi), from
    // the viewer at full (0), from the disc's right at first quarter, turned by the tilt.
    const float* d = sky.moonDirection;
    float up[3];
    const float upAlong = sky.moonUp[0] * d[0] + sky.moonUp[1] * d[1] + sky.moonUp[2] * d[2];
    float upLength = 0.f;
    for (int i = 0; i < 3; ++i)
    {
        up[i] = sky.moonUp[i] - d[i] * upAlong;
        upLength += up[i] * up[i];
    }
    upLength = std::sqrt(std::max(upLength, 1e-12f));
    for (float& u : up)
    {
        u /= upLength;
    }
    // right = up x toViewer, toViewer = -d
    const float right[3] = { -(up[1] * d[2] - up[2] * d[1]), -(up[2] * d[0] - up[0] * d[2]), -(up[0] * d[1] - up[1] * d[0]) };
    const float theta = 3.14159265f * (1.f - 2.f * (sky.moonPhase - std::floor(sky.moonPhase)));
    const float tiltCos = std::cos(sky.moonPhaseTilt);
    const float tiltSin = std::sin(sky.moonPhaseTilt);
    for (int i = 0; i < 3; ++i)
    {
        const float side = tiltCos * right[i] + tiltSin * up[i];
        out.moonLightDirection[i] = std::cos(theta) * -d[i] + std::sin(theta) * side;
    }
    out.moonTerminatorSoftness = std::max(sky.moonTerminatorSoftness, 0.f);
    out.moonEarthshine = std::max(sky.moonEarthshine, 0.f);
    out.moonRelief = std::max(sky.moonRelief, 0.f);
    out.moonHaloStrength = std::max(sky.moonHaloStrength, 0.f);
    out.moonHaloRadius = std::max(sky.moonHaloRadius, 1.01f);
    out.moonHaloSoftness = std::max(sky.moonHaloSoftness, 0.05f);
    out.moonBrightness = std::max(sky.moonBrightness, 0.f);
    out.moonSkyScale = 1.f;
    if (sky.moonSphere)
    {
        // Lommel-Seeliger's sphere, as the moon's shading: its light at phase angle alpha
        // (light, moon, viewer) against full moon.
        const float* light = out.moonLightDirection;
        const float cosAlpha = -(light[0] * sky.moonDirection[0] + light[1] * sky.moonDirection[1] + light[2] * sky.moonDirection[2]);
        const float alpha = std::acos(std::clamp(cosAlpha, -1.f, 1.f));
        const float q = alpha * 0.25f;
        out.moonSkyScale = alpha < 1e-4f ? 1.f
                         : alpha > 3.1415f ? 0.f
                         : std::max(0.f, 1.f - std::sin(2.f * q) * std::tan(2.f * q) * std::log(1.f / std::tan(q)));
    }
    // The disc, or a square's corner (sqrt(2) times its half side): nothing lies outside. A
    // sphere's edge is smoothed over a pixel just past its radius.
    float reach = sky.moonSphere ? 1.05f : sky.moonTexture == NO_SKY_TEXTURE ? 1.f : 1.41422f;
    if (out.moonHaloStrength > 0.f)
    {
        reach = std::max(reach, out.moonHaloRadius);
    }
    out.moonCosRadius = std::cos(std::min(sky.moonAngularRadius * reach, 3.1f));
    out.aerialDistance = (drawDistance > 0.f ? drawDistance : AERIAL_DEFAULT_DISTANCE) * 0.001f;

    out.starBrightness = std::max(sky.starBrightness, 0.f);
    out.starsByDay[0] = std::clamp(sky.starsByDay, 0.f, 1.f);
    out.starTwinkle = std::clamp(sky.starTwinkle, 0.f, 1.f);
    const float rotationW[3] = { sky.starTwinklePhase, std::max(sky.milkyWayIntensity, 0.f), std::max(sky.deepSkyIntensity, 0.f) };
    for (int column = 0; column < 3; ++column)
    {
        for (int row = 0; row < 3; ++row)
        {
            out.starRotation[column][row] = sky.starRotation[column * 3 + row];
        }
        out.starRotation[column][3] = rotationW[column];
    }
    // The device sets the list's address and count once it is on the GPU.
    out.stars = 0;
    out.starCount = 0;
    out.starTexture = sky.starTexture;
    // A map that is missing draws no glow: both levels must have their map.
    out.milkyWayTexture = sky.milkyWayTexture;
    out.deepSkyTexture = sky.deepSkyTexture;
    if (sky.milkyWayTexture == NO_SKY_TEXTURE)
    {
        out.starRotation[1][3] = 0.f;
    }
    if (sky.deepSkyTexture == NO_SKY_TEXTURE)
    {
        out.starRotation[2][3] = 0.f;
    }
    out.milkyWaySaturation = std::max(sky.milkyWaySaturation, 0.f);
    constexpr float MOON_RADIUS_KM = 1737.4f;
    out.moonHeightScale = std::max(sky.moonHeightRange, 0.f) / MOON_RADIUS_KM;
    for (int i = 0; i < 3; ++i)
    {
        out.moonEarthshineColor[i] = std::max(sky.moonEarthshineColor[i], 0.f);
    }
    out.probeAmbient = std::clamp(sky.probeAmbient, 0.f, 1.f);
    for (int i = 0; i < 3; ++i)
    {
        out.moonTint[i] = std::max(sky.moonTint[i], 0.f);
    }
    out.ambientShare = std::clamp(sky.ambientShare, 0.f, 1.f);
    out.sunGlow[0] = std::max(sky.sunGlowSize, 0.f);
    out.sunGlow[1] = sky.sunGlowFocus; // EEP: -10 to 10, negative for a glow at the sun
    // How far below eye level the horizon lies from the camera's height, radians, and the sine
    // of the sun's elevation above it: what twilight goes by (a skybox's horizon is 1 to 2
    // degrees down).
    const float horizonDip = std::acos(std::clamp(out.bottomRadius / (out.bottomRadius + out.cameraHeight), -1.f, 1.f));
    out.sunGlow[2] = horizonDip;
    out.sunGlow[3] = std::sin(std::asin(std::clamp(sky.sunDirection[2], -1.f, 1.f)) + horizonDip);

    // The clouds. OpenGL multiplies its light by cloud_color, which the default EEP sets to
    // 0.41 grey for its own light levels; here light is physical, so the colour is taken
    // against the default one's and the default sky gets white clouds of a real albedo.
    const bool clouds = sky.cloudTexture != NO_SKY_TEXTURE && sky.cloudScale >= 0.001f;
    out.cloudTexture = sky.cloudTexture;
    out.cloudTextureNext = sky.cloudTextureNext == NO_SKY_TEXTURE ? sky.cloudTexture : sky.cloudTextureNext;
    out.cloudBlend = sky.cloudTextureNext == NO_SKY_TEXTURE ? 0.f : std::clamp(sky.cloudBlend, 0.f, 1.f);
    out.cloudScale = clouds ? sky.cloudScale : 0.f;
    const float domeOffset = std::clamp(sky.cloudDomeOffset, 0.f, 0.999f);
    out.cloudShape[0] = sky.cloudVariance;
    out.cloudShape[1] = 2.f * (sky.cloudShadow - 0.25f); // cloudsF.glsl's cloudDensity
    out.cloudShape[2] = std::max(sky.cloudMaxY, 1.f);
    out.cloudShape[3] = domeOffset;
    for (int i = 0; i < 3; ++i)
    {
        out.cloudPos1[i] = sky.cloudPosDensity1[i];
        out.cloudPos2[i] = sky.cloudPosDensity2[i];
    }
    // ASWorldClouds::radius(): the dome's top at the layer height, its centre dome_offset radii below.
    out.cloudPos1[3] = std::max(sky.cloudLayerHeight, 1.f) * 0.001f / (1.f - domeOffset);
    out.cloudPos2[3] = std::max(sky.cloudDomeRadius, 1.f);
    constexpr float CLOUD_ALBEDO = 0.9f;        // thick water cloud
    constexpr float DEFAULT_CLOUD_COLOR = 0.4099f; // llsettingssky.cpp
    for (int i = 0; i < 3; ++i)
    {
        out.cloudColor[i] = std::max(sky.cloudColor[i], 0.f) * (CLOUD_ALBEDO / DEFAULT_CLOUD_COLOR);
    }
    out.cloudColor[3] = clouds ? std::exp(-std::max(sky.cloudThickness, 0.f) * std::clamp(sky.cloudShadow, 0.f, 1.f)) : 1.f;
    out.cloudOffsets[0] = sky.cloudWorldOffset[0];
    out.cloudOffsets[1] = sky.cloudWorldOffset[1];
    out.cloudOffsets[2] = sky.cloudShadowOffset[0];
    out.cloudOffsets[3] = sky.cloudShadowOffset[1];

    const uint32_t centre = SkyInput::WATER_GRID * SkyInput::WATER_GRID / 2;
    out.waterGrid[0] = sky.waterGridOrigin[0];
    out.waterGrid[1] = sky.waterGridOrigin[1];
    out.waterGrid[2] = sky.water ? std::max(sky.waterRegionWidth, 1.f) : 0.f;
    out.waterGrid[3] = sky.waterHeights[centre];
    for (uint32_t i = 0; i < 12; ++i)
    {
        out.waterHeights[i] = i < SkyInput::WATER_GRID * SkyInput::WATER_GRID ? sky.waterHeights[i] : sky.waterHeights[centre];
    }
    out.waterWaves[0] = sky.waterWave1[0];
    out.waterWaves[1] = sky.waterWave1[1];
    out.waterWaves[2] = sky.waterWave2[0];
    out.waterWaves[3] = sky.waterWave2[1];
    for (uint32_t i = 0; i < 3; ++i)
    {
        out.waterNormalScale[i] = sky.waterNormalScale[i];
        out.waterFog[i] = std::max(sky.waterFogColor[i], 0.f);
    }
    out.waterNormalScale[3] = sky.waterFresnelScale;
    out.waterShade[0] = sky.waterFresnelOffset;
    out.waterShade[1] = sky.waterScaleAbove;
    out.waterShade[2] = sky.waterScaleBelow;
    out.waterShade[3] = sky.waterBlur;
    out.waterFog[3] = std::max(sky.waterFogDensity, 0.f);
    out.waterNormalTexture = sky.waterNormalTexture;
    out.waterNormalTextureNext = sky.waterNormalTextureNext;
    out.waterBlend = sky.waterNormalTextureNext == NO_SKY_TEXTURE ? 0.f : std::clamp(sky.waterBlend, 0.f, 1.f);
    out.rippleSteps = 0;
    std::fill(std::begin(out.rippleCells), std::end(out.rippleCells), 0.f);
    out.rippleSourceCount = 0;
    out.windStrength = 0.f;
    // The spectrum's clock, wrapped once an hour and a bit to keep float seconds fine.
    out.spectrumClock = float(std::fmod(std::max(sky.waterTime, 0.0), 4096.0));
    out.rippleBand = 0;
    out.waterSpectrum = 0; // the device's buffer, when it has one
    out.rippleLag = 0.f;
    out.rippleActive = 0;
    std::fill(std::begin(out.windRipple), std::end(out.windRipple), 0.f);
}

bool waterInView(const SkyInput& sky, const float position[3], const float viewRows[3][4], const float focal[2], bool seen)
{
    if (!sky.water)
    {
        return false;
    }
    float lowest = sky.waterHeights[SkyInput::WATER_GRID * SkyInput::WATER_GRID / 2]; // void water's
    float highest = lowest;
    for (float h : sky.waterHeights)
    {
        lowest = std::min(lowest, h);
        highest = std::max(highest, h);
    }
    // Under water or within a wave of its surface: the waterline lens and the underwater view need the pass.
    if (position[2] < highest + 1.f)
    {
        return true;
    }
    // A ray (x / focal x, y / focal y, -1) in camera space has world z r0z x / fx + r1z y / fy - r2z;
    // over the corners (x, y = +-1) its least is below.
    const float lowestRayZ = -std::abs(viewRows[0][2]) / focal[0] - std::abs(viewRows[1][2]) / focal[1] - viewRows[2][2];
    // Looking down is not enough: indoors the floor hides it. The resolve tells whether last
    // frame showed water (SCENE_SEEN_WATER); coming into view costs one frame without it.
    return seen && position[2] > lowest && lowestRayZ < 0.f;
}

// Persistent foam only needs 20 Hz. A missed window starts with an empty
// history, including after the spectrum was parked or the clock rewound.
bool advanceImpacts(GpuAtmosphere& out, double time, const float camera[3], RippleClock& clock)
{
    if (!out.waterSpectrum || out.waterFroth == NO_SKY_TEXTURE)
    {
        clock.impactLayer = out.impactLayer = 0;
        return false;
    }
    constexpr double tick = 1.0 / 20.0;
    const double elapsed = time - clock.impactTime;
    const bool reset = !clock.impactLayer || elapsed < 0.0 || elapsed > 0.5;
    const bool update = reset || elapsed >= tick;
    if (update)
    {
        clock.impactTime = reset ? time : time - std::fmod(elapsed, tick);
        clock.impactLayer = clock.impactLayer == 1 ? 2 : 1;
        for (int i = 0; i < 2; ++i)
        {
            const float cell = std::floor(camera[i] / RIPPLE_CELL);
            out.impactCells[i + 2] = reset ? cell + IMPACT_SIZE : clock.impactCell[i];
            clock.impactCell[i] = cell;
        }
    }
    out.impactCells[0] = clock.impactCell[0];
    out.impactCells[1] = clock.impactCell[1];
    out.impactLayer = clock.impactLayer;
    return update;
}

namespace
{
uint16_t toHalf(float value)
{
    uint32_t bits;
    std::memcpy(&bits, &value, 4);
    const uint32_t sign = (bits >> 16) & 0x8000u;
    const int exponent = int((bits >> 23) & 255u) - 127 + 15;
    if (exponent <= 0)
    {
        return uint16_t(sign); // tiny: zero
    }
    if (exponent >= 31)
    {
        return uint16_t(sign | 0x7bffu); // the largest finite half
    }
    const uint32_t mantissa = bits & 0x7fffffu;
    return uint16_t(sign | (uint32_t(exponent) << 10) | ((mantissa + 0x1000u) >> 13)); // rounded
}

// Sierra Water's fixedFrequency() (shoal.js): the long waves' wavenumber over depth h, for a
// fixed frequency, as a ratio to deep water's. k tanh(kh) = k0, by Newton steps.
float shoalIndex(float h)
{
    constexpr float K0 = 6.2831853f / 4.6f; // the long band's peak, 4.6 m (spectrum.js)
    if (h <= 0.f || h > 16.f)
    {
        return 1.f; // deep, or dry: shoal.js carries the wind's front through the shore unbent
    }
    h = std::max(h, 0.05f);
    float k = std::sqrt(K0 * K0 + K0 / h);
    for (int i = 0; i < 5; ++i)
    {
        const float t = std::tanh(k * h);
        k -= (k * t - K0) / (t + k * h * (1.f - t * t));
    }
    return k / K0;
}
} // namespace

void bakeWaterBed(const WaterBed& bed, const float wind[2], uint16_t* texels)
{
    // Sierra Water's wavefront() (shoal.js): |grad T| = k(h) / k0 by upwind sweeps, the
    // plane wave held on the upwind edges; T in metres of deep-water path.
    constexpr int N = int(WaterBed::SIZE);
    constexpr float S = WaterBed::SPACING;
    std::vector<float> index(N * N), t(N * N);
    std::vector<uint8_t> fixed(N * N);
    for (int j = 0; j < N; ++j)
    {
        for (int i = 0; i < N; ++i)
        {
            const int a = j * N + i;
            index[a] = shoalIndex(bed.depths[a]) * S;
            const bool upwind = (i == 0 && wind[0] > 0.f) || (i == N - 1 && wind[0] < 0.f) ||
                                (j == 0 && wind[1] > 0.f) || (j == N - 1 && wind[1] < 0.f);
            fixed[a] = upwind;
            t[a] = upwind ? S * (wind[0] * i + wind[1] * j) : 1e9f;
        }
    }
    auto sweep = [&](int di, int dj)
    {
        float change = 0.f;
        for (int j = dj > 0 ? 0 : N - 1; j >= 0 && j < N; j += dj)
        {
            for (int i = di > 0 ? 0 : N - 1; i >= 0 && i < N; i += di)
            {
                const int a = j * N + i;
                if (fixed[a])
                {
                    continue;
                }
                const float x = std::min(i > 0 ? t[a - 1] : 1e9f, i + 1 < N ? t[a + 1] : 1e9f);
                const float z = std::min(j > 0 ? t[a - N] : 1e9f, j + 1 < N ? t[a + N] : 1e9f);
                const float n = index[a];
                const float d = std::abs(x - z);
                // (T - x)^2 + (T - z)^2 = n^2 from the upwind neighbours only.
                const float candidate = d >= n ? std::min(x, z) + n : 0.5f * (x + z + std::sqrt(2.f * n * n - d * d));
                if (candidate < t[a])
                {
                    change = std::max(change, std::min(t[a] - candidate, 1e3f));
                    t[a] = candidate;
                }
            }
        }
        return change;
    };
    for (int cycle = 0; cycle < 8; ++cycle)
    {
        const float change = std::max(std::max(sweep(1, 1), sweep(-1, 1)), std::max(sweep(-1, -1), sweep(1, -1)));
        if (change < 1e-4f)
        {
            break;
        }
    }
    // The delay behind the plane wave, smoothed over one cell (smoothDelay()), faded to none over
    // the grid's last 16 m so the water outside, unbent, meets it without a seam.
    std::vector<float> delay(N * N), phase(N * N);
    for (int j = 0; j < N; ++j)
    {
        for (int i = 0; i < N; ++i)
        {
            const int a = j * N + i;
            delay[a] = std::max(0.f, t[a] - S * (wind[0] * i + wind[1] * j));
        }
    }
    for (int j = 0; j < N; ++j)
    {
        for (int i = 0; i < N; ++i)
        {
            const int a = j * N + i;
            const bool inner = i > 0 && j > 0 && i + 1 < N && j + 1 < N;
            const float smooth = inner ? 0.5f * delay[a] + 0.125f * (delay[a - 1] + delay[a + 1] + delay[a - N] + delay[a + N]) : delay[a];
            const float edge = std::min(std::min(i, N - 1 - i), std::min(j, N - 1 - j)) / 8.f;
            const float fade = std::min(edge, 1.f);
            phase[a] = smooth * fade * fade * (3.f - 2.f * fade);
        }
    }
    for (int j = 0; j < N; ++j)
    {
        for (int i = 0; i < N; ++i)
        {
            const int a = j * N + i;
            const float dx = (phase[i + 1 < N ? a + 1 : a] - phase[i > 0 ? a - 1 : a]) / (2.f * S);
            const float dy = (phase[j + 1 < N ? a + N : a] - phase[j > 0 ? a - N : a]) / (2.f * S);
            texels[4 * a + 0] = toHalf(bed.depths[a]);
            texels[4 * a + 1] = toHalf(phase[a]);
            texels[4 * a + 2] = toHalf(dx);
            texels[4 * a + 3] = toHalf(dy);
        }
    }
}

void advanceRipples(GpuAtmosphere& out, const SkyInput& sky, const float camera[3], bool visible, RippleClock& clock)
{
    const float cellX = std::floor(camera[0] / RIPPLE_CELL);
    const float cellY = std::floor(camera[1] / RIPPLE_CELL);
    if (!visible || clock.time < 0.0 || sky.waterTime < clock.time ||
        sky.waterTime - clock.time > RIPPLE_STEP * RIPPLE_MAX_STEPS * 8)
    {
        // A restart must not replay old waves at a new camera position.
        clock.fresh = true;
        clock.wakeUntil = -1.0;
        clock.time = sky.waterTime;
        clock.cell[0] = cellX;
        clock.cell[1] = cellY;
    }
    uint32_t steps = 0;
    while (steps < RIPPLE_MAX_STEPS && clock.time + 2.0 * RIPPLE_STEP <= sky.waterTime)
    {
        clock.time += 2.0 * RIPPLE_STEP;
        steps += 2;
    }
    if (steps == RIPPLE_MAX_STEPS)
    {
        clock.time = std::max(clock.time, sky.waterTime - 2.0 * RIPPLE_STEP); // drop what a slow frame cannot run
    }
    // A stationary hull costs no source loop. Keep slow swimmers down to 1 cm/s.
    out.rippleSourceCount = 0;
    for (uint32_t i = 0; visible && i < std::min(sky.rippleSourceCount, SkyInput::RIPPLE_SOURCES); ++i)
    {
        const RippleSource& source = sky.rippleSources[i];
        if (source.speed >= 0.01f)
        {
            out.rippleSources[out.rippleSourceCount++] = source;
            clock.wakeUntil = sky.waterTime + 8.0;
        }
    }
    const bool running = visible && clock.wakeUntil >= sky.waterTime;
    out.rippleSteps = running ? steps : 0;
    out.rippleBand = clock.band;
    out.rippleLag = float(sky.waterTime - clock.time);
    // Putting the previous window out of range clears both layers on the first pair.
    out.rippleCells[2] = clock.fresh ? cellX + RIPPLE_SIZE : clock.cell[0];
    out.rippleCells[3] = clock.fresh ? cellY + RIPPLE_SIZE : clock.cell[1];
    if (out.rippleSteps > 0)
    {
        clock.cell[0] = cellX;
        clock.cell[1] = cellY;
        clock.band = (clock.band + steps) & 3u;
        clock.fresh = false;
    }
    clock.fresh |= !running;
    out.rippleActive = clock.fresh ? 0u : (sky.waterBed ? 2u : 1u);
    out.rippleCells[0] = clock.cell[0];
    out.rippleCells[1] = clock.cell[1];
    // Wind ripples: a layer of the EEP normal map turned to the wind and scrolled with it,
    // stronger as it blows (calm water stays as EEP made it). The scroll is integrated, so a
    // changing wind never makes the pattern jump. One repeat is WIND_REPEAT metres.
    constexpr double WIND_REPEAT = 1.5;     // metres a repeat of the wind layer covers
    constexpr double WIND_DRIFT = 0.12;     // the ripples' speed as a share of the wind's
    constexpr float WIND_STRONG = 10.f;     // m/s: full strength
    constexpr double WIND_EASE = 3.0;       // seconds: the region's wind steps eased over this
    const double dt = clock.windTime < 0.0 ? 0.0 : std::clamp(sky.waterTime - clock.windTime, 0.0, 0.25);
    clock.windTime = sky.waterTime;
    const double ease = clock.windStarted ? 1.0 - std::exp(-dt / WIND_EASE) : 1.0;
    clock.windStarted = true;
    clock.windVelocity[0] += (sky.windVelocity[0] - clock.windVelocity[0]) * ease;
    clock.windVelocity[1] += (sky.windVelocity[1] - clock.windVelocity[1]) * ease;
    const float windX = float(clock.windVelocity[0]);
    const float windY = float(clock.windVelocity[1]);
    const float windSpeed = std::sqrt(windX * windX + windY * windY);
    // The waves' direction is the wind's when first known, then fixed, as Sierra Water's scenes
    // keep theirs: turning the waves with the region's wind slid them, and the caustics with
    // them, whenever it changed. The wind then sets only their strength, eased above.
    if (!clock.windDirectionSet && windSpeed > 0.1f)
    {
        clock.windDirection[0] = windX / windSpeed;
        clock.windDirection[1] = windY / windSpeed;
        clock.windDirectionSet = true;
    }
    // In the layer's own frame (turned to the wind) it moves along x.
    clock.windOffset[0] = std::fmod(clock.windOffset[0] + dt * windSpeed * WIND_DRIFT / WIND_REPEAT, 1.0);
    out.windStrength = std::clamp(windSpeed / WIND_STRONG, 0.f, 1.f);
    out.windRipple[0] = float(clock.windOffset[0]);
    out.windRipple[1] = float(clock.windOffset[1]);
    out.windRipple[2] = float(clock.windDirection[0]);
    out.windRipple[3] = float(clock.windDirection[1]);

}

// Adapted from Sierra Water by Rehan and the Sierra Water contributors (MIT,
// https://patch.gg/rehan/sierra-water; full notice in asrWater.glsl): spectrum.js's waveSeeds()
// and windSpread(), the same seed, so the waves are theirs. Two finite-fetch bands with a
// directional k^-4 tail, a soft low-k cutoff and a short-wave cap, each scaled to its RMS slope.
std::vector<float> waveSpectrumSeeds()
{
    constexpr uint32_t n = WAVE_SPECTRUM_SIZE;
    constexpr double tau = 6.283185307179586, cutoff = 0.45;
    struct Band
    {
        double length, peak, heading, spread, rms;
    };
    constexpr Band bands[2] = { { WAVE_SPECTRUM_LENGTHS[0], 4.6, 0.48, 3.9, 0.081 }, { WAVE_SPECTRUM_LENGTHS[1], 0.96, 0.26, 2.25, 0.051 } };
    const auto smooth = [](double a, double b, double x)
    {
        const double t = std::clamp((x - a) / (b - a), 0.0, 1.0);
        return t * t * (3.0 - 2.0 * t);
    };
    const auto dispersion = [](double k) { return std::sqrt(9.81 * k + 0.000074 * k * k * k); };
    uint32_t state = 3847103u; // rand(): mulberry32
    const auto random = [&state]()
    {
        state += 0x6D2B79F5u;
        uint32_t v = (state ^ (state >> 15)) * (1u | state);
        v ^= v + (v ^ (v >> 7)) * (61u | v);
        return double(v ^ (v >> 14)) / 4294967296.0;
    };
    const double peakK = tau / bands[0].peak, peakRate = dispersion(peakK);
    double branchMass[2];
    for (uint32_t b = 0; b < 2; ++b)
    {
        const double step = 3.141592653589793 / 1024.0;
        double sum = 0.0;
        for (int i = 0; i < 512; ++i)
        {
            sum += std::pow(std::cos((i + 0.5) * step), bands[b].spread);
        }
        branchMass[b] = sum * step / std::sqrt(tau);
    }
    const auto windSpread = [&](double ca, double k, uint32_t band)
    {
        const double spread = bands[band].spread;
        double forward = std::pow(std::max(0.0, ca), spread);
        const double weight = smooth(1.15, 2.75, k / peakK);
        if (weight > 0.0)
        {
            const double inv = peakRate / dispersion(k);
            const double angle = std::min(3.141592653589793 / 4.0, 2.0 * std::exp(-2.12 * inv));
            const double width = 0.43 - (0.145 / 3.0) * (4.0 * inv * inv - std::pow(inv, 8.0));
            const double theta = std::acos(std::clamp(ca, -1.0, 1.0));
            const double a = (theta - angle) / width, b = (theta + angle) / width, c = (theta + angle - tau) / width;
            const double pair = (std::exp(-0.5 * a * a) + std::exp(-0.5 * b * b) + std::exp(-0.5 * c * c)) * branchMass[band] / width;
            forward += weight * (pair - forward);
        }
        return 0.012 + 0.96 * forward + 0.08 * std::pow(std::max(0.0, -ca), spread * 0.53);
    };
    const auto frequencyOf = [](uint32_t i) { return i < WAVE_SPECTRUM_SIZE / 2 ? double(i) : double(i) - double(WAVE_SPECTRUM_SIZE); };
    std::vector<float> data(size_t(4) * n * n, 0.f);
    for (uint32_t band = 0; band < 2; ++band)
    {
        const Band& w = bands[band];
        const double step = w.length / n, frequency = tau / w.length, kp = tau / w.peak;
        double slopeVariance = 0.0;
        for (uint32_t j = 0; j < n; ++j)
        {
            for (uint32_t i = 0; i < n; ++i)
            {
                const double x = frequencyOf(i), z = frequencyOf(j);
                const double m = std::hypot(x, z);
                if (m == 0.0 || m >= n * cutoff)
                {
                    continue;
                }
                const double k = frequency * m, ca = (std::cos(w.heading) * z + std::sin(w.heading) * x) / m;
                const double taper = 1.0 - smooth(0.24, cutoff, m / n);
                const double density = windSpread(ca, k, band) * taper * taper * std::exp(-1.28 * (kp / k) * (kp / k)) / (k * k * k * k);
                const double amp = std::sqrt(-2.0 * std::log(std::max(1e-7, random())) * density);
                const double phase = tau * random();
                const size_t at = 4 * (size_t(i) + size_t(j) * n) + 2 * band;
                data[at] = float(amp * std::cos(phase));
                data[at + 1] = float(amp * std::sin(phase));
                const double dx = std::sin(tau * x / n) / step, dz = std::sin(tau * z / n) / step;
                slopeVariance += 0.5 * amp * amp * (dx * dx + dz * dz);
            }
        }
        const float factor = slopeVariance > 0.0 ? float(w.rms / std::sqrt(slopeVariance)) : 0.f;
        for (size_t i = 2 * band; i < data.size(); i += 4)
        {
            data[i] *= factor;
            data[i + 1] *= factor;
        }
    }
    return data;
}

} // namespace asr
