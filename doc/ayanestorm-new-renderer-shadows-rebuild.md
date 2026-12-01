# Sun shadows rebuilt as a textbook stable CSM

## Context

The sun/moon shadows of the new renderer have never looked right: too sharp and squarey,
then flickering, then low-res, jumpy and flame-like after layered patches (1 December 2026,
all reverted by the user). The survey of the code shows the core departs from the standard
stable cascaded shadow map in the places that decide close-up quality:

- Cascades are camera-centred boxes sized only by draw distance (4 log splits from 1 m to
  512 m): cascade 0 is ~9.5 m wide, 4.6 mm texels, while close-ups put the camera ~0.5 m
  from skin (`asrShadowFitC.glsl:45-49,142-149`).
- Moving casters (avatars) are only redrawn when their cascade is due (66 ms default, 1 Hz
  far): the avatar's own shadow lags its body and jumps (`asrSceneCullC.glsl:570`,
  `shadowCascadesDue()` asrscene.h:228-249). This breaks the real render rule.
- Edges use the real sun size (0.27 deg) over a 4x4 box: razor sharp, texels show.
- Many layers patch symptoms: hair opacity maps (RG16F x2 arrays + levels atlas, ~150 MB at
  2048), cross-cascade redirect (`finestReader`, `shadowRedirect`), containment-based cascade
  choice, per-tap slope tolerances, PCSS with a fixed Vogel disc, light direction stepping.
- The review survey (54 points) found several items done only in the test program, a
  30 Nov change (moving casters at cascade rates) that contradicts the earlier fix for avatar
  flicker, and stale docs.

User decisions (1 December 2026): **soft minimum edges** (about 1 cm near the camera, wider
for high casters), **128 m shadow distance** as a setting. Goal: stable, soft, clean shadows
on a real avatar close-up first; crowd performance second, on that base.

## The design (what is built)

1. **Splits.** Practical split scheme (lambda 0.8 between uniform and logarithmic) from the
   camera's near plane to `ASRendererShadowDistance` (new setting, default 128 m, clamped to
   the draw distance). 4 cascades. At 128 m and a 0.1 m near plane, cascade 0 ends near 1.5 m.
2. **Fit.** Each cascade is the bounding sphere of its view-frustum slice: centre on the view
   axis, radius from near/far/FOV/aspect, so its size does not change when the camera turns
   (no shimmer). Radius quantized upward to a small step so tiny FOV changes do not redraw.
   Centre snapped to whole texels in light space (existing world-anchored grid in
   `asrShadowPlace.glsl` `placeView()` is reused). Depth: from the sphere's far side to a
   fixed light-side reach (caster room, e.g. sphere radius + 200 m clamped by depth clamp),
   D16 kept, light-side plane restored.
3. **Cascade choice.** By view depth against the split distances, with a blend band of ~10 %
   of each slice into the next. `splits[]` holds real split distances again.
