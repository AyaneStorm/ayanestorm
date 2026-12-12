# New renderer audit — shadows, materials, reflection probes and ambient occlusion

12 December 2026 · chanayane@firestorm · ayanestorm-normal

## Findings in priority order

Fixed on 12 December 2026: R1, S3, S4 and the light-switch part of S2. asrenderer_test passes on Vulkan and Metal, and the viewer checks are pending. Each section says how its fix works.

Later on 12 December 2026 (asrenderer_test passes on Vulkan and Metal, viewer checks pending):

- **M1 fixed.** glTF faces carry `MATERIAL_FLAG_PBR`, metallic and roughness (the former `GpuMaterial::unused2`, same layout), the ORM map in `MATERIAL_MAP_SPECULAR` and the glTF normal map, each with its own transform. `LegacySurface` gains `pbr`, `metallic` and `roughness`. Lit glTF uses GGX with Smith visibility for the sun, moon and local lights (`surfaceHighlight()`), albedo times one minus metallic (`surfaceAlbedo()`), and the probe reflection at its roughness weighted by Karis' split-sum fit. ORM red scales the ambient occlusion. Resolve and Mac OIT share it. Probe captures still light glTF as diffuse (R4). **Tested** with `asrenderer_test --scene --closeup BODY --blade sphere DIR` (or a mesh OBJ instead of `sphere`). DIR holds raw RGBA `colorN`, `normalN` and `ormN` files, made from the workspace's `pbr` sets Metal046A, Metal048A (gold) and Metal003. The five spheres are three metals, set 2 as a dielectric, and set 2 as a plain legacy control. Metals show tinted mirror-to-blurred reflections and no diffuse. The dielectric matches the legacy control everywhere but its highlight. A staircase self-shadow terminator on the diffuse spheres comes from the sphere's coarser shadow LOD, not the material (open, with the avatar self-shadow item).
- **S5 changed and tested.** Blended casters follow OpenGL's thresholds (none below 0.05, solid from 0.88), with a 4×4 ordered dither in between in place of OpenGL's fixed half. The study's note on OpenGL's crawling columns was tested, not assumed: `asrenderer_test --scene --closeup BODY --closeup-hair OBJ RGBA --closeup-hair-blended` (new switch), one hairstyle (the test file packs six style variants; one was extracted), fitted on the head (crown on crown, authored scale), fixed camera on face and shoulders, shots at 2 s and 2.5 s while the body sways. No blotches. Flicker between the shots, as mean absolute difference, hard cut then dither: face 2.29 and 2.24 (1123 and 984 pixels changing by more than 12), neck and shoulders 1.37 and 1.41 (1972 and 1863). The dither gives softer partial shade under the fringe and on the shoulders. Hair alpha is mostly near 0 or 1, so the gain is on uniform panes (30% glass casts nothing with the cut). A glass-pane test is still to do.
- **M1 local lights:** point lights and projectors on glTF faces are scaled by 3.25 / π, as OpenGL's `pbrPunctual()` at 3.25, and a projector's PBR highlight is clamped at 10, not 1.
- **M3 checked, no change.** OpenGL also reads the specular colour and environment only with a specular map (`llvovolume.cpp` registerFace), and draws alpha-pass faces with the blend shader mask, so alpha is coverage there, as in Mac OIT.
- **S8 checked, no change.** Moving views are redrawn every frame, and the pool grows from the overflowing frame's demand, so a left-out moving view lasts one or two frames after an arrival. Near cascades are admitted first.
- **S1, sun and moon:** no change. The moon casts once the sun's disc is below the horizon. While the sun is up, the moon's unshadowed light is far below what can be seen.
- **M2 deferred.** Triplanar terrain in 64² probe faces would not show. Per-layer PBR terrain is a feature of its own.

| Priority | Finding | First action |
|---|---|---|
| P1 | M1. glTF faces lose their PBR response in both opaque and blended lighting. | Carry the complete material through the viewer, scene store and both shading paths. |
| P1 | R1. Probe captures cut holes in opaque surfaces. Their shadow maps do the same. | Pass the instance mask flag and restrict alpha testing to masked faces. |
| P1 | S1. Local lights and projector shadows are absent from world shading. Only one celestial light casts camera shadows. | Establish direct lighting parity before adjusting ambient or AO to compensate. |
| P1 | S2–S4. Moving shadows lag, filter selection jumps, and cascade blending loses blur information. | Fix the two filter defects, then compare normal cadence with every-frame updates. |
| P2 | R2–R6. Static captures, coarse visibility and hard limits explain missing reflections and indoor light leaks. | Expose capture contents, age and contribution before changing placement. |
| P2 | A1–A5. AO controls select approximations. Thin geometry and blended surfaces have inconsistent coverage. | Test depth sampling and upsampling separately from lighting. |
| P2 | M2–M4 and S5–S8. Terrain, alpha, normal handling and lighting differ between passes. | Use the same small reference scenes across passes and backends. |

