// Copyright 2023-2024 DreamWorks Animation LLC
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "ArrasSettings.h"
#include "ArrasFramePolicy.h"
#include "ArrasUpdateSlot.h"
#include "ArrasLocalLifecycle.h"

#include <hydramoonray/Renderer.h>

#include <mcrt_dataio/client/receiver/ClientReceiverFb.h>
#include <sdk/sdk.h>
#include <atomic>

namespace scene_rdl2 {namespace rdl2 { class RenderOutput; } }

namespace hdMoonray {

class RenderSettings;

class ArrasRenderer : public Renderer
{
public:
    ArrasRenderer();
    ~ArrasRenderer();

    void addDescriptors(pxr::HdRenderSettingDescriptorList& descriptorList) const override
        { mSettings.addDescriptors(descriptorList); }

    void beginUpdate() override;
    void endUpdate() override;
    bool isUpdateActive() const override { return mUpdateActive; }
    // force the next endUpdate to send a delta, even if it is empty
    void forceUpdate() { mUpdateActive = true; mSendEmptyUpdate = true; }

    void pause() override;
    void resume() override;
    bool isPaused() const override { return mPaused; }

    float getProgress() const override;
    float getElapsedSeconds() const override;
    bool isFrameComplete() const override;
    bool hasFailed() const override { return mFailed; }

    bool allocate(MoonrayOutput, PixelData&, const PixelSize&) override;
    bool resolve(MoonrayOutput, PixelData&,bool forceUpdate = false) override;
    void deallocate(MoonrayOutput, PixelData&) override;

    void applySettings(const RenderSettings&) override;

    void invalidateAllTextureResources() override;
    void restartRenderer() override;
private:

    void initArras();

    // Start a new session, replacing any existing one.
    // connect() and disconnect() wait for the message thread, which takes mMutex :
    // never call them while holding it.
    bool connect(bool resetFailCount);
    void disconnect();

    // Replace the frame receiver, applying the current denoise settings to it
    void resetReceiver();
    std::shared_ptr<mcrt_dataio::ClientReceiverFb> makeReceiver(ArrasLocalLifecycle::Generation generation);
    void requestLocalStart(bool resetFailureCount);
    void retireLocalTransport();
    void forgetLocalReceiver();
    bool prepareLocalReceiver(const ArrasLocalLifecycle::Status& status);
    void reportConnectionFailure(ArrasLocalLifecycle::Generation generation, const std::string& reason);

     // Called when messages are received from the renderer
    void messageHandler(const arras4::api::Message& msg,
                        ArrasLocalLifecycle::Generation generation = 0);
    void acknowledgeProgressiveFrame(ArrasLocalLifecycle::Generation generation);

    // Report that no more images will come from the current session. Any thread.
    void fail(const std::string& reason);

    // Called whenever an exception is thrown.
    void exceptionHandler(const std::exception& e);

    // Called when statuses are received from other components in Arras.
    void statusHandler(const std::string& msg);

    void updateStatusString(mcrt_dataio::ClientReceiverFb::BackendStat stat, float renderPrepProgress);
    
    std::unique_ptr<arras4::sdk::SDK> mSDK;
    std::shared_ptr<mcrt_dataio::ClientReceiverFb> mFbReceiver;
    std::shared_ptr<mcrt_dataio::ClientReceiverFb> mLocalReceiving;
    ArrasLocalLifecycle::Generation mLocalReceiverGeneration = 0; // mMutex
    ArrasLocalLifecycle::Generation mDisplayedGeneration = 0; // mMutex
    unsigned mLocalDisplayActivity = 0; // Monotonic across receiver replacement, mMutex.
    struct LocalTransport;
    struct LocalCallbacks;
    std::shared_ptr<LocalTransport> mLocalTransport;
    std::shared_ptr<LocalCallbacks> mLocalCallbacks;
    std::shared_ptr<ArrasLocalLifecycle> mLocalLifecycle;
    bool mUsingLocalOwner = false; // Scene-owner thread only.

    // true indicates that the SceneContext may have changed,
    // so we should generate a delta on the next endUpdate() and
    // send it if it isn't empty
    std::atomic<bool> mUpdateActive{true};
    // under the conditions above, send the update even if is empty
    // (i.e. force a re-render even if the scene hasn't changed :
    //  used to rerender on texture reload, for example)
    // cleared by endUpdate
    std::atomic<bool> mSendEmptyUpdate{false};

    bool mPaused = false;

    std::atomic<bool> mConnected{false};

    // set by fail(), cleared by connect()
    std::atomic<bool> mFailed{false};

    // false while there is no session, or it is being shut down on purpose
    std::atomic<bool> mSessionActive{false};

    // Protects mFbReceiver and the state updated by each message
    std::mutex mMutex;

    // render progress value from the last received image.
    // -1 if no images have been received at all
    std::atomic<float> mProgress{-1};

    // elapsed render time as of the last message
    std::atomic<float> mElapsedSeconds{0};

    // steady clock time, in seconds, at which the current render started. 0 before the first.
    std::atomic<double> mElapsedBase{0};

    // have we sent the first message to the current session?
    bool mFirstMessageSent{false};

    // counter value sent with an RDL update. This will be returned
    // with images generated as a result of that update.
    // Therefore, despite latency, when we
    // receive an incoming image we know if the update was applied prior
    // to generation of the image
    uint32_t mLatestUpdateFrameId{0};
    ArrasFramePolicy mLocalFrames; // Protected by mMutex with the receiver.
    ArrasUpdateSlot mLocalUpdate;  // Protected by mMutex with the receiver.

    // have we received a complete render of the last sent update?
    std::atomic<bool> mFrameComplete{false};

    // number of successive connection failures
    int mFailedConnects{0};

    ArrasSettings mSettings;
    mcrt_dataio::ClientReceiverFb::DenoiseMode mCurrentDenoiseMode;
    mcrt_dataio::ClientReceiverFb::DenoiseEngine mCurrentDenoiseEngine;

};

}
