# Renderer architecture review — frame submission, repeated work and attachment detail

13 December 2026 · chanayane@firestorm

Source review of ayanestorm-normal and the viewer log. No renderer changes or new benchmark results. Paths are relative to `indra/asrenderer`. This complements [major FPS opportunities](ayanestorm-native-renderer-major-fps-opportunities.md) and the [crowd performance handoff](ayanestorm-new-renderer-crowd-performance.md).

## What I would change first

Keep the independent presentation thread. Change what gets admitted to the renderer, how long it remains resident and how much GPU work a single visible face can trigger. A small rigged accessory can currently inherit avatar-sized LOD decisions, keep a fine mesh requested while off camera, reserve deformation storage and participate in several shadow views. Its texture has a separate, more restrictive policy.

Prioritize the following together with the existing selection allocation fix.

1. Make mesh requests and eviction use the same current demand. Invalidate attachment LOD decisions on crowd rank changes even with a stationary camera.
2. Stop replaying the entire allocated skin work range for every consumer. Bound residency transitions and scene-update work on the submission thread.
3. Reduce actual shadow submissions by view. In parallel with the geometry investigation, isolate the 6.32 ms opaque resolve using the same camera and light set. Retain the OpenGL comparison throughout.

## Which frame is slow?

At 23:28:04 UTC on 12 December, `AyaneStorm.log` reported a 35.89 ms GPU pass sum. This is a useful busy-scene sample. It cannot diagnose a separate 60 FPS session or establish an exact GPU critical path.

| Work | ms | First change to test |
|---|---:|---|
| Moving shadow draw | 11.73 | Per-view caster geometry, avoid coarse views drawing near detail |
| Moving cull, groups and shadow vertex work | 2.59 | Reduce reach and dispatch only admitted work |
| Opaque resolve | 6.32 | Separate attribute reconstruction, probes, local lights and material evaluation |
| Mac OIT, all passes | 4.38 | Skip hidden lighting and unused tangent work |
| AO | 3.51 | Separate the sampling loop from blur and compare depth fetch reuse |
| Early and late camera draws | 1.27 | Preserve visibility recovery while reducing input geometry |

These are individual pass sums. Halving the moving draw would save 5.86 ms in isolation. Even removing it entirely leaves about 24.16 ms, above 16.67 ms for 60 FPS. At 90 FPS all work must fit an 11.11 ms cadence. An empty renderer's throughput gives little information about either target.

The minute ending at 23:28:11 had 1,650 renderer frames and 1,277 new published states. The worst frame spent 40.96 ms waiting for GPU completion and 10.13 ms recording. The following minute's worst frame spent 322.22 ms waiting and 41.87 ms inside scene update. These are worst frames. They do not describe the average, and GPU wait must not be added to pass times as independent work.

The inspected saved settings have FSLimitFramerate disabled. RenderVSyncEnable defaults off. Vulkan can still select FIFO if other presentation modes are unavailable. Record the chosen mode in `asrdevicevulkan.cpp`, the effective limit from `../newview/asrviewer.cpp::publishFrame()`, focus status, presented rate, new state rate and GPU elapsed time. The 23:28:04 main loop includes 28.31 ms in the broad sleep/threads section. `../newview/llappviewer.cpp` includes background throttling there. Compare focused runs before attributing that interval to viewer computation.

## The earring test

### Mesh selection and retention

**Current behaviour.** Rigid attachments use their own scale. For rigged attachments the viewer marks the drawable rigged and uses the wearer's animated extents for LOD. See `../newview/asrworld.cpp` around 2128–2157 and `metresToNextLod()`. `skinnedGeometry()` already starts at the object's requested LOD or a loaded fallback. GPU `chooseLod()` can descend further. This protects outfits whose authored coarse levels are empty or broken. It also lets a 2 cm earring be judged like a 2 m avatar.

**Fix the scheduling gap.** `setAnimationPeriods()` assigns `skeleton.lodCap`. `../newview/llvovolume.cpp::calcLOD()` reads its scale through `avatarLodScale()`. The assignment itself does not enqueue a check. Other triggers include camera travel, object updates, global scale changes and a 10% change in wearer distance. A stationary crowd can change rank or memory pressure without those triggers. Compare old and new effective scale, enqueue the affected skeleton's users once through `scheduleLod()` and let the existing bounded queue drain. Derive the next crossing from the same effective factor used by calcLOD. Keep rank hysteresis to avoid repeated rebinding around a boundary. Test a stationary avatar beyond 10 m while other avatars arrive and leave. Verify the effective factor, chosen LOD and binding capacity actually change when a threshold is crossed.

