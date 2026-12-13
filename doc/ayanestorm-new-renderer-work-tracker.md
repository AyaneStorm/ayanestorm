# New renderer: work tracker (from 13 December 2026)

One list of what is done and what is open across the December audit and handover docs. Update it with every change. Source docs keep the reasoning; this keeps the state.

Sources: [crowd FPS handover](ayanestorm-new-renderer-crowd-fps-handover.md) (H), [crowd performance](ayanestorm-new-renderer-crowd-performance.md) (C), [PBR](ayanestorm-new-renderer-pbr-correctness-and-cost.md) (P), [projector](ayanestorm-new-renderer-projector-audit.md) (J), [Mac OIT](ayanestorm-new-renderer-macoit-audit.md) (M), [work and residency](ayanestorm-new-renderer-work-and-residency.md) (W).

## In progress

- W2 skinning work lists (uncommitted, tested): the winning claim in `requestSkinAs()` lists its chosen LOD's vertex blocks per phase (`push.skinWork`, three runs of `blockEnd` words, cannot overflow); skin vertex passes dispatch indirectly from `GpuSceneCounts::skinWork`; audit mode keeps the full-range dispatch. Header edit: asrscene.h (long viewer rebuild). Windows: looking aside 507 -> 1020 fps, crowd baseline GPU 10.91 -> 10.05 ms, street image identical, selftest same as HEAD. Mac: validation clean, fps unchanged or better, but the pass timer shows `skin vertices late` 1.3 -> 19-28 ms in the crowd with no frame-rate loss: likely the indirect dispatch's wait counted in that pass; open, confirm with a Metal capture.
- W1a (uncommitted, viewer build pending): a skeleton's `lodCap` change re-checks its users' LODs (resets `lodDistance`), at most once a second per skeleton.
- W1b off-camera mesh demand (uncommitted, viewer build pending; trade-off agreed 13 Dec): worn objects out of the frustum for over 10 s (`OFF_VIEW_MESH_SECONDS`) want only their coarsest LOD in `wantMeshLods()`, and `meshLodNeeded()` no longer vetoes eviction for them; turning back reloads (eviction already lowers `askedLod`). Unworn objects unchanged: buildings behind the camera cast shadows into view. Viewer check: crowd geometry memory with the camera turned away > 10 s, and the reload after turning back.
- W3 attachment LOD from the attachment's own bounds (not started): rigid single-joint first, wearer as fallback.
- W1c residency changes in one binding pass; `allocateDeformed()` temporaries (not started).

## Done

| Item | Commit | Tested | Viewer check |
|---|---|---|---|
| C/H selection list refused by budget pauses outlines (`--deny-selection`) | 0e342b0979 | both | pending |
| Metal pass timing 0 for empty pass | 229b7a7052 | Mac | — |
| Linear capture tool `--capture-linear` (needs `--screenshot`) | 42688014cf | both | — |
| P3+P4 / J PBR local lights via one OpenGL-matched response | e14eb5ff58 | both | pending (projector PBR ~1.75x brighter) |
| J rectangular projector shadows on both axes | 805202a36e | both | pending |
| M colour pass skips hidden layers, fullbright skip, tangent gating, tail early reject, explicit base gradients | 801858cbd3 | both, images | pending: Mac OIT colour/tail ms in the GPU report |

## Open

**Crowd shadows (H, C) — the largest cost (~11.7 ms moving shadow draw)**
- H1 per-view shadow detail: near LOD for cascades 0-1, coarse for 2-3 and projector maps.
- H2 draw each caster only where its shadow lands (projected footprint against receiver tiles).
- H3 rates for moving casters in cascades 2-3 and projector maps (own shadow never lags).
- H crowd test must build simplified shadow meshes like the viewer before any before/after.
- H geometry far over budget (4.6 GB vs 1.06 GB) and not released: find what keeps it, shrink under pressure.
- C matched OpenGL vs new viewer measurements (user), main-loop timing split, memory growth A/B/A, Club B fixture, per-view skinned shadow LOD, OIT/AO/early draw/resolve items.

**Other passes**
- W opaque resolve 6.32 ms: split attribute reconstruction, probes, local lights, material.
- W/H AO 3.5 ms: sampling loop vs blur, depth fetch reuse.
- M section 2 tile tail bit / cluster filtering (only if the tail grows); shared skin normal+tangent loop; section 3 compositing reference test; section 4 memory.
- P steps 1-2 decode/hoist once per pixel; step 5 probe sampling cost; timing of skipped lookups; probes storing metallic/roughness (parked).
- J candidate culling by projected frustum in asrLightTilesC; shadow-map ranking by coverage; per-projector avatar draw counts; dirty-only shadow store; rect fix full-mask reference; per-axis normal offset in asrShadow.glsl.

**Residency and threads (W)**
- Off-camera texture/mesh demand reasons and expiry per shape user.
- Texture trace diagnostic (desired discard → upload → retirement); 4K demand smoothing.
- Submission thread: byte and CPU caps on SceneStore::update(), queued-age tracking.
- `allocateDeformed()` temporary vectors.

**Known bugs**
- Data race on `sLocals` at asrShadowReceiversC.glsl:92 (GPU-AV, Vulkan).
- `--capture-linear` gave 0x0 on `--street` and `--closeup-hair-blended` (13 Dec).
- `--selftest` fails at HEAD (Mac binary, 13 Dec): 'the pool never takes more than every list in every cascade' and 'a window of small needs shrinks the pool to them' (asrtestmain.cpp:3151, 3156).
- Test `render rate holds during the stall` fails on Windows in `--street` / hair close-up runs (seen before and after the Mac OIT change).
