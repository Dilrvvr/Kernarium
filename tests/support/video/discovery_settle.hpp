// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "apple/video_encoder_internal.hpp"
#include "video_encoder.hpp"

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
 * opened, and the system takes long to close those of a process that is gone. The guard stops the
 * discovery, which ends at its next step with every session it opened closed, and waits for it
 * within the bound (`settleDiscovery()` only waits, for a test that needs the answer). A test declares this
 * in `main()` after it takes the hardware lock, so that the wait ends before the lock is given
 * back, and every end of the test is a return to `main()`: an exit() from deeper down runs no
 * destructor of `main()`, so it skips this wait. A discovery that has not ended within the bound
 * is a failure: the process ends at once with the reason, since no session can be cancelled from
 * outside. */
class DiscoverySettledAtExit {
public:
    // `service`: a scripted service to wait for, or null for the one of the process. `failed`
    // is what runs when the bound passes, by default the end of the process.
    explicit DiscoverySettledAtExit(std::chrono::seconds bound = std::chrono::seconds(120),
        platform::apple_encoder::DiscoveryService* service = nullptr,
        void (*failed)() = endOfProcess)
        : bound_(bound), service_(service), failed_(failed) {}
    DiscoverySettledAtExit(const DiscoverySettledAtExit&) = delete;
    DiscoverySettledAtExit& operator=(const DiscoverySettledAtExit&) = delete;
    ~DiscoverySettledAtExit() {
        // The end of a run, as the product ends one: the discovery stops at its next step and
        // starts no session after it, and the process service is created by none.
        const bool settled = service_ ? service_->stop(bound_)
                                      : platform::settleVideoEncodeDiscovery(bound_);
        if (settled)
            return;
        std::fprintf(stderr,
            "the encoder discovery was still running %lld s after the test ended\n",
            static_cast<long long>(bound_.count()));
        std::fflush(stderr);
        failed_();
    }

private:
    static void endOfProcess() {
        std::_Exit(1);
    }

    std::chrono::seconds bound_;
    platform::apple_encoder::DiscoveryService* service_;
    void (*failed_)();
};

} // namespace uml::testing
