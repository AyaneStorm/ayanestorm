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
