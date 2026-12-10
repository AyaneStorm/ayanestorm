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
constexpr float CLEARANCE = 1.f;       // metres a probe keeps from solid boxes
constexpr float RISE_STEP = 0.5f;     // metres a probe moves up at a time, out of a solid box
constexpr int RISE_STEPS = 16;
constexpr float MOVE_STEP = 4.f;            // metres a probe's place must change before it moves
constexpr uint32_t WAIT_FRAMES = 90;        // without change before a capture is made again
constexpr uint32_t MAX_WAIT_FRAMES = 1800;  // stale this long, it is made again anyway
constexpr uint32_t RECOLOR_FRAMES = 300;    // between captures of surroundings changing color
constexpr uint32_t FIRST_FRAMES = 4;     // at least, from a capture to a new probe's, or between two redraws of sunlight
constexpr uint32_t AGAIN_FRAMES = 16;    // at least, from a capture to one of a probe already shown
constexpr uint32_t REFRESH_FRAMES = 32;  // without a capture, before one is made again
constexpr uint32_t REFRESH_AT_LEAST = 128; // between these at most, however much is stale
constexpr float LIGHT_TURN = 0.0175f;     // the sun or moon's move, 1 degree, that has probes' sunlight found again
constexpr float FAR_SEEN = 128.f;         // metres a capture reaches: PROBE_FAR in asrProbes.glsl
constexpr float SEEN_SIZE = 0.08f;        // radius over distance: 5 capture texels, from which a far change shows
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

// Content in this world sphere shows in a capture made there: near, or far and large.
bool showsIn(const Probe& probe, const float sphere[4])
{
    const float away = std::sqrt(distance2(probe.position, sphere));
    return away < PROBE_RADIUS + sphere[3] || (away < FAR_SEEN + sphere[3] && sphere[3] > away * SEEN_SIZE);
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
    for (int axis = 0; axis < 3; ++axis)
    {
        const float x = rows[0][axis], y = rows[1][axis], z = rows[2][axis];
        if (x * x + y * y + z * z > PROBE_CELL * PROBE_CELL)
        {
            mLarge.insert(id);
        }
    }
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
    mLarge.erase(id);
    mBoxes.erase(found);
}

// A probe already shown waits for its surroundings to stand still: captured at once, an object
// taken out and put back in within a few frames flashed on everything around (viewer, 10
// December 2026). Not for ever, as some never do.
void ProbePlacer::stale(Probe& probe)
{
    probe.captured = false;
    if (probe.shown && probe.waited < MAX_WAIT_FRAMES)
    {
        probe.wait = WAIT_FRAMES;
    }
}

void ProbePlacer::tick()
{
    for (Probe& probe : mProbes)
    {
        probe.wait -= probe.wait != 0 ? 1 : 0;
        probe.waited += probe.captured ? 0 : 1;
    }
}

// A probe stays where it stands unless a solid box now holds it, or the middle of its
// content went far: every move shows on all it lights.
void ProbePlacer::placeAgain(Probe& probe) const
{
    Probe placed = probe;
    place(placed);
    int32_t cell[3];
    cellFrom(probe.cell, cell);
    if (distance2(placed.position, probe.position) > MOVE_STEP * MOVE_STEP || insideThinBox(cell, probe.position))
    {
        probe = placed;
    }
}

void ProbePlacer::touch(const float sphere[4])
{
    for (Probe& probe : mProbes)
    {
        if (probe.used && showsIn(probe, sphere))
        {
            stale(probe);
        }
    }
}

void ProbePlacer::recolor(const float sphere[4])
{
    for (Probe& probe : mProbes)
    {
        if (probe.captured && showsIn(probe, sphere))
        {
            probe.captured = false;
            probe.wait = RECOLOR_FRAMES;
        }
    }
}

void ProbePlacer::touchAll()
{
    for (Probe& probe : mProbes)
    {
        stale(probe);
    }
}

// Inside a box thin enough to be solid, or closer than CLEARANCE to it.
bool ProbePlacer::nearThinBox(const Box& box, const float point[3])
{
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
        // The axes are at right angles: along / length is the distance along this one.
        inside = std::fabs(along) <= length2 + CLEARANCE * std::sqrt(length2);
        thin = thin || length2 * 4.f < THIN * THIN;
    }
    return inside && thin;
}

