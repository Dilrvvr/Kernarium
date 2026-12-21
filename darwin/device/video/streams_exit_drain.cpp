// SPDX-License-Identifier: GPL-2.0-or-later

#include "streams_exit_drain.hpp"

#include <algorithm>
#include <cstdio>
#include <utility>

namespace uml::video {

StreamsExitDrain::StreamsExitDrain(std::shared_ptr<uml::gpu::RequestGate> gate)
    : gate_(std::move(gate)), registration_(close_streams, this) {}

void StreamsExitDrain::bindServiceThread() noexcept {
    serviceThread_.store(uml::device::exit_drain_thread_token(), std::memory_order_release);
}

void StreamsExitDrain::close_streams(
    void* context, uml::device::ExitDrainRegistration::Clock::time_point deadline) noexcept {
    auto& self = *static_cast<StreamsExitDrain*>(context);
    const auto caller = uml::device::exit_drain_caller();
    if (caller != 0 && caller == self.serviceThread_.load(std::memory_order_acquire)) {
        std::fputs("Video: the exit began on a video service's own thread; its streams are "
                   "not waited for\n",
            stderr);
        return;
    }
    const auto now = uml::device::ExitDrainRegistration::Clock::now();
    const auto left = deadline > now ? std::chrono::ceil<std::chrono::milliseconds>(deadline - now)
                                     : std::chrono::milliseconds::zero();
    if (!self.gate_->hold(std::min(left, streams_exit_bound))) {
        std::fputs("Video: a video service's streams were still open when the exit stopped "
                   "waiting for them\n",
            stderr);
    }
}

} // namespace uml::video
