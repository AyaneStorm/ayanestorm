#include "asrsimplify.h"

#include "meshoptimizer.h"

#include <algorithm>

namespace asr
{

SimplifyResult simplifyFace(const uint16_t* indices, uint32_t indexCount,
                            const float* positions, size_t positionStride,
                            const float* normals, size_t normalStride,
                            const float* uvs, size_t uvStride,
                            uint32_t vertexCount, SimplifiedLod out[SIMPLIFIED_LODS])
{
    for (uint32_t level = 0; level < SIMPLIFIED_LODS; ++level)
    {
        out[level] = SimplifiedLod();
    }
    if (indexCount < SIMPLIFY_MIN_TRIANGLES * 3)
    {
        return SimplifyResult::Small;
    }
    // u, v, then the normal: one interleaved stream, as meshoptimizer reads attributes.
    constexpr size_t ATTRIBUTES = 5;
    constexpr float WEIGHTS[ATTRIBUTES] = { 1.f, 1.f, 0.5f, 0.5f, 0.5f };
    std::vector<float> attributes(size_t(vertexCount) * ATTRIBUTES);
    for (uint32_t i = 0; i < vertexCount; ++i)
    {
        const float* uv = reinterpret_cast<const float*>(reinterpret_cast<const char*>(uvs) + i * uvStride);
        const float* normal = reinterpret_cast<const float*>(reinterpret_cast<const char*>(normals) + i * normalStride);
        float* to = &attributes[size_t(i) * ATTRIBUTES];
        to[0] = uv[0];
        to[1] = uv[1];
        to[2] = normal[0];
        to[3] = normal[1];
        to[4] = normal[2];
    }
    // The error is a share of the face's size, so the finer copy keeps silhouettes close.
    // Clamped attribute error: a UV seam or a sharp normal does not stop every collapse near it.
    constexpr float SHARES[SIMPLIFIED_LODS] = { 1.f / 48.f, 1.f / 8.f };
    constexpr float ERRORS[SIMPLIFIED_LODS] = { 0.04f, 0.01f };
    constexpr unsigned OPTIONS = meshopt_SimplifyLockBorder | meshopt_SimplifyPreserveFolds | meshopt_SimplifyErrorClamped;
    std::vector<uint16_t> simplified(indexCount);
    std::vector<uint32_t> remap;
    bool made = false;
    for (uint32_t level = 0; level < SIMPLIFIED_LODS; ++level)
    {
        const size_t target = std::max<size_t>(size_t(float(indexCount) * SHARES[level]) / 3 * 3, 64 * 3);
        const size_t count = meshopt_simplifyWithAttributes<uint16_t>(simplified.data(), indices, indexCount, positions, vertexCount,
                                                                      positionStride, attributes.data(), ATTRIBUTES * sizeof(float),
                                                                      WEIGHTS, ATTRIBUTES, nullptr, target, ERRORS[level], OPTIONS);
        if (count < 3 || count > indexCount / 2)
        {
            continue; // nothing gained over the finest
        }
        SimplifiedLod& lod = out[level];
        remap.assign(vertexCount, UINT32_MAX);
        lod.indices.resize(count);
        for (size_t i = 0; i < count; ++i)
        {
            uint32_t& to = remap[simplified[i]];
            if (to == UINT32_MAX)
            {
                to = uint32_t(lod.vertices.size());
                lod.vertices.push_back(simplified[i]);
            }
            lod.indices[i] = uint16_t(to);
        }
        made = true;
    }
    return made ? SimplifyResult::Made : SimplifyResult::NoGain;
}

} // namespace asr
