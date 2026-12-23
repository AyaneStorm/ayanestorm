/**
 * @file asrviewer.cpp
 * @brief See asrviewer.h.
 * @author chanayane@ayanestorm
 *
 * $LicenseInfo:firstyear=2026&license=viewerlgpl$
 * AyaneStorm Viewer Source Code
 * Copyright (C) 2026, Ayane Lyla
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation;
 * version 2.1 of the License only.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301  USA
 *
 * $/LicenseInfo$
 */
#include "llviewerprecompiledheaders.h"

#include "asrviewer.h"

#include "asrbridge.h"
#include "asrcameraturn.h"
#include "asrgltable.h"
#include "asrtexturecache.h"
#include "asrworld.h"
#include "asdofrenderer.h"
#include "asmilkyway.h"
#include "asmoonrendering.h"
#include "asstars.h"
#include "asworldclouds.h"
#include "llagent.h"
#include "llagentcamera.h"
#include "llsky.h"
#include "llvosky.h"
#include "llapp.h"
#include "llappviewer.h"
#include "llenvironment.h"
#include "llsettingssky.h"
#include "llsettingswater.h"
#include "llcharacter.h"
#include "llviewercamera.h"
#include "llvoavatar.h"
#include "llworld.h"
#include "llstartup.h"
#include "llviewerregion.h"
#include "llviewertexture.h"
#include "llcoord.h"
#include "lldir.h"
#include "llgl.h"
#include "lltimer.h"
#include "llviewercontrol.h"
#include "llviewershadermgr.h"
#include "llviewerwindow.h"
#include "llwindow.h"
#include "pipeline.h"

// The Linux window is still to do, so that build stays on OpenGL.
#if defined(AS_RENDERER) && (LL_WINDOWS || LL_DARWIN)
#define ASR_VIEWER_SUPPORTED 1
#include "asrdevice.h"
#include "asrrenderthread.h"
#include "asrtexturestreaming.h"
#if LL_WINDOWS
#include "llwin32headers.h"
#else
#include <OpenGL/OpenGL.h>
#endif
#else
#define ASR_VIEWER_SUPPORTED 0
#endif

#include <algorithm>
#include <chrono>
#include <cstring>
#include <memory>
#include <utility>
#include <vector>

void fillWaterExclusion(std::vector<float>& out, const LLVector3& camera, const LLVector3& shift); // asrworld.cpp

