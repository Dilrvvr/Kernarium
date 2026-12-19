// SPDX-License-Identifier: GPL-2.0-or-later

#include "gpu_test_support.hpp"
#include "in_process_service_testing.hpp"

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <pthread.h>
#include <span>
#include <stdexcept>
#include <utility>
#include <vector>

namespace uml::gpu::testing {
namespace {

std::atomic<StartupFailure> startupFailure {};
std::atomic<std::uintptr_t> serviceThread {};
std::atomic<unsigned> blockedSignals {};
std::atomic<bool> wantsNotice {};
std::atomic<unsigned> notices {};
std::atomic<unsigned> exitStops {};
std::atomic<long long> exitStopBudgetMilliseconds {-1};
std::atomic<unsigned> noticesAtExitStop {};
std::atomic<int> exitStopResult {};

class TransportTestDevice final : public FixtureDevice {
public:
    TransportTestDevice() : FixtureDevice("transport-test", 2) {}

    [[nodiscard]] bool wantsHoldNotice() const noexcept override
    {
        return wantsNotice.load(std::memory_order_acquire);
    }

    [[nodiscard]] bool holdBegun(
        std::chrono::steady_clock::time_point) noexcept override
    {
        notices.fetch_add(1, std::memory_order_acq_rel);
        return true;
    }

    [[nodiscard]] uml::virtio::VhostUserQueueResult processQueue(
        std::uint32_t,
        std::uint64_t,
        std::span<const std::uint8_t>,
        std::size_t responseCapacity) override
    {
        std::vector<std::uint8_t> response;
        if (responseCapacity != 0)
            response.push_back(0);
        return {
            .action = uml::virtio::VhostUserQueueAction::complete,
            .response = std::move(response),
        };
    }
};

} // namespace

void failNextStartup(const StartupFailure failure) noexcept
{
    startupFailure.store(failure, std::memory_order_release);
}

void startupCheckpoint(const StartupFailure failure)
{
    auto expected = failure;
    if (startupFailure.compare_exchange_strong(
            expected,
            StartupFailure::none,
            std::memory_order_acq_rel,
            std::memory_order_acquire)) {
        throw std::runtime_error("forced in-process GPU startup failure");
    }
}

std::uintptr_t transportTestServiceThread() noexcept
{
    return serviceThread.load(std::memory_order_acquire);
}

unsigned transportTestServiceBlockedSignals() noexcept
{
    return blockedSignals.load(std::memory_order_acquire);
}

void transportTestWantsHoldNotice(const bool wanted) noexcept
{
    wantsNotice.store(wanted, std::memory_order_release);
}

unsigned transportTestHoldNotices() noexcept
{
    return notices.load(std::memory_order_acquire);
}

int transportTestExitStop(const std::chrono::milliseconds budget) noexcept
{
    noticesAtExitStop.store(
        notices.load(std::memory_order_acquire), std::memory_order_release);
    exitStopBudgetMilliseconds.store(
        budget.count(), std::memory_order_release);
    exitStops.fetch_add(1, std::memory_order_acq_rel);
    return exitStopResult.load(std::memory_order_acquire);
}

void transportTestExitStopResult(const int result) noexcept
{
    exitStopResult.store(result, std::memory_order_release);
}

unsigned transportTestExitStops() noexcept
{
    return exitStops.load(std::memory_order_acquire);
}

std::chrono::milliseconds transportTestExitStopBudget() noexcept
{
    return std::chrono::milliseconds {
        exitStopBudgetMilliseconds.load(std::memory_order_acquire)};
}

unsigned transportTestNoticesAtExitStop() noexcept
{
    return noticesAtExitStop.load(std::memory_order_acquire);
}

std::unique_ptr<VhostUserServer> makeTransportTestServer()
{
    sigset_t blocked;
    (void)::pthread_sigmask(SIG_BLOCK, nullptr, &blocked);
    unsigned count = 0;
    for (const int number : {SIGALRM, SIGHUP, SIGINT, SIGQUIT, SIGTERM})
        count += sigismember(&blocked, number) == 1 ? 1U : 0U;
    blockedSignals.store(count, std::memory_order_release);
    serviceThread.store(
        reinterpret_cast<std::uintptr_t>(::pthread_self()),
        std::memory_order_release);
    return std::make_unique<VhostUserServer>(
        std::make_unique<TransportTestDevice>());
}

} // namespace uml::gpu::testing
