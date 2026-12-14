#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace asr
{

// A rigged face's simplified LODs, made from its finest: drawn by its shadow twin
// (InstanceDesc::shadowGeometry), and by the camera when avatar detail asks (asrSceneSkinC.glsl's
// cameraLod()). The viewer and asrenderer_test both make them here, so tests measure the
// viewer's meshes. See doc/ayanestorm-new-renderer-crowd-camera-lod.md.
constexpr uint32_t SIMPLIFIED_LODS = 2;
constexpr uint32_t SIMPLIFY_MIN_TRIANGLES = 512; // a smaller face keeps its finest only

struct SimplifiedLod
{
    std::vector<uint32_t> vertices; // the source vertices it keeps, in its own order
    std::vector<uint16_t> indices;  // into `vertices`
};

enum class SimplifyResult
{
    Made,   // at least one LOD in `out`
    Small,  // under SIMPLIFY_MIN_TRIANGLES: nothing made
    NoGain, // no LOD came under half the source's triangles
};

// Coarsest first: out[0] about a 48th of the triangles, out[1] about an 8th; an empty one was
// not worth making. UVs and normals are kept (a texel's drift counts as error), and open borders
// and folds stay in place, so a hair card's outline and an alpha cut-out do not move.
SimplifyResult simplifyFace(const uint16_t* indices, uint32_t indexCount,
                            const float* positions, size_t positionStride,
                            const float* normals, size_t normalStride,
                            const float* uvs, size_t uvStride,
                            uint32_t vertexCount, SimplifiedLod out[SIMPLIFIED_LODS]);

} // namespace asr
