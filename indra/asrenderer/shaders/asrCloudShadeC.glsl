/**
 * asrCloudShadeC.glsl
 * The clouds' shade on the world: how much of the sun and of the moon reaches a point through
 * EEP's 2D clouds (asrSkyClouds.glsl), made once a frame and read by cloudShade(). Every point
 * on one ray of light leaves the cloud dome at the same place, so a map across the light holds
 * the whole layer. Its cells stay on a grid of the world, or the shade's edges would crawl as
 * the camera moves. The rest of a shadow (the maps, their filter and blur) knows nothing of it.
 *
 * Author: chanayane@firestorm
 */
#version 460
#extension GL_GOOGLE_include_directive : require
#extension GL_EXT_nonuniform_qualifier : require
#include "asrSceneCommon.glsl"

layout(local_size_x = 8, local_size_y = 8) in;
layout(set = 0, binding = 0) uniform texture2D textures[65536];
layout(set = 0, binding = 1) uniform sampler samplers[4];
#include "asrAtmosphere.glsl"
#include "asrSkyClouds.glsl"

// Where the ray towards `light` from `point`, in km from the camera, leaves the cloud dome.
// distance is negative for a ray that misses it.
CloudHit cloudAbove(Atmosphere a, vec3 point, vec3 light)
{
    const float radius = a.cloudPos1.w;
    const vec3 fromCentre = point + vec3(0.0, 0.0, a.cloudShape.w * radius);
    const float along = dot(fromCentre, light);
    const float inside = along * along - dot(fromCentre, fromCentre) + radius * radius;
    if (inside <= 0.0)
    {
        return CloudHit(vec2(0.0), 0.0, -1.0);
    }
    const float t = sqrt(inside) - along;
    return cloudHitAt(a, (fromCentre + light * t) / radius, abs(t));
}

// How forward water droplets scatter (the asymmetry of their phase function).
const float CLOUD_ASYMMETRY = 0.85;

void main()
{
    ViewRef view = ViewRef(push.view);
    ExposureRef result = ExposureRef(view.exposure);
    const Atmosphere a = loadAtmosphere(view.atmosphere);
    const float through = AtmosphereRef(view.atmosphere).cloudColor.w; // what a cloud lets through
    const bool clouds = a.cloudScale > 0.0 && through < 1.0;
    const vec3 lights[2] = vec3[2](a.sunDirection, a.moonDirection);
    // A light well under the horizon gives nothing to shade.
    const bool shaded[2] = bool[2](clouds && lights[0].z > -0.1, clouds && lights[1].z > -0.1);
    if (gl_GlobalInvocationID.xy == uvec2(0u))
    {
        result.cloudLights = (shaded[0] ? 1u : 0u) | (shaded[1] ? 2u : 0u);
        // A cloud absorbs next to nothing: of optical depth t it lets e^-t through unscattered,
        // and 1 / (1 + 3/4 (1 - g) t) in all (two-stream approximation). The difference is the
        // light that comes down scattered, here as a share of what the direct beam lost.
        const float depth = -log(max(through, 1e-6));
        const float all = 1.0 / (1.0 + 0.75 * (1.0 - CLOUD_ASYMMETRY) * depth);
        result.cloudDiffused = clamp((all - through) / max(1.0 - through, 1e-6), 0.0, 1.0);
    }
    if (!shaded[0] && !shaded[1])
    {
        return;
    }

    vec2 shade = vec2(1.0);
    for (uint i = 0u; i < 2u; ++i)
    {
        if (!shaded[i])
        {
            continue;
        }
        const vec3 light = lights[i];
        const vec3 across = normalize(cross(abs(light.z) < 0.99 ? vec3(0.0, 0.0, 1.0) : vec3(1.0, 0.0, 0.0), light));
        const vec3 up = cross(light, across);
        const vec2 offset = fract(vec2(dot(view.camera.xyz, across), dot(view.camera.xyz, up)) / CLOUD_SHADE_CELL);
        if (gl_GlobalInvocationID.xy == uvec2(0u))
        {
            result.cloudAxes[i * 2u] = vec4(across, offset.x);
            result.cloudAxes[i * 2u + 1u] = vec4(up, offset.y);
        }
        const vec2 at = (vec2(gl_GlobalInvocationID.xy) - float(CLOUD_SHADE_SIZE / 2u) - offset) * (CLOUD_SHADE_CELL * 0.001);
        const vec3 point = across * at.x + up * at.y;
        const CloudHit hit = cloudAbove(a, point, light);
        if (hit.distance < 0.0 || hit.fade <= 0.0)
        {
            continue;
        }
        // The cell's own footprint on the noise, so its mips average what the cell covers.
        const CloudHit right = cloudAbove(a, point + across * (CLOUD_SHADE_CELL * 0.001), light);
        const CloudHit above = cloudAbove(a, point + up * (CLOUD_SHADE_CELL * 0.001), light);
        const vec2 uvDx = right.distance < 0.0 ? vec2(0.0) : right.uv - hit.uv;
        const vec2 uvDy = above.distance < 0.0 ? vec2(0.0) : above.uv - hit.uv;
        // The cover before EEP's fade to the horizon, as the sky's disc takes it: a setting sun
        // hidden in the sky must not light the ground.
        const float cover = min(cloudShape(a, hit, uvDx, uvDy, false).cover / hit.fade, 1.0);
        shade[i] = mix(1.0, through, cover);
    }
    result.cloudShade[gl_GlobalInvocationID.y * CLOUD_SHADE_SIZE + gl_GlobalInvocationID.x] = packUnorm2x16(shade);
}
