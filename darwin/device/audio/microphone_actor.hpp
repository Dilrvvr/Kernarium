// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "audio_session.hpp"
#include "capture_delivery_gate.hpp"
#include "capture_ring.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <utility>

namespace uml::audio {

/* What the microphone's actor asks of the system. Everything but post(),
 * runAndWait()'s caller and otherAudioPlaying() runs on the actor's queue, one
 * call at a time. */
class MicrophoneSystem {
public:
    /* An input engine delivering to the capture ring through the gate. */
    class Engine {
    public:
        virtual ~Engine() = default;

        /* `changed` is called, from any thread, when the system stops the
         * engine because the route or the input's format changed. Called
         * before start(), so that a change that comes as the engine starts is
         * not lost. */
        virtual void observeChanges(std::function<void()> changed) = 0;
        /* False if the engine would not start. */
        virtual bool start() = 0;
        /* Stops the engine and what delivers from it; nothing delivers once
         * it returns. Called more than once, and by the destructor. */
        virtual void close() noexcept = 0;
    };

    virtual ~MicrophoneSystem() = default;

    /* Runs `task` later on the queue. Any thread. */
    virtual void post(std::function<void()> task) = 0;
    /* Runs `task` on the queue and returns once it has run. */
    virtual void runAndWait(std::function<void()> task) = 0;

    virtual session::Acquired acquire(session::Guard guard) noexcept = 0;
    virtual void release() noexcept = 0;
    [[nodiscard]] virtual bool otherAudioPlaying() noexcept = 0;
    [[nodiscard]] virtual std::int64_t steadyNanoseconds() noexcept = 0;

    /* An engine for `channels` that has not started, or null if the input
     * cannot be used. A failure to make one that throws is the same refusal. */
    [[nodiscard]] virtual std::unique_ptr<Engine> build(std::uint8_t channels, CaptureRing& ring,
        const std::shared_ptr<CaptureDeliveryGate>& gate) = 0;
};

/* The microphone's engine, kept as the guest's recording wants it.
 *
 * The system takes its time to open and close the microphone (the session's
 * category changes, a hundred milliseconds or more, and the output's engine
 * restarts under it; then the engine starts), and the guest's transport
 * thread must not wait for it, because it feeds the guest's playback. So every
 * call that changes what is wanted only records it and asks the actor's queue
 * to make it so. The queue owns the engine and the session claim and runs one
 * task at a time; the transport thread and the system's notifications touch
 * only the atomics below.
 *
 * One number says what the engine is for: the gate's version. A start, a stop,
 * the beginning of an interruption and a change of the engine's configuration
 * each advance it (and so close the gate), and every task that was queued reads
 * it when it runs:
 *   - an engine is used only for the version it was built for, so a stop and a
 *     start that were both made before the queue ran build a new engine, and
 *     nothing the old one captured while the microphone was off can reach the
 *     recording;
 *   - an interruption is a count, not a flag: the advice to resume that an
 *     end brings ends the interruptions counted when it was given, and the one
 *     that began while the system was asked whether another app plays is not
 *     over; a start, and a recording that starts on a microphone that is open
 *     already, end every interruption before them;
 *   - an open that was begun for an older version is abandoned at its next
 *     step, and the session's guard refuses its calls.
 * The gate is also what makes a stop final without waiting for the queue:
 * nothing reaches the ring after stop() returns.
 *
 * The capture ring belongs to the capture source, which may be gone once the
 * transport thread has stopped the microphone. */
class MicrophoneActor final : public std::enable_shared_from_this<MicrophoneActor> {
public:
    // How soon a microphone that lost its engine tries to open it again.
    static constexpr auto reviveInterval = std::chrono::seconds(1);

    [[nodiscard]] static std::shared_ptr<MicrophoneActor> make(
        std::unique_ptr<MicrophoneSystem> system) {
        return std::shared_ptr<MicrophoneActor>(new MicrophoneActor(std::move(system)));
    }

    /* The transport thread. Returns at once: whether the microphone opens is
     * seen by revive(), which opens it again if it did not. */
    [[nodiscard]] bool start(std::uint8_t channelCount, CaptureRing& target) noexcept {
        channels_.store(channelCount, std::memory_order_relaxed);
        ring_.store(&target, std::memory_order_release);
        // A new recording is not held back by an interruption that began before it.
        endInterruptions(began_.load(std::memory_order_seq_cst));
        wanted_.store(true, std::memory_order_seq_cst);
        lastAttempt_.store(system_->steadyNanoseconds(), std::memory_order_relaxed);
        (void)gate_->next();
        settleLater();
        return true;
    }