**Scope.** Static review of the viewer bridge, native render graph, Vulkan and Metal scheduling, shared shaders and current viewer timings. The baseline is the visual parity goal in [renderer requirements](ayanestorm-new-renderer-requirements.md). No build, rendered comparison or GPU capture was performed. Defects below follow from the code. Gaps describe missing behavior, including deliberate simplifications. Risks describe predicted artifacts requiring reproduction. The log establishes costs only.

Source references use `N` for `indra/newview`, `R` for `indra/asrenderer`, and bare shader names for `R/shaders/*.glsl`. Line numbers refer to this checkout.

## Why cascaded shadows are expensive here

**Start with moving geometry.** Across the 20 summaries detailed below, explicitly timed shadow work took a median **6.53 ms**, or **32.5%** of timed GPU work by median per-sample share. This was the largest measured group. A majority of GPU time still went elsewhere. The median static shadow draw was only **0.058 ms**. Making that draw free would barely affect this scene.

| Timed work | Median ms | Range ms |
|---|---:|---:|
| Moving reach, layout, cull, groups, shadow-only vertex skinning and draw | 4.97 | 3.70–5.41 |
| Sun shadow evaluation, blur and contact | 1.18 | 1.10–1.27 |
| Fit, static reach/layout, demand, shadow groups, receivers, shift, static draw and store | 0.38 | 0.35–0.64 |
| All named shadow work | 6.53 | 5.44–7.00 |
| Share of timed passes | 32.5% | 30.9–33.3% |

Computed by summing pass names containing “shadow” inside each record, then taking medians. Group medians need not sum to the total median. `N/asrworld.cpp:4731–4747` sums timed passes. `R/asrdevice.h:374–385` smooths each with weight 1/64 for new measurements. Cluster counts are separate snapshots. Some caster processing shares main culling and skinning, OIT does its own shadow lookups, and probe shadow maps run inside probes. Conversely, sun shadow evaluation supplies normals for AO too. The table cannot predict the exact gain from disabling shadows.

### Where the work multiplies

1. **The cache saves static rasterization.** `asrShadowShiftF:20–37` restores cached depth and clears dirty tiles. Vulkan then stores full due layers before drawing movers (`R/asrdevicevulkan.cpp:4855–4926`). The two nearest maps are due every frame. At 2048² D16 that is 16 MiB of depth payload for the two-layer store alone, excluding reads and restoration. The working and cached four-layer arrays occupy 64 MiB combined at that size. The measured shift and store costs are comparatively small.
2. **Stationary avatars still qualify as moving casters.** `asrSceneCullC:443–450,726–794` includes bound geometry and animated alpha, in addition to moving objects. At 01:02:15 the log reports 76 moving instances alongside 16,077 skinned faces, 10,314 with a shadow twin. Having a simplified twin does not establish that it was selected. Shadow-only vertex work is requested where the camera has not already requested it (`asrSceneCullC:529–531`).
3. **One submission can render geometry repeatedly.** A passing cluster gets one list entry per surviving cascade (`asrSceneCullC:485–531`). The vertex shader selects a layer, fetches each triangle corner and collapses spare bucket triangles (`asrSceneVisibilityVertex:35–82`). Fewer draw calls do not eliminate per-cascade transformations or rasterization. The median moving count was about 477,303 entries against zero median static entries. At 01:02:15 there were 493,734 moving shadow entries versus 284,667 camera entries. Of the shadow entries, 323,842 were opaque, 88,704 masked and 81,188 blended. About 34% went through alpha testing and feedback. These counts do not measure fragment cost or unique casters.
4. **Receiver culling is conservative.** `asrShadowReceiversC:39–97` and `asrSceneCullC:303–329,571–609` mark a 32×32 tile grid per map, including blended bounds. The safety margin is 39 texels each way (26 filter + 13 offset). At 2048² a tile spans 64 texels. A single receiver can mark several tiles. The moving test accepts overlapping projected bounds without a per-tile receiver depth interval. Crowds can leave most tiles active. Reducing the margin blindly risks missing valid blockers.
5. **The finest intersecting map controls shadow LOD.** `asrSceneSkinC:197–241,302–312` chooses one twin LOD using the first overlapping light-space window, even if a coarser cascade is the only one with relevant receivers. Full-detail skeletons bypass the twin. Measure how frequently fine geometry reaches only coarse receivers. Per-cascade LOD could add skinning work and seams, so test a single LOD chosen from relevant cascades first.
6. **Filtering adds a separate screen cost.** `asrShadow:55–137` can issue 16 central gathers, eight search gathers and 16 disc gathers per lookup, up to 40 before cascade overlap. OIT can repeat this per shaded fragment. Optimizing PCSS alone leaves the dominant moving draw, culling and skinning costs intact.

