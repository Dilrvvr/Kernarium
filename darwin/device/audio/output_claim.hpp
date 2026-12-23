// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "audio_background.hpp"
#include "audio_session.hpp"

#include <atomic>
#include <cstdint>
#include <utility>

namespace uml::audio {

/* The audio session, as the output asks the system for it. The Apple output's
 * is audio_session.hpp's acquire() and release() for playback; a test's is a
 * fake that evaluates the guard the way the session layer does and counts what
 * reached the system. */
class SessionPort {
public:
    virtual ~SessionPort() = default;
    [[nodiscard]] virtual session::Acquired acquire(
        session::Guard guard) noexcept = 0;
    virtual void release() noexcept = 0;
};

/* What an activation is judged against, read live at the moment it is asked:
 * the session's epoch (which the output's notification threads advance when
 * the system takes the session or deactivates it), the host's hold and the
 * mode. */
class Conditions final {
public:
    Conditions(const std::atomic<std::uint64_t>& sessionEpoch,
        const AudioBackground* hub) noexcept
        : epoch_(sessionEpoch)
        , hub_(hub)
    {
    }

    [[nodiscard]] std::uint64_t epoch() const noexcept
    {
        return epoch_.load(std::memory_order_acquire);
    }

    /* The mode the output acts on: paused while the host holds the guest,
     * whatever the application set. */
    [[nodiscard]] BackgroundMode effective() const noexcept
    {
        if (hub_ == nullptr)
            return BackgroundMode::front;
        return hub_->hold().on ? BackgroundMode::paused : hub_->mode();
    }

    /* An activation decided at `decided` may still go ahead: the session was
     * not taken or deactivated since, the host does not hold the guest and
     * the application did not pause the output. */
    [[nodiscard]] bool allows(std::uint64_t decided) const noexcept
    {
        return epoch() == decided && effective() != BackgroundMode::paused;
    }

private:
    const std::atomic<std::uint64_t>& epoch_;
    const AudioBackground* hub_;
};

/* The output's claim on the audio session: held or not, and the epoch its
 * activation was decided at. A claim is good while the session's epoch is
 * still that one: a session the system took or deactivated since is not held
 * any more, whatever the output believes. Every call is for the device's
 * thread, which owns the output. */
class Claim final {
public:
    Claim(SessionPort& port, const Conditions& conditions) noexcept
        : port_(port)
        , conditions_(conditions)
    {
    }

    [[nodiscard]] bool held() const noexcept { return held_; }

    [[nodiscard]] bool good() const noexcept
    {
        return held_ && acquiredEpoch_ == conditions_.epoch();
    }

    /* Asks for the session for a decision taken at `decided`. A good claim is
     * reused, with no call to the system, when `reuse` says it may be (the
     * media mode). The system is asked with a guard that stops the call, until
     * the last moment, if what the decision rested on moved. */
    [[nodiscard]] session::Acquired use(
        bool reuse, std::uint64_t decided, session::Guard also = {}) noexcept
    {
        if (reuse && good())
            return session::Acquired::activated;
        const Decision decision {conditions_, decided, also};
        const auto result = port_.acquire(decision.guard());
        if (result == session::Acquired::activated) {
            held_ = true;
            acquiredEpoch_ = decided;
        } else if (held_) {
            // The session layer still counts the claim, which is no longer
            // good: the epoch it was taken at is never current again.
            acquiredEpoch_ = never;
        }
        return result;
    }

    /* The guest's stream starts, or starts again after a release that waited
     * (ReleaseDeferral): the claim that release left is reused as it stands
     * when it is good, as the media mode reuses it. */
    [[nodiscard]] session::Acquired useForStart(BackgroundMode effective,
        bool keptByRelease, std::uint64_t decided,
        session::Guard also = {}) noexcept
    {
        return use(effective == BackgroundMode::media || keptByRelease,
            decided, also);
    }

    /* A stream ended or was set up again: the session goes back, unless the
     * media mode keeps it until the guest is quiesced. A claim that is no
     * longer good is not kept in any mode: no stream is left to serve and
     * nothing else would give it back. */
    void endStream(BackgroundMode effective) noexcept
    {
        if (effective != BackgroundMode::media || (held_ && !good()))
            release();
    }

    /* A thread that took the session for the output hands it over. */
    void adopt(std::uint64_t decided) noexcept
    {
        held_ = true;
        acquiredEpoch_ = decided;
    }

    /* Gives the session back, which never activates it. */
    void release() noexcept
    {
        if (!held_)
            return;
        held_ = false;
        port_.release();
    }

    /* The guard of an activation decided at `decided`, for a thread that asks
     * the session layer itself, with what else that decision rested on
     * (`also`). `context` must outlive the call. */
    struct Decision final {
        const Conditions& conditions;
        std::uint64_t decided;
        session::Guard also {};

        [[nodiscard]] session::Guard guard() const noexcept
        {
            return {&Decision::check, this};
        }

    private:
        [[nodiscard]] static bool check(const void* context) noexcept
        {
            const auto& self = *static_cast<const Decision*>(context);
            return self.conditions.allows(self.decided) && self.also();
        }
    };

private:
    static constexpr std::uint64_t never = ~std::uint64_t {};

