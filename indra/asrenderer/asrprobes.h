/**
 * asrprobes.h
 * Where the reflection probes stand, which need capturing, and the grid the shaders find
 * them through. CPU only, owned by SceneStore; design: doc/ayanestorm-new-renderer-probes.md.
 *
 * The world is cut into 16 m cells. The cells holding static content nearest the camera have
 * a probe each, in a slot that stays its own while the cell is near.
 * @author chanayane@firestorm
 */
#pragma once

#include <cstdint>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace asr
{

constexpr uint32_t MAX_PROBES = 255;       // a grid entry's byte, 255 being none
constexpr float PROBE_CELL = 16.f;         // metres
constexpr float PROBE_RADIUS = 16.f;       // metres a probe lights around it
constexpr uint32_t PROBE_GRID_ACROSS = 16; // cells along x and y
constexpr uint32_t PROBE_GRID_UP = 8;      // along z
constexpr uint32_t PROBE_GRID_CELLS = PROBE_GRID_ACROSS * PROBE_GRID_ACROSS * PROBE_GRID_UP;
constexpr uint32_t PROBE_NONE = 0xFF;
constexpr float PROBE_SPHERE = 1.f; // a manual probe's shape in GpuProbes::volumes; 0 is no manual probe
constexpr float PROBE_BOX = 2.f;

// The GPU side, as asrProbes.glsl.
constexpr uint32_t PROBE_SLOTS = 64;
constexpr uint32_t PROBE_FACE = 64;       // texels across a captured cube face
constexpr uint32_t PROBE_PLANES = 3;      // color, normal, distance: 4 bytes a texel each
constexpr uint32_t PROBE_LIST = 131072;   // clusters a capture can draw, 8 bytes each
constexpr uint32_t PROBE_LEVELS = 5;
constexpr uint32_t PROBE_LEVEL0 = 128;    // texels across the sharpest reflections
constexpr uint32_t PROBE_ATLAS_WIDTH = 8 * 192;
constexpr uint32_t PROBE_ATLAS_HEIGHT = PROBE_SLOTS / 8 * 128;
constexpr uint32_t PROBE_LIGHTS = 4;      // probes lit again each frame, at most, besides the one captured
constexpr uint64_t PROBE_HARMONICS = 16;  // byte offsets in the work buffer: the draw's arguments come first
constexpr uint32_t PROBE_DEPTH = 16;      // texels across a probe's blurred distances, 8 bytes each
constexpr uint64_t PROBE_LIST_OFFSET = PROBE_HARMONICS + uint64_t(PROBE_SLOTS) * (9 * 8 + PROBE_DEPTH * PROBE_DEPTH * 8);
constexpr uint64_t PROBE_SURFACES = PROBE_LIST_OFFSET + uint64_t(PROBE_LIST) * 8;
constexpr uint64_t PROBE_PLANE_BYTES = 6 * uint64_t(PROBE_FACE) * PROBE_FACE * 4;
constexpr uint32_t PROBE_SHADOW_MAPS = 2;   // the sun's and the moon's, one pair for all probes
constexpr uint32_t PROBE_SHADOW_SIZE = 384; // texels across, 4 bytes each
constexpr uint32_t PROBE_CULL_SHADOWS = 1;  // the cull's and draw's push.phase for them; 0 is the capture
constexpr uint32_t PROBE_CULL_PLANAR = 2;   // and for the water's planar reflection (asrProbes.glsl)
constexpr uint32_t WATER_PHASE_REFLECTION = 0x100; // asrWater.glsl's push.phase lighting it
constexpr uint64_t PROBE_SHADOW_BYTES = uint64_t(PROBE_SHADOW_SIZE) * PROBE_SHADOW_SIZE * 4;
constexpr uint64_t PROBE_SHADOWS = PROBE_SURFACES + PROBE_SLOTS * PROBE_PLANES * PROBE_PLANE_BYTES;
constexpr uint64_t PROBE_WORK_BYTES = PROBE_SHADOWS + PROBE_SHADOW_MAPS * PROBE_SHADOW_BYTES;
inline uint64_t probePlaneOffset(uint32_t slot, uint32_t plane)
{
    return PROBE_SURFACES + (uint64_t(slot) * PROBE_PLANES + plane) * PROBE_PLANE_BYTES;
}

// What the shaders find the probes through, written each frame: ProbesRef.
struct GpuProbes
{
    float gridOrigin[4]; // [3]: the water's planar reflection's plane height
    float capture[4]; // where the probe being captured stands
    uint64_t work;    // the work buffer: draw arguments, harmonics, cluster list, captured surfaces
    uint64_t planar;  // the water's planar reflection this frame (asrProbes.glsl's PlanarRef), 0 without one
    float positions[PROBE_SLOTS][4];
    float volumes[PROBE_SLOTS][4][4];       // manual probes: three rows taking the world to the unit cube or sphere, then PROBE_SPHERE or PROBE_BOX, its ambient's scale, its radius
    uint32_t manual[PROBE_GRID_CELLS][2];   // a bit per slot whose manual probe reaches the cell
    uint32_t grid[PROBE_GRID_CELLS];
};
static_assert(sizeof(GpuProbes) == 48 + PROBE_SLOTS * 80 + PROBE_GRID_CELLS * 12, "shaders read this layout");

// A manual probe: an object made one. Everything in its volume takes its light.
struct ProbeVolume
{
    uint32_t id = 0;
    bool box = false;     // else a sphere, its radius the first axis's length
    float rows[3][4] = {}; // the unit cube [-1, 1] to its box in the world
    float ambiance = 0.f; // above 1 its ambient light is that much brighter
    float nearClip = 0.f; // metres from its middle nothing is captured in
};

// What a frame does to the probes.
struct ProbeFrame
{
    uint32_t capture = PROBE_NONE;
    uint32_t shadow = PROBE_NONE; // the one whose sunlight is found: last frame's capture, or one the sun moved for
    uint32_t lights[PROBE_LIGHTS + 1] = {}; // that one first
    uint32_t lightCount = 0;
};

struct Probe
{
    bool used = false;
    bool captured = false; // its capture exists and shows the content as it is
    bool shown = false;    // a capture exists, maybe an old one: the grid lists it
    float position[3] = {};
    float nearClip = 0.f; // ProbeVolume's, as captured
    uint32_t wait = 0;  // frames until a stale capture is made again: its surroundings may still be changing
    uint32_t waited = 0; // frames it has been stale
    int64_t cell = 0; // negative: a manual probe's, -1 - its id
    float sun[3] = {}; // where they stood when its sunlight was last found
    float moon[3] = {};
};

class ProbePlacer
{
public:
    // A static instance: its rows take the unit cube [-1, 1] to its box in the world.
    void set(uint32_t id, const float rows[3][4]);
    void remove(uint32_t id);
    // Static content changed inside this world sphere: probes lighting any of it are stale.
    void touch(const float sphere[4]);
    // Static content there changed color only: as touch(), at a slower pace that repeated
    // changes (an animated texture) do not put off.
    void recolor(const float sphere[4]);
    void touchAll();

    // Every manual probe there is. They take slots before the cells do.
    void setVolumes(const std::vector<ProbeVolume>& volumes);
    // How many probes to have at most, and whether cells have any (else manual ones only).
    void setLimits(uint32_t count, bool automatic);

    // Gives the cells nearest the camera their slots. Cheap when nothing changed.
    void update(const float camera[3], uint32_t probeCount);
    // A frame passes, for the probes waiting to be captured again.
    void tick();
    // The probe to capture nearest the camera, PROBE_NONE without one. It may be placed again:
    // read its position after this call. Without `again`, only one never captured yet.
    uint32_t nextCapture(const float camera[3], bool again = true);
    void captured(uint32_t slot);
    // A frame's work: updates, picks what to capture and light, and fills what shaders read.
    ProbeFrame prepare(const float camera[3], const float sun[3], const float moon[3], uint64_t work, GpuProbes& out);

    const std::vector<Probe>& probes() const { return mProbes; }
    // Each cell's slot, PROBE_NONE without one; x varies fastest. Shaders blend four of the eight
    // cells around a point. The first cell starts at gridOrigin(), in metres.
    const std::vector<uint32_t>& grid() const { return mGrid; }
    // Each cell's manual probes, a bit per slot.
    const std::vector<uint64_t>& manualGrid() const { return mManualGrid; }
    const float* gridOrigin() const { return mGridOrigin; }
    uint32_t gridVersion() const { return mGridVersion; } // changes when grid() does

private:
    struct Box
    {
        int64_t cell;
        uint32_t at; // its place in that cell's list
        float rows[3][4];
    };
    struct Cell
    {
        std::vector<uint32_t> ids;
        double sum[3] = {}; // of their centres
    };

    void place(Probe& probe) const;
    void placeAgain(Probe& probe) const;
    static void stale(Probe& probe);
    static bool nearThinBox(const Box& box, const float point[3]);
    bool insideThinBox(const int32_t cell[3], const float point[3]) const;
    void buildGrid(const float camera[3]);
    const ProbeVolume* volumeOf(const Probe& probe) const; // null for an automatic one

    std::unordered_map<int64_t, ProbeVolume> mVolumes; // by Probe::cell
    std::vector<uint64_t> mManualGrid;
    uint32_t mLimit = PROBE_SLOTS;
    bool mAutomatic = true;
    std::unordered_map<uint32_t, Box> mBoxes;
    std::unordered_map<int64_t, Cell> mCells;
    std::unordered_set<uint32_t> mLarge; // boxes reaching past the cells next to theirs: streets, floors
    std::vector<Probe> mProbes;
    std::vector<uint32_t> mGrid;
    float mGridOrigin[3] = {};
    uint32_t mGridVersion = 0;
    float mRankedFrom[3] = {}; // the camera when slots were last given
    bool mCellsChanged = true;
    bool mGridStale = true;
    uint32_t mNextLight = 0;   // the slot the next frame's lighting starts looking from
    uint32_t mNextRefresh = 0; // the same for captures made again
    uint32_t mQuietFrames = 0; // since the last capture
    uint32_t mSunFrames = 0;   // since a probe's shadow maps were drawn
    uint32_t mUnlit = PROBE_NONE; // the slot captured last frame, whose sunlight is next, and its cell
    int64_t mUnlitCell = 0;
    uint32_t mSinceRefresh = 0; // since a capture was made again in turn
};

} // namespace asr
