# New renderer: crowd FPS handover (13 December 2026)

Goal: drastically raise FPS in crowded Second Life clubs in the new renderer (`indra/asrenderer`, Vulkan on Windows, Metal on Mac, shaders GLSL → SPIR-V → SPIRV-Cross → MSL) without a noticeable loss of visual quality. Read `AGENTS.md` first, then `doc/ayanestorm-new-renderer-shadows.md` and `doc/ayanestorm-new-renderer-local-lights.md` in full.

## Measurements

### Viewer, real clubs (3080 Ti, 1080p-class window)

The viewer writes pass timings to `%APPDATA%\AyaneStorm_x64\logs\AyaneStorm.log` every 20 s (`GPU ms ...` lines from `asrworld.cpp` `writeLog`).

Club A: 227 lights (69 projectors), about 95 avatars.
- 45 FPS at RenderShadowDetail 1, 25 FPS at 2 with up to 28 projector shadow maps.
- `shadow moving` took 20.5 ms, with 6.4 M moving shadow clusters.
- Since then, `ASRendererProjectorShadows` (default 4) caps the shadowed projectors, and projector receivers use a 4.5-texel reach.

Club B, after that cap: 1229 lights (232 projectors), 88 avatars, 24 FPS, GPU 38 ms.

| Pass | ms |
|---|---|
| shadow moving | 11.9 |
| macoit color | 4.2 |
| ambient occlusion | 3.6 |
| draw early | 3.4 |
| resolve | 2.7 |
| skin vertices | 1.4 |
| shadow moving cull | 1.2 |
| cull early | 1.2 |
| macoit keys | 0.9 |
| skin vertices shadow | 0.85 |
| shadow moving groups | 0.7 |

- The moving shadow clusters were 1.9 M: opaque 1.15 M, masked 260 k, masked two-sided 96 k, blended 400 k.
- 18 531 skinned faces, 9 934 of them with a shadow twin.

### `asrenderer_test --avatar-sweep --audit` (80 avatars, 16 mesh faces each)

- `shadow moving` takes 86 to 92 ms.
- Moving shadow triangles per frame: cascade 2 about 27 M, cascade 3 about 28 M, and 27 M drawn again into a further cascade.
- That is about 340 k triangles per avatar per cascade, at texels of about 2 cm (cascade 2) and about 10 cm (cascade 3).

## Findings

1. **One shadow LOD for all views.**
   - `shadowLod()` (`shaders/asrSceneSkinC.glsl`, around line 197) picks a skinned shadow twin's LOD from the finest cascade whose window holds the avatar.
   - Cascade 0's texels are about 1.5 mm on purpose: hair locks swaying in coarser texels made the edges jump.
   - So an avatar near the camera takes its finest LOD, and that same LOD is drawn into every coarser cascade and every projector map (`LOD per instance, the same for all views`: `selectLod()` in `asrSceneCullC.glsl`).
2. **Crowds are drawn twice.**
   - Moving casters go into every cascade whose receiver tiles they touch: `receiverViewsOf()` in `asrSceneCullC.glsl`, with marks from `asrShadowReceiversC.glsl`.
   - Tiles are 1/32 of a map, about 4 m in cascade 3, and a caster is tested by its bounding sphere.
   - Nearly every avatar in cascade 2's slice also lands in cascade 3.
3. **The crowd test does not build simplified shadow meshes.**
   - The viewer simplifies every rigged face of 512 or more triangles into copies of about 1/8 and 1/48 (`addShadowLods()` in `newview/asrworld.cpp`, around line 588).
   - These become `InstanceDesc::shadowGeometry`, and the twin draws from them (`bindTwin()` and `shadowChainOf()` in `asrscenestore.cpp`).
   - The test's numbers therefore overstate the viewer's. Make the test match the viewer before trusting any before/after.
4. **Local projector maps** (batch B, just written) are views 4 and up of the same shadow array.
   - Each one redraws the avatars it lights every frame, at the same single LOD as above.
   - Their texels are large: squares of 256 to 1024 texels over a 30 m frustum.
