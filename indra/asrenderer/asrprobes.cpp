/**
 * asrprobes.cpp
 * See asrprobes.h.
 * @author chanayane@firestorm
 */
#include "asrprobes.h"

#include <algorithm>
#include <cmath>
#include <utility>

namespace asr
{

namespace
{

constexpr float RANK_STEP = 4.f;       // metres the camera moves before slots are given again
constexpr float KEEP_BIAS = 0.8f;      // a cell with a probe counts as this much nearer: no swapping at the edge
constexpr float THIN = 1.f;            // metres: a box thinner than this is solid, larger ones may be hollow
constexpr float RISE_STEP = 0.5f;      // metres a probe moves up at a time, out of a solid box
constexpr int RISE_STEPS = 16;
constexpr uint32_t REFRESH_FRAMES = 15; // frames without a capture before one is made again
constexpr int32_t CELL_BIAS = 1 << 20; // makes cell coordinates positive in their 21 bits

int32_t cellOf(float metres)
{
    return int32_t(std::floor(metres / PROBE_CELL));
}

int64_t cellKey(int32_t x, int32_t y, int32_t z)
{
    return int64_t(x + CELL_BIAS) | int64_t(y + CELL_BIAS) << 21 | int64_t(z + CELL_BIAS) << 42;
}

void cellFrom(int64_t key, int32_t out[3])
{
    for (int i = 0; i < 3; ++i)
    {
        out[i] = int32_t((key >> (21 * i)) & 0x1FFFFF) - CELL_BIAS;
    }
}

float distance2(const float a[3], const float b[3])
{
    const float x = a[0] - b[0], y = a[1] - b[1], z = a[2] - b[2];
    return x * x + y * y + z * z;
}

} // namespace

void ProbePlacer::set(uint32_t id, const float rows[3][4])
{
    const auto known = mBoxes.find(id);
    if (known != mBoxes.end() && std::equal(&rows[0][0], &rows[0][0] + 12, &known->second.rows[0][0]))
    {
        return;
    }
    remove(id);
    for (int row = 0; row < 3; ++row)
    {
        if (!(std::fabs(rows[row][3]) < PROBE_CELL * (CELL_BIAS - 1))) // also refuses NaN
        {
            return;
        }
    }
    Box box;
    box.cell = cellKey(cellOf(rows[0][3]), cellOf(rows[1][3]), cellOf(rows[2][3]));
    Cell& cell = mCells[box.cell];
    mCellsChanged = mCellsChanged || cell.ids.empty();
    box.at = uint32_t(cell.ids.size());
    cell.ids.push_back(id);
    for (int row = 0; row < 3; ++row)
    {
        std::copy(rows[row], rows[row] + 4, box.rows[row]);
        cell.sum[row] += rows[row][3];
    }
    mBoxes[id] = box;
}

void ProbePlacer::remove(uint32_t id)
{
    const auto found = mBoxes.find(id);
    if (found == mBoxes.end())
    {
        return;
    }
    const Box& box = found->second;
    const auto at = mCells.find(box.cell);
    Cell& cell = at->second;
    const uint32_t last = cell.ids.back();
    cell.ids[box.at] = last;
    mBoxes[last].at = box.at;
    cell.ids.pop_back();
    for (int row = 0; row < 3; ++row)
    {
        cell.sum[row] -= box.rows[row][3];
    }
    if (cell.ids.empty())
    {
        mCells.erase(at);
        mCellsChanged = true;
    }
    mBoxes.erase(found);
}

void ProbePlacer::touch(const float sphere[4])
{
    const float reach = PROBE_RADIUS + sphere[3];
    for (Probe& probe : mProbes)
    {
        if (probe.used && distance2(probe.position, sphere) < reach * reach)
        {
            probe.captured = false;
        }
    }
}

void ProbePlacer::touchAll()
{
    for (Probe& probe : mProbes)
    {
        probe.captured = false;
    }
}

// Inside a static box thin enough to be solid: a probe there would see nothing but it.
// Boxes centred up to one cell away are looked at: a thin box reaching further is missed.
bool ProbePlacer::insideThinBox(const int32_t cell[3], const float point[3]) const
{
    for (int32_t n = 0; n < 27; ++n)
    {
        const auto found = mCells.find(cellKey(cell[0] + n % 3 - 1, cell[1] + n / 3 % 3 - 1, cell[2] + n / 9 - 1));
        if (found == mCells.end())
        {
            continue;
        }
        for (uint32_t id : found->second.ids)
        {
            const Box& box = mBoxes.at(id);
            bool inside = true;
            bool thin = false;
            for (int axis = 0; axis < 3 && inside; ++axis)
            {
                float length2 = 0.f;
                float along = 0.f;
                for (int row = 0; row < 3; ++row)
                {
                    length2 += box.rows[row][axis] * box.rows[row][axis];
                    along += box.rows[row][axis] * (point[row] - box.rows[row][3]);
                }
                inside = std::fabs(along) <= length2; // the axes are at right angles: along / length2 is within [-1, 1]
                thin = thin || length2 * 4.f < THIN * THIN;
            }
            if (inside && thin)
            {
                return true;
            }
        }
    }
    return false;
}

// The middle of the cell's content, moved up out of solid boxes.
void ProbePlacer::place(Probe& probe) const
{
    const auto found = mCells.find(probe.cell);
    if (found == mCells.end())
    {
        return;
    }
    int32_t cell[3];
    cellFrom(probe.cell, cell);
    for (int row = 0; row < 3; ++row)
    {
        // Sums drift as content comes and goes: the middle stays in its cell.
        const float low = float(cell[row]) * PROBE_CELL;
        probe.position[row] = std::clamp(float(found->second.sum[row] / double(found->second.ids.size())), low, low + PROBE_CELL);
    }
    const float start = probe.position[2];
    for (int step = 0; insideThinBox(cell, probe.position); ++step)
    {
        if (step == RISE_STEPS)
        {
            probe.position[2] = start; // solid all the way: no better place
            return;
        }
        probe.position[2] += RISE_STEP;
    }
}

void ProbePlacer::update(const float camera[3], uint32_t probeCount)
{
    probeCount = std::min(probeCount, MAX_PROBES);
    const bool resized = mProbes.size() != probeCount;
    if (resized || mCellsChanged || distance2(camera, mRankedFrom) > RANK_STEP * RANK_STEP)
    {
        mProbes.resize(probeCount);
        std::copy(camera, camera + 3, mRankedFrom);
        mCellsChanged = false;

        std::unordered_map<int64_t, uint32_t> slots;
        for (uint32_t slot = 0; slot < probeCount; ++slot)
        {
            if (mProbes[slot].used)
            {
                slots[mProbes[slot].cell] = slot;
            }
        }
        std::vector<std::pair<float, int64_t>> near; // squared distance, cell
        near.reserve(mCells.size());
        for (const auto& [key, cell] : mCells)
        {
            int32_t at[3];
            cellFrom(key, at);
            float middle[3];
            for (int i = 0; i < 3; ++i)
            {
                middle[i] = (float(at[i]) + 0.5f) * PROBE_CELL;
            }
            near.emplace_back(distance2(middle, camera) * (slots.count(key) ? KEEP_BIAS * KEEP_BIAS : 1.f), key);
        }
        const size_t kept = std::min(near.size(), size_t(probeCount));
        if (kept < near.size())
        {
            std::nth_element(near.begin(), near.begin() + kept, near.end());
        }
        std::vector<int64_t> arrived;
        std::vector<bool> stays(probeCount, false);
        for (size_t i = 0; i < kept; ++i)
        {
            const auto found = slots.find(near[i].second);
            if (found != slots.end())
            {
                stays[found->second] = true;
            }
            else
            {
                arrived.push_back(near[i].second);
            }
        }
        for (uint32_t slot = 0; slot < probeCount; ++slot)
        {
            Probe& probe = mProbes[slot];
            if (stays[slot])
            {
                continue;
            }
            mGridStale = mGridStale || probe.shown;
            probe = Probe();
            if (!arrived.empty())
            {
                probe.used = true;
                probe.cell = arrived.back();
                arrived.pop_back();
                place(probe);
            }
        }
        mGridStale = mGridStale || resized;
    }
    buildGrid(camera);
}

uint32_t ProbePlacer::nextCapture(const float camera[3])
{
    uint32_t best = PROBE_NONE;
    float nearest = 0.f;
    for (uint32_t slot = 0; slot < mProbes.size(); ++slot)
    {
        const Probe& probe = mProbes[slot];
        const float distance = distance2(probe.position, camera);
        if (probe.used && !probe.captured && (best == PROBE_NONE || distance < nearest))
        {
            best = slot;
            nearest = distance;
        }
    }
    if (best != PROBE_NONE)
    {
        place(mProbes[best]);
    }
    return best;
}

void ProbePlacer::captured(uint32_t slot)
{
    mProbes[slot].captured = true;
    mProbes[slot].shown = true;
    mGridStale = true; // newly listed, or moved
}

ProbeFrame ProbePlacer::prepare(const float camera[3], uint64_t work, GpuProbes& out)
{
    ProbeFrame frame;
    update(camera, PROBE_SLOTS);
    frame.capture = nextCapture(camera);
    // With nothing stale, captures are made again in turn: textures and LODs arrive without
    // touching any sphere.
    for (uint32_t i = 0; i < PROBE_SLOTS && frame.capture == PROBE_NONE && mQuietFrames >= REFRESH_FRAMES; ++i)
    {
        const uint32_t slot = mNextRefresh;
        mNextRefresh = (mNextRefresh + 1) % PROBE_SLOTS;
        if (mProbes[slot].used)
        {
            frame.capture = slot;
            place(mProbes[slot]);
        }
    }
    ++mQuietFrames;
    if (frame.capture != PROBE_NONE)
    {
        mQuietFrames = 0;
        captured(frame.capture);
        buildGrid(camera);
        frame.lights[frame.lightCount++] = frame.capture;
        std::copy(mProbes[frame.capture].position, mProbes[frame.capture].position + 3, out.capture);
    }
    for (uint32_t i = 0, lit = 0; i < PROBE_SLOTS && lit < PROBE_LIGHTS; ++i)
    {
        const uint32_t slot = mNextLight;
        mNextLight = (mNextLight + 1) % PROBE_SLOTS;
        if (mProbes[slot].shown && slot != frame.capture)
        {
            frame.lights[frame.lightCount++] = slot;
            ++lit;
        }
    }
    std::copy(mGridOrigin, mGridOrigin + 3, out.gridOrigin);
    out.work = work;
    for (uint32_t slot = 0; slot < PROBE_SLOTS; ++slot)
    {
        std::copy(mProbes[slot].position, mProbes[slot].position + 3, out.positions[slot]);
    }
    std::copy(mGrid.begin(), mGrid.end(), out.grid);
    return frame;
}

void ProbePlacer::buildGrid(const float camera[3])
{
    const uint32_t size[3] = { PROBE_GRID_ACROSS, PROBE_GRID_ACROSS, PROBE_GRID_UP };
    float origin[3];
    for (int i = 0; i < 3; ++i)
    {
        origin[i] = float(cellOf(camera[i]) - int32_t(size[i] / 2)) * PROBE_CELL;
        mGridStale = mGridStale || origin[i] != mGridOrigin[i];
    }
    if (!mGridStale)
    {
        return;
    }
    mGridStale = false;
    ++mGridVersion;
    std::copy(origin, origin + 3, mGridOrigin);
    mGrid.assign(PROBE_GRID_CELLS, 0xFFFFFFFFu);
    std::vector<float> distances(PROBE_GRID_CELLS * 4, 0.f);
    for (uint32_t slot = 0; slot < mProbes.size(); ++slot)
    {
        const Probe& probe = mProbes[slot];
        if (!probe.shown)
        {
            continue;
        }
        int32_t low[3], high[3];
        for (int i = 0; i < 3; ++i)
        {
            low[i] = std::max(cellOf(probe.position[i] - PROBE_RADIUS - origin[i]), 0);
            high[i] = std::min(cellOf(probe.position[i] + PROBE_RADIUS - origin[i]), int32_t(size[i]) - 1);
        }
        for (int32_t z = low[2]; z <= high[2]; ++z)
        for (int32_t y = low[1]; y <= high[1]; ++y)
        for (int32_t x = low[0]; x <= high[0]; ++x)
        {
            const float middle[3] = { origin[0] + (float(x) + 0.5f) * PROBE_CELL, origin[1] + (float(y) + 0.5f) * PROBE_CELL,
                                      origin[2] + (float(z) + 0.5f) * PROBE_CELL };
            float distance = distance2(probe.position, middle);
            uint32_t entry = slot;
            const uint32_t at = (uint32_t(z) * size[1] + uint32_t(y)) * size[0] + uint32_t(x);
            // Insertion into the cell's four, nearest first.
            for (uint32_t i = 0; i < 4; ++i)
            {
                const uint32_t shift = i * 8;
                const uint32_t there = (mGrid[at] >> shift) & 0xFF;
                if (there == PROBE_NONE || distance < distances[at * 4 + i])
                {
                    mGrid[at] = (mGrid[at] & ~(0xFFu << shift)) | entry << shift;
                    std::swap(distance, distances[at * 4 + i]);
                    entry = there;
                    if (there == PROBE_NONE)
                    {
                        break;
                    }
                }
            }
        }
    }
}

} // namespace asr