**Fix off-camera renewal.** In `sweepObjects()` the frustum branch gates `visitTextures()` while `wantMeshLods()` runs outside it. The latter refreshes residency before its early return and requests levels 0 through wanted when needed. `meshLodNeeded()` can veto eviction using any live user's viewer LOD. Modifying the sweep alone leaves that veto intact.

Give each shape user a reason for its requested level and an expiry. Separate the minimum renderable fallback, current camera demand, near-turn prefetch, shadow-only demand, selection/picking and other explicit consumers. Aggregate the finest live requirement per shared shape. Use it for fetching, admitting late callbacks, binding and eviction. Preserve an immediate coarse fallback, camera-turn margin and off-screen casters. Retain the existing nextLod and askedLod bookkeeping until sparse arrivals and picking are supported. Avoid blindly requesting only the finest level because the current loader expects its chain.

**Replace wearer size selectively.** Start with rigidly weighted single-joint accessories. Compute a rest bound from used vertices, transform it by the current joint and include morph and scale margins. For multi-joint meshes union conservative per-joint bounds in a common space. Fall back to the wearer when bounds are uncertain. Keep a bound for the complete attachment or linked parts so individual material faces cannot vanish independently.

Use the actual render projection and viewport. A 2 cm object at 10 m in a 1080-pixel-high view with 60° vertical FOV spans about 1.9 pixels. At 0.5 m it spans 37 pixels. Change FOV without moving to verify zoom. Use projected simplification error for mesh choice. Require usable skin weights, material coverage, compatible joints, UV seams and preserved silhouettes. For broken coarse levels, test a generated camera LOD on a worker, shared per source mesh. The shadow simplifier's error limits do not establish camera quality. A generated level can save subsequent GPU work but still requires obtaining its source initially. A cold asset with no trustworthy bounds cannot be classified perfectly before download.

### Texture selection and the 4K question

`ASRWorld::avatarDetailDiscard()` already limits qualifying mipmapped attachment textures. `../newview/llviewertexture.cpp` consults it during desired-discard selection and upload. The longest-side limits in `asrtexturestreaming.h` are as follows for a sufficiently large texture with enough mips.

| Distance | Limit |
|---|---:|
| Below 0.5 m | 2048 |
| 0.5 to below 1 m | 1024 |
| 1 to below 2 m | 512 |
| 2 to below 4 m | 256 |
| 4 to below 8 m | 128 |
| 8 m and farther | 64 |

These are ceilings, not evidence that these exact mips were fetched. The test uses volume scale up to 0.25 m on every axis. For rigged attachments distance is to the nearest point of the wearer's box. A shared texture with a larger user, unsupported boost, terrain user or full-resolution override can escape the cap. A raw callback can also require finer data. `judgeTexture()` raises bootstrap priority using a wearer estimate bounded to 128² but applies it with max, so higher prior demand survives.

`shaders/asrSceneCommon.glsl::giveFeedback()` rotates across a 4×4 pattern. It takes the highest derivative-based request in a window. Shadow alpha demand can also contribute. At 23:28:04, 2,536 of 16,545 tracked textures were seen in the reported window. Reported demand included 62 at 4096 and 61 above it. These are estimated requirements across all users, not counts of 4K uploads. A tiny UV island can legitimately require a large atlas. A single extreme derivative also has disproportionate influence.

Add a diagnostic that follows a selected drawable and its shared texture slots from desired discard through fetch request, decoded dimensions, uploaded mip, resident bytes and retirement. Record camera, OIT, shadow and other demand separately with winning user and reason. Distinguish the raw decode from the GPU copy. For a first improvement compare the current maximum against repeated high-detail observations over a window, with immediate promotion for genuine close-ups and required alpha/bake data. Never postpone the first usable image. Test an isolated 4K earring, a shared atlas also on a jacket, a small UV island, a rigged earring with inflated scale, a bake and a rapid zoom. Require no lost material, delayed close-up or repeated decode/evict cycle.

## What is actually repeated on the GPU?

**Camera geometry.** Early visibility uses previous depth. Rejected work gets another chance against current depth. The late draw took 0.018 ms in the sample. Preserve this recovery. In audit mode check for duplicate accepted (view, instance, geometry, cluster) entries across early and late. Keep triangle duplicates across distinct views in separate counters. Verify identical visibility after a fast turn and an occluder moving away.

