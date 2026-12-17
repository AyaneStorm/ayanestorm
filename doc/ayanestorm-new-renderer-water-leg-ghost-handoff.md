# Water: straight leg ghost under the surface (handoff to Astra, 17 Dec 2026)

**Resolved 17 Dec 2026.** See the final section for the hidden bed depth fix.

## The defect

Viewer, new renderer, Vulkan, Windows. Camera above the water. An avatar standing in the lake:
its legs under the surface are drawn bent by the refraction, as wanted, and on top of that a
faint second copy of the legs is visible: straight, unbent, in the legs' real screen position.

What the user sees, in their words and screenshots:
- "We see the real mesh through the water, and the mesh refraction copy. In real water we
  wouldn't see the real object, only its refracted copy." (Reference: a photo of a swimmer in a
  pool, where only the wavy refracted body is seen.)
- The straight copy is faint and fades with depth, but is visible well past 5 cm under the
  surface, not only at the waterline.
- In calm water (little bend) the copy shows as a strip along the leg's edge, offset sideways
  from the bent leg by about the width of that edge.
- "Can still see it sometimes, takes more effort to see" after the fixes below.

## Measured (user, in the viewer)

| Test | Result |
|---|---|
| `ASRendererDebugView 3` (alpha modes) | Legs green: cut-out. The skin is not blended, so it is not in Mac OIT. |
| An in-world prim post standing in the same water | No ghost. Only the avatar shows it. |
| A completely still pose (no animation) | Ghost still there: not skinning timing / pose mismatch between frames. |
| `ASRendererDebugView 19` (added for this, see below) | No straight leg shape in any channel. |
| `ASRendererDebugView 2` (albedo, no lighting) | Asked for, NOT yet done. The user suspects specular / normals. |

Debug view 19 (temporary, `asrWater.glsl`, just before the final `imageStore` of the
above-water shading) writes: red = which refraction try was kept (0 full offset ... 1 the
straight view), green = the surface's sun share `shadow.x`, blue = the light kept under the
water `kept`, from the depth the offset lands on. Result: red 0 everywhere, green showed only
the legs' sun shadow band on the surface, blue showed the bent legs. Nothing straight.

## The code involved

- `indra/asrenderer/shaders/asrWater.glsl`, the above-water main, compiled into
  `asrWaterC.glsl`. Phase 0 copies the lit scene into the refraction image (binding 28/29),
  phase 1 shades the water over `sceneColor`.
- Refraction: `distorted = uv + waver.xy * waterShade.y / max(sqrt(dist), 1) * 2`, then a loop
  that rejects offsets landing on something in front of the water (`opaqueDepth < waterDepth -
  0.05`), then `through = textureLod(refractionImage, distorted)`.
- `behind = opaqueDepth(view, pixel)` is the depth of what is under this pixel. `seenDepth` is
  the depth where the refraction lands.
- Pixels with `behind <= waterDepth` (things in front of the water) or the water exclusion mask
  skip the shading and keep the scene.

## What was changed, and what it did

Starting point (HEAD 414257237a): refraction offset faded with the pixel's own depth
(`REFRACTION_FULL_DEPTH = 0.3`, `fade` from `behind`), plus a `fadeSeen / fade` clamp.

1. **Shallow tint read at the refracted pixel.** The shore tint, foam and film used `behind` and
   `pixelKind(pixel)`; a leg pixel missed the tint the bed got, so the leg's outline showed.
   Now `seenDepth` and the kind at `distorted`. Kept (staged). Did not remove the ghost.
2. **Iterated the `fadeSeen` clamp** (3 steps) so a bed pixel pulled onto a shallow leg does
   not keep a shifted copy. Did not remove the ghost. Superseded by 3.
3. **Removed the depth fade completely** (user: anything under water is only ever seen bent):
   uniform offset at every depth. Ghost reduced but present. Kept (staged).
4. **Wave calming only over terrain.** Shore wave calming (`calm`, last 0.6 m of depth) used
   `behind`: over a leg just under the surface the waves went flat, the reflection there
   changed, and a pale straight leg shape showed. Now only where `pixelKind == TERRAIN`.
   **Clear improvement**, user: "definitely better". Kept (staged).
5. **Opposite offset tried** before the straight fallback (shares 1, -1, 0.5, -0.5, then the
   pixel), for pixels just under the waterline whose offset lands on the thigh above water.
   Ghost still visible deeper than that band. Kept (staged), harmless.
6. **Bent ray marched through the depth buffer** (Snell at the wave normal, 1.333, 24 growing
   steps from 2 cm, 0.4 m thickness, 5 halvings). Result: stairs, stray copies pulled from far
   parts of the screen (a swimsuit appearing in the water), a patch behind the avatar.
   **Reverted.**
7. **Fixed-point solve along the bent ray** (distance = depth seen minus water depth, 4 half
   steps, 3 m reach). Result: a dark ghost silhouette of the avatar's head and shoulders behind
   her on the water; overall worse. **Reverted.** Also tried briefly: a depth-seen scaled
   offset (full at 0.5 m path), unbuilt before 6 replaced it.