    /* The transport thread. The microphone's indicator goes out when the queue
     * has closed the engine and the session, a moment after this returns; no
     * audio reaches the ring after it. */
    void stop() noexcept {
        wanted_.store(false, std::memory_order_seq_cst);
        (void)gate_->next();
        settleLater();
    }

    /* Another app took the session: the engine stops and the session is
     * released, so the system's recording indicator goes out. */
    void interrupt() noexcept {
        if (!wanted_.load(std::memory_order_acquire))
            return;
        // Counted before the version moves, so that whatever reads the new version sees the interruption.
        began_.fetch_add(1, std::memory_order_seq_cst);
        (void)gate_->next();
        settleLater();
    }

    /* The system recommends resuming after an interruption. The microphone
     * starts again if the guest still records. Starting it takes the session,
     * and the microphone must never take the session from an app that is
     * playing or recording, such as a call: the system's advice to resume
     * settles that, and without the advice another app that plays keeps it. A
     * microphone left closed then starts again with the next recommendation or
     * the guest's next recording, and one whose reopen failed after the advice
     * is opened again by revive(). An advice ends the interruptions that had
     * begun when it was given, and no later one: the question to the system
     * takes a while, and another app may interrupt during it. The count is
     * all an advice needs to be overtaken safely: a stop since leaves nothing
     * wanted, and a start has ended every interruption before it. */
    void resume(bool recommended) noexcept {
        const std::uint64_t began = began_.load(std::memory_order_seq_cst);
        system_->post([self = shared_from_this(), began, recommended] {
            // An engine that is up while the interruption it was counted for stands is the interrupted one: its close
            // is still on the queue (the begin waited for a conversion, and this end was posted first), and the end
            // must not be lost to it.
            if (!self->wanted_.load(std::memory_order_acquire) ||
                (self->engine_ != nullptr && self->ended_.load(std::memory_order_seq_cst) >= began))
                return;
            if (!recommended && self->system_->otherAudioPlaying())
                return;
            // The interruption is over whether or not the engine opens now: if
            // it does not (the route is not back yet), revive() asks again.
            self->endInterruptions(began);
            self->settle();
        });
    }

    /* A rebuild that could not take the session back (the system had not
     * given the route back yet) leaves the microphone wanted and without an
     * engine, and nothing else would build one before the guest records again.
     * The capture source calls this while the guest records: it opens the
     * engine again, at most once a second. A microphone that another app
     * interrupted waits for the system's advice instead. */
    void revive() noexcept {
        if (!wanted_.load(std::memory_order_acquire) || interrupted() ||
            engineUp_.load(std::memory_order_acquire))
            return;
        const std::int64_t now = system_->steadyNanoseconds();
        std::int64_t last = lastAttempt_.load(std::memory_order_relaxed);
        if (now - last < std::chrono::nanoseconds(reviveInterval).count() ||
            !lastAttempt_.compare_exchange_strong(last, now, std::memory_order_relaxed))
            return;
        settleLater();
    }

    /* The transport thread: the guest starts a recording on a microphone that is wanted already (a camera's standby
     * opened it). A recording is not held back by an interruption that nothing ended, as a start is not, so it ends the
     * ones that stand and opens the engine; an interruption that begins after it holds the microphone as it would
     * any. With none standing this is revive(). */
    void recordingStarted() noexcept {
        if (!wanted_.load(std::memory_order_acquire))
            return;
        if (!interrupted()) {
            revive();
            return;
        }
        endInterruptions(began_.load(std::memory_order_seq_cst));
        lastAttempt_.store(system_->steadyNanoseconds(), std::memory_order_relaxed);
        settleLater();
    }

    /* The owner's destructor calls this: everything is closed when it returns.
     * It must not be called from the queue. The destructor of the actor closes
     * nothing, because the last reference may be a task's, released on the
     * queue. */
    void shutdown() noexcept {
        wanted_.store(false, std::memory_order_seq_cst);
        (void)gate_->next();
        system_->runAndWait([this] { close(); });
    }

    [[nodiscard]] bool engineUp() const noexcept {
        return engineUp_.load(std::memory_order_acquire);
    }

private:
    explicit MicrophoneActor(std::unique_ptr<MicrophoneSystem> system)
        : system_(std::move(system)), gate_(std::make_shared<CaptureDeliveryGate>()) {}

    // Asks the session again, before each of its calls, whether this open is still the one that is wanted.
    struct StillWanted final {
        const CaptureDeliveryGate& gate;
        std::uint64_t version;

        [[nodiscard]] session::Guard guard() const noexcept {
            return {&StillWanted::check, this};
        }

    private:
        [[nodiscard]] static bool check(const void* context) noexcept {
            const auto& self = *static_cast<const StillWanted*>(context);
            return self.gate.version() == self.version;
        }
    };

