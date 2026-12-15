# Water exclusion on Metal: question for Astra (15 Dec 2026)

## What the feature does

Water exclusion (water study, section 6): faces that hold the water out (LL's invisiprim rule) are drawn as plain triangles into the **alpha channel of the water's refraction copy**, and the water shading skips pixels whose alpha is set. The order, inside `passWater()`:

1. Compute `asrWaterC`, phase 0: copies the lit scene colour into `mRefractionTarget` (RGBA16Float) with **alpha 0** (`asrWater.glsl`, `imageStore(refractionCopy, ...)`, binding 28).
2. Render pass, only with exclusion triangles: `asrWaterExclusionV/F.glsl` draw into `mRefractionTarget` as colour attachment 0, load action Load, store action Store, write mask **alpha only**, no depth attachment. The fragment shader discards where the scene's opaque depth is nearer (manual test against `depthImage`, texture 3), else writes `vec4(0, 0, 0, 1)`.
3. Compute `asrWaterC`, phase 1: skips a pixel when `texelFetch(refractionImage, pixel).a > 0.5` (binding 29, the same texture, sampled).

## Measured

- **Vulkan (Windows, 3080 Ti): works.** `asrenderer_test --scene --validate --camera 0 0 3 12 4 1 --sky noon --water 1 --exclusion` shows a box-shaped hole in the water, 0 validation errors.
- **Metal (Mac Mini M4): no effect at all**, 0 Metal validation errors.
  - The draw runs: a log showed 12 triangles and a non-zero buffer address every frame.
  - With the fragment's depth test removed: still no hole.
  - With the vertex shader replaced by a **full-screen triangle** (fixed clip positions, z 0.5): still no hole anywhere. So the vertex positions are not the cause: either the render pass's alpha never lands in `mRefractionTarget`, or phase 1 does not see it.
- The generated `asrWaterExclusionV.metal` reads `push` at `[[buffer(8)]]` and applies the converter's Y flip. `asrWaterC.metal` reads `refractionImage.read(uint2(pixel), 0).w > 0.5`.

## The Metal code (asrdevicemetal.mm, `passWater()`)

- Phase 0 runs in compute encoder A, which ends with `updateFence:mSceneFence` and `endEncoding`.
- Render encoder: `renderPassDescriptor`, `colorAttachments[0].texture = mRefractionTarget`, Load/Store; `waitForFence:mSceneFence beforeStages:Vertex`; pipeline with `colorAttachments[0].pixelFormat = RGBA16Float`, `writeMask = MTLColorWriteMaskAlpha`; cull none; push via `setVertexBytes`/`setFragmentBytes` at `PUSH_CONSTANT_BUFFER`; `drawPrimitives` with triangles × 3 vertices; `updateFence:mSceneFence afterStages:Fragment`; `endEncoding`.
- Phase 1 runs in a new compute encoder B from `beginCompute()` (which waits on `mSceneFence`), with every texture bound again (28 and 29 are both `mRefractionTarget`).
- `mRefractionTarget` is made by `createTarget(RGBA16Float, ShaderRead | ShaderWrite | RenderTarget, ...)`.

## Questions

1. What in this Metal sequence can drop the render pass's alpha write, or hide it from compute encoder B? For example: `createTarget`'s storage or hazard-tracking mode, a heap, or lossless compression on a texture written by both compute and render.
2. Does an alpha-only `writeMask` on RGBA16Float behave differently on Apple GPUs?
3. Is there a better Metal form: render into a separate R8 target instead (Metal has no free texture index left; 0 to 30 are taken), or write the mask from the fragment shader into a buffer reached by address?
