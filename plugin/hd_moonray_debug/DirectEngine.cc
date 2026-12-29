// Copyright 2026 DreamWorks Animation LLC
// SPDX-License-Identifier: Apache-2.0

#include "DirectEngine.h"

#include <scene_rdl2/render/logging/logging.h>
#include <scene_rdl2/scene/rdl2/BinaryReader.h>

#include <tbb/task_arena.h>

#include <algorithm>
#include <sstream>
#include <stdexcept>
#include <thread>

using scene_rdl2::logging::Logger;

namespace hdMoonray {

namespace {

// A new frame replaces the film. Give the host this long to copy the picture of the last one.
constexpr std::chrono::milliseconds sRedrawTime(15);
// A frame has this long to show its first picture before the next edit replaces it. Without it
// nothing would be shown while a value is dragged quickly.
constexpr std::chrono::milliseconds sFirstPictureTime(500);
// Then the host has this long to copy it. A preparation that takes longer than the time between
// two edits would otherwise lead to pictures that nobody sees.
constexpr std::chrono::milliseconds sCopyTime(50);
constexpr std::chrono::milliseconds sPollTime(10);

std::mutex gEngineMutex;            // creation and shutdown
std::unique_ptr<DirectEngine> gEngine;

}

DirectEngine&
DirectEngine::get()
{
    return *gEngine;
}

std::shared_ptr<DirectEngine::Session>
DirectEngine::open(unsigned threads)
{
    std::lock_guard<std::mutex> guard(gEngineMutex);

    auto session = std::make_shared<Session>();
    session->options = std::make_unique<moonray::rndr::RenderOptions>();
    moonray::rndr::RenderOptions& options = *session->options;
    // Leave one core for the host
    if (threads == 0) threads = std::max(2u, options.getThreads()) - 1;
    options.setThreads(threads);
    options.setRenderMode(moonray::rndr::RenderMode::PROGRESSIVE);

    if (!gEngine) {
        moonray::rndr::initGlobalDriver(options, /* hostOwnsTbb */ true);
        gEngine = std::make_unique<DirectEngine>();
        gEngine->mThreads = threads;

        pthread_attr_t attributes;
        pthread_attr_init(&attributes);
        // Scene preparation can need more than the 512 KB that macOS gives to a thread.
        pthread_attr_setstacksize(&attributes, 8 * 1024 * 1024);
        const int error = pthread_create(&gEngine->mThread, &attributes, threadMain, gEngine.get());
        pthread_attr_destroy(&attributes);
        if (error) {
            gEngine.reset();
            moonray::rndr::cleanUpGlobalDriver();
            throw std::runtime_error("cannot start the MoonRay render thread");
        }
    }

    session->scene = std::make_unique<scene_rdl2::rdl2::SceneContext>();
    session->scene->setProxyModeEnabled(true);
    Lock lock(gEngine->mMutex);
    gEngine->mSessions.push_back(session);
    return session;
}

void
DirectEngine::close(std::shared_ptr<Session>& session)
{
    if (!session) return;
    std::lock_guard<std::mutex> guard(gEngineMutex);
    bool last;
    {
        Lock lock(gEngine->mMutex);
        gEngine->mClosing = session;
        session.reset();
        gEngine->mWake.notify_one();
        gEngine->mIdle.wait(lock, [] { return !gEngine->mClosing; });
        last = gEngine->mSessions.empty();
        if (last) {
            gEngine->mQuit = true;
            gEngine->mWake.notify_one();
        }
    }
    if (last) {
        pthread_join(gEngine->mThread, nullptr);
        gEngine.reset();
        moonray::rndr::cleanUpGlobalDriver();
    }
}

bool
DirectEngine::canSubmit(Session& session, bool& whole)
{
    std::lock_guard<std::mutex> guard(mMutex);
    whole = session.needsWholeScene;
    return !session.update;
}

void
DirectEngine::submit(Session& session, std::unique_ptr<Update> update)
{
    std::lock_guard<std::mutex> guard(mMutex);
    session.needsWholeScene = false;
    session.update = std::move(update);
    session.wantedTime = Clock::now();
    if (session.state != Session::State::PREPARING) {
        session.state = Session::State::WANTED;
        session.redrawn = false;
        session.status = "Preparing scene";
    }
    mWake.notify_one();
}

void
DirectEngine::setPaused(Session& session, bool paused)
{
    std::lock_guard<std::mutex> guard(mMutex);
    session.paused = paused;
    if (paused && mActive.get() == &session) mStopRequested = true;
    mWake.notify_one();
}

DirectEngine::Session::State
DirectEngine::poll(Session& session)
{
    std::lock_guard<std::mutex> guard(mMutex);
    if (!session.redrawn) {
        session.redrawn = true;
        mWake.notify_one();
    }
    return session.state;
}

std::shared_ptr<DirectEngine::Session>
DirectEngine::next() const
{
    std::shared_ptr<Session> newest;
    for (const auto& session : mSessions) {
        if (session->state != Session::State::WANTED || session->paused) continue;
        if (!newest || session->wantedTime > newest->wantedTime) newest = session;
    }
    // The viewport that was edited last renders first, the others follow.
    if (newest && mRendering && newest->wantedTime < mActive->wantedTime) return nullptr;
    return newest;
}

void
DirectEngine::stopActive(Lock& lock, bool finished)
{
    const std::shared_ptr<Session> session = mActive;
    const auto since = [](Clock::time_point from) {
        return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - from).count();
    };
    const auto rendered = since(session->startTime);
    const auto waited = session->readyTime == Clock::time_point{} ? 0 : since(session->readyTime);
    const bool shown = session->shown;
    const auto stopping = Clock::now();
    lock.unlock();
    {
        std::lock_guard<std::mutex> film(mFilmMutex);
        session->context->stopFrame();
    }
    Logger::info("Frame ", session->frame, " rendered for ", rendered, " ms, ", waited, " ms of them with a picture, ",
                 shown ? "shown" : "not shown", ", stopped in ", since(stopping), " ms");
    lock.lock();
    mRendering = false;
    if (session->update) return;    // already waits for its next frame
    session->state = finished ? Session::State::COMPLETE : Session::State::WANTED;
    session->status.clear();
}

