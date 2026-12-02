// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <atomic>
#include <cstdint>

namespace uml::audio {

/* When the host output ran out of the guest's sound while the guest played
 * (platform/audio_figures.hpp). The guest's periods are the output's
 * only queue: when the player has consumed every period it was given, it plays
 * silence from its next cycle on, until the next period reaches it. That is an
 * underrun if a period does reach it later than one cycle after the last was
 * consumed; a stream that simply ends (the guest stops it) hands in no more
 * periods and counts nothing, and one that falls behind by less than a cycle
 * is not heard.
 *
 * The thread that learns the player has run dry is the output's own
 * (AVFAudio's completion handler); it makes one atomic store and takes no lock.
 * The device's thread, which hands the periods in, counts. Times are
 * nanoseconds on one steady clock; 0 is not a time. */
class UnderrunWatch final {
public:
    /* A period was consumed by the output; `queued` periods remain with the
     * player. */
    void consumed(std::uint32_t queued, std::uint64_t nowNs) noexcept
    {
        if (queued == 0)
            dryAt_.store(nowNs, std::memory_order_relaxed);
    }

    /* The guest handed in a period while `queued` periods were with the
     * player (0: it had none). True when the player ran out of sound before
     * this period arrived: it had been dry for more than `cycleNs`. A period
     * that finds the player holding others ends no underrun, whatever was
     * noted before it. */
    [[nodiscard]] bool arrived(std::uint32_t queued, std::uint64_t nowNs,
        std::uint64_t cycleNs) noexcept
    {
        const auto dry = dryAt_.exchange(0, std::memory_order_relaxed);
        return queued == 0 && dry != 0 && nowNs > dry &&
            nowNs - dry > cycleNs;
    }

    /* Nothing is owed to an earlier run of the player: a stream began, stopped,
     * or its periods went elsewhere (a mute, a route change). */
    void forget() noexcept { dryAt_.store(0, std::memory_order_relaxed); }

private:
    std::atomic<std::uint64_t> dryAt_ {};
};

} // namespace uml::audio
