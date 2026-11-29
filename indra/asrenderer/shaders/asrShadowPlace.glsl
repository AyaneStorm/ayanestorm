/**
 * asrShadowPlace.glsl
 * A shadow view's window for this frame's camera: used by the fit pass, and by the static
 * layout to put back a cascade an update could not take (asrSceneCullC.glsl).
 * Needs asrSceneCommon.glsl and a push with `view`.
 */

vec3 uAcross(vec3 toLight)
{
    const vec3 helper = abs(toLight.z) < 0.999 ? vec3(0.0, 0.0, 1.0) : vec3(1.0, 0.0, 0.0);
    return normalize(cross(helper, toLight));
}

// The matrix and planes of a window at shadow.origin and shadow.depthOrigin, for readers
// relative to this frame's camera. Returns the camera's place in the window across the light.
vec2 placeView(inout ShadowView shadow, vec3 u, vec3 v, vec3 toLight, float radius, vec3 camera)
{
    const float texel = 2.0 * radius / ViewRef(push.view).shadowResolution;
    const vec2 offset = vec2(dot(camera, u), dot(camera, v)) - vec2(shadow.origin) * texel;
    const float offsetL = dot(camera, toLight) - shadow.depthOrigin;
    const float depthHalf = radius * 1.5; // the sphere, wherever the camera is in its depth step

    // Camera-relative: x = (dot(p, u) + offset.x) / radius, and depth 1 towards the light.
    const float s = 1.0 / radius;
    const float d = 0.5 / depthHalf;
    shadow.viewProjection = mat4(vec4(u.x * s, v.x * s, toLight.x * d, 0.0),
                                 vec4(u.y * s, v.y * s, toLight.y * d, 0.0),
                                 vec4(u.z * s, v.z * s, toLight.z * d, 0.0),
                                 vec4(offset.x * s, offset.y * s, 0.5 + offsetL * d, 1.0));
    shadow.planes[0] = vec4(u, radius + offset.x);
    shadow.planes[1] = vec4(-u, radius - offset.x);
    shadow.planes[2] = vec4(v, radius + offset.y);
    shadow.planes[3] = vec4(-v, radius - offset.y);
    shadow.planes[4] = vec4(toLight, depthHalf + offsetL); // the side away from the light
    shadow.planes[5] = vec4(0.0, 0.0, 0.0, 1.0);
    shadow.lightDirection = vec4(toLight, texel);
    shadow.depthRange = 2.0 * depthHalf;
    return offset;
}

// Between updates the windows stay where the maps were drawn, re-placed for this frame's
// camera: every reader is camera-relative, and views kept as they were slid the cached
// shadows by the camera's motion until the next update.
void keepView(inout ShadowView shadow, vec3 camera)
{
    const vec3 toLight = shadow.lightDirection.xyz;
    const vec3 u = uAcross(toLight);
    placeView(shadow, u, cross(toLight, u), toLight, shadow.lightDirection.w * ViewRef(push.view).shadowResolution * 0.5, camera);
}
