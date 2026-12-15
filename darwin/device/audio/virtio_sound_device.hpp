// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "audio_background.hpp"
#include "capture_source.hpp"
#include "media_cushion.hpp"
#include "period_clock.hpp"
#include "playback_sink.hpp"
#include "protocol.hpp"
#include "vhost_user_device.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <vector>

namespace uml::audio {

/* Makes the output of the second playback stream, when the guest first sets
 * that stream up. */
using PlaybackSinkFactory = std::function<std::unique_ptr<PlaybackSink>()>;

/* The guest's sound device: two playback streams (stream 0 and stream 2) and
 * one capture stream (stream 1) in one function group. Each playback stream
 * has an output of its own, and the host mixes them: the first for the guest's
 * low-latency output, the second for another that plays at the same time. A
 * guest that opens only the first behaves as it did when the device had no
 * other: the second output does not exist until the guest sets its stream up
 * (and again only after a reset), so that it takes no part in the audio
 * session before then. */
class VirtioSoundDevice final : public uml::virtio::VhostUserDevice {
public:
    /* `sink` plays stream 0; `secondSink` makes the output that plays stream
     * 2, when the guest first sets that stream up after the device was made or
     * reset (the output is dropped at a reset). `clock` is the one the sinks
     * signal their completions on. `background`, when given, is told how the
     * guest's playback goes (see ActivityEvent) and wakes the clock when the
     * host sets its mode. */
    VirtioSoundDevice(
        std::unique_ptr<PlaybackSink> sink,
        PlaybackSinkFactory secondSink,
        std::unique_ptr<CaptureSource> capture,
        std::shared_ptr<PeriodClock> clock,
        std::shared_ptr<AudioBackground> background = {});
    ~VirtioSoundDevice() override;

    [[nodiscard]] const char* name() const noexcept override;
    [[nodiscard]] std::uint64_t features() const noexcept override;
    [[nodiscard]] std::size_t queueCount() const noexcept override;
    [[nodiscard]] std::vector<std::uint8_t> configuration() const override;
    void writeConfiguration(
        std::uint32_t offset,
        std::uint32_t flags,
        std::span<const std::uint8_t> bytes) override;
    [[nodiscard]] uml::virtio::VhostUserQueueResult processQueue(
        std::uint32_t index,
        std::uint64_t requestId,
        std::span<const std::uint8_t> request,
        std::size_t responseCapacity) override;
    void reset() noexcept override;
    // Starting the output takes tens of milliseconds on the host.
    [[nodiscard]] bool answersKicksBeforeRunning() const noexcept override;
    [[nodiscard]] int eventDescriptor() const noexcept override;
    void drainEventSource() override;
    [[nodiscard]] bool takeQueueCompletion(
        uml::virtio::VhostUserQueueCompletion& completion) override;

private:
    /* A call into the device, which the host's hold on the guest does not stop
     * the device's thread in: the device is busy for its length, and at its
     * end tells the hub whether the output has applied the hold. */
    class Call final {
    public:
        explicit Call(const VirtioSoundDevice& device) noexcept
            : device_(device)
            , busy_(device.background_)
        {
        }
        Call(const Call&) = delete;
        Call& operator=(const Call&) = delete;
        ~Call() { device_.endCall(); }

    private:
        const VirtioSoundDevice& device_;
        AudioBackground::HoldBusy busy_;
    };

    void endCall() const noexcept;

    enum class StreamState : std::uint8_t {
        unconfigured,
        configured,
        prepared,
        running,
        stopped,
        released,
    };

    [[nodiscard]] uml::virtio::VhostUserQueueResult processControl(
        std::span<const std::uint8_t> request,
        std::size_t responseCapacity);
    [[nodiscard]] uml::virtio::VhostUserQueueResult processTransmit(
        std::uint64_t requestId,
        std::span<const std::uint8_t> request,
        std::size_t responseCapacity);
    [[nodiscard]] uml::virtio::VhostUserQueueResult processCaptureControl(
        std::uint32_t code,
        std::span<const std::uint8_t> request,
        std::size_t responseCapacity);
    [[nodiscard]] uml::virtio::VhostUserQueueResult processReceive(
        std::span<const std::uint8_t> request,
        std::size_t responseCapacity);

    // A period the sink could not play, completed on the period clock.
    struct PacedTransfer final {
        std::uint64_t requestId {};
        // Meaningful while the stream runs; a stopped stream holds its
        // periods and times them again when it starts.
        ClockTime due {};
        bool timed {};
    };

