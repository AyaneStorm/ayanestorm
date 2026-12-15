# New renderer: picking what it draws (15 December 2026)

## Problem

Right-click and Alt-click often miss rigged attachments (wings, worn mesh) and select what is behind them (user, 14-15 December). With the new renderer, picking still goes through Firestorm's CPU ray test (`LLViewerWindow::cursorIntersect()` -> `gPipeline.lineSegmentIntersectInWorld()`). For rigged meshes that test uses Firestorm's own skinned copy, which is only kept current as a side effect of OpenGL drawing: with the new renderer it is stale or missing, so the ray passes through.

## Facts that shape the design

- A visibility buffer pixel is `(visible cluster << 6) | triangle` (asrscene.h). The visible cluster names its instance.
- Fully transparent faces are never drawn (asrworld.cpp, "there to be clicked, not seen"): invisible touch prims, sit targets and vendor click boxes are not in any GPU buffer.
- Blended faces (Mac OIT) are not in the visibility buffer either. Wings and hair are often blended.
- Left-click runs a transparent and a visible pick (lltoolpie.cpp); mouselook and some tools pick the screen centre.
- The viewer maps instance -> object through `sObjects` (drawable -> faces, each with its instance). A pick is rare (click, hover), so a scan at pick time is enough; no second map to keep in sync.
- HUD picking (`lineSegmentIntersectInHUD()`) and land picking work without OpenGL: unchanged.

## Design

1. **GPU, every frame, two pick points**: the mouse pixel and the screen centre (normalised window coordinates, from the main thread's state).
   - Opaque and masked: a one-thread compute pass after the late draw reads the visibility buffer and depth at each point, reconstructs the surface as the resolve does (world position, normal, tangent, UV) and writes it, with the instance and face, to `GpuSceneCounts` (the existing per-frame readback).
   - Blended: the Mac OIT colour pass, at a pick pixel only, keeps the nearest drawn fragment (atomic min on depth and instance), so blended wings and hair pick too.
   - The nearer of the two wins. Vulkan and Metal in one change.
2. **Viewer**: the render thread hands the newest result to the main thread with the normalised point it was for (one or two frames old).
3. **`cursorIntersect()` hook** (one tagged call before the world ray test, llviewerwindow.cpp): if the new renderer runs and a fresh GPU result matches the asked pixel:
   - Run Firestorm's CPU world test on the segment up to just past the GPU hit, rigged meshes excluded: it finds what the GPU cannot (fully transparent touch prims, things the renderer does not draw) and applies Firestorm's own filters. If it hits, its answer stands.
   - Otherwise the GPU's object and face, with its position, normal, tangent and UV, after Firestorm's filters (`pick_unselectable`, reflection probes, RLVa unchanged after the hook).
   - GPU found terrain or sky: the CPU test up to that depth (or the full segment), so land picking continues as before.
   - No fresh result for that pixel (first frame, a pick at another point): the CPU test as today.

## Open points

- Particles and anything else not yet drawn by the new renderer keep the CPU path.
- Hover picks every few frames: the scan of `sObjects` per pick is to be timed in a crowd.
