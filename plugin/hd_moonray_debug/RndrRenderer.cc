// Copyright 2023-2024 DreamWorks Animation LLC
// SPDX-License-Identifier: Apache-2.0

#include "RndrRenderer.h"

#include <hydramoonray/HdmLog.h>
#include <hydramoonray/RenderSettings.h>
#include <hydramoonray/Utils.h>

#include <scene_rdl2/common/fb_util/VariablePixelBuffer.h>
#include <scene_rdl2/scene/rdl2/BinaryWriter.h>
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
    (denoiseAlbedoGuiding)
    (denoiseNormalGuiding)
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
        // The one of the host has the same name
        if (ro->getName() == rod->getRenderOutput(index)->getName()) return index;
    }
    return -1; // result of bad lpe or other error
}

// The film activity starts again with every frame, so include the frame.
unsigned
pictureNumber(unsigned frame, const moonray::rndr::RenderContext& context)
{
    return frame * 0x9e3779b1u + context.getFilmActivity();
}

int
guideAovIndex(const moonray::rndr::RenderOutputDriver& driver, int outputIndex)
{
    if (outputIndex < 0 || driver.getNumberOfChannels(outputIndex) != 3) return -1;
    return driver.getAovBuffer(outputIndex);
}

}

RndrRenderer::RndrRenderer(uint32_t numThreads)
    : mSession(DirectEngine::open(numThreads))
{
    mSceneContext = mSession->scene.get();
}