    // The silence count of a stream: the frames of digital silence in a row,
    // the part of a frame the idle time in them holds beyond the whole
    // frames (in a billionth of a frame), and whether the stream last counted
    // SILENT or SOUND. An audible period leaves nothing of it.
    struct SilenceTally final {
        std::uint64_t frames {};
        std::uint64_t carry {};
        ActivityEvent level {ActivityEvent::sound};
    };

    // The periods handed in while a stream only prepared, as the start
    // replays them against the count the stream starts with, which is not
    // known until then: the output's silence may change in between. Every one
    // has the stream's period length, so what is left of them is the silent
    // frames before the first audible period, and from that period on the
    // count they leave (from a fresh sound count) and the level changes they
    // make, which alternate. The output may give periods back before the
    // start, so no bound of the periods outstanding bounds the periods
    // accepted, and no record of each one could keep them all.
    struct PreparedPeriods final {
        bool any {};
        // Frames of digital silence before the first audible period, or all
        // of them when none came.
        std::uint64_t leadFrames {};
        bool audible {};
        // The count after the first audible period and what followed it, and
        // the level changes that made, the first of them to silent.
        SilenceTally after;
        std::size_t changes {};
        std::size_t periods {};
    };

    // The requests of periods the device completes itself, paced or
    // released. Nothing of theirs is heard after they complete, so their
    // status reports no latency. A paced period went through its time; a
    // released one never played.
    struct ReadyTransfer final {
        std::uint64_t requestId {};
        // What the status reports: 0 for a period nothing plays, and for a
        // media stream with a cushion the sound still ahead of it.
        std::uint32_t latencyBytes {};
    };

    /* One of the guest's two playback streams: its output, its state and its
     * parameters, its pacing, its silence count and the periods it holds. The
     * streams share the device's clock, its capture stream and the output's
     * published state (the pair of the stream's state and the silence). */
    struct PlaybackStream final {
        // The stream's output. A stream whose output is made when the guest
        // first sets it up (`make`) has one that plays nothing and is never
        // asked for anything until then, and again after a reset; `idle`
        // holds whichever of the two is not in use.
        std::unique_ptr<PlaybackSink> sink;
        std::unique_ptr<PlaybackSink> idle;
        PlaybackSinkFactory make;
        bool made {};
        StreamState state {StreamState::unconfigured};
        PlaybackParameters parameters {};
        // Frames of digital silence the guest gave the running stream in a
        // row, and frames' worth of the host's time in which it was given
        // nothing, across the streams it ran; the part of a frame the idle
        // time counted so far holds beyond the whole frames is the carry. Only
        // a device reset clears them.
        SilenceTally tally;
        // The running stream's idle time, on the host's clock: the time the
        // periods the guest gave it cover (up to its buffer's worth ahead of
        // now) ends at `fedUntil`, and the time up to `settledAt` is counted.
        // The time after both is idle. `holdSeen` is the host's hold as the
        // last count found it. A stopped stream keeps what its periods still
        // cover in `coverLeft` for its start.
        ClockTime settledAt {};
        ClockTime fedUntil {};
        std::chrono::nanoseconds coverLeft {};
        AudioBackground::Hold holdSeen {};
        PreparedPeriods prepared;
        // Transfers handed to the sink, or held for pacing, whose completions
        // have not been taken. Their buffers belong to the stream's current
        // configuration, so new parameters are refused until they come back,
        // as Linux itself does.
        std::size_t deferredTransfers {};
        // While the sink cannot play, the device completes playback on the
        // period clock and drops the data. The guest's playback pointer
        // follows its completions, so completing at once would drain it in no
        // time and underrun every write.
        std::deque<PacedTransfer> paced;
        std::deque<ReadyTransfer> ready;
        // When the paced data queued so far would finish playing.
        ClockTime playHead {};
        // The media cushion (media_cushion.hpp): a media stream's account of
        // the periods it completed before the output consumed them. It counts
        // only while the application has set a depth.
        MediaCushion cushion;
        // The stream is a media stream and the application set a depth.
        bool cushionCapable {};
        // Periods beyond the guest's buffer the sink was asked to hold.
        std::size_t reserved {};
        // The application's hold of the guest's media is applied to the sink,
        // and to the periods the device paces itself, which stand still from
        // `heldAt` until the hold ends.
        bool holdApplied {};
        ClockTime heldAt {};
        // The guest stopped, or released, a stream whose sink still plays
        // the cushion out: the sink is stopped, or released, once it has.
        bool stopDeferred {};
        bool releaseDeferred {};
        // The sink keeps the sound for Play and the guest's next stream can
        // adopt it without setting the sink up again.
        bool heldRelease {};
        bool adopted {};
        // A period of the stream was left on the guest's ring until its START
        // (the transport offers it again when the device wakes it).
        bool awaitsStart {};
        // The kept-tail console episode.
        bool keptSoundReported {};
        // A late keep can retain the tail without a deadline.
        ClockTime heldReleaseDeadline {ClockTime::max()};
        // The hub's flush generation this stream has acted on.
        std::uint64_t flushesSeen {};
        // The cushion's level as the console last said it: its state, and
        // when it was said.
        std::uint8_t cushionReported {};
        std::uint16_t keptPeriodsPlayed {};
        std::uint16_t keptPeriodsDiscarded {};
        ClockTime cushionReportedAt {};
    };

