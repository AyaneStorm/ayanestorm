# Mac OIT split at the water surface (handoff)

Implemented 16 Dec 2026 by chanayane@firestorm. The original handoff follows the results.

## Implementation and verification

The wave spectrum runs before Mac OIT so both shaders see the same surface.
The wet colour pipeline writes four additive targets in one draw. Both resolves
use the same shader with the selected pair bound at 6 and 7. The far resolve
leaves the shared tile list intact. The near resolve clears it after water.
The far pair clears on attachment load. Dry frames skip the spectrum, far
resolve and water passes. Vulkan releases the images after their last frame's
fence. Metal command buffers retain their textures until completion.

RGBA16F and RG32F each use 8 bytes per pixel. The pair adds 31.6 MiB at
1920 × 1080 and 126.6 MiB at 3840 × 2160. The Vulkan render target budget
went from 195.7 to 227.3 MiB at 1080p.

### Lake GPU timings

Release, 1920 × 1080, validation off. Times in ms from the test renderer's
pass report, rounded to 0.01 ms. Mac OIT totals include the far resolve.
The dry run uses the above-water camera without `--water`.

| Backend and camera | Spectrum | Water shading and reflection | Mac OIT total | Far resolve |
|---|---:|---:|---:|---:|
| Vulkan RTX 3080 Ti above | 0.09 | 1.26 | 0.09 | 0.01 |
| Vulkan RTX 3080 Ti below | 0.08 | 1.00 | 0.10 | 0.01 |
| Vulkan RTX 3080 Ti dry | — | — | 0.07 | — |
| Metal Apple M4 above | 0.16 | 9.16 | 0.94 | 0.02 |
| Metal Apple M4 below | 0.17 | 6.48 | 1.04 | 0.03 |
| Metal Apple M4 dry | — | — | 0.35 | — |

Metal timings span the first through last encoder of each water pass,
including the spectrum mip generation and planar reflection when active.
Metal render targets went from 187.8 to 219.4 MiB. The Mac used the
checkerboard terrain fallback. Windows loaded the lake textures.

### Waterline checks

The lake uses the close-up scene's soft-alpha strands on a vertical card at
(293, −4, 0). Vulkan self-tests passed. Both specified views, the dry control
and an upward view passed GPU validation. The two specified views exceeded
the known 100 ms stall threshold with validation enabled.
Metal self-tests and all four views passed with no GPU errors. The camera
runs used `MTL_DEBUG_LAYER=1` alongside `--validate`. The rebuilt Mac binary
timestamp was 16 Dec 2026 23:22:04.

From above, the submerged part bends and fades. The prescribed underwater
view looks outside Snell's window. Use `--camera 294.5 -4 -1.2 293 -4 0.8`
to see the refracted upper strands. At this close angle the two parts appear
separated. Water samples the screen copy along a projected exit ray and has
only opaque depth for the background. The far pair stores no layer depth.

## Original design

## The problem

An avatar stands in the water and the camera is above it. The opaque body under the
surface is bent by the waves, tinted and fades with depth. That works because the water pass
(`indra/asrenderer/shaders/asrWater.glsl`, phase 0) copies the lit image into the refraction
image and then reads it back with an offset from the waves.

Hair, and every other blended layer (Mac OIT), stays sharp under the water. It doesn't bend.
Mac OIT is composited onto the frame after the water pass, so the waves never act on it.

The current partial fix only scales alpha and tints the colour: `macoitWaterThrough()` and
the eye-above branch of pass 2 in `shaders/asrSceneMacOIT.glsl`. A fragment can't be moved,
so the layer can't bend.

Mac OIT doesn't keep layers apart per pixel. It sums them into shared targets:
- keys (pass 0);
- moments and tail depth (tail pass 1);
- colour and weights (colour pass 2).

The resolve then composites those. Once summed, a layer under the water can't be told apart
from one above it, so the split has to happen when layers are drawn.

## The fix

1. **A second colour + weights pair, the "far" pair.** Same formats as `mMacOIT.color` and
   `mMacOIT.weights`; see `createTarget(mMacOIT.color, MACOIT_COLOR_FORMAT, ...)` in
   `asrdevicevulkan.cpp` around line 3181, and the Metal equivalent in `asrdevicemetal.mm`.
   - Create them only while water is in view (`asr::waterInView()` in `asratmosphere.cpp`)
     and free them when it isn't, because VRAM is a hard constraint.
   - The measured formats use 16 bytes per pixel. See the budget above.
   - When water isn't in view, nothing changes: the colour pass keeps its two targets and
     there is no extra pass.

