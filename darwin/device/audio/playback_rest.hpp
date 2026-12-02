// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "audio_background.hpp"
#include "pcm_silence.hpp"
#include "playback_mute_clock.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

namespace uml::audio {

/* The output's rest: the engine pauses while the application says the media
 * session it keeps is paused and the guest writes only digital silence, so
 * that the system sees the output stop (a paused session has a Now Playing
 * card that says so). Only the engine rests, never the audio session. The
 * guest's periods keep completing on the rest clock at the rate the output
 * would have kept, on the schedule the output itself was keeping when the rest
 * began, and the guest's clock runs on. The rest ends at the first period that
 * is not silent or when the application says the session is no longer paused:
 * the clock then passes to the sink, which starts the output again off the
 * device's thread (a start takes as long as the guest's whole buffer, and
 * more) while the clock goes on completing periods, and hands the periods it
 * still holds to the player when the output runs.
 *
 * The rest is for the media mode and that signal alone (`armed`): a window's
 * silence in the media mode without the signal, a playing session's silent
 * passage, the front mode and the paused mode never rest, and for them the
 * sink does what it did before. The silence is counted from when the rest is
 * armed, for at least `silenceBound` and the whole buffer the guest has
 * queued, and for the output's own latency besides, so that a rest never cuts
 * a period that is audible; after a rest that ended it is `silenceAfterRestart`,
 * so that a session that clicks while paused does not wake the output again at
 * every click. Device thread only. */
class OutputRest final {
public:
    using Clock = MuteClock::Clock;

    // How long the guest must write only digital silence, at the least.
    static constexpr std::chrono::milliseconds silenceBound {150};
    // How long it must write only digital silence to rest again after a rest
    // ended.
    static constexpr std::chrono::milliseconds silenceAfterRestart {1000};

    /* What the sink does for the rest. */
    class Effects {
    public:
        /* Stops the player and pauses the engine, with the handlers of the
         * periods the player holds standing down: the periods the sink holds
         * are the rest clock's from here. */
        virtual void pause() = 0;
        /* The rest ends: the sink starts the output again without waiting for
         * it, and the periods it holds stay its own, completed on `clock`
         * (the rest clock, carried on) until the output runs, when they go to
         * the player, oldest first. */
        virtual void resume(const MuteClock& clock) = 0;
        /* How many periods the sink holds. */
        [[nodiscard]] virtual std::size_t held() const = 0;
        /* Completes the oldest period the sink holds as played. */
        virtual void complete() = 0;
        /* When the output last consumed a period: what the player held when
         * the rest began is consumed on from there. */
        [[nodiscard]] virtual Clock::time_point lastConsumed() const = 0;

    protected:
        ~Effects() = default;
    };

    /* What becomes of the period the guest gave. */
    enum class Verdict : std::uint8_t {
        // The sink plays it as it always did.
        play,
        // The sink holds it: the rest clock completes it.
        held,
        // The rest ended with it: the sink holds it with the others and the
        // output is starting again.
        resumed,
    };

    /* Whether the output may rest at all: the media mode and the
     * application's word that the media session is paused. A hold on the
     * guest reads as the paused mode, which plays nothing already. */
    [[nodiscard]] static constexpr bool armed(
        BackgroundMode effective, bool mediaPaused) noexcept
    {
        return effective == BackgroundMode::media && mediaPaused;
    }

    // The stream's own figures, from its parameters.
    void configure(std::uint32_t sampleRate, std::uint32_t periodFrames,
        std::size_t periodCount) noexcept
    {
        clock_ = MuteClock(sampleRate, periodFrames);
        periodFrames_ = periodFrames;
        const auto frames = [sampleRate](std::chrono::milliseconds time) {
            return static_cast<std::uint64_t>(sampleRate) *
                static_cast<std::uint64_t>(time.count()) / 1000U;
        };
        boundFrames_ = std::max<std::uint64_t>(frames(silenceBound),
            static_cast<std::uint64_t>(periodFrames) * periodCount);
        restartFrames_ = frames(silenceAfterRestart);
        period_ = sampleRate == 0
            ? Clock::duration::zero()
            : std::chrono::duration_cast<Clock::duration>(
                  std::chrono::nanoseconds(
                      static_cast<std::int64_t>(periodFrames) * 1'000'000'000 /
                      sampleRate));
        latencyFrames_ = 0;
        silentFrames_ = 0;
        resting_ = false;
        restarted_ = false;
    }

