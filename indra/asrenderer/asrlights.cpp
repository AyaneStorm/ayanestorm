/**
 * asrlights.cpp
 * @author chanayane@firestorm
 */
#include "asrlights.h"
#include "asrscene.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace asr
{

namespace
{

// OpenGL's numbers (pipeline.cpp): a light reaches 1.5 times its radius, and its falloff is scaled.
constexpr float LIGHT_REACH = 1.5f;
constexpr float DEFERRED_LIGHT_FALLOFF = 0.5f;

uint32_t binOf(float along)
{
    if (along <= LIGHT_BIN_NEAR)
    {
        return 0;
    }
    const float bin = 1.f + std::floor(std::log2(along / LIGHT_BIN_NEAR) * LIGHT_BINS_PER_OCTAVE);
    return uint32_t(std::min(bin, float(LIGHT_BINS - 1)));
}

struct Candidate
{
    uint32_t index;
    float along;      // the centre's distance along the view
    float importance; // My Lights above every world light
};

void fill(GpuLight& out, const LightDesc& light, float scale)
{
    std::memset(&out, 0, sizeof(out));
    const float reach = light.radius * LIGHT_REACH;
    out.position[0] = light.position[0];
    out.position[1] = light.position[1];
    out.position[2] = light.position[2];
    out.position[3] = reach;
    for (int i = 0; i < 3; ++i)
    {
        out.color[i] = light.color[i] * scale;
    }
    out.color[3] = light.falloff * DEFERRED_LIGHT_FALLOFF;
    out.flags = light.flags;
    out.texture = light.texture;
    if ((light.flags & LIGHT_PROJECTOR) == 0)
    {
        return;
    }
    // setupSpotLight(): the near plane is the object's face along -Z, and the apex stands
    // behind it so the frustum is fov wide across the object's height there.
    const float tanHalf = std::tan(std::max(light.fov, 1e-4f) * 0.5f);
    const float dist = light.scale[1] * 0.5f / tanHalf;
    const float halfDepth = light.scale[2] * 0.5f;
    for (int i = 0; i < 3; ++i)
    {
        const float at = -light.axisZ[i];
        out.forward[i] = at;
        out.up[i] = light.axisY[i];
        out.origin[i] = light.position[i] + at * halfDepth - at * dist;
    }
    out.origin[3] = light.ambiance;
    out.forward[3] = light.focus;
    out.up[3] = dist; // near clip
    out.frustum[0] = tanHalf;
    out.frustum[1] = light.scale[1] > 0.f ? light.scale[0] / light.scale[1] : 1.f;
    out.frustum[2] = reach - light.scale[2]; // far - near: (reach + dist - depth) - dist
}

uint64_t shadowKey(const LightDesc& light)
{
    if (light.id != 0)
    {
        return light.id;
    }
    uint64_t key = 1469598103934665603ull; // FNV-1a over its pose: a light without an id that stays put
    const auto mix = [&key](const float* values, size_t count) {
        const auto* bytes = reinterpret_cast<const unsigned char*>(values);
        for (size_t i = 0; i < count * sizeof(float); ++i)
        {
            key = (key ^ bytes[i]) * 1099511628211ull;
        }
    };
    mix(light.position, 3);
    mix(light.axisZ, 3);
    return key | 1ull;
}

// Squares of a local layer, SHADOW_LOCAL_CELLS across, a bit each.
struct LayerCells
{
    uint64_t used[SHADOW_LOCAL_LAYERS] = {};

    static uint64_t bitsOf(uint32_t x, uint32_t y, uint32_t cells)
    {
        uint64_t bits = 0;
        for (uint32_t j = 0; j < cells; ++j)
        {
            for (uint32_t i = 0; i < cells; ++i)
            {
                bits |= 1ull << ((y + j) * SHADOW_LOCAL_CELLS + x + i);
            }
        }
        return bits;
    }

    bool take(uint32_t cells, uint32_t& x, uint32_t& y, uint32_t& layer)
    {
        for (layer = 0; layer < SHADOW_LOCAL_LAYERS; ++layer)
        {
            for (y = 0; y + cells <= SHADOW_LOCAL_CELLS; y += cells)
            {
                for (x = 0; x + cells <= SHADOW_LOCAL_CELLS; x += cells)
                {
                    const uint64_t bits = bitsOf(x, y, cells);
                    if ((used[layer] & bits) == 0)
                    {
                        used[layer] |= bits;
                        return true;
                    }
                }
            }
        }
        return false;
    }
};

// Cells across a projector's square: its reach's size on screen in texels, a power of two
// from one cell to four. A square keeps its size until the want doubles or quarters.
uint32_t wantedCells(const GpuLight& light, const SceneCamera3D& camera, uint32_t height, uint32_t cellTexels, uint32_t current)
{
    const float rel[3] = { light.position[0] - camera.position[0], light.position[1] - camera.position[1], light.position[2] - camera.position[2] };
    const float distance = std::sqrt(rel[0] * rel[0] + rel[1] * rel[1] + rel[2] * rel[2]);
    const float reach = light.position[3];
    const float pixels = reach / std::max(distance - reach, camera.nearClip) * camera.focal[1] * float(height);
    const float cells = pixels / float(cellTexels);
    const uint32_t want = cells > 2.f ? 4u : cells > 1.f ? 2u : 1u;
    if (current != 0 && want < current && want * 4 > current)
    {
        return current; // shrinks one step only past a quarter: no flicker at the boundary
    }
    return want;
}

// The projectors among `lights` (out.lights, sorted along the view) that get a map: by
// importance, while the atlas has room. Sets their shadowView and shadowPlace.
uint32_t placeShadows(LightShadowAtlas& atlas, uint32_t layerSize, const SceneCamera3D& camera, uint32_t height,
                      const std::vector<Candidate>& candidates, const LightSet& set, GpuLights& out, uint32_t maxShadows)
{
    if (atlas.layerSize != layerSize)
    {
        atlas.slots.clear();
        atlas.layerSize = layerSize;
    }
    const uint32_t cellTexels = layerSize / SHADOW_LOCAL_CELLS;
    std::vector<uint32_t> order;
    for (uint32_t i = 0; i < out.count; ++i)
    {
        if ((out.lights[i].flags & LIGHT_PROJECTOR) != 0)
        {
            order.push_back(i);
        }
    }
    std::sort(order.begin(), order.end(),
              [&candidates](uint32_t a, uint32_t b) { return candidates[a].importance > candidates[b].importance; });
    if (order.size() > maxShadows)
    {
        order.resize(maxShadows); // ASRendererProjectorShadows: each map redraws its avatars every frame
    }

    // Kept squares first, in their order, so their views keep their numbers; then new ones,
    // largest first.
    for (LightShadowAtlas::Slot& slot : atlas.slots)
    {
        slot.seen = false;
    }
    struct Want
    {
        uint32_t light;
        uint32_t cells;
        int slot; // -1: new
    };
    std::vector<Want> wants;
    for (uint32_t i : order)
    {
        const uint64_t key = shadowKey(set.lights[candidates[i].index]);
        int found = -1;
        for (size_t s = 0; s < atlas.slots.size(); ++s)
        {
            if (atlas.slots[s].key == key && !atlas.slots[s].seen)
            {
                found = int(s);
                break;
            }
        }
        const uint32_t current = found >= 0 ? atlas.slots[found].cells : 0;
        const uint32_t cells = wantedCells(out.lights[i], camera, height, cellTexels, current);
        if (found >= 0 && cells == current)
        {
            atlas.slots[found].seen = true;
        }
        else
        {
            found = -1;
        }
        wants.push_back({ i, cells, found });
    }
    std::vector<LightShadowAtlas::Slot> kept;
    LayerCells cells;
    for (const LightShadowAtlas::Slot& slot : atlas.slots)
    {
        if (slot.seen)
        {
            cells.used[slot.layer] |= LayerCells::bitsOf(slot.cellX, slot.cellY, slot.cells);
        }
    }
    // Kept squares in last frame's view order, then new ones, largest first.
    std::sort(wants.begin(), wants.end(), [&atlas](const Want& a, const Want& b) {
        const bool keptA = a.slot >= 0;
        const bool keptB = b.slot >= 0;
        if (keptA != keptB)
        {
            return keptA;
        }
        return keptA ? atlas.slots[a.slot].view < atlas.slots[b.slot].view : a.cells > b.cells;
    });

    uint32_t views = 0;
    for (const Want& want : wants)
    {
        GpuLight& light = out.lights[want.light];
        const float pose[16] = { light.position[0], light.position[1], light.position[2], light.position[3],
                                 light.origin[0], light.origin[1], light.origin[2], light.forward[0],
                                 light.forward[1], light.forward[2], light.up[0], light.up[1],
                                 light.up[2], light.up[3], light.frustum[0], light.frustum[1] };
        LightShadowAtlas::Slot slot;
        bool reset = true;
        if (want.slot >= 0)
        {
            slot = atlas.slots[want.slot];
            reset = std::memcmp(slot.pose, pose, sizeof(pose)) != 0;
        }
        else
        {
            uint32_t size = want.cells;
            bool placed = cells.take(size, slot.cellX, slot.cellY, slot.layer);
            while (!placed && size > 1)
            {
                size /= 2;
                placed = cells.take(size, slot.cellX, slot.cellY, slot.layer);
            }
            if (!placed)
            {
                continue; // no room left
            }
            slot.cells = size;
            slot.key = shadowKey(set.lights[candidates[want.light].index]);
        }
        const uint32_t view = SHADOW_CASCADES + views++;
        reset = reset || slot.view != view;
        slot.view = view;
        std::memcpy(slot.pose, pose, sizeof(pose));
        slot.seen = true;
        kept.push_back(slot);
        light.shadowView = view;
        light.shadowPlace = lightShadowPlace(slot.cellX, slot.cellY, slot.cells, slot.layer, reset);
    }
    atlas.slots = std::move(kept);
    return views;
}

} // namespace

uint32_t prepareLights(const LightSet& set, const SceneCamera3D& camera, uint32_t limit, uint32_t width, uint32_t height,
                       uint64_t masks, GpuLights& out, LightShadowAtlas* atlas, uint32_t layerSize, uint32_t maxShadows)
{
    out.tilesX = lightTilesAcross(width);
    out.tilesY = lightTilesAcross(height);
    out.masks = masks;
    out.shadowCount = 0;
    out.pad = 0;
    out.eyeCount = std::min(set.eyeCount, LIGHT_EYES);
    std::memcpy(out.eyes, set.eyes, sizeof(out.eyes));
    std::memset(out.bins, 0, sizeof(out.bins));

    // In view: the sphere it reaches against the view's side planes, in front of the near
    // plane and before the far one.
    // A tile keeps the whole picture's lights, so the cap below picks the same ones in every tile.
    const float fx = camera.focal[0] / camera.tiles[0];
    const float fy = camera.focal[1] / camera.tiles[1];
    const float sideX = std::sqrt(fx * fx + 1.f);
    const float sideY = std::sqrt(fy * fy + 1.f);
    std::vector<Candidate> candidates;
    candidates.reserve(set.lights.size());
    for (uint32_t i = 0; i < uint32_t(set.lights.size()); ++i)
    {
        const LightDesc& light = set.lights[i];
        const float reach = light.radius * LIGHT_REACH;
        const float lum = 0.2126f * light.color[0] + 0.7152f * light.color[1] + 0.0722f * light.color[2];
        if (reach <= 0.f || lum <= 0.f)
        {
            continue;
        }
        const float rel[3] = { light.position[0] - camera.position[0], light.position[1] - camera.position[1],
                               light.position[2] - camera.position[2] };
        float eye[3];
        for (int row = 0; row < 3; ++row)
        {
            eye[row] = camera.viewRows[row][0] * rel[0] + camera.viewRows[row][1] * rel[1] + camera.viewRows[row][2] * rel[2];
        }
        const float along = -eye[2];
        if (along + reach < camera.nearClip || (camera.farClip > 0.f && along - reach > camera.farClip) ||
            (fx * std::fabs(eye[0]) - along) / sideX > reach || (fy * std::fabs(eye[1]) - along) / sideY > reach) // the whole picture's sides
        {
            continue;
        }
        // How much of the view it can light: brightness times its size on screen.
        const float distance = std::sqrt(rel[0] * rel[0] + rel[1] * rel[1] + rel[2] * rel[2]);
        const float size = reach / std::max(distance - reach, camera.nearClip);
        float importance = lum * size * size;
        if ((light.flags & LIGHT_MINE) != 0)
        {
            importance = 1e30f + importance;
        }
        candidates.push_back({ i, along, importance });
    }

    const uint32_t kept = uint32_t(std::min<size_t>(candidates.size(), std::min(limit, LIGHT_MAX)));
    if (kept < candidates.size())
    {
        std::nth_element(candidates.begin(), candidates.begin() + kept, candidates.end(),
                         [](const Candidate& a, const Candidate& b) { return a.importance > b.importance; });
        candidates.resize(kept);
    }
    std::sort(candidates.begin(), candidates.end(), [](const Candidate& a, const Candidate& b) { return a.along < b.along; });

    for (uint32_t i = 0; i < kept; ++i)
    {
        const LightDesc& light = set.lights[candidates[i].index];
        fill(out.lights[i], light, set.scale);
        const float reach = out.lights[i].position[3];
        const uint32_t first = binOf(candidates[i].along - reach);
        const uint32_t last = binOf(candidates[i].along + reach);
        for (uint32_t bin = first; bin <= last; ++bin)
        {
            const uint32_t begin = out.bins[bin] & 0xFFFFu;
            const uint32_t end = out.bins[bin] >> 16;
            out.bins[bin] = end == 0 ? (i | ((i + 1) << 16)) : (std::min(begin, i) | ((i + 1) << 16));
        }
    }
    out.count = kept;
    if (atlas != nullptr && layerSize >= SHADOW_LOCAL_CELLS && maxShadows != 0)
    {
        out.shadowCount = placeShadows(*atlas, layerSize, camera, height, candidates, set, out, std::min(maxShadows, MAX_LOCAL_SHADOWS));
    }
    else if (atlas != nullptr)
    {
        atlas->slots.clear();
    }
    return kept;
}

} // namespace asr