### Optimization order and acceptance checks

| Order | Experiment | Decision signal |
|---|---|---|
| 1 | Collect per-cascade moving triangles, repeated triangles, selected twin ratios, occupied receiver tiles, alpha-tested entries and omitted views. Split near-only, third-due and all-due frames. | Existing triangle counters require the audit flag (`asrSceneCullC:519–527`, `R/test/asrtestmain.cpp:3914–3917`). Sample briefly because contended atomics perturb timing. Measure normal timing separately. |
| 2 | Hold camera, crowd and EEP fixed. Compare ASRendererShadowLodTexels 8, 12 and 16 at fixed resolution. Then restore 8 and compare RenderShadowResolutionScale 1 and 0.5. | Track draw, cull, skin and triangles together. Resolution changes also change world texel size, LOD and culling. A gain alone cannot prove fill-rate saturation. Check fingers, footwear, hair and silhouette motion. |
| 3 | Tighten receiver rejection before skin demand. Prototype conservative light-space receiver depth bounds per tile and compare smaller tiles only where coverage is dense. | Reject a caster only when it cannot shadow any covered receiver. Include blended bounds, offsets and split overlap. Require lower total GPU time and no missing off-camera casters. |
| 4 | Choose simplified geometry against actual receiver demand. Measure opaque and alpha-tested draws separately before optimizing feedback or adding special hair handling. | Track submitted corners versus real triangles, moving draw time and additional skin work. Keep masked silhouettes stable and avoid visible LOD switches. |
| 5 | Reduce filter work only after S3/S4. Compare a fixed tent against the current filter and measure OIT color as well as sun shadow time. | Quantify lost softness, shimmering and frame time. Verify AO normals still work when directional shadows are disabled. |

Do not start by slowing every cascade. The first two already carry close moving contacts, while the farthest already waits one second. A longer interval risks more visible lag and leaves most near work intact. For a clean baseline compare RenderShadowDetail 0 and 1 with unchanged AO, probes and camera, including both stationary and moving crowds. Record raw frame times around arrivals and full redraws because the smoothed summaries conceal spikes.

## Materials

### M1 — glTF stops at base color · gap

- `N/asrworld.cpp:1522–1562` reads base texture, linear factor, base transform, sidedness, alpha mode and cutoff. The legacy branch alone fills lighting maps. Compare `N/llfetchedgltfmaterial.cpp:95–143` for the OpenGL inputs.
- `R/asrscene.h:1133–1159` defaults specular, glossiness and environment intensity to zero. `R/asrscenestore.cpp:420–439` packs legacy parameters. `asrSceneResolve:900–911` and `asrSceneMacOIT:246–255` construct a LegacySurface. The linear color flag controls tint conversion. The PBR Neutral tone mapper operates after lighting.
- Metallic and roughness factors, packed occlusion/roughness/metallic channels, glTF normal and emissive maps, emissive color and independent transforms never reach this shading model. A metal and a dielectric with the same base data can render identically. A fully metallic face gets diffuse lighting, no material-driven highlight and no specular probe reflection. Probe **ambient** can still affect it. Glow drives bloom and cannot reproduce emission.
- Fix the material discriminator, defaults, material sharing key (`N/asrworld.cpp:1057`), texture tracking and feedback, GPU layouts, scene serialization and both shader consumers together. Keep color textures and linear data maps distinct. Test factor-only overrides, missing maps, independently transformed maps, mirrored tangents and alpha modes. Changing probe brightness cannot restore absent BRDF inputs.

### M2 — terrain loses authored information · gap

`N/asrworld.cpp:3840–3908` passes layer colors, base transforms and textures. Paint maps explicitly fall back to height blending. `asrSceneResolve:563–649,873–875` supports triplanar color but lights the result as diffuse terrain. There is no per-layer PBR normal, ORM or emission response. `asrProbeF:38–53` projects layers from above even when the camera uses triplanar sampling. Compare a painted path and steep rock wall in the scene and in a nearby shiny sphere.

