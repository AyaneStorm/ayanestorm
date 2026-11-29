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
    uint32_t peakCapacity = 0; // the room in the frame that set the most entries
    uint32_t peakFirst = 0;
    uint32_t peakSecond = 0;
    float peakFill = 0.f;      // the highest share of its room any frame used
    bool full = false;         // some frame used all its room: a refusal may have hidden more
};

struct CullListStats
{
    CullListPeak visible[SCENE_LISTS];      // early and late cluster entries
    CullListPeak shadowStatic[SCENE_LISTS]; // per pool list, against the layout's room
    CullListPeak shadowMoving[SCENE_LISTS];
    CullListPeak shadowPool;   // static and moving entries the layout placed, against the pool
    CullListPeak retest;
    CullListPeak groups;
    CullListPeak shadowGroups;
    CullListPeak selection;
    uint32_t shadowLeftOut[2] = {}; // frames whose layout left a wanted view out: static, moving
};

// The reach passes' bound on a completed frame's shadow entries, every wanted view: static
// (0 between updates) or moving. What SceneStore::noteShadowDemand() sizes the pool from.
uint64_t shadowNeed(const GpuSceneCounts& counts, uint32_t moving);

// Counts and capacities must come from the same completed frame slot.
void recordCullListStats(CullListStats& stats, const GpuSceneCounts& counts, const GpuSceneView& view);
std::string formatCullListBuckets(const CullListPeak (&buckets)[SCENE_LISTS]);
std::string formatCullListPeak(const CullListPeak& peak);

} // namespace asr
