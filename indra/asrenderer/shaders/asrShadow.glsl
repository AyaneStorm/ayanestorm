/**
 * asrShadow.glsl
 * Sun and moon shadows, for every shader that lights a surface: one function, so the resolve
 * and Mac OIT shadow alike (doc/ayanestorm-new-renderer-shadows-rebuild.md). Include after
 * asrSceneCommon.glsl, with set 0's samplers declared.
 *
 * Depths are read with textureGather, the hardware's 2 by 2 reads, and compared here, so no
 * comparison sampler is needed and the blocker search reads the same depths as the filter.
 *
 * Bias, the standard three: the caster pipelines' slope-scaled hardware depth bias; the
 * receiver moved along its normal by the narrowest filter's radius and a texel, times the
 * sine of the light's angle to the normal (so the plane under that filter stays below the
 * point); and half a texel of constant depth.
 *
 * Filter: a blocker search over the narrowest edge's tent and a ring as wide as the widest
 * edge; the blockers' mean height above the receiver gives the edge's radius, height times the
 * real sun's angular radius, never under SHADOW_MIN_RADIUS (1 cm). Up to SHADOW_TENT_RADIUS
 * texels the edge is an exact tent over whole texels; wider, a disc of 16 bilinear taps turned
 * by a hash of the world texel, so its pattern stays put as the camera moves. That still grain
 * is blurred on screen (asrSunShadowBlurC.glsl): the resolve reads the blurred result, Mac OIT
 * layers this function directly.
 */
layout(set = 1, binding = 20) uniform texture2DArray sunShadow;

const uint SHADOW_GATHER_SAMPLER = 0u; // UISampler::LinearClamp: gathers read whole texels
const float SHADOW_DEPTH_BIAS = 0.5;    // texels, as depth
const float SHADOW_FADE = 0.1;          // the share of the reach over which shadows fade out
// An edge widens with its blocker's height above the receiver, as the sun's disc makes it:
// the real sun (0.27 degrees, near enough the moon's too), not EEP's drawn size, which can be
// many times larger. Blockers higher than SHADOW_PCSS_REACH widen it no more.
const float SHADOW_LIGHT_RADIUS = 0.00465; // radians
const float SHADOW_PCSS_REACH = 20.0;      // metres
const float SHADOW_DISC_BLEND = 1.5;       // texels of radius over which the tent gives way to the disc
const float GOLDEN_ANGLE = 2.39996323;
const float TWO_PI = 6.28318531;

uint gShadowPath = 0u; // debug view 11: the last cascade read's path, 0 no blocker near, 1 the tent, 2 the disc
float gShadowDisc = 0.0; // how much of the result came from the disc, across blended cascades
float gShadowBlocker = -1.0; // the last cascade read's mean blocker distance towards the light, metres; -1 none
float gShadowPixel = 0.0; // metres a pixel covers at the point read; 0 unknown
float gShadowTexel = 0.0; // that cascade's metres per texel: the disc's grain, which the screen blur hides (asrSunShadowBlurC.glsl)

vec4 shadowGather(vec2 corner, float layer, float resolution)
{
    return textureGather(sampler2DArray(sunShadow, samplers[SHADOW_GATHER_SAMPLER]), vec3(corner / resolution, layer));
}

