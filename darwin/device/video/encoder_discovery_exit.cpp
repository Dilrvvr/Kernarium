// SPDX-License-Identifier: GPL-2.0-or-later

#include "encoder_discovery_exit.hpp"

#include "video_encoder.hpp"

#include <algorithm>
#include <cstdio>

namespace uml::video {

namespace {

void settle_for_exit(
    void*, uml::device::ExitDrainRegistration::Clock::time_point deadline) noexcept {
    // The exit began on the discovery's own thread (a fault in a session call): that thread
    // stands in its handler and ends nothing, so waiting for it is waiting for the bound. It is
    // told to stop, at its next step, and not waited for.
    const auto caller = uml::device::exit_drain_caller();
    if (caller != 0 && caller == uml::platform::videoEncodeDiscoveryThread()) {
        (void)uml::platform::settleVideoEncodeDiscovery(std::chrono::milliseconds::zero());
        std::fputs("Video encoder discovery: the exit began on its own thread; it is not "
                   "waited for\n", stderr);
        return;
    }
    const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
        deadline - uml::device::ExitDrainRegistration::Clock::now());
    (void)settle_encoder_discovery(
        std::clamp(left, std::chrono::milliseconds::zero(), encoder_discovery_settle_bound));
}

} // namespace

bool settle_encoder_discovery(std::chrono::milliseconds bound) noexcept {
    if (uml::platform::settleVideoEncodeDiscovery(bound))
        return true;
    std::fprintf(stderr,
        "Video encoder discovery: still running %lld ms after it was asked to "
        "stop; the process ends with it\n",
        static_cast<long long>(bound.count()));
    return false;
}

EncoderDiscoveryExitDrain::EncoderDiscoveryExitDrain() : registration_(settle_for_exit, nullptr) {}

} // namespace uml::video
