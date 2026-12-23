/**
 * asrShadowReceiversC.glsl
 * Which shadow map tiles this frame's visible pixels read: from the final depth, each pixel
 * finds the cascade asr_shadow_sun() will read for it and marks the tiles its filter can
 * reach (GpuShadowViews::receivers). The moving cull then draws a moving caster into a
 * cascade only where its footprint touches a marked tile: an avatar whose shadow no visible
 * surface reads in that cascade is not drawn there. A workgroup gathers its marks in shared
 * memory, then adds them with one atomic per word.
 *
 * Mac OIT's layers are not in the depth: the camera cull marks their clusters' bounds
 * before this pass (markBlendedReceivers() in asrSceneCullC.glsl).
 *
 * Also tells, before anything is lit, whether this frame shows sky or water: the stars and
 * the water passes take their GPU arguments from it (noteSeen()), so they cost nothing where
 * nothing shows them and miss no frame when something does. Run again over the water's planar
 * reflection (RECEIVERS_PLANAR), whose surfaces read the maps where the screen may not.
 */
#version 460
#extension GL_GOOGLE_include_directive : require
#extension GL_EXT_samplerless_texture_functions : require
#include "asrSceneCommon.glsl"

layout(set = 0, binding = 1) uniform sampler samplers[4]; // asrAtmosphere.glsl's
#include "asrAtmosphere.glsl"
#include "asrWaterShared.glsl"
#include "asrSceneCounts.glsl"
#include "asrProbes.glsl"

layout(local_size_x = 16, local_size_y = 16) in;

layout(set = 1, binding = 3) uniform texture2D depthImage;
layout(set = 1, binding = 37) uniform texture2D planarDistanceImage; // asrProbes.glsl's PlanarRef

// Texels around the point a lookup can read: SHADOW_RECEIVER_REACH, the widest search or
// filter and the normal offset. The cascade is the one asr_shadow_sun() reads: chosen by depth
// along the view, the next one outside its usable window, and over the split blend both.

shared uint sMask[MAX_SHADOW_VIEWS * SHADOW_TILES];
// The group's points' box, in centimetres from the camera, and the local maps it reaches:
// each pixel then tests only those (28 frustums per pixel cost 0.4 ms on the M4).
shared int sLow[3];
shared int sHigh[3];
shared uint sLocals;
shared uint sSeen; // SCENE_SEEN_* of the group's pixels

const uint RECEIVERS_PLANAR = 1u; // push.phase, as asrscene.h
const uint SCENE_SEEN_SKY = 1u;
const uint SCENE_SEEN_WATER = 2u;
const uint WATER_GATE_SEEN = 1u; // ViewRef::waterGate
const uint WATER_GATE_ALWAYS = 2u;

// One element at a time: SPIRV-Cross has no whole-array copy into a buffer for Metal.
void setWaterWork(CountsRef counts, uint work, uvec2 groups)
{
    counts.waterWork[work].groups[0] = groups.x;
    counts.waterWork[work].groups[1] = groups.y;
    counts.waterWork[work].groups[2] = 1u;
}

// The frame shows these: the one group that sets a bit first also writes its arguments.
void noteSeen(ViewRef view, uint bits)
{
    CountsRef counts = CountsRef(push.output_counts);
    if ((counts.seen & bits) == bits)
    {
        return;
    }
    const uint added = bits & ~atomicOr(counts.seen, bits);
    if ((added & SCENE_SEEN_WATER) != 0u)
    {
        const uvec2 planar = planarSize(view);
        setWaterWork(counts, WATER_WORK_SCREEN, (uvec2(view.pixelSize.xy) + 7u) / 8u);
        setWaterWork(counts, WATER_WORK_PLANAR, (planar + 7u) / 8u);
        setWaterWork(counts, WATER_WORK_CULL, uvec2((view.instanceEnd + 63u) / 64u, 1u));
        setWaterWork(counts, WATER_WORK_RECEIVERS, (planar + 15u) / 16u);
    }
    if ((added & SCENE_SEEN_SKY) != 0u)
    {
        counts.starDraw.instanceCount = AtmosphereRef(view.atmosphere).starCount;
    }
}