namespace
{

constexpr char BACKEND_SETTING[] = "ASRendererBackend";
constexpr char BACKEND_OPENGL[] = "OpenGL";
constexpr char BACKEND_NATIVE[] = "Native";

bool sFellBack = false;

#if ASR_VIEWER_SUPPORTED

using Clock = std::chrono::steady_clock;

// The one gate for the viewer's world state in the per-frame code: the environment, the
// agent and its regions, the selection, and any other singleton. Frames are published from
// the window's creation to its end, so also before login and during shutdown, when those
// do not exist yet or any more, and calling instance() then builds one out of order: that
// is how these crashes happen. Every read of them from here goes inside this gate, rather
// than a check of its own at each place.
bool worldReady()
{
    return LLStartUp::getStartupState() >= STATE_STARTED && !LLApp::isExiting();
}

// One EEP density profile (rayleigh_config, mie_config, absorption_config) in the
// renderer's form. EEP keeps heights in metres and the renderer in kilometres, so widths
// shrink by 1000 and the per-metre terms grow by 1000. A single EEP layer, 'the entire
// atmosphere', is Bruneton's second layer, after a first of width 0.
asr::AtmosphereProfile toProfile(const LLSD& layers)
{
    asr::AtmosphereProfile profile;
    if (!layers.isArray() || layers.size() == 0)
    {
        return profile;
    }
    const size_t first = layers.size() == 1 ? 1 : 0;
    for (size_t i = 0; i < std::min<size_t>(layers.size(), 2); ++i)
    {
        const LLSD& layer = layers[i];
        asr::AtmosphereLayer& out = profile.layers[first + i];
        out.width = F32(layer[LLSettingsSky::SETTING_DENSITY_PROFILE_WIDTH].asReal()) * 0.001f;
        out.expTerm = F32(layer[LLSettingsSky::SETTING_DENSITY_PROFILE_EXP_TERM].asReal());
        out.expScale = F32(layer[LLSettingsSky::SETTING_DENSITY_PROFILE_EXP_SCALE_FACTOR].asReal()) * 1000.f;
        out.linearTerm = F32(layer[LLSettingsSky::SETTING_DENSITY_PROFILE_LINEAR_TERM].asReal()) * 1000.f;
        out.constantTerm = F32(layer[LLSettingsSky::SETTING_DENSITY_PROFILE_CONSTANT_TERM].asReal());
    }
    if (first == 1)
    {
        profile.layers[0].width = 0.f;
    }
    return profile;
}

// Where a texture is in the renderer, as SkyInput takes it; NO_SKY_TEXTURE until it has an image.
U32 skyTextureBits(LLViewerTexture* image, asr::UISampler sampler)
{
    const U32 slot = image && image->getTexName() ? ASR::textureSlot(image->getTexName()) : 0;
    return slot ? asr::uiTextureBits(slot, sampler) : asr::NO_SKY_TEXTURE;
}

// The moon from EEP and the AyaneStorm moon settings (ASMoon*). The default moon is the lit
// sphere with the NASA maps; a custom moon stays a flat image, as OpenGL draws it.
void fillMoon(asr::SkyInput& sky, const LLSettingsSky& current)
{
    // The size is OpenGL's, which EEP skies were made against (ASMoonRendering::angularRadius(),
    // about 2.6 degrees at scale 1, ten times the real moon). Its stretch near the horizon is
    // left out: it would make the sphere oval.
    // The whole moon's light on the sky against EEP's moonlight colour: SL nights have a moon
    // far brighter than the real one. Tuned at the side-by-side with OpenGL.
    constexpr F32 MOON_SKY_SHARE = 3e-3f;

    const LLVector3 direction = current.getMoonDirection();
    LLVector3 up = direction.mV[VZ] > 0.99f ? LLVector3::z_axis * current.getMoonRotation() : LLVector3::z_axis; // as llvosky.cpp
    if (ASStars::realSkyActive())
    {
        // The real sky: the moon's north towards the celestial pole, as the stars are turned
        // for ASStarsLatitude and the sidereal time (fillStars() ran first). Upside down
        // south of the equator, tipped near it and turning through the night. The phase
        // tilt then turns the terminator against the moon's own face.
        const LLVector3 pole(sky.starRotation[6], sky.starRotation[7], sky.starRotation[8]);
        if (fabsf(pole * direction) < 0.99f)
        {
            up = pole;
        }
    }
    for (S32 i = 0; i < 3; ++i)
    {
        sky.moonDirection[i] = direction.mV[i];
        sky.moonUp[i] = up.mV[i];
    }
    const LLColor3 moonlight = current.getMoonlightColor();
    for (S32 i = 0; i < 3; ++i)
    {
        sky.moonIlluminance[i] = moonlight.mV[i] * current.getMoonBrightness() * MOON_SKY_SHARE;
    }
    sky.moonBrightness = current.getMoonBrightness() * llclamp(gSavedSettings.getF32("ASMoonBrightnessMultiplier"), 0.f, 5.f);
    sky.moonAngularRadius = ASMoonRendering::angularRadius(current);
    const LLColor3 tint = ASMoonRendering::horizonTint(direction.mV[VZ]);
    for (S32 i = 0; i < 3; ++i)
    {
        sky.moonTint[i] = tint.mV[i];
    }

    const LLUUID texture = current.getMoonTextureId();
    if (texture.isNull())
    {
        sky.moonAngularRadius = 0.f; // no image: OpenGL draws no moon, its light stays
        return;
    }
    sky.moonSphere = texture == LLSettingsSky::GetDefaultMoonTextureId();
    if (sky.moonSphere)
    {
        static LLPointer<LLViewerFetchedTexture> albedo, normals;
        if (albedo.isNull())
        {
            albedo = LLViewerTextureManager::getFetchedTextureFromFile("as/as_moon_albedo.png", FTT_LOCAL_FILE, true, LLGLTexture::BOOST_UI);
            normals = LLViewerTextureManager::getFetchedTextureFromFile("as/as_moon_normal.png", FTT_LOCAL_FILE, true, LLGLTexture::BOOST_UI);
            albedo->setNoDelete();
            normals->setNoDelete();
        }
        sky.moonTexture = skyTextureBits(albedo, asr::UISampler::LinearWrap);
        sky.moonNormalTexture = skyTextureBits(normals, asr::UISampler::LinearWrap);
        sky.moonHeightRange = 19.75f; // as_moon_normal.png's alpha: -9 to 10.75 km
    }
    else
    {
        sky.moonTexture = gSky.mVOSkyp ? skyTextureBits(gSky.mVOSkyp->getMoonTex(), asr::UISampler::LinearClamp) : asr::NO_SKY_TEXTURE;
    }

    sky.moonPhase = llclamp(gSavedSettings.getF32("ASMoonPhase"), 0.f, 1.f);
    sky.moonPhaseTilt = llclamp(gSavedSettings.getF32("ASMoonPhaseTilt"), -180.f, 180.f) * DEG_TO_RAD;
    sky.moonTerminatorSoftness = llclamp(gSavedSettings.getF32("ASMoonPhaseSoftness"), 0.f, 0.30f);
    sky.moonEarthshine = llclamp(gSavedSettings.getF32("ASMoonEarthshineStrength"), 0.f, 0.30f);
    sky.moonRelief = llclamp(gSavedSettings.getF32("ASMoonTerminatorReliefStrength"), 0.f, 2.f);
    sky.moonHaloStrength = gSavedSettings.getBOOL("ASMoonHaloEnabled") ? llclamp(gSavedSettings.getF32("ASMoonHaloStrength"), 0.f, 2.f) : 0.f;
    // Up to 12: OpenGL's halo square stops at 4 (asmoonrendering.cpp clamps there), the native one does not.
    sky.moonHaloRadius = llclamp(gSavedSettings.getF32("ASMoonHaloRadius"), 1.25f, 12.f);
    sky.moonHaloSoftness = llclamp(gSavedSettings.getF32("ASMoonHaloSoftness"), 0.1f, 2.f);
}

// The stars (ASStars) and the Milky Way (ASMilkyWay), as OpenGL draws them: the list is
// rebuilt only when ASStars makes a new catalogue.
void fillStars(asr::SkyInput& sky, const LLSettingsSky& current)
{
    static std::shared_ptr<const std::vector<asr::SkyStar>> sStars;
    static U32 sStarsGeneration = 0;
    const LLVector3* directions = nullptr;
    const LLColor4* colors = nullptr;
    F32 radius = 1.f;
    const U32 generation = ASStars::catalogue(directions, colors, radius);
    if (!sStars || generation != sStarsGeneration)
    {
        auto stars = std::make_shared<std::vector<asr::SkyStar>>(ASStars::starCount());
        for (U32 i = 0; i < stars->size(); ++i)
        {
            asr::SkyStar& star = (*stars)[i];
            for (S32 c = 0; c < 3; ++c)
            {
                star.direction[c] = directions[i].mV[c];
                star.color[c] = colors[i].mV[c];
            }
            star.size = ASStars::starSize(i) / radius;
            star.brightness = ASStars::starBrightness(i);
        }
        sStars = std::move(stars);
        sStarsGeneration = generation;
    }
    sky.stars = sStars;

    // starsF.glsl's chain: EEP star brightness through smoothstep(0, 0.9), x32, then
    // ASStarsBrightness. OpenGL draws nothing below 0.001.
    const F32 alpha = current.getStarBrightness() / 500.f;
    const F32 t = llclamp(alpha / 0.9f, 0.f, 1.f);
    const F32 eepStars = alpha < 0.001f ? 0.f : t * t * (3.f - 2.f * t) * 32.f * ASStars::brightness();
    // Our sky shows the real night whatever the EEP says (user): many EEPs keep stars off or
    // drowned all night. The stars come out as the sun goes down, the first at the end of civil
    // twilight (-6 degrees), all by nautical twilight (-12), at the EEP chain's full level. An
    // EEP asking for more, as for stars by day, keeps its own. The Firestorm sky option (to
    // come) follows the EEP alone, as OpenGL.
    const F32 sunElevation = asinf(llclamp(current.getSunDirection().mV[VZ], -1.f, 1.f)) * RAD_TO_DEG;
    const F32 night = llclamp((-6.f - sunElevation) / 6.f, 0.f, 1.f);
    sky.starBrightness = llmax(eepStars, night * night * (3.f - 2.f * night) * 32.f * ASStars::brightness());
    // The EEP's own stars stay in a sunlit sky (a stars-by-day EEP, as in OpenGL); ours fade at dawn.
    sky.starsByDay = sky.starBrightness > 0.f ? eepStars / sky.starBrightness : 0.f;
    sky.starTwinkle = ASStars::twinkleAmount();
    // starsV.glsl: the dome position times mod(time, 1.25), time being seconds / 2.
    sky.starTwinklePhase = radius * F32(fmod(LLFrameTimer::getElapsedSeconds() * 0.5, 1.25));
    ASStars::starFrame(ASDoFRenderer::starRotationTime(gFrameTimeSeconds), sky.starRotation);
    sky.starTexture = gSky.mVOSkyp ? skyTextureBits(gSky.mVOSkyp->getBloomTex(), asr::UISampler::LinearClamp) : asr::NO_SKY_TEXTURE;

    F32 band = 0.f, deepSky = 0.f, saturation = 1.f;
    if (ASMilkyWay::levels(band, deepSky, saturation))
    {
        sky.milkyWayTexture = skyTextureBits(ASMilkyWay::rendererMap(false), asr::UISampler::LinearWrap);
        sky.deepSkyTexture = skyTextureBits(ASMilkyWay::rendererMap(true), asr::UISampler::LinearWrap);
        sky.milkyWayIntensity = band;
        sky.deepSkyIntensity = deepSky;
        sky.milkyWaySaturation = saturation;
    }
}

// The frame's sky and tone settings from the current EEP sky and the graphics preferences.
// Scattering coefficients are not in EEP, so the Earth values stay until the legacy values
// are translated (doc/ayanestorm-new-renderer-sky.md, decision 1).
// EEP's 2D clouds, as LLDrawPoolWLSky::renderSkyCloudsDeferred() and LLSettingsVOSky::
// applySpecial() hand them to cloudsF.glsl: the same gates, textures and values.
void fillClouds(asr::SkyInput& sky, const LLSettingsSky& current)
{
    LLViewerTexture* noise = gSky.mVOSkyp ? gSky.mVOSkyp->getCloudNoiseTex() : nullptr;
    LLViewerTexture* next = gSky.mVOSkyp ? gSky.mVOSkyp->getCloudNoiseTexNext() : nullptr;
    if (!noise || !gPipeline.hasRenderType(LLPipeline::RENDER_TYPE_CLOUDS))
    {
        sky.cloudScale = 0.f;
        return;
    }
    sky.cloudTexture = skyTextureBits(noise, asr::UISampler::LinearWrap);
    sky.cloudTextureNext = next && next != noise ? skyTextureBits(next, asr::UISampler::LinearWrap) : asr::NO_SKY_TEXTURE;
    sky.cloudBlend = current.getCloudScrollRate().isExactlyZero() ? 0.f : F32(current.getBlendFactor());
    sky.cloudScale = current.getCloudScale();
    sky.cloudVariance = current.getCloudVariance();
    sky.cloudShadow = current.getCloudShadow();
    static LLCachedControl<F32> cloudThickness(gSavedSettings, "ASRenderVolumetricLightingCloudThickness", 6.9f);
    sky.cloudThickness = cloudThickness;
    // The wind: the scroll so far, its x flipped as the custom-texture preview shows it (SL-13084).
    const LLVector2 scroll = LLEnvironment::instance().getCloudScrollDelta();
    const LLColor3 density1 = current.getCloudPosDensity1();
    const LLColor3 density2 = current.getCloudPosDensity2();
    const LLColor3 color = current.getCloudColor();
    for (S32 i = 0; i < 3; ++i)
    {
        sky.cloudPosDensity1[i] = density1.mV[i];
        sky.cloudPosDensity2[i] = density2.mV[i];
        sky.cloudColor[i] = color.mV[i];
    }
    sky.cloudPosDensity1[0] -= scroll.mV[0];
    sky.cloudPosDensity1[1] += scroll.mV[1];
    sky.cloudMaxY = current.getMaxY();
    sky.cloudDomeRadius = current.getDomeRadius();
    sky.cloudDomeOffset = current.getDomeOffset();
    sky.cloudLayerHeight = ASWorldClouds::layerHeight();
    const LLVector2 world = ASWorldClouds::offsetAt(gAgentCamera.getCameraPositionGlobal());
    sky.cloudWorldOffset[0] = world.mV[0];
    sky.cloudWorldOffset[1] = world.mV[1];
    // cloudsV.glsl's self-shadow step, from lightnorm's x and z (the sky's y and x). OpenGL takes
    // the sky's light, which jumps from the sun to the moon as the sun crosses 0 and jolted the
    // clouds' shading (user: a gap between sun -0.01 and 0). The clouds take the sun's light down
    // to -6 degrees (asrSkyClouds.glsl), so the step follows the sun there, then moves smoothly
    // to the moon by -12.
    const LLVector3 sun = current.getSunDirection();
    const LLVector3 moon = current.getMoonDirection();
    const F32 sunElevation = asinf(llclamp(sun.mV[VZ], -1.f, 1.f)) * RAD_TO_DEG;
    const F32 toMoon = llclamp((-6.f - sunElevation) / 6.f, 0.f, 1.f);
    const LLVector3 light = lerp(sun, moon, toMoon * toMoon * (3.f - 2.f * toMoon));
    sky.cloudShadowOffset[0] = light.mV[VY] * 0.0125f;
    sky.cloudShadowOffset[1] = light.mV[VX] * 0.0125f;
}

// EEP water and the heights of the regions around the camera's (asrWaterC.glsl). As OpenGL
// (LLDrawPoolWater): no water with the camera at 1024 m or higher, or with water hidden.
// The water's bed around the camera (asr::WaterBed), from the regions' land heights: the
// ripples (Sierra Water's wake-bed.js), the waves' fade and their shoaling read it. Sampled
// again when the camera has moved 16 m or every 10 s (terraforming); none when no water is
// shallower than the waves feel. The renderer keeps the immutable snapshot it was handed.
void fillWaterBed(asr::SkyInput& sky, const LLVector3& camera, const LLVector3& shift)
{
    constexpr U32 N = asr::WaterBed::SIZE;
    constexpr F32 S = asr::WaterBed::SPACING;
    static std::shared_ptr<const asr::WaterBed> bed;
    static F32 snapped[2] = { 1e9f, 1e9f };
    static double updated = -1.0;
    if (!sky.water)
    {
        sky.waterBed = nullptr;
        return;
    }
    const LLVector3 world = camera + shift;
    const F32 x = 16.f * std::floor(world.mV[VX] / 16.f);
    const F32 y = 16.f * std::floor(world.mV[VY] / 16.f);
    if (updated < 0.0 || sky.waterTime - updated > 10.0 || x != snapped[0] || y != snapped[1])
    {
        snapped[0] = x;
        snapped[1] = y;
        updated = sky.waterTime;
        auto patch = std::make_shared<asr::WaterBed>();
        patch->origin[0] = x - S * (N / 2);
        patch->origin[1] = y - S * (N / 2);
        bool shallow = false;
        F32 shallowest = 1e9f;
        LLViewerRegion* region = nullptr;
        for (U32 i = 0; i < N * N; ++i)
        {
            const LLVector3 p(patch->origin[0] + S * (i % N) - shift.mV[VX],
                              patch->origin[1] + S * (i / N) - shift.mV[VY], 0.f);
            if (!region || !region->pointInRegionGlobal(gAgent.getPosGlobalFromAgent(p)))
            {
                region = LLWorld::getInstance()->getRegionFromPosAgent(p);
            }
            // Void water is open sea.
            const F32 depth = region ? region->getWaterHeight() - region->getLandHeightRegion(region->getPosRegionFromAgent(p)) : 64.f;
            shallow |= depth < 16.f;
            if (depth > 0.f)
            {
                shallowest = llmin(shallowest, depth);
            }
            patch->depths[i] = depth;
        }
        // Logged when the bed comes or goes, to show it reaches the renderer.
        if (shallow != (bed != nullptr))
        {
            LL_INFOS("ASRenderer") << "Water bed " << (shallow ? "on" : "off") << " at " << patch->origin[0] << ", " << patch->origin[1]
                                   << ", shallowest water " << shallowest << " m" << LL_ENDL;
        }
        bed = shallow ? patch : nullptr;
    }
    sky.waterBed = bed;
}

// Waterline sources, nearest moving bodies first. A shared seat contributes one hull.
void fillRippleSources(asr::SkyInput& sky, const LLVector3& camera, const LLVector3& shift)
{
    struct Source
    {
        F32 distance;
        asr::RippleSource ripple;
    };
    std::vector<Source> sources;
    auto add = [&](const LLVector3& centre, const LLVector3& velocity, LLVector3 axis,
                   F32 halfLength, F32 halfBeam, F32 draft, bool roundBody)
    {
        const F32 speed = std::hypot(velocity.mV[VX], velocity.mV[VY]);
        if (!(speed >= 0.01f))
        {
            return;
        }
        const F32 trim = roundBody ? 0.f : halfLength * axis.mV[VZ];
        axis.mV[VZ] = 0.f;
        if (axis.normalize() < 1e-4f)
        {
            axis = LLVector3::x_axis;
        }
        const LLVector3 c = centre + shift;
        const LLVector2 delta(centre.mV[VX] - camera.mV[VX], centre.mV[VY] - camera.mV[VY]);
        sources.push_back({ delta.lengthSquared(), { { c.mV[VX], c.mV[VY] }, { velocity.mV[VX], velocity.mV[VY] },
                            { axis.mV[VX], axis.mV[VY] }, halfLength, halfBeam, draft, trim, speed, roundBody ? 1.f : 0.f } });
    };
    std::vector<const LLViewerObject*> seats;
    for (LLCharacter* character : LLCharacter::sInstances)
    {
        LLVOAvatar* avatar = static_cast<LLVOAvatar*>(character);
        LLViewerRegion* region = avatar ? avatar->getRegion() : nullptr;
        if (!region || avatar->isDead())
        {
            continue;
        }
        const F32 waterZ = region->getWaterHeight();
        const LLVector3 pelvis = avatar->getPositionAgent();
        const LLVector2 toCamera(pelvis.mV[VX] - camera.mV[VX], pelvis.mV[VY] - camera.mV[VY]);
        if (toCamera.lengthSquared() > 32.f * 32.f)
        {
            continue; // past the ripple grid
        }
        const F32 feet = pelvis.mV[VZ] - avatar->getPelvisToFoot();
        const F32 head = feet + avatar->mBodySize.mV[VZ];
        const LLViewerObject* seat = avatar->isSitting() && avatar->getParent() ? static_cast<LLViewerObject*>(avatar->getParent())->getRootEdit() : nullptr;
        if (!seat && feet < waterZ && head > waterZ)
        {
            const LLVector3 velocity = avatar->getVelocity();
            add(pelvis, velocity, velocity, 0.35f, 0.35f, llmin(waterZ - feet, 0.35f), true);
        }
        if (seat && std::find(seats.begin(), seats.end(), seat) == seats.end())
        {
            seats.push_back(seat);
            const LLVector3 centre = seat->getPositionAgent();
            const LLVector3 scale = seat->getScale();
            const F32 halfHeight = scale.mV[VZ] * 0.5f + 0.5f;
            if (std::abs(centre.mV[VZ] - waterZ) < halfHeight)
            {
                const bool alongX = scale.mV[VX] >= scale.mV[VY];
                const LLVector3 axis = (alongX ? LLVector3::x_axis : LLVector3::y_axis) * seat->getRotationRegion();
                const F32 length = llclamp(0.5f * llmax(scale.mV[VX], scale.mV[VY]), 0.35f, 8.f);
                const F32 beam = llclamp(0.5f * llmin(scale.mV[VX], scale.mV[VY]), 0.3f, 3.f);
                const F32 draft = llclamp(waterZ - centre.mV[VZ] + 0.5f * scale.mV[VZ], 0.05f, 1.5f);
                add(centre, seat->getVelocity(), axis, length, beam, draft, false);
            }
        }
    }
    std::sort(sources.begin(), sources.end(), [](const Source& a, const Source& b) { return a.distance < b.distance; });
    sky.rippleSourceCount = U32(llmin(sources.size(), size_t(asr::SkyInput::RIPPLE_SOURCES)));
    for (U32 i = 0; i < sky.rippleSourceCount; ++i)
    {
        sky.rippleSources[i] = sources[i].ripple;
    }
    fillWaterBed(sky, camera, shift);
}

void fillWater(asr::SkyInput& sky)
{
    sky.water = false;
    const LLSettingsWater::ptr_t water = LLEnvironment::instance().getCurrentWater(); // inside worldReady()
    LLViewerRegion* here = gAgent.getRegion();
    const LLVector3 camera = LLViewerCamera::getInstance()->getOrigin();
    if (!water || !here || camera.mV[VZ] >= 1024.f ||
        !(gPipeline.hasRenderType(LLPipeline::RENDER_TYPE_WATER) || gPipeline.hasRenderType(LLPipeline::RENDER_TYPE_VOIDWATER)))
    {
        return;
    }
    const LLUUID fallback = LLSettingsWater::GetDefaultWaterNormalAssetId();
    const LLUUID mapId = water->getNormalMapID().notNull() ? water->getNormalMapID() : fallback;
    const LLUUID nextId = water->getNextNormalMapID().notNull() ? water->getNextNormalMapID() : mapId;
    LLViewerFetchedTexture* map = LLViewerTextureManager::getFetchedTexture(mapId);
    LLViewerFetchedTexture* next = LLViewerTextureManager::getFetchedTexture(nextId);
    if (!map)
    {
        return;
    }
    map->addTextureStats(1024.f * 1024.f);
    sky.water = true;
    sky.waterNormalTexture = skyTextureBits(map, asr::UISampler::LinearWrap);
    sky.waterNormalTextureNext = asr::NO_SKY_TEXTURE;
    sky.waterBlend = 0.f;
    if (next && next != map)
    {
        next->addTextureStats(1024.f * 1024.f);
        sky.waterNormalTextureNext = skyTextureBits(next, asr::UISampler::LinearWrap);
        sky.waterBlend = F32(water->getBlendFactor());
    }

    // The 3 x 3 regions around the camera's, by their centres; a missing one is void water at
    // the camera region's height.
    // In the renderer's world frame: agent space plus ASRWorld::renderOrigin().
    const F32 width = here->getWidth();
    const LLVector3 corner = here->getOriginAgent() - LLVector3(width, width, 0.f);
    const LLVector3 shift = ASRWorld::renderOrigin();
    const F32 ownHeight = here->getWaterHeight();
    sky.waterRegionWidth = width;
    sky.waterGridOrigin[0] = corner.mV[VX] + shift.mV[VX];
    sky.waterGridOrigin[1] = corner.mV[VY] + shift.mV[VY];
    for (U32 y = 0; y < asr::SkyInput::WATER_GRID; ++y)
    {
        for (U32 x = 0; x < asr::SkyInput::WATER_GRID; ++x)
        {
            const LLVector3 centre(corner.mV[VX] + (F32(x) + 0.5f) * width, corner.mV[VY] + (F32(y) + 0.5f) * width, 0.f);
            const LLViewerRegion* region = LLWorld::getInstance()->getRegionFromPosAgent(centre);
            sky.waterHeights[y * asr::SkyInput::WATER_GRID + x] = (region ? region->getWaterHeight() : ownHeight) + shift.mV[VZ];
        }
    }

    // waterV.glsl's scroll: the directions times OpenGL's water time.
    const F32 time = F32(LLFrameTimer::getElapsedSeconds()) * 0.5f;
    sky.waterTime = LLFrameTimer::getElapsedSeconds(); // the ripples' clock
    const LLVector3 wind = here->mWind.getVelocity(here->getPosRegionFromAgent(camera)); // m/s, the wind ripples
    sky.windVelocity[0] = wind.mV[VX];
    sky.windVelocity[1] = wind.mV[VY];
    const LLVector2 wave1 = water->getWave1Dir();
    const LLVector2 wave2 = water->getWave2Dir();
    sky.waterWave1[0] = wave1.mV[0] * time;
    sky.waterWave1[1] = wave1.mV[1] * time;
    sky.waterWave2[0] = wave2.mV[0] * time;
    sky.waterWave2[1] = wave2.mV[1] * time;
    const LLVector3 normalScale = water->getNormalScale();
    for (S32 i = 0; i < 3; ++i)
    {
        sky.waterNormalScale[i] = normalScale.mV[i];
    }
    sky.waterFresnelScale = water->getFresnelScale();
    sky.waterFresnelOffset = water->getFresnelOffset();
    sky.waterScaleAbove = water->getScaleAbove();
    sky.waterScaleBelow = water->getScaleBelow();
    sky.waterBlur = llmax(0.f, water->getBlurMultiplier()) * 2.f; // as LLDrawPoolWater: a roughness
    const LLColor3 fog = linearColor3(water->getWaterFogColor()); // as waterFogF.glsl's srgb_to_linear()
    for (S32 i = 0; i < 3; ++i)
    {
        sky.waterFogColor[i] = fog.mV[i];
    }
    sky.waterFogDensity = water->getModifiedWaterFogDensity(camera.mV[VZ] <= ownHeight);
    // The water's settings in the log when they change: no-mod presets hide them in the editor.
    static F32 loggedWater[4] = { -1.f, -1.f, -1.f, -1.f };
    const F32 waterKey[4] = { sky.waterFresnelScale, sky.waterFresnelOffset, sky.waterBlur, sky.waterFogDensity };
    if (!std::equal(waterKey, waterKey + 4, loggedWater))
    {
        std::copy(waterKey, waterKey + 4, loggedWater);
        LL_INFOS("ASRenderer") << "Water settings: fresnel scale " << sky.waterFresnelScale << " offset " << sky.waterFresnelOffset
                               << ", normal scale " << normalScale << ", blur " << water->getBlurMultiplier() << ", scale above "
                               << sky.waterScaleAbove << " below " << sky.waterScaleBelow << ", fog colour " << fog << " density "
                               << sky.waterFogDensity << ", wave 1 " << wave1 << " wave 2 " << wave2 << LL_ENDL;
    }
    fillRippleSources(sky, camera, shift);
    fillWaterExclusion(sky.waterExclusion, camera, shift);
}

void fillSky(asr::SkyInput& sky, asr::ToneInput& tone)
{
    sky = asr::earthSky();
    // Region shifts are horizontal, so render space heights are region heights.
    if (const LLViewerRegion* region = gAgent.getRegion())
    {
        sky.seaLevel = region->getWaterHeight();
    }

    static LLCachedControl<F32> exposure(gSavedSettings, "RenderExposure", 1.f);
    static LLCachedControl<U32> mapper(gSavedSettings, "RenderTonemapType", 0U);
    static LLCachedControl<bool> autoAdjustLegacy(gSavedSettings, "RenderSkyAutoAdjustLegacy", false);
    tone.exposure = llclamp(F32(exposure()), 0.5f, 4.f); // GL's range
    tone.mapper = llmin(U32(mapper()), asr::TONE_MAPPER_AGX);
    static LLCachedControl<F32> bloomStrength(gSavedSettings, "ASRendererBloomStrength", 0.04f);
    static LLCachedControl<bool> renderGlow(gSavedSettings, "RenderGlow", true);
    static LLCachedControl<F32> glowStrength(gSavedSettings, "RenderGlowStrength", 0.325f);
    static LLCachedControl<S32> glowIterations(gSavedSettings, "RenderGlowIterations", 2);
    static LLCachedControl<S32> glowResolution(gSavedSettings, "RenderGlowResolutionPow", 9);
    static LLCachedControl<F32> glowWidth(gSavedSettings, "RenderGlowWidth", 1.3f);
    static LLCachedControl<bool> glowHDR(gSavedSettings, "RenderGlowHDR", false);
    tone.bloom = llclamp(F32(bloomStrength()), 0.f, 1.f);
    tone.glow = renderGlow() ? llmax(F32(glowStrength()), 0.f) : 0.f;
    // Keep the GL kernel's screen extent even though the native atlas scales with the viewport.
    const S32 power = llclamp(S32(glowResolution()), 0, 10);
    tone.glowDelta = F32(glowWidth()) * (power < 9 ? 0.5f : 1.f) / F32(1 << power);
    tone.glowIterations = U32(llclamp(S32(glowIterations()), 1, 20));
    tone.glowHDR = glowHDR();
    static LLCachedControl<F32> adaptation(gSavedSettings, "ASRendererExposureAdaptation", 0.7f);
    tone.adaptation = llclamp(F32(adaptation()), 0.f, 1.f);
    // OpenGL's antialiasing preferences. Its FXAA (type 1) is SMAA here too, at the same quality.
    static LLCachedControl<U32> antialiasing(gSavedSettings, "RenderFSAAType", 0U);
    static LLCachedControl<U32> antialiasingQuality(gSavedSettings, "RenderFSAASamples", 0U);
    static LLCachedControl<F32> sharpness(gSavedSettings, "RenderCASSharpness", 0.4f);
    tone.smaa = antialiasing() > 0 ? llmin(U32(antialiasingQuality()), 3U) + 1 : 0;
    tone.sharpness = llclamp(F32(sharpness()), 0.f, 1.f);

    const LLSettingsSky::ptr_t current = LLEnvironment::instance().getCurrentSky(); // inside worldReady()
    if (!current)
    {
        tone.mix = 0.7f;
        return;
    }
    // As GL: RenderTonemapMix for EEP skies (LLSettingsVOSky sets it on the sky), none for a
    // sky made from legacy settings unless those are adjusted.
    tone.mix = current->getTonemapMix(autoAdjustLegacy());

    sky.bottomRadius = current->getSkyBottomRadius();
    sky.topRadius = current->getSkyTopRadius();
    sky.rayleigh = toProfile(current->getRayleighConfigs());
    sky.mie = toProfile(current->getMieConfigs());
    sky.absorption = toProfile(current->getAbsorptionConfigs());
    sky.mieG = current->getMieAnisotropy();
    const LLColor3 glow = current->getGlow();
    sky.sunGlowSize = glow.mV[0];
    sky.sunGlowFocus = glow.mV[2];

    const LLVector3 sun = current->getSunDirection();
    sky.sunDirection[0] = sun.mV[0];
    sky.sunDirection[1] = sun.mV[1];
    sky.sunDirection[2] = sun.mV[2];
    const LLColor3 sunlight = current->getSunlightColor();
    sky.sunIlluminance[0] = sunlight.mV[0];
    sky.sunIlluminance[1] = sunlight.mV[1];
    sky.sunIlluminance[2] = sunlight.mV[2];
    // One level for every sky: EEP's own ambient against its sunlight, as OpenGL takes them,
    // runs from 0.02 to 1.7, flat in one sky and harsh in the next. Set by eye (user).
    static LLCachedControl<F32> ambientLevel(gSavedSettings, "ASRendererAmbientLevel", 0.5f);
    sky.ambientShare = llclamp(F32(ambientLevel()), 0.f, 1.f);
    static LLCachedControl<F32> probeAmbient(gSavedSettings, "ASRendererProbeAmbient", 0.5f);
    sky.probeAmbient = llclamp(F32(probeAmbient()), 0.f, 1.f);
    // As OpenGL: level 0 has no probes, 1 and 2 (terrain and water, which have none of their
    // own here) manual ones only.
    static LLCachedControl<S32> probeLevel(gSavedSettings, "RenderReflectionProbeLevel", 3);
    static LLCachedControl<S32> probeDetail(gSavedSettings, "RenderReflectionProbeDetail", 1);
    static LLCachedControl<U32> probeCount(gSavedSettings, "RenderReflectionProbeCount", 256);
    sky.probeCount = probeLevel() > 0 && probeDetail() >= 0 ? probeCount() : 0;
    static LLCachedControl<S32> lightCount(gSavedSettings, "RenderLocalLightCount", 256); // an S32 setting
    sky.lightCount = U32(llmax(lightCount(), 0));
    sky.probeAutomatic = probeLevel() > 2;
    // Ambient occlusion: the visibility bitmask for every technique. 0, the default, is cheap
    // and leaves RenderGTAOQuality alone: the preferences hide that one then, at its highest.
    static LLCachedControl<bool> aoOn(gSavedSettings, "RenderDeferredSSAO", true);
    static LLCachedControl<S32> aoTechnique(gSavedSettings, "RenderAOTechnique", 0);
    static LLCachedControl<S32> aoQuality(gSavedSettings, "RenderGTAOQuality", 4);
    static LLCachedControl<S32> aoDenoise(gSavedSettings, "RenderGTAODenoisePasses", 2);
    static LLCachedControl<F32> aoRadius(gSavedSettings, "RenderGTAORadius", 1.7f);
    static LLCachedControl<F32> aoPower(gSavedSettings, "RenderGTAOFinalValuePower", 2.2f);
    static LLCachedControl<F32> aoThickness(gSavedSettings, "ASVBAOThickness", 0.6f);
    const bool aoBasic = aoTechnique() == 0;
    const S32 quality = aoBasic ? 1 : llclamp(S32(aoQuality()), 1, 4);
    // Quality 4 takes quality 3's 4 slices: 9 measured twice the time (1.63 against 0.86 ms, close
    // crowd at 3440x1328) for no visible change after the denoise (max 5/255, 14 Dec 2026).
    sky.aoSlices = !aoOn() ? 0 : quality == 1 ? 3 : 4;
    sky.aoHalf = quality < 3;
    sky.aoBlur = 2 * (aoBasic ? 2 : llclamp(S32(aoDenoise()), 0, 3)); // cells, a multiple of 2
    sky.aoRadius = llclamp(F32(aoRadius()), 0.05f, 10.f);
    sky.aoPower = llclamp(F32(aoPower()), 0.1f, 10.f);
    sky.aoThickness = aoTechnique() == 1 ? 10000.f : llmax(F32(aoThickness()), 0.01f); // endless: GTAO

    // The sun's image at OpenGL's size, which EEP skies were made against: llvosky.cpp's sun
    // square reaches HEAVENLY_BODY_FACTOR x SUN_DISK_RADIUS (0.5) x sun_scale of its distance
    // from its centre, about 2.9 degrees, its glow included. With no image OpenGL draws no
    // sun, and neither does this: the disc's radius goes to 0.
    const LLVector3 sunUp = sun.mV[VZ] > 0.99f ? LLVector3::z_axis * current->getSunRotation() : LLVector3::z_axis; // as llvosky.cpp
    for (S32 i = 0; i < 3; ++i)
    {
        sky.sunUp[i] = sunUp.mV[i];
    }
    sky.sunTextureRadius = atanf(HEAVENLY_BODY_FACTOR * 0.5f * llmax(current->getSunScale(), 0.f));
    // No image (most EEPs): the sun's disc at the EEP's sun scale, as large as OpenGL's
    // image, carrying the sun's whole light; bloom gives it its glare.
    if (current->getSunTextureId().isNull())
    {
        sky.sunAngularRadius = sky.sunTextureRadius;
    }
    else if (gSky.mVOSkyp)
    {
        sky.sunTexture = skyTextureBits(gSky.mVOSkyp->getSunTex(), asr::UISampler::LinearClamp);
    }

    fillStars(sky, *current); // first: the moon takes its orientation from the stars' frame
    fillMoon(sky, *current);
    fillClouds(sky, *current);
    fillWater(sky);
}

constexpr char STALL_SETTING[] = "ASRendererStallTestAt";
constexpr F64 STALL_SECONDS = 5.0; // well short of the 30 s that would log the agent out
constexpr auto STATS_PERIOD = std::chrono::seconds(60);

std::unique_ptr<asr::Device> sDevice;
std::unique_ptr<asr::RenderThread> sRenderThread;
Clock::time_point sStarted;
Clock::time_point sStatsLogged;
Clock::time_point sNextUI;
U32 sWidth = 0;
U32 sHeight = 0;
U32 sUIWidth = 0; // the size of the newest UI list
U32 sUIHeight = 0;
asr::SceneCamera3D sCamera{};
asr::CameraTurn sCameraTurn{};
bool sHasCamera = false;
Clock::time_point sShownAt{};   // see takeShownFrames()
Clock::time_point sRateStart{};
uint64_t sRateFrames = 0;
F64 sShownRate = 0.0;

F64 secondsSince(Clock::time_point start)
{
    return std::chrono::duration<F64>(Clock::now() - start).count();
}

// True once, when the seconds in this setting have passed since the renderer
// started. Setting it later than that, in a running viewer, fires it at once.
bool dueOnce(LLCachedControl<F32>& at, const char* setting)
{
    if (at() <= 0.f || secondsSince(sStarted) < at())
    {
        return false;
    }
    gSavedSettings.setF32(setting, 0.f);
    return true;
}

void logFrameStats(const char* what, const asr::FrameStats& stats)
{
    LL_INFOS("ASRenderer") << what << ": " << stats.frames << " frames, worst frame " << stats.worstFrameSeconds * 1000.0
                           << " ms, oldest state " << stats.worstStateAgeSeconds * 1000.0 << " ms, average state " << stats.averageStateAgeSeconds * 1000.0
                           << " ms, frames with a new state " << stats.newStates << ", frames the mouse turned ahead of the main thread "
                           << stats.turnedFrames << " of " << stats.activeTurnFrames << " with an active turn, frames a zoom eased on " << stats.zoomedFrames << ", of which with clicks not handled yet "
                           << stats.clickFrames << LL_ENDL;
    const asr::FrameParts& parts = stats.worstFrameParts;
    const double recordParts = parts.retireTextures + parts.textureCommands + parts.readResults + parts.sceneUpdate + parts.sceneGrowth + parts.sceneStaging;
    // Temporary through step d: finds what the render thread's record spikes are.
    LL_INFOS("ASRenderer") << "worst frame, ms: wait for GPU " << parts.waitForGpu * 1000.0 << ", acquire " << parts.acquire * 1000.0 << ", UI " << parts.prepareUI * 1000.0
                           << ", record " << parts.record * 1000.0 << " of which retire " << parts.texturesRetired << " textures " << parts.retireTextures * 1000.0
                           << ", texture commands " << parts.textureCommands * 1000.0 << " (" << parts.texturesCreated << " created, " << parts.textureUploadBytes / 1024
                           << " KB uploaded, " << parts.textureCommandsLeft << " left for later), read results " << parts.readResults * 1000.0 << ", scene update " << parts.sceneUpdate * 1000.0 << ", scene growth "
                           << parts.sceneGrowth * 1000.0 << ", scene staging " << parts.sceneStaging * 1000.0 << " (" << parts.sceneStagingBytes / 1024
                           << " KB), the rest " << std::max(0.0, parts.record - recordParts) * 1000.0 << ", submit " << parts.submit * 1000.0
                           << ", present " << parts.present * 1000.0 << "; worst memory refresh " << stats.worstRefreshSeconds * 1000.0
                           << "; uploads waiting for room in the ring now " << (sDevice ? sDevice->textures().waitingBytes() / 1024 : 0) << " KB" << LL_ENDL;
    const std::string gpu_errors = sDevice ? sDevice->takeGpuErrors() : std::string();
    if (!gpu_errors.empty())
    {
        LL_WARNS("ASRenderer") << gpu_errors << LL_ENDL;
    }
}

// The P2 gate: a stopped main thread must not reach the render rate.
void runStallTest()
{
    logFrameStats("before the stall", sRenderThread->takeStats());
    const Clock::time_point start = Clock::now();
    ms_sleep(U32(STALL_SECONDS * 1000.0));
    const F64 seconds = secondsSince(start);
    const asr::FrameStats stats = sRenderThread->takeStats();
    logFrameStats("during the stall", stats);
    LL_INFOS("ASRenderer") << "main thread stopped for " << seconds << " s, render rate " << stats.frames / seconds << " fps" << LL_ENDL;
}

U32 sourcePixelBytes(ASR::PixelLayout layout)
{
    switch (layout)
    {
        case ASR::PixelLayout::RGBA:
        case ASR::PixelLayout::BGRA:           return 4;
        case ASR::PixelLayout::RGB:
        case ASR::PixelLayout::BGR:            return 3;
        case ASR::PixelLayout::RG:
        case ASR::PixelLayout::LuminanceAlpha: return 2;
        default:                               return 1;
    }
}

// A fetched texture is colour unless the world uses it as data (ASRWorld::isDataTexture()).
// Other images, the bridge's owner null, stay data: plain mip averages, as before.
bool colorOwner(const void* owner)
{
    return owner && !ASRWorld::isDataTexture(static_cast<const LLViewerFetchedTexture*>(owner));
}

asr::TextureDesc textureDesc(U32 width, U32 height, U32 mipLevels, ASR::PixelLayout layout, U8 storage = 0)
{
    if (storage != 0)
    {
        // Compressed: the swizzle still applies, to what the format keeps.
        asr::TextureDesc desc = textureDesc(width, height, mipLevels, layout);
        desc.format = asr::TextureFormat(storage);
        return desc;
    }
    asr::TextureDesc desc;
    desc.width = width;
    desc.height = height;
    desc.mipLevels = mipLevels;
    switch (layout)
    {
        case ASR::PixelLayout::RGBA:
        case ASR::PixelLayout::RGB:
            desc.format = asr::TextureFormat::RGBA8;
            break;
        case ASR::PixelLayout::BGRA:
        case ASR::PixelLayout::BGR:
            desc.format = asr::TextureFormat::BGRA8;
            break;
        case ASR::PixelLayout::Red:
            desc.format = asr::TextureFormat::R8;
            break;
        case ASR::PixelLayout::RG:
            desc.format = asr::TextureFormat::RG8;
            break;
        case ASR::PixelLayout::Alpha:
            desc.format = asr::TextureFormat::R8;
            desc.swizzle = asr::TextureSwizzle::AlphaOnly;
            break;
        case ASR::PixelLayout::Luminance:
            desc.format = asr::TextureFormat::R8;
            desc.swizzle = asr::TextureSwizzle::Luminance;
            break;
        case ASR::PixelLayout::LuminanceAlpha:
            desc.format = asr::TextureFormat::RG8;
            desc.swizzle = asr::TextureSwizzle::LuminanceAlpha;
            break;
    }
    // Made inside the bridge's scope, which names the fetched texture (see colorTexture()).
    desc.color = mipLevels > 1 && ASR::CompressionScope::open() && colorOwner(ASR::CompressionScope::owner());
    return desc;
}

class ViewerLink final : public ASR::RendererLink
{
public:
    U32 createTexture(U32 width, U32 height, U32 mipLevels, ASR::PixelLayout layout, U8 storage) override
    {
        return sDevice->textures().create(textureDesc(width, height, mipLevels, layout, storage));
    }

