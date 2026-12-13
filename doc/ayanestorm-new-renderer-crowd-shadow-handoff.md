# Crowd shadows: handoff (14 December 2026)

## Follow-up measurements (14 December 2026)

Author: chanayane@firestorm

These results supersede the original interpretation below. The six-plane experiment still drew mostly full-detail faces. Raising the threshold made both benchmarks faster.

### Baseline with 80 avatars

Two runs each of `--avatar-sweep --shadow-chain --shadow-lod-texels N` at the default interval. FPS comes from the five-second baseline without audit. Separate runs with `--audit` supplied the moving triangle counts. The Windows counts use `--shadow-interval 0` to guarantee a sample. Mac counts use the default interval. Compare thresholds within each machine.

| Loaded shader | Texels | FPS | Cascade 2 triangles |
|---|---:|---:|---:|
| RTX 3080 Ti, window | 2 | 96.9–98.0 | 25.73 M |
| RTX 3080 Ti, window | 32 | 112.9–113.4 | 1.15 M |
| M4, six planes | 2 | 6.5 | 36.81–36.82 M |
| M4, six planes | 32 | 15.6 | 2.62 M |

Verified the Windows SPIR-V and generated Mac Metal code. The Mac metallib predates the source revert. Rebuilding the current source will change that test. There is no paired M4 window measurement here. The 32-texel setting is diagnostic. Visual quality and real viewer performance remain untested.

### Caster ownership and LOD selection

With `--shadow-chain`, the main face has 32,768 triangles and its largest twin has 8,192. All twins together could supply at most 10,485,760 triangles per cascade. Assuming one caster per face, the lower M4 sample of 36,805,408 requires at least 1,071 of 1,280 faces casting through the main binding, even before accounting for culling.

`reachOf()` returns an empty mask for a main binding with a chosen twin. Both moving paths consume that mask before emitting groups or clusters. Both use the same `drawShadow()` counter. This is a source check. No per-binding GPU trace was taken.

`shadowLod()` ignores the window translation in `placeView()`. The plane test includes it and uses a sphere. It can therefore accept a nearer cascade even when the window test misses it. Neither test knows which tiles have receivers yet. If no coarse level qualifies, the visible main face casts. The exact reason for each fallback needs a histogram of the selected cascade and LOD, including no match. Omitting `--shadow-chain` still creates twins via `bindTwin()` and changes camera LOD availability, so it cannot isolate twin overhead.

### Audit sampling and timing

Cascade 2 normally updates every 45 ms (30 × 1.5). At 32 texels Windows reported 1,267,632 then zero in one run. The old report sampled one frame while pass timings use a 1/64 smoothing weight. The test now also tracks independent per-cascade peaks over each reporting period and shows small skin and moving shadow passes. Never sum independent peaks as one frame.

With all cascades forced every frame on Windows, cascade 3 repeated much of cascade 2. Over two timing runs the moving draw fell from 13.14–13.16 ms to 0.55–0.56 ms. On the Mac at default cadence the smoothed moving draw fell from 59.28–59.42 ms to 6.32–6.34 ms. Shadow skinning at 32 texels took 0.55–0.56 ms on Mac. Metal pass times overlap.

## Original handoff

For whoever takes this next. It covers what was measured, what was tried, and what is still unexplained. Nothing here is a conclusion unless it says it was measured.

## The problem

The crowd stress test (`asrenderer_test --avatar-sweep --shadow-chain`: 80 avatars, 16 skinned faces each, unique geometry, about 2.1 GB) runs at:

- Windows, 3080 Ti: about 98 fps, 10.1 ms GPU.
- Mac Mini M4: 7.9 fps baseline, 13-14 fps once loaded. The command buffer's own GPU time is 117-182 ms per crowd frame, and about 3.6 ms looking away from the crowd.

The Mac viewer has not been measured in a real crowd. Whether the viewer is usable on an M4 at an event is unknown.

## Measured facts

1. **The Mac is vertex-bound.** Stage timestamps on heavy frames:
   - `shadow moving`: up to 125 ms, of which 123 ms is the vertex stage and 2 ms the fragment stage.
   - `draw early`: up to 43 ms, of which 42 ms is the vertex stage.
   - The fragment stage starts only after the vertex stage ends, so there are no partial renders. Tile load and store of the shadow array (8 layers of 2048² Depth32Float) is not the main cost.
