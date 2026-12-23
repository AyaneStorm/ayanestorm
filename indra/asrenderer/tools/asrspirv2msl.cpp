/**
 * @file asrspirv2msl.cpp
 * asrspirv2msl.cpp
 * Build-time tool: converts one SPIR-V file to one Metal shader source file with
 * the vendored SPIRV-Cross. Usage: asr_spirv2msl input.spv output.metal
 * @author chanayane@ayanestorm
 *
 * $LicenseInfo:firstyear=2026&license=viewerlgpl$
 * AyaneStorm Viewer Source Code
 * Copyright (C) 2026, Ayane Lyla
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation;
 * version 2.1 of the License only.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301  USA
 *
 * $/LicenseInfo$
 */
#include "spirv_msl.hpp"

#include <cstdint>
#include <cstdio>
#include <exception>
#include <fstream>
#include <string>
#include <vector>

// Image bindings of set 1 that keep their number as Metal texture indices; a binding past
// these would get whatever index SPIRV-Cross picks, and the device binds it elsewhere.
constexpr uint32_t SCENE_SET_IMAGES = 38; // matches Vulkan's SCENE_IMAGE_BINDINGS, including water at 28–30 and 35–37, SMAA at 31–34
constexpr uint32_t BINDLESS_TEXTURES = 65536; // set 0's textures[], as the device's MAX_TEXTURES

int main(int argc, char** argv)
{
    if (argc != 3)
    {
        fprintf(stderr, "usage: asr_spirv2msl input.spv output.metal\n");
        return 2;
    }

    std::ifstream in(argv[1], std::ios::binary | std::ios::ate);
    if (!in)
    {
        fprintf(stderr, "asr_spirv2msl: cannot read %s\n", argv[1]);
        return 1;
    }
    const std::streamsize size = in.tellg();
    if (size <= 0 || size % sizeof(uint32_t) != 0)
    {
        fprintf(stderr, "asr_spirv2msl: %s is not SPIR-V\n", argv[1]);
        return 1;
    }
    std::vector<uint32_t> words(static_cast<size_t>(size) / sizeof(uint32_t));
    in.seekg(0);
    in.read(reinterpret_cast<char*>(words.data()), size);

    try
    {
        spirv_cross::CompilerMSL compiler(std::move(words));

        spirv_cross::CompilerMSL::Options msl;
        msl.set_msl_version(3, 0);
        msl.argument_buffers = true;
        // Set 0's struct is plain memory: [[id]] alone does not place a member. A shader
        // declaring the samplers but no textures[] read texture handles 0 to 3 as its samplers,
        // and every sky table pass filtered through garbage: the sky split in two on the Mac.
        // Padding puts each member at its id, as the device writes them.
        msl.pad_argument_buffer_resources = true;
        compiler.set_msl_options(msl);

        // Set 0 stays an argument buffer in buffer 0, the bindless textures. The scene's
        // target images are bound directly, by binding number, and push constants have
        // a fixed place, so the device code needs no per-shader table.
        compiler.add_discrete_descriptor_set(1);
        for (spv::ExecutionModel stage : { spv::ExecutionModelVertex, spv::ExecutionModelFragment, spv::ExecutionModelGLCompute, spv::ExecutionModelMeshEXT })
        {
            // Every image binding of Vulkan's scene set, including Mac OIT and scene colour.
            for (uint32_t binding = 0; binding < SCENE_SET_IMAGES; ++binding)
            {
                spirv_cross::MSLResourceBinding image;
                image.stage = stage;
                image.basetype = spirv_cross::SPIRType::Image; // padding wants a type on every binding
                image.desc_set = 1;
                image.binding = binding;
                image.msl_texture = binding;
                compiler.add_msl_resource_binding(image);
            }
            // Set 0's argument buffer: textures from 0, samplers after them, where the device
            // writes them (MAX_TEXTURES). Left to SPIRV-Cross, ids follow declaration order,
            // so a shader declaring the samplers first read every texture 4 slots off.
            spirv_cross::MSLResourceBinding textures;
            textures.stage = stage;
            textures.basetype = spirv_cross::SPIRType::Image; // padding needs every set 0 binding's type
            textures.desc_set = 0;
            textures.binding = 0;
            textures.msl_texture = 0;
            textures.count = BINDLESS_TEXTURES; // sized, or SPIRV-Cross makes it an unsized descriptor array
            compiler.add_msl_resource_binding(textures);
            spirv_cross::MSLResourceBinding samplers;
            samplers.stage = stage;
            samplers.basetype = spirv_cross::SPIRType::Sampler;
            samplers.desc_set = 0;
            samplers.binding = 1;
            samplers.msl_sampler = BINDLESS_TEXTURES;
            samplers.count = 4; // samplers[4], one per UISampler
            compiler.add_msl_resource_binding(samplers);

            spirv_cross::MSLResourceBinding push;
            push.stage = stage;
            push.basetype = spirv_cross::SPIRType::Void; // a buffer
            push.desc_set = spirv_cross::kPushConstDescSet;
            push.binding = spirv_cross::kPushConstBinding;
            push.msl_buffer = 8;
            compiler.add_msl_resource_binding(push);
        }

        // Vulkan's clip space has Y down and Metal's has Y up. Flipping here
        // keeps one GLSL source correct on both.
        spirv_cross::CompilerGLSL::Options common = compiler.get_common_options();
        common.vertex.flip_vert_y = true;
        compiler.set_common_options(common);

        // glslang gives mesh shaders their workgroup size as LocalSizeId (constants), which
        // SPIRV-Cross reads as 0: the mesh output loops step by gl_WorkGroupSize and never end
        // (a GPU hang). Restated as the literal size.
        const spirv_cross::Bitset& modes = compiler.get_execution_mode_bitset();
        if (modes.get(spv::ExecutionModeLocalSizeId))
        {
            uint32_t size[3];
            for (uint32_t i = 0; i < 3; ++i)
            {
                size[i] = compiler.get_constant(compiler.get_execution_mode_argument(spv::ExecutionModeLocalSizeId, i)).scalar();
            }
            compiler.unset_execution_mode(spv::ExecutionModeLocalSizeId);
            compiler.set_execution_mode(spv::ExecutionModeLocalSize, size[0], size[1], size[2]);
        }

        // Fast math stays, SPIRV-Cross's fast:: functions included: precise:: cost 0.17 ms on
        // the M4's test scene and -fno-fast-math 2 ms more, for nothing seen. Shaders keep
        // their own knife edges robust instead (the clamped azimuth in sampleSkyView).
        const std::string source = compiler.compile();
        std::ofstream out(argv[2], std::ios::binary);
        out << source;
        if (!out)
        {
            fprintf(stderr, "asr_spirv2msl: cannot write %s\n", argv[2]);
            return 1;
        }
    }
    catch (const std::exception& error)
    {
        fprintf(stderr, "asr_spirv2msl: %s: %s\n", argv[1], error.what());
        return 1;
    }
    return 0;
}
