# Water: straight leg ghost under the surface (handoff, 17 Dec 2026)

## The defect (user screenshots, viewer, Vulkan, camera above the water)

An avatar standing in water shows its legs bent by the refraction AND a faint second copy of
the legs, straight, unbent. The copy fades with depth but is visible well past 5 cm. In calm
water the copy is offset sideways by a strip about a leg edge wide.

## Measured

- Avatar skin is cut-out (ASRendererDebugView 3: legs green), not blended.
- An in-world post (prim) standing in the same water shows NO ghost.
- A completely still pose (no animation) does NOT remove the ghost: not skinning timing.
- ASRendererDebugView 19 (added for this, asrWater.glsl, before the final imageStore of the
  above-water shading): red = refraction try kept, green = surface sun share, blue = light kept
  from what the bend lands on. Red is 0 everywhere (full bend kept), green shows only the legs'
  sun shadow band on the surface, blue shows the bent legs. None shows a straight leg.

## Changed today (uncommitted, asrWater.glsl)

1. Refraction depth fade removed: every depth bent the same.
2. Shore tint/foam/film read at the refracted pixel (seenDepth, its pixel kind).
3. Shore wave calming only over terrain pixels (it flattened the waves above legs: fixed a
   pale straight leg shape, user confirmed better).
4. The in-front fallback tries the opposite offset (1, -1, 0.5, -0.5) before the straight view.
5. Debug view 19 (development only, remove once solved).

## Ruled out by reading (inferred, not measured)

- Water exclusion mask (those pixels skip the shading, so view 19 would show the scene there).
- Mac OIT water split routing (asrSceneMacOIT.glsl 315-323, 487-493); skin not blended anyway.
- AO (applied in the resolve, before the refraction copy), bloom (no depth), no TAA/DoF passes.
- Underwater-eye path (texelFetch at the pixel, line ~714): only with the eye below the surface.

## Open questions for the next look

- The ghost is avatar-only and survives a still pose, yet the water shading's inputs are clean
  in view 19. What draws avatar pixels into sceneColor after the water pass, or into the
  refraction copy differently from prims (a second avatar pass, impostor, eyes/teeth/alpha
  layers on the legs, BOM layers, a late rigged pass)?
- Does the ghost survive with view 19 if the debug output is written ALSO in the in-front branch
  (line ~904) and after any pass that follows the water? Next diagnostic: draw the water's
  final colour flat (one constant colour): any leg shape left then is drawn after the water.
