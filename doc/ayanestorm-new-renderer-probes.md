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

- The physical sky keeps its colour and direction. The exposure pass scales the ambient up to a set share of the sunlight, `ASRendererAmbientLevel` (0.5, user, with shadows on), the same for every sky (`ambient[0].w`).
- It only raises, and follows the sunlight down: moonless nights stay dark (user's decision, 26 November 2026).
- **Tried first and dropped: the EEP sky's own ratio of ambient to sunlight, as OpenGL computes it.** Over the 22 skies in the user's cache it runs from 0.02 to 1.74, too harsh in some and flat in others. The user's preferred look came out at about 0.41 ('2024 Kaithleen's PBR realistic') and about 0.44 (Mimikri_Daylight, taking the cached 'Mimi_Daylight_3' for it), hence one level.
- The exposure is unchanged, so sunlit surfaces brighten a little too.
- 0 leaves the physical sky alone. Test flag `--ambient-share`.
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

## Build plan (10 December 2026, no code yet)

Written after reading the scene graph and the shadow path. Vulkan and Metal in one change, checked in `asrenderer_test`.

**Batch A: capture, relight, read; automatic probes only**

1. **Images** (cube arrays, one slot per probe): base colour `rgba8` (alpha: emissive, 1 hit marker in the distance instead), normal, distance `r16f`, radiance `rgba16f` or `r11g11b10f` with mips. One 6-layer depth image, shared: capture is one probe at a time.
2. **Capture cull, `asrProbeCullC.glsl`:** its own small compute, not a phase of `asrSceneCullC.glsl`. Over all instances: skip blended, HUD, skinned, bound, moving and twins; take the LOD for the probe's texel size; test each cluster's sphere against the six faces; append (instance with the face in its top bits as `SHADOW_VIEW_SHIFT` does, cluster). One list, one indirect draw at 64 triangles, no back-face culling. Entries past the room are counted and logged.
3. **Capture draw, `asrProbeV/F.glsl`:** layered like the shadow draws (`gl_Layer`), attributes and material read like `asrSceneMacOITVertex.glsl`; no visibility buffer, no resolve. The surface goes to color attachments, not image writes: those ignore the depth order once a fragment can discard. The attachments and the depth are 6 layers, shared by all probes, then copied to the probe's slot.
4. **Relight, `asrProbeLightC.glsl`:** per texel: hit point from the distance, sun shadow from the cascades (lit past them), `surfaceIrradiance()`, emissive added; no hit shows `environmentSky()`. Then mips and the order-2 harmonics into a per-probe buffer, in the layout of `GpuExposure::ambient`.
5. **Budget per frame:** one capture, and a fixed number of relights in turn (constant cost, the day cycle is slow). Newly captured probes are relit at once.
6. **Reading, in `asrSceneLighting.glsl`:** a camera-centred grid of 16 m cells holding up to four probe slots each, built on the CPU; blended by distance to the probe's edge, the sky where none covers. `ambientIrradiance()` and `environmentSky()` users in `shadeLegacy()` and `lightSurface()` go through the one function, so opaque, terrain and Mac OIT agree.
7. **Placement:** 16 m cells near the camera that hold static instances, nearest first, moved up out of the boxes they start in.
8. **Recapture:** the static-change spheres the shadows already collect (`shadowDirty`) mark the probes they touch.

**Progress (10 December 2026):** the CPU side of 6, 7 and 8 is written: `ProbePlacer` in `asrprobes.h`, fed by `SceneStore`, checked by `testProbes()`. A finer LOD arriving does not recapture (it redraws every shadow, but barely changes a probe).

**Batch A written, Vulkan and Metal (10 December 2026), run in `asrenderer_test` only.** 64 probes, 30.6 MB; the pass takes 0.13 ms on Vulkan, 0.22 ms on Metal (lighting only). Where it differs from the plan above:
- Captures are kept in a buffer, and reflections in one octahedral atlas (bindings 23 and 24), stored exposed so half floats hold nights.
- The sun's shadow in a probe does not come from the cascades: they follow the camera, so a room behind it would be lit through its walls. (First traced through the capture; since replaced, below.)
- With nothing stale, one probe is captured again every 16 frames: textures and LODs load without marking any.
- Debug view 13 turns probes off, but like every debug view it also changes the tone mapping: do not compare brightness with it.
- Not yet checked: a closed room, normal maps in captures (left out), triplanar ground (from above only).

**After the viewer checks (10 December 2026).** Seen and fixed: a line at cell borders (now a blend of the eight cells around a point, `PROBE_FULL` the weight from which probes replace the sky), a near-black street (probes behind the surface rejected, 1 m kept from thin boxes), flashes when the sun moves (harmonics stored exposed), streaks (blurred distances and Chebyshev's bound), a flicker (a probe keeps its place, and waits 90 unchanged frames before a recapture), hard warm and blue edges on faces (gradual facing weight from the surface's own normal). The viewer confirmed the flicker gone and the face better. **Left: too dark, indoors most.**

