// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "exit_drain.hpp"
#include "request_gate.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>

namespace uml::video {

/*
 * The streams a guest has open on the host's video hardware end before the
 * process does.
 *
 * A guest that records or plays video holds hardware encoder and decoder
 * sessions, each with the surfaces it works in; a process that ends with them
 * open leaves the host's kernel to close them, and finishes its exit only when
 * they are. A clean stop closes them (the device's reset, at the service's
 * teardown). The ends that unwind nothing, through the exit drain, close the
 * service's request gate instead: the service's own thread then runs the
 * device's notice of the closing, which ends every stream (`holdBegun()` of
 * the two video devices), and nothing of the guest's reaches the hardware
 * afterwards.
 */

/* How long an exit waits for one service's streams to close, at most, and
 * never more than the callback's share of the drain's time. */
inline constexpr std::chrono::milliseconds streams_exit_bound{1000};

/* While it lives, the exit drain closes `gate` and waits for the service to
 * end its streams. The gate is the one the service was given. */
class StreamsExitDrain final {
public:
    /* Throws std::length_error when the drain has no free slot. */
    explicit StreamsExitDrain(std::shared_ptr<uml::gpu::RequestGate> gate);

    /* Called on the service's thread, where the device is made: an exit that
     * began on that thread (a fault in the device) stands in its handler, and
     * the thread runs nothing more, so the streams are not waited for. */
    void bindServiceThread() noexcept;

private:
    static void close_streams(
        void* context, uml::device::ExitDrainRegistration::Clock::time_point deadline) noexcept;

    std::shared_ptr<uml::gpu::RequestGate> gate_;
    std::atomic<std::uintptr_t> serviceThread_{};
    /* Last, so that it is gone before what its callback reads. */
    uml::device::ExitDrainRegistration registration_;
};

} // namespace uml::video
