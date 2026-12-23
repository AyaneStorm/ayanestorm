/**
 * asrSceneResolve.glsl
 * Turns the visibility buffer into lit pixels: each visible pixel is shaded once, whatever
 * was drawn over or under it. Barycentrics and their screen derivatives come from the
 * triangle's three vertices, which gives texture sampling the same gradients a fragment
 * shader would have had. Built once per material kind (asrSceneResolve*C.glsl define
 * RESOLVE_KIND), each run over the tiles asrSceneClassifyC.glsl listed for that kind.
 */
#extension GL_EXT_nonuniform_qualifier : require
#include "asrSceneCommon.glsl"

layout(local_size_x = 8, local_size_y = 8) in;

layout(set = 0, binding = 0) uniform texture2D textures[65536];
layout(set = 0, binding = 1) uniform sampler samplers[4];
layout(set = 1, binding = 0, r32ui) uniform readonly uimage2D visibility;
// The opaque image, in the scene colour, which Mac OIT then composites over in place: lit
// surfaces, and the sky where nothing is drawn. Alpha is glow.
#ifdef ASR_WATER // asrWaterC.glsl copies it, then shades the water over it
layout(set = 1, binding = 9, rgba16f) uniform image2D sceneColor;
#else
layout(set = 1, binding = 9, rgba16f) uniform writeonly image2D sceneColor;
#endif
#include "asrAtmosphere.glsl"
#include "asrSkyClouds.glsl"
#define ASR_LOCAL_LIGHTS
#include "asrShadow.glsl" // before the lighting: local lights read asr_shadow_local()
#include "asrSceneLighting.glsl"

// Contact shadows, made by asrContactShadowsC.glsl: 1 lit, 0 shadowed; written only for
// pixels within its range, which is read from the same depth texel here.
#include "asrContactShadows.glsl"
layout(set = 1, binding = 1, r8) uniform readonly image2D contactMask;
layout(set = 1, binding = 3) uniform texture2D depthImage;

float contactShadow(ivec2 pixel)
{
    ViewRef view = ViewRef(push.view);
    const float stored = texelFetch(sampler2D(depthImage, samplers[SHADOW_GATHER_SAMPLER]), pixel, 0).r;
    return contactInRange(max(stored, 0.0) / view.projection.z) ? imageLoad(contactMask, pixel).r : 1.0;
}

// The maps' shadow on screen: r the shadowing light's share, g the blur radius over
// SUN_SHADOW_BLUR_MAX pixels (0: nothing to blur). The shadow pass (RESOLVE_SHADOW, this file
// stopped at the surface's normal) writes it, asrSunShadowBlurC.glsl blurs the disc's grain,
// and the resolve reads it.
#ifdef RESOLVE_SHADOW
#include "asrWaterShared.glsl" // the water's height over a receiver
layout(set = 1, binding = 21, rg8) uniform writeonly image2D sunShadowScreen;
layout(set = 1, binding = 25, rg8) uniform writeonly image2D surfaceNormals;

void storeSunShadow(ivec2 pixel, bool unlit, vec3 relative, vec3 normal, vec3 seen)
{
    ViewRef view = ViewRef(push.view);
    gShadowPath = 0u;
    gShadowDisc = 0.0;
    const uint light = ShadowViewsRef(view.shadowViews).light;
    gShadowBlocker = -1.0;
    const vec2 both = unlit ? vec2(1.0) : sunMoonShadow(relative, normal, seen);
    float reaching = light == SHADOW_LIGHT_MOON ? both.y : both.x;
    AtmosphereRef water = AtmosphereRef(view.atmosphere);
    const vec3 point = relative + view.camera.xyz;
    const float surface = water.waterGrid.z > 0.0 ? waterHeightAt(water, point.xy) : -1e9;
    if (!unlit && light != SHADOW_LIGHT_NONE && view.shadowCascades != 0u && point.z < surface)
    {
        // Under the water the light bends towards the vertical (after Sierra Water's
        // hull-light.js, MIT): a caster above the water shades the bed where the bent ray
        // meets the surface, found along the air ray from there. The straight lookup is not
        // kept for casters under the water: with a low sun it skimmed the bed's own bumps,
        // which the bent ray (41 degrees up at least) clears, and shaded the bed within the
        // nearest cascade (user, 18 December 2026). It cannot tell those from a real caster.
        ExposureRef e = ExposureRef(view.exposure);
        const vec3 toLight = light == SHADOW_LIGHT_SUN ? e.sunDirection : e.moonDirection;
        const vec2 across = toLight.xy / 1.333;
        const vec3 bent = vec3(across, sqrt(max(1.0 - dot(across, across), 0.04)));
        const vec3 entry = relative + bent * ((surface - point.z) / bent.z);
        reaching = dot(normal, bent) > 0.0 ? asr_shadow_sun(entry, vec3(0.0)) : 0.0;
    }
    // The contact shadow joins the maps' here, before the screen blur: applied after it, its
    // on/off mask showed as hard flat patches under a nose and a lip (user, 15 December 2026).
    // Not under the water: the screen trace follows the straight air ray, which skims the
    // bed when the sun is low and shaded it all within the trace's 12 m (user, 18 December
    // 2026); the light there comes in bent and steeper, and the lookup above covers it.
    if (!unlit && light != SHADOW_LIGHT_NONE && view.shadowCascades != 0u && reaching > 0.0 && point.z >= surface &&
        view.debugView != DEBUG_VIEW_NO_CONTACT)
    {
        ExposureRef e = ExposureRef(view.exposure);
        const vec3 toLight = light == SHADOW_LIGHT_SUN ? e.sunDirection : e.moonDirection;
        // Where the light grazes the side seen, the trace skims that surface and finds
        // itself in the depth: blocky false shadows on curved skin (user's capture,
        // 26 November 2026). Faded out there, where the light is faint anyway.
        // The smooth normal, turned to the side seen: a flat face's steps showed as facets.
        const vec3 turned = dot(normal, seen) < 0.0 ? -normal : normal;
        const float facing = smoothstep(0.05, 0.25, dot(turned, toLight));
        reaching *= mix(1.0, contactShadow(pixel), facing);
    }
    float radius = 0.0;
    if (gShadowDisc > 0.0)
    {
        // The disc's pattern turns once per shadow texel: blur over about two of them on screen,
        // as much as the disc made the result.
        const float pixelMetres = 2.0 * length(relative) / (view.projection.y * view.pixelSize.y);
        radius = gShadowDisc * clamp(2.0 * gShadowTexel / pixelMetres, 1.0, SUN_SHADOW_BLUR_MAX);
    }
    // Every edge at least this soft on screen: a tent edge (a nose over a lip, 1 cm) was razor
    // sharp in close-ups (user, 15 December 2026). The blur keeps to the surface's depth.
    radius = max(radius, SUN_SHADOW_BLUR_MIN);
    imageStore(sunShadowScreen, pixel, vec4(reaching, radius / SUN_SHADOW_BLUR_MAX, 0.0, 0.0));
    if (view.aoLayout != 0u)
    {
        // The normal, turned to the side seen, for asrAmbientOcclusionC.glsl.
        imageStore(surfaceNormals, pixel, vec4(probeOctahedral(dot(normal, seen) < 0.0 ? -normal : normal) * 0.5 + 0.5, 0.0, 0.0));
    }
}
#else
layout(set = 1, binding = 26, r8) uniform readonly image2D occlusionImage;

// The ambient's share reaching a pixel (asrAmbientOcclusionC.glsl), 1 with it off. At half
// resolution a cell is its 2 by 2 pixels' first one, exactly: the others blend the two or four
// cells around, the ones at their own depth.
float ambientOcclusion(ivec2 pixel)
{
    ViewRef view = ViewRef(push.view);
    if (view.aoLayout == 0u)
    {
        return 1.0;
    }
    if ((view.aoLayout & AO_HALF) == 0u)
    {
        return imageLoad(occlusionImage, pixel).r;
    }
    const ivec2 low = pixel / 2;
    const ivec2 past = pixel & 1;
    if ((past.x | past.y) == 0)
    {
        return imageLoad(occlusionImage, low).r;
    }
    const ivec2 size = ivec2(view.pixelSize.xy);
    const ivec2 most = (size + 1) / 2 - 1;
    const float own = texelFetch(sampler2D(depthImage, samplers[SHADOW_GATHER_SAMPLER]), pixel, 0).r;
    float sum = 0.0;
    float weights = 0.0;
    for (int y = 0; y <= past.y; ++y)
    {
        for (int x = 0; x <= past.x; ++x)
        {
            const ivec2 cell = min(low + ivec2(x, y), most);
            const float there = texelFetch(sampler2D(depthImage, samplers[SHADOW_GATHER_SAMPLER]), cell * 2, 0).r;
            // Reversed depths: their ratio is the distances'.
            const float off = abs(there - own) / max(max(there, own), 1e-9);
            const float w = 1.0 / (0.002 + off);
            sum += w * imageLoad(occlusionImage, cell).r;
            weights += w;
        }
    }
    return sum / weights;
}