    // BC formats for fetched images, chosen from their pixels: see asr::chooseTextureFormat().
    // Web and media pages (BGRA) are redrawn often and stay as they are.
    U8 chooseStorage(U32 width, U32 height, ASR::PixelLayout layout, const void* pixels) override
    {
        static LLCachedControl<bool> compress(gSavedSettings, "ASTextureCompression", true);
        if (!compress || !sDevice->textures().compressionSupported() || layout == ASR::PixelLayout::BGRA || layout == ASR::PixelLayout::BGR)
        {
            return 0;
        }
        const U32 channels = sourcePixelBytes(layout);
        const asr::TextureFormat format = asr::chooseTextureFormat(static_cast<const U8*>(pixels), width, height, channels);
        return asr::textureCompressed(format) ? U8(format) : 0;
    }

    void uploadTexture(U32 slot, U32 level, U32 x, U32 y, U32 width, U32 height, ASR::PixelLayout layout, const void* pixels, U32 rowPixels, U8 storage) override
    {
        // GPUs have no three-channel format, so those rows gain an opaque alpha. A texture
        // the GPU compresses takes four bytes a texel, its channels first.
        const U32 sourceBytes = sourcePixelBytes(layout);
        const U32 targetBytes = sourceBytes == 3 || storage != 0 ? 4 : sourceBytes;
        const size_t sourceRow = size_t(rowPixels) * sourceBytes;
        const size_t targetRow = size_t(width) * targetBytes;

        // Written once, usually straight into the memory the GPU copies from.
        asr::TextureQueue& textures = sDevice->textures();
        const bool open = textures.beginUpload(slot, level, x, y, width, height, U32(targetRow));
        const U8* source = static_cast<const U8*>(pixels);
        for (U32 row = 0; open && row < height; ++row)
        {
            U8* target = textures.uploadRow(row); // the ring, or staging the ring frees as it takes it
            if (sourceBytes == targetBytes)
            {
                memcpy(target, source, targetRow);
            }
            else
            {
                for (U32 column = 0; column < width; ++column)
                {
                    for (U32 c = 0; c < 4; ++c)
                    {
                        target[column * 4 + c] = c < sourceBytes ? source[column * sourceBytes + c] : c == 3 ? 255 : 0;
                    }
                }
            }
            source += sourceRow;
        }
        textures.finishUpload();
    }

