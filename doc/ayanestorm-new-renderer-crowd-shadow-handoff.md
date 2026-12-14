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

Verified the Windows SPIR-V and generated Mac Metal code. The original Mac metallib predated the source revert. After rebuilding with the current window test at default resolution and cadence, the M4 measured 7.9–8.0 fps at 2 texels and 16.5 fps at 32 texels (two runs each). Separate single audit runs without ground gave cascade 2 baseline peaks of 27,519,472 and 1,268,896 triangles respectively. The 32-texel setting is diagnostic. Real viewer performance remains untested.

### Caster ownership and LOD selection

With `--shadow-chain`, the main face has 32,768 triangles and its largest twin has 8,192. All twins together could supply at most 10,485,760 triangles per cascade. Assuming one caster per face, the lower M4 sample of 36,805,408 requires at least 1,071 of 1,280 faces casting through the main binding, even before accounting for culling.

`reachOf()` returns an empty mask for a main binding with a chosen twin. Both moving paths consume that mask before emitting groups or clusters. Both use the same `drawShadow()` counter. This is a source check. No per-binding GPU trace was taken.

`shadowLod()` ignores the window translation in `placeView()`. The plane test includes it and uses a sphere. It can therefore accept a nearer cascade even when the window test misses it. Neither test knows which tiles have receivers yet. If no coarse level qualifies, the visible main face casts. The exact reason for each fallback needs a histogram of the selected cascade and LOD, including no match. Omitting `--shadow-chain` still creates twins via `bindTwin()` and changes camera LOD availability, so it cannot isolate twin overhead.

### Audit sampling and timing

Cascade 2 normally updates every 45 ms (30 × 1.5). At 32 texels Windows reported 1,267,632 then zero in one run. The old report sampled one frame while pass timings use a 1/64 smoothing weight. The test now also tracks independent per-cascade peaks over each reporting period and shows small skin and moving shadow passes. Never sum independent peaks as one frame.

With all cascades forced every frame on Windows, cascade 3 repeated much of cascade 2. Over two timing runs the moving draw fell from 13.14–13.16 ms to 0.55–0.56 ms. On the Mac at default cadence the smoothed moving draw fell from 59.28–59.42 ms to 6.32–6.34 ms. Shadow skinning at 32 texels took 0.55–0.56 ms on Mac. Metal pass times overlap.

## Why the six-plane test regressed

The old window is centred on the camera. The fitted cascade is centred ahead of it. Moving the test window forward admits more of this crowd into near cascades. The six-plane experiment also replaced the projected box with its enclosing sphere. Both changes favour finer geometry. Receiver tiles only narrow the actual draw later.

At 2048 resolution, the fitted radii of cascades 0–2 are 2.378, 8 and 38.055 m. At two texels the largest eligible mean triangle widths are 4.65, 15.63 and 74.33 mm. The three twin levels measure about 43.14, 86.22 and 172.03 mm. A face assigned to either near cascade therefore falls back to its 32,768-triangle main mesh. Cascade 2 accepts the 8,192-triangle twin.

### Reconstruction, separate from GPU measurements

I evaluated the 80 fixture positions over 100 evenly spaced animation phases with 40 ms between poses, using the default 1280 × 720 camera and earthSky(). I reproduced creaturePose(), writeSkeleton() including the 1.1-step lead, the joint sphere reach (2.271 m), sliceSphere(), placeView() and the Metal shader's sphere radius of 1.7321 times bindingBox(). The following are mean avatar counts by first matching window and triangles selected before cluster and receiver culling.

| Test | C0 | C1 | C2 | Selected at 2 texels |
|---|---:|---:|---:|---:|
| Current camera-centred window | 3.4 | 39.0 | 37.6 | 27.17 M |
| Add fitted offsets only | 7.7 | 59.1 | 13.1 | 36.78 M |
| Also use enclosing sphere | 13.8 | 59.2 | 7.0 | 39.18 M |
| Also test depth planes | 13.8 | 59.2 | 7.0 | 39.18 M |

At a 150 ms pose step the six-plane model selects 39.27, 15.28, 9.49 and 2.41 M triangles at 2, 8, 16 and 32 texels. M4 cascade 2 audit snapshots across two runs each were 36.81–36.82, 15.06–15.97, 9.76–10.27 and 2.62 M. Snapshots vary with pose and culling. The model predicts the trend, not individual GPU choices.

### Active versus idle twins

Two runs each with `--avatar-sweep --shadow-chain --shadow-scale 2 --shadow-interval 1`. At 4096, even cascade 2 permits only 37.16 mm at 2 texels. At 64 texels even cascade 0 accepts the first twin. This keeps the camera mesh fixed and compares expected idle and active twins. Both cases allocate them. The 1 ms interval makes cascade 2 due each frame while retaining the far cascade's usual one-second update.