layout(set = 1, binding = 21, rg8) uniform readonly image2D sunShadowScreen;

// sunMoonShadow()'s pair, from the blurred screen shadow.
vec2 screenSunShadow(ivec2 pixel)
{
    const uint light = ShadowViewsRef(ViewRef(push.view).shadowViews).light;
    const float reaching = imageLoad(sunShadowScreen, pixel).r;
    return light == SHADOW_LIGHT_SUN ? vec2(reaching, 1.0) : light == SHADOW_LIGHT_MOON ? vec2(1.0, reaching) : vec2(1.0);
}
#endif

vec4 sampleBits(ivec2 pixel, uint bits, vec2 uv, vec2 uvDx, vec2 uvDy); // below

// A sun or moon image: a square of half side `radius` facing the camera, its top towards
// `up`. rgb: the image in linear light, a: its cover; 0 outside the square. Mips follow the
// pixel's size on the sky, and the texture reports what it needs like any other.
vec4 skyImage(ivec2 pixel, uint bits, vec3 bodyDirection, vec3 up, float radius, vec3 direction, float pixelAngle)
{
    const vec3 bodyUp = normalize(up - bodyDirection * dot(up, bodyDirection));
    const vec3 bodyRight = cross(bodyDirection, bodyUp);
    const float along = dot(direction, bodyDirection);
    const vec2 plane = vec2(dot(direction, bodyRight), dot(direction, bodyUp)) / along;
    const vec2 uv = vec2(plane.x, -plane.y) / (2.0 * radius) + 0.5;
    if (along <= 0.0 || any(lessThan(uv, vec2(0.0))) || any(greaterThan(uv, vec2(1.0))))
    {
        return vec4(0.0);
    }
    const float uvStep = pixelAngle / (2.0 * radius);
    const vec4 texel = sampleBits(pixel, bits, uv, vec2(uvStep, 0.0), vec2(0.0, uvStep));
    // OpenGL's moonF.glsl discards alpha <= 2/255: an image's near-transparent background
    // would otherwise show as a square around it.
    return texel.a <= 2.0 / 255.0 ? vec4(0.0) : vec4(srgbToLinear(texel.rgb), texel.a);
}

// The sun with no image: darker at its edge (limb darkening, linear with u = 0.6), carrying
// its whole illuminance over its solid angle.
vec3 sunDisc(Atmosphere a, float cosAngle)
{
    const float sinRadius2 = 1.0 - a.sunCosRadius * a.sunCosRadius;
    const float r2 = clamp((1.0 - cosAngle * cosAngle) / max(sinRadius2, 1e-12), 0.0, 1.0);
    const float u = 0.6;
    const float darkening = (1.0 - u * (1.0 - sqrt(1.0 - r2))) / (1.0 - u / 3.0);
    return a.sunIlluminance * (darkening / (2.0 * ATMOSPHERE_PI * (1.0 - a.sunCosRadius)));
}

// The default moon as a sphere: each pixel of its disc finds its point on the sphere, lit
// with Lommel-Seeliger, the law of dusty bodies like the moon, which keeps a full moon as
// bright at its edge as in its middle (2 mu0 / (mu0 + mu), 1 there). Surface colour and
// normals are equirectangular maps of the whole moon, the side facing the Earth in the
// middle, its north towards moonUp. Lit from moonLightDirection, which its phase gives, not
// the sun. rgb: against the disc's brightness, a: cover, the edge smoothed over a pixel.
// The moon map's mean colour, linear: its texture's last mip. White without a texture.
vec3 moonMeanColor(Atmosphere a)
{
    if (a.moonTexture == NO_SKY_TEXTURE)
    {
        return vec3(1.0);
    }
    const uint slot = a.moonTexture & 0xFFFFFu;
    return srgbToLinear(textureLod(sampler2D(textures[nonuniformEXT(slot)], samplers[nonuniformEXT((a.moonTexture >> 28) & 3u)]), vec2(0.5), 16.0).rgb);
}

// The face's mean colour as it is shown, against the disc's brightness: the sphere's albedo
// is scaled to a mean of 1 (see moonSphere()), a flat image shows as it is.
vec3 moonFaceColor(Atmosphere a)
{
    const vec3 mean = moonMeanColor(a);
    return a.moonSphere ? mean / max(dot(mean, vec3(0.2126, 0.7152, 0.0722)), 0.01) : mean;
}

// Where on the moon's maps a point of the unit sphere is (see moonSphere()).
vec2 moonUV(vec3 point, vec3 right, vec3 up, vec3 toViewer)
{
    return vec2(atan(dot(point, right), dot(point, toViewer)) / (2.0 * ATMOSPHERE_PI) + 0.5,
                0.5 + asin(clamp(dot(point, up), -1.0, 1.0)) / ATMOSPHERE_PI);
}

// The relief's shadow at a point of the moon: 1 lit, 0 in shadow. From the point, a ray goes
// towards the light, climbing at the light's height above the local horizon while the sphere
// curves away beneath it (d^2 / 2 at d radii along); it is compared with the height map in
// the normal map's alpha (heights over moonHeightScale radii). Steps grow with distance and
// read coarser mips as they do. The edge is softened over the sun's apparent radius: a
// mountain covering part of the sun leaves part of its light, the real penumbra.
// arc: one pixel's size on the sphere, radians.
float moonShadow(Atmosphere a, vec3 normal, vec3 right, vec3 up, vec3 toViewer, vec2 uv, float arc)
{
    // The light's radius as seen from the moon: the sun's, widened by the terminator's
    // softness, which wraps the shading past the terminator by as much (moonSphere()). The
    // shadows soften with it, instead of cutting the wrapped light off at the terminator.
    const float SUN_RADIUS = 0.00465 + a.moonTerminatorSoftness; // radians
    const float MAX_DISTANCE = 0.2;   // radii: the ray is then past the highest relief
    const vec3 light = a.moonLightDirection;
    const float sinElevation = dot(light, normal);
    const vec3 along = light - normal * sinElevation;
    const float cosElevation = length(along);
    if (cosElevation < 1e-4)
    {
        return 1.0; // the light overhead: nothing casts
    }
    const vec3 towards = along / cosElevation;
    const float slope = sinElevation / cosElevation;

    const uint slot = a.moonNormalTexture & 0xFFFFFu;
    const uint samplerIndex = (a.moonNormalTexture >> 28) & 3u;
    const float texelArc = 2.0 * ATMOSPHERE_PI / float(textureSize(sampler2D(textures[nonuniformEXT(slot)], samplers[nonuniformEXT(samplerIndex)]), 0).x);
    const float start = max(texelArc, arc);
    const float startLod = log2(max(arc / texelArc, 1.0));
    const float scale = a.moonHeightScale;
    const float h0 = textureLod(sampler2D(textures[nonuniformEXT(slot)], samplers[nonuniformEXT(samplerIndex)]), uv, startLod).a * scale;

    float shadow = 1.0;
    float d = start;
    for (int i = 0; i < 32 && d < MAX_DISTANCE; ++i)
    {
        const float rise = d * slope + 0.5 * d * d;
        if (rise > scale)
        {
            break; // above every mountain
        }
        const vec3 point = normal * cos(d) + towards * sin(d);
        // The step's own length picks the mip, so far samples see what lies across the step.
        const float lod = log2(max(d * 0.15 / texelArc, 1.0));
        const float terrain = textureLod(sampler2D(textures[nonuniformEXT(slot)], samplers[nonuniformEXT(samplerIndex)]),
                                         moonUV(point, right, up, toViewer), max(lod, startLod)).a * scale;
        shadow = min(shadow, clamp(0.5 + (h0 + rise - terrain) / (2.0 * d * SUN_RADIUS), 0.0, 1.0));
        if (shadow <= 0.0)
        {
            break;
        }
        d *= 1.15;
    }
    return shadow;
}