### M3 — legacy parameters and alpha behave differently across paths · parity risk

`N/asrworld.cpp:1445–1505,1565–1608` supports legacy bump, normal, specular, fullbright, emissive alpha and animated UVs. Explicit specular color, exponent and environment are read only with a specular texture ID. The SKIP_BLENDING diagnostic converts blended faces to masks and can also suppress TE shininess on faces without material parameters (asrworld.cpp:1411–1419). Check which combinations can actually arrive from the viewer before changing fallback rules. A face tint below alpha 1 can route an emissive-alpha material into blending. There `asrSceneMacOIT:253` uses alpha for coverage and retains only fullbright emission, whereas `asrSceneResolve:908–909` uses alpha as an emissive mask. Compare with OpenGL using the same TE and texture.

### M4 — normals and lighting use different surfaces · risk

`asrSceneResolve:817–911` and `asrSceneMacOIT:222–255` choose shadow visibility and probe weights before applying the normal map. Direct lighting and reflection direction use the perturbed normal. This avoids moving the geometry bias with every bump, but a mapped normal facing the light cannot recover a shadow term already forced to zero. Test grazing light on smooth skin, mirrored objects and two-sided leaves. Separate normal orientation errors from shadow bias using views 1 and 10.

## Shadows

### S1 — light coverage and preferences · gap

`asrSceneCommon:631–637` and `asrSceneLighting:89–111` evaluate ambient, sun and moon. No local point or projected light contribution enters these paths. `R/asrdevicevulkan.cpp:376` and `R/asrdevicemetal.mm:321` collapse positive RenderShadowDetail values to four cascades. OpenGL enables projector shadow generation at detail above one (N/pipeline.cpp:12029). The native path lacks that pass.

`asrShadowFitC:116–136` picks the sun whenever its disc contributes, otherwise the moon. `asrShadow:244–251` leaves the other channel fully open even when both lights contribute. Probe relighting uses separate maps for both. Also, the cloud overlay in `asrSceneResolve:436` has no corresponding spatial cloud visibility term in surfaceIrradiance. Check a roof at twilight, a projector in a closed room and moving cloud cover independently.

### S2 — stale moving casters and mixed light directions · confirmed tradeoff

**Light switch fixed 12 December 2026 (viewer check pending).** When the casting light changes (sun, moon or none), `asrShadowFitC` sets `GpuShadowViews::forcedDue` (formerly `padding`, same layout) to every cascade for that frame. `shadowDueOf()` in `asrSceneCommon` returns `view.shadowDue | forcedDue`. The fit, `asrSceneCullC` (three places) and `asrShadowShiftV` use it, so no cascade keeps the other light's map. The steady-state cadence and the moving-caster lag are unchanged and remain open, pending the cost measurement below.

`R/asrscene.h:223–240`, `asrShadowFitC:141–172` and `asrSceneCullC:489,607–608` retain entire maps, moving casters included. At the shipped 66 ms interval, cascades 0–1 update every frame, 2 after 99 ms and 3 after 1000 ms, subject to frame boundaries and forced refresh. A caster moving at 2 m/s can travel about 20 cm or 2 m between scheduled updates. The split distances depend on the view.

The light direction also advances in 0.25° steps by default. A valid cascade that is not due can keep its previous light even across a sun/moon switch while readers use the new light identity. Test a fast pan, moving avatar and abrupt EEP change with interval and sun step independently set to zero. Prioritize invalidating all cascades on light identity changes. Measure the cost before increasing steady-state cadence.

### S3 — discontinuous soft-shadow transition · defect

**Fixed 12 December 2026 (viewer check pending).** `shadowCascade()` names the branch boundary `tentEnd = tentRadius + 0.5 * SHADOW_DISC_BLEND`. The disc weight is now `(radius - tentEnd) / SHADOW_DISC_BLEND`: it starts at 0 where the tent branch ends, so the result is continuous.

`asrShadow:112–137` returns the tent alone through radius = tentRadius + 0.75 texels. Immediately above that threshold the disc weight is already about 0.5 because the blend starts at tentRadius and spans 1.5 texels. Wherever the filters disagree the result jumps. Start evaluating the disc when its weight first becomes positive, or remap the interpolation to start at the actual branch boundary. Sweep a blocker slowly away from a plane with fixed camera and light.

### S4 — cascade overlap overwrites blur metadata · defect