    /* The output's own latency in frames, as the sink last measured it: the
     * last audible period is heard that long after the player consumes it. */
    void latency(std::uint32_t frames) noexcept { latencyFrames_ = frames; }

    [[nodiscard]] bool resting() const noexcept { return resting_; }

    // When the next held period is due on the rest clock.
    [[nodiscard]] Clock::time_point deadline() const noexcept
    {
        return clock_.deadline();
    }

    /* The sink accepted a period, and holds it. `idle` says that it held no
     * other: the rest clock then starts a stretch of its own. `queued` is the
     * periods it held before: the rest waits for the silence to outlast them
     * all, which is more than the guest's buffer once the media cushion holds
     * sound the guest was told is played. */
    [[nodiscard]] Verdict arrived(bool armed, std::span<const std::uint8_t> pcm,
        bool idle, Clock::time_point now, Effects& effects,
        std::size_t queued = 0)
    {
        if (resting_) {
            // An idle sink builds up no credit: the period is due one period
            // duration from now, whether it is silent or ends the rest.
            if (idle)
                clock_.restart(now);
            if (armed && digitalSilence(pcm))
                return Verdict::held;
            end(now, effects);
            return Verdict::resumed;
        }
        if (!armed || !digitalSilence(pcm)) {
            silentFrames_ = 0;
            return Verdict::play;
        }
        silentFrames_ += periodFrames_;
        const auto bound = std::max({boundFrames_ + latencyFrames_,
            restarted_ ? restartFrames_ : 0U,
            (static_cast<std::uint64_t>(queued) + 1U) * periodFrames_ +
                latencyFrames_});
        if (silentFrames_ < bound)
            return Verdict::play;
        resting_ = true;
        restarted_ = false;
        // The player consumes the periods it holds on from where it was: the
        // clock keeps its schedule, not the one of this arrival.
        clock_.restart(idle ? now : consumedFrom(effects.lastConsumed(), now));
        effects.pause();
        return Verdict::held;
    }

    // A period came with the rest not armed: any silence counted is void.
    void disarmed() noexcept { silentFrames_ = 0; }

    /* A look at the levels outside a period: the output restarts when the
     * rest is no longer armed. */
    void look(bool armed, Clock::time_point now, Effects& effects)
    {
        if (armed)
            return;
        silentFrames_ = 0;
        if (resting_)
            end(now, effects);
    }

    // Completes the periods that are due on the rest clock, oldest first.
    void service(Clock::time_point now, Effects& effects)
    {
        if (resting_)
            drain(now, effects);
    }

    /* The stream ends, restarts by itself, or the guest is gone: no rest, and
     * the engine is not touched. Says whether a rest was in force, which is
     * what the sink reports (RestEnd). */
    bool forget() noexcept
    {
        const bool was = resting_;
        resting_ = false;
        silentFrames_ = 0;
        return was;
    }

private:
    // Completes the periods that are due, oldest first.
    void drain(Clock::time_point now, Effects& effects)
    {
        while (effects.held() > 0 && clock_.take(now))
            effects.complete();
    }

    // The periods that fell due before the restart complete on time, not
    // after it.
    void end(Clock::time_point now, Effects& effects)
    {
        drain(now, effects);
        resting_ = false;
        silentFrames_ = 0;
        restarted_ = true;
        effects.resume(clock_);
    }

    // The time the output consumed the period it consumed last, as far as a
    // period duration back: a player that holds periods completes the next
    // one a period duration after the last, so an older time is no schedule.
    [[nodiscard]] Clock::time_point consumedFrom(
        Clock::time_point last, Clock::time_point now) const noexcept
    {
        return std::clamp(last, now - period_, now);
    }

