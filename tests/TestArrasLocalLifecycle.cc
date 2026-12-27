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
}
