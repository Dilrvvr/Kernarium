// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "period_clock.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <optional>
#include <vector>

namespace uml::audio {

/* The device's account of the media cushion of one playback stream: sound the
 * guest has handed over and been told is played, which the host still holds
 * and plays later (the host's "cushion"), so that a stall of the guest that is
 * shorter than the cushion costs no sound.
 *
 * Every period the guest gives is *outstanding* until the device completes it.
 * Normally a period completes when the output consumes it. While the cushion
 * is on, the device completes the oldest outstanding period early, as soon as
 * a newer one has arrived and the cushion is below its target, so that the
 * guest refills as fast as it can; a completed period the output has not
 * consumed yet is *ahead* (it is the cushion). The oldest period still
 * outstanding is never completed (the hold-back): the guest's ring never runs
 * empty while it is stalled, so it never underruns and its stream is never
 * restarted.
 *
 * The delay the guest adds to its position is always the periods that are
 * ahead (`ahead()`) plus the output's own latency, with every completion:
 * the frames the guest has been told are played, less the frames the output
 * has consumed, are exactly the periods ahead. After a host-held pause on
 * Android's deep output, AudioTrack.getTimestamp reads up to the cushion
 * depth ahead of the audible playback until the heard sound catches up; the
 * audible output and the playback head stay accurate. The class decides and counts;
 * it holds no sound, calls no sink and reads no clock but the one it is
 * given.
 *
 * The cushion ends in front: with the cushion off while periods are still
 * ahead, the device completes one early period for every two the output
 * consumes (`drainPerConsumed`), so that the guest runs slower than real time
 * until the cushion is gone, without a jump. With none ahead and the cushion
 * off the class does nothing: the device completes each period as the output
 * consumes it, as it always did.
 *
 * Used on the device's thread only. */
class MediaCushion final {
public:
    /* A stream whose period is at least this many frames is a media stream:
     * the image's deep output has 2048-frame periods, its low-latency output
     * 240. */
    static constexpr std::uint32_t mediaPeriodFrames = 1024;
    /* The last outstanding period waits for the next arrival, at most this
     * long, so that a guest that waits for its last period (a drain) is not
     * left waiting. */
    static constexpr std::chrono::seconds holdBackBound {5};
    /* Sound the host holds for the person's pause is kept after the guest's
     * stream has ended, for the Play, at most this long (the memory is the
     * cushion's, already charged; the bound keeps a pause that is never
     * answered from holding the output for ever). */
    static constexpr std::chrono::minutes heldReleaseBound {10};
    /* While the cushion drains, one period completes early for this many the
     * output consumes: the guest runs at half of real time, and the cushion
     * shrinks at half of real time. */
    static constexpr unsigned drainPerConsumed = 2;

    /* A completion the device owes the guest: `aheadAfter` is the periods
     * ahead once it is made, whose frames and the output's latency the
     * completion reports. */
    struct Completion final {
        std::uint64_t requestId {};
        std::size_t aheadAfter {};
    };

    /* What the output's consumption of a period means for the guest. */
    enum class Fate : std::uint8_t {
        // The guest was told already: nothing is owed.
        early,
        // The period completes now (also one the ledger does not know, which
        // the device accepted before the cushion was counted).
        complete,
        // The last outstanding period: it stays outstanding.
        held,
    };

    /* The cushion's wanted depth in periods, 0 for none; whether the host
     * allows it (the media mode in force, no hold of the guest). The cushion
     * builds only while it is on and its depth is not 0. */
    void configure(std::size_t targetPeriods, bool allowed) noexcept
    {
        target_ = targetPeriods;
        const bool on = allowed && targetPeriods != 0;
        if (on != on_)
            credit_ = 0;
        on_ = on;
    }

    [[nodiscard]] bool on() const noexcept { return on_; }
    [[nodiscard]] std::size_t target() const noexcept { return target_; }

    /* Whether the class has anything to do: the cushion is on, or periods are
     * ahead to drain, or a period is held back. */
    [[nodiscard]] bool active() const noexcept
    {
        return on_ || !early_.empty() || heldBack_;
    }

    /* Periods the guest was told are played that the output has not consumed:
     * the cushion. */
    [[nodiscard]] std::size_t ahead() const noexcept { return early_.size(); }
    [[nodiscard]] std::size_t outstanding() const noexcept
    {
        return outstanding_.size();
    }
    [[nodiscard]] bool heldBack() const noexcept { return heldBack_; }

    /* The guest gave a period. */
    void arrived(std::uint64_t requestId)
    {
        outstanding_.push_back(requestId);
    }

    /* Nothing is outstanding or ahead. */
    [[nodiscard]] bool empty() const noexcept
    {
        return outstanding_.empty() && early_.empty();
    }

    /* Whether the period was completed early and not consumed yet. */
    [[nodiscard]] bool isAhead(std::uint64_t requestId) const noexcept
    {
        return std::find(early_.begin(), early_.end(), requestId) !=
            early_.end();
    }

    /* The periods that are ahead, oldest first. */
    [[nodiscard]] const std::deque<std::uint64_t>& aheadIds() const noexcept
    {
        return early_;
    }

