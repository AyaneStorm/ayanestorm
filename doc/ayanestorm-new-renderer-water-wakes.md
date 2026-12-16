# Water wakes from Sierra Water (handoff)

Implemented 16 Dec 2026 by chanayane@firestorm. Wake diagnostics added 17 Dec.

## Raw wake heights and active-frame timing

Use `--scene --lake --water 0 --wind 0 --sky noon --wake --wake-heights --size 768 768 --camera 300 -2 29 300 0 0 --seconds 18 --screenshot wake.png 16`.
For the straight run use a capture time of 7. The square covers 64 m, with
+Y up and each cell shown at 3 × 3 pixels at this resolution. Mid-grey is
zero, lighter is higher and darker is lower. The display compresses height
as 0.5 + 0.5 h / (0.001 + |h|) for h in metres. It bypasses the wave spectrum,
water shading, foam and Mac OIT. Use the same command without `--wake-heights`
for normal shading.

The pass table smooths all frames, including idle frames. Use the separate
`water wake active frame` line for the last completed timed batch. It pairs
the GPU timestamp with the step count from the same in-flight slot. The frame
is the latest available at reporting time and can differ from the screenshot.

Windows Release on RTX 3080 Ti, validation layers off, 17 Dec. Both runs
reported 0.0174 ms for two steps (0.0087 ms/step). Self-tests passed. The
7 s raw field shows distinct V-shaped crests. At 16 s the V faces the other
way and curved waves remain along the turn. This confirms wave generation.
The images do not establish the Kelvin envelope angle or explain how much
contrast the shaded surface loses. Metal diagnostics remain untested.

## Implementation and test handoff

The shared Vulkan and Metal compute pass `water wake` runs before `water spectrum`.
It reuses the two RGBA32F slices at binding 30 for height, vertical displacement
per step, foam and air. Steps run in pairs
at 120 Hz, with no dispatch or surface sampling after eight idle seconds.
The timer covers all steps in the reported frame. A zero-step frame is not
a measurement of the solver. Check active frames against the 0.3 ms target.

The Sierra Water (MIT) stencil uses a 3.55 m/s long-wave speed and alternating
2.25 m axial and 2.12 m diagonal pairs on the 0.25 m grid. These are starting
values for the 3 m/s test. Verify the opening angle in a top view. The viewer
caches a 32 × 32 terrain depth patch at 2 m intervals near shore. Hull dimensions
and trim come from the seat root, with the longer local horizontal axis taken
as forward. Linked boats with a small or reversed root may need adjustment.
The round avatar source approximates strokes with periodic displacement and
starts at 0.01 m/s. Avatar displacement is halved through 3.2 m/s and
ramps back to the original running strength at 4.5 m/s.
Avatar foam ramps from zero at 3.5 m/s to full strength
at 5.5 m/s of horizontal speed. These are tuning values. The walk speed
documented in llvieweraudio.cpp is 3.2 m/s. Only hulls inject submerged air.

## Foam shading and speed test

Sierra Water's water.js separates submerged scattering in propellerWash()
from patches of surface bubbles in hullWater(). The renderer uses two
mipmapped samples in pixels with foam or air. The 512 × 512 linear RGBA8
file asrFroth.rgba is Sierra's public/terrain/froth.webp decoded with
FFmpeg. RGB stores density, strands and flecks. The MIT notice is in
asrWater.glsl. CMake copies the map next to the shaders. Without the map,
waves remain visible but the renderer skips foam and air shading.

Windows Vulkan passed with both sources on 17 Dec. At 1.5 s the avatar
left a narrow broken trail and the boat left two wider streaks. Reproduce
with `--scene --lake --sky noon --water 0 --wind 0 --wake --wader-speed 5.5 --camera 296 -4 13 296 -3 0 --size 960 720 --seconds 3 --screenshot wake.png 1.5`.
Use `--wader-speed 3.2` for the ripple-only comparison.

Run `--scene --lake --sky noon --water 0 --wind 0 --wake --seconds 16 --camera 300 -2 29 300 0 0`.
The source starts at (288, −6), turns after 8 s and completes the turn at
14.28 s. Compare the trail before and after the turn. Use `--wader` alone
or alongside `--wake` for a 0.3 m/s crossing near (300, 0). A closer camera
is `--camera 300 -6 4 300 0 0`. Use neither flag for the idle case.

