# New renderer: local lights (P4 step 3)

Status: design agreed 12 December 2026. **Batch A written 12 December 2026**: library tested in `asrenderer_test --light-crowd 400` on Vulkan (3080 Ti: light tiles 0.01 ms, resolve 0.15 to 0.38 ms) and Metal (M4: resolve 1.55 ms), 0 validation errors; viewer side (world lights, My Lights, LLVOVolume backend removed) unbuilt.

Written: `asrlights.h/.cpp` (selection, depth sort, 64 depth bins on the CPU), `asrLightTilesC.glsl` (a bit per light for each 32-pixel tile), `asrLights.glsl` (OpenGL's legacy point and projector formulas, eye mask), called from `shadeLegacy()` (resolve, Mac OIT) and `lightSurface()` (terrain); `SceneQueue::setLights()`, `GpuSceneView::lights`, `SkyInput::lightCount` (RenderLocalLightCount); `sendLights()` in `asrworld.cpp` each frame. Open in batch A: probe relighting (OpenGL's `light_scale` in captures); a projector image only lights use gets no size feedback yet; classic mode's 0.9 waits for step 2's RenderDisableVintageMode decision; `RenderShaderLightingMaxLevel` not read. Plan: [P4 plan, step 3](ayanestorm-new-renderer-p4-plan.md#3-local-lights). Shadows: [shadow study, projectors and point lights](ayanestorm-new-renderer-shadows.md#projectors-and-point-lights).

## Batches (user, 12 December 2026)

- **Batch A:** lights without shadows. Viewer to scene, light lists, shading in every consumer, My Lights included from the start.
- **Batch B:** the shared local shadow atlas, projectors first (LL's 2 are the minimum on every tier), then point lights, with the cascades' static-plus-moving cache. It adds a shadow term to the batch A function; nothing in batch A is replaced.

Until batch B, local lights shine through walls in the viewer.

### Batch B plan (agreed 12 December 2026)

- Local maps are shadow views 4 to 31 of the existing view array: same cull, LOD, static-plus-moving cache and alpha casters as the cascades.
- They draw into one separate atlas, 4096² D16 (32 MB; 2048² under `SHADOW_LOW_TIER_BUDGET`), each view in its own rectangle sized by the light's size on screen, kept there by clip distances (Vulkan and Metal).
- Projectors first: one perspective view each. Then point lights: 6 cube-face views, a face drawn only when it sees something on screen.
- `asr_shadow_local()` multiplies batch A's light term, in the resolve and Mac OIT. Selection reuses batch A's order; LL's 2 projectors always kept.
- Tests: projectors and point lights behind walls in `asrenderer_test`, Vulkan and Metal, timed, validation clean.

**Projectors written and tested, 12 December 2026** (viewer build pending; point lights next):
- The atlas is 4 more layers of the cascades' depth array (`SHADOW_LOCAL_LAYERS`, same 32 MB as one 4096² texture), so the one shadow draw sends each cluster to its view's layer as before. Squares of 1, 2 or 4 eighths of a layer (`SHADOW_LOCAL_CELLS`), sized by the light's size on screen, kept from frame to frame by `LightShadowAtlas` (`asrlights.cpp`, keyed by `LightDesc::id`, the object's local id in the viewer); a moved, resized or renumbered light is drawn whole (`LIGHT_SHADOW_RESET`).
- `GpuShadowViews::count` stays the cascades'; `localCount` counts the local views (from `SHADOW_CASCADES`), and every view loop walks `shadowViewSet()`. `shadowViewPoint()` projects into any view (perspective: texel size grows with distance), so tiles, dirty marks, receivers and the reach bound work unchanged.
- A local view is reversed depth near / distance from a near plane 1 cm past the projector's face; the draw clips to the frustum and that plane (`gl_ClipDistance`, Vulkan `shaderClipDistance`) and moves the vertex into its square. `asr_shadow_local()`: normal and light offsets of a texel, a 3 by 3 texel box from 4 gathers. Shadowed as `spotLightF.glsl`: direct, highlight and reflection, not the ambiance.
- From RenderShadowDetail 2, as OpenGL. Local views are due every frame; the shift pass leaves a square alone when it has no dirty tile and had no moving caster (`movingViews`); the receivers pass tests only the frustums its 16 by 16 group's box reaches. The pool counts every view's demand (`asrcullstats.cpp` counted only the cascades, so it never grew: 2014 frames with views left out).
- Test: `asrenderer_test --scene --contact-test --sun-elevation -10 --shadow-detail 2 --projector 0.3 -1.5 203.1 --camera 1.5 -4.5 202.0 0 0.3 200.3` (a sphere, a slab and a moving sphere, `addProjectorChecks()`): shadows at detail 2, none at 1, same on Vulkan and Metal, validation clean. 28 maps (`--light-crowd 400 --camera -26.6 -40 70 -26.6 31.8 10`), against detail 1: 3080 Ti receivers +0.02, shift +0.07, store +0.19 ms; M4 receivers +0.19, shift +0.51 ms. Still cached: 0 static entries redrawn with a still camera.
- Open: the store copies every square each frame (the CPU cannot see which were drawn); the shift copies a whole square where moving casters touched a corner; a moving camera redraws squares as LODs change and sizes step; point lights.

## Batch A

### 1. Lights in the scene

- **One light record** per light: position, linear colour × intensity, radius, falloff; a projector adds its direction (rotation), texture, field of view, focus and ambiance. Layout in `asrscene.h` beside the instance records, with its own scene queue entries (add, change, remove), so moving lights follow their object without a full upload.
- **World lights** come from `asrworld.cpp` for light-emitting volumes (`LLVOVolume` light parameters), read where the instance is built and on its light parameter change.
- **My Lights are first-class lights (user, 12 December 2026).** The rig (`ASLightRig`) submits its enabled lights directly, positions from the avatar joints every frame, with no `LLVOVolume`. **The LLVOVolume backend is removed (user, 12 December 2026)**, in OpenGL too: the Shader backend is My Lights' only path, the floater's Backend combo goes, and saved presets and autosave load unchanged (the backend setting is ignored). Done with batch A's viewer work. What My Lights need from the start:
  - **Reserved first:** the `RenderLocalLightCount` cap and every per-cell limit take My Lights before world lights, so they are never dropped in a crowded place.
  - **Every surface kind:** opaque, Mac OIT (alpha hair, lashes, sheer clothing), probe relighting where applicable; the same function, so no surface sees them darker (the OpenGL forward-slot bug cannot exist).
  - **No eye highlights** (`ASLightRigNoEyeSpecular`, `ASLightRigEyeMaskRadius`): a per-light flag; the eye joints' spheres go with the frame's light data, and the light function multiplies the specular of flagged lights by the same mask (0 inside, smooth from 75% to 100% of the radius). On every surface kind, cornea shells in Mac OIT included, which OpenGL could not do.
  - **Beacon** keeps reading the rig's computed positions.
  - Live edits (colour, radius, falloff, enable) go through the same queue as world light changes.
- **Selection:** `RenderLocalLightCount` caps the lights sent each frame: My Lights, then world lights by importance (brightness × size on screen, nearest first), as the shadow study's selection, so batch B reuses it.

### 2. Light lists

- A compute pass sorts the frame's lights into cells of each view, once per frame per view (each snapshot tile view has its own lists).
- The cells are the froxel grid step 5's volumetrics will use: screen tiles × exponential depth slices, built in that final form now.
- Per cell: a count and indices into one list; sizes from the VRAM budget tier, with a low tier.

### 3. Shading

- **`asr_local_lights()`**, one function in a shared include, read by the opaque resolve, Mac OIT and probe relighting. Water and volumetrics read it when they are built.
- **Formulas follow OpenGL line for line** for legacy materials: the point and projector light shaders (`class3/deferred/pointLightF.glsl`, `multiPointLightF.glsl`, `spotLightF.glsl`) and the forward attenuation for transparency, read in full before writing. Projector texture, focus (texture mip blur) and ambiance as OpenGL's. Then the material functions step 2 uses.
- `RenderShaderLightingMaxLevel` and `RenderLocalLightCount` honoured live; the preferences table updated when done.

### OpenGL's formulas (read 12 December 2026)

Inputs (`pipeline.cpp` 10140–10330, `llvovolume.cpp` 3512, 3643):
- colour: `getLightLinearColor()` = linear colour × intensity (its alpha), times `light_scale` (1, except probe captures: `mReflectionMapManager.mLightScale`).
- size: radius × 1.5. Falloff: `getFalloff() × DEFERRED_LIGHT_FALLOFF`.
- `calcLegacyDistanceAttenuation(d, f)` (`deferredUtil.glsl:95`), d = distance / size: `a = 1 - clamp((d + f) / (1 + f), 0, 1); return 2 a²`.
- Output × 0.9 in classic mode (`classic_mode`).

Point, legacy (`multiPointLightF.glsl:160–200`): with sRGB albedo and specular made linear, inside d ≤ 1 and nl > 0: `light × nl × atten × diffuse`; with specular (glossiness > 0) add `min(nl·6, 1) × atten × fres × lightFunc(nh, gloss) × gt / (nh·nl) × light × spec`. This is `legacyHighlight()` already, without its 1/π (its sun is our irradiance over π).

Point, PBR: `atten × light × 3.25 × clamp(nl × (diff + spec), 0, 10)` with `pbrPunctual()`.

Projector (`spotLightF.glsl`, `deferredUtil.glsl:138–273`): clipped past size and behind the projection plane (`proj_mat`); `l_dist = -dot(lv, proj_n)`. Diffuse colour = colour × texture(uv, lod) rgb × a, lod = clamp((l_dist - focus) / range, 0, 1) × proj_lod, with the texture's sRGB made linear. Legacy: `dlit × nl × atten × diffuse`, plus ambiance `diffuse × amb × max(dot(-l, n), 0)`, where amb_da = ((nl·0.5 + 0.5) × ambiance if nl > 0) + ambiance + (nl²·0.5 + 0.5) × ambiance, × atten, at most 1 - lit, × colour × ambient texture rgb × a (at `proj_lod`). Specular as the point's, its result clamped to 1, and an environment term for envIntensity that reflects onto the projector plane (`texture2DLodSpecular` with its edge fade). PBR: the diffuse term × 3.25 through `pbrPunctual()`, and the ambiance × 3.25 the same way. Still to read when writing: how `proj_lod`, `proj_range`, `proj_focus` and `proj_mat` are set up (`pipeline.cpp` 10640–10700).

Units: OpenGL's light values are display values. As emissive colours already are (`shadeLegacy()`), a local light's contribution is its OpenGL value over `exposure`, so it shows on screen as in OpenGL at any hour.

### 4. Tests

- `asrenderer_test --light-crowd`: hundreds of point lights and some projectors, a few moving, in the city scene; timed on the 3080 Ti and the M4, Vulkan and Metal validation clean.
- A test rig of My Lights-style lights attached to a moving test avatar, with the eye mask, in opaque and Mac OIT.
- Viewer: club and event places; My Lights on the own avatar against OpenGL's Shader backend, same rig and camera.

## Out of scope here

My Lights' animation freeze is its own feature, checked against the new renderer separately.

**Isolate background, planned at renderer level (user, 12 December 2026).** Not built in this step, but batch A leaves room for it so it never needs a per-object viewer workaround (OpenGL's version hides objects one render type at a time and leaked trees, newcomers and floating text):
- A per-instance **isolated** bit in the instance flags, set by the viewer for the own avatar and its attachments (and other avatars when "Show other avatars" is on), and applied to instances as they arrive, so newcomers are covered.
- One **isolate** switch in the view: the cull pass drops non-isolated instances from the main view's draw lists. A single test, so no render type can leak and hidden objects cost no drawing.
- Lights: My Lights keep lighting the isolated set. World lights are dropped in isolate mode by the light selection.
- Shadows, probes and the sky decide separately whether they still see the hidden world, so the background can be replaced with a clean colour or sky.
