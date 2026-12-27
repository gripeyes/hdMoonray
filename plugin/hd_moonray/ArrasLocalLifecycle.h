// SPDX-License-Identifier: Apache-2.0
#pragma once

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

    enum class Phase { Stopped, Starting, Ready, Updating, Paused, Restarting, Failed, Closing };

    struct Status {
        Phase phase = Phase::Stopped;
        Generation generation = 0;
        std::string session;
        std::string error;
    };

    ArrasLocalLifecycle(Action stop, Pause pause, Reap reap)
        : mState(std::make_shared<State>(std::move(stop), std::move(pause)))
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

    void requestStart(Start start, bool paused)
    {
        auto& state = *mState;
        std::lock_guard<std::mutex> lock(state.mutex);
        const auto phase = state.status.phase == Phase::Stopped ? Phase::Starting : Phase::Restarting;
        const auto generation = state.status.generation + 1;
        state.status = {phase, generation, {}, {}};
        state.paused = paused;
        state.updating = false;
        state.queue.clear();
        append(state, generation, [statePtr = mState, generation, start = std::move(start)] {
            auto& current = *statePtr;
            current.stop();
            {
                std::lock_guard<std::mutex> gate(current.mutex);
                if (current.status.generation != generation) return;
            }
            auto session = start(generation);
            if (session.empty()) throw std::runtime_error("Arras returned an empty session ID");
            {
                std::lock_guard<std::mutex> gate(current.mutex);
                if (current.status.generation != generation ||
                    current.status.phase == Phase::Failed) return;
                current.status.session = std::move(session);
                current.status.phase = current.paused ? Phase::Paused : Phase::Ready;
            }
            applyPause(current, generation);
        });
    }

    void retire()
    {
        auto& state = *mState;
        std::lock_guard<std::mutex> lock(state.mutex);
        const auto generation = state.status.generation + 1;
        state.status = {Phase::Closing, generation, {}, {}};
        state.queue.clear();
        append(state, generation, [statePtr = mState, generation] {
            auto& current = *statePtr;
            current.stop();
            std::lock_guard<std::mutex> gate(current.mutex);
            if (current.status.generation == generation) current.status.phase = Phase::Stopped;
        });
    }

    void setPaused(bool paused)
    {
        auto& state = *mState;
        std::lock_guard<std::mutex> lock(state.mutex);
        state.paused = paused;
        if (state.status.session.empty() || state.status.phase == Phase::Failed) return;
        state.status.phase = Phase::Paused; // Resume opens admission only after the SDK call.
        const auto generation = state.status.generation;
        append(state, generation, [statePtr = mState, generation] { applyPause(*statePtr, generation); });
    }

    bool enqueue(Generation generation, Action action, bool update = false)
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
        }
        return true;
    }

    void picturePublished(Generation generation)
    {
        std::lock_guard<std::mutex> lock(mState->mutex);
        if (mState->status.generation != generation) return;
        mState->updating = false;
        if (mState->status.phase == Phase::Updating) mState->status.phase = Phase::Ready;
    }

    void postFailure(Generation generation, std::string reason)
    {
        fail(*mState, generation, std::move(reason));
    }

private:
    struct Task {
        Generation generation;
        Action run;
    };

    struct State {
        State(Action stopAction, Pause pauseAction)
            : stop(std::move(stopAction)), pause(std::move(pauseAction)) {}

        std::mutex mutex;
        std::condition_variable available;
        std::deque<Task> queue;
        Status status;
        Action stop;
        Pause pause;
        bool closing = false;
        bool paused = false;
        bool updating = false;
    };

    static void append(State& state, Generation generation, Action action)
    {
        state.queue.push_back({generation, std::move(action)});
        state.available.notify_one();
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
        if (state.status.generation == generation && state.status.phase != Phase::Failed &&
            state.paused == paused) {
            state.status.phase = paused ? Phase::Paused : (state.updating ? Phase::Updating : Phase::Ready);
        }
    }

    static void fail(State& state, Generation generation, std::string reason)
    {
        std::lock_guard<std::mutex> lock(state.mutex);
        if (state.status.generation != generation || state.status.phase == Phase::Closing ||
            state.status.phase == Phase::Failed || state.status.phase == Phase::Stopped) return;
        state.status = {Phase::Failed, generation, {}, std::move(reason)};
        state.queue.clear();
        append(state, generation, state.stop);
    }

    static void run(const std::shared_ptr<State>& state)
    {
        for (;;) {
            Task task;
            {
                std::unique_lock<std::mutex> lock(state->mutex);
                state->available.wait(lock, [&] { return state->closing || !state->queue.empty(); });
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
