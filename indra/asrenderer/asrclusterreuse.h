/**
 * @file asrclusterreuse.h
 * Vertex reuse inside clusters, counted over every geometry built (asrscene.cpp), to size a
 * mesh-shader cluster format from real content.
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
 * $/LicenseInfo$
 */
#pragma once

#include <cstdint>

namespace asr
{

struct ClusterReuse
{
    uint64_t corners;      // triangle corners in all clusters built
    uint64_t vertices;     // unique vertices, summed per cluster
    uint64_t clusters;
    uint32_t mostVertices; // the most unique vertices in one cluster
};

ClusterReuse clusterReuse();

} // namespace asr
