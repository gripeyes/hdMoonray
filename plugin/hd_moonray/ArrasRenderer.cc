// Copyright 2023-2024 DreamWorks Animation LLC
// SPDX-License-Identifier: Apache-2.0

#include "ArrasRenderer.h"
#include <hydramoonray/RenderSettings.h>
#include <hydramoonray/HdmLog.h>

#include <scene_rdl2/scene/rdl2/RenderOutput.h>
#include <scene_rdl2/scene/rdl2/BinaryWriter.h>
#include <scene_rdl2/common/grid_util/ProgressiveFrameBufferName.h>

#include <mcrt_messages/RDLMessage.h>
#include <mcrt_messages/CreditUpdate.h>
#include <mcrt_messages/RenderMessages.h>
#include <message_api/messageapi_names.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <iostream>

namespace {

double
steadySeconds()
{
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}

}

namespace hdMoonray {

ArrasRenderer::ArrasRenderer()
{
    mSceneContext = new scene_rdl2::rdl2::SceneContext();

    arras4::sdk::SDK::configAthenaLogger();

    mSDK.reset(new arras4::sdk::SDK);
    // Keep scene snapshots and frame credits on the SDK's single outgoing
    // worker. The receive thread must keep draining frames while a large
    // snapshot is being written.
    mSDK->setAsyncSend();

    mSDK->setMessageHandler([this](const arras4::api::Message& msg) { messageHandler(msg); });
    mSDK->setExceptionCallback([this](const std::exception& e) { exceptionHandler(e); });
    mSDK->setStatusHandler([this](const std::string& msg) { statusHandler(msg); });

    resetReceiver();
}

void
ArrasRenderer::resetReceiver()
{
    std::lock_guard<std::mutex> guard(mMutex);
    mFbReceiver.reset(new mcrt_dataio::ClientReceiverFb);

    // Setup ClientReceiver console for debugging purposes. This is no impact on the regular
    // ClientReceiverFb functionality. See more detail at ClientReceiverFb.h comments.
    mFbReceiver->consoleAutoSetup([&](const arras4::api::MessageContentConstPtr msg) -> bool {
            mSDK->sendMessage(msg);
            return true;
        });

    mCurrentDenoiseMode = mSettings.getDenoiseMode();
    mFbReceiver->setBeautyDenoiseMode(mCurrentDenoiseMode);
    mCurrentDenoiseEngine = mSettings.getDenoiseEngine();
    mFbReceiver->setDenoiseEngine(mCurrentDenoiseEngine);

    mReceiverIsLocal = mSettings.isLocalMode();
    mProgress = -1;
}

void
ArrasRenderer::disconnect()
{
    // Status and errors from here on are consequences of disconnecting.
    mSessionActive = false;
    mConnected = false;

    // A process paused with SIGSTOP cannot exit until it is resumed.
    if (mPaused) mSDK->resume();
    mPaused = false;

    {
        std::lock_guard<std::mutex> guard(mMutex);
        mLocalFrames.setSession({});
        mLocalUpdate.abandon();
    }
    // Joins the message thread, which may be waiting for mMutex in messageHandler().
    // The caller must not hold it.
    mSDK->disconnect();
}

void
ArrasRenderer::applySettings(const RenderSettings& settings)
{
    mSettings.applySettings(settings);
    arras4::log::Logger::instance().setThreshold(mSettings.getLogLevel());
    if (mSettings.getReconnectRequired()) {
        // endUpdate() does nothing without this, leaving the change until the next scene edit
        mUpdateActive = true;
    }
    std::lock_guard<std::mutex> guard(mMutex);
    if (mCurrentDenoiseMode != mSettings.getDenoiseMode()) {
        mCurrentDenoiseMode = mSettings.getDenoiseMode();
        if (mFbReceiver) {
            mFbReceiver->setBeautyDenoiseMode(mCurrentDenoiseMode);
        }
    }
    if (mCurrentDenoiseEngine != mSettings.getDenoiseEngine()) {
        mCurrentDenoiseEngine = mSettings.getDenoiseEngine();
        if (mFbReceiver) {
            mFbReceiver->setDenoiseEngine(mCurrentDenoiseEngine);
        }
    }
}
void
ArrasRenderer::invalidateAllTextureResources()
{
    if (mSDK) {
        auto p{mcrt::RenderMessages::createInvalidateResourcesMessage({"*"})};
        try {
            mSDK->sendMessage(p);
            forceUpdate();
        } catch (std::exception& ex) {
            Logger::error("Reload textures message send failed: ", ex.what());
            hdmLogArras("reloadTexturesSendFailed");
        }
    }
}

void
ArrasRenderer::restartRenderer()
{
    connect(true);
}

ArrasRenderer::~ArrasRenderer()
{ 
    // Stop the message thread and drop the callbacks before destroying anything
    // they use, including the mutexes. (MOONRAY-5403)
    disconnect();
    mSDK.reset();
    mFbReceiver.reset();
    delete mSceneContext;
}

bool
ArrasRenderer::connect(bool resetFailureCount)
{
    hdmLogArras("connect");
    if (resetFailureCount) {
        mFailedConnects = 0;
    } else if (mFailedConnects > mSettings.getMaxConnectRetries()) {
        // Stop retrying until "Restart Arras" is used. The status still shows the last error.
        Logger::error("Giving up connecting to Arras after ", mFailedConnects, " attempts");
        mFailed = true;
        mUpdateActive = false;
        return false;
    }

    // Count every attempt until endUpdate() has sent a scene, so that a renderer which
    // starts but exits immediately is not launched over and over.
    const std::string retry = mFailedConnects > 0 ?
        " (retry " + std::to_string(mFailedConnects) + ")" : "";
    mFailedConnects++;

    std::string url = mSettings.getUrl(*mSDK);
    if (url.empty()) {
        fail("No Arras URL available" + retry);
        return false;
    }

    arras4::client::SessionDefinition def = mSettings.getSessionDefinition();
    arras4::client::SessionOptions opts = mSettings.getSessionOptions();

    // Finish with the old session first, so that none of its messages can reach
    // the new receiver.
    disconnect();
    resetReceiver();
    mFailed = false;
    mFirstMessageSent = false;

    // The session can fail before createSession() returns, so be ready for fail() already
    mConnected = true;
    mSessionActive = true;

    Logger::info("Moonray delegate is connecting to Arras");
    std::string sessionId;
    try {
        sessionId = mSDK->createSession(def, url, opts);
        if (sessionId.empty()) {
            mSessionActive = false;
            fail("Failed to create an Arras session" + retry);
            hdmLogArras("endConnectErr");
            return false;
        }
    } catch (const arras4::sdk::SDKException& e) {
        mSessionActive = false;
        fail("Failed to create an Arras session" + retry + ": " + e.what());
        hdmLogArras("endConnectErr");
        return false;
    }

    {
        std::lock_guard<std::mutex> guard(mMutex);
        mLocalFrames.setSession(sessionId);
    }
    mUpdateActive = true; // make sure endUpdate() sends a message
    hdmLogArras("endConnect");
    Logger::info("Moonray delegate created an Arras session with ID ",sessionId);
    if (mConnected) setStatusString("Connected");
    return mConnected;
}

void
ArrasRenderer::messageHandler(const arras4::api::Message& msg)
{
    std::unique_lock<std::mutex> guard(mMutex);

    // don't try to process messages while destructing
    // (MOONRAY-5403)
    if (!mFbReceiver) return;

    if (msg.classId() == mcrt::ProgressiveFrame::ID) {

        // A progressive frame may contain stats, an image, or both. Only frames
        // containing images change the output of mFbReceiver : these cause the
        // getProgress and getFbActivityCounter values to change, potentially
        // triggering a new snapshot.

        mcrt::ProgressiveFrame::ConstPtr frameMsg = msg.contentAs<mcrt::ProgressiveFrame>();

        Logger::debug("Received ProgressiveFrame progress=", frameMsg->getProgress()*100,
                      " status=", frameMsg->getStatus(),
                      " numBuffers=", frameMsg->mHeader.mNumBuffers);

        const bool hasImage = !(frameMsg->getProgress() < 0.0f);
        const auto revision = frameMsg->mHeader.mFrameId;
        if (mReceiverIsLocal) {
            // Arras stamps the computation's address onto the wire envelope.
            const auto from = msg.get(arras4::api::MessageData::from);
            const auto& sessionId = from["session"];
            const char* session = sessionId.isString() ? sessionId.asCString() : "";
            if (!mLocalFrames.accepts(session, hasImage, frameMsg->getStatus() == mcrt::BaseFrame::STARTED,
                                      revision, frameMsg->mSnapshotId, mLatestUpdateFrameId)) {
                guard.unlock();
                acknowledgeProgressiveFrame();
                return;
            }
        }

        try {
            if (!mFbReceiver->decodeProgressiveFrame(*frameMsg, true, []() {})) {
                fail("The frame receiver rejected a rendered frame");
                return;
            }
        } catch (const std::exception& e) {
            // An exception leaving this function would terminate the application
            fail(std::string("Could not decode a rendered frame: ") + e.what());
            return;
        }

        if (mReceiverIsLocal && hasImage) {
            mLocalFrames.published(revision, frameMsg->mSnapshotId);
            if (mLocalUpdate.needsPicture(revision) &&
                std::any_of(frameMsg->mBuffers.begin(), frameMsg->mBuffers.end(),
                            [](const mcrt::BaseFrame::DataBuffer& buffer) {
                                return buffer.mDataLength && buffer.mName &&
                                    std::strcmp(buffer.mName,
                                                scene_rdl2::grid_util::ProgressiveFrameBufferName::Beauty) == 0;
                            })) {
                mLocalUpdate.receivedPicture(revision);
            }
        }

        // update progress. This may be -1.0 if mFbReceiver has received no images at all.
        // After the first received image, it should remain >= 0.0
        mProgress = mFbReceiver->getProgress();

        // Determine whether the received frame is a result of the latest RDLMessage update
        // we sent out. (Latency means it is possible to receive a frame from an older RDLMessage;
        // we don't want to incorrectly think that this completes the most recent update)
        // Frames from older updates will have a frame id (aka sync id) less than the
        // frame id sent with the latest message.
        const auto frameId = mFbReceiver->getFrameId();
        const bool fromLatestUpdate = mReceiverIsLocal ? frameId == mLatestUpdateFrameId
                                                       : frameId >= mLatestUpdateFrameId;

        // update elapsed seconds
        if (fromLatestUpdate) {
            const float elapsed = mFbReceiver->getElapsedSecFromStart();
            mElapsedSeconds = elapsed;
            mElapsedBase = steadySeconds() - elapsed;
        }

        // does this message complete a frame?
        bool completesFrame = mFbReceiver->getStatus() == mcrt::BaseFrame::FINISHED;

        // latest update is completely rendered if the message completes the frame and is
        // a result of the latest update
        mFrameComplete = completesFrame && fromLatestUpdate;

        updateStatusString(mFbReceiver->getBackendStat(), mFbReceiver->getRenderPrepProgress());

        // Queue the acknowledgement after releasing the receiver state lock.
        guard.unlock();
        acknowledgeProgressiveFrame();
    }
}

void
ArrasRenderer::acknowledgeProgressiveFrame()
{
    mcrt::CreditUpdate::Ptr creditMsg = std::make_shared<mcrt::CreditUpdate>();
    creditMsg->value() = 1;
    try {
        mSDK->sendMessage(creditMsg);
    } catch (const std::exception& ex) {
        Logger::error("Credit message send failed: ", ex.what());
        hdmLogArras("creditSendFailed");
    }
}

void 
ArrasRenderer::updateStatusString(mcrt_dataio::ClientReceiverFb::BackendStat stat,
                                  float renderPrepProgress)
{
    // status string gets placed in the RenderStats dictionary by RenderDelegate,
    // and is displayed by Houdini just below the progress (top right)
    if (mFrameComplete) {
        // NB doesn't actually seem to show up in Houdini : I think the app
        // stops checking for stats too quickly after completion...
        setStatusString("Complete"); return;
    }

    switch(stat) {
        case mcrt_dataio::ClientReceiverFb::BackendStat::IDLE:
            break;
        case mcrt_dataio::ClientReceiverFb::BackendStat::RENDER_PREP_RUN: 
        {
            int percent = (int)(renderPrepProgress*100);
            setStatusString("Render Prep " + std::to_string(percent) + "%");
            break;
        }
        case mcrt_dataio::ClientReceiverFb::BackendStat::RENDER_PREP_CANCEL:
            setStatusString("Canceling Prep");
            break;
        case mcrt_dataio::ClientReceiverFb::BackendStat::MCRT:
            setStatusString("Shading");
            break;
        default:
            setStatusString("");
    }
}

void
ArrasRenderer::pause()
{
    if (not mPaused) {
        mPaused = true;
        mSDK->pause();
    }
}

void
ArrasRenderer::resume()
{
    if (mPaused) {
        mPaused = false;
        mSDK->resume();
    }
}

void
ArrasRenderer::fail(const std::string& reason)
{
    Logger::error(reason);
    setStatusString(reason);
    // The next update reconnects and sends the whole scene. Leave mUpdateActive alone:
    // if a scene change is already waiting, it should do that now.
    mConnected = false;
    mFailed = true;
}

void
ArrasRenderer::exceptionHandler(const std::exception& e)
{
    if (!mSessionActive) return; // expected while disconnecting

    // The connection is unusable after an exception. A local session also reports why
    // its process stopped, which statusHandler() receives separately.
    fail(std::string("Arras connection lost: ") + e.what());
}

void
ArrasRenderer::statusHandler(const std::string& msg)
{
    if (!mSessionActive) return; // expected while disconnecting

    // status message should be JSON
    Json::Value root;
    Json::Reader reader;
    if (reader.parse(msg, root)) {
        Json::Value execStatus = root.get("execStatus", Json::Value());
        if (execStatus.isString()) {
            std::string status = execStatus.asString();
            if (status == "stopped" || status == "stopping") {
                Json::Value stopReason = root.get("execStoppedReason", Json::Value());
                fail("Arras session stopped: " +
                     (stopReason.isString() ? stopReason.asString() : msg));
                return;
            }
        }
    }
    // all other messages are dumped to error
    Logger::error("Arras status: " + msg);
}


bool
ArrasRenderer::allocate(MoonrayOutput, PixelData& pd, const PixelSize& request)
{
    pd.mChannels = request.mChannels;
    pd.mWidth = request.mWidth;
    pd.mHeight = request.mHeight;
    pd.vec.assign(pd.mWidth * pd.mHeight * pd.mChannels, 0.0f);
    pd.mData = pd.vec.data();
    pd.filmActivity = ~0u;
    return true;
}


bool
ArrasRenderer::resolve(MoonrayOutput output, PixelData& pd, bool forceUpdate)
{
    // connect() replaces mFbReceiver
    std::lock_guard<std::mutex> guard(mMutex);

    // mProgress < 0 indicates that mFbReceiver hasn't received any images yet,
    if (mProgress < 0) return false;

    // see if no change since last time
    unsigned n = mFbReceiver->getFbActivityCounter();
    if (!forceUpdate && n == pd.filmActivity) return false;
    pd.filmActivity = n;

    bool copied = true;
    if (output.isBeauty()) {
        copied = mFbReceiver->getBeautyMTSafe(pd.vec, pd.mWidth, pd.mHeight);
        pd.mChannels = 4;
    } else {
        unsigned n = mFbReceiver->getRenderOutputMTSafe(output.objectName(), pd.vec, pd.mWidth, pd.mHeight);
        if (not n) return false; // ignore occasional bad data
        pd.mChannels = n;
    }
    pd.mData = pd.vec.data();
    if (copied && pd.mData && pd.mWidth && pd.mHeight) {
        // Any output copied for the pane can show this revision, including an
        // AOV-only pane. Any pending scene edits stay dirty for the next pass.
        mLocalUpdate.publishedPicture(mFbReceiver->getFrameId());
    }
    return true;
}


void
ArrasRenderer::deallocate(MoonrayOutput output, PixelData& pd)
{ }


float
ArrasRenderer::getProgress() const
{
    const float progress = mProgress;
    return progress > 0.0f ? progress : 0.0f;
}

float
ArrasRenderer::getElapsedSeconds() const
{
    // Messages can be far apart, so keep counting between them. Complete and paused
    // renders keep the time of the last message.
    const double base = mElapsedBase;
    if (base == 0.0 || mPaused || isFrameComplete()) return mElapsedSeconds;
    return static_cast<float>(steadySeconds() - base);
}

// warning: multithreaded: Almost all the methods appear to be done by the same thread,
// however beginUpdate() may be done by a different thread. A mutex must be used
// around any parts where a simultaneous beginUpdate() would be bad.

void
ArrasRenderer::beginUpdate()
{
    mUpdateActive = true;
}

void
ArrasRenderer::endUpdate()
{
    // ignore successive endUpdates() with no beginUpdate() between...
    if (!mUpdateActive || mPaused) return;

    // connect() must be called without holding mMutex : see disconnect()
    if (not mConnected || mSettings.getReconnectRequired()) {
        connect(mSettings.getReconnectRequired());
        mSettings.clearReconnectRequired();
    }

    if (!mConnected || !mSDK->isEngineReady()) return;

    const bool coalesce = isHoudini() && mReceiverIsLocal;
    if (coalesce) {
        std::lock_guard<std::mutex> guard(mMutex);
        if (mLocalUpdate.waitingForPublication()) return;
    }

    hdmLogArras("sendUpdate");
    Logger::info("Restarting Arras render");

    // send any changes in the scene context as an RDLMessage
    scene_rdl2::rdl2::BinaryWriter writer(*mSceneContext);
    // first message to a session sends complete scene, subsequent messages
    // send only a delta relative to the last update
    writer.setDeltaEncoding(mFirstMessageSent);

    // write our data to RDLB and put it in an RDLMessage.
    mcrt::RDLMessage::Ptr rdlMsg = std::make_shared<mcrt::RDLMessage>();
    writer.toBytes(rdlMsg->mManifest, rdlMsg->mPayload);
    if (rdlMsg->mPayload.size() == 0) {
        // sending an empty message restarts the render, so don't
        // do it unnecessarily. Send anyway if mSendEmptyUpdate is true
        if (!mSendEmptyUpdate) {
            mUpdateActive = false;
            hdmLogArras("endSendUpdateEmpty");
            return;
        }
    }
    rdlMsg->mForceReload = false;

    {
        std::lock_guard<std::mutex> guard(mMutex);
        // Set the frame id (aka sync id) so that we can tell when we
        // start receiving frames associated with this update
        rdlMsg->mSyncId = ++mLatestUpdateFrameId;
        if (mReceiverIsLocal) mLocalFrames.submitted(rdlMsg->mSyncId);
        // A frame can come back as soon as the SDK sender dequeues the update.
        if (coalesce) {
            mLocalUpdate.reserve(rdlMsg->mSyncId);
        } else {
            mLocalUpdate.abandon();
        }
        mFrameComplete = false;   // we don't have a complete render of the last update...
        mElapsedSeconds = 0.0f;
        mElapsedBase = steadySeconds();
    }

    // Queue the render data in the same outgoing stream as frame credits.
    // The SDK reports asynchronous transport errors through exceptionHandler.
    try {
        mSDK->sendMessage(rdlMsg);
        mFailedConnects = 0;
    } catch (std::exception& ex) {
        hdmLogArras("sendUpdateFailed");
        fail(std::string("RDL message send failed: ") + ex.what());
        if (!coalesce) {
            mSendEmptyUpdate = false;
            mUpdateActive = false;
        }
        // Keep local viewport changes dirty. Reconnect will discard the old
        // flight and enqueue the full authoritative scene.
        return;
    }
    mSendEmptyUpdate = false;
    mFirstMessageSent = true; // we've now sent the first message

    mUpdateActive = false;
    hdmLogArras("endSendUpdate");

    // commit all changes on the context to prep
    // for next delta
    mSceneContext->commitAllChanges();
}

bool
ArrasRenderer::isFrameComplete() const
{
    // Asks whether the current image in mFbReceiver is a complete render of the last update sent
    // out. Sending a new update sets this immediately to false, until a new image comes in that
    // completes the render of the new update. No image will come from a failed renderer.
    return !mUpdateActive && (mFrameComplete || mFailed);
}

}
