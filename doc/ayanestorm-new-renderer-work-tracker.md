# New renderer: work tracker (from 13 December 2026)

One list of what is done and what is open across the December audit and handover docs. Update it with every change. Source docs keep the reasoning; this keeps the state.

Sources: [crowd FPS handover](ayanestorm-new-renderer-crowd-fps-handover.md) (H), [crowd performance](ayanestorm-new-renderer-crowd-performance.md) (C), [PBR](ayanestorm-new-renderer-pbr-correctness-and-cost.md) (P), [projector](ayanestorm-new-renderer-projector-audit.md) (J), [Mac OIT](ayanestorm-new-renderer-macoit-audit.md) (M), [work and residency](ayanestorm-new-renderer-work-and-residency.md) (W).

## In progress

- W2 skinning work lists (committed 767e87c050, viewer build pending; Mac timer question open): the winning claim in `requestSkinAs()` lists its chosen LOD's vertex blocks per phase (`push.skinWork`, three runs of `blockEnd` words, cannot overflow); skin vertex passes dispatch indirectly from `GpuSceneCounts::skinWork`; audit mode keeps the full-range dispatch. Header edit: asrscene.h (long viewer rebuild). Windows: looking aside 507 -> 1020 fps, crowd baseline GPU 10.91 -> 10.05 ms, street image identical, selftest same as HEAD. Mac: validation clean, fps unchanged or better, but the pass timer shows `skin vertices late` 1.3 -> 19-28 ms in the crowd with no frame-rate loss: likely the indirect dispatch's wait counted in that pass; open, confirm with a Metal capture.
- W1a (committed 767e87c050, viewer build pending): a skeleton's `lodCap` change re-checks its users' LODs (resets `lodDistance`), at most once a second per skeleton.
- W1b off-camera mesh demand (committed 470a58c1c6, viewer build pending; trade-off agreed 13 Dec): worn objects out of the frustum for over 10 s (`OFF_VIEW_MESH_SECONDS`) want only their coarsest LOD in `wantMeshLods()`, and `meshLodNeeded()` no longer vetoes eviction for them; turning back reloads (eviction already lowers `askedLod`). Unworn objects unchanged: buildings behind the camera cast shadows into view. Viewer check: crowd geometry memory with the camera turned away > 10 s, and the reload after turning back.
- W3 attachment LOD from the attachment's own bounds: already in place (rigid attachments use their own centre and size in asrworld.cpp; rigged ones use the wearer's extents). No change needed.
- W1c residency changes in one binding pass, and `allocateDeformed()` / `releaseDeformed()` temporaries (uncommitted, tested Windows + Mac): `setResident()` only flips the skeleton, `applyResidency()` follows every change in one pass over the bindings (a skinned binding is parked exactly when its skeleton is); block tables written by `fillTable()` with no temporary vectors. Header edit: asrscenestore.h (renderer library only). Crowd GPU 10.09 ms, unchanged; self-test covers 1 and 65 parked skeletons.

## Done

- Fixes: system eyes (0ab669101c), glow in Mac OIT (2617ec5420).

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

**Known bugs**
- Mac `--avatar-sweep --shadow-chain`: 7.9-14 fps; command buffer GPU time 117-182 ms per crowd frame (3.6 ms looking aside); Windows 10.1 ms. Same at HEAD 2617ec5420. Limiter found 14 Dec: vertex work. Stage samples on heavy frames: shadow moving up to 125 ms (vertex 123, fragment 2), draw early up to 43 ms (vertex 42); no partial renders, tile load/store not the cause. `--audit` on Windows: 26.5 M moving shadow triangles, all in cascade 2, with `--shadow-chain` on (~175 k per avatar). The 3080 Ti absorbs it, the M4 cannot. Why: `shadowLod()` sizes the twin by the first cascade whose window (side-to-side only) holds the avatar; the near cascades pass that test, so their small texels keep it fine, while the cull draws everything into cascade 2. Tried 14 Dec, reverted: `shadowLod()` by the cull's six-plane test. Twins then took coarse levels (images unchanged), but it was slower: Windows 98 -> 89-93 fps (shadow moving 1.3 -> 2.0 ms), Mac baseline 7.9 -> 6.5 fps. The twin path (own skinning, placement) costs more than the triangles it saves here. `--audit` does not count twin draws (shows 0 when twins cast; shadows are there). Open: cost of the twin path itself before any LOD change; fix the audit count; then H1 per-view ownership.
- Fixed 14 Dec (uncommitted, Mac tested): Metal pass timer read stale samples when the GPU skipped an encoder (indirect dispatch of no groups: Mac OIT resolve 4342 ms on an opaque frame; likely also W2's `skin vertices late` question). Samples older than the frame's recording are now ignored. Overlapping Apple GPU encoders still make the pass sum exceed the frame time.
- Fixed 13 Dec (uncommitted, tested Windows + Mac): `sLocals` race (one writer); self-test pool checks were stale since projector shadows (ceiling is every shadow view; the spike's own window keeps it); `--capture-linear` 0x0 was runs without `--scene` (street and close-ups only modify the scene; the test now says so); stall test compared a walking camera's average with one frozen view (camera now held from the normal measurement through the stall).
