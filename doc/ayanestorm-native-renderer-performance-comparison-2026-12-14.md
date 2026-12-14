# Why a lighter rendering workload can beat AyaneStorm on Vulkan and Metal

14 December 2026 · chanayane@firestorm

## Conclusions

**In crowds, the first question is how many avatars still contribute individual meshes to every view.** A budget of 16 fully drawn avatars with cached pictures for the rest removes work before skinning, shadow submission, camera rasterization and transparency. AyaneStorm's 16 is a budget for full-rate animation. An avatar outside it can still contribute thousands of moving triangles, alpha-tested shadows and lit transparent fragments every rendered frame. This is the largest structural difference I found.

**At comparable image quality, start with repeated moving shadow geometry.** Measure which faces still use their camera mesh in coarse views, then how often the same opaque geometry is rasterized into adjacent sun maps. AyaneStorm already divides views between a main mesh and a simplified shadow mesh. The remaining opportunity is to avoid unnecessary submissions after that division. It matters particularly on Metal, where the existing M4 tests show strong sensitivity to triangle count.

**In a light scene, check ambient occlusion and internal resolution first.** A recent Vulkan sample with five skeletons spent over a third of its timed GPU work in AO. A crowd optimization cannot recover that time.

A smaller local light list, fewer shadowed projectors, simpler transparency and cheaper AO can all raise FPS. They change the rendered image. Separate their effects from improvements that preserve the same output.

This is a static comparison of rendering behavior checked against existing AyaneStorm measurements. No matched runs of the two renderers were available. There is no measured cross-viewer speed ratio, and no basis for attributing one to the implementation language or graphics API. All source locations below are in AyaneStorm. Paths starting with `shaders/` are under `indra/asrenderer/`. The comparison covers the native Vulkan and Metal paths only.

## 1. Where time actually went

### Live Vulkan observations

The 13 December 2026 startup record in the local AyaneStorm.log identifies Vulkan on an NVIDIA GeForce RTX 3080 Ti. These three reports illustrate different workloads in one session. The table preserves the distinction between scene counts and pass timings.

| Report UTC | 02:28:38 | 02:30:58 | 02:34:59 |
|---|---:|---:|---:|
| Skeletons tracked | 101 | 101 | 5 |
| Parked outside view | 0 | 2 | 0 |
| World lights sent / projectors among them | 215 / 88 | 215 / 88 | 186 / 27 |
| Skinned faces / with a shadow twin | 24,485 / 14,298 | 24,476 / 14,832 | 395 / 101 |
| Moving shadow cluster entries | 1,950,277 | 1,692,197 | 32,866 |
| Timed GPU pass sum, ms | 40.65 | 40.52 | 23.92 |
| Moving shadow draw | 13.19 | 12.60 | 0.73 |
| Moving shadow cull | 1.33 | 1.14 | 0.37 |
| Moving shadow groups | 0.75 | 0.66 | 0.19 |
| Shadow vertex skinning | 0.37 | 0.35 | 0.03 |
| Camera vertex skinning, initial pass | 1.27 | 1.34 | 0.03 |
| Early camera draw | 3.55 | 3.91 | 0.22 |
| Mac OIT color | 4.87 | 5.05 | 1.00 |
| Ambient occlusion | 3.74 | 3.71 | 8.54 |
| Opaque, terrain and sky resolve | 3.65 | 3.67 | 4.58 |

At 02:28:38 the moving draw, reach, layout, cull, groups and shadow vertex skinning add to **15.70 ms**, about **38.6%** of the reported sum. The five Mac OIT entries add to **6.50 ms**. Together they account for about **54.6%**. The shadow vertex skinning entry alone was 0.37 ms. Even eliminating that entire entry would leave almost all the shadow cost in place. Conversely, reducing the admitted geometry can affect several entries together.

At 02:34:59 AO was **35.7%** of the sum. The log does not establish why AO increased. Resolution, the fraction of cells containing eligible surfaces, camera framing and settings must be recorded before attributing the difference. A reported 186 world lights also says little about how many light a particular pixel.

### How to interpret the reports

