# Mac OIT in crowded scenes

13 December 2026 · chanayane@firestorm

Source review of the native Vulkan and Metal paths in `indra/asrenderer`. Recommendations below have not been benchmarked. Retain the four nearest depth keys and moment tail. The first target is the cost of shading every surviving fragment of hair, lashes and layered clothing.

## What the viewer actually spent

Mean of six consecutive `AyaneStorm.log` GPU reports from 12 December 2026, 23:26:24–23:28:04 UTC. These are averages of reported samples from one session. They do not measure backend differences or give frame percentiles.

| Pass | Mean ms |
|---|---:|
| Keys | 0.59 |
| Gate | 0.01 |
| Tail | 0.27 |
| Colour | 3.28 |
| Resolve including cleanup | 0.20 |
| Mac OIT total, approximately | 4.35 |
| All GPU pass timings combined | 36.05 |

Colour accounts for about 75% of Mac OIT. Halving it would save about 1.64 ms if other work stays unchanged. Even eliminating the entire tail and resolve would save only about 0.47 ms here. The 23:29:24 stress sample had a different distribution, with keys 1.28 ms, tail 1.18 ms and colour 2.15 ms. Keep that case separate. The [crowd handoff](ayanestorm-new-renderer-crowd-performance.md) addresses the larger skinning and shadow costs.

## Preserve the existing wins