    [[nodiscard]] static std::optional<std::size_t> playbackIndex(
        std::uint32_t streamId) noexcept;
    [[nodiscard]] static std::chrono::nanoseconds playbackPeriod(
        const PlaybackStream& stream) noexcept;
    void pace(PlaybackStream& stream, std::uint64_t requestId);

    // The media cushion. Which streams have one, and what it is doing, is
    // read from the hub's levels at every turn (syncCushion); the guest's
    // completions then follow media_cushion.hpp.
    [[nodiscard]] static bool mediaStream(const PlaybackStream& stream) noexcept;
    void syncCushion(ClockTime now);
    void syncCushion(PlaybackStream& stream, ClockTime now);
    // Completes the periods the cushion owes now into the stream's ready
    // list, and ends a play-out that has played out.
    void settleCushion(PlaybackStream& stream, ClockTime now);
    // One console line on the cushion's level when its state changes, and
    // every two seconds while it builds or drains.
    void reportCushion(PlaybackStream& stream, ClockTime now);
    // What the status of a completion reports while `ahead` periods are ahead.
    [[nodiscard]] std::uint32_t cushionLatency(
        const PlaybackStream& stream, std::size_t ahead, bool played) const noexcept;
    // The hold of the media begins or ends for the periods the device paces:
    // the time of the hold passes for nothing.
    void holdPaced(PlaybackStream& stream, bool held, ClockTime now);
    // The guest's stream ended while the host held the media: its sound stays
    // for the Play.
    void keepHeldSound(PlaybackStream& stream, ClockTime deadline) noexcept;
    static void reportKeptSoundEnd(PlaybackStream& stream, const char* reason,
        std::size_t periods) noexcept;
    // Drops the cushion, and the sound the sink holds.
    void flushCushion(PlaybackStream& stream, ClockTime now);
    // Takes the sink's completions after it dropped what it held.
    void swallowSinkCompletions(PlaybackStream& stream, ClockTime now);
    // Whether the guest's completion for what the sink reported is owed; sets
    // what it reports.
    [[nodiscard]] bool sinkCompletion(
        PlaybackStream& stream,
        const PlaybackCompletion& playback,
        ClockTime now,
        std::uint32_t& latencyBytes,
        PlaybackOutcome& outcome);
    // Completes the periods the cushion let go into the stream's ready list.
    void queueEarlyCompletions(
        PlaybackStream& stream,
        const std::vector<MediaCushion::Completion>& completions);
    // The periods the sink holds that the guest was told are played.
    [[nodiscard]] static bool retainsSound(const PlaybackStream& stream) noexcept;
    [[nodiscard]] static std::size_t aheadInSink(
        const PlaybackStream& stream) noexcept;
    [[nodiscard]] static std::size_t outstandingInSink(
        const PlaybackStream& stream) noexcept;
    // A release of a stream the cushion counts: the periods the device times
    // itself end, the rest complete at once and play out.
    void releaseCushion(PlaybackStream& stream);
    // The sink was stopped, or released, behind the guest's stop: it is now.
    void finishPlayout(PlaybackStream& stream) noexcept;
    // A stream that is set up, prepared or reset ends its play-out at once.
    void abandonPlayout(PlaybackStream& stream, ClockTime now);
    void timePacedTransfers(PlaybackStream& stream);
    void releasePacedTransfers(ClockTime now);
    [[nodiscard]] bool takeStreamCompletion(
        PlaybackStream& stream,
        uml::virtio::VhostUserQueueCompletion& completion);
    [[nodiscard]] std::chrono::nanoseconds capturePeriod() const noexcept;
    void advanceCapture(ClockTime now);
    void rearmClock();
    void announce(ActivityEvent event, int detail = 0) noexcept;
    // How many periods the guest may have outstanding: its buffer's worth.
    [[nodiscard]] static std::size_t outstandingLimit(
        const PlaybackStream& stream) noexcept;

