/**
 * @file asrdevice.h
 * asrdevice.h
 * The renderer's connection to the GPU: one interface, with a Vulkan backend on
 * Windows and a native Metal backend on macOS. It draws the scene, the UI and the
 * test triangle so far, and grows into the full backend layer of section 2 of
 * doc/ayanestorm-new-renderer-plan.md. Create it on one thread and use it on
 * another if needed, but only one thread may use it at a time, apart from
 * textures(), scene() and sceneStats().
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
#pragma once

#include "asratmosphere.h"
#include "asravatardetail.h"
#include "asrcullstats.h"
#include "asrmemorybudget.h"
#include "asrscene.h"
#include "asrtexturequeue.h"
#include "asruilist.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace asr
{

// The platform window to present into.
struct SurfaceTarget
{
    void* nativeWindow = nullptr;   // HWND on Windows, NSView* on macOS
    void* nativeInstance = nullptr; // HINSTANCE on Windows, unused on macOS
};

struct DeviceOptions
{
    std::string shaderDir;   // folder holding the compiled shaders
    bool validation = false; // Vulkan validation layers, when installed, GPU-assisted checks included
    bool validationLight = false; // with validation: only GPU-assisted buffer address checks, fast enough for the viewer
    void (*report)(const char* message) = nullptr; // where validation errors go; stderr when null
    bool vsync = false;      // off by default: the renderer has no built-in cap
    uint64_t memoryCapBytes = 0; // lowers the memory budget; 0 means no cap
    bool occlusion = true;   // off: for measuring what occlusion culling saves
};

struct DeviceInfo
{
    std::string backend;
    std::string vendor; // named as GL drivers name it, which the viewer's GPU checks expect
    std::string name;
    uint64_t memoryBudgetBytes = 0; // Vulkan device-local heap, or Metal working set
    float prepareSeconds = 0.f;     // making every pipeline at start-up
};

// Whether this machine can run the renderer, known before any window exists.
struct ProbeResult
{
    bool supported = false;
    std::string reason; // why not, when supported is false
    DeviceInfo info;
};

// One frame's work.
// What is drawn over the scene besides the UI: HUDs and selection outlines.
struct OverlayInput
{
    bool hud = false;               // draw HUD instances, as LLPipeline::sShowHUDAttachments
    float hudViewProjection[16]{};  // HUD space to clip, column-major, Y down, reversed depth
    bool outlines = false;          // selection outlines shown, as the build tools' toggles say
    bool faceHighlights = false;    // faces the face tool selected are tinted
    bool hiddenSelections = false;  // outline what other objects hide too, fainter
    float outlineWidth = 3.f;       // pixels, up to 4
    float selectionColors[SELECTION_COLORS][4]{}; // SELECTION_COLOR_* in asrscene.h
};

// How scene colour becomes the window's: the viewer's graphics preferences, as GL reads them.
struct ToneInput
{
    float exposure = 1.f;                 // RenderExposure
    float mix = 0.7f;                     // RenderTonemapMix
    uint32_t mapper = TONE_MAPPER_ACES;   // RenderTonemapType: TONE_MAPPER_* in asrscene.h
    float bloom = 0.04f;                 // ASRendererBloomStrength
    float glow = 0.f;                     // RenderGlowStrength, 0 with RenderGlow off
    float glowDelta = 1.3f / 512.f;       // sample spacing in screen UV, as LLPipeline::generateGlow
    uint32_t glowIterations = 2;          // pairs of horizontal and vertical passes
    bool glowHDR = false;                 // allow values above one in the blur
    float adaptation = 0.7f;              // ASRendererExposureAdaptation
    uint32_t smaa = 0;                    // 0 off, else its quality plus one (RenderFSAAType, RenderFSAASamples)
    float sharpness = 0.f;                // RenderCASSharpness, 0 off to 1
};

// Both backends finish linear bloom before reusing its smaller levels for display-space glow.
template<class Dispatch>
void dispatchBloomPasses(const ToneInput& tone, Dispatch dispatch)
{
    if (tone.bloom > 0.f)
    {
        for (uint32_t level = 0; level < BLOOM_LEVELS; ++level)
        {
            dispatch(level, 0);
        }
        for (uint32_t level = BLOOM_LEVELS - 1; level-- > 0;)
        {
            dispatch(level, BLOOM_UP);
        }
    }
    if (tone.glow > 0.f)
    {
        dispatch(1, GLOW_EXTRACT);
        const uint32_t hdr = tone.glowHDR ? GLOW_HDR : 0u;
        for (uint32_t i = 0; i < tone.glowIterations; ++i)
        {
            dispatch(1, GLOW_HORIZONTAL | hdr);
            dispatch(1, GLOW_VERTICAL | hdr);
        }
    }
}

// Shadow preferences, as OpenGL reads them.
struct ShadowInput
{
    uint32_t detail = 1;          // RenderShadowDetail: 0 none, 1 sun and moon, 2 also projectors (step 3)
    float resolutionScale = 1.f;  // RenderShadowResolutionScale: see shadowMapSize() in asrscene.h
    float sunStep = 0.25f;        // ASRendererShadowSunStep, degrees: SHADOW_LIGHT_STEP; 0 follows the light every frame
    float interval = 30.f;        // ASRendererShadowInterval, milliseconds between shadow updates; 0 every frame
    float lodTexels = 2.f;        // ASRendererShadowLodTexels: GpuSceneView::shadowLodTexels
    float distance = 128.f;       // ASRendererShadowDistance, metres the cascades reach (at most the draw distance)
    uint32_t projectors = 4;      // ASRendererProjectorShadows: shadowed projectors at most (detail 2), MAX_LOCAL_SHADOWS
};

// The presented frame, read back for tests (asrenderer_test --screenshot): 8-bit RGBA, top row
// first. done stays false when the device needs a frame to get ready (Metal's layer turning
// readable); ask again on the next frame.
struct FrameCapture
{
    std::vector<uint8_t> rgba;
    uint32_t width = 0;
    uint32_t height = 0;
    bool done = false;
    // Also asked: the scene colour before tone mapping, pre-exposed, RGBA at the
    // scene's size, top row first (alpha is glow), as IEEE half floats. Empty when the
    // frame drew no scene.
    bool linear = false;
    std::vector<uint16_t> linearRgba;
    uint32_t linearWidth = 0;
    uint32_t linearHeight = 0;
};

struct FrameInput
{
    uint32_t width = 0; // in pixels; a change of size recreates what depends on it
    uint32_t height = 0;
    float seconds = 0.f;
    bool testTriangle = false;
    const UIList* ui = nullptr; // drawn on top; stays valid during the call
    const SceneCamera3D* camera = nullptr; // the scene is drawn when this is set
    const SkyInput* sky = nullptr;         // the scene's sky; earthSky() when not set
    ToneInput tone{};
    ShadowInput shadow{};
    AvatarDetailInput avatarDetail{};
    float anisotropy = 1.f; // RenderAnisotropicLevel: every linear sampler's, 1 for none, up to the device's
    bool audit = false; // also looks for clusters occlusion culling lost
    OverlayInput overlay{}; // with the scene only
    // Where the scene goes in the window, as OpenGL's world view: x, y from the top left,
    // width, height, in pixels. The rest is the UI's. A width of 0 is the whole window.
    uint32_t worldView[4]{};
    FrameCapture* capture = nullptr; // set: the presented image is read back; waits for the GPU
};

constexpr uint32_t MAX_TIMED_PASSES = 72; // every scene pass, audit and feedback included

// One pass of the frame graph. On Vulkan it runs from the end of the last pass to its
// own end, so barriers count too and the passes add up to the frame's GPU time. On Metal
// it is the pass's own span, and passes can overlap, because a tile GPU splits vertices
// and fragments and each runs when it can.
struct PassTime
{
    const char* name = nullptr;
    double milliseconds = 0.0;
    double vertexMilliseconds = 0.0; // Metal draws: the part before fragments start
};

// The newest figures the scene has reported.
struct SceneStats
{
    uint32_t instances = 0;           // instance slots the culling walks
    uint64_t triangles = 0;           // in all instances, before culling
    uint64_t earlyClusters = 0;       // drawn by the first phase
    uint64_t lateClusters = 0;        // found by the second
    uint64_t shadowClusters = 0;      // static shadow list entries, redrawn into dirty tiles, every shadow view
    uint64_t shadowMovingClusters = 0; // moving ones, drawn every frame
    uint64_t shadowMovingKinds[SCENE_KINDS] = {}; // the same per kind (SCENE_KINDS order)
    // --audit only: shadow casters' triangles, static [0] and moving [1], per cascade, and
    // those drawn into more than one cascade, once per further cascade (GpuSceneCounts).
    uint64_t shadowViewTriangles[2][SHADOW_CASCADES] = {};
    uint64_t shadowRepeatTriangles[2] = {};
    uint32_t movingInstances = 0;     // INSTANCE_MOVING: moved within SHADOW_SETTLE_FRAMES
    uint32_t skinnedBindings = 0;     // rigged faces on skeletons (attached ones are moving content too)
    uint32_t skinnedInstances = 0;    // the same without shadow twins: skinnedBindings - this is the faces with a twin
    uint64_t retestEntries = 0;       // what the first phase left for the second
    uint64_t groupEntries = 0;        // cluster groups tested a thread per cluster, both phases
    CullListStats cullLists;         // peak admitted entries and matching room for each list
    uint32_t guardBits = 0;           // temporary: the resolve's failed checks since the start, GUARD_*
    uint64_t guardPixels = 0;         // pixels they stopped, since the start
    uint32_t guardValue = 0;          // the largest bad value seen
    // What the latest finished frame showed under the mouse, wherever SceneCamera3D::cursor was then.
    float cursor[2] = { -1.f, -1.f };
    bool cursorHit = false;           // false: the sky
    bool cursorLayer = false;         // a blended surface is first
    float cursorPoint[3] = {};        // in the scene
    float cursorBehind = 0.f;         // metres from it to the solid surface behind; 0 when it is that one, or none
    uint32_t cursorInstance = 0;      // 1 + the solid surface's instance
    uint32_t cursorGeometry = 0;      // temporary, for the avatar ghosts: what the store holds of that instance
    uint32_t cursorSkeleton = 0;
    uint64_t droppedEntries = 0;      // turned away by a full cull list, since the start
    uint32_t droppedFirst[5] = {};    // the first of them: GpuSceneCounts::droppedFirst
    uint64_t auditErrorPixels = 0;    // pixels that a wrongly hidden cluster should have covered
    uint64_t auditedFrames = 0;
    uint64_t skinAuditSamples = 0;
    uint64_t skinAuditErrors = 0;
    float skinAuditMaxError = 0.f;
    uint64_t pendingGeometries = 0;
    uint32_t chunks = 0;              // geometry chunks in use
    uint64_t paletteEnd = 0;          // entries a skin job runs over, and those in use
    uint64_t paletteLive = 0;
    uint64_t vertexBlockEnd = 0;
    uint64_t vertexBlockLive = 0;
    uint64_t clusterBlockEnd = 0;
    uint64_t clusterBlockLive = 0;
    // Temporary, for the log: where geometry memory goes. The rest of it is lists.
    uint64_t chunkBytes = 0;              // every geometry chunk
    uint64_t chunkFreeBytes = 0;          // free inside them
    uint64_t tableBytes = 0;              // every scene table's capacity
    uint64_t skinnedPositionBytes = 0;    // of which deformed positions
    uint64_t clusterTableBytes = 0;       // and clusters, sources' and deformed copies'
    uint64_t textureCopiesRebased = 0;    // queued shrink used a different actual resident mip
    uint64_t textureCopiesRejected = 0;   // invalid copies kept their previous published image
    float avatarLodPixels = 0.f;          // GpuSceneView::cameraLodPixels of the last frame recorded
    uint32_t passCount = 0;
    PassTime passes[MAX_TIMED_PASSES];
    // Raw time of the last completed wake dispatch batch. Idle frames dilute the pass average.
    uint64_t wakeFrame = 0;
    uint32_t wakeSteps = 0;
    double wakeMilliseconds = 0.0;
};

// What the GPU saw of textures since the last take: for each slot seen, log2 of the texels
// across it needed at its sharpest. See FEEDBACK_SAMPLES in asrscene.h.
struct TextureFeedback
{
    using Clock = std::chrono::steady_clock;

    Clock::time_point since{}; // when the oldest window in it began
    std::vector<uint32_t> slots;
    std::vector<uint8_t> levels; // one per slot
    uint32_t windows = 0;        // how many windows it holds; 0 is none

    struct Window
    {
        uint32_t number = 0;
        Clock::time_point start{};
    };

    // Render thread: picks the windows. Shared by the backends.
    class Collector
    {
    public:
        // Once a frame with a scene: the value for GpuSceneView::feedback. True when this
        // frame is the last of its window, given in `ended`, whose words are then read back
        // after this frame's resolve.
        bool frame(Clock::time_point now, uint32_t& value, Window& ended);

        // True once each time the words have to be cleared before the next resolve: at
        // the start, and when window numbers wrap.
        bool takeClear();

    private:
        Window mWindow{ 1, {} };
        uint32_t mFrames = 0;
        bool mStarted = false;
        bool mClear = true;
    };

    // Adds what one window saw, from all MAX_TEXTURES words read back: a word belongs to
    // the window when its upper part is the window's number. A slot seen in several
    // windows keeps its largest level.
    void add(const uint32_t* words, const Window& window);

    void clear();

private:
    std::vector<uint32_t> mPosition; // per slot: its index in slots, plus 1, or 0
};

// A window lasts this long, and at least FEEDBACK_SAMPLES frames, so every pixel is seen.
constexpr std::chrono::milliseconds FEEDBACK_WINDOW(100);
constexpr uint64_t FEEDBACK_BYTES = uint64_t(MAX_TEXTURES) * sizeof(uint32_t);

// Where the render thread's time went inside one frame, in seconds. The parts between record
// and submit are inside record. Every figure stays 0 on a backend that does not report them.
struct FrameParts
{
    double waitForGpu = 0.0;
    double acquire = 0.0;
    double prepareUI = 0.0;
    double record = 0.0;
    double retireTextures = 0.0;  // images whose last frame is done, destroyed
    double textureCommands = 0.0; // creates, uploads and mips from the texture queue
    double readResults = 0.0;     // pass times, counts and texture feedback of a finished frame
    double sceneUpdate = 0.0;
    double sceneGrowth = 0.0;     // scene tables and lists made larger
    double sceneStaging = 0.0;    // scene writes copied to the staging buffer
    double submit = 0.0;
    double present = 0.0;
    uint32_t texturesRetired = 0;
    uint32_t texturesCreated = 0;
    uint64_t textureUploadBytes = 0;
    uint32_t textureCommandsLeft = 0; // for later frames, once this one's time or share of the ring ran out
    uint64_t sceneStagingBytes = 0;
};

class Device
{
public:
    // Needs no window, and leaves nothing behind. The viewer calls it before
    // creating its window, to choose between this renderer and OpenGL.
    static ProbeResult probe();

    // Returns null and sets error when the device cannot be created, so the
    // caller can fall back to OpenGL.
    static std::unique_ptr<Device> create(const SurfaceTarget& target, const DeviceOptions& options,
                                          std::string& error);

    virtual ~Device() = default;

    virtual const DeviceInfo& info() const = 0;

    MemoryBudget& memoryBudget() { return mMemoryBudget; }

    // Reads the driver's current figure into memoryBudget(), so the budget
    // follows what other applications are using.
    virtual void refreshMemoryBudget() = 0;

    // The one part of a device the main thread may use while the render thread runs.
    TextureQueue& textures() { return mTextures; }
    SceneQueue& scene() { return mScene; }

    SceneStats sceneStats()
    {
        std::lock_guard<std::mutex> lock(mSceneStatsMutex);
        return mSceneStats;
    }

    // Main thread: what the GPU saw of textures since the last call. False when nothing
    // new came. The vectors are reused, so pass the same one each time.
    bool takeTextureFeedback(TextureFeedback& feedback)
    {
        std::lock_guard<std::mutex> lock(mFeedbackMutex);
        if (mFeedback.windows == 0)
        {
            return false;
        }
        std::swap(feedback, mFeedback);
        mFeedback.clear();
        return true;
    }

    // Draws and presents one frame. Returns false on an unrecoverable error,
    // described by lastError().
    virtual bool renderFrame(const FrameInput& input) = 0;

    // Render thread: the parts of the frame renderFrame() just drew.
    virtual FrameParts frameParts() const { return {}; }

    // Render thread: whether the last renderFrame() handed an image to the screen. It can
    // succeed without one: no drawable, a zero-sized or out-of-date surface (F10).
    virtual bool framePresented() const { return true; }

    virtual const std::string& lastError() const = 0;

    // Errors reported by the validation layers. Always 0 on Metal.
    virtual uint32_t validationErrors() const = 0;

    // Any thread: GPU work that ended in error since the last call, with the first few
    // word for word, or empty. Metal only: Vulkan loses the device instead, and says so.
    virtual std::string takeGpuErrors() { return std::string(); }

    // Tests, between frames: one mip of a texture as the GPU samples it, RGBA8, decoded
    // by the hardware when compressed. Waits for the device. False where not supported.
    virtual bool readTexture(uint32_t /*slot*/, uint32_t /*level*/, std::vector<uint8_t>& /*rgba*/) { return false; }
    // Tests, between frames: one mip as stored, blocks for a compressed format, rows tightly
    // packed. Waits for the device.
    virtual bool readTextureData(uint32_t /*slot*/, uint32_t /*level*/, std::vector<uint8_t>& /*data*/) { return false; }

