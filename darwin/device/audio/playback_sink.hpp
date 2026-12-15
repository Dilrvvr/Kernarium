// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "audio_background.hpp"
#include "period_clock.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>

namespace uml::audio {

struct PlaybackParameters final {
    std::uint32_t bufferBytes {};
    std::uint32_t periodBytes {};
    std::uint32_t sampleRate {};
    std::uint8_t channels {};
    std::uint8_t bytesPerSample {};
};

/* What became of a period the sink had accepted. */
enum class PlaybackOutcome : std::uint8_t {
    // The output consumed it, or a muted sink completed it on the schedule
    // the output would have kept.
    played,
    // The output dropped it unplayed: a route change, a fault or a release.
    // The device keeps the guest's playback clock steady by completing it on
    // its own period clock instead.
    discarded,
    // The sink could not handle it.
    failed,
};

struct PlaybackCompletion final {
    std::uint64_t requestId {};
    // How long the period's sound still takes to be heard once it completes,
    // in bytes of the stream: the Virtio sound status's device latency. The
    // guest adds it to the periods it still has queued, so it never counts
    // them; it is 0 for a period nothing plays.
    std::uint32_t latencyBytes {};
    PlaybackOutcome outcome {PlaybackOutcome::played};
};

enum class PlaybackEnqueueResult : std::uint8_t {
    // No slot is free; offer the period again when a completion arrives.
    retry,
    // The sink owns the period and completes it through takeCompletion().
    accepted,
    // The output cannot play now (it faulted, or there is none). The sink
    // holds nothing; the device completes the period on its period clock and
    // drops the data, so the guest still sees a device that plays in real
    // time.
    discarded,
    // The request itself is invalid.
    failed,
};

/* The host's audio output. The sink signals the device's `Waker` whenever it
 * has a completion or a notification to handle; the transport worker then
 * calls handleEvents() and takes the completions. */
class PlaybackSink {
public:
    virtual ~PlaybackSink() = default;

    [[nodiscard]] virtual bool configure(
        const PlaybackParameters& parameters) = 0;
    [[nodiscard]] virtual bool prepare() = 0;
    // A start of an already running healthy output preserves scheduled sound.
    [[nodiscard]] virtual bool start() = 0;
    virtual void stop() noexcept = 0;
    virtual void release() noexcept = 0;
    virtual void reset() noexcept = 0;
    [[nodiscard]] virtual PlaybackEnqueueResult enqueue(
        std::uint64_t requestId,
        std::span<const std::uint8_t> pcm) = 0;
    virtual void handleEvents() = 0;
    /* Called by the device at the end of each call into it, with the
     * generation of the host's hold when one is on: whether the output has
     * applied that hold and holds nothing the hold must wait for (no claim on
     * the audio session, no thread taking one). An output that holds nothing
     * ever is always quiet. */
    [[nodiscard]] virtual bool quietUnderHold(
        std::uint64_t generation) noexcept
    {
        (void)generation;
        return true;
    }
    [[nodiscard]] virtual bool takeCompletion(
        PlaybackCompletion& completion) = 0;
    /* The media cushion (media_cushion.hpp). The device completes some
     * periods before the output has consumed them, so that the output has to
     * hold more periods than the guest's buffer does. A sink that holds
     * nothing needs none of it.
     *
     * Makes room for `periods` more periods than the guest's buffer holds;
     * false when it cannot, and the device then builds no cushion. Asked
     * again after every configure(). */
    [[nodiscard]] virtual bool reserve(std::size_t periods)
    {
        (void)periods;
        return true;
    }
    /* The period of that request was completed early: its sound is the
     * cushion, and a sink that stops its output (for a host that holds the
     * guest) keeps it for when the output plays again. */
    virtual void markAhead(std::uint64_t requestId) noexcept
    {
        (void)requestId;
    }
    /* The person paused the guest's media from the host: the player pauses and
     * keeps what it holds, or plays on. */
    virtual void hold(bool held) noexcept { (void)held; }
    /* Drops all the sound the sink holds (a seek, a skip, a track change).
     * Every period it held is back, discarded, through takeCompletion() before
     * this returns, whether or not the device had completed it. */
    virtual void flushQueued() noexcept {}
    /* How long the sound the output consumes still takes to be heard, in
     * bytes of the stream (what a played completion reports). */
    [[nodiscard]] virtual std::uint32_t outputLatencyBytes() const noexcept
    {
        return 0;
    }
};

/* Which of the guest's two playback streams an output plays. */
enum class PlaybackOutput : std::uint8_t {
    first,
    second,
};

/* The Apple output; `waker` is the device's. `background`, when given, sets
 * the output's mode in the background. Each output is a player of its own on
 * the host's audio route (an engine, a client of the audio session), so that
 * the system mixes them: the first behaves as the device's one output always
 * did. */
[[nodiscard]] std::unique_ptr<PlaybackSink> makeApplePlaybackSink(
    std::shared_ptr<const Waker> waker,
    std::shared_ptr<AudioBackground> background = {},
    PlaybackOutput output = PlaybackOutput::first);

/* An output that plays nothing: every period is discarded, and the device
 * completes it at the rate real playback would. For runs that must be silent,
 * such as a conformance campaign on a desk. */
[[nodiscard]] std::unique_ptr<PlaybackSink> makeNullPlaybackSink();

} // namespace uml::audio