**The five items below are written (10 December 2026), Vulkan and Metal, passing in `asrenderer_test`; viewer unbuilt.** Beyond the list:
- The overflow count showed every capture of the test city overflowing: geometry was lost at random. The cull now drops clusters facing away and the list holds 131,072 (0.75 MB more).
- Item 2: cells without a probe count as open sky for ambient (`PROBE_COVER`); reflections keep `PROBE_FULL` 0.1, so that metal indoors does not show the sky.
- Item 5 keeps a share of the difference only where a probe is darker than the sky. Test flag `--probe-ambient`.
- Only cells in the shader's grid, and one around it, get a probe; constant changes nearby no longer hold back the refresh in turn.
- Debug views 14 and 15 turn off the probes' ambient and reflections alone.

From `reflection-probe-comparison-and-darkness.md`, its claims checked against the code:
1. `asrProbeLightC.glsl` `harmonics()`: the division by `ambient[0].w` comes after the blur mixed hits and sky, a third too dark at openings. Divide before they mix, projecting from level 0 or keeping hits and sky apart.
2. `asrProbeLighting.glsl`: `PROBE_FULL` is 0.1 (0.25 before the face fix), and the facing weight is squared, so dark probes take over easily. Replace the sky by meaningful coverage.
3. Captures: honor single-sided faces (culling off today, normals turned to the probe); recapture on opaque texture changes (`staleMaterial()` skips solid kinds); leave blended instances out of placement; count the list's overflow; write `vertexCount` once, before the cull.
4. Debug view 13 must keep the normal display path (tone mapping, bloom, user exposure).
5. New live setting `ASRendererProbeAmbient` (0.5): the share of the open sky's ambient kept where probes block it. Diffuse only; reflections unchanged.

**Also written, same build (10 December 2026):**
- **Sun and moon shadow maps per captured probe**, replacing the trace through the capture. One pair (384 x 384, 32 m around; 2.3 MB) serves every probe: what it tells is kept in the capture's color words, 4 bits per light. Drawn the frame after each capture, and for the nearest outdated probe, every fourth frame, once the sun or moon has moved 1 degree. Checked against the screen's shadow: they agree save at edges.
- A far change recaptures the probes it shows in: up to 128 m, from a radius of 8 % of the distance.
- Captures no longer follow the viewer's LOD factor.

**First viewer run: the frame rate fell from 115 to 45 in a loop** (probes at 11 ms in the log). Texture changes made many probes due together, captured on consecutive frames, and the shadow list overflowed. Now: at least 16 frames between captures of shown probes, 4 for new ones; one shadow map per light instead of two, none for a light lost in the other's, small casters left out.

The viewer confirmed the frame rate, and the brightness seemed fine (10 December 2026). Left: materials and specular filtering, with local lights and PBR.

Open: 'render rate holds during the stall' fails on the Mac in every run, sometimes on Windows, even with no scene; not looked into.

**Batch B: manual probes** from the viewer's objects (sphere or box, ambiance, parallax box), and the `RenderReflectionProbe*` preferences.

**Batch B written, Vulkan and Metal (10 December 2026)**, passing in `asrenderer_test` (`--street --manual-probe box|sphere`); viewer unbuilt.
- The viewer sends every probe object as one list (`SceneQueue::setProbes()`) when one changes. Manual probes take slots first, the nearest, up to three quarters of them; the grid keeps a bit per slot and cell.
- Inside a box the automatic probes and the sky do not count, with a sharp edge as in OpenGL; a sphere fades towards its edge. Walls are not tested: the creator's volume decides.
- Reflections are corrected for parallax, diffuse light is not. The near clip is honoured.
- Ambiance above 1 brightens the probe's ambient; below, the light captured is used as it is. OpenGL mixes the sky in there, as it has no measured light.
- Left out: worn probes, mirrors, the dynamic flag (avatars are never captured).
- `RenderReflectionProbeLevel` (0 none, 1 and 2 manual only, 3 all), `RenderReflectionProbeDetail` (-1 none) and `RenderReflectionProbeCount` (64 at most) are followed. `RenderReflectionProbeResolution` is not: it goes with specular filtering, at PBR.

**Batch B in the viewer (10 December 2026):** a box probe works. In a crowded place probes cost 65 against 73 FPS, GPU time 1.9 ms: 1.27 in the resolve, 0.28 in Mac OIT, 0.30 capturing and relighting. Written since, to cut the first two: four cells blended instead of eight (the tetrahedron around the point), harmonics as half floats (72 bytes a probe instead of 144).

**Ambient level:** `ASRendererAmbientLevel` scales the sky's ambient before probes; the probe's harmonics must be scaled by the same factor, or entering a probe changes the brightness the user tuned (0.5).

**Tests:** city run with probes against without; a closed room (must lose the sky's reflection); self-test of the grid and slot assignment.
