// Copyright 2026 DreamWorks Animation LLC
// SPDX-License-Identifier: Apache-2.0

#include "DirectEngine.h"

#include <scene_rdl2/render/logging/logging.h>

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
// An edit waits up to this long after the start of a frame for its first picture. Without it
// nothing would be shown while a value is dragged quickly.
constexpr std::chrono::milliseconds sFirstPictureTime(50);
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

    {
        Lock lock(gEngine->mMutex);
        gEngine->mSessions.push_back(session);
        ++gEngine->mEditors;
        gEngine->mStopRequested = true;
        gEngine->mWake.notify_one();
        gEngine->mIdle.wait(lock, [] { return !gEngine->mRendering && !gEngine->mPreparing; });
    }
    try {
        session->context = std::make_unique<moonray::rndr::RenderContext>(options);
    } catch (...) {
        Lock lock(gEngine->mMutex);
        gEngine->mSessions.remove(session);
        --gEngine->mEditors;
        gEngine->mWake.notify_one();
        throw;
    }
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

void
DirectEngine::beginEdit(Session& session)
{
    Lock lock(mMutex);
    const auto idle = [this] { return !mRendering && !mPreparing; };
    if (session.editing) {
        // Another thread of the host has started this edit and may still be waiting.
        mIdle.wait(lock, idle);
        return;
    }
    session.editing = true;
    ++mEditors;

    if (mActive.get() == &session && !session.shown) {
        const auto deadline = Clock::now() + sFirstPictureTime;
        mIdle.wait_until(lock, deadline, [&] {
            return session.state != Session::State::PREPARING;
        });
        while (session.state == Session::State::RENDERING &&
               !session.context->isFrameReadyForDisplay() &&
               Clock::now() < session.startTime + sFirstPictureTime) {
            lock.unlock();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            lock.lock();
        }
    }

    mStopRequested = true;
    mWake.notify_one();
    mIdle.wait(lock, idle);
    session.state = Session::State::IDLE;
}

void
DirectEngine::endEdit(Session& session, bool render)
{
    std::lock_guard<std::mutex> guard(mMutex);
    if (session.editing) {
        session.editing = false;
        --mEditors;
    }
    if (render) {
        session.state = Session::State::WANTED;
        session.redrawn = false;
        session.wantedTime = Clock::now();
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
    lock.unlock();
    {
        std::lock_guard<std::mutex> film(mFilmMutex);
        session->context->stopFrame();
    }
    lock.lock();
    mRendering = false;
    session->state = finished ? Session::State::COMPLETE : Session::State::WANTED;
    session->status.clear();
}

void
DirectEngine::start(Lock& lock, const std::shared_ptr<Session>& session)
{
    mActive = session;
    mPreparing = true;
    session->state = Session::State::PREPARING;
    session->shown = false;
    ++session->frame;
    lock.unlock();

    std::string error;
    {
        std::lock_guard<std::mutex> film(mFilmMutex);
        moonray::rndr::RenderContext& context = *session->context;
        try {
            tbb::task_arena arena(mThreads);
            arena.execute([&] {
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
        if (!error.empty() && context.isFrameRendering()) context.stopFrame();
    }

    lock.lock();
    mPreparing = false;
    session->startTime = Clock::now();
    if (error.empty()) {
        mRendering = true;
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
    if (session->editing) --mEditors;
    lock.unlock();
    {
        std::lock_guard<std::mutex> film(mFilmMutex);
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
        const std::shared_ptr<Session> session = mEditors ? nullptr : next();
        if (session) {
            const auto deadline = session->wantedTime + sRedrawTime;
            if (!session->redrawn && Clock::now() < deadline) {
                mWake.wait_until(lock, deadline);
                continue;
            }
            if (mRendering) stopActive(lock, false);
            // An edit may have started while the other session was stopping.
            else start(lock, session);
            continue;
        }
        if (mRendering) mWake.wait_for(lock, sPollTime);
        else mWake.wait(lock);
    }
}

}
