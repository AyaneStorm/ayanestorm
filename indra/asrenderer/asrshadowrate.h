/**
 * @file asrshadowrate.h
 * @author chanayane@firestorm
 * How often SHADOW_CROWD_CASCADE (about 11 to 23 m) is redrawn, by what its moving casters cost.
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
 * $/LicenseInfo$
 */
#pragma once

#include "asrscene.h"

#include <algorithm>
#include <cstdint>

namespace asr
{

// At a fixed 10 a second a walking avatar's shadow on the ground jumped, its head's end first,
// as that lies past the cascades drawn every frame (user, 22 December 2026). Few avatars
// cost little: every frame then. The wait grows with the load up to the crowd's rate
// (shadowCascadesDue()), which a hundred avatars need.
class ShadowRate
{
public:
    // Moving shadow clusters a frame: up to `light` redrawn every frame, from `heavy` at the crowd's rate.
    ShadowRate(float light, float heavy) : mLight(light), mHeavy(heavy) {}

    // A finished frame's moving shadow clusters, and the cascades it redrew (GpuSceneView::shadowDue).
    void counted(uint32_t movingClusters, uint32_t due)
    {
        if ((due >> SHADOW_CROWD_CASCADE & 3u) != 1u)
        {
            return; // without that cascade, or with the farthest too: not its usual cost
        }
        // Up at once, down slowly, so a load at the edge does not swing the rate.
        const float load = float(movingClusters);
        mLoad = load > mLoad ? load : mLoad + (load - mLoad) * 0.05f;
    }

    // Milliseconds to wait between redraws, `crowd` at most.
    float wait(float crowd) const
    {
        return crowd * std::clamp((mLoad - mLight) / (mHeavy - mLight), 0.f, 1.f);
    }

private:
    float mLight;
    float mHeavy;
    float mLoad = 0.f;
};

} // namespace asr