- `indra/newview/asrworld.cpp::writeLog` adds named pass times. `asrdevice.h::recordPassTime` gives a new observation weight 1/64 after initialization. The counts are snapshots. A periodic report cannot pair one cascade update exactly with its smoothed cost.
- Cluster entries include repetitions across views and have varying triangle counts. Skeletons include out-of-view residents. A twin can be allocated and idle. World lights sent precede device selection. A projector can illuminate without a shadow map.
- This log predates the 14 December review. It establishes priorities for retesting. It cannot certify the performance of today's working tree. The pass sum excludes presentation and CPU stalls. Never convert it directly into delivered FPS.

### Independent Windows and Mac controls

The [14 December shadow measurements](ayanestorm-new-renderer-crowd-shadow-handoff.md) compared 80 synthetic avatars, retaining uploaded geometry while disconnecting both coarse chains for the control. At shadow scale 2 and interval 1 the baseline FPS ranges were as follows.

| Condition | RTX 3080 Ti | M4 |
|---|---:|---:|
| Main mesh only, 2 texels | 53.6–54.7 | 6.5 |
| Twins present but idle, 2 texels | 53.7–54.7 | 6.5 |
| Active twins, 64 texels | 101.1–102.6 | 15.6 |

In separate frozen captures, camera cluster count stayed at 653,153. Cascade 2 fell from 36,703,600 moving triangles to 897,824. Idle twins added 150.20 MiB of scene table capacity without a detectable FPS loss in this test. Aggressive simplification changed 14,745 of 921,600 Windows pixels, including 3,054 with at least one channel differing by 10 or more out of 255.

This isolates the sensitivity to shadow geometry and the cost of the quality trade. **64 is a diagnostic extreme.** The current viewer setting is 8 by default. These tests do not predict the gain from 8, represent the distribution of real attachments, or establish that a higher global threshold is acceptable. The current view split also supersedes earlier descriptions of one caster binding owning every view.

## 2. Compare the work requested before comparing implementations

The middle column describes a concrete lower-work configuration observed in the comparison. Values are initial settings or active-path limits where indicated. Saved settings, automatic quality controls, hardware capabilities and special views can override them.

| Work | Lower-work configuration | AyaneStorm native path | Consequence |
|---|---|---|---|
| Crowd | 16 nearest fully rendered by default, self first, others represented by cached pictures when eligible | 16 full-rate by default, separate detail ranking, parking and interpolation | Equal numbers represent different work |
| Sun shadows | Three cascades with conditional depth reuse between adjacent maps | Four cascades, static reuse, staggered updates and receiver masks | Count actual updates and repeated triangles |
| Projectors | Default budget of two shadow maps | Four by default at shadow detail 2 | Two additional views possible, depending on eligibility |
| Local lights | At most 64 in the main lighting list | Default 256, hard maximum 1,024 | More possible overlapping lights, particularly costly on transparent surfaces |
| AO | Default low, half width and height, eight sample iterations plus depth-aware blur | Basic mode also half width and height, three slices with four steps on both sides | Equal resolution can still have different per-cell costs |
| Transparency | Sorted blending, special layered depth treatment for rigged surfaces | Four exact depth layers plus a moment approximation for the tail | Different ordering behavior and memory traffic |
| Geometry | Indexed indirect draws on supported hardware | Indirect cluster lists with shader vertex fetching | Different vertex reuse, culling granularity and command costs |

AyaneStorm settings are in `indra/newview/app_settings/settings.xml`. Check their consumption in `indra/newview/asrviewer.cpp` and `asrworld.cpp`. Device member initializers and standalone test defaults can differ from viewer values. Record effective values at submission.

## 3. Crowd representation changes several passes at once

### What AyaneStorm already saves

`asrworld.cpp::setAnimationPeriods` ranks in-view avatars ahead of others, then by distance, with self prioritized. Outside the full-rate group, ordinary in-view targets are 0.12, 0.25, 0.5, 1 and 2 seconds across the 4, 8, 16 and 32 metre boundaries. Offscreen targets use one second. Moving seats have a separate two-loop rule. The period is rounded to a main-loop count and clamped to 1–128. Interpolation is enabled above two loops except on moving seats.

Detail ranking separately limits mesh LOD. Parking can release out-of-view skinned resources. Neither operation turns a visible body and its clothes into one picture. Interpolation can produce a new visible pose even between CPU animation evaluations. Lowering `ASRendererFullRateAvatars` alone cannot emulate a limit on drawn meshes.

