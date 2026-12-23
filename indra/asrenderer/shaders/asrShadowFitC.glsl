/**
 * asrShadowFitC.glsl
 * Places the sun's or moon's cascades for this frame and marks what their static cache must
 * redraw (doc/ayanestorm-new-renderer-shadows.md, The design, items 1 and 2). One workgroup:
 * first a thread per cascade places it, then a thread per cascade and tile row marks its
 * dirty tiles (GpuShadowViews::dirty).
 *
 * Reach: view.shadowDistance, the draw distance up to 512 m, whatever the screen shows, so
 * the cascades never change size as the camera turns. Each cascade is a box around a sphere centred on the camera: a fixed area whichever
 * way the camera looks. Its radius moves in quarter octave steps and keeps its step until the
 * reach leaves it. The window sits on whole texels of a grid anchored in the world across the
 * light, and depth is measured from a world origin along the light stepped by a quarter of
 * the radius, so the cache only scrolls. The light is the one the cache was drawn for, moved
 * when the real one leaves it by more than view.shadowLightStep.
 *
 * Dirty: the whole cascade on a new radius, light, depth origin, LOD scale or a first frame;
 * otherwise the strips that scrolled into view and the footprints of the world spheres the
 * store reported (a negative radius: everything).
 */
#version 460
#extension GL_GOOGLE_include_directive : require
#extension GL_EXT_nonuniform_qualifier : require
#include "asrSceneCommon.glsl"

layout(set = 0, binding = 1) uniform sampler samplers[4];
#include "asrAtmosphere.glsl"

layout(local_size_x = 128) in;


// The practical split scheme: mostly logarithmic from the camera's near plane to
// ASRendererShadowDistance, a little even so the far cascades are not all at the far end. At
// 128 m and a 0.1 m near plane: 1.5, 5.4, 23.6 and 128 m, with one more halfway (in ratio)
// through the third, at 11 m: past 5.4 m texels went from 6 to 27 mm at once, and an avatar's
// shadow lost its shape as the camera backed off (user, 22 December 2026). Cascade 0's texels (about 1.5 mm)
// are finer than the narrowest edge needs, on purpose: sized to it (3.3 mm, cascade 0 to 3 m),
// alpha tested hair locks switched whole texels as they swayed and the edges jumped from frame
// to frame (close-up, 1 December 2026); finer texels move smoothly under the disc.
const float SPLIT_LOG_SHARE = 0.97;
const float SHADOW_NEAREST = 0.05; // metres: the near plane the splits start from, at least
const float QUARTER_OCTAVE = 1.18920712; // 2^(1/4)

// The bounding sphere of the view frustum between distances `from` and `to` along the view
// axis (the stable CSM fit): its radius depends only on the slice and the field of view, so
// it does not change as the camera turns, and nothing shimmers. `spread` is the squared
// tangent of the half-diagonal of the view. Returns the centre's distance along the axis, and
// the radius.
vec2 sliceSphere(float from, float to, float spread)
{
    const float along = min(to, 0.5 * (from + to) * (1.0 + spread));
    const float radius = sqrt((to - along) * (to - along) + to * to * spread);
    return vec2(along, radius);
}

shared vec3 sLight;
shared bool sLightMoved;
shared uint sLightKind;
shared vec3 sU[SHADOW_CASCADES];
shared vec3 sV[SHADOW_CASCADES];
shared vec2 sOffset[SHADOW_CASCADES]; // the camera's place in its window, metres from the window's centre
shared float sTexel[SHADOW_CASCADES];
// Each cascade's split, written to GpuShadowViews::splits whole by one thread: Metal writes a
// vector's element in device memory as the whole vector, so four threads writing one each
// lost all but one, and every point lay past the reach (close-up, 1 December 2026).
shared float sSplit[SHADOW_CASCADES];
shared ivec2 sShift[SHADOW_CASCADES];
shared bool sFull[SHADOW_CASCADES];

float evenSplit(uint k, float near, float far)
{
    const float t = float(k) / float(SHADOW_CASCADES - 1u);
    return mix(near + (far - near) * t, near * pow(far / near, t), SPLIT_LOG_SHARE);
}

const uint SPLIT_ADDED = SHADOW_CASCADES - 2u; // the one halfway between its neighbours