// Marks the tiles of local map v a lookup at this point reads, if the point is in its reach.
void markLocal(ShadowViewsRef shadows, uint v, vec3 relative)
{
    const ShadowView shadow = shadows.views[v];
    for (int i = 0; i < 6; ++i)
    {
        if (dot(shadow.planes[i], vec4(relative, 1.0)) < 0.0)
        {
            return;
        }
    }
    const float size = float(shadow.rect[2]);
    const vec2 texel = shadowViewPoint(shadow, relative, size).xy;
    const float tile = size / float(SHADOW_TILES);
    const uint columns = shadowTileBits(texel.x - SHADOW_LOCAL_REACH, texel.x + SHADOW_LOCAL_REACH, tile);
    const int first = max(int(floor((texel.y - SHADOW_LOCAL_REACH) / tile)), 0);
    const int last = min(int(ceil((texel.y + SHADOW_LOCAL_REACH) / tile)) - 1, int(SHADOW_TILES) - 1);
    for (int row = first; row <= last; ++row)
    {
        atomicOr(sMask[v * SHADOW_TILES + uint(row)], columns);
    }
}

// Marks the tiles of cascade i a lookup at this point reads; false outside its usable window.
bool markCascade(ShadowViewsRef shadows, uint i, vec3 relative, float size)
{
    const vec4 clip = shadows.views[i].viewProjection * vec4(relative, 1.0);
    const vec2 texel = (clip.xy * 0.5 + 0.5) * size;
    const vec2 inside = min(texel, vec2(size) - texel) - SHADOW_FILTER_MARGIN; // as shadowPlace()
    if (min(inside.x, inside.y) < 0.0 || clip.z < 0.0)
    {
        return false;
    }
    const float tile = size / float(SHADOW_TILES);
    const uint columns = shadowTileBits(texel.x - SHADOW_RECEIVER_REACH, texel.x + SHADOW_RECEIVER_REACH, tile);
    const int first = max(int(floor((texel.y - SHADOW_RECEIVER_REACH) / tile)), 0);
    const int last = min(int(ceil((texel.y + SHADOW_RECEIVER_REACH) / tile)) - 1, int(SHADOW_TILES) - 1);
    for (int row = first; row <= last; ++row)
    {
        atomicOr(sMask[i * SHADOW_TILES + uint(row)], columns);
    }
    return true;
}

