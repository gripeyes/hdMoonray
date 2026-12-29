// Copyright 2026 DreamWorks Animation LLC
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <moonray/rendering/rndr/RenderContext.h>
#include <moonray/rendering/rndr/RenderOptions.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <list>
#include <memory>
#include <mutex>
#include <string>

#include <pthread.h>

namespace hdMoonray {

/// Runs MoonRay inside the host application.
///
/// MoonRay has one render driver, one film and one set of render threads per process, but the
/// host may show several viewports. Every viewport owns a Session with its own RenderContext,
/// and this engine lends the driver to one session at a time. One thread owns all calls that
/// prepare, start, stop or delete a render, so the thread of the host does none of that work.
///
/// Sessions are only edited by the host while nothing renders: materials of all sessions share
/// tables inside MoonRay that the render threads read without a lock.
///
/// The first session starts the engine, the last one shuts it down and frees its threads.
class DirectEngine
{
public:
    using Clock = std::chrono::steady_clock;

    struct Session
    {
        std::unique_ptr<moonray::rndr::RenderOptions> options;
        std::unique_ptr<moonray::rndr::RenderContext> context;

        // Everything below is guarded by the engine mutex.
        enum class State {
            IDLE,       ///< nothing to render
            WANTED,     ///< a new frame should start
            PREPARING,  ///< the owner thread prepares the scene
            RENDERING,
            COMPLETE,
            FAILED
        };
        State state = State::IDLE;
        bool editing = true;
        bool paused = false;
        bool redrawn = true;    ///< the host had a chance to copy the previous picture
        bool shown = false;     ///< a picture of the current frame was copied
        unsigned frame = 0;     ///< counts started frames
        Clock::time_point wantedTime{}, startTime{};
        std::string status;
    };

    /// Create a session. May start the engine.
    static std::shared_ptr<Session> open(unsigned threads);
    /// Stop and delete a session. Returns when its memory is free. May shut down the engine.
    static void close(std::shared_ptr<Session>&);

    static DirectEngine& get();

    /// Stop rendering, so that the host can edit the scene of the session.
    void beginEdit(Session&);
    /// Finish editing. Asks for a new frame if render is set. Returns at once.
    void endEdit(Session&, bool render);
    void setPaused(Session&, bool);
    /// The host has drawn, see Session::redrawn. Returns the current state.
    Session::State poll(Session&);

    /// Call function(context) if the film holds a picture of this session. Returns false if
    /// it does not, or if a frame is being prepared.
    template <typename Function> bool withPicture(Session&, Function&&);

    std::mutex& mutex() { return mMutex; }

private:
    using Lock = std::unique_lock<std::mutex>;

    void run();
    static void* threadMain(void*);
    void stopActive(Lock&, bool finished);
    void erase(Lock&, const std::shared_ptr<Session>&);
    void start(Lock&, const std::shared_ptr<Session>&);
    std::shared_ptr<Session> next() const;

    std::mutex mMutex;              // state
    std::mutex mFilmMutex;          // the film and the output driver, locked before mMutex
    std::condition_variable mWake;  // for the owner thread
    std::condition_variable mIdle;  // for host threads
    std::list<std::shared_ptr<Session>> mSessions;
    std::shared_ptr<Session> mActive;       // renders, or has rendered into the film last
    bool mRendering = false;                // the driver is running a frame of mActive
    bool mPreparing = false;                // the owner thread is inside startFrame()
    std::shared_ptr<Session> mClosing;
    unsigned mEditors = 0;
    bool mStopRequested = false;
    bool mQuit = false;
    unsigned mThreads = 0;
    pthread_t mThread{};
};

template <typename Function> bool
DirectEngine::withPicture(Session& session, Function&& function)
{
    std::unique_lock<std::mutex> film(mFilmMutex, std::try_to_lock);
    if (!film) return false;
    {
        std::lock_guard<std::mutex> guard(mMutex);
        if (mActive.get() != &session || session.frame == 0 ||
            session.state == Session::State::FAILED ||
            session.state == Session::State::PREPARING) return false;
    }
    if (!session.context->isFrameReadyForDisplay()) return false;
    if (!function(*session.context)) return false;
    std::lock_guard<std::mutex> guard(mMutex);
    session.shown = true;
    return true;
}

}
