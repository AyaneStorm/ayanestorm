# AyaneStorm shadow fixes review

Date: 2026-11-28. Author: chanayane@firestorm.

Review of commit `1220315bba819c0eb43e43a345a40767d9b9296f` against
`ayanestorm-otherviewer-shadow-comparison-2026-11-28.md`.
The static opacity accumulation fix and Metal fragment constants are consistent
with the intended behavior. Single-LOD off-screen casters retain geometry.
Masked cutoff handling, collapsed shadow LOD fallback, and contact cascade
selection still have correctness gaps.

## Findings

### P1 Apply masked cutoff within the texture alpha range

`indra/asrenderer/shaders/asrShadowAlpha.glsl:82-87` only distinguishes negative,
zero, and greater-than-one thresholds. Every masked threshold in `(0, 1]` leaves
sampled texture alpha unchanged. It therefore still ignores the actual cutoff
for the original report's constant texture-alpha counterexample.

With texture alpha 0.6 and face alpha 1, cutoff 0.7 makes the visible surface
absent, but the shadow still has coverage 0.6 and transmission 0.4. Cutoff 0.3
makes the visible surface solid, but its shadow still has transmission 0.4.
Constant alpha removes any ambiguity about mip filtering or subtexel coverage.

The new test at `indra/asrenderer/test/asrtestscene.h:650-657` uses an opaque
texture and face alpha 0.6. Its thresholds become greater than one and 0.5,
respectively, so it exercises the new face-alpha handling without testing
texture-alpha cutoff semantics. The limitation acknowledged in the commit's
documentation includes the exact counterexample the original report identified;
this finding is only partially addressed.

Apply the masked predicate to texture alpha samples before deriving coverage.
If preserving subtexel coverage requires multiple samples, keep that policy
separate from blended opacity. Add uniform texture alpha 0.6 with face alpha 1
and cutoffs 0.7 and 0.3 to the reproduction scene.

### P2 Reject collapsed LODs when the main binding casts off screen

`indra/asrenderer/shaders/asrSceneSkinC.glsl:291-292` makes an off-screen binding
without a twin call ordinary `chooseLod()`. That function at lines 165-180 never
consults `binding.lodWidth`, so the new negative-width marker does not protect
this path.

For a fine LOD followed only by a collapsed but skinnable coarse LOD,
`SceneStore::bindSkinned()` now correctly creates no twin. Move the camera far
enough that `chooseLod()` passes the fine LOD's `coarserAt` threshold, while the
caster remains within shadow reach and projects onto visible receivers. The
main binding then selects the collapsed LOD and casts that sliver geometry.
The new off-screen fallback restores geometry availability but does not
guarantee usable shadow geometry. This also contradicts the documentation's
claim that a collapsed LOD is never a shadow LOD.

Select a noncollapsed LOD for an off-screen binding casting its own shadow.
For visible bindings whose display LOD is intentionally collapsed, retaining a
full shadow may require a separate shadow binding rather than changing the
display LOD. Extend the collapsed-tube check across its camera LOD transition;
the existing nearby camera alone cannot establish the invariant.

### P2 Match the resolve blend window when choosing contact reach

`indra/asrenderer/shaders/asrContactShadowsC.glsl:123-127` tests the raw map edge
against `SHADOW_BLEND`. The resolve instead uses `shadowPlace()` in
`indra/asrenderer/shaders/asrShadow.glsl:251-257`, which applies the receiver
normal offset and subtracts `SHADOW_FILTER_MARGIN`, currently 27 texels, before
testing the blend band at lines 310-319.

For resolution 2048 and a point 180 texels inside the fine map edge, with a
normal having no projection onto the light's map axes, the resolve's usable
distance is 153 texels. That is within its 163.84-texel blend band, so it reads
the next cascade. The contact pass compares 180 against 163.84 and still uses
the finer cascade's smaller reach. The normal offset can move the boundary
further. Thus the original reach mismatch remains in a narrow boundary band,
although ordinary interior points now use the appropriate cascade.

Use the same usable-window calculation, or a conservative bound including the
filter margin and normal offset, when selecting the cascade for contact reach.
Check receivers crossing the blend boundary at a setting where fine-cascade
reach is below the 6 cm cap and the next cascade needs greater reach.

## Changes that address the findings

- The static opacity fragment gate checks the same dirty bit layout and tile
  scale as `asrShadowShiftF.glsl`. It prevents additive contributions in clean
  tiles while allowing moving opacity every frame. Existing depth redraws use
  idempotent depth operations.
- The Metal shadow draw binds `mScenePush` to the fragment stage on every list.
  Both shadow texture demand and the dirty-tile gate need those constants.
- A genuinely single-LOD skinned binding now retains a chosen LOD off screen.
  Deformation remains subject to skin demand from culling.
- Contact reach now tracks cascade interiors and most of each blend region.
- Surface estimation reconstructs area from the existing mean-triangle width
  and triangle count. CPU twin allocation and GPU twin selection both reject
  marked collapsed LODs; the unprotected path is main-binding fallback.

## Verification and remaining scope

This evaluation used the commit diff, surrounding CPU and shader paths, and
arithmetic counterexamples for alpha and contact blending. No build or GPU test
was run. The Vulkan and Metal runtime results in the commit are author-reported;
the tests above identify cases those checks do not cover.

The original report's filter cost, cache transfer cost, optical-depth filtering
and depth-order limitations, map/contact multiplication, and transparent
receiver coverage remain outside this commit's fixes. Their priority should
follow completion of the correctness cases and measured pass timings.