void main()
{
    ViewRef view = ViewRef(push.view);
    ShadowViewsRef shadows = ShadowViewsRef(view.shadowViews);
    const bool planarPhase = push.phase == RECEIVERS_PLANAR; // lightReflection() reads the cascades only
    const uint locals = view.shadowCascades == 0u || planarPhase ? 0u : min(shadows.localCount, MAX_LOCAL_SHADOWS);
    const uint words = (SHADOW_CASCADES + locals) * SHADOW_TILES;
    for (uint word = gl_LocalInvocationIndex; word < words; word += 256u)
    {
        sMask[word] = 0u;
    }
    if (gl_LocalInvocationIndex < 3u)
    {
        sLow[gl_LocalInvocationIndex] = 0x7FFFFFFF;
        sHigh[gl_LocalInvocationIndex] = -0x7FFFFFFF;
    }
    if (gl_LocalInvocationIndex == 0u)
    {
        sLocals = 0u; // one writer: every invocation storing it raced (GPU-AV)
        sSeen = 0u;
    }
    barrier();

    const uint count = view.shadowCascades == 0u ? 0u : min(shadows.count, SHADOW_CASCADES);
    const ivec2 pixel = ivec2(gl_GlobalInvocationID.xy);
    bool read = false; // the pixel shows a surface that reads the maps
    vec3 relative = vec3(0.0);
    if (planarPhase)
    {
        // The point lightReflection() (asrWater.glsl) lights at this texel.
        const uvec2 size = planarSize(view);
        if (count != 0u && all(lessThan(uvec2(pixel), size)))
        {
            const float distance = texelFetch(planarDistanceImage, pixel, 0).r;
            vec3 direction = viewDirection(view, (vec2(pixel) + 0.5) / vec2(size) * 2.0 - 1.0);
            direction.z = -direction.z; // from the mirrored eye
            relative = planarEye(view, ProbesRef(view.probes).gridOrigin.w) + direction * distance - view.camera.xyz;
            read = distance > 0.0;
        }
    }
    else if (all(lessThan(vec2(pixel), view.pixelSize.xy)))
    {
        const float depth = texelFetch(depthImage, pixel, 0).r;
        // Back to the camera's space, as the cull's pyramid test projects (reversed depth is
        // near / distance), then to world directions, relative to the camera.
        const float along = view.projection.z / max(depth, 1e-9);
        const vec2 ndc = (vec2(pixel) + 0.5) * view.pixelSize.zw * 2.0 - 1.0 - view.centre.xy;
        const vec3 eye = vec3(ndc.x * along / view.projection.x, -ndc.y * along / view.projection.y, -along);
        relative = eye.x * view.viewRows[0].xyz + eye.y * view.viewRows[1].xyz + eye.z * view.viewRows[2].xyz;
        read = depth > 0.0 && count + locals != 0u;
        uint seen = depth > 0.0 ? 0u : SCENE_SEEN_SKY;
        if (view.waterGate == WATER_GATE_ALWAYS)
        {
            seen |= SCENE_SEEN_WATER;
        }
        else if (view.waterGate == WATER_GATE_SEEN && relative.z < 0.0)
        {
            // Sky below the horizon over the open sea is the void water's.
            const vec3 point = depth > 0.0 ? relative : normalize(relative) * 1e5;
            seen |= waterShown(view, view.camera.xyz + point) ? SCENE_SEEN_WATER : 0u;
        }
        if (seen != 0u)
        {
            atomicOr(sSeen, seen); // no plain read first: it raced (GPU-AV)
        }
    }
    if (locals != 0u)
    {
        if (read)
        {
            const ivec3 cm = ivec3(clamp(relative * 100.0, vec3(-2e9), vec3(2e9)));
            for (int k = 0; k < 3; ++k)
            {
                atomicMin(sLow[k], cm[k] - 1);
                atomicMax(sHigh[k], cm[k] + 1);
            }
        }
        barrier();
        const uint v = SHADOW_CASCADES + gl_LocalInvocationIndex;
        if (gl_LocalInvocationIndex < locals && sLow[0] <= sHigh[0])
        {
            const vec3 low = vec3(sLow[0], sLow[1], sLow[2]) * 0.01;
            const vec3 high = vec3(sHigh[0], sHigh[1], sHigh[2]) * 0.01;
            const vec3 centre = (low + high) * 0.5;
            const vec3 extent = (high - low) * 0.5;
            bool inside = true;
            for (int i = 0; i < 6 && inside; ++i)
            {
                const vec4 plane = shadows.views[v].planes[i];
                inside = dot(plane.xyz, centre) + plane.w >= -dot(abs(plane.xyz), extent);
            }
            if (inside)
            {
                atomicOr(sLocals, 1u << gl_LocalInvocationIndex);
            }
        }
        barrier();
    }
    if (read)
    {
        const float size = view.shadowResolution;
        const float distance = dot(relative, normalize(view.planes[4].xyz)); // as asr_shadow_sun()
        uint i = 0u;
        while (i + 1u < count && distance >= shadows.splits[i])
        {
            ++i;
        }
        for (; i < count && distance < shadows.splits[count - 1u]; ++i)
        {
            if (!markCascade(shadows, i, relative, size))
            {
                continue; // outside its usable window: the next one is read
            }
            const float start = i == 0u ? 0.0 : shadows.splits[i - 1u];
            if (i + 1u < count && distance > mix(shadows.splits[i], start, SHADOW_SPLIT_BLEND))
            {
                markCascade(shadows, i + 1u, relative, size); // blended into the next one
            }
            break;
        }
        for (uint bits = sLocals; bits != 0u; bits &= bits - 1u)
        {
            markLocal(shadows, SHADOW_CASCADES + uint(findLSB(bits)), relative);
        }
    }
    barrier();
    if (gl_LocalInvocationIndex == 0u && sSeen != 0u)
    {
        noteSeen(view, sSeen);
    }

    for (uint word = gl_LocalInvocationIndex; word < words; word += 256u)
    {
        if (sMask[word] != 0u)
        {
            atomicOr(shadows.receivers[word], sMask[word]);
        }
    }
}