vec4 moonSphere(ivec2 pixel, Atmosphere a, vec3 direction, float pixelAngle)
{
    const vec3 toViewer = -a.moonDirection;
    const vec3 up = normalize(a.moonUp - a.moonDirection * dot(a.moonUp, a.moonDirection));
    const vec3 right = cross(up, toViewer);
    const vec2 disc = vec2(dot(direction, right), dot(direction, up)) / (dot(direction, a.moonDirection) * a.moonAngularRadius);
    const float r = length(disc);
    const float cover = clamp((1.0 - r) * a.moonAngularRadius / pixelAngle + 0.5, 0.0, 1.0);
    if (cover <= 0.0)
    {
        return vec4(0.0);
    }
    const vec2 onDisc = r > 1.0 ? disc / r : disc;
    const vec3 normal = onDisc.x * right + onDisc.y * up + sqrt(max(1.0 - dot(onDisc, onDisc), 0.0)) * toViewer;

    // Longitude grows to the viewer's right (east, as the moon is mapped), latitude north.
    // Rows go from the south: viewer images are stored bottom-up (LLPngWrapper), as the
    // Milky Way's map reads them; north at the first row turned the moon upside down.
    const float longitude = atan(dot(normal, right), dot(normal, toViewer));
    const float latitude = asin(clamp(dot(normal, up), -1.0, 1.0));
    const vec2 uv = vec2(longitude / (2.0 * ATMOSPHERE_PI) + 0.5, 0.5 + latitude / ATMOSPHERE_PI);
    // A pixel spans pixelAngle / radius radians of the sphere at the disc's centre.
    const float arc = pixelAngle / a.moonAngularRadius;
    // Towards the limb a pixel stretches over 1 / cos of the sphere, and longitude widens
    // by 1 / cos(latitude) towards the poles: mips follow, or the maps sparkle at the rim.
    const float facing = dot(normal, toViewer);
    const float footprint = arc / max(facing, 0.05);
    const vec2 uvDx = vec2(footprint / (2.0 * ATMOSPHERE_PI * max(cos(latitude), 0.05)), 0.0);
    const vec2 uvDy = vec2(0.0, footprint / ATMOSPHERE_PI);

    vec3 albedo = vec3(1.0);
    if (a.moonTexture != NO_SKY_TEXTURE)
    {
        // Scaled to a mean of 1: the real moon reflects about 12%, and moonBrightness is what
        // its face shows at on average, as a grey OpenGL image of the moon does.
        const vec3 mean = moonMeanColor(a);
        albedo = srgbToLinear(sampleBits(pixel, a.moonTexture, uv, uvDx, uvDy).rgb) / max(dot(mean, vec3(0.2126, 0.7152, 0.0722)), 0.01);
    }
    vec3 surface = normal;
    if (a.moonNormalTexture != NO_SKY_TEXTURE && a.moonRelief > 0.0)
    {
        const vec3 east = normalize(cross(up, normal) + 1e-6 * right);
        const vec3 north = cross(normal, east);
        vec3 tangent = sampleBits(pixel, a.moonNormalTexture, uv, uvDx, uvDy).rgb * 2.0 - 1.0;
        // Faded at the rim, where a tilted facet would catch light the sphere does not.
        tangent.xy *= a.moonRelief * smoothstep(0.0, 0.3, facing);
        surface = normalize(tangent.x * east + tangent.y * north + max(tangent.z, 0.0) * normal);
    }
    // The terminator softened as ASMoonPhaseSoftness asks, as a blur of a sharp cut: within
    // +-soft of it the surface is lit as at the band's lit edge, faded by a curve at half on
    // the terminator. Shading the faint grazing light itself would put the eye's cut on the
    // dark side (at the disc's centre the light only grows as the cosine does).
    const float soft = a.moonTerminatorSoftness;
    const float d = dot(surface, a.moonLightDirection);
    const float mu0 = max(d, soft);
    const float mu = max(dot(surface, toViewer), 0.05);
    float lit = 2.0 * mu0 / (mu0 + mu) * (soft > 0.0 ? smoothstep(-soft, soft, d) : step(0.0, d));
    if (soft > 0.0 && d < soft)
    {
        // The band borrows light from the lit side only as far as that side shows: the
        // crescent is 1 + cos(phase angle) radii wide at its widest, against the band's
        // soft. At new moon nothing shows and the rim stays dark. One factor for the whole
        // face: a test per point darkens a line where the crescent curves behind the limb.
        const float crescent = 1.0 + dot(a.moonLightDirection, toViewer);
        lit *= mix(smoothstep(0.0, soft, crescent), 1.0, smoothstep(0.0, soft, d));
    }
    if (lit > 0.0 && a.moonHeightScale > 0.0 && a.moonNormalTexture != NO_SKY_TEXTURE && a.moonRelief > 0.0)
    {
        lit *= mix(1.0, moonShadow(a, normal, right, up, toViewer, uv, arc), min(a.moonRelief, 1.0));
    }
    return vec4(albedo * (lit + a.moonEarthshine * a.moonEarthshineColor), cover);
}

// The halo around the moon (ASMoonHalo*), over the air's own glow: from the disc's edge out
// to moonHaloRadius radii, against the disc's brightness, fading as its softness asks.
// Returns its share of the disc's brightness.
vec3 moonHalo(Atmosphere a, vec3 direction, float moonCos)
{
    // x: 0 at the limb, 1 at the halo's radius. A glow is brightest at the limb and falls
    // steeply, then trails away: exponential, reaching 5% at the radius for softness 1 (more
    // for softer), faded to nothing over the last third so there is no edge. It shines with
    // the light the moon gives at its phase: a crescent's halo is faint.
    // Inside the limb it holds its limb value: the disc's antialiased edge blends over it, and
    // a zero there would leave a dark ring between disc and halo.
    const float x = max((acos(clamp(moonCos, -1.0, 1.0)) / a.moonAngularRadius - 1.0) / (a.moonHaloRadius - 1.0), 0.0);
    if (a.moonHaloStrength <= 0.0 || x >= 1.0)
    {
        return vec3(0.0);
    }
    const float fade = 1.0 - smoothstep(0.67, 1.0, x);
    // As OpenGL: it follows the phase, full where the nearest limb is sunlit, 15% beside
    // the dark one. The limb is read slightly inside the edge, at 0.85 radius, where the
    // sphere still faces the viewer, softened by the terminator and the halo's softness.
    const vec3 aside = direction - a.moonDirection * moonCos;
    const vec3 side = dot(aside, aside) > 1e-12 ? normalize(aside) : vec3(0.0);
    const float limbLight = dot(0.85 * side - 0.527 * a.moonDirection, a.moonLightDirection);
    const float width = max(a.moonTerminatorSoftness, 0.002) + 0.15 * a.moonHaloSoftness;
    const float limb = mix(0.15, 1.0, smoothstep(0.0, 1.0, (limbLight + width) / (2.0 * width)));
    // Against the face's mean colour as it shows: strength 1 glows at 5% of it at the limb,
    // a real glow's share; ASMoonHaloStrength's 0 to 2 then spans what looks right.
    return moonFaceColor(a) * (0.05 * a.moonHaloStrength * a.moonPhaseLight * exp(-3.0 * x / a.moonHaloSoftness) * fade * limb);
}

// The glow behind the stars (ASMilkyWay): the Milky Way and deep sky maps read in the stars'
// frame, against the exposure as the stars are. The maps hold value^(1/2.2). Mips follow the
// pixel's size on the sky, wider in u towards the poles.
vec3 milkyWay(ivec2 pixel, Atmosphere a, vec3 direction, float pixelAngle)
{
    const vec3 star = transpose(a.starRotation) * direction;
    const float cosDeclination = max(length(star.xy), 0.01);
    const vec2 uv = vec2(atan(star.y, star.x) / (2.0 * ATMOSPHERE_PI) + 0.5, asin(clamp(star.z, -1.0, 1.0)) / ATMOSPHERE_PI + 0.5);
    const vec2 uvDx = vec2(pixelAngle / (2.0 * ATMOSPHERE_PI * cosDeclination), 0.0);
    const vec2 uvDy = vec2(0.0, pixelAngle / ATMOSPHERE_PI);
    vec3 color = vec3(0.0);
    if (a.milkyWayLevel > 0.0)
    {
        color += pow(sampleBits(pixel, a.milkyWayTexture, uv, uvDx, uvDy).rgb, vec3(2.2)) * a.milkyWayLevel;
    }
    if (a.deepSkyLevel > 0.0)
    {
        color += pow(sampleBits(pixel, a.deepSkyTexture, uv, uvDx, uvDy).rgb, vec3(2.2)) * a.deepSkyLevel;
    }
    const float luminance = dot(color, vec3(0.2126, 0.7152, 0.0722));
    color = max(vec3(luminance) + (color - vec3(luminance)) * a.milkyWaySaturation, vec3(0.0));
    return color / ExposureRef(ViewRef(push.view).exposure).exposure;
}