    void generateMips(U32 slot, const void* cacheOwner) override
    {
        // The disk cache may keep what is encoded: it hands a token to read the blocks back.
        LLViewerFetchedTexture* owner = static_cast<LLViewerFetchedTexture*>(const_cast<void*>(cacheOwner));
        sDevice->textures().generateMips(slot, owner ? ASRTextureCache::store(owner) : 0);
    }

    bool colorTexture(const void* owner) override
    {
        return colorOwner(owner);
    }

    U32 createEncodedTexture(U32 width, U32 height, U32 mipLevels, ASR::PixelLayout layout, U8 storage) override
    {
        return sDevice->textures().createEncoded(textureDesc(width, height, mipLevels, layout, storage));
    }

    void replaceEncodedTexture(U32 slot, U32 width, U32 height, U32 mipLevels, ASR::PixelLayout layout, U8 storage) override
    {
        sDevice->textures().replaceEncoded(slot, textureDesc(width, height, mipLevels, layout, storage));
    }

    void uploadBlocks(U32 slot, U32 width, U32 height, U32 mipLevels, U8 storage, U32 level, const U8* blocks) override
    {
        asr::TextureDesc desc;
        desc.width = width;
        desc.height = height;
        desc.mipLevels = mipLevels;
        desc.format = asr::TextureFormat(storage);
        sDevice->textures().uploadBlocks(slot, desc, level, blocks);
    }

