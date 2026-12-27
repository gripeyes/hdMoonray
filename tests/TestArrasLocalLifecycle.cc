// SPDX-License-Identifier: Apache-2.0

#include "../plugin/hd_moonray/ArrasLocalLifecycle.h"

#include <atomic>

#include <chrono>
#include <cstdlib>
#include <future>
#include <iostream>

using namespace std::chrono_literals;
using hdMoonray::ArrasLocalLifecycle;
using Phase = ArrasLocalLifecycle::Phase;

namespace {

void require(bool condition, const char* message)
{
    if (!condition) {
        std::cerr << message << '\n';
        std::exit(1);
    }
}

template<class Predicate>
void await(Predicate predicate, const char* message)
{
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (!predicate() && std::chrono::steady_clock::now() < deadline) std::this_thread::yield();
    require(predicate(), message);
}

void testWatchdogAndBackoff()
{
    using hdMoonray::ArrasRecoveryPolicy;
    ArrasRecoveryPolicy policy;
    const auto now = ArrasRecoveryPolicy::Clock::time_point{};
    policy.reset({2, 20s, 8s, 250ms});
    require(!policy.watchdog(), "An idle worker does not need a watchdog");
    policy.submitted(now);
    require(policy.watchdog() == now + 20s, "New scene gets a preparation allowance");
    policy.progress(now + 5s, 0.25f, -1.0f, false);
    require(policy.watchdog() == now + 25s, "Actual prep progress extends the deadline");
    policy.progress(now + 7s, 0.25f, -1.0f, false);
    require(policy.watchdog() == now + 25s, "Repeated status does not extend the deadline");
    policy.progress(now + 12s, 1.0f, 0.1f, true);
    require(policy.watchdog() == now + 20s, "First picture switches to the rendering allowance");
    policy.progress(now + 13s, 1.0f, 0.2f, true);
    policy.progress(now + 14s, 1.0f, 0.2f, true);
    require(policy.watchdog() == now + 21s, "Only advancing sample progress extends the rendering deadline");
    policy.pause(true, now + 15s);
    require(!policy.watchdog(), "Intentional pause disables the watchdog");
    policy.pause(false, now + 1h);
    require(policy.watchdog() == now + 1h + 8s, "Resume grants a new interval");
    policy.complete();
    require(!policy.watchdog(), "A completed render is healthy when idle");

    require(policy.failed(now) && policy.retry() == now + 250ms, "First recovery backs off");
    policy.retryStarted();
    require(policy.failed(now + 1s) && policy.retry() == now + 1500ms, "Second recovery backs off longer");
    policy.retryStarted();
    require(!policy.failed(now + 2s), "The configured retry limit is terminal");
    policy.picturePublished();
    require(policy.failed(now + 3s) && policy.retry() == now + 3250ms,
            "A healthy published picture resets the next failure's budget");
}

void testBusyWorkerIsKept()
{
    using hdMoonray::ArrasRecoveryPolicy;
    ArrasRecoveryPolicy policy;
    const auto now = ArrasRecoveryPolicy::Clock::time_point{};
    policy.reset({2, 20s, 8s, 250ms, 5s, 60s});
    policy.submitted(now);
    require(!policy.keepWaiting(now + 20s, std::nullopt), "Unknown activity keeps the plain timeout");

    require(policy.keepWaiting(now + 20s, 100.0) && policy.watchdog() == now + 25s,
            "An expired deadline first watches the worker");
    require(policy.keepWaiting(now + 25s, 104.0) && policy.watchdog() == now + 45s,
            "A busy worker gets another preparation allowance");
    require(policy.keepWaiting(now + 45s, 120.0), "The next deadline watches again");
    require(!policy.keepWaiting(now + 50s, 120.1), "An idle worker is given up");

    policy.submitted(now);
    require(policy.keepWaiting(now + 20s, 100.0), "Watching starts");
    policy.progress(now + 22s, 0.5f, -1.0f, false);
    require(policy.watchdog() == now + 42s, "Progress ends the watch and restores the full allowance");
    require(policy.keepWaiting(now + 42s, 100.0) && policy.watchdog() == now + 47s,
            "The earlier sample is not reused after progress");

    policy.submitted(now);
    require(policy.keepWaiting(now + 58s, 100.0), "Watching starts late");
    require(!policy.keepWaiting(now + 63s, 104.0), "A busy worker without progress is given up at the limit");
}

void testAutomaticRecovery()
{
    std::thread retired;
    std::atomic<int> starts{0};
    std::atomic<bool> inSession{false};
    std::promise<void> reaping;
    std::promise<void> release;
    auto releaseReap = release.get_future();
    {
        ArrasLocalLifecycle owner(
            [&] {
                if (inSession.exchange(false) && starts == 1) {
                    reaping.set_value();
                    require(releaseReap.wait_for(2s) == std::future_status::ready, "Retirement barrier timed out");
                }
            },
            [](bool) {},
            [&](std::thread thread) { retired = std::move(thread); });
        owner.requestStart([&](auto generation) {
            require(!inSession.exchange(true), "Recovery starts only after the old stop");
            ++starts;
            return std::to_string(generation);
        }, false, {2, 0ms, 0ms, 0ms});
        await([&] { return owner.status().phase == Phase::Ready; }, "Initial worker ready");
        auto generation = owner.status().generation;
        require(owner.enqueue(generation, [] {}, true, 1) && !owner.sceneNeeded(),
                "Initial scene was accepted");
        owner.observedProgress(generation, 1, 1.0f, 1.0f, true, true);
        owner.picturePublished(generation);
        owner.postFailure(generation, "worker was reaped");
        require(reaping.get_future().wait_for(2s) == std::future_status::ready, "Owner is reaping");
        require(owner.sceneNeeded() && owner.status().phase == Phase::Recovering && starts == 1,
                "Converged client sees recovery while the old SDK retires");
        release.set_value();
        await([&] { return owner.status().phase == Phase::Ready && starts == 2; },
              "Owner reconnects without a host edit");
        const auto replacement = owner.status().generation;
        require(replacement != generation && owner.sceneNeeded(), "Replacement requires the full scene");
        require(!owner.enqueue(generation, [] {}, true, 2), "Retired generation cannot accept scene");
        require(owner.enqueue(replacement, [] {}, true, 2) && !owner.sceneNeeded(),
                "Full replacement scene clears the host wake-up flag");
    }
    retired.join();
}

} // namespace