Shared header changes are in `asratmosphere.h` and `asrscenegraph.h`.
Sync `asrwaterfoam.h`, `shaders/asrFroth.rgba`, `shaders/asrWaterWakeC.glsl`, both changed shader includes,
CMakeLists.txt, shared C++ files, Metal backend and test main to the Mac.
All 19 affected shader entry points passed Khronos Vulkan 1.3 and SPIR-V
validation. The diagnostics also change asrdevice.h and asrscenegraph.cpp.

## Original handoff

Source: `E:/dev/AyaneStorm/sierra-water/src/wake.js` (529 lines), `wake-detail.js`,
`wake-bed.js`. Sierra Water is MIT: credit it in comments, as the other water ports do. The
rule is to port its proven code path, and to write our own version only where it is shown
to be better.

## What we have

- A ripple grid that follows the camera: 256² cells of 0.25 m (64 m), with heights in the
  ripple image.
- It is stepped by a non-dispersive wave equation in `shaders/asrWater.glsl`, phases 2 and
  up. The constants are `RIPPLE_COURANT2`, `RIPPLE_DAMPING` and `RIPPLE_DEPTH`, near line 44.
- The sources come from `fillRippleSources()` in `newview/asrviewer.cpp` (line 349): up to
  `SkyInput::RIPPLE_SOURCES` spheres. Each one is a wading avatar's pelvis, or the root of
  an object an avatar sits on at the waterline. Its radius comes from the object's scale,
  clamped to 0.3–3 m.
- The ripple slopes are added to the wave normal (`RIPPLE_SLOPE_SCALE`).

Today's result is a round ring. There is no Kelvin V, and no foam.

## What to port

1. **Dispersion** (wake.js around line 148): `conductance = min(1, tanh(dispersion.x * face)
   * dispersion.y)` per stencil face, so short waves travel slower and the Kelvin angle
   forms. It also uses the alternating wide and short stencil pairs (around lines 108–150).
   Port it into our ripple step and keep the grid (0.25 m, 64 m).
2. **Hull pressure** (`pressure(q)` at line 77, and lines 169–211): an elliptical
   distribution oriented by the hull's heading, with fore and aft draft ratios and a
   Froude-number response (pressure peaking near hull speed).
   - The source data must grow from a sphere to: centre, heading (unit xy), half-length,
     half-beam, speed and draft. This is a header edit in `asratmosphere.h`
     (`SkyInput::rippleSources` and the GPU mirror at line 347). Flag it, because the header
     is widely included.
   - The viewer fills them from the seat root's rotation, scale and velocity
     (`getVelocity()`).
   - Avatars stay as small round sources with their velocity.
3. **Foam and entrained air** (lines 100–131, 161, 218–238): one more channel in the ripple
   image (`.b`/`.a`, as Sierra does), carried with the hull's motion and decaying at
   0.983 / 0.977 per step.
   - Phase 1 shading whitens and roughens the surface by foam, and dims the refraction under
     it.
   - Check the format of the ripple image first. If a channel has to be added, the VRAM cost
     is small (256²).
4. **The trail stays where it was shed** (`wakeCoord`, `wakeResidual`, lines 22–30): our grid
   already follows the camera in world cells, so a trail stays fixed in world space. Port
   only the near-hull interpolation if a turning boat smears its own footprint.
5. Leave out what is specific to Sierra's scenes: the motor/kayak split, SHOAL, `wakeGain`
   per boat type and the river current, unless they are needed. If they are, make them
   per-source flags.

## Rules

Use LF. Make small visible edits. No git writes; the owner commits. No cache-revision bumps.
Do Vulkan and Metal in one change, in the same shader, with any Metal binding added
explicitly per encoder. Logic lives in AS-owned files; LL/FS files only get small tagged
hooks. FPS comes first: the ripple pass should stay under 0.3 ms on the 3080 Ti at 120
steps per second, so measure it.

## Tests

- Build `asrenderer_test` on Windows and on the Mac
  (`/Applications/CMake.app/Contents/bin/cmake`, write only inside `~/ayanestorm/vulkan`).
  Run with `--validate`: there must be 0 validation errors.
- Add a test source moving in a straight line at 3 m/s and then turning, across the lake
  (`--scene --lake --water 0`). From a camera above it, check for:
  - a V of about 39° total behind it;
  - foam along the hull;
  - a trail that stays put after the turn.
- Report the cost of the water and ripple passes before and after.
- The owner checks in the viewer: a boat, and a swimming avatar.

Afterwards, add a water line to `doc/ayanestorm-new-renderer-work-tracker.md` and suggest a
short commit message with no double quotes and no AI attribution.
