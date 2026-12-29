// Copyright 2023-2024 DreamWorks Animation LLC
// SPDX-License-Identifier: Apache-2.0

#include "RndrRenderer.h"

#include <hydramoonray/HdmLog.h>
#include <hydramoonray/RenderSettings.h>
#include <hydramoonray/Utils.h>

#include <scene_rdl2/common/fb_util/VariablePixelBuffer.h>
#include <scene_rdl2/scene/rdl2/RenderOutput.h>
#include <moonray/rendering/mcrt_common/ExecutionMode.h>
#include <moonray/rendering/rndr/RenderContext.h>
#include <moonray/rendering/rndr/RenderOutputDriver.h>

#include <pxr/base/tf/staticTokens.h>
#include <pxr/imaging/hd/renderDelegate.h>

using scene_rdl2::logging::Logger;

PXR_NAMESPACE_USING_DIRECTIVE

TF_DEFINE_PRIVATE_TOKENS(Tokens,
    (enableDenoise)
    (enableOIDN)
);

namespace hdMoonray {

namespace {

int
renderOutputIndex(const moonray::rndr::RenderContext& context, scene_rdl2::rdl2::RenderOutput* ro)
{
    const auto* rod = context.getRenderOutputDriver();
    if (!rod) return -1;
    const int numRenderOutputs = rod->getNumberOfRenderOutputs();
    for (int index = 0; index < numRenderOutputs; ++index) {
        if (ro == rod->getRenderOutput(index)) return index;
    }
    return -1; // result of bad lpe or other error
}

// The film activity starts again with every frame, so include the frame.
unsigned
pictureNumber(const DirectEngine::Session& session, const moonray::rndr::RenderContext& context)
{
    return session.frame * 0x9e3779b1u + context.getFilmActivity();
}

}

RndrRenderer::RndrRenderer(uint32_t numThreads)
    : mSession(DirectEngine::open(numThreads))
{
    mSceneContext = &mSession->context->getSceneContext();
}

RndrRenderer::~RndrRenderer()
{
    if (mDenoiseTask.valid()) mDenoiseTask.wait();
    // Cause textures to reload if run again. Nothing may render while they are removed.
    invalidateAllTextureResources();
    DirectEngine::close(mSession);
}

// Due to problems with Hydra, the RenderOutput may be null, in which case the request must
// be used to get the type and size of the buffer.
bool
RndrRenderer::allocate(MoonrayOutput output, PixelData& pd, const PixelSize& request)
{
    if (pd.mData) {
        // don't resize any existing buffer
    } else if (output.isBeauty() && request.mChannels == 4) {
        mRenderBuffer.init(request.mWidth, request.mHeight);
        mRenderBuffer.clear();
        pd.mChannels = 4;
        pd.mWidth = request.mWidth;
        pd.mHeight = request.mHeight;
        pd.mData = mRenderBuffer.getData();
    } else {
        pd.mChannels = request.mChannels;
        if (output.isValid()) {
            DirectEngine::get().withPicture(*mSession, [&](const moonray::rndr::RenderContext& context) {
                const int index = renderOutputIndex(context, output.renderOutput());
                if (index >= 0) pd.mChannels = context.getRenderOutputDriver()->getNumberOfChannels(index);
                return false; // no picture was shown
            });
        }
        pd.mWidth = request.mWidth;
        pd.mHeight = request.mHeight;
        pd.vpb.init(
            scene_rdl2::fb_util::VariablePixelBuffer::Format(
                scene_rdl2::fb_util::VariablePixelBuffer::FLOAT + pd.mChannels - 1),
            pd.mWidth, pd.mHeight);
        pd.vpb.clear();
        pd.mData = pd.vpb.getData();
    }
    return true;
}

bool
RndrRenderer::resolve(MoonrayOutput output, PixelData& pd, bool forceUpdate)
{
    if (mDenoise && output.isBeauty()) return resolveDenoised(pd, forceUpdate);

    // While a frame is prepared the host keeps showing its last picture.
    return DirectEngine::get().withPicture(*mSession, [&](const moonray::rndr::RenderContext& context) {
        const unsigned activity = pictureNumber(*mSession, context);
        if (!forceUpdate && activity == pd.filmActivity) return false;

        if (output.isBeauty()) {
            context.snapshotRenderBuffer(&mRenderBuffer, true, true, /* usePrimaryAov */ false);
            pd.mChannels = 4;
            pd.mWidth = mRenderBuffer.getWidth();
            pd.mHeight = mRenderBuffer.getHeight();
            pd.mData = mRenderBuffer.getData();
            pd.filmActivity = activity;
            return true;
        }

        const int index = renderOutputIndex(context, output.renderOutput());
        if (index < 0) return false;
        const auto* rod = context.getRenderOutputDriver();

        // read other buffers needed to perform snapshot
        if (rod->requiresRenderBuffer(index)) {
            context.snapshotRenderBuffer(&mPrimaryAovBuffer, true, true, /* usePrimaryAov */ true);
        }
        if (rod->requiresHeatMap(index)) {
            context.snapshotHeatMapBuffer(&mHeatMapBuffer, true, true);
        }
        if (rod->requiresWeightBuffer(index)) {
            context.snapshotWeightBuffer(&mWeightBuffer, true, true);
        }
        if (rod->requiresRenderBufferOdd(index)) {
            context.snapshotRenderBufferOdd(&mRenderBufferOdd, true, true);
        }
        context.snapshotRenderBuffer(&mBeautyBuffer, true, true, /* usePrimaryAov */ false);

        context.snapshotRenderOutput(
            &pd.vpb, index,
            &mPrimaryAovBuffer, &mBeautyBuffer, &mHeatMapBuffer, &mWeightBuffer, &mRenderBufferOdd,
            true, true);
        pd.mChannels = unsigned(pd.vpb.getFormat()) - unsigned(scene_rdl2::fb_util::VariablePixelBuffer::FLOAT) + 1;
        pd.mWidth = pd.vpb.getWidth();
        pd.mHeight = pd.vpb.getHeight();
        pd.mData = pd.vpb.getData();
        pd.filmActivity = activity;
        return true;
    });
}

bool
RndrRenderer::resolveDenoised(PixelData& pd, bool force)
{
    // The host does not ask again after the last picture, so wait for that one. All others are
    // shown when they are ready.
    const bool last = force || DirectEngine::get().poll(*mSession) == State::COMPLETE;
    bool changed = false;

    const auto finishTask = [&] {
        const std::string error = mDenoiseTask.get();
        if (!error.empty()) {
            Logger::error("Denoising failed and is now off: ", error);
            mDenoiser.reset();
            mDenoise = false;
        }
        std::swap(mRenderBuffer, mDenoiseBuffer); // copies would share their memory
        pd.mChannels = 4;
        pd.mWidth = mRenderBuffer.getWidth();
        pd.mHeight = mRenderBuffer.getHeight();
        pd.mData = mRenderBuffer.getData();
        // Never the number of a plain picture, so that turning denoising off shows that one
        pd.filmActivity = ~mDenoiseActivity;
        changed = true;
    };

    const auto startTask = [&] {
        const bool snapshot = DirectEngine::get().withPicture(*mSession,
                [&](const moonray::rndr::RenderContext& context) {
            const unsigned activity = pictureNumber(*mSession, context);
            if (!force && ~activity == pd.filmActivity) return false;
            context.snapshotRenderBuffer(&mDenoiseBuffer, true, true, /* usePrimaryAov */ false);
            mDenoiseActivity = activity;
            return true;
        });
        if (snapshot) {
            mDenoiseTask = std::async(std::launch::async, [this] { return denoise(mDenoiseBuffer); });
        }
        return snapshot;
    };

    if (mDenoiseTask.valid()) {
        if (!last && mDenoiseTask.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return false;
        finishTask();
    }
    if (mDenoise && startTask() && last) finishTask();
    return changed;
}

std::string
RndrRenderer::denoise(scene_rdl2::fb_util::RenderBuffer& buffer)
{
    using moonray::denoiser::Denoiser;
    const int width = buffer.getWidth();
    const int height = buffer.getHeight();
    std::string error;
    if (!mDenoiser || mDenoiser->imageWidth() != width || mDenoiser->imageHeight() != height) {
        mDenoiser = std::make_unique<Denoiser>(moonray::denoiser::OPEN_IMAGE_DENOISE, width, height,
                                               /* useAlbedo */ false, /* useNormals */ false, &error);
    }
    if (error.empty()) {
        float* const pixels = reinterpret_cast<float*>(buffer.getData());
        mDenoiser->denoise(pixels, nullptr, nullptr, pixels, &error);
    }
    return error;
}

void
RndrRenderer::deallocate(MoonrayOutput output, PixelData& pd)
{
    if (output.isBeauty()) {
        mRenderBuffer.cleanUp();
    } else {
        // free other buffers that may have been allocated:
        mPrimaryAovBuffer.cleanUp();
        mBeautyBuffer.cleanUp();
        mHeatMapBuffer.cleanUp();
        mWeightBuffer.cleanUp();
        mRenderBufferOdd.cleanUp();
    }
}

void
RndrRenderer::addDescriptors(HdRenderSettingDescriptorList& descriptors) const
{
    // The names of the Arras renderer. Either one turns denoising on.
    descriptors.push_back({ "Enable Denoising", Tokens->enableDenoise,
                            VtValue(getEnv("HDMOONRAY_ENABLE_DENOISE", false)) });
    descriptors.push_back({ "Enable OIDN", Tokens->enableOIDN,
                            VtValue(getEnv("HDMOONRAY_ENABLE_DENOISE_OIDN", false)) });
}

void
RndrRenderer::applySettings(const RenderSettings& settings)
{
    setExecMode(settings.getExecutionMode());
    mDenoise = settings.get<bool>(Tokens->enableDenoise) || settings.get<bool>(Tokens->enableOIDN)
               || settings.getStageDenoise();
    if (!mDenoise) {
        if (mDenoiseTask.valid()) mDenoiseTask.get();
        mDenoiser.reset();
        mDenoiseBuffer.cleanUp();
    }
}

void
RndrRenderer::setExecMode(const std::string& mode)
{
    using moonray::mcrt_common::ExecutionMode;
    if (mExecMode == mode) return;
    ExecutionMode value;
    if (mode == "auto") value = ExecutionMode::AUTO;
    else if (mode == "vectorized") value = ExecutionMode::VECTORIZED;
    else if (mode == "scalar") value = ExecutionMode::SCALAR;
    else if (mode == "xpu") value = ExecutionMode::XPU;
    else {
        Logger::error("Invalid execution mode ", mode);
        return;
    }
    beginUpdate(); // the next frame uses the new mode
    mSession->options->setDesiredExecutionMode(value);
    mExecMode = mode;
}

void
RndrRenderer::invalidateAllTextureResources()
{
    beginUpdate();
    try {
        mSession->context->invalidateAllTextureResources();
    } catch (const std::exception &e) {
        // ignore "No Attribute named 'positive x texture'"
        Logger::warn(e.what());
    }
}

void
RndrRenderer::restartRenderer()
{
    // There is no process to replace. Start the frame again with fresh textures.
    invalidateAllTextureResources();
}

float
RndrRenderer::getProgress() const
{
    const State state = DirectEngine::get().poll(*mSession);
    if (state == State::COMPLETE) return 1.f;
    float progress = 0.f;
    if (state == State::RENDERING) {
        DirectEngine::get().withPicture(*mSession, [&](const moonray::rndr::RenderContext& context) {
            progress = context.getFrameProgressFraction(nullptr, nullptr);
            return false; // no picture was shown
        });
    }
    return progress;
}

float
RndrRenderer::getElapsedSeconds() const
{
    std::lock_guard<std::mutex> guard(DirectEngine::get().mutex());
    if (mSession->frame == 0) return 0.f;
    return std::chrono::duration<float>(DirectEngine::Clock::now() - mSession->startTime).count();
}

// This can be called by several threads of the host at the same time. None may return before
// rendering has stopped.
void
RndrRenderer::beginUpdate()
{
    if (mEditing) return;
    DirectEngine::get().beginEdit(*mSession);
    mPending = true;
    mEditing = true;
}

void
RndrRenderer::endUpdate()
{
    if (!isUpdateActive()) return;
    DirectEngine::get().endEdit(*mSession, /* render */ true);
    mEditing = false;
    mPending = false;
}

void
RndrRenderer::suspendUpdate()
{
    if (!mEditing) return;
    DirectEngine::get().endEdit(*mSession, /* render */ false);
    mEditing = false;
}

void
RndrRenderer::pause()
{
    mPaused = true;
    DirectEngine::get().setPaused(*mSession, true);
}

void
RndrRenderer::resume()
{
    mPaused = false;
    DirectEngine::get().setPaused(*mSession, false);
}

bool
RndrRenderer::isFrameComplete() const
{
    if (isUpdateActive()) return false;
    const State state = DirectEngine::get().poll(*mSession);
    // Report the status in the viewport from the thread that reads it.
    {
        std::lock_guard<std::mutex> guard(DirectEngine::get().mutex());
        const_cast<RndrRenderer*>(this)->setStatusString(mSession->status);
    }
    return state == State::COMPLETE || state == State::FAILED;
}

bool
RndrRenderer::hasFailed() const
{
    return DirectEngine::get().poll(*mSession) == State::FAILED;
}

}