int main()
{
    std::thread retired;
    const auto caller = std::this_thread::get_id();

    std::thread::id worker;
    std::atomic<int> starts{0};
    std::atomic<int> stops{0};
    std::atomic<bool> inSession{false};
    std::atomic<bool> paused{false};
    std::promise<void> startup;
    std::promise<void> allowStart;
    auto allowStartSignal = allowStart.get_future();
    std::promise<void> send;
    std::promise<void> allowSend;
    auto allowSendSignal = allowSend.get_future();
    std::promise<void> closing;
    std::promise<void> allowClose;
    auto allowCloseSignal = allowClose.get_future();
    {
        ArrasLocalLifecycle owner(
            [&] {
                if (!inSession.exchange(false)) return;
                require(worker == std::this_thread::get_id(), "Retirement stays on the transport owner");
                if (++stops == 3) {
                    closing.set_value();
                    require(allowCloseSignal.wait_for(2s) == std::future_status::ready, "Retirement fence timed out");
                }
            },
            [&](bool value) {
                require(worker == std::this_thread::get_id(), "Pause stays on the transport owner");
                paused = value;
            },
            [&](std::thread thread) { retired = std::move(thread); });
        auto start = [&](ArrasLocalLifecycle::Generation generation) {
            require(!inSession.exchange(true), "Old SDK is retired before starting the next one");
            worker = std::this_thread::get_id();
            require(worker != caller, "Startup runs off the caller thread");
            if (++starts == 1) {
                startup.set_value();
                require(allowStartSignal.wait_for(2s) == std::future_status::ready, "Startup fence timed out");
            }
            return std::to_string(generation);
        };

        owner.requestStart(start, false);
        require(startup.get_future().wait_for(2s) == std::future_status::ready, "Async startup entered");
        const auto first = owner.status().generation;
        require(owner.status().phase == Phase::Starting, "Startup does not block the caller");
        require(!owner.enqueue(first, [] {}, true), "Do not send before the SDK is ready");
        allowStart.set_value();
        await([&] { return owner.status().phase == Phase::Ready; }, "Initial session ready");

        require(owner.enqueue(first, [&] {
            require(worker == std::this_thread::get_id() && inSession, "SDK send stays on its owner");
            send.set_value();
            require(allowSendSignal.wait_for(2s) == std::future_status::ready, "Send fence timed out");
        }, true), "Accept the scene into the generation mailbox");
        require(send.get_future().wait_for(2s) == std::future_status::ready, "Owner is processing the update");
        require(owner.status().phase == Phase::Updating, "Accepted scene enters Updating");
        require(owner.enqueue(first, [] { require(false, "Restart discards obsolete queued sends"); }),
                "First-generation credit accepted");
        owner.requestStart(start, false);
        const auto second = owner.status().generation;
        require(second != first && owner.status().phase == Phase::Restarting, "Restart is asynchronous");
        require(!owner.enqueue(first, [] {}, true), "Reject stale generation");
        allowSend.set_value();
        await([&] { return owner.status().phase == Phase::Ready && starts == 2; }, "Replacement ready");
        require(stops == 1, "Replacement reaped the first session");
        owner.postFailure(first, "old failure");
        require(owner.status().phase == Phase::Ready, "Late callback cannot fail the replacement");

        owner.setPaused(true);
        await([&] { return paused.load(); }, "Pause ran on owner");
        require(owner.status().phase == Phase::Paused && !owner.enqueue(second, [] {}, true),
                "Paused scene admission is closed");
        owner.setPaused(false);
        await([&] { return owner.status().phase == Phase::Ready && !paused; }, "Resume opens admission");
        require(owner.enqueue(second, [] {}, true), "Resumed scene accepted");
        owner.picturePublished(second);
        require(owner.status().phase == Phase::Ready, "Picture returns state to Ready");

        owner.postFailure(second, "worker exited");
        require(owner.status().phase == Phase::Failed && owner.status().error == "worker exited",
                "Callback posts failure without taking over SDK");
        await([&] { return stops == 2; }, "Owner retires failed SDK");
        owner.requestStart(start, false);
        await([&] { return owner.status().phase == Phase::Ready && starts == 3; }, "Manual recovery ready");
    }
    require(closing.get_future().wait_for(2s) == std::future_status::ready && retired.joinable(),
            "Delegate release hands asynchronous child retirement to the reaper");
    allowClose.set_value();
    retired.join();
    testWatchdogAndBackoff();
    testBusyWorkerIsKept();
    testAutomaticRecovery();
}
