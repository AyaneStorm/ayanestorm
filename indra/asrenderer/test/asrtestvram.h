/**
 * @file asrtestvram.h
 * Standalone GPU residency-pressure experiment. Author: chanayane@firestorm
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
#pragma once

#include "asrdevice.h"

namespace asrtest
{
enum class VramTestMode { Overcommit, ManagedTextures, AvatarSweep };
// screenshot: not empty, the crowd's first baseline frame is saved there (writePng()).
int runVramStress(const asr::DeviceOptions& options, double holdSeconds, uint32_t width, uint32_t height, VramTestMode mode, bool audit,
                  const std::string& screenshot);
extern asr::ShadowInput gShadowInput; // the shadow options the main program read
extern asr::ToneInput gTone; // --smaa, --sharpness: the crowd takes these two alone
extern float gCrowdDistance; // --crowd-distance M: the camera this far before the front row, 12 by default
extern asr::AvatarDetailInput gAvatarDetail; // --avatar-target-fps, --avatar-lod-pixels-max
extern asr::SkyInput gSky; // --sky, --ao
// Separate and MainOnly keep the same finest camera mesh for the twin comparison.
enum class CrowdShadow { Shared, Separate, MainOnly };
extern CrowdShadow gCrowdShadow;
extern bool gCrowdNear; // --crowd-near: the sweep's camera inside the crowd
extern bool gCrowdFullDetail; // --crowd-full-detail: every crowd avatar full detail, as self
extern bool gCrowdPatches; // --crowd-patches: meshes cut in small pieces, as SL's (makePatchedTube())
extern float gCrowdWalk; // --crowd-walk M: metres a second, over 24 pictures after the screenshot
extern float gCrowdStep; // --crowd-step M: metres each avatar moves just before the screenshot
extern uint32_t gCrowdAvatars; // --crowd-avatars N, 80 by default
}

// asrtestmain.cpp: an uncompressed PNG of 8-bit RGBA rows, top first.
bool writePng(const std::string& path, uint32_t width, uint32_t height, const std::vector<uint8_t>& rgba);

namespace asrtest
{
// Texture compression: quality of each format against its source, and encode speed.
int runEncodeTest(const asr::DeviceOptions& options);
}