    void replaceTexture(U32 slot, U32 width, U32 height, U32 mipLevels, ASR::PixelLayout layout, U32 fromMip, U8 storage) override
    {
        sDevice->textures().replace(slot, textureDesc(width, height, mipLevels, layout, storage), fromMip);
    }

    void publishTexture(U32 slot) override
    {
        sDevice->textures().publish(slot);
    }

    void destroyTexture(U32 slot) override
    {
        sDevice->textures().destroy(slot, sRenderThread->currentUIGeneration());
    }

    void getTextureMemory(U64& used, U64& limit, U64& hardLimit) override
    {
        const asr::MemoryBudget& budget = sDevice->memoryBudget();
        used = budget.used(asr::MemoryCategory::Textures);
        limit = budget.textureLimit();
        // Honour the viewer's texture allowance; unused VRAM is not a request to fill it.
        static LLCachedControl<bool> manual(gSavedSettings, "FSLimitTextureVRAMUsage");
        static LLCachedControl<U32> megabytes(gSavedSettings, "RenderMaxVRAMBudget", 0);
        static LLCachedControl<U32> divisor(gSavedSettings, "RenderTextureVRAMDivisor", 2);
        const U64 configured = (manual() ? U64(megabytes()) : U64(llmax(1024.f, F32(gGLManager.mVRAM) / F32(divisor() ? divisor() : 1)))) * 1024 * 1024;
        limit = llmin(limit, configured);
        hardLimit = limit;
    }