float splitAt(uint k, float near, float far)
{
    return k < SPLIT_ADDED ? evenSplit(k, near, far)
         : k > SPLIT_ADDED ? evenSplit(k - 1u, near, far)
         : sqrt(evenSplit(k - 1u, near, far) * evenSplit(k, near, far));
}

#include "asrShadowPlace.glsl"
#include "asrLights.glsl"

// Local maps (batch B): a projector's view, placed from its light record every frame. Its
// matrix is camera-relative like every view's, so the cache holds while the light stays put:
// drawn whole when the light is new, moved or resized (LIGHT_SHADOW_RESET, set by
// prepareLights()), or when an update left it out.
shared bool sLocalFull[MAX_LOCAL_SHADOWS];

void fitLocal(ViewRef view, ShadowViewsRef shadows, Light light)
{
    const uint v = light.shadowView;
    const uint place = light.shadowPlace;
    const float cell = view.shadowResolution / float(SHADOW_LOCAL_CELLS);
    const ShadowView old = shadows.views[v];
    ShadowView shadow;
    shadow.rect[0] = uint(float(place & 15u) * cell);
    shadow.rect[1] = uint(float((place >> 4) & 15u) * cell);
    shadow.rect[2] = uint(float((place >> 8) & 15u) * cell);
    shadow.layer = SHADOW_CASCADES + ((place >> 12) & 3u);

    // Reversed depth from the near plane, near / distance: 1 on it, towards 0 far away. The
    // near plane stands a centimetre past the projector's face, so the light's own prim, which
    // ends there, never casts (the draw clips at it).
    const vec3 apex = light.origin.xyz - view.camera.xyz;
    const vec3 f = normalize(light.forward.xyz);
    const vec3 r = normalize(cross(f, light.up.xyz));
    const vec3 u = cross(r, f);
    const float tanY = max(light.frustum.x, 1e-3);
    const float tanX = tanY * max(light.frustum.y, 1e-3);
    const float near = max(light.up.w + 0.01, SHADOW_LOCAL_NEAR);
    const float far = light.up.w + max(light.frustum.z, 0.01);
    const vec4 rowX = vec4(r / tanX, -dot(r, apex) / tanX);
    const vec4 rowY = vec4(u / tanY, -dot(u, apex) / tanY);
    const vec4 rowW = vec4(f, -dot(f, apex));
    shadow.viewProjection = transpose(mat4(rowX, rowY, vec4(0.0, 0.0, 0.0, near), rowW));
    const vec3 sideX = normalize(f * tanX - r);
    const vec3 sideX2 = normalize(f * tanX + r);
    const vec3 sideY = normalize(f * tanY - u);
    const vec3 sideY2 = normalize(f * tanY + u);
    shadow.planes[0] = vec4(sideX, -dot(sideX, apex));
    shadow.planes[1] = vec4(sideX2, -dot(sideX2, apex));
    shadow.planes[2] = vec4(sideY, -dot(sideY, apex));
    shadow.planes[3] = vec4(sideY2, -dot(sideY2, apex));
    shadow.planes[4] = vec4(f, -dot(f, apex) - near);
    shadow.planes[5] = vec4(-f, dot(f, apex) + far);
    shadow.lightDirection = vec4(f, 2.0 * max(tanX, tanY) / float(max(shadow.rect[2], 1u)));
    shadow.depthRange = far;
    shadow.origin = ivec2(0);
    shadow.previousOrigin = ivec2(0);
    shadow.depthOrigin = near;
    shadow.lodScale = view.projection.w;
    shadow.valid = 1u;
    sLocalFull[v - SHADOW_CASCADES] = (place & LIGHT_SHADOW_RESET) != 0u || old.valid == 0u || old.lodScale != view.projection.w ||
                                      old.rect[0] != shadow.rect[0] || old.rect[1] != shadow.rect[1] || old.rect[2] != shadow.rect[2] ||
                                      old.layer != shadow.layer || (shadows.redraw & (1u << v)) != 0u;
    shadows.views[v] = shadow;
}

