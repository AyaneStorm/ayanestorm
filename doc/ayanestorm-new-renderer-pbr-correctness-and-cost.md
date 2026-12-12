# PBR correctness and GPU cost in the new renderer

13 December 2026 · chanayane@firestorm

Source review of glTF mesh shading against AyaneStorm OpenGL. Paths below use `indra/asrenderer/shaders` and `indra/newview/app_settings/shaders`. No new GPU timings. See the [crowd handoff](ayanestorm-new-renderer-crowd-performance.md) for whole-frame comparisons.

## What works and what differs

`indra/newview/asrworld.cpp:1543–1603` supplies linear factors, map transforms, alpha modes and two-sided flags. `asrSceneResolve.glsl:910–931` and `asrSceneMacOIT.glsl:251–273` both use ORM red for occlusion, green for roughness and blue for metallic. Both reach the GGX highlight and roughness-dependent probe response in `asrSceneLighting.glsl`. The [earlier M1 sphere test](ayanestorm-new-renderer-shadows-materials-probes-ao-audit.md) established visible material response. It did not establish numerical equivalence or cost.

### Direct lighting discrepancies

Use `class3/deferred/multiPointLightF.glsl:118–149` and `class1/deferred/deferredUtil.glsl:420–519` as the local point light reference.

- New diffuse is linear base times (1 − metallic) over π. OpenGL additionally multiplies by 0.96 and by (1 − Fresnel) per light. For a nonmetal at normal incidence with Fresnel 0.04, the new diffuse component is 1 / 0.9216 = 1.085 times the reference before clipping. This is a component comparison, not a prediction of final pixel brightness.
- `asrLights.glsl:131–153` lacks the OpenGL point light clamp. Lines 185–238 clamp projector specular after applying intensity. OpenGL clamps the combined cosine-weighted diffuse and specular response to [0, 10] before intensity. A white metal at roughness 0.2 with normal, view and light aligned gives 1 / (4π × 0.2⁴) ≈ 49.74 before intensity in the new point path versus 10 in OpenGL. Verify in linear HDR before exposure, bloom and tone mapping.
- `class3/deferred/spotLightF.glsl:162–188` applies the PBR response to projector ambiance too. The new path uses the legacy back-facing diffuse term. For metallic 1 the latter vanishes. Test a metal with direct light shadowed and ambiance enabled.
- The new correlated Smith visibility, minimum roughness and grazing Fresnel differ from OpenGL. Treat these as model choices for review. Exact OpenGL parity and physically plausible shading are separate criteria.
- `asrProbeF.glsl:58–73` records base colour, geometric normal, legacy emission flag and distance. It cannot preserve a captured object's metallic and roughness response. This differs from sampling a probe on a PBR receiver, which does use roughness.

## Implementation order for speed and consistency

1. Prepare linear base colour once per shaded sample. For glTF, decode the texture and multiply by the linear factor. Preserve the legacy encoded tint and debug display paths. `asrSceneCommon.glsl:510` currently re-encodes tinted glTF colour for another decode in lighting. Keep alpha linear.
2. Prepare diffuse colour, F0, grazing reflectance, squared GGX alpha, N·V and the view-dependent Smith term once before entering `localLights()`. Reuse for sun, moon, point and projector highlights where applicable. Keep half-vector and light-angle terms per light. Check compiled shader instructions and register pressure because drivers can already hoist expressions.
3. Give point and projector lighting one PBR response function. Compute Fresnel once for both diffuse and specular. Apply the eye mask to specular before the combined clamp. Evaluate the response once for projector direct and ambiance when directions match. Apply shadow only to direct intensity. Keep legacy projector reflection intact. For sun and moon separate direct diffuse from ambient in `surfaceIrradiance()` before applying angular Fresnel. Do not copy the local 3.25 scale to sunlight.
4. For PBR, reject projector UVs outside the image before `textureSize`, shadow filtering and BRDF work. Guard the ambiance texture fetch when its contribution is zero. Retain the separate legacy reflection path. Preserve explicit gradients and helper safety in OIT.
5. In `asrProbeLighting.glsl:278`, fractional roughness levels cost two atlas samples per contributing probe. Count contributions and sample frequency before changing filtering. In OIT each lit layer pays its own lighting cost. Preserve per-layer depth, normals and coverage.

## Benchmark that isolates PBR

Extend `test/asrtestscene.h:986–1060` (`--scene --closeup BODY --blade sphere DIR`) with fixed normal-incidence and grazing views, metallic 0/0.5/1, roughness 0.02/0.2/0.6/1, textured ORM and white fallback. Compare opaque, masked and blended copies. Save linear values for diffuse, specular, projector ambiance and probe reflection separately.

Time matched legacy and PBR draws at identical coverage and map traffic. Use a glossy legacy control as well as matte. Hold geometry, camera, animation, shadow maps and exposure fixed. Vary overlapping point lights, projectors, probe overlap and transparent layer count independently. Capture actual light visits using the logic behind debug view 17. Compare original PBR, corrected PBR and optimized corrected PBR on Vulkan and Metal. Report resolve, Mac OIT colour, total frame median and p95. Run counters separately from timing.

Club B's 2.7 ms resolve and 4.2 ms OIT colour include legacy surfaces and unrelated work. The later failure's 39.90 ms skin clusters and 21.46 ms skin groups are separate passes. Neither log measures PBR alone. Do not attribute the crowd slowdown or promise a speedup from BRDF changes using those figures.