### What a picture budget buys

A working alternative draws the body and visible attachments into a 256 × 256 tile. The atlas starts with 64 slots, can grow to 256, and refreshes at most two pictures per frame. Only visible candidates request captures. The nominal period in seconds is the smaller of 1 and 0.15 plus distance in metres divided by 60. A direction change of roughly 4 degrees, displacement over 0.3 m or a representation change raises priority. Pose evaluation can resume 50 ms ahead of expiry. Texture demand is capped by the projected size within the picture.

The important saving comes from excluding the represented avatar's original geometry from ordinary camera and shadow lists. Drawing a card on top of a fully updated mesh saves little. Captures still need pose data, materials, alpha and lighting. A camera-facing image cannot recover the silhouette seen from the sun or a projector.

For 100 eligible avatars including self, 16 full slots leave 84 pictures. At two captures per frame the first complete refresh takes at least 42 frames, **0.70 s at 60 FPS or 1.75 s at 24 FPS**. At 12 m the nominal period is 0.35 s. Refreshing all 84 that frequently would require 240 captures/s, twice the 60 FPS capacity. Rapid camera rotation makes the backlog worse. This explains both the performance ceiling and the risk of stale dancers, even with a good scheduler.

### An AyaneStorm experiment

Keep the current quality path as the control. First measure a diagnostic exclusion of distant attachments and bodies together, preserving their scene records. That estimates the maximum removable work before paying for replacement imagery. Then test cached pictures with protected avatars and hysteresis. The following is proposed behavior.

```text
for each avatar in stable visibility and projected-size order
    if protected or too large on screen or needed for close inspection
        request live geometry
    else
        request a picture when the cached view or appearance is stale

refresh the highest-priority pictures within both time and count budgets
for each visible avatar
    if a usable picture exists and live geometry is unnecessary
        draw the picture and suppress ordinary camera mesh submissions
        apply the separately selected shadow policy
    else
        retain live geometry until replacement is ready
```

- Protect self, explicitly full avatars, edited or inspected subjects and large on-screen faces. Preserve mute, silhouette and visibility restrictions immediately, even when the previous image is cached. Key tiles by avatar identity and generation to prevent reuse across departures.
- Compare three shadow policies separately. Retaining full shadows isolates camera savings. A coarse animated proxy retains contact with the floor. Omitting distant casters measures the upper bound and can visibly detach avatars from the scene. The camera card itself is unsuitable for light-space depth.
- Exclude cached meshes early enough to reduce skin demand and shadow groups. Keep simulation, audio, particles, selection identity and attached lights valid. Bound new capture work, measure oldest visible picture age and use stable promotion and demotion thresholds.
- Test mirrors, probe views, water, intersections with furniture, silhouettes, zoom and fast turns. A picture from the main camera cannot be assumed valid from another viewpoint. Reserve a live fallback for unsupported views.

This is a quality mode. If animated geometry must stay live for everyone, pursue the next sections independently.

## 4. Moving shadows at comparable quality

### How much repetition is possible

At 02:28:38 the moving lists contained 1,431,127 single-sided opaque, 15,443 two-sided opaque, 220,747 masked and 282,960 blended entries. Single-sided opaque accounts for **73.4% of entries**. This is the population to investigate first for depth reuse. It includes unique entries and projectors. It is neither the fraction duplicated nor the fraction of milliseconds recoverable. Alpha-tested entries can cost more per triangle.

A three-cascade arrangement can reuse opaque depth in the overlap of two successive maps. The coarser view omits eligible geometry fully represented by the finer one. A scratch region transfers depth into the coarser map before alpha-tested casters are added. This saves vertex and raster work even when the draw call count barely changes. The path requires compatible maps and depth-only casters. It does not imply that every avatar is drawn only once.

AyaneStorm has a different advantage. `asrscene.h::shadowCascadesDue` updates cascades 0 and 1 every frame. At the viewer default `ASRendererShadowInterval = 66` ms, cascade 2 normally becomes due after 99 ms and cascade 3 after 1,000 ms. The latter brings all four due. Zero interval, reset and retry can force all. Local maps have their own due bits. A four-cascade configuration can therefore update fewer sun views on an ordinary frame than a three-cascade configuration. Measure average work and the spike when all are due.

