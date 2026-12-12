/**
 * Cull-list occupancy from completed scene readbacks.
 * @author chanayane@firestorm
 */
#include "asrcullstats.h"

#include <algorithm>
#include <cstdio>
#include <sstream>

namespace asr
{

namespace
{

// `aliased`: both parts take the same room at different times (the shadow pool), so the
// larger one is what fills it.
void record(CullListPeak& peak, uint32_t capacity, uint32_t first, uint32_t second = 0, bool aliased = false)
{
    peak.capacity = capacity;
    const uint32_t used = aliased ? std::max(first, second) : first + second;
    const uint32_t high = aliased ? std::max(peak.peakFirst, peak.peakSecond) : peak.peakFirst + peak.peakSecond;
    // Use the tighter frame when the same number of entries fits in two different capacities.
    if (used > high || (used == high && (peak.peakCapacity == 0 || capacity < peak.peakCapacity)))
    {
        peak.peakFirst = first;
        peak.peakSecond = second;
        peak.peakCapacity = capacity;
    }
    if (capacity != 0)
    {
        peak.peakFill = std::max(peak.peakFill, float(used) / float(capacity));
        peak.full = peak.full || used >= capacity;
    }
}

uint32_t demandOf(const GpuSceneCounts& counts, uint32_t side, uint32_t views, uint32_t list)
{
    uint32_t total = 0;
    for (uint32_t view = 0; view < MAX_SHADOW_VIEWS; ++view) // the cascades and the local maps
    {
        total += (views & (1u << view)) != 0 ? counts.shadowDemand[side][view][list] : 0;
    }
    return total;
}

} // namespace

uint64_t shadowNeed(const GpuSceneCounts& counts, uint32_t moving)
{
    uint64_t total = 0;
    for (uint32_t list = 0; list < SCENE_LISTS; ++list)
    {
        total += demandOf(counts, moving, 0xFFFFFFFFu, list); // every view: cascades and local maps
    }
    return total;
}

void recordCullListStats(CullListStats& stats, const GpuSceneCounts& counts, const GpuSceneView& view)
{
    for (uint32_t list = 0; list < SCENE_LISTS; ++list)
    {
        const bool last = list + 1 == SCENE_LISTS;
        const uint32_t visibleEnd = last ? view.visibleEnd : view.listBase[list + 1];
        record(stats.visible[list], visibleEnd - view.listBase[list], counts.early[list].instanceCount, counts.late[list].instanceCount);
        // The layout's room for a list: its bound over the views it placed (layoutShadows()).
        if (view.shadowUpdate != 0)
        {
            record(stats.shadowStatic[list], demandOf(counts, 0, counts.shadowDrawn[0], list), counts.shadow[list].instanceCount);
        }
        record(stats.shadowMoving[list], demandOf(counts, 1, counts.shadowDrawn[1], list), counts.shadowMoving[list].instanceCount);
    }
    record(stats.shadowPool, view.shadowListEnd, view.shadowUpdate != 0 ? counts.shadowPlaced[0] : 0, counts.shadowPlaced[1], true);
    for (uint32_t side = 0; side < 2; ++side)
    {
        stats.shadowLeftOut[side] += (counts.shadowWanted[side] & ~counts.shadowDrawn[side]) != 0 && (side == 1 || view.shadowUpdate != 0) ? 1 : 0;
    }
    record(stats.retest, view.retestEnd, counts.retest.entries);
    record(stats.groups, view.groupEnd, counts.groups[0].entries, counts.groups[1].entries);
    record(stats.shadowGroups, view.shadowGroupEnd, counts.shadowGroups.entries, counts.shadowMovingGroups.entries);
    record(stats.selection, view.selectionEnd, counts.selection.instanceCount);
}

std::string formatCullListPeak(const CullListPeak& peak)
{
    std::string text = std::to_string(peak.peakFirst) + "+" + std::to_string(peak.peakSecond) + "/" + std::to_string(peak.peakCapacity);
    if (peak.capacity != peak.peakCapacity)
    {
        text += " (now " + std::to_string(peak.capacity) + ")";
    }
    char fill[32];
    std::snprintf(fill, sizeof(fill), " max %.0f%%%s", peak.peakFill * 100.f, peak.full ? " reached room" : "");
    return text + fill;
}

std::string formatCullListBuckets(const CullListPeak (&buckets)[SCENE_LISTS])
{
    uint64_t total = 0;
    std::ostringstream used;
    for (uint32_t list = 0; list < SCENE_LISTS; ++list)
    {
        const CullListPeak& peak = buckets[list];
        total += peak.capacity;
        if (peak.capacity != 0 || peak.peakFirst != 0 || peak.peakSecond != 0)
        {
            used << ", " << list << " " << formatCullListPeak(peak);
        }
    }
    return std::to_string(total) + " slots" + used.str();
}

} // namespace asr