// A local light's share of light at a camera-relative point (batch B): view v's map, `l`
// towards the light, `normal` the surface's. The point moves a texel and a half off the surface
// across the light and one texel towards it, then a 3 by 3 texel box with bilinear edges
// (4 gathers) is read, kept inside the map's square. Depth is near / distance (fitLocal()).
float asr_shadow_local(uint v, vec3 relative, vec3 normal, vec3 l)
{
    ViewRef view = ViewRef(push.view);
    ShadowViewsRef shadows = ShadowViewsRef(view.shadowViews);
    if (v < SHADOW_CASCADES || v >= SHADOW_CASCADES + min(shadows.localCount, MAX_LOCAL_SHADOWS) || view.shadowCascades == 0u)
    {
        return 1.0;
    }
    const ShadowView shadow = shadows.views[v];
    const float w = (shadow.viewProjection * vec4(relative, 1.0)).w;
    const float texel = shadow.lightDirection.w * max(w, 1e-3);
    const float nl = clamp(dot(normal, l), 0.0, 1.0);
    const vec3 moved = relative + normal * (texel * 1.5 * sqrt(1.0 - nl * nl)) + l * texel;
    const vec4 clip = shadow.viewProjection * vec4(moved, 1.0);
    if (clip.w <= 0.0)
    {
        return 1.0;
    }
    const float size = float(shadow.rect[2]);
    const vec2 corner = vec2(shadow.rect[0], shadow.rect[1]);
    const vec2 at = clamp((clip.xy / clip.w * 0.5 + 0.5) * size, vec2(2.0), vec2(size - 2.0)) + corner;
    const float depth = clip.z / clip.w;
    const vec2 p = at - 0.5;
    const vec2 base = floor(p);
    const vec2 f = p - base;
    const float layer = float(shadow.layer);
    const float resolution = view.shadowResolution;
    // Columns and rows base - 1 to base + 2, weighted 1 - f, 1, 1, f: three texels wide.
    const vec4 wx = vec4(1.0 - f.x, 1.0, 1.0, f.x);
    const vec4 wy = vec4(1.0 - f.y, 1.0, 1.0, f.y);
    float lit = 0.0;
    for (int by = 0; by < 2; ++by)
    {
        for (int bx = 0; bx < 2; ++bx)
        {
            // textureGather's order: (0, 1), (1, 1), (1, 0), (0, 0).
            const vec4 stored = shadowGather(base + vec2(bx * 2, by * 2), layer, resolution);
            const vec4 pass = vec4(greaterThanEqual(vec4(depth), stored));
            const float x0 = wx[bx * 2];
            const float x1 = wx[bx * 2 + 1];
            const float y0 = wy[by * 2];
            const float y1 = wy[by * 2 + 1];
            lit += pass.w * x0 * y0 + pass.z * x1 * y0 + pass.x * x0 * y1 + pass.y * x1 * y1;
        }
    }
    return lit / 9.0;
}

// The narrowest filter's radius in this cascade's texels: SHADOW_MIN_RADIUS, at least
// SHADOW_MIN_RADIUS_FLOOR texels.
float shadowMinRadius(float texel)
{
    return clamp(SHADOW_MIN_RADIUS / texel, SHADOW_MIN_RADIUS_FLOOR, SHADOW_MIN_RADIUS_TEXELS);
}

