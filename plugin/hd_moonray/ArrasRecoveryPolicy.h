// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <algorithm>
#include <chrono>
#include <optional>

namespace hdMoonray {

class ArrasRecoveryPolicy
{
public:
    using Clock = std::chrono::steady_clock;
    using Duration = std::chrono::milliseconds;

    struct Config {
        unsigned retries = 0;
        Duration prepTimeout{120000};
        Duration renderTimeout{90000};
        Duration initialBackoff{250};
        // A worker that made no progress is watched for this long, and kept
        // while it uses the CPU. Long preparation is not a hang.
        Duration probeTime{5000};
        // Even a busy worker is given up after this long without progress.
        Duration busyLimit{600000};
    };

    void reset(Config config)
    {
        mConfig = config;
        mAttempts = 0;
        mRetry.reset();
        complete();
        mPaused = false;
    }

    void submitted(Clock::time_point now)
    {
        mStage = Stage::Preparation;
        mPrep = -1.0f;
        mSamples = -1.0f;
        arm(now);
    }

    void progress(Clock::time_point now, float preparation, float samples, bool picture)
    {
        if (mStage == Stage::Idle) return;
        if (mStage == Stage::Preparation && picture) {
            mStage = Stage::Rendering;
            mSamples = samples;
            arm(now);
        } else if (mStage == Stage::Preparation && preparation > mPrep) {
            mPrep = preparation;
            arm(now);
        } else if (mStage == Stage::Rendering && samples > mSamples) {
            mSamples = samples;
            arm(now);
        }
    }

    void complete()
    {
        mStage = Stage::Idle;
        mWatchdog.reset();
    }

    void pause(bool paused, Clock::time_point now)
    {
        if (mPaused == paused) return;
        mPaused = paused;
        arm(now);
    }

    // The watchdog expired. Returns true if the worker should be kept for now.
    // cpuSeconds is the CPU time it has used so far, if that is known.
    bool keepWaiting(Clock::time_point now, std::optional<double> cpuSeconds)
    {
        if (!cpuSeconds) return false;
        if (!mProbe) {
            mProbe = cpuSeconds;
            mWatchdog = now + mConfig.probeTime;
            return true;
        }
        const double used = *cpuSeconds - *mProbe;
        mProbe.reset();
        const double elapsed = std::chrono::duration<double>(mConfig.probeTime).count();
        if (used <= 0.05 * elapsed || now - mLastProgress >= mConfig.busyLimit) return false;
        mWatchdog = now + timeout();
        return true;
    }

    bool failed(Clock::time_point now)
    {
        complete();
        if (mAttempts >= mConfig.retries) return false;
        const auto scale = 1u << std::min(mAttempts++, 4u);
        mRetry = now + mConfig.initialBackoff * scale;
        return true;
    }

    void retryStarted() { mRetry.reset(); }
    void picturePublished() { mAttempts = 0; }

    auto watchdog() const { return mWatchdog; }
    auto retry() const { return mRetry; }

    const char* timeoutReason() const
    {
        return mStage == Stage::Preparation ? "Timed out waiting for local Arras render preparation or first picture"
                                            : "Timed out waiting for local Arras rendering progress";
    }

private:
    enum class Stage { Idle, Preparation, Rendering };

    Duration timeout() const
    {
        return mStage == Stage::Preparation ? mConfig.prepTimeout : mConfig.renderTimeout;
    }

    void arm(Clock::time_point now)
    {
        mProbe.reset();
        mLastProgress = now;
        if (mPaused || mStage == Stage::Idle || timeout() == Duration::zero()) mWatchdog.reset();
        else mWatchdog = now + timeout();
    }

    Config mConfig;
    Stage mStage = Stage::Idle;
    bool mPaused = false;
    unsigned mAttempts = 0;
    float mPrep = -1.0f;
    float mSamples = -1.0f;
    std::optional<double> mProbe;
    Clock::time_point mLastProgress{};
    std::optional<Clock::time_point> mWatchdog;
    std::optional<Clock::time_point> mRetry;
};

} // namespace hdMoonray