// The background: the sky lit by sun and moon, and behind the air, dimmed by it and hidden
// by the planet, the moon, then the sun over it. pixelAngle: a pixel's size on the sky,
// radians. The stars are the viewer's catalogue (ASStars), drawn by their own pass.
vec3 background(ivec2 pixel, Atmosphere a, vec3 direction, float pixelAngle)
{
    vec3 luminance = twilightSky(a, ExposureRef(ViewRef(push.view).exposure).twilightBand, direction);
    const vec3 position = atmosphereCamera(a);
    if (raySphereIntersectNearest(position, direction, a.bottomRadius) >= 0.0)
    {
        return min(luminance, vec3(60000.0));
    }
    vec3 space = vec3(0.0);
    if (a.milkyWayLevel > 0.0 || a.deepSkyLevel > 0.0)
    {
        space = milkyWay(pixel, a, direction, pixelAngle);
    }

    const float moonCos = dot(direction, a.moonDirection);
    if (moonCos > a.moonCosRadius)
    {
        // Against the exposure, so the disc shows its face at any time (SkyInput::moonBrightness).
        const vec3 moonLuminance = a.moonTint * (a.moonBrightness / ExposureRef(ViewRef(push.view).exposure).exposure);
        space += moonLuminance * moonHalo(a, direction, moonCos);
        if (a.moonSphere)
        {
            const vec4 moon = moonSphere(pixel, a, direction, pixelAngle);
            space = mix(space, moon.rgb * moonLuminance, moon.a);
        }
        else if (a.moonTexture != NO_SKY_TEXTURE)
        {
            const vec4 moon = skyImage(pixel, a.moonTexture, a.moonDirection, a.moonUp, a.moonAngularRadius, direction, pixelAngle);
            space = mix(space, moon.rgb * moonLuminance, moon.a);
        }
        else if (moonCos > cos(a.moonAngularRadius))
        {
            space = vec3(moonLuminance);
        }
    }

    const float sunCos = dot(direction, a.sunDirection);
    if (a.sunTexture != NO_SKY_TEXTURE)
    {
        if (sunCos > cos(a.sunTextureRadius * 1.41422))
        {
            const vec4 sun = skyImage(pixel, a.sunTexture, a.sunDirection, a.sunUp, a.sunTextureRadius, direction, pixelAngle);
            // A picture, as OpenGL's sunDiscF.glsl shows it: its own colours against the exposure,
            // as the moon's image, not the sun's light spread over the square (burnt white).
            space = mix(space, sun.rgb / ExposureRef(ViewRef(push.view).exposure).exposure, sun.a);
        }
    }
    else
    {
        // The real sun, its edge smoothed over a pixel: the disc is only a few pixels wide.
        const float sunRadius = acos(a.sunCosRadius);
        const float cover = clamp((sunRadius - acos(clamp(sunCos, -1.0, 1.0))) / pixelAngle + 0.5, 0.0, 1.0);
        if (cover > 0.0)
        {
            space = mix(space, sunDisc(a, sunCos), cover);
        }
    }

    const vec3 beyond = sampleTransmittance(a, length(position), direction.z) * space;
    vec3 shown = luminance + beyond;

    // EEP's 2D clouds over all of it (asrSkyClouds.glsl).
    if (a.cloudScale > 0.0)
    {
        const CloudHit hit = cloudHit(a, direction);
        if (hit.fade > 0.0)
        {
            vec2 uvDx, uvDy;
            cloudSteps(a, direction, pixelAngle, hit, uvDx, uvDy);
            // The finest of its lookups is the small texture's, 16 times the base UVs.
            giveFeedback(pixel, a.cloudTexture & 0xFFFFFu, uvDx * 16.0, uvDy * 16.0);
            if (a.cloudBlend > 0.0)
            {
                giveFeedback(pixel, a.cloudTextureNext & 0xFFFFFu, uvDx * 16.0, uvDy * 16.0);
            }
            const CloudShape shape = cloudShape(a, hit, uvDx, uvDy, true);
            if (shape.cover > 0.0)
            {
                // What lies beyond the air (the sun's and moon's discs, stars, the Milky Way)
                // passes a cloud as direct light does, falling off far faster than its cover:
                // (1 - cover)^8 in all with the blend below. A plain (1 - cover) let the HDR sun
                // shine through any cover short of 1, as where the layer fades to the horizon
                // (user: Starley at full coverage, the sun on the horizon in plain sight). The
                // cloud's own density blocks it, before EEP's fade to the horizon: that fade
                // blends far clouds into the sky, but a deck seen edge-on is at its thickest.
                const float clear = 1.0 - min(shape.cover / hit.fade, 1.0);
                const float clear2 = clear * clear;
                shown = luminance + beyond * (clear2 * clear2 * clear2 * clear);
                shown = cloudOver(a, direction, hit, shape, luminance, shown, ExposureRef(ViewRef(push.view).exposure).skyIrradiance);
            }
        }
    }
    return shown; // kept inside half floats once exposed, where the lit image is written
}

// The EEP clouds over a sky seen in a reflection (the water's): background()'s cloud layer
// without the discs and stars beyond it, which the reflection treats itself (the sun's glint).
vec3 cloudedSky(Atmosphere a, vec3 direction, vec3 sky, float pixelAngle)
{
    if (a.cloudScale <= 0.0)
    {
        return sky;
    }
    const CloudHit hit = cloudHit(a, direction);
    if (hit.fade <= 0.0)
    {
        return sky;
    }
    vec2 uvDx, uvDy;
    cloudSteps(a, direction, pixelAngle, hit, uvDx, uvDy);
    const CloudShape shape = cloudShape(a, hit, uvDx, uvDy, true);
    return shape.cover > 0.0 ? cloudOver(a, direction, hit, shape, sky, sky, ExposureRef(ViewRef(push.view).exposure).skyIrradiance) : sky;
}

vec4 shadeSurface(vec3 albedo, vec3 normal, vec2 shadow)
{
    return vec4(lightSurface(albedo, normal, shadow), 0.0);
}

struct Interpolator
{
    vec3 weights;
    vec3 ddx;
    vec3 ddy;
};

// Perspective-correct weights of the pixel inside the triangle, and how they change one
// pixel to the right and one pixel down. In 2D homogeneous form: the pixel's (x, y, 1) is
// the clip (x, y, w) of its point, so the weights are the inverse of the three vertices'
// (x, y, w), summed to one. No vertex's w divides anything, so a triangle that crosses the
// eye plane, cut by the raster's clipping, still gets finite weights where it shows (audit M8).
Interpolator interpolator(vec4 p0, vec4 p1, vec4 p2, vec2 ndc, vec2 pixelStep)
{
    const mat3 corners = mat3(p0.xyw, p1.xyw, p2.xyw);
    const mat3 toWeights = inverse(corners);
    const vec3 here = toWeights * vec3(ndc, 1.0);
    const vec3 right = toWeights * vec3(ndc.x + pixelStep.x, ndc.y, 1.0);
    const vec3 down = toWeights * vec3(ndc.x, ndc.y + pixelStep.y, 1.0);

    Interpolator result;
    result.weights = here / dot(here, vec3(1.0));
    result.ddx = right / dot(right, vec3(1.0)) - result.weights;
    result.ddy = down / dot(down, vec3(1.0)) - result.weights;
    if (any(isnan(result.weights)) || any(isinf(result.weights)) || any(isnan(result.ddx + result.ddy)) || any(isinf(result.ddx + result.ddy)))
    {
        // Degenerate (seen edge-on): the first corner, flat.
        result.weights = vec3(1.0, 0.0, 0.0);
        result.ddx = vec3(0.0);
        result.ddy = vec3(0.0);
    }
    return result;
}