2. **Triangle count.** `--audit` on Windows reports 26.5 M moving shadow triangles, all in cascade 2. 26.5 M over 1,280 faces averages about 20.7 k per face. The test's levels are 32 k, 8 k, 2 k and 512 triangles, so this fits roughly half the faces casting at 32 k and half at 8 k (inferred, not measured per face).
3. **Threshold sensitivity** (`--shadow-lod-texels`): 2 gives 26.5 M, 8 gives 7.9 M, 32 gives 0. The 0 is an audit blind spot (point 5), not lost shadows.
4. **Why the twin stays fine.** `shadowLod()` in `indra/asrenderer/shaders/asrSceneSkinC.glsl` (around lines 204-216) takes the texel size of the first cascade whose window contains the avatar, by a side-to-side test only. The cull's test (`shadowViewsOf()` / `castingViewsOf()` in `asrSceneCullC.glsl`) uses the cascade's six planes, plus receiver tiles for moving casters. The cull draws everything into cascade 2, but `shadowLod()` sizes the twin by a nearer cascade.
5. **`--audit` does not count twin draws.** When twins cast, the moving shadow triangle count shows 0. Screenshots (with `--screenshot`, which adds ground) show full shadows. Fix this counter before trusting any triangle numbers in this area.
6. **The twin does not hide a full-detail avatar's shadow cost.** `SKELETON_FULL_DETAIL` leaves the twin idle, so the main binding casts at full LOD at every distance (`asrSceneSkinC.glsl`, around lines 302-303). The viewer's detail policy keeps every avatar at full detail on a large card. The test never sets full detail, so this did not affect the measurements above, but it may matter in the viewer.

## Tried and reverted

**Twin sized by the cull's six-plane test** instead of the window test in `shadowLod()`.

- **Result:** twins took coarse levels, and the images were unchanged at the test's distance.
- **But slower:** Windows 98 -> 89-93 fps (`shadow moving` 1.3 -> 2.0 ms); Mac baseline 7.9 -> 6.5 fps.
- **Reverted.** Drawing through the twin (own skinning, own placement, own draw) costs more than the triangles it saves in this fixture. **Why it costs more is not known. That is the open question.**

## Ruled out

- **W2 (767e87c050):** the pre-W2 tree (801858cbd3) shows the same triangle counts and the same 0 at 32 texels.
- **Tile memory traffic:** point 1 above.
- **The Metal timer:** fixed in 73a54d0f68. An encoder the GPU skips (indirect dispatch of no groups) wrote no samples, and the report read an older frame's. Apple GPU encoders still overlap, so the per-pass sum exceeds the frame time. Use the command buffer's `GPUEndTime - GPUStartTime` for the real frame cost.

## Open questions, in order

1. What does the twin path cost per avatar, split into skin bind, skin vertices shadow, groups and draw? Measure with twins on and off (the `--shadow-chain` flag) on both machines.
2. Why is a coarse twin slower than the full main mesh? Candidates, none measured yet:
   - extra skinning dispatches for the twin's own vertices;
   - the twin's separate instance going through the moving cull and groups;
   - a duplicate cast, if the main caster is not suppressed in some views.
     The design doc says a nonzero twin choice suppresses the main caster for every view (`asrSceneCullC.glsl`, `reachOf()`, around lines 845-852), so this one should be checked, not assumed.
3. The per-view shadow ownership design in `doc/ayanestorm-new-renderer-crowd-performance.md` ("First shadow experiment if moving draws dominate") is the specified long-term fix. It assumes the twin path is cheap, which question 2 must confirm first.

## How to reproduce

- **Windows:** build `asrenderer_test` in `E:\dev\AyaneStorm\Vulkan\build-asr` (`cmake --build build-asr --config Release --target asrenderer_test`). Run from `build-asr\test\Release`.
- **Mac:** copy `indra/asrenderer` to `ayane@192.168.1.76:/Users/ayane/ayanestorm/vulkan/asrenderer/`. Build with `/Applications/CMake.app/Contents/bin/cmake --build . --target asrenderer_test` in `~/ayanestorm/vulkan/build-asr`. Write only inside `~/ayanestorm/vulkan`.
- **Commands:**
  - `--avatar-sweep --shadow-chain`: timing.
  - add `--audit`: triangle counts (twins not counted).
  - add `--shadow-lod-texels N`: the threshold.
  - add `--screenshot FILE`: an image with ground under the crowd.
- Run each case twice: run-to-run noise is about 0.1 ms GPU on Windows.

The work tracker (`doc/ayanestorm-new-renderer-work-tracker.md`) has the same findings in its Known bugs section.