### What the current shaders already do

1. `indra/newview/asrworld.cpp::addShadowLods` builds simplified rigged geometry. `shaders/asrSceneSkinC.glsl::shadowLod` searches the cascade windows for a usable coarse level using mean triangle width and shadow texel size. It uses earlier fit information, before current receiver coverage is known. A protected full-detail skeleton bypasses the coarse choice.
2. `shaders/asrShadowReceiversC.glsl` marks 32 × 32 tiles per map from visible receivers with filter margins. The camera cull also marks bounds for transparent receivers absent from opaque depth. The local map reach is 4.5 texels. A camera-hidden caster can still shadow a visible receiver.
3. `shaders/asrSceneCullC.glsl::castingViewsOf` uses due views and receiver tests for moving casters, dirty regions for static updates. `reachOf` and `twinViews` partition admitted views between the main binding and one chosen twin using the narrow texel dimension. If the main has no chosen camera geometry, an available twin can own all its eligible views.
4. The resulting masks feed demand and list allocation. Each emitted cluster-view pair goes through `shaders/asrSceneVisibilityVertex.glsl`. A layered draw batches views into one command. The vertex work still repeats per entry.

The split solves a specific problem. A near view can retain fine geometry while a coarser view uses the twin. There is still just one selected twin level for that binding. A coarse projector and a medium sun cascade can share a more expensive mesh than the projector needs. A twin may also be absent, ineligible or more expensive to generate than its limited use warrants.

### Audit ownership before changing it

Record by view, material class, binding and LOD. Use per-workgroup reductions or sampled audit frames to avoid putting global atomics on every production triangle. Retain the frame identifier and due mask.

| Counter | Question answered |
|---|---|
| Candidates, rejected by bounds, receiver tiles and final cluster tests | At what stage can work still be removed? |
| Main only, no twin available, protected, no admissible twin, twin selected, offscreen twin only | Why does fine geometry survive? |
| Real triangles, padded triangle slots, distinct vertex references | How much does submission shape matter? |
| Same logical face in views i and j, same geometry and pose in both | How much work is genuinely shareable? |
| Fine-only, coarse-only and overlapping projected area | Is an overlap transfer cheaper than drawing? |
| Receiver occupancy before and after filter expansion, including transparent marks | Are broad bounds or filter margins saturating the mask? |

For the split, validate against a conservative reference derived from the union of main and twin bounds. Separate bindings can have different radii. Complementary tests over different candidate sets do not by themselves prove coverage. Check for missing owners and duplicate owners per logical face and required view before cluster rejection. A missing coarse caster must fall back to the main mesh where available.

If excessive fine geometry survives in local maps, test a second coarse choice **only for views that need it**. Group requests by geometry, pose and LOD, skin each demanded combination once and share it. Include generation, memory, cull and dispatch costs. A third permanent deformed copy for every face would sacrifice the memory saved elsewhere. Measure projector-only scenes where the sun window test poorly predicts demand.

### Test a limited transfer of opaque depth

Start with adjacent directional views that are both due, have compatible light directions and have identical caster representations in the overlap. Exclude projectors, alpha-tested surfaces and two-sided exceptions. Retain the current static cache. Do not copy current moving depth into persistent static storage.

```text
for each adjacent pair due in this frame, finest first
    identify the overlap valid for both current projections
    shrink it by filtering, reprojection and raster uncertainty
    find repeated opaque casters with matched geometry and pose
    reject reuse unless the fine pass actually contains their full coverage
    if projected saved work exceeds measured transfer overhead
        omit qualifying coarse entries before list sizing
        reproject eligible fine depth into scratch
        combine with the coarse opaque depth using nearest-to-light ordering
    draw all required alpha-tested entries at their own footprint
```

This sketch describes dependencies, not proof of equivalent rasterization. Specific obstacles matter here.

