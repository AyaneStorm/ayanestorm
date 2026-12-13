# New renderer lamp emission and local light position

12 December 2026 · chanayane@firestorm

## Fixture brightness

The local light commit added lighting of receivers. A bulb visible through glass needs its own material response. LLViewerObject already fetches the glTF emissive texture, but ASRWorld previously forwarded only base color and alpha from glTF. The unstaged light count, parameter updates and debug view 17 did not add material emission.

The surface resolve and Mac OIT color pass now add the linear emissive factor multiplied by the sRGB-decoded map with its own UV transform. A factor alone works without a map. A pending map suppresses emission until resident. Exposure compensation matches the existing unlit color convention. The face's glow still controls extra bloom. No bulb brightness is synthesized from light radius, position or intensity. Probe capture still has only its legacy scalar emission channel.

## Light origin and diagnosis

World lights now use the origin of the rendered prim before per-face geometry packing. This keeps linked child interpolation and local shifts consistent with the visible mesh. Worn lights and prims awaiting geometry retain live drawable positioning. The authored origin can differ from the bulb, especially for a separate invisible light prim. Unshadowed local lights can also reach the wall from behind other objects.

ASRendererLocalShift on a clicked fixture logs its material and light origins within 3 m. View 17 counts lights in range. Use view 0 to judge glow.

## Wall lamps identified by the two picks

Both fixtures use the same mesh and legacy glass texture. Face 1 is blended, fullbright, glow 0.4, texture loaded at discard 1. Neither lamp uses glTF emission. The initial glTF change therefore could not fix these lamps.

| Fixture | Separate point light | Offset from prim origin in metres |
|---|---|---|
| 1b59e5c1-c856-9453-3d0a-40b87b111f33 | c72a3787-2d17-80d1-a8b6-b312a371f022 | −0.001, +0.375, +0.350 |
| 75d32d0e-263c-50da-c667-33b662018d4f | 1a2e4bbb-7806-c09a-7d87-c7e8eca48dca | −0.266, +0.264, +0.350 |

Both sources have radius 10 m, matching colors and about 0.375 m horizontal offset at different angles. This is consistent with the arm of each fixture. The log does not locate the actual bulb vertices. Preserve the authored offsets.

## Legacy glow gain and compositing

OpenGL generates glow after tone mapping and gamma correction (pipeline.cpp, generateGlow and combineGlow). The eight glowF weights sum to 5.1. At default strength 0.325 and two horizontal/vertical pairs, the gain on a uniform patch before clipping is (5.1 × 0.325)⁴ ≈ 7.55. The old native path applied 0.325 once in linear space and averaged across six bloom scales. Small bright areas also lost local contrast as those levels spread them out.

Vulkan and Metal now reuse the spent bloom column for two quarter-resolution glow images. The first pass extracts visible glow after OIT in display space. Each blur pass applies the GL weights and strength. The composite adds the halo after the display transform. The renderer follows RenderGlow, RenderGlowStrength, RenderGlowIterations, RenderGlowWidth, RenderGlowResolutionPow for UV spacing and RenderGlowHDR for blur clamping. The viewport-relative grid and 4×4 extraction differ from GL's fixed-width buffers. The remaining linear bloom is independent. At defaults this adds five quarter-resolution dispatches. GPU cost and visual results still need viewer testing.

## Checks

All 60 native GLSL 460 entry points passed Khronos glslang and spirv-val for Vulkan 1.3. Surface and OIT SPIR-V both report emissive offset 208 and material stride 224. Checked atlas bounds for dimensions 1 through 16,384. Compare the pictured lamps with RenderGlow off and on in view 0, including ASRendererBloomStrength zero. Check ordinary windows for unintended glow.

## Legacy glass glow and face tint opacity, 13 December 2026

OpenGL's LLFace writes the authored glow into the emissive vertex alpha. asMacOITEmissiveF multiplies it by the diffuse texture alpha and asMacOITCaptureF attenuates it by foreground transmission. Native Mac OIT also multiplied by the face tint opacity, which suppressed glow on translucent glass.

The native colour pass now retains the original texture alpha from the existing fetch. Colour and optical depth still use tinted opacity. Legacy glow uses the texture alpha and foreground transmission. PBR retains the previous weighting. Fully transparent fragments still contribute nothing.

For glow 0.4, texture alpha 0.8, tint alpha 0.25 and transmission 0.5, expected glow rises from 0.04 to 0.16 and colour weight stays 0.10. At tint alpha 1 the change has no effect. The earlier picks did not record tint opacity in this document. Confirm the fixture's face state before attributing the entire screenshot difference to this issue.

All three native Mac OIT fragment entries passed Vulkan 1.3 glslang, spirv-val and SPIRV-Cross MSL generation. The weighting expression passed an isolated GLSL 4.10 check. Viewer and Metal runtime checks pending.
