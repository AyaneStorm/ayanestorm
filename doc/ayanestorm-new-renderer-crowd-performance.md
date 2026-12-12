# New renderer performance against OpenGL

13 December 2026 · chanayane@firestorm

Recommendations from the [crowd FPS handover](ayanestorm-new-renderer-crowd-fps-handover.md) and a source review of ayanestorm-normal. Measurements below come from the handover. All proposed changes still need testing. Source paths are relative to `indra/asrenderer` unless stated otherwise.

## What would count as success?

The new viewer must be substantially faster than AyaneStorm OpenGL in the same club at comparable visible quality. Water and other unfinished features will consume some of today's margin. Track that margin at every feature landing. A faster isolated shadow pass alone cannot establish success.

Club B on the 3080 Ti ran at 24 FPS with 88 avatars, 1,229 lights and 232 projectors. That is 41.7 ms per frame. The targets below are provisional proposals.

| Cost | Reported | Initial target | Potential saving |
|---|---:|---:|---:|
| Moving shadow draw | 11.9 ms | 3–4 ms | 7.9–8.9 ms |
| Mac OIT colour | 4.2 ms | 2–3 ms | 1.2–2.2 ms |
| Ambient occlusion | 3.6 ms | 1.5–2 ms | 1.6–2.1 ms |
| GPU pass sum | 38 ms | 22–25 ms | 13–16 ms |

Even if all three savings add up, they leave **24.8–27.3 ms**. Reaching 22 ms takes another 2.8–5.3 ms. At 60 FPS the entire frame has 16.67 ms. The initial 40–45 FPS milestone may still lose to OpenGL. No matched OpenGL timing was supplied.

## 1. Locate the viewer bottleneck first

1. Capture OpenGL and the new renderer on the same machine, window size, camera path, draw distance, environment, avatar limits, LOD and presentation settings. Disable frame caps for throughput tests. Alternate runs and log actual avatar, light and shadowed projector counts. Repeat when the crowd changes substantially.
2. Compare both normal settings and equivalent workloads. Start with shadows off, then sun only, then two shadowed projectors on both where available, then four on the new renderer. Record differences in local lights, transparency, AO and missing features. Include a dry indoor scene and repeat a waterfront scene when water lands.
3. Measure a settled camera, a turn through the crowd, a close-up of moving hair and arrival after teleport separately. Report median and p95 frame time, worst stalls and peak memory. Keep loading out of steady-state samples. Calculate speedup as OpenGL frame time divided by new viewer frame time. Record the difference in milliseconds as the margin available for future features.
4. Repeat at half width and height with the same camera. Compare cluster counts and LODs too. A large reduction points toward pixel work. Little change points toward geometry, CPU work or waits. Use controlled pass comparisons to distinguish them.

**Check the timing arithmetic.** `../newview/asrworld.cpp:4932–4955` sums individual GPU pass timings. The 3.7 ms difference between that sum and wall time cannot be assigned to the CPU. Measure GPU elapsed time across the submitted frame and correlate it by frame ID with CPU work and presentation. Read timestamps back through completed frame slots. Avoid a new synchronous wait.

Use the existing main-thread log and `timed()` calls at `asrworld.cpp:5563–5588`. Separate avatar updates from system bodies, and selection, HUD, eviction and scene changes from the shared `PART_APPLY` bucket. Time Vulkan fence wait, acquire and present separately (`asrdevicevulkan.cpp:397,411,471`) and Metal slot wait and drawable acquisition (`asrdevicemetal.mm:286` vicinity). A blocked frame slot can reflect GPU backlog. If CPU work dominates, profile the largest measured update section before spending weeks on shaders.

## 2. Prevent the crash and identify what occupies geometry memory

The crash followed a 1 MB selection request at 7,913 MB used against 7,681 MB total. Geometry was 4,633 MB against a 1,063 MB share. `asrmemorybudget.cpp:106–145` deliberately lets geometry borrow free space while protecting the texture share. Required buffers can also call `reserveAnyway()`. The cumulative 31,428 faces simplified since launch say nothing about how many copies remain live.

### Second failure, 13 December 2026 at 00:29:26 Paris time

`AyaneStorm.log` confirms the dialog at 23:29:26 UTC on 12 December. `../newview/asrviewer.cpp:872` stopped the renderer on another 1 MB selection list request. Render targets used 377 of 1,960 MB. Total tracked usage was already **7,872 of 7,839 MB**, including 2,217 MB of textures. The global check alone would refuse even a smaller request. Handle that refusal first.

