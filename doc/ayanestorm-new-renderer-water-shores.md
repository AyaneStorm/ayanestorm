# Shoreline foam and shallow water

## Sierra Water reference

In src/water.js, swashLine() uses the local crest above the bank profile,
lighting and flecks to shade intermittent foam in water shallower than
0.144 m. Its location tests select authored banks. See runup.js and swash.js
for the bank profile and wave motion. Those coordinates have no SL equivalent.

## AyaneStorm implementation, 17 Dec 2026

The default water shader estimates vertical depth from the original opaque
hit as (behind - waterDepth) * -direction.z / along. The refracted sample
moves with the normal and has a 0.1 m path minimum. Below 3 m depth the
shader checks the original hit with asrScenePixelKind.glsl, shared with
tile classification. Only MATERIAL_TERRAIN gets the shallow colour gradient
and transparent edge. Mesh beaches are excluded. The water pass reads
visibility at binding 0 on both backends.

shoreFoam() samples the existing froth texture in the last 22 cm. The
front moves with time, wind strength and wave slopes. The effect uses
depth as a proxy for distance to shore. Very shallow flat shelves can
also show foam and the width can vary with view angle on sloped banks.

Windows Vulkan passed with `--scene --lake --sky noon --water 0 --wind 1 --camera 275 -12 7 267 0 0 --size 960 600 --seconds 2 --screenshot shore.png 1`.
The foam followed the sand without outlining the pier posts. Metal runtime
and animation in the viewer remain unchecked.

Phase 1 rejects dry ground before shading. Moving the water over dry sand
and leaving a damp strip would also require handling those pixels and
matching the water coverage used by other passes. Test low viewing angles,
steep banks and shallow shelves before extending to mesh beaches.

## Rock and pier impact foam

The spectrum pass runs asrWaterImpactC at up to 20 Hz. It intersects
visible static opaque triangles with the region water plane. It skips
terrain, attachments, skinned geometry, moving instances and nearly
horizontal faces. A cluster uses the water level at its centre. Occluded
or culled geometry stops supplying foam and its residual wash fades.

Two 256 × 256 grids occupy 512 KiB at the end of the spectrum work buffer.
Each covers 64 m around the camera. The destination doubles as a contact
map. Atomic maximum combines overlapping triangles. Wave height and face
orientation drive injection. A four-neighbour stencil spreads foam and
drifts it downwind. The update blends halfway toward the new state to
slow the motion without widening the strip. This approximates exposure,
without computing diffraction or blocking flow through solid interiors.

The surface uses the wake froth texture, half-rate scrolling for isolated
impact foam and 54% of normal coverage. Only the dense centre shows.
Narrow posts can have very little visible foam, particularly in shadow.
The wake timer excludes this work. The spectrum timer includes it.

Windows Vulkan lake views use `--scene --lake --sky noon --water 0 --wind 6 --size 900 600 --seconds 4 --screenshot impact.png 3`
with `--camera 271 18 5 274 23 0` for rocks or
`--camera 276 -2.5 1.25 278 0 0` for pier posts. For Metal, sync the new
shader and CMake changes along with the atmosphere, water and backend files.