void
DirectEngine::apply(Session& session, const Update& update)
{
    if (update.whole) session.context.reset();
    session.options->setDesiredExecutionMode(update.mode);
    if (!session.context) {
        session.context = std::make_unique<moonray::rndr::RenderContext>(*session.options);
    }
    if (!update.payload.empty()) {
        scene_rdl2::rdl2::BinaryReader(session.context->getSceneContext())
            .fromBytes(update.manifest, update.payload);
    }
    if (update.reloadTextures && session.context->isInitialized()) {
        try {
            session.context->invalidateAllTextureResources();
        } catch (const std::exception& e) {
            // ignore "No Attribute named 'positive x texture'"
            Logger::warn(e.what());
        }
    }
}

void
DirectEngine::start(Lock& lock, const std::shared_ptr<Session>& session)
{
    mActive = session;
    mPreparing = true;
    session->state = Session::State::PREPARING;
    session->shown = false;
    session->readyTime = {};
    ++session->frame;
    std::unique_ptr<Update> update = std::move(session->update);
    lock.unlock();

    std::string error;
    bool sceneLost = false;
    {
        std::lock_guard<std::mutex> film(mFilmMutex);
        try {
            tbb::task_arena arena(mThreads);
            arena.execute([&] {
                if (update) {
                    sceneLost = true;
                    apply(*session, *update);
                    sceneLost = false;
                    update.reset();
                }
                moonray::rndr::RenderContext& context = *session->context;
                context.setSceneUpdated();
                if (!context.isInitialized()) {
                    std::stringstream messages;
                    context.initialize(messages);
                }
                context.startFrame();
            });
        } catch (const std::exception& e) {
            error = e.what();
            if (error.empty()) error = "unknown error";
        }
        if (!error.empty() && session->context && session->context->isFrameRendering()) {
            session->context->stopFrame();
        }
    }

    lock.lock();
    mPreparing = false;
    session->startTime = Clock::now();
    if (sceneLost) {
        // The changes were lost, so the next ones cannot build on them
        session->needsWholeScene = true;
        session->update.reset();
    }
    mRendering = error.empty();
    if (session->update) {
        session->state = Session::State::WANTED;    // edited meanwhile
    } else if (error.empty()) {
        session->state = Session::State::RENDERING;
        session->status = "Rendering";
    } else {
        Logger::error("MoonRay cannot render this scene: ", error);
        session->state = Session::State::FAILED;
        session->status = "Failed: " + error;
    }
    mIdle.notify_all();
}

void
DirectEngine::erase(Lock& lock, const std::shared_ptr<Session>& session)
{
    if (mRendering) stopActive(lock, false);
    if (mActive == session) mActive.reset();
    mSessions.remove(session);
    lock.unlock();
    {
        std::lock_guard<std::mutex> film(mFilmMutex);
        if (session->context && session->context->isInitialized()) {
            // Cause textures to reload if run again
            try {
                session->context->invalidateAllTextureResources();
            } catch (const std::exception& e) {
                Logger::warn(e.what());
            }
        }
        session->context.reset();
    }
    lock.lock();
}

void*
DirectEngine::threadMain(void* engine)
{
    pthread_setname_np("MoonRay direct");
    static_cast<DirectEngine*>(engine)->run();
    return nullptr;
}

void
DirectEngine::run()
{
    Lock lock(mMutex);
    for (;;) {
        if (mClosing) {
            erase(lock, mClosing);
            mClosing.reset();
            mIdle.notify_all();
            continue;
        }
        if (mStopRequested) {
            mStopRequested = false;
            if (mRendering) stopActive(lock, false);
            mIdle.notify_all();
            continue;
        }
        if (mQuit) return;
        if (mRendering && mActive->context->isFrameComplete()) {
            stopActive(lock, true);
            mIdle.notify_all();
            continue;
        }
        const std::shared_ptr<Session> session = next();
        if (session) {
            const auto deadline = session->wantedTime + sRedrawTime;
            if (!session->redrawn && Clock::now() < deadline) {
                mWake.wait_until(lock, deadline);
                continue;
            }
            if (mRendering && mActive == session && !session->shown) {
                const auto now = Clock::now();
                const bool ready = session->context->isFrameReadyForDisplay();
                if (ready && session->readyTime == Clock::time_point{}) session->readyTime = now;
                if (now < (ready ? session->readyTime + sCopyTime : session->startTime + sFirstPictureTime)) {
                    mWake.wait_for(lock, std::chrono::milliseconds(1));
                    continue;
                }
            }
            // Another session may want its turn once this one has stopped.
            if (mRendering) stopActive(lock, false);
            else start(lock, session);
            continue;
        }
        if (mRendering) mWake.wait_for(lock, sPollTime);
        else mWake.wait(lock);
    }
}

}