// One cascade's share of light at texel position `at`, receiver depth `depth` (biased). A
// light is 1 where the receiver is at or above the stored depth (depth 1 lies towards the
// light; 0 is nothing cast).
float shadowCascade(ShadowView shadow, vec2 at, float depth, float resolution)
{
    const float texel = shadow.lightDirection.w;
    gShadowTexel = texel;
    const float layer = float(shadow.layer);
    const float minRadius = shadowMinRadius(texel);
    const float search = clamp(SHADOW_PCSS_REACH * SHADOW_LIGHT_RADIUS / texel, minRadius, SHADOW_FILTER_TEXELS);
    const float tentRadius = min(minRadius, SHADOW_TENT_RADIUS);

    // The tent over whole texels: 4 by 4 gathers, 8 by 8 texels around the point, each texel
    // weighted by (r - |dx|)(r - |dy|). Its reads are also the dense middle of the search, so a
    // caster a texel wide (a hair strand) is never missed between sparse taps.
    float tent = 0.0;
    float tentTotal = 0.0;
    float blockers = 0.0;
    float blockerDepth = 0.0;
    const vec2 base = floor(at - 0.5) - 2.0;
    for (int y = 0; y < 4; ++y)
    {
        for (int x = 0; x < 4; ++x)
        {
            const vec2 corner = base + vec2(float(2 * x), float(2 * y));
            const vec4 stored = shadowGather(corner, layer, resolution);
            // Gather order: (low x, high y), (high x, high y), (high x, low y), (low x, low y).
            // A 4-texel box with 1-texel linear edges, not a tent: at any offset it weighs each of
            // the blended casters' 4x4 dither residues alike, so the dither averages to its alpha
            // exactly. A tent left it as a grid of dots on walls past the screen blur's reach
            // (glass shadows, user, 18 Dec 2026).
            const vec2 low = clamp(vec2(2.5) - abs(corner - 0.5 - at), vec2(0.0), vec2(1.0));
            const vec2 high = clamp(vec2(2.5) - abs(corner + 0.5 - at), vec2(0.0), vec2(1.0));
            const vec4 w = vec4(low.x * high.y, high.x * high.y, high.x * low.y, low.x * low.y);
            tent += dot(step(stored, vec4(depth)), w);
            tentTotal += dot(w, vec4(1.0));
            const vec4 high4 = vec4(greaterThan(stored, vec4(depth)));
            blockers += dot(high4, vec4(1.0));
            blockerDepth += dot(high4, stored);
        }
    }
    tent /= tentTotal;

    // The ring: 8 gathers on a circle as wide as the widest edge this cascade can show, turned
    // by a hash of the place on the world grid (shadow.origin anchors the window on it). By texel
    // far away; close up by a fraction of one, no wider than a pixel: a texel there covers more
    // pixels than the screen blur reaches, and hair shadows showed as dots on faces (user, 23
    // December 2026).
    const int parts = gShadowPixel > 0.0 ? 1 << int(clamp(ceil(log2(texel / gShadowPixel)), 0.0, 5.0)) : 1;
    const vec2 world = vec2((ivec2(floor(at * float(parts))) + shadow.origin * parts) & 1023);
    const float angle = TWO_PI * fract(52.9829189 * fract(dot(world, vec2(0.06711056, 0.00583715))));
    if (search > SHADOW_TENT_RADIUS)
    {
        for (int k = 0; k < 8; ++k)
        {
            const float a = angle + float(k) * (TWO_PI / 8.0);
            const vec2 tap = floor(at + vec2(cos(a), sin(a)) * search - 0.5) + 1.0; // between 4 texel centres
            const vec4 stored = shadowGather(tap, layer, resolution);
            const vec4 high4 = vec4(greaterThan(stored, vec4(depth)));
            blockers += dot(high4, vec4(1.0));
            blockerDepth += dot(high4, stored);
        }
    }
    if (blockers == 0.0)
    {
        gShadowPath = 0u;
        gShadowBlocker = -1.0;
        return 1.0;
    }
    const float height = (blockerDepth / blockers - depth) * shadow.depthRange; // metres above the receiver
    gShadowBlocker = height;
    const float radius = clamp(height * SHADOW_LIGHT_RADIUS / texel, minRadius, search);
    const float tentEnd = tentRadius + 0.5 * SHADOW_DISC_BLEND; // the disc starts blending in here, from 0
    if (radius <= tentEnd && minRadius <= SHADOW_TENT_RADIUS)
    {
        gShadowPath = 1u;
        return tent;
    }
    gShadowPath = 2u;

    // The disc: 16 taps on a Vogel spiral of the edge's radius.
    float disc = 0.0;
    vec2 direction = vec2(cos(angle), sin(angle));
    const vec2 golden = vec2(cos(GOLDEN_ANGLE), sin(GOLDEN_ANGLE));
    for (int k = 0; k < 16; ++k)
    {
        const vec2 q = at + direction * (radius * sqrt((float(k) + 0.5) / 16.0)) - 0.5;
        // Each tap nudged, by under 2 texels, onto its own one of the 4x4 dither's 16 world
        // residues: the 16 taps hold each once, so blended casters average to their alpha.
        const ivec2 texelAt = ivec2(floor(q + 0.5));
        const ivec2 want = ivec2(k & 3, k >> 2);
        const ivec2 delta = ((want - ((texelAt + shadow.origin) & 3)) + 5) % 4 - 1; // in -1..2
        // That texel alone: bilinear mixed residues again and brought the grain back (tested).
        const vec4 stored = shadowGather(vec2(texelAt + delta) + 1.0, layer, resolution);
        disc += step(stored.w, depth); // the gather's (low x, low y)
        direction = vec2(direction.x * golden.x - direction.y * golden.y, direction.x * golden.y + direction.y * golden.x);
    }
    disc *= 1.0 / 16.0;
    if (minRadius > SHADOW_TENT_RADIUS)
    {
        return disc; // the tent was narrower than this cascade's narrowest edge: search only
    }
    return mix(tent, disc, clamp((radius - tentEnd) / SHADOW_DISC_BLEND, 0.0, 1.0));
}