**Fixed 12 December 2026 (viewer check pending).** In the cascade blend, `asr_shadow_sun()` keeps the first lookup's path and texel size. It blends them with the next cascade's by the same weight as visibility. The new `gShadowDisc` holds the disc's share (0–1) and `gShadowTexel` the blended texel. `storeSunShadow()` scales the screen-blur radius by `gShadowDisc`. Debug view 11 shows the path of the cascade with the larger weight.

`asrShadow:55–58,109–119,193–204` writes global path and texel size on every lookup. The next cascade replaces both values even when its blend weight is almost zero. `asrSceneResolve:46–63` uses only the last lookup to select screen blur. A mostly noisy disc can lose blur, or a tent can acquire the coarser radius. Return per-lookup blur information and blend it alongside visibility. View 11 also reports only the last path.

### S5 — blended shadows are binary · limitation

`asrShadowAlpha:22,68–84` cuts blended texture alpha times tint at 0.5. A uniform lit 49% pane casts nothing and a 51% pane casts a solid shadow. Fullbright blended casters force tint alpha to one (asrSceneVisibilityVertex:85–91), so an almost invisible fullbright pane with opaque texture alpha can cast a solid shadow. Layer count and transmission color disappear. Masked faces have their own threshold. ASRendererShadowMovingOpacity is obsolete (`N/app_settings/settings.xml:12097`). Do not infer active opacity accumulation from the presence of old shader files. Compare sheer fabric, layered hair and glass against a masked fence.

### S6 — contact and blur coverage · limitation

`asrContactShadows:18–27` uses 128 screen samples, 6 cm maximum reach, 3 cm thickness and 12 m view range. `asrSceneResolve:850–867` fades grazing contacts. Off-screen, hidden and blended-only depth cannot occlude this trace. OIT uses raw map visibility without the opaque screen blur or contact term. Expect differences at hairlines, screen edges and the range boundary. `asrSunShadowBlurC:48–80` uses depth slope without normal rejection, so similar-depth surfaces can exchange shadow.

### S7 — scale, bias and sparse blockers · risk

`asrShadow:25–33,47–60,91–114,143–151` uses a fixed angular radius for either light, a 20 m blocker-height scale, a 24-texel search cap, a minimum filter radius clamped to 2–12 texels and a normal offset tied to that minimum. Coarser cascades can detach contact and erase fine detail. The dense center and eight outer gathers can miss a thin blocker between them. Compare poles and lashes with contact disabled before changing bias. The last 10% of the configured reach deliberately fades to full light.

### S8 — overload drops entire views · observed

`asrSceneCullC:854–905` admits a cascade only if its demand fits the remaining list. Static and moving lists are separate. The retry check in `R/asrdevicevulkan.cpp:5233` concerns static demand. Record wanted versus drawn masks for both sides under crowd load. Missing moving shadows under pressure should be distinguished from a stale cascade. The log records 19 frames with at least one wanted moving shadow view omitted by 01:02:15 UTC and zero such static frames. Fifteen had already occurred by 00:55:55. These are cumulative frame counts (R/asrcullstats.cpp:77), not missing object counts. Inspect pool growth after arrival or teleport (R/asrscenestore.cpp:302–317).

## Reflection probes and indirect light

### R1 — opaque alpha is tested as a mask · defect

**Fixed 12 December 2026 (viewer check pending).** `asrProbeV` passes the instance's `INSTANCE_MASKED` flag to `asrProbeF` as a flat varying. The cutoff discard runs only for masked faces, as on screen. Opaque faces keep unused or emissive texture alpha, and the emissive channel is unchanged. Blended instances never reach probes (R2), so no other mode needs the test. Captures and probe shadows share the fix, since they share the shader.

`R/asrscene.h:1133` defaults alphaCutoff to 0.5. `N/asrworld.cpp:1528–1542` forces the glTF opaque **factor** alpha to one, leaving texture alpha intact. `asrProbeV:28–32,69–80` passes the material ID without the face's mask flag. `asrProbeF:57–63` discards every non-terrain sample below the cutoff. The same shader handles probe shadows. The main opaque path never makes that test.

A solid wall with unused zero texture alpha can therefore disappear from reflected color, depth, indirect lighting and probe shadowing. Legacy alpha used as an emissive mask can cut out precisely the non-emitting areas. Test a checkerboard alpha texture in opaque, mask, legacy none and emissive modes. Preserve the emissive channel while restricting discard to masked instances. Compare the captured depth as well as color.

### R2 — reflection content and quality settings · gap

