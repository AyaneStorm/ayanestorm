# New renderer: ambient occlusion (GTAO, VBAO)

Status: batch A written 10 December 2026; tested in `asrenderer_test` on Vulkan and Metal (0 validation errors); viewer unbuilt. Differences from the plan below:
- Every tier takes 4 steps: Medium and SSAO 3 slices, High and Ultra 4, Cinematic 9. The blur is 8 cells wide by default, a multiple of the 4 by 4 noise, so no grain is left (the user's complaint about OpenGL's).
- Measured at 1080p: 0.05 ms by default, 0.20 Ultra and 0.38 Cinematic on the 3080 Ti; 0.53 ms by default and 2.5 Ultra on the M4.
- Sharp reflections are not dimmed; glossy ones are.
- Same change, probes: in a manual box `ASRendererProbeAmbient` keeps no sky, and a box is found even past four overlapping spheres.
- Not followed yet: the legacy thickness compensation and bent normals (batch B).
- Debug view 16 shows the occlusion alone; `asrenderer_test --ao 0` to `4`.

Step 2's open item in [ayanestorm-new-renderer-p4-plan.md](ayanestorm-new-renderer-p4-plan.md), placed after probes.

## Goal

Darken the ambient light in corners, folds and under objects, at the scale probes cannot see (under about 2.5 m). Cheap enough for crowds; correct in every frame, with no history.

## What exists

- **OpenGL mode** has legacy SSAO, GTAO and VBAO (`asGTAOCommonF.glsl`; plans `ayanestorm-gtao-implementation-plan.md`, `ayanestorm-vbao-implementation-plan.md`). Its VBAO is calibrated so that an infinite thickness gives GTAO.
- **New renderer:** ambient comes from `probeAmbient()` (`asrProbeLighting.glsl`), environment from `probeReflection()`. Nothing dims them locally. Contact shadows already cover the sun and moon.
- **Depth pyramid** (`pyramid final`): each level keeps the farthest depth. GTAO's own depth mips average the depths near the farthest, so the pyramid can replace them.
- **Smooth normals:** the `sun shadow` pass already rebuilds each pixel's normal before the resolve, then drops it.

## Method

**VBAO, one shader for every technique.** It handles SL's thin geometry (railings, hair strands, plants), where GTAO treats every object as an endless wall.

| `RenderAOTechnique` | New renderer |
|---|---|
| 0, SSAO (default) | VBAO, half resolution, 2 slices of 3 steps |
| 1, GTAO | VBAO with infinite thickness, at `RenderGTAOQuality` |
| 2, VBAO | VBAO with `ASVBAOThickness`, at `RenderGTAOQuality` |

| `RenderGTAOQuality` | Resolution | Slices x steps |
|---|---|---|
| 1 Medium | half | 2 x 3 |
| 2 High | half | 3 x 3 |
| 3 Ultra | full | 3 x 3 |
| 4 Cinematic (default) | full | 9 x 3 |

Technique 0 ignores `RenderGTAOQuality`: its default is Cinematic, and the panel hides it under SSAO, so default users would pay for it unknowingly.

## Passes

1. **`sun shadow` (existing)** also stores the surface normal it already has: new target `surface normal`, RG8 octahedral. It is the thin surface target the P4 plan foresaw, for later readers too. With shadows off, the pass must still run when AO is on.
2. **`ambient occlusion` (new)**, after it: depth, pyramid and normal in, R8 out. Noise is a fixed 4 x 4 pattern, not GTAO's 64 x 64, which needs frame history. Sky, and surfaces whose radius is only a few pixels, exit early.
3. **Denoise (same pass, after a barrier):** depth-aware, 4 x 4, matching the noise, so it removes it. `RenderGTAODenoisePasses` is honoured.
4. **`resolve` (existing)** reads the result; at half resolution it blends the 4 nearest values by depth, so nothing bleeds over silhouettes. No upsampled target.

## Where it applies

- **Ambient:** `probeAmbient()` times AO, after the `ASRendererProbeAmbient` floor.
- **Environment reflections:** dimmed by a specular occlusion derived from AO and glossiness, else dark corners shine.
- **Not:** sun, moon, fullbright, emissive, glow, sky, HUDs, probe captures.
- **Mac OIT layers** neither receive nor cast it, as in OpenGL: they are not in the depth.

## Settings

Followed live: `RenderDeferredSSAO` (off: no pass, no targets), `RenderAOTechnique`, `RenderGTAOQuality`, `RenderGTAORadius`, `RenderGTAOFinalValuePower`, `RenderGTAODenoisePasses`, `ASVBAOThickness`. No new setting.

Not followed: the legacy `RenderSSAO*` values, `RenderGTAOBackend`, and `ASGTAOThinOccluderCompensation` (VBAO's thickness replaces it).

## Snapshots

The radius on screen is capped at a fixed share of the whole image's height, never of the tile's. That cap is the tile overlap AO declares. The noise pattern uses whole-image pixel positions.

## Cost (estimates, to measure)

| | 1080p | 4K |
|---|---|---|
| GPU, 3080 Ti, default tier | about 0.3 ms | about 1 ms |
| VRAM, half resolution | 5 MB | 21 MB |
| VRAM, full resolution | 8 MB | 33 MB |

Limit for the default tier: 0.5 ms at the user's resolution on the 3080 Ti. If it is over, samples go down first.

## Batches

- **A (one viewer build):** everything above, Vulkan and Metal, plus a debug view showing AO alone.
- **B:** `RenderGTAOBentNormals` and its influence (off by default; a larger target only while on), and `RenderAODebugWhite`.

## Tests

- `asrenderer_test`, Vulkan and Metal, 0 validation errors: an open flat floor reads exactly 1 (no self-occlusion); a corner, a box on the floor and a thin pole read as expected; no change across a silhouette; AO off gives the same image as before; timing in the city scene.
- Viewer: a furnished room, an avatar's face and hands, foliage, a crowd's FPS, beside OpenGL's VBAO.

## Risks

- **Pyramid instead of GTAO's mips:** thin objects drop out of the far samples, so their wide occlusion is lighter. If visible, the first steps read finer levels.
- **RG8 normals:** about 1 degree of error. If bands show, RG16 at twice the size.
- **Moving camera at half resolution:** thin distant geometry may shimmer; tier 3 fixes it at a cost.