    U32 firstTextureMip(U32 width, U32 height, U32 components, bool mips) override
    {
        U64 used = 0, limit = 0, hard = 0;
        getTextureMemory(used, limit, hard);
        const U64 target = limit / 100 * 85;
        return asr::firstTextureMip(width, height, components == 3 ? 4 : components, mips, target > used ? target - used : 0);
    }

    U32 freeTextureSlots() override
    {
        return sDevice->textures().freeSlots();
    }

    void beginUI() override
    {
        mList = &sRenderThread->ui();
        mList->clear();
        mList->setSize(sWidth, sHeight);
    }

    void setUIBlend(const U8 factors[4]) override
    {
        asr::UIBlend blend;
        blend.colorSource = asr::UIBlendFactor(factors[0]);
        blend.colorDest = asr::UIBlendFactor(factors[1]);
        blend.alphaSource = asr::UIBlendFactor(factors[2]);
        blend.alphaDest = asr::UIBlendFactor(factors[3]);
        mList->setBlend(blend);
    }

    void setUIScissor(bool enabled, S32 x, S32 y, S32 width, S32 height) override
    {
        asr::UIScissor scissor;
        scissor.enabled = enabled;
        scissor.x = x;
        scissor.y = y;
        scissor.width = width;
        scissor.height = height;
        mList->setScissor(scissor);
    }

