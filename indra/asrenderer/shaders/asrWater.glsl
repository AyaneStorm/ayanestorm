/**
 * asrWater.glsl
 * SL water seen from above (water study, batch W1), included by asrSceneResolve.glsl under
 * ASR_WATER so it lights with the resolve's own functions. No geometry: each pixel's ray meets
 * the flat water planes (a 3 x 3 grid of regions around the camera's, the camera region's height
 * beyond it), and where the water is nearer than the opaque surface it is shaded over it.
 *
 * Phase 0 copies the lit image, which phase 1 refracts. The shading follows OpenGL's
 * waterF.glsl and waterV.glsl term by term, so EEP water keeps its look: the three scrolled
 * normal layers, its Fresnel factors from fresnel_scale and fresnel_offset, the refraction
 * offset by scale_above with its shore fade and depth test, and waterFogF.glsl's fog over what
 * is seen through the water. The fog's colour is lit by the sky and sun above the water, so
 * night water darkens; reflections are the probes and the sky until planar ones (batch W2).
 */
layout(set = 1, binding = 28, rgba16f) uniform writeonly image2D refractionCopy;
layout(set = 1, binding = 29) uniform texture2D refractionImage;

const float WATER_FOG_LIGHT_CLAMP = 0.3; // LLSettingsVOWater::WATER_FOG_LIGHT_CLAMP
const uint WATER_NO_TEXTURE = 0xFFFFFFFFu; // NO_SKY_TEXTURE

// The water height over a world point.
float waterHeightAt(AtmosphereRef a, vec2 xy)
{
    const vec2 cell = floor((xy - a.waterGrid.xy) / a.waterGrid.z);
    if (any(lessThan(cell, vec2(0.0))) || any(greaterThanEqual(cell, vec2(3.0))))
    {
        return a.waterGrid.w;
    }
    const uint i = uint(cell.y) * 3u + uint(cell.x);
    return a.waterHeights[i >> 2][i & 3u];
}

// How far along the ray the nearest water seen from above lies, or -1; its height.
float waterHit(AtmosphereRef a, vec3 camera, vec3 direction, out float height)
{
    float best = -1.0;
    height = 0.0;
    if (direction.z >= 0.0)
    {
        return best;
    }
    for (uint i = 0u; i < 10u; ++i)
    {
        const float h = i < 9u ? a.waterHeights[i >> 2][i & 3u] : a.waterGrid.w;
        if (camera.z <= h)
        {
            continue;
        }
        const float t = (h - camera.z) / direction.z;
        if ((best >= 0.0 && t >= best) || abs(waterHeightAt(a, camera.xy + direction.xy * t) - h) > 1e-3)
        {
            continue;
        }
        best = t;
        height = h;
    }
    return best;
}

// A ray's point on the plane at height h, for the texture steps one pixel over.
vec2 planePoint(vec3 camera, vec3 direction, float h, vec2 fallback)
{
    return direction.z < -1e-6 ? camera.xy + direction.xy * ((h - camera.z) / direction.z) : fallback;
}

// One of the normal map's layers, blended with the day cycle's next map.
vec3 waveLayer(ivec2 pixel, AtmosphereRef a, vec2 uv, vec2 uvDx, vec2 uvDy)
{
    vec3 n = sampleBits(pixel, a.waterNormalTexture, uv, uvDx, uvDy).xyz * 2.0 - 1.0;
    if (a.waterBlend > 0.0)
    {
        n = mix(n, sampleBits(pixel, a.waterNormalTextureNext, uv, uvDx, uvDy).xyz * 2.0 - 1.0, a.waterBlend);
    }
    return n;
}

// The eye depth of the opaque surface at a pixel; 0 for the sky.
float opaqueDepth(ViewRef view, ivec2 pixel)
{
    const float stored = texelFetch(sampler2D(depthImage, samplers[SHADOW_GATHER_SAMPLER]), pixel, 0).r;
    return stored > 0.0 ? view.projection.z / stored : 0.0;
}