- A fine receiver mask can reject casters needed only by the coarse view. Expand the fine demand explicitly or retain those coarse entries. Reusing an entire rectangle can also import unrelated geometry. Only transfer regions whose included depths are valid for the destination.
- The fine map can contain cached static depth or masked hair. If the required clean opaque snapshot is unavailable, the cost of splitting the pass or preserving a separate depth image belongs in the comparison.
- Convert depth through the two projections and their bias conventions. In `shaders/asrShadow.glsl` depth 1 points toward the light. Blindly taking the minimum would select the wrong blocker. Neither a single fine tap nor a maximum over the footprint reproduces coarse sample coverage in general. Thin edges can disappear or thicken. Test bias, slope, cascade blending and blocker search separately.
- A transfer introduces ordering between views currently drawn together. Vulkan may require a render scope break, barriers and image transitions. Metal may need a store and reload across encoders. Count bandwidth and lost overlap. If the coarse map is seldom due, substantial savings on one frame can be negligible over a second.

Treat this as a higher-risk experiment. If receiver-aware LOD selection already removes most repeated triangles, stop there. A cheaper alternative is tighter bounds on the most expensive groups before emission, retaining every receiver that the filter or split blend can reach.

## 5. Indexed geometry versus cluster vertex fetching

The indexed approach can reuse transformed vertices across triangles within a draw. It can also run a separate depth prepass and shade surviving surfaces in a subsequent draw. AyaneStorm writes visibility identifiers and reconstructs material inputs later. This avoids repeated expensive opaque shading under overdraw and allows very compact indirect command lists.

The trade is visible in `shaders/asrSceneVisibilityVertex.glsl`. Each draw instance identifies a cluster. The vertex invocation derives triangle and corner from the vertex index, fetches the cluster index and reads the vertex. Unused triangle slots collapse. Precomputed skinned positions save deformation, but repeated corners still perform fetch and projection. In a hypothetical 64-triangle cluster with 48 unique vertices, 192 corners reference 48 vertices. Four references per vertex is a reuse opportunity. It is not a predicted fourfold speedup.

`asrdevicevulkan.cpp` uses `vkCmdDrawIndirect` for these lists. `asrdevicemetal.mm` uses indirect triangle primitives. Both consume GPU-built lists. The useful experiment is to reduce vertex invocations while keeping GPU visibility decisions.

1. Begin with opaque shadow depth. It avoids the camera pass requirement to preserve the triangle identity encoded in the visibility value.
2. Compare the current buckets, narrower buckets for underfilled clusters, and an indexed prototype. Account for index generation, per-view placement, list compaction, extra commands and memory. Reuse cannot cross distinct transforms or shadow projections.
3. On Metal compare vertex-stage duration with total command buffer duration. On Vulkan compare real versus submitted corners, draw time and the cost of producing the new lists. Then test masked geometry, where texture work may dominate.
4. Extend to camera visibility only if the total improves. Preserve triangle order, winding, per-instance identification and material reconstruction. Check selection and alpha cutouts, including mirrored instances.

Two-phase occlusion is already present in `shaders/asrSceneCullC.glsl` and `asrScenePyramidC.glsl`. Previously hidden candidates get a current-frame retest. Compare early cull, pyramid, late cull and avoided raster work together in an open landscape and a crowded interior. Skipping the retest based solely on previous depth risks holes during turns.

## 6. Lights and projectors are separate budgets

`asrlights.cpp::prepareLights` filters and ranks candidates, applies `RenderLocalLightCount` and `LIGHT_MAX`, then prepares depth ranges. `shaders/asrLightTilesC.glsl` builds masks for 32 × 32 **pixel** tiles. `shaders/asrLights.glsl` uses 64 depth bins and visits set bits in the intersecting word range. At 1,024 possible lights the mask occupies 32 words per tile. The shader need only traverse words in the selected range.

A 64-light design can instead intersect two 32-bit words each for screen column, row and depth slice, with 32 divisions on each axis. That bounds list scanning and the number of possible light evaluations. Its separable screen bounds can admit more false positives than a direct tile test. The main advantage in a densely lit club can simply be leaving many lights out.

For a matched experiment, keep the same camera and light identities where possible. Record followed, sent, admitted, tile candidates, actual nonzero contributions and shadow samples. Gather histograms for opaque and blended fragments separately. A cheap `light tiles` pass does not imply cheap lighting. The loops execute inside resolve and Mac OIT color.