// A probe there would see little but that box. Boxes centred up to one cell away are looked
// at, and every large one.
bool ProbePlacer::insideThinBox(const int32_t cell[3], const float point[3]) const
{
    for (uint32_t id : mLarge)
    {
        if (nearThinBox(mBoxes.at(id), point))
        {
            return true;
        }
    }
    for (int32_t n = 0; n < 27; ++n)
    {
        const auto found = mCells.find(cellKey(cell[0] + n % 3 - 1, cell[1] + n / 3 % 3 - 1, cell[2] + n / 9 - 1));
        if (found == mCells.end())
        {
            continue;
        }
        for (uint32_t id : found->second.ids)
        {
            if (nearThinBox(mBoxes.at(id), point))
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
            // Only cells the grid shows, and one around it for a camera on its way there.
            const int32_t size[3] = { int32_t(PROBE_GRID_ACROSS), int32_t(PROBE_GRID_ACROSS), int32_t(PROBE_GRID_UP) };
            bool reached = true;
            float middle[3];
            for (int i = 0; i < 3; ++i)
            {
                const int32_t local = at[i] - (cellOf(camera[i]) - size[i] / 2);
                reached = reached && local >= -1 && local <= size[i];
                middle[i] = (float(at[i]) + 0.5f) * PROBE_CELL;
            }
            if (!reached)
            {
                continue;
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

uint32_t ProbePlacer::nextCapture(const float camera[3], bool again)
{
    uint32_t best = PROBE_NONE;
    float nearest = 0.f;
    for (uint32_t slot = 0; slot < mProbes.size(); ++slot)
    {
        const Probe& probe = mProbes[slot];
        const float distance = distance2(probe.position, camera);
        if (probe.used && !probe.captured && probe.wait == 0 && (again || !probe.shown) && (best == PROBE_NONE || distance < nearest))
        {
            best = slot;
            nearest = distance;
        }
    }
    if (best != PROBE_NONE)
    {
        Probe& probe = mProbes[best];
        probe.shown ? placeAgain(probe) : place(probe);
    }
    return best;
}

void ProbePlacer::captured(uint32_t slot)
{
    mProbes[slot].captured = true;
    mProbes[slot].wait = mProbes[slot].waited = 0;
    mProbes[slot].shown = true;
    mGridStale = true; // newly listed, or moved
}

ProbeFrame ProbePlacer::prepare(const float camera[3], const float sun[3], const float moon[3], uint64_t work, GpuProbes& out)
{
    ProbeFrame frame;
    tick();
    update(camera, PROBE_SLOTS);
    // Captures are made again in turn: textures and LODs arrive without touching any sphere.
    // Mostly with nothing stale, and now and then whatever is, or constant changes nearby
    // would keep far probes old for ever.
    // Captures are spaced out, as each costs several milliseconds in a full region, and its
    // shadow maps are drawn the frame after it: a texture change that made every probe stale
    // at once halved the frame rate until all were captured (viewer, 10 December 2026).
    ++mSinceRefresh;
    ++mQuietFrames;
    ++mSunFrames;
    const uint32_t drawn = mUnlit; // captured last frame
    const bool unlit = drawn != PROBE_NONE && mProbes[drawn].used && mProbes[drawn].cell == mUnlitCell;
    mUnlit = PROBE_NONE;
    const bool turn = mSinceRefresh >= REFRESH_AT_LEAST && mQuietFrames >= AGAIN_FRAMES;
    if (!unlit && !turn && mQuietFrames >= FIRST_FRAMES)
    {
        frame.capture = nextCapture(camera, mQuietFrames >= AGAIN_FRAMES);
    }
    for (uint32_t i = 0; i < PROBE_SLOTS && !unlit && frame.capture == PROBE_NONE && (turn || mQuietFrames >= REFRESH_FRAMES); ++i)
    {
        const uint32_t slot = mNextRefresh;
        mNextRefresh = (mNextRefresh + 1) % PROBE_SLOTS;
        if (mProbes[slot].used && mProbes[slot].captured)
        {
            frame.capture = slot;
            placeAgain(mProbes[slot]);
            mSinceRefresh = 0;
        }
    }
    if (turn && !unlit && frame.capture == PROBE_NONE)
    {
        mSinceRefresh = 0; // none to make again
        frame.capture = nextCapture(camera);
    }
    if (frame.capture != PROBE_NONE)
    {
        mQuietFrames = 0;
        Probe& probe = mProbes[frame.capture];
        const bool shown = probe.shown;
        captured(frame.capture);
        probe.shown = shown; // a new one shows once lit, next frame
        mUnlit = frame.capture;
        mUnlitCell = probe.cell;
        std::copy(probe.position, probe.position + 3, out.capture);
    }
    if (unlit)
    {
        frame.shadow = drawn;
        mProbes[drawn].shown = true;
        mGridStale = true;
        buildGrid(camera);
    }
    // Another probe's sunlight is found again once the sun or moon has moved, the nearest first.
    float nearest = 0.f;
    const bool resun = !unlit && frame.capture == PROBE_NONE && mSunFrames >= FIRST_FRAMES;
    for (uint32_t slot = 0; slot < PROBE_SLOTS && resun; ++slot)
    {
        const Probe& probe = mProbes[slot];
        const float distance = distance2(probe.position, camera);
        if (probe.shown && (distance2(probe.sun, sun) > LIGHT_TURN * LIGHT_TURN || distance2(probe.moon, moon) > LIGHT_TURN * LIGHT_TURN) &&
            (frame.shadow == PROBE_NONE || distance < nearest))
        {
            frame.shadow = slot;
            nearest = distance;
        }
    }
    if (frame.shadow != PROBE_NONE)
    {
        mSunFrames = 0;
        Probe& probe = mProbes[frame.shadow];
        std::copy(sun, sun + 3, probe.sun);
        std::copy(moon, moon + 3, probe.moon);
        std::copy(probe.position, probe.position + 3, out.capture);
        frame.lights[frame.lightCount++] = frame.shadow;
    }
    for (uint32_t i = 0, lit = 0; i < PROBE_SLOTS && lit < PROBE_LIGHTS; ++i)
    {
        const uint32_t slot = mNextLight;
        mNextLight = (mNextLight + 1) % PROBE_SLOTS;
        if (mProbes[slot].shown && slot != frame.shadow && slot != frame.capture) // a capture has no sunlight yet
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
    mGrid.assign(PROBE_GRID_CELLS, PROBE_NONE);
    for (uint32_t slot = 0; slot < mProbes.size(); ++slot)
    {
        const Probe& probe = mProbes[slot];
        if (!probe.shown)
        {
            continue;
        }
        int32_t cell[3];
        cellFrom(probe.cell, cell);
        uint32_t at = 0;
        bool inside = true;
        for (int i = 2; i >= 0; --i)
        {
            const int32_t local = cell[i] - cellOf(origin[i]);
            inside = inside && local >= 0 && local < int32_t(size[i]);
            at = at * size[i] + uint32_t(local);
        }
        if (inside)
        {
            mGrid[at] = slot;
        }
    }
}

} // namespace asr
