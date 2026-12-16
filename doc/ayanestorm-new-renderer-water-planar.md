# New renderer: planar water reflections (W2)

Agreed with the user on 16 December 2026: build them on the reflection probes' light capture path, not as a second full main view.

## Why this path
- A second full main view would rerun every main-view pass (culling, visibility buffer, resolve, Mac OIT) on Vulkan and Metal. That is several times the cost and touches everything.
- The probes already have a light draw: a culling compute (`asrProbeCullC`), a textured surface draw (`asrProbeV`/`asrProbeF`: colour, normal and distance) and a lighting compute (`asrProbeLightC`).
- A planar reflection is one more capture of that kind: one mirrored camera into a flat image instead of six cube faces.

## Design
1. **Plane:** the water height of the region under the camera (`SkyInput` water height). Only when `waterInView()` is true and the camera is above the water; otherwise nothing runs and nothing is allocated beyond the images.
2. **Camera:** the main view mirrored by the plane (z -> 2h - z), with the same projection. A reflected point then lands at its water pixel's screen position, so the water looks it up at its own screen UV plus the wave distortion.
3. **Cull (`asrProbeCullC`, a new phase):**
   - the main view's frustum, mirrored;
   - the draw distance;
   - only instances reaching above the plane;
   - an LOD from the reflection's pixel size.
   - Step 1: static instances, as the probes. Step 2: skinned (avatars) and moving instances.
4. **Draw (`asrProbeV`/`asrProbeF`, a planar mode):**
   - one layer;
   - a clip distance at the plane, so whatever is under the water is cut per pixel;
   - targets at half the screen resolution: colour, normal, distance.
5. **Light (a new `asrReflectionLightC`):**
   - the sun and moon with the main shadow cascades (`asr_shadow_sun`);
   - the sky's ambient (`probeAmbient`);
   - aerial perspective along the reflected path;
   - empty texels get the sky (`environmentSky`).
   - Output: an RGBA16F image, with a mip chain for rough water (`blur_multiplier` and the wave slopes).
6. **Water (`asrWater.glsl`):**
   - the reflection replaces the probe and sky term wherever the image has content (the distance target says so);
   - near the horizon and outside the image it falls back to the sky, as now;
   - the Fresnel factor as now (EEP's form).
7. **Metal:** the same passes in one change (backend work order rule).

## Cost targets
- 1440p, half resolution: under 1 ms on the 3080 Ti; the M4 measured separately.
- Nothing at all when no water is on screen.

## Steps
1. Static content: cull phase, planar draw, light pass, water lookup; test `--water` with a pier and a hull. Vulkan and Metal.
2. Avatars and moving objects (boats) in the reflection.
3. Mips for rough water; local lights in the reflection if the cost allows.

## Tests
- `asrenderer_test --sky --water`: a box standing in the water must reflect, upside down, at the right place; nothing under the water may reflect.
- `--validate` with 0 errors on Windows and Mac.
- Viewer: the user's sunset scenes, the boat, a pier.
