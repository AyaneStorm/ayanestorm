/**
 * @file asrdevicevulkan.cpp
 * asrdevicevulkan.cpp
 * Vulkan 1.3 backend: dynamic rendering, synchronization2 and no OpenGL. Vulkan
 * itself is loaded at runtime through volk, so a machine without it reaches
 * create() and gets an error, not a failure to start. Draws the scene through
 * compute culling and a visibility buffer, the UI through one bindless pipeline per
 * blend, and the test triangle. See asrdevice.h.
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
#include "asrdevice.h"
#include "asrantialias.h"
#include "asrprepareshaders.h"
#include "asrshadowrate.h"
#include "asrwaterfoam.h"
#include "asrprofile.h"
#include "asrscenegraph.h"
#include "asrscenestore.h"
#include "asrtexturestreaming.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include "volk.h"
#include "vk_mem_alloc.h"
#include "asrdiagnosticsvulkan.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <deque>
#include <fstream>
#include <iterator>
#include <map>
#include <string>
#include <unordered_map>
#include <vector>

namespace asr
{

namespace
{

constexpr uint32_t FRAMES_IN_FLIGHT = 2;

constexpr uint64_t UPLOAD_ALIGNMENT = 16;

// The UI samples textures in fragment shaders, and the scene resolve in compute.
// Vertex too: star sprites test cloud cover in their vertex shader (asrSkyStarsV cloudShape).
constexpr VkPipelineStageFlags2 TEXTURE_READ_STAGES = VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT
                                                      | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;

constexpr VkFormat VISIBILITY_FORMAT = VK_FORMAT_R32_UINT;
constexpr VkFormat DEPTH_FORMAT = VK_FORMAT_D32_SFLOAT;
constexpr VkFormat COLOR_FORMAT = VK_FORMAT_R16G16B16A16_SFLOAT; // scene colour, pre-exposed; alpha is glow
constexpr VkFormat SKY_TABLE_FORMAT = VK_FORMAT_R32G32B32A32_SFLOAT; // see createSky
constexpr VkFormat SHADOW_FORMAT = VK_FORMAT_D16_UNORM; // sun and moon cascades: see asrscene.h
constexpr uint32_t SCENE_IMAGE_BINDINGS = 38; // set 1, see createScene(); 30: the ripple grid, 31 to 34: SMAA's (asrantialias.h), 35 to 37: the planar reflection
constexpr uint32_t SCENE_BINDING_PLANAR = 35; // asrWater.glsl's planarColorImage, then its normal and distance
constexpr uint32_t SCENE_BINDING_REFRACTION = 29; // asrWater.glsl's refractionImage; 28 writes it
constexpr uint32_t SCENE_BINDING_PROBES = 24; // asrProbeLighting.glsl's probeAtlas; 23 writes it
constexpr uint32_t SCENE_BINDING_SHADOW_CACHE = 8; // asrShadowShiftF.glsl's shadowCache
constexpr uint32_t SCENE_BINDING_SUN_SHADOW = 20; // asrShadow.glsl's sunShadow
constexpr uint32_t SKY_FIRST_SAMPLED_BINDING = 15; // the sky's tables read through samplers: 15 to 18
constexpr uint32_t SCENE_SAMPLED_BINDINGS = 13; // the depth, the sky's four tables, the sun's shadow and its cache, the probes, the refraction, SMAA's edges, the planar reflection's three

// Set 1's sampled images: the depth, the sky's tables, the sun's shadow and its cache. The rest are storage images.
bool sceneBindingSampled(uint32_t binding)
{
    return binding == 3 || binding == SCENE_BINDING_SHADOW_CACHE || binding == SCENE_BINDING_SUN_SHADOW || binding == SCENE_BINDING_PROBES ||
           binding == SCENE_BINDING_REFRACTION || binding == ANTIALIAS_BINDING_EDGES_SAMPLED || binding >= SCENE_BINDING_PLANAR ||
           (binding >= SKY_FIRST_SAMPLED_BINDING && binding < SKY_FIRST_SAMPLED_BINDING + 4);
}

// Depth images read through set 1, kept in the depth read layout.
bool sceneBindingDepth(uint32_t binding)
{
    return binding == 3 || binding == SCENE_BINDING_SUN_SHADOW || binding == SCENE_BINDING_SHADOW_CACHE;
}
constexpr VkFormat SELECTION_MASK_FORMAT = VK_FORMAT_R8G8B8A8_UNORM; // see asrOverlayMaskF.glsl

// Mac OIT's targets, as asMacOITCaptureF.glsl accumulates them.
constexpr VkFormat MACOIT_MOMENTS_FORMAT = VK_FORMAT_R32G32B32A32_SFLOAT;
constexpr VkFormat MACOIT_TAIL_DEPTH_FORMAT = VK_FORMAT_R32_SFLOAT;
constexpr VkFormat MACOIT_COLOR_FORMAT = VK_FORMAT_R16G16B16A16_SFLOAT;
constexpr VkFormat MACOIT_WEIGHTS_FORMAT = VK_FORMAT_R32G32_SFLOAT;

constexpr VkShaderStageFlags SCENE_PUSH_STAGES = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_COMPUTE_BIT;

static_assert(sizeof(GpuDrawArguments) == sizeof(VkDrawIndirectCommand), "culling counts into these");

// The features section 2 of the plan requires.
bool hasRequiredFeatures(VkPhysicalDevice gpu)
{
    VkPhysicalDeviceVulkan13Features v13{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES };
    VkPhysicalDeviceVulkan12Features v12{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, &v13 };
    VkPhysicalDeviceFeatures2 features{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &v12 };
    vkGetPhysicalDeviceFeatures2(gpu, &features);

    // Mac OIT writes storage from fragments and reads its RG32F weights in the resolve.
    if (!features.features.shaderInt64 || !features.features.drawIndirectFirstInstance ||
        !features.features.fragmentStoresAndAtomics || !features.features.shaderStorageImageExtendedFormats ||
        !features.features.depthClamp || !features.features.shaderClipDistance)
    {
        return false;
    }

    VkPhysicalDeviceVulkan11Properties groups{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_PROPERTIES };
    VkPhysicalDeviceVulkan12Properties limits{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES, &groups };
    VkPhysicalDeviceProperties2 properties{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &limits };
    vkGetPhysicalDeviceProperties2(gpu, &properties);

    // asrSceneCullC.glsl's reserveEarly().
    constexpr VkSubgroupFeatureFlags subgroups = VK_SUBGROUP_FEATURE_BASIC_BIT | VK_SUBGROUP_FEATURE_BALLOT_BIT | VK_SUBGROUP_FEATURE_ARITHMETIC_BIT;
    if ((groups.subgroupSupportedStages & VK_SHADER_STAGE_COMPUTE_BIT) == 0 || (groups.subgroupSupportedOperations & subgroups) != subgroups)
    {
        return false;
    }

    return v13.dynamicRendering && v13.synchronization2 && v13.shaderDemoteToHelperInvocation && v12.timelineSemaphore &&
           v12.descriptorIndexing && v12.bufferDeviceAddress && v12.descriptorBindingPartiallyBound &&
           v12.descriptorBindingSampledImageUpdateAfterBind && v12.shaderSampledImageArrayNonUniformIndexing && v12.shaderOutputLayer &&
           // The layout's whole count: set 0's table and set 1's sampled images.
           limits.maxPerStageDescriptorUpdateAfterBindSampledImages >= MAX_TEXTURES + SCENE_SAMPLED_BINDINGS &&
           limits.maxDescriptorSetUpdateAfterBindSampledImages >= MAX_TEXTURES + SCENE_SAMPLED_BINDINGS;
}

VkBlendFactor toVulkan(UIBlendFactor factor)
{
    switch (factor)
    {
        case UIBlendFactor::One:                 return VK_BLEND_FACTOR_ONE;
        case UIBlendFactor::Zero:                return VK_BLEND_FACTOR_ZERO;
        case UIBlendFactor::DestColor:           return VK_BLEND_FACTOR_DST_COLOR;
        case UIBlendFactor::SourceColor:         return VK_BLEND_FACTOR_SRC_COLOR;
        case UIBlendFactor::OneMinusDestColor:   return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
        case UIBlendFactor::OneMinusSourceColor: return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
        case UIBlendFactor::DestAlpha:           return VK_BLEND_FACTOR_DST_ALPHA;
        case UIBlendFactor::SourceAlpha:         return VK_BLEND_FACTOR_SRC_ALPHA;
        case UIBlendFactor::OneMinusDestAlpha:   return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
        case UIBlendFactor::OneMinusSourceAlpha: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    }
    return VK_BLEND_FACTOR_ONE;
}

const char* vendorName(uint32_t pciVendorId)
{
    switch (pciVendorId)
    {
        case 0x10DE: return "NVIDIA Corporation";
        case 0x1002: return "ATI Technologies Inc.";
        case 0x8086: return "Intel";
        default:     return "Unknown";
    }
}

struct GpuChoice
{
    VkPhysicalDevice gpu = VK_NULL_HANDLE;
    uint32_t queueFamily = 0;
    uint32_t timestampBits = 0; // the queue's valid timer bits, 0 for no pass timers
    uint32_t memoryHeap = 0; // the largest device-local heap
    DeviceInfo info;
};

// Takes the best GPU that has Vulkan 1.3, the required features, and a queue that
// can both draw and present. Discrete GPUs win. canPresent(gpu, family) decides
// the last part, so probing and device creation apply one rule.
template <class CanPresent>
GpuChoice chooseGpu(VkInstance instance, CanPresent canPresent)
{
    uint32_t count = 0;
    vkEnumeratePhysicalDevices(instance, &count, nullptr);
    std::vector<VkPhysicalDevice> gpus(count);
    vkEnumeratePhysicalDevices(instance, &count, gpus.data());

    GpuChoice choice;
    int bestScore = 0;
    for (VkPhysicalDevice gpu : gpus)
    {
        VkPhysicalDeviceProperties properties;
        vkGetPhysicalDeviceProperties(gpu, &properties);
        if (properties.apiVersion < VK_API_VERSION_1_3 || !hasRequiredFeatures(gpu))
        {
            continue;
        }

        uint32_t queueCount = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(gpu, &queueCount, nullptr);
        std::vector<VkQueueFamilyProperties> queues(queueCount);
        vkGetPhysicalDeviceQueueFamilyProperties(gpu, &queueCount, queues.data());
        for (uint32_t i = 0; i < queueCount; ++i)
        {
            // One queue draws, computes and presents.
            const VkQueueFlags needed = VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT;
            if ((queues[i].queueFlags & needed) == needed && canPresent(gpu, i))
            {
                const int score = properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? 2 : 1;
                if (score > bestScore)
                {
                    bestScore = score;
                    choice.gpu = gpu;
                    choice.queueFamily = i;
                    choice.timestampBits = queues[i].timestampValidBits;
                    choice.info.name = properties.deviceName;
                    choice.info.vendor = vendorName(properties.vendorID);
                }
                break;
            }
        }
    }

    if (choice.gpu != VK_NULL_HANDLE)
    {
        choice.info.backend = "Vulkan";
        VkPhysicalDeviceMemoryProperties memory;
        vkGetPhysicalDeviceMemoryProperties(choice.gpu, &memory);
        for (uint32_t i = 0; i < memory.memoryHeapCount; ++i)
        {
            if ((memory.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) &&
                memory.memoryHeaps[i].size > choice.info.memoryBudgetBytes)
            {
                choice.info.memoryBudgetBytes = memory.memoryHeaps[i].size;
                choice.memoryHeap = i;
            }
        }
    }
    return choice;
}

// Stays mapped for its whole life.
struct MappedBuffer
{
    VkBuffer buffer = VK_NULL_HANDLE;
    VmaAllocation allocation = VK_NULL_HANDLE;
    void* mapped = nullptr;
    uint64_t size = 0;
};

// Device-local, reached by address from shaders.
struct GpuBuffer
{
    VkBuffer buffer = VK_NULL_HANDLE;
    VmaAllocation allocation = VK_NULL_HANDLE;
    uint64_t address = 0;
    uint64_t size = 0;
};

struct TargetImage
{
    VkImage image = VK_NULL_HANDLE;
    VmaAllocation allocation = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    uint64_t bytes = 0;
    // Made since the last barrier: the first one starts from no layout. A persistent image's
    // first read (the shadow cache, before anything was stored) otherwise named a layout it
    // was never moved to (validation, once at start).
    mutable bool fresh = true;
};

struct Texture
{
    VkImage image = VK_NULL_HANDLE;
    VmaAllocation allocation = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    uint64_t bytes = 0;
    uint32_t mipLevels = 1;
    uint32_t width = 1;
    uint32_t height = 1;
    TextureDesc desc; // dimensions/format of this successfully created GPU image
    // A compressed texture not encoded yet: uploads go to texels (RGBA8, every mip),
    // and encodeTexture() writes blocks and copies them into the image.
    GpuBuffer encodeTexels;
    GpuBuffer encodeBlocks;
};

class DeviceVulkan final : public Device, private SceneChunks
{
public:
    ~DeviceVulkan() override { shutdown(); }

    bool init(const SurfaceTarget& target, const DeviceOptions& options, std::string& error)
    {
        mOptions = options;
        mMemoryCapBytes = options.memoryCapBytes;
        mOcclusion = options.occlusion;
        mWindow = static_cast<HWND>(target.nativeWindow);

        if (volkInitialize() != VK_SUCCESS)
        {
            error = "Vulkan is not installed";
            return false;
        }
        if (!createInstance(error) || !createSurface(target, error) || !pickGpu(error) || !createLogicalDevice(error) || !createFrames(error))
        {
            return false;
        }
        const auto began = std::chrono::steady_clock::now();
        const bool made = createPipeline(error) && createUI(error) && createScene(error);
        mPreparer.finish([this](VkPipeline pipeline) { vkDestroyPipeline(mDevice, pipeline, nullptr); });
        mInfo.prepareSeconds = std::chrono::duration<float>(std::chrono::steady_clock::now() - began).count();
        return made;
    }

    const DeviceInfo& info() const override { return mInfo; }
    const std::string& lastError() const override { return mError; }
    uint32_t validationErrors() const override { return mValidationErrors.load(std::memory_order_relaxed); }

    void refreshMemoryBudget() override
    {
        uint64_t bytes = mInfo.memoryBudgetBytes;
        if (mHasMemoryBudgetExtension)
        {
            VkPhysicalDeviceMemoryBudgetPropertiesEXT budget{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT };
            VkPhysicalDeviceMemoryProperties2 memory{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2, &budget };
            vkGetPhysicalDeviceMemoryProperties2(mGpu, &memory);
            if (budget.heapBudget[mMemoryHeap] != 0)
            {
                bytes = budget.heapBudget[mMemoryHeap];
            }
            driverBudgetBytes = budget.heapBudget[mMemoryHeap];
            driverUsageBytes = budget.heapUsage[mMemoryHeap];
        }
        if (mAllocator)
        {
            VmaBudget heaps[VK_MAX_MEMORY_HEAPS]{};
            vmaGetHeapBudgets(mAllocator, heaps);
            allocatorBlockBytes = heaps[mMemoryHeap].statistics.blockBytes;
            allocatorUsedBytes = heaps[mMemoryHeap].statistics.allocationBytes;
        }
        setDriverBudget(bytes);
    }

    bool renderFrame(const FrameInput& input) override
    {
        const uint32_t width = input.width;
        const uint32_t height = input.height;
        mFramePresented = false; // until the present is accepted
        if (width == 0 || height == 0)
        {
            return true; // minimized
        }
        // The size can lag behind the real window, because it comes from the main
        // thread, and the surface then decides the size. So compare with what was
        // last asked for: comparing with mExtent would rebuild every frame.
        if (mSwapchain == VK_NULL_HANDLE || mNeedSwapchain || width != mRequestedWidth || height != mRequestedHeight)
        {
            mRequestedWidth = width;
            mRequestedHeight = height;
            if (!createSwapchain(width, height))
            {
                return false;
            }
            if (mSwapchain == VK_NULL_HANDLE)
            {
                return true; // the surface has no size yet
            }
        }

        // The world view, inside the window: the scene is made at its size and placed there.
        mWorldViewOffset = { 0, 0 };
        mWorldViewExtent = mExtent;
        if (input.worldView[2] != 0 && input.worldView[3] != 0)
        {
            const uint32_t x = std::min(input.worldView[0], mExtent.width - 1);
            const uint32_t y = std::min(input.worldView[1], mExtent.height - 1);
            mWorldViewOffset = { int32_t(x), int32_t(y) };
            mWorldViewExtent = { std::min(input.worldView[2], mExtent.width - x), std::min(input.worldView[3], mExtent.height - y) };
        }
        // RenderShadowDetail 0 keeps a 1 texel map: the set always names one.
        mShadowCascades = input.shadow.detail > 0 ? SHADOW_CASCADES : 0;
        mShadowDetail = input.shadow.detail;
        mProjectorShadows = input.shadow.projectors;
        mShadowLightStep = std::cos(std::max(input.shadow.sunStep, 0.f) * 0.0174532925f);
        mShadowLodTexels = input.shadow.lodTexels;
        mAvatarDetailInput = input.avatarDetail;
        mShadowDistance = input.shadow.distance;
        mShadowInterval = input.shadow.interval;
        mWantedShadowSize = mShadowCascades != 0 ? shadowMapSize(mMemoryBudget.budget(), input.shadow.resolutionScale) : 1;
        mWantedAOLayout = input.sky ? input.sky->aoLayout() : 0;
        if (input.camera && !ensureSceneTargets())
        {
            return false;
        }

        using Clock = std::chrono::steady_clock;
        const auto seconds = [](Clock::time_point from, Clock::time_point to) { return std::chrono::duration<double>(to - from).count(); };
        mFrameParts = {};
        const Clock::time_point frameStart = Clock::now();
        mFrameParts = FrameParts{}; // the parts inside record fill in as it runs

        const uint32_t slot = mFrame % FRAMES_IN_FLIGHT;
        if (!check(vkWaitForFences(mDevice, 1, &mFences[slot], VK_TRUE, UINT64_MAX), "wait for frame"))
        {
            return false;
        }
        const Clock::time_point fenceDone = Clock::now();
        if (mRingEnd[slot] != 0)
        {
            mTextures.releaseRing(mRingEnd[slot]); // that frame's copies have run
            mRingEnd[slot] = 0;
        }
        mFrameSeconds = mFrame != 0 ? seconds(mPreviousFrameStart, frameStart) : 0.0;
        mPreviousFrameStart = frameStart;

        uint32_t image = 0;
        const VkResult acquired = vkAcquireNextImageKHR(mDevice, mSwapchain, UINT64_MAX, mImageReady[slot], VK_NULL_HANDLE, &image);
        const Clock::time_point imageDone = Clock::now();
        if (acquired == VK_ERROR_OUT_OF_DATE_KHR)
        {
            mNeedSwapchain = true;
            return true;
        }
        if (acquired != VK_SUBOPTIMAL_KHR && !check(acquired, "acquire image"))
        {
            return false;
        }

        // Reset only now: an early return above must leave the fence signalled.
        if (!check(vkResetFences(mDevice, 1, &mFences[slot]), "reset fence") || !prepareUI(slot, input.ui))
        {
            return false;
        }
        const Clock::time_point uiDone = Clock::now();
        if (input.capture)
        {
            input.capture->done = false;
            ensureCaptureBuffer();
        }
        mLinearWanted = input.capture && input.capture->linear;
        mLinearExtent = {};
        if (!recordCommands(slot, image, input))
        {
            return false;
        }
        const Clock::time_point recordDone = Clock::now();

        VkSemaphoreSubmitInfo wait{ VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO };
        wait.semaphore = mImageReady[slot];
        wait.stageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
        VkSemaphoreSubmitInfo signal{ VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO };
        signal.semaphore = mRenderDone[image];
        signal.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        VkCommandBufferSubmitInfo commands{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO };
        commands.commandBuffer = mCommands[slot];
        VkSubmitInfo2 submit{ VK_STRUCTURE_TYPE_SUBMIT_INFO_2 };
        submit.waitSemaphoreInfoCount = 1;
        submit.pWaitSemaphoreInfos = &wait;
        submit.commandBufferInfoCount = 1;
        submit.pCommandBufferInfos = &commands;
        submit.signalSemaphoreInfoCount = 1;
        submit.pSignalSemaphoreInfos = &signal;
        if (!check(vkQueueSubmit2(mQueue, 1, &submit, mFences[slot]), "submit"))
        {
            return false;
        }
        const Clock::time_point submitDone = Clock::now();
        if (input.capture && mCaptureBuffer != VK_NULL_HANDLE)
        {
            readCapture(slot, *input.capture);
        }

        VkPresentInfoKHR present{ VK_STRUCTURE_TYPE_PRESENT_INFO_KHR };
        present.waitSemaphoreCount = 1;
        present.pWaitSemaphores = &mRenderDone[image];
        present.swapchainCount = 1;
        present.pSwapchains = &mSwapchain;
        present.pImageIndices = &image;
        const VkResult shown = vkQueuePresentKHR(mQueue, &present);
        mFramePresented = shown == VK_SUCCESS || shown == VK_SUBOPTIMAL_KHR; // suboptimal is still shown
        if (shown == VK_ERROR_OUT_OF_DATE_KHR || shown == VK_SUBOPTIMAL_KHR)
        {
            mNeedSwapchain = true;
        }
        else if (!check(shown, "present"))
        {
            return false;
        }

        mFrameParts.waitForGpu = seconds(frameStart, fenceDone);
        mFrameParts.acquire = seconds(fenceDone, imageDone);
        mFrameParts.prepareUI = seconds(imageDone, uiDone);
        mFrameParts.record = seconds(uiDone, recordDone);
        mFrameParts.submit = seconds(recordDone, submitDone);
        mFrameParts.present = seconds(submitDone, Clock::now());
        ++mFrame;
        return true;
    }

    FrameParts frameParts() const override { return mFrameParts; }
    bool framePresented() const override { return mFramePresented; }

private:
    bool check(VkResult result, const char* what)
    {
        if (result == VK_SUCCESS)
        {
            return true;
        }
        mError = std::string(what) + " failed: VkResult " + std::to_string(int(result));
        if (result == VK_ERROR_DEVICE_LOST)
        {
            mError += describeDeviceFault();
            // Keep the detailed trace in the log instead of expanding the failure dialog.
            const std::string diagnostics = mDiagnostics.describeLostDevice(mQueue);
            if (mOptions.report)
            {
                mOptions.report(diagnostics.c_str());
            }
            else
            {
                fprintf(stderr, "GPU diagnostics: %s\n", diagnostics.c_str());
            }
        }
        return false;
    }

    // Which buffer holds an address, or held it until lately: a lost device is named by the
    // address it faulted on, where the driver can tell.
    struct BufferRecord
    {
        uint64_t size;
        std::string what;
    };
    std::map<uint64_t, BufferRecord> mLiveBuffers;     // by device address
    std::deque<std::pair<uint64_t, BufferRecord>> mFreedBuffers; // the latest few, oldest first
    bool mHasDeviceFault = false;
    bool mMeshShaders = false; // the visibility and shadow draws use asrSceneVisibilityMesh.glsl
    MeshDrawParts mMeshParts;  // this frame's

    // The scene push constants reach the mesh stage only where the device has one.
    VkShaderStageFlags scenePushStages() const
    {
        return SCENE_PUSH_STAGES | (mMeshShaders ? VK_SHADER_STAGE_MESH_BIT_EXT : 0);
    }

    std::string nameAddress(uint64_t address) const
    {
        const auto inside = [address](uint64_t start, const BufferRecord& record) { return address >= start && address < start + record.size; };
        auto live = mLiveBuffers.upper_bound(address);
        if (live != mLiveBuffers.begin() && inside(std::prev(live)->first, std::prev(live)->second))
        {
            --live;
            return live->second.what + " + " + std::to_string(address - live->first) + " of " + std::to_string(live->second.size);
        }
        for (auto freed = mFreedBuffers.rbegin(); freed != mFreedBuffers.rend(); ++freed)
        {
            if (inside(freed->first, freed->second))
            {
                return "freed " + freed->second.what + " + " + std::to_string(address - freed->first);
            }
        }
        if (live != mLiveBuffers.begin())
        {
            --live;
            return "past " + live->second.what + " of " + std::to_string(live->second.size) + " by " + std::to_string(address - live->first - live->second.size);
        }
        return "no buffer";
    }

    std::string describeDeviceFault()
    {
        if (!mHasDeviceFault)
        {
            return " (the driver gives no fault details)";
        }
        VkDeviceFaultCountsEXT counts{ VK_STRUCTURE_TYPE_DEVICE_FAULT_COUNTS_EXT };
        const VkResult countResult = vkGetDeviceFaultInfoEXT(mDevice, &counts, nullptr);
        if (countResult != VK_SUCCESS)
        {
            return " (fault count query failed: VkResult " + std::to_string(int(countResult)) + ")";
        }
        std::vector<VkDeviceFaultAddressInfoEXT> addresses(counts.addressInfoCount);
        std::vector<VkDeviceFaultVendorInfoEXT> vendor(counts.vendorInfoCount);
        VkDeviceFaultInfoEXT info{ VK_STRUCTURE_TYPE_DEVICE_FAULT_INFO_EXT };
        info.pAddressInfos = addresses.data();
        info.pVendorInfos = vendor.data();
        const uint64_t binaryBytes = counts.vendorBinarySize;
        counts.vendorBinarySize = 0;
        const VkResult infoResult = vkGetDeviceFaultInfoEXT(mDevice, &counts, &info);
        // VK_INCOMPLETE still returns the description and the entries that fit. Omitting
        // an available vendor binary can produce it; do not throw away the useful text.
        if (infoResult != VK_SUCCESS && infoResult != VK_INCOMPLETE)
        {
            return " (fault info query failed: VkResult " + std::to_string(int(infoResult)) + ")";
        }
        addresses.resize(std::min<size_t>(addresses.size(), counts.addressInfoCount));
        vendor.resize(std::min<size_t>(vendor.size(), counts.vendorInfoCount));
        std::string text = std::string("; fault: ") + info.description;
        if (infoResult == VK_INCOMPLETE)
        {
            text += "; partial fault info, omitted binary bytes " + std::to_string(binaryBytes);
        }
        static const char* const TYPES[] = { "none", "read", "write", "execute", "instruction pointer unknown", "instruction pointer invalid", "instruction pointer fault" };
        for (const VkDeviceFaultAddressInfoEXT& address : addresses)
        {
            const uint32_t type = uint32_t(address.addressType);
            text += std::string("; ") + (type < 7 ? TYPES[type] : "?") + " at 0x" + [](uint64_t value)
            {
                char hex[24];
                snprintf(hex, sizeof(hex), "%llx", (unsigned long long)value);
                return std::string(hex);
            }(address.reportedAddress);
            text += " precision " + std::to_string(address.addressPrecision);
            // Instruction pointers refer to driver shader code, not scene buffers.
            if (address.addressType == VK_DEVICE_FAULT_ADDRESS_TYPE_READ_INVALID_EXT ||
                address.addressType == VK_DEVICE_FAULT_ADDRESS_TYPE_WRITE_INVALID_EXT)
            {
                text += " (" + nameAddress(address.reportedAddress) + ")";
            }
        }
        for (const VkDeviceFaultVendorInfoEXT& entry : vendor)
        {
            text += std::string("; ") + entry.description + " " + std::to_string(entry.vendorFaultCode);
        }
        return text;
    }

    static VKAPI_ATTR VkBool32 VKAPI_CALL onValidation(VkDebugUtilsMessageSeverityFlagBitsEXT severity,
                                                       VkDebugUtilsMessageTypeFlagsEXT,
                                                       const VkDebugUtilsMessengerCallbackDataEXT* data, void* user)
    {
        if (severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT)
        {
            DeviceVulkan* device = static_cast<DeviceVulkan*>(user);
            device->mValidationErrors.fetch_add(1, std::memory_order_relaxed);
            if (device->mOptions.report)
            {
                device->mOptions.report(data->pMessage);
            }
            else
            {
                fprintf(stderr, "VALIDATION: %s\n", data->pMessage);
            }
        }
        return VK_FALSE;
    }

    bool createInstance(std::string& error)
    {
        if (volkGetInstanceVersion() < VK_API_VERSION_1_3)
        {
            error = "Vulkan 1.3 is not available";
            return false;
        }

        bool validation = false;
        if (mOptions.validation)
        {
            uint32_t count = 0;
            vkEnumerateInstanceLayerProperties(&count, nullptr);
            std::vector<VkLayerProperties> layers(count);
            vkEnumerateInstanceLayerProperties(&count, layers.data());
            for (const VkLayerProperties& layer : layers)
            {
                validation = validation || strcmp(layer.layerName, "VK_LAYER_KHRONOS_validation") == 0;
            }
            if (!validation)
            {
                fprintf(stderr, "validation requested, but the layer is not installed\n");
            }
        }

        std::vector<const char*> extensions = { VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_WIN32_SURFACE_EXTENSION_NAME };
        const char* layerName = "VK_LAYER_KHRONOS_validation";
        if (validation)
        {
            extensions.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
        }

        VkApplicationInfo app{ VK_STRUCTURE_TYPE_APPLICATION_INFO };
        app.pApplicationName = "AyaneStorm";
        app.apiVersion = VK_API_VERSION_1_3;
        VkInstanceCreateInfo create{ VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO };
        create.pApplicationInfo = &app;
        create.enabledExtensionCount = uint32_t(extensions.size());
        create.ppEnabledExtensionNames = extensions.data();
        create.enabledLayerCount = validation ? 1 : 0;
        create.ppEnabledLayerNames = &layerName;

        // GPU-assisted checks: a shader reading or writing past a buffer through its address
        // is reported where it happens, instead of losing the device later.
        const VkValidationFeatureEnableEXT gpuChecks = VK_VALIDATION_FEATURE_ENABLE_GPU_ASSISTED_EXT;
        VkValidationFeaturesEXT features{ VK_STRUCTURE_TYPE_VALIDATION_FEATURES_EXT };
        features.enabledValidationFeatureCount = 1;
        features.pEnabledValidationFeatures = &gpuChecks;
        // Light: the CPU-side checks and the descriptor checks over the bindless arrays make a
        // busy viewer unusable; a shader reading past a buffer through its address is what a
        // device loss needs found, and those checks alone run near full speed.
        const VkBool32 off = VK_FALSE;
        const VkBool32 on = VK_TRUE;
        const VkLayerSettingEXT lightSettings[] = {
            { layerName, "validate_core", VK_LAYER_SETTING_TYPE_BOOL32_EXT, 1, &off },
            { layerName, "thread_safety", VK_LAYER_SETTING_TYPE_BOOL32_EXT, 1, &off },
            { layerName, "object_lifetime", VK_LAYER_SETTING_TYPE_BOOL32_EXT, 1, &off },
            { layerName, "stateless_param", VK_LAYER_SETTING_TYPE_BOOL32_EXT, 1, &off },
            { layerName, "gpuav_enable", VK_LAYER_SETTING_TYPE_BOOL32_EXT, 1, &on },
            { layerName, "gpuav_shader_instrumentation", VK_LAYER_SETTING_TYPE_BOOL32_EXT, 1, &on },
            { layerName, "gpuav_buffer_address_oob", VK_LAYER_SETTING_TYPE_BOOL32_EXT, 1, &on },
            { layerName, "gpuav_descriptor_checks", VK_LAYER_SETTING_TYPE_BOOL32_EXT, 1, &off },
            { layerName, "gpuav_post_process_descriptor_indexing", VK_LAYER_SETTING_TYPE_BOOL32_EXT, 1, &off },
            { layerName, "gpuav_buffers_validation", VK_LAYER_SETTING_TYPE_BOOL32_EXT, 1, &off },
            { layerName, "gpuav_vertex_attribute_fetch_oob", VK_LAYER_SETTING_TYPE_BOOL32_EXT, 1, &off },
        };
        VkLayerSettingsCreateInfoEXT layerSettings{ VK_STRUCTURE_TYPE_LAYER_SETTINGS_CREATE_INFO_EXT };
        layerSettings.settingCount = uint32_t(sizeof(lightSettings) / sizeof(lightSettings[0]));
        layerSettings.pSettings = lightSettings;
        if (validation)
        {
            create.pNext = &features;
            if (mOptions.validationLight)
            {
                features.pNext = &layerSettings;
            }
        }
        const VkResult result = vkCreateInstance(&create, nullptr, &mInstance);
        if (result != VK_SUCCESS)
        {
            error = "vkCreateInstance failed: VkResult " + std::to_string(int(result));
            return false;
        }
        volkLoadInstance(mInstance);

        if (validation)
        {
            VkDebugUtilsMessengerCreateInfoEXT messenger{ VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT };
            messenger.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
            messenger.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT;
            messenger.pfnUserCallback = onValidation;
            messenger.pUserData = this;
            vkCreateDebugUtilsMessengerEXT(mInstance, &messenger, nullptr, &mMessenger);
        }
        return true;
    }

    bool createSurface(const SurfaceTarget& target, std::string& error)
    {
        VkWin32SurfaceCreateInfoKHR create{ VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR };
        create.hinstance = static_cast<HINSTANCE>(target.nativeInstance);
        create.hwnd = mWindow;
        if (vkCreateWin32SurfaceKHR(mInstance, &create, nullptr, &mSurface) != VK_SUCCESS)
        {
            error = "cannot create a Vulkan surface for the window";
            return false;
        }
        return true;
    }

    bool pickGpu(std::string& error)
    {
        const GpuChoice choice = chooseGpu(mInstance, [this](VkPhysicalDevice gpu, uint32_t family)
        {
            VkBool32 canPresent = VK_FALSE;
            vkGetPhysicalDeviceSurfaceSupportKHR(gpu, family, mSurface, &canPresent);
            return canPresent == VK_TRUE;
        });
        if (choice.gpu == VK_NULL_HANDLE)
        {
            error = "no Vulkan 1.3 GPU with the required features can present to this window";
            return false;
        }
        mGpu = choice.gpu;
        mQueueFamily = choice.queueFamily;
        mTimestampMask = choice.timestampBits >= 64 ? ~0ull : (1ull << choice.timestampBits) - 1ull;
        mMemoryHeap = choice.memoryHeap;
        mInfo = choice.info;
        return true;
    }

    bool hasDeviceExtension(const char* name) const
    {
        uint32_t count = 0;
        vkEnumerateDeviceExtensionProperties(mGpu, nullptr, &count, nullptr);
        std::vector<VkExtensionProperties> extensions(count);
        vkEnumerateDeviceExtensionProperties(mGpu, nullptr, &count, extensions.data());
        for (const VkExtensionProperties& extension : extensions)
        {
            if (strcmp(extension.extensionName, name) == 0)
            {
                return true;
            }
        }
        return false;
    }

    bool createLogicalDevice(std::string& error)
    {
        VkPhysicalDeviceVulkan13Features v13{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES };
        v13.dynamicRendering = VK_TRUE;
        v13.synchronization2 = VK_TRUE;
        v13.shaderDemoteToHelperInvocation = VK_TRUE;
        v13.maintenance4 = VK_TRUE; // required by 1.3; glslang sizes mesh workgroups with LocalSizeId
        VkPhysicalDeviceVulkan12Features v12{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, &v13 };
        v12.timelineSemaphore = VK_TRUE;
        v12.descriptorIndexing = VK_TRUE;
        v12.bufferDeviceAddress = VK_TRUE;
        v12.descriptorBindingPartiallyBound = VK_TRUE;
        v12.descriptorBindingSampledImageUpdateAfterBind = VK_TRUE;
        v12.shaderSampledImageArrayNonUniformIndexing = VK_TRUE;
        v12.shaderOutputLayer = VK_TRUE; // the shadow draw sends each cluster to its view's layer
        VkPhysicalDeviceFeatures2 features{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &v12 };
        features.features.depthClamp = VK_TRUE; // shadow casters beyond a cascade's light side
        features.features.shaderClipDistance = VK_TRUE; // local shadow maps clip to their frustum (asrSceneVisibilityVertex.glsl)
        features.features.shaderInt64 = VK_TRUE;
        features.features.drawIndirectFirstInstance = VK_TRUE; // the cull's draws start at their list's place
        features.features.fragmentStoresAndAtomics = VK_TRUE; // Mac OIT keys, tail flag and texture feedback
        features.features.shaderStorageImageExtendedFormats = VK_TRUE; // Mac OIT's RG32F weights image
        // Fetched textures are kept in BC formats where the device samples them: every
        // target does, and without it they stay uncompressed.
        VkPhysicalDeviceFeatures available{};
        vkGetPhysicalDeviceFeatures(mGpu, &available);
        features.features.textureCompressionBC = available.textureCompressionBC;
        mTextures.setCompressionSupported(available.textureCompressionBC == VK_TRUE);
        // RenderAnisotropicLevel, as OpenGL: surfaces seen edge on keep their detail.
        features.features.samplerAnisotropy = available.samplerAnisotropy;
        if (available.samplerAnisotropy)
        {
            VkPhysicalDeviceProperties limits;
            vkGetPhysicalDeviceProperties(mGpu, &limits);
            mMaxAnisotropy = limits.limits.maxSamplerAnisotropy;
        }

        const float priority = 1.f;
        VkDeviceQueueCreateInfo queue{ VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO };
        queue.queueFamilyIndex = mQueueFamily;
        queue.queueCount = 1;
        queue.pQueuePriorities = &priority;

        std::vector<const char*> extensions = { VK_KHR_SWAPCHAIN_EXTENSION_NAME };
        // Optional fault evidence from the installed driver; no external debugger is needed.
        const bool checkpoints = hasDeviceExtension(VK_NV_DEVICE_DIAGNOSTIC_CHECKPOINTS_EXTENSION_NAME);
        if (checkpoints)
        {
            extensions.push_back(VK_NV_DEVICE_DIAGNOSTIC_CHECKPOINTS_EXTENSION_NAME);
        }
        mHasMemoryBudgetExtension = hasDeviceExtension(VK_EXT_MEMORY_BUDGET_EXTENSION_NAME);
        if (mHasMemoryBudgetExtension)
        {
            extensions.push_back(VK_EXT_MEMORY_BUDGET_EXTENSION_NAME);
        }
        // What a lost device faulted on, where the driver can tell: see describeDeviceFault().
        VkPhysicalDeviceFaultFeaturesEXT fault{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FAULT_FEATURES_EXT };
        if (hasDeviceExtension(VK_EXT_DEVICE_FAULT_EXTENSION_NAME))
        {
            VkPhysicalDeviceFeatures2 supported{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &fault };
            vkGetPhysicalDeviceFeatures2(mGpu, &supported);
            mHasDeviceFault = fault.deviceFault == VK_TRUE;
            if (mHasDeviceFault)
            {
                extensions.push_back(VK_EXT_DEVICE_FAULT_EXTENSION_NAME);
                fault.pNext = features.pNext;
                features.pNext = &fault;
            }
        }

        // Mesh shaders: the visibility and shadow draws transform each cluster vertex once
        // (asrSceneVisibilityMesh.glsl). Without them, or with ASR_MESH_SHADERS=0 (A/B tests),
        // the vertex path draws.
        VkPhysicalDeviceMeshShaderFeaturesEXT mesh{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MESH_SHADER_FEATURES_EXT };
        const char* meshSwitch = getenv("ASR_MESH_SHADERS");
        if ((!meshSwitch || strcmp(meshSwitch, "0") != 0) && hasDeviceExtension(VK_EXT_MESH_SHADER_EXTENSION_NAME))
        {
            VkPhysicalDeviceFeatures2 supported{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &mesh };
            vkGetPhysicalDeviceFeatures2(mGpu, &supported);
            mMeshShaders = mesh.meshShader == VK_TRUE;
            if (mMeshShaders)
            {
                extensions.push_back(VK_EXT_MESH_SHADER_EXTENSION_NAME);
                mesh = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MESH_SHADER_FEATURES_EXT };
                mesh.meshShader = VK_TRUE;
                mesh.pNext = features.pNext;
                features.pNext = &mesh;
            }
        }

        // NVIDIA: the driver keeps the map from its machine code back to the SPIR-V lines, so a
        // GPU crash dump taken by Nsight Aftermath names the shader source line that faulted
        // (it writes the map only when Aftermath asks). No other diagnostics flag: they cost.
        VkPhysicalDeviceDiagnosticsConfigFeaturesNV diagnostics{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DIAGNOSTICS_CONFIG_FEATURES_NV };
        VkDeviceDiagnosticsConfigCreateInfoNV diagnosticsConfig{ VK_STRUCTURE_TYPE_DEVICE_DIAGNOSTICS_CONFIG_CREATE_INFO_NV };
        diagnosticsConfig.flags = VK_DEVICE_DIAGNOSTICS_CONFIG_ENABLE_SHADER_DEBUG_INFO_BIT_NV;
        if (hasDeviceExtension(VK_NV_DEVICE_DIAGNOSTICS_CONFIG_EXTENSION_NAME))
        {
            VkPhysicalDeviceFeatures2 supported{ VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &diagnostics };
            vkGetPhysicalDeviceFeatures2(mGpu, &supported);
            if (diagnostics.diagnosticsConfig == VK_TRUE)
            {
                extensions.push_back(VK_NV_DEVICE_DIAGNOSTICS_CONFIG_EXTENSION_NAME);
                diagnostics.pNext = features.pNext;
                features.pNext = &diagnostics;
                diagnosticsConfig.pNext = features.pNext;
                features.pNext = &diagnosticsConfig;
            }
        }

        VkDeviceCreateInfo create{ VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &features };
        create.queueCreateInfoCount = 1;
        create.pQueueCreateInfos = &queue;
        create.enabledExtensionCount = uint32_t(extensions.size());
        create.ppEnabledExtensionNames = extensions.data();
        const VkResult result = vkCreateDevice(mGpu, &create, nullptr, &mDevice);
        if (result != VK_SUCCESS)
        {
            error = "vkCreateDevice failed: VkResult " + std::to_string(int(result));
            return false;
        }
        volkLoadDevice(mDevice);
        vkGetDeviceQueue(mDevice, mQueueFamily, 0, &mQueue);
        if (checkpoints)
        {
            mDiagnostics.initialize(vkCmdSetCheckpointNV, vkGetQueueCheckpointDataNV);
        }
        if (mOptions.report)
        {
            mOptions.report(mDiagnostics.checkpointsEnabled() ? "GPU diagnostic checkpoints enabled" : "GPU diagnostic checkpoints unavailable");
        }
        refreshMemoryBudget();

        // Picked once and kept, so the pipeline never depends on the swapchain's life.
        uint32_t count = 0;
        vkGetPhysicalDeviceSurfaceFormatsKHR(mGpu, mSurface, &count, nullptr);
        std::vector<VkSurfaceFormatKHR> formats(count);
        vkGetPhysicalDeviceSurfaceFormatsKHR(mGpu, mSurface, &count, formats.data());
        if (formats.empty())
        {
            error = "the window offers no surface format";
            return false;
        }
        // The composite, the HUD and the UI write display values (sRGB encoded) themselves, so the
        // image must store them as they are: an 8-bit UNORM format in the sRGB colour space. An
        // sRGB format would encode them a second time (audit F8).
        bool found = false;
        for (const VkFormat wanted : { VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM })
        {
            for (const VkSurfaceFormatKHR& format : formats)
            {
                if (!found && format.format == wanted && format.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR)
                {
                    mSurfaceFormat = format;
                    found = true;
                }
            }
        }
        if (!found)
        {
            error = "the window offers no 8-bit UNORM sRGB surface format: colours would show encoded twice";
            return false;
        }
        return true;
    }

    bool createFrames(std::string& error)
    {
        // Fixed here, so the budget moving later cannot strand a staging buffer.
        mUploadBytesPerFrame = mMemoryBudget.uploadBytesPerFrame(FRAMES_IN_FLIGHT);

        VkCommandPoolCreateInfo pool{ VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
        pool.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        pool.queueFamilyIndex = mQueueFamily;
        VkCommandBufferAllocateInfo buffers{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
        buffers.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        buffers.commandBufferCount = FRAMES_IN_FLIGHT;

        bool ok = vkCreateCommandPool(mDevice, &pool, nullptr, &mCommandPool) == VK_SUCCESS;
        buffers.commandPool = mCommandPool;
        ok = ok && vkAllocateCommandBuffers(mDevice, &buffers, mCommands) == VK_SUCCESS;
        for (uint32_t i = 0; ok && i < FRAMES_IN_FLIGHT; ++i)
        {
            VkFenceCreateInfo fence{ VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
            fence.flags = VK_FENCE_CREATE_SIGNALED_BIT;
            VkSemaphoreCreateInfo semaphore{ VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
            ok = vkCreateFence(mDevice, &fence, nullptr, &mFences[i]) == VK_SUCCESS &&
                 vkCreateSemaphore(mDevice, &semaphore, nullptr, &mImageReady[i]) == VK_SUCCESS;
        }
        if (!ok)
        {
            error = "cannot create per-frame objects";
        }
        return ok;
    }

    VkShaderModule loadShader(const char* name, std::string& error)
    {
        const std::string path = mOptions.shaderDir + "/" + name + ".spv";
        std::ifstream file(path, std::ios::binary | std::ios::ate);
        const std::streamsize size = file ? std::streamsize(file.tellg()) : 0;
        if (size <= 0 || size % sizeof(uint32_t) != 0)
        {
            error = "cannot load " + path;
            return VK_NULL_HANDLE;
        }
        std::vector<uint32_t> code(size_t(size) / sizeof(uint32_t));
        file.seekg(0);
        file.read(reinterpret_cast<char*>(code.data()), size);

        VkShaderModuleCreateInfo create{ VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
        create.codeSize = size_t(size);
        create.pCode = code.data();
        VkShaderModule module = VK_NULL_HANDLE;
        if (vkCreateShaderModule(mDevice, &create, nullptr, &module) != VK_SUCCESS)
        {
            error = "cannot create a shader from " + path;
        }
        return module;
    }

    bool createPipeline(std::string& error)
    {
        VkPushConstantRange push{ VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(float) };
        VkPipelineLayoutCreateInfo layout{ VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
        layout.pushConstantRangeCount = 1;
        layout.pPushConstantRanges = &push;
        if (vkCreatePipelineLayout(mDevice, &layout, nullptr, &mPipelineLayout) != VK_SUCCESS)
        {
            error = "cannot create the pipeline layout";
            return false;
        }

        VkShaderModule vertex = loadShader("asrTestTriangleV", error);
        VkShaderModule fragment = vertex ? loadShader("asrTestTriangleF", error) : VK_NULL_HANDLE;
        if (!vertex || !fragment)
        {
            if (vertex)
            {
                vkDestroyShaderModule(mDevice, vertex, nullptr);
            }
            return false;
        }

        VkPipelineShaderStageCreateInfo stages[2] = { { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO },
                                                      { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO } };
        stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
        stages[0].module = vertex;
        stages[0].pName = "main";
        stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
        stages[1].module = fragment;
        stages[1].pName = "main";

        VkPipelineVertexInputStateCreateInfo vertexInput{ VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
        VkPipelineInputAssemblyStateCreateInfo assembly{ VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO };
        assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        VkPipelineViewportStateCreateInfo viewport{ VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
        viewport.viewportCount = 1;
        viewport.scissorCount = 1;
        VkPipelineRasterizationStateCreateInfo raster{ VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
        raster.polygonMode = VK_POLYGON_MODE_FILL;
        raster.cullMode = VK_CULL_MODE_NONE;
        raster.lineWidth = 1.f;
        VkPipelineMultisampleStateCreateInfo multisample{ VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
        multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        VkPipelineColorBlendAttachmentState attachment{};
        attachment.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
        VkPipelineColorBlendStateCreateInfo blend{ VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
        blend.attachmentCount = 1;
        blend.pAttachments = &attachment;
        const VkDynamicState dynamics[] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
        VkPipelineDynamicStateCreateInfo dynamic{ VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO };
        dynamic.dynamicStateCount = 2;
        dynamic.pDynamicStates = dynamics;
        VkPipelineRenderingCreateInfo rendering{ VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO };
        rendering.colorAttachmentCount = 1;
        rendering.pColorAttachmentFormats = &mSurfaceFormat.format;

        VkGraphicsPipelineCreateInfo create{ VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &rendering };
        create.stageCount = 2;
        create.pStages = stages;
        create.pVertexInputState = &vertexInput;
        create.pInputAssemblyState = &assembly;
        create.pViewportState = &viewport;
        create.pRasterizationState = &raster;
        create.pMultisampleState = &multisample;
        create.pColorBlendState = &blend;
        create.pDynamicState = &dynamic;
        create.layout = mPipelineLayout;
        const VkResult result = vkCreateGraphicsPipelines(mDevice, VK_NULL_HANDLE, 1, &create, nullptr, &mPipeline);

        vkDestroyShaderModule(mDevice, vertex, nullptr);
        vkDestroyShaderModule(mDevice, fragment, nullptr);
        if (result != VK_SUCCESS)
        {
            error = "vkCreateGraphicsPipelines failed: VkResult " + std::to_string(int(result));
            return false;
        }
        return true;
    }

    // Host memory that the main thread writes texture pixels into and the GPU copies
    // from. Not video memory, so the window of it the CPU can reach is kept for what
    // needs it, and the GPU reads the pixels once, as it copies them.
    bool createUploadRing(std::string& error)
    {
        const uint64_t bytes = mMemoryBudget.uploadRingBytes(FRAMES_IN_FLIGHT);
        if (!mMemoryBudget.reserve(MemoryCategory::Staging, bytes))
        {
            error = "the texture upload ring does not fit in its memory budget";
            return false;
        }
        VkBufferCreateInfo create{ VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
        create.size = bytes;
        create.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
        VmaAllocationCreateInfo allocation{};
        allocation.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST;
        allocation.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT | VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT;
        VmaAllocationInfo info{};
        if (vmaCreateBuffer(mAllocator, &create, &allocation, &mUploadRing.buffer, &mUploadRing.allocation, &info) != VK_SUCCESS)
        {
            mMemoryBudget.release(MemoryCategory::Staging, bytes);
            error = "cannot create the texture upload ring";
            return false;
        }
        mUploadRing.mapped = info.pMappedData;
        mUploadRing.size = bytes;
        mUploadPieceBytes = mMemoryBudget.uploadRingPieceBytes(FRAMES_IN_FLIGHT);
        mTextures.setUploadRing(static_cast<uint8_t*>(info.pMappedData), bytes, mUploadPieceBytes);
        // The scene's staging, one per frame in flight, at the size the scene store keeps a
        // frame's writes to: taken now, before texture encoding can claim the staging share.
        for (uint32_t i = 0; i < FRAMES_IN_FLIGHT; ++i)
        {
            if (!growBuffer(mSceneStaging[i], mUploadBytesPerFrame, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, MemoryCategory::Staging, "scene staging buffer"))
            {
                error = "cannot create the scene staging buffers";
                return false;
            }
        }
        return true;
    }

    bool createUI(std::string& error)
    {
        VmaVulkanFunctions functions{};
        VmaAllocatorCreateInfo allocator{};
        allocator.physicalDevice = mGpu;
        allocator.device = mDevice;
        allocator.instance = mInstance;
        allocator.vulkanApiVersion = VK_API_VERSION_1_3;
        allocator.flags = VMA_ALLOCATOR_CREATE_BUFFER_DEVICE_ADDRESS_BIT;
        // 64 MB blocks, not 256: a block goes back to the driver only once nothing in it is
        // left, and thousands of textures shrinking and growing stranded 1.4 GB in big blocks
        // that no limit of ours sees. Anything over half a block gets memory of its own.
        allocator.preferredLargeHeapBlockSize = 64ull * 1024 * 1024;
        allocator.pVulkanFunctions = &functions;
        if (vmaImportVulkanFunctionsFromVolk(&allocator, &functions) != VK_SUCCESS ||
            vmaCreateAllocator(&allocator, &mAllocator) != VK_SUCCESS)
        {
            error = "cannot create the memory allocator";
            return false;
        }
        if (!createUploadRing(error))
        {
            return false;
        }

        if (!createSamplers(1.f))
        {
            error = "cannot create the UI samplers";
            return false;
        }

        VkDescriptorSetLayoutBinding bindings[2]{};
        bindings[0].binding = 0;
        bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        bindings[0].descriptorCount = MAX_TEXTURES;
        // Vertex too: the stars' vertices read the clouds that hide them.
        bindings[0].stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_COMPUTE_BIT;
        bindings[1].binding = 1;
        bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
        bindings[1].descriptorCount = uint32_t(UISampler::Count);
        // Written, not immutable: RenderAnisotropicLevel replaces them (setAnisotropy()).
        bindings[1].stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_COMPUTE_BIT;

        // Partly bound: most slots hold nothing. Each frame in flight has its own set, changed
        // only once its previous frame has finished: see TextureSlotCopies. Update after bind
        // is what the device limits for an array this large are given for.
        const VkDescriptorBindingFlags bindingFlags[2] = {
            VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT | VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT, 0 };
        VkDescriptorSetLayoutBindingFlagsCreateInfo flags{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO };
        flags.bindingCount = 2;
        flags.pBindingFlags = bindingFlags;
        VkDescriptorSetLayoutCreateInfo layout{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, &flags };
        layout.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT;
        layout.bindingCount = 2;
        layout.pBindings = bindings;

        const VkDescriptorPoolSize sizes[2] = { { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, MAX_TEXTURES * FRAMES_IN_FLIGHT },
                                                { VK_DESCRIPTOR_TYPE_SAMPLER, uint32_t(UISampler::Count) * FRAMES_IN_FLIGHT } };
        VkDescriptorPoolCreateInfo pool{ VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
        pool.flags = VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT;
        pool.maxSets = FRAMES_IN_FLIGHT;
        pool.poolSizeCount = 2;
        pool.pPoolSizes = sizes;

        // World-space vertices to the window: see UI_WORLD_BIT and asrUIV.glsl.
        const VkPushConstantRange push{ VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(float) * 16 };
        VkPipelineLayoutCreateInfo pipelineLayout{ VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
        pipelineLayout.setLayoutCount = 1;
        pipelineLayout.pSetLayouts = &mUISetLayout;
        pipelineLayout.pushConstantRangeCount = 1;
        pipelineLayout.pPushConstantRanges = &push;

        if (vkCreateDescriptorSetLayout(mDevice, &layout, nullptr, &mUISetLayout) != VK_SUCCESS ||
            vkCreateDescriptorPool(mDevice, &pool, nullptr, &mUIPool) != VK_SUCCESS ||
            vkCreatePipelineLayout(mDevice, &pipelineLayout, nullptr, &mUIPipelineLayout) != VK_SUCCESS)
        {
            error = "cannot create the UI texture array";
            return false;
        }

        VkDescriptorSetLayout setLayouts[FRAMES_IN_FLIGHT];
        std::fill(setLayouts, setLayouts + FRAMES_IN_FLIGHT, mUISetLayout);
        VkDescriptorSetAllocateInfo set{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
        set.descriptorPool = mUIPool;
        set.descriptorSetCount = FRAMES_IN_FLIGHT;
        set.pSetLayouts = setLayouts;
        if (vkAllocateDescriptorSets(mDevice, &set, mUISets) != VK_SUCCESS)
        {
            error = "cannot allocate the texture arrays";
            return false;
        }
        writeSamplers();

        mUIVertexShader = loadShader("asrUIV", error);
        mUIFragmentShader = mUIVertexShader ? loadShader("asrUIF", error) : VK_NULL_HANDLE;
        return mUIVertexShader != VK_NULL_HANDLE && mUIFragmentShader != VK_NULL_HANDLE;
    }

    // The four samplers every texture is read through. The linear ones filter anisotropically
    // up to `anisotropy` (RenderAnisotropicLevel; 1 for none), as OpenGL's textures.
    bool createSamplers(float anisotropy)
    {
        const float level = std::clamp(anisotropy, 1.f, std::max(mMaxAnisotropy, 1.f));
        for (uint32_t i = 0; i < uint32_t(UISampler::Count); ++i)
        {
            const UISampler kind = UISampler(i);
            const bool nearest = kind == UISampler::NearestClamp || kind == UISampler::NearestWrap;
            const bool wrap = kind == UISampler::LinearWrap || kind == UISampler::NearestWrap;
            VkSamplerCreateInfo sampler{ VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
            sampler.magFilter = nearest ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
            sampler.minFilter = sampler.magFilter;
            sampler.mipmapMode = nearest ? VK_SAMPLER_MIPMAP_MODE_NEAREST : VK_SAMPLER_MIPMAP_MODE_LINEAR;
            sampler.addressModeU = wrap ? VK_SAMPLER_ADDRESS_MODE_REPEAT : VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
            sampler.addressModeV = sampler.addressModeU;
            sampler.addressModeW = sampler.addressModeU;
            sampler.maxLod = VK_LOD_CLAMP_NONE;
            sampler.anisotropyEnable = !nearest && level > 1.f ? VK_TRUE : VK_FALSE;
            sampler.maxAnisotropy = level;
            if (vkCreateSampler(mDevice, &sampler, nullptr, &mSamplers[i]) != VK_SUCCESS)
            {
                return false;
            }
        }
        mAnisotropy = level;
        return true;
    }

    // The samplers into every frame's texture set.
    void writeSamplers()
    {
        VkDescriptorImageInfo infos[uint32_t(UISampler::Count)]{};
        for (uint32_t i = 0; i < uint32_t(UISampler::Count); ++i)
        {
            infos[i].sampler = mSamplers[i];
        }
        VkWriteDescriptorSet writes[FRAMES_IN_FLIGHT]{};
        for (uint32_t i = 0; i < FRAMES_IN_FLIGHT; ++i)
        {
            writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            writes[i].dstSet = mUISets[i];
            writes[i].dstBinding = 1;
            writes[i].descriptorCount = uint32_t(UISampler::Count);
            writes[i].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
            writes[i].pImageInfo = infos;
        }
        vkUpdateDescriptorSets(mDevice, FRAMES_IN_FLIGHT, writes, 0, nullptr);
    }

    // A new RenderAnisotropicLevel: rare, so the GPU finishes what uses the old samplers and
    // every frame's set takes the new ones at once.
    bool setAnisotropy(float anisotropy)
    {
        const float level = std::clamp(anisotropy, 1.f, std::max(mMaxAnisotropy, 1.f));
        if (level == mAnisotropy)
        {
            return true;
        }
        if (!check(vkDeviceWaitIdle(mDevice), "wait for device"))
        {
            return false;
        }
        for (VkSampler& sampler : mSamplers)
        {
            vkDestroySampler(mDevice, sampler, nullptr);
            sampler = VK_NULL_HANDLE;
        }
        if (!createSamplers(level))
        {
            return false;
        }
        writeSamplers();
        return true;
    }

    // --- Scene setup ----------------------------------------------------------

    // A required buffer is counted even past the budget: scene tables and lists must grow with
    // what is already in the scene, or the renderer stops. The geometry that fills them waits for
    // room instead (createSceneChunk()), and textureLimit() falls so textures give memory back.
    bool createBufferObject(GpuBuffer& buffer, uint64_t bytes, VkBufferUsageFlags usage, const char* what, MemoryCategory category = MemoryCategory::Geometry,
                            bool required = false)
    {
        if (required && !mMemoryBudget.reserve(category, bytes))
        {
            mMemoryBudget.reserveAnyway(category, bytes);
        }
        else if (!required && !mMemoryBudget.reserve(category, bytes))
        {
            mError = mMemoryBudget.refusal(what, category, bytes);
            return false;
        }
        VkBufferCreateInfo create{ VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
        create.size = bytes;
        create.usage = usage | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
        VmaAllocationCreateInfo allocation{};
        allocation.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
        // Large scene buffers must return their memory when released, including when
        // tables shrink after a crowd leaves. Do not strand them in shared VMA blocks.
        if (bytes >= SCENE_CHUNK_BYTES)
        {
            allocation.flags |= VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT;
        }
        if (!check(vmaCreateBuffer(mAllocator, &create, &allocation, &buffer.buffer, &buffer.allocation, nullptr), what))
        {
            mMemoryBudget.release(category, bytes);
            return false;
        }
        VkBufferDeviceAddressInfo address{ VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO };
        address.buffer = buffer.buffer;
        buffer.address = vkGetBufferDeviceAddress(mDevice, &address);
        buffer.size = bytes;
        mLiveBuffers[buffer.address] = { bytes, what };
        return true;
    }

    void destroyBufferObject(GpuBuffer& buffer, MemoryCategory category = MemoryCategory::Geometry)
    {
        if (buffer.buffer != VK_NULL_HANDLE)
        {
            const auto live = mLiveBuffers.find(buffer.address);
            if (live != mLiveBuffers.end())
            {
                mFreedBuffers.emplace_back(live->first, live->second);
                if (mFreedBuffers.size() > 64)
                {
                    mFreedBuffers.pop_front();
                }
                mLiveBuffers.erase(live);
            }
            vmaDestroyBuffer(mAllocator, buffer.buffer, buffer.allocation);
            mMemoryBudget.release(category, buffer.size);
        }
        buffer = GpuBuffer();
    }

    uint64_t createSceneChunk(uint32_t index) override
    {
        GpuBuffer chunk;
        if (!createBufferObject(chunk, SCENE_CHUNK_BYTES, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, "scene geometry chunk"))
        {
            return 0;
        }
        if (mSceneChunks.size() <= index) mSceneChunks.resize(size_t(index) + 1);
        mSceneChunks[index] = chunk;
        return chunk.address;
    }

    void releaseSceneChunk(uint32_t index) override
    {
        // SceneStore already waited for every in-flight reference to retire.
        destroyBufferObject(mSceneChunks[index]);
    }

    // The one a thread of mPreparer made, or a new one.
    VkPipeline createComputePipeline(const char* name, std::string& error)
    {
        VkPipeline pipeline = VK_NULL_HANDLE;
        const auto make = [this](const char* shader, std::string& failure) { return makeComputePipeline(shader, failure); };
        return mPreparer.take(name, make, pipeline, error) ? pipeline : makeComputePipeline(name, error);
    }

    // Called from several threads at once: reads only what is set before createScene().
    VkPipeline makeComputePipeline(const char* name, std::string& error)
    {
        VkShaderModule module = loadShader(name, error);
        if (module == VK_NULL_HANDLE)
        {
            return VK_NULL_HANDLE;
        }
        VkComputePipelineCreateInfo create{ VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO };
        create.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        create.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        create.stage.module = module;
        create.stage.pName = "main";
        create.layout = mScenePipelineLayout;
        VkPipeline pipeline = VK_NULL_HANDLE;
        if (vkCreateComputePipelines(mDevice, VK_NULL_HANDLE, 1, &create, nullptr, &pipeline) != VK_SUCCESS)
        {
            error = std::string("cannot create the pipeline of ") + name;
        }
        vkDestroyShaderModule(mDevice, module, nullptr);
        return pipeline;
    }

    // Both scene raster pipelines: no vertex input, one color target, and depth on request.
    // What a scene raster pipeline draws into, and how.
    struct RasterSetup
    {
        std::vector<VkFormat> colors; // one per target
        bool depthTest = false;       // against the scene depth; culling is then dynamic
        bool depthWrite = false;
        bool additive = false;        // every target adds, as Mac OIT's accumulations do
        bool maxBlend = false;        // every target keeps the larger, as the selection mask
        bool alphaBlend = false;      // source over, as the HUD and the outlines
        bool depthFormat = false;     // a depth target is bound, though not tested
        bool depthEqualPasses = false; // as OpenGL's LEQUAL: at equal depth the later draw wins
        bool shadow = false;          // a shadow map: SHADOW_FORMAT, depth clamp, both sides; no fragment shader with a null name
        bool depthAlways = false;     // every fragment's depth is written, whatever was there
        bool colorsOff = false;       // the targets are bound but not written
        bool alphaOnly = false;       // only alpha is written (the water exclusion mask)
        float slopeBias = 0.f;        // depth bias times the triangle's depth slope (shadow casters: SHADOW_SLOPE_BIAS)
    };

    VkPipeline createSceneRasterPipeline(const char* vertexName, const char* fragmentName, VkFormat colorFormat, bool depth, std::string& error)
    {
        RasterSetup setup;
        setup.colors = { colorFormat };
        setup.depthTest = depth;
        setup.depthWrite = depth;
        return createSceneRasterPipeline(vertexName, fragmentName, setup, error);
    }

    VkPipeline createSceneRasterPipeline(const char* vertexName, const char* fragmentName, const RasterSetup& setup, std::string& error)
    {
        const bool depth = setup.depthTest;
        VkShaderModule vertex = loadShader(vertexName, error);
        VkShaderModule fragment = vertex && fragmentName ? loadShader(fragmentName, error) : VK_NULL_HANDLE;
        VkPipeline pipeline = VK_NULL_HANDLE;
        if (fragment || (vertex && !fragmentName))
        {
            VkPipelineShaderStageCreateInfo stages[2] = { { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO },
                                                          { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO } };
            // A name ending in M is a mesh shader (asrSceneVisibilityMesh.glsl): no vertex input.
            const bool meshStage = vertexName[strlen(vertexName) - 1] == 'M';
            stages[0].stage = meshStage ? VK_SHADER_STAGE_MESH_BIT_EXT : VK_SHADER_STAGE_VERTEX_BIT;
            stages[0].module = vertex;
            stages[0].pName = "main";
            stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
            stages[1].module = fragment;
            stages[1].pName = "main";

            VkPipelineVertexInputStateCreateInfo vertexInput{ VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
            VkPipelineInputAssemblyStateCreateInfo assembly{ VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO };
            assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
            VkPipelineViewportStateCreateInfo viewport{ VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
            viewport.viewportCount = 1;
            viewport.scissorCount = 1;
            VkPipelineRasterizationStateCreateInfo raster{ VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
            raster.polygonMode = VK_POLYGON_MODE_FILL;
            raster.cullMode = depth && !setup.shadow ? VK_CULL_MODE_BACK_BIT : VK_CULL_MODE_NONE; // OpenGL's shadows cast from both sides
            raster.depthClampEnable = setup.shadow;
            raster.depthBiasEnable = setup.slopeBias != 0.f;
            raster.depthBiasSlopeFactor = setup.slopeBias;
            raster.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
            raster.lineWidth = 1.f;
            VkPipelineMultisampleStateCreateInfo multisample{ VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
            multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
            VkPipelineDepthStencilStateCreateInfo depthStencil{ VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO };
            depthStencil.depthTestEnable = depth;
            depthStencil.depthWriteEnable = setup.depthWrite;
            depthStencil.depthCompareOp = setup.depthAlways ? VK_COMPARE_OP_ALWAYS
                                        : setup.depthEqualPasses ? VK_COMPARE_OP_GREATER_OR_EQUAL
                                                                 : VK_COMPARE_OP_GREATER; // reversed depth: nearer is larger
            std::vector<VkPipelineColorBlendAttachmentState> attachments(setup.colors.size());
            for (VkPipelineColorBlendAttachmentState& attachment : attachments)
            {
                attachment.colorWriteMask = setup.colorsOff ? 0 : setup.alphaOnly ? VK_COLOR_COMPONENT_A_BIT : VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
                if (setup.additive)
                {
                    attachment.blendEnable = VK_TRUE;
                    attachment.srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
                    attachment.dstColorBlendFactor = VK_BLEND_FACTOR_ONE;
                    attachment.colorBlendOp = VK_BLEND_OP_ADD;
                    attachment.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
                    attachment.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
                    attachment.alphaBlendOp = VK_BLEND_OP_ADD;
                }
                else if (setup.maxBlend)
                {
                    attachment.blendEnable = VK_TRUE;
                    attachment.srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
                    attachment.dstColorBlendFactor = VK_BLEND_FACTOR_ONE;
                    attachment.colorBlendOp = VK_BLEND_OP_MAX;
                    attachment.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
                    attachment.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
                    attachment.alphaBlendOp = VK_BLEND_OP_MAX;
                }
                else if (setup.alphaBlend)
                {
                    attachment.blendEnable = VK_TRUE;
                    attachment.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
                    attachment.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
                    attachment.colorBlendOp = VK_BLEND_OP_ADD;
                    attachment.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
                    attachment.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
                    attachment.alphaBlendOp = VK_BLEND_OP_ADD;
                }
            }
            VkPipelineColorBlendStateCreateInfo blend{ VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
            blend.attachmentCount = uint32_t(attachments.size());
            blend.pAttachments = attachments.data();
            // Double-sided lists turn culling off, with no pipelines just for that.
            const VkDynamicState dynamics[] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_CULL_MODE };
            VkPipelineDynamicStateCreateInfo dynamic{ VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO };
            dynamic.dynamicStateCount = depth && !setup.shadow ? 3 : 2;
            dynamic.pDynamicStates = dynamics;
            VkPipelineRenderingCreateInfo rendering{ VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO };
            rendering.colorAttachmentCount = uint32_t(setup.colors.size());
            rendering.pColorAttachmentFormats = setup.colors.data();
            rendering.depthAttachmentFormat = setup.shadow ? SHADOW_FORMAT : depth || setup.depthFormat ? DEPTH_FORMAT : VK_FORMAT_UNDEFINED;

            VkGraphicsPipelineCreateInfo create{ VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &rendering };
            create.stageCount = fragment ? 2 : 1;
            create.pStages = stages;
            create.pVertexInputState = meshStage ? nullptr : &vertexInput;
            create.pInputAssemblyState = meshStage ? nullptr : &assembly;
            create.pViewportState = &viewport;
            create.pRasterizationState = &raster;
            create.pMultisampleState = &multisample;
            create.pDepthStencilState = &depthStencil;
            create.pColorBlendState = &blend;
            create.pDynamicState = &dynamic;
            create.layout = mScenePipelineLayout;
            if (vkCreateGraphicsPipelines(mDevice, VK_NULL_HANDLE, 1, &create, nullptr, &pipeline) != VK_SUCCESS)
            {
                error = std::string("cannot create the pipeline of ") + vertexName;
            }
        }
        if (vertex)
        {
            vkDestroyShaderModule(mDevice, vertex, nullptr);
        }
        if (fragment)
        {
            vkDestroyShaderModule(mDevice, fragment, nullptr);
        }
        return pipeline;
    }

    bool createScene(std::string& error)
    {
        mWaterFroth = loadWaterFroth(mTextures, mOptions.shaderDir);
        mAntialias.tables = loadAntialiasTables(mTextures, mOptions.shaderDir);
        // Visibility, the contact mask, the selection tiles (2), then depth, which the pyramid reads, then Mac OIT's
        // moments, tail depth, colour and weights, the lit image and the scene colour, the
        // selection mask, then the sky's tables written (11 to 14) and read (15 to 18), then
        // bloom's atlas (19).
        VkDescriptorSetLayoutBinding bindings[SCENE_IMAGE_BINDINGS]{};
        for (uint32_t i = 0; i < SCENE_IMAGE_BINDINGS; ++i)
        {
            bindings[i].binding = i;
            bindings[i].descriptorType = sceneBindingSampled(i) ? VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
            bindings[i].descriptorCount = 1;
            bindings[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
        }
        VkDescriptorSetLayoutCreateInfo layout{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
        layout.bindingCount = SCENE_IMAGE_BINDINGS;
        layout.pBindings = bindings;

        // Far resolves reuse bindings 6, 7 and 9. Update only a completed slot's set.
        // SMAA's sets are a slot's own too: its images come and go with the setting.
        constexpr uint32_t setsNeeded = 1 + 2 * FRAMES_IN_FLIGHT;
        const VkDescriptorPoolSize sizes[2] = { { VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, setsNeeded * (SCENE_IMAGE_BINDINGS - SCENE_SAMPLED_BINDINGS) },
                                                { VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, setsNeeded * SCENE_SAMPLED_BINDINGS } };
        VkDescriptorPoolCreateInfo pool{ VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
        pool.maxSets = setsNeeded;
        pool.poolSizeCount = 2;
        pool.pPoolSizes = sizes;

        if (vkCreateDescriptorSetLayout(mDevice, &layout, nullptr, &mSceneSetLayout) != VK_SUCCESS ||
            vkCreateDescriptorPool(mDevice, &pool, nullptr, &mScenePool) != VK_SUCCESS)
        {
            error = "cannot create the scene descriptors";
            return false;
        }

        VkDescriptorSetAllocateInfo set{ VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
        set.descriptorPool = mScenePool;
        set.descriptorSetCount = 1;
        set.pSetLayouts = &mSceneSetLayout;
        const VkDescriptorSetLayout sets[2] = { mUISetLayout, mSceneSetLayout };
        const VkPushConstantRange push{ scenePushStages(),0, sizeof(ScenePush) };
        VkPipelineLayoutCreateInfo pipelineLayout{ VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
        pipelineLayout.setLayoutCount = 2;
        pipelineLayout.pSetLayouts = sets;
        pipelineLayout.pushConstantRangeCount = 1;
        pipelineLayout.pPushConstantRanges = &push;
        if (vkAllocateDescriptorSets(mDevice, &set, &mSceneSet) != VK_SUCCESS ||
            vkCreatePipelineLayout(mDevice, &pipelineLayout, nullptr, &mScenePipelineLayout) != VK_SUCCESS)
        {
            error = "cannot create the scene pipeline layout";
            return false;
        }
        mPreparer.start(startupComputeShaders(mMeshShaders),
                        [this](const char* name, std::string& failure) { return makeComputePipeline(name, failure); });
        // The longest drawing shaders, made here while the threads work on the rest.
        if (!createMacOITPipelines(error))
        {
            return false;
        }

        for (auto& farSet : mMacOIT.farSets)
        {
            if (vkAllocateDescriptorSets(mDevice, &set, &farSet) != VK_SUCCESS)
            {
                error = "cannot allocate Mac OIT far descriptors";
                return false;
            }
        }
        for (auto& smaaSet : mAntialias.sets)
        {
            if (vkAllocateDescriptorSets(mDevice, &set, &smaaSet) != VK_SUCCESS)
            {
                error = "cannot allocate antialiasing descriptors";
                return false;
            }
        }
        for (uint32_t i = 0; i < AntialiasProgramCount; ++i)
        {
            mAntialias.pipelines[i] = createComputePipeline(ANTIALIAS_SHADERS[i], error);
            if (mAntialias.pipelines[i] == VK_NULL_HANDLE)
            {
                return false;
            }
        }
        mCullPipeline = createComputePipeline("asrSceneCullC", error);
        mPyramidPipeline = mCullPipeline ? createComputePipeline("asrScenePyramidC", error) : VK_NULL_HANDLE;
        mClassifyPipeline = mPyramidPipeline ? createComputePipeline("asrSceneClassifyC", error) : VK_NULL_HANDLE;
        mLightTilesPipeline = mClassifyPipeline ? createComputePipeline("asrLightTilesC", error) : VK_NULL_HANDLE;
        mResolvePipelines[0] = mLightTilesPipeline ? createComputePipeline("asrSceneResolveSkyC", error) : VK_NULL_HANDLE;
        mResolvePipelines[1] = mResolvePipelines[0] ? createComputePipeline("asrSceneResolveSurfaceC", error) : VK_NULL_HANDLE;
        mResolvePipelines[2] = mResolvePipelines[1] ? createComputePipeline("asrSceneResolveTerrainC", error) : VK_NULL_HANDLE;
        static_assert(RESOLVE_KINDS == 3, "a pipeline per kind");
        mSunShadowPipelines[0] = mResolvePipelines[2] ? createComputePipeline("asrSunShadowSurfaceC", error) : VK_NULL_HANDLE;
        mSunShadowPipelines[1] = mSunShadowPipelines[0] ? createComputePipeline("asrSunShadowTerrainC", error) : VK_NULL_HANDLE;
        mSunShadowBlurPipeline = mSunShadowPipelines[1] ? createComputePipeline("asrSunShadowBlurC", error) : VK_NULL_HANDLE;
        mAmbientOcclusionPipeline = mSunShadowBlurPipeline ? createComputePipeline("asrAmbientOcclusionC", error) : VK_NULL_HANDLE;
        mWakePipeline = mAmbientOcclusionPipeline ? createComputePipeline("asrWaterWakeC", error) : VK_NULL_HANDLE;
        mImpactPipeline = mWakePipeline ? createComputePipeline("asrWaterImpactC", error) : VK_NULL_HANDLE;
        mWaterPipeline = mImpactPipeline ? createComputePipeline("asrWaterC", error) : VK_NULL_HANDLE;
        if (mWaterPipeline)
        {
            RasterSetup exclusion;
            exclusion.colors = { COLOR_FORMAT }; // the refraction copy's alpha
            exclusion.alphaOnly = true;
            mWaterExclusionPipeline = createSceneRasterPipeline("asrWaterExclusionV", "asrWaterExclusionF", exclusion, error);
            mWaterPipeline = mWaterExclusionPipeline ? mWaterPipeline : VK_NULL_HANDLE;
        }
        mVisibilityPipeline = mWaterPipeline ? createSceneRasterPipeline(mMeshShaders ? "asrSceneVisibilityM" : "asrSceneVisibilityV",
                                                                         mMeshShaders ? "asrSceneVisibilityMeshF" : "asrSceneVisibilityF", VISIBILITY_FORMAT, true, error)
                                             : VK_NULL_HANDLE;
        mMaskedPipeline = mVisibilityPipeline ? createSceneRasterPipeline(mMeshShaders ? "asrSceneMaskedM" : "asrSceneMaskedV",
                                                                          mMeshShaders ? "asrSceneMaskedMeshF" : "asrSceneMaskedF", VISIBILITY_FORMAT, true, error)
                                              : VK_NULL_HANDLE;
        mMeshArgumentsPipeline = mMaskedPipeline && mMeshShaders ? createComputePipeline("asrMeshArgumentsC", error) : VK_NULL_HANDLE;
        mMaskedPipeline = !mMeshShaders || mMeshArgumentsPipeline ? mMaskedPipeline : VK_NULL_HANDLE;
        mCompositePipeline = mMaskedPipeline ? createSceneRasterPipeline("asrSceneCompositeV", "asrSceneCompositeF", mSurfaceFormat.format, false, error) : VK_NULL_HANDLE;
        mBloomPipeline = mCompositePipeline ? createComputePipeline("asrSceneBloomC", error) : VK_NULL_HANDLE;
        mSkinPipeline = mBloomPipeline ? createComputePipeline("asrSceneSkinC", error) : VK_NULL_HANDLE;
        mTextureMipPipeline = mSkinPipeline ? createComputePipeline("asrTextureMipC", error) : VK_NULL_HANDLE;
        mEncodeBC1Pipeline = mTextureMipPipeline ? createComputePipeline("asrEncodeBC1C", error) : VK_NULL_HANDLE;
        mEncodeBC45Pipeline = mEncodeBC1Pipeline ? createComputePipeline("asrEncodeBC45C", error) : VK_NULL_HANDLE;
        mEncodeBC7Pipeline = mEncodeBC45Pipeline ? createComputePipeline("asrEncodeBC7C", error) : VK_NULL_HANDLE;
        if (!mEncodeBC7Pipeline || !createOverlayPipelines(error) || !createSky(error) || !createShadows(error) || !createProbes(error) || !createWaterSpectrum(error))
        {
            return false;
        }

        declareSceneGraph(mGraph);
        setPassBodies();
        mResultImages[ResultVisibility] = &mVisibilityImage;
        mResultImages[ResultDepth] = &mDepthImage;
        mResultImages[ResultSunShadow] = &mSunShadow;
        mResultImages[ResultShadowCache] = &mShadowCache;
        mResultImages[ResultSunShadowMask] = &mContactMask;
        mResultImages[ResultSunShadowScreen] = &mSunShadowScreen;
        mResultImages[ResultSunShadowBlur] = &mSunShadowBlur;
        mResultImages[ResultSurfaceNormals] = &mSurfaceNormals;
        mResultImages[ResultAmbientOcclusion] = &mAmbientOcclusion;
        mResultImages[ResultAmbientOcclusionBlur] = &mAmbientOcclusionBlur;
        mResultImages[ResultSceneColor] = &mSceneColorImage;
        mResultImages[ResultBloom] = &mBloomImage;
        mResultImages[ResultMacOITMoments] = &mMacOIT.moments;
        mResultImages[ResultMacOITTailDepth] = &mMacOIT.tailDepth;
        mResultImages[ResultMacOITColor] = &mMacOIT.color;
        mResultImages[ResultMacOITWeights] = &mMacOIT.weights;
        mResultImages[ResultMacOITFarColor] = &mMacOIT.farColor;
        mResultImages[ResultMacOITFarWeights] = &mMacOIT.farWeights;
        mResultImages[ResultSelectionMask] = &mSelectionMask;
        mResultImages[ResultSelectionTiles] = &mSelectionTiles;
        mResultImages[ResultUIDepth] = &mUIDepth;
        mResultImages[ResultTransmittanceLut] = &mSky.transmittance;
        mResultImages[ResultMultiscatterLut] = &mSky.multiscatter;
        mResultImages[ResultSkyViewLut] = &mSky.skyView;
        mResultImages[ResultAerialLut] = &mSky.aerial;

        VkQueryPoolCreateInfo queries{ VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO };
        queries.queryType = VK_QUERY_TYPE_TIMESTAMP;
        queries.queryCount = (MAX_TIMED_PASSES + 1) * FRAMES_IN_FLIGHT;
        if (vkCreateQueryPool(mDevice, &queries, nullptr, &mSceneQueries) != VK_SUCCESS)
        {
            error = "cannot create the scene timers";
            return false;
        }
        VkPhysicalDeviceProperties properties;
        vkGetPhysicalDeviceProperties(mGpu, &properties);
        mTimestampMilliseconds = properties.limits.timestampPeriod * 1e-6f;

        const VkBufferUsageFlags viewUsage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
        for (uint32_t i = 0; i < FRAMES_IN_FLIGHT; ++i)
        {
            if (!growBuffer(mSceneViews[i], sizeof(GpuSceneView) + sizeof(GpuAtmosphere), viewUsage, MemoryCategory::Staging, "scene view") ||
                !growBuffer(mSceneReadback[i], sizeof(GpuSceneCounts), VK_BUFFER_USAGE_TRANSFER_DST_BIT, MemoryCategory::Staging, "scene readback", true) ||
                !growBuffer(mFeedbackReadback[i], FEEDBACK_BYTES, VK_BUFFER_USAGE_TRANSFER_DST_BIT, MemoryCategory::Staging, "texture feedback readback", true))
            {
                error = mError;
                return false;
            }
        }
        if (!growBuffer(mSceneCountsTemplate, sizeof(GpuSceneCounts), VK_BUFFER_USAGE_TRANSFER_SRC_BIT, MemoryCategory::Staging, "scene draw template") ||
            !createBufferObject(mSceneCounts, sizeof(GpuSceneCounts),
                                VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                                "scene draw counts") ||
            !createBufferObject(mTextureFeedback, FEEDBACK_BYTES,
                                VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT, "texture feedback"))
        {
            error = mError;
            return false;
        }
        const GpuSceneCounts counts = sceneCountsTemplate();
        memcpy(mSceneCountsTemplate.mapped, &counts, sizeof(counts));
        vmaFlushAllocation(mAllocator, mSceneCountsTemplate.allocation, 0, sizeof(counts));
        return true;
    }

    // At the scene's size, or at `size` when one is given; a volume when depth is above 1.
    bool createTarget(TargetImage& target, VkFormat format, VkImageUsageFlags usage, VkImageAspectFlags aspect, uint32_t pixelBytes, const char* what,
                      VkExtent2D size = {}, uint32_t depth = 1)
    {
        const VkExtent2D extent = size.width != 0 ? size : mSceneExtent;
        // The screen cannot wait for room: count it anyway, and textures shrink to give it back.
        const uint64_t bytes = uint64_t(extent.width) * extent.height * depth * pixelBytes;
        mMemoryBudget.reserveAnyway(MemoryCategory::RenderTargets, bytes);
        VkImageCreateInfo image{ VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
        image.imageType = depth > 1 ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D;
        image.format = format;
        image.extent = { extent.width, extent.height, depth };
        image.mipLevels = 1;
        image.arrayLayers = 1;
        image.samples = VK_SAMPLE_COUNT_1_BIT;
        image.tiling = VK_IMAGE_TILING_OPTIMAL;
        image.usage = usage;
        VmaAllocationCreateInfo allocation{};
        allocation.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
        allocation.flags = VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT;
        if (!check(vmaCreateImage(mAllocator, &image, &allocation, &target.image, &target.allocation, nullptr), what))
        {
            mMemoryBudget.release(MemoryCategory::RenderTargets, bytes);
            return false;
        }
        target.bytes = bytes;
        VkImageViewCreateInfo view{ VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
        view.image = target.image;
        view.viewType = depth > 1 ? VK_IMAGE_VIEW_TYPE_3D : VK_IMAGE_VIEW_TYPE_2D;
        view.format = format;
        view.subresourceRange = { aspect, 0, 1, 0, 1 };
        return check(vkCreateImageView(mDevice, &view, nullptr, &target.view), what);
    }

    // Sun and moon shadows (see asrscene.h): the views the fit pass writes, kept between
    // frames, and the pipelines. The maps are made with the scene targets: createSunShadow().
    bool createShadows(std::string& error)
    {
        // Depth only. Casters move away from the light (depth 1) by their slope (asrShadow.glsl's bias).
        RasterSetup setup;
        setup.depthTest = true;
        setup.depthWrite = true;
        setup.shadow = true;
        setup.slopeBias = -SHADOW_SLOPE_BIAS;
        mShadowFitPipeline = createComputePipeline("asrShadowFitC", error);
        mShadowPipeline = mShadowFitPipeline ? createSceneRasterPipeline(mMeshShaders ? "asrShadowM" : "asrShadowV", nullptr, setup, error) : VK_NULL_HANDLE;
        mShadowMaskedPipeline = mShadowPipeline ? createSceneRasterPipeline(mMeshShaders ? "asrShadowMaskedM" : "asrShadowMaskedV", "asrShadowMaskedF", setup, error) : VK_NULL_HANDLE;
        RasterSetup shift;
        shift.depthTest = true;
        shift.depthWrite = true;
        shift.shadow = true;
        shift.depthAlways = true; // every texel written, from the cache or empty
        mShadowShiftPipeline = mShadowMaskedPipeline ? createSceneRasterPipeline("asrShadowShiftV", "asrShadowShiftF", shift, error) : VK_NULL_HANDLE;
        mShadowReceiversPipeline = mShadowShiftPipeline ? createComputePipeline("asrShadowReceiversC", error) : VK_NULL_HANDLE;
        mShadowDemandPipeline = mShadowReceiversPipeline ? createComputePipeline("asrShadowDemandC", error) : VK_NULL_HANDLE;
        mContactSetupPipeline = mShadowDemandPipeline ? createComputePipeline("asrContactSetupC", error) : VK_NULL_HANDLE;
        mContactShadowsPipeline = mContactSetupPipeline ? createComputePipeline("asrContactShadowsC", error) : VK_NULL_HANDLE;
        if (!mContactShadowsPipeline ||
            !createBufferObject(mShadowViews, sizeof(GpuShadowViews), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, "shadow views",
                                MemoryCategory::Shadows, true) ||
            !createBufferObject(mContactShadows, CONTACT_SHADOWS_BYTES, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT,
                                "contact shadows", MemoryCategory::Shadows, true) ||
            !createLightViews())
        {
            return false;
        }
        for (MappedBuffer& spheres : mShadowDirty)
        {
            if (!growBuffer(spheres, SHADOW_MAX_DIRTY * 16, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                            MemoryCategory::Staging, "shadow dirty spheres"))
            {
                return false;
            }
        }
        return true;
    }

    // The working map and the static cache, `size` texels across (shadowMapSize()); remade
    // when the size changes, with the scene targets, so the scene set names them. Nothing is
    // cached in new maps: the fit redraws every cascade (mShadowReset).
    bool createSunShadow(uint32_t size)
    {
        const VkImageUsageFlags read = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        const VkImageUsageFlags cache = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        if (!createShadowArray(mSunShadow, size, SHADOW_FORMAT, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | read, "sun shadow") ||
            !createShadowArray(mShadowCache, size, SHADOW_FORMAT, cache, "shadow cache"))
        {
            return false;
        }
        mSunShadowSize = size;
        mShadowReset = true;
        return true;
    }

    // Reflection probes: fixed sizes, made once. Counted as Probes.
    bool createProbes(std::string& error)
    {
        static constexpr VkFormat formats[PROBE_PLANES + 1] = { VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R32_SFLOAT, DEPTH_FORMAT };
        RasterSetup setup;
        setup.colors = { formats[0], formats[1], formats[2] };
        setup.depthTest = setup.depthWrite = true;
        mProbeCullPipeline = createComputePipeline("asrProbeCullC", error);
        mProbePipeline = mProbeCullPipeline ? createSceneRasterPipeline("asrProbeV", "asrProbeF", setup, error) : VK_NULL_HANDLE;
        RasterSetup shadowSetup; // depth alone; the fragment's discard cuts masked casters out
        shadowSetup.depthTest = shadowSetup.depthWrite = true;
        mProbeShadowPipeline = mProbePipeline ? createSceneRasterPipeline("asrProbeV", "asrProbeF", shadowSetup, error) : VK_NULL_HANDLE;
        mProbeLightPipeline = mProbeShadowPipeline ? createComputePipeline("asrProbeLightC", error) : VK_NULL_HANDLE;
        if (!mProbeLightPipeline)
        {
            return false;
        }
        bool made = createBufferObject(mProbeWork, PROBE_WORK_BYTES,
                                       VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                       "probes", MemoryCategory::Probes, true);
        for (MappedBuffer& view : mProbeViews)
        {
            made = made && growBuffer(view, sizeof(GpuProbes), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                                      MemoryCategory::Staging, "probe view");
        }
        made = made && createProbeImage(mProbeAtlas, VK_FORMAT_R16G16B16A16_SFLOAT, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                                        { PROBE_ATLAS_WIDTH, PROBE_ATLAS_HEIGHT }, 1, 8);
        made = made && createProbeImage(mProbeShadows, DEPTH_FORMAT, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                                        { PROBE_SHADOW_SIZE, PROBE_SHADOW_SIZE }, PROBE_SHADOW_MAPS, 4);
        for (uint32_t i = 0; i <= PROBE_PLANES; ++i)
        {
            const VkImageUsageFlags usage = i == PROBE_PLANES ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT
                                                              : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
            made = made && createProbeImage(mProbeTargets[i], formats[i], usage, { PROBE_FACE, PROBE_FACE }, 6, 4);
        }
        if (!made)
        {
            error = mError;
        }
        return made;
    }

    bool createProbeImage(TargetImage& target, VkFormat format, VkImageUsageFlags usage, VkExtent2D size, uint32_t layers, uint32_t texelBytes)
    {
        const uint64_t bytes = uint64_t(size.width) * size.height * layers * texelBytes;
        mMemoryBudget.reserveAnyway(MemoryCategory::Probes, bytes);
        VkImageCreateInfo image{ VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
        image.imageType = VK_IMAGE_TYPE_2D;
        image.format = format;
        image.extent = { size.width, size.height, 1 };
        image.mipLevels = 1;
        image.arrayLayers = layers;
        image.samples = VK_SAMPLE_COUNT_1_BIT;
        image.tiling = VK_IMAGE_TILING_OPTIMAL;
        image.usage = usage;
        VmaAllocationCreateInfo allocation{};
        allocation.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
        if (!check(vmaCreateImage(mAllocator, &image, &allocation, &target.image, &target.allocation, nullptr), "probe image"))
        {
            mMemoryBudget.release(MemoryCategory::Probes, bytes);
            return false;
        }
        target.bytes = bytes;
        VkImageViewCreateInfo view{ VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
        view.image = target.image;
        view.viewType = layers > 1 ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
        view.format = format;
        view.subresourceRange = { VkImageAspectFlags(format == DEPTH_FORMAT ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT), 0, 1, 0, layers };
        return check(vkCreateImageView(mDevice, &view, nullptr, &target.view), "probe image");
    }

    void destroyProbes()
    {
        const auto destroy = [this](TargetImage& target)
        {
            if (target.view != VK_NULL_HANDLE)
            {
                vkDestroyImageView(mDevice, target.view, nullptr);
            }
            if (target.image != VK_NULL_HANDLE)
            {
                vmaDestroyImage(mAllocator, target.image, target.allocation);
                mMemoryBudget.release(MemoryCategory::Probes, target.bytes);
            }
            target = TargetImage();
        };
        destroy(mProbeAtlas);
        destroy(mProbeShadows);
        for (TargetImage& target : mProbeTargets)
        {
            destroy(target);
        }
        for (MappedBuffer& view : mProbeViews)
        {
            destroyBuffer(view, MemoryCategory::Staging);
        }
        destroyBufferObject(mProbeWork, MemoryCategory::Probes);
        for (VkPipeline* pipeline : { &mProbeCullPipeline, &mProbePipeline, &mProbeShadowPipeline, &mProbeLightPipeline })
        {
            vkDestroyPipeline(mDevice, *pipeline, nullptr);
            *pipeline = VK_NULL_HANDLE;
        }
    }

    // One probe captured when one is due, then it and a few others lit (asrprobes.h).
    bool passProbes()
    {
        VkCommandBuffer commands = mRecordCommands;
        const auto toLayout = [commands](const TargetImage& target, VkImageAspectFlags aspect, VkImageLayout layout)
        {
            VkImageMemoryBarrier2 barrier{ VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2 };
            barrier.srcStageMask = barrier.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
            barrier.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
            barrier.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
            barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED; // what was there is not kept
            barrier.newLayout = layout;
            barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            barrier.image = target.image;
            barrier.subresourceRange = { aspect, 0, 1, 0, VK_REMAINING_ARRAY_LAYERS };
            VkDependencyInfo dependency{ VK_STRUCTURE_TYPE_DEPENDENCY_INFO };
            dependency.imageMemoryBarrierCount = 1;
            dependency.pImageMemoryBarriers = &barrier;
            vkCmdPipelineBarrier2(commands, &dependency);
        };
        if (mProbeAtlas.fresh)
        {
            mProbeAtlas.fresh = false;
            toLayout(mProbeAtlas, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
        }
        const VkDescriptorSet sets[2] = { mUISets[mRecordSlot], mSceneSet };
        vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_COMPUTE, mScenePipelineLayout, 0, 2, sets, 0, nullptr);
        constexpr VkAccessFlags2 storage = VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
        // Lists what the capture (phase 0) or the shadow maps (PROBE_CULL_SHADOWS) draw.
        const auto cull = [&](uint32_t phase)
        {
            vkCmdFillBuffer(commands, mProbeWork.buffer, 0, PROBE_HARMONICS, 0);
            memoryBarrier(commands, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, storage);
            vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, mProbeCullPipeline);
            mScenePush.phase = phase;
            pushScene(commands);
            vkCmdDispatch(commands, (mSceneInstanceEnd + 63) / 64, 1, 1);
            memoryBarrier(commands, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, storage,
                          VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT | VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT,
                          VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_READ_BIT);
        };
        if (mProbeFrame.capture != PROBE_NONE)
        {
            cull(0);
            VkRenderingAttachmentInfo attachments[PROBE_PLANES + 1];
            for (uint32_t i = 0; i <= PROBE_PLANES; ++i)
            {
                const bool depth = i == PROBE_PLANES;
                toLayout(mProbeTargets[i], depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_GENERAL);
                attachments[i] = { VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO };
                attachments[i].imageView = mProbeTargets[i].view;
                attachments[i].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
                attachments[i].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR; // to 0: nothing there, the far depth
                attachments[i].storeOp = depth ? VK_ATTACHMENT_STORE_OP_DONT_CARE : VK_ATTACHMENT_STORE_OP_STORE;
            }
            VkRenderingInfo rendering{ VK_STRUCTURE_TYPE_RENDERING_INFO };
            rendering.renderArea = { { 0, 0 }, { PROBE_FACE, PROBE_FACE } };
            rendering.layerCount = 6;
            rendering.colorAttachmentCount = PROBE_PLANES;
            rendering.pColorAttachments = attachments;
            rendering.pDepthAttachment = &attachments[PROBE_PLANES];
            vkCmdBeginRendering(commands, &rendering);
            const VkViewport viewport{ 0.f, 0.f, float(PROBE_FACE), float(PROBE_FACE), 0.f, 1.f };
            const VkRect2D scissor{ { 0, 0 }, { PROBE_FACE, PROBE_FACE } };
            vkCmdSetViewport(commands, 0, 1, &viewport);
            vkCmdSetScissor(commands, 0, 1, &scissor);
            vkCmdSetCullMode(commands, VK_CULL_MODE_NONE);
            vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, mScenePipelineLayout, 0, 2, sets, 0, nullptr);
            vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, mProbePipeline);
            vkCmdDrawIndirect(commands, mProbeWork.buffer, 0, 1, sizeof(GpuDrawArguments));
            vkCmdEndRendering(commands);

            memoryBarrier(commands, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                          VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT);
            for (uint32_t i = 0; i < PROBE_PLANES; ++i)
            {
                VkBufferImageCopy region{};
                region.bufferOffset = probePlaneOffset(mProbeFrame.capture, i);
                region.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 6 };
                region.imageExtent = { PROBE_FACE, PROBE_FACE, 1 };
                vkCmdCopyImageToBuffer(commands, mProbeTargets[i].image, VK_IMAGE_LAYOUT_GENERAL, mProbeWork.buffer, 1, &region);
            }
            memoryBarrier(commands, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, storage);
        }
        if (mProbeFrame.shadow != PROBE_NONE)
        {
            // The capture's draw may still be reading the list.
            memoryBarrier(commands, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_WRITE_BIT, VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                          VK_ACCESS_2_TRANSFER_WRITE_BIT);
            cull(PROBE_CULL_SHADOWS);
            toLayout(mProbeShadows, VK_IMAGE_ASPECT_DEPTH_BIT, VK_IMAGE_LAYOUT_GENERAL);
            VkRenderingAttachmentInfo depth{ VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO };
            depth.imageView = mProbeShadows.view;
            depth.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
            depth.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR; // to 0, the farthest from the light
            depth.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            VkRenderingInfo rendering{ VK_STRUCTURE_TYPE_RENDERING_INFO };
            rendering.renderArea = { { 0, 0 }, { PROBE_SHADOW_SIZE, PROBE_SHADOW_SIZE } };
            rendering.layerCount = PROBE_SHADOW_MAPS;
            rendering.pDepthAttachment = &depth;
            vkCmdBeginRendering(commands, &rendering);
            const VkViewport viewport{ 0.f, 0.f, float(PROBE_SHADOW_SIZE), float(PROBE_SHADOW_SIZE), 0.f, 1.f };
            vkCmdSetViewport(commands, 0, 1, &viewport);
            vkCmdSetScissor(commands, 0, 1, &rendering.renderArea);
            vkCmdSetCullMode(commands, VK_CULL_MODE_NONE);
            vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, mScenePipelineLayout, 0, 2, sets, 0, nullptr);
            vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, mProbeShadowPipeline);
            vkCmdDrawIndirect(commands, mProbeWork.buffer, 0, 1, sizeof(GpuDrawArguments));
            vkCmdEndRendering(commands);
            memoryBarrier(commands, VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT, VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                          VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT);
            VkBufferImageCopy region{};
            region.bufferOffset = PROBE_SHADOWS;
            region.imageSubresource = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, PROBE_SHADOW_MAPS };
            region.imageExtent = { PROBE_SHADOW_SIZE, PROBE_SHADOW_SIZE, 1 };
            vkCmdCopyImageToBuffer(commands, mProbeShadows.image, VK_IMAGE_LAYOUT_GENERAL, mProbeWork.buffer, 1, &region);
            memoryBarrier(commands, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, storage);
        }
        vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, mProbeLightPipeline);
        if (mProbeFrame.shadow != PROBE_NONE)
        {
            mScenePush.list = mProbeFrame.shadow;
            mScenePush.phase = PROBE_LEVELS + 2;
            pushScene(commands);
            vkCmdDispatch(commands, PROBE_FACE / 8, PROBE_FACE / 8 * 6, 1);
            memoryBarrier(commands, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, storage, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, storage);
        }
        if (mProbeFrame.capture != PROBE_NONE)
        {
            // The capture's blurred distances, which nothing else in this pass reads.
            mScenePush.list = mProbeFrame.capture;
            mScenePush.phase = PROBE_LEVELS + 1;
            pushScene(commands);
            vkCmdDispatch(commands, PROBE_DEPTH / 8, PROBE_DEPTH / 8, 1);
        }
        for (uint32_t level = 0; level <= PROBE_LEVELS; ++level)
        {
            if (level > 0)
            {
                memoryBarrier(commands, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, storage, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, storage);
            }
            const uint32_t groups = level == PROBE_LEVELS ? 1 : std::max(PROBE_LEVEL0 >> level, 8u) / 8;
            for (uint32_t i = 0; i < mProbeFrame.lightCount; ++i)
            {
                mScenePush.list = mProbeFrame.lights[i];
                mScenePush.phase = level;
                pushScene(commands);
                vkCmdDispatch(commands, groups, groups, 1);
            }
        }
        return true;
    }

    // `size` square, a layer per cascade, then the local maps' layers (SHADOW_LAYERS).
    bool createShadowArray(TargetImage& target, uint32_t size, VkFormat format, VkImageUsageFlags usage, const char* what)
    {
        const uint32_t width = size;
        const uint32_t height = size;
        const uint64_t bytes = uint64_t(width) * height * SHADOW_LAYERS * 2;
        mMemoryBudget.reserveAnyway(MemoryCategory::Shadows, bytes);
        VkImageCreateInfo image{ VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
        image.imageType = VK_IMAGE_TYPE_2D;
        image.format = format;
        image.extent = { width, height, 1 };
        image.mipLevels = 1;
        image.arrayLayers = SHADOW_LAYERS;
        image.samples = VK_SAMPLE_COUNT_1_BIT;
        image.tiling = VK_IMAGE_TILING_OPTIMAL;
        image.usage = usage;
        VmaAllocationCreateInfo allocation{};
        allocation.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
        allocation.flags = VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT;
        if (!check(vmaCreateImage(mAllocator, &image, &allocation, &target.image, &target.allocation, nullptr), what))
        {
            mMemoryBudget.release(MemoryCategory::Shadows, bytes);
            return false;
        }
        target.bytes = bytes;
        VkImageViewCreateInfo view{ VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
        view.image = target.image;
        view.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
        view.format = format;
        view.subresourceRange = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, SHADOW_LAYERS };
        return check(vkCreateImageView(mDevice, &view, nullptr, &target.view), what);
    }

    void destroyShadowArray(TargetImage& target)
    {
        if (target.view != VK_NULL_HANDLE)
        {
            vkDestroyImageView(mDevice, target.view, nullptr);
        }
        if (target.image != VK_NULL_HANDLE)
        {
            vmaDestroyImage(mAllocator, target.image, target.allocation);
            mMemoryBudget.release(MemoryCategory::Shadows, target.bytes);
        }
        target = TargetImage();
    }

    void destroySunShadow()
    {
        destroyShadowArray(mSunShadow);
        destroyShadowArray(mShadowCache);
        mSunShadowSize = 0;
    }

    void destroyShadows()
    {
        destroySunShadow();
        destroyBufferObject(mShadowViews, MemoryCategory::Shadows);
        destroyBufferObject(mContactShadows, MemoryCategory::Shadows);
        for (MappedBuffer& lights : mLightViews)
        {
            destroyBuffer(lights, MemoryCategory::Staging);
        }
        destroyBufferObject(mShadowLists, MemoryCategory::Geometry);
        destroyBufferObject(mInstanceLods, MemoryCategory::Geometry);
        for (MappedBuffer& spheres : mShadowDirty)
        {
            destroyBuffer(spheres, MemoryCategory::Staging);
        }
        for (VkPipeline pipeline : { mShadowFitPipeline, mShadowPipeline, mShadowMaskedPipeline, mShadowShiftPipeline, mShadowReceiversPipeline,
                                     mShadowDemandPipeline, mContactSetupPipeline, mContactShadowsPipeline })
        {
            if (pipeline != VK_NULL_HANDLE)
            {
                vkDestroyPipeline(mDevice, pipeline, nullptr);
            }
        }
        mShadowFitPipeline = mShadowPipeline = mShadowMaskedPipeline = mShadowShiftPipeline = mShadowReceiversPipeline = VK_NULL_HANDLE;
        mShadowDemandPipeline = mContactSetupPipeline = mContactShadowsPipeline = VK_NULL_HANDLE;
    }

    void destroyTarget(TargetImage& target)
    {
        if (target.view != VK_NULL_HANDLE)
        {
            vkDestroyImageView(mDevice, target.view, nullptr);
        }
        if (target.image != VK_NULL_HANDLE)
        {
            vmaDestroyImage(mAllocator, target.image, target.allocation);
            mMemoryBudget.release(MemoryCategory::RenderTargets, target.bytes);
        }
        target = TargetImage();
    }

    // The set always names images of the current size, and frames using the old ones
    // have finished by the time it changes.
    bool ensureSceneTargets()
    {
        const bool sameExtent = mSceneExtent.width == mWorldViewExtent.width && mSceneExtent.height == mWorldViewExtent.height;
        const bool sameOcclusion = aoSize(mAOLayout) == aoSize(mWantedAOLayout);
        mAOLayout = mWantedAOLayout;
        if (sameExtent && sameOcclusion && mSunShadowSize == mWantedShadowSize)
        {
            return true;
        }
        if (!check(vkDeviceWaitIdle(mDevice), "wait for device"))
        {
            return false;
        }
        if (mSunShadowSize != mWantedShadowSize)
        {
            destroySunShadow();
            if (!createSunShadow(mWantedShadowSize))
            {
                return false;
            }
        }
        // A new shadow size alone keeps the screen's targets: only the set's views change (F4).
        if (!sameExtent && !recreateScreenTargets())
        {
            return false;
        }
        if ((!sameExtent || !sameOcclusion) && !recreateOcclusionTargets())
        {
            return false;
        }
        return writeSceneDescriptors();
    }

    // The size the ambient occlusion's targets have: 0 off, 1 whole, 2 half.
    static uint32_t aoSize(uint32_t layout)
    {
        return layout == 0 ? 0 : (layout & SkyInput::AO_HALF) != 0 ? 2 : 1;
    }

    // Ambient occlusion's targets, one texel each while it is off.
    bool recreateOcclusionTargets()
    {
        destroyTarget(mSurfaceNormals);
        destroyTarget(mAmbientOcclusion);
        destroyTarget(mAmbientOcclusionBlur);
        const VkExtent2D cells = { SkyInput::aoCells(mAOLayout, mSceneExtent.width), SkyInput::aoCells(mAOLayout, mSceneExtent.height) };
        const VkExtent2D pixels = mAOLayout == 0 ? VkExtent2D{ 1, 1 } : mSceneExtent;
        return createTarget(mSurfaceNormals, VK_FORMAT_R8G8_UNORM, VK_IMAGE_USAGE_STORAGE_BIT, VK_IMAGE_ASPECT_COLOR_BIT, 2, "surface normals", pixels) &&
               createTarget(mAmbientOcclusion, VK_FORMAT_R8_UNORM, VK_IMAGE_USAGE_STORAGE_BIT, VK_IMAGE_ASPECT_COLOR_BIT, 1, "ambient occlusion", cells) &&
               createTarget(mAmbientOcclusionBlur, VK_FORMAT_R8_UNORM, VK_IMAGE_USAGE_STORAGE_BIT, VK_IMAGE_ASPECT_COLOR_BIT, 1, "ambient occlusion blur", cells);
    }

    // The targets sized by the world view.
    bool recreateScreenTargets()
    {
        destroyTarget(mVisibilityImage);
        destroyTarget(mDepthImage);
        destroyTarget(mContactMask);
        destroyTarget(mSunShadowScreen);
        destroyTarget(mSunShadowBlur);
        destroyTarget(mAuditImage);
        destroyTarget(mSceneColorImage);
        destroyTarget(mRefractionImage);
        destroyTarget(mRippleImage);
        for (TargetImage& target : mPlanarTargets)
        {
            destroyTarget(target);
        }
        destroyBufferObject(mPlanarWork, MemoryCategory::RenderTargets);
        destroyTarget(mBloomImage);
        destroyAntialiasTargets();
        destroyTarget(mSelectionMask);
        destroyTarget(mSelectionTiles);
        destroyMacOITTargets();
        destroyBufferObject(mScenePyramid, MemoryCategory::RenderTargets);
        destroyBufferObject(mResolveTiles, MemoryCategory::RenderTargets);
        destroyBufferObject(mLightMasks, MemoryCategory::RenderTargets);
        for (bool& written : mAuditWritten)
        {
            written = false;
        }
        mHasPyramid = false;
        mSceneExtent = mWorldViewExtent;

        if (!createTarget(mVisibilityImage, VISIBILITY_FORMAT, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_STORAGE_BIT, VK_IMAGE_ASPECT_COLOR_BIT, 4, "visibility buffer") ||
            !createTarget(mDepthImage, DEPTH_FORMAT, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, VK_IMAGE_ASPECT_DEPTH_BIT, 4, "depth buffer") ||
            !createTarget(mContactMask, VK_FORMAT_R8_UNORM, VK_IMAGE_USAGE_STORAGE_BIT, VK_IMAGE_ASPECT_COLOR_BIT, 1, "sun shadow mask") ||
            !createTarget(mSunShadowScreen, VK_FORMAT_R8G8_UNORM, VK_IMAGE_USAGE_STORAGE_BIT, VK_IMAGE_ASPECT_COLOR_BIT, 2, "sun shadow screen") ||
            !createTarget(mSunShadowBlur, VK_FORMAT_R8G8_UNORM, VK_IMAGE_USAGE_STORAGE_BIT, VK_IMAGE_ASPECT_COLOR_BIT, 2, "sun shadow blur") ||
            !createTarget(mSceneColorImage, COLOR_FORMAT, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                          VK_IMAGE_ASPECT_COLOR_BIT, 8, "scene colour target") ||
            !createTarget(mRefractionImage, COLOR_FORMAT, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, VK_IMAGE_ASPECT_COLOR_BIT, 8, "water refraction") ||
            !createTarget(mRippleImage, VK_FORMAT_R32G32B32A32_SFLOAT, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                          VK_IMAGE_ASPECT_COLOR_BIT, 16, "water ripples", { RIPPLE_SIZE, RIPPLE_SIZE }, 2) ||
            !createPlanarTargets() ||
            !createTarget(mBloomImage, COLOR_FORMAT, VK_IMAGE_USAGE_STORAGE_BIT, VK_IMAGE_ASPECT_COLOR_BIT, 8, "bloom atlas",
                          { bloomAtlasWidth(mSceneExtent.width), bloomAtlasHeight(mSceneExtent.height) }) ||
            !createTarget(mSelectionMask, SELECTION_MASK_FORMAT, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_STORAGE_BIT, VK_IMAGE_ASPECT_COLOR_BIT, 4, "selection mask") ||
            !createTarget(mSelectionTiles, VK_FORMAT_R32_UINT, VK_IMAGE_USAGE_STORAGE_BIT, VK_IMAGE_ASPECT_COLOR_BIT, 4, "selection tiles",
                          { (mSceneExtent.width + SELECTION_TILE - 1) / SELECTION_TILE, (mSceneExtent.height + SELECTION_TILE - 1) / SELECTION_TILE }) ||
            !createMacOITTargets())
        {
            return false;
        }

        uint32_t offsets[PYRAMID_MAX_LEVELS];
        uint32_t levels = 0;
        const uint64_t pyramidBytes = uint64_t(pyramidLayout(mSceneExtent.width, mSceneExtent.height, offsets, levels)) * sizeof(float);
        if (!createBufferObject(mScenePyramid, pyramidBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, "depth pyramid", MemoryCategory::RenderTargets, true) ||
            !createBufferObject(mResolveTiles, resolveTilesBytes(mSceneExtent.width, mSceneExtent.height),
                                VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, "resolve tiles",
                                MemoryCategory::RenderTargets, true) ||
            !createBufferObject(mLightMasks, uint64_t(lightTilesAcross(mSceneExtent.width)) * lightTilesAcross(mSceneExtent.height) * LIGHT_WORDS * sizeof(uint32_t),
                                VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, "light tiles", MemoryCategory::RenderTargets, true))
        {
            return false;
        }
        return true;
    }

    // The water's wave spectrum (asratmosphere.h): its work buffer, seeded on the first frame,
    // and its slopes' image with mips in the last bindless slot. Fixed sizes, made once.
    bool createWaterSpectrum(std::string& error)
    {
        static_assert(WATER_SPECTRUM_SLOT == MAX_TEXTURES - 1, "the last slot");
        if (!createBufferObject(mSpectrumWork, WAVE_SPECTRUM_BYTES, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                "wave spectrum", MemoryCategory::RenderTargets, true) ||
            !createBufferObject(mWaterBed, WATER_BED_BYTES, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                "water bed", MemoryCategory::RenderTargets, true))
        {
            error = mError;
            return false;
        }
        // The slopes' image and the focused light's (both filtered into mips by blits).
        const auto make = [&](TargetImage& target, VkFormat format, uint32_t size, uint32_t levels, uint32_t texelBytes, const char* what)
        {
            VkImageCreateInfo image{ VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
            image.imageType = VK_IMAGE_TYPE_2D;
            image.format = format;
            image.extent = { size, size, 1 };
            image.mipLevels = levels;
            image.arrayLayers = 1;
            image.samples = VK_SAMPLE_COUNT_1_BIT;
            image.tiling = VK_IMAGE_TILING_OPTIMAL;
            image.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
            VmaAllocationCreateInfo allocation{};
            allocation.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
            if (!check(vmaCreateImage(mAllocator, &image, &allocation, &target.image, &target.allocation, nullptr), what))
            {
                return false;
            }
            target.bytes = uint64_t(size) * size * texelBytes * 4 / 3;
            mMemoryBudget.reserveAnyway(MemoryCategory::RenderTargets, target.bytes);
            VkImageViewCreateInfo view{ VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
            view.image = target.image;
            view.viewType = VK_IMAGE_VIEW_TYPE_2D;
            view.format = format;
            view.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, levels, 0, 1 };
            return check(vkCreateImageView(mDevice, &view, nullptr, &target.view), what);
        };
        if (!make(mSpectrumImage, VK_FORMAT_R16G16B16A16_SFLOAT, WAVE_SPECTRUM_SIZE, WAVE_SPECTRUM_LEVELS, 8, "wave spectrum") ||
            !make(mFocusImage, VK_FORMAT_R8_UNORM, WAVE_FOCUS_SIZE, WAVE_FOCUS_LEVELS, 1, "wave focus") ||
            !make(mWhitecapImage, VK_FORMAT_R8_UNORM, WAVE_SPECTRUM_SIZE, WAVE_SPECTRUM_LEVELS, 1, "whitecaps"))
        {
            error = mError;
            return false;
        }
        mSpectrumSeeds = waveSpectrumSeeds();
        return true;
    }

    void destroyWaterSpectrum()
    {
        for (TargetImage* target : { &mSpectrumImage, &mFocusImage, &mWhitecapImage })
        {
            if (target->view != VK_NULL_HANDLE)
            {
                vkDestroyImageView(mDevice, target->view, nullptr);
            }
            if (target->image != VK_NULL_HANDLE)
            {
                vmaDestroyImage(mAllocator, target->image, target->allocation);
                mMemoryBudget.release(MemoryCategory::RenderTargets, target->bytes);
            }
            *target = TargetImage();
        }
        destroyBufferObject(mSpectrumWork, MemoryCategory::RenderTargets);
        mSpectrumReady = false;
        destroyBufferObject(mWaterBed, MemoryCategory::RenderTargets);
        mBakedBed.reset();
        mWaterBedUpload = false;
    }

    // The water's bed (asratmosphere.h WaterBed): baked again for a new bed or a turned wind,
    // then copied in by the first water pass to run (uploadWaterBed()).
    void prepareWaterBed(GpuAtmosphere& atmosphere, uint64_t address)
    {
        const std::shared_ptr<const WaterBed>& bed = mRecordSky.waterBed;
        atmosphere.waterBed = 0;
        if (!mWaterVisible || !bed || !address)
        {
            return;
        }
        const float* wind = &atmosphere.windRipple[2];
        if (bed != mBakedBed || wind[0] * mBakedWind[0] + wind[1] * mBakedWind[1] < 0.9994f) // 2 degrees
        {
            mWaterBedTexels.resize(WATER_BED_BYTES / 2);
            bakeWaterBed(*bed, wind, mWaterBedTexels.data());
            mBakedBed = bed;
            mBakedWind[0] = wind[0];
            mBakedWind[1] = wind[1];
            mWaterBedUpload = true;
        }
        atmosphere.waterBed = address;
        atmosphere.waterBedOrigin[0] = mBakedBed->origin[0];
        atmosphere.waterBedOrigin[1] = mBakedBed->origin[1];
        atmosphere.waterBedWind[0] = mBakedWind[0];
        atmosphere.waterBedWind[1] = mBakedWind[1];
    }

    void uploadWaterBed(VkCommandBuffer commands)
    {
        if (!mWaterBedUpload)
        {
            return;
        }
        memoryBarrier(commands, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_READ_BIT, VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                      VK_ACCESS_2_TRANSFER_WRITE_BIT);
        const uint8_t* bytes = reinterpret_cast<const uint8_t*>(mWaterBedTexels.data());
        for (uint64_t at = 0; at < WATER_BED_BYTES; at += 65536)
        {
            vkCmdUpdateBuffer(commands, mWaterBed.buffer, at, std::min<uint64_t>(65536, WATER_BED_BYTES - at), bytes + at);
        }
        memoryBarrier(commands, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                      VK_ACCESS_2_SHADER_STORAGE_READ_BIT);
        mWaterBedUpload = false;
    }

    // The spectrum advanced to this frame and transformed into slopes, then copied into its
    // image and filtered into mips: before the water reads it.
    void advanceWaterSpectrum(VkCommandBuffer commands)
    {
        constexpr VkAccessFlags2 storage = VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
        VkImage target = mSpectrumImage.image; // the image the barriers below name
        const auto imageBarrier = [&](uint32_t firstLevel, uint32_t levels, VkImageLayout from, VkImageLayout to, VkPipelineStageFlags2 srcStage,
                                      VkAccessFlags2 srcAccess, VkPipelineStageFlags2 dstStage, VkAccessFlags2 dstAccess)
        {
            VkImageMemoryBarrier2 barrier{ VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2 };
            barrier.srcStageMask = srcStage;
            barrier.srcAccessMask = srcAccess;
            barrier.dstStageMask = dstStage;
            barrier.dstAccessMask = dstAccess;
            barrier.oldLayout = from;
            barrier.newLayout = to;
            barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            barrier.image = target;
            barrier.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, firstLevel, levels, 0, 1 };
            VkDependencyInfo dependency{ VK_STRUCTURE_TYPE_DEPENDENCY_INFO };
            dependency.imageMemoryBarrierCount = 1;
            dependency.pImageMemoryBarriers = &barrier;
            vkCmdPipelineBarrier2(commands, &dependency);
        };
        if (!mSpectrumReady)
        {
            // The seeds, in the 64 KiB pieces vkCmdUpdateBuffer takes.
            const uint8_t* bytes = reinterpret_cast<const uint8_t*>(mSpectrumSeeds.data());
            for (uint64_t at = 0; at < WAVE_SPECTRUM_SEEDS_BYTES; at += 65536)
            {
                vkCmdUpdateBuffer(commands, mSpectrumWork.buffer, at, std::min<uint64_t>(65536, WAVE_SPECTRUM_SEEDS_BYTES - at), bytes + at);
            }
            vkCmdFillBuffer(commands, mSpectrumWork.buffer, WAVE_WHITECAP_OFFSET, WAVE_SPECTRUM_BYTES - WAVE_WHITECAP_OFFSET, 0); // no foam, clocks at zero
            memoryBarrier(commands, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, storage);
            imageBarrier(0, WAVE_SPECTRUM_LEVELS, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_NONE, 0,
                         VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
            target = mFocusImage.image;
            imageBarrier(0, WAVE_FOCUS_LEVELS, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_NONE, 0,
                         VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
            target = mWhitecapImage.image;
            imageBarrier(0, WAVE_SPECTRUM_LEVELS, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_NONE, 0,
                         VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
            target = mSpectrumImage.image;
            mSpectrumReady = true;
            mSlotCopies.changed(WATER_SPECTRUM_SLOT); // the next frames' arrays name them
            mSlotCopies.changed(WATER_FOCUS_SLOT);
            mSlotCopies.changed(WATER_WHITECAP_SLOT);
        }
        vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, mWaterPipeline);
        for (uint32_t step = 0; step < 3; ++step)
        {
            if (step > 0)
            {
                memoryBarrier(commands, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, storage, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, storage);
            }
            mScenePush.phase = WATER_PHASE_SPECTRUM + step;
            pushScene(commands);
            vkCmdDispatch(commands, step < 2 ? WAVE_SPECTRUM_SIZE : WAVE_SPECTRUM_SIZE / 8, step < 2 ? 1 : WAVE_SPECTRUM_SIZE / 8, 1);
        }
        // Use the newly transformed wave heights to drive waterline impacts.
        if (mUpdateImpacts)
        {
            vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, mImpactPipeline);
            for (uint32_t phase = 0; phase < 3; ++phase)
            {
                memoryBarrier(commands, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, storage, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, storage);
                mScenePush.phase = phase;
                pushScene(commands);
                vkCmdDispatch(commands, phase == 1 ? 64 : IMPACT_SIZE / 8, phase == 1 ? 8 : IMPACT_SIZE / 8, 1);
            }
            vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, mWaterPipeline);
        }
        // The work buffer's piece at `offset` into level 0 of an image, then filtered into its mips.
        const auto copyWithMips = [&](const TargetImage& image, uint64_t offset, uint32_t size, uint32_t levels)
        {
            target = image.image;
            memoryBarrier(commands, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
            imageBarrier(0, levels, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                         VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
            VkBufferImageCopy region{};
            region.bufferOffset = offset;
            region.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
            region.imageExtent = { size, size, 1 };
            vkCmdCopyBufferToImage(commands, mSpectrumWork.buffer, image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
            for (uint32_t level = 1; level < levels; ++level)
            {
                imageBarrier(level - 1, 1, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                             VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
                const int32_t from = int32_t(size >> (level - 1)), to = int32_t(size >> level);
                VkImageBlit blit{};
                blit.srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, level - 1, 0, 1 };
                blit.srcOffsets[1] = { from, from, 1 };
                blit.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, level, 0, 1 };
                blit.dstOffsets[1] = { to, to, 1 };
                vkCmdBlitImage(commands, image.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_LINEAR);
            }
            imageBarrier(0, levels - 1, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                         VK_ACCESS_2_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
            imageBarrier(levels - 1, 1, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                         VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        };
        copyWithMips(mSpectrumImage, WAVE_SPECTRUM_SLOPES_OFFSET, WAVE_SPECTRUM_SIZE, WAVE_SPECTRUM_LEVELS);
        copyWithMips(mWhitecapImage, WAVE_WHITECAP_OFFSET, WAVE_SPECTRUM_SIZE, WAVE_SPECTRUM_LEVELS);
        // The light the short band focuses, from the slopes just filtered (four texels a thread).
        mScenePush.phase = WATER_PHASE_SPECTRUM + 3;
        pushScene(commands);
        vkCmdDispatch(commands, WAVE_FOCUS_SIZE / 4 / 8, WAVE_FOCUS_SIZE / 8, 1);
        copyWithMips(mFocusImage, WAVE_FOCUS_OFFSET, WAVE_FOCUS_SIZE, WAVE_FOCUS_LEVELS);
    }

    // The water's planar reflection (asrProbes.glsl's PlanarRef): the probes' capture targets at
    // half the screen's size, copied into one buffer the water's light and shading read.
    VkExtent2D planarExtent() const
    {
        return { (mSceneExtent.width + 1) / 2, (mSceneExtent.height + 1) / 2 };
    }

    bool createPlanarTargets()
    {
        static constexpr VkFormat formats[PROBE_PLANES + 1] = { VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R32_SFLOAT, DEPTH_FORMAT };
        const VkExtent2D extent = planarExtent();
        for (uint32_t i = 0; i <= PROBE_PLANES; ++i)
        {
            const bool depth = i == PROBE_PLANES;
            if (!createTarget(mPlanarTargets[i], formats[i], depth ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                              depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT, 4, "water reflection", extent))
            {
                return false;
            }
        }
        return createBufferObject(mPlanarWork, uint64_t(extent.width) * extent.height * 8, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                                  "water reflection", MemoryCategory::RenderTargets, true);
    }

    // The planar reflection's cull and draw (W2), then the shadow map tiles its surfaces read.
    void drawPlanarReflection(VkCommandBuffer commands, const VkDescriptorSet sets[2])
    {
        constexpr VkAccessFlags2 storage = VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
        const VkExtent2D extent = planarExtent();
        // The probes' work list and last frame's reads of it.
        memoryBarrier(commands, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT, VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                      VK_ACCESS_2_TRANSFER_WRITE_BIT);
        vkCmdFillBuffer(commands, mProbeWork.buffer, 0, PROBE_HARMONICS, 0);
        memoryBarrier(commands, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, storage);
        vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, mProbeCullPipeline);
        mScenePush.phase = PROBE_CULL_PLANAR;
        pushScene(commands);
        dispatchWater(commands, WATER_WORK_CULL);
        memoryBarrier(commands, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, storage, VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT | VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT,
                      VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_READ_BIT);

        VkRenderingAttachmentInfo attachments[PROBE_PLANES + 1];
        for (uint32_t i = 0; i <= PROBE_PLANES; ++i)
        {
            const bool depth = i == PROBE_PLANES;
            VkImageMemoryBarrier2 barrier{ VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2 };
            barrier.srcStageMask = barrier.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
            barrier.srcAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
            barrier.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
            barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED; // what was there is not kept
            barrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
            barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            barrier.image = mPlanarTargets[i].image;
            barrier.subresourceRange = { VkImageAspectFlags(depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT), 0, 1, 0, 1 };
            VkDependencyInfo dependency{ VK_STRUCTURE_TYPE_DEPENDENCY_INFO };
            dependency.imageMemoryBarrierCount = 1;
            dependency.pImageMemoryBarriers = &barrier;
            vkCmdPipelineBarrier2(commands, &dependency);
            attachments[i] = { VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO };
            attachments[i].imageView = mPlanarTargets[i].view;
            attachments[i].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
            attachments[i].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR; // to 0: nothing there, the far depth
            attachments[i].storeOp = depth ? VK_ATTACHMENT_STORE_OP_DONT_CARE : VK_ATTACHMENT_STORE_OP_STORE;
        }
        VkRenderingInfo rendering{ VK_STRUCTURE_TYPE_RENDERING_INFO };
        rendering.renderArea = { { 0, 0 }, extent };
        rendering.layerCount = 1;
        rendering.colorAttachmentCount = PROBE_PLANES;
        rendering.pColorAttachments = attachments;
        rendering.pDepthAttachment = &attachments[PROBE_PLANES];
        vkCmdBeginRendering(commands, &rendering);
        const VkViewport viewport{ 0.f, 0.f, float(extent.width), float(extent.height), 0.f, 1.f };
        vkCmdSetViewport(commands, 0, 1, &viewport);
        vkCmdSetScissor(commands, 0, 1, &rendering.renderArea);
        vkCmdSetCullMode(commands, VK_CULL_MODE_NONE);
        vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, mScenePipelineLayout, 0, 2, sets, 0, nullptr);
        vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, mProbePipeline);
        vkCmdDrawIndirect(commands, mProbeWork.buffer, 0, 1, sizeof(GpuDrawArguments));
        vkCmdEndRendering(commands);

        // The probes' pass empties the work list next; the receivers below and the water read the images.
        memoryBarrier(commands, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_WRITE_BIT, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                      VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT);
        if (mShadowCascades != 0)
        {
            vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, mShadowReceiversPipeline);
            mScenePush.phase = RECEIVERS_PLANAR;
            pushScene(commands);
            dispatchWater(commands, WATER_WORK_RECEIVERS);
        }
        mScenePush.phase = 0;
    }

    // A dispatch with no groups unless this frame shows water: WATER_WORK_*.
    void dispatchWater(VkCommandBuffer commands, uint32_t work)
    {
        vkCmdDispatchIndirect(commands, mSceneCounts.buffer, offsetof(GpuSceneCounts, waterWork) + work * sizeof(GpuWorkCount));
    }

    // Set 1: the screen's targets, the sky's tables and the shadow maps.
    bool writeSceneDescriptors(VkDescriptorSet farSet = VK_NULL_HANDLE)
    {
        VkImageView views[SCENE_IMAGE_BINDINGS] = { mVisibilityImage.view,  mContactMask.view,   mSelectionTiles.view,  mDepthImage.view,
                                                          mMacOIT.moments.view,   mMacOIT.tailDepth.view, mMacOIT.color.view, mMacOIT.weights.view,
                                                          mShadowCache.view,      mSceneColorImage.view,  mSelectionMask.view,
                                                          mSky.transmittance.view, mSky.multiscatter.view, mSky.skyView.view, mSky.aerial.view,
                                                          mSky.transmittance.view, mSky.multiscatter.view, mSky.skyView.view, mSky.aerial.view,
                                                          mBloomImage.view,       mSunShadow.view,
                                                          mSunShadowScreen.view,  mSunShadowBlur.view,  mProbeAtlas.view,      mProbeAtlas.view,
                                                          mSurfaceNormals.view,   mAmbientOcclusion.view, mAmbientOcclusionBlur.view,
                                                          mRefractionImage.view,  mRefractionImage.view,
                                                          mRippleImage.view };
        for (uint32_t i = 0; i < PROBE_PLANES; ++i)
        {
            views[SCENE_BINDING_PLANAR + i] = mPlanarTargets[i].view;
        }
        if (farSet)
        {
            views[6] = mMacOIT.farColor.view;
            views[7] = mMacOIT.farWeights.view;
        }
        VkDescriptorImageInfo images[SCENE_IMAGE_BINDINGS]{};
        VkWriteDescriptorSet writes[SCENE_IMAGE_BINDINGS]{};
        uint32_t count = 0;
        for (uint32_t i = 0; i < SCENE_IMAGE_BINDINGS; ++i)
        {
            if (i >= ANTIALIAS_BINDING_COPY && i < SCENE_BINDING_PLANAR)
            {
                continue; // in SMAA's own sets: updateAntialias()
            }
            if (farSet && i != 6 && i != 7 && i != 9)
            {
                continue; // only the three storage images of asrSceneMacOITResolveC
            }
            images[count].imageView = views[i];
            images[count].imageLayout = sceneBindingDepth(i) ? VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL;
            writes[count].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            writes[count].dstSet = farSet ? farSet : mSceneSet;
            writes[count].dstBinding = i;
            writes[count].descriptorCount = 1;
            writes[count].descriptorType = sceneBindingSampled(i) ? VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
            writes[count].pImageInfo = &images[count];
            ++count;
        }
        vkUpdateDescriptorSets(mDevice, count, writes, 0, nullptr);
        return true;
    }

    // The sky, kept in one place: its tables, their pipelines and their passes (see
    // asratmosphere.h). The tables are a fixed size, made once; set 1 names them for
    // writing at 11 to 14 and for sampling at 15 to 18.
    struct SkyTables
    {
        TargetImage transmittance;
        TargetImage multiscatter;
        TargetImage skyView;
        TargetImage aerial;
        VkPipeline transmittancePipeline = VK_NULL_HANDLE;
        VkPipeline multiscatterPipeline = VK_NULL_HANDLE;
        VkPipeline skyViewPipeline = VK_NULL_HANDLE;
        VkPipeline aerialPipeline = VK_NULL_HANDLE;
        GpuBuffer exposure; // GpuExposure
        VkPipeline exposurePipeline = VK_NULL_HANDLE;
        VkPipeline cloudShadePipeline = VK_NULL_HANDLE;
        // The stars: a copy of the list per frame in flight, written again only when the
        // viewer hands over a new list, and the list each copy holds.
        VkPipeline starsPipeline = VK_NULL_HANDLE;
        MappedBuffer stars[FRAMES_IN_FLIGHT];
        std::shared_ptr<const std::vector<SkyStar>> starsHeld[FRAMES_IN_FLIGHT];
        uint32_t starCount = 0; // this frame's
    };

    // Whether R8 sRGB images can be blitted with linear filtering, for luminance mips
    // (optional in Vulkan); asked once.
    bool r8SrgbBlits()
    {
        if (mR8SrgbBlits < 0)
        {
            VkFormatProperties features{};
            vkGetPhysicalDeviceFormatProperties(mGpu, VK_FORMAT_R8_SRGB, &features);
            const VkFormatFeatureFlags need = VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT |
                                              VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
            mR8SrgbBlits = (features.optimalTilingFeatures & need) == need ? 1 : 0;
        }
        return mR8SrgbBlits != 0;
    }

    bool createSky(std::string& error)
    {
        // The sky's tables hold light per unit of sunlight; deep twilight and night fall far
        // below what half floats keep (about 6e-8), so they are full floats, about 2 MB in all.
        VkFormatProperties tableFeatures{};
        vkGetPhysicalDeviceFormatProperties(mGpu,SKY_TABLE_FORMAT, &tableFeatures);
        if ((tableFeatures.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) == 0)
        {
            error = "the sky needs linear filtering of 32-bit float textures, which this GPU lacks";
            return false;
        }
        const VkImageUsageFlags usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        if (!createTarget(mSky.transmittance, SKY_TABLE_FORMAT, usage, VK_IMAGE_ASPECT_COLOR_BIT, 16, "transmittance table",
                          { TRANSMITTANCE_LUT_WIDTH, TRANSMITTANCE_LUT_HEIGHT }) ||
            !createTarget(mSky.multiscatter, SKY_TABLE_FORMAT, usage, VK_IMAGE_ASPECT_COLOR_BIT, 16, "multiple scattering table",
                          { MULTISCATTER_LUT_SIZE, MULTISCATTER_LUT_SIZE }) ||
            !createTarget(mSky.skyView, SKY_TABLE_FORMAT, usage, VK_IMAGE_ASPECT_COLOR_BIT, 16, "sky view table", { SKY_VIEW_LUT_WIDTH, SKY_VIEW_LUT_LIGHTS * SKY_VIEW_LUT_HEIGHT }) ||
            !createTarget(mSky.aerial, SKY_TABLE_FORMAT, usage, VK_IMAGE_ASPECT_COLOR_BIT, 16, "aerial perspective volume", { AERIAL_LUT_SIZE, AERIAL_LUT_SIZE },
                          AERIAL_LUT_SIZE) ||
            !createBufferObject(mSky.exposure, sizeof(GpuExposure), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, "exposure", MemoryCategory::RenderTargets, true))
        {
            error = mError;
            return false;
        }
        mSky.transmittancePipeline = createComputePipeline("asrAtmosphereTransmittanceC", error);
        mSky.multiscatterPipeline = mSky.transmittancePipeline ? createComputePipeline("asrAtmosphereMultiscatterC", error) : VK_NULL_HANDLE;
        mSky.skyViewPipeline = mSky.multiscatterPipeline ? createComputePipeline("asrAtmosphereSkyViewC", error) : VK_NULL_HANDLE;
        mSky.aerialPipeline = mSky.skyViewPipeline ? createComputePipeline("asrAtmosphereAerialC", error) : VK_NULL_HANDLE;
        mSky.exposurePipeline = mSky.aerialPipeline ? createComputePipeline("asrAtmosphereExposureC", error) : VK_NULL_HANDLE;
        mSky.cloudShadePipeline = mSky.exposurePipeline ? createComputePipeline("asrCloudShadeC", error) : VK_NULL_HANDLE;
        RasterSetup stars;
        stars.colors = { COLOR_FORMAT };
        stars.depthTest = true; // only where the depth is still the far plane
        stars.depthEqualPasses = true;
        stars.additive = true;
        mSky.starsPipeline = mSky.cloudShadePipeline ? createSceneRasterPipeline("asrSkyStarsV", "asrSkyStarsF", stars, error) : VK_NULL_HANDLE;
        return mSky.starsPipeline != VK_NULL_HANDLE;
    }

    // The star list into this slot's copy, when the viewer has handed over a new one.
    // Returns the copy's address, 0 with no stars.
    uint64_t prepareStars(uint32_t slot)
    {
        const std::shared_ptr<const std::vector<SkyStar>>& stars = mRecordSky.stars;
        // With no sky in view the GPU draws none of them (GpuSceneCounts::starDraw).
        mSky.starCount = stars && mRecordSky.starBrightness > 0.f ? uint32_t(stars->size()) : 0;
        if (mSky.starCount == 0)
        {
            return 0;
        }
        MappedBuffer& copy = mSky.stars[slot];
        if (mSky.starsHeld[slot] != stars)
        {
            const uint64_t bytes = stars->size() * sizeof(SkyStar);
            if (!growBuffer(copy, bytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT, MemoryCategory::Staging, "star list"))
            {
                mSky.starsHeld[slot].reset();
                mSky.starCount = 0;
                return 0;
            }
            memcpy(copy.mapped, stars->data(), bytes);
            vmaFlushAllocation(mAllocator, copy.allocation, 0, bytes);
            mSky.starsHeld[slot] = stars;
        }
        VkBufferDeviceAddressInfo address{ VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO };
        address.buffer = copy.buffer;
        return vkGetBufferDeviceAddress(mDevice, &address);
    }

    // The stars over the lit image, where nothing was drawn.
    bool passStars()
    {
        if (mSky.starCount == 0)
        {
            return true;
        }
        VkCommandBuffer commands = mRecordCommands;
        VkRenderingAttachmentInfo color{ VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO };
        color.imageView = mSceneColorImage.view;
        color.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        color.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        VkRenderingAttachmentInfo depth{ VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO };
        depth.imageView = mDepthImage.view;
        depth.imageLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
        depth.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        depth.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        VkRenderingInfo rendering{ VK_STRUCTURE_TYPE_RENDERING_INFO };
        rendering.renderArea = { { 0, 0 }, mSceneExtent };
        rendering.layerCount = 1;
        rendering.colorAttachmentCount = 1;
        rendering.pColorAttachments = &color;
        rendering.pDepthAttachment = &depth;
        vkCmdBeginRendering(commands, &rendering);
        const VkViewport viewport{ 0.f, 0.f, float(mSceneExtent.width), float(mSceneExtent.height), 0.f, 1.f };
        const VkRect2D scissor{ { 0, 0 }, mSceneExtent };
        vkCmdSetViewport(commands, 0, 1, &viewport);
        vkCmdSetScissor(commands, 0, 1, &scissor);
        vkCmdSetCullMode(commands, VK_CULL_MODE_NONE); // sprites face the screen either way round
        const VkDescriptorSet sets[2] = { mUISets[mRecordSlot], mSceneSet };
        vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, mScenePipelineLayout, 0, 2, sets, 0, nullptr);
        vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, mSky.starsPipeline);
        pushScene(commands);
        vkCmdDrawIndirect(commands, mSceneCounts.buffer, offsetof(GpuSceneCounts, starDraw), 1, sizeof(GpuDrawArguments));
        vkCmdEndRendering(commands);
        return true;
    }

    void destroySky()
    {
        destroyTarget(mSky.transmittance);
        destroyTarget(mSky.multiscatter);
        destroyTarget(mSky.skyView);
        destroyTarget(mSky.aerial);
        destroyBufferObject(mSky.exposure, MemoryCategory::RenderTargets);
        for (VkPipeline pipeline : { mSky.transmittancePipeline, mSky.multiscatterPipeline, mSky.skyViewPipeline, mSky.aerialPipeline, mSky.exposurePipeline, mSky.cloudShadePipeline,
                                     mSky.starsPipeline })
        {
            if (pipeline != VK_NULL_HANDLE)
            {
                vkDestroyPipeline(mDevice, pipeline, nullptr);
            }
        }
        for (MappedBuffer& stars : mSky.stars)
        {
            destroyBuffer(stars, MemoryCategory::Staging);
        }
        mSky = SkyTables();
    }

    // groups: the dispatch. The multiple scattering pass has a group per texel.
    bool passSkyTable(VkPipeline pipeline, uint32_t groupsX, uint32_t groupsY)
    {
        const VkDescriptorSet sets[2] = { mUISets[mRecordSlot], mSceneSet };
        vkCmdBindPipeline(mRecordCommands, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
        vkCmdBindDescriptorSets(mRecordCommands, VK_PIPELINE_BIND_POINT_COMPUTE, mScenePipelineLayout, 0, 2, sets, 0, nullptr);
        pushScene(mRecordCommands);
        vkCmdDispatch(mRecordCommands, groupsX, groupsY, 1);
        return true;
    }

    void setSkyBodies()
    {
        static constexpr uint32_t group = 8; // the shaders' local size
        mGraph.setBody(PassTransmittanceLut, [this]()
        {
            return passSkyTable(mSky.transmittancePipeline, (TRANSMITTANCE_LUT_WIDTH + group - 1) / group, (TRANSMITTANCE_LUT_HEIGHT + group - 1) / group);
        });
        mGraph.setBody(PassMultiscatterLut, [this]() { return passSkyTable(mSky.multiscatterPipeline, MULTISCATTER_LUT_SIZE, MULTISCATTER_LUT_SIZE); });
        mGraph.setBody(PassSkyViewLut, [this]()
        {
            return passSkyTable(mSky.skyViewPipeline, (SKY_VIEW_LUT_WIDTH + group - 1) / group,
                                (SKY_VIEW_LUT_LIGHTS * SKY_VIEW_LUT_HEIGHT + group - 1) / group);
        });
        mGraph.setBody(PassAerialLut, [this]() { return passSkyTable(mSky.aerialPipeline, AERIAL_LUT_SIZE / group, AERIAL_LUT_SIZE / group); });
        mGraph.setBody(PassExposure, [this]()
        {
            // The clouds' shade follows it in the same buffer; neither reads the other's part.
            return passSkyTable(mSky.exposurePipeline, 1, 1) && passSkyTable(mSky.cloudShadePipeline, CLOUD_SHADE_SIZE / group, CLOUD_SHADE_SIZE / group);
        });
    }

    // Mac OIT, the native renderer's transparency, kept in one place: its targets, its
    // pipelines and its passes. Another transparency would replace this block and the passes
    // of declareMacOIT(), making ResultSceneColor the same way.
    struct MacOITResources
    {
        TargetImage moments;
        TargetImage tailDepth;
        TargetImage color;
        TargetImage weights;
        TargetImage farColor;
        TargetImage farWeights;
        VkDescriptorSet farSets[FRAMES_IN_FLIGHT]{};
        bool farBound[FRAMES_IN_FLIGHT]{};
        uint64_t lastWaterFrame = 0;
        GpuBuffer state;       // see macoitBytes()
        bool stateFresh = false; // filled empty before its first use
        bool tailFresh = false;  // the targets, cleared by their first pass, then only loaded:
        bool colorFresh = false; // the resolve puts back to 0 what a frame drew (audit F3)
        VkPipeline keys = VK_NULL_HANDLE;
        VkPipeline tail = VK_NULL_HANDLE;
        VkPipeline colorPass = VK_NULL_HANDLE;
        VkPipeline waterPass = VK_NULL_HANDLE;
        VkPipeline resolve = VK_NULL_HANDLE;
        VkPipeline clear = VK_NULL_HANDLE; // the touched pixels back to empty, after the resolve
    };

    // HUDs and selection outlines: see doc/ayanestorm-new-renderer-huds-outlines.md.
    struct Overlay
    {
        VkPipeline mask = VK_NULL_HANDLE;       // the selection mask, MAX blended
        VkPipeline hudOpaque = VK_NULL_HANDLE;  // HUD objects into the HUD depth
        VkPipeline hudBlended = VK_NULL_HANDLE; // back to front, testing it
        VkPipeline outline = VK_NULL_HANDLE;    // fullscreen, from the mask
        VkPipeline depthCopy = VK_NULL_HANDLE;  // fullscreen: the scene depth into the UI depth
        GpuBuffer selectionList;                // written by the early cull
        bool selectionRefused = false;          // the budget refused its growth: logged once
        MappedBuffer hudViews[FRAMES_IN_FLIGHT];
        MappedBuffer hudLists[FRAMES_IN_FLIGHT];
        std::vector<GpuListEntry> hudEntries;
        uint32_t hudOpaqueCount = 0; // the HUD list's opaque prefix
        uint32_t hudSelected = 0; // its selected entries, at its end
        uint32_t hudDrawn = 0;    // entries drawn: opaque and blended
        uint64_t hudView = 0;     // addresses for this frame
        uint64_t hudList = 0;
        bool sceneMask = false;   // the scene's selections are in the mask this frame
        bool hudMask = false;     // the HUD's are
        bool depthCopied = false; // the UI's world part tests the scene depth this frame
    };

    bool createOverlayPipelines(std::string& error)
    {
        RasterSetup mask;
        mask.colors = { SELECTION_MASK_FORMAT };
        mask.maxBlend = true;
        RasterSetup hud;
        hud.colors = { mSurfaceFormat.format };
        hud.depthTest = true;
        hud.depthWrite = true;
        hud.depthEqualPasses = true; // HUD layers lie flat on each other, drawn in order as OpenGL's
        RasterSetup blended = hud;
        blended.depthWrite = false;
        blended.alphaBlend = true;
        RasterSetup outline;
        outline.colors = { mSurfaceFormat.format };
        outline.depthFormat = true; // drawn in the HUD's rendering
        outline.alphaBlend = true;
        mOverlay.mask = createSceneRasterPipeline("asrOverlayV", "asrOverlayMaskF", mask, error);
        mOverlay.hudOpaque = mOverlay.mask ? createSceneRasterPipeline("asrOverlayV", "asrOverlayHudF", hud, error) : VK_NULL_HANDLE;
        mOverlay.hudBlended = mOverlay.hudOpaque ? createSceneRasterPipeline("asrOverlayV", "asrOverlayHudF", blended, error) : VK_NULL_HANDLE;
        mOverlay.outline = mOverlay.hudBlended ? createSceneRasterPipeline("asrSceneCompositeV", "asrOverlayOutlineF", outline, error) : VK_NULL_HANDLE;
        RasterSetup depthCopy;      // depth only, in the UI depth pass
        depthCopy.depthTest = true; // over the cleared farthest, which every depth equals or passes
        depthCopy.depthWrite = true;
        depthCopy.depthEqualPasses = true;
        mOverlay.depthCopy = mOverlay.outline ? createSceneRasterPipeline("asrSceneCompositeV", "asrOverlayDepthF", depthCopy, error) : VK_NULL_HANDLE;
        return mOverlay.depthCopy != VK_NULL_HANDLE;
    }

    void destroyOverlay()
    {
        for (VkPipeline pipeline : { mOverlay.mask, mOverlay.hudOpaque, mOverlay.hudBlended, mOverlay.outline, mOverlay.depthCopy })
        {
            if (pipeline != VK_NULL_HANDLE)
            {
                vkDestroyPipeline(mDevice, pipeline, nullptr);
            }
        }
        destroyBufferObject(mOverlay.selectionList, MemoryCategory::RenderTargets);
        for (uint32_t i = 0; i < FRAMES_IN_FLIGHT; ++i)
        {
            destroyBuffer(mOverlay.hudViews[i], MemoryCategory::Staging);
            destroyBuffer(mOverlay.hudLists[i], MemoryCategory::Staging);
        }
        mOverlay = Overlay{};
    }

    // In the upload pass, with the scene's view: the selection list's room, the overlay's
    // part of the view, and the HUD's view and list for this frame's slot.
    bool prepareOverlay(GpuSceneView& view, uint32_t slot)
    {
        const OverlayInput& input = *mRecordOverlay;
        const bool masked = mGraph.isRunning(PassSelectionMask); // see recordScene()
        const bool selections = input.outlines || input.faceHighlights;
        mOverlay.sceneMask = masked && selections && view.selectionEnd != 0;
        if (!mOverlay.sceneMask)
        {
            view.selectionEnd = 0; // the cull adds nothing
        }
        const uint64_t needed = uint64_t(view.selectionEnd) * sizeof(GpuListEntry);
        if (view.selectionEnd != 0 && mOverlay.selectionList.size < needed)
        {
            // Optional: the selection never takes the viewer down. Room to grow when the
            // budget has it, else the exact size, else no outlines this frame and a retry
            // next frame. The old list stays until the new one exists.
            uint64_t bytes = needed * 2;
            if (!mMemoryBudget.reserve(MemoryCategory::RenderTargets, bytes))
            {
                bytes = mMemoryBudget.reserve(MemoryCategory::RenderTargets, needed) ? needed : 0;
            }
            if (bytes != 0)
            {
                mMemoryBudget.release(MemoryCategory::RenderTargets, bytes); // createBufferObject reserves it
                GpuBuffer grown;
                if (!createBufferObject(grown, bytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, "selection list", MemoryCategory::RenderTargets))
                {
                    return false; // a device error, not the budget
                }
                destroyBufferObject(mOverlay.selectionList, MemoryCategory::RenderTargets);
                mOverlay.selectionList = grown;
                mOverlay.selectionRefused = false;
            }
            else
            {
                if (!mOverlay.selectionRefused)
                {
                    fprintf(stderr, "asrenderer: selection list of %llu KB refused by the memory budget, outlines paused\n",
                            (unsigned long long)(needed / 1024));
                }
                mOverlay.selectionRefused = true;
                mOverlay.sceneMask = false;
                view.selectionEnd = 0; // the cull adds nothing
            }
        }
        view.selection = mOverlay.selectionList.address;
        view.hiddenSelections = input.hiddenSelections ? 1 : 0;
        view.outlineWidth = input.outlineWidth;
        view.selectionStamp = uint32_t(mFrame % 0xFFFFFFFFu) + 1u; // never 0; the HUD view copies it
        memcpy(view.selectionColors, input.selectionColors, sizeof(view.selectionColors));
        if (!input.faceHighlights)
        {
            view.selectionColors[SELECTION_COLOR_FACE][3] = 0.f;
        }
        for (uint32_t colour = SELECTION_COLOR_FACE + 1; !input.outlines && colour < SELECTION_COLORS; ++colour)
        {
            view.selectionColors[colour][3] = 0.f;
        }

        mOverlay.hudDrawn = 0;
        mOverlay.hudMask = false;
        if (input.hud)
        {
            mSceneStore.hudList(mOverlay.hudEntries, mOverlay.hudOpaqueCount, mOverlay.hudSelected);
        }
        else
        {
            mOverlay.hudEntries.clear(); // hidden, as Alt+Shift+H hides them
            mOverlay.hudOpaqueCount = 0;
            mOverlay.hudSelected = 0;
        }
        if (mOverlay.hudEntries.empty())
        {
            return true;
        }
        const VkBufferUsageFlags usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
        const uint64_t listBytes = mOverlay.hudEntries.size() * sizeof(GpuListEntry);
        if (!growBuffer(mOverlay.hudViews[slot], sizeof(GpuSceneView), usage, MemoryCategory::Staging, "HUD view") ||
            !growBuffer(mOverlay.hudLists[slot], listBytes, usage, MemoryCategory::Staging, "HUD list"))
        {
            return false;
        }
        // The scene's view with the HUD's camera: HUD space has its origin at the camera.
        GpuSceneView hudView = view;
        memcpy(hudView.viewProjection, input.hudViewProjection, sizeof(hudView.viewProjection));
        hudView.camera[0] = hudView.camera[1] = hudView.camera[2] = 0.f;
        memcpy(mOverlay.hudViews[slot].mapped, &hudView, sizeof(hudView));
        vmaFlushAllocation(mAllocator, mOverlay.hudViews[slot].allocation, 0, sizeof(hudView));
        memcpy(mOverlay.hudLists[slot].mapped, mOverlay.hudEntries.data(), listBytes);
        vmaFlushAllocation(mAllocator, mOverlay.hudLists[slot].allocation, 0, listBytes);
        VkBufferDeviceAddressInfo address{ VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO };
        address.buffer = mOverlay.hudViews[slot].buffer;
        mOverlay.hudView = vkGetBufferDeviceAddress(mDevice, &address);
        address.buffer = mOverlay.hudLists[slot].buffer;
        mOverlay.hudList = vkGetBufferDeviceAddress(mDevice, &address);
        mOverlay.hudDrawn = uint32_t(mOverlay.hudEntries.size()) - mOverlay.hudSelected;
        mOverlay.hudMask = masked && selections && mOverlay.hudSelected != 0;
        return true;
    }

    // The selection mask: the scene's selections against its depth, then the HUD's.
    bool passSelectionMask()
    {
        VkCommandBuffer commands = mRecordCommands;
        VkRenderingAttachmentInfo color{ VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO };
        color.imageView = mSelectionMask.view;
        color.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        color.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR; // 0: nothing selected
        color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        VkRenderingInfo rendering{ VK_STRUCTURE_TYPE_RENDERING_INFO };
        rendering.renderArea = { { 0, 0 }, mSceneExtent };
        rendering.layerCount = 1;
        rendering.colorAttachmentCount = 1;
        rendering.pColorAttachments = &color;
        vkCmdBeginRendering(commands, &rendering);
        const VkViewport viewport{ 0.f, 0.f, float(mSceneExtent.width), float(mSceneExtent.height), 0.f, 1.f };
        const VkRect2D scissor{ { 0, 0 }, mSceneExtent };
        vkCmdSetViewport(commands, 0, 1, &viewport);
        vkCmdSetScissor(commands, 0, 1, &scissor);
        const VkDescriptorSet sets[2] = { mUISets[mRecordSlot], mSceneSet };
        vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, mScenePipelineLayout, 0, 2, sets, 0, nullptr);
        vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, mOverlay.mask);
        const ScenePush scene = mScenePush;
        if (mOverlay.sceneMask)
        {
            mScenePush.visible = mOverlay.selectionList.address;
            mScenePush.list = 0;
            mScenePush.phase = 0; // OVERLAY_MASK_SCENE
            pushScene(commands);
            vkCmdDrawIndirect(commands, mSceneCounts.buffer, offsetof(GpuSceneCounts, selection), 1, sizeof(GpuDrawArguments));
        }
        if (mOverlay.hudMask)
        {
            mScenePush.view = mOverlay.hudView;
            mScenePush.visible = mOverlay.hudList;
            mScenePush.list = mOverlay.hudDrawn;
            mScenePush.phase = 1; // OVERLAY_MASK_HUD
            pushScene(commands);
            vkCmdDraw(commands, CLUSTER_BUCKET_TRIANGLES[CLUSTER_BUCKETS - 1] * 3, mOverlay.hudSelected, 0, 0);
        }
        mScenePush = scene;
        vkCmdEndRendering(commands);
        return true;
    }

    // The scene depth into the UI depth, in the world view; farthest around it.
    bool passUIDepth()
    {
        VkCommandBuffer commands = mRecordCommands;
        VkRenderingAttachmentInfo depth{ VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO };
        depth.imageView = mUIDepth.view;
        depth.imageLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
        depth.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR; // 0 is farthest, in reversed depth
        depth.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        VkRenderingInfo rendering{ VK_STRUCTURE_TYPE_RENDERING_INFO };
        rendering.renderArea = { { 0, 0 }, mExtent };
        rendering.layerCount = 1;
        rendering.pDepthAttachment = &depth;
        vkCmdBeginRendering(commands, &rendering);
        const VkDescriptorSet sets[2] = { mUISets[mRecordSlot], mSceneSet };
        vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, mScenePipelineLayout, 0, 2, sets, 0, nullptr);
        vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, mOverlay.depthCopy);
        vkCmdSetCullMode(commands, VK_CULL_MODE_NONE);
        const ScenePush scene = mScenePush;
        setWorldViewport(commands);
        mScenePush.phase = 0; // copy, not farthest: see asrOverlayDepthF.glsl
        pushScene(commands);
        vkCmdDraw(commands, 3, 1, 0, 0);
        mScenePush = scene;
        vkCmdEndRendering(commands);
        return true;
    }

    // The world view's viewport and scissor in the window, at the scene's size, and its
    // offset in push.list, x low, y high, for the shaders that read scene images by pixel.
    void setWorldViewport(VkCommandBuffer commands)
    {
        const VkViewport viewport{ float(mWorldViewOffset.x), float(mWorldViewOffset.y), float(mSceneExtent.width), float(mSceneExtent.height), 0.f, 1.f };
        const VkRect2D scissor{ mWorldViewOffset, { std::min(mSceneExtent.width, mExtent.width - uint32_t(mWorldViewOffset.x)),
                                                    std::min(mSceneExtent.height, mExtent.height - uint32_t(mWorldViewOffset.y)) } };
        vkCmdSetViewport(commands, 0, 1, &viewport);
        vkCmdSetScissor(commands, 0, 1, &scissor);
        mScenePush.list = uint32_t(mWorldViewOffset.x) | (uint32_t(mWorldViewOffset.y) << 16);
    }

    bool overlaysDrawn() const
    {
        return mOverlay.sceneMask || mOverlay.hudDrawn != 0;
    }

    // Over the composited image, in one rendering with the UI depth: with a scene, the
    // scene depth copied in when the UI's world part tests it, the scene's outlines, that
    // world part, the depth cleared, the HUD and its outlines; then the rest of the UI.
    void recordOverlays(VkCommandBuffer commands, uint32_t image, uint32_t slot, const UIList* ui, const SceneCamera3D* camera)
    {
        const bool scene = camera != nullptr;
        if (ui)
        {
            const float size[2] = { float(mSceneExtent.width), float(mSceneExtent.height) };
            const float offset[2] = { float(mWorldViewOffset.x), float(mWorldViewOffset.y) };
            uiWorldToWindow(camera ? camera->viewProjection : nullptr, *ui, size, offset, mUIWorldToWindow);
        }
        const bool uiDrawn = ui && !ui->vertices().empty();
        const uint32_t uiDraws = uiDrawn ? uint32_t(ui->draws().size()) : 0;
        const uint32_t uiHud = scene ? std::min(ui ? ui->hudDraw() : 0u, uiDraws) : 0;
        VkImageMemoryBarrier2 depthBarrier{ VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2 };
        depthBarrier.srcStageMask = VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT; // the last frame's HUD
        depthBarrier.srcAccessMask = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        depthBarrier.dstStageMask = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
        depthBarrier.dstAccessMask = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        // Cleared below, unless the UI depth pass filled it with the scene depth.
        const bool depthCopied = scene && mOverlay.depthCopied;
        depthBarrier.oldLayout = depthCopied ? VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED;
        depthBarrier.newLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
        depthBarrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        depthBarrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        depthBarrier.image = mUIDepth.image;
        depthBarrier.subresourceRange = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1 };
        VkDependencyInfo dependency{ VK_STRUCTURE_TYPE_DEPENDENCY_INFO };
        dependency.imageMemoryBarrierCount = 1;
        dependency.pImageMemoryBarriers = &depthBarrier;
        vkCmdPipelineBarrier2(commands, &dependency);
        // The composite's colour writes come before these.
        memoryBarrier(commands, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                      VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);

        VkRenderingAttachmentInfo color{ VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO };
        color.imageView = mViews[image];
        color.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        color.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        VkRenderingAttachmentInfo depth{ VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO };
        depth.imageView = mUIDepth.view;
        depth.imageLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
        depth.loadOp = depthCopied ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_CLEAR; // 0 is farthest, in reversed depth
        depth.storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        VkRenderingInfo rendering{ VK_STRUCTURE_TYPE_RENDERING_INFO };
        rendering.renderArea = { { 0, 0 }, mExtent };
        rendering.layerCount = 1;
        rendering.colorAttachmentCount = 1;
        rendering.pColorAttachments = &color;
        rendering.pDepthAttachment = &depth;
        vkCmdBeginRendering(commands, &rendering);
        const VkViewport windowViewport{ 0.f, 0.f, float(mExtent.width), float(mExtent.height), 0.f, 1.f };
        const VkRect2D windowScissor{ { 0, 0 }, mExtent };
        if (!scene)
        {
            vkCmdSetViewport(commands, 0, 1, &windowViewport);
            vkCmdSetScissor(commands, 0, 1, &windowScissor);
            if (uiDrawn)
            {
                drawUI(commands, slot, *ui, 0, uiDraws);
            }
            vkCmdEndRendering(commands);
            return;
        }
        const VkDescriptorSet sets[2] = { mUISets[mRecordSlot], mSceneSet };
        vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, mScenePipelineLayout, 0, 2, sets, 0, nullptr);

        const ScenePush savedPush = mScenePush;
        setWorldViewport(commands); // as OpenGL draws HUDs: in the world view
        const uint32_t worldOffset = mScenePush.list;
        if (mOverlay.sceneMask)
        {
            vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, mOverlay.outline);
            mScenePush.phase = 0; // OVERLAY_OUTLINE_SCENE
            pushScene(commands);
            vkCmdDraw(commands, 3, 1, 0, 0);
        }
        if (uiHud != 0)
        {
            // The UI's world part draws in the window viewport, its own already folded in.
            vkCmdSetViewport(commands, 0, 1, &windowViewport);
            drawUI(commands, slot, *ui, 0, uiHud);
            // The HUD starts from a cleared depth, as LLDrawPoolHUD clears it.
            VkClearAttachment clear{};
            clear.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
            const VkClearRect rect{ windowScissor, 0, 1 };
            vkCmdClearAttachments(commands, 1, &clear, 1, &rect);
            vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, mScenePipelineLayout, 0, 2, sets, 0, nullptr);
            setWorldViewport(commands);
        }
        if (mOverlay.hudDrawn != 0)
        {
            const uint32_t vertices = CLUSTER_BUCKET_TRIANGLES[CLUSTER_BUCKETS - 1] * 3;
            mScenePush.view = mOverlay.hudView;
            mScenePush.visible = mOverlay.hudList;
            mScenePush.list = 0;
            mScenePush.phase = 0;
            if (mOverlay.hudOpaqueCount != 0)
            {
                vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, mOverlay.hudOpaque);
                vkCmdSetCullMode(commands, VK_CULL_MODE_NONE);
                pushScene(commands);
                vkCmdDraw(commands, vertices, mOverlay.hudOpaqueCount, 0, 0);
            }
            if (mOverlay.hudDrawn > mOverlay.hudOpaqueCount)
            {
                vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, mOverlay.hudBlended);
                vkCmdSetCullMode(commands, VK_CULL_MODE_NONE);
                mScenePush.list = mOverlay.hudOpaqueCount;
                pushScene(commands);
                vkCmdDraw(commands, vertices, mOverlay.hudDrawn - mOverlay.hudOpaqueCount, 0, 0);
            }
            if (mOverlay.hudMask)
            {
                vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, mOverlay.outline);
                mScenePush.phase = 1; // OVERLAY_OUTLINE_HUD
                mScenePush.list = worldOffset;
                pushScene(commands);
                vkCmdDraw(commands, 3, 1, 0, 0);
            }
        }
        mScenePush = savedPush;
        if (uiDraws > uiHud)
        {
            vkCmdSetViewport(commands, 0, 1, &windowViewport);
            vkCmdSetScissor(commands, 0, 1, &windowScissor);
            drawUI(commands, slot, *ui, uiHud, uiDraws);
        }
        vkCmdEndRendering(commands);
        // The UI draws over this, and the HUD's texture feedback lands outside the frame
        // graph: what comes next, this frame's UI or the next frame's graph, sees both.
        memoryBarrier(commands, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                      VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                      VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT);
    }

    bool createMacOITPipelines(std::string& error)
    {
        RasterSetup keys;
        keys.depthTest = true; // against the opaque depth, never writing it
        mMacOIT.keys = createSceneRasterPipeline("asrSceneMacOITV", "asrSceneMacOITKeysF", keys, error);
        RasterSetup tail = keys;
        tail.colors = { MACOIT_MOMENTS_FORMAT, MACOIT_TAIL_DEPTH_FORMAT };
        tail.additive = true;
        mMacOIT.tail = mMacOIT.keys ? createSceneRasterPipeline("asrSceneMacOITV", "asrSceneMacOITTailF", tail, error) : VK_NULL_HANDLE;
        RasterSetup color = tail;
        color.colors = { MACOIT_COLOR_FORMAT, MACOIT_WEIGHTS_FORMAT };
        mMacOIT.colorPass = mMacOIT.tail ? createSceneRasterPipeline("asrSceneMacOITLitV", "asrSceneMacOITColorF", color, error) : VK_NULL_HANDLE;
        color.colors = { MACOIT_COLOR_FORMAT, MACOIT_WEIGHTS_FORMAT, MACOIT_COLOR_FORMAT, MACOIT_WEIGHTS_FORMAT };
        mMacOIT.waterPass = mMacOIT.colorPass ? createSceneRasterPipeline("asrSceneMacOITLitV", "asrSceneMacOITWaterF", color, error) : VK_NULL_HANDLE;
        mMacOIT.resolve = mMacOIT.waterPass ? createComputePipeline("asrSceneMacOITResolveC", error) : VK_NULL_HANDLE;
        mMacOIT.clear = mMacOIT.resolve ? createComputePipeline("asrSceneMacOITClearC", error) : VK_NULL_HANDLE;
        return mMacOIT.clear != VK_NULL_HANDLE;
    }

    void destroyMacOITPipelines()
    {
        for (VkPipeline pipeline : { mMacOIT.keys, mMacOIT.tail, mMacOIT.colorPass, mMacOIT.waterPass, mMacOIT.resolve, mMacOIT.clear })
        {
            if (pipeline != VK_NULL_HANDLE)
            {
                vkDestroyPipeline(mDevice, pipeline, nullptr);
            }
        }
        mMacOIT.keys = mMacOIT.tail = mMacOIT.colorPass = mMacOIT.waterPass = mMacOIT.resolve = mMacOIT.clear = VK_NULL_HANDLE;
    }

    bool updateMacOITWater(uint32_t slot)
    {
        auto& oit = mMacOIT;
        if (!mWaterMoving)
        {
            // The slot fence has completed. Reuse the pair if water reappeared sooner.
            if (oit.farColor.image && mFrame >= oit.lastWaterFrame + FRAMES_IN_FLIGHT)
            {
                destroyTarget(oit.farColor);
                destroyTarget(oit.farWeights);
            }
            return true;
        }
        if (!oit.farColor.image)
        {
            constexpr VkImageUsageFlags usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_STORAGE_BIT;
            if (!createTarget(oit.farColor, MACOIT_COLOR_FORMAT, usage, VK_IMAGE_ASPECT_COLOR_BIT, 8, "Mac OIT far colour") ||
                !createTarget(oit.farWeights, MACOIT_WEIGHTS_FORMAT, usage, VK_IMAGE_ASPECT_COLOR_BIT, 8, "Mac OIT far weights"))
            {
                destroyTarget(oit.farColor);
                destroyTarget(oit.farWeights);
                return false;
            }
            std::fill_n(oit.farBound, FRAMES_IN_FLIGHT, false);
        }
        oit.lastWaterFrame = mFrame;
        if (!oit.farBound[slot])
        {
            writeSceneDescriptors(oit.farSets[slot]);
            oit.farBound[slot] = true;
        }
        return true;
    }

    bool createMacOITTargets()
    {
        constexpr VkImageUsageFlags usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_STORAGE_BIT;
        if (!createTarget(mMacOIT.moments, MACOIT_MOMENTS_FORMAT, usage, VK_IMAGE_ASPECT_COLOR_BIT, 16, "Mac OIT moments") ||
            !createTarget(mMacOIT.tailDepth, MACOIT_TAIL_DEPTH_FORMAT, usage, VK_IMAGE_ASPECT_COLOR_BIT, 4, "Mac OIT tail depth") ||
            !createTarget(mMacOIT.color, MACOIT_COLOR_FORMAT, usage, VK_IMAGE_ASPECT_COLOR_BIT, 8, "Mac OIT colour") ||
            !createTarget(mMacOIT.weights, MACOIT_WEIGHTS_FORMAT, usage, VK_IMAGE_ASPECT_COLOR_BIT, 8, "Mac OIT weights") ||
            !createBufferObject(mMacOIT.state, macoitBytes(mSceneExtent.width, mSceneExtent.height),
                                VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT,
                                "Mac OIT state", MemoryCategory::OIT, true))
        {
            return false;
        }
        mMacOIT.stateFresh = true;
        mMacOIT.tailFresh = true;
        mMacOIT.colorFresh = true;
        return true;
    }

    void destroyMacOITTargets()
    {
        destroyTarget(mMacOIT.moments);
        destroyTarget(mMacOIT.tailDepth);
        destroyTarget(mMacOIT.color);
        destroyTarget(mMacOIT.weights);
        destroyTarget(mMacOIT.farColor);
        destroyTarget(mMacOIT.farWeights);
        destroyBufferObject(mMacOIT.state, MemoryCategory::OIT);
    }

    // The blended lists, early then late, with one draw per list: from the cull's own draws,
    // or with gated set, from GpuSceneCounts::macoitTail, which holds the same draws or none.
    void drawMacOITLists(VkCommandBuffer commands, bool gated)
    {
        for (uint32_t kind = SCENE_BLENDED_KIND; kind < SCENE_KINDS; ++kind)
        {
            vkCmdSetCullMode(commands, (kind & 1) ? VK_CULL_MODE_NONE : VK_CULL_MODE_BACK_BIT);
            for (uint32_t bucket = 0; bucket < CLUSTER_BUCKETS; ++bucket)
            {
                const uint32_t list = sceneList(kind, bucket);
                vkCmdPushConstants(commands, mScenePipelineLayout, scenePushStages(),offsetof(ScenePush, list), sizeof(list), &list);
                for (uint32_t late = 0; late < 2; ++late)
                {
                    const uint64_t at = gated ? offsetof(GpuSceneCounts, macoitTail) +
                                                    (late * SCENE_BLENDED_LISTS + list - sceneList(SCENE_BLENDED_KIND, 0)) * sizeof(GpuDrawArguments)
                                              : (late ? offsetof(GpuSceneCounts, late) : offsetof(GpuSceneCounts, early)) + list * sizeof(GpuDrawArguments);
                    vkCmdDrawIndirect(commands, mSceneCounts.buffer, at, 1, sizeof(GpuDrawArguments));
                }
            }
        }
    }

    // One Mac OIT raster pass over the blended lists. targets are its colour targets, loaded:
    // 0 wherever the last frame drew nothing, cleared only on their first use (fresh).
    bool passMacOIT(VkPipeline pipeline, std::initializer_list<const TargetImage*> targets, bool gated, bool* fresh = nullptr)
    {
        VkCommandBuffer commands = mRecordCommands;
        std::vector<VkRenderingAttachmentInfo> colors;
        for (const TargetImage* target : targets)
        {
            VkRenderingAttachmentInfo color{ VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO };
            color.imageView = target->view;
            color.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            // Far sums are disposable. Only the near pair gets sparse cleanup.
            color.loadOp = (fresh && *fresh) || colors.size() >= 2 ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
            color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            colors.push_back(color);
        }
        if (fresh)
        {
            *fresh = false;
        }
        VkRenderingAttachmentInfo depth{ VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO };
        depth.imageView = mDepthImage.view;
        depth.imageLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
        depth.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        depth.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        VkRenderingInfo rendering{ VK_STRUCTURE_TYPE_RENDERING_INFO };
        rendering.renderArea = { { 0, 0 }, mSceneExtent };
        rendering.layerCount = 1;
        rendering.colorAttachmentCount = uint32_t(colors.size());
        rendering.pColorAttachments = colors.data();
        rendering.pDepthAttachment = &depth;
        vkCmdBeginRendering(commands, &rendering);

        const VkViewport viewport{ 0.f, 0.f, float(mSceneExtent.width), float(mSceneExtent.height), 0.f, 1.f };
        const VkRect2D scissor{ { 0, 0 }, mSceneExtent };
        vkCmdSetViewport(commands, 0, 1, &viewport);
        vkCmdSetScissor(commands, 0, 1, &scissor);
        const VkDescriptorSet sets[2] = { mUISets[mRecordSlot], mSceneSet };
        vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, mScenePipelineLayout, 0, 2, sets, 0, nullptr);
        vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
        pushScene(commands);
        drawMacOITLists(commands, gated);
        vkCmdEndRendering(commands);
        return true;
    }

    bool passMacOITKeys()
    {
        if (mMacOIT.stateFresh)
        {
            // Start with empty keys and zero counts, farthest depths, and tile flags.
            VkCommandBuffer commands = mRecordCommands;
            const uint64_t pixels = uint64_t(mSceneExtent.width) * mSceneExtent.height;
            const uint64_t keyBytes = pixels * MACOIT_LAYERS * sizeof(uint32_t);
            memoryBarrier(commands, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
                          VK_PIPELINE_STAGE_2_CLEAR_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
            vkCmdFillBuffer(commands, mMacOIT.state.buffer, 0, keyBytes, MACOIT_EMPTY_KEY);
            vkCmdFillBuffer(commands, mMacOIT.state.buffer, keyBytes, macoitBytes(mSceneExtent.width, mSceneExtent.height) - keyBytes, 0);
            memoryBarrier(commands, VK_PIPELINE_STAGE_2_CLEAR_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                          VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
            mMacOIT.stateFresh = false;
        }
        return passMacOIT(mMacOIT.keys, {}, false);
    }

    bool passMacOITGate()
    {
        VkCommandBuffer commands = mRecordCommands;
        vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, mCullPipeline);
        mScenePush.phase = MACOIT_GATE;
        pushScene(commands);
        vkCmdDispatch(commands, 1, 1, 1); // 2 * SCENE_BLENDED_LISTS draws fit one workgroup
        return true;
    }

    bool passMacOITResolve(bool farLayers = false)
    {
        VkCommandBuffer commands = mRecordCommands;
        const VkDescriptorSet sets[2] = { mUISets[mRecordSlot], farLayers ? mMacOIT.farSets[mRecordSlot] : mSceneSet };
        vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, mMacOIT.resolve);
        vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_COMPUTE, mScenePipelineLayout, 0, 2, sets, 0, nullptr);
        pushScene(commands);
        // A group per tile the keys listed, as the gate counted them: none on an opaque frame.
        // Then the same tiles back to empty, once the resolve has read them.
        const uint64_t arguments = macoitResolveArgumentsOffset(mSceneExtent.width, mSceneExtent.height);
        vkCmdDispatchIndirect(commands, mMacOIT.state.buffer, arguments);
        if (farLayers)
        {
            return true; // the near resolve still needs the tile list and counts
        }
        memoryBarrier(commands, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_READ_BIT,
                      VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
        vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, mMacOIT.clear);
        vkCmdDispatchIndirect(commands, mMacOIT.state.buffer, arguments);
        return true;
    }

    // FrameCapture: a host buffer the size of the window, made on the first request and
    // remade when the window grows. Only 8-bit surfaces, the formats the device picks.
    void ensureCaptureBuffer()
    {
        const bool eightBit = mSurfaceFormat.format == VK_FORMAT_B8G8R8A8_UNORM || mSurfaceFormat.format == VK_FORMAT_B8G8R8A8_SRGB ||
                              mSurfaceFormat.format == VK_FORMAT_R8G8B8A8_UNORM || mSurfaceFormat.format == VK_FORMAT_R8G8B8A8_SRGB;
        const uint64_t bytes = uint64_t(mExtent.width) * mExtent.height * 4;
        if (!mSwapchainReadable || !eightBit || bytes == 0)
        {
            destroyCaptureBuffer();
            return;
        }
        if (mCaptureBuffer != VK_NULL_HANDLE && mCaptureBytes >= bytes)
        {
            return;
        }
        destroyCaptureBuffer();
        VkBufferCreateInfo buffer{ VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
        buffer.size = bytes;
        buffer.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        VmaAllocationCreateInfo allocation{};
        allocation.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST;
        allocation.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
        VmaAllocationInfo info{};
        if (vmaCreateBuffer(mAllocator, &buffer, &allocation, &mCaptureBuffer, &mCaptureAllocation, &info) != VK_SUCCESS)
        {
            mCaptureBuffer = VK_NULL_HANDLE;
            mCaptureAllocation = VK_NULL_HANDLE;
            return;
        }
        mCaptureMapped = info.pMappedData;
        mCaptureBytes = bytes;
    }

    void destroyCaptureBuffer()
    {
        if (mCaptureBuffer != VK_NULL_HANDLE)
        {
            vmaDestroyBuffer(mAllocator, mCaptureBuffer, mCaptureAllocation);
        }
        mCaptureBuffer = VK_NULL_HANDLE;
        mCaptureAllocation = VK_NULL_HANDLE;
        mCaptureMapped = nullptr;
        mCaptureBytes = 0;
    }

    // Waits for the frame just submitted, then copies its pixels out as RGBA.
    void readCapture(uint32_t slot, FrameCapture& capture)
    {
        if (!check(vkWaitForFences(mDevice, 1, &mFences[slot], VK_TRUE, UINT64_MAX), "wait for capture"))
        {
            return;
        }
        vmaInvalidateAllocation(mAllocator, mCaptureAllocation, 0, VK_WHOLE_SIZE);
        capture.width = mExtent.width;
        capture.height = mExtent.height;
        capture.rgba.resize(size_t(capture.width) * capture.height * 4);
        const uint8_t* source = static_cast<const uint8_t*>(mCaptureMapped);
        const bool bgra = mSurfaceFormat.format == VK_FORMAT_B8G8R8A8_UNORM || mSurfaceFormat.format == VK_FORMAT_B8G8R8A8_SRGB;
        for (size_t i = 0; i < capture.rgba.size(); i += 4)
        {
            capture.rgba[i + 0] = source[i + (bgra ? 2 : 0)];
            capture.rgba[i + 1] = source[i + 1];
            capture.rgba[i + 2] = source[i + (bgra ? 0 : 2)];
            capture.rgba[i + 3] = 255;
        }
        capture.linearWidth = mLinearExtent.width;
        capture.linearHeight = mLinearExtent.height;
        capture.linearRgba.clear();
        if (capture.linear && mLinearExtent.width != 0)
        {
            const size_t halves = size_t(mLinearExtent.width) * mLinearExtent.height * 4;
            vmaInvalidateAllocation(mAllocator, mLinearReadback.allocation, 0, halves * sizeof(uint16_t));
            const uint16_t* linear = static_cast<const uint16_t*>(mLinearReadback.mapped);
            capture.linearRgba.assign(linear, linear + halves);
        }
        capture.done = true;
    }

    // Bloom's levels down from the scene colour, then back up: each dispatch reads what the
    // one before wrote (asrSceneBloomC.glsl). Nothing to spread: the composite skips it too.
    bool passBloom()
    {
        if (mRecordTone.bloom <= 0.f && mRecordTone.glow <= 0.f)
        {
            return true;
        }
        VkCommandBuffer commands = mRecordCommands;
        const VkDescriptorSet sets[2] = { mUISets[mRecordSlot], mSceneSet };
        vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, mBloomPipeline);
        vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_COMPUTE, mScenePipelineLayout, 0, 2, sets, 0, nullptr);
        const uint32_t phase = mScenePush.phase;
        bool first = true;
        dispatchBloomPasses(mRecordTone, [&](uint32_t level, uint32_t operation)
        {
            if (!first)
            {
                memoryBarrier(commands, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                              VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
            }
            first = false;
            mScenePush.phase = level | operation;
            pushScene(commands);
            const uint32_t width = bloomLevelSize(mSceneExtent.width, level);
            const uint32_t height = bloomLevelSize(mSceneExtent.height, level);
            vkCmdDispatch(commands, (width + RESOLVE_GROUP_SIZE - 1) / RESOLVE_GROUP_SIZE, (height + RESOLVE_GROUP_SIZE - 1) / RESOLVE_GROUP_SIZE, 1);
        });
        mScenePush.phase = phase;
        return true;
    }

    // Tone mapping, SMAA and what they need (asrAntialias.glsl).
    struct Antialias
    {
        VkPipeline pipelines[AntialiasProgramCount]{};
        VkDescriptorSet sets[FRAMES_IN_FLIGHT]{};
        bool bound[FRAMES_IN_FLIGHT]{};
        TargetImage copy;    // 8-bit display values
        TargetImage weights;
        TargetImage edges;
        uint64_t lastFrame = 0; // that used them
        uint32_t tables = 0;    // both lookup tables' texture slots
        uint32_t smaa = 0;      // this frame's quality plus one, 0 off
        bool runs = false;      // this frame's scene colour ends as display values
    };
    Antialias mAntialias;

    void destroyAntialiasTargets()
    {
        destroyTarget(mAntialias.copy);
        destroyTarget(mAntialias.weights);
        destroyTarget(mAntialias.edges);
    }

    // Before the frame is recorded: SMAA's images while it is on, and this slot's set.
    bool updateAntialias(uint32_t slot, uint32_t debugView)
    {
        Antialias& aa = mAntialias;
        aa.smaa = antialiasSmaa(mRecordTone, debugView, aa.tables);
        aa.runs = antialiasRuns(mRecordTone, debugView, aa.tables);
        if (aa.smaa == 0)
        {
            if (aa.copy.image && mFrame >= aa.lastFrame + FRAMES_IN_FLIGHT)
            {
                destroyAntialiasTargets(); // no frame in flight reads them
            }
            return true;
        }
        if (!aa.copy.image)
        {
            if (!createTarget(aa.copy, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_STORAGE_BIT, VK_IMAGE_ASPECT_COLOR_BIT, 4, "antialiasing copy") ||
                !createTarget(aa.weights, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_STORAGE_BIT, VK_IMAGE_ASPECT_COLOR_BIT, 4, "antialiasing weights") ||
                !createTarget(aa.edges, VK_FORMAT_R8G8_UNORM, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, VK_IMAGE_ASPECT_COLOR_BIT, 2, "antialiasing edges"))
            {
                destroyAntialiasTargets();
                return false;
            }
            std::fill_n(aa.bound, FRAMES_IN_FLIGHT, false);
        }
        aa.lastFrame = mFrame;
        if (!aa.bound[slot])
        {
            const std::pair<uint32_t, VkImageView> views[] = { { 9, mSceneColorImage.view },
                                                               { 19, mBloomImage.view },
                                                               { ANTIALIAS_BINDING_COPY, aa.copy.view },
                                                               { ANTIALIAS_BINDING_WEIGHTS, aa.weights.view },
                                                               { ANTIALIAS_BINDING_EDGES, aa.edges.view },
                                                               { ANTIALIAS_BINDING_EDGES_SAMPLED, aa.edges.view } };
            VkDescriptorImageInfo images[std::size(views)]{};
            VkWriteDescriptorSet writes[std::size(views)]{};
            for (uint32_t i = 0; i < std::size(views); ++i)
            {
                images[i].imageView = views[i].second;
                images[i].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
                writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
                writes[i].dstSet = aa.sets[slot];
                writes[i].dstBinding = views[i].first;
                writes[i].descriptorCount = 1;
                writes[i].descriptorType = sceneBindingSampled(views[i].first) ? VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
                writes[i].pImageInfo = &images[i];
            }
            vkUpdateDescriptorSets(mDevice, uint32_t(std::size(views)), writes, 0, nullptr);
            aa.bound[slot] = true;
        }
        return true;
    }

    bool passAntialias()
    {
        Antialias& aa = mAntialias;
        if (!aa.runs)
        {
            return true;
        }
        VkCommandBuffer commands = mRecordCommands;
        if (aa.smaa != 0)
        {
            // Written whole every frame: what the last one left is dropped.
            VkImageMemoryBarrier2 barriers[3]{};
            const VkImage images[3] = { aa.copy.image, aa.weights.image, aa.edges.image };
            for (uint32_t i = 0; i < 3; ++i)
            {
                barriers[i].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
                barriers[i].srcStageMask = barriers[i].dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
                barriers[i].dstAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
                barriers[i].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
                barriers[i].newLayout = VK_IMAGE_LAYOUT_GENERAL;
                barriers[i].srcQueueFamilyIndex = barriers[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                barriers[i].image = images[i];
                barriers[i].subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
            }
            VkDependencyInfo dependency{ VK_STRUCTURE_TYPE_DEPENDENCY_INFO };
            dependency.imageMemoryBarrierCount = 3;
            dependency.pImageMemoryBarriers = barriers;
            vkCmdPipelineBarrier2(commands, &dependency);
        }
        const VkDescriptorSet sets[2] = { mUISets[mRecordSlot], aa.smaa != 0 ? aa.sets[mRecordSlot] : mSceneSet };
        vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_COMPUTE, mScenePipelineLayout, 0, 2, sets, 0, nullptr);
        const uint32_t list = mScenePush.list;
        const uint32_t phase = mScenePush.phase;
        dispatchAntialias(aa.smaa, aa.tables, [&](AntialiasProgram program, uint32_t pushList, uint32_t pushPhase)
        {
            if (program != AntialiasTone && program != AntialiasToneCopy)
            {
                memoryBarrier(commands, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                              VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
            }
            vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, aa.pipelines[program]);
            mScenePush.list = pushList;
            mScenePush.phase = pushPhase;
            pushScene(commands);
            vkCmdDispatch(commands, (mSceneExtent.width + 7) / 8, (mSceneExtent.height + 7) / 8, 1);
        });
        mScenePush.list = list;
        mScenePush.phase = phase;
        return true;
    }

    void setMacOITBodies()
    {
        mGraph.setBody(PassMacOITKeys, [this]() { return passMacOITKeys(); });
        mGraph.setBody(PassMacOITGate, [this]() { return passMacOITGate(); });
        mGraph.setBody(PassMacOITTail, [this]() { return passMacOIT(mMacOIT.tail, { &mMacOIT.moments, &mMacOIT.tailDepth }, true, &mMacOIT.tailFresh); });
        mGraph.setBody(PassMacOITColor, [this]()
        {
            auto& oit = mMacOIT;
            return mWaterMoving ? passMacOIT(oit.waterPass, { &oit.color, &oit.weights, &oit.farColor, &oit.farWeights }, false, &oit.colorFresh)
                                 : passMacOIT(oit.colorPass, { &oit.color, &oit.weights }, false, &oit.colorFresh);
        });
        mGraph.setBody(PassMacOITFar, [this]() { return passMacOITResolve(true); });
        mGraph.setBody(PassMacOITResolve, [this]() { return passMacOITResolve(); });
        mGraph.setBody(PassSelectionMask, [this]() { return passSelectionMask(); });
        mGraph.setBody(PassUIDepth, [this]() { return passUIDepth(); });
    }

    void destroyScene()
    {
        for (GpuBuffer& chunk : mSceneChunks)
        {
            destroyBufferObject(chunk);
        }
        mSceneChunks.clear();
        for (GpuBuffer& table : mSceneTables)
        {
            destroyBufferObject(table);
        }
        for (RetiredBuffer& retired : mRetiredBuffers)
        {
            destroyBufferObject(retired.buffer);
        }
        mRetiredBuffers.clear();
        destroyBufferObject(mSceneVisible);
        destroyBufferObject(mSceneRetest);
        destroyBufferObject(mSceneSkinWork);
        destroyBufferObject(mSceneGroups);
        destroyBufferObject(mSceneCounts);
        destroyBufferObject(mTextureFeedback);
        destroyBufferObject(mScenePyramid, MemoryCategory::RenderTargets);
        destroyBufferObject(mResolveTiles, MemoryCategory::RenderTargets);
        destroyBufferObject(mLightMasks, MemoryCategory::RenderTargets);
        destroyBuffer(mSceneCountsTemplate, MemoryCategory::Staging);
        for (uint32_t i = 0; i < FRAMES_IN_FLIGHT; ++i)
        {
            destroyBuffer(mSceneViews[i], MemoryCategory::Staging);
            destroyBuffer(mSceneStaging[i], MemoryCategory::Staging);
            destroyBuffer(mSceneOverflow[i], MemoryCategory::Staging);
            destroyBuffer(mSceneReadback[i], MemoryCategory::Staging);
            destroyBuffer(mFeedbackReadback[i], MemoryCategory::Staging);
            destroyBuffer(mAuditReadback[i], MemoryCategory::Staging);
            if (i == 0)
            {
                destroyBuffer(mLinearReadback, MemoryCategory::Staging);
            }
        }
        destroyTarget(mSurfaceNormals);
        destroyTarget(mAmbientOcclusion);
        destroyTarget(mAmbientOcclusionBlur);
        destroyTarget(mVisibilityImage);
        destroyTarget(mDepthImage);
        destroyTarget(mContactMask);
        destroyTarget(mSunShadowScreen);
        destroyTarget(mSunShadowBlur);
        destroyTarget(mAuditImage);
        destroyTarget(mSceneColorImage);
        destroyTarget(mRefractionImage);
        destroyTarget(mRippleImage);
        for (TargetImage& target : mPlanarTargets)
        {
            destroyTarget(target);
        }
        destroyBufferObject(mPlanarWork, MemoryCategory::RenderTargets);
        destroyTarget(mBloomImage);
        destroyAntialiasTargets();
        for (VkPipeline& pipeline : mAntialias.pipelines)
        {
            vkDestroyPipeline(mDevice, pipeline, nullptr);
            pipeline = VK_NULL_HANDLE;
        }
        destroyTarget(mSelectionMask);
        destroyTarget(mSelectionTiles);
        destroyTarget(mUIDepth);
        destroyMacOITTargets();
        destroyMacOITPipelines();
        destroyShadows();
        destroyProbes();
        destroyWaterSpectrum();
        destroySky();
        destroyOverlay();
        for (VkPipeline pipeline : { mCullPipeline, mPyramidPipeline, mMeshArgumentsPipeline, mVisibilityPipeline, mMaskedPipeline, mClassifyPipeline, mLightTilesPipeline, mResolvePipelines[0],
                                     mResolvePipelines[1], mResolvePipelines[2], mSunShadowPipelines[0], mSunShadowPipelines[1],
                                     mSunShadowBlurPipeline, mAmbientOcclusionPipeline, mWakePipeline, mImpactPipeline, mWaterPipeline, mWaterExclusionPipeline, mCompositePipeline, mBloomPipeline, mSkinPipeline,
                                     mTextureMipPipeline, mEncodeBC1Pipeline, mEncodeBC45Pipeline, mEncodeBC7Pipeline })
        {
            if (pipeline != VK_NULL_HANDLE)
            {
                vkDestroyPipeline(mDevice, pipeline, nullptr);
            }
        }
        if (mSceneQueries != VK_NULL_HANDLE)
        {
            vkDestroyQueryPool(mDevice, mSceneQueries, nullptr);
        }
        if (mScenePipelineLayout != VK_NULL_HANDLE)
        {
            vkDestroyPipelineLayout(mDevice, mScenePipelineLayout, nullptr);
        }
        if (mScenePool != VK_NULL_HANDLE)
        {
            vkDestroyDescriptorPool(mDevice, mScenePool, nullptr);
        }
        if (mSceneSetLayout != VK_NULL_HANDLE)
        {
            vkDestroyDescriptorSetLayout(mDevice, mSceneSetLayout, nullptr);
        }
    }

    // Creating a pipeline is slow, so each is made once, on first use, and UI code
    // only ever uses a handful.
    VkPipeline uiPipeline(const UIBlend& blendState, UIPrimitive primitive)
    {
        const uint32_t key = blendState.key() | uint32_t(primitive) << 16;
        const auto found = mUIPipelines.find(key);
        if (found != mUIPipelines.end())
        {
            return found->second;
        }

        VkPipelineShaderStageCreateInfo stages[2] = { { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO },
                                                      { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO } };
        stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
        stages[0].module = mUIVertexShader;
        stages[0].pName = "main";
        stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
        stages[1].module = mUIFragmentShader;
        stages[1].pName = "main";

        const VkVertexInputBindingDescription binding{ 0, sizeof(UIVertex), VK_VERTEX_INPUT_RATE_VERTEX };
        const VkVertexInputAttributeDescription attributes[4] = {
            { 0, 0, VK_FORMAT_R32G32B32A32_SFLOAT, offsetof(UIVertex, position) },
            { 1, 0, VK_FORMAT_R32G32_SFLOAT, offsetof(UIVertex, uv) },
            { 2, 0, VK_FORMAT_R8G8B8A8_UNORM, offsetof(UIVertex, color) },
            { 3, 0, VK_FORMAT_R32_UINT, offsetof(UIVertex, texture) } };
        VkPipelineVertexInputStateCreateInfo vertexInput{ VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
        vertexInput.vertexBindingDescriptionCount = 1;
        vertexInput.pVertexBindingDescriptions = &binding;
        vertexInput.vertexAttributeDescriptionCount = 4;
        vertexInput.pVertexAttributeDescriptions = attributes;

        VkPipelineInputAssemblyStateCreateInfo assembly{ VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO };
        assembly.topology = primitive == UIPrimitive::Triangles ? VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST
                          : primitive == UIPrimitive::Lines     ? VK_PRIMITIVE_TOPOLOGY_LINE_LIST
                                                                : VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
        VkPipelineViewportStateCreateInfo viewport{ VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
        viewport.viewportCount = 1;
        viewport.scissorCount = 1;
        VkPipelineRasterizationStateCreateInfo raster{ VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
        raster.polygonMode = VK_POLYGON_MODE_FILL;
        raster.cullMode = VK_CULL_MODE_NONE;
        raster.lineWidth = 1.f;
        VkPipelineMultisampleStateCreateInfo multisample{ VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
        multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

        VkPipelineColorBlendAttachmentState attachment{};
        attachment.blendEnable = VK_TRUE;
        attachment.srcColorBlendFactor = toVulkan(blendState.colorSource);
        attachment.dstColorBlendFactor = toVulkan(blendState.colorDest);
        attachment.colorBlendOp = VK_BLEND_OP_ADD;
        attachment.srcAlphaBlendFactor = toVulkan(blendState.alphaSource);
        attachment.dstAlphaBlendFactor = toVulkan(blendState.alphaDest);
        attachment.alphaBlendOp = VK_BLEND_OP_ADD;
        attachment.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
        VkPipelineColorBlendStateCreateInfo blend{ VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
        blend.attachmentCount = 1;
        blend.pAttachments = &attachment;

        // Depth and culling change per draw (see UIDraw), in the UI depth's rendering.
        // GL's counter-clockwise front, seen through the Y flip of asrUIV.glsl.
        raster.frontFace = VK_FRONT_FACE_CLOCKWISE;
        VkPipelineDepthStencilStateCreateInfo depthStencil{ VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO };
        const VkDynamicState dynamics[] = { VK_DYNAMIC_STATE_VIEWPORT,          VK_DYNAMIC_STATE_SCISSOR,
                                            VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE, VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE,
                                            VK_DYNAMIC_STATE_DEPTH_COMPARE_OP,  VK_DYNAMIC_STATE_CULL_MODE };
        VkPipelineDynamicStateCreateInfo dynamic{ VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO };
        dynamic.dynamicStateCount = uint32_t(std::size(dynamics));
        dynamic.pDynamicStates = dynamics;
        VkPipelineRenderingCreateInfo rendering{ VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO };
        rendering.colorAttachmentCount = 1;
        rendering.pColorAttachmentFormats = &mSurfaceFormat.format;
        rendering.depthAttachmentFormat = DEPTH_FORMAT;

        VkGraphicsPipelineCreateInfo create{ VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, &rendering };
        create.stageCount = 2;
        create.pStages = stages;
        create.pVertexInputState = &vertexInput;
        create.pInputAssemblyState = &assembly;
        create.pViewportState = &viewport;
        create.pRasterizationState = &raster;
        create.pMultisampleState = &multisample;
        create.pDepthStencilState = &depthStencil;
        create.pColorBlendState = &blend;
        create.pDynamicState = &dynamic;
        create.layout = mUIPipelineLayout;

        VkPipeline pipeline = VK_NULL_HANDLE;
        if (!check(vkCreateGraphicsPipelines(mDevice, VK_NULL_HANDLE, 1, &create, nullptr, &pipeline), "create UI pipeline"))
        {
            return VK_NULL_HANDLE;
        }
        mUIPipelines[key] = pipeline;
        return pipeline;
    }

    // Makes the buffer hold at least bytes. The frame using it has finished, so
    // the old buffer can go at once. cpuReads asks for memory the CPU reads quickly:
    // the default is video memory it writes directly, where a read can cost hundreds of
    // milliseconds for one full-screen image.
    bool growBuffer(MappedBuffer& buffer, uint64_t bytes, VkBufferUsageFlags usage, MemoryCategory category, const char* what, bool cpuReads = false)
    {
        if (buffer.buffer != VK_NULL_HANDLE && buffer.size >= bytes)
        {
            return true;
        }
        const uint64_t size = std::max<uint64_t>(std::max(bytes, buffer.size * 2), 1024 * 1024);
        destroyBuffer(buffer, category);
        // Every frame needs these, and they are small: counted anyway, and textures and
        // avatars give way. Refusing one stopped the renderer.
        mMemoryBudget.reserveAnyway(category, size);

        VkBufferCreateInfo create{ VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
        create.size = size;
        create.usage = usage;
        VmaAllocationCreateInfo allocation{};
        allocation.usage = cpuReads ? VMA_MEMORY_USAGE_AUTO_PREFER_HOST : VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
        allocation.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT
                         | (cpuReads ? VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT : VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT);
        VmaAllocationInfo info{};
        if (!check(vmaCreateBuffer(mAllocator, &create, &allocation, &buffer.buffer, &buffer.allocation, &info), what))
        {
            mMemoryBudget.release(category, size);
            return false;
        }
        buffer.mapped = info.pMappedData;
        buffer.size = size;
        return true;
    }

    // The frame's local lights (GpuLights), written by the CPU, one per frame in flight.
    bool createLightViews()
    {
        for (MappedBuffer& lights : mLightViews)
        {
            if (!growBuffer(lights, sizeof(GpuLights), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                            MemoryCategory::Staging, "light view"))
            {
                return false;
            }
        }
        return true;
    }

    void destroyBuffer(MappedBuffer& buffer, MemoryCategory category)
    {
        if (buffer.buffer != VK_NULL_HANDLE)
        {
            vmaDestroyBuffer(mAllocator, buffer.buffer, buffer.allocation);
            mMemoryBudget.release(category, buffer.size);
        }
        buffer = MappedBuffer();
    }

    // Copies a new list to this frame's vertex buffer. A list that has not changed
    // costs nothing here, which is what lets the render thread replay it at world rate.
    bool prepareUI(uint32_t slot, const UIList* ui)
    {
        if (!ui || ui->vertices().empty())
        {
            return true;
        }
        if (mUIBufferGeneration[slot] != ui->generation)
        {
            const uint64_t bytes = ui->vertices().size() * sizeof(UIVertex);
            if (!growBuffer(mUIBuffers[slot], bytes, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, MemoryCategory::UI, "UI vertex buffer"))
            {
                return false;
            }
            memcpy(mUIBuffers[slot].mapped, ui->vertices().data(), bytes);
            vmaFlushAllocation(mAllocator, mUIBuffers[slot].allocation, 0, bytes);
            mUIBufferGeneration[slot] = ui->generation;
        }
        if (mUIPipelineGeneration != ui->generation)
        {
            // Only what the list uses gets made.
            mUIDrawPipelines.assign(ui->blends().size() * size_t(UIPrimitive::Count), VK_NULL_HANDLE);
            for (const UIDraw& draw : ui->draws())
            {
                VkPipeline& pipeline = mUIDrawPipelines[draw.blend * size_t(UIPrimitive::Count) + uint32_t(draw.primitive)];
                if (pipeline == VK_NULL_HANDLE)
                {
                    pipeline = uiPipeline(ui->blends()[draw.blend], draw.primitive);
                    if (pipeline == VK_NULL_HANDLE)
                    {
                        return false;
                    }
                }
            }
            mUIPipelineGeneration = ui->generation;
        }
        return true;
    }

    static void textureBarrier(VkCommandBuffer commands, VkImage image, uint32_t mipLevels, VkImageLayout from, VkImageLayout to,
                               VkPipelineStageFlags2 srcStage, VkAccessFlags2 srcAccess,
                               VkPipelineStageFlags2 dstStage, VkAccessFlags2 dstAccess, uint32_t firstLevel = 0)
    {
        VkImageMemoryBarrier2 barrier{ VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2 };
        barrier.srcStageMask = srcStage;
        barrier.srcAccessMask = srcAccess;
        barrier.dstStageMask = dstStage;
        barrier.dstAccessMask = dstAccess;
        barrier.oldLayout = from;
        barrier.newLayout = to;
        barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.image = image;
        barrier.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, firstLevel, mipLevels, 0, 1 };
        VkDependencyInfo dependency{ VK_STRUCTURE_TYPE_DEPENDENCY_INFO };
        dependency.imageMemoryBarrierCount = 1;
        dependency.pImageMemoryBarriers = &barrier;
        vkCmdPipelineBarrier2(commands, &dependency);
    }

    // Brings this frame's texture array up to date, now that the frame that last used it has
    // finished. A slot with no image reads white, the first texture made.
    void bringSlots(uint32_t frameSlot)
    {
        if (mTextureObjects.empty() || mTextureObjects[0].view == VK_NULL_HANDLE)
        {
            return; // nothing is drawn with textures before white exists
        }
        const VkImageView white = mTextureObjects[0].view;
        const auto imageOf = [&](uint32_t slot)
        {
            VkImageView view = slot < mTextureObjects.size() && mTextureObjects[slot].view != VK_NULL_HANDLE ? mTextureObjects[slot].view : white;
            if (slot == WATER_SPECTRUM_SLOT && mSpectrumReady)
            {
                view = mSpectrumImage.view; // the water's wave slopes (asratmosphere.h)
            }
            if (slot == WATER_FOCUS_SLOT && mSpectrumReady)
            {
                view = mFocusImage.view; // the light the waves focus
            }
            if (slot == WATER_WHITECAP_SLOT && mSpectrumReady)
            {
                view = mWhitecapImage.view; // the crests' lasting foam
            }
            return VkDescriptorImageInfo{ VK_NULL_HANDLE, view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
        };
        mSlotImages.clear();
        mSlotWrites.clear();
        bool all = false;
        mSlotCopies.bring(frameSlot,
            [&](uint32_t slot)
            {
                mSlotImages.push_back(imageOf(slot));
                VkWriteDescriptorSet write{ VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
                write.dstArrayElement = slot;
                write.descriptorCount = 1;
                mSlotWrites.push_back(write);
            },
            [&]()
            {
                all = true;
                for (uint32_t slot = 0; slot < MAX_TEXTURES; ++slot)
                {
                    mSlotImages.push_back(imageOf(slot));
                }
                VkWriteDescriptorSet write{ VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
                write.dstArrayElement = 0;
                write.descriptorCount = MAX_TEXTURES;
                mSlotWrites.push_back(write);
            });
        for (size_t i = 0; i < mSlotWrites.size(); ++i)
        {
            VkWriteDescriptorSet& write = mSlotWrites[i];
            write.dstSet = mUISets[frameSlot];
            write.dstBinding = 0;
            write.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
            write.pImageInfo = all ? mSlotImages.data() : &mSlotImages[i];
        }
        if (!mSlotWrites.empty())
        {
            vkUpdateDescriptorSets(mDevice, uint32_t(mSlotWrites.size()), mSlotWrites.data(), 0, nullptr);
        }
    }

    // Fills a new texture with the mips a larger one already has, with no pixels sent.
    void copySmallerMips(VkCommandBuffer commands, const Texture& texture, const Texture& source, uint32_t sourceMip)
    {
        constexpr VkPipelineStageFlags2 COPY = VK_PIPELINE_STAGE_2_COPY_BIT;
        textureBarrier(commands, texture.image, texture.mipLevels, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                       VK_PIPELINE_STAGE_2_NONE, 0, COPY, VK_ACCESS_2_TRANSFER_WRITE_BIT);
        textureBarrier(commands, source.image, source.mipLevels, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                       TEXTURE_READ_STAGES, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, COPY, VK_ACCESS_2_TRANSFER_READ_BIT);

        std::vector<VkImageCopy> copies(texture.mipLevels);
        for (uint32_t level = 0; level < texture.mipLevels; ++level)
        {
            VkImageCopy& copy = copies[level];
            copy.srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, sourceMip + level, 0, 1 };
            copy.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, level, 0, 1 };
            copy.extent = { std::max(texture.width >> level, 1u), std::max(texture.height >> level, 1u), 1 };
        }
        vkCmdCopyImage(commands, source.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, texture.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                       uint32_t(copies.size()), copies.data());

        textureBarrier(commands, source.image, source.mipLevels, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                       COPY, VK_ACCESS_2_TRANSFER_READ_BIT, TEXTURE_READ_STAGES, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        textureBarrier(commands, texture.image, texture.mipLevels, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                       COPY, VK_ACCESS_2_TRANSFER_WRITE_BIT, TEXTURE_READ_STAGES, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    }

    // The memory was counted when the main thread asked for this texture. Video memory
    // really running out shows as white and is not an error.
    bool createTexture(VkCommandBuffer commands, const TextureCommand& command)
    {
        mTextureReplacements.begin(command.slot);
        if (mTextureObjects.size() <= command.slot)
        {
            mTextureObjects.resize(command.slot + 1);
        }
        if (command.replace)
        {
            // Replaced again before it was published: the unfinished one goes.
            const auto pending = mPendingTextures.find(command.slot);
            if (pending != mPendingTextures.end())
            {
                mFreedTextures.push_back({ pending->second, mFrame + FRAMES_IN_FLIGHT + 1 });
                mPendingTextures.erase(pending);
            }
        }
        const uint64_t bytes = textureBytes(command.desc);
        uint32_t sourceMip = 0;
        if (command.sourceSlot != 0)
        {
            // Shrink offsets queued against a failed/unpublished replacement are not
            // authoritative. Copy from the actual resident image, or keep it unchanged.
            const Texture* source = command.sourceSlot < mTextureObjects.size() ? &mTextureObjects[command.sourceSlot] : nullptr;
            if (!source || source->image == VK_NULL_HANDLE || source->desc.format != command.desc.format || source->desc.swizzle != command.desc.swizzle ||
                !textureMipCopyLevel(source->width, source->height, source->mipLevels,
                                     command.desc.width, command.desc.height, command.desc.mipLevels, sourceMip))
            {
                ++mTextureCopiesRejected;
                if (command.replace) mTextureReplacements.fail(command.slot);
                mMemoryBudget.release(MemoryCategory::Textures, bytes);
                return true; // no pending image: the following publish cannot expose a clear
            }
            mTextureCopiesRebased += sourceMip != command.sourceMip ? 1 : 0;
            if (command.replace && command.sourceSlot == command.slot && sourceMip == 0 && source->mipLevels == command.desc.mipLevels)
            {
                // A failed earlier grow may mean the resident image already is exactly
                // the requested size. Keep it, including a 1x1 image with no copy-source usage.
                mMemoryBudget.release(MemoryCategory::Textures, bytes);
                return true;
            }
        }
        // A replacement is built out of sight, and the slot keeps its image until publish.
        Texture& texture = command.replace ? mPendingTextures[command.slot] : mTextureObjects[command.slot];

        VkImageCreateInfo image{ VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
        image.imageType = VK_IMAGE_TYPE_2D;
        image.format = command.desc.format == TextureFormat::R8    ? VK_FORMAT_R8_UNORM
                     : command.desc.format == TextureFormat::RG8   ? VK_FORMAT_R8G8_UNORM
                     : command.desc.format == TextureFormat::BGRA8 ? VK_FORMAT_B8G8R8A8_UNORM
                     : command.desc.format == TextureFormat::BC1   ? VK_FORMAT_BC1_RGBA_UNORM_BLOCK
                     : command.desc.format == TextureFormat::BC4   ? VK_FORMAT_BC4_UNORM_BLOCK
                     : command.desc.format == TextureFormat::BC5   ? VK_FORMAT_BC5_UNORM_BLOCK
                     : command.desc.format == TextureFormat::BC7   ? VK_FORMAT_BC7_UNORM_BLOCK
                                                                   : VK_FORMAT_R8G8B8A8_UNORM;
        // A colour image's mips come from blits in linear light: the image has the sRGB
        // format, which the blit filters through, and shaders read it through a UNORM view,
        // as they decode it themselves. RGBA and BGRA sRGB blits are always supported, R8's
        // are asked. Luminance with alpha has no such format (RG8 sRGB would decode the
        // alpha too) and keeps plain averages, as without compression only.
        const VkFormat sampledFormat = image.format;
        const VkFormat blitFormat = sampledFormat == VK_FORMAT_R8G8B8A8_UNORM ? VK_FORMAT_R8G8B8A8_SRGB
                                  : sampledFormat == VK_FORMAT_B8G8R8A8_UNORM ? VK_FORMAT_B8G8R8A8_SRGB
                                  : sampledFormat == VK_FORMAT_R8_UNORM && r8SrgbBlits() ? VK_FORMAT_R8_SRGB
                                                                                       : VK_FORMAT_UNDEFINED;
        const VkFormat viewFormats[2] = { sampledFormat, blitFormat };
        VkImageFormatListCreateInfo formatList{ VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO };
        if (command.desc.mipLevels > 1 && textureDecodeMask(command.desc) != 0 && blitFormat != VK_FORMAT_UNDEFINED)
        {
            image.format = blitFormat;
            image.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
            formatList.viewFormatCount = 2;
            formatList.pViewFormats = viewFormats; // lets drivers keep their colour compression
            image.pNext = &formatList;
        }
        image.extent = { command.desc.width, command.desc.height, 1 };
        image.mipLevels = command.desc.mipLevels;
        image.arrayLayers = 1;
        image.samples = VK_SAMPLE_COUNT_1_BIT;
        image.tiling = VK_IMAGE_TILING_OPTIMAL;
        image.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        if (command.desc.mipLevels > 1)
        {
            image.usage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT; // each mip is made from the one before it
        }
        VmaAllocationCreateInfo allocation{};
        allocation.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
        // A large image gets memory of its own, so shrinking it gives the memory back at
        // once instead of leaving a hole in a shared block. Few images are this large, far
        // under the driver's allocation count.
        constexpr uint64_t OWN_MEMORY_BYTES = 8ull * 1024 * 1024;
        if (bytes >= OWN_MEMORY_BYTES)
        {
            allocation.flags |= VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT;
        }
        if (vmaCreateImage(mAllocator, &image, &allocation, &texture.image, &texture.allocation, nullptr) != VK_SUCCESS)
        {
            texture.image = VK_NULL_HANDLE;
            mMemoryBudget.release(MemoryCategory::Textures, bytes);
            if (command.replace)
            {
                mTextureReplacements.fail(command.slot);
                mPendingTextures.erase(command.slot); // the slot keeps its old image
            }
            else
            {
                mSlotCopies.changed(command.slot); // reads white
            }
            return true;
        }
        texture.bytes = bytes;
        texture.mipLevels = command.desc.mipLevels;
        texture.width = command.desc.width;
        texture.height = command.desc.height;
        texture.desc = command.desc;

        VkImageViewCreateInfo view{ VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
        view.image = texture.image;
        view.viewType = VK_IMAGE_VIEW_TYPE_2D;
        view.format = sampledFormat;
        view.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, command.desc.mipLevels, 0, 1 };
        if (command.desc.swizzle == TextureSwizzle::AlphaOnly)
        {
            view.components = { VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_R };
        }
        else if (command.desc.swizzle == TextureSwizzle::Luminance)
        {
            view.components = { VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_ONE };
        }
        else if (command.desc.swizzle == TextureSwizzle::LuminanceAlpha)
        {
            view.components = { VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_R, VK_COMPONENT_SWIZZLE_G };
        }
        if (!check(vkCreateImageView(mDevice, &view, nullptr, &texture.view), "create texture view"))
        {
            return false;
        }

        // For a replacement the source is the slot's own image, which is still showing.
        if (command.sourceSlot != 0)
        {
            copySmallerMips(commands, texture, mTextureObjects[command.sourceSlot], sourceMip);
            if (!command.replace)
            {
                mSlotCopies.changed(command.slot);
            }
            return true;
        }

        // Cleared, because a list can draw this texture before its pixels arrive.
        if (textureCompressed(command.desc.format))
        {
            if (!clearCompressedTexture(commands, texture, command.encoded))
            {
                return false;
            }
        }
        else
        {
            textureBarrier(commands, texture.image, texture.mipLevels, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                           VK_PIPELINE_STAGE_2_NONE, 0, VK_PIPELINE_STAGE_2_CLEAR_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
            const VkClearColorValue transparent{};
            const VkImageSubresourceRange range{ VK_IMAGE_ASPECT_COLOR_BIT, 0, texture.mipLevels, 0, 1 };
            vkCmdClearColorImage(commands, texture.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &transparent, 1, &range);
            textureBarrier(commands, texture.image, texture.mipLevels, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                           VK_PIPELINE_STAGE_2_CLEAR_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                           TEXTURE_READ_STAGES, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        }

        // The main thread hands out a slot at once, so a material can name it before its
        // texture is created here, and a slot never written has no texture: on Metal that
        // was a GPU page fault. White, the first texture made, fills every slot with none.
        if (command.slot == 0)
        {
            mSlotCopies.changedAll();
        }
        else if (!command.replace)
        {
            mSlotCopies.changed(command.slot);
        }
        return true;
    }

    // Where uploads and mips to a slot go: its replacement while one is being built.
    Texture& textureFor(uint32_t slot)
    {
        static Texture unavailable;
        if (mTextureReplacements.failed(slot)) return unavailable;
        const auto pending = mPendingTextures.find(slot);
        return pending != mPendingTextures.end() ? pending->second : mTextureObjects[slot];
    }

    // The slot shows its replacement from this frame on, and the old image goes once
    // every frame's array has let go of it.
    void publishTexture(uint32_t slot)
    {
        if (mTextureReplacements.failed(slot)) return;
        const auto pending = mPendingTextures.find(slot);
        if (pending == mPendingTextures.end())
        {
            return;
        }
        Texture& current = mTextureObjects[slot];
        if (current.image != VK_NULL_HANDLE || current.view != VK_NULL_HANDLE)
        {
            mFreedTextures.push_back({ current, mFrame + FRAMES_IN_FLIGHT + 1 });
        }
        current = pending->second;
        mPendingTextures.erase(pending);
        mSlotCopies.changed(slot);
    }

    // Copies one piece of an upload from the ring, where the main thread wrote it.
    void uploadTexture(VkCommandBuffer commands, const TextureCommand& command)
    {
        const Texture& texture = textureFor(command.slot);
        if (texture.image == VK_NULL_HANDLE)
        {
            return; // did not fit in the budget
        }
        if (textureCompressed(texture.desc.format))
        {
            uploadCompressedTexels(commands, texture, command);
            return;
        }

        textureBarrier(commands, texture.image, texture.mipLevels, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                       TEXTURE_READ_STAGES, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
                       VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
        VkBufferImageCopy copy{};
        copy.bufferOffset = command.ringOffset;
        copy.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, command.level, 0, 1 };
        copy.imageOffset = { int32_t(command.x), int32_t(command.y), 0 };
        copy.imageExtent = { command.width, command.height, 1 };
        vkCmdCopyBufferToImage(commands, mUploadRing.buffer, texture.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
        textureBarrier(commands, texture.image, texture.mipLevels, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                       VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                       TEXTURE_READ_STAGES, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    }

    void generateMips(VkCommandBuffer commands, uint32_t slot, uint64_t readBack)
    {
        const Texture& texture = textureFor(slot);
        if (textureCompressed(texture.desc.format))
        {
            encodeTexture(commands, slot, readBack); // its mips are made before encoding, from the texels
            return;
        }
        if (texture.image == VK_NULL_HANDLE || texture.mipLevels < 2)
        {
            return;
        }

        constexpr VkPipelineStageFlags2 SHADER = TEXTURE_READ_STAGES;
        constexpr VkPipelineStageFlags2 BLIT = VK_PIPELINE_STAGE_2_BLIT_BIT;
        textureBarrier(commands, texture.image, texture.mipLevels, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                       SHADER, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, BLIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);

        int32_t width = int32_t(texture.width);
        int32_t height = int32_t(texture.height);
        for (uint32_t level = 1; level < texture.mipLevels; ++level)
        {
            textureBarrier(commands, texture.image, 1, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           BLIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, BLIT, VK_ACCESS_2_TRANSFER_READ_BIT, level - 1);

            const int32_t nextWidth = std::max(width / 2, 1);
            const int32_t nextHeight = std::max(height / 2, 1);
            VkImageBlit blit{};
            blit.srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, level - 1, 0, 1 };
            blit.srcOffsets[1] = { width, height, 1 };
            blit.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, level, 0, 1 };
            blit.dstOffsets[1] = { nextWidth, nextHeight, 1 };
            vkCmdBlitImage(commands, texture.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, texture.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                           1, &blit, VK_FILTER_LINEAR);
            width = nextWidth;
            height = nextHeight;
        }

        textureBarrier(commands, texture.image, texture.mipLevels - 1, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                       BLIT, VK_ACCESS_2_TRANSFER_READ_BIT, SHADER, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        textureBarrier(commands, texture.image, 1, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                       BLIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, SHADER, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, texture.mipLevels - 1);
    }

    // Copies every mip's blocks from encodeBlocks into the image, in TRANSFER_DST layout.
    void copyBlocksToImage(VkCommandBuffer commands, const Texture& texture)
    {
        VkBufferImageCopy copies[16]{};
        uint32_t width = texture.width;
        uint32_t height = texture.height;
        const uint32_t levels = std::min<uint32_t>(texture.mipLevels, 16);
        for (uint32_t level = 0; level < levels; ++level)
        {
            copies[level].bufferOffset = textureMipOffset(texture.desc, level, true);
            copies[level].imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, level, 0, 1 };
            copies[level].imageExtent = { width, height, 1 };
            width = std::max(width / 2, 1u);
            height = std::max(height / 2, 1u);
        }
        vkCmdCopyBufferToImage(commands, texture.encodeBlocks.buffer, texture.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, levels, copies);
    }

    // A compressed image cannot be cleared directly: its transparent blocks are copied in,
    // from the block buffer its encoding will use. Uploads go to its RGBA8 texels, or, for
    // blocks encoded before (encoded), straight to the block buffer.
    bool clearCompressedTexture(VkCommandBuffer commands, Texture& texture, bool encoded)
    {
        TextureDesc texels = texture.desc;
        texels.format = TextureFormat::RGBA8;
        constexpr VkBufferUsageFlags USAGE = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        if ((!encoded && !createBufferObject(texture.encodeTexels, textureBytes(texels), USAGE, "texels to encode", MemoryCategory::Staging, true)) ||
            !createBufferObject(texture.encodeBlocks, texture.bytes, USAGE, "encoded blocks", MemoryCategory::Staging, true))
        {
            return false;
        }
        // BC1 with equal endpoints is in its three-colour mode, where index 3 is transparent;
        // a zero block is transparent black in BC4, BC5 and BC7.
        vkCmdFillBuffer(commands, texture.encodeBlocks.buffer, 0, VK_WHOLE_SIZE, texture.desc.format == TextureFormat::BC1 ? 0xFFFFFFFFu : 0u);
        memoryBarrier(commands, VK_PIPELINE_STAGE_2_CLEAR_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
        textureBarrier(commands, texture.image, texture.mipLevels, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                       VK_PIPELINE_STAGE_2_NONE, 0, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
        copyBlocksToImage(commands, texture);
        textureBarrier(commands, texture.image, texture.mipLevels, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                       VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, TEXTURE_READ_STAGES, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        return true;
    }

    // Uploads to a compressed texture land in its RGBA8 texels, whole rows of level 0; for
    // blocks encoded before, in its block buffer, a row being a row of blocks.
    void uploadCompressedTexels(VkCommandBuffer commands, const Texture& texture, const TextureCommand& command)
    {
        if (texture.encodeTexels.buffer == VK_NULL_HANDLE && texture.encodeBlocks.buffer != VK_NULL_HANDLE && command.height != 0)
        {
            const uint64_t rowBytes = command.ringBytes / command.height;
            VkBufferCopy copy{};
            copy.srcOffset = command.ringOffset;
            copy.dstOffset = textureMipOffset(texture.desc, command.level, true) + uint64_t(command.y) * rowBytes;
            copy.size = std::min<uint64_t>(command.ringBytes, texture.encodeBlocks.size - std::min(copy.dstOffset, texture.encodeBlocks.size));
            if (copy.size != 0)
            {
                vkCmdCopyBuffer(commands, mUploadRing.buffer, texture.encodeBlocks.buffer, 1, &copy);
            }
            return;
        }
        if (texture.encodeTexels.buffer == VK_NULL_HANDLE || command.level != 0 || command.x != 0 || command.width != texture.width)
        {
            ++mCompressedUploadsDropped; // encoded already, or not whole rows: never sent so
            return;
        }
        VkBufferCopy copy{};
        copy.srcOffset = command.ringOffset;
        copy.dstOffset = uint64_t(command.y) * texture.width * 4;
        copy.size = std::min<uint64_t>(command.ringBytes, texture.encodeTexels.size - copy.dstOffset);
        vkCmdCopyBuffer(commands, mUploadRing.buffer, texture.encodeTexels.buffer, 1, &copy);
    }

    // In place of making mips: makes the RGBA8 mips, encodes every mip into blocks, copies
    // them into the image, and lets the transient buffers go once this frame is done.
    void encodeTexture(VkCommandBuffer commands, uint32_t slot, uint64_t readBack)
    {
        Texture& texture = textureFor(slot);
        if (texture.image == VK_NULL_HANDLE || texture.encodeBlocks.buffer == VK_NULL_HANDLE)
        {
            return;
        }
        if (texture.encodeTexels.buffer == VK_NULL_HANDLE)
        {
            // Encoded before: the uploads filled the blocks.
            memoryBarrier(commands, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
            textureBarrier(commands, texture.image, texture.mipLevels, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                           TEXTURE_READ_STAGES, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
            copyBlocksToImage(commands, texture);
            textureBarrier(commands, texture.image, texture.mipLevels, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                           VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, TEXTURE_READ_STAGES, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
            mFreedEncodes.push_back({ texture.encodeTexels, texture.encodeBlocks, mFrame + FRAMES_IN_FLIGHT + 1 });
            texture.encodeBlocks = GpuBuffer();
            return;
        }
        TextureDesc texels = texture.desc;
        texels.format = TextureFormat::RGBA8;
        const auto sizeOf = [&texture](uint32_t level) {
            return uint32_t(std::max(texture.width >> level, 1u)) | (uint32_t(std::max(texture.height >> level, 1u)) << 16);
        };
        ScenePush push{};
        push.geometries = textureDecodeMask(texture.desc); // see asrTextureMipC.glsl

        memoryBarrier(commands, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                      VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
        vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, mTextureMipPipeline);
        for (uint32_t level = 1; level < texture.mipLevels; ++level)
        {
            push.view = texture.encodeTexels.address + textureMipOffset(texels, level - 1, false);
            push.instances = texture.encodeTexels.address + textureMipOffset(texels, level, false);
            push.list = sizeOf(level - 1);
            vkCmdPushConstants(commands, mScenePipelineLayout, scenePushStages(),0, sizeof(push), &push);
            const uint32_t width = std::max(texture.width >> level, 1u);
            const uint32_t height = std::max(texture.height >> level, 1u);
            vkCmdDispatch(commands, (width + 7) / 8, (height + 7) / 8, 1);
            memoryBarrier(commands, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                          VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_READ_BIT);
        }

        const TextureFormat format = texture.desc.format;
        vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE,
                          format == TextureFormat::BC1 ? mEncodeBC1Pipeline : format == TextureFormat::BC7 ? mEncodeBC7Pipeline : mEncodeBC45Pipeline);
        push.phase = format == TextureFormat::BC5 ? 2 : 1; // channels, for BC4 and BC5
        for (uint32_t level = 0; level < texture.mipLevels; ++level)
        {
            push.view = texture.encodeTexels.address + textureMipOffset(texels, level, false);
            push.instances = texture.encodeBlocks.address + textureMipOffset(texture.desc, level, true);
            push.list = sizeOf(level);
            vkCmdPushConstants(commands, mScenePipelineLayout, scenePushStages(),0, sizeof(push), &push);
            const uint32_t blocks = ((std::max(texture.width >> level, 1u) + 3) / 4) * ((std::max(texture.height >> level, 1u) + 3) / 4);
            vkCmdDispatch(commands, (blocks + ENCODE_GROUP_SIZE - 1) / ENCODE_GROUP_SIZE, 1, 1);
        }
        memoryBarrier(commands, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                      VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
        textureBarrier(commands, texture.image, texture.mipLevels, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                       TEXTURE_READ_STAGES, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
        copyBlocksToImage(commands, texture);
        textureBarrier(commands, texture.image, texture.mipLevels, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                       VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, TEXTURE_READ_STAGES, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);

        FreedEncode freed{ texture.encodeTexels, texture.encodeBlocks, mFrame + FRAMES_IN_FLIGHT + 1 };
        if (readBack != 0)
        {
            // The blocks to memory the CPU reads, handed over once this frame is done.
            if (growBuffer(freed.readBack, texture.encodeBlocks.size, VK_BUFFER_USAGE_TRANSFER_DST_BIT, MemoryCategory::Staging, "encoded blocks read back", true))
            {
                memoryBarrier(commands, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                              VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
                const VkBufferCopy copy{ 0, 0, texture.encodeBlocks.size };
                vkCmdCopyBuffer(commands, texture.encodeBlocks.buffer, freed.readBack.buffer, 1, &copy);
                freed.token = readBack;
                freed.desc = texture.desc;
            }
        }
        mEncodedTexels += encodeTexels(slot);
        ++mTexturesEncoded;
        mFreedEncodes.push_back(freed);
        texture.encodeTexels = GpuBuffer();
        texture.encodeBlocks = GpuBuffer();
    }

    // Texels an encode of this slot reads, all mips; 0 when there is nothing to encode.
    uint64_t encodeTexels(uint32_t slot)
    {
        const Texture& texture = textureFor(slot);
        return texture.encodeTexels.buffer != VK_NULL_HANDLE ? texture.encodeTexels.size / 4 : 0;
    }

    // Tests: a blit decodes the mip into an RGBA8 image, as sampling would, then it is copied
    // to memory the CPU reads. Slow, and only between frames.
    bool readTexture(uint32_t slot, uint32_t level, std::vector<uint8_t>& rgba) override
    {
        return readMip(slot, level, rgba, false);
    }

    bool readTextureData(uint32_t slot, uint32_t level, std::vector<uint8_t>& data) override
    {
        return readMip(slot, level, data, true);
    }

    // raw: the mip as stored, blocks for a compressed format; otherwise decoded to RGBA8.
    bool readMip(uint32_t slot, uint32_t level, std::vector<uint8_t>& rgba, bool raw)
    {
        if (slot >= mTextureObjects.size() || mTextureObjects[slot].image == VK_NULL_HANDLE || level >= mTextureObjects[slot].mipLevels ||
            vkDeviceWaitIdle(mDevice) != VK_SUCCESS)
        {
            return false;
        }
        const Texture& texture = mTextureObjects[slot];
        const uint32_t width = std::max(texture.width >> level, 1u);
        const uint32_t height = std::max(texture.height >> level, 1u);
        const bool blocks = textureCompressed(texture.desc.format);
        const uint64_t rawBytes = blocks ? uint64_t((width + 3) / 4) * ((height + 3) / 4) * textureBlockBytes(texture.desc.format)
                                         : uint64_t(width) * height * textureBytesPerPixel(texture.desc.format);

        VkImageCreateInfo imageInfo{ VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
        imageInfo.imageType = VK_IMAGE_TYPE_2D;
        imageInfo.format = VK_FORMAT_R8G8B8A8_UNORM;
        imageInfo.extent = { width, height, 1 };
        imageInfo.mipLevels = 1;
        imageInfo.arrayLayers = 1;
        imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
        imageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
        imageInfo.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        VmaAllocationCreateInfo imageAllocation{};
        imageAllocation.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
        VkImage decoded = VK_NULL_HANDLE;
        VmaAllocation decodedAllocation = VK_NULL_HANDLE;
        VkBufferCreateInfo bufferInfo{ VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
        bufferInfo.size = raw ? rawBytes : uint64_t(width) * height * 4;
        bufferInfo.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        VmaAllocationCreateInfo bufferAllocation{};
        bufferAllocation.usage = VMA_MEMORY_USAGE_AUTO;
        bufferAllocation.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
        VkBuffer buffer = VK_NULL_HANDLE;
        VmaAllocation allocation = VK_NULL_HANDLE;
        VmaAllocationInfo mapped{};
        VkCommandPool pool = VK_NULL_HANDLE;
        VkFence fence = VK_NULL_HANDLE;
        VkCommandPoolCreateInfo poolInfo{ VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
        poolInfo.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
        poolInfo.queueFamilyIndex = mQueueFamily;
        const VkFenceCreateInfo fenceInfo{ VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
        bool ok = vmaCreateImage(mAllocator, &imageInfo, &imageAllocation, &decoded, &decodedAllocation, nullptr) == VK_SUCCESS &&
                  vmaCreateBuffer(mAllocator, &bufferInfo, &bufferAllocation, &buffer, &allocation, &mapped) == VK_SUCCESS &&
                  vkCreateCommandPool(mDevice, &poolInfo, nullptr, &pool) == VK_SUCCESS &&
                  vkCreateFence(mDevice, &fenceInfo, nullptr, &fence) == VK_SUCCESS;
        VkCommandBuffer commands = VK_NULL_HANDLE;
        if (ok)
        {
            VkCommandBufferAllocateInfo allocate{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
            allocate.commandPool = pool;
            allocate.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
            allocate.commandBufferCount = 1;
            VkCommandBufferBeginInfo begin{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
            begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
            ok = vkAllocateCommandBuffers(mDevice, &allocate, &commands) == VK_SUCCESS && vkBeginCommandBuffer(commands, &begin) == VK_SUCCESS;
        }
        if (ok && raw)
        {
            textureBarrier(commands, texture.image, 1, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           VK_PIPELINE_STAGE_2_NONE, 0, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT, level);
            VkBufferImageCopy copy{};
            copy.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, level, 0, 1 };
            copy.imageExtent = { width, height, 1 };
            vkCmdCopyImageToBuffer(commands, texture.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buffer, 1, &copy);
            textureBarrier(commands, texture.image, 1, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                           VK_PIPELINE_STAGE_2_COPY_BIT, 0, VK_PIPELINE_STAGE_2_NONE, 0, level);
        }
        else if (ok)
        {
            textureBarrier(commands, texture.image, 1, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           VK_PIPELINE_STAGE_2_NONE, 0, VK_PIPELINE_STAGE_2_BLIT_BIT, VK_ACCESS_2_TRANSFER_READ_BIT, level);
            textureBarrier(commands, decoded, 1, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                           VK_PIPELINE_STAGE_2_NONE, 0, VK_PIPELINE_STAGE_2_BLIT_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
            VkImageBlit blit{};
            blit.srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, level, 0, 1 };
            blit.srcOffsets[1] = { int32_t(width), int32_t(height), 1 };
            blit.dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
            blit.dstOffsets[1] = { int32_t(width), int32_t(height), 1 };
            vkCmdBlitImage(commands, texture.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, decoded, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_NEAREST);
            textureBarrier(commands, texture.image, 1, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                           VK_PIPELINE_STAGE_2_BLIT_BIT, 0, VK_PIPELINE_STAGE_2_NONE, 0, level);
            textureBarrier(commands, decoded, 1, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           VK_PIPELINE_STAGE_2_BLIT_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
            VkBufferImageCopy copy{};
            copy.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
            copy.imageExtent = { width, height, 1 };
            vkCmdCopyImageToBuffer(commands, decoded, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buffer, 1, &copy);
        }
        if (ok)
        {
            VkCommandBufferSubmitInfo submitted{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO };
            submitted.commandBuffer = commands;
            VkSubmitInfo2 submit{ VK_STRUCTURE_TYPE_SUBMIT_INFO_2 };
            submit.commandBufferInfoCount = 1;
            submit.pCommandBufferInfos = &submitted;
            ok = vkEndCommandBuffer(commands) == VK_SUCCESS && vkQueueSubmit2(mQueue, 1, &submit, fence) == VK_SUCCESS &&
                 vkWaitForFences(mDevice, 1, &fence, VK_TRUE, UINT64_MAX) == VK_SUCCESS;
        }
        if (ok)
        {
            vmaInvalidateAllocation(mAllocator, allocation, 0, VK_WHOLE_SIZE);
            const uint8_t* bytes = static_cast<const uint8_t*>(mapped.pMappedData);
            rgba.assign(bytes, bytes + bufferInfo.size);
        }
        if (fence) vkDestroyFence(mDevice, fence, nullptr);
        if (pool) vkDestroyCommandPool(mDevice, pool, nullptr);
        if (buffer) vmaDestroyBuffer(mAllocator, buffer, allocation);
        if (decoded) vmaDestroyImage(mAllocator, decoded, decodedAllocation);
        return ok;
    }

    // Destroys encoding buffers no recorded frame can use any more, or all of them.
    void releaseFreedEncodes(bool all)
    {
        while (!mFreedEncodes.empty() && (all || mFreedEncodes.front().frame <= mFrame))
        {
            FreedEncode& freed = mFreedEncodes.front();
            if (freed.readBack.buffer != VK_NULL_HANDLE)
            {
                if (!all) // at shutdown the copy may not have run
                {
                    vmaInvalidateAllocation(mAllocator, freed.readBack.allocation, 0, VK_WHOLE_SIZE);
                    TextureQueue::EncodedTexture encoded;
                    encoded.token = freed.token;
                    encoded.desc = freed.desc;
                    const uint8_t* bytes = static_cast<const uint8_t*>(freed.readBack.mapped);
                    encoded.blocks.assign(bytes, bytes + freed.blocks.size);
                    mTextures.addEncoded(std::move(encoded));
                }
                destroyBuffer(freed.readBack, MemoryCategory::Staging);
            }
            destroyBufferObject(freed.texels, MemoryCategory::Staging);
            destroyBufferObject(freed.blocks, MemoryCategory::Staging);
            mFreedEncodes.pop_front();
        }
    }

    // A material can still name this slot for a moment, so the slot reads white from now
    // on, in each frame's array as that frame starts. The image itself goes once every
    // array has let go of it and the frames that used them have finished.
    void destroyTexture(uint32_t slot)
    {
        mTextureReplacements.begin(slot);
        mSlotCopies.changed(slot);
        const auto pending = mPendingTextures.find(slot);
        if (pending != mPendingTextures.end())
        {
            mFreedTextures.push_back({ pending->second, mFrame + FRAMES_IN_FLIGHT + 1 });
            mPendingTextures.erase(pending);
        }
        Texture& texture = mTextureObjects[slot];
        if (texture.image != VK_NULL_HANDLE || texture.view != VK_NULL_HANDLE)
        {
            mFreedTextures.push_back({ texture, mFrame + FRAMES_IN_FLIGHT + 1 });
        }
        texture = Texture();
        if (mShuttingDown)
        {
            releaseFreedTextures(true); // the device is idle
        }
    }

    // Destroys images no recorded frame can sample any more, or all of them.
    void releaseFreedTextures(bool all)
    {
        while (!mFreedTextures.empty() && (all || mFreedTextures.front().frame <= mFrame))
        {
            Texture& texture = mFreedTextures.front().texture;
            if (texture.view != VK_NULL_HANDLE)
            {
                vkDestroyImageView(mDevice, texture.view, nullptr);
            }
            if (texture.image != VK_NULL_HANDLE)
            {
                vmaDestroyImage(mAllocator, texture.image, texture.allocation);
                mMemoryBudget.release(MemoryCategory::Textures, texture.bytes);
            }
            // Gone before it was encoded.
            destroyBufferObject(texture.encodeTexels, MemoryCategory::Staging);
            destroyBufferObject(texture.encodeBlocks, MemoryCategory::Staging);
            mFreedTextures.pop_front();
        }
        releaseFreedEncodes(all);
    }

    // Runs what the main thread queued, in order, until this frame's time for it or
    // its share of the ring runs out. The rest waits for the next frame.
    bool runTextureCommands(VkCommandBuffer commands, uint32_t frameSlot)
    {
        mTextures.take(mTextureCommands);

        using Clock = std::chrono::steady_clock;
        const Clock::time_point start = Clock::now();
        const auto limit = std::chrono::duration<double>(textureCommandSeconds(mFrameSeconds));
        uint64_t uploaded = 0;
        mEncodedTexels = 0;
        size_t i = mTextureCommandsDone;
        for (; i < mTextureCommands.size(); ++i)
        {
            TextureCommand& command = mTextureCommands[i];
            if (i != mTextureCommandsDone && Clock::now() - start > limit)
            {
                break;
            }
            if (command.type == TextureCommand::Type::Upload && uploaded != 0 && uploaded + command.ringBytes > mUploadPieceBytes)
            {
                break;
            }
            if (command.type == TextureCommand::Type::GenerateMips && mEncodedTexels != 0 &&
                mEncodedTexels + encodeTexels(command.slot) > ENCODE_TEXELS_PER_FRAME)
            {
                break; // the GPU's share of encoding for this frame is spent
            }
            switch (command.type)
            {
                case TextureCommand::Type::Create:
                    if (!createTexture(commands, command))
                    {
                        return false;
                    }
                    if (!command.replace && command.slot < SHADOW_DEMAND_SLOTS)
                    {
                        mFreshDemandSlots.push_back(command.slot); // another image: none of the old one's shadow demand (S7)
                    }
                    ++mFrameParts.texturesCreated;
                    break;
                case TextureCommand::Type::Upload:
                    // A no-op on the coherent memory desktop GPUs give, needed on the rest.
                    vmaFlushAllocation(mAllocator, mUploadRing.allocation, command.ringOffset, command.ringBytes);
                    uploadTexture(commands, command);
                    uploaded += command.ringBytes;
                    mRingEnd[frameSlot] = command.ringEnd;
                    break;
                case TextureCommand::Type::GenerateMips:
                    generateMips(commands, command.slot, command.readBack);
                    break;
                case TextureCommand::Type::Publish:
                    publishTexture(command.slot);
                    break;
                case TextureCommand::Type::Destroy:
                    mRetiredTextures.add(command.slot, command.lastList);
                    break;
            }
            if (command.type == TextureCommand::Type::Upload || command.type == TextureCommand::Type::GenerateMips ||
                command.type == TextureCommand::Type::Publish)
            {
                mSceneStore.textureChanged(command.slot); // cached shadows cut with it are redrawn
            }
        }
        mFrameParts.textureUploadBytes = uploaded;
        mFrameParts.textureCommandsLeft = uint32_t(mTextureCommands.size() - i);

        // Dropped from the front only now and then, as a teleport can leave thousands.
        mTextureCommandsDone = i;
        if (mTextureCommandsDone == mTextureCommands.size())
        {
            mTextureCommands.clear();
            mTextureCommandsDone = 0;
        }
        else if (mTextureCommandsDone >= 1024 && mTextureCommandsDone * 2 >= mTextureCommands.size())
        {
            mTextureCommands.erase(mTextureCommands.begin(), mTextureCommands.begin() + mTextureCommandsDone);
            mTextureCommandsDone = 0;
        }
        return true;
    }

    // The draws from first to end, in a rendering with the UI depth attached.
    void drawUI(VkCommandBuffer commands, uint32_t slot, const UIList& ui, uint32_t first, uint32_t end)
    {
        const VkDeviceSize offset = 0;
        vkCmdBindVertexBuffers(commands, 0, 1, &mUIBuffers[slot].buffer, &offset);
        vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, mUIPipelineLayout, 0, 1, &mUISets[slot], 0, nullptr);
        const VkViewport viewport{ 0.f, UI_EDGE_NUDGE, float(ui.width()), float(ui.height()), 0.f, 1.f };
        vkCmdSetViewport(commands, 0, 1, &viewport);
        vkCmdPushConstants(commands, mUIPipelineLayout, VK_SHADER_STAGE_VERTEX_BIT, 0, sizeof(mUIWorldToWindow), mUIWorldToWindow);

        static constexpr VkCompareOp COMPARES[8] = { VK_COMPARE_OP_NEVER,   VK_COMPARE_OP_LESS,      VK_COMPARE_OP_EQUAL,
                                                     VK_COMPARE_OP_LESS_OR_EQUAL, VK_COMPARE_OP_GREATER, VK_COMPARE_OP_NOT_EQUAL,
                                                     VK_COMPARE_OP_GREATER_OR_EQUAL, VK_COMPARE_OP_ALWAYS };
        static constexpr VkCullModeFlags CULLS[3] = { VK_CULL_MODE_NONE, VK_CULL_MODE_FRONT_BIT, VK_CULL_MODE_BACK_BIT };
        VkPipeline bound = VK_NULL_HANDLE;
        bool stateSet = false;
        UIDepth depth;
        UICull cull = UICull::None;
        const std::vector<UIDraw>& draws = ui.draws();
        for (uint32_t i = first; i < end && i < draws.size(); ++i)
        {
            const UIDraw& draw = draws[i];
            if (draw.clearDepth)
            {
                VkClearAttachment clear{};
                clear.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
                clear.clearValue.depthStencil.depth = 0.f; // farthest, in reversed depth
                // A scissored clear stays inside its scissor, as glClear (F12).
                UIRect area{ 0, 0, mExtent.width, mExtent.height };
                if (draw.scissor.enabled && !resolveScissor(draw.scissor, ui.width(), ui.height(), mExtent.width, mExtent.height, area))
                {
                    continue;
                }
                const VkClearRect rect{ { { int32_t(area.x), int32_t(area.y) }, { area.width, area.height } }, 0, 1 };
                vkCmdClearAttachments(commands, 1, &clear, 1, &rect);
                continue;
            }
            UIRect rect;
            if (!resolveScissor(draw.scissor, ui.width(), ui.height(), mExtent.width, mExtent.height, rect))
            {
                continue;
            }
            const VkPipeline pipeline = mUIDrawPipelines[draw.blend * size_t(UIPrimitive::Count) + uint32_t(draw.primitive)];
            if (pipeline != bound)
            {
                vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
                bound = pipeline;
            }
            if (!stateSet || !(draw.depth == depth))
            {
                vkCmdSetDepthTestEnable(commands, draw.depth.test ? VK_TRUE : VK_FALSE);
                vkCmdSetDepthWriteEnable(commands, draw.depth.write ? VK_TRUE : VK_FALSE);
                vkCmdSetDepthCompareOp(commands, COMPARES[uint32_t(draw.depth.compare) & 7]);
                depth = draw.depth;
            }
            if (!stateSet || draw.cull != cull)
            {
                vkCmdSetCullMode(commands, CULLS[uint32_t(draw.cull)]);
                cull = draw.cull;
            }
            stateSet = true;
            const VkRect2D scissor{ { int32_t(rect.x), int32_t(rect.y) }, { rect.width, rect.height } };
            vkCmdSetScissor(commands, 0, 1, &scissor);
            vkCmdDraw(commands, draw.vertexCount, 1, draw.firstVertex, 0);
        }
    }

    // --- Scene frame ----------------------------------------------------------

    static void memoryBarrier(VkCommandBuffer commands, VkPipelineStageFlags2 srcStage, VkAccessFlags2 srcAccess,
                              VkPipelineStageFlags2 dstStage, VkAccessFlags2 dstAccess)
    {
        VkMemoryBarrier2 barrier{ VK_STRUCTURE_TYPE_MEMORY_BARRIER_2 };
        barrier.srcStageMask = srcStage;
        barrier.srcAccessMask = srcAccess;
        barrier.dstStageMask = dstStage;
        barrier.dstAccessMask = dstAccess;
        VkDependencyInfo dependency{ VK_STRUCTURE_TYPE_DEPENDENCY_INFO };
        dependency.memoryBarrierCount = 1;
        dependency.pMemoryBarriers = &barrier;
        vkCmdPipelineBarrier2(commands, &dependency);
    }

    static VkPipelineStageFlags2 stagesOf(uint32_t uses)
    {
        VkPipelineStageFlags2 stages = 0;
        if (uses & (GraphAccess::CopyRead | GraphAccess::CopyWrite))
        {
            stages |= VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
        }
        if (uses & GraphAccess::Indirect)
        {
            stages |= VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT;
        }
        if (uses & GraphAccess::VertexRead)
        {
            stages |= VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT;
        }
        if (uses & (GraphAccess::FragmentRead | GraphAccess::FragmentWrite))
        {
            stages |= VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
        }
        if (uses & (GraphAccess::ComputeRead | GraphAccess::ComputeWrite))
        {
            stages |= VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        }
        if (uses & GraphAccess::ColorTarget)
        {
            stages |= VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
        }
        if (uses & GraphAccess::DepthTarget)
        {
            stages |= VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
        }
        return stages;
    }

    static VkAccessFlags2 writeAccessOf(uint32_t uses)
    {
        VkAccessFlags2 access = 0;
        if (uses & GraphAccess::CopyWrite)
        {
            access |= VK_ACCESS_2_TRANSFER_WRITE_BIT;
        }
        if (uses & (GraphAccess::ComputeWrite | GraphAccess::FragmentWrite))
        {
            access |= VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
        }
        if (uses & GraphAccess::ColorTarget)
        {
            access |= VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
        }
        if (uses & GraphAccess::DepthTarget)
        {
            access |= VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        }
        return access;
    }

    static VkAccessFlags2 accessOf(uint32_t uses)
    {
        VkAccessFlags2 access = writeAccessOf(uses);
        if (uses & GraphAccess::CopyRead)
        {
            access |= VK_ACCESS_2_TRANSFER_READ_BIT;
        }
        if (uses & GraphAccess::Indirect)
        {
            access |= VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT;
        }
        if (uses & (GraphAccess::VertexRead | GraphAccess::FragmentRead | GraphAccess::ComputeRead | GraphAccess::ComputeWrite |
                    GraphAccess::FragmentWrite))
        {
            access |= VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
        }
        if (uses & GraphAccess::ColorTarget)
        {
            access |= VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT;
        }
        if (uses & GraphAccess::DepthTarget)
        {
            access |= VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT;
        }
        return access;
    }

    static VkImageLayout layoutOf(uint32_t uses, VkImageAspectFlags aspect)
    {
        if (uses & GraphAccess::ColorTarget)
        {
            return VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        }
        if (uses & GraphAccess::DepthTarget)
        {
            return VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
        }
        if (uses & GraphAccess::CopyRead)
        {
            return VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        }
        if (uses & GraphAccess::CopyWrite)
        {
            return VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        }
        return aspect == VK_IMAGE_ASPECT_DEPTH_BIT ? VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL;
    }

    // One barrier call per pass, whatever it needs: buffers share one memory barrier.
    void applyTransitions(VkCommandBuffer commands, const GraphTransition* transitions, uint32_t count)
    {
        VkMemoryBarrier2 memory{ VK_STRUCTURE_TYPE_MEMORY_BARRIER_2 };
        VkImageMemoryBarrier2 images[ResultCount];
        uint32_t imageCount = 0;
        for (uint32_t i = 0; i < count; ++i)
        {
            const GraphTransition& transition = transitions[i];
            if (!mWaterMoving && (transition.result == ResultMacOITFarColor || transition.result == ResultMacOITFarWeights))
            {
                continue; // the dry colour pipeline has only two attachments
            }
            const TargetImage* target = mResultImages[transition.result];
            if (!target)
            {
                memory.srcStageMask |= stagesOf(transition.source);
                memory.srcAccessMask |= writeAccessOf(transition.source);
                memory.dstStageMask |= stagesOf(transition.destination);
                memory.dstAccessMask |= accessOf(transition.destination);
                continue;
            }
            const VkImageAspectFlags aspect = target == &mDepthImage || target == &mUIDepth || target == &mSunShadow || target == &mShadowCache
                                            ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
            const bool fresh = target->fresh;
            target->fresh = false;
            VkImageMemoryBarrier2& barrier = images[imageCount++];
            barrier = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2 };
            barrier.srcStageMask = stagesOf(transition.source);
            barrier.srcAccessMask = writeAccessOf(transition.source);
            barrier.dstStageMask = stagesOf(transition.destination);
            barrier.dstAccessMask = accessOf(transition.destination);
            barrier.oldLayout = transition.discard || fresh ? VK_IMAGE_LAYOUT_UNDEFINED : layoutOf(transition.previous, aspect);
            barrier.newLayout = layoutOf(transition.destination, aspect);
            barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            barrier.image = target->image;
            barrier.subresourceRange = { aspect, 0, 1, 0, VK_REMAINING_ARRAY_LAYERS }; // the sun's shadow has a layer per cascade
        }
        VkDependencyInfo dependency{ VK_STRUCTURE_TYPE_DEPENDENCY_INFO };
        dependency.memoryBarrierCount = memory.dstStageMask != 0 ? 1 : 0;
        dependency.pMemoryBarriers = &memory;
        dependency.imageMemoryBarrierCount = imageCount;
        dependency.pImageMemoryBarriers = images;
        if (dependency.memoryBarrierCount + imageCount != 0)
        {
            vkCmdPipelineBarrier2(commands, &dependency);
        }
    }

    // Each table's own name, so a device fault's address names the table it is past or inside.
    static const char* sceneTableName(uint32_t table)
    {
        static const char* const names[] = { "instances table", "geometries table", "clusters table", "materials table", "terrains table",
                                              "skeletons table", "joints table", "skin matrices table", "palette jobs table", "palette table",
                                              "bindings table", "skin blocks table", "skinned positions table", "morphs table",
                                              "morph vertices table", "morph deltas table", "morph weights table", "morphed positions table",
                                              "morphed attributes table", "morph work table", "cluster blocks table" };
        static_assert(sizeof(names) / sizeof(names[0]) == SCENE_TABLES, "a name per SceneTable");
        return table < SCENE_TABLES ? names[table] : "scene table";
    }

    // Frames still running may read the old table, so it stays until they are done.
    bool growTable(VkCommandBuffer commands, GpuBuffer& table, uint64_t bytes, bool preserve, const char* what)
    {
        GpuBuffer grown;
        if (!createBufferObject(grown, bytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT, what, MemoryCategory::Geometry, true))
        {
            return false;
        }
        if (preserve)
        {
            vkCmdFillBuffer(commands, grown.buffer, 0, VK_WHOLE_SIZE, 0);
            memoryBarrier(commands, VK_PIPELINE_STAGE_2_CLEAR_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
        }
        if (table.buffer != VK_NULL_HANDLE)
        {
            if (preserve)
            {
                const VkBufferCopy copy{ 0, 0, std::min(table.size, bytes) };
                vkCmdCopyBuffer(commands, table.buffer, grown.buffer, 1, &copy);
                memoryBarrier(commands, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
            }
            mRetiredBuffers.push_back({ table, mFrame + FRAMES_IN_FLIGHT + 1 });
        }
        table = grown;
        return true;
    }

    void flushSceneRegions(VkCommandBuffer commands, VkBuffer staging, VkBuffer target)
    {
        if (!mSceneRegions.empty())
        {
            vkCmdCopyBuffer(commands, staging, target, uint32_t(mSceneRegions.size()), mSceneRegions.data());
            mSceneRegions.clear();
        }
    }

    bool growList(GpuBuffer& list, uint64_t bytes, const char* what, bool slack = true)
    {
        // Lists are regenerated each frame. Reclaim a large unused tail with the same
        // two-to-one hysteresis as tables, retaining the old allocation for in-flight draws.
        // The shadow pool is sized with its own steps (SceneStore::noteShadowDemand()).
        const uint64_t wanted = slack ? listBytesWithSlack(bytes) : bytes;
        if (list.buffer != VK_NULL_HANDLE && listBufferFits(list.size, bytes, wanted))
        {
            return true;
        }
        if (list.buffer != VK_NULL_HANDLE)
        {
            mRetiredBuffers.push_back({ list, mFrame + FRAMES_IN_FLIGHT + 1 });
            list = GpuBuffer();
        }
        return createBufferObject(list, wanted, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, what, MemoryCategory::Geometry, true);
    }

    // Applies this frame's scene changes on the GPU, and fills in the view.
    bool passUpload()
    {
        VkCommandBuffer commands = mRecordCommands;
        const uint32_t slot = mRecordSlot;
        if (mShadowReset)
        {
            // New maps hold nothing: no view is valid, so every cascade is redrawn. Here, the
            // first pass, as the skin bind reads the last cascades before the fit (audit S9);
            // the graph orders that read after this write.
            vkCmdFillBuffer(commands, mShadowViews.buffer, 0, VK_WHOLE_SIZE, 0);
            mShadowReset = false;
        }
        while (!mRetiredBuffers.empty() && mRetiredBuffers.front().frame <= mFrame)
        {
            destroyBufferObject(mRetiredBuffers.front().buffer);
            mRetiredBuffers.pop_front();
        }

        const auto updateStart = std::chrono::steady_clock::now();
        mSceneStore.update(mScene, *this, mFrame, mUploadBytesPerFrame, mRecordTime);
        const auto growthStart = std::chrono::steady_clock::now();
        mFrameParts.sceneUpdate = std::chrono::duration<double>(growthStart - updateStart).count();

        for (uint32_t i = 0; i < SCENE_TABLES; ++i)
        {
            const uint64_t bytes = mSceneStore.tableCapacity(SceneTable(i));
            const bool positions = SceneTable(i) == SceneTable::SkinnedPositions;
            const bool resize = bytes != mSceneTables[i].size || (positions && mSceneStore.positionsCompacted());
            // Every current consumer deforms its positions before drawing. Copying the
            // historical cache would waste bandwidth and defeat interior-hole compaction.
            if (resize && !growTable(commands, mSceneTables[i], bytes, !positions, sceneTableName(i)))
            {
                return false;
            }
        }

        const uint64_t visibleBytes = mSceneStore.visibleCapacity() * sizeof(GpuListEntry);
        const uint64_t groupBytes = mSceneStore.groupCapacity() * sizeof(GpuListEntry);
        const uint64_t retestBytes = mSceneStore.retestCapacity() * sizeof(GpuListEntry);
        if (!growList(mSceneVisible, visibleBytes, "visible cluster list") || !growList(mSceneRetest, retestBytes, "retest list") ||
            !growList(mSceneGroups, groupBytes, "group list") || !growList(mShadowLists, mSceneStore.shadowListBytes(), "shadow lists", false) ||
            !growList(mSceneSkinWork, skinWorkBytes(), "skin work list"))
        {
            return false;
        }
        const auto stagingStart = std::chrono::steady_clock::now();
        mFrameParts.sceneGrowth = std::chrono::duration<double>(stagingStart - growthStart).count();

        uint64_t stagingBytes = 0;
        for (const SceneWrite& write : mSceneStore.writes())
        {
            stagingBytes += (write.bytes + UPLOAD_ALIGNMENT - 1) / UPLOAD_ALIGNMENT * UPLOAD_ALIGNMENT;
        }
        // This slot's frame has finished, so last time's overflow buffer is free to go.
        destroyBuffer(mSceneOverflow[slot], MemoryCategory::Staging);
        if (stagingBytes != 0)
        {
            // Made at startup at the size the store keeps a frame's writes to: this is a no-op.
            if (!growBuffer(mSceneStaging[slot], mUploadBytesPerFrame, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, MemoryCategory::Staging, "scene staging buffer"))
            {
                return false;
            }
            MappedBuffer* staging = &mSceneStaging[slot];
            if (stagingBytes > staging->size)
            {
                // Past the slot only by one item larger than what was left: that frame
                // borrows a buffer of its own, counted even past the budget, so the slot
                // keeps its size.
                if (!growBuffer(mSceneOverflow[slot], stagingBytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, MemoryCategory::Staging, "scene staging overflow buffer"))
                {
                    return false;
                }
                staging = &mSceneOverflow[slot];
                fprintf(stderr, "asrenderer: frame %llu, scene staging overflow of %llu KB\n", (unsigned long long)mFrame,
                        (unsigned long long)(stagingBytes / 1024));
            }
            uint64_t offset = 0;
            VkBuffer target = VK_NULL_HANDLE;
            const uint8_t* tableBytes = mSceneStore.tableBytes().data();
            for (const SceneWrite& write : mSceneStore.writes())
            {
                const VkBuffer buffer = write.table != SceneTable::Count ? mSceneTables[uint32_t(write.table)].buffer : mSceneChunks[write.chunk].buffer;
                if (buffer != target)
                {
                    flushSceneRegions(commands, staging->buffer, target);
                    target = buffer;
                }
                memcpy(static_cast<char*>(staging->mapped) + offset, write.data ? write.data : tableBytes + write.source, write.bytes);
                mSceneRegions.push_back({ offset, write.offset, write.bytes });
                offset += (write.bytes + UPLOAD_ALIGNMENT - 1) / UPLOAD_ALIGNMENT * UPLOAD_ALIGNMENT;
            }
            flushSceneRegions(commands, staging->buffer, target);
            vmaFlushAllocation(mAllocator, staging->allocation, 0, offset);
        }
        mFrameParts.sceneStaging = std::chrono::duration<double>(std::chrono::steady_clock::now() - stagingStart).count();
        mFrameParts.sceneStagingBytes = stagingBytes;

        const VkBufferCopy reset{ 0, 0, sizeof(GpuSceneCounts) };
        vkCmdCopyBuffer(commands, mSceneCountsTemplate.buffer, mSceneCounts.buffer, 1, &reset);

        GpuSceneView view{};
        fillSceneView(view, *mRecordCamera, mHasPyramid ? &mPyramidCamera : nullptr, mSceneExtent.width, mSceneExtent.height);
        mSceneStore.fillView(view);
        mMeshParts = meshDrawParts(view);
        view.skinAudit = mGraph.isRunning(PassAuditCull) ? 1 : 0;
        for (uint32_t table = SCENE_FIRST_SKIN_TABLE; table < SCENE_TABLES; ++table)
        {
            view.skinTables[table - SCENE_FIRST_SKIN_TABLE] = mSceneTables[table].address;
        }
        view.time = sceneTime(mRecordTime);
        view.feedback = mFeedbackValue;
        view.debugView = mRecordCamera->debugView;
        VkBufferDeviceAddressInfo address{ VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO };
        address.buffer = mSceneViews[slot].buffer;
        const VkDeviceAddress viewAddress = vkGetBufferDeviceAddress(mDevice, &address);
        view.atmosphere = viewAddress + sizeof(GpuSceneView);
        view.exposure = mSky.exposure.address;
        view.resolveTiles = mResolveTiles.address;
        // INSTANCE_TABLE_WORDS per instance, in tables of mInstanceWords: the LODs, kept between
        // frames, the proposed ones, and the shadow reach. A larger buffer starts unknown.
        if (view.instanceEnd > mInstanceWords || mInstanceLods.buffer == VK_NULL_HANDLE)
        {
            if (mInstanceLods.buffer != VK_NULL_HANDLE)
            {
                mRetiredBuffers.push_back({ mInstanceLods, mFrame + FRAMES_IN_FLIGHT + 1 });
                mInstanceLods = GpuBuffer();
            }
            mInstanceWords = 4096;
            while (mInstanceWords < view.instanceEnd)
            {
                mInstanceWords *= 2;
            }
            if (!createBufferObject(mInstanceLods, INSTANCE_TABLE_WORDS * uint64_t(mInstanceWords) * sizeof(uint32_t), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                    "instance LODs", MemoryCategory::Geometry, true))
            {
                return false;
            }
            mLodReset = true;
        }
        view.instanceLods = mInstanceLods.address;
        view.lodProposals = mInstanceLods.address + uint64_t(mInstanceWords) * sizeof(uint32_t);
        view.shadowReach = mInstanceLods.address + 2 * uint64_t(mInstanceWords) * sizeof(uint32_t);
        view.contactShadows = mContactShadows.address;
        mSceneStore.probes().setLimits(mRecordSky.probeCount, mRecordSky.probeAutomatic);
        GpuProbes& probesOut = *static_cast<GpuProbes*>(mProbeViews[slot].mapped);
        mProbeFrame = mSceneStore.probes().prepare(mRecordCamera->position, mRecordSky.sunDirection, mRecordSky.moonDirection, mProbeWork.address, probesOut);
        // The water's planar reflection: water in view, the camera above the plane of its region.
        const float plane = mRecordSky.waterHeights[SkyInput::WATER_GRID * SkyInput::WATER_GRID / 2];
        mPlanarOn = mWaterVisible && mPlanarWork.buffer != VK_NULL_HANDLE && mRecordCamera->position[2] > plane + 0.05f;
        view.waterGate = mWaterGate;
        probesOut.gridOrigin[3] = plane;
        probesOut.planar = mPlanarOn ? mPlanarWork.address : 0;
        vmaFlushAllocation(mAllocator, mProbeViews[slot].allocation, 0, sizeof(GpuProbes));
        address.buffer = mProbeViews[slot].buffer;
        view.probes = vkGetBufferDeviceAddress(mDevice, &address);
        // Projector shadows from RenderShadowDetail 2, as OpenGL's.
        const bool localShadows = mShadowCascades != 0 && mShadowDetail >= 2;
        mLightCount = prepareLights(mSceneStore.lights(),*mRecordCamera, mRecordSky.lightCount, mSceneExtent.width, mSceneExtent.height, mLightMasks.address,
                                    *static_cast<GpuLights*>(mLightViews[slot].mapped), &mLightAtlas, localShadows ? mSunShadowSize : 0, mProjectorShadows);
        const uint32_t localViews = static_cast<GpuLights*>(mLightViews[slot].mapped)->shadowCount;
        const uint32_t localDue = localViews == 0 ? 0u : (((1u << localViews) - 1u) << SHADOW_CASCADES);
        vmaFlushAllocation(mAllocator, mLightViews[slot].allocation, 0, sizeof(GpuLights));
        address.buffer = mLightViews[slot].buffer;
        view.lights = vkGetBufferDeviceAddress(mDevice, &address);
        fillShadowView(view, mShadowCascades, mSunShadowSize, mShadowDistance, mShadowViews.address, mShadowLists.address);
        view.shadowLightStep = mShadowLightStep;
        view.shadowLodTexels = mShadowLodTexels;
        view.cameraLodPixels = mAvatarDetail.pixels(mAvatarDetailInput);
        mSceneFrameStats.avatarLodPixels = view.cameraLodPixels;
        // Each cascade is redrawn at its own rate (shadowCascadesDue(), the user's exception to
        // the every-frame rule); in between its readers use its last map, and what went stale
        // meanwhile is gathered for its next update.
        mSceneStore.gatherShadowDirty(mShadowGathered, mShadowGatheredRebake);
        float since[SHADOW_CASCADES];
        for (uint32_t c = 0; c < SHADOW_CASCADES; ++c)
        {
            since[c] = std::chrono::duration<float, std::milli>(mRecordTime - mCascadeDrawn[c]).count();
        }
        // The crowd's by its load (asrshadowrate.h): what it has waited, made out of its own wait.
        float& crowd = since[SHADOW_CROWD_CASCADE];
        if (crowd >= mShadowRate.wait(SHADOW_SECOND_FACTOR * mShadowInterval))
        {
            crowd = std::max(crowd, SHADOW_SECOND_FACTOR * mShadowInterval);
        }
        mShadowDue = mShadowReset || mShadowRetry ? (1u << SHADOW_CASCADES) - 1u : shadowCascadesDue(mShadowInterval, since);
        for (uint32_t c = 0; c < SHADOW_CASCADES; ++c)
        {
            mCascadeDrawn[c] = (mShadowDue & (1u << c)) != 0 ? mRecordTime : mCascadeDrawn[c];
        }
        // Local maps every frame: their static part redraws only dirty tiles, and their moving
        // casters (avatars under a stage light) must not lag.
        mShadowDue |= localDue;
        mShadowUpdate = mShadowDue != 0;
        if (mShadowUpdate)
        {
            mShadowRetry = false;
        }
        view.shadowUpdate = mShadowUpdate ? 1 : 0;
        view.shadowDue = mShadowDue;
        view.aoRadius = mRecordSky.aoRadius;
        view.aoPower = mRecordSky.aoPower;
        view.aoThickness = mRecordSky.aoThickness;
        view.aoLayout = mAOLayout;
        view.anisotropy = std::max(mAnisotropy, 1.f);
        view.shadowDirtyCount = mShadowUpdate ? fillShadowDirty(mShadowGathered, mShadowGatheredRebake, static_cast<float*>(mShadowDirty[slot].mapped)) : 0;
        vmaFlushAllocation(mAllocator, mShadowDirty[slot].allocation, 0, uint64_t(view.shadowDirtyCount) * 16);
        address.buffer = mShadowDirty[slot].buffer;
        view.shadowDirty = vkGetBufferDeviceAddress(mDevice, &address);
        address.buffer = mSceneViews[slot].buffer;
        view.userExposure = mRecordTone.exposure;
        view.toneMix = mRecordTone.mix;
        view.toneMapper = mRecordTone.mapper;
        view.bloomStrength = mRecordTone.bloom;
        view.glowStrength = mRecordTone.glow;
        view.glowDelta = mRecordTone.glowDelta;
        view.exposureAdaptation = mRecordTone.adaptation;
        if (!prepareOverlay(view, slot))
        {
            return false;
        }
        mSceneInstanceEnd = view.instanceEnd;
        mPyramidLevels = view.pyramidLevels;
        GpuAtmosphere atmosphere;
        fillAtmosphere(atmosphere, mRecordSky, mRecordCamera->position[2], view.farClip);
        advanceRipples(atmosphere, mRecordSky, mRecordCamera->position, mWaterMoving || mRecordCamera->debugView == DEBUG_VIEW_WAKE_HEIGHTS, mRippleClock);
        // Advanced before Mac OIT from the frame after its seeding,
        // whose texture array names its image.
        atmosphere.waterSpectrum = mWaterVisible && mSpectrumReady ? mSpectrumWork.address : 0;
        prepareWaterBed(atmosphere, mWaterBed.buffer ? mWaterBed.address : 0);
        atmosphere.waterFroth = mWaterFroth;
        mUpdateImpacts = mWaterMoving && advanceImpacts(atmosphere, mRecordSky.waterTime, mRecordCamera->position, mRippleClock);
        mRippleSteps = atmosphere.rippleSteps;
        // The exclusion triangles, as vec4 positions (asrWaterExclusionV.glsl).
        mWaterExclusionTriangles = 0;
        if (mWaterVisible && !mRecordSky.waterExclusion.empty())
        {
            const uint32_t triangles = std::min(uint32_t(mRecordSky.waterExclusion.size() / 9), SkyInput::WATER_EXCLUSION_TRIANGLES);
            MappedBuffer& buffer = mWaterExclusion[slot];
            if (growBuffer(buffer, uint64_t(triangles) * 3 * 16, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                           MemoryCategory::Staging, "water exclusion"))
            {
                float* out = static_cast<float*>(buffer.mapped);
                const float* in = mRecordSky.waterExclusion.data();
                for (uint32_t v = 0; v < triangles * 3; ++v)
                {
                    out[v * 4 + 0] = in[v * 3 + 0];
                    out[v * 4 + 1] = in[v * 3 + 1];
                    out[v * 4 + 2] = in[v * 3 + 2];
                    out[v * 4 + 3] = 1.f;
                }
                vmaFlushAllocation(mAllocator, buffer.allocation, 0, uint64_t(triangles) * 3 * 16);
                VkBufferDeviceAddressInfo exclusionAddress{ VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO };
                exclusionAddress.buffer = buffer.buffer;
                mWaterExclusionAddress = vkGetBufferDeviceAddress(mDevice, &exclusionAddress);
                mWaterExclusionTriangles = triangles;
            }
        }
        invalidateAtmosphereTables(mGraph, atmosphere, mAtmosphereTables);
        atmosphere.stars = prepareStars(slot);
        atmosphere.starCount = mSky.starCount;
        memcpy(mSceneViews[slot].mapped, &view, sizeof(view));
        memcpy(static_cast<char*>(mSceneViews[slot].mapped) + sizeof(view), &atmosphere, sizeof(atmosphere));
        vmaFlushAllocation(mAllocator, mSceneViews[slot].allocation, 0, sizeof(view) + sizeof(atmosphere));

        mScenePush = ScenePush{};
        mScenePush.view = viewAddress;
        mScenePush.instances = mSceneTables[uint32_t(SceneTable::Instances)].address;
        mScenePush.geometries = mSceneTables[uint32_t(SceneTable::Geometries)].address;
        mScenePush.clusters = mSceneTables[uint32_t(SceneTable::Clusters)].address;
        mScenePush.materials = mSceneTables[uint32_t(SceneTable::Materials)].address;
        mScenePush.visible = mSceneVisible.address;
        mScenePush.counts = mSceneCounts.address;
        mScenePush.retest = mSceneRetest.address;
        mScenePush.skinWork = mSceneSkinWork.address;
        mScenePush.pyramid = mScenePyramid.address;
        mScenePush.groups = mSceneGroups.address;
        mScenePush.feedback = mTextureFeedback.address;
        mScenePush.terrains = mSceneTables[uint32_t(SceneTable::Terrains)].address;
        mScenePush.macoit = mMacOIT.state.address;
        return true;
    }

    void pushScene(VkCommandBuffer commands)
    {
        vkCmdPushConstants(commands, mScenePipelineLayout, scenePushStages(),0, sizeof(mScenePush), &mScenePush);
    }

    bool passCull(uint32_t phase)
    {
        VkCommandBuffer commands = mRecordCommands;
        vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, mCullPipeline);
        mScenePush.phase = phase;
        pushScene(commands);
        if (phase == CULL_LATE)
        {
            vkCmdDispatchIndirect(commands, mSceneCounts.buffer, offsetof(GpuSceneCounts, retest));
        }
        else if (phase == CULL_GROUPS_SHADOW)
        {
            vkCmdDispatchIndirect(commands, mSceneCounts.buffer, offsetof(GpuSceneCounts, shadowGroups));
        }
        else if (phase == CULL_GROUPS_MOVING)
        {
            vkCmdDispatchIndirect(commands, mSceneCounts.buffer, offsetof(GpuSceneCounts, shadowMovingGroups));
        }
        else if (phase == CULL_LOD || phase == CULL_MOVING || phase == CULL_REACH_STATIC || phase == CULL_REACH_MOVING)
        {
            vkCmdDispatch(commands, (mSceneInstanceEnd + CULL_GROUP_SIZE - 1) / CULL_GROUP_SIZE, 1, 1);
        }
        else if (phase == CULL_LAYOUT_STATIC || phase == CULL_LAYOUT_MOVING)
        {
            vkCmdDispatch(commands, 1, 1, 1);
        }
        else if (phase >= CULL_GROUPS_EARLY)
        {
            const uint32_t work = phase == CULL_GROUPS_LATE ? 1 : 0;
            vkCmdDispatchIndirect(commands, mSceneCounts.buffer, offsetof(GpuSceneCounts, groups) + work * sizeof(GpuWorkCount));
        }
        else
        {
            vkCmdDispatch(commands, (mSceneInstanceEnd + CULL_GROUP_SIZE - 1) / CULL_GROUP_SIZE, 1, 1);
        }
        return true;
    }

    bool passSkin(uint32_t phase)
    {
        const uint32_t threads = mSceneStore.skinThreads(phase);
        if (threads == 0)
        {
            return true;
        }
        VkCommandBuffer commands = mRecordCommands;
        vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, mSkinPipeline);
        mScenePush.phase = phase;
        pushScene(commands);
        const int32_t work = skinWorkOf(phase, mGraph.isRunning(PassAuditCull));
        if (work >= 0)
        {
            vkCmdDispatchIndirect(commands, mSceneCounts.buffer, offsetof(GpuSceneCounts, skinWork) + work * sizeof(GpuWorkCount));
        }
        else
        {
            vkCmdDispatch(commands, (threads + SKIN_BLOCK - 1) / SKIN_BLOCK, 1, 1);
        }
        return true;
    }

    // Three runs of the vertex block range, one per skin phase: see GpuSceneCounts::skinWork.
    uint64_t skinWorkBytes() const
    {
        return 3ull * std::max<uint64_t>(mSceneStore.skinThreads(SKIN_VERTICES) / SKIN_BLOCK, 1) * sizeof(uint32_t);
    }

    bool passDraw(VkImageView colorView, uint64_t argumentsOffset, bool loadColor, bool loadDepth)
    {
        VkCommandBuffer commands = mRecordCommands;
        VkRenderingAttachmentInfo color{ VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO };
        color.imageView = colorView;
        color.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        color.loadOp = loadColor ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_CLEAR;
        color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        color.clearValue.color.uint32[0] = VISIBILITY_EMPTY;
        VkRenderingAttachmentInfo depth{ VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO };
        depth.imageView = mDepthImage.view;
        depth.imageLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
        depth.loadOp = loadDepth ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_CLEAR;
        depth.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        depth.clearValue.depthStencil = { 0.f, 0 }; // reversed depth: 0 is far away
        VkRenderingInfo rendering{ VK_STRUCTURE_TYPE_RENDERING_INFO };
        rendering.renderArea = { { 0, 0 }, mSceneExtent };
        rendering.layerCount = 1;
        rendering.colorAttachmentCount = 1;
        rendering.pColorAttachments = &color;
        rendering.pDepthAttachment = &depth;
        // The mesh shader finds a late list's start itself (phase 1): see asrSceneVisibilityMesh.glsl.
        const uint32_t meshPhase = argumentsOffset == offsetof(GpuSceneCounts, late) ? MESH_DRAWS_LATE : MESH_DRAWS_EARLY;
        const uint32_t phaseBefore = mScenePush.phase; // restored for the passes after
        if (mMeshShaders)
        {
            prepareMeshDraws(commands);
            mScenePush.phase = meshPhase;
        }
        vkCmdBeginRendering(commands, &rendering);

        const VkViewport viewport{ 0.f, 0.f, float(mSceneExtent.width), float(mSceneExtent.height), 0.f, 1.f };
        const VkRect2D scissor{ { 0, 0 }, mSceneExtent };
        vkCmdSetViewport(commands, 0, 1, &viewport);
        vkCmdSetScissor(commands, 0, 1, &scissor);
        vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, mScenePipelineLayout, 0, 1, &mUISets[mRecordSlot], 0, nullptr);
        pushScene(commands);
        for (uint32_t kind = 0; kind < SCENE_OPAQUE_KINDS; ++kind) // blended kinds are Mac OIT's
        {
            vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, (kind & 2) ? mMaskedPipeline : mVisibilityPipeline);
            vkCmdSetCullMode(commands, (kind & 1) ? VK_CULL_MODE_NONE : VK_CULL_MODE_BACK_BIT);
            for (uint32_t bucket = 0; bucket < CLUSTER_BUCKETS; ++bucket)
            {
                const uint32_t list = sceneList(kind, bucket);
                vkCmdPushConstants(commands, mScenePipelineLayout, scenePushStages(),offsetof(ScenePush, list), sizeof(list), &list);
                drawList(commands, list, argumentsOffset, meshPhase);
            }
        }
        mScenePush.phase = phaseBefore;
        vkCmdEndRendering(commands);
        return true;
    }

    bool passShadowFit()
    {
        VkCommandBuffer commands = mRecordCommands;
        vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, mShadowFitPipeline);
        pushScene(commands);
        vkCmdDispatch(commands, 1, 1, 1);
        return true;
    }

    void beginShadowRendering(VkCommandBuffer commands, bool load)
    {
        VkRenderingAttachmentInfo depth{ VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO };
        depth.imageView = mSunShadow.view;
        depth.imageLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
        depth.loadOp = load ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        depth.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        VkRenderingInfo rendering{ VK_STRUCTURE_TYPE_RENDERING_INFO };
        rendering.renderArea = { { 0, 0 }, { mSunShadowSize, mSunShadowSize } };
        rendering.layerCount = SHADOW_LAYERS;
        rendering.pDepthAttachment = &depth;
        vkCmdBeginRendering(commands, &rendering);

        const VkViewport viewport{ 0.f, 0.f, float(mSunShadowSize), float(mSunShadowSize), 0.f, 1.f };
        const VkRect2D scissor{ { 0, 0 }, { mSunShadowSize, mSunShadowSize } };
        vkCmdSetViewport(commands, 0, 1, &viewport);
        vkCmdSetScissor(commands, 0, 1, &scissor);
        const VkDescriptorSet sets[2] = { mUISets[mRecordSlot], mSceneSet };
        vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, mScenePipelineLayout, 0, 2, sets, 0, nullptr);
    }

    // The cache shifted into the working map, dirty tiles emptied (asrShadowShiftF.glsl).
    // Only the cascades due this frame: the others keep their maps, moving casters included.
    bool passShadowShift()
    {
        const uint32_t all = (1u << SHADOW_CASCADES) - 1u;
        if (mShadowDue == 0)
        {
            return true;
        }
        VkCommandBuffer commands = mRecordCommands;
        // Loaded unless every layer is covered whole: every cascade due and no local map,
        // whose squares leave the rest of their layers as they were.
        beginShadowRendering(commands, mShadowDue != all);
        vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, mShadowShiftPipeline);
        pushScene(commands);
        vkCmdDraw(commands, 6, MAX_SHADOW_VIEWS, 0, 0); // a quad per view: asrShadowShiftV.glsl leaves out those not due
        vkCmdEndRendering(commands);
        return true;
    }

    // The working map, static casters drawn, becomes next frame's cache.
    bool passShadowStore()
    {
        if (!mShadowUpdate)
        {
            return true;
        }
        // The due cascades' dirty tiles are drawn: their marks start from none. The others'
        // marks wait for their own update, and their working maps, which hold moving casters
        // too, never reach the cache.
        VkImageCopy regions[MAX_SHADOW_VIEWS]{};
        uint32_t count = 0;
        constexpr uint64_t viewBytes = sizeof(GpuShadowViews::dirty[0]); // a view's SHADOW_TILES rows
        for (uint32_t c = 0; c < SHADOW_CASCADES; ++c)
        {
            if ((mShadowDue & (1u << c)) == 0)
            {
                continue;
            }
            vkCmdFillBuffer(mRecordCommands, mShadowViews.buffer, offsetof(GpuShadowViews, dirty) + c * viewBytes, viewBytes, 0);
            VkImageCopy& region = regions[count++];
            region.srcSubresource = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, c, 1 };
            region.dstSubresource = region.srcSubresource;
            region.extent = { mSunShadowSize, mSunShadowSize, 1 };
        }
        // Local maps: their squares only (prepareLights() placed them this frame).
        const uint32_t cell = mSunShadowSize / SHADOW_LOCAL_CELLS;
        for (const LightShadowAtlas::Slot& slot : mLightAtlas.slots)
        {
            vkCmdFillBuffer(mRecordCommands, mShadowViews.buffer, offsetof(GpuShadowViews, dirty) + slot.view * viewBytes, viewBytes, 0);
            VkImageCopy& region = regions[count++];
            region.srcSubresource = { VK_IMAGE_ASPECT_DEPTH_BIT, 0, SHADOW_CASCADES + slot.layer, 1 };
            region.dstSubresource = region.srcSubresource;
            region.srcOffset = { int32_t(slot.cellX * cell), int32_t(slot.cellY * cell), 0 };
            region.dstOffset = region.srcOffset;
            region.extent = { slot.cells * cell, slot.cells * cell, 1 };
        }
        if (count != 0)
        {
            vkCmdCopyImage(mRecordCommands, mSunShadow.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, mShadowCache.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, count, regions);
        }
        return true;
    }

    // Every shadow view in one draw per list: the vertex shader picks each entry's layer.
    // Static casters into dirty tiles, or moving ones on top (SHADOW_DRAW_*).
    // Mesh-shader draws: their grid dimensions from the culls' counts
    // (asrMeshArgumentsC.glsl), outside a render pass. The barriers also carry every earlier
    // compute write (culls, skinning) to the mesh stage, which the vertex path's barriers name
    // as the vertex stage.
    void prepareMeshDraws(VkCommandBuffer commands)
    {
        VkMemoryBarrier2 before{ VK_STRUCTURE_TYPE_MEMORY_BARRIER_2 };
        before.srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        before.srcAccessMask = VK_ACCESS_2_SHADER_WRITE_BIT;
        before.dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        before.dstAccessMask = VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT;
        VkDependencyInfo dependency{ VK_STRUCTURE_TYPE_DEPENDENCY_INFO };
        dependency.memoryBarrierCount = 1;
        dependency.pMemoryBarriers = &before;
        vkCmdPipelineBarrier2(commands, &dependency);
        vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, mMeshArgumentsPipeline);
        pushScene(commands);
        vkCmdDispatch(commands, 1, 1, 1);
        VkMemoryBarrier2 after{ VK_STRUCTURE_TYPE_MEMORY_BARRIER_2 };
        after.srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        after.srcAccessMask = VK_ACCESS_2_SHADER_WRITE_BIT;
        after.dstStageMask = VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT | VK_PIPELINE_STAGE_2_MESH_SHADER_BIT_EXT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
        after.dstAccessMask = VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT | VK_ACCESS_2_SHADER_READ_BIT;
        dependency.pMemoryBarriers = &after;
        vkCmdPipelineBarrier2(commands, &dependency);
    }

    // One list's draw: a mesh-shader draw of meshDraws[meshPhase][list], or the vertex path's.
    void drawList(VkCommandBuffer commands, uint32_t list, uint64_t arguments, uint32_t meshPhase)
    {
        if (mMeshShaders)
        {
            // The caller pushed the list, which is part 0. Only a list with room for more has others.
            const uint32_t parts = mMeshParts.count(meshPhase, list);
            for (uint32_t part = 0; part < parts; ++part)
            {
                if (part != 0)
                {
                    const uint32_t pushed = meshDrawPush(list, part);
                    vkCmdPushConstants(commands, mScenePipelineLayout, scenePushStages(), offsetof(ScenePush, list), sizeof(pushed), &pushed);
                }
                vkCmdDrawMeshTasksIndirectEXT(commands, mSceneCounts.buffer, meshDrawOffset(meshPhase, list, part), 1, sizeof(GpuWorkCount));
            }
        }
        else
        {
            vkCmdDrawIndirect(commands, mSceneCounts.buffer, arguments + list * sizeof(GpuDrawArguments), 1, sizeof(GpuDrawArguments));
        }
    }

    bool passShadowDraw(uint32_t phase)
    {
        if (!mShadowUpdate)
        {
            return true; // no cascade due: every map stays as drawn, moving casters included
        }
        VkCommandBuffer commands = mRecordCommands;
        if (mMeshShaders)
        {
            prepareMeshDraws(commands);
        }
        beginShadowRendering(commands, true);
        mScenePush.phase = phase;
        pushScene(commands);
        const uint64_t arguments = phase == SHADOW_DRAW_MOVING ? offsetof(GpuSceneCounts, shadowMoving) : offsetof(GpuSceneCounts, shadow);
        const uint32_t meshPhase = phase == SHADOW_DRAW_MOVING ? MESH_DRAWS_SHADOW_MOVING : MESH_DRAWS_SHADOW;
        // Kinds with holes, masked and blended, are alpha tested (asrShadowAlpha.glsl).
        for (uint32_t kind = 0; kind < SCENE_KINDS; ++kind)
        {
            const bool solid = kind < SCENE_OPAQUE_KINDS && (kind & 2) == 0;
            vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, solid ? mShadowPipeline : mShadowMaskedPipeline);
            for (uint32_t bucket = 0; bucket < CLUSTER_BUCKETS; ++bucket)
            {
                const uint32_t list = sceneList(kind, bucket);
                vkCmdPushConstants(commands, mScenePipelineLayout, scenePushStages(),offsetof(ScenePush, list), sizeof(list), &list);
                drawList(commands, list, arguments, meshPhase);
            }
        }
        vkCmdEndRendering(commands);
        return true;
    }

    bool passPyramid(bool final)
    {
        VkCommandBuffer commands = mRecordCommands;
        const VkDescriptorSet sets[2] = { mUISets[mRecordSlot], mSceneSet };
        vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, mPyramidPipeline);
        vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_COMPUTE, mScenePipelineLayout, 0, 2, sets, 0, nullptr);
        mScenePush.list = final ? PYRAMID_FINAL : 0;
        for (uint32_t source = 0; source < mPyramidLevels; source += PYRAMID_LEVELS_PER_DISPATCH)
        {
            if (source != 0)
            {
                memoryBarrier(commands, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                              VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
            }
            mScenePush.phase = source;
            pushScene(commands);
            const uint32_t coarsest = source + PYRAMID_LEVELS_PER_DISPATCH;
            vkCmdDispatch(commands, (pyramidLevelSize(mSceneExtent.width, coarsest) + PYRAMID_GROUP_SIZE - 1) / PYRAMID_GROUP_SIZE,
                          (pyramidLevelSize(mSceneExtent.height, coarsest) + PYRAMID_GROUP_SIZE - 1) / PYRAMID_GROUP_SIZE, 1);
        }
        return true;
    }

    // The maps' shadow per opaque pixel, over the resolve's surface and terrain tiles.
    bool passSunShadow()
    {
        VkCommandBuffer commands = mRecordCommands;
        const VkDescriptorSet sets[2] = { mUISets[mRecordSlot], mSceneSet };
        vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_COMPUTE, mScenePipelineLayout, 0, 2, sets, 0, nullptr);
        pushScene(commands);
        for (uint32_t kind = 1; kind < RESOLVE_KINDS; ++kind) // RESOLVE_KIND_SURFACE, RESOLVE_KIND_TERRAIN
        {
            vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, mSunShadowPipelines[kind - 1]);
            vkCmdDispatchIndirect(commands, mResolveTiles.buffer, kind * 16);
        }
        return true;
    }

    // The disc's grain blurred (asrSunShadowBlurC.glsl): along x into the blur image, then y back.
    bool passSunShadowBlur()
    {
        VkCommandBuffer commands = mRecordCommands;
        const VkDescriptorSet sets[2] = { mUISets[mRecordSlot], mSceneSet };
        vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_COMPUTE, mScenePipelineLayout, 0, 2, sets, 0, nullptr);
        vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, mSunShadowBlurPipeline);
        for (uint32_t phase = 0; phase < 2; ++phase)
        {
            if (phase == 1)
            {
                memoryBarrier(commands, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                              VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
            }
            mScenePush.phase = phase;
            pushScene(commands);
            vkCmdDispatch(commands, (mSceneExtent.width + 7) / 8, (mSceneExtent.height + 7) / 8, 1);
        }
        mScenePush.phase = 0;
        return true;
    }

    // asrAmbientOcclusionC.glsl: measured, then blurred along x into the blur image and y back.
    bool passAmbientOcclusion()
    {
        if (mAOLayout == 0)
        {
            return true;
        }
        VkCommandBuffer commands = mRecordCommands;
        const VkDescriptorSet sets[2] = { mUISets[mRecordSlot], mSceneSet };
        vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_COMPUTE, mScenePipelineLayout, 0, 2, sets, 0, nullptr);
        vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, mAmbientOcclusionPipeline);
        const uint32_t phases = (mAOLayout >> 16 & 0xFFu) != 0 ? 3 : 1;
        for (uint32_t phase = 0; phase < phases; ++phase)
        {
            if (phase != 0)
            {
                memoryBarrier(commands, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                              VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
            }
            mScenePush.phase = phase;
            pushScene(commands);
            vkCmdDispatch(commands, (SkyInput::aoCells(mAOLayout, mSceneExtent.width) + 7) / 8, (SkyInput::aoCells(mAOLayout, mSceneExtent.height) + 7) / 8, 1);
        }
        mScenePush.phase = 0;
        return true;
    }

    // The graph orders the first and last accesses. Only the ping-pong steps and
    // the initial transfer clear need barriers inside this pass.
    bool passWaterWake()
    {
        VkCommandBuffer commands = mRecordCommands;
        uploadWaterBed(commands);
        if (mRipplesCleared)
        {
            memoryBarrier(commands, VK_PIPELINE_STAGE_2_CLEAR_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                          VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
            mRipplesCleared = false;
        }
        if (!mRippleSteps)
        {
            return true;
        }
        const VkDescriptorSet sets[2] = { mUISets[mRecordSlot], mSceneSet };
        vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_COMPUTE, mScenePipelineLayout, 0, 2, sets, 0, nullptr);
        vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, mWakePipeline);
        for (uint32_t step = 0; step < mRippleSteps; ++step)
        {
            if (step)
            {
                memoryBarrier(commands, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                              VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
            }
            mScenePush.phase = step;
            pushScene(commands);
            vkCmdDispatch(commands, RIPPLE_SIZE / 8, RIPPLE_SIZE / 8, 1);
        }
        mScenePush.phase = 0;
        return true;
    }

    // asrWaterC.glsl: the lit image copied, then the water shaded over it.
    bool passWater()
    {
        VkCommandBuffer commands = mRecordCommands;
        uploadWaterBed(commands);
        const VkDescriptorSet sets[2] = { mUISets[mRecordSlot], mSceneSet };
        vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_COMPUTE, mScenePipelineLayout, 0, 2, sets, 0, nullptr);
        vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, mWaterPipeline);
        if (mPlanarOn)
        {
            // The planar reflection's light, before the shading reads it.
            mScenePush.phase = WATER_PHASE_REFLECTION;
            pushScene(commands);
            dispatchWater(commands, WATER_WORK_PLANAR);
            memoryBarrier(commands, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                          VK_ACCESS_2_SHADER_STORAGE_READ_BIT);
        }
        if (mRecordCamera->debugView == DEBUG_VIEW_WAKE_HEIGHTS)
        {
            mScenePush.phase = 0;
            pushScene(commands);
            vkCmdDispatch(commands, (mSceneExtent.width + 7) / 8, (mSceneExtent.height + 7) / 8, 1);
            return true;
        }
        for (uint32_t phase = 0; phase < 2; ++phase)
        {
            if (phase == 1 && mWaterExclusionTriangles > 0)
            {
                // The exclusion faces into the copy's alpha, between the copy and the shading.
                memoryBarrier(commands, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                              VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT);
                memoryBarrier(commands, VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT, VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                              VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT); // the scene depth, read by the fragments
                VkRenderingAttachmentInfo color{ VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO };
                color.imageView = mRefractionImage.view;
                color.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
                color.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
                color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
                VkRenderingInfo rendering{ VK_STRUCTURE_TYPE_RENDERING_INFO };
                rendering.renderArea = { { 0, 0 }, mSceneExtent };
                rendering.layerCount = 1;
                rendering.colorAttachmentCount = 1;
                rendering.pColorAttachments = &color;
                vkCmdBeginRendering(commands, &rendering);
                const VkViewport viewport{ 0.f, 0.f, float(mSceneExtent.width), float(mSceneExtent.height), 0.f, 1.f };
                const VkRect2D scissor{ { 0, 0 }, mSceneExtent };
                vkCmdSetViewport(commands, 0, 1, &viewport);
                vkCmdSetScissor(commands, 0, 1, &scissor);
                vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, mScenePipelineLayout, 0, 2, sets, 0, nullptr);
                vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, mWaterExclusionPipeline);
                const uint64_t visible = mScenePush.visible;
                mScenePush.visible = mWaterExclusionAddress;
                pushScene(commands);
                vkCmdDraw(commands, mWaterExclusionTriangles * 3, 1, 0, 0);
                mScenePush.visible = visible;
                vkCmdEndRendering(commands);
                vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, mWaterPipeline);
                memoryBarrier(commands, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                              VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
            }
            if (phase == 1)
            {
                memoryBarrier(commands, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                              VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
            }
            mScenePush.phase = phase;
            pushScene(commands);
            dispatchWater(commands, WATER_WORK_SCREEN);
        }
        // The view below the water and its waterline (asrWater.glsl underwaterPhase()), over phase 1's
        // shading: each pixel reads only its own scene colour, the refraction copy for the rest.
        memoryBarrier(commands, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                      VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_READ_BIT);
        mScenePush.phase = WATER_PHASE_UNDER;
        pushScene(commands);
        dispatchWater(commands, WATER_WORK_SCREEN);
        mScenePush.phase = 0;
        return true;
    }

    // The ripple grid's images, when new: to the general layout (set 1 names them in every
    // pass, so before anything is recorded) and cleared flat.
    void prepareRipples(VkCommandBuffer commands)
    {
        // The water's refraction copy and planar reflection, outside the frame graph: always in the general layout.
        for (const TargetImage* target : { &mRefractionImage, &mPlanarTargets[0], &mPlanarTargets[1], &mPlanarTargets[2] })
        {
            if (!target->fresh || target->image == VK_NULL_HANDLE)
            {
                continue;
            }
            target->fresh = false;
            VkImageMemoryBarrier2 barrier{ VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2 };
            barrier.dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
            barrier.dstAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
            barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            barrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
            barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            barrier.image = target->image;
            barrier.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
            VkDependencyInfo dependency{ VK_STRUCTURE_TYPE_DEPENDENCY_INFO };
            dependency.imageMemoryBarrierCount = 1;
            dependency.pImageMemoryBarriers = &barrier;
            vkCmdPipelineBarrier2(commands, &dependency);
        }
        if (mRippleImage.fresh && mRippleImage.image != VK_NULL_HANDLE)
        {
            mRipplesCleared = true;
            // Made flat: to the general layout, cleared, then read and written by the steps.
            mRippleImage.fresh = false;
            VkImageMemoryBarrier2 barrier{ VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2 };
            barrier.dstStageMask = VK_PIPELINE_STAGE_2_CLEAR_BIT;
            barrier.dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
            barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            barrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
            barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            barrier.image = mRippleImage.image;
            barrier.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
            VkDependencyInfo dependency{ VK_STRUCTURE_TYPE_DEPENDENCY_INFO };
            dependency.imageMemoryBarrierCount = 1;
            dependency.pImageMemoryBarriers = &barrier;
            vkCmdPipelineBarrier2(commands, &dependency);
            const VkClearColorValue flat{};
            const VkImageSubresourceRange range{ VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
            vkCmdClearColorImage(commands, mRippleImage.image, VK_IMAGE_LAYOUT_GENERAL, &flat, 1, &range);
        }
    }

    bool passResolve()
    {
        VkCommandBuffer commands = mRecordCommands;
        const VkDescriptorSet sets[2] = { mUISets[mRecordSlot], mSceneSet };
        if (mFeedbackCollector.takeClear())
        {
            // The graph's barrier before this pass is for the resolve, so the fill has its own.
            memoryBarrier(commands, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
                          VK_PIPELINE_STAGE_2_CLEAR_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
            vkCmdFillBuffer(commands, mTextureFeedback.buffer, 0, FEEDBACK_BYTES, 0);
            memoryBarrier(commands, VK_PIPELINE_STAGE_2_CLEAR_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                          VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
        }
        vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_COMPUTE, mScenePipelineLayout, 0, 2, sets, 0, nullptr);
        pushScene(commands);
        // Each kind writes only its own pixels, so the dispatches need nothing between them.
        for (uint32_t kind = 0; kind < RESOLVE_KINDS; ++kind)
        {
            vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, mResolvePipelines[kind]);
            vkCmdDispatchIndirect(commands, mResolveTiles.buffer, kind * 16);
        }
        return true;
    }

    bool passClassify()
    {
        VkCommandBuffer commands = mRecordCommands;
        // The dispatch counts start at 0; the graph's barrier before this pass covers last
        // frame's reads, and the fill gets its own before the shader adds to it.
        memoryBarrier(commands, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
                      VK_PIPELINE_STAGE_2_CLEAR_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
        vkCmdFillBuffer(commands, mResolveTiles.buffer, 0, RESOLVE_TILES_HEADER, 0);
        memoryBarrier(commands, VK_PIPELINE_STAGE_2_CLEAR_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                      VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
        const VkDescriptorSet sets[2] = { mUISets[mRecordSlot], mSceneSet };
        vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, mClassifyPipeline);
        vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_COMPUTE, mScenePipelineLayout, 0, 2, sets, 0, nullptr);
        pushScene(commands);
        vkCmdDispatch(commands, (mSceneExtent.width + RESOLVE_GROUP_SIZE - 1) / RESOLVE_GROUP_SIZE,
                      (mSceneExtent.height + RESOLVE_GROUP_SIZE - 1) / RESOLVE_GROUP_SIZE, 1);
        return true;
    }

    bool passLightTiles()
    {
        if (mLightCount == 0)
        {
            return true; // the shaders read no mask without lights
        }
        VkCommandBuffer commands = mRecordCommands;
        const VkDescriptorSet sets[2] = { mUISets[mRecordSlot], mSceneSet };
        vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, mLightTilesPipeline);
        vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_COMPUTE, mScenePipelineLayout, 0, 2, sets, 0, nullptr);
        pushScene(commands);
        vkCmdDispatch(commands, lightTilesAcross(mSceneExtent.width), lightTilesAcross(mSceneExtent.height), 1);
        return true;
    }

    bool passReadFeedback()
    {
        const VkBufferCopy readback{ 0, 0, FEEDBACK_BYTES };
        vkCmdCopyBuffer(mRecordCommands, mTextureFeedback.buffer, mFeedbackReadback[mRecordSlot].buffer, 1, &readback);
        mFeedbackRead[mRecordSlot] = mFeedbackEnding;
        return true;
    }

    bool passReadCounts()
    {
        const VkBufferCopy readback{ 0, 0, sizeof(GpuSceneCounts) };
        vkCmdCopyBuffer(mRecordCommands, mSceneCounts.buffer, mSceneReadback[mRecordSlot].buffer, 1, &readback);
        mSceneReadbackFrame[mRecordSlot] = mFrame + 1; // only a frame that copied its counts is read back
        return true;
    }

    bool passAuditReset()
    {
        const VkBufferCopy reset{ 0, 0, sizeof(GpuSceneCounts) };
        vkCmdCopyBuffer(mRecordCommands, mSceneCountsTemplate.buffer, mSceneCounts.buffer, 1, &reset);
        return true;
    }

    bool passAuditRead()
    {
        VkBufferImageCopy region{};
        region.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
        region.imageExtent = { mSceneExtent.width, mSceneExtent.height, 1 };
        vkCmdCopyImageToBuffer(mRecordCommands, mAuditImage.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, mAuditReadback[mRecordSlot].buffer, 1, &region);
        mAuditWritten[mRecordSlot] = true;
        return true;
    }

    bool passReadLinear()
    {
        if (mLinearReadback.size < uint64_t(mSceneExtent.width) * mSceneExtent.height * 8)
        {
            return true; // resized since the sink was set: no capture this frame
        }
        VkBufferImageCopy region{};
        region.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
        region.imageExtent = { mSceneExtent.width, mSceneExtent.height, 1 };
        vkCmdCopyImageToBuffer(mRecordCommands, mSceneColorImage.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, mLinearReadback.buffer, 1, &region);
        mLinearExtent = mSceneExtent;
        return true;
    }

    void setPassBodies()
    {
        mGraph.setBody(PassUpload, [this]() { return passUpload(); });
        const PassId skinPasses[SKIN_PHASES] = { PassSkinPose, PassSkinPalette, PassSkinBind, PassSkinMorph,
                                               PassSkinVertices, PassSkinClusters, PassSkinGroups, PassSkinVerticesLate, PassSkinAudit,
                                               PassSkinVerticesShadow };
        for (uint32_t phase = 0; phase < SKIN_PHASES; ++phase)
        {
            mGraph.setBody(skinPasses[phase], [this, phase]()
            {
                return phase == SKIN_AUDIT && !mGraph.isRunning(PassAuditCull) ? true : passSkin(phase);
            });
        }
        mGraph.setBody(PassProbes, [this]() { return passProbes(); });
        mGraph.setBody(PassShadowFit, [this]() { return passShadowFit(); });
        mGraph.setBody(PassShadowDemand, [this]()
        {
            VkCommandBuffer commands = mRecordCommands;
            if (!mFreshDemandSlots.empty())
            {
                // Slots holding another image since: their kept demand was the old one's (S7).
                forEachSlotRun(mFreshDemandSlots, [&](uint32_t first, uint32_t count)
                {
                    vkCmdFillBuffer(commands, mShadowViews.buffer, offsetof(GpuShadowViews, demand) + uint64_t(first) * SHADOW_DEMAND_WORDS * 4,
                                    uint64_t(count) * SHADOW_DEMAND_WORDS * 4, 0);
                });
                memoryBarrier(commands, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                              VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
            }
            vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, mShadowDemandPipeline);
            pushScene(commands);
            vkCmdDispatch(commands, SHADOW_DEMAND_SLOTS / 256, 1, 1);
            return true;
        });
        mGraph.setBody(PassLodSelect, [this]()
        {
            if (mLodReset)
            {
                // A new table knows no instance's LOD: each is taken as changed once.
                vkCmdFillBuffer(mRecordCommands, mInstanceLods.buffer, 0, VK_WHOLE_SIZE, LOD_UNKNOWN);
                memoryBarrier(mRecordCommands, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                              VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
                mLodReset = false;
            }
            return passCull(CULL_LOD);
        });
        mGraph.setBody(PassCullEarly, [this]() { return passCull(CULL_EARLY); });
        mGraph.setBody(PassGroupsEarly, [this]() { return passCull(CULL_GROUPS_EARLY); });
        mGraph.setBody(PassShadowGroups, [this]() { return passCull(CULL_GROUPS_SHADOW); });
        mGraph.setBody(PassShadowReceivers, [this]()
        {
            VkCommandBuffer commands = mRecordCommands;
            const VkDescriptorSet sets[2] = { mUISets[mRecordSlot], mSceneSet };
            vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, mShadowReceiversPipeline);
            vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_COMPUTE, mScenePipelineLayout, 0, 2, sets, 0, nullptr);
            mScenePush.phase = 0;
            pushScene(commands);
            vkCmdDispatch(commands, (mSceneExtent.width + 15) / 16, (mSceneExtent.height + 15) / 16, 1);
            return true;
        });
        mGraph.setBody(PassWaterReflection, [this]()
        {
            if (mPlanarOn)
            {
                const VkDescriptorSet sets[2] = { mUISets[mRecordSlot], mSceneSet };
                vkCmdBindDescriptorSets(mRecordCommands, VK_PIPELINE_BIND_POINT_COMPUTE, mScenePipelineLayout, 0, 2, sets, 0, nullptr);
                drawPlanarReflection(mRecordCommands, sets);
            }
            return true;
        });
        // Static placement only at updates: between them nothing reads it (view.shadowUpdate).
        mGraph.setBody(PassShadowStaticReach, [this]() { return !mShadowUpdate || passCull(CULL_REACH_STATIC); });
        mGraph.setBody(PassShadowStaticLayout, [this]() { return !mShadowUpdate || passCull(CULL_LAYOUT_STATIC); });
        // Moving placement only when a cascade is due (shadowCascadesDue()), as their draw.
        mGraph.setBody(PassShadowMovingReach, [this]() { return !mShadowUpdate || passCull(CULL_REACH_MOVING); });
        mGraph.setBody(PassShadowMovingLayout, [this]() { return !mShadowUpdate || passCull(CULL_LAYOUT_MOVING); });
        mGraph.setBody(PassShadowMovingCull, [this]() { return !mShadowUpdate || passCull(CULL_MOVING); });
        mGraph.setBody(PassShadowMovingGroups, [this]() { return !mShadowUpdate || passCull(CULL_GROUPS_MOVING); });
        mGraph.setBody(PassShadowShift, [this]() { return passShadowShift(); });
        mGraph.setBody(PassShadowDraw, [this]() { return passShadowDraw(SHADOW_DRAW_STATIC); });
        mGraph.setBody(PassShadowStore, [this]() { return passShadowStore(); });
        mGraph.setBody(PassShadowMoving, [this]() { return passShadowDraw(SHADOW_DRAW_MOVING); });
        mGraph.setBody(PassGroupsLate, [this]() { return passCull(CULL_GROUPS_LATE); });
        mGraph.setBody(PassAuditGroups, [this]() { return passCull(CULL_GROUPS_AUDIT); });
        mGraph.setBody(PassDrawEarly, [this]() { return passDraw(mVisibilityImage.view, offsetof(GpuSceneCounts, early), false, false); });
        mGraph.setBody(PassPyramidEarly, [this]() { return passPyramid(false); });
        mGraph.setBody(PassCullLate, [this]() { return passCull(CULL_LATE); });
        mGraph.setBody(PassDrawLate, [this]() { return passDraw(mVisibilityImage.view, offsetof(GpuSceneCounts, late), true, true); });
        mGraph.setBody(PassPyramidFinal, [this]() { return passPyramid(true); });
        mGraph.setBody(PassContactShadows, [this]()
        {
            VkCommandBuffer commands = mRecordCommands;
            const VkDescriptorSet sets[2] = { mUISets[mRecordSlot], mSceneSet };
            vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, mContactSetupPipeline);
            vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_COMPUTE, mScenePipelineLayout, 0, 2, sets, 0, nullptr);
            pushScene(commands);
            vkCmdDispatch(commands, 1, 1, 1);
            // The work list, then its rays: the dispatch size and the bands come from it.
            memoryBarrier(commands, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                          VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                          VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_READ_BIT);
            vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_COMPUTE, mContactShadowsPipeline);
            vkCmdDispatchIndirect(commands, mContactShadows.buffer, 0);
            return true;
        });
        mGraph.setBody(PassClassify, [this]() { return passClassify(); });
        mGraph.setBody(PassLightTiles, [this]() { return passLightTiles(); });
        mGraph.setBody(PassSunShadow, [this]() { return passSunShadow(); });
        mGraph.setBody(PassSunShadowBlur, [this]() { return passSunShadowBlur(); });
        mGraph.setBody(PassAmbientOcclusion, [this]() { return passAmbientOcclusion(); });
        mGraph.setBody(PassResolve, [this]() { return passResolve(); });
        mGraph.setBody(PassStars, [this]() { return passStars(); });
        mGraph.setBody(PassWaterWake, [this]() { return passWaterWake(); });
        mGraph.setBody(PassWaterSpectrum, [this]()
        {
            const VkDescriptorSet sets[2] = { mUISets[mRecordSlot], mSceneSet };
            vkCmdBindDescriptorSets(mRecordCommands, VK_PIPELINE_BIND_POINT_COMPUTE, mScenePipelineLayout, 0, 2, sets, 0, nullptr);
            advanceWaterSpectrum(mRecordCommands);
            mScenePush.phase = 0;
            return true;
        });
        mGraph.setBody(PassWater, [this]() { return passWater(); });
        mGraph.setBody(PassBloom, [this]() { return passBloom(); });
        mGraph.setBody(PassAntialias, [this]() { return passAntialias(); });
        mGraph.setBody(PassReadCounts, [this]() { return passReadCounts(); });
        mGraph.setBody(PassAuditReset, [this]() { return passAuditReset(); });
        mGraph.setBody(PassAuditCull, [this]() { return passCull(CULL_AUDIT); });
        mGraph.setBody(PassAuditDraw, [this]() { return passDraw(mAuditImage.view, offsetof(GpuSceneCounts, early), false, true); });
        mGraph.setBody(PassAuditRead, [this]() { return passAuditRead(); });
        mGraph.setBody(PassReadFeedback, [this]() { return passReadFeedback(); });
        mGraph.setBody(PassReadLinear, [this]() { return passReadLinear(); });
        setMacOITBodies();
        setSkyBodies();
    }

    // What this slot's earlier frame left behind. It has finished: its fence was waited on.
    void readSceneResults(uint32_t slot)
    {
        const uint32_t timed = mTimedPasses[slot];
        if (timed != 0)
        {
            uint64_t times[MAX_TIMED_PASSES + 1];
            if (vkGetQueryPoolResults(mDevice, mSceneQueries, slot * (MAX_TIMED_PASSES + 1), timed + 1, sizeof(times), times,
                                      sizeof(uint64_t), VK_QUERY_RESULT_64_BIT) == VK_SUCCESS)
            {
                mSceneFrameStats.passCount = timed;
                for (uint32_t i = 0; i < timed; ++i)
                {
                    // Masked, so a short timer that wraps still gives the time between.
                    const uint64_t ticks = (times[i + 1] - times[i]) & mTimestampMask;
                    if (i == mWakeQuery[slot] && mWakeSteps[slot] && mSceneReadbackFrame[slot])
                    {
                        mSceneFrameStats.wakeFrame = mSceneReadbackFrame[slot] - 1;
                        mSceneFrameStats.wakeSteps = mWakeSteps[slot];
                        mSceneFrameStats.wakeMilliseconds = double(ticks) * mTimestampMilliseconds;
                    }
                    recordPassTime(mSceneFrameStats.passes, i, mTimedNames[slot][i], double(ticks) * mTimestampMilliseconds, 0.0);
                    ASR_PROFILE_GPU_MS(mTimedNames[slot][i], double(ticks) * mTimestampMilliseconds);
                }
                // The scene's GPU time, first timestamp to last: what avatar detail answers to.
                const double sceneMs = double((times[timed] - times[0]) & mTimestampMask) * mTimestampMilliseconds;
                ASR_PROFILE_GPU_MS("ASR scene GPU ms", sceneMs);
                mAvatarDetail.completed(mAvatarDetailInput, sceneMs);
            }
        }
        if (mSceneReadbackFrame[slot] != 0)
        {
            vmaInvalidateAllocation(mAllocator, mSceneReadback[slot].allocation, 0, sizeof(GpuSceneCounts));
            const GpuSceneCounts* counts = static_cast<const GpuSceneCounts*>(mSceneReadback[slot].mapped);
            const auto& view = *static_cast<const GpuSceneView*>(mSceneViews[slot].mapped);
            // Preserve the completed frame's own list capacities before this slot's view changes.
            mDiagnostics.completedScene(mSceneReadbackFrame[slot] - 1, *counts, view);
            mSceneReadbackFrame[slot] = 0;
            recordCullListStats(mSceneFrameStats.cullLists, *counts, view);
            mSceneStore.noteShadowDemand(shadowNeed(*counts, 0), shadowNeed(*counts, 1));
            // A cascade the pool left out of an update is retried at once, with the pool grown.
            mShadowRetry = mShadowRetry || (view.shadowUpdate != 0 && (counts->shadowWanted[0] & ~counts->shadowDrawn[0]) != 0);
            mSceneFrameStats.earlyClusters = 0;
            mSceneFrameStats.lateClusters = 0;
            mSceneFrameStats.shadowClusters = 0;
            mSceneFrameStats.shadowMovingClusters = 0;
            for (uint32_t list = 0; list < SCENE_LISTS; ++list)
            {
                mSceneFrameStats.earlyClusters += counts->early[list].instanceCount;
                mSceneFrameStats.lateClusters += counts->late[list].instanceCount;
                mSceneFrameStats.shadowClusters += counts->shadow[list].instanceCount;
                mSceneFrameStats.shadowMovingClusters += counts->shadowMoving[list].instanceCount;
            }
            mShadowRate.counted(uint32_t(mSceneFrameStats.shadowMovingClusters), view.shadowDue);
            for (uint32_t kind = 0; kind < SCENE_KINDS; ++kind)
            {
                mSceneFrameStats.shadowMovingKinds[kind] = 0;
                for (uint32_t bucket = 0; bucket < CLUSTER_BUCKETS; ++bucket)
                {
                    mSceneFrameStats.shadowMovingKinds[kind] += counts->shadowMoving[sceneList(kind, bucket)].instanceCount;
                }
            }
            for (uint32_t kind = 0; kind < 2; ++kind)
            {
                for (uint32_t cascade = 0; cascade < SHADOW_CASCADES; ++cascade)
                {
                    mSceneFrameStats.shadowViewTriangles[kind][cascade] = counts->shadowViewTriangles[kind][cascade];
                }
                mSceneFrameStats.shadowRepeatTriangles[kind] = counts->shadowRepeatTriangles[kind];
            }
            mSceneFrameStats.retestEntries = counts->retest.entries;
            mSceneFrameStats.groupEntries = uint64_t(counts->groups[0].entries) + counts->groups[1].entries;
            mSceneFrameStats.guardBits |= counts->guardBits;
            mSceneFrameStats.guardPixels += counts->guardPixels;
            mSceneFrameStats.guardValue = std::max(mSceneFrameStats.guardValue, counts->guardValue);
            mSceneSeen = counts->seen;
            mSceneFrameStats.cursor[0] = view.cursor[2];
            mSceneFrameStats.cursor[1] = view.cursor[3];
            mSceneFrameStats.cursorHit = cursorPoint(view, *counts, mSceneFrameStats.cursorPoint);
            mSceneFrameStats.cursorBehind = counts->cursorLayer > 0.f && counts->cursorSolid > 0.f ? counts->cursorSolid - counts->cursorLayer : 0.f;
            mSceneFrameStats.cursorLayer = counts->cursorLayer > 0.f;
            mSceneFrameStats.cursorInstance = counts->cursorInstance;
            mSceneStore.describeInstance(counts->cursorInstance - 1, mSceneFrameStats.cursorGeometry, mSceneFrameStats.cursorSkeleton);
            if (counts->dropped != 0 && mSceneFrameStats.droppedEntries == 0)
            {
                std::copy(counts->droppedFirst, counts->droppedFirst + 5, mSceneFrameStats.droppedFirst);
            }
            mSceneFrameStats.droppedEntries += counts->dropped;
            if (mSceneStore.ignoredRemovals() != mReportedIgnoredRemovals || mSceneStore.deadReferences() != mReportedDeadReferences)
            {
                mReportedIgnoredRemovals = mSceneStore.ignoredRemovals();
                mReportedDeadReferences = mSceneStore.deadReferences();
                const std::string text = "geometries removed twice, the second ignored: " + std::to_string(mReportedIgnoredRemovals) +
                                         "; instances naming a removed geometry: " + std::to_string(mReportedDeadReferences) + " (last " +
                                         std::to_string(mSceneStore.lastDeadReference()) + (mSceneStore.lastDeadWasShadow() ? ", shadow chain)" : ", mesh)") +
                                         " since the start";
                if (mOptions.report)
                {
                    mOptions.report(text.c_str());
                }
                else
                {
                    fprintf(stderr, "%s\n", text.c_str());
                }
            }
            mSceneFrameStats.skinAuditSamples += counts->skinAuditSamples;
            mSceneFrameStats.skinAuditErrors += counts->skinAuditErrors;
            float skinError;
            memcpy(&skinError, &counts->skinAuditMaxError, sizeof(skinError));
            mSceneFrameStats.skinAuditMaxError = std::max(mSceneFrameStats.skinAuditMaxError, skinError);
        }
        if (mFeedbackRead[slot].number != 0)
        {
            vmaInvalidateAllocation(mAllocator, mFeedbackReadback[slot].allocation, 0, FEEDBACK_BYTES);
            publishTextureFeedback(static_cast<const uint32_t*>(mFeedbackReadback[slot].mapped), mFeedbackRead[slot]);
            mFeedbackRead[slot] = {};
        }
        if (mAuditWritten[slot])
        {
            mAuditWritten[slot] = false;
            const uint64_t pixels = uint64_t(mSceneExtent.width) * mSceneExtent.height;
            vmaInvalidateAllocation(mAllocator, mAuditReadback[slot].allocation, 0, pixels * sizeof(uint32_t));
            const uint32_t* words = static_cast<const uint32_t*>(mAuditReadback[slot].mapped);
            mSceneFrameStats.auditErrorPixels += uint64_t(pixels - std::count(words, words + pixels, VISIBILITY_EMPTY));
            ++mSceneFrameStats.auditedFrames;
        }
    }

    bool ensureAuditTargets(uint32_t slot)
    {
        if (mAuditImage.image == VK_NULL_HANDLE &&
            !createTarget(mAuditImage, VISIBILITY_FORMAT, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, VK_IMAGE_ASPECT_COLOR_BIT, 4, "audit target"))
        {
            return false;
        }
        const uint64_t bytes = uint64_t(mSceneExtent.width) * mSceneExtent.height * sizeof(uint32_t);
        return growBuffer(mAuditReadback[slot], bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, MemoryCategory::Staging, "audit readback", true);
    }

    // Runs the frame graph: uploads, two phases of culling and drawing, and the resolve.
    bool recordScene(VkCommandBuffer commands, uint32_t slot, const SceneCamera3D& camera, bool audit, const OverlayInput& overlay,
                     bool uiWorldDepth)
    {
        const auto readStart = std::chrono::steady_clock::now();
        readSceneResults(slot);
        mFrameParts.readResults = std::chrono::duration<double>(std::chrono::steady_clock::now() - readStart).count();
        const bool readFeedback = mFeedbackCollector.frame(std::chrono::steady_clock::now(), mFeedbackValue, mFeedbackEnding);
        // A diagnostic never stops the renderer: without room for its readback, the frame goes without it.
        if (audit && !ensureAuditTargets(slot))
        {
            audit = false;
            mError.clear();
        }
        mGraph.setSink(ResultAuditPixels, GraphAccess::CopyRead, audit);
        mGraph.setSink(ResultFeedbackReadback, GraphAccess::CopyRead, readFeedback);
        const bool readLinear = mLinearWanted &&
                                growBuffer(mLinearReadback, uint64_t(mSceneExtent.width) * mSceneExtent.height * 8, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                           MemoryCategory::Staging, "linear capture", true);
        mGraph.setSink(ResultLinearCapture, GraphAccess::CopyRead, readLinear);
        // The mask only while something is selected and shown; the outline pass reads it.
        mGraph.setSink(ResultSelectionMask, GraphAccess::FragmentRead, (overlay.outlines || overlay.faceHighlights) && mSceneStore.hasSelection());
        mGraph.setSink(ResultSelectionTiles, GraphAccess::FragmentRead, (overlay.outlines || overlay.faceHighlights) && mSceneStore.hasSelection());
        // The world part of the UI tests against the scene depth, copied into the UI depth.
        mGraph.setSink(ResultUIDepth, GraphAccess::DepthTarget, uiWorldDepth);
        mOverlay.depthCopied = uiWorldDepth;
        mRecordOverlay = &overlay;
        if (!mGraph.compile(mError))
        {
            return false;
        }
        mResultImages[ResultAuditVisibility] = audit ? &mAuditImage : nullptr;

        mRecordCommands = commands;
        mRecordSlot = slot;
        mRecordCamera = &camera;
        mRecordTime = std::chrono::steady_clock::now(); // what avatars' motion is carried on to

        mWakeSteps[slot] = 0;
        const uint32_t firstQuery = slot * (MAX_TIMED_PASSES + 1);
        // No pass timers on a queue without valid timer bits; the frame's counts still come back.
        const uint32_t passes = mTimestampMask != 0 ? std::min(mGraph.passCount(), MAX_TIMED_PASSES) : 0;
        if (passes != 0)
        {
            vkCmdResetQueryPool(commands, mSceneQueries, firstQuery, MAX_TIMED_PASSES + 1);
            vkCmdWriteTimestamp2(commands, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, mSceneQueries, firstQuery);
        }
        for (uint32_t i = 0; i < mGraph.passCount(); ++i)
        {
            mDiagnostics.checkpoint(commands, mGraph.passId(i), mGraph.passName(i));
            uint32_t count = 0;
            const GraphTransition* transitions = mGraph.transitions(i, count);
            applyTransitions(commands, transitions, count);
            if (!mGraph.run(i))
            {
                return false;
            }
            mDiagnostics.checkpoint(commands, mGraph.passId(i), mGraph.passName(i), true);
            if (i < passes)
            {
                vkCmdWriteTimestamp2(commands, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, mSceneQueries, firstQuery + i + 1);
                mTimedNames[slot][i] = mGraph.passName(i);
                if (mGraph.passId(i) == PassWaterWake)
                {
                    mWakeQuery[slot] = i;
                    mWakeSteps[slot] = mRippleSteps;
                }
            }
        }
        mTimedPasses[slot] = passes;
        mSceneReadbackFrame[slot] = mFrame + 1;
        uint32_t finalCount = 0;
        const GraphTransition* finalTransitions = mGraph.finalTransitions(finalCount);
        applyTransitions(commands, finalTransitions, finalCount);

        mPyramidCamera = camera;
        mHasPyramid = mOcclusion;

        mSceneFrameStats.instances = mSceneInstanceEnd;
        mSceneFrameStats.triangles = mSceneStore.triangles();
        mSceneFrameStats.movingInstances = mSceneStore.movingInstances();
        mSceneFrameStats.skinnedBindings = mSceneStore.skinnedBindings();
        mSceneFrameStats.skinnedInstances = mSceneStore.skinnedInstances();
        mSceneFrameStats.pendingGeometries = mSceneStore.pendingGeometries();
        mSceneFrameStats.chunks = mSceneStore.chunkCount();
        mSceneFrameStats.paletteEnd = mSceneStore.rangeEnd(SceneTable::Palette);
        mSceneFrameStats.paletteLive = mSceneStore.rangeLive(SceneTable::Palette);
        mSceneFrameStats.vertexBlockEnd = mSceneStore.rangeEnd(SceneTable::SkinBlocks);
        mSceneFrameStats.vertexBlockLive = mSceneStore.rangeLive(SceneTable::SkinBlocks);
        mSceneFrameStats.clusterBlockEnd = mSceneStore.rangeEnd(SceneTable::ClusterBlocks);
        mSceneFrameStats.clusterBlockLive = mSceneStore.rangeLive(SceneTable::ClusterBlocks);
        mSceneStore.memoryStats(mSceneFrameStats.chunkBytes, mSceneFrameStats.chunkFreeBytes, mSceneFrameStats.tableBytes, mSceneFrameStats.skinnedPositionBytes,
                                mSceneFrameStats.clusterTableBytes);
        mSceneFrameStats.textureCopiesRebased = mTextureCopiesRebased;
        mSceneFrameStats.textureCopiesRejected = mTextureCopiesRejected;
        publishSceneStats(mSceneFrameStats);
        return true;
    }

    void destroySwapchainViews()
    {
        for (VkImageView view : mViews)
        {
            vkDestroyImageView(mDevice, view, nullptr);
        }
        for (VkSemaphore semaphore : mRenderDone)
        {
            vkDestroySemaphore(mDevice, semaphore, nullptr);
        }
        mViews.clear();
        mRenderDone.clear();
        mImages.clear();
    }

    // Leaves mSwapchain null, and returns true, when the window has no size yet.
    bool createSwapchain(uint32_t width, uint32_t height)
    {
        if (!check(vkDeviceWaitIdle(mDevice), "wait for device"))
        {
            return false;
        }

        VkSurfaceCapabilitiesKHR caps;
        if (!check(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(mGpu, mSurface, &caps), "read surface"))
        {
            return false;
        }
        VkExtent2D extent{ width, height };
        if (caps.currentExtent.width != UINT32_MAX)
        {
            extent = caps.currentExtent;
        }
        if (extent.width == 0 || extent.height == 0)
        {
            return true;
        }

        uint32_t count = 0;
        vkGetPhysicalDeviceSurfacePresentModesKHR(mGpu, mSurface, &count, nullptr);
        std::vector<VkPresentModeKHR> modes(count);
        vkGetPhysicalDeviceSurfacePresentModesKHR(mGpu, mSurface, &count, modes.data());
        const auto offered = [&](VkPresentModeKHR mode) { return std::find(modes.begin(), modes.end(), mode) != modes.end(); };
        VkPresentModeKHR mode = VK_PRESENT_MODE_FIFO_KHR; // always available, and the vsync mode
        if (!mOptions.vsync)
        {
            mode = offered(VK_PRESENT_MODE_IMMEDIATE_KHR) ? VK_PRESENT_MODE_IMMEDIATE_KHR
                 : offered(VK_PRESENT_MODE_MAILBOX_KHR)   ? VK_PRESENT_MODE_MAILBOX_KHR
                                                          : mode;
        }

        uint32_t imageCount = std::max(caps.minImageCount + 1, 3u);
        if (caps.maxImageCount != 0)
        {
            imageCount = std::min(imageCount, caps.maxImageCount);
        }

        VkSwapchainKHR previous = mSwapchain;
        VkSwapchainCreateInfoKHR create{ VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR };
        create.surface = mSurface;
        create.minImageCount = imageCount;
        create.imageFormat = mSurfaceFormat.format;
        create.imageColorSpace = mSurfaceFormat.colorSpace;
        create.imageExtent = extent;
        create.imageArrayLayers = 1;
        // Readable too where the surface allows it, for FrameCapture (tests' screenshots).
        mSwapchainReadable = (caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) != 0;
        create.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | (mSwapchainReadable ? VK_IMAGE_USAGE_TRANSFER_SRC_BIT : 0);
        create.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
        create.preTransform = caps.currentTransform;
        create.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
        create.presentMode = mode;
        create.clipped = VK_TRUE;
        create.oldSwapchain = previous;
        if (!check(vkCreateSwapchainKHR(mDevice, &create, nullptr, &mSwapchain), "create swapchain"))
        {
            return false;
        }
        if (previous != VK_NULL_HANDLE)
        {
            vkDestroySwapchainKHR(mDevice, previous, nullptr);
        }
        destroySwapchainViews();
        mExtent = extent;
        mNeedSwapchain = false;

        vkGetSwapchainImagesKHR(mDevice, mSwapchain, &count, nullptr);
        mImages.resize(count);
        vkGetSwapchainImagesKHR(mDevice, mSwapchain, &count, mImages.data());
        mViews.resize(count, VK_NULL_HANDLE);
        mRenderDone.resize(count, VK_NULL_HANDLE);

        // The driver allocates these, so this is an estimate at 4 bytes per pixel.
        mMemoryBudget.release(MemoryCategory::RenderTargets, mSwapchainBytes);
        mSwapchainBytes = uint64_t(extent.width) * extent.height * 4 * count;
        // The screen cannot wait for room: count it anyway, and textures shrink to give it back.
        mMemoryBudget.reserveAnyway(MemoryCategory::RenderTargets, mSwapchainBytes);

        for (uint32_t i = 0; i < count; ++i)
        {
            VkImageViewCreateInfo view{ VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
            view.image = mImages[i];
            view.viewType = VK_IMAGE_VIEW_TYPE_2D;
            view.format = mSurfaceFormat.format;
            view.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
            VkSemaphoreCreateInfo semaphore{ VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
            if (!check(vkCreateImageView(mDevice, &view, nullptr, &mViews[i]), "create image view") ||
                !check(vkCreateSemaphore(mDevice, &semaphore, nullptr, &mRenderDone[i]), "create semaphore"))
            {
                return false;
            }
        }
        // The UI's 3D parts and the HUD test it, whether or not a scene is drawn.
        destroyTarget(mUIDepth);
        return createTarget(mUIDepth, DEPTH_FORMAT, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT, VK_IMAGE_ASPECT_DEPTH_BIT, 4, "UI depth", mExtent);
    }

    static void imageBarrier(VkCommandBuffer commands, VkImage image, VkImageLayout from, VkImageLayout to,
                             VkAccessFlags2 srcAccess, VkAccessFlags2 dstAccess, VkPipelineStageFlags2 dstStage)
    {
        VkImageMemoryBarrier2 barrier{ VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2 };
        barrier.srcStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
        barrier.srcAccessMask = srcAccess;
        barrier.dstStageMask = dstStage;
        barrier.dstAccessMask = dstAccess;
        barrier.oldLayout = from;
        barrier.newLayout = to;
        barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.image = image;
        barrier.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        VkDependencyInfo dependency{ VK_STRUCTURE_TYPE_DEPENDENCY_INFO };
        dependency.imageMemoryBarrierCount = 1;
        dependency.pImageMemoryBarriers = &barrier;
        vkCmdPipelineBarrier2(commands, &dependency);
    }

    bool recordCommands(uint32_t slot, uint32_t image, const FrameInput& input)
    {
        // Before anything is recorded: the sets it binds may get new samplers.
        if (!setAnisotropy(input.anisotropy))
        {
            return false;
        }
        VkCommandBuffer commands = mCommands[slot];
        if (!check(vkResetCommandBuffer(commands, 0), "reset commands"))
        {
            return false;
        }
        VkCommandBufferBeginInfo begin{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
        begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        if (!check(vkBeginCommandBuffer(commands, &begin), "begin commands"))
        {
            return false;
        }
        mDiagnostics.beginFrame(mFrame);
        mDiagnostics.checkpoint(commands, PassCount, "texture commands");
        prepareRipples(commands);

        const auto retireStart = std::chrono::steady_clock::now();
        releaseFreedTextures(false);
        mRetiredTextures.run(input.ui ? input.ui->generation : 0, mFrame, FRAMES_IN_FLIGHT, [this](uint32_t retired)
        {
            destroyTexture(retired);
            mTextures.releaseSlot(retired);
            ++mFrameParts.texturesRetired;
        });
        const auto commandsStart = std::chrono::steady_clock::now();
        mFrameParts.retireTextures = std::chrono::duration<double>(commandsStart - retireStart).count();
        if (!runTextureCommands(commands, slot))
        {
            return false;
        }
        bringSlots(slot);
        mDiagnostics.checkpoint(commands, PassCount, "texture commands", true);
        mFrameParts.textureCommands = std::chrono::duration<double>(std::chrono::steady_clock::now() - commandsStart).count();
        const bool uiWorldDepth = input.ui && input.ui->worldDepthTested();
        mRecordSky = input.sky ? *input.sky : earthSky();
        const bool heights = input.camera && input.camera->debugView == DEBUG_VIEW_WAKE_HEIGHTS;
        mWaterGate = input.camera && !heights ? waterGate(mRecordSky, input.camera->position, input.camera->viewRows, input.camera->focal) : WATER_GATE_NONE;
        mWaterVisible = mWaterGate != WATER_GATE_NONE;
        // The waves start a frame after water comes into view, on their last heights until then.
        mWaterMoving = mWaterVisible && (mWaterGate == WATER_GATE_ALWAYS || (mSceneSeen & SCENE_SEEN_WATER) != 0 || !mSpectrumReady);
        setWaterVisible(mGraph, mWaterVisible, mWaterMoving, heights);
        if (!updateMacOITWater(slot))
        {
            return false;
        }
        mRecordTone = input.tone;
        if (input.camera && !updateAntialias(slot, input.camera->debugView))
        {
            return false;
        }
        if (input.camera && !recordScene(commands, slot, *input.camera, input.audit, input.overlay, uiWorldDepth))
        {
            return false;
        }

        mDiagnostics.checkpoint(commands, PassCount + 1, "composite and UI");
        imageBarrier(commands, mImages[image], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, 0,
                     VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT);

        VkRenderingAttachmentInfo color{ VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO };
        color.imageView = mViews[image];
        color.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        color.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        color.clearValue.color = { { 0.f, 0.f, 0.f, 1.f } }; // what the viewer clears to, and transparent UI shows it
        VkRenderingInfo rendering{ VK_STRUCTURE_TYPE_RENDERING_INFO };
        rendering.renderArea = { { 0, 0 }, mExtent };
        rendering.layerCount = 1;
        rendering.colorAttachmentCount = 1;
        rendering.pColorAttachments = &color;
        vkCmdBeginRendering(commands, &rendering);

        const VkViewport viewport{ 0.f, 0.f, float(mExtent.width), float(mExtent.height), 0.f, 1.f };
        const VkRect2D scissor{ { 0, 0 }, mExtent };
        vkCmdSetViewport(commands, 0, 1, &viewport);
        vkCmdSetScissor(commands, 0, 1, &scissor);
        if (input.camera)
        {
            // In the world view only, as OpenGL's viewport: the rest stays the clear colour.
            setWorldViewport(commands);
            vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, mCompositePipeline);
            vkCmdBindDescriptorSets(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, mScenePipelineLayout, 1, 1, &mSceneSet, 0, nullptr);
            mScenePush.phase = compositePhase(input.tone, mAntialias.runs);
            pushScene(commands);
            vkCmdDraw(commands, 3, 1, 0, 0);
            vkCmdSetViewport(commands, 0, 1, &viewport);
            vkCmdSetScissor(commands, 0, 1, &scissor);
        }
        if (input.testTriangle)
        {
            vkCmdBindPipeline(commands, VK_PIPELINE_BIND_POINT_GRAPHICS, mPipeline);
            vkCmdPushConstants(commands, mPipelineLayout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(input.seconds), &input.seconds);
            vkCmdDraw(commands, 3, 1, 0, 0);
        }
        vkCmdEndRendering(commands);
        // Outlines, HUDs and the UI's 3D parts need a depth: one rendering for them all.
        const bool uiDrawn = input.ui && !input.ui->vertices().empty();
        if ((input.camera && overlaysDrawn()) || uiDrawn)
        {
            recordOverlays(commands, image, slot, input.ui, input.camera);
        }

        if (input.capture && mCaptureBuffer != VK_NULL_HANDLE)
        {
            // The finished image into the capture buffer, then on to the screen.
            imageBarrier(commands, mImages[image], VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                         VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_2_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_2_COPY_BIT);
            VkBufferImageCopy copy{};
            copy.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
            copy.imageExtent = { mExtent.width, mExtent.height, 1 };
            vkCmdCopyImageToBuffer(commands, mImages[image], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, mCaptureBuffer, 1, &copy);
            VkImageMemoryBarrier2 toPresent{ VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2 };
            toPresent.srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
            toPresent.srcAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT;
            toPresent.dstStageMask = VK_PIPELINE_STAGE_2_NONE;
            toPresent.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            toPresent.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
            toPresent.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            toPresent.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            toPresent.image = mImages[image];
            toPresent.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
            // The buffer is read on the host once the frame's fence signals.
            VkBufferMemoryBarrier2 toHost{ VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2 };
            toHost.srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
            toHost.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
            toHost.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT;
            toHost.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT;
            toHost.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            toHost.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            toHost.buffer = mCaptureBuffer;
            toHost.size = VK_WHOLE_SIZE;
            VkDependencyInfo dependency{ VK_STRUCTURE_TYPE_DEPENDENCY_INFO };
            dependency.imageMemoryBarrierCount = 1;
            dependency.pImageMemoryBarriers = &toPresent;
            dependency.bufferMemoryBarrierCount = 1;
            dependency.pBufferMemoryBarriers = &toHost;
            vkCmdPipelineBarrier2(commands, &dependency);
        }
        else
        {
            imageBarrier(commands, mImages[image], VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                         VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, 0, VK_PIPELINE_STAGE_2_NONE);
        }
        mDiagnostics.checkpoint(commands, PassCount + 1, "composite and UI", true);
        return check(vkEndCommandBuffer(commands), "end commands");
    }

    void shutdown()
    {
        if (mDevice != VK_NULL_HANDLE)
        {
            vkDeviceWaitIdle(mDevice);
            mShuttingDown = true;
            destroySwapchainViews();
            destroyScene();
            destroyCaptureBuffer();
            for (uint32_t slot = 0; slot < mTextureObjects.size(); ++slot)
            {
                destroyTexture(slot);
            }
            for (uint32_t i = 0; i < FRAMES_IN_FLIGHT; ++i)
            {
                destroyBuffer(mUIBuffers[i], MemoryCategory::UI);
                destroyBuffer(mWaterExclusion[i], MemoryCategory::Staging);
            }
            mTextures.setUploadRing(nullptr, 0, 0); // what comes later waits, and is never written
            destroyBuffer(mUploadRing, MemoryCategory::Staging);
            for (const auto& pipeline : mUIPipelines)
            {
                vkDestroyPipeline(mDevice, pipeline.second, nullptr);
            }
            if (mUIVertexShader != VK_NULL_HANDLE)
            {
                vkDestroyShaderModule(mDevice, mUIVertexShader, nullptr);
            }
            if (mUIFragmentShader != VK_NULL_HANDLE)
            {
                vkDestroyShaderModule(mDevice, mUIFragmentShader, nullptr);
            }
            if (mUIPipelineLayout != VK_NULL_HANDLE)
            {
                vkDestroyPipelineLayout(mDevice, mUIPipelineLayout, nullptr);
            }
            if (mUIPool != VK_NULL_HANDLE)
            {
                vkDestroyDescriptorPool(mDevice, mUIPool, nullptr);
            }
            if (mUISetLayout != VK_NULL_HANDLE)
            {
                vkDestroyDescriptorSetLayout(mDevice, mUISetLayout, nullptr);
            }
            for (VkSampler sampler : mSamplers)
            {
                if (sampler != VK_NULL_HANDLE)
                {
                    vkDestroySampler(mDevice, sampler, nullptr);
                }
            }
            if (mAllocator != VK_NULL_HANDLE)
            {
                vmaDestroyAllocator(mAllocator);
            }
            if (mSwapchain != VK_NULL_HANDLE)
            {
                vkDestroySwapchainKHR(mDevice, mSwapchain, nullptr);
            }
            if (mPipeline != VK_NULL_HANDLE)
            {
                vkDestroyPipeline(mDevice, mPipeline, nullptr);
            }
            if (mPipelineLayout != VK_NULL_HANDLE)
            {
                vkDestroyPipelineLayout(mDevice, mPipelineLayout, nullptr);
            }
            for (uint32_t i = 0; i < FRAMES_IN_FLIGHT; ++i)
            {
                if (mFences[i] != VK_NULL_HANDLE)
                {
                    vkDestroyFence(mDevice, mFences[i], nullptr);
                }
                if (mImageReady[i] != VK_NULL_HANDLE)
                {
                    vkDestroySemaphore(mDevice, mImageReady[i], nullptr);
                }
            }
            if (mCommandPool != VK_NULL_HANDLE)
            {
                vkDestroyCommandPool(mDevice, mCommandPool, nullptr);
            }
            vkDestroyDevice(mDevice, nullptr);
        }
        if (mInstance != VK_NULL_HANDLE)
        {
            if (mSurface != VK_NULL_HANDLE)
            {
                vkDestroySurfaceKHR(mInstance, mSurface, nullptr);
            }
            if (mMessenger != VK_NULL_HANDLE)
            {
                vkDestroyDebugUtilsMessengerEXT(mInstance, mMessenger, nullptr);
            }
            vkDestroyInstance(mInstance, nullptr);
        }
    }

    DeviceOptions mOptions;
    VulkanDiagnostics<PassCount + 2> mDiagnostics;
    DeviceInfo mInfo;
    std::string mError;
    std::atomic<uint32_t> mValidationErrors{ 0 };
    HWND mWindow = nullptr;

    VkInstance mInstance = VK_NULL_HANDLE;
    VkDebugUtilsMessengerEXT mMessenger = VK_NULL_HANDLE;
    VkSurfaceKHR mSurface = VK_NULL_HANDLE;
    VkPhysicalDevice mGpu = VK_NULL_HANDLE;
    uint32_t mQueueFamily = 0;
    uint32_t mMemoryHeap = 0;
    bool mHasMemoryBudgetExtension = false;
    VkDevice mDevice = VK_NULL_HANDLE;
    VkQueue mQueue = VK_NULL_HANDLE;

    VkSurfaceFormatKHR mSurfaceFormat{};
    VkSwapchainKHR mSwapchain = VK_NULL_HANDLE;
    VkExtent2D mExtent{};
    uint32_t mRequestedWidth = 0;
    uint32_t mRequestedHeight = 0;
    uint64_t mSwapchainBytes = 0;
    bool mNeedSwapchain = false;
    std::vector<VkImage> mImages;
    std::vector<VkImageView> mViews;
    std::vector<VkSemaphore> mRenderDone; // per image: present can still hold the previous one

    VkPipelineLayout mPipelineLayout = VK_NULL_HANDLE;
    VkPipeline mPipeline = VK_NULL_HANDLE;
    VkCommandPool mCommandPool = VK_NULL_HANDLE;
    VkCommandBuffer mCommands[FRAMES_IN_FLIGHT]{};
    VkFence mFences[FRAMES_IN_FLIGHT]{};
    VkSemaphore mImageReady[FRAMES_IN_FLIGHT]{};
    uint64_t mFrame = 0;

    VmaAllocator mAllocator = VK_NULL_HANDLE;
    VkSampler mSamplers[uint32_t(UISampler::Count)]{};
    VkDescriptorSetLayout mUISetLayout = VK_NULL_HANDLE;
    VkDescriptorPool mUIPool = VK_NULL_HANDLE;
    VkDescriptorSet mUISets[FRAMES_IN_FLIGHT]{};     // the texture array of each frame in flight
    TextureSlotCopies mSlotCopies{ FRAMES_IN_FLIGHT };
    std::vector<VkDescriptorImageInfo> mSlotImages;    // kept between frames, to stop allocating
    std::vector<VkWriteDescriptorSet> mSlotWrites;
    VkPipelineLayout mUIPipelineLayout = VK_NULL_HANDLE;
    VkShaderModule mUIVertexShader = VK_NULL_HANDLE;
    VkShaderModule mUIFragmentShader = VK_NULL_HANDLE;
    std::unordered_map<uint32_t, VkPipeline> mUIPipelines;  // every one made so far
    std::vector<VkPipeline> mUIDrawPipelines;               // the current list's, by blend and primitive
    uint64_t mUIPipelineGeneration = 0;
    MappedBuffer mUIBuffers[FRAMES_IN_FLIGHT];
    uint64_t mUIBufferGeneration[FRAMES_IN_FLIGHT]{};
    MappedBuffer mUploadRing;                               // texture pixels, written by the main thread
    uint64_t mUploadPieceBytes = 0;                         // the most one frame copies from it
    uint64_t mRingEnd[FRAMES_IN_FLIGHT]{};                  // how far each slot's frame read it, 0 for not at all
    uint64_t mUploadBytesPerFrame = 0;
    std::vector<Texture> mTextureObjects;                   // by slot
    TextureReplacementState<MAX_TEXTURES> mTextureReplacements;
    uint64_t mTextureCopiesRebased = 0;
    uint64_t mTextureCopiesRejected = 0;
    std::unordered_map<uint32_t, Texture> mPendingTextures; // replacements being built, by slot
    std::vector<TextureCommand> mTextureCommands;           // taken, not yet run
    size_t mTextureCommandsDone = 0;                        // the front of mTextureCommands already run
    std::chrono::steady_clock::time_point mPreviousFrameStart{};
    double mFrameSeconds = 0.0;                             // from the previous frame's start to this one's
    RetiredTextures mRetiredTextures;

    struct RetiredBuffer
    {
        GpuBuffer buffer;
        uint64_t frame; // destroyed from this frame on
    };

    SceneStore mSceneStore{ FRAMES_IN_FLIGHT };
    std::vector<GpuBuffer> mSceneChunks;
    GpuBuffer mSceneTables[SCENE_TABLES];
    GpuBuffer mSceneVisible;
    GpuBuffer mSceneRetest;
    GpuBuffer mSceneSkinWork; // see GpuSceneCounts::skinWork
    GpuBuffer mSceneGroups;
    GpuBuffer mSceneCounts;
    GpuBuffer mScenePyramid;
    GpuBuffer mResolveTiles; // GpuResolveTiles, sized with the scene
    GpuBuffer mShadowLists;  // the shadow lists, then the shadow group entries: SceneStore::shadowListBytes()
    GpuBuffer mShadowViews;  // GpuShadowViews, written by the shadow fit pass
    std::vector<uint32_t> mFreshDemandSlots; // slots given a new image since the last demand pass
    TargetImage mSunShadow;  // a depth layer per cascade, mSunShadowSize across
    TargetImage mShadowCache; // the same, static casters alone, kept between frames
    GpuBuffer mInstanceLods;  // GpuSceneView::instanceLods, then lodProposals and shadowReach
    uint32_t mInstanceWords = 0; // each table's room, in instances
    bool mLodReset = true;
    // Reflection probes (asrprobes.h, asrProbes.glsl).
    GpuBuffer mProbeWork;
    MappedBuffer mProbeViews[FRAMES_IN_FLIGHT]; // GpuProbes, per slot
    TargetImage mProbeAtlas;                    // every probe's reflections, kept in the general layout
    TargetImage mProbeTargets[PROBE_PLANES + 1]; // the one capture being drawn, six layers: its planes, then depth
    VkPipeline mProbeCullPipeline = VK_NULL_HANDLE;
    TargetImage mProbeShadows;                  // its sun and moon shadow maps, a layer each
    VkPipeline mProbeShadowPipeline = VK_NULL_HANDLE;
    VkPipeline mProbePipeline = VK_NULL_HANDLE;
    VkPipeline mProbeLightPipeline = VK_NULL_HANDLE;
    ProbeFrame mProbeFrame;
    MappedBuffer mShadowDirty[FRAMES_IN_FLIGHT]; // GpuSceneView::shadowDirty, per slot
    VkPipeline mShadowShiftPipeline = VK_NULL_HANDLE;
    VkPipeline mShadowReceiversPipeline = VK_NULL_HANDLE;
    VkPipeline mShadowDemandPipeline = VK_NULL_HANDLE;
    VkPipeline mContactSetupPipeline = VK_NULL_HANDLE;
    VkPipeline mContactShadowsPipeline = VK_NULL_HANDLE;
    GpuBuffer mContactShadows; // ContactShadowsRef: the contact shadow pass's work list
    bool mShadowReset = true; // new maps: the views buffer is cleared, so every cascade is redrawn
    uint32_t mSunShadowSize = 0;
    uint32_t mWantedShadowSize = 1; // from ShadowInput, each frame
    uint32_t mShadowCascades = 0;   // 0: RenderShadowDetail 0
    float mShadowLightStep = 1.f;   // GpuSceneView::shadowLightStep
    float mShadowLodTexels = 2.f;   // GpuSceneView::shadowLodTexels
    AvatarDetailInput mAvatarDetailInput{}; // from FrameInput, each frame
    AvatarDetail mAvatarDetail;     // GpuSceneView::cameraLodPixels, from the scene's GPU time
    float mShadowDistance = 128.f;  // ASRendererShadowDistance: fillShadowView()
    float mShadowInterval = 30.f;   // ASRendererShadowInterval, milliseconds
    uint64_t mReportedIgnoredRemovals = 0; // SceneStore::ignoredRemovals() last reported
    uint64_t mReportedDeadReferences = 0;  // SceneStore::deadReferences() last reported
    bool mShadowUpdate = true;      // GpuSceneView::shadowUpdate, this frame
    bool mShadowRetry = false;      // a completed update left a cascade out: update next frame
    std::chrono::steady_clock::time_point mCascadeDrawn[SHADOW_CASCADES]{}; // each cascade's last update
    uint32_t mShadowDue = (1u << SHADOW_CASCADES) - 1u; // GpuSceneView::shadowDue, this frame
    uint32_t mShadowDetail = 0;  // RenderShadowDetail: 2 and up casts projector shadows
    uint32_t mProjectorShadows = 4; // ASRendererProjectorShadows
    LightShadowAtlas mLightAtlas; // the local maps' squares, kept between frames
    std::vector<float> mShadowGathered; // stale spheres since the last update
    bool mShadowGatheredRebake = false;
    VkPipeline mShadowFitPipeline = VK_NULL_HANDLE;
    VkPipeline mShadowPipeline = VK_NULL_HANDLE;
    VkPipeline mShadowMaskedPipeline = VK_NULL_HANDLE;
    MappedBuffer mSceneCountsTemplate;
    MappedBuffer mSceneViews[FRAMES_IN_FLIGHT];
    MappedBuffer mSceneStaging[FRAMES_IN_FLIGHT];
    MappedBuffer mSceneOverflow[FRAMES_IN_FLIGHT]; // a frame's writes past its slot, kept until the slot comes back
    MappedBuffer mSceneReadback[FRAMES_IN_FLIGHT];
    MappedBuffer mAuditReadback[FRAMES_IN_FLIGHT];
    bool mAuditWritten[FRAMES_IN_FLIGHT]{};
    // A test's linear capture: scene colour copied here, read once the frame's fence signals.
    MappedBuffer mLinearReadback;
    bool mLinearWanted = false;
    VkExtent2D mLinearExtent{}; // what the copy holds; 0 wide when nothing was copied
    GpuBuffer mTextureFeedback;
    MappedBuffer mFeedbackReadback[FRAMES_IN_FLIGHT];
    TextureFeedback::Window mFeedbackRead[FRAMES_IN_FLIGHT]; // the window each slot's readback holds; 0 is none
    TextureFeedback::Window mFeedbackEnding;                 // the window this frame ends, when it ends one
    uint32_t mFeedbackValue = 0;                             // GpuSceneView::feedback for this frame
    std::deque<RetiredBuffer> mRetiredBuffers;

    struct FreedTexture
    {
        Texture texture;
        uint64_t frame; // destroyed from this frame on
    };
    std::deque<FreedTexture> mFreedTextures; // destroyed, waiting for the frames that may sample them
    std::vector<VkBufferCopy> mSceneRegions;
    VkDescriptorSetLayout mSceneSetLayout = VK_NULL_HANDLE;
    VkDescriptorPool mScenePool = VK_NULL_HANDLE;
    VkDescriptorSet mSceneSet = VK_NULL_HANDLE;
    VkPipelineLayout mScenePipelineLayout = VK_NULL_HANDLE;
    ShaderPreparer<VkPipeline> mPreparer; // busy only during initialization
    VkPipeline mCullPipeline = VK_NULL_HANDLE;
    VkPipeline mPyramidPipeline = VK_NULL_HANDLE;
    VkPipeline mMeshArgumentsPipeline = VK_NULL_HANDLE; // asrMeshArgumentsC, with mesh shaders only
    VkPipeline mVisibilityPipeline = VK_NULL_HANDLE;
    VkPipeline mMaskedPipeline = VK_NULL_HANDLE;
    VkPipeline mClassifyPipeline = VK_NULL_HANDLE;
    VkPipeline mLightTilesPipeline = VK_NULL_HANDLE;
    GpuBuffer mLightMasks;                       // LightMasksRef: each screen tile's lights
    MappedBuffer mLightViews[FRAMES_IN_FLIGHT];  // GpuLights, per slot
    uint32_t mLightCount = 0;                    // lights kept this frame
    VkPipeline mResolvePipelines[RESOLVE_KINDS] = {}; // RESOLVE_KIND_*
    VkPipeline mSkinPipeline = VK_NULL_HANDLE;
    int8_t mR8SrgbBlits = -1; // see r8SrgbBlits()
    VkPipeline mTextureMipPipeline = VK_NULL_HANDLE; // texture compression: see encodeTexture()
    VkPipeline mEncodeBC1Pipeline = VK_NULL_HANDLE;
    VkPipeline mEncodeBC45Pipeline = VK_NULL_HANDLE;
    VkPipeline mEncodeBC7Pipeline = VK_NULL_HANDLE;
    // A compressed texture's RGBA8 texels and blocks, kept until the frames that encode
    // it have finished.
    struct FreedEncode
    {
        GpuBuffer texels;
        GpuBuffer blocks;
        uint64_t frame;
        MappedBuffer readBack;   // the blocks for takeEncoded(), when asked for
        uint64_t token = 0;
        TextureDesc desc;
    };
    std::deque<FreedEncode> mFreedEncodes;
    uint64_t mEncodedTexels = 0; // this frame's, against ENCODE_TEXELS_PER_FRAME
    uint64_t mTexturesEncoded = 0;
    uint64_t mCompressedUploadsDropped = 0;
    VkPipeline mCompositePipeline = VK_NULL_HANDLE;
    VkPipeline mBloomPipeline = VK_NULL_HANDLE;
    TargetImage mVisibilityImage;
    TargetImage mDepthImage;
    TargetImage mContactMask; // the sun shadow mask: contact shadows, R8
    TargetImage mSunShadowScreen; // the maps' shadow per opaque pixel and its blur radius, RG8 (asrSunShadowBlurC.glsl)
    TargetImage mSunShadowBlur;   // the blur's pass along x
    VkPipeline mSunShadowPipelines[2] = {}; // surface and terrain tiles (asrSunShadowSurfaceC, asrSunShadowTerrainC)
    VkPipeline mSunShadowBlurPipeline = VK_NULL_HANDLE;
    // Ambient occlusion (asrAmbientOcclusionC.glsl): see recreateOcclusionTargets().
    TargetImage mSurfaceNormals;       // octahedral, RG8
    TargetImage mAmbientOcclusion;     // R8
    TargetImage mAmbientOcclusionBlur; // R8, the blur's pass along x
    VkPipeline mAmbientOcclusionPipeline = VK_NULL_HANDLE;
    VkPipeline mWakePipeline = VK_NULL_HANDLE; // asrWaterWakeC.glsl
    VkPipeline mImpactPipeline = VK_NULL_HANDLE; // asrWaterImpactC.glsl
    bool mUpdateImpacts = false;
    VkPipeline mWaterPipeline = VK_NULL_HANDLE; // asrWaterC.glsl
    VkPipeline mWaterExclusionPipeline = VK_NULL_HANDLE; // asrWaterExclusionV/F.glsl
    MappedBuffer mWaterExclusion[FRAMES_IN_FLIGHT]; // the exclusion triangles, per slot
    VkDeviceAddress mWaterExclusionAddress = 0;
    uint32_t mWaterExclusionTriangles = 0; // this frame's
    TargetImage mRefractionImage; // the lit image before the water, which it refracts
    TargetImage mRippleImage;     // asrWater.glsl's ripple grid, two layers, kept across frames (cleared when made)
    TargetImage mPlanarTargets[PROBE_PLANES + 1]; // the water's planar reflection being drawn: the probes' planes, then depth
    GpuBuffer mPlanarWork;        // its light, which the water's shading reads (PlanarRef)
    bool mPlanarOn = false;       // drawn this frame
    GpuBuffer mSpectrumWork;      // the wave spectrum's seeds, transform and slopes (asratmosphere.h)
    GpuBuffer mWaterBed;          // the baked water bed (WATER_BED_BYTES, prepareWaterBed())
    std::vector<uint16_t> mWaterBedTexels;
    std::shared_ptr<const WaterBed> mBakedBed;
    float mBakedWind[2]{};
    bool mWaterBedUpload = false; // baked, not yet copied in
    TargetImage mSpectrumImage;   // its slopes with mips, the last bindless slot
    TargetImage mWhitecapImage;   // the long band's whitecaps (R8), with mips, the slot before the focus
    TargetImage mFocusImage;      // the light its short band focuses, with mips, the slot before
    std::vector<float> mSpectrumSeeds; // sent on its first frame
    bool mSpectrumReady = false;  // seeded and its image laid out
    RippleClock mRippleClock;
    uint32_t mWaterGate = WATER_GATE_NONE; // waterGate() this frame
    bool mWaterVisible = false; // water can show this frame
    bool mWaterMoving = false;  // and lately did: see setWaterVisible()
    uint32_t mSceneSeen = SCENE_SEEN_ALL; // GpuSceneCounts::seen, from the latest readback
    uint32_t mWaterFroth = NO_SKY_TEXTURE;
    uint32_t mRippleSteps = 0; // this frame's, from advanceRipples()
    bool mRipplesCleared = false; // prepareRipples() cleared them this frame
    uint32_t mAOLayout = 0;       // SkyInput::aoLayout() its targets were made for
    uint32_t mWantedAOLayout = 0; // this frame's
    TargetImage mAuditImage;
    TargetImage mSceneColorImage; // the opaque image, then Mac OIT's result in place
    TargetImage mBloomImage; // set 1 binding 19, see asrBloom.glsl
    bool mSwapchainReadable = false; // FrameCapture
    VkBuffer mCaptureBuffer = VK_NULL_HANDLE;
    VmaAllocation mCaptureAllocation = VK_NULL_HANDLE;
    void* mCaptureMapped = nullptr;
    uint64_t mCaptureBytes = 0;
    bool mFramePresented = false; // see framePresented()
    TargetImage mSelectionMask; // see ResultSelectionMask
    TargetImage mSelectionTiles; // see ResultSelectionTiles, set 1 binding 2
    Overlay mOverlay;
    const OverlayInput* mRecordOverlay = nullptr; // during one recordScene()
    MacOITResources mMacOIT;
    SkyTables mSky;
    VkExtent2D mSceneExtent{};
    VkOffset2D mWorldViewOffset{}; // where the scene's extent sits in the window, see FrameInput::worldView
    VkExtent2D mWorldViewExtent{}; // what the scene targets should be this frame
    TargetImage mUIDepth;          // window-sized: the UI's and the HUD's, see recordOverlays()
    float mUIWorldToWindow[16]{};  // this frame's, see uiWorldToWindow()
    VkQueryPool mSceneQueries = VK_NULL_HANDLE;
    float mTimestampMilliseconds = 0.f;
    uint64_t mTimestampMask = 0; // the timer's valid bits; 0 when the queue has no timers
    float mMaxAnisotropy = 1.f; // the device's; 1 when it has no anisotropic filtering
    float mAnisotropy = 1.f;    // the samplers'
    SceneStats mSceneFrameStats;

    bool mShuttingDown = false;
    FrameGraph mGraph;
    const TargetImage* mResultImages[ResultCount]{}; // null for results that are buffers
    uint32_t mTimedPasses[FRAMES_IN_FLIGHT]{};
    uint32_t mWakeQuery[FRAMES_IN_FLIGHT]{};
    uint32_t mWakeSteps[FRAMES_IN_FLIGHT]{};
    uint64_t mSceneReadbackFrame[FRAMES_IN_FLIGHT]{}; // submitted frame plus one, independent of timestamp support
    const char* mTimedNames[FRAMES_IN_FLIGHT][MAX_TIMED_PASSES]{};

    FrameParts mFrameParts;

    // What pass bodies work with, during one recordScene().
    VkCommandBuffer mRecordCommands = VK_NULL_HANDLE;
    uint32_t mRecordSlot = 0;
    ShadowRate mShadowRate{ 80000.f, 240000.f }; // 45,000 took 0.7 ms on an RTX 3080 Ti
    const SceneCamera3D* mRecordCamera = nullptr;
    SkyInput mRecordSky = earthSky(); // the frame's sky, copied in since the input does not outlive the call
    AtmosphereTablesKey mAtmosphereTables; // what the kept sky tables were made from
    ToneInput mRecordTone{};
    std::chrono::steady_clock::time_point mRecordTime;
    ScenePush mScenePush{};
    uint32_t mSceneInstanceEnd = 0;
    uint32_t mPyramidLevels = 0;

    SceneCamera3D mPyramidCamera{}; // the view the pyramid holds
    bool mHasPyramid = false;
    bool mOcclusion = true;
};

} // namespace

ProbeResult Device::probe()
{
    ProbeResult result;
    if (volkInitialize() != VK_SUCCESS)
    {
        result.reason = "Vulkan is not installed";
        return result;
    }
    if (volkGetInstanceVersion() < VK_API_VERSION_1_3)
    {
        result.reason = "Vulkan 1.3 is not available";
        return result;
    }

    VkApplicationInfo app{ VK_STRUCTURE_TYPE_APPLICATION_INFO };
    app.pApplicationName = "AyaneStorm";
    app.apiVersion = VK_API_VERSION_1_3;
    const char* const extensions[] = { VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_WIN32_SURFACE_EXTENSION_NAME };
    VkInstanceCreateInfo create{ VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO };
    create.pApplicationInfo = &app;
    create.enabledExtensionCount = 2;
    create.ppEnabledExtensionNames = extensions;
    VkInstance instance = VK_NULL_HANDLE;
    const VkResult created = vkCreateInstance(&create, nullptr, &instance);
    if (created != VK_SUCCESS)
    {
        result.reason = "vkCreateInstance failed: VkResult " + std::to_string(int(created));
        return result;
    }
    volkLoadInstance(instance);

    // There is no window yet, so ask whether the queue can present to any window.
    const GpuChoice choice = chooseGpu(instance, [](VkPhysicalDevice gpu, uint32_t family)
    {
        return vkGetPhysicalDeviceWin32PresentationSupportKHR(gpu, family) == VK_TRUE;
    });
    vkDestroyInstance(instance, nullptr);

    if (choice.gpu == VK_NULL_HANDLE)
    {
        result.reason = "no Vulkan 1.3 GPU with the required features";
        return result;
    }
    result.supported = true;
    result.info = choice.info;
    return result;
}

std::unique_ptr<Device> Device::create(const SurfaceTarget& target, const DeviceOptions& options, std::string& error)
{
    auto device = std::make_unique<DeviceVulkan>();
    if (!device->init(target, options, error))
    {
        return nullptr;
    }
    return device;
}

} // namespace asr
