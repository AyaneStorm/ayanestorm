# Projector correctness and crowd FPS

13 December 2026 · chanayane@firestorm

Source review of ayanestorm-normal. No new GPU timings. Paths below use `indra/asrenderer` unless specified. Compare the [local lights tests](ayanestorm-new-renderer-local-lights.md), [PBR audit](ayanestorm-new-renderer-pbr-correctness-and-cost.md) and [crowd measurements](ayanestorm-new-renderer-crowd-fps-handover.md).

## What the cap actually buys

`../newview/asrworld.cpp::sendLights()` reports world lights before selection. Club B's 232 projectors therefore do not imply 232 maps or 232 evaluations at every pixel. `asrlights.cpp::prepareLights()` filters reach spheres, applies RenderLocalLightCount and LIGHT_MAX (1024 total), sorts by depth and builds bins. `placeShadows()` caps maps separately at ASRendererProjectorShadows (default 4 at shadow detail 2). The remaining selected projectors still light opaque pixels and transparent layers.

The [previous tests](ayanestorm-new-renderer-local-lights.md) verified basic moving shadows on Vulkan and Metal. With 28 maps, the 3080 Ti receiver, shift and store deltas summed to 0.28 ms. That excludes the moving draw and surface shading. The viewer setting description estimates about 1 ms per shadowed projector in a crowd. Do not extrapolate it to a new scene. Club A's 45 to 25 FPS change implies about 17.8 ms extra frame time for the whole detail change before the cap. Club B's 11.9 ms moving draw includes sun cascades too.

## Correctness findings

**Projection.** `asrlights.cpp::fill()` matches the basic OpenGL construction in `../newview/pipeline.cpp::setupSpotLight()`. The apex sits behind the emitting face, the aspect comes from X/Y scale, and focus uses distance from the centre along the axis. Keep the distinction between centre-based attenuation and apex-based projection.

**Rectangular shadow maps can miss tiles.** The atlas square covers a rectangular frustum. `shaders/asrShadowFitC.glsl` stores 2 × max(tanX, tanY) / size in lightDirection.w. This is the larger world-space texel. Dividing a sphere radius by it underestimates coverage along the narrower axis. The error affects static dirty marks in that shader, `markLocalReceivers()` for blended surfaces and `shadowTilesOf()` for caster culling in `asrSceneCullC.glsl`. The latter shader's subtexel rejection also uses that scalar.

Example with a 1024 square, tanX = 1, tanY = 0.5, centre on axis at depth 10 m and radius 1 m. Current reach is 1024 / (2 × 9) = 56.9 texels. A point 1 m above the centre at depth 10 projects 102.4 texels vertically. At 32 texels per tile this can omit a whole row. The 4.5-texel filter margin cannot cover that difference.

Use one conservative projected rectangle helper for all three sites. In projector space bound X and Y by centre ± radius and depth by z ± radius. For each axis take min/max of both endpoints divided by both positive depth endpoints, then apply that axis's projection scale and map to texels. Use full coverage across the apex. A cheaper equivalent bound for positive z − radius is radius × (1 + abs(axis / z)) / (z − radius) times the axis's texel projection scale about the projected centre. Derive scales from the view projection rows or precompute once per view. Keep bias separate. Reject subtexel casters only when both projected dimensions qualify. Check the normal offset and filter footprint per axis too.

Compare against full-map dirty and receiver masks with subtexel rejection disabled. Use 1:1, 2:1 and 1:2 projectors, off-axis edge casters, moving hair over glass, and removal of a static caster. Check missing shadows and stale silhouettes across tile boundaries. Measure any extra draw work.

**PBR.** `shaders/asrLights.glsl::projectorLight()` uses legacy back-facing diffuse ambiance and clamps only the scaled highlight. OpenGL `class3/deferred/spotLightF.glsl:162–186` applies a clamped combined PBR response to both direct and ambient intensity. Reuse one response and keep ambiance unshadowed. Preserve the separate legacy reflection ray. See the PBR audit for the numerical test.

## Faster work in priority order

1. **Skip useless lookups.** In `projectorLight()` the source requests texture dimensions and `asr_shadow_local()` before checking UV coverage. The latter uses four depth gathers. After the sphere and near tests compute UV and whether direct, ambiance or reflected light can contribute. Return outside UV when envIntensity is zero. For legacy reflection, test the reflected plane hit independently even when direct UV misses. Evaluate shadow once only if direct or reflected light survives. Ambiance alone needs no shadow. Skip the ambient mip when ambiance is zero or its final coefficient vanishes. Skip the highlight when direct light is zero. Guard the zero mip range for a 1×1 image in `projectorEdged()`. Verify generated instructions because a driver may already defer some reads.
2. **Reduce candidates before shading.** `shaders/asrLightTilesC.glsl` tests spheres only. A narrow projector aimed away from a tile can still enter its mask. Add a conservative projected frustum bound to the existing sphere test for direct lighting. Keep access to sphere candidates for reflective legacy surfaces, including outside-UV reflections. Compare the extra mask traffic against saved light visits. Use the same projected coverage to rank shadow maps in `placeShadows()` after testing narrow beams and moving lights. Current brightness × sphere area ignores direction. Avoid rapid swaps near the cutoff.
3. **Reduce repeated avatar draws.** Both backend upload paths OR all active local views into mShadowDue. Static geometry is cached. Moving avatars can contribute to every overlapping map. Record triangles by projector, then use the crowd handoff's per-view generated LOD selection. Preserve immediate updates for moving shadows. Compare fixed lights with moving avatars against rotating lights with static avatars. `placeShadows()` compares the pose byte for byte and resets on pose or view index changes, so moving lights can also redraw static geometry.
4. **Investigate copies after draw work.** `asrShadowShiftV.glsl` already skips clean squares without previous moving casters. Vulkan and Metal `passShadowStore()` still copy each allocated square into the static cache. Four 1024² D16 squares mean 8 MiB of copied payload per frame. Only pursue dirty-only storage if it beats the existing copies including synchronization. Never wait for GPU readback to decide the current frame. Restore the last moving caster's old shadow when it leaves.

## Tests and counters

Start with the existing check below, then extend `test/asrtestmain.cpp` and the weighted crowd fixture. Its default downward white projector cannot reveal aspect, texture orientation, focus or ambiance errors. Use an asymmetric coloured grid with transparent corners and a reflective surface just outside the beam.

```text
asrenderer_test --scene --contact-test --sun-elevation -10 --shadow-detail 2 --projector 0.3 -1.5 203.1 --camera 1.5 -4.5 202.0 0 0.3 200.3
```

Keep selected lights, camera and poses constant. Compare projector lights disabled, lighting without maps, then 1, 2 and 4 maps. Repeat with narrow and broad beams at equal reach and with the same crowd facing away from the beam. Record selected projectors, assigned maps, reset reasons, atlas sizes, per-view moving/static triangles and omitted views. In separate audit runs count sphere candidates, in-UV hits, reflection-only hits, shadow queries and ambient samples for resolve and Mac OIT separately. Debug view 17 counts sphere reach only.

Report median and p95 frame time, resolve, OIT colour, shadow cull, groups, skin, draw, shift and store on Vulkan and Metal. Compare the two-map case with OpenGL. Check linear output before tone mapping and sequence differences during light motion. Do not count lost lights or shadow coverage as a performance win.
