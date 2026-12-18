# Mesh-shader visibility on Metal: handoff (18 Dec 2026)

## Resolved on M4, 18 Dec 2026

Large single-row indirect mesh draws lost geometry. Changing only the generated Metal shaders to use 1024 columns and multiple rows restored the crowd, ground and shadows. That diagnostic omitted incomplete rows. The earlier 1024 cap tested the separate LocalSizeId hang and could not rule out a grid issue. The precise failing dimension was not measured.

The shared GLSL now uses up to 4096 columns per draw. `asrMeshArgumentsC.glsl` rounds the row count up and saves the exact count in `GpuWorkCount::entries`. `asrSceneVisibilityMesh.glsl` computes `y * MESH_ROW + x` and rejects padding before reading camera or shadow lists. A zero count gives a 0 × 1 × 1 dispatch. The generated Metal helper sets both mesh sizes on thread zero, so the experimental barrier was removed.

Ran `--avatar-sweep --shadow-chain --crowd-near --screenshot FILE` twice on the M4 with the same standalone binary and `ASR_MESH_SHADERS=1` and `0`. Both PNGs matched byte for byte, including the original vertex reference (MD5 `0e38e7b59cc6d8cb3ff377aa5aaca013`). Both reported 355985 camera clusters and 332672 moving shadow clusters at the loaded crowd sample.

## Vulkan padding regression test

Keep `SetMeshOutputsEXT(0u, 0u)` before the padding return. A bare return worked on the M4 but produced horizontal streaks on the RTX 3080 Ti. Explicit zero outputs restored the Windows vertex reference byte for byte and brought the camera cluster count from 249265 back to 355985. The city validation run passed even with the streaks, so compare the crowd screenshots when changing this code.

## Original investigation before the fix

Branch `vulkan-mesh-clusters`. Step 1 (cluster format) is committed (83f41d48a1). Step 2 (mesh-shader draw) is uncommitted in the working tree. The tracker section "Crowd shadows" has the full log. This note is for finding why the Metal mesh path draws almost nothing in the avatar crowd view.

## What step 2 does

- Each cluster stores a byte per corner into its own vertex list of at most 64 vertices, then the list's length, then the list (`buildGeometry()` in `asrscene.cpp`; readers in `asrSceneCommon.glsl`: `clusterLocal()`, `clusterListed()`, `clusterVertexCount()`, `clusterVertex()`).
- `shaders/asrSceneVisibilityMesh.glsl` replaces `asrSceneVisibilityVertex.glsl` where the GPU has mesh shaders: one 64-thread workgroup per list entry. Thread i < listed count transforms vertex i once. Thread t < triangles writes triangle t's local corners (`.xzy` when `INSTANCE_FLIPPED`). Camera: per-primitive `vary_visibility = (entry << 6) | t`. Shadow: per-primitive `gl_Layer`, per-vertex clip distances. Masked: per-vertex `vary_uv`, `vary_texture`, `vary_alpha` (and `vary_layer` for shadow).
- CMake builds four mesh variants from that file (`asrSceneVisibilityM`, `asrSceneMaskedM` with MASKED, `asrShadowM` with SHADOW, `asrShadowMaskedM` with both) and two camera fragment variants with `-DMESH` (`asrSceneVisibilityMeshF`, `asrSceneMaskedMeshF`, which read `vary_visibility` as `perprimitiveEXT`). Shadow fragments are unchanged.
- Mesh draws take `{x, y, z}`. `asrMeshArgumentsC.glsl` (one workgroup) copies each list's `instanceCount` into `GpuSceneCounts::meshDraws[4][SCENE_LISTS]` as `{count, 1, 1}` before the camera and shadow draws. The late camera lists start at `late[list].firstInstance`. The draw pushes phase 1 for late, 0 for early, and the mesh shader adds that start itself.
- Vulkan: `VK_EXT_mesh_shader`, `maintenance4`, `scenePushStages()` includes the mesh stage, `prepareMeshDraws()` with barriers to the mesh stage, `drawList()`. Metal: `createMeshPipeline()`, `prepareMeshDraws()`, `drawList()` with `drawMeshThreadgroupsWithIndirectBuffer` (object threadgroup 1x1x1, mesh threadgroup 64), and `drawStages()`, whose fence waits cover Vertex, Object and Mesh.
- `ASR_MESH_SHADERS=0` forces the vertex path on both backends, in the same binary.

