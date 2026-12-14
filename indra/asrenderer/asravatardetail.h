#pragma once

#include <algorithm>
#include <cmath>

namespace asr
{

// Rigged avatar detail under a GPU frame time target (doc/ayanestorm-new-renderer-crowd-camera-lod.md).
// The camera draws a skinned binding with the coarsest LOD whose mean triangle is at most
// pixels() wide on screen (asrSceneSkinC.glsl's cameraLod()), from SL's chain or its shadow
// twin's simplified one. Distant avatars cross the threshold first; near ones keep detail.
struct AvatarDetailInput
{
    float targetFps = 60.f; // ASRenderAvatarDetailTargetFps: 0 keeps every avatar at its finest
    float pixelsMax = 8.f;  // ASRenderAvatarLodPixelsMax: the widest mean triangle the target may ask for; 0: SL's LODs only
    bool full = false;      // a snapshot: finest detail whatever the target
};

class AvatarDetail
{
public:
    // Triangles under a pixel add no detail: the threshold never goes below.
    static constexpr float PIXELS_MIN = 1.f;

    // A completed frame's GPU time, first timestamp to last: busy time, so a CPU-bound or
    // vsync-bound frame stays under the target and leaves avatar detail alone.
    void completed(const AvatarDetailInput& input, double gpuMilliseconds)
    {
        if (input.targetFps <= 0.f || gpuMilliseconds <= 0.0)
        {
            mPixels = PIXELS_MIN;
            mSmoothed = 0.0;
            return;
        }
        // Smoothed over a few frames: one slow frame (a texture upload, a shadow update) does
        // not coarsen the crowd.
        mSmoothed = mSmoothed > 0.0 ? mSmoothed + (gpuMilliseconds - mSmoothed) * 0.25 : gpuMilliseconds;
        const double ratio = mSmoothed * double(input.targetFps) / 1000.0; // above 1: too slow
        if (ratio > 0.9 && ratio <= 1.0)
        {
            return; // just under the target: hold, so the threshold does not hunt
        }
        // Triangle count goes about with 1 / width squared. At most 25% a frame: switches
        // spread over frames, and the readback's lag cannot make it overshoot far.
        const double step = std::clamp(std::sqrt(ratio), 0.8, 1.25);
        mPixels = float(std::clamp(double(mPixels) * step, double(PIXELS_MIN), double(std::max(input.pixelsMax, PIXELS_MIN))));
    }

    // 0 with pixelsMax 0: the camera draws SL's LODs only.
    float pixels(const AvatarDetailInput& input) const
    {
        if (input.pixelsMax <= 0.f)
        {
            return 0.f;
        }
        return input.full || input.targetFps <= 0.f ? PIXELS_MIN : std::min(mPixels, std::max(input.pixelsMax, PIXELS_MIN));
    }

private:
    float mPixels = PIXELS_MIN;
    double mSmoothed = 0.0;
};

} // namespace asr
