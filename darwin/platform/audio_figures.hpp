// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>

namespace uml::platform {

/* What the host's sound output says about how the guest's sound went, for a
 * reader that must not wait on the audio device: the session record's
 * checkpoint (runtime/session_record.hpp) writes how many underruns the host
 * output, either of the guest's playback streams, had since the checkpoint
 * before, and the last of what the output and the audio session did
 * (SoundFigures). A change of the latter is told to one observer
 * (setSoundObserver), so that the record can write it at once. An underrun is
 * the output running out of the guest's sound
 * while the guest played: the output had played
 * everything the guest had handed it, and the next period reached it later
 * than the output's own cycle, so the output played silence in between. The
 * output notes each of these with a few atomic stores: no lock, no thread and
 * no timer. One copy per image, and the runtime and the audio device share an
 * image. */
struct AudioFigures final {
    /* Host-side playback underruns since the process began. */
    std::uint64_t underruns {};
};

/* What one of the guest's playback streams does at the host's output: its
 * stream is stopped, the output is paused by the application's mode or holds
 * the media for the host, it is interrupted (the system gave the session to
 * another), it is muted while it waits for the output (a route, a session or a
 * restart), it is muted for neither, it failed, or it plays. `none` is a
 * stream that has no output. */
enum class SoundOutput : std::uint8_t {
    none,
    stopped,
    paused,
    held,
    muted,
    failed,
    playing,
    interrupted,
    waiting,
};

/* The call of the audio session that the system refused. */
enum class SoundCall : std::uint8_t {
    none,
    category,
    activate,
    deactivate,
};

/* The session's category and mode, as far as the host tells them apart. */
enum class SoundCategory : std::uint8_t {
    other,
    playback,
    record,
};

enum class SoundMode : std::uint8_t {
    other,
    standard,
    movie,
    spoken,
    chat,
};

inline constexpr std::size_t soundOutputs = 2;

/* The last of each, with its age in whole seconds; an age of -1 says that
 * there was none. Numbers only: no name of an app or of a device. */
struct SoundFigures final {
    struct Output final {
        SoundOutput state {};
        std::int32_t seconds {-1};
    };
    /* The system's two answers when the host last asked: another app plays
     * audio that wants the session to itself, and another app is heard. */
    std::int32_t askedSeconds {-1};
    bool otherHolds {};
    bool otherHeard {};
    /* The last interruption: its beginning, and its end once one came, with
     * or without the system's advice to resume. */
    std::int32_t beganSeconds {-1};
    std::int32_t endedSeconds {-1};
    bool resumeAdvised {};
    std::array<Output, soundOutputs> outputs {};
    /* The last refused call: its error code, and the category and mode it
     * asked for or was made in. */
    SoundCall call {};
    std::int32_t code {};
    SoundCategory category {};
    SoundMode mode {};
    std::int32_t refusedSeconds {-1};