**Skinning.** `shaders/asrSceneSkinDemand.glsl::requestSkinAs()` uses a first-winner atomic. Normal frames do not deform a binding three times just because three phase names appear. But `SceneStore::skinThreads()` launches the same SkinBlocks range for early, late and shadow. `blockBinding()` and `skinVertex()` reject holes, unchosen bindings, the wrong consumer and excess capacity inside the shader. At 23:28:04 the range ended at 452,957 blocks. With all three phases dispatched, that is 1,358,871 workgroups of 64 lanes before rejection. This is launch coverage, not 87 million deformed vertices. Late skinning alone took 0.419 ms. Allocation compaction alone cannot eliminate these scans because 444,219 blocks were live.

Use the successful atomic transition to append a binding ID once per phase. Expand the winning IDs into contiguous spans of the selected LOD's vertex blocks. Generate indirect dispatch dimensions on the GPU, with bounded counts and portable two-dimensional indexing for large jobs. Use the same winner for all clusters sharing that binding. Preserve the audit path that deforms all chosen bindings early. Cover compute-to-indirect and compute-to-vertex dependencies on both backends. On overflow route the entire affected phase through the existing demand-filtered path, avoiding duplicate execution. Compare queue construction plus dispatch against the current path.

**Before visibility.** `skinCluster()` generates animated bounds before camera demand. `skinGroups()` reads child spheres twice to form the group bound. First reject bindings outside all relevant camera and shadow views using a conservative current-pose bound. Respect off-screen casters, moving seats, forced shadow resets and other consumers. Test packing multiple small groups into a workgroup. A single-pass box diagonal gives a looser sphere and can increase downstream work. Measure total accepted clusters and frame time. In the 35.89 ms sample these two passes took only 0.56 ms combined. The 61 ms stress case warrants a separate memory-pressure investigation.

**Shadows and transparency.** A generated shadow twin is separate geometry, and a single main object may legitimately cover several maps. Reduce geometry by view before allocating draw-list capacity. See the [projector audit](ayanestorm-new-renderer-projector-audit.md). Mac OIT replays blended geometry for keys, conditional tail and colour. Keep its ordering guarantee while avoiding per-layer work described in the [Mac OIT audit](ayanestorm-new-renderer-macoit-audit.md).

## Thread ownership I would use

Keep `RenderThread::run()` reading the latest state after pacing and sampling camera input late. The 373 frames without a new published state in the logged minute can still have changed input, predicted joints, uploads, UI or shadow deadlines. `predictJoint()` uses render time. A repeated state ID is insufficient to reuse an entire frame.

- **Viewer thread** owns mutable viewer objects and publishes camera, UI, two pose endpoints and generation-tagged resource changes. Keep removals and dependencies ordered. Coalesce only superseded updates to the same live generation.
- **Workers** prepare immutable mesh payloads, validated attachment bounds, simplification and packed staging data. Prioritize visible and newly focused assets. Never retain raw viewer pointers in asynchronous jobs. Discard obsolete results by generation.
- **Submission thread** owns GPU addresses, retirement, final camera selection and bounded commits. `SceneStore::update()` consumes ordered batches with a byte limit. Separate pose and transform delivery for already committed objects from bulk uploads. Cap CPU work as well as bytes, with resumable work between complete object revisions. Track oldest queued age and time to full detail so improved FPS cannot hide starvation.
- **Residency changes** currently call `setResident()` once per changed skeleton and scan every binding each time. Maintain a per-skeleton binding index covering mains and twins, or process all pending changes in one binding traversal. Preserve release after GPU completion. `allocateDeformed()` creates temporary vectors filled with the same ID for each block range. Compare direct filling of reserved staging spans. Budget peak overlap of old and new tables before waking discretionary users.
- **GPU** owns current-view visibility and phase-specific work lists. Reuse deformed data across frames only when effective predicted pose, morph, source LOD, binding space and destination generation all match. Keep camera-dependent lists separate. Avoid a synchronous feedback read or a second queue that merely waits on the first.

## Decision tests

Run a stationary crowd with changing pressure, rapid turn, zoom-only accessory close-up, occluder removal, moving projector, simultaneous outfit replacement and two-club teleport. Compare matched OpenGL, current native and candidate at identical viewport and settings on Vulkan and Metal. Record presented frame median/p95/p99, GPU elapsed, state age, CPU commit time, queued age, retained and peak bytes, selected LOD, actual mip, accepted triangles and deformation blocks. Compare fixed-pose captures and motion. Require no missing outfits, late shadows, texture churn or lost views. Separate cold arrival from settled performance.

For comparison with a high-FPS game, the useful quantities are visible and submitted triangles, animated vertices, transparent layers, overlapping lights, shadow views, internal resolution and real presented frames. Visual complexity alone cannot establish equal workloads. Track the native viewer's lead over OpenGL in milliseconds before and after each unfinished feature lands.