| Test | Fixed | Change | Interpretation |
|---|---|---|---|
| A | Same admitted light identities, shadow detail 2 | Projector map limit 4 → 2 → 0 | Measures map production and shadow lookup together |
| B | Projector shadows off, same content | Light limit 256 → 64 | Measures the cost of removed lighting |
| C | Same admitted lights, order and shadows | Intersect tile mask with exact per-bin membership | Measures avoidable candidate checks at equal lighting |
| D | Same scene and camera | Repeat A with avatars excluded diagnostically | Attributes the incremental caster cost of crowds |

For C, each bin can hold a bit per admitted light whose conservative depth interval intersects it. At maximum capacity 64 × 32 × 4 bytes is 8 KiB per view before alignment. AND the corresponding word with the existing tile word inside its current range. Preserve order and all light reach rules. Only pursue this if many candidates inside the current contiguous range fail depth. An extra load can lose time on sparse scenes. Keep special eye lighting and user-prioritized lights consistent.

For projectors, inspect the **actual** selected map sizes, coverage, unique caster counts and moving triangles. Losing two small empty maps can have negligible impact. Losing two large crowd-facing maps can be substantial. A cached projector must invalidate on projection, caster motion, alpha, texture or UV changes and newly required coverage. A stationary lamp alone does not make its shadow static.

## 7. AO can dominate independently of crowd size

The native settings conversion in `indra/newview/asrviewer.cpp` is easy to misread. `RenderDeferredSSAO` gates AO. `RenderAOTechnique = 0` forces quality 1, regardless of `RenderGTAOQuality`. Technique 1 uses effectively unlimited thickness. The finite-thickness path uses `ASVBAOThickness`. `asratmosphere.h` supplies four steps. The measurement loop in `shaders/asrAmbientOcclusionC.glsl` samples both sides of each slice.

| Effective quality | Cell grid | Slices | Maximum side iterations per cell | At 1920 × 1080, before early exits |
|---|---|---:|---:|---:|
| Basic or 1 | Half each axis | 3 | 24 | 12,441,600 |
| 2 | Half each axis | 4 | 32 | 16,588,800 |
| 3 | Full | 4 | 32 | 66,355,200 |
| 4 | Full | 9 | 72 | 149,299,200 |

These are loop counts, excluding setup, blur and reconstruction. They are neither texture transactions nor elapsed time. The eight-iteration half-resolution comparison has 4,147,200 sample iterations at the same dimensions. The algorithms do different work per iteration. A 3× difference in nominal iterations at basic quality cannot be read as a 3× speedup. Changing quality 2 to 3 quadruples the grid while retaining the same angular count.

Both backends allocate two R8 targets. Measurement and horizontal and vertical blur are performed without a temporal history. Half-resolution reconstruction in `shaders/asrSceneResolve.glsl::ambientOcclusion` uses depth. Compare AO off, basic, quality 2, 3 and 4 with the same camera and technique where applicable. Log effective grid, eligible cells, blur radius and internal render size. Include resolve and pyramid costs where they change. Separate measurement from each blur direction in profiling.

At fixed quality, first investigate tiles containing no valid surfaces and repeated depth fetches in the blur. A skipped tile must produce the correct unoccluded value and remain available to neighboring blur footprints. Do not reuse stale target contents. For a lower-cost preset, test half-resolution measurement with edge-aware reconstruction against thin rails, hair masks, feet on floors and distant geometry in motion. A static image will miss shimmer and halos during panning.

## 8. Hair, glass and the cost of ordered transparency

Sorted blending avoids maintaining an exact per-pixel layer list. A more careful variant groups rigged faces by skeleton and object, uses a private depth copy, processes covered and fringe fragments separately, and exports sufficiently covered depth to the scene. That still incurs sorting, repeated draws and overdraw. Intersecting surfaces can yield a different result from per-pixel ordering. There is no general reason for every hair style to be faster with that approach.

AyaneStorm uses Mac OIT on both native backends. `shaders/asrSceneMacOIT.glsl`, `asrSceneMacOITResolveC.glsl` and the gate in `asrSceneCullC.glsl` show how the passes divide the work.