    /* Whether there is anything to say. */
    [[nodiscard]] bool any() const noexcept
    {
        return askedSeconds >= 0 || beganSeconds >= 0 || endedSeconds >= 0 ||
            refusedSeconds >= 0 ||
            std::any_of(outputs.begin(), outputs.end(),
                [](const Output& output) { return output.seconds >= 0; });
    }
};

namespace detail {
inline std::atomic<std::uint64_t> audioUnderruns {0};

/* Each word is a time in milliseconds with what it says in the low byte, so
 * that a reader has both of one moment; 0 is never. */
inline std::atomic<std::uint64_t> soundAsked {0};
inline std::atomic<std::uint64_t> soundBegan {0};
inline std::atomic<std::uint64_t> soundEnded {0};
inline std::array<std::atomic<std::uint64_t>, soundOutputs> soundOutput {};
/* The refused call's words and code, and its time; a reader that runs between
 * the two stores sees one call's words with another's time, which a report
 * can bear. */
inline std::atomic<std::uint64_t> soundRefused {0};
inline std::atomic<std::uint64_t> soundRefusedCall {0};

/* Told of every change of the words above, by the thread that made it: it may
 * not wait, allocate or call into the system's audio. */
inline std::atomic<void (*)() noexcept> soundObserver {nullptr};

inline void soundChanged() noexcept
{
    if (const auto observer = soundObserver.load(std::memory_order_acquire))
        observer();
}

[[nodiscard]] inline std::uint64_t soundClockMs() noexcept
{
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

inline void storeSound(
    std::atomic<std::uint64_t>& word, std::uint8_t value) noexcept
{
    word.store(soundClockMs() << 8 | value, std::memory_order_relaxed);
}

inline void noteSound(
    std::atomic<std::uint64_t>& word, std::uint8_t value) noexcept
{
    storeSound(word, value);
    soundChanged();
}

[[nodiscard]] inline std::int32_t soundAge(
    std::uint64_t word, std::uint64_t now) noexcept
{
    if (word == 0)
        return -1;
    const std::uint64_t then = word >> 8;
    return static_cast<std::int32_t>(std::min<std::uint64_t>(
        now > then ? (now - then) / 1000 : 0, INT32_MAX));
}
} // namespace detail

inline void noteAudioUnderrun() noexcept
{
    detail::audioUnderruns.fetch_add(1, std::memory_order_relaxed);
}

[[nodiscard]] inline AudioFigures audioFigures() noexcept
{
    return {detail::audioUnderruns.load(std::memory_order_relaxed)};
}

/* The observer of every change, null for none. */
inline void setSoundObserver(void (*observer)() noexcept) noexcept
{
    detail::soundObserver.store(observer, std::memory_order_release);
}

inline void noteOtherAudio(bool holds, bool heard) noexcept
{
    const auto value =
        static_cast<std::uint8_t>((holds ? 1 : 0) | (heard ? 2 : 0));
    const auto before = detail::soundAsked.load(std::memory_order_relaxed);
    // The host asks at every poll: only a new answer is a change.
    if (before != 0 && (before & 0xff) == value)
        detail::storeSound(detail::soundAsked, value);
    else
        detail::noteSound(detail::soundAsked, value);
}

inline void noteInterruptionBegan() noexcept
{
    // An end heard before this is an earlier interruption's: the order of the
    // two says so where their times may be equal.
    detail::soundEnded.store(0, std::memory_order_relaxed);
    detail::noteSound(detail::soundBegan, 0);
}

inline void noteInterruptionEnded(bool resumeAdvised) noexcept
{
    detail::noteSound(detail::soundEnded, resumeAdvised ? 1 : 0);
}

/* The state the output of the guest's stream `stream` is in now; noted when
 * it changes. */
inline void noteSoundOutput(std::size_t stream, SoundOutput state) noexcept
{
    if (stream < soundOutputs)
        detail::noteSound(detail::soundOutput[stream],
            static_cast<std::uint8_t>(state));
}

inline void noteRefusedSoundCall(SoundCall call, std::int32_t code,
    SoundCategory category, SoundMode mode) noexcept
{
    detail::soundRefusedCall.store(
        std::uint64_t {static_cast<std::uint32_t>(code)} << 32 |
            std::uint64_t {static_cast<std::uint8_t>(call)} << 16 |
            std::uint64_t {static_cast<std::uint8_t>(category)} << 8 |
            static_cast<std::uint8_t>(mode),
        std::memory_order_relaxed);
    detail::noteSound(detail::soundRefused, 0);
}

[[nodiscard]] inline SoundFigures soundFigures() noexcept
{
    const std::uint64_t now = detail::soundClockMs();
    const auto load = [](const std::atomic<std::uint64_t>& word) {
        return word.load(std::memory_order_relaxed);
    };
    SoundFigures figures;
    const std::uint64_t asked = load(detail::soundAsked);
    figures.askedSeconds = detail::soundAge(asked, now);
    figures.otherHolds = (asked & 1) != 0;
    figures.otherHeard = (asked & 2) != 0;
    const std::uint64_t began = load(detail::soundBegan);
    const std::uint64_t ended = load(detail::soundEnded);
    figures.beganSeconds = detail::soundAge(began, now);
    if (ended != 0) {
        figures.endedSeconds = detail::soundAge(ended, now);
        figures.resumeAdvised = (ended & 1) != 0;
    }
    for (std::size_t stream = 0; stream < soundOutputs; ++stream) {
        const std::uint64_t word = load(detail::soundOutput[stream]);
        figures.outputs[stream] = {static_cast<SoundOutput>(word & 0xff),
            detail::soundAge(word, now)};
    }
    figures.refusedSeconds =
        detail::soundAge(load(detail::soundRefused), now);
    const std::uint64_t call = load(detail::soundRefusedCall);
    figures.code = static_cast<std::int32_t>(call >> 32);
    figures.call = static_cast<SoundCall>(call >> 16 & 0xff);
    figures.category = static_cast<SoundCategory>(call >> 8 & 0xff);
    figures.mode = static_cast<SoundMode>(call & 0xff);
    return figures;
}

} // namespace uml::platform