// Where a point falls in cascade i: x, y in texels; z its biased depth; w how far inside the
// usable window it is, in texels (negative: outside, or past the light's side).
// How far the face being shaded has moved since each slower cascade was drawn: shadowFollow().
vec3 gShadowMoved[SHADOW_SLOW_CASCADES] = vec3[SHADOW_SLOW_CASCADES](vec3(0.0), vec3(0.0));

// The slower cascades are drawn some 10 times a second and once a second: in between, a walking
// avatar stepped out of its own old shadow and its back flickered grey (user, 22 December 2026).
// So a worn or rigged face reads them where it stood when they were drawn. Call before the
// lookups. A jump past SHADOW_FOLLOW_MAX, or no position kept yet (NaN), reads in place.
const float SHADOW_FOLLOW_MAX = 4.0; // metres
void shadowFollow(ViewRef view, uint instanceIndex)
{
    const Instance instance = InstancesRef(push.instances).items[instanceIndex];
    if ((instance.flags & INSTANCE_BOUND) == 0u || view.shadowCascades == 0u)
    {
        return;
    }
    const vec3 now = vec3(instance.rows[0].w, instance.rows[1].w, instance.rows[2].w);
    for (uint c = 0u; c < SHADOW_SLOW_CASCADES; ++c)
    {
        const uint at = shadowOriginAt(instanceIndex, c);
        const uvec3 kept = uvec3(shadowOrigins(view).items[at], shadowOrigins(view).items[at + 1u], shadowOrigins(view).items[at + 2u]);
        const vec3 moved = now - uintBitsToFloat(kept);
        gShadowMoved[c] = kept.x != LOD_UNKNOWN && dot(moved, moved) < SHADOW_FOLLOW_MAX * SHADOW_FOLLOW_MAX ? moved : vec3(0.0);
    }
}

// Where cascade i has a point `relative` to the camera.
vec3 shadowPointIn(uint i, vec3 relative)
{
    const uint first = SHADOW_CASCADES - SHADOW_SLOW_CASCADES;
    return i < first ? relative : relative - gShadowMoved[min(i - first, SHADOW_SLOW_CASCADES - 1u)];
}

vec4 shadowPlace(ShadowView shadow, vec3 relative, vec3 normal, float resolution)
{
    const float texel = shadow.lightDirection.w;
    const float nl = clamp(dot(normal, shadow.lightDirection.xyz), 0.0, 1.0);
    const float offset = (shadowMinRadius(texel) + 1.0) * texel * sqrt(1.0 - nl * nl);
    const vec4 clip = shadow.viewProjection * vec4(relative + normal * offset, 1.0);
    const vec2 at = (clip.xy * 0.5 + 0.5) * resolution;
    const vec2 inside = min(at, vec2(resolution) - at) - SHADOW_FILTER_MARGIN;
    return vec4(at, clip.z + SHADOW_DEPTH_BIAS * texel / shadow.depthRange, clip.z < 0.0 ? -1.0 : min(inside.x, inside.y));
}

