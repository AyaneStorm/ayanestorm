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
- H1 per-view shadow detail (uncommitted, tested Windows + Mac, viewer build pending): `shadowLod()` gives the twin the LOD of the first cascade that admits a coarser one; `reachOf()` splits the views (`twinViews()`): the twin casts where its mean triangle width is within the threshold of that view's texel (cascades and projector maps alike), the main binding into the finer ones. Off screen the twin keeps every view. No new binding or field. Defaults, `--avatar-sweep --shadow-chain`, two runs each: Windows 97.4–98.0 -> 106.7–107.9 fps, shadow moving 2.35 -> 0.88 ms, cascades 2-3 peaks ~27 M -> ~10 M; Mac 9.6–10.0 -> 13.2–13.6 fps. Image vs baseline: 855 pixels differ, max 39/255. New `--crowd-near` (camera inside the crowd, near cascades in use): cascades 0-2 counts equal to `--shadow-main-only` and screenshot byte-identical on both GPUs; cascade 3 7.8–14 M -> 0.3–0.6 M. GPU-AV clean on the sweep. Open: a viewer look at near avatars' shadows.
- H2 draw each caster only where its shadow lands: largely in place since 0b52b43f7e (`receiverViewsOf()` per instance, group and cluster; an ortho map's footprint is the caster's own map position, so a swept box adds nothing). After H1, 14 Dec: repeat draws into a further cascade 1.17 M near the camera (~3.5% of moving triangles), 0 in the default sweep. Remaining cost found instead: cascade 3 draws ~10 M crowd triangles once a second; slowest crowd frame Windows 13–19 ms (avg 9.3), Mac 108–110 ms (avg ~74). Confirmed with `--shadow-interval 0` (every cascade each frame): Windows 14.1 ms, Mac ~93 ms, matching the slowest frames. Cascade 3 due redraws all four (`shadowCascadesDue()`, static LOD rule). Spreading it needs a second cascade 3 map (16–64 MB) for a ~5 ms hitch once a second on Windows: deferred (no cost without clear gain). The Mac's ~74 ms base frame is the larger problem: Metal pass list shows groups late 17.5, draw early 13.8, skin vertices late 12.4, shadow moving 8.2, probes 7.5 ms (Windows: <0.3, 5.1, 0.004, 0.46, <0.3), but overlapping encoders make these unreliable. Removal tests (new `ASR_SKIP_PASSES` env in asrframegraph.cpp), Mac sweep: none 13.3 fps; probes, groups late, skin vertices late 13.2–13.3 (cost nothing: timer overlap, closes W2's question); shadow moving 17.6; draw early 84.7. The Mac limiter is the camera draw of ~43 M triangles (671 k clusters, SL-like rigged meshes with no usable coarser LOD); the M4 draws ~0.7 G triangles/s, the 3080 Ti ~8.6. H1 at viewer values (`--avatar-sweep --shadow-chain --shadow-lod-texels 8 --shadow-interval 66`, two runs each, 14 Dec): Windows baseline 110.7–111.5, back on crowd 111.5–112.7 fps, shadow moving 0.12–0.13 ms; Mac baseline 15.2, back on crowd 16.4–16.8 fps, shadow moving 3.2 ms, slowest return frame ~88 ms. Shadows are no longer the limiter at viewer values on either GPU. Next (see the [performance comparison](ayanestorm-native-renderer-performance-comparison-2026-12-14.md) sections 5 and 10): prototype indexed drawing on opaque shadow depth, then the camera. Alternatives: picture budget (quality mode), simplified camera LOD for distant avatars (changes the image).
- H camera draw: design written 14 Dec in [crowd camera LOD](ayanestorm-new-renderer-crowd-camera-lod.md) (simplified meshes chosen by projected triangle width, pixel threshold driven by a triangle budget, both backends). Built and tested in asrenderer_test (uncommitted): Windows 110 -> 157–160 fps at P = 1; Mac 16.5 -> 23.5 at P = 1, 30 at target 30, 51–56 at target 60. Open: GPU-AV / Metal validation runs, viewer build (UV-preserving simplification, settings), viewer look at masked faces.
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
- Mac crowd shadows are vertex-bound. At default resolution, raising the diagnostic threshold from 2 to 32 texels took the M4 from 7.9–8.0 to 16.5 fps and Windows from 97–98 to 113 fps. The reverted six-plane test assigned more avatars to near windows where no twin qualified. Zero audit snapshots can occur between cascade updates. The no-twin control on both GPUs showed 150.2 MiB extra table capacity for idle twins and no measurable FPS penalty. Proceed to H1 per-view ownership. The aggressive threshold changes the image. See [crowd shadow measurements](ayanestorm-new-renderer-crowd-shadow-handoff.md).
- Fixed 14 Dec (uncommitted, Mac tested): Metal pass timer read stale samples when the GPU skipped an encoder (indirect dispatch of no groups: Mac OIT resolve 4342 ms on an opaque frame; likely also W2's `skin vertices late` question). Samples older than the frame's recording are now ignored. Overlapping Apple GPU encoders still make the pass sum exceed the frame time.
- Fixed 13 Dec (uncommitted, tested Windows + Mac): `sLocals` race (one writer); self-test pool checks were stale since projector shadows (ceiling is every shadow view; the spike's own window keeps it); `--capture-linear` 0x0 was runs without `--scene` (street and close-ups only modify the scene; the test now says so); stall test compared a walking camera's average with one frozen view (camera now held from the normal measurement through the stall).
