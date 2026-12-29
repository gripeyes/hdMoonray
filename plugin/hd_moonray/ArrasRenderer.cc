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
#include <charconv>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <optional>

#ifdef __APPLE__
#include <array>
#include <libproc.h>
#include <mach/mach_time.h>
#include <string_view>
#include <unistd.h>
#endif

namespace {

double
steadySeconds()
{
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}


// Join retired owners away from delegate destruction. The reaper is itself
// joined at module shutdown so worker code stays loaded until it exits.
class LocalThreadReaper
{
public:
    LocalThreadReaper() : mWorker([this] { run(); }) {}
    ~LocalThreadReaper()
    {
        {
            std::lock_guard<std::mutex> lock(mMutex);
            mClosing = true;
        }
        mAvailable.notify_one();
        mWorker.join();
    }

    void retire(std::thread worker)
    {
        {
            std::lock_guard<std::mutex> lock(mMutex);
            mWorkers.push_back(std::move(worker));
        }
        mAvailable.notify_one();
    }

private:
    void run()
    {
        for (;;) {
            std::thread worker;
            {
                std::unique_lock<std::mutex> lock(mMutex);
                mAvailable.wait(lock, [&] { return mClosing || !mWorkers.empty(); });
                if (mWorkers.empty()) return;
                worker = std::move(mWorkers.front());
                mWorkers.pop_front();
            }
            worker.join();
        }
    }

    std::mutex mMutex;
    std::condition_variable mAvailable;
    std::deque<std::thread> mWorkers;
    bool mClosing = false;
    std::thread mWorker;
};

LocalThreadReaper& localThreadReaper()
{
    // A retired worker may still end its session while the program exits, so the
    // sessions must be destroyed after the reaper.
    static LocalThreadReaper& reaper = []() -> LocalThreadReaper& {
        arras4::sdk::SDK::prepareLocalSessions();
        static LocalThreadReaper instance;
        return instance;
    }();
    return reaper;
}

// CPU time used by this application's local render processes. With several
// viewports, one busy worker can delay the recovery of another.
std::optional<double> localWorkerCpuSeconds()
{
#ifdef __APPLE__
    std::array<pid_t, 256> children{};
    // The result is a number of processes, not bytes.
    const int count = proc_listchildpids(getpid(), children.data(), sizeof(children));
    mach_timebase_info_data_t ticks{};
    if (count <= 0 || mach_timebase_info(&ticks) != KERN_SUCCESS || !ticks.denom) return {};
    std::optional<double> total;
    for (int i = 0; i < std::min<int>(count, children.size()); ++i) {
        std::array<char, PROC_PIDPATHINFO_MAXSIZE> name{};
        if (proc_name(children[i], name.data(), name.size()) <= 0 ||
            std::string_view(name.data()) != "execComp") continue;
        rusage_info_v2 usage{};
        if (proc_pid_rusage(children[i], RUSAGE_INFO_V2, reinterpret_cast<rusage_info_t*>(&usage)) != 0) continue;
        total = total.value_or(0.0) +
            static_cast<double>(usage.ri_user_time + usage.ri_system_time) * ticks.numer / ticks.denom * 1e-9;
    }
    return total;
#else
    return {};
#endif
}

std::optional<std::string> stoppedReason(const std::string& message)
{
    Json::Value root;
    Json::Reader reader;
    if (!reader.parse(message, root)) return {};
    const auto status = root.get("execStatus", Json::Value());
    if (!status.isString() || (status.asString() != "stopped" && status.asString() != "stopping")) return {};
    const auto reason = root.get("execStoppedReason", Json::Value());
    return "Arras session stopped: " + (reason.isString() ? reason.asString() : message);
}

}

namespace hdMoonray {

struct ArrasRenderer::LocalTransport
{
    struct ExitSignal {
        std::mutex mutex;
        std::condition_variable changed;
        bool reaped = false;
    };

    // Only the lifecycle worker accesses the SDK and the active exit signal.
    std::unique_ptr<arras4::sdk::SDK> sdk;
    std::shared_ptr<ExitSignal> exitSignal;

