/**
 * @file asrprepareshaders.h
 * @author chanayane@firestorm
 * Prepares the compute shaders on several threads at start-up, while the main thread makes the rest.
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
 * $/LicenseInfo$
 */
#pragma once

#include "asrantialias.h"

#include <algorithm>
#include <condition_variable>
#include <iterator>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace asr
{

// Every compute shader a device makes at start-up, the longest to compile first. One missing here
// still works: the device makes it itself, on the main thread.
inline std::vector<const char*> startupComputeShaders(bool meshShaders)
{
    std::vector<const char*> names = {
        "asrWaterC", "asrSceneResolveSurfaceC", "asrSunShadowSurfaceC", "asrSceneResolveTerrainC",
        "asrSunShadowTerrainC", "asrSceneResolveSkyC", "asrSceneCullC", "asrProbeLightC", "asrShadowFitC",
        "asrSceneSkinC", "asrAtmosphereExposureC", "asrWaterImpactC", "asrWaterWakeC", "asrAtmosphereSkyViewC",
        "asrAtmosphereMultiscatterC", "asrAtmosphereAerialC", "asrEncodeBC7C", "asrAtmosphereTransmittanceC",
        "asrProbeCullC", "asrContactShadowsC", "asrSceneBloomC", "asrAmbientOcclusionC", "asrShadowReceiversC",
        "asrContactSetupC", "asrLightTilesC", "asrEncodeBC1C", "asrScenePyramidC", "asrSunShadowBlurC",
        "asrSceneClassifyC", "asrSceneMacOITClearC", "asrSceneMacOITResolveC", "asrEncodeBC45C", "asrShadowDemandC",
        "asrTextureMipC",
    };
    names.insert(names.end(), std::begin(ANTIALIAS_SHADERS), std::end(ANTIALIAS_SHADERS));
    if (meshShaders)
    {
        names.push_back("asrMeshArgumentsC");
    }
    return names;
}

// `Pipeline` is the backend's handle, null when making it failed.
template <typename Pipeline>
class ShaderPreparer
{
public:
    ShaderPreparer() = default;
    ShaderPreparer(const ShaderPreparer&) = delete;
    ShaderPreparer& operator=(const ShaderPreparer&) = delete;
    ~ShaderPreparer() { join(); }

    // `make(name, error)` returns a pipeline; it is called from several threads at once.
    template <typename Make>
    void start(const std::vector<const char*>& names, Make make)
    {
        for (const char* name : names)
        {
            mItems.push_back({ name });
        }
        mStop = false;
        // Half the machine: the viewer is loading its interface at the same time.
        const unsigned threads = std::min(8u, std::max(1u, std::thread::hardware_concurrency() / 2));
        for (unsigned i = 0; i < threads; ++i)
        {
            mThreads.emplace_back([this, make] { while (makeNext(make)) {} });
        }
    }

    // The pipeline of `name`, once made; false when it was never asked for, or already taken.
    // Makes others meanwhile, instead of only waiting.
    template <typename Make>
    bool take(const std::string& name, Make make, Pipeline& pipeline, std::string& error)
    {
        Item* item = nullptr;
        for (Item& candidate : mItems)
        {
            if (!candidate.taken && name == candidate.name)
            {
                item = &candidate;
            }
        }
        if (!item)
        {
            return false;
        }
        while (!isDone(*item) && makeNext(make)) {}
        std::unique_lock<std::mutex> lock(mMutex);
        mDone.wait(lock, [item] { return item->done; });
        item->taken = true;
        pipeline = item->pipeline;
        item->pipeline = Pipeline{};
        if (!item->error.empty())
        {
            error = item->error;
        }
        return true;
    }

    // Ends the threads; `discard` gets each pipeline nobody took.
    template <typename Discard>
    void finish(Discard discard)
    {
        join();
        for (Item& item : mItems)
        {
            if (!item.taken && item.pipeline)
            {
                discard(item.pipeline);
            }
        }
        mItems.clear();
    }

private:
    struct Item
    {
        const char* name = nullptr;
        Pipeline pipeline{};
        std::string error;
        bool done = false;
        bool taken = false; // main thread only
    };

    bool isDone(const Item& item)
    {
        std::lock_guard<std::mutex> lock(mMutex);
        return item.done;
    }

    template <typename Make>
    bool makeNext(const Make& make)
    {
        Item* item = nullptr;
        {
            std::lock_guard<std::mutex> lock(mMutex);
            if (mStop || mNext >= mItems.size())
            {
                return false;
            }
            item = &mItems[mNext++];
        }
        std::string error;
        Pipeline pipeline = make(item->name, error);
        {
            std::lock_guard<std::mutex> lock(mMutex);
            item->pipeline = pipeline;
            item->error = error;
            item->done = true;
        }
        mDone.notify_all();
        return true;
    }

    void join()
    {
        {
            std::lock_guard<std::mutex> lock(mMutex);
            mStop = true;
        }
        for (std::thread& thread : mThreads)
        {
            thread.join();
        }
        mThreads.clear();
    }

    std::vector<Item> mItems; // complete before the threads start
    std::vector<std::thread> mThreads;
    std::mutex mMutex;
    std::condition_variable mDone;
    size_t mNext = 0;
    bool mStop = false;
};

} // namespace asr