    void setUIDepthCull(bool test, bool write, U8 compare, bool cull, U8 cullFace) override
    {
        mList->setDepthTest(test);
        mList->setDepthWrite(write);
        mList->setDepthCompare(asr::UICompare(compare & 7));
        mList->setCullEnabled(cull);
        mList->setCullFace(cullFace == 0 ? asr::UICull::Front : asr::UICull::Back);
    }

    void setUIViewport(S32 x, S32 y, S32 width, S32 height) override
    {
        mList->setViewport(x, y, width, height);
    }

    void clearUIDepth() override
    {
        mList->clearDepth();
    }

    void beginUIWorld() override
    {
        // The camera published this frame: its eye space is GL's, so the inverse of its
        // rows takes GL eye space to the renderer's world (render origin included).
        // Rows: eye = R * world + t, so world = R^T * (eye - t). Column-major.
        const float (&rows)[3][4] = sCamera.viewRows;
        for (U32 column = 0; column < 3; ++column)
        {
            for (U32 row = 0; row < 3; ++row)
            {
                mEyeToWorld[column * 4 + row] = rows[column][row];
            }
            mEyeToWorld[column * 4 + 3] = 0.f;
        }
        for (U32 row = 0; row < 3; ++row)
        {
            mEyeToWorld[12 + row] = -(rows[0][row] * rows[0][3] + rows[1][row] * rows[1][3] + rows[2][row] * rows[2][3]);
        }
        mEyeToWorld[15] = 1.f;
        mList->beginWorld();
    }

    void markUIHud() override
    {
        mList->markHud();
    }

    void drawUI(const ASR::UIDrawData& data) override
    {
        asr::UIStreams streams;
        streams.positions = data.positions;
        streams.uvs = data.uvs;
        streams.colors = data.uniformColor ? nullptr : data.colors;
        streams.singleColor = data.singleColor;
        streams.matrix = data.matrix;
        F32 toWorld[16];
        if (data.world)
        {
            // Eye space (data.matrix) on to the renderer's world: see beginUIWorld().
            for (U32 column = 0; column < 4; ++column)
            {
                for (U32 row = 0; row < 4; ++row)
                {
                    F32 sum = 0.f;
                    for (U32 k = 0; k < 4; ++k)
                    {
                        sum += mEyeToWorld[k * 4 + row] * data.matrix[column * 4 + k];
                    }
                    toWorld[column * 4 + row] = sum;
                }
            }
            streams.matrix = toWorld;
            streams.world = true;
        }
        streams.uvMatrix = data.uvMatrix;
        streams.texture = asr::uiTextureBits(data.slot, asr::UISampler(data.sampler), data.solidColor);
        mList->append(asr::UIGeometry(data.mode), streams, data.count);
    }

    void publishUI() override
    {
        sRenderThread->publishUI();
        mList = nullptr;
    }

private:
    asr::UIList* mList = nullptr;
    F32 mEyeToWorld[16] = {}; // column-major, see beginUIWorld()
};

ViewerLink sViewerLink;

// A context would mean a GL path was missed. Loaded GL libraries prove nothing:
// the Vulkan driver loads them too.
void logGLContextCheck(const char* when)
{
#if LL_WINDOWS
    const bool hasContext = wglGetCurrentContext() != nullptr;
#else
    const bool hasContext = CGLGetCurrentContext() != nullptr;
#endif
    if (hasContext)
    {
        LL_WARNS("ASRenderer") << "a GL context exists " << when << LL_ENDL;
    }
    else
    {
        LL_INFOS("ASRenderer") << "no GL context " << when << LL_ENDL;
    }
}

// No GL context exists in this session, so OpenGL cannot take over now. The next
// launch uses it instead.
[[noreturn]] void failAndQuit(const std::string& reason)
{
    LL_WARNS("ASRenderer") << "stopping: " << reason << LL_ENDL;
    gSavedSettings.setString(BACKEND_SETTING, BACKEND_OPENGL);
    gSavedSettings.saveToFile(gSavedSettings.getString("ClientSettingsFile"), true);
    OSMessageBox("The new renderer stopped: " + reason + "\nThe next launch will use OpenGL.", "AyaneStorm", OSMB_OK);
    LLAppViewer::instance()->fastQuit(1);
    std::abort(); // fastQuit does not return
}

std::string startRenderer(LLWindow* window)
{
    asr::SurfaceTarget target;
    target.nativeWindow = window->getRendererSurface();
#if LL_WINDOWS
    target.nativeInstance = GetModuleHandle(nullptr);
#endif
    if (!target.nativeWindow)
    {
        return "the window has no surface for the renderer";
    }

    asr::DeviceOptions options;
    options.shaderDir = gDirUtilp->getExpandedFilename(LL_PATH_APP_SETTINGS, "shaders_native");
    options.validation = gSavedSettings.getBOOL("ASRendererValidation");
    options.validationLight = true; // full checks make a busy viewer unusable; asrenderer_test --validate runs them
    options.report = [](const char* message) { LL_WARNS("ASRenderer") << "renderer: " << message << LL_ENDL; };
    options.vsync = gSavedSettings.getBOOL("RenderVSyncEnable");
    options.memoryCapBytes = U64(gSavedSettings.getU32("ASRendererVRAMBudgetMB")) * 1024 * 1024;

    std::string error;
    sDevice = asr::Device::create(target, options, error);
    if (!sDevice)
    {
        return error;
    }

    sRenderThread = std::make_unique<asr::RenderThread>(*sDevice, ASRCameraTurn::motion());
    sRenderThread->start();
    ASRCameraTurn::start(window);
    sStarted = Clock::now();
    sStatsLogged = sStarted;
    ASR::setRendererLink(&sViewerLink);
    ASR::addUniformColorProgram(&gDebugProgram); // the rotate manipulator's rings
    ASRWorld::start();
    ASRTextureCache::start();
    LL_INFOS("ASRenderer") << "running on " << sDevice->info().backend << ", " << sDevice->info().name << ", budget "
                           << sDevice->memoryBudget().budget() / (1024 * 1024) << " MB, shaders prepared in "
                           << sDevice->info().prepareSeconds << " s" << LL_ENDL;
    return std::string();
}

void stopRenderer()
{
    ASRCameraTurn::stop();
    ASRTextureCache::stop();
    ASRWorld::stop();
    ASR::setRendererLink(nullptr);
    if (sRenderThread)
    {
        sRenderThread->stop();
        logFrameStats("last period", sRenderThread->takeStats());
        LL_INFOS("ASRenderer") << "stopped with " << sDevice->validationErrors() << " validation errors" << LL_ENDL;
    }
    sRenderThread.reset();
    sDevice.reset();
}

#endif // ASR_VIEWER_SUPPORTED

} // namespace

void ASRViewer::selectBackend()
{
    const std::string backend = gSavedSettings.getString(BACKEND_SETTING);
    if (backend != BACKEND_NATIVE)
    {
        if (backend != BACKEND_OPENGL)
        {
            LL_WARNS("ASRenderer") << "unknown " << BACKEND_SETTING << " '" << backend << "', using OpenGL" << LL_ENDL;
        }
        return;
    }

#if ASR_VIEWER_SUPPORTED
    const asr::ProbeResult probe = asr::Device::probe();
    if (probe.supported)
    {
        LL_INFOS("ASRenderer") << "probe accepts " << probe.info.name << LL_ENDL;
        ASR::setActive(probe.info.vendor, probe.info.name);
        return;
    }
    LL_WARNS("ASRenderer") << "using OpenGL: " << probe.reason << LL_ENDL;
#else
    LL_WARNS("ASRenderer") << "using OpenGL: this build has no new renderer" << LL_ENDL;
#endif
    sFellBack = true;
}

void ASRViewer::start(LLWindow* window)
{
#if ASR_VIEWER_SUPPORTED
    if (ASR::active())
    {
        logGLContextCheck("after creating the window");
        const std::string error = startRenderer(window);
        if (!error.empty())
        {
            failAndQuit(error);
        }
        publishFrame(window);
    }
#endif
}

