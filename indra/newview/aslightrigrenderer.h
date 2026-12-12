/**
 * @file aslightrigrenderer.h
 * @author chanayane@ayanestorm
 * @brief Direct deferred-light backend for My Lights, with no viewer objects.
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

#ifndef AS_LIGHTRIGRENDERER_H
#define AS_LIGHTRIGRENDERER_H

#include <vector>

#include "v3color.h"
#include "v3math.h"
#include "v4math.h"

class LLPipeline;

class ASLightRigRenderer
{
public:
    struct Light
    {
        LLVector3 position_agent;
        LLColor3 color_srgb;
        F32 intensity;
        F32 radius;
        F32 falloff;
    };

    // Replaces the small CPU-side snapshot consumed by the render pass.
    static void setLights(const std::vector<Light>& lights);

    // The snapshot, for the new renderer (asrworld.cpp), which lights with it too.
    static const std::vector<Light>& lights();

    // "No eye highlights": the self avatar's eye joints, agent position and
    // mask radius each, 0 when the mask is off. Up to 4.
    static U32 eyeSpheres(LLVector4 spheres[4]);

    // Adds the snapshot through the viewer's stock deferred point-light
    // shaders. The caller already has the deferred light target bound.
    static void render(LLPipeline& pipeline, F32 light_scale);

    // Reserves hardware-light slots for the same synthetic lights so forward
    // transparency receives the contribution LLVOVolume lights normally get
    // through LLPipeline::mNearbyLights. Returns the next free slot.
    static S32 appendForwardLights(LLPipeline& pipeline, S32 first_slot, F32 light_scale);
};

#endif // AS_LIGHTRIGRENDERER_H