2. **The colour pass (Mac OIT pass 2) writes to 4 attachments (MRT)** while the far pair
   exists. Each layer goes in full to one pair and writes zeros to the other.
   - A layer is "far" when the water surface lies between it and the eye.
   - Eye above the water: the layer is under the surface, so its world z is below
     `waterSurfaceAt(water, layer.xy)`. The current code uses the surface over the eye; use
     the surface at the layer's own xy. Helpers are in `shaders/asrWaterShared.glsl`.
   - Eye under the water: the layer is above the surface.
   - Blend states for attachments 2 and 3 are the same as for 0 and 1.
   - Keys, moments and tail stay shared and unchanged: they estimate occlusion along the
     whole ray, which is still right.

3. **A "far" composite pass before the water pass.** It composites the far pair onto the lit
   image the same way the Mac OIT resolve composites its targets. Reuse the resolve shader
   (`asrSceneMacOITResolveC.glsl`) with a flag or push value that selects the far pair.
   - It must run before the water pass's phase 0 copy, so the copy contains the far layers.
     The water then bends, tints and fades them like the body, both from above and from
     below. In the render graph, the far composite goes after PassMacOITColor and before
     PassWater.
   - Check that the graph lets Mac OIT colour run before the water today. If not, that
     ordering is part of this job. Do not run the colour pass twice.
   - The existing resolve (`passMacOITResolve()`) keeps compositing the near pair after the
     water, as now.

4. **Remove the partial fix**, which the water pass now replaces for far layers:
   - In `macoitWaterThrough()`, the eye-above branch (the `if (eye.z >= surface)` block with
     the air-to-water Fresnel).
   - In pass 2, the `else if (surface > -1e8 && eye.z - vary_toCamera.z < surface)` branch.
   - The eye-under branch scales alpha by Snell's window and applies `underwaterMedium()`.
     It is also replaced for layers above the surface seen from below, because the water
     pass's underwater phase (`WATER_PHASE_UNDER`) shades the refraction image.
   - Check the underwater phase reads the copy that now includes far layers. If it does,
     remove that branch too.
   - Near layers keep their own medium: a layer in the water with the eye in the water still
     needs `underwaterMedium()`. Keep that path for near layers only.
   - Keys pass 0 and tail pass 1 scale alpha by `macoitWaterThrough()`. Keep them consistent
     with whatever pass 2 does (the rule: all three passes scale alpha the same way).

5. **Both backends, in one change:** Vulkan (`asrdevicevulkan.cpp`) and Metal
   (`asrdevicemetal.mm`). Metal binds textures by index explicitly in each encoder: check
   every encoder that touches the new targets.

## Rules (from the owner)

- Write LF line endings. Make small visible edits, never generated replace scripts.
- Never run destructive git commands, and never commit: the owner commits.
- Don't bump any shader or build cache revision marker.
- Keep the Mac OIT / MACOIT naming in code, shaders and docs.
- Avoid widely included header edits where a .cpp or shader change works; flag any you make.
- Credit stays "Sierra Water (MIT)" where code is ported. Name no other viewer's code.
- Mac: write only inside `~/ayanestorm/vulkan`. Use CMake at
  `/Applications/CMake.app/Contents/bin/cmake`, and check the binary's timestamp after
  building.

## Tests

- Build `asrenderer_test` on Windows (`E:/dev/AyaneStorm/Vulkan/build-asr`, target
  asrenderer_test, Release).
- Build it on the Mac (`~/ayanestorm/vulkan/build-asr`).
- Run with `--validate`. It must report no validation errors and no GPU work ending in error.
  The "no frame took 100 ms during the stall" FAIL under `--validate` on Windows is known
  (validation is slow).
- Use `--scene --lake --sky noon --water 0 --wind 1` with these cameras:
  - above the water: `--camera 300 -10 3 290 0 -3`;
  - under it: `--camera 300 -10 -1.2 285 0 -2.2`.
  - The lake has no blended layer under the water. Add a hair-like test layer: the test
    city already has a `mHair` material (`test/asrtestscene.h`, near line 495). Place a
    blended quad or strand half under the surface near x 300, y 0, and check that it is
    bent below the waterline and sharp above it, from both cameras.
- Measure the water pass and Mac OIT cost with and without water in view, on Windows and
  the Mac, and report both.
- The owner then checks in the viewer: hair of an avatar standing in the water, camera above
  and below.

## Afterwards

Update the water line in `doc/ayanestorm-new-renderer-work-tracker.md`: its "OPEN, NEXT"
entry becomes DONE, with the measured cost. Suggest a short commit message with no double
quotes and no AI attribution.
