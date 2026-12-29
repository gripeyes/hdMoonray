// Copyright 2023-2024 DreamWorks Animation LLC
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "DirectEngine.h"

#include <mcrt_denoise/denoiser/Denoiser.h>
#include <future>
#include <hydramoonray/Renderer.h>

#include <scene_rdl2/common/fb_util/FbTypes.h>

#include <atomic>
#include <mutex>
#include <string>

namespace hdMoonray {

/// Renders inside the host application, without Arras. The DirectEngine does the work.
class RndrRenderer : public Renderer
{
public:
    // pass number of threads, or 0 to auto-select
    RndrRenderer(uint32_t numThreads = 0);
    ~RndrRenderer();

    void beginUpdate() override;
    void endUpdate() override;
    bool isUpdateActive() const override { return mUpdateActive; }

    void pause() override;
    void resume() override;
    bool isPaused() const override { return mPaused; }

    float getProgress() const override;
    float getElapsedSeconds() const override;
    bool isFrameComplete() const override;
    bool hasFailed() const override;

    bool allocate(MoonrayOutput, PixelData&, const PixelSize&) override;
    bool resolve(MoonrayOutput, PixelData&,bool force=false) override;
    bool writeDeep() override;
    void deallocate(MoonrayOutput, PixelData&) override;

    void addDescriptors(pxr::HdRenderSettingDescriptorList&) const override;
    void applySettings(const RenderSettings&) override;
    void setExecMode(const std::string& mode);

    void invalidateAllTextureResources() override;
    void restartRenderer() override;

private:
    bool resolveBeauty(PixelData& pd, bool forceUpdate);
    bool resolveDenoised(PixelData&, bool force);
    std::string denoise(bool useAlbedo, bool useNormals);

    using State = DirectEngine::Session::State;

    std::shared_ptr<DirectEngine::Session> mSession;

    std::atomic<bool> mUpdateActive{true};      // edited, but no frame has been asked for yet
    std::atomic<bool> mRestart{true};           // start again even if the scene is the same
    std::atomic<bool> mReloadTextures{false};
    moonray::mcrt_common::ExecutionMode mMode = moonray::mcrt_common::ExecutionMode::AUTO;
    bool mPaused = false;
    std::string mExecMode = "auto";

    // Serializes beauty buffer access and settings. The task owns its snapshots
    // and denoiser until its future is ready.
    std::mutex mBeautyMutex;
    bool mDenoise = false;
    bool mDenoiseAlbedo = false;
    bool mDenoiseNormal = false;
    std::unique_ptr<moonray::denoiser::Denoiser> mDenoiser;
    std::future<std::string> mDenoiseTask; // gives an error message
    scene_rdl2::fb_util::RenderBuffer mDenoiseBuffer;
    scene_rdl2::fb_util::RenderBuffer mAlbedoGuide;
    scene_rdl2::fb_util::RenderBuffer mNormalGuide;
    unsigned mDenoiseRevision = 0;
    unsigned mDenoiseFrame = 0;
    unsigned mDenoiseActivity = ~0;

    scene_rdl2::fb_util::RenderBuffer mRenderBuffer;
    scene_rdl2::fb_util::RenderBuffer mPrimaryAovBuffer;
    scene_rdl2::fb_util::RenderBuffer mBeautyBuffer;
    scene_rdl2::fb_util::HeatMapBuffer mHeatMapBuffer;
    scene_rdl2::fb_util::FloatBuffer mWeightBuffer;
    scene_rdl2::fb_util::RenderBuffer mRenderBufferOdd;
};

}