// The dirty tiles of local map v's row: all of them drawn whole, else the store's spheres.
uint localDirtyRow(ViewRef view, ShadowView shadow, bool full, uint row)
{
    if (full)
    {
        return 0xFFFFFFFFu;
    }
    const float size = float(shadow.rect[2]);
    const float tile = size / float(SHADOW_TILES);
    const float rowLow = float(row) * tile;
    const float rowHigh = rowLow + tile;
    SpheresRef spheres = SpheresRef(view.shadowDirty);
    uint mask = 0u;
    for (uint i = 0u; i < view.shadowDirtyCount && mask != 0xFFFFFFFFu; ++i)
    {
        const vec4 sphere = spheres.items[i];
        if (sphere.w < 0.0)
        {
            return 0xFFFFFFFFu;
        }
        const vec3 relative = sphere.xyz - view.camera.xyz;
        bool inside = true;
        for (int p = 0; p < 6 && inside; ++p)
        {
            inside = dot(shadow.planes[p], vec4(relative, 1.0)) >= -sphere.w;
        }
        if (!inside)
        {
            continue;
        }
        const vec4 at = shadowViewPoint(shadow, relative, size);
        if (at.w <= sphere.w)
        {
            return 0xFFFFFFFFu; // around the apex: everything
        }
        const vec4 bounds = shadowSphereTexels(shadow, relative, sphere.w, size); // each axis at its own texel
        if (bounds.w > rowLow && bounds.z < rowHigh)
        {
            mask |= shadowTileBits(bounds.x, bounds.y, tile);
        }
    }
    return mask;
}