- `asrProbeCullC:12–28,45–78` excludes skinned, skeleton-bound, moving, blended, HUD and shadow-twin instances. People, moving doors, glass and blended foliage can be absent from both reflection and probe shadow. Small projected objects are culled, shadow casters below 0.25 m radius are excluded and the capture uses its own LOD selection. Overflow past 131,072 cluster-layer entries reports DROP_PROBE and drops entries.
- `N/asrworld.cpp:1666–1695` excludes mirrors and attachments as probe sources and carries no dynamic flag. `N/asrviewer.cpp:394–400` treats detail 0, 1 and 2 alike, despite static, dynamic and realtime labels. Level 0 disables local captures, 1 and 2 select manual only, 3 adds automatic placement. The advertised terrain/water distinction disappears. Compare `N/app_settings/settings.xml:14306–14399`, `N/llreflectionmap.cpp:250` and `N/llreflectionmapmanager.cpp:1511`.
- `R/asrprobes.h:20–49` and `R/asrprobes.cpp:298,451–454` cap GPU slots at 64 despite a 256 preference ceiling. With automatic placement, manual probes receive at most 75% of the limit, hence at most 48. A limit of one then permits zero manual slots. Capture faces are fixed at 64², with five filtered levels. Raising the OpenGL resolution preference cannot sharpen them.

### R3 — selection can leak or jump · risk

`asrProbeLighting:58–145,175–238` considers up to four manual overlaps in slot order. Boxes can replace spheres, but a stronger fifth box cannot replace four weaker boxes. A single box just inside its edge claims full coverage even at tiny weight because that weight is normalized. Membership uses the point displaced 10 cm along the normal, while parallax uses the original point. A thin wall can switch probe sets or extrapolate from outside the chosen volume. Rank by influence and test edge continuity before changing falloff.

Only manual probes receive box/sphere parallax. Automatic probes blend four grid corners using facing and blurred distance moments, with a 25 cm normal offset and 30 cm visibility allowance. The grid spacing is 16 m and depth is 16² per slot. Thin partitions can leak. Missing or rejected coverage returns sky even indoors. Test two adjoining rooms with distinct colors and a closed door. Log selected slots, weights and sky remainder on each side.

### R4 — captured lighting is simplified · gap

`asrProbeF:38–69` records base color, interpolated normal, emission scalar and distance. `asrProbeLightC:23–88,215–240` relights diffuse surfaces with sky ambient and two direct lights. It omits surface normal maps, specular response, local lights and recursive reflections. Rough levels blur the previous level with a fixed kernel. They are not calibrated for a metallic-roughness BRDF. Empty directions sample atmosphere or estimated ground. The camera's cloud overlay is absent.

Probe shadow maps are 384² over 64 m across, about 16.7 cm per texel. Outside 97% of the projected half-width the sample is fully lit, although capture reaches 128 m. Each light has four bits of stored visibility. Together with R2 this can put sunlight in a reflection of a shaded scene. Probe shadow generation has its own schedule independent of camera shadow detail.

### R5 — ambient controls override authored darkness · intentional divergence

`N/asrviewer.cpp:388–393` and `asrAtmosphereExposureC:155–162` implement a common daylight ambient floor. `R/asrprobes.cpp:116` clamps manual ambiance to at least 1, collapsing all values below one. OpenGL uses the maximum of the EEP minimum and probe ambiance (`N/llreflectionmapmanager.cpp:1147,1226`). Outside manual boxes, `asrProbeLighting:267–274` lifts dark ambient toward sky per channel by ASRendererProbeAmbient, default 0.5. Boxes bypass this lift. This can change brightness and tint crossing a boundary. Preserve the intentional global control while testing authored ambiance 0, 0.5, 1 and 2 in a sphere and a box.

### R6 — stale content and exposure changes · risk

`R/asrprobes.cpp:26–37,187–205,242–245,531–618` spaces captures by frame count. Changed content can wait 90 frames, recoloring 300 frames, before scheduling. At 30 FPS these are 3 and 10 seconds, with queue time additional. New captures and existing refreshes have different throttles. The next frame supplies shadows. Up to four additional probes relight per frame. Sunlight refresh uses about a 1° direction threshold. Moving the camera or changing EEP can expose a mix of old and new results.

`asrProbeLightC:223` stores exposed radiance and `asrProbeLighting:265–267,298` divides by current exposure. Until relit, an old slot is scaled by old/current exposure. Record per-slot exposure or store exposure-independent values with safe HDR range. Probe capture requests no texture feedback, so missing detail can persist until camera demand and a later capture.

## Ambient occlusion

### A1 — technique and quality controls · confirmed mismatch

