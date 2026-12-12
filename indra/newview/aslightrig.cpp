/**
 * @file aslightrig.cpp
 * @author chanayane@ayanestorm
 * @brief See aslightrig.h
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

#include "aslightrig.h"

#include "llagent.h"
#include "llvoavatarself.h"
#include "llviewerregion.h"
#include "lljoint.h"
#include "llquaternion.h"

extern LLPointer<LLVOAvatarSelf> gAgentAvatarp;

ASLightRig::ASLightRig()
:   mId(LLUUID::generateNewID()),
    mName("Light"),
    mAnchorJoint("mChest"),
    mDistance(0.5f),
    mHeight(0.f),
    mAzimuth(0.f),
    mIntensity(1.f),
    mRadius(5.f),
    mFalloff(1.f),
    mColor(1.f, 1.f, 1.f),
    mEnabled(true),
    mPositionAgent(LLVector3::zero)
{
}

void ASLightRig::updateTransform()
{
    if (!mEnabled || !gAgentAvatarp)
    {
        return;
    }

    LLViewerRegion* region = gAgent.getRegion();
    if (!region || gAgentAvatarp->getRegion() != region)
    {
        return;
    }

    LLJoint* joint = gAgentAvatarp->getJoint(mAnchorJoint);
    if (!joint)
    {
        joint = gAgentAvatarp->getJoint("mChest");
    }
    if (!joint)
    {
        return;
    }

    const LLVector3 joint_pos = joint->getWorldPosition();
    const LLQuaternion joint_rot = joint->getWorldRotation();

    // Offset expressed in the joint's local frame: forward = distance,
    // up = height, azimuth rotates around the joint's up axis (0 = front).
    LLVector3 offset(mDistance, 0.f, mHeight);
    offset.rotVec(LLQuaternion(mAzimuth * DEG_TO_RAD, LLVector3::z_axis));
    offset.rotVec(joint_rot);

    mPositionAgent = joint_pos + offset;
}

LLVector3 ASLightRig::getObjectPositionAgent() const
{
    return mPositionAgent;
}

void ASLightRig::setEnabled(bool enabled)
{
    mEnabled = enabled;
}

LLSD ASLightRig::toLLSD() const
{
    LLSD data;
    data["name"] = mName;
    data["joint"] = mAnchorJoint;
    data["distance"] = mDistance;
    data["height"] = mHeight;
    data["azimuth"] = mAzimuth;
    data["intensity"] = mIntensity;
    data["radius"] = mRadius;
    data["falloff"] = mFalloff;
    data["color"] = mColor.getValue();
    return data;
}

void ASLightRig::fromLLSD(const LLSD& data)
{
    mName = data["name"].asString();
    mAnchorJoint = data["joint"].asString();
    mDistance = (F32)data["distance"].asReal();
    mHeight = (F32)data["height"].asReal();
    mAzimuth = (F32)data["azimuth"].asReal();
    mIntensity = (F32)data["intensity"].asReal();
    mRadius = (F32)data["radius"].asReal();
    mFalloff = (F32)data["falloff"].asReal();
    mColor.setValue(data["color"]);
}
