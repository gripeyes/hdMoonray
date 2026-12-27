// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "ArrasRecoveryPolicy.h"

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>

namespace hdMoonray {

// Owns the local SDK command stream. No SDK call is made with the mailbox
// mutex held, and the renderer can enqueue without waiting for the SDK.
class ArrasLocalLifecycle
{
public:
    using Generation = std::uint64_t;
    using Action = std::function<void()>;
    using Start = std::function<std::string(Generation)>;
    using Pause = std::function<void(bool)>;
    using Reap = std::function<void(std::thread)>;
    // CPU seconds used by the local worker, or empty if unknown.
    using Activity = std::function<std::optional<double>()>;

    enum class Phase { Stopped, Starting, Ready, Updating, Paused, Restarting, Recovering, Failed, Closing };

    struct Status {
        Phase phase = Phase::Stopped;
        Generation generation = 0;
        std::string session;
        std::string error;
        bool sceneNeeded = false;
    };

    ArrasLocalLifecycle(Action stop, Pause pause, Reap reap, Activity activity = {})
        : mState(std::make_shared<State>(std::move(stop), std::move(pause), std::move(activity)))
        , mThread([state = mState] { run(state); })
        , mReap(std::move(reap))
    {}

    ~ArrasLocalLifecycle()
    {
        {
            std::lock_guard<std::mutex> lock(mState->mutex);
            mState->closing = true;
            mState->status = {Phase::Closing, mState->status.generation + 1, {}, {}};
            mState->queue.clear();
        }
        mState->available.notify_one();
        mReap(std::move(mThread));
    }

    Status status() const
    {
        std::lock_guard<std::mutex> lock(mState->mutex);
        return mState->status;
    }

    bool sceneNeeded() const
    {
        std::lock_guard<std::mutex> lock(mState->mutex);
        return mState->status.sceneNeeded;
    }

    bool acceptsFrames(Generation generation) const
    {
        std::lock_guard<std::mutex> lock(mState->mutex);
        return mState->status.generation == generation && !mState->status.session.empty();
    }

    bool terminalFailure() const
    {
        std::lock_guard<std::mutex> lock(mState->mutex);
        return mState->status.phase == Phase::Failed;
    }

    void requestStart(Start start, bool paused, ArrasRecoveryPolicy::Config recovery = {})
    {
        auto& state = *mState;
        std::lock_guard<std::mutex> lock(state.mutex);
        state.start = std::move(start);
        state.recovery.reset(recovery);
        state.paused = paused;
        state.recovery.pause(paused, Clock::now());
        state.queue.clear();
        queueStart(mState);
    }

    void retire()
    {
        auto& state = *mState;
        std::lock_guard<std::mutex> lock(state.mutex);
        const auto generation = state.status.generation + 1;
        state.status = {Phase::Closing, generation, {}, {}};
        state.recovery.reset({});
        state.queue.clear();
        append(state, generation, [statePtr = mState, generation] {
            auto& current = *statePtr;
            if (!stopCurrent(current, generation)) return;
            std::lock_guard<std::mutex> gate(current.mutex);
            if (current.status.generation == generation) current.status.phase = Phase::Stopped;
        });
    }

    void setPaused(bool paused)
    {
        auto& state = *mState;
        std::lock_guard<std::mutex> lock(state.mutex);
        state.paused = paused;
        if (paused) state.recovery.pause(true, Clock::now());
        state.available.notify_one();
        if (state.status.session.empty()) return;
        state.status.phase = Phase::Paused; // Resume opens admission only after the SDK call.
        const auto generation = state.status.generation;
        append(state, generation, [statePtr = mState, generation] { applyPause(*statePtr, generation); });
    }

    bool enqueue(Generation generation, Action action, bool update = false, std::uint32_t revision = 0)
    {
        auto& state = *mState;
        std::lock_guard<std::mutex> lock(state.mutex);
        const auto phase = state.status.phase;
        if (state.status.generation != generation ||
            (phase != Phase::Ready && phase != Phase::Updating &&
             (update || phase != Phase::Paused || state.status.session.empty()))) {
            return false;
        }
        append(state, generation, std::move(action));
        if (update) {
            state.updating = true;
            state.status.phase = Phase::Updating;
            state.status.sceneNeeded = false;
            state.renderRevision = revision;
            state.recovery.submitted(Clock::now());
        }
        return true;
    }

    void picturePublished(Generation generation)
    {
        std::lock_guard<std::mutex> lock(mState->mutex);
        if (mState->status.generation != generation || mState->status.session.empty()) return;
        mState->recovery.picturePublished();
        mState->updating = false;
        if (mState->status.phase == Phase::Updating) mState->status.phase = Phase::Ready;
    }

    void observedProgress(Generation generation, std::uint32_t revision,
                          float preparation, float samples, bool picture, bool finished)
    {
        auto& state = *mState;
        std::lock_guard<std::mutex> lock(state.mutex);
        if (state.status.generation != generation || state.status.session.empty() ||
            state.renderRevision != revision) return;
        if (finished) state.recovery.complete();
        else state.recovery.progress(Clock::now(), preparation, samples, picture);
        state.available.notify_one();
    }

    void postFailure(Generation generation, std::string reason)
    {
        fail(*mState, generation, std::move(reason));
    }

private:
    using Clock = ArrasRecoveryPolicy::Clock;