| Log sample, UTC | 23:29:04 | 23:29:24 |
|---|---:|---:|
| Total tracked / budget, MB | 6,949 / 7,459 | 7,791 / 7,824 |
| Texture memory, MB | 1,865 | 2,160 |
| Geometry memory, MB | 4,230 | 4,727 |
| Source chunks, MB | 3,136 | 3,136 |
| Tables, MB | 930 | 1,418 |
| Deformed positions / clusters within tables, MB | 361 / 470 | 730 / 587 |
| Skinned faces | 22,770 | 22,821 |
| Live vertex / cluster blocks | 318,983 / 42,095 | 655,992 / 86,383 |
| Skin clusters / skin groups, ms | 0.23 / 0.19 | 39.90 / 21.46 |
| Moving shadow draw, ms | 5.90 | 22.21 |
| GPU pass sum, ms | 20.09 | 137.07 |

**Prioritize a residency transition test before chunk compaction.** Tables explain 488 MB of the 497 MB geometry increase. Live skin blocks roughly doubled with only 51 additional skinned faces. Avatar residency pressure was already active in both samples. The log does not establish what triggered the growth or whether GPU paging caused the slowdown.

1. Reproduce with the same loaded crowd, turning away and back under pressure. Then repeat with a fixed camera and incoming outfits. Record per-frame skeleton wake/park counts at `../newview/asrworld.cpp:2224–2272`, live and retired bytes by main/twin binding, and table growth including old and new storage. Reuse the breakdown at `asrworld.cpp:4960`.
2. Trace `SceneStore::setResident()` at `asrscenestore.cpp:1550`. It scans every binding per changed skeleton and calls `allocateDeformed()` on wake. Time this CPU loop separately. Compare a single batched traversal over all changed skeletons if many wake together. This cannot by itself explain the GPU timings.
3. Repeat with identical poses and visibility at ample and tight budgets. Compare GPU time per live block, upload volume, allocation overlap and driver memory pressure. Check whether a burst of required table allocations outpaces texture reclamation. If confirmed, reserve headroom for the measured burst before admitting discretionary texture upgrades or off-screen skin work. Preserve visible outfits and required shadow casters.
4. Reproduce selection growth at the peak and verify recovery without OpenGL fallback. Report peak frame time and steady state separately. The 137 ms sample is a stress case, not a new steady-state baseline.

### Make selection failure local

- Vulkan currently destroys the list before requesting twice the needed bytes (`asrdevicevulkan.cpp:2539–2547`). Try exact capacity when growth slack would exceed available space. On budget refusal clear `mOverlay.sceneMask`, `view.selectionEnd` and `view.selection` for that frame, continue the rest of the overlay and retry when capacity returns. Retire replaced storage only after its last GPU use.
- Metal uses `growList()` (`asrdevicemetal.mm:1815,2095`), which adds slack again and charges required geometry. Give selection its own optional allocation policy on both backends. Leave required cull lists alone. Rate-limit refusal logs and preserve genuine device errors.
- Inject a denied growth request with outlines, face highlights and HUD active. Verify no out-of-range cull writes, stale outlines or viewer shutdown, then verify automatic recovery.

### Separate live demand from retained capacity

Alternate two disjoint crowds A → B → A repeatedly. Sample on arrival, after uploads settle and after retired frames drain. Reconcile category bytes with source mesh blobs, generated shadow blobs, deformed positions, tables, lists and retired allocations. Log live bytes, allocated capacity and largest free range per chunk. Count shapes and users left from A.

| Observation | First intervention |
|---|---|
| Old users survive teleport | Trace `sweepObjects()`, shape users and the release path at `../newview/asrworld.cpp:911–942`. Check pending shape replacements and late callbacks before changing the allocator. |
| Fine LODs survive until total exhaustion | `memoryPressure()` at line 956 waits for the total budget. Start reclaiming before the next allocation burst, using measured growth and separate entry/exit thresholds. Apply the same decision to admission and eviction to prevent reload churn. |
| Many sparsely occupied chunks | `SceneStore::update()` already releases empty chunks at `asrscenestore.cpp:2437`. Test grouping short-lived outfit blobs separately from persistent scenery before adding relocation. Move live blobs only if whole chunks can be freed after in-flight references retire. |
| Skin or list capacity dominates | Compare the existing live/end counters with `compactDeformedPositions()` in `asrscenestorememory.cpp` and backend list capacities. Measure the temporary overlap of old and new buffers during growth. |