    // The output's state is one pair for both streams. The stream half is
    // the most active stream's: started while either runs, else stopped while
    // either is stopped, else released. The silence half is SOUND from the
    // first audible period of any running stream, and SILENT once every
    // running stream has counted its minute (see the README); only a running
    // stream's audible period ends it, and a stream that starts while the
    // output is silent joins the silence.
    [[nodiscard]] bool anyRunning() const noexcept;
    // Whether any stream is live: running, prepared or stopped.
    [[nodiscard]] bool anyLive() const noexcept;
    // Whether a stream runs and every running stream's count is silent.
    [[nodiscard]] bool runningSilent() const noexcept;
    // Folds `frames` frames, silent or audible, into a count; true when the
    // level changed.
    [[nodiscard]] bool fold(
        SilenceTally& tally, bool silent, std::uint64_t frames) const noexcept;
    // Folds frames into the stream's count and publishes the level change it
    // makes.
    void applySilence(
        PlaybackStream& stream, bool silent, std::uint64_t frames) noexcept;
    // The stream's level has changed: publishes what the output's silence
    // becomes.
    void levelChanged(const PlaybackStream& stream) noexcept;
    // A running stream left (stopped, released or reset): the silence of the
    // streams still running may be all that is left of the output's.
    void settleLevel() noexcept;
    // The count a stream starts with: its own when it agrees with the output's
    // silence, the silence the output is in when the stream is not in it yet
    // (only its own audible period ends it), and a fresh count when the output
    // is sound and the stream's own is silent (an audible period anywhere
    // restarts the minute).
    [[nodiscard]] SilenceTally entryTally(
        const PlaybackStream& stream) const noexcept;
    // Replays the periods handed in while the stream prepared, in their
    // order, against the count it starts with.
    void replayPrepared(
        PlaybackStream& stream, const PreparedPeriods& prepared) noexcept;
    // One period the guest gave a running stream, silent or not (the silence
    // count and the pair the output publishes), and the time it covers.
    void countGiven(PlaybackStream& stream, bool silent) noexcept;
    // Counts into the silence the host's time in which the running stream was
    // given nothing, from the last time it was counted to `now`; for each
    // stream.
    void settleIdle(ClockTime now) noexcept;
    void settleIdle(PlaybackStream& stream, ClockTime now) noexcept;
    // One span of that time in frames; less than a frame is carried over.
    void countIdle(PlaybackStream& stream, std::chrono::nanoseconds span) noexcept;
    // When the running stream's idle time reaches the minute, if it is given
    // nothing more; none while it does not run or its count is silent.
    [[nodiscard]] std::optional<ClockTime> silenceDeadline(
        const PlaybackStream& stream) const noexcept;
    // One period the guest handed in while the stream only prepared.
    void countPrepared(PlaybackStream& stream, bool silent) noexcept;
    // The periods handed in while prepared are dropped: a release, new
    // parameters or a reset ends the stream they were for.
    static void dropPreparedPeriods(PlaybackStream& stream) noexcept
    {
        stream.prepared = {};
    }
    [[nodiscard]] uml::virtio::VhostUserQueueResult processPlaybackControl(
        PlaybackStream& stream,
        std::uint32_t code,
        std::span<const std::uint8_t> request,
        std::size_t responseCapacity);

    // First, so that it is destroyed last: the device's teardown is busy from
    // the first statement of its destructor to the end of it.
    AudioBackground::TeardownBusy teardown_;
    // The two playback streams, in the order of their ids.
    std::array<PlaybackStream, protocol::playbackStreamCount> playback_;
    std::unique_ptr<CaptureSource> capture_;
    std::shared_ptr<PeriodClock> clock_;
    std::shared_ptr<AudioBackground> background_;
    // The pair the device published last: the output's state and silence.
    ActivityEvent streamActivity_ {ActivityEvent::released};
    ActivityEvent silenceActivity_ {ActivityEvent::sound};

    // The capture stream. While it runs, the device credits one period of
    // real time per period, and each receive buffer completes once a period
    // is credited, filled from the capture source and zero-padded. The
    // credit is capped at the stream's buffer, as a recorder's would be: a
    // guest that falls behind loses the oldest audio.
    StreamState captureState_ {StreamState::unconfigured};
    CaptureParameters captureParameters_ {};
    std::uint32_t captureBufferBytes_ {};
    std::uint32_t captureCredit_ {};
    ClockTime captureNextTick_ {};
    // The deadline the clock is armed for, cleared when it signals.
    std::optional<ClockTime> armed_;
};

} // namespace uml::audio
