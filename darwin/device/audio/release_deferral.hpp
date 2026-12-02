// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "audio_background.hpp"

#include <chrono>
#include <utility>

namespace uml::audio {

/* The end of the guest's stream, as the Apple output performs it. A guest that
 * recovers from an underrun stops, releases, prepares and starts its stream
 * within about ten milliseconds, and the same release is Android's output
 * standby when no start follows. The output cannot tell the two apart when the
 * release arrives, so it ends the stream the way a standby does only once no
 * start has come within `bound`: until then the engine keeps running and the
 * session stays claimed, and a start inside the bound finds both as the
 * stream left them, which a pause of the engine and a round trip of the
 * session (deactivating and activating it takes about 60 ms on a phone, and
 * iOS reconfigures the route around it) would have cost it.
 *
 * What the stream's release owes at once stays at once, and the caller says so
 * (`endNow`): the host's pause or hold, an interruption or a session that is no
 * longer the output's, an output that did not run, a mute or a wait for the
 * route. The first release's time is the only one: a prepare or a further
 * release of a stream that was never started again does not move it, so that a
 * guest that keeps preparing cannot keep the engine and the session for good.
 * Everything is for the device's thread, which owns the output; the time is the
 * caller's, so that a test advances it by hand. */
class ReleaseDeferral final {
public:
    using Clock = std::chrono::steady_clock;

    /* How long a release waits for the stream to start again: a recovery's
     * start comes in about ten milliseconds, and the route change iOS makes
     * at a Picture in Picture edge can hold it up for a few hundred, while a
     * standby gives the engine and the session back only this much later. */
    static constexpr auto bound = std::chrono::milliseconds(400);

    /* What the output knows when a stream is released. */
    struct Inputs final {
        // The mode the output acts on (paused while the host holds the guest).
        BackgroundMode effective {BackgroundMode::front};
        // The output holds the session, and the system has not taken or
        // deactivated it since.
        bool claimGood {};
        // The output could not run the stream.
        bool faulted {};
        // The system has the session, and no end has come yet (iOS).
        bool interrupted {};
        // The stream plays muted, for an interruption or a missing route.
        bool muted {};
        // The output waits for a route or a session it was refused.
        bool waitingForOutput {};
        // A thread is taking the session and the engine back.
        bool resuming {};
    };

    /* Whether the end of the stream cannot wait for a start that may follow:
     * the host paused or holds the output; the session is not the output's to
     * keep (never claimed, or the system took it, an interruption among
     * them); or the output was not running the stream (it failed, plays muted
     * or waits for a route or a session), so that nothing is left to keep. */
    [[nodiscard]] static constexpr bool mustEndAtOnce(
        const Inputs& in) noexcept
    {
        return in.effective == BackgroundMode::paused || !in.claimGood ||
            in.faulted || in.interrupted || in.muted || in.waitingForOutput ||
            in.resuming;
    }

    /* The same at the release itself, which also asks whether the engine ran
     * the stream with a route to play on: a start that found none and was
     * stopped has an engine and nothing else to keep. Asked at the release
     * only: a route change that comes while a release waits stops the engine,
     * and the start that follows brings it back. */
    [[nodiscard]] static constexpr bool mustEndAtRelease(
        const Inputs& in, bool engineRan) noexcept
    {
        return !engineRan || mustEndAtOnce(in);
    }

    /* What ending the stream does, in this order. */
    class Effects {
    public:
        virtual ~Effects() = default;
        virtual void pauseEngine() noexcept = 0;
        /* The session goes back, unless the mode keeps it (`Claim::endStream`). */
        virtual void giveSessionBack() noexcept = 0;
    };

    /* The guest released its stream at `now`, and its periods are back. The
     * stream ends at once when `endNow`, and after `bound` otherwise. A
     * release that is still waiting stands as it was: the stream it was
     * released from was never started again, so this is a look. */
    void released(Clock::time_point now, bool endNow, Effects& effects) noexcept
    {
        if (pending_) {
            look(now, endNow, effects);
            return;
        }
        if (endNow) {
            end(effects);
            return;
        }
        pending_ = true;
        deadline_ = now + bound;
    }

    /* The guest prepares its stream again: the release that is waiting keeps
     * its own time (a prepared stream that is never started ends like any
     * other, and a start after that asks for the session again), or ends at
     * once when `endNow`. */
    void prepared(Clock::time_point now, bool endNow, Effects& effects) noexcept
    {
        look(now, endNow, effects);
    }

    /* Whether the stream counts as live for the session's plan: it is prepared
     * or runs, or its release is waiting, so that a change of mode that comes
     * meanwhile does not give back a session that this release is about to
     * hand to the start that follows, or to the end that pauses the engine
     * first. */
    [[nodiscard]] bool live(bool prepared, bool running) const noexcept
    {
        return prepared || running || pending_;
    }

    /* The guest starts its stream: a release that was waiting is over, and the
     * result says the engine and the claim are still the stream's, to start on
     * as they stand. */
    [[nodiscard]] bool started() noexcept
    {
        return std::exchange(pending_, false);
    }

    /* A look at the output, on any wake of the device's thread: the release
     * that waited is performed when its time has come, or when `endNow`. */
    void look(Clock::time_point now, bool endNow, Effects& effects) noexcept
    {
        if (!pending_ || (!endNow && now < deadline_))
            return;
        pending_ = false;
        end(effects);
    }

    /* The output was torn down, reconfigured or failed: what it did then
     * ended the stream, and nothing is left to perform. */
    void forget() noexcept { pending_ = false; }

    [[nodiscard]] bool pending() const noexcept { return pending_; }

    /* When a waiting release is due; meaningful only while `pending()`. */
    [[nodiscard]] Clock::time_point deadline() const noexcept
    {
        return deadline_;
    }

private:
    static void end(Effects& effects) noexcept
    {
        effects.pauseEngine();
        effects.giveSessionBack();
    }

    bool pending_ {};
    Clock::time_point deadline_ {};
};

} // namespace uml::audio