5. **Other big passes,** not yet studied for crowds:
   - Mac OIT colour: 4.2 ms. Blended hair, lashes and sheer clothing; the OIT design must be kept.
   - Ambient occlusion: 3.6 ms.
   - The main draw: 3.4 ms.

## Crash after two clubs (13 December 2026)

The renderer stopped with: `selection list does not fit in its memory budget: 1 MB asked, render targets 377/1921 MB, all 7913/7681 MB, textures 2275 MB`. The next launch fell back to OpenGL.

The log just before it (`asrworld.cpp` writeLog) said:
- `14153 meshes shown by 43319 objects ... rigged faces' shadow LODs since start, made 31428 ... geometry memory 4633 of 1063 MB, memory short`
- 1312 lights (263 projectors).

Two problems:
1. **Geometry runs far past its budget** (4.6 GB against 1.06 GB) and is not released. That includes the simplified shadow copies made for 31 428 rigged faces since start. Find what keeps it: meshes from the first club, shadow LOD copies, chunks not compacted. Geometry should shrink under pressure, as textures do (far ones first).
2. **A small optional allocation is fatal.** The selection outline list, 1 MB, goes through `failAndQuit` (`asrdevice*.cpp`, around line 872). Optional allocations should fail softly: no outline this frame, retry later, and log it.

## Directions

Proposed, not yet built. Measure each one.

1. **Per-view shadow detail.**
   - Give each skinned caster a *near* shadow LOD for cascades 0 to 1 and a *far* one for cascades 2 to 3 and projector maps. The far one is its coarsest simplified copy, or chosen by the texel of the views it actually lands in.
   - This may mean a second twin binding, skinned only at the coarse LOD, which is cheap.
   - Expected: most of the 11.9 ms.
2. **Draw each caster only where its shadow lands.**
   - Test the caster's projected footprint along the light (its box swept to the receivers' depth) against receiver tiles, rather than its sphere against coarse tiles.
   - Consider finer receiver tiles for the far cascades.
   - Expected: removes most of the "drawn again into a further cascade" triangles.
3. **Rates.**
   - Cascades already have per-cascade rates (`shadowCascadesDue()` in `asrscene.h`: cascades 0-1 every frame, cascade 2 at `ASRendererShadowInterval` × 1.5, cascade 3 once a second).
   - Check whether moving casters in cascades 2 and 3 and in projector maps really need redrawing every frame. The user's earlier rule: a moving avatar's own shadow must never lag it; distant ones may update at a lower rate.
4. **Measure the other passes in a crowd** (Mac OIT colour, ambient occlusion, the main draw) and find their crowd scaling.

## Rules for this work

These come from the user and are binding.

**Git and commits**
- Never run destructive git commands; never commit (the user commits).
- No AI authorship lines; no double quotes in commit messages.
- Suggest a short commit message at each good point.

**Quality and process**
- Never sacrifice visible quality without measuring and showing it.
- Never close or reject a finding by argument alone: design an `asrenderer_test` comparison first.
- No half measures and no interim versions: build the final form once.
- Remove anything that costs time without a proven gain.

**Backends and testing**
- Vulkan and Metal change in the same step.
- Build and run `asrenderer_test` yourself on Windows and on the Mac:
  - Windows: `cmake --build . --config Release --target asrenderer_test` in `E:/dev/AyaneStorm/Vulkan/build-asr`; the exe is `test/Release/asrenderer_test.exe`.
  - Mac: copy `indra/asrenderer` to `~/ayanestorm/vulkan/asrenderer/` with scp, build in `~/ayanestorm/vulkan/build-asr`, and run with `MTL_DEBUG_LAYER=1 MTL_SHADER_VALIDATION=1`.
  - Write only inside `~/ayanestorm/vulkan` on remote machines.
- Viewer builds are the user's. Avoid editing widely included headers when a `.cpp` or shader edit will do (`asrscene.h` changes force a long rebuild), and say when you must.

**Code conventions**
- LF line endings.
- New settings start with `AS`.
- Edits to `ll*` and `fs*` files go inside `AS:Chanayane` tags, with the original code kept commented.

**Hardware targets**
- Test machines: 3080 Ti 12 GB, Mac Mini M4 16 GB, GT 1030.
- Users have 4 to 12 GB of VRAM; events reach 150 avatars.
