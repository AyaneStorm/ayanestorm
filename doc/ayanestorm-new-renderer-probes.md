# New renderer: ambient light and reflection probes (P4 step 7 study)

10 December 2026. Status: agreed (user, same day). Ambient level written and tested in `asrenderer_test` on Vulkan and Metal, viewer unbuilt. Probes not started.

Search terms: ambient, indirect light, irradiance, harsh shadows, EEP ambient, reflection probe, environment, metal shine at sunset.

## Two separate problems

### 1. Harsh, dark shadows: the EEP ambient is not used

- **New renderer:** `surfaceIrradiance()` (`asrSceneCommon.glsl`) lights a shadow with the physical sky's irradiance plus a 20 % ground bounce (`BOUNCE_ALBEDO`), made in `asrAtmosphereExposureC.glsl`. No occlusion is applied. The EEP ambient colour is never read.
- **OpenGL:** `calcAtmosphericVars()` takes the ambient the sky's author set, raises it with cloud cover (`ambient + (1 - ambient) * cloud_shadow * 0.5`), then `sampleProbeAmbient()` mixes it with a probe's irradiance by the probe's ambiance.
- **Consequence:** the author's shadow brightness is lost. The physical ambient already assumes a fully open sky, so probes, which add occlusion, darken most shadows; they brighten only those near sunlit surfaces. **Probes alone will not fix harsh shadows.**

### 2. Metal shine at low sun: the sky is reflected through everything

- `shadeLegacy()` reads the open sky for every upward reflection (`environmentSky()`), indoors and behind buildings too. Near sunset the horizon sky is bright and the Fresnel terms are highest there.
- OpenGL reads probes there, which hold the real surroundings. **Probes fix this one.**
- Check: debug view 6 (no environment terms) must remove the shine.

## Proposed order

1. Ambient level (below). Small, and independent of probes.
2. Probes.
3. Ambient occlusion (GTAO), after probes so it darkens the final ambient once.
4. Local lights, then PBR.

## Ambient level: built

- The physical sky keeps its colour and direction. `eepAmbientShare()` (`asrviewer.cpp`) works out OpenGL's ratio of ambient to sunlight for the EEP sky; the exposure pass scales the ambient up to it (`ambient[0].w`).
- It only raises, and follows the sunlight down: moonless nights stay dark (user's decision, 26 November 2026).
- The ratio is taken with the sun overhead: OpenGL's ambient does not follow the sun down, which would flatten sunsets.
- A sky with a probe ambiance gets less, none at 1: OpenGL lights it by probes, so it waits for ours.
- The exposure is unchanged, so sunlit surfaces brighten a little too.
- `ASRendererAmbientStrength`: 1 default, 0 the physical sky alone. Test flag `--ambient-share`.
- LL's midday sky, calculated from OpenGL's formulas, not read from a running viewer: about 0.34.
- This is for our own sky. The planned Firestorm sky option (`ASRenderSkyModel`, sky study) takes EEP's ambient as is.

**Fixed with it:** the rough environment in `shadeLegacy()` used `surfaceIrradiance()`, which includes the sun and moon unshadowed, so glossy surfaces reflected sunlight through anything at low sun. It now uses `ambientIrradiance()`. The open sky is still reflected everywhere until probes.

## Clouds over the sun (user, 10 December 2026): for the clouds step

A cloud over the sun makes shadows much softer: the sun arrives diffused from many directions. Two effects, from one cloud transmittance towards the sun:

- direct sunlight is dimmed, and its shadows with it (`cloud shadow`, already planned);
- the light scattered by the cloud is added to the sky's ambient, **missing today**: `asrAtmosphereExposureC.glsl` samples the sky without clouds.

EEP's 2D clouds must do both too, not only the volumetric tier.

## What OpenGL's probes do

- **Default probe:** sky, terrain, water and clouds only.
- **Automatic:** one per 16 m octree node of volumes, moved towards empty space, at least 8 m radius, near clip at half the radius.
- **Manual:** placed by objects; sphere or box, with ambiance, near clip and a dynamic flag. They override automatic ones.
- Up to 256; nearest first. Updated one at a time, or one dynamic probe in real time at the highest detail.
- Parallax correction for manual probes only.
- `LLReflectionMapManager::update()` returns at once in native mode: it cost 1.7 ms of every main loop.

## Probe design: captured surfaces, relit

- **Capture** each probe's surroundings once, through the visibility path: base colour, normal, emissive, distance. No light is stored.
- **Relight** in compute when the sun or sky changes, reading the same lighting functions and shadow maps as the resolve. Later, local lights and PBR change those functions, so captures need no rework.
- **Result:** one radiance cube with mips per probe for reflections, and its spherical harmonics for diffuse light. Texels that hit nothing show the current sky.
- Probe diffuse light **replaces** the sky harmonics inside its volume; adding both would count the sky twice.
- The resolve and Mac OIT read it through one shared function.
- Distance is kept per texel, so a probe behind a wall can be rejected (OpenGL cannot).
- **Captured:** static opaque and alpha-masked content. Avatars are left out, so a crowd never causes recaptures.
- **Recapture** only when static content inside the probe's range changes.

**Exception to the real render rule (user agreed, 10 December 2026):** on arrival, objects stream in constantly, so captures must be limited per frame, nearest first. A probe not captured yet shows the sky, as today.

**Memory** per probe, 12 bytes of surface and 4 of radiance with mips per texel:

| Face | One probe | 64 probes | 256 probes |
|---|---|---|---|
| 64 x 64 | 416 KB | 26 MB | 104 MB |
| 128 x 128 | 1.6 MB | 104 MB | 416 MB |

Count and size follow `RenderReflectionProbeCount` and `RenderReflectionProbeResolution`, within the budget's Probes category.

**Not in this step:** screen-space reflections (off at every quality notch) and mirrors.
