// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "period_clock.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <utility>

namespace uml::audio {

/* How the sound output behaves while the application that hosts the guest is
 * not in front. The values are the runtime API's
 * (KERNARIUM_RUNTIME_AUDIO_BACKGROUND_*). */
enum class BackgroundMode : std::uint8_t {
    // The output as it is in front: a stream's release gives the audio
    // session back.
    front = 0,
    // The guest is paused or about to be: the output plays nothing, holds no
    // audio session and lets the device pace the guest, so that the system
    // can suspend the application even if the guest kept sounding.
    paused = 1,
    // The guest keeps playing media: the output keeps the audio session when
    // a stream is released, until the guest is quiesced, so that a guest that
    // starts a stream again after a pause needs no new activation from the
    // background.
    media = 2,
};

[[nodiscard]] constexpr bool validBackgroundMode(int value) noexcept
{
    return value >= static_cast<int>(BackgroundMode::front) &&
        value <= static_cast<int>(BackgroundMode::media);
}

/* How the output's playback category shares the audio session with other
 * audio (audio_session_category.hpp). The values are the runtime API's
 * (KERNARIUM_RUNTIME_AUDIO_MIX_*). */
enum class OutputMix : std::uint8_t {
    // It does not mix, from the next time the session is taken.
    off = 0,
    // It mixes.
    on = 1,
    // It does not mix, and a session that is held is set so at once.
    offNow = 2,
};

[[nodiscard]] constexpr bool validOutputMix(int value) noexcept
{
    return value >= static_cast<int>(OutputMix::off) &&
        value <= static_cast<int>(OutputMix::offNow);
}

/* What the output tells the session of the application's `asked` mix in
 * `mode`: behind the screen nothing mixes, and an output that keeps the
 * session there does so without mixing at once. */
[[nodiscard]] constexpr OutputMix outputMixIn(
    BackgroundMode mode, OutputMix asked) noexcept
{
    if (mode == BackgroundMode::front)
        return asked;
    return mode == BackgroundMode::media ? OutputMix::offNow : OutputMix::off;
}

/* What the output reports of the guest's sound, in the order it happened. The
 * values are the runtime API's (KERNARIUM_RUNTIME_AUDIO_EVENT_*). */
enum class ActivityEvent : std::uint8_t {
    // The guest started its playback stream (PCM_START).
    started = 0,
    // The guest stopped it (PCM_STOP), or the guest's sound device was reset
    // while it ran.
    stopped = 1,
    // The guest released it (PCM_RELEASE), or the device was reset: nothing
    // is queued and the output owes the guest nothing.
    released = 2,
    // The guest gave a running stream digital silence, or no period at all,
    // for `silenceFrames` (frames given, and the host's time in which a
    // running stream was given nothing), as many streams as that took: the
    // count is the output's, so a stream that is stopped, released and opened
    // again does not restart it. Said once.
    silent = 3,
    // After `silent`, the first audible period the guest gives a running
    // stream, on any stream, also a new one that was never itself reported.
    // Said once per change from silence to sound. An audible period before
    // any report restarts the count; only a device reset does too.
    sound = 4,
};

/* Digital silence is reported after this many frames (60 s at 48 kHz). */
inline constexpr std::uint64_t silenceFrames = 60ULL * 48000ULL;

/* The mode, the host's hold and the activity channel between the host
 * application and the guest's sound device, which live as long as the process:
 * the application sets the mode and the observer, the process's runtime
 * begins and ends the hold while the guest is quiesced, and the device and the
 * output read them and report to the observer.
 *
 * Everything the application and the runtime tell the output is a level, one
 * word each, that the output reads on its own thread at every turn: the mode
 * (with its set count and the media playback hold), whether the kept media
 * session is paused, and the hold (the generation of the host's latest hold
 * and whether it is on). The output
 * answers a hold with an acknowledgment of its generation, and `busy` says
 * that the device's thread is inside a call that the host's hold must not stop.
 *
 * Own it with std::make_shared. The setters are for any thread. report() is
 * for the thread of the device that owns the output, which reports in the
 * order things happen; the observer runs on it and must return promptly. */
class AudioBackground final {
public:
    using Observer = std::function<void(ActivityEvent event, int detail)>;

