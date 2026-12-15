# Metal water exclusion and refraction bindings

15 December 2026 · chanayane@firestorm

The fix keeps the RGBA16Float alpha mask and corrects two independent binding problems. The M4 result remains unverified.

## 1. Check the generated kernel signature

In `indra/asrenderer/tools/asrspirv2msl.cpp:39`, `SCENE_SET_IMAGES` increased from **28 to 31** to match `asrdevicevulkan.cpp:82`. The loop at line 87 uses a strict upper bound and previously skipped all three water bindings. The bundled SPIRV-Cross allocates unmapped texture indices sequentially by default (`third_party/spirv-cross/spirv_msl.cpp:16275–16308`).

Inspect the parameters of `main0` in `asrWaterC.metal` before and after regeneration. The read expression alone cannot establish which texture it reads.

| Argument | Required Metal attribute |
|---|---|
| refractionCopy | `[[texture(28)]]` |
| refractionImage | `[[texture(29)]]` |
| ripples | `[[texture(30)]]` |

If refractionImage points at an unbound slot, even a successful full-screen alpha write can go unseen. If the signature already matches, continue with the second fix.

## 2. Remove the writable texture alias

`asrdevicemetal.mm` previously bound mRefractionTarget to both arguments on every dispatch. [Apple prohibits this when either argument can write](https://developer.apple.com/documentation/apple-silicon/porting-your-metal-code-to-apple-silicon). The phase branch and encoder fences cannot make that binding legal.

The Metal backend now binds a separate 1×1 private RGBA16Float texture with ShaderRead and ShaderWrite usage to the unused argument.

| Dispatch | 28 writable | 29 sampled |
|---|---|---|
| Ripples and phase 0 | mRefractionTarget | Dummy |
| Phase 1 | Dummy | mRefractionTarget |

Both slots switch before phase 1 even when there are no triangles and the encoder continues. Filtered RGB sampling and the existing barriers remain unchanged.

## 3. Verify the alpha path on M4

`createTarget()` uses the device directly with private storage and [default hazard tracking](https://developer.apple.com/documentation/metal/mtlhazardtrackingmode/default). There is no heap or memoryless attachment here. Load/Store and the fence sequence look appropriate. [MTLColorWriteMaskAlpha](https://developer.apple.com/documentation/metal/mtlcolorwritemask?language=objc) selects alpha alone. I found no evidence implicating compression or requiring R8 or fragment buffer writes.

Capture the reported exclusion scene in Xcode. Inspect the same covered pixel in the alpha channel after phase 0 (0), after the exclusion draw (1), and at phase 1 texture 29 (1). Compare resource identities. If the draw leaves zero, temporarily clear the attachment to alpha 1 and omit the draw. Water should disappear everywhere. This diagnostic also replaces RGB, so judge only water coverage. Restore Load and verify the box hole with exclusion and normal water without it.
