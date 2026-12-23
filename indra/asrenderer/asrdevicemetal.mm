/**
 * @file asrdevicemetal.mm
 * asrdevicemetal.mm
 * Native Metal backend (Apple GPU family 7 and later, M1 onward), with no
 * translation layer. Draws the scene through compute culling and a visibility
 * buffer, the UI through one bindless pipeline per blend, and the test triangle.
 * Needs macOS 15 for residency sets, which make a bindless
 * texture cost nothing per frame. See asrdevice.h.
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

#import <Cocoa/Cocoa.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>

#include <atomic>
#include <chrono>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace asr
{

namespace
{

constexpr uint32_t FRAMES_IN_FLIGHT = 3;

// Where the vertex buffer goes. The fragment stage's buffer 0 is the texture array.
constexpr NSUInteger UI_VERTEX_BUFFER = 0;

// Where asr_spirv2msl puts the GLSL push constants, on every stage.
constexpr NSUInteger PUSH_CONSTANT_BUFFER = 8;

constexpr uint64_t UPLOAD_ALIGNMENT = 16;

// Zeros that new textures are cleared from, a run of rows at a time.
constexpr NSUInteger ZERO_BYTES = 1024 * 1024;

// One pass's timestamps: start, end, and for a draw the end of vertices and start of fragments.
constexpr uint32_t SAMPLES_PER_PASS = 4;

static_assert(sizeof(GpuDrawArguments) == sizeof(MTLDrawPrimitivesIndirectArguments), "culling counts into these");

const char* const NEEDS_MACOS_15 = "the renderer needs macOS 15 or later";

MTLBlendFactor toMetal(UIBlendFactor factor)
{
    switch (factor)
    {
        case UIBlendFactor::One:                 return MTLBlendFactorOne;
        case UIBlendFactor::Zero:                return MTLBlendFactorZero;
        case UIBlendFactor::DestColor:           return MTLBlendFactorDestinationColor;
        case UIBlendFactor::SourceColor:         return MTLBlendFactorSourceColor;
        case UIBlendFactor::OneMinusDestColor:   return MTLBlendFactorOneMinusDestinationColor;
        case UIBlendFactor::OneMinusSourceColor: return MTLBlendFactorOneMinusSourceColor;
        case UIBlendFactor::DestAlpha:           return MTLBlendFactorDestinationAlpha;
        case UIBlendFactor::SourceAlpha:         return MTLBlendFactorSourceAlpha;
        case UIBlendFactor::OneMinusDestAlpha:   return MTLBlendFactorOneMinusDestinationAlpha;
        case UIBlendFactor::OneMinusSourceAlpha: return MTLBlendFactorOneMinusSourceAlpha;
    }
    return MTLBlendFactorOne;
}

class DeviceMetal final : public Device, private SceneChunks
{
public:
    ~DeviceMetal() override
    {
        // Frames still running hold the semaphore, and signal it as they finish.
        for (uint32_t i = 0; mFrameSlots && i < FRAMES_IN_FLIGHT; ++i)
        {
            dispatch_semaphore_wait(mFrameSlots, DISPATCH_TIME_FOREVER);
        }
        for (uint32_t i = 0; mFrameSlots && i < FRAMES_IN_FLIGHT; ++i)
        {
            dispatch_semaphore_signal(mFrameSlots);
        }
        // Texture copies tell the queue when they finish, so none may still be running.
        if (mQueue)
        {
            id<MTLCommandBuffer> last = [mQueue commandBuffer];
            [last commit];
            [last waitUntilCompleted];
        }
        while (mRingHandlers.load(std::memory_order_acquire) != 0)
        {
            std::this_thread::yield();
        }
        mTextures.setUploadRing(nullptr, 0, 0);
    }

    bool init(const SurfaceTarget& target, const DeviceOptions& options, std::string& error)
    {
        mDevice = MTLCreateSystemDefaultDevice();
        if (!mDevice)
        {
            error = "no Metal device";
            return false;
        }
        if (![mDevice supportsFamily:MTLGPUFamilyApple7])
        {
            error = "this GPU is older than Apple family 7";
            return false;
        }
        // Apple family 7 has mesh shaders: the visibility and shadow draws transform each
        // cluster vertex once (asrSceneVisibilityMesh.glsl). ASR_MESH_SHADERS=0 keeps the vertex
        // path, for A/B tests.
        const char* meshSwitch = getenv("ASR_MESH_SHADERS");
        mMeshShaders = !meshSwitch || strcmp(meshSwitch, "0") != 0;
        if (!@available(macOS 15.0, *))
        {
            error = NEEDS_MACOS_15;
            return false;
        }

        mInfo.backend = "Metal";
        mInfo.vendor = "Apple";
        mInfo.name = mDevice.name.UTF8String;
        mInfo.memoryBudgetBytes = mDevice.recommendedMaxWorkingSetSize;
        mMemoryCapBytes = options.memoryCapBytes;
        mReport = options.report;
        mOcclusion = options.occlusion;
        refreshMemoryBudget();
        mUploadBytesPerFrame = mMemoryBudget.uploadBytesPerFrame(FRAMES_IN_FLIGHT);

        // The main thread writes texture pixels here, and a blit copies them into
        // textures only the GPU reaches, which it keeps compressed.
        const uint64_t ringBytes = mMemoryBudget.uploadRingBytes(FRAMES_IN_FLIGHT);
        if (!mMemoryBudget.reserve(MemoryCategory::Staging, ringBytes + ZERO_BYTES))
        {
            error = "the texture upload ring does not fit in its memory budget";
            return false;
        }
        mUploadRing = [mDevice newBufferWithLength:ringBytes options:MTLResourceStorageModeShared | MTLResourceCPUCacheModeWriteCombined];
        mZeros = [mDevice newBufferWithLength:ZERO_BYTES options:MTLResourceStorageModeShared];
        if (!mUploadRing || !mZeros)
        {
            error = "cannot create the texture upload ring";
            return false;
        }
        memset(mZeros.contents, 0, ZERO_BYTES);
        fprintf(stderr, "asrenderer: texture upload ring at 0x%llx to 0x%llx\n", (unsigned long long)addressOf(mUploadRing),
                (unsigned long long)(addressOf(mUploadRing) + ringBytes));
        mUploadPieceBytes = mMemoryBudget.uploadRingPieceBytes(FRAMES_IN_FLIGHT);
        mTextures.setUploadRing(static_cast<uint8_t*>(mUploadRing.contents), ringBytes, mUploadPieceBytes);
        // The scene's staging, one per frame in flight, at the size the scene store keeps a
        // frame's writes to: taken now, before texture encoding can claim the staging share.
        for (uint32_t i = 0; i < FRAMES_IN_FLIGHT; ++i)
        {
            if (!mMemoryBudget.reserve(MemoryCategory::Staging, mUploadBytesPerFrame))
            {
                error = "the scene staging buffers do not fit in their memory budget";
                return false;
            }
            mSceneStaging[i] = [mDevice newBufferWithLength:mUploadBytesPerFrame options:MTLResourceStorageModeShared];
            if (!mSceneStaging[i])
            {
                error = "cannot create the scene staging buffers";
                return false;
            }
        }
        // Fetched textures are kept in BC formats where the GPU samples them: Apple silicon does.
        mTextures.setCompressionSupported(mDevice.supportsBCTextureCompression);

        NSView* view = (__bridge NSView*)target.nativeWindow;
        mLayer = [CAMetalLayer layer];
        mLayer.device = mDevice;
        mLayer.pixelFormat = MTLPixelFormatBGRA8Unorm;
        mLayer.framebufferOnly = YES;
        mLayer.maximumDrawableCount = 3;
        mLayer.displaySyncEnabled = options.vsync;
        mLayer.contentsScale = view.window ? view.window.backingScaleFactor : 1.0;
        view.wantsLayer = YES;
        view.layer = mLayer;

        mQueue = [mDevice newCommandQueue];

        id<MTLFunction> vertex = loadFunction(options.shaderDir, "asrTestTriangleV", error);
        id<MTLFunction> fragment = loadFunction(options.shaderDir, "asrTestTriangleF", error);
        if (!vertex || !fragment)
        {
            return false;
        }

        MTLRenderPipelineDescriptor* descriptor = [MTLRenderPipelineDescriptor new];
        descriptor.vertexFunction = vertex;
        descriptor.fragmentFunction = fragment;
        descriptor.colorAttachments[0].pixelFormat = mLayer.pixelFormat;
        descriptor.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float; // the window pass has the UI depth
        NSError* failure = nil;
        mPipeline =[mDevice newRenderPipelineStateWithDescriptor:descriptor error:&failure];
        if (!mPipeline)
        {
            error = std::string("pipeline: ") + failure.localizedDescription.UTF8String;
            return false;
        }
        const CFTimeInterval began = CACurrentMediaTime();
        const std::string shaderDir = options.shaderDir;
        mPreparer.start(startupComputeShaders(mMeshShaders),
                        [this, shaderDir](const char* name, std::string& failure) { return makeComputePipeline(shaderDir, name, failure); });
        const bool made = createUI(options.shaderDir, error) && createScene(options.shaderDir, error);
        mPreparer.finish([](id<MTLComputePipelineState>) {});
        mInfo.prepareSeconds = float(CACurrentMediaTime() - began);
        return made;
    }

    const DeviceInfo& info() const override { return mInfo; }
    const std::string& lastError() const override { return mError; }
    uint32_t validationErrors() const override { return 0; }

    std::string takeGpuErrors() override
    {
        std::lock_guard<std::mutex> lock(mGpuErrors->mutex);
        if (mGpuErrors->count == 0)
        {
            return std::string();
        }
        std::string text = std::to_string(mGpuErrors->count) + " GPU command buffers failed";
        for (const std::string& error : mGpuErrors->first)
        {
            text += "\n  " + error;
        }
        mGpuErrors->count = 0;
        mGpuErrors->first.clear();
        return text;
    }

    // Apple's figure is fixed for the device, so unlike Vulkan it does not move
    // with what other applications use.
    void refreshMemoryBudget() override
    {
        driverBudgetBytes = mDevice.recommendedMaxWorkingSetSize;
        driverUsageBytes = mDevice.currentAllocatedSize;
        setDriverBudget(mDevice.recommendedMaxWorkingSetSize);
    }

    bool renderFrame(const FrameInput& input) override
    {
        @autoreleasepool
        {
            const uint32_t width = input.width;
            const uint32_t height = input.height;
            mFramePresented = false; // until a drawable is presented
            if (width == 0 || height == 0)
            {
                return true; // minimized
            }
            const CGSize size = CGSizeMake(width, height);
            if (!CGSizeEqualToSize(mLayer.drawableSize, size))
            {
                mLayer.drawableSize = size;

                // An estimate at 4 bytes per pixel, for each image the layer can hold.
                mMemoryBudget.release(MemoryCategory::RenderTargets, mDrawableBytes);
                mDrawableBytes = uint64_t(width) * height * 4 * mLayer.maximumDrawableCount;
                // The screen cannot wait for room: count it anyway, and textures shrink to give it back.
                mMemoryBudget.reserveAnyway(MemoryCategory::RenderTargets, mDrawableBytes);
            }

            id<CAMetalDrawable> drawable = [mLayer nextDrawable];
            if (!drawable)
            {
                return true; // none free right now: not an error
            }

            // The buffers of this slot are free once its earlier frame has finished.
            dispatch_semaphore_wait(mFrameSlots, DISPATCH_TIME_FOREVER);
            const uint32_t slot = uint32_t(mFrame % FRAMES_IN_FLIGHT);
            const std::chrono::steady_clock::time_point frameStart = std::chrono::steady_clock::now();
            mFrameSeconds = mFrame != 0 ? std::chrono::duration<double>(frameStart - mPreviousFrameStart).count() : 0.0;
            mPreviousFrameStart = frameStart;
            releaseFreedTextures();
            mRetiredTextures.run(input.ui ? input.ui->generation : 0, mFrame, FRAMES_IN_FLIGHT, [this](uint32_t retired)
            {
                destroyTexture(retired);
                mTextures.releaseSlot(retired);
            });
            if (!runTextureCommands() || !prepareUI(slot, input.ui))
            {
                dispatch_semaphore_signal(mFrameSlots);
                return false;
            }
            bringSlots(slot);

            id<MTLCommandBuffer> commands = newCommandBuffer();
            watchErrors(commands, "frame");
            // The world view, inside the window: the scene is made at its size and placed there.
            mWorldViewX = 0;
            mWorldViewY = 0;
            uint32_t worldWidth = width;
            uint32_t worldHeight = height;
            if (input.worldView[2] != 0 && input.worldView[3] != 0)
            {
                mWorldViewX = std::min(input.worldView[0], width - 1);
                mWorldViewY = std::min(input.worldView[1], height - 1);
                worldWidth = std::min(input.worldView[2], width - mWorldViewX);
                worldHeight = std::min(input.worldView[3], height - mWorldViewY);
            }
            mRecordSky = input.sky ? *input.sky : earthSky();
            const bool heights = input.camera && input.camera->debugView == DEBUG_VIEW_WAKE_HEIGHTS;
            mWaterGate = input.camera && !heights ? waterGate(mRecordSky, input.camera->position, input.camera->viewRows, input.camera->focal) : WATER_GATE_NONE;
            mWaterVisible = mWaterGate != WATER_GATE_NONE;
            // The waves start a frame after water comes into view, on their last heights until then.
            mWaterMoving = mWaterVisible && (mWaterGate == WATER_GATE_ALWAYS || (mSceneSeen & SCENE_SEEN_WATER) != 0 || !mSpectrumRan);
            setWaterVisible(mGraph, mWaterVisible, mWaterMoving, heights);
            if (!mWaterMoving)
            {
                releaseMacOITWater();
            }
            mRecordTone = input.tone;
            // RenderShadowDetail 0 keeps a 1 texel map: the shaders always name one.
            mShadowCascades = input.shadow.detail > 0 ? SHADOW_CASCADES : 0;
            mShadowDetail = input.shadow.detail;
            mProjectorShadows = input.shadow.projectors;
            mShadowLightStep = std::cos(std::max(input.shadow.sunStep, 0.f) * 0.0174532925f);
            mShadowLodTexels = input.shadow.lodTexels;
            mAvatarDetailInput = input.avatarDetail;
            mShadowDistance = input.shadow.distance;
            mShadowInterval = input.shadow.interval;
            mWantedShadowSize = mShadowCascades != 0 ? shadowMapSize(mMemoryBudget.budget(), input.shadow.resolutionScale) : 1;
            useAnisotropy(slot, input.anisotropy);
            mLinearWanted = input.capture && input.capture->linear;
            mLinearWidth = 0;
            if (input.camera && !recordScene(commands, slot, *input.camera, worldWidth, worldHeight, input.audit, input.overlay))
            {
                dispatch_semaphore_signal(mFrameSlots);
                return false;
            }

            if (!ensureUIDepth(uint32_t(drawable.texture.width), uint32_t(drawable.texture.height)))
            {
                dispatch_semaphore_signal(mFrameSlots);
                return false;
            }
            MTLRenderPassDescriptor* pass = [MTLRenderPassDescriptor renderPassDescriptor];
            pass.colorAttachments[0].texture = drawable.texture;
            pass.colorAttachments[0].loadAction = MTLLoadActionClear;
            pass.colorAttachments[0].storeAction = MTLStoreActionStore;
            pass.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0); // what the viewer clears to, and transparent UI shows it
            pass.depthAttachment.texture = mUIDepth;
            pass.depthAttachment.loadAction = MTLLoadActionClear;
            pass.depthAttachment.storeAction = MTLStoreActionDontCare;
            pass.depthAttachment.clearDepth = 0.0; // reversed depth: 0 is far away

            id<MTLRenderCommandEncoder> encoder = [commands renderCommandEncoderWithDescriptor:pass];
            const bool overlays = input.camera && overlaysDrawn();
            if (input.camera)
            {
                // The HUD's vertices read the scene tables: wait before the vertex stage then.
                [encoder waitForFence:mSceneFence beforeStages:overlays ? MTLRenderStageVertex : MTLRenderStageFragment];
                [encoder setRenderPipelineState:mCompositePipeline];
                [encoder setFragmentTexture:mSceneColorTarget atIndex:9];
                [encoder setFragmentTexture:mBloomTarget atIndex:19];
                // The composite reads the world view's offset from push.list, and the view
                // for exposure and tone mapping.
                ScenePush offset = mScenePush;
                offset.list = setWorldViewport(encoder);
                offset.phase = compositePhase(input.tone, mAntialias.runs);
                [encoder setFragmentBytes:&offset length:sizeof(offset) atIndex:PUSH_CONSTANT_BUFFER];
                [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                if (mOverlay.sceneMask)
                {
                    drawSceneOutline(encoder);
                }
            }
            if (input.testTriangle)
            {
                [encoder setViewport:MTLViewport{ 0.0, 0.0, double(width), double(height), 0.0, 1.0 }];
                [encoder setScissorRect:MTLScissorRect{ 0, 0, width, height }];
                [encoder setRenderPipelineState:mPipeline];
                [encoder setFragmentBytes:&input.seconds length:sizeof(input.seconds) atIndex:PUSH_CONSTANT_BUFFER];
                [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            }
            // As Vulkan's recordOverlays(): the UI's world part against the scene depth, the
            // depth farthest again, the HUD and its outlines, then the rest of the UI.
            const bool uiDrawn = input.ui && !input.ui->vertices().empty();
            const uint32_t uiDraws = uiDrawn ? uint32_t(input.ui->draws().size()) : 0;
            const uint32_t uiHud = input.camera ? std::min(uiDrawn ? input.ui->hudDraw() : 0u, uiDraws) : 0;
            if (uiDrawn)
            {
                const float size[2] = { float(mSceneWidth), float(mSceneHeight) };
                const float offset[2] = { float(mWorldViewX), float(mWorldViewY) };
                uiWorldToWindow(input.camera ? input.camera->viewProjection : nullptr, *input.ui, size, offset, mUIWorldToWindow);
            }
            if (uiHud != 0)
            {
                if (input.ui->worldDepthTested())
                {
                    writeUIDepth(encoder, 0, width, height);
                }
                drawUI(encoder, slot, *input.ui, width, height, 0, uiHud);
                // The HUD starts from a cleared depth, as LLDrawPoolHUD clears it.
                writeUIDepth(encoder, 1, width, height);
            }
            if (input.camera && mOverlay.hudDrawn != 0)
            {
                drawHud(encoder, slot);
            }
            if (uiDraws > uiHud)
            {
                drawUI(encoder, slot, *input.ui, width, height, uiHud, uiDraws);
            }
            if (overlays)
            {
                // The HUD's texture feedback lands outside the frame graph: the next frame's
                // readback waits for it.
                [encoder updateFence:mSceneFence afterStages:MTLRenderStageFragment];
            }
            [encoder endEncoding];

            // FrameCapture: the finished image into a shared buffer. The layer's drawables are
            // write-only until asked; the first request turns them readable and the next frame
            // is the one read.
            bool captured = false;
            bool bgra = false;
            if (input.capture)
            {
                input.capture->done = false;
                const MTLPixelFormat format = drawable.texture.pixelFormat;
                bgra = format == MTLPixelFormatBGRA8Unorm || format == MTLPixelFormatBGRA8Unorm_sRGB;
                const bool eightBit = bgra || format == MTLPixelFormatRGBA8Unorm || format == MTLPixelFormatRGBA8Unorm_sRGB;
                if (mLayer.framebufferOnly)
                {
                    mLayer.framebufferOnly = NO;
                }
                else if (eightBit)
                {
                    const NSUInteger w = drawable.texture.width;
                    const NSUInteger h = drawable.texture.height;
                    if (!mCaptureBuffer || mCaptureBuffer.length < w * h * 4)
                    {
                        mCaptureBuffer = [mDevice newBufferWithLength:w * h * 4 options:MTLResourceStorageModeShared];
                    }
                    id<MTLBlitCommandEncoder> blit = [commands blitCommandEncoder];
                    [blit copyFromTexture:drawable.texture sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                               sourceSize:MTLSizeMake(w, h, 1) toBuffer:mCaptureBuffer destinationOffset:0
                    destinationBytesPerRow:w * 4 destinationBytesPerImage:w * h * 4];
                    [blit endEncoding];
                    input.capture->width = uint32_t(w);
                    input.capture->height = uint32_t(h);
                    captured = true;
                }
            }
            [commands presentDrawable:drawable];
            mFramePresented = true;

            dispatch_semaphore_t frameSlots = mFrameSlots;
            // The frame's GPU time, start to end of the command buffer: what avatar detail answers
            // to (pass counters overlap across encoders, this does not).
            std::atomic<float>* gpuMilliseconds = &mFrameGpuMilliseconds;
            [commands addCompletedHandler:^(id<MTLCommandBuffer> done) {
                gpuMilliseconds->store(float((done.GPUEndTime - done.GPUStartTime) * 1000.0));
                dispatch_semaphore_signal(frameSlots);
            }];
            [commands commit];
            ++mFrame;
            if (captured)
            {
                [commands waitUntilCompleted];
                FrameCapture& capture = *input.capture;
                capture.rgba.resize(size_t(capture.width) * capture.height * 4);
                const uint8_t* source = static_cast<const uint8_t*>(mCaptureBuffer.contents);
                for (size_t i = 0; i < capture.rgba.size(); i += 4)
                {
                    capture.rgba[i + 0] = source[i + (bgra ? 2 : 0)];
                    capture.rgba[i + 1] = source[i + 1];
                    capture.rgba[i + 2] = source[i + (bgra ? 0 : 2)];
                    capture.rgba[i + 3] = 255;
                }
                capture.linearWidth = mLinearWidth;
                capture.linearHeight = mLinearHeight;
                capture.linearRgba.clear();
                if (capture.linear && mLinearWidth != 0)
                {
                    const uint16_t* linear = static_cast<const uint16_t*>(mLinearReadback.contents);
                    capture.linearRgba.assign(linear, linear + size_t(mLinearWidth) * mLinearHeight * 4);
                }
                capture.done = true;
            }
        }
        return true;
    }

private:
    // The four samplers every texture is read through. The linear ones filter anisotropically
    // up to `anisotropy` (RenderAnisotropicLevel; 1 for none), as OpenGL's textures.
    void createSamplers(float anisotropy)
    {
        for (uint32_t i = 0; i < uint32_t(UISampler::Count); ++i)
        {
            const UISampler kind = UISampler(i);
            const bool nearest = kind == UISampler::NearestClamp || kind == UISampler::NearestWrap;
            const bool wrap = kind == UISampler::LinearWrap || kind == UISampler::NearestWrap;
            MTLSamplerDescriptor* sampler = [MTLSamplerDescriptor new];
            sampler.magFilter = nearest ? MTLSamplerMinMagFilterNearest : MTLSamplerMinMagFilterLinear;
            sampler.minFilter = sampler.magFilter;
            sampler.mipFilter = nearest ? MTLSamplerMipFilterNearest : MTLSamplerMipFilterLinear;
            sampler.sAddressMode = wrap ? MTLSamplerAddressModeRepeat : MTLSamplerAddressModeClampToEdge;
            sampler.tAddressMode = sampler.sAddressMode;
            sampler.maxAnisotropy = nearest ? 1 : NSUInteger(anisotropy);
            sampler.supportArgumentBuffers = YES;
            mSamplers[i] = [mDevice newSamplerStateWithDescriptor:sampler];
        }
        mAnisotropy = anisotropy;
    }

    // RenderAnisotropicLevel for the frame about to be recorded into argument buffer `copy`,
    // whose previous frame has finished: a new level reaches each copy on its own turn.
    void useAnisotropy(uint32_t copy, float anisotropy)
    {
        const float level = std::floor(std::clamp(anisotropy, 1.f, 16.f)); // Metal's range
        if (mCopyAnisotropy[copy] == level)
        {
            return;
        }
        if (mAnisotropy != level)
        {
            createSamplers(level);
        }
        [mArgumentEncoder setArgumentBuffer:mArguments[copy] offset:0];
        for (uint32_t i = 0; i < uint32_t(UISampler::Count); ++i)
        {
            [mArgumentEncoder setSamplerState:mSamplers[i] atIndex:MAX_TEXTURES + i];
            mCopySamplers[copy][i] = mSamplers[i];
        }
        mCopyAnisotropy[copy] = level;
    }

    bool createUI(const std::string& shaderDir, std::string& error)
    {
        mFrameSlots = dispatch_semaphore_create(FRAMES_IN_FLIGHT);
        mUIVertexFunction = loadFunction(shaderDir, "asrUIV", error);
        mUIFragmentFunction = loadFunction(shaderDir, "asrUIF", error);
        if (!mUIVertexFunction || !mUIFragmentFunction)
        {
            return false;
        }

        // The texture array lives in a buffer: the shader reads a slot from it, so
        // drawing with another texture changes no state. Each frame in flight has its own,
        // see TextureSlotCopies.
        mArgumentEncoder = [mUIFragmentFunction newArgumentEncoderWithBufferIndex:0];
        for (uint32_t i = 0; i < FRAMES_IN_FLIGHT; ++i)
        {
            mArguments[i] = [mDevice newBufferWithLength:mArgumentEncoder.encodedLength options:MTLResourceStorageModeShared];
            if (!mArguments[i])
            {
                error = "cannot create the texture arrays";
                return false;
            }
        }

        createSamplers(1.f);
        for (uint32_t copy = 0; copy < FRAMES_IN_FLIGHT; ++copy)
        {
            mCopyAnisotropy[copy] = 0.f; // written by the first useAnisotropy()
            useAnisotropy(copy, 1.f);
        }

        if (@available(macOS 15.0, *))
        {
            MTLResidencySetDescriptor* descriptor = [MTLResidencySetDescriptor new];
            descriptor.label = @"asrenderer textures";
            NSError* failure = nil;
            id<MTLResidencySet> residency = [mDevice newResidencySetWithDescriptor:descriptor error:&failure];
            if (!residency)
            {
                error = std::string("residency set: ") + failure.localizedDescription.UTF8String;
                return false;
            }
            [mQueue addResidencySet:residency];
            mResidency = residency;
        }
        return true;
    }

    // --- Scene ----------------------------------------------------------------

    // Shaders reach these by address, so they must be resident, and Metal cannot see
    // which ones a pass touches. That is why the passes are ordered by mSceneFence.
    // A required buffer is counted even past the budget: scene tables and lists must grow with
    // what is already in the scene, or the renderer stops. The geometry that fills them waits for
    // room instead (createSceneChunk()), and textureLimit() falls so textures give memory back.
    id<MTLBuffer> createSceneBuffer(uint64_t bytes, MemoryCategory category, const char* what, bool required = false)
    {
        if (required && !mMemoryBudget.reserve(category, bytes))
        {
            mMemoryBudget.reserveAnyway(category, bytes);
        }
        else if (!required && !mMemoryBudget.reserve(category, bytes))
        {
            mError = mMemoryBudget.refusal(what, category, bytes);
            return nil;
        }
        id<MTLBuffer> buffer = [mDevice newBufferWithLength:bytes options:MTLResourceStorageModeShared];
        if (!buffer)
        {
            mMemoryBudget.release(category, bytes);
            mError = std::string("cannot create ") + what;
            return nil;
        }
        if (@available(macOS 15.0, *))
        {
            [(id<MTLResidencySet>)mResidency addAllocation:buffer];
            [(id<MTLResidencySet>)mResidency commit];
        }
        // Temporary: a GPU fault report gives the address read, and this says whose it was.
        fprintf(stderr, "asrenderer: frame %llu, %s at 0x%llx to 0x%llx\n", (unsigned long long)mFrame, what,
                (unsigned long long)addressOf(buffer), (unsigned long long)(addressOf(buffer) + bytes));
        return buffer;
    }

    void releaseSceneBuffer(id<MTLBuffer> buffer, MemoryCategory category)
    {
        fprintf(stderr, "asrenderer: frame %llu, released 0x%llx to 0x%llx\n", (unsigned long long)mFrame,
                (unsigned long long)addressOf(buffer), (unsigned long long)(addressOf(buffer) + buffer.length));
        if (@available(macOS 15.0, *))
        {
            [(id<MTLResidencySet>)mResidency removeAllocation:buffer];
            [(id<MTLResidencySet>)mResidency commit];
        }
        mMemoryBudget.release(category, buffer.length);
    }

    static uint64_t addressOf(id<MTLBuffer> buffer)
    {
        if (@available(macOS 15.0, *))
        {
            return buffer.gpuAddress;
        }
        return 0; // never reached: the probe refuses older systems
    }

    uint64_t createSceneChunk(uint32_t index) override
    {
        id<MTLBuffer> chunk = createSceneBuffer(SCENE_CHUNK_BYTES, MemoryCategory::Geometry, "scene geometry chunk");
        if (!chunk)
        {
            return 0;
        }
        if (mSceneChunks.size() <= index) mSceneChunks.resize(size_t(index) + 1);
        mSceneChunks[index] = chunk;
        return addressOf(chunk);
    }

    void releaseSceneChunk(uint32_t index) override
    {
        // SceneStore already waited for every in-flight reference to retire.
        releaseSceneBuffer(mSceneChunks[index], MemoryCategory::Geometry);
        mSceneChunks[index] = nil;
    }

    // The one a thread of mPreparer made, or a new one.
    id<MTLComputePipelineState> createComputePipeline(const std::string& shaderDir, const char* name, std::string& error)
    {
        id<MTLComputePipelineState> pipeline = nil;
        const auto make = [this, &shaderDir](const char* shader, std::string& failure) { return makeComputePipeline(shaderDir, shader, failure); };
        return mPreparer.take(name, make, pipeline, error) ? pipeline : makeComputePipeline(shaderDir, name, error);
    }

    // Called from several threads at once.
    id<MTLComputePipelineState> makeComputePipeline(const std::string& shaderDir, const char* name, std::string& error)
    {
        @autoreleasepool // a plain thread has none
        {
            id<MTLFunction> function = loadFunction(shaderDir, name, error);
            if (!function)
            {
                return nil;
            }
            NSError* failure = nil;
            id<MTLComputePipelineState> pipeline = [mDevice newComputePipelineStateWithFunction:function error:&failure];
            if (!pipeline)
            {
                error = std::string(name) + ": " + failure.localizedDescription.UTF8String;
            }
            return pipeline;
        }
    }

    id<MTLRenderPipelineState> createVisibilityPipeline(id<MTLFunction> vertex, id<MTLFunction> fragment, std::string& error)
    {
        MTLRenderPipelineDescriptor* descriptor = [MTLRenderPipelineDescriptor new];
        descriptor.vertexFunction = vertex;
        descriptor.fragmentFunction = fragment;
        descriptor.colorAttachments[0].pixelFormat = MTLPixelFormatR32Uint;
        descriptor.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        NSError* failure = nil;
        id<MTLRenderPipelineState> pipeline = [mDevice newRenderPipelineStateWithDescriptor:descriptor error:&failure];
        if (!pipeline)
        {
            error = std::string("visibility pipeline: ") + failure.localizedDescription.UTF8String;
        }
        return pipeline;
    }

    // Depth only; the casters' slope bias is set on the encoder (passShadowDraw()).
    id<MTLRenderPipelineState> createShadowPipeline(id<MTLFunction> vertex, id<MTLFunction> fragment, std::string& error)
    {
        MTLRenderPipelineDescriptor* descriptor = [MTLRenderPipelineDescriptor new];
        descriptor.vertexFunction = vertex;
        descriptor.fragmentFunction = fragment; // nil: depth only
        descriptor.depthAttachmentPixelFormat = MTLPixelFormatDepth16Unorm;
        descriptor.inputPrimitiveTopology = MTLPrimitiveTopologyClassTriangle; // the vertex picks the layer
        NSError* failure = nil;
        id<MTLRenderPipelineState> pipeline = [mDevice newRenderPipelineStateWithDescriptor:descriptor error:&failure];
        if (!pipeline)
        {
            error = std::string("shadow pipeline: ") + failure.localizedDescription.UTF8String;
        }
        return pipeline;
    }

    // A visibility or shadow draw through a mesh shader (asrSceneVisibilityMesh.glsl): a colour
    // format of Invalid means none, a nil fragment depth only.
    id<MTLRenderPipelineState> createMeshPipeline(id<MTLFunction> mesh, id<MTLFunction> fragment, MTLPixelFormat color, MTLPixelFormat depth, std::string& error)
    {
        MTLMeshRenderPipelineDescriptor* descriptor = [MTLMeshRenderPipelineDescriptor new];
        descriptor.meshFunction = mesh;
        descriptor.fragmentFunction = fragment;
        descriptor.maxTotalThreadsPerMeshThreadgroup = 64; // a thread per cluster vertex and triangle
        descriptor.colorAttachments[0].pixelFormat = color;
        descriptor.depthAttachmentPixelFormat = depth;
        NSError* failure = nil;
        id<MTLRenderPipelineState> pipeline = [mDevice newRenderPipelineStateWithMeshDescriptor:descriptor options:MTLPipelineOptionNone reflection:nil error:&failure];
        if (!pipeline)
        {
            error = std::string("mesh pipeline: ") + failure.localizedDescription.UTF8String;
        }
        else if (pipeline.maxTotalThreadsPerMeshThreadgroup < 64)
        {
            error = "mesh pipeline: " + std::to_string(pipeline.maxTotalThreadsPerMeshThreadgroup) + " threads per threadgroup, 64 needed";
            pipeline = nil;
        }
        return pipeline;
    }

    // Sun and moon shadows (see asrscene.h): the views the fit pass writes, kept between
    // frames, the dirty spheres per slot, and the pipelines. The maps: ensureSunShadow().
    bool createShadows(const std::string& shaderDir, std::string& error)
    {
        mShadowFitPipeline = createComputePipeline(shaderDir, "asrShadowFitC", error);
        mShadowReceiversPipeline = createComputePipeline(shaderDir, "asrShadowReceiversC", error);
        mShadowDemandPipeline = mShadowReceiversPipeline ? createComputePipeline(shaderDir, "asrShadowDemandC", error) : nil;
        mContactSetupPipeline = mShadowDemandPipeline ? createComputePipeline(shaderDir, "asrContactSetupC", error) : nil;
        mContactShadowsPipeline = mContactSetupPipeline ? createComputePipeline(shaderDir, "asrContactShadowsC", error) : nil;
        if (!mContactShadowsPipeline)
        {
            return false;
        }
        id<MTLFunction> vertex = loadFunction(shaderDir, "asrShadowV", error);
        id<MTLFunction> maskedVertex = loadFunction(shaderDir, "asrShadowMaskedV", error);
        id<MTLFunction> maskedFragment = loadFunction(shaderDir, "asrShadowMaskedF", error);
        id<MTLFunction> shiftVertex = loadFunction(shaderDir, "asrShadowShiftV", error);
        id<MTLFunction> shiftFragment = loadFunction(shaderDir, "asrShadowShiftF", error);
        if (!mShadowFitPipeline || !vertex || !maskedVertex || !maskedFragment || !shiftVertex || !shiftFragment)
        {
            return false;
        }
        if (mMeshShaders)
        {
            id<MTLFunction> mesh = loadFunction(shaderDir, "asrShadowM", error);
            id<MTLFunction> maskedMesh = mesh ? loadFunction(shaderDir, "asrShadowMaskedM", error) : nil;
            if (!maskedMesh)
            {
                return false;
            }
            mShadowPipeline = createMeshPipeline(mesh, nil, MTLPixelFormatInvalid, MTLPixelFormatDepth16Unorm, error);
            mShadowMaskedPipeline = createMeshPipeline(maskedMesh, maskedFragment, MTLPixelFormatInvalid, MTLPixelFormatDepth16Unorm, error);
        }
        else
        {
            mShadowPipeline = createShadowPipeline(vertex, nil, error);
            mShadowMaskedPipeline = createShadowPipeline(maskedVertex, maskedFragment, error);
        }
        mShadowShiftPipeline = createShadowPipeline(shiftVertex, shiftFragment, error);
        MTLDepthStencilDescriptor* depth = [MTLDepthStencilDescriptor new];
        depth.depthCompareFunction = MTLCompareFunctionGreater; // depth 1 lies towards the light
        depth.depthWriteEnabled = YES;
        mShadowDepthState = [mDevice newDepthStencilStateWithDescriptor:depth];
        depth.depthCompareFunction = MTLCompareFunctionAlways;
        mShadowShiftDepthState = [mDevice newDepthStencilStateWithDescriptor:depth];
        mShadowViews = createSceneBuffer(sizeof(GpuShadowViews), MemoryCategory::Shadows, "shadow views", true);
        mContactShadows = createSceneBuffer(CONTACT_SHADOWS_BYTES, MemoryCategory::Shadows, "contact shadows", true);
        for (id<MTLBuffer> __strong& spheres : mShadowDirty)
        {
            spheres = createSceneBuffer(SHADOW_MAX_DIRTY * 16, MemoryCategory::Staging, "shadow dirty spheres", true);
            if (!spheres)
            {
                error = "cannot create the shadow dirty spheres";
                return false;
            }
        }
        if (!mShadowPipeline || !mShadowMaskedPipeline || !mShadowShiftPipeline)
        {
            return false; // the pipeline said why
        }
        // Every frame records all of these, the contact buffer too (asrContactSetupC writes its
        // header before it looks at the light).
        if (!mShadowDepthState || !mShadowShiftDepthState)
        {
            error = "cannot create the shadow depth states";
            return false;
        }
        if (!mShadowViews || !mContactShadows)
        {
            error = !mShadowViews ? "cannot create the shadow views" : "cannot create the contact shadow buffer";
            return false;
        }
        return true;
    }

    // Reflection probes: fixed sizes, made once. Counted as Probes.
    bool createProbes(const std::string& shaderDir, std::string& error)
    {
        static const MTLPixelFormat formats[PROBE_PLANES + 1] = { MTLPixelFormatRGBA8Unorm, MTLPixelFormatRGBA8Unorm, MTLPixelFormatR32Float,
                                                                  MTLPixelFormatDepth32Float };
        mProbeCullPipeline = createComputePipeline(shaderDir, "asrProbeCullC", error);
        mProbeLightPipeline = mProbeCullPipeline ? createComputePipeline(shaderDir, "asrProbeLightC", error) : nil;
        id<MTLFunction> vertex = mProbeLightPipeline ? loadFunction(shaderDir, "asrProbeV", error) : nil;
        id<MTLFunction> fragment = vertex ? loadFunction(shaderDir, "asrProbeF", error) : nil;
        if (!fragment)
        {
            return false;
        }
        MTLRenderPipelineDescriptor* pipeline = [MTLRenderPipelineDescriptor new];
        pipeline.vertexFunction = vertex;
        pipeline.fragmentFunction = fragment;
        for (uint32_t i = 0; i < PROBE_PLANES; ++i)
        {
            pipeline.colorAttachments[i].pixelFormat = formats[i];
        }
        pipeline.depthAttachmentPixelFormat = formats[PROBE_PLANES];
        pipeline.inputPrimitiveTopology = MTLPrimitiveTopologyClassTriangle; // the vertex picks the layer
        NSError* failure = nil;
        mProbePipeline = [mDevice newRenderPipelineStateWithDescriptor:pipeline error:&failure];
        for (uint32_t i = 0; i < PROBE_PLANES; ++i)
        {
            pipeline.colorAttachments[i].pixelFormat = MTLPixelFormatInvalid; // the shadow maps: depth alone, cut out by the discard
        }
        mProbeShadowPipeline = mProbePipeline ? [mDevice newRenderPipelineStateWithDescriptor:pipeline error:&failure] : nil;
        if (!mProbeShadowPipeline)
        {
            error = std::string("probe pipeline: ") + failure.localizedDescription.UTF8String;
            return false;
        }
        mProbeWork = createSceneBuffer(PROBE_WORK_BYTES, MemoryCategory::Probes, "probes", true);
        bool made = mProbeWork != nil;
        for (id<MTLBuffer> __strong& view : mProbeViews)
        {
            view = createSceneBuffer(sizeof(GpuProbes), MemoryCategory::Staging, "probe view", true);
            made = made && view;
        }
        for (id<MTLBuffer> __strong& lights : mLightViews)
        {
            lights = createSceneBuffer(sizeof(GpuLights), MemoryCategory::Staging, "light view", true);
            made = made && lights;
        }
        MTLTextureDescriptor* atlas = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float
                                                                                         width:PROBE_ATLAS_WIDTH height:PROBE_ATLAS_HEIGHT mipmapped:NO];
        atlas.storageMode = MTLStorageModePrivate;
        atlas.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        mProbeAtlas = [mDevice newTextureWithDescriptor:atlas];
        mMemoryBudget.reserveAnyway(MemoryCategory::Probes, uint64_t(PROBE_ATLAS_WIDTH) * PROBE_ATLAS_HEIGHT * 8 +
                                                            uint64_t(PROBE_FACE) * PROBE_FACE * 6 * 4 * (PROBE_PLANES + 1));
        for (uint32_t i = 0; i <= PROBE_PLANES; ++i)
        {
            MTLTextureDescriptor* target = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:formats[i] width:PROBE_FACE height:PROBE_FACE mipmapped:NO];
            target.textureType = MTLTextureType2DArray;
            target.arrayLength = 6;
            target.storageMode = MTLStorageModePrivate;
            target.usage = MTLTextureUsageRenderTarget;
            mProbeTargets[i] = [mDevice newTextureWithDescriptor:target];
            made = made && mProbeTargets[i];
        }
        MTLTextureDescriptor* shadows = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float
                                                                                           width:PROBE_SHADOW_SIZE height:PROBE_SHADOW_SIZE mipmapped:NO];
        shadows.textureType = MTLTextureType2DArray;
        shadows.arrayLength = PROBE_SHADOW_MAPS;
        shadows.storageMode = MTLStorageModePrivate;
        shadows.usage = MTLTextureUsageRenderTarget;
        mProbeShadows = [mDevice newTextureWithDescriptor:shadows];
        mMemoryBudget.reserveAnyway(MemoryCategory::Probes, PROBE_SHADOW_MAPS * PROBE_SHADOW_BYTES);
        if (!made || !mProbeAtlas || !mProbeShadows)
        {
            error = "cannot create the reflection probes";
            return false;
        }
        return true;
    }

    // One probe captured when one is due, then it and a few others lit (asrprobes.h).
    // Only the lighting is timed: the capture's encoders would take its samples.
    bool passProbes()
    {
        // Lists what the capture (phase 0) or the shadow maps (PROBE_CULL_SHADOWS) draw.
        const auto cullFor = [this](uint32_t phase)
        {
            id<MTLBlitCommandEncoder> clear = [mRecordCommands blitCommandEncoder];
            [clear waitForFence:mSceneFence];
            [clear fillBuffer:mProbeWork range:NSMakeRange(0, PROBE_HARMONICS) value:0];
            [clear updateFence:mSceneFence];
            [clear endEncoding];

            mScenePush.phase = phase;
            id<MTLComputeCommandEncoder> cull = [mRecordCommands computeCommandEncoder];
            [cull waitForFence:mSceneFence];
            [cull setComputePipelineState:mProbeCullPipeline];
            [cull setBytes:&mScenePush length:sizeof(mScenePush) atIndex:PUSH_CONSTANT_BUFFER];
            [cull dispatchThreadgroups:MTLSizeMake((mSceneInstanceEnd + 63) / 64, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
            [cull updateFence:mSceneFence];
            [cull endEncoding];
        };
        if (mProbeFrame.capture != PROBE_NONE)
        {
            cullFor(0);
            MTLRenderPassDescriptor* pass = [MTLRenderPassDescriptor renderPassDescriptor];
            for (uint32_t i = 0; i < PROBE_PLANES; ++i)
            {
                pass.colorAttachments[i].texture = mProbeTargets[i];
                pass.colorAttachments[i].loadAction = MTLLoadActionClear; // to 0: nothing there
                pass.colorAttachments[i].clearColor = MTLClearColorMake(0, 0, 0, 0);
                pass.colorAttachments[i].storeAction = MTLStoreActionStore;
            }
            pass.depthAttachment.texture = mProbeTargets[PROBE_PLANES];
            pass.depthAttachment.loadAction = MTLLoadActionClear;
            pass.depthAttachment.clearDepth = 0.0;
            pass.depthAttachment.storeAction = MTLStoreActionDontCare;
            pass.renderTargetArrayLength = 6;
            id<MTLRenderCommandEncoder> draw = [mRecordCommands renderCommandEncoderWithDescriptor:pass];
            draw.label = @"probe capture";
            [draw waitForFence:mSceneFence beforeStages:MTLRenderStageVertex];
            [draw setRenderPipelineState:mProbePipeline];
            [draw setDepthStencilState:mShadowDepthState]; // greater passes and writes: reversed depth's test too
            [draw setCullMode:MTLCullModeNone];
            [draw setFragmentBuffer:mArguments[mRecordSlot] offset:0 atIndex:0];
            [draw setVertexBytes:&mScenePush length:sizeof(mScenePush) atIndex:PUSH_CONSTANT_BUFFER];
            [draw setFragmentBytes:&mScenePush length:sizeof(mScenePush) atIndex:PUSH_CONSTANT_BUFFER];
            [draw drawPrimitives:MTLPrimitiveTypeTriangle indirectBuffer:mProbeWork indirectBufferOffset:0];
            [draw updateFence:mSceneFence afterStages:MTLRenderStageFragment];
            [draw endEncoding];

            id<MTLBlitCommandEncoder> copy = [mRecordCommands blitCommandEncoder];
            [copy waitForFence:mSceneFence];
            for (uint32_t i = 0; i < PROBE_PLANES; ++i)
            {
                for (uint32_t face = 0; face < 6; ++face)
                {
                    [copy copyFromTexture:mProbeTargets[i] sourceSlice:face sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                               sourceSize:MTLSizeMake(PROBE_FACE, PROBE_FACE, 1) toBuffer:mProbeWork
                        destinationOffset:probePlaneOffset(mProbeFrame.capture, i) + face * (PROBE_PLANE_BYTES / 6)
                   destinationBytesPerRow:PROBE_FACE * 4 destinationBytesPerImage:PROBE_PLANE_BYTES / 6];
                }
            }
            [copy updateFence:mSceneFence];
            [copy endEncoding];
        }
        if (mProbeFrame.shadow != PROBE_NONE)
        {
            cullFor(PROBE_CULL_SHADOWS);
            MTLRenderPassDescriptor* pass = [MTLRenderPassDescriptor renderPassDescriptor];
            pass.depthAttachment.texture = mProbeShadows;
            pass.depthAttachment.loadAction = MTLLoadActionClear;
            pass.depthAttachment.clearDepth = 0.0; // the farthest from the light
            pass.depthAttachment.storeAction = MTLStoreActionStore;
            pass.renderTargetArrayLength = PROBE_SHADOW_MAPS;
            id<MTLRenderCommandEncoder> draw = [mRecordCommands renderCommandEncoderWithDescriptor:pass];
            draw.label = @"probe shadows";
            [draw waitForFence:mSceneFence beforeStages:MTLRenderStageVertex];
            [draw setRenderPipelineState:mProbeShadowPipeline];
            [draw setDepthStencilState:mShadowDepthState];
            [draw setCullMode:MTLCullModeNone];
            [draw setFragmentBuffer:mArguments[mRecordSlot] offset:0 atIndex:0];
            [draw setVertexBytes:&mScenePush length:sizeof(mScenePush) atIndex:PUSH_CONSTANT_BUFFER];
            [draw setFragmentBytes:&mScenePush length:sizeof(mScenePush) atIndex:PUSH_CONSTANT_BUFFER];
            [draw drawPrimitives:MTLPrimitiveTypeTriangle indirectBuffer:mProbeWork indirectBufferOffset:0];
            [draw updateFence:mSceneFence afterStages:MTLRenderStageFragment];
            [draw endEncoding];

            id<MTLBlitCommandEncoder> copy = [mRecordCommands blitCommandEncoder];
            [copy waitForFence:mSceneFence];
            for (uint32_t map = 0; map < PROBE_SHADOW_MAPS; ++map)
            {
                [copy copyFromTexture:mProbeShadows sourceSlice:map sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                           sourceSize:MTLSizeMake(PROBE_SHADOW_SIZE, PROBE_SHADOW_SIZE, 1) toBuffer:mProbeWork
                    destinationOffset:PROBE_SHADOWS + map * PROBE_SHADOW_BYTES
               destinationBytesPerRow:PROBE_SHADOW_SIZE * 4 destinationBytesPerImage:PROBE_SHADOW_BYTES];
            }
            [copy updateFence:mSceneFence];
            [copy endEncoding];
        }
        id<MTLComputeCommandEncoder> light = beginCompute();
        [light setComputePipelineState:mProbeLightPipeline];
        [light setBuffer:mArguments[mRecordSlot] offset:0 atIndex:0];
        bindSkyTables(light);
        [light setTexture:mProbeAtlas atIndex:23];
        if (mProbeFrame.shadow != PROBE_NONE)
        {
            mScenePush.list = mProbeFrame.shadow;
            mScenePush.phase = PROBE_LEVELS + 2;
            [light setBytes:&mScenePush length:sizeof(mScenePush) atIndex:PUSH_CONSTANT_BUFFER];
            [light dispatchThreadgroups:MTLSizeMake(PROBE_FACE / 8, PROBE_FACE / 8 * 6, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
            [light memoryBarrierWithScope:MTLBarrierScopeBuffers];
        }
        if (mProbeFrame.capture != PROBE_NONE)
        {
            // The capture's blurred distances, which nothing else in this pass reads.
            mScenePush.list = mProbeFrame.capture;
            mScenePush.phase = PROBE_LEVELS + 1;
            [light setBytes:&mScenePush length:sizeof(mScenePush) atIndex:PUSH_CONSTANT_BUFFER];
            [light dispatchThreadgroups:MTLSizeMake(PROBE_DEPTH / 8, PROBE_DEPTH / 8, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        }
        for (uint32_t level = 0; level <= PROBE_LEVELS; ++level)
        {
            if (level > 0)
            {
                [light memoryBarrierWithScope:MTLBarrierScopeTextures];
            }
            const uint32_t groups = level == PROBE_LEVELS ? 1 : std::max(PROBE_LEVEL0 >> level, 8u) / 8;
            for (uint32_t i = 0; i < mProbeFrame.lightCount; ++i)
            {
                mScenePush.list = mProbeFrame.lights[i];
                mScenePush.phase = level;
                [light setBytes:&mScenePush length:sizeof(mScenePush) atIndex:PUSH_CONSTANT_BUFFER];
                [light dispatchThreadgroups:MTLSizeMake(groups, groups, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
            }
        }
        [light updateFence:mSceneFence];
        [light endEncoding];
        return true;
    }

    // The working map and the static cache, mWantedShadowSize across; remade when that
    // changes, and then nothing is cached: the fit redraws every cascade (mShadowReset).
    bool ensureSunShadow()
    {
        if (mShadowSize == mWantedShadowSize && mSunShadow)
        {
            return true;
        }
        // Depth (2 bytes), working and cached.
        const auto shadowBytes = [](uint32_t size) { return uint64_t(size) * size * SHADOW_LAYERS * 2 * 2; };
        if (mSunShadow)
        {
            mMemoryBudget.release(MemoryCategory::Shadows, shadowBytes(mShadowSize));
        }
        mShadowSize = mWantedShadowSize;
        mMemoryBudget.reserveAnyway(MemoryCategory::Shadows, shadowBytes(mShadowSize));
        MTLTextureDescriptor* descriptor = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth16Unorm
                                                                                              width:mShadowSize height:mShadowSize mipmapped:NO];
        descriptor.textureType = MTLTextureType2DArray;
        descriptor.arrayLength = SHADOW_LAYERS; // the cascades, then the local maps' layers
        descriptor.storageMode = MTLStorageModePrivate;
        descriptor.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        mSunShadow = [mDevice newTextureWithDescriptor:descriptor];
        descriptor.usage = MTLTextureUsageShaderRead;
        mShadowCache = [mDevice newTextureWithDescriptor:descriptor];
        mShadowReset = true;
        if (!mSunShadow || !mShadowCache)
        {
            mError = "cannot create the sun's shadow maps";
            return false;
        }
        return true;
    }

    bool createScene(const std::string& shaderDir, std::string& error)
    {
        // The longest drawing shaders, made here while the threads work on the rest.
        if (!createMacOITPipelines(shaderDir, error))
        {
            return false;
        }
        mWaterFroth = loadWaterFroth(mTextures, shaderDir);
        mAntialias.tables = loadAntialiasTables(mTextures, shaderDir);
        for (uint32_t i = 0; i < AntialiasProgramCount; ++i)
        {
            mAntialias.pipelines[i] = createComputePipeline(shaderDir, ANTIALIAS_SHADERS[i], error);
            if (!mAntialias.pipelines[i])
            {
                return false;
            }
        }
        mCullPipeline = createComputePipeline(shaderDir, "asrSceneCullC", error);
        mPyramidPipeline = createComputePipeline(shaderDir, "asrScenePyramidC", error);
        mClassifyPipeline = createComputePipeline(shaderDir, "asrSceneClassifyC", error);
        mLightTilesPipeline = createComputePipeline(shaderDir, "asrLightTilesC", error);
        mResolvePipelines[0] = createComputePipeline(shaderDir, "asrSceneResolveSkyC", error);
        mResolvePipelines[1] = createComputePipeline(shaderDir, "asrSceneResolveSurfaceC", error);
        mResolvePipelines[2] = createComputePipeline(shaderDir, "asrSceneResolveTerrainC", error);
        mSunShadowPipelines[0] = createComputePipeline(shaderDir, "asrSunShadowSurfaceC", error);
        mSunShadowPipelines[1] = createComputePipeline(shaderDir, "asrSunShadowTerrainC", error);
        mSunShadowBlurPipeline = createComputePipeline(shaderDir, "asrSunShadowBlurC", error);
        mAmbientOcclusionPipeline = createComputePipeline(shaderDir, "asrAmbientOcclusionC", error);
        mWakePipeline = createComputePipeline(shaderDir, "asrWaterWakeC", error);
        mImpactPipeline = mWakePipeline ? createComputePipeline(shaderDir, "asrWaterImpactC", error) : nil;
        mWaterPipeline = mImpactPipeline ? createComputePipeline(shaderDir, "asrWaterC", error) : nil;
        if (mWaterPipeline)
        {
            // The water exclusion faces into the refraction copy's alpha (asrWaterExclusionF.glsl).
            id<MTLFunction> vertex = loadFunction(shaderDir, "asrWaterExclusionV", error);
            id<MTLFunction> fragment = vertex ? loadFunction(shaderDir, "asrWaterExclusionF", error) : nil;
            MTLRenderPipelineDescriptor* descriptor = [MTLRenderPipelineDescriptor new];
            descriptor.vertexFunction = vertex;
            descriptor.fragmentFunction = fragment;
            descriptor.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA16Float;
            descriptor.colorAttachments[0].writeMask = MTLColorWriteMaskAlpha;
            NSError* failure = nil;
            mWaterExclusionPipeline = fragment ? [mDevice newRenderPipelineStateWithDescriptor:descriptor error:&failure] : nil;
            if (!mWaterExclusionPipeline && failure)
            {
                error = std::string("water exclusion pipeline: ") + failure.localizedDescription.UTF8String;
            }
            mWaterPipeline = mWaterExclusionPipeline ? mWaterPipeline : nil;
        }
        if (!mSunShadowPipelines[0] || !mSunShadowPipelines[1] || !mSunShadowBlurPipeline || !mAmbientOcclusionPipeline || !mWaterPipeline)
        {
            return false; // the pipeline said why
        }
        static_assert(RESOLVE_KINDS == 3, "a pipeline per kind");
        mBloomPipeline = createComputePipeline(shaderDir, "asrSceneBloomC", error);
        mSkinPipeline = createComputePipeline(shaderDir, "asrSceneSkinC", error);
        mTextureMipPipeline = createComputePipeline(shaderDir, "asrTextureMipC", error);
        mEncodeBC1Pipeline = createComputePipeline(shaderDir, "asrEncodeBC1C", error);
        mEncodeBC45Pipeline = createComputePipeline(shaderDir, "asrEncodeBC45C", error);
        mEncodeBC7Pipeline = createComputePipeline(shaderDir, "asrEncodeBC7C", error);
        mEncodeFence = [mDevice newFence];
        if (!mBloomPipeline || !mTextureMipPipeline || !mEncodeBC1Pipeline || !mEncodeBC45Pipeline || !mEncodeBC7Pipeline || !mEncodeFence)
        {
            return false;
        }
        id<MTLFunction> visibilityVertex = loadFunction(shaderDir, "asrSceneVisibilityV", error);
        id<MTLFunction> visibilityFragment = loadFunction(shaderDir, "asrSceneVisibilityF", error);
        id<MTLFunction> maskedVertex = loadFunction(shaderDir, "asrSceneMaskedV", error);
        id<MTLFunction> maskedFragment = loadFunction(shaderDir, "asrSceneMaskedF", error);
        id<MTLFunction> compositeVertex = loadFunction(shaderDir, "asrSceneCompositeV", error);
        id<MTLFunction> compositeFragment = loadFunction(shaderDir, "asrSceneCompositeF", error);
        if (!mCullPipeline || !mPyramidPipeline || !mClassifyPipeline || !mLightTilesPipeline || !mResolvePipelines[0] || !mResolvePipelines[1] || !mResolvePipelines[2] || !mSkinPipeline || !visibilityVertex || !visibilityFragment || !maskedVertex || !maskedFragment ||
            !compositeVertex || !compositeFragment)
        {
            return false;
        }

        if (mMeshShaders)
        {
            id<MTLFunction> mesh = loadFunction(shaderDir, "asrSceneVisibilityM", error);
            id<MTLFunction> meshFragment = mesh ? loadFunction(shaderDir, "asrSceneVisibilityMeshF", error) : nil;
            id<MTLFunction> maskedMesh = meshFragment ? loadFunction(shaderDir, "asrSceneMaskedM", error) : nil;
            id<MTLFunction> maskedMeshFragment = maskedMesh ? loadFunction(shaderDir, "asrSceneMaskedMeshF", error) : nil;
            mMeshArgumentsPipeline = maskedMeshFragment ? createComputePipeline(shaderDir, "asrMeshArgumentsC", error) : nil;
            if (!mMeshArgumentsPipeline)
            {
                return false;
            }
            mVisibilityPipeline = createMeshPipeline(mesh, meshFragment, MTLPixelFormatR32Uint, MTLPixelFormatDepth32Float, error);
            mMaskedPipeline = createMeshPipeline(maskedMesh, maskedMeshFragment, MTLPixelFormatR32Uint, MTLPixelFormatDepth32Float, error);
        }
        else
        {
            mVisibilityPipeline = createVisibilityPipeline(visibilityVertex, visibilityFragment, error);
            mMaskedPipeline = createVisibilityPipeline(maskedVertex, maskedFragment, error);
        }
        if (!mVisibilityPipeline || !mMaskedPipeline || !createSky(shaderDir, error) ||
            !createShadows(shaderDir, error) || !createProbes(shaderDir, error) || !createWaterSpectrum(error))
        {
            return false;
        }

        MTLRenderPipelineDescriptor* descriptor = [MTLRenderPipelineDescriptor new];
        descriptor.vertexFunction = compositeVertex;
        descriptor.fragmentFunction = compositeFragment;
        descriptor.colorAttachments[0].pixelFormat = mLayer.pixelFormat;
        descriptor.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float; // the window pass has the UI depth
        NSError* failure = nil;
        mCompositePipeline = [mDevice newRenderPipelineStateWithDescriptor:descriptor error:&failure];
        if (!mCompositePipeline)
        {
            error = std::string("composite pipeline: ") + failure.localizedDescription.UTF8String;
            return false;
        }
        // The scene depth into the UI depth for the UI's world part, or farthest after it.
        id<MTLFunction> depthCopy = loadFunction(shaderDir, "asrOverlayDepthF", error);
        if (!depthCopy)
        {
            return false;
        }
        descriptor.fragmentFunction = depthCopy;
        descriptor.colorAttachments[0].writeMask = MTLColorWriteMaskNone;
        mDepthCopyPipeline = [mDevice newRenderPipelineStateWithDescriptor:descriptor error:&failure];
        if (!mDepthCopyPipeline)
        {
            error = std::string("depth copy pipeline: ") + failure.localizedDescription.UTF8String;
            return false;
        }
        if (!createOverlayPipelines(shaderDir, compositeVertex, error))
        {
            return false;
        }

        MTLDepthStencilDescriptor* depth = [MTLDepthStencilDescriptor new];
        depth.depthCompareFunction = MTLCompareFunctionGreater; // reversed depth: nearer is larger
        depth.depthWriteEnabled = YES;
        mDepthState = [mDevice newDepthStencilStateWithDescriptor:depth];
        mSceneFence = [mDevice newFence];

        for (uint32_t i = 0; i < FRAMES_IN_FLIGHT; ++i)
        {
            mSceneViews[i] = createSceneBuffer(sizeof(GpuSceneView) + sizeof(GpuAtmosphere), MemoryCategory::Staging, "scene view");
            mSceneReadback[i] = createSceneBuffer(sizeof(GpuSceneCounts), MemoryCategory::Staging, "scene readback");
            mFeedbackReadback[i] = createSceneBuffer(FEEDBACK_BYTES, MemoryCategory::Staging, "texture feedback readback");
            if (!mSceneViews[i] || !mSceneReadback[i] || !mFeedbackReadback[i])
            {
                error = mError;
                return false;
            }
        }
        mSceneCounts = createSceneBuffer(sizeof(GpuSceneCounts), MemoryCategory::Geometry, "scene draw counts");
        mSceneCountsTemplate = createSceneBuffer(sizeof(GpuSceneCounts), MemoryCategory::Staging, "scene draw template");
        mTextureFeedback = createSceneBuffer(FEEDBACK_BYTES, MemoryCategory::Geometry, "texture feedback");
        if (!mSceneCounts || !mSceneCountsTemplate || !mTextureFeedback)
        {
            error = mError;
            return false;
        }
        *static_cast<GpuSceneCounts*>(mSceneCountsTemplate.contents) = sceneCountsTemplate();

        declareSceneGraph(mGraph);
        setPassBodies();
        createPassTimers();
        return true;
    }

    // Timestamps at the edges of encoders, which is what Apple GPUs can sample. A pass's
    // vertex and fragment work run apart on them, so a draw gets four samples.
    void createPassTimers()
    {
        if (![mDevice supportsCounterSampling:MTLCounterSamplingPointAtStageBoundary])
        {
            return;
        }
        for (id<MTLCounterSet> set in mDevice.counterSets)
        {
            if ([set.name isEqualToString:MTLCommonCounterSetTimestamp])
            {
                MTLCounterSampleBufferDescriptor* descriptor = [MTLCounterSampleBufferDescriptor new];
                descriptor.counterSet = set;
                descriptor.storageMode = MTLStorageModeShared;
                descriptor.sampleCount = SAMPLES_PER_PASS * MAX_TIMED_PASSES * FRAMES_IN_FLIGHT;
                mPassSamples = [mDevice newCounterSampleBufferWithDescriptor:descriptor error:nil];
            }
        }
        [mDevice sampleTimestamps:&mClockStartCpu gpuTimestamp:&mClockStartGpu];
    }

    NSUInteger passSample(uint32_t sample) const
    {
        return NSUInteger(mRecordSlot * MAX_TIMED_PASSES + mRecordPass) * SAMPLES_PER_PASS + sample;
    }

    // A render pass's timing samples, while the pass is one of the timed ones.
    void attachPassSamples(MTLRenderPassDescriptor* pass)
    {
        if (mPassSamples && mRecordPass < MAX_TIMED_PASSES)
        {
            mPassSampled[mRecordSlot][mRecordPass] = true;
            pass.sampleBufferAttachments[0].sampleBuffer = mPassSamples;
            pass.sampleBufferAttachments[0].startOfVertexSampleIndex = passSample(0);
            pass.sampleBufferAttachments[0].endOfVertexSampleIndex = passSample(2);
            pass.sampleBufferAttachments[0].startOfFragmentSampleIndex = passSample(3);
            pass.sampleBufferAttachments[0].endOfFragmentSampleIndex = passSample(1);
        }
    }

    // Water spans multiple encoders. Sample the first start and the last end.
    id<MTLComputeCommandEncoder> beginCompute(bool first = true, bool last = true)
    {
        MTLComputePassDescriptor* pass = [MTLComputePassDescriptor computePassDescriptor];
        if (mPassSamples && mRecordPass < MAX_TIMED_PASSES)
        {
            mPassSampled[mRecordSlot][mRecordPass] = true;
            pass.sampleBufferAttachments[0].sampleBuffer = mPassSamples;
            pass.sampleBufferAttachments[0].startOfEncoderSampleIndex = first ? passSample(0) : MTLCounterDontSample;
            pass.sampleBufferAttachments[0].endOfEncoderSampleIndex = last ? passSample(1) : MTLCounterDontSample;
        }
        id<MTLComputeCommandEncoder> encoder = [mRecordCommands computeCommandEncoderWithDescriptor:pass];
        encoder.label = passLabel();
        [encoder waitForFence:mSceneFence];
        return encoder;
    }

    id<MTLBlitCommandEncoder> beginBlit(bool first = true, bool last = true)
    {
        MTLBlitPassDescriptor* pass = [MTLBlitPassDescriptor blitPassDescriptor];
        if (mPassSamples && mRecordPass < MAX_TIMED_PASSES)
        {
            mPassSampled[mRecordSlot][mRecordPass] = true;
            pass.sampleBufferAttachments[0].sampleBuffer = mPassSamples;
            pass.sampleBufferAttachments[0].startOfEncoderSampleIndex = first ? passSample(0) : MTLCounterDontSample;
            pass.sampleBufferAttachments[0].endOfEncoderSampleIndex = last ? passSample(1) : MTLCounterDontSample;
        }
        id<MTLBlitCommandEncoder> encoder = [mRecordCommands blitCommandEncoderWithDescriptor:pass];
        encoder.label = passLabel();
        [encoder waitForFence:mSceneFence];
        return encoder;
    }

    // Command buffers that say which encoder an error happened in.
    id<MTLCommandBuffer> newCommandBuffer()
    {
        MTLCommandBufferDescriptor* descriptor = [MTLCommandBufferDescriptor new];
        descriptor.errorOptions = MTLCommandBufferErrorOptionEncoderExecutionStatus;
        return [mQueue commandBufferWithDescriptor:descriptor];
    }

    // The pass being recorded, so a GPU error says where it happened.
    NSString* passLabel() const
    {
        return [NSString stringWithUTF8String:mGraph.passName(mRecordPass)];
    }

    // Reports a command buffer that ended in error, with the encoder it failed in and what
    // shader validation found, when it is on. Errors go to stderr at once, as the render
    // thread has no log, and the first few are kept for the viewer's log. Without this an
    // error went unseen: macOS stops running a process's GPU work after repeated faults,
    // and every frame then 'finishes' at once with nothing drawn.
    void watchErrors(id<MTLCommandBuffer> commands, const char* what)
    {
        std::shared_ptr<GpuErrors> errors = mGpuErrors; // a handler can run after the device is gone
        const unsigned long long frame = mFrame;
        [commands addCompletedHandler:^(id<MTLCommandBuffer> done) {
            if (done.status != MTLCommandBufferStatusError)
            {
                return;
            }
            NSMutableString* text = [NSMutableString stringWithFormat:@"%s command buffer of frame %llu failed: %@", what, frame,
                                                                      done.error.localizedDescription];
            NSArray* encoders = done.error.userInfo[MTLCommandBufferEncoderInfoErrorKey];
            for (id<MTLCommandBufferEncoderInfo> info in encoders)
            {
                if (info.errorState == MTLCommandEncoderErrorStateFaulted || info.errorState == MTLCommandEncoderErrorStatePending)
                {
                    [text appendFormat:@"; encoder '%@' %s", info.label,
                                       info.errorState == MTLCommandEncoderErrorStateFaulted ? "faulted" : "did not finish"];
                }
            }
            for (id<MTLFunctionLog> log in done.logs)
            {
                [text appendFormat:@"; %@", log.description];
            }
            fprintf(stderr, "asrenderer: %s\n", text.UTF8String);
            errors->add(text.UTF8String);
        }];
    }

    id<MTLTexture> createTarget(MTLPixelFormat format, MTLTextureUsage usage, uint32_t width, uint32_t height, uint32_t pixelBytes, const char* what)
    {
        // The screen cannot wait for room: count it anyway, and textures shrink to give it back.
        const uint64_t bytes = uint64_t(width) * height * pixelBytes;
        mMemoryBudget.reserveAnyway(MemoryCategory::RenderTargets, bytes);
        mSceneTargetBytes += bytes;
        MTLTextureDescriptor* descriptor = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format width:width height:height mipmapped:NO];
        descriptor.storageMode = MTLStorageModePrivate;
        descriptor.usage = usage;
        id<MTLTexture> texture = [mDevice newTextureWithDescriptor:descriptor];
        if (!texture)
        {
            mError = std::string("cannot create ") + what;
        }
        return texture;
    }

    // The sky, kept in one place: its tables, their pipelines and their passes (see
    // asratmosphere.h). The tables are a fixed size, made once and counted apart from the
    // screen-sized targets; set 1 names them at 11 to 14 for writing, 15 to 18 for reading.
    struct SkyTables
    {
        id<MTLTexture> transmittance = nil;
        id<MTLTexture> multiscatter = nil;
        id<MTLTexture> skyView = nil;
        id<MTLTexture> aerial = nil;
        id<MTLComputePipelineState> transmittancePipeline = nil;
        id<MTLComputePipelineState> multiscatterPipeline = nil;
        id<MTLComputePipelineState> skyViewPipeline = nil;
        id<MTLComputePipelineState> aerialPipeline = nil;
        id<MTLBuffer> exposure = nil; // GpuExposure
        id<MTLComputePipelineState> exposurePipeline = nil;
        id<MTLComputePipelineState> cloudShadePipeline = nil;
        // The stars: a copy of the list per frame in flight, written again only when the
        // viewer hands over a new list, and the list each copy holds.
        id<MTLRenderPipelineState> starsPipeline = nil;
        id<MTLDepthStencilState> starsDepth = nil; // the far plane only, nothing written
        id<MTLBuffer> stars[FRAMES_IN_FLIGHT] = {};
        std::shared_ptr<const std::vector<SkyStar>> starsHeld[FRAMES_IN_FLIGHT];
        uint32_t starCount = 0; // this frame's
    };

    // A volume when depth is above 1.
    id<MTLTexture> createSkyTable(uint32_t width, uint32_t height, const char* what, uint32_t depth = 1)
    {
        // Full floats: deep twilight and night fall far below what half floats keep (as Vulkan's createSky).
        mMemoryBudget.reserveAnyway(MemoryCategory::RenderTargets, uint64_t(width) * height * depth * 16);
        MTLTextureDescriptor* descriptor = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Float width:width height:height mipmapped:NO];
        if (depth > 1)
        {
            descriptor.textureType = MTLTextureType3D;
            descriptor.depth = depth;
        }
        descriptor.storageMode = MTLStorageModePrivate;
        descriptor.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> texture = [mDevice newTextureWithDescriptor:descriptor];
        if (!texture)
        {
            mError = std::string("cannot create ") + what;
        }
        return texture;
    }

    bool createSky(const std::string& shaderDir, std::string& error)
    {
        if (![mDevice supports32BitFloatFiltering])
        {
            error = "the sky needs linear filtering of 32-bit float textures, which this GPU lacks";
            return false;
        }
        mSky.transmittance = createSkyTable(TRANSMITTANCE_LUT_WIDTH, TRANSMITTANCE_LUT_HEIGHT, "transmittance table");
        mSky.multiscatter = createSkyTable(MULTISCATTER_LUT_SIZE, MULTISCATTER_LUT_SIZE, "multiple scattering table");
        mSky.skyView = createSkyTable(SKY_VIEW_LUT_WIDTH, SKY_VIEW_LUT_LIGHTS * SKY_VIEW_LUT_HEIGHT, "sky view table");
        mSky.aerial = createSkyTable(AERIAL_LUT_SIZE, AERIAL_LUT_SIZE, "aerial perspective volume", AERIAL_LUT_SIZE);
        mSky.exposure = createSceneBuffer(sizeof(GpuExposure), MemoryCategory::RenderTargets, "exposure", true);
        if (!mSky.transmittance || !mSky.multiscatter || !mSky.skyView || !mSky.aerial || !mSky.exposure)
        {
            error = mError;
            return false;
        }
        mSky.transmittancePipeline = createComputePipeline(shaderDir, "asrAtmosphereTransmittanceC", error);
        mSky.multiscatterPipeline = createComputePipeline(shaderDir, "asrAtmosphereMultiscatterC", error);
        mSky.skyViewPipeline = createComputePipeline(shaderDir, "asrAtmosphereSkyViewC", error);
        mSky.aerialPipeline = createComputePipeline(shaderDir, "asrAtmosphereAerialC", error);
        mSky.exposurePipeline = createComputePipeline(shaderDir, "asrAtmosphereExposureC", error);
        mSky.cloudShadePipeline = createComputePipeline(shaderDir, "asrCloudShadeC", error);
        id<MTLFunction> starsVertex = loadFunction(shaderDir, "asrSkyStarsV", error);
        id<MTLFunction> starsFragment = starsVertex ? loadFunction(shaderDir, "asrSkyStarsF", error) : nil;
        if (starsFragment)
        {
            MTLRenderPipelineDescriptor* descriptor = [MTLRenderPipelineDescriptor new];
            descriptor.vertexFunction = starsVertex;
            descriptor.fragmentFunction = starsFragment;
            MTLRenderPipelineColorAttachmentDescriptor* attachment = descriptor.colorAttachments[0];
            attachment.pixelFormat = MTLPixelFormatRGBA16Float; // the lit image
            attachment.blendingEnabled = YES; // added
            attachment.rgbBlendOperation = MTLBlendOperationAdd;
            attachment.alphaBlendOperation = MTLBlendOperationAdd;
            attachment.sourceRGBBlendFactor = MTLBlendFactorOne;
            attachment.destinationRGBBlendFactor = MTLBlendFactorOne;
            attachment.sourceAlphaBlendFactor = MTLBlendFactorOne;
            attachment.destinationAlphaBlendFactor = MTLBlendFactorOne;
            descriptor.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
            NSError* failure = nil;
            mSky.starsPipeline = [mDevice newRenderPipelineStateWithDescriptor:descriptor error:&failure];
            if (!mSky.starsPipeline)
            {
                error = std::string("stars pipeline: ") + failure.localizedDescription.UTF8String;
            }
            MTLDepthStencilDescriptor* depth = [MTLDepthStencilDescriptor new];
            depth.depthCompareFunction = MTLCompareFunctionGreaterEqual; // reversed depth: the far plane is 0
            depth.depthWriteEnabled = NO;
            mSky.starsDepth = [mDevice newDepthStencilStateWithDescriptor:depth];
        }
        return mSky.transmittancePipeline && mSky.multiscatterPipeline && mSky.skyViewPipeline && mSky.aerialPipeline && mSky.exposurePipeline && mSky.cloudShadePipeline &&
               mSky.starsPipeline && mSky.starsDepth;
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
        if (mSky.starsHeld[slot] != stars)
        {
            const uint64_t bytes = stars->size() * sizeof(SkyStar);
            if (!mSky.stars[slot] || mSky.stars[slot].length < bytes)
            {
                if (mSky.stars[slot])
                {
                    releaseSceneBuffer(mSky.stars[slot], MemoryCategory::Staging);
                }
                mSky.stars[slot] = createSceneBuffer(std::max<uint64_t>(bytes, 1024 * 1024), MemoryCategory::Staging, "star list", true);
                if (!mSky.stars[slot])
                {
                    mSky.starsHeld[slot].reset();
                    mSky.starCount = 0;
                    return 0;
                }
            }
            memcpy(mSky.stars[slot].contents, stars->data(), bytes);
            mSky.starsHeld[slot] = stars;
        }
        return addressOf(mSky.stars[slot]);
    }

    // The stars over the lit image, where nothing was drawn.
    bool passStars()
    {
        if (mSky.starCount == 0)
        {
            return true;
        }
        MTLRenderPassDescriptor* pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = mSceneColorTarget;
        pass.colorAttachments[0].loadAction = MTLLoadActionLoad;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        pass.depthAttachment.texture = mDepthTarget;
        pass.depthAttachment.loadAction = MTLLoadActionLoad;
        pass.depthAttachment.storeAction = MTLStoreActionStore;
        attachPassSamples(pass);

        id<MTLRenderCommandEncoder> draw = [mRecordCommands renderCommandEncoderWithDescriptor:pass];
        draw.label = passLabel();
        [draw waitForFence:mSceneFence beforeStages:MTLRenderStageVertex];
        [draw setRenderPipelineState:mSky.starsPipeline];
        [draw setDepthStencilState:mSky.starsDepth];
        [draw setCullMode:MTLCullModeNone]; // sprites face the screen either way round
        [draw setVertexBuffer:mArguments[mRecordSlot] offset:0 atIndex:0]; // the clouds that hide the stars
        [draw setFragmentBuffer:mArguments[mRecordSlot] offset:0 atIndex:0];
        [draw setFragmentTexture:mSky.transmittance atIndex:15];
        [draw setFragmentTexture:mSky.skyView atIndex:17]; // the sky behind each star fades it
        setOverlayPush(draw, mScenePush);
        [draw drawPrimitives:MTLPrimitiveTypeTriangle indirectBuffer:mSceneCounts indirectBufferOffset:offsetof(GpuSceneCounts, starDraw)];
        [draw updateFence:mSceneFence afterStages:MTLRenderStageFragment];
        [draw endEncoding];
        return true;
    }

    // The tables at their sampling bindings, except the one the pass writes.
    void bindSkyTables(id<MTLComputeCommandEncoder> encoder, id<MTLTexture> written = nil)
    {
        const id<MTLTexture> tables[4] = { mSky.transmittance, mSky.multiscatter, mSky.skyView, mSky.aerial };
        for (NSUInteger i = 0; i < 4; ++i)
        {
            [encoder setTexture:(tables[i] == written ? nil : tables[i]) atIndex:15 + i];
        }
    }

    // target: the table written, at its binding; nil for the exposure pass.
    bool passSkyTable(id<MTLComputePipelineState> pipeline, id<MTLTexture> target, NSUInteger binding, MTLSize groups, MTLSize threads)
    {
        id<MTLComputeCommandEncoder> encoder = beginCompute();
        [encoder setComputePipelineState:pipeline];
        [encoder setBuffer:mArguments[mRecordSlot] offset:0 atIndex:0];
        [encoder setBytes:&mScenePush length:sizeof(mScenePush) atIndex:PUSH_CONSTANT_BUFFER];
        bindSkyTables(encoder, target);
        if (target)
        {
            [encoder setTexture:target atIndex:binding];
        }
        [encoder dispatchThreadgroups:groups threadsPerThreadgroup:threads];
        [encoder updateFence:mSceneFence];
        [encoder endEncoding];
        return true;
    }

    void setSkyBodies()
    {
        static constexpr NSUInteger group = 8; // the shaders' local size
        mGraph.setBody(PassTransmittanceLut, [this]()
        {
            return passSkyTable(mSky.transmittancePipeline, mSky.transmittance, 11,
                                MTLSizeMake((TRANSMITTANCE_LUT_WIDTH + group - 1) / group, (TRANSMITTANCE_LUT_HEIGHT + group - 1) / group, 1), MTLSizeMake(group, group, 1));
        });
        mGraph.setBody(PassMultiscatterLut, [this]()
        {
            return passSkyTable(mSky.multiscatterPipeline, mSky.multiscatter, 12, MTLSizeMake(MULTISCATTER_LUT_SIZE, MULTISCATTER_LUT_SIZE, 1), MTLSizeMake(1, 1, 64));
        });
        mGraph.setBody(PassSkyViewLut, [this]()
        {
            return passSkyTable(mSky.skyViewPipeline, mSky.skyView, 13,
                                MTLSizeMake((SKY_VIEW_LUT_WIDTH + group - 1) / group, (SKY_VIEW_LUT_LIGHTS * SKY_VIEW_LUT_HEIGHT + group - 1) / group, 1),
                                MTLSizeMake(group, group, 1));
        });
        mGraph.setBody(PassAerialLut, [this]()
        {
            return passSkyTable(mSky.aerialPipeline, mSky.aerial, 14, MTLSizeMake(AERIAL_LUT_SIZE / group, AERIAL_LUT_SIZE / group, 1), MTLSizeMake(group, group, 1));
        });
        mGraph.setBody(PassExposure, [this]()
        {
            // The clouds' shade follows it in the same buffer; neither reads the other's part.
            return passSkyTable(mSky.exposurePipeline, nil, 0, MTLSizeMake(1, 1, 1), MTLSizeMake(64, 1, 1)) &&
                   passSkyTable(mSky.cloudShadePipeline, nil, 0, MTLSizeMake(CLOUD_SHADE_SIZE / group, CLOUD_SHADE_SIZE / group, 1), MTLSizeMake(group, group, 1));
        });
    }

    // Mac OIT, the native renderer's transparency, kept in one place: its targets, its
    // pipelines and its passes. Another transparency would replace this block and the passes
    // of declareMacOIT(), making the scene colour the same way.
    struct MacOITResources
    {
        id<MTLTexture> moments = nil;   // set 1 binding 4
        id<MTLTexture> tailDepth = nil; // 5
        id<MTLTexture> color = nil;     // 6
        id<MTLTexture> weights = nil;   // 7
        id<MTLTexture> farColor = nil;  // 6 in the far resolve
        id<MTLTexture> farWeights = nil; // 7 in the far resolve
        id<MTLBuffer> state = nil;      // see macoitBytes()
        bool tailFresh = false;  // the targets, cleared by their first pass, then only loaded:
        bool colorFresh = false; // the resolve puts back to 0 what a frame drew (audit F3)
        id<MTLRenderPipelineState> keys = nil;
        id<MTLRenderPipelineState> tail = nil;
        id<MTLRenderPipelineState> colorPass = nil;
        id<MTLRenderPipelineState> waterPass = nil;
        id<MTLComputePipelineState> resolve = nil;
        id<MTLComputePipelineState> clear = nil; // the touched pixels back to empty, after the resolve
        id<MTLDepthStencilState> depthState = nil; // tested against the opaque depth, never written
    };

    id<MTLRenderPipelineState> createMacOITPipeline(id<MTLFunction> vertex, id<MTLFunction> fragment, std::initializer_list<MTLPixelFormat> colors,
                                                    std::string& error)
    {
        MTLRenderPipelineDescriptor* descriptor = [MTLRenderPipelineDescriptor new];
        descriptor.vertexFunction = vertex;
        descriptor.fragmentFunction = fragment;
        NSUInteger index = 0;
        for (MTLPixelFormat format : colors)
        {
            // Every target adds, as the OpenGL version's accumulations do.
            MTLRenderPipelineColorAttachmentDescriptor* attachment = descriptor.colorAttachments[index++];
            attachment.pixelFormat = format;
            attachment.blendingEnabled = YES;
            attachment.rgbBlendOperation = MTLBlendOperationAdd;
            attachment.alphaBlendOperation = MTLBlendOperationAdd;
            attachment.sourceRGBBlendFactor = MTLBlendFactorOne;
            attachment.destinationRGBBlendFactor = MTLBlendFactorOne;
            attachment.sourceAlphaBlendFactor = MTLBlendFactorOne;
            attachment.destinationAlphaBlendFactor = MTLBlendFactorOne;
        }
        descriptor.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        NSError* failure = nil;
        id<MTLRenderPipelineState> pipeline = [mDevice newRenderPipelineStateWithDescriptor:descriptor error:&failure];
        if (!pipeline)
        {
            error = std::string("Mac OIT pipeline: ") + failure.localizedDescription.UTF8String;
        }
        return pipeline;
    }

    bool createMacOITPipelines(const std::string& shaderDir, std::string& error)
    {
        id<MTLFunction> vertex = loadFunction(shaderDir, "asrSceneMacOITV", error);
        id<MTLFunction> keys = loadFunction(shaderDir, "asrSceneMacOITKeysF", error);
        id<MTLFunction> tail = loadFunction(shaderDir, "asrSceneMacOITTailF", error);
        id<MTLFunction> litVertex = loadFunction(shaderDir, "asrSceneMacOITLitV", error);
        id<MTLFunction> color = loadFunction(shaderDir, "asrSceneMacOITColorF", error);
        id<MTLFunction> water = loadFunction(shaderDir, "asrSceneMacOITWaterF", error);
        if (!vertex || !litVertex || !keys || !tail || !color || !water)
        {
            return false;
        }
        mMacOIT.keys = createMacOITPipeline(vertex, keys, {}, error);
        mMacOIT.tail = createMacOITPipeline(vertex, tail, { MTLPixelFormatRGBA32Float, MTLPixelFormatR32Float }, error);
        mMacOIT.colorPass = createMacOITPipeline(litVertex, color, { MTLPixelFormatRGBA16Float, MTLPixelFormatRG32Float }, error);
        mMacOIT.waterPass = createMacOITPipeline(litVertex, water, { MTLPixelFormatRGBA16Float, MTLPixelFormatRG32Float,
                                                                    MTLPixelFormatRGBA16Float, MTLPixelFormatRG32Float }, error);
        mMacOIT.resolve = createComputePipeline(shaderDir, "asrSceneMacOITResolveC", error);
        mMacOIT.clear = createComputePipeline(shaderDir, "asrSceneMacOITClearC", error);
        MTLDepthStencilDescriptor* depth = [MTLDepthStencilDescriptor new];
        depth.depthCompareFunction = MTLCompareFunctionGreater; // reversed depth: nearer is larger
        depth.depthWriteEnabled = NO;
        mMacOIT.depthState = [mDevice newDepthStencilStateWithDescriptor:depth];
        return mMacOIT.keys && mMacOIT.tail && mMacOIT.colorPass && mMacOIT.waterPass && mMacOIT.resolve && mMacOIT.clear &&
               mMacOIT.depthState;
    }

    void releaseMacOITWater()
    {
        if (mMacOIT.farColor)
        {
            // In-flight command buffers retain their textures until completion.
            const uint64_t bytes = uint64_t(mSceneWidth) * mSceneHeight * 16;
            mMemoryBudget.release(MemoryCategory::RenderTargets, bytes);
            mSceneTargetBytes -= bytes;
            mMacOIT.farColor = nil;
            mMacOIT.farWeights = nil;
        }
    }

    bool ensureMacOITWater()
    {
        if (!mWaterMoving || mMacOIT.farColor)
        {
            return true;
        }
        constexpr MTLTextureUsage usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        auto color = createTarget(MTLPixelFormatRGBA16Float, usage, mSceneWidth, mSceneHeight, 8, "Mac OIT far colour");
        auto weights = createTarget(MTLPixelFormatRG32Float, usage, mSceneWidth, mSceneHeight, 8, "Mac OIT far weights");
        if (!color || !weights)
        {
            const uint64_t bytes = uint64_t(mSceneWidth) * mSceneHeight * 16;
            mMemoryBudget.release(MemoryCategory::RenderTargets, bytes);
            mSceneTargetBytes -= bytes;
            return false;
        }
        mMacOIT.farColor = color;
        mMacOIT.farWeights = weights;
        return true;
    }

    bool createMacOITTargets(uint32_t width, uint32_t height)
    {
        constexpr MTLTextureUsage usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        mMacOIT.moments = createTarget(MTLPixelFormatRGBA32Float, usage, width, height, 16, "Mac OIT moments");
        mMacOIT.tailDepth = createTarget(MTLPixelFormatR32Float, usage, width, height, 4, "Mac OIT tail depth");
        mMacOIT.color = createTarget(MTLPixelFormatRGBA16Float, usage, width, height, 8, "Mac OIT colour");
        mMacOIT.weights = createTarget(MTLPixelFormatRG32Float, usage, width, height, 8, "Mac OIT weights");
        if (mMacOIT.state)
        {
            mRetiredBuffers.push_back({ mMacOIT.state, mFrame + FRAMES_IN_FLIGHT + 1, MemoryCategory::OIT });
        }
        const uint64_t pixels = uint64_t(width) * height;
        const uint64_t bytes = macoitBytes(width, height);
        mMacOIT.state = createSceneBuffer(bytes, MemoryCategory::OIT, "Mac OIT state", true);
        if (!mMacOIT.moments || !mMacOIT.tailDepth || !mMacOIT.color || !mMacOIT.weights || !mMacOIT.state)
        {
            return false;
        }
        // Every key empty, every farthest depth, count and tile flag 0, before any frame uses
        // it: shared memory, so written here. Sparse cleanup restores that state.
        const uint64_t keyBytes = pixels * MACOIT_LAYERS * sizeof(uint32_t);
        memset(mMacOIT.state.contents, 0xFF, keyBytes);
        memset(static_cast<char*>(mMacOIT.state.contents) + keyBytes, 0, bytes - keyBytes);
        mMacOIT.tailFresh = true;
        mMacOIT.colorFresh = true;
        return true;
    }

    // One Mac OIT raster pass over the blended lists, early then late. targets are its
    // colour targets, loaded: 0 wherever the last frame drew nothing, cleared only on their
    // first use (fresh). With gated set, the draws come from GpuSceneCounts::macoitTail.
    bool passMacOIT(id<MTLRenderPipelineState> pipeline, std::initializer_list<id<MTLTexture>> targets, bool gated, bool* fresh = nullptr)
    {
        MTLRenderPassDescriptor* pass = [MTLRenderPassDescriptor renderPassDescriptor];
        NSUInteger index = 0;
        for (id<MTLTexture> target : targets)
        {
            pass.colorAttachments[index].texture = target;
            // Clear the disposable far pair on every draw. Near sums use sparse cleanup.
            pass.colorAttachments[index].loadAction = (fresh && *fresh) || index >= 2 ? MTLLoadActionClear : MTLLoadActionLoad;
            pass.colorAttachments[index].storeAction = MTLStoreActionStore;
            pass.colorAttachments[index].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 0.0);
            ++index;
        }
        if (fresh)
        {
            *fresh = false;
        }
        pass.depthAttachment.texture = mDepthTarget;
        pass.depthAttachment.loadAction = MTLLoadActionLoad;
        pass.depthAttachment.storeAction = MTLStoreActionStore;
        attachPassSamples(pass);

        id<MTLRenderCommandEncoder> draw = [mRecordCommands renderCommandEncoderWithDescriptor:pass];
        draw.label = passLabel();
        [draw waitForFence:mSceneFence beforeStages:MTLRenderStageVertex];
        [draw setRenderPipelineState:pipeline];
        [draw setDepthStencilState:mMacOIT.depthState];
        [draw setFrontFacingWinding:MTLWindingCounterClockwise];
        [draw setFragmentBuffer:mArguments[mRecordSlot] offset:0 atIndex:0];
        if (pipeline == mMacOIT.colorPass || pipeline == mMacOIT.waterPass)
        {
            // Only the colour pass reads the moments; the tail pass writes them. It lays the
            // air in front over each layer, from the aerial perspective volume.
            [draw setFragmentTexture:mMacOIT.moments atIndex:4];
            [draw setFragmentTexture:mMacOIT.tailDepth atIndex:5];
            [draw setFragmentTexture:mSky.skyView atIndex:17]; // shiny layers reflect the sky
            [draw setFragmentTexture:mSky.aerial atIndex:18];
            [draw setFragmentTexture:mSunShadow atIndex:20]; // asrShadow.glsl
            [draw setFragmentTexture:mProbeAtlas atIndex:24]; // asrProbeLighting.glsl
        }
        for (uint32_t kind = SCENE_BLENDED_KIND; kind < SCENE_KINDS; ++kind)
        {
            [draw setCullMode:(kind & 1) ? MTLCullModeNone : MTLCullModeBack];
            for (uint32_t bucket = 0; bucket < CLUSTER_BUCKETS; ++bucket)
            {
                const uint32_t list = sceneList(kind, bucket);
                mScenePush.list = list;
                [draw setVertexBytes:&mScenePush length:sizeof(mScenePush) atIndex:PUSH_CONSTANT_BUFFER];
                [draw setFragmentBytes:&mScenePush length:sizeof(mScenePush) atIndex:PUSH_CONSTANT_BUFFER];
                for (uint32_t late = 0; late < 2; ++late)
                {
                    const uint64_t at = gated ? offsetof(GpuSceneCounts, macoitTail) +
                                                    (late * SCENE_BLENDED_LISTS + list - sceneList(SCENE_BLENDED_KIND, 0)) * sizeof(GpuDrawArguments)
                                              : (late ? offsetof(GpuSceneCounts, late) : offsetof(GpuSceneCounts, early)) + list * sizeof(GpuDrawArguments);
                    [draw drawPrimitives:MTLPrimitiveTypeTriangle indirectBuffer:mSceneCounts indirectBufferOffset:at];
                }
            }
        }
        [draw updateFence:mSceneFence afterStages:MTLRenderStageFragment];
        [draw endEncoding];
        return true;
    }

    bool passMacOITGate()
    {
        id<MTLComputeCommandEncoder> gate = beginCompute();
        [gate setComputePipelineState:mCullPipeline];
        mScenePush.phase = MACOIT_GATE;
        [gate setBytes:&mScenePush length:sizeof(mScenePush) atIndex:PUSH_CONSTANT_BUFFER];
        [gate dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(CULL_GROUP_SIZE, 1, 1)];
        [gate updateFence:mSceneFence];
        [gate endEncoding];
        return true;
    }

    // Bloom's levels down from the scene colour, then back up: each dispatch reads what the
    // one before wrote (asrSceneBloomC.glsl). Nothing to spread: the composite skips it too.
    bool passBloom()
    {
        if (mRecordTone.bloom <= 0.f && mRecordTone.glow <= 0.f)
        {
            return true;
        }
        id<MTLComputeCommandEncoder> encoder = beginCompute();
        [encoder setComputePipelineState:mBloomPipeline];
        [encoder setTexture:mSceneColorTarget atIndex:9];
        [encoder setTexture:mBloomTarget atIndex:19];
        ScenePush push = mScenePush;
        bool first = true;
        dispatchBloomPasses(mRecordTone, [&](uint32_t level, uint32_t operation)
        {
            if (!first)
            {
                [encoder memoryBarrierWithScope:MTLBarrierScopeTextures];
            }
            first = false;
            push.phase = level | operation;
            [encoder setBytes:&push length:sizeof(push) atIndex:PUSH_CONSTANT_BUFFER];
            const NSUInteger width = bloomLevelSize(mSceneWidth, level);
            const NSUInteger height = bloomLevelSize(mSceneHeight, level);
            [encoder dispatchThreadgroups:MTLSizeMake((width + RESOLVE_GROUP_SIZE - 1) / RESOLVE_GROUP_SIZE, (height + RESOLVE_GROUP_SIZE - 1) / RESOLVE_GROUP_SIZE, 1)
                    threadsPerThreadgroup:MTLSizeMake(RESOLVE_GROUP_SIZE, RESOLVE_GROUP_SIZE, 1)];
        });
        [encoder updateFence:mSceneFence];
        [encoder endEncoding];
        return true;
    }

    // Tone mapping, SMAA and what they need (asrAntialias.glsl), as on Vulkan.
    struct Antialias
    {
        id<MTLComputePipelineState> pipelines[AntialiasProgramCount]{};
        id<MTLTexture> copy = nil; // 8-bit display values
        id<MTLTexture> weights = nil;
        id<MTLTexture> edges = nil;
        uint64_t bytes = 0;
        uint32_t tables = 0; // both lookup tables' texture slots
        uint32_t smaa = 0;   // this frame's quality plus one, 0 off
        bool runs = false;   // this frame's scene colour ends as display values
    };
    Antialias mAntialias;

    void releaseAntialias()
    {
        // In-flight command buffers retain their textures until completion.
        mMemoryBudget.release(MemoryCategory::RenderTargets, mAntialias.bytes);
        mSceneTargetBytes -= mAntialias.bytes;
        mAntialias.bytes = 0;
        mAntialias.copy = mAntialias.weights = mAntialias.edges = nil;
    }

    // SMAA's images, while it is on.
    bool updateAntialias(uint32_t debugView)
    {
        Antialias& aa = mAntialias;
        aa.smaa = antialiasSmaa(mRecordTone, debugView, aa.tables);
        aa.runs = antialiasRuns(mRecordTone, debugView, aa.tables);
        if (aa.smaa == 0)
        {
            if (aa.copy)
            {
                releaseAntialias();
            }
            return true;
        }
        if (aa.copy)
        {
            return true;
        }
        constexpr MTLTextureUsage usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        const uint64_t before = mSceneTargetBytes;
        aa.copy = createTarget(MTLPixelFormatRGBA8Unorm, usage, mSceneWidth, mSceneHeight, 4, "antialiasing copy");
        aa.weights = createTarget(MTLPixelFormatRGBA8Unorm, usage, mSceneWidth, mSceneHeight, 4, "antialiasing weights");
        aa.edges = createTarget(MTLPixelFormatRG8Unorm, usage, mSceneWidth, mSceneHeight, 2, "antialiasing edges");
        aa.bytes = mSceneTargetBytes - before;
        if (!aa.copy || !aa.weights || !aa.edges)
        {
            releaseAntialias();
            return false;
        }
        return true;
    }

    bool passAntialias()
    {
        const Antialias& aa = mAntialias;
        if (!aa.runs)
        {
            return true;
        }
        id<MTLComputeCommandEncoder> encoder = beginCompute();
        [encoder setBuffer:mArguments[mRecordSlot] offset:0 atIndex:0];
        [encoder setTexture:mSceneColorTarget atIndex:9];
        [encoder setTexture:mBloomTarget atIndex:19];
        if (aa.smaa != 0)
        {
            [encoder setTexture:aa.copy atIndex:ANTIALIAS_BINDING_COPY];
            [encoder setTexture:aa.weights atIndex:ANTIALIAS_BINDING_WEIGHTS];
            [encoder setTexture:aa.edges atIndex:ANTIALIAS_BINDING_EDGES];
            [encoder setTexture:aa.edges atIndex:ANTIALIAS_BINDING_EDGES_SAMPLED];
        }
        ScenePush push = mScenePush;
        dispatchAntialias(aa.smaa, aa.tables, [&](AntialiasProgram program, uint32_t list, uint32_t phase)
        {
            if (program != AntialiasTone && program != AntialiasToneCopy)
            {
                [encoder memoryBarrierWithScope:MTLBarrierScopeTextures];
            }
            push.list = list;
            push.phase = phase;
            [encoder setComputePipelineState:aa.pipelines[program]];
            [encoder setBytes:&push length:sizeof(push) atIndex:PUSH_CONSTANT_BUFFER];
            [encoder dispatchThreadgroups:MTLSizeMake((mSceneWidth + 7) / 8, (mSceneHeight + 7) / 8, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        });
        [encoder updateFence:mSceneFence];
        [encoder endEncoding];
        return true;
    }

    bool passMacOITResolve(bool farLayers = false)
    {
        id<MTLComputeCommandEncoder> resolve = beginCompute();
        [resolve setComputePipelineState:mMacOIT.resolve];
        [resolve setBytes:&mScenePush length:sizeof(mScenePush) atIndex:PUSH_CONSTANT_BUFFER];
        [resolve setTexture:(farLayers ? mMacOIT.farColor : mMacOIT.color) atIndex:6];
        [resolve setTexture:(farLayers ? mMacOIT.farWeights : mMacOIT.weights) atIndex:7];
        [resolve setTexture:mSceneColorTarget atIndex:9];
        // A group per tile the keys listed, as the gate counted them: none on an opaque frame.
        // Then the same tiles back to empty, once the resolve has read them.
        const NSUInteger arguments = macoitResolveArgumentsOffset(mSceneWidth, mSceneHeight);
        [resolve dispatchThreadgroupsWithIndirectBuffer:mMacOIT.state indirectBufferOffset:arguments
                                  threadsPerThreadgroup:MTLSizeMake(RESOLVE_GROUP_SIZE, RESOLVE_GROUP_SIZE, 1)];
        if (!farLayers)
        {
            [resolve memoryBarrierWithScope:MTLBarrierScopeBuffers | MTLBarrierScopeTextures];
            [resolve setComputePipelineState:mMacOIT.clear];
            [resolve setTexture:mMacOIT.moments atIndex:4];
            [resolve setTexture:mMacOIT.tailDepth atIndex:5];
            [resolve dispatchThreadgroupsWithIndirectBuffer:mMacOIT.state indirectBufferOffset:arguments
                                      threadsPerThreadgroup:MTLSizeMake(RESOLVE_GROUP_SIZE, RESOLVE_GROUP_SIZE, 1)];
        }
        [resolve updateFence:mSceneFence];
        [resolve endEncoding];
        return true;
    }

    void setMacOITBodies()
    {
        mGraph.setBody(PassMacOITKeys, [this]() { return passMacOIT(mMacOIT.keys, {}, false); });
        mGraph.setBody(PassMacOITGate, [this]() { return passMacOITGate(); });
        mGraph.setBody(PassMacOITTail, [this]() { return passMacOIT(mMacOIT.tail, { mMacOIT.moments, mMacOIT.tailDepth }, true, &mMacOIT.tailFresh); });
        mGraph.setBody(PassMacOITColor, [this]()
        {
            auto& oit = mMacOIT;
            return mWaterMoving ? passMacOIT(oit.waterPass, { oit.color, oit.weights, oit.farColor, oit.farWeights }, false, &oit.colorFresh)
                                 : passMacOIT(oit.colorPass, { oit.color, oit.weights }, false, &oit.colorFresh);
        });
        mGraph.setBody(PassMacOITFar, [this]() { return passMacOITResolve(true); });
        mGraph.setBody(PassMacOITResolve, [this]() { return passMacOITResolve(); });
    }

    // Selection outlines and HUDs, as Vulkan's Overlay: the selection mask is a graph pass,
    // the rest draws in the window pass, around the UI's world part.
    struct OverlayResources
    {
        id<MTLRenderPipelineState> mask = nil;       // the selection mask, MAX blended
        id<MTLRenderPipelineState> hudOpaque = nil;  // HUD objects into the UI depth
        id<MTLRenderPipelineState> hudBlended = nil; // back to front, testing it
        id<MTLRenderPipelineState> outline = nil;    // fullscreen, from the mask
        id<MTLDepthStencilState> hudOpaqueDepth = nil;
        id<MTLDepthStencilState> hudBlendedDepth = nil;
        id<MTLBuffer> selectionList = nil;           // written by the early cull
        bool selectionRefused = false;               // the budget refused its growth: logged once
        id<MTLBuffer> hudViews[FRAMES_IN_FLIGHT] = {};
        id<MTLBuffer> hudLists[FRAMES_IN_FLIGHT] = {};
        std::vector<GpuListEntry> hudEntries;
        uint32_t hudOpaqueCount = 0; // the HUD list's opaque prefix
        uint32_t hudSelected = 0;    // its selected entries, at its end
        uint32_t hudDrawn = 0;       // entries drawn: opaque and blended
        uint64_t hudView = 0;        // addresses for this frame
        uint64_t hudList = 0;
        bool sceneMask = false;      // the scene's selections are in the mask this frame
        bool hudMask = false;        // the HUD's are
    };

    enum class OverlayBlend { None, Max, Alpha };

    id<MTLRenderPipelineState> createOverlayPipeline(id<MTLFunction> vertex, id<MTLFunction> fragment, MTLPixelFormat color, bool depth,
                                                     OverlayBlend blend, std::string& error)
    {
        MTLRenderPipelineDescriptor* descriptor = [MTLRenderPipelineDescriptor new];
        descriptor.vertexFunction = vertex;
        descriptor.fragmentFunction = fragment;
        MTLRenderPipelineColorAttachmentDescriptor* attachment = descriptor.colorAttachments[0];
        attachment.pixelFormat = color;
        if (blend != OverlayBlend::None)
        {
            const bool max = blend == OverlayBlend::Max; // else source over, as the HUD and the outlines
            attachment.blendingEnabled = YES;
            attachment.rgbBlendOperation = max ? MTLBlendOperationMax : MTLBlendOperationAdd;
            attachment.alphaBlendOperation = max ? MTLBlendOperationMax : MTLBlendOperationAdd;
            attachment.sourceRGBBlendFactor = max ? MTLBlendFactorOne : MTLBlendFactorSourceAlpha;
            attachment.destinationRGBBlendFactor = max ? MTLBlendFactorOne : MTLBlendFactorOneMinusSourceAlpha;
            attachment.sourceAlphaBlendFactor = MTLBlendFactorOne;
            attachment.destinationAlphaBlendFactor = max ? MTLBlendFactorOne : MTLBlendFactorOneMinusSourceAlpha;
        }
        if (depth)
        {
            descriptor.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float; // the window pass's UI depth
        }
        NSError* failure = nil;
        id<MTLRenderPipelineState> pipeline = [mDevice newRenderPipelineStateWithDescriptor:descriptor error:&failure];
        if (!pipeline)
        {
            error = std::string("overlay pipeline: ") + failure.localizedDescription.UTF8String;
        }
        return pipeline;
    }

    bool createOverlayPipelines(const std::string& shaderDir, id<MTLFunction> fullscreen, std::string& error)
    {
        id<MTLFunction> vertex = loadFunction(shaderDir, "asrOverlayV", error);
        id<MTLFunction> mask = loadFunction(shaderDir, "asrOverlayMaskF", error);
        id<MTLFunction> hud = loadFunction(shaderDir, "asrOverlayHudF", error);
        id<MTLFunction> outline = loadFunction(shaderDir, "asrOverlayOutlineF", error);
        if (!vertex || !mask || !hud || !outline)
        {
            return false;
        }
        mOverlay.mask = createOverlayPipeline(vertex, mask, MTLPixelFormatRGBA8Unorm, false, OverlayBlend::Max, error);
        mOverlay.hudOpaque = createOverlayPipeline(vertex, hud, mLayer.pixelFormat, true, OverlayBlend::None, error);
        mOverlay.hudBlended = createOverlayPipeline(vertex, hud, mLayer.pixelFormat, true, OverlayBlend::Alpha, error);
        mOverlay.outline = createOverlayPipeline(fullscreen, outline, mLayer.pixelFormat, true, OverlayBlend::Alpha, error);
        // HUD layers lie flat on each other, drawn in order as OpenGL's: at equal depth the later wins.
        MTLDepthStencilDescriptor* depth = [MTLDepthStencilDescriptor new];
        depth.depthCompareFunction = MTLCompareFunctionGreaterEqual; // reversed depth: nearer is larger
        depth.depthWriteEnabled = YES;
        mOverlay.hudOpaqueDepth = [mDevice newDepthStencilStateWithDescriptor:depth];
        depth.depthWriteEnabled = NO;
        mOverlay.hudBlendedDepth = [mDevice newDepthStencilStateWithDescriptor:depth];
        return mOverlay.mask && mOverlay.hudOpaque && mOverlay.hudBlended && mOverlay.outline && mOverlay.hudOpaqueDepth && mOverlay.hudBlendedDepth;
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
        else if (!mOverlay.selectionList || mOverlay.selectionList.length < uint64_t(view.selectionEnd) * sizeof(GpuListEntry))
        {
            // Optional: the selection never takes the viewer down. Room to grow when the
            // budget has it, else the exact size, else no outlines this frame and a retry
            // next frame. The old list stays until the new one exists.
            const uint64_t needed = uint64_t(view.selectionEnd) * sizeof(GpuListEntry);
            uint64_t bytes = needed * 2;
            if (!mMemoryBudget.reserve(MemoryCategory::RenderTargets, bytes))
            {
                bytes = mMemoryBudget.reserve(MemoryCategory::RenderTargets, needed) ? needed : 0;
            }
            if (bytes != 0)
            {
                mMemoryBudget.release(MemoryCategory::RenderTargets, bytes); // createSceneBuffer reserves it
                id<MTLBuffer> grown = createSceneBuffer(bytes, MemoryCategory::RenderTargets, "selection list");
                if (!grown)
                {
                    return false; // a device error, not the budget
                }
                if (mOverlay.selectionList)
                {
                    mRetiredBuffers.push_back({ mOverlay.selectionList, mFrame + FRAMES_IN_FLIGHT + 1, MemoryCategory::RenderTargets });
                }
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
        view.selection = mOverlay.sceneMask ? addressOf(mOverlay.selectionList) : 0;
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
        if (!mOverlay.hudViews[slot])
        {
            mOverlay.hudViews[slot] = createSceneBuffer(sizeof(GpuSceneView), MemoryCategory::Staging, "HUD view", true);
        }
        const uint64_t listBytes = mOverlay.hudEntries.size() * sizeof(GpuListEntry);
        if (!mOverlay.hudViews[slot] || !growList(mOverlay.hudLists[slot], listBytes, "HUD list"))
        {
            return false;
        }
        // The scene's view with the HUD's camera: HUD space has its origin at the camera.
        GpuSceneView hudView = view;
        memcpy(hudView.viewProjection, input.hudViewProjection, sizeof(hudView.viewProjection));
        hudView.camera[0] = hudView.camera[1] = hudView.camera[2] = 0.f;
        memcpy(mOverlay.hudViews[slot].contents, &hudView, sizeof(hudView));
        memcpy(mOverlay.hudLists[slot].contents, mOverlay.hudEntries.data(), listBytes);
        mOverlay.hudView = addressOf(mOverlay.hudViews[slot]);
        mOverlay.hudList = addressOf(mOverlay.hudLists[slot]);
        mOverlay.hudDrawn = uint32_t(mOverlay.hudEntries.size()) - mOverlay.hudSelected;
        mOverlay.hudMask = masked && selections && mOverlay.hudSelected != 0;
        return true;
    }

    // The selection mask: the scene's selections against its depth, then the HUD's.
    bool passSelectionMask()
    {
        MTLRenderPassDescriptor* pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = mSelectionMask;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear; // 0: nothing selected
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        pass.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 0.0);
        attachPassSamples(pass);

        id<MTLRenderCommandEncoder> draw = [mRecordCommands renderCommandEncoderWithDescriptor:pass];
        draw.label = passLabel();
        [draw waitForFence:mSceneFence beforeStages:MTLRenderStageVertex];
        [draw setRenderPipelineState:mOverlay.mask];
        [draw setCullMode:MTLCullModeNone];
        [draw setFrontFacingWinding:MTLWindingCounterClockwise];
        [draw setFragmentBuffer:mArguments[mRecordSlot] offset:0 atIndex:0];
        [draw setFragmentTexture:mDepthTarget atIndex:3];
        [draw setFragmentTexture:mSelectionTiles atIndex:2];
        ScenePush push = mScenePush;
        if (mOverlay.sceneMask)
        {
            push.visible = addressOf(mOverlay.selectionList);
            push.list = 0;
            push.phase = 0; // OVERLAY_MASK_SCENE
            setOverlayPush(draw, push);
            [draw drawPrimitives:MTLPrimitiveTypeTriangle indirectBuffer:mSceneCounts indirectBufferOffset:offsetof(GpuSceneCounts, selection)];
        }
        if (mOverlay.hudMask)
        {
            push.view = mOverlay.hudView;
            push.visible = mOverlay.hudList;
            push.list = mOverlay.hudDrawn;
            push.phase = 1; // OVERLAY_MASK_HUD
            setOverlayPush(draw, push);
            [draw drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:CLUSTER_BUCKET_TRIANGLES[CLUSTER_BUCKETS - 1] * 3
                   instanceCount:mOverlay.hudSelected];
        }
        [draw updateFence:mSceneFence afterStages:MTLRenderStageFragment];
        [draw endEncoding];
        return true;
    }

    static void setOverlayPush(id<MTLRenderCommandEncoder> encoder, const ScenePush& push)
    {
        [encoder setVertexBytes:&push length:sizeof(push) atIndex:PUSH_CONSTANT_BUFFER];
        [encoder setFragmentBytes:&push length:sizeof(push) atIndex:PUSH_CONSTANT_BUFFER];
    }

    // The world view's viewport and scissor in the window, at the scene's size; returns its
    // offset as push.list carries it, x low, y high, for the shaders that read scene images by pixel.
    uint32_t setWorldViewport(id<MTLRenderCommandEncoder> encoder)
    {
        [encoder setViewport:MTLViewport{ double(mWorldViewX), double(mWorldViewY), double(mSceneWidth), double(mSceneHeight), 0.0, 1.0 }];
        [encoder setScissorRect:MTLScissorRect{ mWorldViewX, mWorldViewY, mSceneWidth, mSceneHeight }];
        return mWorldViewX | (mWorldViewY << 16);
    }

    bool overlaysDrawn() const
    {
        return mOverlay.sceneMask || mOverlay.hudDrawn != 0;
    }

    // The scene's outlines, over the composited scene, before the UI's world part.
    void drawSceneOutline(id<MTLRenderCommandEncoder> encoder)
    {
        ScenePush push = mScenePush;
        push.phase = 0; // OVERLAY_OUTLINE_SCENE
        push.list = setWorldViewport(encoder);
        [encoder setRenderPipelineState:mOverlay.outline];
        [encoder setDepthStencilState:uiDepthState(UIDepth{})];
        [encoder setCullMode:MTLCullModeNone];
        [encoder setFragmentTexture:mSelectionMask atIndex:10];
        [encoder setFragmentTexture:mSelectionTiles atIndex:2];
        setOverlayPush(encoder, push);
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    }

    // The HUD, opaque then blended, into the cleared UI depth, then its outlines; in the world
    // view, as OpenGL draws HUDs.
    void drawHud(id<MTLRenderCommandEncoder> encoder, uint32_t slot)
    {
        const uint32_t worldOffset = setWorldViewport(encoder);
        const uint32_t vertices = CLUSTER_BUCKET_TRIANGLES[CLUSTER_BUCKETS - 1] * 3;
        ScenePush push = mScenePush;
        push.view = mOverlay.hudView;
        push.visible = mOverlay.hudList;
        push.list = 0;
        push.phase = 0;
        [encoder setCullMode:MTLCullModeNone];
        [encoder setFrontFacingWinding:MTLWindingCounterClockwise];
        [encoder setFragmentBuffer:mArguments[slot] offset:0 atIndex:0];
        if (mOverlay.hudOpaqueCount != 0)
        {
            [encoder setRenderPipelineState:mOverlay.hudOpaque];
            [encoder setDepthStencilState:mOverlay.hudOpaqueDepth];
            setOverlayPush(encoder, push);
            [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:vertices instanceCount:mOverlay.hudOpaqueCount];
        }
        if (mOverlay.hudDrawn > mOverlay.hudOpaqueCount)
        {
            [encoder setRenderPipelineState:mOverlay.hudBlended];
            [encoder setDepthStencilState:mOverlay.hudBlendedDepth];
            push.list = mOverlay.hudOpaqueCount;
            setOverlayPush(encoder, push);
            [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:vertices
                      instanceCount:mOverlay.hudDrawn - mOverlay.hudOpaqueCount];
        }
        if (mOverlay.hudMask)
        {
            push = mScenePush;
            push.phase = 1; // OVERLAY_OUTLINE_HUD
            push.list = worldOffset;
            [encoder setRenderPipelineState:mOverlay.outline];
            [encoder setDepthStencilState:uiDepthState(UIDepth{})];
            [encoder setFragmentTexture:mSelectionMask atIndex:10];
            [encoder setFragmentTexture:mSelectionTiles atIndex:2];
            setOverlayPush(encoder, push);
            [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        }
    }

    // The size the ambient occlusion's targets have: 0 off, 1 whole, 2 half.
    static uint32_t aoSize(uint32_t layout)
    {
        return layout == 0 ? 0 : (layout & SkyInput::AO_HALF) != 0 ? 2 : 1;
    }

    // Ambient occlusion's targets, one texel each while it is off.
    bool recreateOcclusionTargets()
    {
        mMemoryBudget.release(MemoryCategory::RenderTargets, mAOBytes);
        mSceneTargetBytes -= mAOBytes;
        const uint64_t before = mSceneTargetBytes;
        const uint32_t width = mAOLayout == 0 ? 1 : mSceneWidth;
        const uint32_t height = mAOLayout == 0 ? 1 : mSceneHeight;
        const uint32_t across = SkyInput::aoCells(mAOLayout, mSceneWidth);
        const uint32_t down = SkyInput::aoCells(mAOLayout, mSceneHeight);
        mSurfaceNormals = createTarget(MTLPixelFormatRG8Unorm, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite, width, height, 2, "surface normals");
        mAmbientOcclusion = createTarget(MTLPixelFormatR8Unorm, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite, across, down, 1, "ambient occlusion");
        mAmbientOcclusionBlur = createTarget(MTLPixelFormatR8Unorm, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite, across, down, 1, "ambient occlusion blur");
        mAOBytes = mSceneTargetBytes - before;
        return mSurfaceNormals && mAmbientOcclusion && mAmbientOcclusionBlur;
    }

    // Command buffers keep what they use alive, so the old targets can go at once.
    bool ensureSceneTargets(uint32_t width, uint32_t height)
    {
        const uint32_t layout = mRecordSky.aoLayout();
        const bool sameOcclusion = mAmbientOcclusion && aoSize(mAOLayout) == aoSize(layout);
        mAOLayout = layout;
        if (mSceneWidth == width && mSceneHeight == height)
        {
            return sameOcclusion || recreateOcclusionTargets();
        }
        mAOBytes = 0; // released below with the rest
        releaseMacOITWater();
        releaseAntialias();
        mMemoryBudget.release(MemoryCategory::RenderTargets, mSceneTargetBytes);
        mSceneTargetBytes = 0;
        mSceneWidth = width;
        mSceneHeight = height;
        mHasPyramid = false;
        mAuditTarget = nil;
        for (bool& written : mAuditWritten)
        {
            written = false;
        }
        mVisibilityTarget = createTarget(MTLPixelFormatR32Uint, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, width, height, 4, "visibility buffer");
        mDepthTarget = createTarget(MTLPixelFormatDepth32Float, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, width, height, 4, "depth buffer");
        mContactMask = createTarget(MTLPixelFormatR8Unorm, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite, width, height, 1, "sun shadow mask");
        mSunShadowScreen = createTarget(MTLPixelFormatRG8Unorm, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite, width, height, 2, "sun shadow screen");
        mSunShadowBlur = createTarget(MTLPixelFormatRG8Unorm, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite, width, height, 2, "sun shadow blur");
        mSceneColorTarget = createTarget(MTLPixelFormatRGBA16Float, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget, width, height, 8,
                                         "scene colour target");
        mRefractionTarget = createTarget(MTLPixelFormatRGBA16Float, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget, width, height, 8, "water refraction");
        mRefractionDummy = createTarget(MTLPixelFormatRGBA16Float, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite, 1, 1, 8, "unused water argument");
        if (!mRippleTarget)
        {
            // asrWater.glsl's ripple grid, kept across frames: shared so it starts flat from here.
            MTLTextureDescriptor* ripple = [MTLTextureDescriptor new];
            ripple.textureType = MTLTextureType3D;
            ripple.pixelFormat = MTLPixelFormatRGBA32Float;
            ripple.width = RIPPLE_SIZE;
            ripple.height = RIPPLE_SIZE;
            ripple.depth = 2;
            ripple.storageMode = MTLStorageModeShared;
            ripple.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
            const std::vector<float> flat(size_t(RIPPLE_SIZE) * RIPPLE_SIZE * 8, 0.f);
            mRippleTarget = [mDevice newTextureWithDescriptor:ripple];
            [mRippleTarget replaceRegion:MTLRegionMake3D(0, 0, 0, RIPPLE_SIZE, RIPPLE_SIZE, 2) mipmapLevel:0 slice:0 withBytes:flat.data()
                               bytesPerRow:RIPPLE_SIZE * 16 bytesPerImage:RIPPLE_SIZE * RIPPLE_SIZE * 16];
            mMemoryBudget.reserveAnyway(MemoryCategory::RenderTargets, uint64_t(RIPPLE_SIZE) * RIPPLE_SIZE * 32);
        }
        mSelectionMask = createTarget(MTLPixelFormatRGBA8Unorm, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead, width, height, 4, "selection mask");
        mSelectionTiles = createTarget(MTLPixelFormatR32Uint, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite, (width + SELECTION_TILE - 1) / SELECTION_TILE,
                                       (height + SELECTION_TILE - 1) / SELECTION_TILE, 4, "selection tiles");
        mBloomTarget = createTarget(MTLPixelFormatRGBA16Float, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite, bloomAtlasWidth(width), bloomAtlasHeight(height), 8, "bloom atlas");
        if (!mSceneColorTarget || !mSelectionMask || !mSelectionTiles || !mBloomTarget || !createMacOITTargets(width, height))
        {
            return false;
        }

        if (mScenePyramid)
        {
            mRetiredBuffers.push_back({ mScenePyramid, mFrame + FRAMES_IN_FLIGHT + 1, MemoryCategory::RenderTargets });
        }
        uint32_t offsets[PYRAMID_MAX_LEVELS];
        uint32_t levels = 0;
        const uint64_t pyramidBytes = uint64_t(pyramidLayout(width, height, offsets, levels)) * sizeof(float);
        mScenePyramid = createSceneBuffer(pyramidBytes, MemoryCategory::RenderTargets, "depth pyramid", true);
        if (mResolveTiles)
        {
            mRetiredBuffers.push_back({ mResolveTiles, mFrame + FRAMES_IN_FLIGHT + 1, MemoryCategory::RenderTargets });
        }
        mResolveTiles = createSceneBuffer(resolveTilesBytes(width, height), MemoryCategory::RenderTargets, "resolve tiles", true);
        // The water's planar reflection (asrProbes.glsl's PlanarRef): the probes' capture
        // targets at half the screen's size, and the buffer their light goes to.
        {
            static const MTLPixelFormat formats[PROBE_PLANES + 1] = { MTLPixelFormatRGBA8Unorm, MTLPixelFormatRGBA8Unorm, MTLPixelFormatR32Float,
                                                                      MTLPixelFormatDepth32Float };
            mPlanarWidth = (width + 1) / 2;
            mPlanarHeight = (height + 1) / 2;
            for (uint32_t i = 0; i <= PROBE_PLANES; ++i)
            {
                // Arrays of one: the probes' vertex shader picks a layer.
                const uint64_t bytes = uint64_t(mPlanarWidth) * mPlanarHeight * 4;
                mMemoryBudget.reserveAnyway(MemoryCategory::RenderTargets, bytes);
                mSceneTargetBytes += bytes;
                MTLTextureDescriptor* target = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:formats[i] width:mPlanarWidth height:mPlanarHeight mipmapped:NO];
                target.textureType = MTLTextureType2DArray;
                target.arrayLength = 1;
                target.storageMode = MTLStorageModePrivate;
                target.usage = i == PROBE_PLANES ? MTLTextureUsageRenderTarget : MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
                mPlanarTargets[i] = [mDevice newTextureWithDescriptor:target];
                if (i < PROBE_PLANES)
                {
                    mPlanarViews[i] = [mPlanarTargets[i] newTextureViewWithPixelFormat:formats[i] textureType:MTLTextureType2D levels:NSMakeRange(0, 1) slices:NSMakeRange(0, 1)];
                }
            }
            if (mPlanarWork)
            {
                mRetiredBuffers.push_back({ mPlanarWork, mFrame + FRAMES_IN_FLIGHT + 1, MemoryCategory::RenderTargets });
            }
            mPlanarWork = createSceneBuffer(uint64_t(mPlanarWidth) * mPlanarHeight * 8, MemoryCategory::RenderTargets, "water reflection", true);
        }
        if (mLightMasks)
        {
            mRetiredBuffers.push_back({ mLightMasks, mFrame + FRAMES_IN_FLIGHT + 1, MemoryCategory::RenderTargets });
        }
        mLightMasks = createSceneBuffer(uint64_t(lightTilesAcross(width)) * lightTilesAcross(height) * LIGHT_WORDS * sizeof(uint32_t),
                                        MemoryCategory::RenderTargets, "light tiles", true);
        return recreateOcclusionTargets() && mVisibilityTarget && mDepthTarget && mContactMask && mSunShadowScreen && mSunShadowBlur && mRefractionTarget && mScenePyramid && mResolveTiles &&
               mLightMasks && mRefractionDummy;
    }

    // Frames still running may read the old table, so it stays until they are done.
    bool growTable(id<MTLBlitCommandEncoder> blit, uint32_t table, uint64_t bytes, bool preserve = true)
    {
        id<MTLBuffer> grown = createSceneBuffer(bytes, MemoryCategory::Geometry, "scene table", true);
        if (!grown)
        {
            return false;
        }
        if (preserve) memset(grown.contents, 0, bytes);
        if (mSceneTables[table])
        {
            if (preserve)
                [blit copyFromBuffer:mSceneTables[table] sourceOffset:0 toBuffer:grown destinationOffset:0 size:std::min<uint64_t>(mSceneTables[table].length, bytes)];
            mRetiredBuffers.push_back({ mSceneTables[table], mFrame + FRAMES_IN_FLIGHT + 1, MemoryCategory::Geometry });
        }
        mSceneTables[table] = grown;
        return true;
    }

    bool growList(id<MTLBuffer> __strong& list, uint64_t bytes, const char* what, bool slack = true)
    {
        // Lists are regenerated each frame; reclaim large unused tails after a crowd leaves.
        // The shadow pool is sized with its own steps (SceneStore::noteShadowDemand()).
        const uint64_t wanted = slack ? listBytesWithSlack(bytes) : bytes;
        if (list && listBufferFits(list.length, bytes, wanted))
        {
            return true;
        }
        if (list)
        {
            mRetiredBuffers.push_back({ list, mFrame + FRAMES_IN_FLIGHT + 1, MemoryCategory::Geometry });
        }
        list = createSceneBuffer(wanted, MemoryCategory::Geometry, what, true);
        return list != nil;
    }

    // Applies this frame's scene changes, and fills in the view.
    bool passUpload()
    {
        const uint32_t slot = mRecordSlot;
        if (mShadowReset)
        {
            // New maps hold nothing: no view is valid, so every cascade is redrawn. Here, the
            // first pass, as the skin bind reads the last cascades before the fit (audit S9).
            id<MTLBlitCommandEncoder> clear = [mRecordCommands blitCommandEncoder];
            [clear waitForFence:mSceneFence];
            [clear fillBuffer:mShadowViews range:NSMakeRange(0, sizeof(GpuShadowViews)) value:0];
            [clear updateFence:mSceneFence];
            [clear endEncoding];
            mShadowReset = false;
        }
        while (!mRetiredBuffers.empty() && mRetiredBuffers.front().frame <= mFrame)
        {
            releaseSceneBuffer(mRetiredBuffers.front().buffer, mRetiredBuffers.front().category);
            mRetiredBuffers.pop_front();
        }

        mSceneStore.update(mScene, *this, mFrame, mUploadBytesPerFrame, mRecordTime);

        id<MTLBlitCommandEncoder> blit = beginBlit();
        for (uint32_t i = 0; i < SCENE_TABLES; ++i)
        {
            const uint64_t bytes = mSceneStore.tableCapacity(SceneTable(i));
            const bool positions = SceneTable(i) == SceneTable::SkinnedPositions;
            const bool resize = bytes != mSceneTables[i].length || (positions && mSceneStore.positionsCompacted());
            if (resize && !growTable(blit, i, bytes, !positions))
            {
                [blit endEncoding];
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
            [blit endEncoding];
            return false;
        }

        uint64_t stagingBytes = 0;
        for (const SceneWrite& write : mSceneStore.writes())
        {
            stagingBytes += (write.bytes + UPLOAD_ALIGNMENT - 1) / UPLOAD_ALIGNMENT * UPLOAD_ALIGNMENT;
        }
        // This slot's frame has finished, so last time's overflow buffer is free to go.
        if (mSceneOverflow[slot])
        {
            mMemoryBudget.release(MemoryCategory::Staging, mSceneOverflow[slot].length);
            mSceneOverflow[slot] = nil;
        }
        id<MTLBuffer> stagingBuffer = mSceneStaging[slot];
        if (stagingBytes > stagingBuffer.length)
        {
            // The store keeps a frame's writes to the slot's size, past it only by one item
            // larger than what was left. That frame borrows a buffer of its own, counted even
            // past the budget: textures give way, and the renderer never stops for it.
            mMemoryBudget.reserveAnyway(MemoryCategory::Staging, stagingBytes);
            mSceneOverflow[slot] = [mDevice newBufferWithLength:stagingBytes options:MTLResourceStorageModeShared];
            if (!mSceneOverflow[slot])
            {
                mMemoryBudget.release(MemoryCategory::Staging, stagingBytes);
                mError = "cannot create a scene staging overflow buffer";
                [blit endEncoding];
                return false;
            }
            stagingBuffer = mSceneOverflow[slot];
            fprintf(stderr, "asrenderer: frame %llu, scene staging overflow of %llu KB\n", (unsigned long long)mFrame,
                    (unsigned long long)(stagingBytes / 1024));
        }

        uint64_t offset = 0;
        uint8_t* staging = static_cast<uint8_t*>(stagingBuffer.contents);
        const uint8_t* tableBytes = mSceneStore.tableBytes().data();
        for (const SceneWrite& write : mSceneStore.writes())
        {
            id<MTLBuffer> target = write.table != SceneTable::Count ? mSceneTables[uint32_t(write.table)] : mSceneChunks[write.chunk];
            memcpy(staging + offset, write.data ? write.data : tableBytes + write.source, write.bytes);
            [blit copyFromBuffer:stagingBuffer sourceOffset:offset toBuffer:target destinationOffset:write.offset size:write.bytes];
            offset += (write.bytes + UPLOAD_ALIGNMENT - 1) / UPLOAD_ALIGNMENT * UPLOAD_ALIGNMENT;
        }

        [blit copyFromBuffer:mSceneCountsTemplate sourceOffset:0 toBuffer:mSceneCounts destinationOffset:0 size:sizeof(GpuSceneCounts)];
        [blit updateFence:mSceneFence];
        [blit endEncoding];

        GpuSceneView view{};
        fillSceneView(view, *mRecordCamera, mHasPyramid ? &mPyramidCamera : nullptr, mSceneWidth, mSceneHeight);
        mSceneStore.fillView(view);
        mMeshParts = meshDrawParts(view);
        view.skinAudit = mGraph.isRunning(PassAuditCull) ? 1 : 0;
        for (uint32_t table = SCENE_FIRST_SKIN_TABLE; table < SCENE_TABLES; ++table)
        {
            view.skinTables[table - SCENE_FIRST_SKIN_TABLE] = addressOf(mSceneTables[table]);
        }
        view.time = sceneTime(mRecordTime);
        view.feedback = mFeedbackValue;
        view.debugView = mRecordCamera->debugView;
        view.atmosphere = addressOf(mSceneViews[slot]) + sizeof(GpuSceneView);
        view.exposure = addressOf(mSky.exposure);
        view.resolveTiles = addressOf(mResolveTiles);
        // INSTANCE_TABLE_WORDS per instance, in tables of mInstanceWords: the LODs, kept between
        // frames, the proposed ones, and the shadow reach. A larger buffer starts unknown.
        if (!mInstanceLods || view.instanceEnd > mInstanceWords)
        {
            if (mInstanceLods)
            {
                mRetiredBuffers.push_back({ mInstanceLods, mFrame + FRAMES_IN_FLIGHT + 1, MemoryCategory::Geometry });
            }
            mInstanceWords = 4096;
            while (mInstanceWords < view.instanceEnd)
            {
                mInstanceWords *= 2;
            }
            mInstanceLods = createSceneBuffer(INSTANCE_TABLE_WORDS * uint64_t(mInstanceWords) * sizeof(uint32_t), MemoryCategory::Geometry, "instance LODs", true);
            if (!mInstanceLods)
            {
                return false;
            }
            mLodReset = true;
        }
        view.instanceLods = addressOf(mInstanceLods);
        view.lodProposals = view.instanceLods + uint64_t(mInstanceWords) * sizeof(uint32_t);
        view.shadowReach = view.instanceLods + 2 * uint64_t(mInstanceWords) * sizeof(uint32_t);
        view.contactShadows = addressOf(mContactShadows);
        mSceneStore.probes().setLimits(mRecordSky.probeCount, mRecordSky.probeAutomatic);
        GpuProbes& probesOut = *static_cast<GpuProbes*>(mProbeViews[slot].contents);
        mProbeFrame = mSceneStore.probes().prepare(mRecordCamera->position, mRecordSky.sunDirection, mRecordSky.moonDirection, addressOf(mProbeWork), probesOut);
        // The water's planar reflection: water in view, the camera above the plane of its region.
        const float plane = mRecordSky.waterHeights[SkyInput::WATER_GRID * SkyInput::WATER_GRID / 2];
        mPlanarOn = mWaterVisible && mPlanarWork != nil && mRecordCamera->position[2] > plane + 0.05f;
        view.waterGate = mWaterGate;
        probesOut.gridOrigin[3] = plane;
        probesOut.planar = mPlanarOn ? addressOf(mPlanarWork) : 0;
        view.probes = addressOf(mProbeViews[slot]);
        // Projector shadows from RenderShadowDetail 2, as OpenGL's.
        const bool localShadows = mShadowCascades != 0 && mShadowDetail >= 2;
        mLightCount = prepareLights(mSceneStore.lights(), *mRecordCamera, mRecordSky.lightCount, mSceneWidth, mSceneHeight, addressOf(mLightMasks),
                                    *static_cast<GpuLights*>(mLightViews[slot].contents), &mLightAtlas, localShadows ? mShadowSize : 0, mProjectorShadows);
        const uint32_t localViews = static_cast<GpuLights*>(mLightViews[slot].contents)->shadowCount;
        const uint32_t localDue = localViews == 0 ? 0u : (((1u << localViews) - 1u) << SHADOW_CASCADES);
        view.lights = addressOf(mLightViews[slot]);
        fillShadowView(view, mShadowCascades, mShadowSize, mShadowDistance, addressOf(mShadowViews), addressOf(mShadowLists));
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
        view.shadowDirtyCount = mShadowUpdate ? fillShadowDirty(mShadowGathered, mShadowGatheredRebake, static_cast<float*>(mShadowDirty[slot].contents)) : 0;
        view.shadowDirty = addressOf(mShadowDirty[slot]);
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
        atmosphere.waterSpectrum = mWaterVisible && mSpectrumWork ? addressOf(mSpectrumWork) : 0; // advanced before Mac OIT
        prepareWaterBed(atmosphere);
        atmosphere.waterFroth = mWaterFroth;
        mUpdateImpacts = mWaterMoving && advanceImpacts(atmosphere, mRecordSky.waterTime, mRecordCamera->position, mRippleClock);
        mRippleSteps = atmosphere.rippleSteps;
        // The exclusion triangles, as float4 positions (asrWaterExclusionV.glsl).
        mWaterExclusionTriangles = 0;
        if (mWaterVisible && !mRecordSky.waterExclusion.empty())
        {
            const uint32_t triangles = std::min(uint32_t(mRecordSky.waterExclusion.size() / 9), SkyInput::WATER_EXCLUSION_TRIANGLES);
            const uint64_t bytes = uint64_t(triangles) * 3 * 16;
            id<MTLBuffer> __strong& buffer = mWaterExclusion[slot];
            if (buffer && buffer.length < bytes)
            {
                mMemoryBudget.release(MemoryCategory::Staging, buffer.length);
                buffer = nil;
            }
            if (!buffer)
            {
                buffer = createSceneBuffer(std::max<uint64_t>(bytes, 64 * 1024), MemoryCategory::Staging, "water exclusion");
            }
            if (buffer)
            {
                float* out = static_cast<float*>(buffer.contents);
                const float* in = mRecordSky.waterExclusion.data();
                for (uint32_t v = 0; v < triangles * 3; ++v)
                {
                    out[v * 4 + 0] = in[v * 3 + 0];
                    out[v * 4 + 1] = in[v * 3 + 1];
                    out[v * 4 + 2] = in[v * 3 + 2];
                    out[v * 4 + 3] = 1.f;
                }
                mWaterExclusionTriangles = triangles;
            }
        }
        invalidateAtmosphereTables(mGraph, atmosphere, mAtmosphereTables);
        atmosphere.stars = prepareStars(slot);
        atmosphere.starCount = mSky.starCount;
        memcpy(mSceneViews[slot].contents, &view, sizeof(view));
        memcpy(static_cast<char*>(mSceneViews[slot].contents) + sizeof(view), &atmosphere, sizeof(atmosphere));

        mScenePush = ScenePush{};
        mScenePush.view = addressOf(mSceneViews[slot]);
        mScenePush.instances = addressOf(mSceneTables[uint32_t(SceneTable::Instances)]);
        mScenePush.geometries = addressOf(mSceneTables[uint32_t(SceneTable::Geometries)]);
        mScenePush.clusters = addressOf(mSceneTables[uint32_t(SceneTable::Clusters)]);
        mScenePush.materials = addressOf(mSceneTables[uint32_t(SceneTable::Materials)]);
        mScenePush.visible = addressOf(mSceneVisible);
        mScenePush.counts = addressOf(mSceneCounts);
        mScenePush.retest = addressOf(mSceneRetest);
        mScenePush.skinWork = addressOf(mSceneSkinWork);
        mScenePush.pyramid = addressOf(mScenePyramid);
        mScenePush.groups = addressOf(mSceneGroups);
        mScenePush.feedback = addressOf(mTextureFeedback);
        mScenePush.terrains = addressOf(mSceneTables[uint32_t(SceneTable::Terrains)]);
        mScenePush.macoit = addressOf(mMacOIT.state);
        return true;
    }

    bool passCull(uint32_t phase)
    {
        id<MTLComputeCommandEncoder> cull = beginCompute();
        [cull setComputePipelineState:mCullPipeline];
        mScenePush.phase = phase;
        [cull setBytes:&mScenePush length:sizeof(mScenePush) atIndex:PUSH_CONSTANT_BUFFER];
        if (phase == CULL_LATE)
        {
            [cull dispatchThreadgroupsWithIndirectBuffer:mSceneCounts indirectBufferOffset:offsetof(GpuSceneCounts, retest)
                                   threadsPerThreadgroup:MTLSizeMake(CULL_GROUP_SIZE, 1, 1)];
        }
        else if (phase == CULL_GROUPS_SHADOW)
        {
            [cull dispatchThreadgroupsWithIndirectBuffer:mSceneCounts indirectBufferOffset:offsetof(GpuSceneCounts, shadowGroups)
                                   threadsPerThreadgroup:MTLSizeMake(CULL_GROUP_SIZE, 1, 1)];
        }
        else if (phase == CULL_GROUPS_MOVING)
        {
            [cull dispatchThreadgroupsWithIndirectBuffer:mSceneCounts indirectBufferOffset:offsetof(GpuSceneCounts, shadowMovingGroups)
                                   threadsPerThreadgroup:MTLSizeMake(CULL_GROUP_SIZE, 1, 1)];
        }
        else if (phase == CULL_LAYOUT_STATIC || phase == CULL_LAYOUT_MOVING)
        {
            [cull dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(CULL_GROUP_SIZE, 1, 1)];
        }
        else if (phase == CULL_LOD || phase == CULL_MOVING || phase == CULL_REACH_STATIC || phase == CULL_REACH_MOVING)
        {
            if (mSceneInstanceEnd != 0)
            {
                [cull dispatchThreadgroups:MTLSizeMake((mSceneInstanceEnd + CULL_GROUP_SIZE - 1) / CULL_GROUP_SIZE, 1, 1)
                     threadsPerThreadgroup:MTLSizeMake(CULL_GROUP_SIZE, 1, 1)];
            }
        }
        else if (phase >= CULL_GROUPS_EARLY)
        {
            const uint32_t work = phase == CULL_GROUPS_LATE ? 1 : 0;
            [cull dispatchThreadgroupsWithIndirectBuffer:mSceneCounts
                                    indirectBufferOffset:offsetof(GpuSceneCounts, groups) + work * sizeof(GpuWorkCount)
                                   threadsPerThreadgroup:MTLSizeMake(CULL_GROUP_SIZE, 1, 1)];
        }
        else if (mSceneInstanceEnd != 0) // an empty dispatch is an error to Metal's validation
        {
            [cull dispatchThreadgroups:MTLSizeMake((mSceneInstanceEnd + CULL_GROUP_SIZE - 1) / CULL_GROUP_SIZE, 1, 1)
                 threadsPerThreadgroup:MTLSizeMake(CULL_GROUP_SIZE, 1, 1)];
        }
        [cull updateFence:mSceneFence];
        [cull endEncoding];
        return true;
    }

    bool passSkin(uint32_t phase)
    {
        const uint32_t threads = mSceneStore.skinThreads(phase);
        if (threads == 0)
        {
            return true; // an empty dispatch is an error to Metal's validation
        }
        id<MTLComputeCommandEncoder> skin = beginCompute();
        [skin setComputePipelineState:mSkinPipeline];
        mScenePush.phase = phase;
        [skin setBytes:&mScenePush length:sizeof(mScenePush) atIndex:PUSH_CONSTANT_BUFFER];
        const int32_t work = skinWorkOf(phase, mGraph.isRunning(PassAuditCull));
        if (work >= 0)
        {
            [skin dispatchThreadgroupsWithIndirectBuffer:mSceneCounts
                                    indirectBufferOffset:offsetof(GpuSceneCounts, skinWork) + work * sizeof(GpuWorkCount)
                                   threadsPerThreadgroup:MTLSizeMake(SKIN_BLOCK, 1, 1)];
        }
        else
        {
            [skin dispatchThreadgroups:MTLSizeMake((threads + SKIN_BLOCK - 1) / SKIN_BLOCK, 1, 1) threadsPerThreadgroup:MTLSizeMake(SKIN_BLOCK, 1, 1)];
        }
        [skin updateFence:mSceneFence];
        [skin endEncoding];
        return true;
    }

    // Three runs of the vertex block range, one per skin phase: see GpuSceneCounts::skinWork.
    uint64_t skinWorkBytes() const
    {
        return 3ull * std::max<uint64_t>(mSceneStore.skinThreads(SKIN_VERTICES) / SKIN_BLOCK, 1) * sizeof(uint32_t);
    }

    // Mesh-shader draws: their grid dimensions from the culls' counts
    // (asrMeshArgumentsC.glsl), in a compute encoder before the draw's. The draw's encoder
    // takes the pass's timer samples.
    void prepareMeshDraws()
    {
        id<MTLComputeCommandEncoder> arguments = beginCompute(false, false);
        [arguments setComputePipelineState:mMeshArgumentsPipeline];
        [arguments setBytes:&mScenePush length:sizeof(mScenePush) atIndex:PUSH_CONSTANT_BUFFER];
        [arguments dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        [arguments updateFence:mSceneFence];
        [arguments endEncoding];
    }

    // What a visibility or shadow draw waits for: its vertices', or its mesh threadgroups', reads.
    MTLRenderStages drawStages() const
    {
        return mMeshShaders ? MTLRenderStageVertex | MTLRenderStageObject | MTLRenderStageMesh : MTLRenderStageVertex;
    }

    // One list's draw (mScenePush.list): a mesh-shader draw of meshDraws[meshPhase][list], or
    // the vertex path's.
    void drawList(id<MTLRenderCommandEncoder> draw, uint64_t arguments, uint32_t meshPhase)
    {
        const uint32_t list = mScenePush.list;
        if (mMeshShaders)
        {
            // Only a list with room for more than one draw may hold has other parts.
            const uint32_t parts = mMeshParts.count(meshPhase, list);
            for (uint32_t part = 0; part < parts; ++part)
            {
                mScenePush.list = meshDrawPush(list, part);
                [draw setMeshBytes:&mScenePush length:sizeof(mScenePush) atIndex:PUSH_CONSTANT_BUFFER];
                [draw drawMeshThreadgroupsWithIndirectBuffer:mSceneCounts
                                        indirectBufferOffset:meshDrawOffset(meshPhase, list, part)
                                 threadsPerObjectThreadgroup:MTLSizeMake(1, 1, 1)
                                   threadsPerMeshThreadgroup:MTLSizeMake(64, 1, 1)];
            }
            mScenePush.list = list;
        }
        else
        {
            [draw setVertexBytes:&mScenePush length:sizeof(mScenePush) atIndex:PUSH_CONSTANT_BUFFER];
            [draw drawPrimitives:MTLPrimitiveTypeTriangle indirectBuffer:mSceneCounts indirectBufferOffset:arguments + list * sizeof(GpuDrawArguments)];
        }
    }

    bool passDraw(id<MTLTexture> color, uint64_t argumentsOffset, bool loadColor, bool loadDepth)
    {
        // The mesh shader finds a late list's start itself (phase 1): see asrSceneVisibilityMesh.glsl.
        const uint32_t meshPhase = argumentsOffset == offsetof(GpuSceneCounts, late) ? MESH_DRAWS_LATE : MESH_DRAWS_EARLY;
        const uint32_t phaseBefore = mScenePush.phase; // restored for the passes after
        if (mMeshShaders)
        {
            prepareMeshDraws();
            mScenePush.phase = meshPhase;
        }
        MTLRenderPassDescriptor* pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = color;
        pass.colorAttachments[0].loadAction = loadColor ? MTLLoadActionLoad : MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        pass.colorAttachments[0].clearColor = MTLClearColorMake(double(VISIBILITY_EMPTY), 0.0, 0.0, 0.0);
        pass.depthAttachment.texture = mDepthTarget;
        pass.depthAttachment.loadAction = loadDepth ? MTLLoadActionLoad : MTLLoadActionClear;
        pass.depthAttachment.storeAction = MTLStoreActionStore;
        pass.depthAttachment.clearDepth = 0.0; // reversed depth: 0 is far away
        attachPassSamples(pass);

        id<MTLRenderCommandEncoder> draw = [mRecordCommands renderCommandEncoderWithDescriptor:pass];
        draw.label = passLabel();
        [draw waitForFence:mSceneFence beforeStages:drawStages()];
        [draw setDepthStencilState:mDepthState];
        [draw setFrontFacingWinding:MTLWindingCounterClockwise];
        [draw setFragmentBuffer:mArguments[mRecordSlot] offset:0 atIndex:0];
        for (uint32_t kind = 0; kind < SCENE_OPAQUE_KINDS; ++kind) // blended kinds are Mac OIT's
        {
            [draw setRenderPipelineState:(kind & 2) ? mMaskedPipeline : mVisibilityPipeline];
            [draw setCullMode:(kind & 1) ? MTLCullModeNone : MTLCullModeBack];
            for (uint32_t bucket = 0; bucket < CLUSTER_BUCKETS; ++bucket)
            {
                mScenePush.list = sceneList(kind, bucket);
                drawList(draw, argumentsOffset, meshPhase);
            }
        }
        mScenePush.phase = phaseBefore;
        [draw updateFence:mSceneFence afterStages:MTLRenderStageFragment];
        [draw endEncoding];
        return true;
    }

    bool passShadowFit()
    {
        id<MTLComputeCommandEncoder> fit = beginCompute();
        [fit setComputePipelineState:mShadowFitPipeline];
        [fit setBytes:&mScenePush length:sizeof(mScenePush) atIndex:PUSH_CONSTANT_BUFFER];
        [fit dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(128, 1, 1)];
        [fit updateFence:mSceneFence];
        [fit endEncoding];
        return true;
    }

    // The working map, every cascade's layer: depth clamp keeps casters beyond the light side.
    id<MTLRenderCommandEncoder> beginShadowPass(bool load)
    {
        MTLRenderPassDescriptor* pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.depthAttachment.texture = mSunShadow;
        pass.depthAttachment.loadAction = load ? MTLLoadActionLoad : MTLLoadActionDontCare;
        pass.depthAttachment.storeAction = MTLStoreActionStore;
        pass.renderTargetArrayLength = SHADOW_LAYERS;
        attachPassSamples(pass);
        id<MTLRenderCommandEncoder> draw = [mRecordCommands renderCommandEncoderWithDescriptor:pass];
        draw.label = passLabel();
        [draw waitForFence:mSceneFence beforeStages:drawStages()];
        [draw setDepthClipMode:MTLDepthClipModeClamp];
        [draw setCullMode:MTLCullModeNone]; // OpenGL's shadows cast from both sides
        [draw setFragmentBuffer:mArguments[mRecordSlot] offset:0 atIndex:0];
        return draw;
    }

    // The cache shifted into the working map, dirty tiles emptied (asrShadowShiftF.glsl).
    // Only the cascades due this frame (asrShadowShiftV.glsl): the others keep their maps,
    // moving casters included.
    bool passShadowShift()
    {
        if (mShadowDue == 0)
        {
            return true;
        }
        id<MTLRenderCommandEncoder> draw = beginShadowPass(mShadowDue != (1u << SHADOW_CASCADES) - 1u);
        [draw setRenderPipelineState:mShadowShiftPipeline];
        [draw setDepthStencilState:mShadowShiftDepthState];
        [draw setVertexBytes:&mScenePush length:sizeof(mScenePush) atIndex:PUSH_CONSTANT_BUFFER];
        [draw setFragmentBytes:&mScenePush length:sizeof(mScenePush) atIndex:PUSH_CONSTANT_BUFFER];
        [draw setFragmentTexture:mShadowCache atIndex:8];
        [draw drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6 instanceCount:MAX_SHADOW_VIEWS]; // a quad per view
        [draw updateFence:mSceneFence afterStages:MTLRenderStageFragment];
        [draw endEncoding];
        return true;
    }

    // Every shadow view in one draw per list: the vertex shader picks each entry's layer.
    // Static casters into dirty tiles, or moving ones on top (SHADOW_DRAW_*).
    bool passShadowDraw(uint32_t phase)
    {
        if (!mShadowUpdate)
        {
            return true; // no cascade due: every map stays as drawn, moving casters included
        }
        if (mMeshShaders)
        {
            prepareMeshDraws();
        }
        id<MTLRenderCommandEncoder> draw = beginShadowPass(true);
        [draw setDepthStencilState:mShadowDepthState];
        // Casters move away from the light (depth 1) by their slope (asrShadow.glsl's bias).
        [draw setDepthBias:0.f slopeScale:-SHADOW_SLOPE_BIAS clamp:0.f];
        mScenePush.phase = phase;
        const uint64_t arguments = phase == SHADOW_DRAW_MOVING ? offsetof(GpuSceneCounts, shadowMoving) : offsetof(GpuSceneCounts, shadow);
        const uint32_t meshPhase = phase == SHADOW_DRAW_MOVING ? MESH_DRAWS_SHADOW_MOVING : MESH_DRAWS_SHADOW;
        // Kinds with holes, masked and blended, are alpha tested (asrShadowAlpha.glsl).
        for (uint32_t kind = 0; kind < SCENE_KINDS; ++kind)
        {
            const bool solid = kind < SCENE_OPAQUE_KINDS && (kind & 2) == 0;
            [draw setRenderPipelineState:solid ? mShadowPipeline : mShadowMaskedPipeline];
            for (uint32_t bucket = 0; bucket < CLUSTER_BUCKETS; ++bucket)
            {
                mScenePush.list = sceneList(kind, bucket);
                // The fragment stages read it too: texture demand.
                [draw setFragmentBytes:&mScenePush length:sizeof(mScenePush) atIndex:PUSH_CONSTANT_BUFFER];
                drawList(draw, arguments, meshPhase);
            }
        }
        [draw updateFence:mSceneFence afterStages:MTLRenderStageFragment];
        [draw endEncoding];
        return true;
    }

    // The working map, static casters drawn, becomes next frame's cache.
    bool passShadowStore()
    {
        if (!mShadowUpdate)
        {
            return true;
        }
        id<MTLBlitCommandEncoder> copy = [mRecordCommands blitCommandEncoder];
        [copy waitForFence:mSceneFence];
        // The due cascades' dirty tiles are drawn: their marks start from none. The others'
        // marks wait for their own update, and their working maps, which hold moving casters
        // too, never reach the cache.
        for (uint32_t c = 0; c < SHADOW_CASCADES; ++c)
        {
            if ((mShadowDue & (1u << c)) == 0)
            {
                continue;
            }
            constexpr uint64_t cascadeBytes = sizeof(GpuShadowViews::dirty[0]); // its SHADOW_TILES rows
            [copy fillBuffer:mShadowViews range:NSMakeRange(offsetof(GpuShadowViews, dirty) + c * cascadeBytes, cascadeBytes) value:0];
            [copy copyFromTexture:mSunShadow sourceSlice:c sourceLevel:0 toTexture:mShadowCache destinationSlice:c destinationLevel:0
                       sliceCount:1 levelCount:1];
        }
        // Local maps: their squares only (prepareLights() placed them this frame).
        const uint32_t cell = mShadowSize / SHADOW_LOCAL_CELLS;
        for (const LightShadowAtlas::Slot& slot : mLightAtlas.slots)
        {
            constexpr uint64_t viewBytes = sizeof(GpuShadowViews::dirty[0]);
            [copy fillBuffer:mShadowViews range:NSMakeRange(offsetof(GpuShadowViews, dirty) + slot.view * viewBytes, viewBytes) value:0];
            const MTLOrigin origin = MTLOriginMake(slot.cellX * cell, slot.cellY * cell, 0);
            [copy copyFromTexture:mSunShadow sourceSlice:SHADOW_CASCADES + slot.layer sourceLevel:0 sourceOrigin:origin
                       sourceSize:MTLSizeMake(slot.cells * cell, slot.cells * cell, 1) toTexture:mShadowCache
                 destinationSlice:SHADOW_CASCADES + slot.layer destinationLevel:0 destinationOrigin:origin];
        }
        [copy updateFence:mSceneFence];
        [copy endEncoding];
        return true;
    }

    bool passPyramid(bool final)
    {
        id<MTLComputeCommandEncoder> encoder = beginCompute();
        [encoder setComputePipelineState:mPyramidPipeline];
        [encoder setTexture:mDepthTarget atIndex:3];
        mScenePush.list = final ? PYRAMID_FINAL : 0;
        for (uint32_t source = 0; source < mPyramidLevels; source += PYRAMID_LEVELS_PER_DISPATCH)
        {
            if (source != 0)
            {
                [encoder memoryBarrierWithScope:MTLBarrierScopeBuffers];
            }
            mScenePush.phase = source;
            [encoder setBytes:&mScenePush length:sizeof(mScenePush) atIndex:PUSH_CONSTANT_BUFFER];
            const uint32_t coarsest = source + PYRAMID_LEVELS_PER_DISPATCH;
            [encoder dispatchThreadgroups:MTLSizeMake((pyramidLevelSize(mSceneWidth, coarsest) + PYRAMID_GROUP_SIZE - 1) / PYRAMID_GROUP_SIZE,
                                                      (pyramidLevelSize(mSceneHeight, coarsest) + PYRAMID_GROUP_SIZE - 1) / PYRAMID_GROUP_SIZE, 1)
                    threadsPerThreadgroup:MTLSizeMake(PYRAMID_GROUP_SIZE, PYRAMID_GROUP_SIZE, 1)];
        }
        [encoder updateFence:mSceneFence];
        [encoder endEncoding];
        return true;
    }

    // The maps' shadow per opaque pixel, over the resolve's surface and terrain tiles.
    bool passSunShadow()
    {
        id<MTLComputeCommandEncoder> shadow = beginCompute();
        [shadow setBuffer:mArguments[mRecordSlot] offset:0 atIndex:0];
        [shadow setBytes:&mScenePush length:sizeof(mScenePush) atIndex:PUSH_CONSTANT_BUFFER];
        [shadow setTexture:mVisibilityTarget atIndex:0];
        [shadow setTexture:mContactMask atIndex:1]; // storeSunShadow(): unbound, it read 0 and shadowed every sunlit pixel in its range
        [shadow setTexture:mDepthTarget atIndex:3];
        [shadow setTexture:mSunShadow atIndex:20]; // asrShadow.glsl
        [shadow setTexture:mSunShadowScreen atIndex:21];
        [shadow setTexture:mSurfaceNormals atIndex:25];
        for (uint32_t kind = 1; kind < RESOLVE_KINDS; ++kind) // RESOLVE_KIND_SURFACE, RESOLVE_KIND_TERRAIN
        {
            [shadow setComputePipelineState:mSunShadowPipelines[kind - 1]];
            [shadow dispatchThreadgroupsWithIndirectBuffer:mResolveTiles indirectBufferOffset:kind * 16
                                     threadsPerThreadgroup:MTLSizeMake(RESOLVE_GROUP_SIZE, RESOLVE_GROUP_SIZE, 1)];
        }
        [shadow updateFence:mSceneFence];
        [shadow endEncoding];
        return true;
    }

    // The disc's grain blurred (asrSunShadowBlurC.glsl): along x into the blur image, then y back.
    bool passSunShadowBlur()
    {
        id<MTLComputeCommandEncoder> blur = beginCompute();
        [blur setComputePipelineState:mSunShadowBlurPipeline];
        [blur setTexture:mDepthTarget atIndex:3];
        [blur setTexture:mSunShadowScreen atIndex:21];
        [blur setTexture:mSunShadowBlur atIndex:22];
        const MTLSize groups = MTLSizeMake((mSunShadowScreen.width + 7) / 8, (mSunShadowScreen.height + 7) / 8, 1);
        for (uint32_t phase = 0; phase < 2; ++phase)
        {
            if (phase == 1)
            {
                [blur memoryBarrierWithScope:MTLBarrierScopeTextures];
            }
            mScenePush.phase = phase;
            [blur setBytes:&mScenePush length:sizeof(mScenePush) atIndex:PUSH_CONSTANT_BUFFER];
            [blur dispatchThreadgroups:groups threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        }
        mScenePush.phase = 0;
        [blur updateFence:mSceneFence];
        [blur endEncoding];
        return true;
    }

    // asrAmbientOcclusionC.glsl: measured, then blurred along x into the blur image and y back.
    bool passAmbientOcclusion()
    {
        if (mAOLayout == 0)
        {
            return true;
        }
        id<MTLComputeCommandEncoder> occlusion = beginCompute();
        [occlusion setComputePipelineState:mAmbientOcclusionPipeline];
        [occlusion setTexture:mDepthTarget atIndex:3];
        [occlusion setTexture:mSurfaceNormals atIndex:25];
        [occlusion setTexture:mAmbientOcclusion atIndex:26];
        [occlusion setTexture:mAmbientOcclusionBlur atIndex:27];
        const MTLSize groups = MTLSizeMake((mAmbientOcclusion.width + 7) / 8, (mAmbientOcclusion.height + 7) / 8, 1);
        const uint32_t phases = (mAOLayout >> 16 & 0xFFu) != 0 ? 3 : 1;
        for (uint32_t phase = 0; phase < phases; ++phase)
        {
            if (phase != 0)
            {
                [occlusion memoryBarrierWithScope:MTLBarrierScopeTextures];
            }
            mScenePush.phase = phase;
            [occlusion setBytes:&mScenePush length:sizeof(mScenePush) atIndex:PUSH_CONSTANT_BUFFER];
            [occlusion dispatchThreadgroups:groups threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        }
        mScenePush.phase = 0;
        [occlusion updateFence:mSceneFence];
        [occlusion endEncoding];
        return true;
    }

    bool passResolve()
    {
        if (mFeedbackCollector.takeClear())
        {
            // Not timed: the pass's timer samples belong to the resolve.
            id<MTLBlitCommandEncoder> clear = [mRecordCommands blitCommandEncoder];
            [clear waitForFence:mSceneFence];
            [clear fillBuffer:mTextureFeedback range:NSMakeRange(0, FEEDBACK_BYTES) value:0];
            [clear updateFence:mSceneFence];
            [clear endEncoding];
        }
        id<MTLComputeCommandEncoder> resolve = beginCompute();
        [resolve setBuffer:mArguments[mRecordSlot] offset:0 atIndex:0];
        [resolve setBytes:&mScenePush length:sizeof(mScenePush) atIndex:PUSH_CONSTANT_BUFFER];
        [resolve setTexture:mVisibilityTarget atIndex:0];
        [resolve setTexture:mContactMask atIndex:1];
        [resolve setTexture:mDepthTarget atIndex:3]; // where the mask was written
        [resolve setTexture:mSceneColorTarget atIndex:9];
        [resolve setTexture:mSunShadow atIndex:20]; // asrShadow.glsl, for debug views 8 and 11
        [resolve setTexture:mSunShadowScreen atIndex:21]; // the blurred shadow (asrSunShadowBlurC.glsl)
        [resolve setTexture:mProbeAtlas atIndex:24]; // asrProbeLighting.glsl
        [resolve setTexture:mAmbientOcclusion atIndex:26];
        bindSkyTables(resolve); // the background
        // Each kind writes only its own pixels, so the dispatches need nothing between them.
        for (uint32_t kind = 0; kind < RESOLVE_KINDS; ++kind)
        {
            [resolve setComputePipelineState:mResolvePipelines[kind]];
            [resolve dispatchThreadgroupsWithIndirectBuffer:mResolveTiles indirectBufferOffset:kind * 16
                                      threadsPerThreadgroup:MTLSizeMake(RESOLVE_GROUP_SIZE, RESOLVE_GROUP_SIZE, 1)];
        }
        [resolve updateFence:mSceneFence];
        [resolve endEncoding];
        return true;
    }

    // The water's wave spectrum (asratmosphere.h): its work buffer, seeded here, and its slopes'
    // texture with mips in the last bindless slot. Fixed sizes, made once.
    bool createWaterSpectrum(std::string& error)
    {
        static_assert(WATER_SPECTRUM_SLOT == MAX_TEXTURES - 1, "the last slot");
        mSpectrumWork = createSceneBuffer(WAVE_SPECTRUM_BYTES, MemoryCategory::RenderTargets, "wave spectrum", true);
        mWaterBed = createSceneBuffer(WATER_BED_BYTES, MemoryCategory::RenderTargets, "water bed", true);
        MTLTextureDescriptor* slopes = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float width:WAVE_SPECTRUM_SIZE
                                                                                         height:WAVE_SPECTRUM_SIZE mipmapped:YES];
        slopes.storageMode = MTLStorageModePrivate;
        slopes.usage = MTLTextureUsageShaderRead;
        mSpectrumTexture = [mDevice newTextureWithDescriptor:slopes];
        MTLTextureDescriptor* focus = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR8Unorm width:WAVE_FOCUS_SIZE
                                                                                        height:WAVE_FOCUS_SIZE mipmapped:YES];
        focus.storageMode = MTLStorageModePrivate;
        focus.usage = MTLTextureUsageShaderRead;
        mFocusTexture = [mDevice newTextureWithDescriptor:focus];
        MTLTextureDescriptor* whitecaps = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR8Unorm width:WAVE_SPECTRUM_SIZE
                                                                                            height:WAVE_SPECTRUM_SIZE mipmapped:YES];
        whitecaps.storageMode = MTLStorageModePrivate;
        whitecaps.usage = MTLTextureUsageShaderRead;
        mWhitecapTexture = [mDevice newTextureWithDescriptor:whitecaps];
        if (!mSpectrumWork || !mWaterBed || !mSpectrumTexture || !mFocusTexture || !mWhitecapTexture)
        {
            error = "cannot create the wave spectrum";
            return false;
        }
        mMemoryBudget.reserveAnyway(MemoryCategory::RenderTargets,
                                    uint64_t(WAVE_SPECTRUM_SIZE) * WAVE_SPECTRUM_SIZE * 9 * 4 / 3 + uint64_t(WAVE_FOCUS_SIZE) * WAVE_FOCUS_SIZE * 4 / 3);
        const std::vector<float> seeds = waveSpectrumSeeds();
        std::memcpy(mSpectrumWork.contents, seeds.data(), WAVE_SPECTRUM_SEEDS_BYTES);
        std::memset(static_cast<uint8_t*>(mSpectrumWork.contents) + WAVE_WHITECAP_OFFSET, 0, WAVE_SPECTRUM_BYTES - WAVE_WHITECAP_OFFSET); // no foam, clocks at zero
        if (@available(macOS 15.0, *))
        {
            [(id<MTLResidencySet>)mResidency addAllocation:mSpectrumTexture]; // read through the texture array
            [(id<MTLResidencySet>)mResidency addAllocation:mFocusTexture];
            [(id<MTLResidencySet>)mResidency addAllocation:mWhitecapTexture];
            [(id<MTLResidencySet>)mResidency commit];
        }
        mSlotCopies.changed(WATER_SPECTRUM_SLOT);
        mSlotCopies.changed(WATER_FOCUS_SLOT);
        mSlotCopies.changed(WATER_WHITECAP_SLOT);
        return true;
    }

    // The spectrum advanced to this frame and transformed into slopes, then copied into its
    // texture and filtered into mips: before the water reads it.
    void advanceWaterSpectrum()
    {
        id<MTLComputeCommandEncoder> fft = beginCompute(true, false);
        [fft setComputePipelineState:mWaterPipeline];
        [fft setTexture:mVisibilityTarget atIndex:0];
        [fft setBuffer:mArguments[mRecordSlot] offset:0 atIndex:0];
        [fft setTexture:mDepthTarget atIndex:3];
        [fft setTexture:mSceneColorTarget atIndex:9];
        [fft setTexture:mSunShadow atIndex:20];
        [fft setTexture:mSunShadowScreen atIndex:21];
        [fft setTexture:mProbeAtlas atIndex:24];
        [fft setTexture:mRefractionTarget atIndex:28];
        [fft setTexture:mRefractionDummy atIndex:29];
        [fft setTexture:mRippleTarget atIndex:30];
        bindSkyTables(fft);
        for (uint32_t step = 0; step < 3; ++step)
        {
            if (step > 0)
            {
                [fft memoryBarrierWithScope:MTLBarrierScopeBuffers];
            }
            mScenePush.phase = WATER_PHASE_SPECTRUM + step;
            [fft setBytes:&mScenePush length:sizeof(mScenePush) atIndex:PUSH_CONSTANT_BUFFER];
            const uint32_t groups = step < 2 ? WAVE_SPECTRUM_SIZE : WAVE_SPECTRUM_SIZE / 8;
            [fft dispatchThreadgroups:MTLSizeMake(groups, step < 2 ? 1 : groups, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        }
        // The contacts use the freshly transformed wave heights.
        if (mUpdateImpacts)
        {
            [fft setComputePipelineState:mImpactPipeline];
            for (uint32_t phase = 0; phase < 3; ++phase)
            {
                [fft memoryBarrierWithScope:MTLBarrierScopeBuffers];
                mScenePush.phase = phase;
                [fft setBytes:&mScenePush length:sizeof(mScenePush) atIndex:PUSH_CONSTANT_BUFFER];
                const MTLSize groups = phase == 1 ? MTLSizeMake(64, 8, 1) : MTLSizeMake(IMPACT_SIZE / 8, IMPACT_SIZE / 8, 1);
                [fft dispatchThreadgroups:groups threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
            }
        }
        [fft updateFence:mSceneFence];
        [fft endEncoding];

        id<MTLBlitCommandEncoder> copy = [mRecordCommands blitCommandEncoder];
        [copy waitForFence:mSceneFence];
        [copy copyFromBuffer:mSpectrumWork sourceOffset:WAVE_SPECTRUM_SLOPES_OFFSET sourceBytesPerRow:WAVE_SPECTRUM_SIZE * 8
             sourceBytesPerImage:uint64_t(WAVE_SPECTRUM_SIZE) * WAVE_SPECTRUM_SIZE * 8 sourceSize:MTLSizeMake(WAVE_SPECTRUM_SIZE, WAVE_SPECTRUM_SIZE, 1)
                       toTexture:mSpectrumTexture destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
        [copy generateMipmapsForTexture:mSpectrumTexture];
        [copy copyFromBuffer:mSpectrumWork sourceOffset:WAVE_WHITECAP_OFFSET sourceBytesPerRow:WAVE_SPECTRUM_SIZE
             sourceBytesPerImage:uint64_t(WAVE_SPECTRUM_SIZE) * WAVE_SPECTRUM_SIZE sourceSize:MTLSizeMake(WAVE_SPECTRUM_SIZE, WAVE_SPECTRUM_SIZE, 1)
                       toTexture:mWhitecapTexture destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
        [copy generateMipmapsForTexture:mWhitecapTexture];
        [copy updateFence:mSceneFence];
        [copy endEncoding];

        // The light the short band focuses, from the slopes just filtered, into its texture and mips.
        id<MTLComputeCommandEncoder> gather = [mRecordCommands computeCommandEncoder];
        [gather waitForFence:mSceneFence];
        [gather setComputePipelineState:mWaterPipeline];
        [gather setTexture:mVisibilityTarget atIndex:0];
        [gather setBuffer:mArguments[mRecordSlot] offset:0 atIndex:0];
        [gather setTexture:mDepthTarget atIndex:3];
        [gather setTexture:mSceneColorTarget atIndex:9];
        [gather setTexture:mSunShadow atIndex:20];
        [gather setTexture:mSunShadowScreen atIndex:21];
        [gather setTexture:mProbeAtlas atIndex:24];
        [gather setTexture:mRefractionTarget atIndex:28];
        [gather setTexture:mRefractionDummy atIndex:29];
        [gather setTexture:mRippleTarget atIndex:30];
        bindSkyTables(gather);
        mScenePush.phase = WATER_PHASE_SPECTRUM + 3;
        [gather setBytes:&mScenePush length:sizeof(mScenePush) atIndex:PUSH_CONSTANT_BUFFER];
        [gather dispatchThreadgroups:MTLSizeMake(WAVE_FOCUS_SIZE / 4 / 8, WAVE_FOCUS_SIZE / 8, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        [gather updateFence:mSceneFence];
        [gather endEncoding];

        id<MTLBlitCommandEncoder> focus = beginBlit(false, true);
        [focus copyFromBuffer:mSpectrumWork sourceOffset:WAVE_FOCUS_OFFSET sourceBytesPerRow:WAVE_FOCUS_SIZE
              sourceBytesPerImage:uint64_t(WAVE_FOCUS_SIZE) * WAVE_FOCUS_SIZE sourceSize:MTLSizeMake(WAVE_FOCUS_SIZE, WAVE_FOCUS_SIZE, 1)
                        toTexture:mFocusTexture destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
        [focus generateMipmapsForTexture:mFocusTexture];
        [focus updateFence:mSceneFence];
        [focus endEncoding];
    }

    // The water's planar reflection (W2): the probes' cull and draw, from the main view mirrored
    // by the water plane, then the shadow map tiles its surfaces read.
    void drawPlanarReflection()
    {
        id<MTLBlitCommandEncoder> clear = beginBlit(true, false);
        [clear fillBuffer:mProbeWork range:NSMakeRange(0, PROBE_HARMONICS) value:0];
        [clear updateFence:mSceneFence];
        [clear endEncoding];

        mScenePush.phase = PROBE_CULL_PLANAR;
        id<MTLComputeCommandEncoder> cull = [mRecordCommands computeCommandEncoder];
        [cull waitForFence:mSceneFence];
        [cull setComputePipelineState:mProbeCullPipeline];
        [cull setBytes:&mScenePush length:sizeof(mScenePush) atIndex:PUSH_CONSTANT_BUFFER];
        dispatchWater(cull, WATER_WORK_CULL, 64, 1);
        [cull updateFence:mSceneFence];
        [cull endEncoding];

        MTLRenderPassDescriptor* pass = [MTLRenderPassDescriptor renderPassDescriptor];
        for (uint32_t i = 0; i < PROBE_PLANES; ++i)
        {
            pass.colorAttachments[i].texture = mPlanarTargets[i];
            pass.colorAttachments[i].loadAction = MTLLoadActionClear; // to 0: nothing there
            pass.colorAttachments[i].clearColor = MTLClearColorMake(0, 0, 0, 0);
            pass.colorAttachments[i].storeAction = MTLStoreActionStore;
        }
        pass.depthAttachment.texture = mPlanarTargets[PROBE_PLANES];
        pass.depthAttachment.loadAction = MTLLoadActionClear;
        pass.depthAttachment.clearDepth = 0.0;
        pass.depthAttachment.storeAction = MTLStoreActionDontCare;
        pass.renderTargetArrayLength = 1;
        id<MTLRenderCommandEncoder> draw = [mRecordCommands renderCommandEncoderWithDescriptor:pass];
        draw.label = @"water reflection";
        [draw waitForFence:mSceneFence beforeStages:MTLRenderStageVertex];
        [draw setRenderPipelineState:mProbePipeline];
        [draw setDepthStencilState:mShadowDepthState]; // greater passes and writes: reversed depth's test too
        [draw setCullMode:MTLCullModeNone];
        [draw setFragmentBuffer:mArguments[mRecordSlot] offset:0 atIndex:0];
        [draw setVertexBytes:&mScenePush length:sizeof(mScenePush) atIndex:PUSH_CONSTANT_BUFFER];
        [draw setFragmentBytes:&mScenePush length:sizeof(mScenePush) atIndex:PUSH_CONSTANT_BUFFER];
        [draw drawPrimitives:MTLPrimitiveTypeTriangle indirectBuffer:mProbeWork indirectBufferOffset:0];
        [draw updateFence:mSceneFence afterStages:MTLRenderStageFragment];
        [draw endEncoding];

        // The shadow map tiles its surfaces read; without shadows, only the pass's last timer sample.
        id<MTLComputeCommandEncoder> receivers = beginCompute(false, true);
        if (mShadowCascades != 0)
        {
            mScenePush.phase = RECEIVERS_PLANAR;
            [receivers setComputePipelineState:mShadowReceiversPipeline];
            [receivers setTexture:mDepthTarget atIndex:3];
            [receivers setTexture:mPlanarViews[2] atIndex:37];
            [receivers setBytes:&mScenePush length:sizeof(mScenePush) atIndex:PUSH_CONSTANT_BUFFER];
            dispatchWater(receivers, WATER_WORK_RECEIVERS, 16, 16);
        }
        [receivers updateFence:mSceneFence];
        [receivers endEncoding];
        mScenePush.phase = 0;
    }

    // A dispatch with no groups unless this frame shows water: WATER_WORK_*.
    void dispatchWater(id<MTLComputeCommandEncoder> encoder, uint32_t work, uint32_t threadsX, uint32_t threadsY)
    {
        [encoder dispatchThreadgroupsWithIndirectBuffer:mSceneCounts
                                   indirectBufferOffset:offsetof(GpuSceneCounts, waterWork) + work * sizeof(GpuWorkCount)
                                  threadsPerThreadgroup:MTLSizeMake(threadsX, threadsY, 1)];
    }

    // asrWaterWakeC.glsl only uses the two slices of the ripple volume.
    // The water's bed (asratmosphere.h WaterBed): baked again for a new bed or a turned wind,
    // then copied in by the first water pass to run (uploadWaterBed()).
    void prepareWaterBed(GpuAtmosphere& atmosphere)
    {
        const std::shared_ptr<const WaterBed>& bed = mRecordSky.waterBed;
        atmosphere.waterBed = 0;
        if (!mWaterVisible || !bed || !mWaterBed)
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
        atmosphere.waterBed = addressOf(mWaterBed);
        atmosphere.waterBedOrigin[0] = mBakedBed->origin[0];
        atmosphere.waterBedOrigin[1] = mBakedBed->origin[1];
        atmosphere.waterBedWind[0] = mBakedWind[0];
        atmosphere.waterBedWind[1] = mBakedWind[1];
    }

    // In the command stream, so frames still reading the last bed keep it.
    void uploadWaterBed()
    {
        if (!mWaterBedUpload)
        {
            return;
        }
        id<MTLBuffer> staging = [mDevice newBufferWithBytes:mWaterBedTexels.data() length:WATER_BED_BYTES options:MTLResourceStorageModeShared];
        id<MTLBlitCommandEncoder> copy = [mRecordCommands blitCommandEncoder];
        [copy waitForFence:mSceneFence];
        [copy copyFromBuffer:staging sourceOffset:0 toBuffer:mWaterBed destinationOffset:0 size:WATER_BED_BYTES];
        [copy updateFence:mSceneFence];
        [copy endEncoding];
        mWaterBedUpload = false;
    }

    bool passWaterWake()
    {
        uploadWaterBed();
        if (!mRippleSteps)
        {
            return true;
        }
        id<MTLComputeCommandEncoder> wake = beginCompute();
        [wake setComputePipelineState:mWakePipeline];
        [wake setTexture:mRippleTarget atIndex:30];
        for (uint32_t step = 0; step < mRippleSteps; ++step)
        {
            if (step)
            {
                [wake memoryBarrierWithScope:MTLBarrierScopeTextures];
            }
            mScenePush.phase = step;
            [wake setBytes:&mScenePush length:sizeof(mScenePush) atIndex:PUSH_CONSTANT_BUFFER];
            [wake dispatchThreadgroups:MTLSizeMake(RIPPLE_SIZE / 8, RIPPLE_SIZE / 8, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        }
        [wake updateFence:mSceneFence];
        [wake endEncoding];
        mScenePush.phase = 0;
        return true;
    }

    // asrWaterC.glsl: the lit image copied, then the water shaded over it. Nothing without water.
    bool passWater()
    {
        uploadWaterBed();
        auto begin = [this](bool first, bool last)
        {
            id<MTLComputeCommandEncoder> encoder = beginCompute(first, last);
            [encoder setComputePipelineState:mWaterPipeline];
            [encoder setTexture:mVisibilityTarget atIndex:0];
            [encoder setBuffer:mArguments[mRecordSlot] offset:0 atIndex:0];
            [encoder setTexture:mDepthTarget atIndex:3];
            [encoder setTexture:mSceneColorTarget atIndex:9];
            [encoder setTexture:mSunShadow atIndex:20];
            [encoder setTexture:mSunShadowScreen atIndex:21]; // also after the exclusion draw
            [encoder setTexture:mProbeAtlas atIndex:24];
            [encoder setTexture:mRippleTarget atIndex:30];
            for (uint32_t i = 0; i < PROBE_PLANES; ++i)
            {
                [encoder setTexture:mPlanarViews[i] atIndex:35 + i];
            }
            bindSkyTables(encoder);
            return encoder;
        };
        id<MTLComputeCommandEncoder> water = begin(true, mWaterExclusionTriangles == 0);
        // Metal forbids aliasing a writable texture argument even when the phase skips one access.
        [water setTexture:mRefractionTarget atIndex:28];
        [water setTexture:mRefractionDummy atIndex:29];
        if (mPlanarOn)
        {
            // The planar reflection's light, before the shading reads it.
            mScenePush.phase = WATER_PHASE_REFLECTION;
            [water setBytes:&mScenePush length:sizeof(mScenePush) atIndex:PUSH_CONSTANT_BUFFER];
            dispatchWater(water, WATER_WORK_PLANAR, 8, 8);
            [water memoryBarrierWithScope:MTLBarrierScopeBuffers];
        }
        const MTLSize groups = MTLSizeMake((mSceneWidth + 7) / 8, (mSceneHeight + 7) / 8, 1);
        if (mRecordCamera->debugView == DEBUG_VIEW_WAKE_HEIGHTS)
        {
            mScenePush.phase = 0;
            [water setBytes:&mScenePush length:sizeof(mScenePush) atIndex:PUSH_CONSTANT_BUFFER];
            [water dispatchThreadgroups:groups threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
            [water updateFence:mSceneFence];
            [water endEncoding];
            return true;
        }
        for (uint32_t phase = 0; phase < 2; ++phase)
        {
            if (phase == 1 && mWaterExclusionTriangles > 0)
            {
                // The exclusion faces into the copy's alpha, between the copy and the shading.
                [water updateFence:mSceneFence];
                [water endEncoding];
                MTLRenderPassDescriptor* pass = [MTLRenderPassDescriptor renderPassDescriptor];
                pass.colorAttachments[0].texture = mRefractionTarget;
                pass.colorAttachments[0].loadAction = MTLLoadActionLoad;
                pass.colorAttachments[0].storeAction = MTLStoreActionStore;
                id<MTLRenderCommandEncoder> draw = [mRecordCommands renderCommandEncoderWithDescriptor:pass];
                draw.label = passLabel();
                [draw waitForFence:mSceneFence beforeStages:MTLRenderStageVertex];
                [draw setRenderPipelineState:mWaterExclusionPipeline];
                [draw setCullMode:MTLCullModeNone];
                [draw setFragmentBuffer:mArguments[mRecordSlot] offset:0 atIndex:0];
                [draw setFragmentTexture:mDepthTarget atIndex:3];
                ScenePush push = mScenePush;
                push.visible = addressOf(mWaterExclusion[mRecordSlot]);
                setOverlayPush(draw, push);
                [draw drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:mWaterExclusionTriangles * 3];
                [draw updateFence:mSceneFence afterStages:MTLRenderStageFragment];
                [draw endEncoding];
                water = begin(false, true);
            }
            else if (phase == 1)
            {
                [water memoryBarrierWithScope:MTLBarrierScopeTextures];
            }
            if (phase == 1)
            {
                // Switch both arguments whether the exclusion draw restarted the encoder or not.
                [water setTexture:mRefractionDummy atIndex:28];
                [water setTexture:mRefractionTarget atIndex:29];
            }
            mScenePush.phase = phase;
            [water setBytes:&mScenePush length:sizeof(mScenePush) atIndex:PUSH_CONSTANT_BUFFER];
            dispatchWater(water, WATER_WORK_SCREEN, 8, 8);
        }
        // The view below the water and its waterline (asrWater.glsl underwaterPhase()), over phase 1's shading.
        [water memoryBarrierWithScope:MTLBarrierScopeTextures];
        mScenePush.phase = WATER_PHASE_UNDER;
        [water setBytes:&mScenePush length:sizeof(mScenePush) atIndex:PUSH_CONSTANT_BUFFER];
        dispatchWater(water, WATER_WORK_SCREEN, 8, 8);
        mScenePush.phase = 0;
        [water updateFence:mSceneFence];
        [water endEncoding];
        return true;
    }

    bool passLightTiles()
    {
        if (mLightCount == 0)
        {
            return true; // the shaders read no mask without lights
        }
        id<MTLComputeCommandEncoder> tiles = beginCompute();
        [tiles setComputePipelineState:mLightTilesPipeline];
        [tiles setBuffer:mArguments[mRecordSlot] offset:0 atIndex:0];
        [tiles setBytes:&mScenePush length:sizeof(mScenePush) atIndex:PUSH_CONSTANT_BUFFER];
        [tiles dispatchThreadgroups:MTLSizeMake(lightTilesAcross(mSceneWidth), lightTilesAcross(mSceneHeight), 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        [tiles updateFence:mSceneFence];
        [tiles endEncoding];
        return true;
    }

    bool passClassify()
    {
        // The dispatch counts start at 0.
        id<MTLBlitCommandEncoder> clear = [mRecordCommands blitCommandEncoder];
        [clear waitForFence:mSceneFence];
        [clear fillBuffer:mResolveTiles range:NSMakeRange(0, RESOLVE_TILES_HEADER) value:0];
        [clear updateFence:mSceneFence];
        [clear endEncoding];
        id<MTLComputeCommandEncoder> classify = beginCompute();
        [classify setComputePipelineState:mClassifyPipeline];
        [classify setBuffer:mArguments[mRecordSlot] offset:0 atIndex:0];
        [classify setBytes:&mScenePush length:sizeof(mScenePush) atIndex:PUSH_CONSTANT_BUFFER];
        [classify setTexture:mVisibilityTarget atIndex:0];
        [classify dispatchThreadgroups:MTLSizeMake((mSceneWidth + RESOLVE_GROUP_SIZE - 1) / RESOLVE_GROUP_SIZE, (mSceneHeight + RESOLVE_GROUP_SIZE - 1) / RESOLVE_GROUP_SIZE, 1)
                 threadsPerThreadgroup:MTLSizeMake(RESOLVE_GROUP_SIZE, RESOLVE_GROUP_SIZE, 1)];
        [classify updateFence:mSceneFence];
        [classify endEncoding];
        return true;
    }

    bool passReadFeedback()
    {
        id<MTLBlitCommandEncoder> readback = beginBlit();
        [readback copyFromBuffer:mTextureFeedback sourceOffset:0 toBuffer:mFeedbackReadback[mRecordSlot] destinationOffset:0 size:FEEDBACK_BYTES];
        [readback updateFence:mSceneFence];
        [readback endEncoding];
        mFeedbackRead[mRecordSlot] = mFeedbackEnding;
        return true;
    }

    bool passReadCounts()
    {
        id<MTLBlitCommandEncoder> readback = beginBlit();
        [readback copyFromBuffer:mSceneCounts sourceOffset:0 toBuffer:mSceneReadback[mRecordSlot] destinationOffset:0 size:sizeof(GpuSceneCounts)];
        [readback updateFence:mSceneFence];
        [readback endEncoding];
        mSceneReadbackFrame[mRecordSlot] = mFrame + 1; // only a frame that copied its counts is read back, as on Vulkan
        return true;
    }

    bool passAuditReset()
    {
        id<MTLBlitCommandEncoder> blit = beginBlit();
        [blit copyFromBuffer:mSceneCountsTemplate sourceOffset:0 toBuffer:mSceneCounts destinationOffset:0 size:sizeof(GpuSceneCounts)];
        [blit updateFence:mSceneFence];
        [blit endEncoding];
        return true;
    }

    bool passReadLinear()
    {
        const uint64_t bytes = uint64_t(mSceneWidth) * mSceneHeight * 8;
        if (mLinearReadback.length < bytes)
        {
            return true; // resized since the sink was set: no capture this frame
        }
        id<MTLBlitCommandEncoder> blit = beginBlit();
        [blit copyFromTexture:mSceneColorTarget sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(mSceneWidth, mSceneHeight, 1)
                     toBuffer:mLinearReadback destinationOffset:0 destinationBytesPerRow:mSceneWidth * 8 destinationBytesPerImage:bytes];
        [blit updateFence:mSceneFence];
        [blit endEncoding];
        mLinearWidth = mSceneWidth;
        mLinearHeight = mSceneHeight;
        return true;
    }

    bool passAuditRead()
    {
        id<MTLBlitCommandEncoder> blit = beginBlit();
        [blit copyFromTexture:mAuditTarget sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(mSceneWidth, mSceneHeight, 1)
                     toBuffer:mAuditReadback[mRecordSlot] destinationOffset:0 destinationBytesPerRow:mSceneWidth * 4 destinationBytesPerImage:uint64_t(mSceneWidth) * mSceneHeight * 4];
        [blit updateFence:mSceneFence];
        [blit endEncoding];
        mAuditWritten[mRecordSlot] = true;
        return true;
    }

    void setPassBodies()
    {
        mGraph.setBody(PassUpload, [this]() { return passUpload(); });
        setMacOITBodies();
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
            if (!mFreshDemandSlots.empty())
            {
                // Slots holding another image since: their kept demand was the old one's (S7).
                id<MTLBlitCommandEncoder> blit = beginBlit();
                forEachSlotRun(mFreshDemandSlots, [&](uint32_t first, uint32_t count)
                {
                    [blit fillBuffer:mShadowViews range:NSMakeRange(offsetof(GpuShadowViews, demand) + NSUInteger(first) * SHADOW_DEMAND_WORDS * 4,
                                                                     NSUInteger(count) * SHADOW_DEMAND_WORDS * 4) value:0];
                });
                [blit updateFence:mSceneFence];
                [blit endEncoding];
            }
            id<MTLComputeCommandEncoder> encoder = beginCompute();
            [encoder setComputePipelineState:mShadowDemandPipeline];
            [encoder setBytes:&mScenePush length:sizeof(mScenePush) atIndex:PUSH_CONSTANT_BUFFER];
            [encoder dispatchThreadgroups:MTLSizeMake(SHADOW_DEMAND_SLOTS / 256, 1, 1) threadsPerThreadgroup:MTLSizeMake(256, 1, 1)];
            [encoder updateFence:mSceneFence];
            [encoder endEncoding];
            return true;
        });
        mGraph.setBody(PassContactShadows, [this]()
        {
            // The work list, then its rays in a second encoder: the dispatch size and the bands come from it.
            id<MTLComputeCommandEncoder> setup = beginCompute();
            [setup setComputePipelineState:mContactSetupPipeline];
            [setup setBytes:&mScenePush length:sizeof(mScenePush) atIndex:PUSH_CONSTANT_BUFFER];
            [setup setTexture:mContactMask atIndex:1];
            [setup dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
            [setup updateFence:mSceneFence];
            [setup endEncoding];
            id<MTLComputeCommandEncoder> rays = beginCompute();
            [rays setComputePipelineState:mContactShadowsPipeline];
            [rays setBytes:&mScenePush length:sizeof(mScenePush) atIndex:PUSH_CONSTANT_BUFFER];
            [rays setTexture:mContactMask atIndex:1];
            [rays setTexture:mDepthTarget atIndex:3];
            [rays dispatchThreadgroupsWithIndirectBuffer:mContactShadows indirectBufferOffset:0
                                   threadsPerThreadgroup:MTLSizeMake(CONTACT_GROUP, 1, 1)];
            [rays updateFence:mSceneFence];
            [rays endEncoding];
            return true;
        });
        mGraph.setBody(PassLodSelect, [this]()
        {
            if (mLodReset)
            {
                // A new table knows no instance's LOD: each is taken as changed once.
                id<MTLBlitCommandEncoder> clear = [mRecordCommands blitCommandEncoder];
                [clear waitForFence:mSceneFence];
                [clear fillBuffer:mInstanceLods range:NSMakeRange(0, mInstanceLods.length) value:0xFF];
                [clear updateFence:mSceneFence];
                [clear endEncoding];
                mLodReset = false;
            }
            return passCull(CULL_LOD);
        });
        mGraph.setBody(PassShadowGroups, [this]() { return passCull(CULL_GROUPS_SHADOW); });
        mGraph.setBody(PassShadowReceivers, [this]()
        {
            id<MTLComputeCommandEncoder> encoder = beginCompute();
            [encoder setComputePipelineState:mShadowReceiversPipeline];
            [encoder setTexture:mDepthTarget atIndex:3];
            [encoder setTexture:mPlanarViews[2] atIndex:37]; // PassWaterReflection's
            mScenePush.phase = 0;
            [encoder setBytes:&mScenePush length:sizeof(mScenePush) atIndex:PUSH_CONSTANT_BUFFER];
            [encoder dispatchThreadgroups:MTLSizeMake((mSceneWidth + 15) / 16, (mSceneHeight + 15) / 16, 1) threadsPerThreadgroup:MTLSizeMake(16, 16, 1)];
            [encoder updateFence:mSceneFence];
            [encoder endEncoding];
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
        mGraph.setBody(PassCullEarly, [this]() { return passCull(CULL_EARLY); });
        mGraph.setBody(PassGroupsEarly, [this]() { return passCull(CULL_GROUPS_EARLY); });
        mGraph.setBody(PassGroupsLate, [this]() { return passCull(CULL_GROUPS_LATE); });
        mGraph.setBody(PassAuditGroups, [this]() { return passCull(CULL_GROUPS_AUDIT); });
        mGraph.setBody(PassDrawEarly, [this]() { return passDraw(mVisibilityTarget, offsetof(GpuSceneCounts, early), false, false); });
        mGraph.setBody(PassPyramidEarly, [this]() { return passPyramid(false); });
        mGraph.setBody(PassCullLate, [this]() { return passCull(CULL_LATE); });
        mGraph.setBody(PassDrawLate, [this]() { return passDraw(mVisibilityTarget, offsetof(GpuSceneCounts, late), true, true); });
        mGraph.setBody(PassPyramidFinal, [this]() { return passPyramid(true); });
        mGraph.setBody(PassClassify, [this]() { return passClassify(); });
        mGraph.setBody(PassLightTiles, [this]() { return passLightTiles(); });
        mGraph.setBody(PassSunShadow, [this]() { return passSunShadow(); });
        mGraph.setBody(PassSunShadowBlur, [this]() { return passSunShadowBlur(); });
        mGraph.setBody(PassAmbientOcclusion, [this]() { return passAmbientOcclusion(); });
        mGraph.setBody(PassResolve, [this]() { return passResolve(); });
        mGraph.setBody(PassStars, [this]() { return passStars(); });
        mGraph.setBody(PassWaterReflection, [this]()
        {
            if (mPlanarOn)
            {
                drawPlanarReflection();
            }
            return true;
        });
        mGraph.setBody(PassWaterWake, [this]() { return passWaterWake(); });
        mGraph.setBody(PassWaterSpectrum, [this]()
        {
            advanceWaterSpectrum();
            mSpectrumRan = true;
            mScenePush.phase = 0;
            return true;
        });
        mGraph.setBody(PassWater, [this]() { return passWater(); });
        mGraph.setBody(PassBloom, [this]() { return passBloom(); });
        mGraph.setBody(PassAntialias, [this]() { return passAntialias(); });
        setSkyBodies();
        mGraph.setBody(PassReadCounts, [this]() { return passReadCounts(); });
        mGraph.setBody(PassAuditReset, [this]() { return passAuditReset(); });
        mGraph.setBody(PassAuditCull, [this]() { return passCull(CULL_AUDIT); });
        mGraph.setBody(PassAuditDraw, [this]() { return passDraw(mAuditTarget, offsetof(GpuSceneCounts, early), false, true); });
        mGraph.setBody(PassAuditRead, [this]() { return passAuditRead(); });
        mGraph.setBody(PassReadFeedback, [this]() { return passReadFeedback(); });
        mGraph.setBody(PassReadLinear, [this]() { return passReadLinear(); });
        mGraph.setBody(PassSelectionMask, [this]() { return passSelectionMask(); });
        // PassUIDepth stays off: the window pass copies the scene depth itself, into its
        // memoryless UI depth (writeUIDepth()).
    }

    // What this slot's earlier frame left behind. That frame has finished.
    void readSceneResults(uint32_t slot)
    {
        mAvatarDetail.completed(mAvatarDetailInput, double(mFrameGpuMilliseconds.load()));
        ASR_PROFILE_GPU_MS("ASR scene GPU ms", mFrameGpuMilliseconds.load());
        const uint32_t timed = mTimedPasses[slot];
        if (timed != 0 && mPassSamples)
        {
            // The two clocks are compared over as long a span as there is.
            MTLTimestamp cpu = 0;
            MTLTimestamp gpu = 0;
            [mDevice sampleTimestamps:&cpu gpuTimestamp:&gpu];
            const double millisecondsPerTick = gpu > mClockStartGpu ? double(cpu - mClockStartCpu) / double(gpu - mClockStartGpu) * 1e-6 : 0.0;

            NSData* data = [mPassSamples resolveCounterRange:NSMakeRange(slot * MAX_TIMED_PASSES * SAMPLES_PER_PASS, timed * SAMPLES_PER_PASS)];
            const MTLCounterResultTimestamp* samples = data ? static_cast<const MTLCounterResultTimestamp*>(data.bytes) : nullptr;
            if (samples && millisecondsPerTick > 0.0)
            {
                mSceneFrameStats.passCount = timed;
                MTLTimestamp busyUntil = 0; // the latest end of the passes before
                for (uint32_t i = 0; i < timed; ++i)
                {
                    // A pass that recorded nothing this frame left an older frame's samples: 0.
                    // So does one the GPU skipped, as an indirect dispatch of no groups (Mac OIT
                    // resolve on an opaque frame): a sample from before this frame was recorded is
                    // an older frame's.
                    const MTLCounterResultTimestamp* pass = samples + i * SAMPLES_PER_PASS;
                    const MTLTimestamp recorded = mRecordGpuTime[slot];
                    const auto fresh = [recorded](MTLTimestamp t) { return t != MTLCounterErrorValue && t != 0 && t >= recorded; };
                    const bool sampled = mPassSampled[slot][i];
                    const bool isDraw = sampled && fresh(pass[2].timestamp) && fresh(pass[0].timestamp);
                    // A render pass that draws nothing writes no stage samples: its time is 0.
                    const bool timed = sampled && fresh(pass[0].timestamp) && fresh(pass[1].timestamp) && pass[1].timestamp >= pass[0].timestamp;
                    // A compute pass waits for the ones before it, and one whose dispatches have no
                    // groups starts its clock during that wait (hidden water: 18 ms for nothing).
                    const MTLTimestamp start = timed && !isDraw ? std::min(std::max(pass[0].timestamp, busyUntil), pass[1].timestamp) : pass[0].timestamp;
                    busyUntil = timed ? std::max(busyUntil, pass[1].timestamp) : busyUntil;
                    const double milliseconds = timed ? double(pass[1].timestamp - start) * millisecondsPerTick : 0.0;
                    const double vertices = isDraw ? double(pass[2].timestamp - pass[0].timestamp) * millisecondsPerTick : 0.0;
                    if (timed && i == mWakeQuery[slot] && mWakeSteps[slot] && mSceneReadbackFrame[slot])
                    {
                        mSceneFrameStats.wakeFrame = mSceneReadbackFrame[slot] - 1;
                        mSceneFrameStats.wakeSteps = mWakeSteps[slot];
                        mSceneFrameStats.wakeMilliseconds = milliseconds;
                    }
                    recordPassTime(mSceneFrameStats.passes, i, mTimedNames[slot][i], milliseconds, vertices);
                    ASR_PROFILE_GPU_MS(mTimedNames[slot][i], milliseconds);
                }
            }
        }
        if (mSceneReadbackFrame[slot] != 0)
        {
            mSceneReadbackFrame[slot] = 0;
            const GpuSceneCounts* counts = static_cast<const GpuSceneCounts*>(mSceneReadback[slot].contents);
            const GpuSceneView& view = *static_cast<const GpuSceneView*>(mSceneViews[slot].contents);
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
                if (mReport)
                {
                    mReport(text.c_str());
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
            publishTextureFeedback(static_cast<const uint32_t*>(mFeedbackReadback[slot].contents), mFeedbackRead[slot]);
            mFeedbackRead[slot] = {};
        }
        if (mAuditWritten[slot])
        {
            mAuditWritten[slot] = false;
            const uint64_t pixels = uint64_t(mSceneWidth) * mSceneHeight;
            const uint32_t* words = static_cast<const uint32_t*>(mAuditReadback[slot].contents);
            mSceneFrameStats.auditErrorPixels += uint64_t(pixels - std::count(words, words + pixels, VISIBILITY_EMPTY));
            ++mSceneFrameStats.auditedFrames;
        }
    }

    bool ensureAuditTargets(uint32_t slot)
    {
        if (!mAuditTarget)
        {
            mAuditTarget = createTarget(MTLPixelFormatR32Uint, MTLTextureUsageRenderTarget, mSceneWidth, mSceneHeight, 4, "audit target");
        }
        const uint64_t bytes = uint64_t(mSceneWidth) * mSceneHeight * sizeof(uint32_t);
        if (mAuditTarget && mAuditReadback[slot].length < bytes)
        {
            if (mAuditReadback[slot])
            {
                releaseSceneBuffer(mAuditReadback[slot], MemoryCategory::Staging);
            }
            // Asked for on purpose: counted past the budget like Vulkan's growBuffer(), or a
            // full staging budget skipped it.
            mAuditReadback[slot] = createSceneBuffer(bytes, MemoryCategory::Staging, "audit readback", true);
        }
        return mAuditTarget && mAuditReadback[slot];
    }

    // Runs the frame graph: uploads, two phases of culling and drawing, and the resolve.
    // Metal orders the passes by mSceneFence, so the graph's transitions are not needed here.
    bool recordScene(id<MTLCommandBuffer> commands, uint32_t slot, const SceneCamera3D& camera, uint32_t width, uint32_t height, bool audit,
                     const OverlayInput& overlay)
    {
        readSceneResults(slot);
        if (!ensureSceneTargets(width, height) || !ensureMacOITWater() || !ensureSunShadow() || !updateAntialias(camera.debugView))
        {
            return false;
        }
        const bool readFeedback = mFeedbackCollector.frame(std::chrono::steady_clock::now(), mFeedbackValue, mFeedbackEnding);
        // A diagnostic never stops the renderer: without room for its readback, the frame goes without it.
        if (audit && !ensureAuditTargets(slot))
        {
            audit = false;
            mError.clear();
        }
        mGraph.setSink(ResultAuditPixels, GraphAccess::CopyRead, audit);
        mGraph.setSink(ResultFeedbackReadback, GraphAccess::CopyRead, readFeedback);
        const uint64_t linearBytes = uint64_t(mSceneWidth) * mSceneHeight * 8;
        if (mLinearWanted && mLinearReadback.length < linearBytes)
        {
            if (mLinearReadback)
            {
                releaseSceneBuffer(mLinearReadback, MemoryCategory::Staging);
            }
            mLinearReadback = createSceneBuffer(linearBytes, MemoryCategory::Staging, "linear capture", true);
        }
        mGraph.setSink(ResultLinearCapture, GraphAccess::CopyRead, mLinearWanted && mLinearReadback);
        // The mask only while something is selected and shown; the outline pass reads it.
        mGraph.setSink(ResultSelectionMask, GraphAccess::FragmentRead, (overlay.outlines || overlay.faceHighlights) && mSceneStore.hasSelection());
        mGraph.setSink(ResultSelectionTiles, GraphAccess::FragmentRead, (overlay.outlines || overlay.faceHighlights) && mSceneStore.hasSelection());
        mRecordOverlay = &overlay;
        if (!mGraph.compile(mError))
        {
            return false;
        }

        mRecordCommands = commands;
        mRecordSlot = slot;
        mRecordCamera = &camera;
        mRecordTime = std::chrono::steady_clock::now(); // what avatars' motion is carried on to
        std::fill(std::begin(mPassSampled[slot]), std::end(mPassSampled[slot]), false);
        mWakeSteps[slot] = 0;
        if (mPassSamples)
        {
            MTLTimestamp cpu = 0;
            [mDevice sampleTimestamps:&cpu gpuTimestamp:&mRecordGpuTime[slot]]; // nothing of this frame runs earlier
        }
        for (uint32_t i = 0; i < mGraph.passCount(); ++i)
        {
            mRecordPass = i;
            if (!mGraph.run(i))
            {
                return false;
            }
            if (i < MAX_TIMED_PASSES)
            {
                mTimedNames[slot][i] = mGraph.passName(i);
                if (mGraph.passId(i) == PassWaterWake)
                {
                    mWakeQuery[slot] = i;
                    mWakeSteps[slot] = mRippleSteps;
                }
            }
        }
        mTimedPasses[slot] = std::min(mGraph.passCount(), MAX_TIMED_PASSES);
        mRecordCommands = nil;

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

    // Creating a pipeline is slow, so each is made once, on first use, and UI code
    // only ever uses a handful.
    id<MTLRenderPipelineState> uiPipeline(const UIBlend& blend)
    {
        const uint32_t key = blend.key();
        const auto found = mUIPipelines.find(key);
        if (found != mUIPipelines.end())
        {
            return found->second;
        }

        MTLVertexDescriptor* vertex = [MTLVertexDescriptor vertexDescriptor];
        vertex.attributes[0].format = MTLVertexFormatFloat4;
        vertex.attributes[0].offset = offsetof(UIVertex, position);
        vertex.attributes[1].format = MTLVertexFormatFloat2;
        vertex.attributes[1].offset = offsetof(UIVertex, uv);
        vertex.attributes[2].format = MTLVertexFormatUChar4Normalized;
        vertex.attributes[2].offset = offsetof(UIVertex, color);
        vertex.attributes[3].format = MTLVertexFormatUInt;
        vertex.attributes[3].offset = offsetof(UIVertex, texture);
        for (NSUInteger i = 0; i < 4; ++i)
        {
            vertex.attributes[i].bufferIndex = UI_VERTEX_BUFFER;
        }
        vertex.layouts[UI_VERTEX_BUFFER].stride = sizeof(UIVertex);

        MTLRenderPipelineDescriptor* descriptor = [MTLRenderPipelineDescriptor new];
        descriptor.vertexFunction = mUIVertexFunction;
        descriptor.fragmentFunction = mUIFragmentFunction;
        descriptor.vertexDescriptor = vertex;
        MTLRenderPipelineColorAttachmentDescriptor* color = descriptor.colorAttachments[0];
        color.pixelFormat = mLayer.pixelFormat;
        color.blendingEnabled = YES;
        color.sourceRGBBlendFactor = toMetal(blend.colorSource);
        color.destinationRGBBlendFactor = toMetal(blend.colorDest);
        color.sourceAlphaBlendFactor = toMetal(blend.alphaSource);
        color.destinationAlphaBlendFactor = toMetal(blend.alphaDest);
        descriptor.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float; // the UI depth

        NSError* failure = nil;
        id<MTLRenderPipelineState> pipeline = [mDevice newRenderPipelineStateWithDescriptor:descriptor error:&failure];
        if (!pipeline)
        {
            mError = std::string("UI pipeline: ") + failure.localizedDescription.UTF8String;
            return nil;
        }
        mUIPipelines[key] = pipeline;
        return pipeline;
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
            if (mUIBuffers[slot].length < bytes)
            {
                const uint64_t oldSize = mUIBuffers[slot].length;
                const uint64_t size = std::max<uint64_t>(std::max(bytes, oldSize * 2), 1024 * 1024);
                mMemoryBudget.release(MemoryCategory::UI, oldSize);
                mUIBuffers[slot] = nil;
                // Every frame needs it: counted anyway, and textures and avatars give way.
                mMemoryBudget.reserveAnyway(MemoryCategory::UI, size);
                mUIBuffers[slot] = [mDevice newBufferWithLength:size options:MTLResourceStorageModeShared];
                if (!mUIBuffers[slot])
                {
                    mMemoryBudget.release(MemoryCategory::UI, size);
                    mError = "cannot create the UI vertex buffer";
                    return false;
                }
            }
            memcpy(mUIBuffers[slot].contents, ui->vertices().data(), bytes);
            mUIBufferGeneration[slot] = ui->generation;
        }
        if (mUIPipelineGeneration != ui->generation)
        {
            mUIDrawPipelines.resize(ui->blends().size());
            for (size_t i = 0; i < ui->blends().size(); ++i)
            {
                mUIDrawPipelines[i] = uiPipeline(ui->blends()[i]);
                if (!mUIDrawPipelines[i])
                {
                    return false;
                }
            }
            mUIPipelineGeneration = ui->generation;
        }
        return true;
    }

    id<MTLDepthStencilState> uiDepthState(const UIDepth& depth)
    {
        const uint32_t key = (depth.test ? 16u : 0u) | (depth.write ? 8u : 0u) | (uint32_t(depth.compare) & 7);
        if (!mUIDepthStates[key])
        {
            static constexpr MTLCompareFunction COMPARES[8] = {
                MTLCompareFunctionNever,   MTLCompareFunctionLess,     MTLCompareFunctionEqual,        MTLCompareFunctionLessEqual,
                MTLCompareFunctionGreater, MTLCompareFunctionNotEqual, MTLCompareFunctionGreaterEqual, MTLCompareFunctionAlways };
            MTLDepthStencilDescriptor* descriptor = [MTLDepthStencilDescriptor new];
            descriptor.depthCompareFunction = depth.test ? COMPARES[key & 7] : MTLCompareFunctionAlways;
            descriptor.depthWriteEnabled = depth.test && depth.write;
            mUIDepthStates[key] = [mDevice newDepthStencilStateWithDescriptor:descriptor];
        }
        return mUIDepthStates[key];
    }

    // The window pass's depth, as Vulkan's UI depth: see FrameInput and asruilist.h.
    bool ensureUIDepth(uint32_t width, uint32_t height)
    {
        if (mUIDepth && mUIDepth.width == width && mUIDepth.height == height)
        {
            return true;
        }
        mUIDepth = nil;
        MTLTextureDescriptor* descriptor = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float
                                                                                              width:width height:height mipmapped:NO];
        descriptor.usage = MTLTextureUsageRenderTarget;
        // Apple GPUs keep it on chip: it never reaches memory, so it costs none.
        descriptor.storageMode = [mDevice supportsFamily:MTLGPUFamilyApple1] ? MTLStorageModeMemoryless : MTLStorageModePrivate;
        mUIDepth = [mDevice newTextureWithDescriptor:descriptor];
        if (!mUIDepth)
        {
            mError = "cannot create the UI depth";
            return false;
        }
        return true;
    }

    // A fullscreen depth write over the window: the scene depth (phase 0) or farthest (1).
    // The copy draws in the world view, the scene's size; farthest covers the window.
    // Phase 1 clears inside `area` only (a scissored glClear, F12); the whole window by default.
    void writeUIDepth(id<MTLRenderCommandEncoder> encoder, uint32_t phase, uint32_t width, uint32_t height, const UIRect* area = nullptr)
    {
        ScenePush push{};
        if (phase == 0)
        {
            push.list = setWorldViewport(encoder);
        }
        else
        {
            [encoder setViewport:MTLViewport{ 0.0, 0.0, double(width), double(height), 0.0, 1.0 }];
            [encoder setScissorRect:area ? MTLScissorRect{ area->x, area->y, area->width, area->height } : MTLScissorRect{ 0, 0, width, height }];
        }
        UIDepth always;
        always.test = true;
        always.write = true;
        always.compare = UICompare::Always;
        [encoder setRenderPipelineState:mDepthCopyPipeline];
        [encoder setDepthStencilState:uiDepthState(always)];
        [encoder setCullMode:MTLCullModeNone];
        [encoder setFragmentTexture:mDepthTarget atIndex:3];
        push.phase = phase;
        [encoder setFragmentBytes:&push length:sizeof(push) atIndex:PUSH_CONSTANT_BUFFER];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    }

    // The draws from first to end.
    void drawUI(id<MTLRenderCommandEncoder> encoder, uint32_t slot, const UIList& ui, uint32_t width, uint32_t height,
                uint32_t first, uint32_t end)
    {
        [encoder setVertexBuffer:mUIBuffers[slot] offset:0 atIndex:UI_VERTEX_BUFFER];
        [encoder setVertexBytes:mUIWorldToWindow length:sizeof(mUIWorldToWindow) atIndex:PUSH_CONSTANT_BUFFER];
        [encoder setFragmentBuffer:mArguments[slot] offset:0 atIndex:0];
        const MTLViewport viewport{ 0.0, UI_EDGE_NUDGE, double(ui.width()), double(ui.height()), 0.0, 1.0 };
        [encoder setViewport:viewport];
        // GL's counter-clockwise front: the Metal shader build undoes asrUIV.glsl's Y flip.
        [encoder setFrontFacingWinding:MTLWindingCounterClockwise];

        static constexpr MTLCullMode CULLS[3] = { MTLCullModeNone, MTLCullModeFront, MTLCullModeBack };
        id<MTLRenderPipelineState> bound = nil;
        const std::vector<UIDraw>& draws = ui.draws();
        for (uint32_t i = first; i < end && i < draws.size(); ++i)
        {
            const UIDraw& draw = draws[i];
            if (draw.clearDepth)
            {
                UIRect area{ 0, 0, width, height };
                if (draw.scissor.enabled && !resolveScissor(draw.scissor, ui.width(), ui.height(), width, height, area))
                {
                    continue;
                }
                writeUIDepth(encoder, 1, width, height, &area);
                [encoder setViewport:viewport];
                bound = nil;
                continue;
            }
            UIRect rect;
            if (!resolveScissor(draw.scissor, ui.width(), ui.height(), width, height, rect))
            {
                continue;
            }
            id<MTLRenderPipelineState> pipeline = mUIDrawPipelines[draw.blend];
            if (pipeline != bound)
            {
                [encoder setRenderPipelineState:pipeline];
                bound = pipeline;
            }
            // Cheap to set: the states are made once each, and Metal keeps what is current.
            [encoder setDepthStencilState:uiDepthState(draw.depth)];
            [encoder setCullMode:CULLS[uint32_t(draw.cull)]];
            [encoder setScissorRect:MTLScissorRect{ rect.x, rect.y, rect.width, rect.height }];
            const MTLPrimitiveType type = draw.primitive == UIPrimitive::Triangles ? MTLPrimitiveTypeTriangle
                                        : draw.primitive == UIPrimitive::Lines     ? MTLPrimitiveTypeLine
                                                                                   : MTLPrimitiveTypePoint;
            [encoder drawPrimitives:type vertexStart:draw.firstVertex vertexCount:draw.vertexCount];
        }
    }

    // The memory was counted when the main thread asked for this texture. Video memory
    // really running out shows as white and is not an error.
    void createTexture(const TextureCommand& command, id<MTLBlitCommandEncoder> blit)
    {
        mTextureReplacements.begin(command.slot);
        if (mTextureObjects.size() <= command.slot)
        {
            mTextureObjects.resize(command.slot + 1);
        }
        const uint64_t bytes = textureBytes(command.desc);
        const TextureDesc& desc = command.desc;
        if (command.replace)
        {
            const auto pending = mPendingTextures.find(command.slot);
            if (pending != mPendingTextures.end())
            {
                freeTexture(pending->second);
                mPendingTextures.erase(pending);
            }
        }
        uint32_t sourceMip = 0;
        id<MTLTexture> source = nil;
        if (command.sourceSlot != 0)
        {
            const Texture* resident = command.sourceSlot < mTextureObjects.size() ? &mTextureObjects[command.sourceSlot] : nullptr;
            if (!resident || !resident->texture || resident->desc.format != desc.format || resident->desc.swizzle != desc.swizzle ||
                !textureMipCopyLevel(uint32_t(resident->texture.width), uint32_t(resident->texture.height), uint32_t(resident->texture.mipmapLevelCount),
                                     desc.width, desc.height, desc.mipLevels, sourceMip))
            {
                ++mTextureCopiesRejected;
                if (command.replace) mTextureReplacements.fail(command.slot);
                mMemoryBudget.release(MemoryCategory::Textures, bytes);
                return; // keep the published image; never publish an unfilled shrink
            }
            mTextureCopiesRebased += sourceMip != command.sourceMip ? 1 : 0;
            if (command.replace && command.sourceSlot == command.slot && sourceMip == 0 && resident->desc.mipLevels == desc.mipLevels)
            {
                mMemoryBudget.release(MemoryCategory::Textures, bytes);
                return; // the published image already has exactly the requested size
            }
            source = resident->texture;
        }
        const MTLPixelFormat format = desc.format == TextureFormat::R8    ? MTLPixelFormatR8Unorm
                                    : desc.format == TextureFormat::RG8   ? MTLPixelFormatRG8Unorm
                                    : desc.format == TextureFormat::BGRA8 ? MTLPixelFormatBGRA8Unorm
                                    : desc.format == TextureFormat::BC1   ? MTLPixelFormatBC1_RGBA
                                    : desc.format == TextureFormat::BC4   ? MTLPixelFormatBC4_RUnorm
                                    : desc.format == TextureFormat::BC5   ? MTLPixelFormatBC5_RGUnorm
                                    : desc.format == TextureFormat::BC7   ? MTLPixelFormatBC7_RGBAUnorm
                                                                          : MTLPixelFormatRGBA8Unorm;
        MTLTextureDescriptor* descriptor = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format
                                                                                              width:desc.width
                                                                                             height:desc.height
                                                                                          mipmapped:NO];
        descriptor.mipmapLevelCount = desc.mipLevels;
        descriptor.storageMode = MTLStorageModePrivate; // filled by blits, and kept compressed by the GPU
        descriptor.usage = MTLTextureUsageShaderRead;
        if (desc.swizzle == TextureSwizzle::AlphaOnly)
        {
            descriptor.swizzle = MTLTextureSwizzleChannelsMake(MTLTextureSwizzleZero, MTLTextureSwizzleZero,
                                                               MTLTextureSwizzleZero, MTLTextureSwizzleRed);
        }
        else if (desc.swizzle == TextureSwizzle::Luminance)
        {
            descriptor.swizzle = MTLTextureSwizzleChannelsMake(MTLTextureSwizzleRed, MTLTextureSwizzleRed,
                                                               MTLTextureSwizzleRed, MTLTextureSwizzleOne);
        }
        else if (desc.swizzle == TextureSwizzle::LuminanceAlpha)
        {
            descriptor.swizzle = MTLTextureSwizzleChannelsMake(MTLTextureSwizzleRed, MTLTextureSwizzleRed,
                                                               MTLTextureSwizzleRed, MTLTextureSwizzleGreen);
        }

        id<MTLTexture> texture = [mDevice newTextureWithDescriptor:descriptor];
        if (!texture)
        {
            if (command.replace) mTextureReplacements.fail(command.slot);
            mMemoryBudget.release(MemoryCategory::Textures, bytes);
            if (!command.replace)
            {
                mSlotCopies.changed(command.slot); // reads white; a replaced slot keeps its old image
            }
            return;
        }

        const uint32_t pixelBytes = textureBytesPerPixel(desc.format);
        Texture made{ texture, bytes, pixelBytes, desc };
        // For a replacement the source is the slot's own image, which is still showing.
        if (command.sourceSlot != 0)
        {
            // In command order, so after any mips made from the source just before.
            for (NSUInteger level = 0; level < desc.mipLevels; ++level)
            {
                const MTLSize size = MTLSizeMake(std::max<NSUInteger>(desc.width >> level, 1), std::max<NSUInteger>(desc.height >> level, 1), 1);
                [blit copyFromTexture:source
                          sourceSlice:0
                          sourceLevel:sourceMip + level
                         sourceOrigin:MTLOriginMake(0, 0, 0)
                           sourceSize:size
                            toTexture:texture
                     destinationSlice:0
                     destinationLevel:level
                    destinationOrigin:MTLOriginMake(0, 0, 0)];
            }
        }
        else if (textureCompressed(desc.format))
        {
            // Cleared, because a list can draw this texture before its pixels arrive.
            if (!clearCompressedTexture(made, blit, command.encoded))
            {
                if (command.replace) mTextureReplacements.fail(command.slot);
                mMemoryBudget.release(MemoryCategory::Textures, bytes);
                if (!command.replace) mSlotCopies.changed(command.slot);
                return;
            }
        }
        else
        {
            // Cleared, because a list can draw this texture before its pixels arrive.
            uint32_t width = desc.width;
            uint32_t height = desc.height;
            for (uint32_t level = 0; level < desc.mipLevels; ++level)
            {
                const NSUInteger rowBytes = NSUInteger(width) * pixelBytes;
                const uint32_t rowsPerCopy = uint32_t(std::max<NSUInteger>(ZERO_BYTES / rowBytes, 1));
                for (uint32_t row = 0; row < height; row += rowsPerCopy)
                {
                    const uint32_t rows = std::min(rowsPerCopy, height - row);
                    [blit copyFromBuffer:mZeros
                               sourceOffset:0
                          sourceBytesPerRow:rowBytes
                        sourceBytesPerImage:rowBytes * rows
                                 sourceSize:MTLSizeMake(width, rows, 1)
                                  toTexture:texture
                           destinationSlice:0
                           destinationLevel:level
                          destinationOrigin:MTLOriginMake(0, row, 0)];
                }
                width = std::max(width / 2, 1u);
                height = std::max(height / 2, 1u);
            }
        }

        if (@available(macOS 15.0, *))
        {
            [(id<MTLResidencySet>)mResidency addAllocation:texture];
        }
        if (command.replace)
        {
            // Built out of sight: the slot keeps its image until publish.
            mPendingTextures[command.slot] = made;
            return;
        }
        mTextureObjects[command.slot] = made;
        // The main thread hands out a slot at once, so a material can name it before its
        // texture is created here, and a slot never written holds no texture: a GPU page
        // fault, 'null texture access'. White, the first texture made, fills every slot
        // that has none.
        if (command.slot == 0)
        {
            mSlotCopies.changedAll();
        }
        else
        {
            mSlotCopies.changed(command.slot);
        }
    }

    struct Texture; // below, with the other members

    // Where uploads and mips to a slot go: its replacement while one is being built.
    const Texture& textureFor(uint32_t slot) const
    {
        static const Texture none;
        if (mTextureReplacements.failed(slot)) return none;
        const auto pending = mPendingTextures.find(slot);
        return pending != mPendingTextures.end() ? pending->second : slot < mTextureObjects.size() ? mTextureObjects[slot] : none;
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
        if (current.texture)
        {
            freeTexture(current);
        }
        current = pending->second;
        mPendingTextures.erase(pending);
        mSlotCopies.changed(slot);
    }

    // Brings this frame's texture array up to date, now that the frame that last used it
    // has finished, and after this frame's new textures were made resident.
    void bringSlots(uint32_t frameSlot)
    {
        id<MTLTexture> white = mTextureObjects.empty() ? nil : mTextureObjects[0].texture;
        if (!white)
        {
            return; // nothing is drawn with textures before white exists
        }
        [mArgumentEncoder setArgumentBuffer:mArguments[frameSlot] offset:0];
        const auto textureOf = [&](uint32_t slot) -> id<MTLTexture>
        {
            if (slot == WATER_SPECTRUM_SLOT && mSpectrumTexture)
            {
                return mSpectrumTexture; // the water's wave slopes (asratmosphere.h)
            }
            if (slot == WATER_WHITECAP_SLOT && mWhitecapTexture)
            {
                return mWhitecapTexture; // the crests' lasting foam
            }
            if (slot == WATER_FOCUS_SLOT && mFocusTexture)
            {
                return mFocusTexture; // the light the waves focus
            }
            return slot < mTextureObjects.size() && mTextureObjects[slot].texture ? mTextureObjects[slot].texture : white;
        };
        mSlotCopies.bring(frameSlot,
            [&](uint32_t slot) { [mArgumentEncoder setTexture:textureOf(slot) atIndex:slot]; },
            [&]()
            {
                std::vector<id<MTLTexture>> textures(MAX_TEXTURES);
                for (uint32_t slot = 0; slot < MAX_TEXTURES; ++slot)
                {
                    textures[slot] = textureOf(slot);
                }
                [mArgumentEncoder setTextures:textures.data() withRange:NSMakeRange(0, MAX_TEXTURES)];
            });
    }

    // A material can still name this slot for a moment, so the slot reads white from now
    // on, in each frame's array as that frame starts. The texture itself goes once every
    // array has let go of it and the frames that used them have finished: the argument
    // buffer keeps nothing alive, and freeing it under them was a GPU page fault.
    void destroyTexture(uint32_t slot)
    {
        mTextureReplacements.begin(slot);
        mSlotCopies.changed(slot);
        const auto pending = mPendingTextures.find(slot);
        if (pending != mPendingTextures.end())
        {
            freeTexture(pending->second);
            mPendingTextures.erase(pending);
        }
        Texture& texture = mTextureObjects[slot];
        if (texture.texture)
        {
            freeTexture(texture);
        }
        texture = Texture();
    }

    // The texture goes once no recorded frame can sample it, with any buffers of an encode
    // that never ran.
    void freeTexture(Texture& texture)
    {
        mFreedTextures.push_back({ texture.texture, mFrame + FRAMES_IN_FLIGHT + 1, texture.bytes });
        retireEncodeBuffers(texture);
    }

    // A nonzero readBack hands the blocks to the texture queue once the frame is done.
    void retireEncodeBuffers(Texture& texture, uint64_t readBack = 0)
    {
        if (texture.encodeTexels || texture.encodeBlocks)
        {
            mFreedEncodes.push_back({ texture.encodeTexels, texture.encodeBlocks, mFrame + FRAMES_IN_FLIGHT + 1, readBack, texture.desc });
        }
        texture.encodeTexels = nil;
        texture.encodeBlocks = nil;
    }

    // Copies every mip's blocks from encodeBlocks into the texture.
    void copyBlocksToTexture(const Texture& texture, id<MTLBlitCommandEncoder> blit)
    {
        const TextureDesc& desc = texture.desc;
        for (uint32_t level = 0; level < desc.mipLevels; ++level)
        {
            const uint32_t width = std::max(desc.width >> level, 1u);
            const uint32_t height = std::max(desc.height >> level, 1u);
            const NSUInteger rowBytes = NSUInteger((width + 3) / 4) * textureBlockBytes(desc.format);
            [blit copyFromBuffer:texture.encodeBlocks
                       sourceOffset:textureMipOffset(desc, level, true)
                  sourceBytesPerRow:rowBytes
                sourceBytesPerImage:rowBytes * ((height + 3) / 4)
                         sourceSize:MTLSizeMake(width, height, 1)
                          toTexture:texture.texture
                   destinationSlice:0
                   destinationLevel:level
                  destinationOrigin:MTLOriginMake(0, 0, 0)];
        }
    }

    // A compressed texture is cleared with transparent blocks, from the block buffer its
    // encoding will use; uploads go to its RGBA8 texels. See the Vulkan backend.
    bool clearCompressedTexture(Texture& texture, id<MTLBlitCommandEncoder> blit, bool encoded)
    {
        TextureDesc texels = texture.desc;
        texels.format = TextureFormat::RGBA8;
        texture.encodeTexels = encoded ? nil : createSceneBuffer(textureBytes(texels), MemoryCategory::Staging, "texels to encode", true);
        texture.encodeBlocks = encoded || texture.encodeTexels ? createSceneBuffer(texture.bytes, MemoryCategory::Staging, "encoded blocks", true) : nil;
        if (!texture.encodeBlocks)
        {
            retireEncodeBuffers(texture);
            return false;
        }
        // BC1 with equal endpoints and every index 3 is transparent; zero is in the others.
        [blit fillBuffer:texture.encodeBlocks range:NSMakeRange(0, texture.encodeBlocks.length) value:texture.desc.format == TextureFormat::BC1 ? 0xFF : 0];
        copyBlocksToTexture(texture, blit);
        return true;
    }

    uint64_t encodeTexels(uint32_t slot) const
    {
        const Texture& texture = textureFor(slot);
        return texture.encodeTexels ? texture.encodeTexels.length / 4 : 0;
    }

    // In place of making mips: the RGBA8 mips, then every mip's blocks, then the copy into
    // the texture, between the blit encoders of the texture commands. Buffers reached by
    // address are not tracked, so a fence orders the encoders and barriers the dispatches.
    id<MTLBlitCommandEncoder> encodeTexture(uint32_t slot, id<MTLCommandBuffer> commands, id<MTLBlitCommandEncoder> blit, uint64_t readBack)
    {
        Texture& texture = mPendingTextures.count(slot) ? mPendingTextures[slot] : mTextureObjects[slot];
        if (mTextureReplacements.failed(slot) || !texture.texture || !texture.encodeBlocks)
        {
            return blit;
        }
        if (!texture.encodeTexels)
        {
            // Encoded before: the uploads filled the blocks, in this same blit encoder.
            copyBlocksToTexture(texture, blit);
            retireEncodeBuffers(texture);
            return blit;
        }
        [blit updateFence:mEncodeFence];
        [blit endEncoding];

        TextureDesc texels = texture.desc;
        texels.format = TextureFormat::RGBA8;
        const auto sizeOf = [&texture](uint32_t level) {
            return uint32_t(std::max(texture.desc.width >> level, 1u)) | (uint32_t(std::max(texture.desc.height >> level, 1u)) << 16);
        };
        const uint64_t texelsAt = addressOf(texture.encodeTexels);
        const uint64_t blocksAt = addressOf(texture.encodeBlocks);
        ScenePush push{};
        push.geometries = textureDecodeMask(texture.desc); // see asrTextureMipC.glsl
        id<MTLComputeCommandEncoder> compute = [commands computeCommandEncoder];
        compute.label = @"texture encoding";
        [compute waitForFence:mEncodeFence];
        [compute setComputePipelineState:mTextureMipPipeline];
        for (uint32_t level = 1; level < texture.desc.mipLevels; ++level)
        {
            push.view = texelsAt + textureMipOffset(texels, level - 1, false);
            push.instances = texelsAt + textureMipOffset(texels, level, false);
            push.list = sizeOf(level - 1);
            [compute setBytes:&push length:sizeof(push) atIndex:PUSH_CONSTANT_BUFFER];
            const NSUInteger width = std::max(texture.desc.width >> level, 1u);
            const NSUInteger height = std::max(texture.desc.height >> level, 1u);
            [compute dispatchThreadgroups:MTLSizeMake((width + 7) / 8, (height + 7) / 8, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
            [compute memoryBarrierWithScope:MTLBarrierScopeBuffers];
        }
        const TextureFormat format = texture.desc.format;
        [compute setComputePipelineState:format == TextureFormat::BC1 ? mEncodeBC1Pipeline : format == TextureFormat::BC7 ? mEncodeBC7Pipeline : mEncodeBC45Pipeline];
        push.phase = format == TextureFormat::BC5 ? 2 : 1; // channels, for BC4 and BC5
        for (uint32_t level = 0; level < texture.desc.mipLevels; ++level)
        {
            push.view = texelsAt + textureMipOffset(texels, level, false);
            push.instances = blocksAt + textureMipOffset(texture.desc, level, true);
            push.list = sizeOf(level);
            [compute setBytes:&push length:sizeof(push) atIndex:PUSH_CONSTANT_BUFFER];
            const NSUInteger blocks = NSUInteger((std::max(texture.desc.width >> level, 1u) + 3) / 4) * ((std::max(texture.desc.height >> level, 1u) + 3) / 4);
            [compute dispatchThreadgroups:MTLSizeMake((blocks + ENCODE_GROUP_SIZE - 1) / ENCODE_GROUP_SIZE, 1, 1)
                    threadsPerThreadgroup:MTLSizeMake(ENCODE_GROUP_SIZE, 1, 1)];
        }
        [compute updateFence:mEncodeFence];
        [compute endEncoding];

        blit = [commands blitCommandEncoder];
        blit.label = @"texture commands";
        [blit waitForFence:mEncodeFence];
        copyBlocksToTexture(texture, blit);
        mEncodedTexels += encodeTexels(slot);
        ++mTexturesEncoded;
        retireEncodeBuffers(texture, readBack); // shared memory: read once the frame is done
        return blit;
    }

    // Only what is left of the texture queue, for now: the rest of the parts are Vulkan's.
    bool framePresented() const override { return mFramePresented; }

    FrameParts frameParts() const override
    {
        FrameParts parts;
        parts.textureCommandsLeft = uint32_t(mTextureCommands.size() - mTextureCommandsDone);
        return parts;
    }

    // Tests: a mip's blocks (or texels) as stored, copied to shared memory. Waits for the GPU.
    bool readTextureData(uint32_t slot, uint32_t level, std::vector<uint8_t>& data) override
    {
        if (slot >= mTextureObjects.size() || !mTextureObjects[slot].texture || level >= mTextureObjects[slot].desc.mipLevels)
        {
            return false;
        }
        const Texture& texture = mTextureObjects[slot];
        const TextureDesc& desc = texture.desc;
        const uint32_t width = std::max(desc.width >> level, 1u);
        const uint32_t height = std::max(desc.height >> level, 1u);
        const bool blocks = textureCompressed(desc.format);
        const NSUInteger rowBytes = blocks ? NSUInteger((width + 3) / 4) * textureBlockBytes(desc.format) : NSUInteger(width) * texture.pixelBytes;
        const NSUInteger rows = blocks ? (height + 3) / 4 : height;
        id<MTLBuffer> buffer = [mDevice newBufferWithLength:rowBytes * rows options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> commands = [mQueue commandBuffer];
        id<MTLBlitCommandEncoder> blit = [commands blitCommandEncoder];
        [blit copyFromTexture:texture.texture
                         sourceSlice:0
                         sourceLevel:level
                        sourceOrigin:MTLOriginMake(0, 0, 0)
                          sourceSize:MTLSizeMake(width, height, 1)
                            toBuffer:buffer
                   destinationOffset:0
              destinationBytesPerRow:rowBytes
            destinationBytesPerImage:rowBytes * rows];
        [blit endEncoding];
        [commands commit];
        [commands waitUntilCompleted];
        if (commands.status != MTLCommandBufferStatusCompleted)
        {
            return false;
        }
        const uint8_t* bytes = static_cast<const uint8_t*>(buffer.contents);
        data.assign(bytes, bytes + rowBytes * rows);
        return true;
    }

    // Lets go of textures that no recorded frame can sample any more.
    void releaseFreedTextures()
    {
        for (size_t i = 0; i < mFreedEncodes.size();)
        {
            if (mFrame < mFreedEncodes[i].frame)
            {
                ++i;
                continue;
            }
            if (mFreedEncodes[i].readBack != 0 && mFreedEncodes[i].blocks)
            {
                TextureQueue::EncodedTexture encoded;
                encoded.token = mFreedEncodes[i].readBack;
                encoded.desc = mFreedEncodes[i].desc;
                const uint8_t* bytes = static_cast<const uint8_t*>(mFreedEncodes[i].blocks.contents);
                encoded.blocks.assign(bytes, bytes + textureBytes(encoded.desc));
                mTextures.addEncoded(std::move(encoded));
            }
            for (id<MTLBuffer> buffer : { mFreedEncodes[i].texels, mFreedEncodes[i].blocks })
            {
                if (buffer) releaseSceneBuffer(buffer, MemoryCategory::Staging);
            }
            mFreedEncodes[i] = mFreedEncodes.back();
            mFreedEncodes.pop_back();
        }
        bool removed = false;
        for (size_t i = 0; i < mFreedTextures.size();)
        {
            if (mFrame < mFreedTextures[i].frame)
            {
                ++i;
                continue;
            }
            if (@available(macOS 15.0, *))
            {
                [(id<MTLResidencySet>)mResidency removeAllocation:mFreedTextures[i].texture];
                removed = true;
            }
            mMemoryBudget.release(MemoryCategory::Textures, mFreedTextures[i].bytes);
            mFreedTextures[i] = mFreedTextures.back();
            mFreedTextures.pop_back();
        }
        if (removed)
        {
            if (@available(macOS 15.0, *))
            {
                [(id<MTLResidencySet>)mResidency commit];
            }
        }
    }

    // Runs what the main thread queued, in order, in one blit committed before the
    // frame's own commands, until this frame's time for it or its share of the ring
    // runs out. The rest waits for the next frame.
    bool runTextureCommands()
    {
        mTextures.take(mTextureCommands);
        if (mTextureCommandsDone == mTextureCommands.size())
        {
            return true;
        }

        using Clock = std::chrono::steady_clock;
        const Clock::time_point start = Clock::now();
        const auto limit = std::chrono::duration<double>(textureCommandSeconds(mFrameSeconds));
        id<MTLCommandBuffer> commands = newCommandBuffer();
        watchErrors(commands, "texture");
        id<MTLBlitCommandEncoder> blit = [commands blitCommandEncoder];
        blit.label = @"texture commands";
        bool created = false;
        uint64_t uploaded = 0;
        mEncodedTexels = 0;
        uint64_t ringEnd = 0;
        size_t i = mTextureCommandsDone;
        for (; i < mTextureCommands.size(); ++i)
        {
            const TextureCommand& command = mTextureCommands[i];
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
            const Texture& target = textureFor(command.slot); // a replacement being built takes the uploads
            id<MTLTexture> texture = command.type != TextureCommand::Type::Create ? target.texture : nil;
            switch (command.type)
            {
                case TextureCommand::Type::Create:
                    createTexture(command, blit);
                    created = true;
                    if (!command.replace && command.slot < SHADOW_DEMAND_SLOTS)
                    {
                        mFreshDemandSlots.push_back(command.slot); // another image: none of the old one's shadow demand (S7)
                    }
                    break;
                case TextureCommand::Type::Publish:
                    publishTexture(command.slot);
                    break;
                case TextureCommand::Type::Upload:
                    if (texture && textureCompressed(target.desc.format))
                    {
                        // Blocks encoded before go to the block buffer, a row being a row of blocks.
                        if (!target.encodeTexels && target.encodeBlocks && command.height != 0)
                        {
                            const uint64_t rowBytes = command.ringBytes / command.height;
                            const uint64_t at = textureMipOffset(target.desc, command.level, true) + uint64_t(command.y) * rowBytes;
                            if (at < target.encodeBlocks.length)
                            {
                                [blit copyFromBuffer:mUploadRing
                                        sourceOffset:command.ringOffset
                                            toBuffer:target.encodeBlocks
                                   destinationOffset:at
                                                size:std::min<uint64_t>(command.ringBytes, target.encodeBlocks.length - at)];
                            }
                        }
                        // Whole rows of level 0 into the texels being encoded.
                        else if (target.encodeTexels && command.level == 0 && command.x == 0 && command.width == target.desc.width)
                        {
                            const uint64_t at = uint64_t(command.y) * target.desc.width * 4;
                            [blit copyFromBuffer:mUploadRing
                                    sourceOffset:command.ringOffset
                                        toBuffer:target.encodeTexels
                               destinationOffset:at
                                            size:std::min<uint64_t>(command.ringBytes, target.encodeTexels.length - at)];
                        }
                        else
                        {
                            ++mCompressedUploadsDropped;
                        }
                    }
                    else if (texture)
                    {
                        const NSUInteger rowBytes = NSUInteger(command.width) * target.pixelBytes;
                        [blit copyFromBuffer:mUploadRing
                                   sourceOffset:command.ringOffset
                              sourceBytesPerRow:rowBytes
                            sourceBytesPerImage:rowBytes * command.height
                                     sourceSize:MTLSizeMake(command.width, command.height, 1)
                                      toTexture:texture
                               destinationSlice:0
                               destinationLevel:command.level
                              destinationOrigin:MTLOriginMake(command.x, command.y, 0)];
                    }
                    uploaded += command.ringBytes;
                    ringEnd = command.ringEnd;
                    break;
                case TextureCommand::Type::GenerateMips:
                    if (texture && textureCompressed(target.desc.format))
                    {
                        blit = encodeTexture(command.slot, commands, blit, command.readBack);
                    }
                    else if (texture && texture.mipmapLevelCount > 1)
                    {
                        // A colour image's mips are made in linear light, through an sRGB view
                        // (which needs no pixel format view usage); shaders keep the UNORM
                        // texture and decode it themselves. Luminance with alpha has no such
                        // format (RG8 sRGB would decode the alpha too): plain averages, as
                        // only without compression.
                        const MTLPixelFormat srgb = texture.pixelFormat == MTLPixelFormatRGBA8Unorm ? MTLPixelFormatRGBA8Unorm_sRGB
                                                  : texture.pixelFormat == MTLPixelFormatBGRA8Unorm ? MTLPixelFormatBGRA8Unorm_sRGB
                                                  : texture.pixelFormat == MTLPixelFormatR8Unorm    ? MTLPixelFormatR8Unorm_sRGB
                                                                                                    : MTLPixelFormatInvalid;
                        const bool decode = textureDecodeMask(target.desc) != 0 && srgb != MTLPixelFormatInvalid;
                        id<MTLTexture> mips = decode ? [texture newTextureViewWithPixelFormat:srgb] : texture;
                        [blit generateMipmapsForTexture:mips ? mips : texture];
                    }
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
        [blit endEncoding];

        if (created)
        {
            if (@available(macOS 15.0, *))
            {
                [(id<MTLResidencySet>)mResidency commit];
            }
        }
        if (ringEnd != 0)
        {
            // The ring is written again only once these copies have run.
            TextureQueue* textures = &mTextures;
            std::atomic<uint32_t>* handlers = &mRingHandlers;
            handlers->fetch_add(1, std::memory_order_relaxed);
            [commands addCompletedHandler:^(id<MTLCommandBuffer>) {
                textures->releaseRing(ringEnd);
                handlers->fetch_sub(1, std::memory_order_release);
            }];
        }
        [commands commit];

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

    id<MTLFunction> loadFunction(const std::string& dir, const char* name, std::string& error)
    {
        NSString* path = [NSString stringWithFormat:@"%s/%s.metallib", dir.c_str(), name];
        NSError* failure = nil;
        id<MTLLibrary> library = [mDevice newLibraryWithURL:[NSURL fileURLWithPath:path] error:&failure];
        if (!library)
        {
            error = std::string("cannot load ") + path.UTF8String;
            return nil;
        }
        // SPIRV-Cross renames main, because main is reserved in Metal.
        id<MTLFunction> function = [library newFunctionWithName:@"main0"];
        if (!function)
        {
            error = std::string("no entry point in ") + path.UTF8String;
        }
        return function;
    }

    struct Texture
    {
        id<MTLTexture> texture = nil;
        uint64_t bytes = 0;
        uint32_t pixelBytes = 4;
        TextureDesc desc; // metadata of the successfully created image, not queued requests
        // A compressed texture not encoded yet: uploads go to encodeTexels (RGBA8, every
        // mip), and encodeTexture() writes encodeBlocks and copies them into the texture.
        id<MTLBuffer> encodeTexels = nil;
        id<MTLBuffer> encodeBlocks = nil;
    };

    id<MTLDevice> mDevice = nil;
    id<MTLCommandQueue> mQueue = nil;
    id<MTLRenderPipelineState> mPipeline = nil;
    CAMetalLayer* mLayer = nil;
    DeviceInfo mInfo;
    std::string mError;
    uint64_t mDrawableBytes = 0;
    uint64_t mUploadBytesPerFrame = 0;
    uint64_t mFrame = 0;

    dispatch_semaphore_t mFrameSlots = nil;
    id<MTLFunction> mUIVertexFunction = nil;
    id<MTLFunction> mUIFragmentFunction = nil;
    id<MTLArgumentEncoder> mArgumentEncoder = nil;
    id<MTLBuffer> mArguments[FRAMES_IN_FLIGHT];     // the texture array of each frame in flight
    TextureSlotCopies mSlotCopies{ FRAMES_IN_FLIGHT };
    id<MTLSamplerState> mSamplers[uint32_t(UISampler::Count)]; // at mAnisotropy
    float mAnisotropy = 0.f;
    // What each frame's argument buffer holds; it keeps those samplers alive while the GPU reads them.
    id<MTLSamplerState> mCopySamplers[FRAMES_IN_FLIGHT][uint32_t(UISampler::Count)];
    float mCopyAnisotropy[FRAMES_IN_FLIGHT]{};
    id mResidency = nil; // id<MTLResidencySet>, which needs macOS 15 to name
    std::unordered_map<uint32_t, id<MTLRenderPipelineState>> mUIPipelines; // every one made so far
    std::vector<id<MTLRenderPipelineState>> mUIDrawPipelines;              // the current list's, by blend
    uint64_t mUIPipelineGeneration = 0;
    id<MTLBuffer> mUIBuffers[FRAMES_IN_FLIGHT];
    uint64_t mUIBufferGeneration[FRAMES_IN_FLIGHT]{};
    std::vector<Texture> mTextureObjects;         // by slot
    TextureReplacementState<MAX_TEXTURES> mTextureReplacements;
    uint64_t mTextureCopiesRebased = 0;
    uint64_t mTextureCopiesRejected = 0;
    std::unordered_map<uint32_t, Texture> mPendingTextures; // replacements being built, by slot
    std::vector<TextureCommand> mTextureCommands; // taken, not yet run
    size_t mTextureCommandsDone = 0;              // the front of mTextureCommands already run
    RetiredTextures mRetiredTextures;

    struct FreedTexture
    {
        id<MTLTexture> texture;
        uint64_t frame; // released from this frame on
        uint64_t bytes;
    };
    std::vector<FreedTexture> mFreedTextures;     // destroyed, waiting for the frames that may sample them
    struct FreedEncode
    {
        id<MTLBuffer> texels;
        id<MTLBuffer> blocks;
        uint64_t frame;
        uint64_t readBack; // nonzero: hand the blocks to the texture queue
        TextureDesc desc;
    };
    std::vector<FreedEncode> mFreedEncodes;       // a compressed texture's encoding buffers, until its frame is done
    id<MTLFence> mEncodeFence = nil;
    id<MTLComputePipelineState> mTextureMipPipeline = nil;
    id<MTLComputePipelineState> mEncodeBC1Pipeline = nil;
    id<MTLComputePipelineState> mEncodeBC45Pipeline = nil;
    id<MTLComputePipelineState> mEncodeBC7Pipeline = nil;
    uint64_t mEncodedTexels = 0; // this frame's, against ENCODE_TEXELS_PER_FRAME
    uint64_t mTexturesEncoded = 0;
    uint64_t mCompressedUploadsDropped = 0;
    id<MTLBuffer> mUploadRing = nil;              // texture pixels, written by the main thread
    uint64_t mUploadPieceBytes = 0;               // the most one frame copies from it
    id<MTLBuffer> mZeros = nil;
    std::atomic<uint32_t> mRingHandlers{ 0 };     // texture copies whose completion handler has not run yet

    // Command buffers that ended in error, from their completion handlers.
    struct GpuErrors
    {
        std::mutex mutex;
        uint64_t count = 0;
        std::vector<std::string> first; // a few, word for word, since the last take

        void add(const char* text)
        {
            std::lock_guard<std::mutex> lock(mutex);
            ++count;
            if (first.size() < 3)
            {
                first.push_back(text);
            }
        }
    };
    std::shared_ptr<GpuErrors> mGpuErrors = std::make_shared<GpuErrors>();
    std::chrono::steady_clock::time_point mPreviousFrameStart{};
    double mFrameSeconds = 0.0;

    struct RetiredBuffer
    {
        id<MTLBuffer> buffer;
        uint64_t frame; // released from this frame on
        MemoryCategory category;
    };

    SceneStore mSceneStore{ FRAMES_IN_FLIGHT };
    std::vector<id<MTLBuffer>> mSceneChunks;
    id<MTLBuffer> mSceneTables[SCENE_TABLES];
    id<MTLBuffer> mSceneVisible = nil;
    id<MTLBuffer> mSceneRetest = nil;
    id<MTLBuffer> mSceneSkinWork = nil; // see GpuSceneCounts::skinWork
    id<MTLBuffer> mSceneGroups = nil;
    id<MTLBuffer> mSceneCounts = nil;
    id<MTLBuffer> mScenePyramid = nil;
    id<MTLBuffer> mResolveTiles = nil; // GpuResolveTiles, sized with the scene
    id<MTLBuffer> mLightMasks = nil;   // LightMasksRef: each screen tile's lights, sized with the scene
    id<MTLBuffer> mLightViews[FRAMES_IN_FLIGHT] = {}; // GpuLights, per slot
    id<MTLComputePipelineState> mLightTilesPipeline = nil;
    uint32_t mLightCount = 0;          // lights kept this frame
    // Sun and moon shadows: see asrscene.h and the Vulkan device's members of the same names.
    id<MTLBuffer> mShadowLists = nil;
    id<MTLBuffer> mInstanceLods = nil; // GpuSceneView::instanceLods, then lodProposals and shadowReach
    uint32_t mInstanceWords = 0;       // each table's room, in instances
    bool mLodReset = true;
    id<MTLBuffer> mShadowViews = nil;
    std::vector<uint32_t> mFreshDemandSlots; // slots given a new image since the last demand pass
    id<MTLBuffer> mContactShadows = nil; // ContactShadowsRef: the contact shadow pass's work list
    id<MTLComputePipelineState> mContactSetupPipeline = nil;
    id<MTLComputePipelineState> mContactShadowsPipeline = nil;
    id<MTLTexture> mContactMask = nil; // the sun shadow mask: contact shadows, R8
    id<MTLTexture> mSunShadowScreen = nil; // the maps' shadow per opaque pixel and its blur radius, RG8 (asrSunShadowBlurC.glsl)
    id<MTLTexture> mSunShadowBlur = nil;   // the blur's pass along x
    id<MTLComputePipelineState> mSunShadowPipelines[2] = {}; // surface and terrain tiles (asrSunShadowSurfaceC, asrSunShadowTerrainC)
    id<MTLComputePipelineState> mSunShadowBlurPipeline = nil;
    // Ambient occlusion (asrAmbientOcclusionC.glsl): see recreateOcclusionTargets().
    id<MTLTexture> mSurfaceNormals = nil;       // octahedral, RG8
    id<MTLTexture> mAmbientOcclusion = nil;     // R8
    id<MTLTexture> mAmbientOcclusionBlur = nil; // R8, the blur's pass along x
    id<MTLComputePipelineState> mAmbientOcclusionPipeline = nil;
    id<MTLComputePipelineState> mWakePipeline = nil; // asrWaterWakeC.glsl
    id<MTLComputePipelineState> mImpactPipeline = nil; // asrWaterImpactC.glsl
    bool mUpdateImpacts = false;
    id<MTLComputePipelineState> mWaterPipeline = nil; // asrWaterC.glsl
    id<MTLRenderPipelineState> mWaterExclusionPipeline = nil; // asrWaterExclusionV/F.glsl
    id<MTLBuffer> mWaterExclusion[FRAMES_IN_FLIGHT]{}; // the exclusion triangles, per slot
    uint32_t mWaterExclusionTriangles = 0; // this frame's
    id<MTLTexture> mRefractionTarget = nil; // the lit image before the water, which it refracts
    id<MTLTexture> mPlanarTargets[PROBE_PLANES + 1] = {}; // the water's planar reflection being drawn: the probes' planes, then depth
    id<MTLTexture> mPlanarViews[PROBE_PLANES] = {}; // its planes as the shaders read them (35 to 37)
    id<MTLBuffer> mPlanarWork = nil;      // its light, which the water's shading reads (PlanarRef)
    uint32_t mPlanarWidth = 0;
    uint32_t mPlanarHeight = 0;
    bool mPlanarOn = false;               // drawn this frame
    bool mSpectrumRan = false;            // the waves have heights to show
    id<MTLBuffer> mSpectrumWork = nil;    // the wave spectrum's seeds, transform and slopes (asratmosphere.h)
    id<MTLBuffer> mWaterBed = nil;        // the baked water bed (WATER_BED_BYTES, prepareWaterBed())
    std::vector<uint16_t> mWaterBedTexels;
    std::shared_ptr<const WaterBed> mBakedBed;
    float mBakedWind[2]{};
    bool mWaterBedUpload = false;         // baked, not yet copied in
    id<MTLTexture> mSpectrumTexture = nil; // its slopes with mips, the last bindless slot
    id<MTLTexture> mWhitecapTexture = nil; // the long band's whitecaps (R8), with mips, the slot before the focus
    id<MTLTexture> mFocusTexture = nil;    // the light its short band focuses, with mips, the slot before
    id<MTLTexture> mRefractionDummy = nil; // fills the unused refraction slot in each phase
    id<MTLTexture> mRippleTarget = nil; // asrWater.glsl's ripple grid, two layers (binding 30)
    RippleClock mRippleClock;
    uint32_t mWaterGate = WATER_GATE_NONE; // waterGate() this frame
    bool mWaterVisible = false; // water can show this frame
    bool mWaterMoving = false;  // and lately did: see setWaterVisible()
    uint32_t mSceneSeen = SCENE_SEEN_ALL; // GpuSceneCounts::seen, from the latest readback
    uint32_t mWaterFroth = NO_SKY_TEXTURE;
    uint32_t mRippleSteps = 0; // this frame's, from advanceRipples()
    uint32_t mAOLayout = 0; // SkyInput::aoLayout() its targets were made for
    uint64_t mAOBytes = 0;  // their share of mSceneTargetBytes
    // Reflection probes (asrprobes.h, asrProbes.glsl).
    id<MTLBuffer> mProbeWork = nil;
    id<MTLBuffer> mProbeViews[FRAMES_IN_FLIGHT] = {}; // GpuProbes, per slot
    id<MTLTexture> mProbeAtlas = nil;                 // every probe's reflections
    id<MTLTexture> mProbeTargets[PROBE_PLANES + 1] = {}; // the one capture being drawn, six layers: its planes, then depth
    id<MTLComputePipelineState> mProbeCullPipeline = nil;
    id<MTLTexture> mProbeShadows = nil; // its sun and moon shadow maps, a layer each
    id<MTLRenderPipelineState> mProbeShadowPipeline = nil;
    id<MTLRenderPipelineState> mProbePipeline = nil;
    id<MTLComputePipelineState> mProbeLightPipeline = nil;
    ProbeFrame mProbeFrame;
    id<MTLBuffer> mShadowDirty[FRAMES_IN_FLIGHT] = {};
    id<MTLTexture> mSunShadow = nil;   // the working map, a layer per cascade
    id<MTLTexture> mShadowCache = nil; // static casters alone, kept between frames
    id<MTLComputePipelineState> mShadowFitPipeline = nil;
    id<MTLComputePipelineState> mShadowReceiversPipeline = nil;
    id<MTLComputePipelineState> mShadowDemandPipeline = nil;
    id<MTLRenderPipelineState> mShadowPipeline = nil;
    id<MTLRenderPipelineState> mShadowMaskedPipeline = nil;
    id<MTLRenderPipelineState> mShadowShiftPipeline = nil;
    id<MTLDepthStencilState> mShadowDepthState = nil;      // nearer the light wins
    id<MTLDepthStencilState> mShadowShiftDepthState = nil; // every texel written
    uint32_t mShadowSize = 0;
    uint32_t mWantedShadowSize = 1;
    uint32_t mShadowCascades = 0;
    float mShadowLightStep = 1.f;
    float mShadowLodTexels = 2.f;     // GpuSceneView::shadowLodTexels
    AvatarDetailInput mAvatarDetailInput{}; // from FrameInput, each frame
    AvatarDetail mAvatarDetail;       // GpuSceneView::cameraLodPixels, from the frame's GPU time
    std::atomic<float> mFrameGpuMilliseconds{ 0.f }; // the last completed command buffer's, written by its handler
    float mShadowDistance = 128.f;    // ASRendererShadowDistance: fillShadowView()
    bool mShadowReset = true;
    float mShadowInterval = 30.f;   // ASRendererShadowInterval, milliseconds
    void (*mReport)(const char* message) = nullptr; // DeviceOptions::report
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
    id<MTLBuffer> mSceneCountsTemplate = nil;
    id<MTLBuffer> mSceneViews[FRAMES_IN_FLIGHT];
    id<MTLBuffer> mSceneReadback[FRAMES_IN_FLIGHT];
    id<MTLBuffer> mSceneStaging[FRAMES_IN_FLIGHT];
    id<MTLBuffer> mSceneOverflow[FRAMES_IN_FLIGHT]; // a frame's writes past its slot, kept until the slot comes back
    id<MTLBuffer> mAuditReadback[FRAMES_IN_FLIGHT];
    // A test's linear capture: scene colour copied here, read after waitUntilCompleted.
    id<MTLBuffer> mLinearReadback = nil;
    bool mLinearWanted = false;
    uint32_t mLinearWidth = 0; // what the copy holds; 0 when nothing was copied
    uint32_t mLinearHeight = 0;
    bool mAuditWritten[FRAMES_IN_FLIGHT]{};
    id<MTLBuffer> mTextureFeedback = nil;
    id<MTLBuffer> mFeedbackReadback[FRAMES_IN_FLIGHT];
    TextureFeedback::Window mFeedbackRead[FRAMES_IN_FLIGHT]; // the window each slot's readback holds; 0 is none
    TextureFeedback::Window mFeedbackEnding;                 // the window this frame ends, when it ends one
    uint32_t mFeedbackValue = 0;                             // GpuSceneView::feedback for this frame
    std::deque<RetiredBuffer> mRetiredBuffers;
    ShaderPreparer<id<MTLComputePipelineState>> mPreparer; // busy only during initialization
    id<MTLComputePipelineState> mCullPipeline = nil;
    id<MTLComputePipelineState> mPyramidPipeline = nil;
    id<MTLComputePipelineState> mClassifyPipeline = nil;
    id<MTLComputePipelineState> mResolvePipelines[RESOLVE_KINDS] = {}; // RESOLVE_KIND_*
    id<MTLComputePipelineState> mBloomPipeline = nil;
    id<MTLComputePipelineState> mSkinPipeline = nil;
    id<MTLRenderPipelineState> mVisibilityPipeline = nil;
    id<MTLRenderPipelineState> mMaskedPipeline = nil;
    MeshDrawParts mMeshParts;  // this frame's
    bool mMeshShaders = false; // the four pipelines above and the shadow ones are mesh pipelines
    id<MTLComputePipelineState> mMeshArgumentsPipeline = nil; // asrMeshArgumentsC, with mesh shaders only
    id<MTLRenderPipelineState> mCompositePipeline = nil;
    id<MTLRenderPipelineState> mDepthCopyPipeline = nil;   // asrOverlayDepthF: phase 0 copies, 1 clears
    id<MTLDepthStencilState> mDepthState = nil;
    id<MTLDepthStencilState> mUIDepthStates[32] = {};      // by UIDepth: test, write, compare
    id<MTLTexture> mUIDepth = nil;                          // window-sized, memoryless where it can be
    float mUIWorldToWindow[16] = {};                        // this frame's, see uiWorldToWindow()
    id<MTLFence> mSceneFence = nil;
    id<MTLTexture> mVisibilityTarget = nil;
    id<MTLTexture> mDepthTarget = nil;
    id<MTLTexture> mAuditTarget = nil;
    id<MTLTexture> mSceneColorTarget = nil; // the opaque image, then Mac OIT's result in place: set 1 binding 9
    id<MTLTexture> mBloomTarget = nil;      // set 1 binding 19, see asrBloom.glsl
    id<MTLBuffer> mCaptureBuffer = nil;     // FrameCapture
    id<MTLTexture> mSelectionMask = nil;    // see ResultSelectionMask, set 1 binding 10
    id<MTLTexture> mSelectionTiles = nil;   // see ResultSelectionTiles, set 1 binding 2
    bool mFramePresented = false;           // see framePresented()
    MacOITResources mMacOIT;
    SkyTables mSky;
    OverlayResources mOverlay;
    const OverlayInput* mRecordOverlay = nullptr; // during one recordScene()
    uint32_t mWorldViewX = 0; // the world view in the window: the scene is its size
    uint32_t mWorldViewY = 0;
    uint64_t mSceneTargetBytes = 0;
    uint32_t mSceneWidth = 0;
    uint32_t mSceneHeight = 0;
    SceneStats mSceneFrameStats;

    FrameGraph mGraph;
    id<MTLCounterSampleBuffer> mPassSamples = nil;
    MTLTimestamp mClockStartCpu = 0;
    MTLTimestamp mClockStartGpu = 0;
    uint32_t mTimedPasses[FRAMES_IN_FLIGHT]{};
    uint32_t mWakeQuery[FRAMES_IN_FLIGHT]{};
    uint32_t mWakeSteps[FRAMES_IN_FLIGHT]{};
    uint64_t mSceneReadbackFrame[FRAMES_IN_FLIGHT]{}; // recorded frame plus one once its counts are copied
    const char* mTimedNames[FRAMES_IN_FLIGHT][MAX_TIMED_PASSES]{};
    MTLTimestamp mRecordGpuTime[FRAMES_IN_FLIGHT]{}; // the GPU clock when the slot's frame was recorded
    bool mPassSampled[FRAMES_IN_FLIGHT][MAX_TIMED_PASSES]{}; // whether the pass recorded its samples in that frame

    // What pass bodies work with, during one recordScene().
    id<MTLCommandBuffer> mRecordCommands = nil;
    uint32_t mRecordSlot = 0;
    ShadowRate mShadowRate{ 15000.f, 60000.f }; // the third cascade of a 61,000 crowd took 4 ms on an M4
    uint32_t mRecordPass = 0;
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
    @autoreleasepool
    {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        if (!device)
        {
            result.reason = "no Metal device";
        }
        else if (![device supportsFamily:MTLGPUFamilyApple7])
        {
            result.reason = "this GPU is older than Apple family 7";
        }
        else if (!@available(macOS 15.0, *))
        {
            result.reason = NEEDS_MACOS_15;
        }
        else
        {
            result.supported = true;
            result.info.backend = "Metal";
            result.info.vendor = "Apple";
            result.info.name = device.name.UTF8String;
            result.info.memoryBudgetBytes = device.recommendedMaxWorkingSetSize;
        }
    }
    return result;
}

std::unique_ptr<Device> Device::create(const SurfaceTarget& target, const DeviceOptions& options, std::string& error)
{
    auto device = std::make_unique<DeviceMetal>();
    if (!device->init(target, options, error))
    {
        return nullptr;
    }
    return device;
}

} // namespace asr