void main()
{
    ViewRef view = ViewRef(push.view);
    const ivec2 pixel = ivec2(gl_GlobalInvocationID.xy);
    if (pixel.x >= int(view.pixelSize.x) || pixel.y >= int(view.pixelSize.y))
    {
        return;
    }
    if (push.phase == 0u)
    {
        imageStore(refractionCopy, pixel, imageLoad(sceneColor, pixel));
        return;
    }

    AtmosphereRef w = AtmosphereRef(view.atmosphere);
    if (w.waterGrid.z <= 0.0)
    {
        return;
    }
    const vec3 camera = view.camera.xyz;
    const vec2 uv = (vec2(pixel) + 0.5) * view.pixelSize.zw;
    const vec2 ndc = uv * 2.0 - 1.0;
    const vec3 direction = viewDirection(view, ndc);
    float height;
    const float t = waterHit(w, camera, direction, height);
    if (t < 0.0)
    {
        return;
    }
    const vec3 forward = -view.viewRows[2].xyz;
    const float along = dot(direction, forward);
    const float waterDepth = t * along; // eye depth of the water here
    const float behind = opaqueDepth(view, pixel);
    if (behind > 0.0 && behind <= waterDepth)
    {
        return; // the opaque surface is in front
    }

    const vec3 relative = direction * t;
    const vec3 point = camera + relative;
    const vec3 up = vec3(0.0, 0.0, 1.0);
    const vec3 toCamera = -direction;
    ExposureRef e = ExposureRef(view.exposure);
    const Atmosphere atmosphere = loadAtmosphere(view.atmosphere);

    // waterV.glsl's wave coordinates, and their steps one pixel over for the mips.
    const vec2 step = 2.0 * view.pixelSize.zw;
    const vec2 xyDx = planePoint(camera, viewDirection(view, ndc + vec2(step.x, 0.0)), height, point.xy + vec2(1e3)) - point.xy;
    const vec2 xyDy = planePoint(camera, viewDirection(view, ndc + vec2(0.0, step.y)), height, point.xy + vec2(1e3)) - point.xy;
    vec2 v = point.xy;
    v.x += (cos(v.x * 0.08) + sin(v.y * 0.02)) * 6.0;
    const vec2 bigWave = v * 0.04 + w.waterWaves.xy * 0.055;
    const vec2 littleWave1 = v * vec2(0.45, 0.9) + w.waterWaves.zw * 0.13;
    const vec2 littleWave2 = v * vec2(0.1, 0.2) + w.waterWaves.xy * 0.1;
    vec3 wave1 = up;
    vec3 wave2 = up;
    vec3 wave3 = up;
    if (w.waterNormalTexture != WATER_NO_TEXTURE)
    {
        wave1 = waveLayer(pixel, w, bigWave, xyDx * 0.04, xyDy * 0.04);
        wave2 = waveLayer(pixel, w, littleWave1, xyDx * vec2(0.45, 0.9), xyDy * vec2(0.45, 0.9));
        wave3 = waveLayer(pixel, w, littleWave2, xyDx * vec2(0.1, 0.2), xyDy * vec2(0.1, 0.2));
    }
    vec3 wavef = (wave1 + wave2 * 0.4 + wave3 * 0.6) * 0.5;

    // calculateFresnelFactors(): its view vector runs from the eye to the water.
    const float fresnelScale = w.waterNormalScale.w;
    const float fresnelOffset = w.waterShade.x;
    vec3 df3 = max(vec3(0.0), vec3(dot(direction, wave1), dot(direction, (wave2 + wave3) * 0.5), dot(direction, wave3)) * fresnelScale + fresnelOffset);
    df3 *= df3;
    const vec2 df2 = max(vec2(0.0), vec2(df3.x + df3.y + df3.z, dot(direction, wavef) * fresnelScale + fresnelOffset));

    const vec3 waver = wavef * 3.0;
    vec3 waveIbl = wavef * w.waterNormalScale.xyz;
    waveIbl.z *= 2.0;
    waveIbl = normalize(waveIbl);
    const float vdu = clamp(-dot(direction, up) * 2.0, 0.0, 1.0);
    wavef = normalize(wavef);

    // The refraction: the lit image offset by the waves, less so near the shore (within a
    // metre of depth), never pulling in what is in front of the water.
    const float dist = t;
    const float fade = behind > 0.0 ? clamp((behind - waterDepth) / 10.0, 0.0, 1.0) : 1.0;
    vec2 distorted = clamp(uv + waver.xy * w.waterShade.y / max(sqrt(dist), 1.0) * 2.0, vec2(0.0), vec2(0.999));
    distorted = mix(uv, distorted, min(1.0, fade * 10.0));
    const ivec2 distortedPixel = min(ivec2(distorted * view.pixelSize.xy), ivec2(view.pixelSize.xy) - 1);
    float seenDepth = opaqueDepth(view, distortedPixel);
    if (seenDepth > 0.0 && seenDepth < waterDepth - 0.05)
    {
        distorted = uv;
        seenDepth = behind;
    }
    const float exposure = max(e.exposure, 1e-20);
    const vec3 through = textureLod(sampler2D(refractionImage, samplers[SHADOW_GATHER_SAMPLER]), distorted, 0.0).rgb / exposure;

    // Lighting at the surface: the sun and moon past the shadow maps, the sky, local lights.
    const vec2 shadow = sunMoonShadow(relative, up, toCamera);
    findProbes(point, up);
    findLocalLights(vec2(pixel), point);
    gAmbientOcclusion = 1.0;
    const vec3 irradiance = surfaceIrradiance(probeAmbient(up), up, shadow);

    // waterFogF.glsl over the path below the surface, with the eye above it (e0 = 0); its
    // colour lit as a white surface facing up would be.
    const float kd = w.waterFog.w;
    const float ks = 1.0 / max(e.sunDirection.z, WATER_FOG_LIGHT_CLAMP);
    const float es = -direction.z;
    const float below = seenDepth > 0.0 ? max((seenDepth - waterDepth) / max(along, 1e-4), 0.1) : 1e6;
    const float t2 = kd + ks * es;
    const float inScatter = pow(min(-kd / t2 * (pow(0.98, t2 * below) - 1.0), 1.0), 1.0 / 1.7);
    const float kept = pow(0.98, below * kd);
    const vec3 fogLight = w.waterFog.rgb * irradiance * (1.0 / ATMOSPHERE_PI);
    const vec3 refracted = through * kept + fogLight * inScatter;

    // The reflection: probes and the sky at the waves' angle, as blurred as blur_multiplier.
    const float gloss = clamp(1.0 - w.waterShade.w, 0.0, 1.0);
    const vec3 reflected = reflect(direction, waveIbl);
    const vec3 ambient = ambientIrradiance(reflected) * (1.0 / ATMOSPHERE_PI);
    const vec3 sky = reflected.z > 0.0 ? environmentSky(atmosphere, reflected) : ambient;
    const vec3 radiance = probeReflection(reflected, gloss, mix(ambient, sky, gloss)) * df2.y;

    // The sun's and moon's glints, as pbrPunctual() on a metal of white colour, its normal
    // flattened with distance as OpenGL's; held to 10 times the light, as its clamp.
    LegacySurface s;
    s.diffuse = vec4(1.0);
    s.normal = normalize(wavef + up * max(dist, 32.0) / 32.0 * (1.0 - vdu));
    s.specular = vec3(0.0);
    s.glossiness = 0.0;
    s.envIntensity = 0.0;
    s.emissive = 0.0;
    s.shadow = shadow;
    s.pbr = true;
    s.metallic = 1.0;
    s.roughness = clamp(w.waterShade.w, 0.0, 1.0);
    vec3 glints = vec3(0.0);
    if (view.debugView != DEBUG_VIEW_NO_HIGHLIGHT)
    {
        glints += min(pbrHighlight(s, toCamera, e.sunDirection, e.sunLight * shadow.x), e.sunLight * 10.0);
        glints += min(pbrHighlight(s, toCamera, e.moonDirection, e.moonLight * shadow.y), e.moonLight * 10.0);
        glints += localLights(s, toCamera, true);
    }

    vec3 shown = mix(refracted, radiance, min(1.0, df2.x)) + glints;
    shown = applyAerial(atmosphere, shown, uv, dist);
    imageStore(sceneColor, pixel, vec4(min(shown * exposure, vec3(60000.0)), 0.0));
}