    /* One observation of the mode, playback hold and mode set count. A new
     * count in media mode asks for the session. */
    struct ModeWord final {
        BackgroundMode mode {BackgroundMode::front};
        bool playbackHeld {};
        std::uint64_t sets {};
    };

    /* The host's hold on the guest: the generation of the latest hold, and
     * whether it is on. A hold that ends and begins again is a new
     * generation. */
    struct Hold final {
        std::uint64_t generation {};
        bool on {};
    };

    /* The guest's output state as the device last published it: the stream
     * (started, stopped or released) and the silence (silent or sound), one
     * pair written by one store and read by one load, so a reader never sees a
     * stream of one moment with a silence of another. Released and sound
     * until a device publishes. */
    struct Activity final {
        ActivityEvent stream {ActivityEvent::released};
        ActivityEvent silence {ActivityEvent::sound};

        [[nodiscard]] friend bool operator==(
            const Activity&, const Activity&) = default;
    };

    /* For the device, on its thread, after a change of either half and before
     * it reports the event. */
    void publishActivity(Activity next) noexcept
    {
        activity_.store(pack(next), std::memory_order_release);
    }

    [[nodiscard]] Activity activity() const noexcept
    {
        const auto word = activity_.load(std::memory_order_acquire);
        return {static_cast<ActivityEvent>(word & 0xffU),
            static_cast<ActivityEvent>((word >> 8U) & 0xffU)};
    }

    /* When the guest last gave a running stream an audible period (not
     * digital silence), for the application's question of whether anything was
     * heard just now: the device's thread writes it, any thread reads it, and
     * nothing is woken. A device reset forgets it. */
    void noteHeard(ClockTime now) noexcept
    {
        heard_.store(now.time_since_epoch().count(), std::memory_order_release);
    }

    void forgetHeard() noexcept
    {
        heard_.store(neverHeard, std::memory_order_release);
    }

    /* Whether such a period came less than `window` before `now`. */
    [[nodiscard]] bool heardWithin(
        ClockTime now, std::chrono::milliseconds window) const noexcept
    {
        const auto heard = heard_.load(std::memory_order_acquire);
        return heard != neverHeard &&
            now - ClockTime(ClockTime::duration(heard)) < window;
    }

    /* Sets the mode and wakes the output, which applies it on its own thread. */
    void setMode(BackgroundMode mode) noexcept
    {
        auto word = mode_.load(std::memory_order_acquire);
        while (!mode_.compare_exchange_weak(word,
            (((word >> 8U) + 1U) << 8U) | (word & playbackHeldBit) |
                static_cast<std::uint64_t>(mode),
            std::memory_order_acq_rel)) {
        }
        wake();
    }

    [[nodiscard]] ModeWord modeWord() const noexcept
    {
        const auto word = mode_.load(std::memory_order_acquire);
        return {static_cast<BackgroundMode>(word & (playbackHeldBit - 1U)),
            (word & playbackHeldBit) != 0, word >> 8U};
    }

    [[nodiscard]] BackgroundMode mode() const noexcept
    {
        return modeWord().mode;
    }

    [[nodiscard]] Hold hold() const noexcept
    {
        const auto word = hold_.load(std::memory_order_acquire);
        return {word >> 1U, (word & 1U) != 0};
    }

    /* Whether the application says the media session it keeps for the guest
     * is paused: a level, set by the application and read by the output at
     * every turn, which acts on it only in the media mode (OutputRest). The
     * output is woken when it changes. */
    void setMediaPaused(bool paused) noexcept
    {
        if (mediaPaused_.exchange(paused, std::memory_order_acq_rel) != paused)
            wake();
    }

    [[nodiscard]] bool mediaPaused() const noexcept
    {
        return mediaPaused_.load(std::memory_order_acquire);
    }

    /* How the application says the playback category shares the session: a
     * level like the mode, off at the start, read by the output at every turn,
     * which gives the session `outputMixIn` of it. The output is woken when it
     * changes. */
    void setOutputMix(OutputMix mix) noexcept
    {
        if (outputMix_.exchange(mix, std::memory_order_acq_rel) != mix)
            wake();
    }

