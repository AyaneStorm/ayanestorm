/**
 * Cull-list occupancy from completed scene readbacks.
 * @author chanayane@firestorm
 */
#pragma once

#include "asrscene.h"

#include <string>

namespace asr
{

struct CullListPeak
{
    uint32_t capacity = 0;     // the most recent completed frame's room
    uint32_t peakCapacity = 0; // the room in the frame that set the peak
    uint32_t peakFirst = 0;
    uint32_t peakSecond = 0;
};

struct CullListStats
{
    CullListPeak visible[SCENE_LISTS]; // early and late cluster entries
    CullListPeak shadow[SCENE_LISTS];  // static and moving cascade entries
    CullListPeak retest;
    CullListPeak groups;
    CullListPeak shadowGroups;
    CullListPeak selection;
};

// Counts and capacities must come from the same completed frame slot.
void recordCullListStats(CullListStats& stats, const GpuSceneCounts& counts, const GpuSceneView& view);
std::string formatCullListBuckets(const CullListPeak (&buckets)[SCENE_LISTS]);
std::string formatCullListPeak(const CullListPeak& peak);

} // namespace asr