`evictUnusedMeshLods()` at line 3283 already scans in 500 µs slices, removes the highest replaceable level and can remove its shadow copies. Prioritize cold, distant shapes by reclaimable bytes under pressure. Preserve joint compatibility, visible outfits and a usable fallback. Measure the extra skinning and shadow cost before evicting a cheap simplified mesh that prevents a full-detail draw. Require stable memory across repeated visits and no recurring upload spikes.

## 3. Make the crowd test explain the viewer

`test/asrtestvram.cpp:68–115` builds four tube resolutions. **`--shadow-chain` already exists.** It repurposes three tube levels as shadow geometry. The viewer simplifies the actual weighted face. Also, `--screenshot` adds a ground receiver, changing the workload, and the two sweep phases at line 237 simulate 85% and 96% pressure for residency. Keep these cases as controls.

- Compare `--avatar-sweep --audit` with and without `--shadow-chain`, then add a viewer-equivalent fixture. Generate it offline through the viewer simplifier if linking LL mesh code into the standalone test would introduce viewer dependencies.
- Match `../newview/asrworld.cpp:588` exactly. Start at 512 triangles, target 1/48 and 1/8 with errors 0.04 and 0.01, floor at 64 triangles, reject empty results and results above half the original indices. Preserve the vertex and weight remap. Report achieved ratios and rejected levels.
- Use identical ground, camera, fixed pose sequence and lights for timed and captured runs. Add masked, two-sided and blended cards. Calibrate against Club B's 18,531 skinned faces, 9,934 twins and 1.9 million moving clusters by material kind. The current 80 × 16 faces cannot reproduce its binding overhead. Vary face count independently of triangle count.
- Sweep 20, 50, 80 and 150 avatars with fixed light counts, then vary lights at fixed crowd size. Include zero, two and four shadowed projectors. Keep a separate real allocation churn test for the teleport case.

## 4. Cut moving shadow work

Start here if the matched viewer confirms the GPU bottleneck. Moving draw, cull, groups and shadow skinning together account for about **14.65 ms** of reported pass time.

### Measure why a caster is drawn

Extend the audit alongside `asrcullstats.cpp:50–81`. Per view, record due, forced, wanted, drawn and omitted masks, requested capacity, emitted clusters, triangles, selected LOD and unique skinned vertices. Separate near-only frames, cascade 2 updates, cascade 3 updates and projector work. Weight each by its observed frequency. Count legitimate split blending separately from suspected redundant coverage. A dropped view must never count as a speedup.

### Select skinned detail by view

`shaders/asrSceneSkinC.glsl:197–247,299–312` selects one twin LOD. `asrscenegraph.cpp:125–134` binds against the previous fit. Current receiver information becomes available later, before moving reach and shadow skinning at lines 212–248. A change to the width threshold alone still sends the same geometry to every view.

1. First audit how often a face needs two distinct generated levels in one frame. Price extra deformed storage and skin work against triangles saved. Keep the existing near choice for cascade 0, evaluate cascade 1 by texel width, and evaluate cascades 2–3 and each projector at their own footprint. For perspective lights use the nearest valid caster depth conservatively.
2. Group views choosing the same geometry into a bit mask. Reuse already skinned main or twin positions. For a second generated level, compare a coarse-only binding with the current single twin. Avoid cloning the whole chain in `SceneStore::bindTwin()` and `bindSkinned()` (`asrscenestore.cpp:1637–1706`). Preserve full-detail skeletons, off-screen casters and missing-chain fallback.
3. Apply disjoint masks **before** `reachOf()` adds bucket demand (`shaders/asrSceneCullC.glsl:841–875`). Use each chosen geometry's own bounds and bucket counts through placement, cull and draw. Request deformation only for surviving work. Preserve the one layered draw. Test first frame, reset, camera cuts and projector reassignment against stale fit data.

Keep authored static LODs unchanged. Earlier per-cascade authored LODs closed windows. Check hair motion, feet, clothing silhouettes and split transitions against the current renderer.

### Reject duplicates earlier

`receiverViewsOf()` at `asrSceneCullC.glsl:633` already skips diameters below one texel. The same receiver test runs at instance, group and cluster levels. First count rejection at each level. Test a tighter conservative projected bound at the group level where one rejection saves many cluster tests.

