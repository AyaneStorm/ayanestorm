/**
 * @file aslightrig.h
 * @author chanayane@ayanestorm
 * @brief A single viewer-local, self-only light source used by the AyaneStorm
 *        self-lighting floater. Not sent to the server, not in inventory, not
 *        visible to other viewers.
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

#ifndef AS_LIGHTRIG_H
#define AS_LIGHTRIG_H

#include "v3color.h"
#include "lluuid.h"
#include "v3math.h"
#include "llsd.h"

// One local light: its placement relative to an avatar joint and its light
// parameters. It has no viewer object: the renderers take it directly
// (ASLightRigRenderer for OpenGL, asrworld.cpp for the new renderer).
class ASLightRig
{
public:
    ASLightRig();

    // Current world position, for the renderers and the beacon.
    LLVector3 getObjectPositionAgent() const;

    // Recomputes this light's world position from its anchor joint's current
    // world transform plus mDistance/mHeight/mAzimuth. Called every idle tick
    // by the owning floater for every rig in its list, regardless of
    // selection, so all lights track the avatar continuously. No-op if disabled.
    void updateTransform();

    // Turns this light's contribution to the scene on/off; keeps params/position intact.
    void setEnabled(bool enabled);
    bool isEnabled() const { return mEnabled; }

    LLSD toLLSD() const;
    void fromLLSD(const LLSD& data);

    LLUUID mId;
    std::string mName;
    std::string mAnchorJoint;   // e.g. "mChest", "mHead", "mPelvis"
    F32 mDistance;              // meters, along the joint's forward axis
    F32 mHeight;                // meters, vertical offset
    F32 mAzimuth;                // degrees, around the joint (0 = front)
    F32 mIntensity;
    F32 mRadius;
    F32 mFalloff;
    LLColor3 mColor;

private:
    bool mEnabled;
    LLVector3 mPositionAgent; // joint-derived, see updateTransform()
};

#endif // AS_LIGHTRIG_H