    [[nodiscard]] OutputMix outputMix() const noexcept
    {
        return outputMix_.load(std::memory_order_acquire);
    }

    /* The media cushion (media_cushion.hpp): the depth the application wants
     * in milliseconds, 0 for none (the process starts with none). A level the
     * device reads at every turn; the cushion exists only while the mode is
     * media. The device is woken when it changes. */
    void setCushion(std::uint32_t milliseconds) noexcept
    {
        if (cushion_.exchange(milliseconds, std::memory_order_acq_rel) !=
            milliseconds)
            wake();
    }

    [[nodiscard]] std::uint32_t cushionMilliseconds() const noexcept
    {
        return cushion_.load(std::memory_order_acquire);
    }

    /* Whether the host itself holds the guest's media (the person paused it
     * from Now Playing): a level. The output pauses its player and keeps the
     * sound it has queued, and the cushion does not grow, until it is
     * released. Published with the mode so one observation can decide whether
     * the hold belongs to a background mode. */
    void setPlaybackHeld(bool held) noexcept
    {
        const auto previous = held
            ? mode_.fetch_or(playbackHeldBit, std::memory_order_acq_rel)
            : mode_.fetch_and(~playbackHeldBit, std::memory_order_acq_rel);
        if (((previous & playbackHeldBit) != 0) != held)
            wake();
    }

    /* Drops the cushion (a seek, a skip, a track change): one more generation,
     * which the device acts on once. */
    void flushCushion() noexcept
    {
        flushes_.fetch_add(1, std::memory_order_acq_rel);
        wake();
    }

    [[nodiscard]] std::uint64_t cushionFlushes() const noexcept
    {
        return flushes_.load(std::memory_order_acquire);
    }

    /* The host's hold begins: the guest is confirmed asleep, and from here to
     * the hold's end the output behaves as paused. False when a hold was on
     * already. For the thread that quiesces the guest. */
    [[nodiscard]] bool beginHold() noexcept
    {
        auto word = hold_.load(std::memory_order_acquire);
        do {
            if ((word & 1U) != 0)
                return false;
        } while (!hold_.compare_exchange_weak(
            word, (((word >> 1U) + 1U) << 1U) | 1U,
            std::memory_order_acq_rel));
        wake();
        return true;
    }

    /* The host's hold ends; the output behaves as the mode says again. */
    void endHold() noexcept
    {
        auto word = hold_.load(std::memory_order_acquire);
        do {
            if ((word & 1U) == 0)
                return;
        } while (!hold_.compare_exchange_weak(
            word, word & ~std::uint64_t {1}, std::memory_order_acq_rel));
        wake();
    }

    /* The output's answer to a hold: it has applied this generation, holds no
     * claim on the audio session and has no thread that could take one. For
     * the device's thread, at the end of a call. */
    void acknowledgeHold(std::uint64_t generation) noexcept
    {
        holdAck_.store(generation, std::memory_order_seq_cst);
    }

    /* Whether the host's hold may stop the device's thread now. It reads
     * atomics only, so it can be asked with every thread of the guest stopped:
     * the device's thread is inside no call that the hold must not stop, and,
     * for a device that is attached, it has acknowledged the hold in force. */
    [[nodiscard]] bool holdSettled() const noexcept
    {
        if (busy_.load(std::memory_order_seq_cst) != 0)
            return false;
        if (!attached_.load(std::memory_order_seq_cst))
            return true;
        const auto word = hold_.load(std::memory_order_seq_cst);
        return (word & 1U) == 0 ||
            holdAck_.load(std::memory_order_seq_cst) == (word >> 1U);
    }