// Temporary, while the Mac's GPU page faults here are found: every index and address read
// through is checked first, and a pixel that fails is drawn magenta and read no further.
// The bits are GUARD_* of asrscene.h. They sit at the end of the counts, which are read back.
const uint GUARD_ENTRY = 1u;
const uint GUARD_INSTANCE = 2u;
const uint GUARD_CLUSTER = 4u;
const uint GUARD_MATERIAL = 8u;
const uint GUARD_ADDRESSES = 16u;
const uint64_t CHUNK_BYTES = 64ul * 1024ul * 1024ul; // SCENE_CHUNK_BYTES
const uint64_t GUARD_OFFSET = 816ul;                  // offsetof(GpuSceneCounts, guardBits)

layout(buffer_reference, std430) buffer GuardRef
{
    uint bits;
    uint pixels;
    uint value;
    uint unused;
};

void reject(ivec2 pixel, uint bit, uint value)
{
#ifndef RESOLVE_SHADOW // the resolve reports and paints the same pixel; the shadow pass writes no colour
    GuardRef guard = GuardRef(push.output_counts + GUARD_OFFSET);
    atomicOr(guard.bits, bit);
    atomicAdd(guard.pixels, 1u);
    atomicMax(guard.value, value);
    imageStore(sceneColor, pixel, vec4(1.0, 0.0, 1.0, 0.0));
#endif
}

// A texture by its bits (see uiTextureBits()), with the steps of its UVs one pixel across and down.
vec4 sampleBits(ivec2 pixel, uint bits, vec2 uv, vec2 uvDx, vec2 uvDy)
{
    const uint slot = bits & 0xFFFFFu;
    const uint sampler_index = (bits >> 28) & 3u;
    giveFeedback(pixel, slot, uvDx, uvDy);
    return textureGrad(sampler2D(textures[nonuniformEXT(slot)], samplers[nonuniformEXT(sampler_index)]), uv, uvDx, uvDy);
}

// One of a material's other maps, through its own UV transform from the face's UVs.
vec4 sampleMap(ivec2 pixel, MaterialMap map, vec2 faceUV, vec2 faceDx, vec2 faceDy)
{
    const vec2 uv = vec2(dot(map.uvRow0, vec3(faceUV, 1.0)), dot(map.uvRow1, vec3(faceUV, 1.0)));
    const vec2 uvDx = vec2(dot(map.uvRow0.xy, faceDx), dot(map.uvRow1.xy, faceDx));
    const vec2 uvDy = vec2(dot(map.uvRow0.xy, faceDy), dot(map.uvRow1.xy, faceDy));
    return sampleBits(pixel, map.texture, uv, uvDx, uvDy);
}

// A terrain layer through its matrix, from a pair of region coordinates and their steps.
vec4 sampleLayer(ivec2 pixel, TerrainLayer layer, vec2 at, vec2 atDx, vec2 atDy)
{
    const vec2 uv = vec2(dot(layer.uvRow0, vec3(at, 1.0)), dot(layer.uvRow1, vec3(at, 1.0)));
    const vec2 uvDx = vec2(dot(layer.uvRow0.xy, atDx), dot(layer.uvRow1.xy, atDx));
    const vec2 uvDy = vec2(dot(layer.uvRow0.xy, atDy), dot(layer.uvRow1.xy, atDy));
    return tintBaseColor(sampleBits(pixel, layer.texture, uv, uvDx, uvDy), layer.color, true); // a glTF factor
}

// As pbrterrainUtilF.glsl's triplanar sampling: each plane's coordinates, flipped on the
// side facing away, weighted by the normal. A face looking down samples the corner texel,
// as there.
vec4 sampleLayerPlanes(ivec2 pixel, Terrain terrain, uint index, vec3 region, vec3 regionDx, vec3 regionDy, vec3 normal)
{
    const TerrainLayer layer = terrain.layers[index];
    if (terrain.planes != 3u)
    {
        return sampleLayer(pixel, layer, region.xy, regionDx.xy, regionDy.xy);
    }

    const float TRIPLANAR_MIX_THRESHOLD = 0.01;
    vec3 weight = pow(abs(normal), vec3(terrain.sharpness));
    weight /= weight.x + weight.y + weight.z;
    weight -= vec3(TRIPLANAR_MIX_THRESHOLD);
    weight = max(weight, vec3(0.0));
    weight /= weight.x + weight.y + weight.z;

    vec4 color = vec4(0.0);
    if (weight.x > 0.0)
    {
        const vec2 flip = normal.x > 0.0 ? vec2(1.0) : vec2(-1.0, 1.0);
        color += weight.x * sampleLayer(pixel, layer, region.yz * flip, regionDx.yz * flip, regionDy.yz * flip);
    }
    if (weight.y > 0.0)
    {
        const vec2 flip = normal.y > 0.0 ? vec2(-1.0, 1.0) : vec2(1.0);
        color += weight.y * sampleLayer(pixel, layer, region.xz * flip, regionDx.xz * flip, regionDy.xz * flip);
    }
    if (weight.z > 0.0)
    {
        if (normal.z > 0.0)
        {
            color += weight.z * sampleLayer(pixel, layer, region.xy, regionDx.xy, regionDy.xy);
        }
        else
        {
            const uint slot = layer.texture & 0xFFFFFu;
            const uint sampler_index = (layer.texture >> 28) & 3u;
            color += weight.z * tintBaseColor(textureLod(sampler2D(textures[nonuniformEXT(slot)], samplers[nonuniformEXT(sampler_index)]), vec2(0.0), 0.0),
                                              layer.color, true);
        }
    }
    return color;
}

// The ground's colour, as terrainF.glsl and pbrterrainF.glsl blend it. A vertex's UV is its
// composition, from 0 to 3, and a noise value; the alpha ramp turns them into how much each
// layer shows. Only layers that show are sampled, which gives the same result.
vec4 terrainColor(ivec2 pixel, Terrain terrain, vec3 region, vec3 regionDx, vec3 regionDy, vec2 blend, vec2 blendDx, vec2 blendDy, vec3 normal)
{
    const float alpha1 = sampleBits(pixel, terrain.ramp, blend, blendDx, blendDy).a;
    const float alpha2 = sampleBits(pixel, terrain.ramp, blend - vec2(2.0, 0.0), blendDx, blendDy).a;
    const float alphaFinal = sampleBits(pixel, terrain.ramp, blend - vec2(1.0, 0.0), blendDx, blendDy).a;
    vec4 weights = vec4(alphaFinal * alpha1, alphaFinal * (1.0 - alpha1), (1.0 - alphaFinal) * alpha2, (1.0 - alphaFinal) * (1.0 - alpha2));

    if (terrain.kind == TERRAIN_MATERIALS)
    {
        // get_terrain_mix_weights(): what is under the threshold drops out, and the rest
        // is scaled back up to one.
        const float RAMP_MIX_THRESHOLD = 0.1;
        weights = max(weights - vec4(RAMP_MIX_THRESHOLD), vec4(0.0));
        weights /= weights.x + weights.y + weights.z + weights.w;
    }

    vec4 color = vec4(0.0);
    for (uint i = 0u; i < TERRAIN_LAYERS; ++i)
    {
        if (weights[i] > 0.0)
        {
            color += weights[i] * sampleLayerPlanes(pixel, terrain, i, region, regionDx, regionDy, normal);
        }
    }
    return color;
}

// A pixel the resolve cannot place: reported by the surface pass only, where the classify
// pass sends such pixels, so each is reported once.
#if RESOLVE_KIND == 1 // RESOLVE_KIND_SURFACE
#define REJECT(pixel, guard, value) reject(pixel, guard, value)
#else
#define REJECT(pixel, guard, value)
#endif

#ifdef ASR_WATER
#include "asrWater.glsl" // its own main()
#else
// GpuSceneCounts::seen (asrscene.h): what the frame showed. The CPU reads it a frame later
// and skips the passes nothing showed. A read first: the atomic only until the bit is set.
#include "asrWaterShared.glsl"
const uint64_t SCENE_SEEN_OFFSET = 20492ul;
const uint SCENE_SEEN_SKY = 1u;
const uint SCENE_SEEN_WATER = 2u;
layout(buffer_reference, std430, buffer_reference_align = 4) buffer SceneSeenRef { uint value; };
void markSeen(uint bits)
{
    SceneSeenRef seen = SceneSeenRef(push.output_counts + SCENE_SEEN_OFFSET);
    if (bits != 0u && (seen.value & bits) != bits)
    {
        atomicOr(seen.value, bits);
    }
}