    struct Task {
        Generation generation;
        Action run;
    };

    struct State {
        State(Action stopAction, Pause pauseAction, Activity activityProbe)
            : stop(std::move(stopAction)), pause(std::move(pauseAction)), activity(std::move(activityProbe)) {}

        std::mutex mutex;
        std::condition_variable available;
        std::deque<Task> queue;
        Status status;
        Action stop;
        Pause pause;
        Activity activity;
        Start start;
        ArrasRecoveryPolicy recovery;
        std::uint32_t renderRevision = 0;
        bool closing = false;
        bool paused = false;
        bool updating = false;
    };

    static void append(State& state, Generation generation, Action action)
    {
        state.queue.push_back({generation, std::move(action)});
        state.available.notify_one();
    }

    static void queueStart(const std::shared_ptr<State>& state)
    {
        const auto phase = state->status.phase == Phase::Stopped ? Phase::Starting : Phase::Restarting;
        const auto generation = state->status.generation + 1;
        state->status = {phase, generation, {}, state->status.error, true};
        state->updating = false;
        state->recovery.retryStarted();
        append(*state, generation, [statePtr = state, generation, start = state->start] {
            auto& current = *statePtr;
            if (!stopCurrent(current, generation)) return;
            {
                std::lock_guard<std::mutex> gate(current.mutex);
                if (current.status.generation != generation) return;
            }
            auto session = start(generation);
            if (session.empty()) throw std::runtime_error("Arras returned an empty session ID");
            {
                std::lock_guard<std::mutex> gate(current.mutex);
                if (current.status.generation != generation ||
                    current.status.phase == Phase::Failed || current.status.phase == Phase::Recovering) return;
                current.status.session = std::move(session);
                current.status.phase = current.paused ? Phase::Paused : Phase::Ready;
            }
            applyPause(current, generation);
        });
    }

    static void applyPause(State& state, Generation generation)
    {
        bool paused;
        {
            std::lock_guard<std::mutex> lock(state.mutex);
            if (state.status.generation != generation || state.status.phase == Phase::Failed) return;
            paused = state.paused;
        }
        state.pause(paused);
        std::lock_guard<std::mutex> lock(state.mutex);
        if (state.status.generation == generation && !state.status.session.empty() &&
            state.paused == paused) {
            state.recovery.pause(paused, Clock::now());
            state.status.phase = paused ? Phase::Paused : (state.updating ? Phase::Updating : Phase::Ready);
        }
    }

    static bool stopCurrent(State& state, Generation generation)
    {
        try {
            state.stop();
            return true;
        } catch (const std::exception& e) {
            std::lock_guard<std::mutex> lock(state.mutex);
            if (state.status.generation == generation) {
                state.recovery.reset({});
                state.status = {Phase::Failed, generation, {}, e.what()};
                state.queue.clear();
            }
            return false;
        }
    }

    static void failLocked(State& state, Generation generation, std::string reason)
    {
        if (state.status.generation != generation || state.status.phase == Phase::Closing ||
            state.status.phase == Phase::Failed || state.status.phase == Phase::Recovering ||
            state.status.phase == Phase::Stopped) return;
        const bool retry = state.recovery.failed(Clock::now());
        state.status = {retry ? Phase::Recovering : Phase::Failed, generation, {}, std::move(reason), retry};
        state.queue.clear();
        append(state, generation, [&state, generation] { stopCurrent(state, generation); });
    }

    static void fail(State& state, Generation generation, std::string reason)
    {
        std::lock_guard<std::mutex> lock(state.mutex);
        failLocked(state, generation, std::move(reason));
    }

    static void run(const std::shared_ptr<State>& state)
    {
        for (;;) {
            Task task;
            {
                std::unique_lock<std::mutex> lock(state->mutex);
                for (;;) {
                    if (state->closing) break;
                    const auto now = Clock::now();
                    if (auto watchdog = state->recovery.watchdog(); watchdog && now >= *watchdog &&
                        !state->recovery.keepWaiting(now, state->activity ? state->activity() : std::nullopt)) {
                        failLocked(*state, state->status.generation, state->recovery.timeoutReason());
                    }
                    // Drain teardown before starting the replacement even when
                    // backoff expired while the old process was being reaped.
                    if (!state->queue.empty()) break;
                    if (auto retry = state->recovery.retry(); retry && now >= *retry) {
                        queueStart(state);
                        break;
                    }
                    const auto deadline = state->recovery.retry().value_or(
                        state->recovery.watchdog().value_or(Clock::time_point::max()));
                    if (deadline == Clock::time_point::max()) state->available.wait(lock);
                    else state->available.wait_until(lock, deadline);
                }
                if (state->closing) break;
                task = std::move(state->queue.front());
                state->queue.pop_front();
                if (task.generation != state->status.generation) continue;
            }
            try {
                task.run();
            } catch (const std::exception& e) {
                fail(*state, task.generation, e.what());
            }
        }
        try {
            state->stop();
        } catch (const std::exception&) {
            // The transport wrapper owns final cleanup even if disconnect fails.
        }
    }

    std::shared_ptr<State> mState;
    std::thread mThread;
    Reap mReap;
};

} // namespace hdMoonray
