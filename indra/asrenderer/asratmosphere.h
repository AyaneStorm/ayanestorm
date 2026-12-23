/**
 * @file asratmosphere.h
 * asratmosphere.h
 * The sky's inputs and the constants its passes read. The model is Hillaire's 2020 sky
 * (see doc/ayanestorm-new-renderer-sky.md): lookup tables of how much light the air passes
 * and scatters, made every frame for a sun of brightness 1, so the sun's colour and
 * brightness are multiplied in when they are read and cost nothing to change.
 *
 * Units are the sample's: kilometres, and coefficients per kilometre. EEP keeps its density
 * profiles per metre; the viewer converts them before they get here.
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
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace asr
{

constexpr uint32_t NO_SKY_TEXTURE = 0xFFFFFFFFu;

// Wake inputs in the renderer's world frame. Three vec4s in asrAtmosphere.glsl.
struct RippleSource
{
    float centre[2];
    float velocity[2]; // metres/second, also used to place the hull between frames
    float heading[2];
    float halfLength;
    float halfBeam;
    float draft;
    float trim; // bow rise over a half-length
    float speed;
    float roundBody; // 1 for wading and swimming
};
static_assert(sizeof(RippleSource) == 48);

// The water's bed around the camera, from the caller's terrain: what the ripples (Sierra
// Water's wake-bed.js), the waves' fade and the long waves' shoaling (shoal.js) read. Sierra
// Water is MIT, credited in asrWater.glsl's header.
struct WaterBed
{
    static constexpr uint32_t SIZE = 128;   // cells per side
    static constexpr float SPACING = 2.f;   // metres between cell centres
    float origin[2]{};                      // world xy of cell (0, 0)'s centre, the camera's frame
    float depths[SIZE * SIZE]{};            // metres below the water (negative: dry), x first
};
// Its GPU form (asrWaterShared.glsl): per cell four half floats, the depth, the long waves'
// delay in metres of deep-water path (shoal.js) and that delay's x and y slopes.
static constexpr uint64_t WATER_BED_BYTES = uint64_t(WaterBed::SIZE) * WaterBed::SIZE * 8;
// Bakes bed into texels (WATER_BED_BYTES): the delay of waves arriving along wind (cos, sin).
void bakeWaterBed(const WaterBed& bed, const float wind[2], uint16_t* texels);

// One star of the viewer's catalogue (ASStars), in the stars' own frame (SkyInput::
// starRotation). Also the GPU layout of the star list: std430, read by asrSkyStarsV.glsl.
struct SkyStar
{
    float direction[3]{}; // unit length
    float size = 0.f;     // radians: the sprite's side
    float color[3]{};     // linear
    float brightness = 1.f; // against the others: OpenGL's decoded vertex alpha, 1 for stock stars
};
static_assert(sizeof(SkyStar) == 32, "asrSkyStarsV.glsl reads this layout");

// One layer of a density profile, Bruneton's format, which EEP's rayleigh_config,
// mie_config and absorption_config use too. The density at height h (km above the bottom
// radius) is expTerm * exp(expScale * h) + linearTerm * h + constantTerm, kept in [0, 1].
struct AtmosphereLayer
{
    float width = 0.f; // km; only the first layer's is used: below it, the first layer
    float expTerm = 0.f;
    float expScale = 0.f;   // per km
    float linearTerm = 0.f; // per km
    float constantTerm = 0.f;
};

// Two layers: the first below its width, the second above. A single-layer EEP profile is
// the second layer here, with a first layer of width 0.
struct AtmosphereProfile
{
    AtmosphereLayer layers[2];
};

// What a sky is, as the renderer takes it. The viewer fills it from EEP; earthSky() is the
// sample's Earth, which tests and a missing sky use.
struct SkyInput
{
    float bottomRadius = 0.f; // km, the planet
    float topRadius = 0.f;    // km, where the atmosphere ends
    AtmosphereProfile rayleigh;
    AtmosphereProfile mie;
    AtmosphereProfile absorption; // ozone: absorbs only
    float rayleighScattering[3]{};   // per km
    float mieScattering[3]{};        // per km
    float mieExtinction[3]{};        // per km: scattering plus absorption
    float absorptionExtinction[3]{}; // per km
    float mieG = 0.f;                // phase anisotropy
    float groundAlbedo[3]{};
    float multipleScattering = 1.f;  // 0 shows single scattering alone
    float sunDirection[3]{};         // towards the sun, world space (Z up), unit length
    float sunAngularRadius = 0.f;    // radians: the disc's size
    float sunIlluminance[3]{};       // the sun's colour times its brightness
    float seaLevel = 0.f;            // metres, world Z of altitude 0
    // The least a surface's ambient may be, as a share of the sunlight on a face turned to the
    // sun (ASRendererAmbientLevel). 0 leaves the physical sky's ambient alone.
    float ambientShare = 0.f;
    // Where a reflection probe finds less ambient than the open sky's, the share of the
    // difference kept (ASRendererProbeAmbient). 0 leaves what the probes find.
    float probeAmbient = 0.5f;
    uint32_t probeCount = 64;   // reflection probes at most (RenderReflectionProbeCount)
    uint32_t lightCount = 1024; // local lights at most (RenderLocalLightCount), My Lights first; 0 for none
    bool probeAutomatic = true; // beside those objects are (RenderReflectionProbeLevel)
    // Ambient occlusion (asrAmbientOcclusionC.glsl). Its quality: hemisphere slices and samples
    // each way along one, the blur's reach in cells (a multiple of 2, 0 for none), and whether
    // a cell is 2 pixels wide. No slices: off.
    uint32_t aoSlices = 0;
    uint32_t aoSteps = 4;
    uint32_t aoBlur = 4;
    bool aoHalf = true;
    float aoRadius = 1.7f;    // metres (RenderGTAORadius)
    float aoPower = 2.2f;     // RenderGTAOFinalValuePower
    float aoThickness = 0.6f; // metres an occluder is deep (ASVBAOThickness)
    // GpuSceneView::aoLayout, 0 for off.
    uint32_t aoLayout() const
    {
        return aoSlices == 0 ? 0 : (aoSlices & 0xFFu) | (aoSteps & 0xFFu) << 8 | (aoBlur & 0xFFu) << 16 | (aoHalf ? AO_HALF : 0u);
    }
    static constexpr uint32_t AO_HALF = 1u << 24;
    // The occlusion's cells across `pixels` pixels of the view; 1 when off, as shaders always name an image.
    static uint32_t aoCells(uint32_t layout, uint32_t pixels)
    {
        return layout == 0 ? 1 : (layout & AO_HALF) != 0 ? (pixels + 1) / 2 : pixels;
    }

    // The sun and moon as images, each a square facing the camera, `up` its top edge in the
    // world. The air in front dims them and the planet hides them. Without an image a disc
    // is drawn: the sun's limb darkened, the moon's flat.
    uint32_t sunTexture = NO_SKY_TEXTURE; // texture bits, as materials carry them
    float sunTextureRadius = 0.f;    // radians, half the square's side
    float sunUp[3]{};
    uint32_t moonTexture = NO_SKY_TEXTURE;
    float moonDirection[3]{};        // towards the moon, unit length
    float moonUp[3]{};
    float moonAngularRadius = 0.f;   // radians, half the square's side, or the disc's radius
    float moonIlluminance[3]{};      // what the whole moon gives the sky at full moon, in the sun's units
    // The disc's own brightness, against the frame's exposure: a white point of it at full
    // light shows at this before tone mapping, at any time of day. A moon bright enough to
    // light the night is thousands of times past white at night's exposure, where the eye
    // still sees its face, so the disc does not follow moonIlluminance. EEP moon_brightness
    // times ASMoonBrightnessMultiplier in the viewer.
    float moonBrightness = 1.f;
    // The default moon: a lit sphere, moonTexture then its surface colour as an
    // equirectangular map of the whole moon (the side facing the Earth in the middle), with
    // this normal map (tangent space: x east, y north). Custom moons stay flat images.
    bool moonSphere = false;
    uint32_t moonNormalTexture = NO_SKY_TEXTURE;
    // The phase is the artist's, not the sun's (ASMoonPhase): 0 new, 0.25 first quarter (lit
    // on the right), 0.5 full, 0.75 last quarter. The tilt turns the terminator around the
    // disc, counterclockwise (ASMoonPhaseTilt). The moon's light on the sky follows the phase.
    float moonPhase = 0.5f;
    float moonPhaseTilt = 0.f;          // radians
    float moonTerminatorSoftness = 0.f; // ASMoonPhaseSoftness: 0 is the sharp physical edge
    float moonEarthshine = 0.f;         // light on the dark side, against the lit side
    float moonEarthshineColor[3] = { 0.80f, 0.88f, 1.f }; // the Earth's light: bluish, from its oceans and air
    // The normal map's alpha holds heights over this range, km (0 for none): the relief then
    // casts shadows, long ones near the terminator, scaled by moonRelief.
    float moonHeightRange = 0.f;
    float moonRelief = 1.f;             // the normal map's strength: 1 is the real relief
    // A halo around any moon, over the glow the air gives (ASMoonHalo*): its strength
    // against the disc's brightness, its outer radius in moon radii and its softness.
    float moonHaloStrength = 0.f;
    float moonHaloRadius = 2.f;
    float moonHaloSoftness = 1.f;
    // An artist's colour over the disc and its halo, on top of what the air does to them
    // (ASMoonHorizonTint* near the horizon): white leaves them as they are.
    float moonTint[3] = { 1.f, 1.f, 1.f };

    // EEP's glow around the sun (LLSettingsSky::getGlow() x and z), as OpenGL's sky shades its
    // haze: max(size * (1 - cos), 0.001) ^ focus. The sun's Mie peak is scaled by this EEP's
    // glow against the default one's, so the default EEP keeps the physical peak alone.
    float sunGlowSize = 5.f;
    float sunGlowFocus = -0.48f;
    // EEP's 2D clouds: OpenGL's shapes (cloudsF.glsl) on OpenGL's dome mapping, lit by this sky.
    // The low tier, and the fallback when the volumetric layer is off. A cloud scale of 0, or no
    // texture, draws none.
    uint32_t cloudTexture = NO_SKY_TEXTURE;     // EEP's cloud noise, wrapping
    uint32_t cloudTextureNext = NO_SKY_TEXTURE; // the one it blends to (NO_SKY_TEXTURE: none)
    float cloudBlend = 0.f;                     // 0: cloudTexture alone
    float cloudScale = 0.f;                     // EEP cloud_scale
    float cloudVariance = 0.f;                  // EEP cloud_variance
    float cloudShadow = 0.f;                    // EEP cloud_shadow: in the shape, as OpenGL's
    float cloudPosDensity1[3]{};                // EEP: xy with the wind's scroll as OpenGL's, z density
    float cloudPosDensity2[3]{};
    float cloudColor[3] = { 0.4099f, 0.4099f, 0.4099f }; // EEP cloud_color
    float cloudMaxY = 1605.f;                   // EEP max_y: the fade to the horizon
    float cloudDomeRadius = 15000.f;            // EEP dome_radius, the units of max_y
    float cloudDomeOffset = 0.96f;              // EEP dome_offset: the dome's centre, in radii below the camera
    float cloudLayerHeight = 500.f;             // metres above the camera (ASCloudLayerHeight)
    // Optical thickness of a full overcast, for the clouds' shade on the world
    // (ASRenderVolumetricLightingCloudThickness): the light they let through is
    // e^(-thickness * cloud_shadow), as OpenGL's. 0: no shade.
    float cloudThickness = 0.f;
    float cloudWorldOffset[2]{};                // ASWorldClouds' UV offset (0 when it is off)
    float cloudShadowOffset[2]{};               // OpenGL's self-shadow UV step: lightnorm x and z times 0.0125

    // The stars: sprites drawn only where nothing else was, hidden by the planet, the moon
    // and the sun, and dimmed by the air. The list changes only with the catalogue, and a new
    // list is a new pointer: that is how the renderer knows to upload it.
    std::shared_ptr<const std::vector<SkyStar>> stars;
    float starRotation[9] = { 1.f, 0.f, 0.f, 0.f, 1.f, 0.f, 0.f, 0.f, 1.f }; // star frame to world, by columns
    // What a star of brightness 1 shows at before tone mapping, against the frame's exposure
    // as the moon's disc: OpenGL's chain (EEP star brightness, x32, ASStarsBrightness).
    float starBrightness = 0.f;
    // The share of starBrightness the EEP itself asks for (0 to 1): kept in a sunlit sky, as
    // OpenGL draws an EEP's stars by day. The rest, our own night stars, fade out at dawn.
    float starsByDay = 0.f;
    float starTwinkle = 0.f;      // 0 steady, 1 OpenGL's
    float starTwinklePhase = 0.f; // OpenGL's: the sky dome's radius times mod(seconds / 2, 1.25)
    uint32_t starTexture = NO_SKY_TEXTURE; // the sprite: EEP's bloom image
    // The glow behind the stars (ASMilkyWay): equirectangular maps in the stars' frame, u the
    // right ascension from -180 degrees, v the declination from -90, stored as value^(1/2.2).
    // Levels against the exposure, as the stars'; 0 draws none.
    uint32_t milkyWayTexture = NO_SKY_TEXTURE;
    uint32_t deepSkyTexture = NO_SKY_TEXTURE;
    float milkyWayIntensity = 0.f;
    float deepSkyIntensity = 0.f;
    float milkyWaySaturation = 1.f;

    // Water (asrWaterC.glsl), from EEP's water settings and the regions around the camera's.
    // Positions and heights in the renderer's world frame (as the camera's), metres; a 3 x 3
    // grid of regions centred on the camera's, anything outside it (void water included) at
    // the camera region's height.
    static constexpr uint32_t WATER_GRID = 3;
    bool water = false;
    uint32_t waterNormalTexture = NO_SKY_TEXTURE;
    uint32_t waterNormalTextureNext = NO_SKY_TEXTURE; // a day cycle's next normal map, or none
    float waterBlend = 0.f;                           // towards it
    float waterGridOrigin[2]{};  // world xy of the grid's first region's corner, metres
    float waterRegionWidth = 256.f;
    float waterHeights[WATER_GRID * WATER_GRID]{};
    // EEP's wave directions times OpenGL's water time (elapsed seconds / 2): waterV.glsl's
    // scroll, before its per-layer speeds.
    float waterWave1[2]{};
    float waterWave2[2]{};
    float waterNormalScale[3] = { 2.f, 2.f, 2.f };
    float waterFresnelScale = 0.4f;
    float waterFresnelOffset = 0.5f;
    float waterScaleAbove = 0.03f;
    float waterScaleBelow = 0.2f;
    float waterBlur = 0.04f;
    float waterFogColor[3] = { 0.0156f, 0.149f, 0.250f }; // linear
    // LLSettingsWater::getModifiedWaterFogDensity(): light through d metres of water keeps 0.98^(d * density).
    float waterFogDensity = 16.f;
    // Ripples and wakes (asrWater.glsl, water study decision 3): a wave simulation on a grid
    // that follows the camera, stepped at a fixed rate by advanceRipples().
    static constexpr uint32_t RIPPLE_SOURCES = 16;
    double waterTime = 0.0; // seconds, any origin; the simulation's clock
    uint32_t rippleSourceCount = 0;
    RippleSource rippleSources[RIPPLE_SOURCES]{};
    // The bed around the camera; null where the caller has none (all water deep). A new
    // pointer is a new bed: the renderer bakes it again.
    std::shared_ptr<const WaterBed> waterBed;
    // Water exclusion (asrWaterExclusionV.glsl): triangles that hold the water out, three
    // positions each in the camera's frame (xyz, w unused). At most WATER_EXCLUSION_TRIANGLES.
    static constexpr uint32_t WATER_EXCLUSION_TRIANGLES = 16384;
    std::vector<float> waterExclusion;
    float windVelocity[2]{}; // the region's wind at the camera, m/s (world xy): the wind ripples (asrWater.glsl)
};

SkyInput earthSky();

// Lookup table sizes, as the sample ships them. The transmittance table stays the same on
// every tier so the look matches; the others are what a low tier makes smaller.
constexpr uint32_t TRANSMITTANCE_LUT_WIDTH = 256;
constexpr uint32_t TRANSMITTANCE_LUT_HEIGHT = 64;
constexpr uint32_t MULTISCATTER_LUT_SIZE = 32;
constexpr uint32_t SKY_VIEW_LUT_WIDTH = 192;
constexpr uint32_t SKY_VIEW_LUT_HEIGHT = 108;
// One table per light, one above the other: sun, moon, then the sun's Mie single scattering
// with no phase, which the sky's reader shapes per pixel (sharp peak, EEP glow).
constexpr uint32_t SKY_VIEW_LUT_LIGHTS = 3;
// The aerial perspective volume: the screen in 32 by 32 columns, each the air along one view
// ray, in 32 slices spread as the square of their number out to the draw distance, so near
// slices are thin (sample: 32 slices of 4 km, made for flight; SL sees at most 1 km).
constexpr uint32_t AERIAL_LUT_SIZE = 32;
constexpr float AERIAL_DEFAULT_DISTANCE = 1024.f; // metres, for a view with no draw distance

// What the atmosphere passes read, after the scene view (GpuSceneView::atmosphere points
// here). std430, mirrored by AtmosphereRef in asrAtmosphere.glsl.
struct GpuAtmosphere
{
    float rayleighScattering[3];
    float bottomRadius;
    float mieScattering[3];
    float topRadius;
    float mieExtinction[3];
    float mieG;
    float absorptionExtinction[3];
    float cameraHeight; // km above the bottom radius, kept just above the ground
    float groundAlbedo[3];
    float multipleScattering;
    float sunDirection[3];
    float sunCosRadius; // cosine of the disc's angular radius
    float sunIlluminance[3];
    uint32_t sunTexture;
    // Per profile (Rayleigh, Mie, absorption): the first layer's expTerm, expScale,
    // linearTerm, constantTerm, then the second's, then the first layer's width.
    float profiles[3][3][4];
    float sunUp[3];
    float sunTextureRadius;
    float moonDirection[3];
    float moonCosRadius;
    float moonUp[3];
    float moonAngularRadius;
    float moonIlluminance[3];
    uint32_t moonTexture;
    float aerialDistance; // km: the far edge of the aerial perspective volume
    uint32_t moonNormalTexture;
    uint32_t moonSphere;
    float moonSkyScale;   // the moon's light on the sky against full moon: its phase
    float moonLightDirection[3];
    float moonTerminatorSoftness;
    float moonEarthshine;
    float moonRelief;
    float moonHaloStrength;
    float moonHaloRadius;
    float moonHaloSoftness;
    float moonBrightness;
    float starBrightness;
    float starTwinkle;
    float starRotation[3][4]; // columns; w: twinkle phase, Milky Way level, deep sky level
    uint64_t stars;           // the star list (SkyStar), set by the device
    uint32_t starCount;
    uint32_t starTexture;
    uint32_t milkyWayTexture;
    uint32_t deepSkyTexture;
    float milkyWaySaturation;
    float moonHeightScale; // the height map's range in moon radii; 0: no relief shadows
    float moonEarthshineColor[3];
    float probeAmbient; // SkyInput::probeAmbient
    float moonTint[3];
    float ambientShare; // SkyInput::ambientShare
    float sunGlow[4]; // size, focus, -, -
    uint32_t cloudTexture;
    uint32_t cloudTextureNext;
    float cloudBlend;
    float cloudScale;        // 0: no clouds
    float cloudShape[4];     // variance, density from cloud_shadow, max_y, dome offset
    float cloudPos1[4];      // xy, z density, w: the layer's sphere radius, km
    float cloudPos2[4];      // xy, z density, w: EEP dome radius
    float cloudColor[4];     // rgb: the albedo, w: the light a cloud lets through to the world, 1 for no shade
    float cloudOffsets[4];   // xy: world offset, zw: self-shadow step
    // Water (SkyInput::water...), in the frame of GpuView::camera; 0 region width: no water.
    float waterGrid[4];        // xy: the grid's corner; z: region width; w: void and outer height
    float waterHeights[12];    // 3 x 3; 3 unused
    float waterWaves[4];       // the two normal layers' offsets, in repeats
    float waterNormalScale[4]; // xyz per layer, w: Fresnel scale
    float waterShade[4];       // Fresnel offset, refraction scale above, below, blur
    float waterFog[4];         // rgb linear colour, w: density
    uint32_t waterNormalTexture;
    uint32_t waterNormalTextureNext;
    float waterBlend;
    uint32_t rippleSteps;       // simulation steps this frame, even: the latest state is image A
    float rippleCells[4];       // the camera's grid cell xy now, at the previous frame's steps
    RippleSource rippleSources[SkyInput::RIPPLE_SOURCES];
    uint32_t rippleSourceCount;
    float windStrength;         // the wind ripples' share of the waves, 0 calm to 1 strong
    float spectrumClock;        // the wave spectrum's seconds (waterTime, wrapped)
    uint32_t rippleBand; // first of four stencil directions, continues between frames
    float windRipple[4];        // xy: the wind layer's scroll in repeats, zw: the wind's direction (cos, sin)
    uint64_t waterSpectrum;     // the wave spectrum's work buffer (asrWater.glsl), 0 without one
    float rippleLag; // seconds from the last step to the input pose
    uint32_t rippleActive; // 0 idle, 1 deep water, 2 sampled bed
    float waterBedOrigin[2];  // WaterBed::origin of the baked bed
    uint64_t waterBed;        // the baked bed (WATER_BED_BYTES), 0 without one: all water deep
    uint32_t waterFroth;
    uint32_t impactLayer; // 0 off, 1 or 2 for the latest obstacle foam grid
    float waterBedWind[2];    // the wind (cos, sin) the bed's delay was baked for
    float impactCells[4]; // current and previous grid centres in world cells
    float starsByDay[4];  // x: SkyInput::starsByDay; yzw unused, for std430's 16 bytes
};
static_assert(sizeof(GpuAtmosphere) == 1648,"asrAtmosphere.glsl reads this layout");
static_assert(offsetof(GpuAtmosphere, waterBedOrigin) == 1584 && offsetof(GpuAtmosphere, waterBed) == 1592 &&
              offsetof(GpuAtmosphere, impactCells) == 1616); // std430: impactCells on 16 bytes

// The wave spectrum (Sierra Water, MIT: spectrum.js): two square bands, WAVE_SPECTRUM_LENGTHS
// metres across, of WAVE_SPECTRUM_SIZE^2 modes, advanced and transformed on the GPU each frame
// into slopes, sampled from the last bindless texture slot.
constexpr uint32_t WAVE_SPECTRUM_SIZE = 128;
constexpr float WAVE_SPECTRUM_LENGTHS[2] = { 26.4f, 5.82f };
constexpr uint32_t WAVE_SPECTRUM_LEVELS = 8; // 128 down to 1
constexpr uint32_t WATER_SPECTRUM_SLOT = 65535; // MAX_TEXTURES - 1: never given to a texture (asrtexturequeue.cpp)
// The work buffer: the seeds (a vec4 per mode: each band's complex amplitude), the transform
// (a vec2 per texel: band 0 real, band 1 imaginary), the slopes (two half float pairs per texel).
constexpr uint64_t WAVE_SPECTRUM_SEEDS_BYTES = uint64_t(WAVE_SPECTRUM_SIZE) * WAVE_SPECTRUM_SIZE * 16;
constexpr uint64_t WAVE_SPECTRUM_SLOPES_OFFSET = WAVE_SPECTRUM_SEEDS_BYTES + uint64_t(WAVE_SPECTRUM_SIZE) * WAVE_SPECTRUM_SIZE * 8;
// Then the light the short band focuses (Sierra Water, dive.js gather: their focusMap), a byte per
// texel over one 5.82 m tile, copied into its own image with mips in the slot before the last:
// the mips average the focused light, not the slopes (a blurred slope would lose it).
constexpr uint32_t WAVE_FOCUS_SIZE = 256;
constexpr uint32_t WAVE_FOCUS_LEVELS = 9; // 256 down to 1
constexpr uint32_t WATER_FOCUS_SLOT = 65534; // never given to a texture either (asrtexturequeue.cpp)
constexpr uint64_t WAVE_FOCUS_OFFSET = WAVE_SPECTRUM_SLOPES_OFFSET + uint64_t(WAVE_SPECTRUM_SIZE) * WAVE_SPECTRUM_SIZE * 8;
// Two world-space foam layers behind the focus map. On each tick the
// destination doubles as the atomic triangle contact map before spreading.
constexpr uint32_t IMPACT_SIZE = 256;
// Then the crest compression transform (a vec2 per texel, as the heights) and the whitecaps
// it leaves (R8 per texel: the long band's foam, fading over seconds), copied with mips into the
// slot before the focus map's (Tessendorf, Simulating Ocean Water: the choppy Jacobian).
constexpr uint32_t WATER_WHITECAP_SLOT = 65533; // never given to a texture either (asrtexturequeue.cpp)
constexpr uint64_t WAVE_COMPRESSION_OFFSET = WAVE_FOCUS_OFFSET + uint64_t(WAVE_FOCUS_SIZE) * WAVE_FOCUS_SIZE
                                           + 2 * IMPACT_SIZE * IMPACT_SIZE * sizeof(uint32_t);
constexpr uint64_t WAVE_WHITECAP_OFFSET = WAVE_COMPRESSION_OFFSET + uint64_t(WAVE_SPECTRUM_SIZE) * WAVE_SPECTRUM_SIZE * 8;
constexpr uint64_t WAVE_SPECTRUM_BYTES = WAVE_WHITECAP_OFFSET + uint64_t(WAVE_SPECTRUM_SIZE) * WAVE_SPECTRUM_SIZE
                                     + 8; // the whitecaps' two clocks
constexpr uint32_t WATER_PHASE_UNDER = 0x300; // asrWater.glsl's push.phase: the view below the water, after phase 1
constexpr uint32_t WATER_PHASE_SPECTRUM = 0x200; // asrWater.glsl's push.phase: + 0 rows, + 1 columns, + 2 slopes, + 3 focus

// Sierra Water's waveSeeds(): the two bands' amplitudes, WAVE_SPECTRUM_SIZE^2 vec4.
std::vector<float> waveSpectrumSeeds();

// cameraZ: the camera's world height in metres. drawDistance: the view's, in metres; 0 is
// none, and the aerial perspective volume then reaches AERIAL_DEFAULT_DISTANCE.
void fillAtmosphere(GpuAtmosphere& out, const SkyInput& sky, float cameraZ, float drawDistance);

// The ripple grid (asrWaterWakeC.glsl): two slices at binding 30, addressed by world cell.
constexpr uint32_t RIPPLE_SIZE = 256;
constexpr float RIPPLE_CELL = 0.25f;
constexpr double RIPPLE_STEP = 1.0 / 120.0; // seconds; steps run in pairs
constexpr uint32_t RIPPLE_MAX_STEPS = 8;    // per frame; a longer frame drops time

// A device's ripple clock, kept across frames.
struct RippleClock
{
    double impactTime = -1.0;
    float impactCell[2]{};
    uint32_t impactLayer = 0;
    uint32_t band = 0;
    double wakeUntil = -1.0; // let a shed trail fade before parking the simulation
    bool fresh = true;
    double time = -1.0; // the simulated time; < 0: not started
    double windOffset[2]{}; // the wind layer's scroll, repeats, kept under 1
    double windTime = -1.0; // the last frame's waterTime
    // The region's wind arrives in steps (LLWind updates): eased over a few seconds. The waves'
    // direction is the first wind's, then fixed (advanceRipples()).
    double windVelocity[2]{};
    double windDirection[2]{ 1.0, 0.0 };
    bool windDirectionSet = false;
    bool windStarted = false;
    float cell[2]{};
};

// Fills out's ripple fields from the sky's sources and clock, and advances the clock. Call
// once per frame after fillAtmosphere(); camera: the camera's position in its frame. Hidden
// water (none possible, or none shown lately: setWaterVisible()) runs no steps.
void advanceRipples(GpuAtmosphere& out, const SkyInput& sky, const float camera[3], bool visible, RippleClock& clock);

// Called after the backend supplies waterSpectrum. True schedules a grid update.
bool advanceImpacts(GpuAtmosphere& out, double time, const float camera[3], RippleClock& clock);

// WATER_GATE_* (asrscene.h): whether any of the view's rays can meet water from above, the
// camera above the lowest water and its lowest frustum ray pointing down. Walls and floors
// may still hide it: the GPU finds that out in the same frame (asrShadowReceiversC.glsl).
// viewRows, focal: SceneCamera3D's (world to camera, looking down -Z; projection scales).
uint32_t waterGate(const SkyInput& sky, const float position[3], const float viewRows[3][4], const float focal[2]);

} // namespace asr
