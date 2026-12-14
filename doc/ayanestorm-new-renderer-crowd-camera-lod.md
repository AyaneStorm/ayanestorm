# Crowd camera LOD: simplified meshes under a triangle budget

Status: built 14 Dec 2026, tested in asrenderer_test (Windows + Mac); viewer build pending. Work tracker item H (camera draw).

## As built (differs from the design below)

- No GPU triangle counter: the controller needs only GPU frame time, and `--audit` already gives triangle counts. Section 2's counting and readback are not built.
- Code: `asravatardetail.h` (controller), `cameraLod()` in asrSceneSkinC.glsl, `GpuSceneView::cameraLodPixels`, `FrameInput`/`FrameState::avatarDetail`. GPU time: Vulkan first to last scene timestamp; Metal command buffer `GPUEndTime - GPUStartTime`.
- Settings: `ASRendererAvatarDetailTargetFps` (60) and `ASRendererAvatarLodPixelsMax` (8; 0 = SL's LODs only), the `ASRenderer` prefix of the neighbouring keys. Test options `--avatar-target-fps` (default 0 in tests) and `--avatar-lod-pixels-max`.
- Borders locked on every face, not only alpha ones (open edges are rare on bodies; it keeps card outlines everywhere).
- Snapshots: the new renderer has no snapshot path yet; `AvatarDetailInput::full` is ready for it.

Measured, `--avatar-sweep --shadow-chain --shadow-lod-texels 8 --shadow-interval 66`, 'back on crowd':

| | SL LODs only (`pixels-max 0`) | P = 1 (target off) | target 30 | target 60 | target 250 |
|---|---|---|---|---|---|
| Windows 3080 Ti | 110 fps | 157–160 | – | 160 (P 1.0) | 256–258 (P ~1.45) |
| Mac M4 | 16.4–16.6 | 23.1–23.7 | 30.2–30.9 (P 1.55) | 51–56 (P 1.4–3.4) | – |

Image: Windows P = 1 vs SL only, 38 pixels differ by more than 8/255 (distant silhouettes); Mac target 60 vs SL only, no visible difference in a side-by-side. P returns to 1.0 when the camera looks aside. Not yet checked: GPU-AV and Metal validation on these runs, and the UV-preserving simplification, which only the viewer builds (the test's tubes are already clean LODs).

## Problem (measured)

- The camera draw is the crowd limiter. Mac sweep with `ASR_SKIP_PASSES`: 13.3 fps, 84.7 fps with the camera draw skipped. The camera draws ~43 M triangles (671 k clusters).
- At viewer shadow values (`--shadow-lod-texels 8 --shadow-interval 66`) shadows are no longer the limiter: shadow moving 0.13 ms on Windows, 3.2 ms on the Mac (work tracker, 14 Dec).
- Throughput: M4 ~0.7 G triangles/s, 3080 Ti ~8.6 G. Windows crowd frames are ~9 ms, so Windows gains too. This is not a Mac-only feature.

## What exists (verified in code)

- `addShadowLods()` (newview/asrworld.cpp) already builds two simplified copies of every rigged face with at least 512 triangles, at about 1/8 and 1/48 of the triangles (error 0.01 and 0.04 of the face size). Each copy keeps the original vertices it uses (position, normal, UV) and their skin weights. They are chained coarsest-last through `addGeometry(..., coarser, 0.f)` and stored in `ShapeFace::shadowGeometries`. Only the shadow twin draws them today.
- The simplification is position-only `meshopt_simplify` (llmeshoptimizer.cpp). UV and normal seams are split vertices, so meshoptimizer treats them as borders, and they are not merged across. Normals and UVs inside a chart are not weighted.
- The camera picks its LOD with `chooseLod()` (asrSceneSkinC.glsl): SL's chain only, a distance ratio against each LOD's `coarserAt`. The test crowd's SL chain has no usable coarser LOD, so the camera always draws LOD 0.
- `shadowLod()` already picks from the simplified chain by mean triangle width (`binding.lodWidth`, measured at build), never finer than the main binding's choice.
- There is no always-on drawn-triangle counter. A per-frame-slot readback exists only for the audit (`mAuditReadback[FRAMES_IN_FLIGHT]`, asrdevicevulkan.cpp).

So no new geometry and no new VRAM are needed for the meshes: the copies are already built and resident (idle twins measured at +150 MiB).

## Design

### 1. One metric: projected triangle width

The camera's LOD rule becomes: take the coarsest LOD whose mean triangle width, projected to the screen, is at most `P` pixels. It looks at both chains, SL's and the simplified one, so it is the same rule the shadow twin uses with texels.

- Width in pixels = `lodWidth[k] * view.projection.w / distance` (the same projection term `chooseLod()` uses).
- SL's `coarserAt` stays a floor: never finer than SL's own choice, so an SL LOD made by the creator still applies.
- `P` is one number per view per frame. `P_min` = 1 px: triangles smaller than a pixel add no detail, so at `P_min` the image is the same apart from sub-pixel shading.

### 2. The budget sets `P`

- **Counting:** the skin pass already visits each seen camera binding once. It adds the chosen LOD's triangle count to one counter in a per-frame-slot buffer: one `atomicAdd` per binding, not per triangle.
- **Reading:** the CPU reads the counter `FRAMES_IN_FLIGHT` frames later, the same pattern as the audit readback, and never waits on the GPU.
- **Control:** triangle count goes roughly with 1/width², so `P_next = clamp(P * sqrt(count / budget), P_min, P_max)`.
  - Changes under 10% are ignored (hysteresis).
  - Each step changes `P` by at most 25% per frame, so LOD switches spread over a few frames instead of all popping at once.
  - `P` comes back down when the crowd thins.
- **Order:** with one `P`, the farthest and smallest avatars cross the threshold first. Near avatars stay sharp until the budget is truly exceeded. This matches the texture rule: far detail shrinks first, near detail is never refused.
- **Under the budget:** `P` sits at `P_min` and the image is unchanged. A strong PC simply never reaches the budget.

### 3. What is never coarsened

- Your own avatar, and avatars flagged `SKELETON_FULL_DETAIL`.
- Snapshots: rendered at `P_min` with no budget. Snapshots get full quality first, the same rule as for DoF.

### 3b. Simplification that keeps UVs (all faces, masked and blended included)

Position-only simplification slides UVs across the surface. On an alpha-masked or blended face (hair, cards, Mac OIT) this moves the cut-out, and on any face it smears the texture. The viewer's meshoptimizer is 1.0 (verified: build packages' meshoptimizer.h), which has `meshopt_simplifyWithAttributes`. `addShadowLods()` switches to it:

- UV weighted, so a texel's drift counts as error. Normals weighted lower.
- Border vertices locked for faces with any alpha, so a card's outline and its cut-out stay in place.
- The error target stays a share of the face size. A copy that cannot reach the triangle target within that error is not made (the existing 'nothing gained' rule).

The same copies serve shadows and camera, so masked faces' shadows improve too. No face type is excluded up front. Test 1 compares masked and blended faces separately; a type that fails stays on SL's chain, as a recorded exception with its screenshot.

### 4. Shadow twin interaction

- When the camera already takes a simplified LOD `k`, `shadowLod()` must treat the simplified chain as the main chain (today `ownChain` assumes the main binding is on SL's chain). The rule stays the same: the twin never draws finer than the main binding's LOD, and casts nothing when that would be the main LOD.
- `mainClusters` in `shadowLod()` must compare against the main binding's actual chosen geometry. This needs a test: compare `--crowd-near` cascade counts and screenshots before and after.

### 5. Settings

The viewer meets every kind of GPU, so the budget is not a fixed triangle count. It is derived each frame from the GPU's own time:

- `ASRenderAvatarDetailTargetFps` (default 60; 0 = no budget, `P` fixed at `P_min`). AS prefix, both backends. OpenGL mode ignores it.
- `ASRenderAvatarLodPixelsMax` (`P_max`, default 8): the most detail the budget may remove.
- **Adapting:** while the GPU's frame time is above the target, `budget = counted avatar triangles * (target time / GPU frame time)`, and `P` follows (section 2). When it is below the target, the budget grows by the same ratio, so `P` returns to `P_min`.
- **GPU-bound only:** the GPU time is the whole frame's submission, start to end: Vulkan timestamps at the start and end of the frame, Metal `GPUStartTime`/`GPUEndTime`. These are not per-pass timers, so the Mac's overlapping encoders do not affect them; still to check in test 3. When the CPU is the limiter, the GPU time is under the target and avatar detail is left alone.
- **When avatars are not the cost:** `P_max` bounds the damage when the frame is slow for other reasons (a heavy scene and no crowd). With few avatar triangles counted, a higher `P` saves little and changes little.
- So a 3080 Ti keeps full detail, an M4 or a 4 GB laptop GPU coarsens distant avatars, and nobody tunes a triangle count.

### 6. Both backends in one change

The rule (GLSL skin pass), the counter and the readback go into Vulkan and Metal together, as for every renderer change. The Metal skin pass gets the same counter. The Metal readback uses a shared-storage buffer per frame slot.

## Test plan (asrenderer_test, Windows and Mac)

1. **Image at `P_min`, no budget:** compare to the current build. Expect at most sub-pixel differences, measured the same way as H1 (pixel count, max delta).
2. **Speed:** `--avatar-sweep` and `--crowd-near` at viewer shadow values, with target FPS 0 (off), 30, 60 and 120. Record fps, GPU frame time, the camera draw time, the triangles counted and the `P` reached.
3. **Convergence:** log `P` and the count per frame during the sweep's camera turns. Check for no oscillation, at most 25% change per frame, and a return to `P_min` when the camera looks aside.
4. **Shadows:** `--crowd-near` cascade counts and screenshot unchanged at `P_min` (section 4).
5. **Popping:** a screenshot series at a budget that forces switching, checked by eye by the user in the viewer.
6. GPU-AV clean on the sweep (Vulkan), Metal validation clean.

## Expected gain (inferred, not measured)

- The test crowd is 80 avatars. Most of them are at a distance where 1/8 of the triangles is still under 1–2 px wide. If most of the 43 M triangles move to the 1/8 copies, the Mac camera draw falls several times over. The real figure comes from test 2.

## Decisions (14 Dec)

- Budget: adaptive from GPU frame time against a target FPS (section 5), not a fixed count: the viewer meets every kind of GPU.
- Masked and blended faces: included, with UV-preserving simplification (section 3b); a type that fails the screenshot test stays on SL's chain.