    void settleLater() noexcept {
        system_->post([self = shared_from_this()] { self->settle(); });
    }

    // Whether an interruption stands: one has begun that no advice or start has ended.
    [[nodiscard]] bool interrupted() const noexcept {
        const std::uint64_t ended = ended_.load(std::memory_order_seq_cst);
        return ended < began_.load(std::memory_order_seq_cst);
    }

    /* The interruptions up to the `through`th are over. Only raises: a late advice never takes back what a start
     * ended. */
    void endInterruptions(std::uint64_t through) noexcept {
        std::uint64_t ended = ended_.load(std::memory_order_seq_cst);
        while (ended < through &&
            !ended_.compare_exchange_weak(ended, through, std::memory_order_seq_cst)) {
        }
    }

    [[nodiscard]] bool demanded() const noexcept {
        return wanted_.load(std::memory_order_seq_cst) && !interrupted();
    }

    /* The engine reports a change of its route or format (a headset connected
     * or left): it has stopped, and this version's engine is gone. Taken for
     * the engine's own version only, so that what is reported for an engine
     * that a later task replaced is left to that task. */
    void configurationChanged(std::uint64_t built) noexcept {
        if (gate_->version() != built)
            return;
        (void)gate_->next();
        settleLater();
    }

    /* Makes the engine what is wanted now. */
    void settle() noexcept {
        const std::uint64_t version = gate_->version();
        if (!demanded()) {
            close();
            return;
        }
        // An engine built for an older version, and so possibly holding audio from a time the microphone was off, or
        // for other channels (a start made them different), is built again; the session stays taken.
        if (engine_ != nullptr && builtVersion_ != version)
            closeEngine();
        if (engine_ == nullptr)
            open(version, channels_.load(std::memory_order_relaxed));
    }

    void open(std::uint64_t version, std::uint8_t channels) noexcept {
        lastAttempt_.store(system_->steadyNanoseconds(), std::memory_order_relaxed);
        CaptureRing* const ring = ring_.load(std::memory_order_acquire);
        if (ring == nullptr)
            return;
        try {
            const StillWanted still{*gate_, version};
            if (system_->acquire(still.guard()) != session::Acquired::activated) {
                closeSession();
                return;
            }
            sessionHeld_ = true;
            if (abandoned(version))
                return;
            std::unique_ptr<MicrophoneSystem::Engine> engine =
                system_->build(channels, *ring, gate_);
            if (engine == nullptr) {
                closeSession();
                return;
            }
            // Before the engine starts: a change it reports while it starts is seen.
            engine->observeChanges([weak = weak_from_this(), version] {
                if (const auto self = weak.lock())
                    self->configurationChanged(version);
            });
            // Converted audio reaches the ring from the first cycle: the gate opens before the engine starts, and not
            // at all if anything advanced the version meanwhile.
            if (!gate_->open(version)) {
                engine->close();
                return;
            }
            if (!engine->start()) {
                engine->close();
                closeSession();
                return;
            }
            engine_ = std::move(engine);
            builtVersion_ = version;
            engineUp_.store(true, std::memory_order_release);
        } catch (...) {
            // The system could not make the engine (no thread, no memory, an exception of the framework's): the same
            // refusal as a failed start, and revive() asks again.
            close();
        }
    }

    /* The open that began for `version` is not the one wanted any more: whatever advanced the version queued a task of
     * its own, which makes the engine and the session what is wanted now. */
    [[nodiscard]] bool abandoned(std::uint64_t version) const noexcept {
        return gate_->version() != version;
    }

    void close() noexcept {
        closeEngine();
        closeSession();
    }

    void closeEngine() noexcept {
        if (engine_ != nullptr) {
            engine_->close();
            engine_.reset();
        }
        engineUp_.store(false, std::memory_order_release);
    }

    void closeSession() noexcept {
        if (sessionHeld_) {
            system_->release();
            sessionHeld_ = false;
        }
    }

    const std::unique_ptr<MicrophoneSystem> system_;
    const std::shared_ptr<CaptureDeliveryGate> gate_;

    // What is wanted, from the transport thread and the notifications.
    std::atomic<bool> wanted_{};
    // The interruptions begun and the interruptions over; they stand while the second is behind the first.
    std::atomic<std::uint64_t> began_{};
    std::atomic<std::uint64_t> ended_{};
    std::atomic<std::uint8_t> channels_{};
    std::atomic<CaptureRing*> ring_{};
    std::atomic<bool> engineUp_{};
    std::atomic<std::int64_t> lastAttempt_{};

    // What is open, which only the queue touches.
    std::unique_ptr<MicrophoneSystem::Engine> engine_;
    std::uint64_t builtVersion_{};
    bool sessionHeld_{};
};

} // namespace uml::audio