void ASRViewer::publishFrame(LLWindow* window)
{
#if ASR_VIEWER_SUPPORTED
    if (!ASR::active() || !sRenderThread)
    {
        return;
    }
    if (sRenderThread->failed())
    {
        failAndQuit(sRenderThread->error());
    }

    LLCoordWindow size;
    window->getSize(&size);
    sWidth = U32(llmax(size.mX, 0));
    sHeight = U32(llmax(size.mY, 0));
    asr::FrameState& state = sRenderThread->state();
    state.width = sWidth;
    state.height = sHeight;
    state.hasCamera = sHasCamera;
    state.camera = sCamera;
    state.turn = sCameraTurn;
    static LLCachedControl<bool> predict_camera(gSavedSettings, "ASRendererCameraPrediction", true);
    state.predictCamera = predict_camera;
    static LLCachedControl<bool> limit_framerate(gSavedSettings, "FSLimitFramerate", false);
    static LLCachedControl<U32> max_fps(gSavedSettings, "FramePerSecondLimit", 0);
    state.maxFramesPerSecond = limit_framerate() ? F32(max_fps()) : 0.f;
    // The user's limit is for the world: OpenGL ignores it before login too. The login page
    // animates at 30 Hz on its own clock, so a limit near 30 repeats and drops its frames. Not
    // unlimited: near-empty frames would take GPU time from the page. Twice the UI's 60 Hz.
    constexpr F32 LOGIN_MIN_FPS_LIMIT = 120.f;
    if (state.maxFramesPerSecond > 0.f && LLStartUp::getStartupState() < STATE_STARTED)
    {
        state.maxFramesPerSecond = llmax(state.maxFramesPerSecond, LOGIN_MIN_FPS_LIMIT);
    }
    static LLCachedControl<S32> shadowDetail(gSavedSettings, "RenderShadowDetail", 2);
    static LLCachedControl<F32> shadowScale(gSavedSettings, "RenderShadowResolutionScale", 1.f);
    state.shadow.detail = U32(llmax(S32(shadowDetail()), 0));
    state.shadow.resolutionScale = llmax(F32(shadowScale()), 0.f);
    static LLCachedControl<F32> sunStep(gSavedSettings, "ASRendererShadowSunStep", 0.25f);
    state.shadow.sunStep = llclamp(F32(sunStep()), 0.f, 10.f);
    static LLCachedControl<F32> shadowLodTexels(gSavedSettings, "ASRendererShadowLodTexels", 8.f);
    state.shadow.lodTexels = llclamp(F32(shadowLodTexels()), 2.f, 64.f);
    static LLCachedControl<F32> avatarTargetFps(gSavedSettings, "ASRendererAvatarDetailTargetFps", 60.f);
    static LLCachedControl<F32> avatarLodPixelsMax(gSavedSettings, "ASRendererAvatarLodPixelsMax", 8.f);
    state.avatarDetail.targetFps = llclamp(F32(avatarTargetFps()), 0.f, 1000.f);
    state.avatarDetail.pixelsMax = llclamp(F32(avatarLodPixelsMax()), 0.f, 64.f);
    // Diagnostic: asrenderer_test's --audit, for the counters that contend (per-cascade shadow
    // triangles in the log). Costs GPU time while on.
    static LLCachedControl<bool> audit(gSavedSettings, "ASRendererAudit", false);
    state.audit = audit();
    static LLCachedControl<F32> shadowInterval(gSavedSettings, "ASRendererShadowInterval", 66.f);
    state.shadow.interval = llclamp(F32(shadowInterval()), 0.f, 1000.f);
    static LLCachedControl<F32> shadowDistance(gSavedSettings, "ASRendererShadowDistance", 128.f);
    state.shadow.distance = llclamp(F32(shadowDistance()), 4.f, 512.f);
    static LLCachedControl<U32> projectorShadows(gSavedSettings, "ASRendererProjectorShadows", 4);
    state.shadow.projectors = U32(projectorShadows()); // prepareLights() holds it to MAX_LOCAL_SHADOWS
    // Everything read from the viewer's world: see worldReady().
    if (worldReady())
    {
        fillSky(state.sky, state.tone);
        ASRWorld::fillOverlay(state.overlay);
    }
    else
    {
        state.sky = asr::earthSky();
        state.tone = asr::ToneInput{};
        state.overlay = asr::OverlayInput{};
    }
    // The world view, where OpenGL draws the scene and HUDs, and picking reads them: it can
    // leave part of the window to the UI. From the window's top left, as the renderer's.
    // Frames are published while the viewer window is still being built: whole window then.
    const LLRect world = gViewerWindow ? gViewerWindow->getWorldViewRectRaw()
                                       : LLRect(0, size.mY, size.mX, 0);
    state.worldView[0] = U32(llmax(world.mLeft, 0));
    state.worldView[1] = U32(llmax(size.mY - world.mTop, 0));
    state.worldView[2] = U32(llmax(world.getWidth(), 0));
    state.worldView[3] = U32(llmax(world.getHeight(), 0));
    static LLCachedControl<U32> anisotropy(gSavedSettings, "RenderAnisotropicLevel", 0); // a U32: read as F32 it was always 0
    state.anisotropy = llmax(F32(anisotropy()), 1.f); // 0 is off, as 1
    sRenderThread->publishState();
    sDevice->textures().flush(); // uploads that found the ring full

    if (Clock::now() - sStatsLogged >= STATS_PERIOD)
    {
        sStatsLogged = Clock::now();
        logFrameStats("last minute", sRenderThread->takeStats());
        ASRCameraTurn::logCounts();
    }

    static LLCachedControl<F32> stall_at(gSavedSettings, STALL_SETTING, 0.f);
    if (dueOnce(stall_at, STALL_SETTING))
    {
        runStallTest();
    }
#endif
}

bool ASRViewer::beginUI()
{
#if ASR_VIEWER_SUPPORTED
    static LLCachedControl<U32> ui_hz(gSavedSettings, "ASRendererUIHz", 60);
    // A list of the wrong size leaves part of the window black, so it does not wait.
    const bool resized = sWidth != sUIWidth || sHeight != sUIHeight;
    // Before login the UI is all there is to draw, and the login page animates on its own
    // clock: a second clock here would show its frames unevenly. As OpenGL, every loop.
    const bool loggedIn = LLStartUp::getStartupState() >= STATE_STARTED;
    if (ASR::active() && ui_hz() != 0 && !resized && loggedIn)
    {
        const Clock::time_point now = Clock::now();
        if (now < sNextUI)
        {
            return false;
        }
        const auto period = std::chrono::duration_cast<Clock::duration>(std::chrono::duration<F64>(1.0 / ui_hz()));
        sNextUI = std::max(sNextUI + period, now);
    }
    sUIWidth = sWidth;
    sUIHeight = sHeight;
#endif
    ASR::beginUI();
    return true;
}

void ASRViewer::publishUI()
{
    ASR::endUI();
}

void ASRViewer::stop()
{
#if ASR_VIEWER_SUPPORTED
    if (ASR::active())
    {
        logGLContextCheck("at shutdown");
        stopRenderer();
    }
#endif
}

bool ASRViewer::fellBackToOpenGL()
{
    return sFellBack;
}

asr::Device* ASRViewer::device()
{
#if ASR_VIEWER_SUPPORTED
    return sDevice.get();
#else
    return nullptr;
#endif
}

void ASRViewer::setCamera(const asr::SceneCamera3D& camera, const asr::CameraTurn& turn)
{
#if ASR_VIEWER_SUPPORTED
    sCamera = camera;
    sCameraTurn = turn;
    sHasCamera = true;
#endif
}

F64 ASRViewer::takeShownFrames()
{
#if ASR_VIEWER_SUPPORTED
    if (ASR::active() && sRenderThread)
    {
        // The viewer shows the median of its loops' rates. With the render thread slower
        // than the main loop, as under a frame limit, most loops would see no new frame and
        // show 0. So each loop gets the render rate of the last quarter second, for its own
        // length, and the sum still comes to the frames shown.
        constexpr auto RATE_PERIOD = std::chrono::milliseconds(250);
        const Clock::time_point now = Clock::now();
        const uint64_t shown = sRenderThread->presentedFrames();
        if (sShownAt == Clock::time_point{})
        {
            sShownAt = now;
            sRateStart = now;
            sRateFrames = shown;
        }
        if (now - sRateStart >= RATE_PERIOD)
        {
            sShownRate = F64(shown - sRateFrames) / std::chrono::duration<F64>(now - sRateStart).count();
            sRateStart = now;
            sRateFrames = shown;
        }
        const F64 frames = sShownRate * std::chrono::duration<F64>(now - sShownAt).count();
        sShownAt = now;
        return frames;
    }
#endif
    return 1;
}