- `shaders/asrSceneMacOIT.glsl` uses early opaque depth tests, four sorted atomic keys in one geometry pass, a moment estimate beyond them and additive colour accumulation. Preserve rank ordering, two-sided shading, per-layer depth, glow, emission, shadows, atmospheric attenuation and feedback.
- `asrSceneMacOITVertex.glsl` already excludes normal and tangent skinning from keys and tail. The colour fragment shader already skips lighting at zero alpha. The gate already suppresses tail draws on shallow frames.
- `asrSceneMacOITResolveC.glsl` composites in place over listed 8×8 tiles. Both backend implementations of `passMacOITResolve()` dispatch cleanup separately. The [F3 implementation notes](ayanestorm-new-renderer-audit-2026-11-28.md#f3-implementation-29-november-2026) explain the Metal RG32F access constraint. Keep that separation unless a tested replacement works on both APIs.

## 1. Avoid work that cannot affect colour

### Reject hidden layers before lighting

Currently `main()` in `asrSceneMacOIT.glsl` performs material sampling, shadow filtering, probe selection, lighting and aerial perspective before calling `macoitFrontTransmittance()`. A nearer keyed layer with alpha byte 255 gives exactly zero transmittance to fragments strictly behind its depth. The current path still shades them.

1. Keep the base texture sample and all implicit derivatives together, including the geometric face and face UV derivatives. Check helper invocation and viewport bounds before forming any physical OIT address. Audit included shader functions for implicit derivatives before introducing divergent control flow.
2. Compute depth bits and traverse the four keys once before lighting. Stop at an empty slot or the first key at or behind the current depth, preserving the existing tie rule. Stop multiplying on a zero product. Do not treat the current fragment's own opaque alpha as occlusion.
3. If the product is zero, write zero colour, glow and weight **and still add the fragment's optical depth**. Preserve base feedback and the feedback for all maps otherwise sampled. Split transformed-gradient feedback from actual texture reads in `sampleMap()`. A bare discard silently changes total coverage and streaming.
4. Otherwise retain the computed prefix. Only evaluate the moment correction for a fragment beyond all four keys. Compare doing that correction before and after lighting for register pressure. Keep the normal path free of a second key traversal.

Count the fraction of fragments with a zero prefix in a separate audit run. A threshold such as 1/255 would change the result, especially with bright emissive layers. Do not introduce it. Test an opaque texel in a blended card in front of glowing hair and another case with no opaque texels. Verify unchanged texture demand.

### Skip unused material work

- `asrSceneMacOIT.glsl` skips the sun filter for fullbright, then still calls `findProbes()`, `findLocalLights()` and material sampling. In `asrSceneLighting.glsl::shadeLegacy()`, fully emissive surfaces bypass the lit branch, but legacy envIntensity can still reflect. For fullbright with no environment term, preserve base, emissive map, debug view, exposure, aerial, glow and feedback. Skip the lighting setup, normal and specular samples where their values are unused. Check fullbright shiny separately.
- Apply the [projector audit](ayanestorm-new-renderer-projector-audit.md) inside the shared lighting code. Direct UV misses and zero ambiance recur at every transparent layer. Keep legacy reflected rays. Use the [PBR audit](ayanestorm-new-renderer-pbr-correctness-and-cost.md) to prepare material terms once for all lights per layer. Never reuse opaque depth lighting for glass in front of it.

### Reduce skinned vertex work

`asrSceneMacOITVertex.glsl` reads and skins a tangent for every lit-pass vertex. Its only consumers in the fragment shader are normal maps and brightness/darkness bump. Gate tangent fetch, deformation, handedness and world transform with the same material flags. Preserve a valid default varying. Keep normals for ordinary lit surfaces. Avoid new draw buckets until a material-uniform branch has been compared.

For mapped skinned faces, compare one joint loop with the two current calls to `skinNormal()` and `skinTangent()` in `asrSceneCommon.glsl`. They decode the same weights and load the same palette. Reuse each row and determinant sign. Preserve inverse-transpose normals, forward-transformed tangents, per-influence normalization and the dominant joint's mirrored sign. Check nonuniform scale and flipped attachments. Inspect generated code in case the compiler already shares inputs.

## 2. Make the tail proportional to deep coverage

`asrSceneCullC.glsl::gateMacOITTail()` gates all early and late blended lists on one flag. A single fifth fragment anywhere enables replay of the entire blended scene. The tail currently calls `surfaceColor()` before checking pixel count or anchor. The flag counts all positive-alpha fragments, including repeated depths and fragments below the key threshold.

First compare a smaller tail fragment path. Compute UV gradients before divergence, guard helpers and bounds, then reject count ≤ 4 and depth at or in front of key index 2 before sampling alpha. Use explicit gradients for the remaining alpha fetch. Verify the same mip and coverage as keys and colour. Keys and tail only need sampled alpha times tint alpha. Check compiled shader output before claiming a saving from removing dead RGB arithmetic. Tail replay still pays vertex costs.

If sparse deep pixels still dominate, set a tail bit in the existing tile flag on the fifth fragment. Preserve the existing first-touch list insertion and cleanup. Test a tile-level early reject before adding any compaction pass. Only if vertex replay dominates, compare filtering blended clusters by conservative projected overlap with flagged tiles. Include near-plane intersections, both early and late lists and both sidedness modes. Keep list capacity bounded and fall back to complete replay on overflow.

If sharing the flag word, change the tile insertion test to `(atomicOr(flag, 1u) & 1u) == 0u` and set the tail bit with `atomicOr(flag, 2u)`. The fifth fragment can set bit 1 before the first fragment finishes listing the tile. Comparing the whole old word with zero could lose the tile and leave stale state.

For very deep hair, `macoitFrontTransmittance()` reconstructs the same moment factors and last-layer fraction repeatedly. Count actual queries past key 4 per pixel. Compare a per-pixel preparation pass only when repeated queries justify it. Do not allocate another permanent full-resolution surface for this experiment.

## 3. Verify what “exact” means

`test/asrtestmain.cpp::testMacOITKeys()` tests key insertion against peeling. It does not check final compositing. Add a CPU sorted source-over reference and a second model of the current packed-key rules. Compare both against GPU output before tone mapping with known linear colours and a black background.

- Two distinct half-alpha sheets, red then green, give ideal RGB (0.5, 0.25, 0). The key stores 128/255, while final optical depth uses the original alpha. The current normalized weights therefore differ slightly even below four layers.
- Two unranked half-alpha sheets at equal depth share one key and get equal front weight. Expect approximately (0.375, 0.375, 0). Add a farther blue sheet to expose missing attenuation from the second tied fragment. Reverse submission order, then reverse authored ranks separately. Preserve intentional ties until a replacement has an explicit memory cost.
- Test alpha just below and above 1/255, near the 255 rounding boundary, and exactly 1. Sub-threshold fragments contribute to total opacity but supply no key or moments. Test 1, 4, 5, 8 and 32 depths, nearly coincident tail depths and a moving camera. Check for nonfinite values in moment reconstruction and final colour.
- Test two equal-depth bright fragments. Each RGB input is capped at 60,000 before additive RGBA16F accumulation. Two tied opaque contributions can sum beyond 65,504. Inspect the raw accumulator and resolved HDR values for overflow on both backends. If reproduced, compare bounded accumulation scaling with a higher-precision reference before increasing storage.
- Exercise empty → dense → empty, one deep pixel over an otherwise shallow screen, odd sizes, resize and 4K. Verify tile flags, tail state and weights reset. Compare texture demand, alpha, glow and RGB. Preserve the existing order-independent approximation while testing performance changes separately from any numerical corrections.

## 4. Memory and acceptance

At four keys the persistent state costs 24 bytes/pixel. Moments and tail depth add 20, colour and weights another 16. Total is about 119 MiB at 1080p or 475 MiB at 4K before tile bookkeeping. Sparse resolve saves work but keeps that allocation. A full-screen linked list or larger K would worsen memory pressure. Reducing moment precision also risks unstable reconstruction. Keep the current formats for the first comparisons.

Use the existing glass stacks and skinned transparent creatures, plus a controlled fixture with hair cards. Hold screen coverage and depth complexity fixed while varying triangles, tangent use, local lights and opacity separately. Compare the same geometry with one fifth layer in a single tile versus across the whole screen. Record keys, gate, tail, colour, resolve, whole-frame median/p95 and peak memory on Vulkan and Metal. Run counters separately from timings. Keep a change only when the saving exceeds baseline variation and image, motion and feedback comparisons pass.