Compare against finer far-cascade occupancy only in occupied coarse tiles. The current row is one 32-bit mask. Doubling both dimensions quadruples raw mask storage and changes shared-memory traffic in `asrShadowReceiversC.glsl:138–169`. Measure that cost. For depth rejection, keep the farthest relevant receiver along the light ray and reject only casters wholly behind every covered receiver. Include filter margins, split blending, transparent receivers and projector near-plane crossings. Compare with a reference drawing all in-range moving casters. Earlier cross-cascade depth redirection lost shadows.

### Avoid unnecessary map copies

`shadowCascadesDue()` already schedules the sun. `castingViewsOf()` intersects the due mask and `shadowDueOf()` includes forced updates. Both backends add local maps every frame (`asrdevicevulkan.cpp:4690`, `asrdevicemetal.mm:2264`). Check resets and retries before changing intervals.

Profile `passShadowStore()` and shift independently. Compare copying every projector square with a GPU pass copying only static-dirty squares where the backend supports the required depth operations. Preserve restoration after the last moving caster leaves. Include camera movement and light reassignment. Keep nearby moving shadows synchronized. Only investigate slower distant updates after measuring residual cost and motion error.

## 5. Recover the remaining frame time

| Pass | Renderer-specific comparison |
|---|---|
| Mac OIT colour, 4.2 ms | `shaders/asrSceneMacOIT.glsl:209–273,357–365` already skips zero alpha after derivatives. Count how often positive alpha has exactly zero front transmittance. Test evaluating transmittance before lighting and skipping only zero-weight RGB work. Preserve gradients, helper and viewport guards, optical depth, glow and texture feedback. Measure extra register pressure. Keep keys and moments unchanged. |
| AO, 3.6 ms | Time the horizon loop and blur separately in `asrAmbientOcclusionC.glsl:139–179,225`. Count repeated depth texel and mip reads along each direction. Test reusing the last depth fetch while retaining each sample's position and weight. Compare full and reduced resolution with depth-aware reconstruction only if needed. Inspect thin gaps, faces and moving feet. |
| Early draw, 3.4 ms | Compare submitted triangles, visible pixels, retest entries, late recoveries and masked overdraw during a turn. Hold projected coverage fixed while changing triangles per face. If geometry dominates, test earlier rejection of fully occluded groups with the existing late recovery path. Check newly revealed avatars frame by frame. |
| Resolve, 2.7 ms, and OIT lighting | Use debug view 17 in `asrLights.glsl:241` to compare listed and reaching lights. Production already walks set bits at line 287. If many mask words are empty, test a per-tile summary of nonempty words. If many candidates miss, compare smaller tiles in `asrLightTilesC.glsl`. Include mask construction, memory and both consumers in the result. Preserve My Lights and eye masks. |
| Skinning, 1.4 + 0.85 ms | Count unique binding/LOD pairs and deformed vertices requested by camera and shadow passes through `asrSceneSkinDemand.glsl`. Separate necessary second levels from duplicate work. Verify total skin, cull and draw time together. |

## Acceptance and order

1. Establish matched OpenGL timings, protect optional selection and reproduce memory growth.
2. Validate the crowd fixture against viewer counters. Rank work by measured frame-time impact on each machine.
3. Test shadow detail, receiver rejection and copy savings independently. Re-profile after each accepted change. Move CPU, OIT, AO or draw work ahead whenever the measurements justify it.
4. Run paired Vulkan and Metal comparisons on the 3080 Ti and M4, plus the GT 1030 under tight memory. Separate validation runs from timing. Report frame-time distributions, memory, omitted views, screenshots, difference images and moving sequences. Include close-up crops so small defects cannot disappear in whole-frame averages.
5. Keep changes only when the viewer gains survive repeated runs at accepted quality. Repeat the OpenGL comparison after water and each remaining major feature. Publish the measured margin and remaining deficit with each result.

## Implementation handoff

### First comparison on the unchanged renderer

Use the standalone executable with these existing arguments. Preserve the output separately per device and run. Repeat each case without `--audit` for timing.

```text
asrenderer_test --avatar-sweep --audit
asrenderer_test --avatar-sweep --audit --shadow-chain
asrenderer_test --avatar-sweep --audit --shadow-chain --shadow-interval 0
```

