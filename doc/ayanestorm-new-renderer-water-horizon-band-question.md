# Horizon band between the water and the sky: question for Astra (16 Dec 2026)

## What the user sees (viewer, Windows, new renderer)

- A flat strip along the whole horizon, between the water's far edge (sharp, below) and the sky (above). It also continues behind land.
- At about 37 m above the water it is about 13 px tall in a 2000 px wide view, roughly 0.6°. At 500 m and more it is much thinner.
- It does not change with the draw distance or with the sun's direction.
- **Its colour follows the EEP sky:** another sky preset gives the same band in another shade. So it is the sky's colour, and the water does not cover it.

## What asrenderer_test shows (Mac M4, test sky `earthSky()`, not EEP)

- `--camera 0 0 57 1000 0 57.5 --sky sunset --water 20 --wind 5`: water at the sky's sea level (20 m), camera 37 m above it. **No band**: the water meets the sky cleanly.
- With the water (1 m) below the sky's sea level (20 m): a thin dark line, as expected from a horizon mismatch.

## How the water meets the horizon now (asrWater.glsl, `waterHit()`)

- The water is a sphere about the sky's planet centre: `centre = (cameraHeight + bottomRadius) * 1000` m below the camera. These are the GpuAtmosphere fields the sky uses: `absorptionExtinction.w` and `rayleighScattering.w`, in km. A ray that misses the sphere sees the sky.
- `cameraHeight = clamp(cameraZ - seaLevel, 10 m, ...)` (asratmosphere.cpp:111). The viewer sets `seaLevel = region->getWaterHeight()` (asrviewer.cpp:497) and `bottomRadius = getSkyBottomRadius()` (asrviewer.cpp:534). The water heights come from `fillWater()`, from the same agent region.
- The sky's own horizon: `horizonDip = acos(R / (R + cameraHeight))` (asratmosphere.cpp:227). Below it the sky draws its ground.

## Ruled out

- The draw distance, and the sky's fixed 1° twilight angle (`twilightBand()`).
- The reflection fallback for rays the waves send downward: now mirrored upward. The band remained in the user's build, which included that change.
- The camera height clamp (10 m minimum, user at 37 m).
- A different planet radius for water and sky: both read the same `bottomRadius`.

## Questions

1. With the EEP sky (`fillSky()` in asrviewer.cpp, the translated EEP parameters), where does the drawn sky's lower edge really sit? Does any of these put it above the geometric `horizonDip`, by an amount that shrinks with camera height?
   - the sky-view LUT's horizon mapping, or its texel straddling the horizon;
   - the classic EEP haze or dome offset;
   - the aerial perspective on far pixels.
2. Could the water's `centre` differ from the sky's in the viewer? For example: `cameraZ` passed to `fillAtmosphere()` (`mRecordCamera->position[2]`) against `view.camera.z` in the shader, or `seaLevel` from a different region than the water grid's.
3. If the sky's edge cannot match the geometric horizon exactly, what is the right fix: extend the water up to the sky's drawn edge, or change how the sky draws below its horizon?

## Update (16 Dec): likely found, being tested

With water hidden, the area below the sky's horizon is black, but the band is purple-grey, so the water covers it. Likely cause: at grazing angles the water reflects the reflection probes, which hold no water and blur the sky into their dark ground near their horizon. Fix in the user's next build: near the horizon (reflected z 0.02 to 0.12) the reflection fades from the probe to `environmentSky()`. If the band survives that build, the questions above stand.
