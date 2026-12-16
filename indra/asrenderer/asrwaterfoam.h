/**
 * @file asrwaterfoam.h
 * @author chanayane@firestorm
 * Sierra Water's froth.webp decoded to linear RGBA8. See asrWater.glsl
 * for the MIT licence and attribution. RGB holds density, strands and flecks.
 */
#pragma once

#include "asratmosphere.h"
#include "asrtexturequeue.h"

#include <fstream>
#include <vector>

namespace asr
{
// One device-lifetime texture shared by all hulls. Missing data leaves ripples intact.
inline uint32_t loadWaterFroth(TextureQueue& textures, const std::string& shaderDir)
{
    constexpr uint32_t size = 512;
    std::ifstream file(shaderDir + "/asrFroth.rgba", std::ios::binary);
    std::vector<uint8_t> pixels(size * size * 4);
    if (!file.read(reinterpret_cast<char*>(pixels.data()), pixels.size()))
        return NO_SKY_TEXTURE;

    TextureDesc desc;
    desc.width = desc.height = size;
    desc.mipLevels = 10;
    const uint32_t slot = textures.create(desc);
    if (!slot)
        return NO_SKY_TEXTURE;
    textures.upload(slot, 0, 0, 0, size, size, pixels.data(), pixels.size());
    textures.generateMips(slot);
    return slot | (uint32_t(UISampler::LinearWrap) << UI_SAMPLER_SHIFT);
}
}