The first pair isolates the synthetic chain layout. The third forces the cascade workload every frame. Verify the actual due masks. Keep the two residency sweeps separate. None of these commands reproduces Club B. The avatar path builds its own frame in `test/asrtestvram.cpp:155–163`. Wire the projector fixture into that path and assert the resulting local view count before attributing any change to projectors. The report at lines 191–204 prints only four cascades.

Collect the matched viewer baseline in parallel with this evidence. If it is unavailable, label standalone results provisional. Keep the allocation failure fix independent of FPS work. Add the representative fixture and counters before selecting an optimization.

### First shadow experiment if moving draws dominate

Measure the available saving before adding another binding. For a fixed pose and camera, record emitted moving triangles by view and the eligible generated geometry IDs with cluster counts. Count how many faces could use a cheaper level in each view and how often the same face also needs a finer level that frame. A candidate cluster count estimates opportunity only. Compare the actual alternate draw in the fixture, including its extra deformation, placement and memory costs.

The critical correctness issue is in `asrSceneCullC.glsl:833–842`. Today a nonzero twin choice suppresses the main caster for **every** view. Adding another twin without replacing this rule can silently remove near shadows. Implement the following contract for generated chains only.

1. Use the existing main/twin choice as the fallback for every eligible view. Compute candidates from the current fit and a conservative common animated bound. Keep the current bind pass for camera work. Resolve per-view shadow ownership after fit and before moving demand. If a separate dispatch writes choices for sibling instances, declare the write and subsequent read in `asrscenegraph.cpp`. Workgroups cannot synchronize through a workgroup barrier across a dispatch.
2. Reuse the eligibility checks at `asrSceneSkinC.glsl:221–249` for palette size, resident geometry, cluster reduction and measured triangle width. Keep the existing off-screen fallback. Never pick an unavailable level. If an extra binding cannot be allocated, assign its views back to the existing caster before calculating demand.
3. Give each participating binding a view mask. Before geometry-specific rejection, the union must equal all eligible due views and every pairwise intersection must be zero. Intersect the input set in `reachOf()` with that binding's mask. Remove the blanket main suppression only for bindings using this path. Preserve the original rule for all others.
4. Ensure the chosen geometry has a valid skinned destination and current bounds before reach reads it. Carry the same choice through `shadowReach`, bucket reservations, group expansion, deformation requests and draw. Do not overwrite camera LOD or share a writable deformed range between different levels. Retire extra bindings on replacement, removal and residency loss.

**Deterministic test.** Place one animated weighted face across a split with receivers in cascades 1 and 2 and a projector in view 4. Force all three due. With the fine caster assigned view 1 and a coarse caster assigned views 2 and 4, expect masks `0x02` and `0x14`. With view 2 no longer due, expect `0x02` and `0x10`. Deny coarse storage with all three due and expect fallback coverage `0x16`. These masks describe ownership before cluster rejection. Verify actual receiver shadows separately. Repeat with the avatar off camera, a missing chain, full detail, a projector reset and a teleport. Assert zero duplicate owners, missing owners, out-of-bounds writes and unexpected omitted views.

### How to decide what ships

For each change, run the unchanged code twice first to measure noise. Then alternate baseline and candidate at least three times each on the same recorded workload. Use identical warm-up and sample lengths covering multiple cascade 3 updates. Separate audit, image capture and validation from timing. Record the following in the results document under `doc`.

| Device and workload | Median / p95 frame ms | CPU work / wait ms | GPU elapsed ms | Changed passes ms | Peak / settled MB | Omitted views | Image and motion findings |
|---|---|---|---|---|---|---|---|
| OpenGL viewer | | | | | | | |
| New viewer baseline | | | | | | | |
| New viewer candidate | | | | | | | |

Keep an optimization when the paired frame-time improvement exceeds repeat-run variation and there is no unexplained regression in p95, memory, coverage or visible quality. If results overlap, lengthen the comparison. If a pass improves but the frame does not, identify the new limiting stage before retaining added complexity. Report stability fixes separately.

If shadow savings plateau, measure the remaining gap to OpenGL immediately. Use fixed camera and pose to compare lights off/on, AO off/on and the same crowd at two resolutions. These are diagnostic controls only. Route the next experiment to the largest recoverable cost. Never count disabled features, missing avatars or lost shadow views toward the FPS goal.

Related history in the [shadow study](ayanestorm-new-renderer-shadows.md) and [local lights implementation notes](ayanestorm-new-renderer-local-lights.md).