    MuteClock clock_;
    std::uint32_t periodFrames_ {};
    Clock::duration period_ {};
    std::uint64_t boundFrames_ {};
    std::uint64_t restartFrames_ {};
    std::uint64_t latencyFrames_ {};
    std::uint64_t silentFrames_ {};
    bool resting_ {};
    // A rest ended since the last one began (or since the stream's
    // parameters): the next waits for `silenceAfterRestart`.
    bool restarted_ {};
};

/* Why a rest in force ended without its own restart: the path that forgot
 * it. The sink says it once, whatever came before. */
enum class RestEnd : std::uint8_t {
    interruption,
    route,
    session,
    guestStop,
    guestStart,
    release,
    configure,
    silence,
    reset,
};

[[nodiscard]] constexpr const char* restEndCause(RestEnd cause) noexcept
{
    switch (cause) {
    case RestEnd::interruption:
        return "interruption";
    case RestEnd::route:
        return "route";
    case RestEnd::session:
        return "session";
    case RestEnd::guestStop:
        return "guest stop";
    case RestEnd::guestStart:
        return "guest start";
    case RestEnd::release:
        return "release";
    case RestEnd::configure:
        return "configure";
    case RestEnd::silence:
        return "silence";
    case RestEnd::reset:
        return "reset";
    }
    return "unknown";
}

/* The interruption lines' flap suppression: a mute that begins within
 * `interval` of the output's recovery from an interruption says nothing, so
 * that a session the system keeps taking back does not log every second. A
 * restart from the rest is not such a recovery and does not arm it. Device
 * thread only. */
class FlapGuard final {
public:
    using Clock = MuteClock::Clock;

    explicit FlapGuard(Clock::duration interval) noexcept
        : interval_(interval)
    {
    }

    // The output plays again at `now`, after an interruption or a route wait
    // (`fromRest` false) or after a rest.
    void resumed(Clock::time_point now, bool fromRest) noexcept
    {
        if (!fromRest)
            last_ = now;
    }

    // A mute that begins at `now` follows a recovery closely.
    [[nodiscard]] bool flapping(Clock::time_point now) const noexcept
    {
        return now - last_ <= interval_;
    }

private:
    Clock::duration interval_;
    Clock::time_point last_ {};
};

/* What the sink says of a restart from the rest: whether the output really
 * started and how long it took, from the end of the rest to the engine running
 * and to the first period the output consumed. It is for that restart alone: a
 * stop of the stream, a release or a pause retires it, so that a recovery that
 * follows (an interruption's) is not timed as the restart. Device thread only. */
class RestartWatch final {
public:
    using Clock = MuteClock::Clock;

    struct Report {
        std::chrono::milliseconds running;
        std::chrono::milliseconds consumed;
    };

    [[nodiscard]] bool active() const noexcept { return active_; }

    // The rest ended at `now`: the restart is under way.
    void begin(Clock::time_point now) noexcept
    {
        *this = {};
        active_ = true;
        began_ = now;
    }

    // The engine runs and the periods are the player's, at `now`.
    void started(Clock::time_point now) noexcept
    {
        if (!active_)
            return;
        started_ = true;
        startedAt_ = now;
    }

    // The stream ends or stops, or the output is paused: nothing to report.
    void retire() noexcept { *this = {}; }

    // Whether the engine runs, so that a period consumed is the restart's.
    [[nodiscard]] bool running() const noexcept { return active_ && started_; }

    // The first period the output consumed after the start, at `at`; once.
    [[nodiscard]] std::optional<Report> consumed(Clock::time_point at) noexcept
    {
        if (!running())
            return std::nullopt;
        const Report report {
            std::chrono::duration_cast<std::chrono::milliseconds>(
                startedAt_ - began_),
            std::chrono::duration_cast<std::chrono::milliseconds>(
                at - began_)};
        retire();
        return report;
    }

    // The restart gave no output: how long it took, once.
    [[nodiscard]] std::optional<std::chrono::milliseconds> failed(
        Clock::time_point now) noexcept
    {
        if (!active_)
            return std::nullopt;
        const auto took = std::chrono::duration_cast<std::chrono::milliseconds>(
            now - began_);
        retire();
        return took;
    }

private:
    bool active_ {};
    bool started_ {};
    Clock::time_point began_ {};
    Clock::time_point startedAt_ {};
};

} // namespace uml::audio