Also noticed: with 3 the leg breaks sharply at the waterline (no offset gradient near the
surface), the user saw it as "an empty tube". Physically the displacement grows from zero at
the surface, but every depth-dependent attempt (start, 2, 6, 7) made other artefacts.

## Ruled out by reading only (not measured)

- Water exclusion mask: excluded pixels skip the shading; view 19 would show the scene there.
- Mac OIT water split (`asrSceneMacOIT.glsl` 315-323, 487-493): routing by wave height looks
  right, and the skin is cut-out.
- Ambient occlusion: applied in the resolve, before the refraction copy.
- Bloom: no depth. No TAA or DoF pass exists in the new renderer.
- Underwater-eye path (`texelFetch(refractionImage, pixel)` around line 714): only with the eye
  below the surface.
- Impact foam (`asrWaterImpactC.glsl`): static solids only.
- Ripples: spheres, round, cannot draw a leg outline.
- Specular: the resolve lights the skin before the copy, so its specular should be bent with
  it. Not measured: view 2 would confirm.

## Open leads

- The ghost is avatar-only, survives a still pose, and is absent from the water's own inputs in
  view 19. Find what puts avatar pixels into `sceneColor` after the water, or into the
  refraction copy differently from prims: a second avatar pass, eyes/teeth/alpha layers worn on
  the legs, Bake-on-Mesh layers, a late rigged pass, or the avatar's depth differing from its
  colour (depth pre-pass vs colour pass for rigged meshes).
- Run view 2 (albedo) to settle the user's specular / normals hypothesis.
- A decisive test: make the water pass write one flat colour for every wet pixel. Any leg shape
  left is drawn after the water or outside it.
- Note: view 19 returns before the final write only in the main shading path; the in-front
  branch (around line 904) is not covered by it.

## State of the files

Staged by the user: changes 1, 3, 4, 5 and debug view 19 in `asrWater.glsl`, this document,
three lines in the work tracker. Unstaged: a comment only, and this rewrite. Not committed.
Temporary views 19–21 were removed after runtime confirmation.

## Waterline continuity, 17 Dec 2026

The full wave offset at the first submerged pixel separated the wet and dry
parts of a leg. In the default shader, `contactBend` limits displacement using
the vertical distance from the mesh to the water plane in pixel units. Four
depth taps back toward the current pixel also constrain a bed pixel looking
onto the crossing. The reverse fallback checks the other side on demand.
The shader still samples one colour. Terrain keeps its separate shore treatment.
Thin crossings can fall between taps. Check the join and the straight outline
in motion. The flat Snell offset remains reverted.

## Underwater view and Snell's window, 17 Dec 2026

Beyond about 48.6 degrees from the surface normal, the underside reflects the
underwater scene ([OpenStax, total internal reflection](https://openstax.org/books/university-physics-volume-3/pages/1-4-total-internal-reflection)).
The submerged leg can meet its reflection instead of the transmitted thigh.
The underwater shader uses a generic bed colour for internal reflection and
projects transmitted rays 36 m. This can leave a gap near a crossing.
The nearWaterHit experiment used a vertical plane to approximate nearby
objects. Switching between near and distant samples duplicated the avatar,
and the reflection showed detached fragments. Reverted after viewer testing.

### Submerged calves duplicated inside Snell's window

The user confirmed the tattoo and lake bed reappeared in the transmitted
view after reverting nearWaterHit. The original 36 m projection sampled the
whole scene without checking the source depth. Rejecting submerged taps
and substituting sky left open, sky-coloured thighs in the viewer.

The inverse-depth solvers left sky holes and duplicate silhouettes in the
viewer despite passing synthetic plane tests. Reverted both the underwater
lookup and the lens change. The original underwater gap remains open.

### Screen Space Reflections checkbox

The graphics and Phototools checkboxes set `RenderScreenSpaceReflections`.
The OpenGL pipeline reads it in `pipeline.cpp` and `llviewershadermgr.cpp`.
The new renderer has no corresponding setting or SSR pass. The reverted
underwater experiment ran independently of the checkbox. Above-water planar
reflections and probe reflections also operate independently.

## Follow-up by chanayane@firestorm, 17 Dec 2026

### Remaining straight outline in shallow terrain

Change 4 still left full waves inside a submerged object's silhouette when the surrounding
bed was less than 0.6 m down. That discontinuity affects refraction, Fresnel and glints.
View 19 does not show the wave normal or reflection. This cannot explain a ghost over a
uniformly deep bed.

`hiddenBedDepth` estimates missing terrain from two lateral samples 0.25 m either side at
the water surface. It averages available submerged terrain depths and keeps full waves if
neither sample finds a bed. Wide objects and steep banks can still give a poor estimate.
The user confirmed the fix in the viewer on 17 Dec 2026.

### Vulkan draw order and ASRendererDebugView

The planar cull rejects skinned instances (`asrProbeCullC.glsl`). The scene graph resolves
far Mac OIT layers before water and near layers afterward. The near resolve can still add
blended attachments. The final composite reads scene colour and bloom. Colour debug views
skip edge AA, bloom and tone mapping.
