// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <chrono>
#include <cstdint>
#include <memory>

namespace uml::gpu {

class VhostUserServer;

} // namespace uml::gpu

namespace uml::gpu::testing {

enum class StartupFailure {
    none,
    afterTransportSocketPair,
    afterInputSocketPair,
    workerEntry,
};

void failNextStartup(StartupFailure failure) noexcept;
void startupCheckpoint(StartupFailure failure);
[[nodiscard]] std::unique_ptr<VhostUserServer> makeTransportTestServer();

/* The thread the transport test server was made on, which is the service's
 * (pthread_self() as a number), and how many of the signals that end the
 * process or are the guest's timer (SIGALRM, SIGHUP, SIGINT, SIGQUIT, SIGTERM)
 * that thread blocked when it made it. */
[[nodiscard]] std::uintptr_t transportTestServiceThread() noexcept;
[[nodiscard]] unsigned transportTestServiceBlockedSignals() noexcept;
/* Whether the transport test device asks to be told when the request gate
 * closes, as the GPU's device does, and how many times it was told. */
void transportTestWantsHoldNotice(bool wanted) noexcept;
[[nodiscard]] unsigned transportTestHoldNotices() noexcept;

/* The service's stop of the Venus queues for an ending process, in place of
 * the renderer's driver call: records the budget it got and how many hold
 * notices the device had had by then (a stop made before the hold has had
 * none of the drain's), and answers with what `transportTestExitStopResult`
 * set (0, or ETIMEDOUT for work left). */
[[nodiscard]] int transportTestExitStop(
    std::chrono::milliseconds budget) noexcept;
void transportTestExitStopResult(int result) noexcept;
[[nodiscard]] unsigned transportTestExitStops() noexcept;
[[nodiscard]] std::chrono::milliseconds transportTestExitStopBudget() noexcept;
[[nodiscard]] unsigned transportTestNoticesAtExitStop() noexcept;

} // namespace uml::gpu::testing