## Measured

- Windows (3080 Ti), crowd sweep `--avatar-sweep --shadow-chain --shadow-lod-texels 8 --shadow-interval 66`, same binary alternated: mesh off 110.1-111.6 fps, on 147.0-148.7 fps. GPU time 8.83-9.00 -> 6.64-6.73 ms. `--scene --validate` gave 0 errors. The `--crowd-near` screenshot is byte-identical with mesh on and off.
- Mac (M4), first build: GPU hang in the encoders 'draw early' and 'shadow draw'. Cause, confirmed in the generated MSL: `gl_WorkGroupSize = uint3(0,0,0)`. glslang emits `LocalSizeId`, which SPIRV-Cross read as 0, so `spvThreadCount` was 0 and the output loops never ended. Fixed in `tools/asrspirv2msl.cpp`, which restates it as `LocalSize`. The generated code now has 64. The mesh stage also gets the same Metal buffer slots as vertex (push at `buffer(8)`).
- Mac after that fix: selftest passes. `--scene --validate` gives 0 validation errors and the city image looks right with mesh on.
- **Open bug:** `--avatar-sweep --shadow-chain --crowd-near --screenshot` with mesh on draws almost nothing. There is no ground, avatars show only as small far fragments, and there are no avatar shadows. Mesh off is correct. 782206 pixels differ (max 223), and the result was identical over four rebuilds with different changes, so it is deterministic. Images are `shots/mesh_on.png` and `shots/mesh_off.png` in `~/ayanestorm/vulkan` on the Mac.
- `MTL_SHADER_VALIDATION=1 MTL_DEBUG_LAYER=1` on that crowd run reported no invalid loads.

## Tried, no change to the bad image

- Capping each list's mesh threadgroups at 1024. This was tried before the LocalSize fix, so it tested only the hang, and it still hung.
- `barrier()` before `SetMeshOutputsEXT`, because the generated MSL zeroes `spvMeshSizes.y` on thread 0 without a barrier before the threads set it. It is still in the shader. Keep or drop it after the fix.
- `maxTotalThreadsPerMeshThreadgroup = 64` on the descriptor. The pipeline reports at least 64.
- Restoring `mScenePush.phase` after the camera draw.

## Checked, looks right (read, not proven by test)

- `beginCompute()` waits `mSceneFence`, so the converter runs after the culls.
- The generated mesh body (`build-asr/shaders/asrSceneVisibilityM.metal`) matches the GLSL: entry, cluster, instance, vertex writes, triangle writes, then the SPIRV-Cross copy loops with `set_vertex`, `set_index`, `set_primitive`. Y is flipped as on the vertex path.
- The masked mesh output and the masked fragment input match by `user(locn0..3)`. `vary_visibility` is per-primitive. `vary_alpha` is `flat` only on the fragment side, and its value is the same at every vertex.
- Residency is a queue-wide `MTLResidencySet`, so it covers the mesh stage.

## Inferred, not tested

What the working city has and the failing crowd view lacks: skinned (deformed) clusters, whose positions are written this frame by the skin passes; the ground's kind (masked or double-sided, unknown); avatar shadows; probes. The likely next test is to choose the path per kind, with mesh for some kinds and vertex for others, or per skinned/static. The kind or cluster type that goes missing points at the cause. Also worth checking: whether Metal mesh draws see the skin passes' writes (fences or encoder order for `skin vertices` and `skin vertices late` against `draw early` and `draw late`), and whether the late phase's `firstInstance` read is right on Metal.

## How to run

- Mac: sync with `scp -q -r ./* ayane@192.168.1.76:/Users/ayane/ayanestorm/vulkan/asrenderer/` from `indra/asrenderer`. Build in `~/ayanestorm/vulkan/build-asr` with `/Applications/CMake.app/Contents/bin/cmake --build . --target asrenderer_test`. Run from `~/ayanestorm/vulkan` as `build-asr/test/asrenderer_test ...`.
- Windows: build in `E:\dev\AyaneStorm\Vulkan\build-asr`, then run `test/Release/asrenderer_test.exe ...`.
