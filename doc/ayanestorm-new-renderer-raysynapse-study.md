# New renderer: RaySynapse comparison (21 December 2026)

Source: RaySynapse (MIT), local copy at c1c82cb. Code reading only: nothing was built, run or timed side by side. Its published timings are from an RTX 4090.

## Worth taking (all fit the real render rule)

| Item | RaySynapse | Ours today |
|---|---|---|
| Specular aliasing on normal maps | `mesh.slang` `readSurface()`: 4 normal samples averaged when the footprint is under 2.5 texels, lost length added to roughness | No such step on surfaces; `asrWater.glsl` does the equivalent for waves (Toksvig) |
| PBR energy, sun and moon | `surface.slang` `brdf()`: diffuse gets what the highlight leaves | `shadeLegacy()`: diffuse is not reduced; `pbrLocalResponse()` already does it. OpenGL also reduces it. Step 3 of the PBR doc |
| PBR energy, probes | `environment.slang` `envWeights()`: multiple scattering added, diffuse reduced by the reflected share | Single scattering only; rough metals lose light |
| Coloured AO | `transport.slang` `occlusionBounce()` (Jimenez 2016, eq. 10) | One scalar: pale surfaces darken too much in corners |
| Shadow receiver plane | `shadow-pages.slang`: every tap compares with the receiver's plane | `asrShadow.glsl`: one depth for all taps, normal offset sized for the narrowest filter. Hypothesis: wide penumbras darken slopes. Needs a test |
| Edge antialiasing | 4-sample geometry | `asrEdgeAA.glsl`: 3x3 filter, off by default; the user saw no obvious difference |
| Thin geometry | `transport.slang` `widen()` / `stripArea()`: widened to a pixel, faded by true coverage | None. Theirs needs widths prepared at import |
| Pipeline cache on disk | D3D12, off by default | Vulkan passes `VK_NULL_HANDLE`, no Metal archive. Gain unknown: drivers keep their own caches |

## Useful later, for features we lack

- Particles: compute simulation, sort and indirect draw (`particles.slang`), up to 65,536.
- Volumetric fog: froxel grid with shadowed sun and local lights (`fog-passes.slang`). Its history blend would have to go.
- HDR display output (`output.slang`, `docs/hdr-display.md`).
- Planar mirrors with roughness (`reflect-trace.slang`).

## Not usable or not better

- Temporal reconstruction and upscaling (`temporal.slang`): blends earlier frames, banned by the real render rule.
- Indirect light grid: approximate, off by default, known contact failures.
- Water: no ocean in the engine. Blue Meridian (`examples/worlds/meridian.wgsl`) is flat water with moving normals. `tidal.slang` is a 256 x 256 shallow-water simulation, 9 m wide.
- Culling: frustum test per draw in the stock path. Ours is per cluster, with occlusion.
- Shadow softness, skinned normals, transparency: ours is equal or better by reading.