`N/asrviewer.cpp:401–417`, `R/asratmosphere.h:106–120` and `asrAmbientOcclusionC:129–200` run one 32-sector visibility algorithm. Technique 0, labeled legacy SSAO, forces basic half resolution and fixed blur. Technique 1 approximates an endless occluder with 10,000 m thickness. Technique 2 uses ASVBAOThickness. The same radius and power settings affect all three. Legacy SSAO tuning, alternate GTAO backend and bent-normal output are absent here.

| Mode | Resolution | Slices × steps × sides | Maximum depth taps per measured cell |
|---|---|---|---|
| Basic or quality 1 | Half each axis | 3 × 4 × 2 | 24 |
| Quality 2 | Half each axis | 4 × 4 × 2 | 32 |
| Quality 3 | Full | 4 × 4 × 2 | 32 |
| Quality 4 | Full | 9 × 4 × 2 | 72 |

Positive denoise settings change blur **radius** to 2, 4 or 6 cells. Both backends dispatch one horizontal and one vertical blur regardless of the positive value (`R/asrdevicevulkan.cpp:4993–5011`, `R/asrdevicemetal.mm:2592–2610`). Basic forces radius 4. Quality 2 to 3 quadruples measured cells at the same tap count.

### A2 — the culling pyramid loses thin blockers · limitation

`asrScenePyramidC:5–7,79` stores farthest reversed depth. `asrAmbientOcclusionC:94–102,162–174` reuses it up to level 5. One sky texel can zero a footprint, and background depth replaces foreground rails, hair or fingers. The reconstructed point uses the requested ray even when another pixel supplied the depth. Compare full-depth taps against the shared pyramid on a thin pole and a railing. Prefer finer early taps or an AO-specific depth reduction if measured error warrants its bandwidth.

### A3 — half-resolution reconstruction can invent coverage · risk

`asrAmbientOcclusionC:51–54,107,209–242` samples the first pixel of each 2×2 block and blurs by depth slope with 1.5% distance tolerance. `asrSceneResolve:73–110` uses positive reciprocal weights even if every neighboring cell belongs to another surface. With no matching sample, normalization still imports unrelated AO. Blur and upsampling lack normal rejection. Test a one-pixel foreground strip translated by one pixel, a sharp crease and a silhouette over sky. Compare quality 2 against 3 with blur disabled. Add a confidence fallback or selective full-resolution resolve for unmatched depths.

### A4 — range, stability and screen edges · limitation

`asrAmbientOcclusionC:27–39,114–135,162–200` caps reach at a quarter of image height, fades between 2 and 6 pixels, skips off-screen samples and repeats a 4×4 pattern. There is no temporal history in this pass. World-space radius shrinks near the camera, edges lose occluders and moving fine details can crawl. Check slow pans and varying FOV. The snapshot plan in [AO notes](ayanestorm-new-renderer-ao.md) requires whole-image coordinates. This shader uses view size and local cell coordinates. Verify overlap and pattern alignment if tiled captures use separate views.

### A5 — AO coverage differs by material · gap

`asrSceneResolve:46–63,869–911` uses pre-map normals for AO and applies it to terrain and opaque/masked surfaces. `asrProbeLighting:31,242–274` attenuates combined sky/probe diffuse. `asrSceneLighting:101–119` attenuates legacy glossy response separately but leaves the explicit environment mix outside that attenuation. Bright reflections in an occluded corner can survive. Direct sunlight and emission should remain separate from diffuse AO.

OIT comes after AO (`R/asrscenegraph.cpp:297–304,377–398`). Blended layers neither contribute depth to this AO nor set gAmbientOcclusion, which defaults to one. Hair cards can look disconnected from skin. Avoid applying the background pixel's AO directly to transparent foreground layers. Material-authored occlusion is independently missing under M1.

## Measured cost and validation

**30 FPS cap reported by the user.** The renderer sleeps before renderFrame (`R/asrrenderthread.cpp:529–536,629`). Vulkan timestamps bracket the scene passes (`R/asrdevicevulkan.cpp:5352–5371`), excluding that sleep. The 6.53 ms shadow median uses about 19.6% of a 33.33 ms frame budget. The 32.5% figure uses timed GPU passes as the denominator. Treat these as capped-session results. GPU clock changes and time-based cascade scheduling can change costs when uncapped. At steady 30 FPS a 99 ms update is due roughly every third frame, at 60 FPS every sixth. Use matched uncapped samples for throughput comparisons.