    void stop()
    {
        if (!sdk) return;
        if (exitSignal) {
            // Keep the SDK and its termination callback alive until Arras
            // reports compExited after reaping the previous process.
            sdk->resume();
            sdk->shutdownSession();
            std::unique_lock<std::mutex> lock(exitSignal->mutex);
            if (!exitSignal->changed.wait_for(lock, std::chrono::seconds(10), [&] { return exitSignal->reaped; })) {
                throw std::runtime_error("Previous local Arras worker has not exited");
            }
        }
        auto retired = std::move(sdk);
        exitSignal.reset();
        retired->disconnect();
    }
};

struct ArrasRenderer::LocalCallbacks
{
    std::mutex mutex;
    ArrasRenderer* renderer = nullptr;
};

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

std::shared_ptr<mcrt_dataio::ClientReceiverFb>
ArrasRenderer::makeReceiver(ArrasLocalLifecycle::Generation generation)
{
    auto receiver = std::make_shared<mcrt_dataio::ClientReceiverFb>();
    auto transport = mLocalTransport;
    std::weak_ptr<ArrasLocalLifecycle> owner = mLocalLifecycle;
    receiver->consoleAutoSetup([this, generation, transport, owner](const arras4::api::MessageContentConstPtr msg) {
        if (generation) {
            if (auto local = owner.lock()) {
                return local->enqueue(generation, [transport, msg] { transport->sdk->sendMessage(msg); });
            }
            return false;
        }
        mSDK->sendMessage(msg);
        return true;
    });
    receiver->setBeautyDenoiseMode(mCurrentDenoiseMode);
    receiver->setDenoiseEngine(mCurrentDenoiseEngine);
    return receiver;
}

void
ArrasRenderer::resetReceiver()
{
    std::lock_guard<std::mutex> guard(mMutex);
    mCurrentDenoiseMode = mSettings.getDenoiseMode();
    mCurrentDenoiseEngine = mSettings.getDenoiseEngine();
    mFbReceiver = makeReceiver(0);
    mDisplayedGeneration = 0;
    mProgress = -1;
}

void
ArrasRenderer::forgetLocalReceiver()
{
    std::shared_ptr<mcrt_dataio::ClientReceiverFb> retired;
    {
        std::lock_guard<std::mutex> guard(mMutex);
        mLocalReceiverGeneration = 0;
        mLocalFrames.setSession({});
        mLocalUpdate.abandon();
        retired = std::move(mLocalReceiving);
    }
}

void
ArrasRenderer::retireLocalTransport()
{
    if (!mUsingLocalOwner) return;
    forgetLocalReceiver();
    mLocalLifecycle->retire();
    mUsingLocalOwner = false;
}

void
ArrasRenderer::requestLocalStart()
{
    using Lifecycle = ArrasLocalLifecycle;
    if (!mUsingLocalOwner && mSessionActive) disconnect();
    if (!mLocalLifecycle) {
        auto transport = mLocalTransport = std::make_shared<LocalTransport>();
        mLocalCallbacks = std::make_shared<LocalCallbacks>();
        mLocalCallbacks->renderer = this;
        auto& reaper = localThreadReaper();
        std::atomic_store(&mLocalLifecycle, std::make_shared<Lifecycle>(
            [transport] { transport->stop(); },
            [transport](bool paused) {
                if (paused) transport->sdk->pause();
                else transport->sdk->resume();
            },
            [&reaper](std::thread worker) { reaper.retire(std::move(worker)); },
            localWorkerCpuSeconds));
    }

    auto definition = mSettings.getSessionDefinition();
    auto options = mSettings.getSessionOptions();
    forgetLocalReceiver();
    mUsingLocalOwner = true;
    mFailed = false;
    mFrameComplete = false;
    mUpdateActive = true;
    mFirstMessageSent = false;
    setStatusString("Starting local Arras");
    auto transport = mLocalTransport;
    std::weak_ptr<Lifecycle> lifecycle = mLocalLifecycle;
    std::weak_ptr<LocalCallbacks> callbacks = mLocalCallbacks;
    ArrasRecoveryPolicy::Config recovery;
    if (isHoudini()) {
        recovery.retries = std::max(0, mSettings.getMaxConnectRetries());
#ifdef __APPLE__
        // Busy workers are recognized by their CPU use, so an idle one can be replaced sooner.
        recovery.prepTimeout = recovery.renderTimeout = std::chrono::seconds(60);
#endif
        if (const char* setting = std::getenv("HDMOONRAY_LOCAL_WATCHDOG_SECONDS")) {
            int seconds = 0;
            const char* end = setting + std::strlen(setting);
            const auto parsed = std::from_chars(setting, end, seconds);
            if (parsed.ec == std::errc{} && parsed.ptr == end && seconds > 0) {
                recovery.prepTimeout = recovery.renderTimeout = std::chrono::seconds(seconds);
            }
        }
    } else {
        recovery.prepTimeout = recovery.renderTimeout = ArrasRecoveryPolicy::Duration::zero();
    }
    mLocalLifecycle->requestStart(
        [transport, lifecycle, callbacks, definition = std::move(definition),
         options = std::move(options)](Lifecycle::Generation generation) {
            transport->sdk = std::make_unique<arras4::sdk::SDK>();
            auto& sdk = *transport->sdk;
            sdk.setAsyncSend();
            sdk.setMessageHandler([callbacks, generation](const arras4::api::Message& msg) {
                if (auto lease = callbacks.lock()) {
                    std::lock_guard<std::mutex> lock(lease->mutex);
                    if (lease->renderer) lease->renderer->messageHandler(msg, generation);
                }
            });
            sdk.setExceptionCallback([lifecycle, generation](const std::exception& e) {
                if (auto owner = lifecycle.lock()) {
                    owner->postFailure(generation, std::string("Arras connection lost: ") + e.what());
                }
            });
            auto exitSignal = std::make_shared<LocalTransport::ExitSignal>();
            sdk.setStatusHandler([lifecycle, generation, exitSignal](const std::string& msg) {
                if (const auto reason = stoppedReason(msg)) {
                    if (reason->rfind("Arras session stopped: compExited:", 0) == 0) {
                        {
                            std::lock_guard<std::mutex> lock(exitSignal->mutex);
                            exitSignal->reaped = true;
                        }
                        exitSignal->changed.notify_one();
                    }
                    if (auto owner = lifecycle.lock()) owner->postFailure(generation, *reason);
                }
            });
            auto session = sdk.createSession(definition, "arras:local", options);
            if (!session.empty()) transport->exitSignal = std::move(exitSignal);
            return session;
        }, mPaused, recovery);
}

bool
ArrasRenderer::prepareLocalReceiver(const ArrasLocalLifecycle::Status& status)
{
    using Phase = ArrasLocalLifecycle::Phase;
    if (status.phase != Phase::Ready && status.phase != Phase::Updating) return false;
    std::lock_guard<std::mutex> guard(mMutex);
    if (mLocalReceiverGeneration != status.generation) {
        mLocalReceiving = makeReceiver(status.generation);
        mLocalReceiverGeneration = status.generation;
        mLocalFrames.setSession(status.session);
        // An update sent to the retired worker can never publish a picture.
        mLocalUpdate.abandon();
        mFirstMessageSent = false;
        mFailed = false;
        mFrameComplete = false;
        setStatusString("Connected");
    }
    return true;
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
    // A finished picture gets no more samples, but has to be copied again
    if (mCurrentDenoiseMode != mSettings.getDenoiseMode() ||
        mCurrentDenoiseEngine != mSettings.getDenoiseEngine()) ++mDenoiseRevision;
    if (mCurrentDenoiseMode != mSettings.getDenoiseMode()) {
        mCurrentDenoiseMode = mSettings.getDenoiseMode();
        if (mFbReceiver) {
            mFbReceiver->setBeautyDenoiseMode(mCurrentDenoiseMode);
        }
        if (mLocalReceiving && mLocalReceiving != mFbReceiver) {
            mLocalReceiving->setBeautyDenoiseMode(mCurrentDenoiseMode);
        }
    }
    if (mCurrentDenoiseEngine != mSettings.getDenoiseEngine()) {
        mCurrentDenoiseEngine = mSettings.getDenoiseEngine();
        if (mFbReceiver) {
            mFbReceiver->setDenoiseEngine(mCurrentDenoiseEngine);
        }
        if (mLocalReceiving && mLocalReceiving != mFbReceiver) {
            mLocalReceiving->setDenoiseEngine(mCurrentDenoiseEngine);
        }
    }
}
void
ArrasRenderer::invalidateAllTextureResources()
{
    auto p = mcrt::RenderMessages::createInvalidateResourcesMessage({"*"});
    if (mSettings.isLocalMode()) {
        if (mUsingLocalOwner) {
            auto transport = mLocalTransport;
            auto generation = mLocalLifecycle->status().generation;
            mLocalLifecycle->enqueue(generation, [transport, p] { transport->sdk->sendMessage(p); });
        }
        forceUpdate();
    } else if (mSDK) {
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
    if (mSettings.isLocalMode()) {
        requestLocalStart();
        mSettings.clearReconnectRequired();
    } else {
        retireLocalTransport();
        connect(true);
    }
}

ArrasRenderer::~ArrasRenderer()
{ 
    // Fence a callback already inside the renderer, then leave SDK shutdown
    // to the local owner. No renderer callback can start after detachment.
    if (mLocalCallbacks) {
        std::lock_guard<std::mutex> lock(mLocalCallbacks->mutex);
        mLocalCallbacks->renderer = nullptr;
    }
    std::atomic_store(&mLocalLifecycle, std::shared_ptr<ArrasLocalLifecycle>{});

    // Remote teardown retains its existing synchronous behavior.
    if (mSessionActive || mConnected) disconnect();
    mSDK.reset();
    mLocalReceiving.reset();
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
ArrasRenderer::messageHandler(const arras4::api::Message& msg,
                              ArrasLocalLifecycle::Generation generation)
{
    std::shared_ptr<mcrt_dataio::ClientReceiverFb> retiredDisplay;
    std::unique_lock<std::mutex> guard(mMutex);

    if (generation && (generation != mLocalReceiverGeneration ||
                       !mLocalLifecycle->acceptsFrames(generation))) {
        guard.unlock();
        // Admission rejects credits for an obsolete generation.
        if (msg.classId() == mcrt::ProgressiveFrame::ID) acknowledgeProgressiveFrame(generation);
        return;
    }
    const auto& receiver = generation ? mLocalReceiving : mFbReceiver;
    if (!receiver) return;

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
        if (generation) {
            // Arras stamps the computation's address onto the wire envelope.
            const auto from = msg.get(arras4::api::MessageData::from);
            const auto& sessionId = from["session"];
            const char* session = sessionId.isString() ? sessionId.asCString() : "";
            if (!mLocalFrames.accepts(session, hasImage, frameMsg->getStatus() == mcrt::BaseFrame::STARTED,
                                      revision, frameMsg->mSnapshotId, mLatestUpdateFrameId)) {
                guard.unlock();
                acknowledgeProgressiveFrame(generation);
                return;
            }
        }

        try {
            if (!receiver->decodeProgressiveFrame(*frameMsg, true, []() {})) {
                reportConnectionFailure(generation, "The frame receiver rejected a rendered frame");
                return;
            }
        } catch (const std::exception& e) {
            // An exception leaving this function would terminate the application
            reportConnectionFailure(generation, std::string("Could not decode a rendered frame: ") + e.what());
            return;
        }

        if (generation) {
            const bool picture = hasImage &&
                std::any_of(frameMsg->mBuffers.begin(), frameMsg->mBuffers.end(),
                            [](const mcrt::BaseFrame::DataBuffer& buffer) {
                                return buffer.mDataLength && buffer.mName &&
                                    std::strcmp(buffer.mName,
                                                scene_rdl2::grid_util::ProgressiveFrameBufferName::Beauty) == 0;
                            });
            mLocalLifecycle->observedProgress(generation, revision, receiver->getRenderPrepProgress(),
                                              hasImage ? frameMsg->getProgress() : -1.0f, picture,
                                              hasImage && frameMsg->getStatus() == mcrt::BaseFrame::FINISHED);
            if (hasImage) mLocalFrames.published(revision, frameMsg->mSnapshotId);
            if (picture) {
                mLocalUpdate.receivedPicture(revision);
                // Keep the old display while the replacement has only stats.
                if (mDisplayedGeneration != generation) {
                    retiredDisplay = std::exchange(mFbReceiver, receiver);
                    mDisplayedGeneration = generation;
                }
            }
        }
        if (generation && mDisplayedGeneration != generation) {
            updateStatusString(receiver->getBackendStat(), receiver->getRenderPrepProgress());
            guard.unlock();
            acknowledgeProgressiveFrame(generation);
            return;
        }

        if (generation && hasImage) ++mLocalDisplayActivity;

        // update progress. This may be -1.0 if mFbReceiver has received no images at all.
        // After the first received image, it should remain >= 0.0
        mProgress = receiver->getProgress();

        // Determine whether the received frame is a result of the latest RDLMessage update
        // we sent out. (Latency means it is possible to receive a frame from an older RDLMessage;
        // we don't want to incorrectly think that this completes the most recent update)
        // Frames from older updates will have a frame id (aka sync id) less than the
        // frame id sent with the latest message.
        const auto frameId = receiver->getFrameId();
        const bool fromLatestUpdate = generation ? frameId == mLatestUpdateFrameId
                                                       : frameId >= mLatestUpdateFrameId;

        // update elapsed seconds
        if (fromLatestUpdate) {
            const float elapsed = receiver->getElapsedSecFromStart();
            mElapsedSeconds = elapsed;
            mElapsedBase = steadySeconds() - elapsed;
        }

        // does this message complete a frame?
        bool completesFrame = receiver->getStatus() == mcrt::BaseFrame::FINISHED;

        // latest update is completely rendered if the message completes the frame and is
        // a result of the latest update
        mFrameComplete = completesFrame && fromLatestUpdate;

        updateStatusString(receiver->getBackendStat(), receiver->getRenderPrepProgress());

        // Queue the acknowledgement after releasing the receiver state lock.
        guard.unlock();
        acknowledgeProgressiveFrame(generation);
    }
}

void
ArrasRenderer::acknowledgeProgressiveFrame(ArrasLocalLifecycle::Generation generation)
{
    mcrt::CreditUpdate::Ptr creditMsg = std::make_shared<mcrt::CreditUpdate>();
    creditMsg->value() = 1;
    if (generation) {
        auto transport = mLocalTransport;
        mLocalLifecycle->enqueue(generation, [transport, creditMsg] { transport->sdk->sendMessage(creditMsg); });
        return;
    }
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
        if (mUsingLocalOwner) mLocalLifecycle->setPaused(true);
        else if (!mSettings.isLocalMode()) mSDK->pause();
    }
}

void
ArrasRenderer::resume()
{
    if (mPaused) {
        mPaused = false;
        if (mUsingLocalOwner) mLocalLifecycle->setPaused(false);
        else if (!mSettings.isLocalMode()) mSDK->resume();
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
    if (!mSessionActive) return;
    if (const auto reason = stoppedReason(msg)) fail(*reason);
    else Logger::error("Arras status: " + msg);
}

void
ArrasRenderer::reportConnectionFailure(ArrasLocalLifecycle::Generation generation,
                                       const std::string& reason)
{
    if (generation) mLocalLifecycle->postFailure(generation, reason);
    else fail(reason);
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
    // The messages from the other process have no place for the ids of a pixel
    if (output.cryptomatteLayer() >= 0) {
        static std::once_flag once;
        std::call_once(once, [] { Logger::warn("Cryptomatte needs the direct renderer. It is empty here."); });
        return false;
    }

    // connect() replaces mFbReceiver
    std::lock_guard<std::mutex> guard(mMutex);

    // mProgress < 0 indicates that mFbReceiver hasn't received any images yet,
    if (mProgress < 0) return false;

    // see if no change since last time
    unsigned n = mDisplayedGeneration ? mLocalDisplayActivity : mFbReceiver->getFbActivityCounter();
    n += mDenoiseRevision * 0x9e3779b1u;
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
        if (mDisplayedGeneration && mDisplayedGeneration == mLocalReceiverGeneration &&
            mFbReceiver->getFrameId() == mLatestUpdateFrameId) {
            mLocalUpdate.publishedPicture(mFbReceiver->getFrameId());
            mLocalLifecycle->picturePublished(mDisplayedGeneration);
        }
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
    using Lifecycle = ArrasLocalLifecycle;
    using Phase = Lifecycle::Phase;
    const bool local = mSettings.isLocalMode();
    const auto status = mUsingLocalOwner ? mLocalLifecycle->status() : Lifecycle::Status{};
    if (mUsingLocalOwner && (status.phase == Phase::Recovering ||
                            (status.phase == Phase::Restarting && !status.error.empty()))) {
        setStatusString("Recovering local Arras: " + status.error);
    }
    const bool reconnect = mSettings.getReconnectRequired();
    if (mUsingLocalOwner && status.phase == Phase::Failed && local && !reconnect) {
        if (mFailed && mUpdateActive && !mPaused && isHoudini()) {
            // The failure was already reported, so this is a new edit, which may
            // have removed its cause. Start again with a full set of retries.
            requestLocalStart();
            return;
        }
        setStatusString(status.error);
        mFailed = true;
        mUpdateActive = false;
        return;
    }
    if ((!mUpdateActive && !status.sceneNeeded) || mPaused) return;

    if (local) {
        if (!mUsingLocalOwner || reconnect || status.phase == Phase::Stopped) {
            requestLocalStart();
            mSettings.clearReconnectRequired();
            return;
        }
        if (!prepareLocalReceiver(status)) return;
    } else {
        retireLocalTransport();
        if (!mConnected || reconnect) {
            connect(reconnect);
            mSettings.clearReconnectRequired();
        }
        if (!mConnected || !mSDK->isEngineReady()) return;
    }

    const bool coalesce = local && isHoudini();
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
        if (local) mLocalFrames.submitted(rdlMsg->mSyncId);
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

    if (local) {
        // The generation mailbox owns this immutable snapshot after admission.
        // If later SDK enqueue fails, the replacement receives the full scene.
        auto transport = mLocalTransport;
        if (!mLocalLifecycle->enqueue(status.generation,
                                      [transport, rdlMsg] { transport->sdk->sendMessage(rdlMsg); },
                                      true, rdlMsg->mSyncId)) {
            std::lock_guard<std::mutex> guard(mMutex);
            mLocalUpdate.abandon();
            return;
        }
    } else {
        try {
            mSDK->sendMessage(rdlMsg);
        } catch (const std::exception& ex) {
            hdmLogArras("sendUpdateFailed");
            fail(std::string("RDL message send failed: ") + ex.what());
            mSendEmptyUpdate = false;
            mUpdateActive = false;
            return;
        }
    }
    mFailedConnects = 0;
    mSendEmptyUpdate = false;
    mFirstMessageSent = true; // we've now sent the first message

    mUpdateActive = false;
    hdmLogArras("endSendUpdate");

    // commit all changes on the context to prep
    // for next delta
    mSceneContext->commitAllChanges();
}

bool
ArrasRenderer::isUpdateActive() const
{
    if (mUpdateActive) return true;
    const auto owner = std::atomic_load(&mLocalLifecycle);
    return owner && (owner->sceneNeeded() || (!mFailed && owner->terminalFailure()));
}

bool
ArrasRenderer::hasFailed() const
{
    if (mFailed) return true;
    const auto owner = std::atomic_load(&mLocalLifecycle);
    return owner && owner->terminalFailure();
}

bool
ArrasRenderer::isFrameComplete() const
{
    return !isUpdateActive() && (mFrameComplete || hasFailed());
}

}
