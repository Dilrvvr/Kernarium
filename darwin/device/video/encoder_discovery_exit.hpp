// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "exit_drain.hpp"

#include <chrono>

namespace uml::video {

/*
 * The video encoder's capability discovery ends before the process does.
 *
 * Discovery runs on a thread of its own that nothing joins, and after a cache
 * hit it opens up to sixteen hardware encoder sessions at once; a process that
 * ends meanwhile leaves them half opened, and the host's kernel finishes the
 * exit only when the hardware has closed them. Every end of the process
 * settles it first: the macOS launcher's clean stop (`settle_encoder_discovery`,
 * from its finish) and the ends that unwind nothing (the guest kernel's exit,
 * a termination signal, a fault), through the exit drain. A Kernarium run's own
 * end is no end of the process: it leaves the discovery running for the next
 * run, and the iOS app's termination reaches the drain
 * (`settle_for_termination`).
 */

/* How long an end waits for it. A healthy discovery ends within the trial
 * encode it is in (milliseconds to a second) and a retry's pause (at most half
 * a second); the bound is for a hardware encoder that does not answer. The
 * drain gives the callback no more than its share of its own bound, so a
 * discovery that hangs leaves the GPU's service time to settle. */
inline constexpr std::chrono::milliseconds encoder_discovery_settle_bound{2000};

/* Stops the discovery at its next step and waits at most `bound` for it. True
 * when none runs, or none was ever started; a line on stderr says when one
 * still ran. Starts nothing. */
bool settle_encoder_discovery(std::chrono::milliseconds bound) noexcept;

/* While it lives, the exit drain settles the discovery too, in its share of the
 * drain's time, up to `encoder_discovery_settle_bound`. It does not wait for
 * a discovery that the exit began on. */
class EncoderDiscoveryExitDrain final {
public:
    EncoderDiscoveryExitDrain();

private:
    uml::device::ExitDrainRegistration registration_;
};

} // namespace uml::video
