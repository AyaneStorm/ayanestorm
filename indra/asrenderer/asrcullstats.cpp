/**
 * Cull-list occupancy from completed scene readbacks.
 * @author chanayane@firestorm
 */
#include "asrcullstats.h"

#include <sstream>

namespace asr
{
namespace
{

void record(CullListPeak& peak, uint32_t capacity, uint32_t first, uint32_t second = 0)
{
    peak.capacity = capacity;
    const uint32_t used = first + second;
    const uint32_t high = peak.peakFirst + peak.peakSecond;
    // Use the tighter frame when the same number of entries fits in two different capacities.
    if (used > high || (used == high && (peak.peakCapacity == 0 || capacity < peak.peakCapacity)))
    {
        peak.peakFirst = first;
        peak.peakSecond = second;
        peak.peakCapacity = capacity;
    }
}

} // namespace

void recordCullListStats(CullListStats& stats, const GpuSceneCounts& counts, const GpuSceneView& view)
{
    for (uint32_t list = 0; list < SCENE_LISTS; ++list)
    {
        const bool last = list + 1 == SCENE_LISTS;
        const uint32_t visibleEnd = last ? view.visibleEnd : view.listBase[list + 1];
        const uint32_t shadowEnd = last ? view.shadowListEnd : view.shadowListBase[list + 1];
        record(stats.visible[list], visibleEnd - view.listBase[list], counts.early[list].instanceCount, counts.late[list].instanceCount);
        record(stats.shadow[list], shadowEnd - view.shadowListBase[list], counts.shadow[list].instanceCount, counts.shadowMoving[list].instanceCount);
    }
    record(stats.retest, view.visibleEnd + view.groupEnd + view.instanceEnd, counts.retest.entries);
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
    return text;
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