    SessionPort& port_;
    const Conditions& conditions_;
    bool held_ {};
    std::uint64_t acquiredEpoch_ {never};
};

/* What the output does for the plan below, each on the device's thread. */
class PlanEffects {
public:
    virtual ~PlanEffects() = default;
    /* Ends the thread that is taking the session back, if one is (it checks
     * for the cancel and gives up), and waits for it. */
    virtual void settleWorker() = 0;
    /* Stops the output's I/O and hands its periods back, so that the session
     * may go back. */
    virtual void silence() = 0;
    /* The system said the interruption is over, and the output acts on it. */
    virtual void endInterruption(bool resumeAdvised) = 0;
    /* The same word while the output is paused: nothing is taken back. */
    virtual void endWhilePaused(bool resumeAdvised) = 0;
    /* The output leaves the paused mode under a stream that runs: it starts
     * as the guest's own start would. */
    virtual void restart() = 0;
    /* Whether the output is interrupted once an end has been acted on;
     * `looked` is what the look read before it. An output that keeps no such
     * state of its own leaves the look's answer. */
    [[nodiscard]] virtual bool interruptedAfterEnd(bool looked)
    {
        return looked;
    }
    /* Whether another app plays audio that wants the session (the system's
     * hint). Each ask is a round trip to the system's audio daemon: the plan
     * asks at most once a look, at its head, and only in a look where row d
     * may take the session. */
    [[nodiscard]] virtual bool otherAudioPlaying() = 0;
};

/* What the plan decides from, all read before anything is done. The one
 * answer that costs a call to the system, whether another app plays, is not
 * among them: the plan asks for it at the head of a look that may need it
 * (PlanEffects). */
struct PlanInput final {
    BackgroundMode effective {BackgroundMode::front};
    // The epoch read before the notifications were absorbed.
    std::uint64_t decided {};
    // The application set the mode since the last plan.
    bool modeSet {};
    // A stream is prepared, running or stopped.
    bool streamLive {};
    bool running {};
    // The system has the session, and no end has come yet.
    bool interrupted {};
    // An end that no later beginning overtook, and the system's advice.
    bool endPending {};
    bool resumeAdvised {};
};

/* From what the output last acted on to what it must be now. The rows run in
 * this order:
 *
 *   a  paused, and not before: end the thread taking the session back,
 *      silence, give the session back;
 *   e  an end of an interruption: acted on as the mode allows (paused takes
 *      nothing back), and the rows below see the interruption it left;
 *   b  no longer paused under a running stream: start it again;
 *   c  media to front with no stream: give the session back;
 *   d  media, at its edge, with no good claim, no interruption and no other
 *      app playing: take the session (a refusal is not asked again until the
 *      next edge). Only this row uses whether another app plays, and the
 *      plan asks only in a look where the media edge and the interruption
 *      the look read leave the row a chance to run. The answer is the one
 *      from before anything the look does;
 *   f  a claim that is no longer good and no stream to serve: give it back,
 *      in every mode.
 */
class OutputPlan final {
public:
    /* True when the activation of row d was superseded: nothing it rested on
     * holds, and the caller reads its inputs again and runs the plan once
     * more. */
    [[nodiscard]] bool run(
        const PlanInput& in, Claim& claim, PlanEffects& effects)
    {
        const auto now = in.effective;
        // What an effect asks of the output may look at the levels again,
        // and so run the plan again: it finds the output already where this
        // run takes it.
        const auto before = std::exchange(applied_, now);
        const bool edge = std::exchange(pendingEdge_, false) || in.modeSet;
        // Row d may run in this look only where its conditions that come from
        // the input and the plan's own state hold: no effect of the look
        // changes them (an interruption that is in force and has no end
        // pending stays so). Another app's playing is read here, before any
        // effect: a start that row b makes activates the session and may give
        // it back, and the other app's answer changes with that, while row d
        // rests on the answer the look began with. A look where row d cannot
        // run asks nothing.
        const bool mayClaim = now == BackgroundMode::media &&
            (edge || before != BackgroundMode::media) &&
            (!in.interrupted || in.endPending);
        const bool otherPlays = mayClaim && effects.otherAudioPlaying();
        if (now == BackgroundMode::paused &&
            before != BackgroundMode::paused) {
            effects.settleWorker();
            effects.silence();
            claim.release();
        }
        bool interrupted = in.interrupted;
        if (in.endPending) {
            if (now == BackgroundMode::paused)
                effects.endWhilePaused(in.resumeAdvised);
            else
                effects.endInterruption(in.resumeAdvised);
            // What follows rests on the interruption as the end left it.
            interrupted = effects.interruptedAfterEnd(interrupted);
        }
        if (before == BackgroundMode::paused &&
            now != BackgroundMode::paused && in.running)
            effects.restart();
        if (before == BackgroundMode::media &&
            now == BackgroundMode::front && !in.streamLive)
            claim.release();
        bool superseded = false;
        if (mayClaim && !claim.good() && !interrupted && !otherPlays) {
            superseded = claim.use(false, in.decided) ==
                session::Acquired::superseded;
        }
        if (claim.held() && !claim.good() && !in.streamLive)
            claim.release();
        pendingEdge_ = superseded;
        return superseded;
    }

    [[nodiscard]] BackgroundMode applied() const noexcept { return applied_; }

    /* The guest ended, or the output was reset: what the application set
     * stays, and none of its effects that had not happened yet do. */
    void forget(BackgroundMode now) noexcept
    {
        applied_ = now;
        pendingEdge_ = false;
    }

private:
    BackgroundMode applied_ {BackgroundMode::front};
    bool pendingEdge_ {};
};

} // namespace uml::audio
