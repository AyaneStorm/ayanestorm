/**
 * asrLightTilesC.glsl
 * For each LIGHT_TILE-pixel screen tile, a bit per local light whose reach meets the tile's
 * slice of the view (asrlights.h). One group per tile, its threads sharing out the lights.
 * Depth is left to the bins, which the CPU made: a pixel reads its tile's bits within its
 * bin's range, the cell volumetric lighting will read too.
 */
#version 460
#extension GL_GOOGLE_include_directive : require
#include "asrSceneCommon.glsl"
#include "asrLights.glsl"

layout(local_size_x = 64) in;

shared uint sMask[LIGHT_WORDS];

void main()
{
    ViewRef view = ViewRef(push.view);
    LightsRef lights = LightsRef(view.lights);
    const uint t = gl_LocalInvocationIndex;
    if (t < LIGHT_WORDS)
    {
        sMask[t] = 0u;
    }
    barrier();

    // The tile's four side planes, in the camera's space (looking down -Z, screen y down),
    // pointing inwards.
    const uvec2 tile = gl_WorkGroupID.xy;
    const vec2 low = vec2(tile * LIGHT_TILE) * view.pixelSize.zw * 2.0 - 1.0 - view.centre.xy;
    const vec2 high = vec2((tile + 1u) * LIGHT_TILE) * view.pixelSize.zw * 2.0 - 1.0 - view.centre.xy;
    const float fx = view.projection.x;
    const float fy = view.projection.y;
    const vec3 left = normalize(vec3(fx, 0.0, low.x));
    const vec3 right = normalize(vec3(-fx, 0.0, -high.x));
    const vec3 top = normalize(vec3(0.0, -fy, low.y));
    const vec3 bottom = normalize(vec3(0.0, fy, -high.y));

    for (uint i = t; i < lights.count; i += 64u)
    {
        const vec4 sphere = lights.lights[i].position;
        const vec3 relative = sphere.xyz - view.camera.xyz;
        const vec3 eye = vec3(dot(view.viewRows[0].xyz, relative), dot(view.viewRows[1].xyz, relative), dot(view.viewRows[2].xyz, relative));
        if (dot(left, eye) >= -sphere.w && dot(right, eye) >= -sphere.w && dot(top, eye) >= -sphere.w && dot(bottom, eye) >= -sphere.w)
        {
            atomicOr(sMask[i >> 5], 1u << (i & 31u));
        }
    }
    barrier();

    if (t < LIGHT_WORDS)
    {
        LightMasksRef masks = LightMasksRef(lights.masks);
        masks.words[(tile.y * lights.tilesX + tile.x) * LIGHT_WORDS + t] = sMask[t];
    }
}
