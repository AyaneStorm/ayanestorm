/**
 * asrlights.h
 * Local lights: point lights and projectors, as the viewer gives them each frame, chosen,
 * sorted along the view and binned for the shaders (asrLights.glsl). Design:
 * doc/ayanestorm-new-renderer-local-lights.md.
 *
 * The shaders find a pixel's lights through two masks: a bit per light for each screen tile
 * (LIGHT_TILE pixels, made on the GPU by the light tiles pass), and for each depth bin the
 * range of lights reaching it (made here, the lights being sorted along the view). A pixel's
 * cell is its tile and its bin, the grid volumetric lighting reads too.
 * @author chanayane@firestorm
 */
#pragma once

#include <cstdint>
#include <vector>

namespace asr
{

struct SceneCamera3D;

constexpr uint32_t LIGHT_MAX = 1024;          // lights the shaders see in a frame, at most
constexpr uint32_t LIGHT_WORDS = LIGHT_MAX / 32; // a tile's mask
constexpr uint32_t LIGHT_TILE = 32;           // pixels across a screen tile
constexpr uint32_t LIGHT_BINS = 64;           // depth bins along the view
constexpr float LIGHT_BIN_NEAR = 0.25f;       // metres: the first bin ends here
constexpr float LIGHT_BINS_PER_OCTAVE = 5.f;  // bins per doubling of the distance
constexpr uint32_t LIGHT_EYES = 4;            // My Lights' eye spheres

// LightDesc::flags and GpuLight::flags.
constexpr uint32_t LIGHT_PROJECTOR = 1u;  // else a point light
constexpr uint32_t LIGHT_MINE = 2u;       // My Lights: chosen first, never dropped for world lights
constexpr uint32_t LIGHT_NO_EYE_SPEC = 4u; // its highlight is masked out in the eye spheres

// A light as the viewer gives it, in OpenGL's terms (LLVOVolume's light parameters).
struct LightDesc
{
    uint64_t id = 0;         // stable across frames (the object), 0 if none: keeps its shadow map
    float position[3] = {};  // the object's centre
    float radius = 0.f;      // the light's radius; its reach is OpenGL's 1.5 times that
    float color[3] = {};     // linear colour times intensity (getLightLinearColor())
    float falloff = 0.f;     // getLightFalloff(), before OpenGL's DEFERRED_LIGHT_FALLOFF
    uint32_t flags = 0;
    // Projectors (setupSpotLight()): the object's rotation as its axes, its scale, and
    // getSpotLightParams(); texture is the image's texture bits, 0 for white.
    float axisX[3] = {};
    float axisY[3] = {};
    float axisZ[3] = {};
    float scale[3] = {};
    float fov = 0.f;         // radians
    float focus = 0.f;
    float ambiance = 0.f;
    uint32_t texture = 0;
};

// Everything lit this frame: the viewer's whole list, replaced each time it is set.
struct LightSet
{
    std::vector<LightDesc> lights;
    float eyes[LIGHT_EYES][4] = {}; // My Lights' eye spheres: centre and radius
    uint32_t eyeCount = 0;
    float scale = 1.f;              // OpenGL's light_scale, 1 outside probe captures
};

// One light as the shaders read it: asrLights.glsl's Light.
struct GpuLight
{
    float position[4]; // centre, reach (radius times 1.5)
    float color[4];    // linear, falloff (times DEFERRED_LIGHT_FALLOFF)
    float origin[4];   // projector: the frustum's apex, ambiance
    float forward[4];  // projector: where it shines, focus
    float up[4];       // projector: near clip
    float frustum[4];  // projector: tan(fov / 2), aspect, range (far - near), 0
    uint32_t texture;
    uint32_t flags;
    uint32_t shadowView;  // its local shadow map's view (SHADOW_CASCADES on), 0 for none
    uint32_t shadowPlace; // lightShadowPlace(): the map's square in the local layers, and a reset bit
};
static_assert(sizeof(GpuLight) == 112, "shaders read this layout");

// GpuLight::shadowPlace: corner and size in cells (SHADOW_LOCAL_CELLS across a layer), the
// local layer, and LIGHT_SHADOW_RESET when the map must be drawn whole this frame (new, moved
// or resized). asrShadowFitC.glsl reads it back.
constexpr uint32_t LIGHT_SHADOW_RESET = 1u << 31;
inline uint32_t lightShadowPlace(uint32_t cellX, uint32_t cellY, uint32_t cells, uint32_t layer, bool reset)
{
    return cellX | (cellY << 4) | (cells << 8) | (layer << 12) | (reset ? LIGHT_SHADOW_RESET : 0u);
}

// What the shaders find the lights through, written each frame: LightsRef.
struct GpuLights
{
    uint32_t count;
    uint32_t tilesX;
    uint32_t tilesY;
    uint32_t eyeCount;
    uint64_t masks;    // tilesX * tilesY * LIGHT_WORDS words, made by the light tiles pass
    uint32_t shadowCount; // local shadow maps: lights with a shadowView
    uint32_t pad;
    float eyes[LIGHT_EYES][4];
    uint32_t bins[LIGHT_BINS]; // first light reaching the bin, and one past its last, 16 bits each
    GpuLight lights[LIGHT_MAX];
};

inline uint32_t lightTilesAcross(uint32_t pixels)
{
    return (pixels + LIGHT_TILE - 1) / LIGHT_TILE;
}

// The local shadow atlas's squares, kept from frame to frame so a light that stays put keeps
// its cached map (batch B, doc/ayanestorm-new-renderer-local-lights.md). A device owns one.
struct LightShadowAtlas
{
    struct Slot
    {
        uint64_t key = 0;       // LightDesc::id, or its pose when it has none
        uint32_t cellX = 0;
        uint32_t cellY = 0;
        uint32_t cells = 0;     // 1, 2 or 4
        uint32_t layer = 0;     // local layer
        uint32_t view = 0;      // last frame's shadow view
        float pose[16] = {};    // the GpuLight values its map was drawn for
        bool seen = false;
    };
    std::vector<Slot> slots;
    uint32_t layerSize = 0;     // the cascades' size: squares follow it
};

// The frame's lights for one view: My Lights first, then world lights by how much of the
// view they can light, at most `limit` (RenderLocalLightCount) and LIGHT_MAX; sorted along
// the view and binned. Returns how many were kept. With `atlas` (shadows on, RenderShadowDetail
// 2 and up) the most important projectors get a local shadow map, at most MAX_LOCAL_SHADOWS.
uint32_t prepareLights(const LightSet& set, const SceneCamera3D& camera, uint32_t limit, uint32_t width, uint32_t height,
                       uint64_t masks, GpuLights& out, LightShadowAtlas* atlas = nullptr, uint32_t layerSize = 0, uint32_t maxShadows = 4);

} // namespace asr