1. Keys count fragments and use atomic insertion to maintain four sorted depth slots.
2. The gate suppresses the tail draw when no pixel needs it. A single deep region can enable another traversal of the blended lists. The tail accumulates optical depth and moments for the relevant fragments.
3. Color evaluates visibility and lighting, accumulates weighted contributions and reports texture demand. Fully hidden layers can still affect optical depth and feedback.
4. Resolve operates on tiles identified by the keys pass.

At 02:28:38 keys took 0.798 ms, gate 0.005, tail 0.688, color 4.874 and resolve 0.139. Color alone contributed about 75% of this group. Eliminating the entire tail could save at most its measured pass cost in isolation. Reducing the number of submitted hair layers, projector samples or light candidates can affect the dominant pass.

**First test at unchanged output.** Record shaded versus rejected fragments, layer-count histograms, tail pixels and their screen coverage, blended cluster count, and lights tested per shaded layer. Split diagnostic counters by hair and attachments where material identity permits. Repeat with local lights disabled and with only projector shadows disabled. Preserve all alpha values and depth ordering in these tests.

If tail pixels are sparse, generate a conservative screen mask after keys and compact only clusters whose projected bounds touch it. Include near-plane intersections, pixel expansion and uncertain bounds. A false positive wastes work, a false negative changes transmittance. This needs a new reduction and list build, so measure their combined cost against the existing gate. Keep the existing path when coverage is dense. Do not classify soft hair or glowing cloth as hard masks merely to improve a timing.

## 9. Smoothness, scene updates and residency

Steady GPU time, frame delivery and time to display newly arrived content are distinct outcomes. A renderer can feel faster during arrival by bounding synchronization and worker uploads even if its steady GPU time is unchanged.

### Existing work and remaining differences

| Area | AyaneStorm evidence | What to measure next |
|---|---|---|
| Render thread | `asrrenderthread.h` publishes the latest state and distinguishes rendered frames from new states | Ratio of new states to frames, state age, input latency, main-loop and render-thread p99 |
| World updates | `asrworld.cpp::visitSharperTextures`, `updateLods` and `sweepObjects` each have a 1 ms budget | Aggregate elapsed time and oldest pending visible item. Independent budgets can accumulate |
| Texture demand | `asrworld.cpp` tracks detail limits, pressure and near range. `asrtexturecache.cpp` maintains a disk cache | Bytes requested and resident per avatar, cache hits, repeated eviction and promotion, time to sharp near surfaces |
| Scene staging | Vulkan copies scene writes into mapped staging and flushes. Metal copies into shared staging. Both have overflow paths | Bytes copied, region count, overflow size, time in scene update versus staging and buffer growth |
| Reflection probes | `asrprobes.h` defines 64-texel faces, a capture choice and up to four additional relights | Capture, shadow and relight time separately, refresh age and number of faces actually rendered |

A bounded alternative stages large decoded assets directly in worker-owned slices, batches small writes and amortizes probe capture at one cube face per frame. These mechanisms target bursts. They do not automatically improve the 13 ms moving draw. AyaneStorm already has worker jobs, texture compression, a disk cache, selective updates and probe scheduling. Determine whether the incremental difference is material.

For a staging experiment, reserve a bounded slice before writing, publish only complete data with a generation and destination, and retire it after GPU completion. Discard superseded generations safely. Keep a bounded fallback when space runs out. On Vulkan respect noncoherent flush alignment and queue ownership. On Metal retain the shared buffer until the consuming command buffer finishes. Measure CPU copies and memory peaks separately. Unified memory does not remove synchronization or the CPU copy visible in the current path.

For crowds, distinguish source geometry, simplified shadow chains, deformed copies, table capacity and retired allocations. Log live versus reserved bytes before arrival, at peak, after leaving and after revisiting. A cache that grows through a second region can turn a fast first visit into a stuttering second visit. The [crowd FPS handover](ayanestorm-new-renderer-crowd-fps-handover.md) records an earlier pressure incident. Treat it as a reproduction case, without assuming the same issue persists.

## 10. Measurement plan for Vulkan and Metal

### Keep the workload reproducible

Use a frozen scene for geometry attribution and a repeatable camera path with animation for user-visible performance. Run each backend on the same hardware as its own baseline. A Windows discrete GPU and an Apple integrated GPU are separate experiments. Record build identity, effective settings, GPU, driver or OS, internal and output dimensions, render scale, AA, presentation mode, frame limiter, shadow resolution and interval, light and projector caps, AO layout, draw distance, probes and visible avatar policy.