RndrRenderer::~RndrRenderer()
{
    if (mDenoiseTask.valid()) mDenoiseTask.wait();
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
        std::lock_guard<std::mutex> guard(mBeautyMutex);
        mRenderBuffer.init(request.mWidth, request.mHeight);
        mRenderBuffer.clear();
        pd.mChannels = 4;
        pd.mWidth = request.mWidth;
        pd.mHeight = request.mHeight;
        pd.mData = mRenderBuffer.getData();
    } else {
        pd.mChannels = request.mChannels;
        if (output.cryptomatteLayer() >= 0) {
            pd.mChannels = 4;
        } else if (output.isValid()) {
            DirectEngine::get().withPicture(*mSession, [&](const moonray::rndr::RenderContext& context, unsigned) {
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
    if (output.isBeauty()) {
        std::lock_guard<std::mutex> guard(mBeautyMutex);
        if (mDenoise) return resolveDenoised(pd, forceUpdate);
        return resolveBeauty(pd, forceUpdate);
    }

    return DirectEngine::get().withPicture(*mSession, [&](const moonray::rndr::RenderContext& context, unsigned frame) {
        const unsigned activity = pictureNumber(frame, context);
        if (!forceUpdate && activity == pd.filmActivity) return false;

        if (output.cryptomatteLayer() >= 0) {
            if (!context.snapshotCryptomatte(&pd.vpb, output.cryptomatteLayer())) return false;
            pd.mChannels = 4;
            pd.mWidth = pd.vpb.getWidth();
            pd.mHeight = pd.vpb.getHeight();
            pd.mData = pd.vpb.getData();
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
RndrRenderer::writeDeep()
{
    DirectEngine::get().withPicture(*mSession, [&](const moonray::rndr::RenderContext& context, unsigned) {
        const auto* driver = context.getRenderOutputDriver();
        const auto* deep = context.getDeepBuffer();
        if (!deep) {
            Logger::error("The picture has no deep samples");
            return false;
        }
        driver->writeDeep(*deep);
        driver->loggingErrorAndInfo(nullptr);
        return true;
    });
    return true;
}

bool
RndrRenderer::resolveBeauty(PixelData& pd, bool forceUpdate)
{
    // While a frame is prepared the host keeps showing its last picture.
    return DirectEngine::get().withPicture(*mSession, [&](const moonray::rndr::RenderContext& context, unsigned frame) {
        const unsigned activity = pictureNumber(frame, context);
        if (!forceUpdate && activity == pd.filmActivity) return false;
        context.snapshotRenderBuffer(&mRenderBuffer, true, true, /* usePrimaryAov */ false);
        pd.mChannels = 4;
        pd.mWidth = mRenderBuffer.getWidth();
        pd.mHeight = mRenderBuffer.getHeight();
        pd.mData = mRenderBuffer.getData();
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
        std::lock_guard<std::mutex> guard(DirectEngine::get().mutex());
        if (mDenoiseFrame != mSession->frame || mSession->state == State::FAILED) {
            if (!error.empty()) mDenoiser.reset();
            return;
        }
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
        pd.filmActivity = mDenoiseActivity;
        changed = true;
    };

    const auto startTask = [&] {
        bool useAlbedo = false;
        bool useNormals = false;
        const bool snapshot = DirectEngine::get().withPicture(*mSession,
                [&](const moonray::rndr::RenderContext& context, unsigned frame) {
            // An even revision offset keeps this distinct from the raw picture of the same film.
            const unsigned activity = ~pictureNumber(frame, context) + mDenoiseRevision * 0x9e3779b0u;
            if (!force && activity == pd.filmActivity) return false;
            context.snapshotRenderBuffer(&mDenoiseBuffer, true, true, /* usePrimaryAov */ false);
            const auto* driver = context.getRenderOutputDriver();
            if (driver && (mDenoiseAlbedo || mDenoiseNormal)) {
                const int normal = mDenoiseNormal ? guideAovIndex(*driver, driver->getDenoiserNormalInput()) : -1;
                // OIDN's beauty filter needs albedo whenever it uses normals.
                const int albedo = mDenoiseAlbedo || normal >= 0 ?
                    guideAovIndex(*driver, driver->getDenoiserAlbedoInput()) : -1;
                if (albedo >= 0) {
                    context.snapshotAovBuffer(&mAlbedoGuide, albedo, true, true);
                    useAlbedo = mAlbedoGuide && mAlbedoGuide.getWidth() == mDenoiseBuffer.getWidth() &&
                                mAlbedoGuide.getHeight() == mDenoiseBuffer.getHeight();
                }
                if (useAlbedo && normal >= 0) {
                    context.snapshotAovBuffer(&mNormalGuide, normal, true, true);
                    useNormals = mNormalGuide && mNormalGuide.getWidth() == mDenoiseBuffer.getWidth() &&
                                 mNormalGuide.getHeight() == mDenoiseBuffer.getHeight();
                }
            }
            if (!useAlbedo) mAlbedoGuide.cleanUp();
            if (!useNormals) mNormalGuide.cleanUp();
            mDenoiseFrame = frame;
            mDenoiseActivity = activity;
            return true;
        });
        if (snapshot) {
            mDenoiseTask = std::async(std::launch::async,
                [this, useAlbedo, useNormals] { return denoise(useAlbedo, useNormals); });
        }
        return snapshot;
    };

    if (mDenoiseTask.valid()) {
        if (!last && mDenoiseTask.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
            // A new edit can arrive before the previous filter completes.
            // Show the current film while the obsolete task owns its snapshot.
            bool obsolete;
            {
                std::lock_guard<std::mutex> guard(DirectEngine::get().mutex());
                obsolete = mDenoiseFrame != mSession->frame;
            }
            return obsolete && resolveBeauty(pd, false);
        }
        finishTask();
    }
    if (mDenoise && startTask() && last) finishTask();
    return changed;
}

std::string
RndrRenderer::denoise(bool useAlbedo, bool useNormals)
{
    using moonray::denoiser::Denoiser;
    const int width = mDenoiseBuffer.getWidth();
    const int height = mDenoiseBuffer.getHeight();
    std::string error;
    if (!mDenoiser || mDenoiser->imageWidth() != width || mDenoiser->imageHeight() != height ||
        mDenoiser->useAlbedo() != useAlbedo || mDenoiser->useNormals() != useNormals) {
        mDenoiser = std::make_unique<Denoiser>(moonray::denoiser::OPEN_IMAGE_DENOISE, width, height,
                                               useAlbedo, useNormals, &error);
    }
    if (error.empty()) {
        float* const pixels = reinterpret_cast<float*>(mDenoiseBuffer.getData());
        const float* albedo = useAlbedo ? reinterpret_cast<const float*>(mAlbedoGuide.getData()) : nullptr;
        const float* normals = useNormals ? reinterpret_cast<const float*>(mNormalGuide.getData()) : nullptr;
        mDenoiser->denoise(pixels, albedo, normals, pixels, &error);
    }
    return error;
}

void
RndrRenderer::deallocate(MoonrayOutput output, PixelData& pd)
{
    if (output.isBeauty()) {
        std::lock_guard<std::mutex> guard(mBeautyMutex);
        mDenoiseFrame = 0;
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
    descriptors.push_back({ "Denoise Albedo Guiding", Tokens->denoiseAlbedoGuiding,
                            VtValue(getEnv("HDMOONRAY_DENOISE_ALBEDO_GUIDING", false)) });
    descriptors.push_back({ "Denoise Normal Guiding", Tokens->denoiseNormalGuiding,
                            VtValue(getEnv("HDMOONRAY_DENOISE_NORMAL_GUIDING", false)) });
}

void
RndrRenderer::applySettings(const RenderSettings& settings)
{
    setExecMode(settings.getExecutionMode());
    const bool denoise = settings.get<bool>(Tokens->enableDenoise) || settings.get<bool>(Tokens->enableOIDN)
                         || settings.getStageDenoise();
    const bool albedo = denoise && settings.get<bool>(Tokens->denoiseAlbedoGuiding);
    const bool normal = denoise && settings.get<bool>(Tokens->denoiseNormalGuiding);
    std::lock_guard<std::mutex> guard(mBeautyMutex);
    if (denoise == mDenoise && albedo == mDenoiseAlbedo && normal == mDenoiseNormal) return;
    mDenoise = denoise;
    mDenoiseAlbedo = albedo;
    mDenoiseNormal = normal;
    ++mDenoiseRevision;
    mDenoiseFrame = 0;
    mUpdateActive = true; // Allow Hydra to resolve a new picture even when the frame already finished.
    if (!mDenoise) {
        if (mDenoiseTask.valid()) mDenoiseTask.get();
        mDenoiser.reset();
        mDenoiseBuffer.cleanUp();
        mAlbedoGuide.cleanUp();
        mNormalGuide.cleanUp();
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
    else if (mode == "metal") value = ExecutionMode::METAL;
    else {
        Logger::error("Invalid execution mode ", mode);
        return;
    }
    mMode = value;
    mExecMode = mode;
    mRestart = true;
    mUpdateActive = true;
}

void
RndrRenderer::invalidateAllTextureResources()
{
    mReloadTextures = true;
    mRestart = true;
    mUpdateActive = true;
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
        DirectEngine::get().withPicture(*mSession, [&](const moonray::rndr::RenderContext& context, unsigned) {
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

// The scene belongs to the host, so there is nothing to wait for.
void
RndrRenderer::beginUpdate()
{
    mUpdateActive = true;
}

void
RndrRenderer::endUpdate()
{
    if (!mUpdateActive) return;

    // While the last changes wait, new ones gather in the scene. The host calls again, because
    // an active update means that the picture is not finished.
    bool whole;
    DirectEngine& engine = DirectEngine::get();
    if (!engine.canSubmit(*mSession, whole)) return;

    auto update = std::make_unique<DirectEngine::Update>();
    scene_rdl2::rdl2::BinaryWriter writer(*mSceneContext);
    writer.setDeltaEncoding(!whole);
    writer.toBytes(update->manifest, update->payload);
    mUpdateActive = false;
    if (update->payload.empty() && !mRestart.exchange(false)) return; // nothing has changed
    mSceneContext->commitAllChanges();
    mRestart = false;
    update->whole = whole;
    update->reloadTextures = mReloadTextures.exchange(false);
    update->mode = mMode;
    engine.submit(*mSession, std::move(update));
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
