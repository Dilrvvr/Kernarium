// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "apple/video_encoder_internal.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>

#if !UML_VIDEO_ENCODER_TESTING
#error "discovery_settle.hpp needs the unit-test variant of the Apple video encoder"
#endif

namespace uml::testing {

/* Ends the process's capability discovery before the process does.
 *
 * A process that finds the capability cache measures the concurrent sessions afterwards, on a
 * thread of its own that nothing joins, so a test that returns meanwhile exits with sessions half
 * opened, and the system takes long to close those of a process that is gone. A test declares this
 * in `main()` after it takes the hardware lock, so that the wait ends before the lock is given
 * back. A discovery that has not ended within the bound is a failure: the process ends at once
 * with the reason, since no session can be cancelled from outside. */
class DiscoverySettledAtExit {
public:
    explicit DiscoverySettledAtExit(std::chrono::seconds bound = std::chrono::seconds(120))
        : bound_(bound) {}
    DiscoverySettledAtExit(const DiscoverySettledAtExit&) = delete;
    DiscoverySettledAtExit& operator=(const DiscoverySettledAtExit&) = delete;
    ~DiscoverySettledAtExit() {
        if (platform::apple_encoder::settleDiscovery(bound_))
            return;
        std::fprintf(stderr, "the encoder discovery was still running %lld s after the test ended\n",
                     static_cast<long long>(bound_.count()));
        std::fflush(stderr);
        std::_Exit(1);
    }

private:
    std::chrono::seconds bound_;
};

} // namespace uml::testing