// The share of the shadowing light (GpuShadowViews::light) that reaches a point `relative` to
// the camera, with this normal. The cascade is chosen by the point's depth along the view
// against the split distances (GpuShadowViews::splits); over the last SHADOW_SPLIT_BLEND of a
// slice the next cascade is read too and blended in, so the step between them shows no line.
// A point outside its cascade's usable window (the corners of a slice touch its sphere) reads
// the next one.
float asr_shadow_sun(vec3 relative, vec3 normal)
{
    ViewRef view = ViewRef(push.view);
    if (view.shadowCascades == 0u)
    {
        return 1.0;
    }
    ShadowViewsRef shadows = ShadowViewsRef(view.shadowViews);
    const uint count = shadows.count;
    if (count == 0u)
    {
        return 1.0;
    }
    const float depth = dot(relative, normalize(view.planes[4].xyz));
    const float reach = shadows.splits[count - 1u];
    if (depth >= reach)
    {
        return 1.0;
    }
    gShadowPixel = 2.0 * length(relative) / (view.projection.y * view.pixelSize.y);
    const float resolution = view.shadowResolution;
    uint i = 0u;
    while (i + 1u < count && depth >= shadows.splits[i])
    {
        ++i;
    }
    for (; i < count; ++i)
    {
        const ShadowView shadow = shadows.views[i];
        const vec4 place = shadowPlace(shadow, shadowPointIn(i, relative), normal, resolution);
        if (place.w < 0.0)
        {
            continue;
        }
        float lit = shadowCascade(shadow, place.xy, place.z, resolution);
        gShadowDisc = gShadowPath == 2u ? 1.0 : 0.0;
        const float start = i == 0u ? 0.0 : shadows.splits[i - 1u];
        const float blendFrom = mix(shadows.splits[i], start, SHADOW_SPLIT_BLEND);
        if (depth > blendFrom && i + 1u < count)
        {
            const ShadowView next = shadows.views[i + 1u];
            const vec4 outer = shadowPlace(next, shadowPointIn(i + 1u, relative), normal, resolution);
            if (outer.w >= 0.0)
            {
                // Blur information blends with visibility: the last read alone must not decide it.
                const uint path = gShadowPath;
                const float texel = gShadowTexel;
                const float nextLit = shadowCascade(next, outer.xy, outer.z, resolution);
                const float w = smoothstep(blendFrom, shadows.splits[i], depth);
                lit = mix(lit, nextLit, w);
                gShadowDisc = mix(gShadowDisc, gShadowPath == 2u ? 1.0 : 0.0, w);
                gShadowTexel = mix(texel, gShadowTexel, w);
                gShadowPath = w < 0.5 ? path : gShadowPath;
            }
        }
        return mix(lit, 1.0, smoothstep(reach * (1.0 - SHADOW_FADE), reach, depth));
    }
    return 1.0;
}

// Debug view 8: the first cascade whose map holds the point, SHADOW_NO_CASCADE past them all.
const uint SHADOW_NO_CASCADE = 0xFFFFFFFFu;
// The cascade asr_shadow_sun() reads first: by depth along the view, the next one outside a
// usable window.
uint shadowCascadeAt(vec3 relative)
{
    ViewRef view = ViewRef(push.view);
    ShadowViewsRef shadows = ShadowViewsRef(view.shadowViews);
    const uint count = shadows.count;
    const float depth = dot(relative, normalize(view.planes[4].xyz));
    if (count == 0u || depth >= shadows.splits[count - 1u])
    {
        return SHADOW_NO_CASCADE;
    }
    uint i = 0u;
    while (i + 1u < count && depth >= shadows.splits[i])
    {
        ++i;
    }
    for (; i < count; ++i)
    {
        if (shadowPlace(shadows.views[i], relative, vec3(0.0), view.shadowResolution).w >= 0.0)
        {
            return i;
        }
    }
    return SHADOW_NO_CASCADE;
}

// The sun's and the moon's share: only the light the maps were drawn from is shadowed. A
// surface whose normal faces away from the light is in shadow without a lookup (OpenGL's
// rule, sampleDirectionalShadow). `seen`, the triangle's face turned to the camera, is kept
// for the callers.
vec2 sunMoonShadow(vec3 relative, vec3 normal, vec3 seen)
{
    const uint light = ShadowViewsRef(ViewRef(push.view).shadowViews).light;
    ExposureRef e = ExposureRef(ViewRef(push.view).exposure);
    const vec3 toLight = light == SHADOW_LIGHT_MOON ? e.moonDirection : e.sunDirection;
    const bool away = dot(normal, toLight) <= 0.0;
    const float shadow = light != SHADOW_LIGHT_NONE && away ? 0.0 : asr_shadow_sun(relative, normal);
    return light == SHADOW_LIGHT_SUN ? vec2(shadow, 1.0) : light == SHADOW_LIGHT_MOON ? vec2(1.0, shadow) : vec2(1.0);
}