    /* Whether a request is one the class counts as outstanding. */
    [[nodiscard]] bool knows(std::uint64_t requestId) const noexcept
    {
        return std::find(outstanding_.begin(), outstanding_.end(), requestId) !=
                outstanding_.end() ||
            std::find(early_.begin(), early_.end(), requestId) != early_.end();
    }

    /* The output consumed a period (played, or paced to its time). A stream
     * that is not running (the guest stopped it) holds nothing back: the
     * guest waits for no further period. */
    [[nodiscard]] Fate consumed(
        std::uint64_t requestId, ClockTime now, bool running = true)
    {
        if (const auto found =
                std::find(early_.begin(), early_.end(), requestId);
            found != early_.end()) {
            early_.erase(found);
            // Draining: one early completion for every few consumed.
            if (!on_ && credit_ < 4 * drainPerConsumed)
                ++credit_;
            return Fate::early;
        }
        const auto found =
            std::find(outstanding_.begin(), outstanding_.end(), requestId);
        if (found == outstanding_.end())
            return Fate::complete;
        if (running && holdBack() && outstanding_.size() == 1) {
            // The last outstanding period: kept. Remembered as consumed, so
            // that its completion later puts nothing ahead.
            if (!heldBack_) {
                heldBack_ = true;
                heldSince_ = now;
            }
            return Fate::held;
        }
        outstanding_.erase(found);
        if (outstanding_.empty())
            heldBack_ = false;
        return Fate::complete;
    }

    /* The period completes now by its own consumption without the class
     * counting it as consumed first (the device sends it): it is no longer
     * outstanding. */
    void dropOutstanding(std::uint64_t requestId) noexcept
    {
        const auto found =
            std::find(outstanding_.begin(), outstanding_.end(), requestId);
        if (found == outstanding_.end())
            return;
        outstanding_.erase(found);
        if (outstanding_.empty())
            heldBack_ = false;
    }

    /* The completions the cushion owes now, oldest first. `running` is false
     * for a stream that is not started: nothing completes early then.
     * `now` ends the hold-back of a period that waited its bound. */
    void settle(bool running, ClockTime now, std::vector<Completion>& out)
    {
        if (!running)
            return;
        // A period held back for its bound, or after the cushion ended.
        if (heldBack_ && !outstanding_.empty() &&
            (!holdBack() || outstanding_.size() >= 2 ||
                now >= heldSince_ + holdBackBound)) {
            complete(out, true);
        }
        if (on_) {
            while (outstanding_.size() >= 2 && early_.size() < target_)
                complete(out, false);
        } else if (!early_.empty()) {
            while (credit_ >= drainPerConsumed && outstanding_.size() >= 2) {
                credit_ -= drainPerConsumed;
                complete(out, false);
            }
        }
    }

    /* When the held-back period's bound ends, if one is held. */
    [[nodiscard]] std::optional<ClockTime> deadline() const noexcept
    {
        if (!heldBack_ || outstanding_.empty())
            return std::nullopt;
        return heldSince_ + holdBackBound;
    }

    /* The guest's stream stopped: the period that was held back is completed
     * (the guest waits for it); the others stay outstanding. */
    void releaseHeld(std::vector<Completion>& out)
    {
        if (heldBack_ && !outstanding_.empty())
            complete(out, true);
    }

    /* The guest released the stream: every outstanding period is completed at
     * once, as the Virtio sound specification requires. What the output has
     * not consumed stays ahead. */
    void releaseAll(std::vector<Completion>& out)
    {
        if (heldBack_ && !outstanding_.empty())
            complete(out, true);
        while (!outstanding_.empty())
            complete(out, false);
    }

    /* The cushion is dropped (a seek, a skip, a track change): nothing is
     * ahead any more. The outstanding periods are the guest's still. */
    void flush() noexcept
    {
        early_.clear();
        credit_ = 0;
    }

    /* Everything is forgotten (new parameters, a reset). */
    void clear() noexcept
    {
        outstanding_.clear();
        early_.clear();
        credit_ = 0;
        heldBack_ = false;
    }

private:
    // Whether the last outstanding period is held back: while the cushion is
    // on, and while it drains.
    [[nodiscard]] bool holdBack() const noexcept
    {
        return on_ || !early_.empty();
    }

    /* Completes the oldest outstanding period. A period the output consumed
     * already (the held-back one) puts nothing ahead. */
    void complete(std::vector<Completion>& out, bool consumedAlready)
    {
        const auto requestId = outstanding_.front();
        outstanding_.pop_front();
        const bool wasHeld = heldBack_ && consumedAlready;
        if (outstanding_.empty() || wasHeld)
            heldBack_ = false;
        if (!wasHeld)
            early_.push_back(requestId);
        out.push_back({requestId, early_.size()});
    }

    std::size_t target_ {};
    bool on_ {};
    // The oldest outstanding period was consumed and is kept, since it is the
    // last, since `heldSince_`.
    bool heldBack_ {};
    ClockTime heldSince_ {};
    unsigned credit_ {};
    std::deque<std::uint64_t> outstanding_;
    std::deque<std::uint64_t> early_;
};

} // namespace uml::audio