protected:
    void setDriverBudget(uint64_t bytes)
    {
        const uint64_t allocatorUsed = allocatorUsedBytes.load();
        const uint64_t resident = allocatorUsed != 0 ? allocatorUsed : mMemoryBudget.totalUsed();
        mMemoryBudget.setBudget(workingVRAMBudget(bytes, driverUsageBytes.load(), resident, mMemoryCapBytes));
    }

    // Passes vary from frame to frame, so one frame's time says little. Each figure follows
    // its pass by name: a pass that comes and goes (sky tables) moves the others' places,
    // and a figure keyed by place would start again from one frame each time.
    static void recordPassTime(PassTime* passes, uint32_t index, const char* name, double milliseconds, double vertexMilliseconds)
    {
        constexpr double NEW_WEIGHT = 1.0 / 64.0;
        if (passes[index].name != name)
        {
            for (uint32_t other = 0; other < MAX_TIMED_PASSES; ++other)
            {
                if (other != index && passes[other].name == name)
                {
                    std::swap(passes[index], passes[other]);
                    break;
                }
            }
        }
        PassTime& pass = passes[index];
        if (pass.name != name)
        {
            pass.name = name;
            pass.milliseconds = milliseconds;
            pass.vertexMilliseconds = vertexMilliseconds;
            return;
        }
        pass.milliseconds += (milliseconds - pass.milliseconds) * NEW_WEIGHT;
        pass.vertexMilliseconds += (vertexMilliseconds - pass.vertexMilliseconds) * NEW_WEIGHT;
    }

    void publishSceneStats(const SceneStats& stats)
    {
        std::lock_guard<std::mutex> lock(mSceneStatsMutex);
        mSceneStats = stats;
    }

    // Render thread: a window's words have come back.
    void publishTextureFeedback(const uint32_t* words, const TextureFeedback::Window& window)
    {
        std::lock_guard<std::mutex> lock(mFeedbackMutex);
        mFeedback.add(words, window);
    }

    TextureFeedback::Collector mFeedbackCollector;

    MemoryBudget mMemoryBudget;
    TextureQueue mTextures{ &mMemoryBudget };
    SceneQueue mScene;
    std::mutex mSceneStatsMutex;
    SceneStats mSceneStats;
    std::mutex mFeedbackMutex;
    TextureFeedback mFeedback;
    uint64_t mMemoryCapBytes = 0;

public:
    // Temporary, for the log: what the driver says this process uses and may use. Over its
    // budget, the system moves memory out of VRAM and passes on big buffers slow down.
    std::atomic<uint64_t> driverBudgetBytes{ 0 };
    std::atomic<uint64_t> driverUsageBytes{ 0 };
    // Vulkan: what the allocator holds from the driver, and what of it is handed out. The
    // difference is free space inside its blocks, which no limit of ours sees.
    std::atomic<uint64_t> allocatorBlockBytes{ 0 };
    std::atomic<uint64_t> allocatorUsedBytes{ 0 };
};

} // namespace asr