20 nonzero GPU summaries in AyaneStorm.log, 12 December 2026, 00:55:55–01:02:15 UTC. Medians of logged summaries in milliseconds, not frame percentiles. Scene, resolution and preferences were uncontrolled. Costs embedded in resolve and OIT include probe and material evaluation.

| GPU total | AO | Moving shadow draw | Moving cull | Shadow skin | Sun resolve | Sun blur | Contact | Probes | Resolve | OIT color |
|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| 20.76 | 3.34 | 3.09 | 0.95 | 0.65 | 0.69 | 0.30 | 0.19 | 0.30 | 1.79 | 2.38 |

AO and moving shadow draw each took about 15–16% of median GPU time. Profile them first. The probe pass median hides capture spikes. Probe storage is allocated at fixed capacity even with reduced count (`R/asrdevicevulkan.cpp:1585,1749–1781`, `R/asrdevicemetal.mm:754–827,1045`). The 64 surface sets alone use 18 MiB and the atlas 12 MiB before work lists, depth, shadows and staging. Measure sparse and dense scenes before changing capacities.

### Uncapped follow-up, 12 December 2026

The renderer counted 3,055 frames in the minute ending 01:11:49 UTC, about 50.9 FPS. Two earlier minutes ending 01:08:49 and 01:09:49 recorded 1,800 and 1,801 frames. The intervening minute recorded 1,822 and likely contains the switch. Use ASRenderer logFrameStats for this comparison (`N/asrviewer.cpp:485`, `R/asrrenderthread.cpp:660`).

| Three GPU summaries per window, medians | Capped 01:09:59–01:10:39 UTC | Uncapped 01:10:59–01:11:39 UTC |
|---|---:|---:|
| Timed GPU passes | 18.81 ms | 19.31 ms |
| Named shadow passes | 6.33 ms | 5.94 ms |
| Shadow share | 33.35% | 30.72% |
| Moving shadow work | 4.81 ms | 4.36 ms |
| Moving shadow draw | 2.96 ms | 2.57 ms |
| Moving shadow cull | 0.95 ms | 0.96 ms |
| AO | 3.25 ms | 3.39 ms |

Moving casters remain the largest shadow expense. The camera position matched through the first uncapped sample, then changed. Skeleton counts fell from 86–88 to 83–84. Moving shadow entries ranged from 396,700 to 1,210,820 uncapped. The cumulative moving-view omission count stayed at 19. This corroborates the priority of moving geometry. The sample cannot isolate a speedup caused by removing the cap.

### Minimal regression sequence

1. Lock camera, resolution, EEP, exposure and texture residency. Capture OpenGL and native with identical content. Record backend, settings and frame timings. Change one variable per pair.
2. Use a single material board with gray dielectric, polished metal, rough metal, normal-only, emission-only, ORM-only and alpha checkerboards. Verify base color first, then highlights and reflections. Include one blended and one mirrored copy.
3. Put the board in adjoining closed rooms with one box and one sphere probe. Verify capture alpha, wall leakage, dynamic exclusions and EEP transitions. Wait through a refresh and record first-correct-frame latency.
4. Move one avatar and one thin caster across each cascade. Compare interval 66 versus 0, then sun step 0.25 versus 0. Check the filter transition, blur and contact independently. Repeat under crowd load with wanted/drawn masks.
5. Pan across a floor corner, rail, avatar face and alpha hair. Compare AO off, quality 2, 3 and 4 with fixed thickness and denoise. Check an open plane remains white in AO view. Repeat on Vulkan and Metal. Record GPU medians and worst refresh frames separately.

**ASRendererDebugView** in `asrSceneCommon:468–484` and `N/asrworld.cpp:4227` supports more values than the settings description lists. Use 1 normals, 2 albedo, 3 alpha, 6 no environment, 7 no highlight, 8 cascades, 9 no contact, 10 shadow cause, 11 filter, 12 contact mask, 13 no probes, 14 no probe ambient, 15 no probe reflection and 16 AO. Restore 0. View 5 disables occlusion **culling**. Use RenderDeferredSSAO to disable AO. View 10's yellow branch checks the triangle facing, but `sunMoonShadow` currently ignores its seen argument. Treat yellow as a diagnostic hypothesis. OIT only explicitly recolors alpha mode, so blended layers may cover debug output.

**Useful instrumentation still missing from these views.** Show final per-cascade update age and blur radius, per-pixel probe IDs and sky fraction, slot age and capture depth, raw versus filtered AO, and the decoded PBR channels once implemented. These distinguish lighting errors from missing data without repeated rebuilds.