// GpuSceneCounts::cursorInstance and cursorSolid, which follow `seen`.
void noteCursor(ViewRef view, ivec2 pixel, uint instance)
{
    if (pixel == ivec2(view.cursor.xy))
    {
        const float depth = texelFetch(sampler2D(depthImage, samplers[SHADOW_GATHER_SAMPLER]), pixel, 0).r;
        SceneSeenRef(push.output_counts + SCENE_SEEN_OFFSET + 4ul).value = instance + 1u;
        SceneSeenRef(push.output_counts + SCENE_SEEN_OFFSET + 8ul).value = floatBitsToUint(depth > 0.0 ? view.projection.z / depth : 0.0);
    }
}

// Water shows where the camera is above it and the view meets it: a surface below its
// level (seen through it), or a sky pixel looking below the horizon over the open sea.
bool waterShown(ViewRef view, vec3 point)
{
    AtmosphereRef water = AtmosphereRef(view.atmosphere);
    if (water.waterGrid.z <= 0.0 || view.camera.z < waterHeightAt(water, view.camera.xy))
    {
        return false;
    }
    return point.z < waterHeightAt(water, point.xy);
}

void main()
{
    ViewRef view = ViewRef(push.view);
    ResolveTilesRef tiles = ResolveTilesRef(view.resolveTiles);
    const uint tile = gl_WorkGroupID.y * RESOLVE_DISPATCH_WIDTH + gl_WorkGroupID.x;
    if (tile >= tiles.dispatches[RESOLVE_KIND * 4u + 3u]) // the last row's end
    {
        return;
    }
    const uint packedTile = tiles.tiles[RESOLVE_KIND * tileCapacity(view) + tile];
    const ivec2 pixel = ivec2(uvec2(packedTile & 0xFFFFu, packedTile >> 16) * RESOLVE_GROUP_SIZE + gl_LocalInvocationID.xy);
    if (pixel.x >= int(view.pixelSize.x) || pixel.y >= int(view.pixelSize.y))
    {
        return;
    }

    const uint id = imageLoad(visibility, pixel).r;
#if RESOLVE_KIND == 0 // RESOLVE_KIND_SKY
    if (id != 0xFFFFFFFFu)
    {
        return;
    }
    {
        const vec2 ndc = (vec2(pixel) + 0.5) * (2.0 / view.pixelSize.xy) - 1.0;
        const float pixelAngle = 2.0 / (view.pixelSize.x * view.projection.x);
        // Pre-exposed: night light falls far below what the half-float target keeps.
        const vec3 direction = viewDirection(view, ndc);
        // Below the horizon over the open sea: the void water's.
        markSeen(SCENE_SEEN_SKY | (direction.z < 0.0 && waterShown(view, view.camera.xyz + direction * 1e5) ? SCENE_SEEN_WATER : 0u));
        const vec3 sky = background(pixel, loadAtmosphere(view.atmosphere), direction, pixelAngle);
        // Inside half floats after exposure: an infinite sun made bloom spread over the clouds in
        // front of it (user: the sun no longer hidden by clouds).
        imageStore(sceneColor, pixel, vec4(min(sky * ExposureRef(view.exposure).exposure, vec3(60000.0)), 0.0));
    }
#else
    if (id == 0xFFFFFFFFu)
    {
        return;
    }

    const uint triangle = id & 63u;
    const uint entry = id >> 6;
    if (entry >= view.visibleEnd)
    {
        REJECT(pixel, GUARD_ENTRY, entry);
        return;
    }
    const ListEntry visible = ListRef(push.visible).items[entry];
    if (visible.instance >= view.instanceEnd)
    {
        REJECT(pixel, GUARD_INSTANCE, visible.instance);
        return;
    }
    noteCursor(view, pixel, visible.instance);
    if (visible.cluster >= view.clusterEnd)
    {
        REJECT(pixel, GUARD_CLUSTER, visible.cluster);
        return;
    }
    const Cluster cluster = ClustersRef(push.clusters).items[visible.cluster];
    const Instance instance = InstancesRef(push.instances).items[visible.instance];
    if (instance.material >= view.materialEnd)
    {
        REJECT(pixel, GUARD_MATERIAL, instance.material);
        return;
    }
    const Material material = MaterialsRef(push.materials).items[instance.material];
    // From here on the pixel's kind is known and only its own pass goes on.
    if ((material.mapping == MATERIAL_TERRAIN) != (RESOLVE_KIND == RESOLVE_KIND_TERRAIN))
    {
        return;
    }
    // One blob holds a cluster's indices, then positions, then attributes, in one chunk.
    // A skinned cluster's positions are its own, elsewhere.
    const bool skinned = (instance.flags & INSTANCE_SKINNED) != 0u;
    if (!skinned && (cluster.positions < cluster.indices || cluster.attributes < cluster.positions || cluster.attributes - cluster.indices >= CHUNK_BYTES))
    {
        reject(pixel, GUARD_ADDRESSES, uint(min((cluster.attributes - cluster.indices) >> 20, 0xFFFFFFFFul)));
        return;
    }

    const uint i0 = clusterVertex(cluster.indices, cluster.triangles, triangle * 3u);
    const uint i1 = clusterVertex(cluster.indices, cluster.triangles, triangle * 3u + 1u);
    const uint i2 = clusterVertex(cluster.indices, cluster.triangles, triangle * 3u + 2u);
    // Terrain morphed as the raster drew it (terrainMorphed()).
    const vec3 q0 = terrainMorphed(cluster.positions, i0, packedPosition(cluster.positions, i0), view, instance);
    const vec3 q1 = terrainMorphed(cluster.positions, i1, packedPosition(cluster.positions, i1), view, instance);
    const vec3 q2 = terrainMorphed(cluster.positions, i2, packedPosition(cluster.positions, i2), view, instance);
    const mat3 world = mat3(transformPoint(instance.rows, q0), transformPoint(instance.rows, q1), transformPoint(instance.rows, q2));
    // Clip positions as the raster made them: camera-relative, so a far region's small
    // separations survive (scenePosition(), whose rank moves z only, unused here) (audit M8).
    const vec4 p0 = scenePosition(view, instance, q0);
    const vec4 p1 = scenePosition(view, instance, q1);
    const vec4 p2 = scenePosition(view, instance, q2);

    const vec2 pixelStep = 2.0 * view.pixelSize.zw;
    const vec2 ndc = (vec2(pixel) + 0.5) * pixelStep - 1.0;
    const Interpolator bary = interpolator(p0, p1, p2, ndc, pixelStep);

    // An attribute is four words: normal, tangent, u, v.
    WordsRef attributes = WordsRef(cluster.attributes);
    const uvec3 base = uvec3(i0, i1, i2) * 4u;
    vec2 uv0 = vec2(uintBitsToFloat(attributes.words[base.x + 2u]), uintBitsToFloat(attributes.words[base.x + 3u]));
    vec2 uv1 = vec2(uintBitsToFloat(attributes.words[base.y + 2u]), uintBitsToFloat(attributes.words[base.y + 3u]));
    vec2 uv2 = vec2(uintBitsToFloat(attributes.words[base.z + 2u]), uintBitsToFloat(attributes.words[base.z + 3u]));

    const uvec3 normalWords = uvec3(attributes.words[base.x], attributes.words[base.y], attributes.words[base.z]);
    vec3 n0 = octahedralDecode(float(int(normalWords.x << 16) >> 16) / 32767.0, float(int(normalWords.x) >> 16) / 32767.0);
    vec3 n1 = octahedralDecode(float(int(normalWords.y << 16) >> 16) / 32767.0, float(int(normalWords.y) >> 16) / 32767.0);
    vec3 n2 = octahedralDecode(float(int(normalWords.z << 16) >> 16) / 32767.0, float(int(normalWords.z) >> 16) / 32767.0);
    if (skinned)
    {
        // Only skinned positions are stored: normals turn here with the same palette, as the
        // viewer's rigged shaders turn them. The box matrix only scales, so it leaves them be.
        const Binding binding = BindingsRef(view.skinTables[SKIN_TABLE_BINDINGS]).items[instance.binding];
        n0 = skinNormal(view, binding, i0, n0);
        n1 = skinNormal(view, binding, i1, n1);
        n2 = skinNormal(view, binding, i2, n2);
    }

    const vec3 objectNormal = mat3(n0, n1, n2) * bary.weights;

    vec4 color;
    vec4 normalSample = vec4(0.5, 0.5, 1.0, 1.0); // a flat normal map, glossiness kept
    float normalVariance = 0.0;                 // what the map's filtering averaged away
    vec4 specularSample = vec4(1.0);            // no specular map: white
    vec3 emission = material.emissive.rgb;
    float textureAlpha = 1.0;                   // before the tint: legacy glow's mask
#ifdef RESOLVE_SHADOW
    color = vec4(1.0); // the shadow pass reads no texture
#elif RESOLVE_KIND == 2 // RESOLVE_KIND_TERRAIN
    {
        // Ground: its position in region metres places the layers, and its UVs blend them.
        const mat3 region = mat3(packedPosition(cluster.positions, i0) * material.planarScale + material.planarOffset,
                                 packedPosition(cluster.positions, i1) * material.planarScale + material.planarOffset,
                                 packedPosition(cluster.positions, i2) * material.planarScale + material.planarOffset);
        const mat3x2 blends = mat3x2(uv0, uv1, uv2);
        const Terrain terrain = TerrainsRef(push.terrains).items[material.texture];
        color = terrainColor(pixel, terrain, region * bary.weights, region * bary.ddx, region * bary.ddy, blends * bary.weights, blends * bary.ddx,
                             blends * bary.ddy, objectNormal);
    }
#else
    {
        if (material.mapping == MATERIAL_PLANAR)
        {
            uv0 = planarUV(n0, packedPosition(cluster.positions, i0) * material.planarScale + material.planarOffset);
            uv1 = planarUV(n1, packedPosition(cluster.positions, i1) * material.planarScale + material.planarOffset);
            uv2 = planarUV(n2, packedPosition(cluster.positions, i2) * material.planarScale + material.planarOffset);
        }
        const mat3x2 uvs = mat3x2(uv0, uv1, uv2);

        const vec2 faceUV = uvs * bary.weights;
        const vec2 uv = vec2(dot(material.uvRow0, vec3(faceUV, 1.0)), dot(material.uvRow1, vec3(faceUV, 1.0)));
        const vec2 faceDx = uvs * bary.ddx;
        const vec2 faceDy = uvs * bary.ddy;
        const vec2 uvDx = vec2(dot(material.uvRow0.xy, faceDx), dot(material.uvRow1.xy, faceDx));
        const vec2 uvDy = vec2(dot(material.uvRow0.xy, faceDy), dot(material.uvRow1.xy, faceDy));
        const vec4 texel = sampleBits(pixel, material.texture, uv, uvDx, uvDy);
        textureAlpha = texel.a;
        color = tintBaseColor(texel, material.color, (material.flags & MATERIAL_FLAG_LINEAR_COLOR) != 0u);
        if ((material.flags & MATERIAL_FLAG_NORMAL_MAP) != 0u)
        {
            normalSample = sampleMap(pixel, material.maps[MATERIAL_MAP_NORMAL], faceUV, faceDx, faceDy);
            normalVariance = mapVariance(material.maps[MATERIAL_MAP_NORMAL], faceDx, faceDy, normalSample.xyz * 2.0 - 1.0);
            // A built-in bump image's alpha is its height, not glossiness (bumpF.glsl ignores it).
            normalSample.a = (material.flags & MATERIAL_FLAG_BUMP_IMAGE) != 0u ? 1.0 : normalSample.a;
        }
        else if ((material.flags & (MATERIAL_FLAG_BUMP_BRIGHTNESS | MATERIAL_FLAG_BUMP_DARKNESS)) != 0u)
        {
            normalSample = vec4(legacyBumpNormal(material.texture, uv, uvDx, uvDy, (material.flags & MATERIAL_FLAG_BUMP_DARKNESS) != 0u), 1.0);
        }
        if ((material.flags & MATERIAL_FLAG_SPECULAR_MAP) != 0u)
        {
            specularSample = sampleMap(pixel, material.maps[MATERIAL_MAP_SPECULAR], faceUV, faceDx, faceDy);
        }
        if (material.maps[MATERIAL_MAP_EMISSIVE].texture != 0u)
        {
            emission *= srgbToLinear(sampleMap(pixel, material.maps[MATERIAL_MAP_EMISSIVE], faceUV, faceDx, faceDy).rgb);
        }
    }
#endif

    vec3 worldNormal = worldNormalOf(instance, objectNormal);

    // The back of a two-sided surface faces the other way. In this space the front
    // of a triangle turns clockwise, and a flipped instance swaps the two.
    if ((instance.flags & INSTANCE_DOUBLE_SIDED) != 0u)
    {
        const vec2 ndc0 = p0.xy / p0.w;
        const vec2 ndc1 = p1.xy / p1.w;
        const vec2 ndc2 = p2.xy / p2.w;
        // Each corner behind the eye (w < 0) mirrors the divided triangle once more: without
        // its sign, a sheet that crosses the eye plane showed the wrong side's normal.
        const bool mirrored = ((p0.w < 0.0) != (p1.w < 0.0)) != (p2.w < 0.0);
        const bool clockwise = (determinant(mat2(ndc1 - ndc0, ndc2 - ndc0)) < 0.0) != mirrored;
        if (clockwise == ((instance.flags & INSTANCE_FLIPPED) != 0u))
        {
            worldNormal = -worldNormal;
        }
    }

    const Atmosphere atmosphere = loadAtmosphere(view.atmosphere);
    const vec3 surfacePoint = world * bary.weights;
    if (waterShown(view, surfacePoint))
    {
        markSeen(SCENE_SEEN_WATER); // a surface below the water, seen through it
    }
    // The side seen: the triangle's own face, turned towards the camera.
    const vec3 face = cross(world[1] - world[0], world[2] - world[0]);
    const vec3 seen = dot(face, view.camera.xyz - surfacePoint) < 0.0 ? -face : face;
    const vec3 surfaceNormal = worldNormal; // before maps: the shadows' normal
#if RESOLVE_KIND == 2 // RESOLVE_KIND_TERRAIN
    const bool unlit = false;
#else
    // Fullbright shows no lit colour (shadeLegacy()); the debug views still show its shadow.
    const bool unlit = (material.flags & MATERIAL_FLAG_FULLBRIGHT) != 0u && view.debugView == 0u;
#endif
#ifdef RESOLVE_SHADOW
    shadowFollow(view, visible.instance);
    storeSunShadow(pixel, unlit, surfacePoint - view.camera.xyz, worldNormal, seen); // the surface's own normal, before maps
    return;
    vec2 shadow = vec2(1.0); // the rest is never reached here, but compiled
#else
    // The contact shadow is in it already (storeSunShadow()), blurred with the maps' edges.
    vec2 shadow = unlit ? vec2(1.0) : screenSunShadow(pixel) * cloudShade(surfacePoint - view.camera.xyz);
#endif
    findProbes(surfacePoint, surfaceNormal);
    findLocalLights(vec2(pixel), surfacePoint);
#ifndef RESOLVE_SHADOW
    gAmbientOcclusion = ambientOcclusion(pixel);
#endif
#if RESOLVE_KIND == 2 // RESOLVE_KIND_TERRAIN
    vec4 shown = shadeSurface(color.rgb, worldNormal, shadow);
#else
    if ((material.flags & (MATERIAL_FLAG_NORMAL_MAP | MATERIAL_FLAG_BUMP_BRIGHTNESS | MATERIAL_FLAG_BUMP_DARKNESS)) != 0u)
    {
        // The tangent: octahedral like the normal, its handedness in the low bit of y.
        const uvec3 tangentWords = uvec3(attributes.words[base.x + 1u], attributes.words[base.y + 1u], attributes.words[base.z + 1u]);
        vec3 t0 = attributeNormal(tangentWords.x);
        vec3 t1 = attributeNormal(tangentWords.y);
        vec3 t2 = attributeNormal(tangentWords.z);
        float jointSide = 1.0;
        if (skinned)
        {
            const Binding binding = BindingsRef(view.skinTables[SKIN_TABLE_BINDINGS]).items[instance.binding];
            const vec4 s0 = skinTangent(view, binding, i0, t0);
            t0 = s0.xyz;
            t1 = skinTangent(view, binding, i1, t1).xyz;
            t2 = skinTangent(view, binding, i2, t2).xyz;
            jointSide = s0.w; // the first corner's: one side per triangle
        }
        const vec3 objectTangent = mat3(t0, t1, t2) * bary.weights;
        const vec3 worldTangent = vec3(dot(instance.rows[0].xyz, objectTangent), dot(instance.rows[1].xyz, objectTangent),
                                       dot(instance.rows[2].xyz, objectTangent));
        float handedness = ((tangentWords.x & 0x10000u) != 0u ? -1.0 : 1.0) * jointSide;
        handedness = (instance.flags & INSTANCE_FLIPPED) != 0u ? -handedness : handedness;
        worldNormal = applyNormalMap(worldNormal, worldTangent, handedness, normalSample.xyz * 2.0 - 1.0);
    }
    // materialF.glsl: the specular map times the specular colour; its alpha scales the
    // environment, the normal map's alpha the glossiness.
    LegacySurface surface;
    surface.diffuse = color;
    surface.normal = worldNormal;
    surface.specular = srgbToLinear(specularSample.rgb * material.specular.rgb);
    surface.glossiness = material.specular.a * normalSample.a;
    surface.envIntensity = material.envIntensity * specularSample.a;
    surface.emissive = (material.flags & MATERIAL_FLAG_FULLBRIGHT) != 0u ? 1.0
                     : (material.flags & MATERIAL_FLAG_EMISSIVE_ALPHA) != 0u ? color.a : 0.0;
    surface.shadow = shadow;
    surface.pbr = (material.flags & MATERIAL_FLAG_PBR) != 0u;
    surface.metallic = clamp(material.metallic * specularSample.b, 0.0, 1.0);
    surface.roughness = widenedRoughness(clamp(material.roughness * specularSample.g, 0.0, 1.0), normalVariance);
    surface.normalVariance = normalVariance;
    if (surface.pbr)
    {
        gAmbientOcclusion *= specularSample.r; // ORM's authored occlusion, on the ambient only
        surface.specular = vec3(0.0);
        surface.glossiness = 0.0;
        surface.envIntensity = 0.0;
    }
    // As OpenGL's glow passes: emissiveF.glsl masks a legacy face's glow by its texture's alpha,
    // pbrglowF.glsl scales a glTF face's by its brightest emission.
    const float glow = material.glow * (surface.pbr ? max(max(emission.r, emission.g), emission.b) : textureAlpha);
    vec4 shown = vec4(shadeLegacy(atmosphere, surface, normalize(view.camera.xyz - surfacePoint), emission), glow);
#endif
    shown.rgb = applyAerial(atmosphere, shown.rgb, (vec2(pixel) + 0.5) * view.pixelSize.zw, distance(surfacePoint, view.camera.xyz));
    if (view.debugView == DEBUG_VIEW_NORMALS)
    {
        shown = vec4((worldNormal * 0.5 + 0.5) / max(ExposureRef(view.exposure).exposure, 1e-20), 1.0); // shown as is: the exposure turned it white
    }
    else if (view.debugView == DEBUG_VIEW_ALBEDO)
    {
        shown = vec4(color.rgb / max(ExposureRef(view.exposure).exposure, 1e-20), 1.0); // shown as is
    }
    else if (view.debugView == DEBUG_VIEW_ALPHA_MODE)
    {
        const vec3 mode = (instance.flags & INSTANCE_MASKED) != 0u ? vec3(0.1, 0.8, 0.1) : vec3(0.5);
        shown = vec4(mode / max(ExposureRef(view.exposure).exposure, 1e-20), 1.0); // shown as is: the exposure turned it white
    }
    else if (view.debugView == DEBUG_VIEW_LOCAL_LIGHTS)
    {
        shown = vec4(vec3(localLightCounts() / 8.0, 0.0) / max(ExposureRef(view.exposure).exposure, 1e-20), 1.0);
    }
    else if (view.debugView == DEBUG_VIEW_AMBIENT_OCCLUSION)
    {
        shown = vec4(vec3(gAmbientOcclusion) / max(ExposureRef(view.exposure).exposure, 1e-20), 1.0);
    }
    else if (view.debugView == DEBUG_VIEW_CONTACT_MASK)
    {
        // The sun shadow mask as made (asrContactShadowsC.glsl): white lit, black shadowed.
        shown = vec4(vec3(contactShadow(pixel)) / max(ExposureRef(view.exposure).exposure, 1e-20), 1.0);
    }
    else if (view.debugView == DEBUG_VIEW_SHADOW_PATH)
    {
        // asr_shadow_sun()'s path for the last cascade read: green no blocker near, yellow the
        // tent, magenta the disc; as bright as the light let through.
        gShadowPath = 0u;
        const float through = asr_shadow_sun(surfacePoint - view.camera.xyz, surfaceNormal);
        const vec3 paths[3] = vec3[](vec3(0.1, 1.0, 0.1), vec3(1.0, 1.0, 0.1), vec3(1.0, 0.1, 1.0));
        shown = vec4(paths[min(gShadowPath, 2u)] * (0.2 + 0.8 * through) / max(ExposureRef(view.exposure).exposure, 1e-20), 1.0);
    }
    else if (view.debugView == DEBUG_VIEW_SHADOW_CAUSE)
    {
        // Why the shadowing light does not reach: red, the normal faces away from it; yellow,
        // inverted normals and the side seen faces away; else the maps alone, blue in shadow
        // to green lit. Grey: no light casts. Shown as is, as debug view 8.
        const uint light = ShadowViewsRef(view.shadowViews).light;
        ExposureRef e = ExposureRef(view.exposure);
        const vec3 toLight = light == SHADOW_LIGHT_MOON ? e.moonDirection : e.sunDirection;
        vec3 cause = vec3(0.5);
        if (light != SHADOW_LIGHT_NONE)
        {
            if (dot(surfaceNormal, toLight) <= 0.0)
            {
                cause = vec3(1.0, 0.1, 0.1);
            }
            else if (dot(surfaceNormal, seen) < 0.0 && dot(seen, toLight) <= 0.0)
            {
                cause = vec3(1.0, 1.0, 0.1);
            }
            else
            {
                cause = mix(vec3(0.1, 0.1, 1.0), vec3(0.1, 1.0, 0.1), asr_shadow_sun(surfacePoint - view.camera.xyz, surfaceNormal));
            }
        }
        shown = vec4(cause / max(e.exposure, 1e-20), 1.0);
    }
    else if (view.debugView == DEBUG_VIEW_SHADOW_CASCADES)
    {
        // Magenta: no cascade this frame. Grey: past the last. Darker: shadowed.
        const uint cascade = shadowCascadeAt(surfacePoint - view.camera.xyz);
        const vec3 tints[SHADOW_CASCADES] = vec3[](vec3(1.0, 0.3, 0.3), vec3(0.3, 1.0, 0.3), vec3(0.3, 0.3, 1.0), vec3(1.0, 1.0, 0.3), vec3(0.3, 1.0, 1.0));
        const vec3 tint = ShadowViewsRef(view.shadowViews).count == 0u ? vec3(1.0, 0.0, 1.0)
                        : cascade == SHADOW_NO_CASCADE ? vec3(0.5) : tints[min(cascade, SHADOW_CASCADES - 1u)];
        shown = vec4(tint * (0.25 + 0.75 * shadow.x * shadow.y) / max(ExposureRef(view.exposure).exposure, 1e-20), 1.0); // shown as is
    }
    else if (view.debugView == DEBUG_VIEW_CLUSTERS)
    {
        // One colour per drawn cluster: a patch with straight cluster edges is culling,
        // a ragged one is two surfaces fighting in depth.
        uint hash = visible.cluster * 747796405u + 2891336453u;
        hash = ((hash >> ((hash >> 28u) + 4u)) ^ hash) * 277803737u;
        hash ^= hash >> 22u;
        shown = vec4(vec3(hash & 255u, (hash >> 8) & 255u, (hash >> 16) & 255u) / 255.0 / max(ExposureRef(view.exposure).exposure, 1e-20), 1.0); // shown as is
    }
    // Pre-exposed, as the sky above.
    imageStore(sceneColor, pixel, vec4(min(shown.rgb * ExposureRef(view.exposure).exposure, vec3(60000.0)), shown.a));
#endif
}
#endif // ASR_WATER