void main()
{
    ViewRef view = ViewRef(push.view);
    ShadowViewsRef shadows = ShadowViewsRef(view.shadowViews);
    // Every frame: the receiver tiles start empty (asrShadowReceiversC.glsl marks them).
    for (uint word = gl_LocalInvocationID.x; word < MAX_SHADOW_VIEWS * SHADOW_TILES; word += gl_WorkGroupSize.x)
    {
        shadows.receivers[word] = 0u;
    }
    if (view.shadowUpdate == 0u)
    {
        // Between updates (ASRendererShadowInterval): keepView().
        const uint k = gl_LocalInvocationID.x;
        if (k < shadows.count && shadows.views[k].valid != 0u)
        {
            ShadowView shadow = shadows.views[k];
            keepView(shadow, view.camera.xyz);
            shadows.views[k] = shadow;
        }
        if (k == 0u)
        {
            shadows.keep = 0xFu; // asrShadowDemandC.glsl: nothing drawn whole
        }
        return;
    }
    const uint cascades = min(view.shadowCascades, SHADOW_CASCADES);
    const uint t = gl_LocalInvocationID.x;
    const float size = view.shadowResolution;

    // Fixed splits from the near plane: never sized from what the screen shows (that made the
    // cascades jump as the camera turned, 26 November 2026). Each cascade is its slice's
    // bounding sphere, centred along the view (sliceSphere()), so the nearest one covers the
    // first metre or two at about 2 mm a texel for a close-up.
    const float near = max(view.projection.z, SHADOW_NEAREST);
    const float far = max(view.shadowDistance, near * 4.0);
    const vec3 forward = normalize(view.planes[4].xyz);
    const float spread = 1.0 / (view.whole.x * view.whole.x) + 1.0 / (view.whole.y * view.whole.y); // the same in every tile

    if (t == 0u)
    {
        const Atmosphere a = loadAtmosphere(view.atmosphere);
        // A light casts as long as any of its disc is up, for that part still lights surfaces
        // (lightAboveHorizon()): cut at its centre, the setting sun shone through buildings
        // down to -3 degrees, and lower from a skybox, whose horizon dips (user, 10 December
        // 2026). Once the centre has set, the shadows stay those of a light on the horizon.
        const vec3 from = atmosphereCamera(a);
        const bool sunUp = lightAboveHorizon(a, from, a.sunDirection, acos(clamp(a.sunCosRadius, -1.0, 1.0))) > 1e-4; // past rounding
        const bool moonUp = lightAboveHorizon(a, from, a.moonDirection, a.moonAngularRadius) > 1e-4;
        const uint light = cascades == 0u ? SHADOW_LIGHT_NONE
                         : sunUp ? SHADOW_LIGHT_SUN : moonUp ? SHADOW_LIGHT_MOON : SHADOW_LIGHT_NONE;
        const vec3 source = light == SHADOW_LIGHT_MOON ? a.moonDirection : a.sunDirection;
        const vec3 real = normalize(vec3(source.xy, max(source.z, 0.005)));
        const vec4 cached = shadows.cachedLight;
        const bool switched = uint(cached.w) != light;
        const bool moved = switched || dot(real, cached.xyz) < view.shadowLightStep;
        // Another light casts: every cascade is redrawn now, due or not (shadowDueOf()).
        shadows.forcedDue = switched ? (1u << SHADOW_CASCADES) - 1u : 0u;
        if (moved)
        {
            shadows.cachedLight = vec4(real, float(light));
        }
        sLight = moved ? real : cached.xyz;
        sLightMoved = moved;
        sLightKind = light;
        shadows.count = light == SHADOW_LIGHT_NONE ? 0u : cascades;
        shadows.light = light;
    }
    barrier();
    const bool lit = sLightKind != SHADOW_LIGHT_NONE;

    // The local maps, whatever the sun does. prepareLights() numbers them from SHADOW_CASCADES.
    const uint locals = cascades == 0u || view.lights == 0ul ? 0u : min(LightsRef(view.lights).shadowCount, MAX_LOCAL_SHADOWS);
    if (t == 0u)
    {
        shadows.localCount = locals;
    }
    if (locals != 0u)
    {
        LightsRef lights = LightsRef(view.lights);
        for (uint i = t; i < lights.count; i += gl_WorkGroupSize.x)
        {
            const uint v = lights.lights[i].shadowView;
            if (v >= SHADOW_CASCADES && v < SHADOW_CASCADES + locals)
            {
                fitLocal(view, shadows, lights.lights[i]);
            }
        }
    }

    if (lit && t < cascades && shadows.views[t].valid != 0u && (shadowDueOf(view) & (1u << t)) == 0u)
    {
        // Not due this frame (each cascade has its own rate: view.shadowDue): as between
        // updates, its window stays where its map was drawn, and the spheres below still mark
        // its tiles for its next update.
        ShadowView shadow = shadows.views[t];
        shadows.previous[t] = shadow;
        const vec3 toLight = shadow.lightDirection.xyz;
        const vec3 u = uAcross(toLight);
        const vec3 v = cross(toLight, u);
        const float radius = shadow.lightDirection.w * size * 0.5;
        sOffset[t] = placeView(shadow, u, v, toLight, radius, view.camera.xyz);
        shadows.views[t] = shadow;
        sSplit[t] = splitAt(t + 1u, near, far); // where readers leave it, along the view
        sU[t] = u;
        sV[t] = v;
        sTexel[t] = shadow.lightDirection.w;
        sShift[t] = ivec2(0);
        sFull[t] = false;
    }
    else if (lit && t < cascades)
    {
        const ShadowView old = shadows.views[t];
        shadows.previous[t] = old; // the static layout puts it back if the pool cannot take this cascade
        const float to = splitAt(t + 1u, near, far);
        const vec2 sphere = sliceSphere(t == 0u ? near : splitAt(t, near, far), to, spread);
        const float needed = sphere.y;
        const float oldRadius = old.lightDirection.w * size * 0.5;
        // Its own map's light, not only this frame's move: a cascade that was not due when the
        // light moved still holds the old one.
        const bool sameLight = all(equal(old.lightDirection.xyz, sLight));
        const bool keep = old.valid != 0u && !sLightMoved && sameLight && oldRadius >= needed && oldRadius <= needed * QUARTER_OCTAVE * QUARTER_OCTAVE;
        const float radius = keep ? oldRadius : exp2(ceil(log2(needed) * 4.0) * 0.25);
        const float texel = 2.0 * radius / size;

        const vec3 toLight = sLight;
        const vec3 u = uAcross(toLight);
        const vec3 v = cross(toLight, u);
        const vec3 camera = view.camera.xyz;
        const vec3 centre = camera + forward * sphere.x; // the window's centre: whole texels of the world grid
        const ivec2 origin = ivec2(floor(vec2(dot(centre, u), dot(centre, v)) / texel + 0.5));
        const float depthStep = radius * 0.25;
        const float depthOrigin = floor(dot(centre, toLight) / depthStep + 0.5) * depthStep;

        const ivec2 shift = origin - old.origin;
        // A cascade an earlier update left out (GpuShadowViews::redraw) kept its cache, whatever
        // that update's marks were: drawn whole now.
        const bool full = !keep || old.valid == 0u || depthOrigin != old.depthOrigin || old.lodScale != view.projection.w ||
                          abs(shift.x) >= int(size) || abs(shift.y) >= int(size) || (shadows.redraw & (1u << t)) != 0u;

        ShadowView shadow;
        shadow.origin = origin;
        shadow.depthOrigin = depthOrigin;
        const vec2 offset = placeView(shadow, u, v, toLight, radius, camera); // under half a texel
        shadow.layer = t;
        shadow.previousOrigin = full ? origin : old.origin;
        shadow.lodScale = view.projection.w;
        shadow.valid = 1u;
        shadow.rect[0] = 0u;
        shadow.rect[1] = 0u;
        shadow.rect[2] = 0u;
        shadows.views[t] = shadow;
        sSplit[t] = to; // where readers leave it, along the view

        sU[t] = u;
        sV[t] = v;
        sOffset[t] = offset;
        sTexel[t] = texel;
        sShift[t] = full ? ivec2(0) : shift;
        sFull[t] = full;
    }
    memoryBarrierBuffer(); // fitLocal()'s views, read by other threads below
    barrier();
    if (t == 0u && lit)
    {
        for (uint k = 0u; k < cascades; ++k)
        {
            shadows.splits[k] = sSplit[k];
        }
    }

    // A cascade drawn whole, or gone, holds none of what it held: its demand starts again
    // (asrShadowDemandC.glsl).
    if (t == 0u)
    {
        uint keep = 0u;
        for (uint k = 0u; k < SHADOW_CASCADES; ++k)
        {
            keep |= lit && k < cascades && !sFull[k] ? 1u << k : 0u;
        }
        shadows.keep = keep;
    }

    for (uint i = t; i < locals * SHADOW_TILES; i += gl_WorkGroupSize.x)
    {
        const uint v = SHADOW_CASCADES + i / SHADOW_TILES;
        const uint row = i % SHADOW_TILES;
        shadows.dirty[v * SHADOW_TILES + row] |= localDirtyRow(view, shadows.views[v], sLocalFull[v - SHADOW_CASCADES], row);
    }

    if (!lit || t >= cascades * SHADOW_TILES)
    {
        return;
    }
    const uint c = t / SHADOW_TILES;
    const uint row = t % SHADOW_TILES;
    const float tileTexels = size / float(SHADOW_TILES);
    uint mask = 0u;
    if (sFull[c])
    {
        mask = 0xFFFFFFFFu;
    }
    else
    {
        // Strips: texels whose world texel was outside last frame's window.
        const ivec2 shift = sShift[c];
        const float rowLow = float(row) * tileTexels;
        const float rowHigh = rowLow + tileTexels;
        const bool rowNew = (shift.y > 0 && rowHigh > size - float(shift.y)) || (shift.y < 0 && rowLow < float(-shift.y));
        mask = rowNew ? 0xFFFFFFFFu
             : shift.x > 0 ? shadowTileBits(size - float(shift.x), size, tileTexels)
             : shift.x < 0 ? shadowTileBits(0.0, float(-shift.x), tileTexels) : 0u;

        // The store's spheres: what was added, removed, changed, or started or stopped moving.
        SpheresRef spheres = SpheresRef(view.shadowDirty);
        const vec3 u = sU[c];
        const vec3 v = sV[c];
        const float texel = sTexel[c];
        const vec2 offset = sOffset[c];
        for (uint i = 0u; i < view.shadowDirtyCount && mask != 0xFFFFFFFFu; ++i)
        {
            const vec4 sphere = spheres.items[i];
            if (sphere.w < 0.0)
            {
                mask = 0xFFFFFFFFu;
                break;
            }
            const vec3 relative = sphere.xyz - view.camera.xyz;
            const vec2 at = (vec2(dot(relative, u), dot(relative, v)) + offset) / texel + size * 0.5;
            const float reach = sphere.w / texel;
            if (at.y + reach > rowLow && at.y - reach < rowHigh)
            {
                mask |= shadowTileBits(at.x - reach, at.x + reach, tileTexels);
            }
        }
    }
    // Added to the LOD marks gathered since the last update; the store pass clears them.
    shadows.dirty[c * SHADOW_TILES + row] |= mask;
}