4. **Filter.** One fixed tent/Gaussian PCF built from bilinear `textureGather`s (7x7-texel
   kernel, 16 gathers, Castano's optimized PCF weights), with a minimum radius in world units
   (1 cm) converted to texels per cascade (so far cascades are not over-blurred and near ones
   never show texels). Contact-hardening kept simple: blocker search from the same gathers,
   penumbra = max(minimum, height x tan(light angle x softness)), one disc of 16 taps rotated
   per pixel by a stable hash of the world texel (no flicker). Real-sun-only PCSS removed.
5. **Bias.** Standard: hardware slope-scaled depth bias in the caster pipeline (Vulkan
   `depthBiasSlopeFactor`, Metal `setDepthBias:slopeScale:clamp:`), normal offset scaled by
   texel size and (1 - N.L), constant bias of a fraction of a texel. The custom per-tap slope
   tolerance, `shadowSlope` and the away/inverted shortcuts are reduced to the standard N.L
   test.
6. **Alpha casters.** Masked and blended casters are alpha-tested into the depth map at the
   material cutoff (blended: 0.5), reading alpha at a mip at most one level coarser than the
   shadow texel needs (no averaged-alpha-vs-cutoff flipping). Hair opacity maps, their
   caches, levels atlas, the opacity round and `shadowOpacity()` are removed (frees ~150 MB at
   2048). Coverage-preserving alpha mips are a later texture-pipeline step, noted in the doc.
7. **Updates.** Moving casters are drawn every frame into cascades 0 and 1 (real render
   rule). Cascades 2-3 may keep a lower moving rate, measured. The static cache (shift, dirty
   tiles, store) is kept: it works with any snapped origin; a whole cascade redraws on a new
   radius step or light step.
8. **Removed:** `finestReader`/`shadowRedirect` and the `deep` flag, the opacity maps and
   `ASRendererShadowMovingOpacity` effect (setting kept for OpenGL rule: it is ignored),
   SDSM leftovers, the fixed 512 m `SHADOW_DISTANCE` coupling. `ASRendererShadowSunStep` kept
   (it protects the cache).
9. **Kept unchanged:** one cull and one layered draw for all views, receiver tiles for moving
   casters, shadow LOD twins (re-checked against the new texel sizes), contact shadows (reach
   recomputed from the new cascade 0 bias), Mac OIT and resolve callers of `asr_shadow_sun()`.

## Critical files

- `indra/asrenderer/shaders/asrShadowFitC.glsl`, `asrShadowPlace.glsl`: splits, sphere fit,
  snapping, depth range.
- `indra/asrenderer/shaders/asrShadow.glsl`: cascade choice by depth, new PCF, bias; remove
  redirect and opacity.
- `indra/asrenderer/shaders/asrSceneCommon.glsl`: constants (filter margin, blend, bias).
- `indra/asrenderer/shaders/asrShadowAlpha.glsl`, `asrShadowOpacityF.glsl`,
  `asrShadowOpacityMipsC.glsl`, `asrShadowShiftF.glsl`: alpha test only; opacity removed.
- `indra/asrenderer/shaders/asrSceneCullC.glsl`: moving casters every frame in c0-c1;
  `finestReader` removed; receiver reach from the new filter radius
  (`asrShadowReceiversC.glsl`).
- `indra/asrenderer/asrscene.h/.cpp`: `shadowDistance` from the new setting, cascade rates.
- `indra/asrenderer/asrdevicevulkan.cpp`, `asrdevicemetal.mm`: depth bias in shadow
  pipelines, opacity resources and passes removed, pass list (`asrscenegraph.h/.cpp`).
- `indra/newview/asrviewer.cpp`, `app_settings/settings.xml`, Graphics prefs XUI:
  `ASRendererShadowDistance` (AS prefix rule).
- `indra/asrenderer/test/asrtestmain.cpp`, `asrtestscene.h`: test scene below.
- `doc/ayanestorm-new-renderer-shadows.md`: design replaced, review table with honest status.

## Steps (each tested on Vulkan and Metal in asrenderer_test before any viewer build)

1. **Test scene first:** an avatar-like close-up in `asrenderer_test`: a skinned body with a
   head, chin and alpha hair cards (strand texture with real soft alpha), sun at 30 and 60
   degrees, camera 0.5 m from the chest, slow sway. Fixed time step option so recordings
   compare frame for frame. Record today's look as the baseline (screenshots + short capture).
2. Splits, sphere fit, depth range, cascade choice by depth; debug view 8 shows cascades.
3. Filter and bias; alpha casters into depth; opacity maps removed.
4. Moving casters every frame in near cascades; redirect removed; receiver reach updated.
5. Settings and doc; review table rewritten with true status (done / wrong / open).
6. Viewer build by the user: the same chest close-up as shadows4/5. Only then crowd work
   (avatar sweep `--avatar-sweep --audit`, M4 and 3080 Ti timings).

## Verification

- `asrenderer_test --selftest`, `--scene --validate` (Vulkan), Mac Metal validation run.
- The close-up scene: zoomed consecutive frames show no texel steps, no crawling, no lag of
  the avatar's own shadow, soft edges of about 1 cm; compared side by side with the baseline.
- City and street scenes: no acne, no peter-panning at grazing sun, no cascade seams (view 8).
- Timings per pass (resolve, shadow draw/moving) before and after, 3080 Ti and M4; VRAM
  drop from removing opacity maps reported from the budget log.
- After plan approval, this plan is copied verbatim to `doc/` (user rule).

## Progress (1 December 2026, handoff)

Done, tested in `asrenderer_test` on Vulkan (selftest, scene, `--validate`) and Metal (selftest,
close-up, Metal validation); viewer unbuilt:

- **Step 1, test scene:** `--closeup BODY` (TestCity::addCloseup) puts a human body on the
  `--contact-test` platform, facing the sun, with 8 soft-alpha hair locks beside the head; body
  and locks sway a few millimetres each frame. BODY is the MakeHuman base mesh (CC0) shipped
  with Anny: `AyaneStorm/anny/src/anny/data/mpfb2/3dobjs/base.obj` (Mac copy:
  `~/ayanestorm/vulkan/body.obj`). `loadBody()` reads its 'body' group. `--step SECONDS` fixes
  scene time per frame so `--frames DIR N` captures compare run to run. Example:
  `asrenderer_test --scene --closeup <obj> --keep-size --sun-elevation 70 --step 0.0166
  --debug-view 11 --frames shots/close/x/ 24`. A scanned clothed figure with real hair and a
  raised hand also works (`--closeup E:/dev/AyaneStorm/aya/091_W_Aya_30K.obj --closeup-scale
  0.001`; Mac copy `~/ayanestorm/vulkan/aya30k.obj`; third-party scan, never put in the repo);
  hair locks are only added to a bald body. No baseline of the old fit on this body exists
  (the first baseline, `shots/close/base0|base11`, used a tube-and-sphere rig since replaced).
- **Step 2, fit and cascade choice:** `asrShadowFitC.glsl`: practical splits (0.97 log) from the
  near plane to `view.shadowDistance`; each cascade the bounding sphere of its view slice
  (`sliceSphere()`), centre along the view, snapped to the world texel grid; `shadows.splits[t]`
  holds each slice's far distance. `asr_shadow_sun()` picks the cascade by depth along the view,
  blends over the last 10 % of a slice, falls to the next cascade outside a usable window.
  `ShadowInput::distance` (asrdevice.h) and `fillShadowView(..., distance, ...)` carry
  `ASRendererShadowDistance` (default 128 m, clamped 4..512 and to the draw distance).

- **Step 3** (committed 30b95bbc7b): tent and disc filter with 1 cm edges, standard bias, alpha
  tested casters, screen blur, opacity maps removed, `ASRendererShadowDistance` in the viewer.
- **Step 4, 1 December 2026** (tested: Vulkan selftest, scene, close-up with validation; Metal
  selftest, scene, close-up with Metal API and shader validation; viewer unbuilt):
  - `shadowCascadesDue()` (asrscene.h): cascades 0-1 (to about 5.4 m) every frame, cascade 2
    (to about 23.6 m) every 1.5 x `ASRendererShadowInterval`, cascade 3 once a second with all.
  - `finestReader()` removed: since step 2 no cascade reads another's map, so folding a moving
    cluster into the finest cascade lost its shadow in the coarser ones. `GpuShadowViews::deep`
    became padding.
  - Receiver marking (`asrShadowReceiversC.glsl`, Mac OIT's `markBlendedReceivers()`) now picks
    cascades by depth as `asr_shadow_sun()` does (split blend, next cascade outside a usable
    window); `SHADOW_BLEND` removed. Reach (`SHADOW_RECEIVER_REACH`) was already updated in step 3.
  - Under `--validate` the city scene's two stall checks fail (0 fps, first frame 2.2 s); without
    validation it passes. Validation itself reports nothing.

- **Step 5, 1 December 2026:** `ASRendererShadowInterval` tooltip, combo labels (now the
  5-23 m rate: every frame, 20, 10, 7 a second; saved values unchanged) and settings.xml
  comment; `ASRendererShadowMovingOpacity` comment says it has no effect; the study
  (`ayanestorm-new-renderer-shadows.md`) has the rebuilt design and a review table with true
  status.

- **Step 6, first viewer check (shadows6, 1 December 2026):** close up fine; zoomed out, stair
  edges on the avatar and the ground. View 11 showed the avatar on the tent path: past cascade 0
  the 1 cm minimum was under 2 texels (cascade 1 about 6 mm, cascade 2 about 2.7 cm), so the
  filter drew the map's texel outline. Fixed: `SHADOW_MIN_RADIUS_FLOOR` 2 texels
  (`shadowMinRadius()`, contact reach); checked at 7 m in `--closeup` (cascade 2): stairs gone.
  Debug view 8 now shows the cascade `asr_shadow_sun()` reads (by depth), not the first that
  holds the point. Viewer build compile fix: `asrworld.cpp` used the removed `SHADOW_DISTANCE`.

Next: viewer check of the floor fix, then crowd work.
