/**
 * @file asrantialias.h
 * @author chanayane@firestorm
 * SMAA's two lookup tables (asrAntialias.glsl), and the order of its programs. The tables are
 * SMAAAreaTex.h's and SMAASearchTex.h's bytes as they stand: their rows go down, as ours do.
 */
#pragma once

#include "asrdevice.h"
#include "asrscene.h"
#include "asrtexturequeue.h"

#include <algorithm>
#include <fstream>
#include <vector>

namespace asr
{

// One pipeline each, in this order.
enum AntialiasProgram : uint32_t
{
    AntialiasTone,     // tone mapping alone, in place: sharpening without SMAA
    AntialiasToneCopy, // and into SMAA's 8-bit copy
    AntialiasEdges,
    AntialiasWeights,
    AntialiasBlend,
    AntialiasProgramCount
};

constexpr const char* ANTIALIAS_SHADERS[AntialiasProgramCount] = { "asrAntialiasToneC", "asrAntialiasToneCopyC", "asrAntialiasEdgesC",
                                                                   "asrAntialiasWeightsC", "asrAntialiasBlendC" };

// The images of set 1 only SMAA has, made while it is on: the 8-bit copy, the weights and the
// edges, 10 bytes a pixel.
constexpr uint32_t ANTIALIAS_BINDING_COPY = 31;
constexpr uint32_t ANTIALIAS_BINDING_WEIGHTS = 32;
constexpr uint32_t ANTIALIAS_BINDING_EDGES = 33;         // written
constexpr uint32_t ANTIALIAS_BINDING_EDGES_SAMPLED = 34; // the same image, filtered

// Both tables' slots as asrAntialias.glsl's push.list has them, 0 when they could not be read:
// SMAA then stays off.
inline uint32_t loadAntialiasTables(TextureQueue& textures, const std::string& shaderDir)
{
    const auto load = [&](const char* name, uint32_t width, uint32_t height, TextureFormat format) -> uint32_t
    {
        std::vector<uint8_t> pixels(size_t(width) * height * textureBytesPerPixel(format));
        std::ifstream file(shaderDir + name, std::ios::binary);
        if (!file.read(reinterpret_cast<char*>(pixels.data()), std::streamsize(pixels.size())))
        {
            return 0;
        }
        TextureDesc desc;
        desc.width = width;
        desc.height = height;
        desc.format = format;
        const uint32_t slot = textures.create(desc);
        if (slot)
        {
            textures.upload(slot, 0, 0, 0, width, height, pixels.data(), pixels.size());
        }
        return slot;
    };
    const uint32_t area = load("/asrSmaaArea.rg", 160, 560, TextureFormat::RG8);
    const uint32_t search = area ? load("/asrSmaaSearch.r", 64, 16, TextureFormat::R8) : 0;
    return search ? area | (search << 16) : 0;
}

// SMAA's quality plus one, 0 off. Debug views reach the window untouched.
inline uint32_t antialiasSmaa(const ToneInput& tone, uint32_t debugView, uint32_t tables)
{
    return debugView == 0 && tables != 0 ? std::min(tone.smaa, 4u) : 0;
}

// Whether the antialiasing pass leaves display values for the composite.
inline bool antialiasRuns(const ToneInput& tone, uint32_t debugView, uint32_t tables)
{
    return debugView == 0 && (antialiasSmaa(tone, debugView, tables) != 0 || tone.sharpness > 0.f);
}

// Both backends' order: dispatch(program, push.list, push.phase), each reading what the one
// before wrote.
template<class Dispatch>
void dispatchAntialias(uint32_t smaa, uint32_t tables, Dispatch dispatch)
{
    if (smaa == 0)
    {
        dispatch(AntialiasTone, 0u, 0u);
        return;
    }
    dispatch(AntialiasToneCopy, 0u, 0u);
    dispatch(AntialiasEdges, 0u, smaa - 1);
    dispatch(AntialiasWeights, tables, smaa - 1);
    dispatch(AntialiasBlend, 0u, 0u);
}

// What the composite is told (push.phase).
inline uint32_t compositePhase(const ToneInput& tone, bool displayed)
{
    const uint32_t sharpness = uint32_t(std::clamp(tone.sharpness, 0.f, 1.f) * 255.f + 0.5f);
    return displayed ? COMPOSITE_DISPLAYED | (sharpness << COMPOSITE_SHARPNESS_SHIFT) : 0;
}

} // namespace asr