| GPU | Texels | FPS | Skin bind | Skin vertices shadow | Moving groups | Moving draw |
|---|---:|---:|---:|---:|---:|---:|
| 3080 Ti | 2 | 54.0–54.1 | <3.75 | <3.75 | 4.75 | 107.6–108.1 |
| 3080 Ti | 64 | 102.2–103.0 | <3.75 | <3.75 | <3.75 | 4.25–4.38 |
| M4 | 2 | 6.5 | <3.75 | 12.25–12.88 | 7.25–8.75 | 733–738 |
| M4 | 64 | 14.7 | <3.75 | 8.13–8.88 | <3.75 | 85.25–85.38 |

Pass columns are smoothed microseconds per avatar (reported milliseconds × 1000 / 80). The original binary omits passes under 0.3 ms. Metal timings overlap and smoothing includes loading, especially at low FPS. The shadow skinning pass also services main bindings skipped by camera skinning. These are amortized pass costs, not isolated twin allocation costs.

Separate Windows audit runs with these same settings drew 35,077,152 and 35,088,400 triangles in cascade 2 at 2 texels, and 1,143,472 in both runs at 64 texels.

### Idle twin storage and dispatch

Source-derived lower bound for all 1,280 resident twins, independent of the selected LOD. In `SceneStore::bindSkinned()` and `allocateDeformed()`, the largest twin tube needs 65 × 65 positions and 8,192 triangles.

| Per twin | Bytes |
|---|---:|
| 4,225 float4 positions | 67,600 |
| At least 128 clusters and 4 groups at 48 bytes each | ≥6,336 |
| 67 vertex block IDs and at least 2 cluster block IDs | ≥276 |
| Binding, instance and target geometry | 256 |
| Total | ≥74,468 |

That is at least 90.90 MiB of live table entries, including 82.52 MiB for positions. Allocator growth, list buffers and CPU storage are excluded. Capacity deltas may differ because tables grow in steps. Expected live vertex blocks are 334,080 without twins and 419,840 with twins.

An idle twin still adds one bind invocation, at least two cluster workgroups and one group-bounds workgroup. The last two paths exit on a zero choice. Normal vertex skinning only dispatches claimed blocks. Allocating 85,760 additional vertex blocks therefore does not imply deforming them each frame.

### Completed no-twin control on both GPUs

Both standalone tests were rebuilt with the current window shader. The new `--shadow-main-only` leaves all geometry uploaded and disconnects both coarse chains. Each case ran twice in reverse order on the second pass.

```text
asrenderer_test --avatar-sweep --shadow-scale 2 --shadow-interval 1 --shadow-lod-texels 2 --shadow-main-only
asrenderer_test --avatar-sweep --shadow-scale 2 --shadow-interval 1 --shadow-lod-texels 2 --shadow-chain
asrenderer_test --avatar-sweep --shadow-scale 2 --shadow-interval 1 --shadow-lod-texels 64 --shadow-chain
```

The first two cases had 0 and 1,280 twins respectively. Allocated scene table capacity rose from 448,429,872 to 605,926,816 bytes (+150.20 MiB) on both devices. Live vertex blocks matched the calculation above. Live cluster blocks rose from 12,800 to 16,640.

Two-run mean pass costs in microseconds per avatar, using the same smoothing caveats as above. FPS ranges are from the baseline without audit.

| GPU | Twins | FPS | Skin bind | Skin vertices shadow | Skin groups | Moving groups | Moving draw |
|---|---|---:|---:|---:|---:|---:|---:|
| 3080 Ti | None | 53.6–54.7 | 0.100 | 0.050 | 1.48 | 4.71 | 107.34 |
| 3080 Ti | Idle | 53.7–54.7 | 0.138 | 0.063 | 1.05 | 4.84 | 107.85 |
| 3080 Ti | Active | 101.1–102.6 | 0.144 | 0.563 | 1.04 | 0.33 | 4.33 |
| M4 | None | 6.5 | 0.163 | 14.74 | 6.74 | 8.41 | 736.04 |
| M4 | Idle | 6.5 | 0.238 | 13.98 | 6.65 | 8.26 | 738.86 |
| M4 | Active | 15.6 | 0.225 | 4.50 | 8.51 | 0.69 | 41.99 |

Separate `--audit --screenshot FILE` runs added ground and froze the pose. On each GPU the no-twin and idle captures were byte-identical. All three cases drew 653,153 camera clusters. Cascade 2 went from 36,703,600 moving triangles in both controls to 897,824 with active twins. On Windows the active capture differed from the main-only capture at 14,745 of 921,600 pixels. At 3,054 pixels at least one RGB channel differed by 10 or more on an 8-bit scale. The aggressive test threshold changes the image.

Idle twins cost memory with no measurable FPS penalty here. The dominant saving comes from the moving draw. Proceed with per-view ownership experiments, keeping the global threshold unchanged.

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