    /* An interval the host's hold must not stop the device's thread in: a
     * call into the device, the device's construction or its teardown. Only
     * the device's thread opens one. Empty without a hub. */
    class HoldBusy final {
    public:
        HoldBusy() noexcept = default;
        explicit HoldBusy(AudioBackground* hub) noexcept
            : hub_(hub)
        {
            if (hub_ != nullptr)
                hub_->busy_.fetch_add(1, std::memory_order_seq_cst);
        }
        explicit HoldBusy(const std::shared_ptr<AudioBackground>& hub) noexcept
            : HoldBusy(hub.get())
        {
        }
        HoldBusy(const HoldBusy&) = delete;
        HoldBusy& operator=(const HoldBusy&) = delete;
        ~HoldBusy()
        {
            if (hub_ != nullptr)
                hub_->busy_.fetch_sub(1, std::memory_order_seq_cst);
        }

    private:
        AudioBackground* hub_ {};
    };

    /* The interval of a device's teardown: made with the device, entered at
     * the first statement of its destructor and left when the last member is
     * gone. Holds its own reference to the hub. */
    class TeardownBusy final {
    public:
        explicit TeardownBusy(std::shared_ptr<AudioBackground> hub) noexcept
            : hub_(std::move(hub))
        {
        }
        TeardownBusy(const TeardownBusy&) = delete;
        TeardownBusy& operator=(const TeardownBusy&) = delete;
        ~TeardownBusy()
        {
            if (armed_)
                hub_->busy_.fetch_sub(1, std::memory_order_seq_cst);
        }

        void arm() noexcept
        {
            if (hub_ && !armed_) {
                hub_->busy_.fetch_add(1, std::memory_order_seq_cst);
                armed_ = true;
            }
        }

    private:
        std::shared_ptr<AudioBackground> hub_;
        bool armed_ {};
    };

    /* Sets, or with an empty function clears, the one observer. Once it
     * returns, no call of the previous observer is running or will start, so
     * what that observer holds may be released; an observer must not call
     * this. */
    void setObserver(Observer observer)
    {
        const std::lock_guard lock(observerLock_);
        observer_ = std::move(observer);
    }

    void report(ActivityEvent event, int detail = 0) noexcept
    {
        const std::lock_guard lock(observerLock_);
        if (!observer_)
            return;
        try {
            observer_(event, detail);
        } catch (...) {
            // An observer that throws must not take the audio thread with it.
        }
    }

    /* The output's wake-up for a command or a hold. */
    void setWaker(std::shared_ptr<const Waker> waker)
    {
        const std::lock_guard lock(wakerLock_);
        waker_ = std::move(waker);
        attached_.store(waker_ != nullptr, std::memory_order_seq_cst);
    }

    void clearWaker(const Waker* expected)
    {
        const std::lock_guard lock(wakerLock_);
        if (waker_.get() == expected) {
            waker_.reset();
            attached_.store(false, std::memory_order_seq_cst);
        }
    }

private:
    [[nodiscard]] static std::uint64_t pack(Activity activity) noexcept
    {
        return static_cast<std::uint64_t>(activity.stream) |
            (static_cast<std::uint64_t>(activity.silence) << 8U);
    }

    void wake() noexcept
    {
        std::shared_ptr<const Waker> waker;
        {
            const std::lock_guard lock(wakerLock_);
            waker = waker_;
        }
        if (waker)
            waker->notify();
    }

    std::atomic<std::uint64_t> activity_ {
        pack({ActivityEvent::released, ActivityEvent::sound})};
    static constexpr ClockTime::rep neverHeard =
        std::numeric_limits<ClockTime::rep>::min();
    std::atomic<ClockTime::rep> heard_ {neverHeard};
    static constexpr std::uint64_t playbackHeldBit = 0x80U;
    // Mode and playback hold in the low byte, mode set count above.
    std::atomic<std::uint64_t> mode_ {};
    // The hold's generation shifted left once, with whether it is on.
    std::atomic<std::uint64_t> hold_ {};
    std::atomic<std::uint64_t> holdAck_ {};
    std::atomic<bool> mediaPaused_ {};
    std::atomic<OutputMix> outputMix_ {OutputMix::off};
    std::atomic<std::uint32_t> cushion_ {};
    std::atomic<std::uint64_t> flushes_ {};
    std::atomic<int> busy_ {};
    std::atomic<bool> attached_ {};
    std::mutex observerLock_;
    Observer observer_;
    std::mutex wakerLock_;
    std::shared_ptr<const Waker> waker_;
};

} // namespace uml::audio
