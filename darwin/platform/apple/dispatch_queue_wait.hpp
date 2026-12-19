// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <dispatch/dispatch.h>

#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>

namespace uml::platform::apple {

/*
 * Waits until a serial queue has run everything queued before this call, or
 * `limit` has passed; whether it has. dispatch_sync(queue, ^{}) waits as long
 * as the queue's work takes, which for a call into a hardware driver is as
 * long as the driver takes: a caller that ends a process waits for a bound
 * instead. What the queue's own work holds is the work's, so a caller that
 * gives up may let go of whatever that work does not touch.
 *
 * The marker the queue runs owns its state, so a caller that gave up leaves
 * nothing behind that the marker would find freed.
 */
[[nodiscard]] inline bool wait_for_queue(
    dispatch_queue_t queue, std::chrono::milliseconds limit) noexcept
{
    struct Reached {
        std::mutex mutex;
        std::condition_variable changed;
        bool reached = false;
    };
    try {
        const auto state = std::make_shared<Reached>();
        dispatch_async(queue, ^{
            {
                std::lock_guard lock(state->mutex);
                state->reached = true;
            }
            state->changed.notify_all();
        });
        std::unique_lock lock(state->mutex);
        return state->changed.wait_for(
            lock, limit, [&state] { return state->reached; });
    } catch (...) {
        return false;
    }
}

} // namespace uml::platform::apple