### Workloads and controls

| Scene | Primary discriminator | Required control |
|---|---|---|
| Empty interior, large flat surfaces | AO and resolve | Fixed occupied pixels, sweep internal resolution |
| Open terrain with little occlusion | Fixed cost of cull and depth pyramids | Repeat with many occluders and identical geometry |
| Crowd in direct sunlight, no projectors | Sun duplication and LOD | Capture due masks and per-view triangles |
| Same crowd under moving projectors | Local shadow and lighting cost | Fixed sun, repeat 0, 2 and 4 maps |
| Close hair and layered glass | Transparency overdraw | Same pose, same lights, sweep pixel coverage |
| Rapid turn through a crowd | Retest, picture refresh and state age | Track stale pictures, holes and promotion latency |
| Two busy regions and return | Uploads and residency | Separate first arrival from a warm revisit |

Use an initial warm-up through stable residency, then multiple equal-duration runs in alternating order. A practical starting point is five 60-second runs per condition. Report median, p95 and p99 frame intervals, worst stalls, CPU critical path, GPU wall time and new-state rate. Keep raw per-frame samples. The periodic smoothed log cannot supply percentiles. Use separate audit and timing runs. Compare images at identical pose and exposure and inspect moving video for flicker, missing shadows, stale avatars, alpha ordering and changes in illumination.

### Backend-specific timing

- **Vulkan.** `asrdevicevulkan.cpp` writes timestamp queries at graph boundaries using the all-commands stage. Retain the query frame ID with its counts. Measure queue submission, acquire and presentation waits independently. Verify that a faster draw did not merely move time into list construction, barriers or copies.
- **Metal.** `asrdevicemetal.mm` collects pass and vertex samples when available and checks freshness for skipped work. Encoders can overlap. Use the completed command buffer's GPU end minus start for its elapsed interval, and the full frame span if multiple buffers participate. Never sum overlapping pass intervals into an FPS estimate. Check attachment stores and reloads for any proposed depth transfer.
- **Both.** Group frames by actual due masks. Report ordinary frames, cascade 2 updates, all-cascade updates and resets separately, then weight by observed frequency. Do not add independent per-cascade peaks. For animation, track newly published world states as well as presentations.

The existing test entry point is `indra/asrenderer/test/asrtestmain.cpp`. Use `--avatar-sweep --shadow-chain` to exercise a separate shadow chain and `--shadow-main-only` for the disconnected control. Simply dropping `--shadow-chain` can change available camera LODs. Start with explicit viewer values `--shadow-lod-texels 8 --shadow-interval 66`. Repeat with interval 0 to expose duplication when all views are due. Use `--audit` for attribution. Match shadow scale and resolution separately. The artificial mesh distribution cannot replace a live club test.

### Decision order

1. **Establish matched settings.** Measure light limits, projector maps, AO and internal resolution independently. Repeat with the same number of live avatar meshes. This isolates differences bought by drawing less content.
2. **Measure the crowd ceiling.** Exclude distant meshes diagnostically, then restore their shadows and camera geometry independently. If the gain is large, evaluate a bounded picture mode with an explicit refresh-age target.
3. **Preserve live geometry where required.** Audit view ownership and choose the least expensive admissible mesh for actual demand. Measure redundant opaque coverage before attempting cross-cascade depth transfer. Keep the current threshold as the control.
4. **Follow the measured bottleneck.** Test indexed opaque depth on vertex-bound hardware, tighter light membership on lighting-bound scenes, and AO measurement or blur in sparse scenes. Keep Mac OIT ordering intact when testing transparency improvements.
5. **Validate under motion and memory pressure.** Accept an equal-quality change only if total frame time improves beyond run-to-run variation, tail latency stays acceptable and image discrepancies are understood. Report an explicit quality mode separately.

The strongest evidence supports reducing repeated moving geometry on both GPUs. The strongest explanation for a large apparent crowd advantage is that much of that geometry may never enter the frame. Only matched live-mesh counts, effective lighting budgets and per-view measurements can distinguish those two effects.


