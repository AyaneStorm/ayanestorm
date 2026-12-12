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

} // namespace

uint32_t prepareLights(const LightSet& set, const SceneCamera3D& camera, uint32_t limit, uint32_t width, uint32_t height,
                       uint64_t masks, GpuLights& out)
{
    out.tilesX = lightTilesAcross(width);
    out.tilesY = lightTilesAcross(height);
    out.masks = masks;
    out.pad = 0;
    out.eyeCount = std::min(set.eyeCount, LIGHT_EYES);
    std::memcpy(out.eyes, set.eyes, sizeof(out.eyes));
    std::memset(out.bins, 0, sizeof(out.bins));

    // In view: the sphere it reaches against the view's side planes, in front of the near
    // plane and before the far one.
    const float fx = camera.focal[0];
    const float fy = camera.focal[1];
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
            (fx * std::fabs(eye[0]) - along) / sideX > reach || (fy * std::fabs(eye[1]) - along) / sideY > reach)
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
    return kept;
}

} // namespace asr
