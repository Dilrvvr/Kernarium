// SPDX-License-Identifier: GPL-2.0-or-later

#include "virtio_sound_device.hpp"

#include "pcm_silence.hpp"
#include "protocol.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <utility>

namespace uml::audio {
namespace {

using uml::virtio::fromBytes;
using uml::virtio::toBytes;

[[nodiscard]] uml::virtio::VhostUserQueueResult complete(
    std::vector<std::uint8_t> response)
{
    return {
        .action = uml::virtio::VhostUserQueueAction::complete,
        .response = std::move(response),
    };
}

[[nodiscard]] uml::virtio::VhostUserQueueResult status(
    protocol::Status value,
    std::size_t responseCapacity)
{
    if (responseCapacity < sizeof(protocol::Header))
        return complete({});
    return complete(toBytes(protocol::Header {
        .code = static_cast<std::uint32_t>(value),
    }));
}

/* The parameters a stream of `minimumChannels` to `maximumChannels` accepts:
 * 48 kHz signed 16-bit frames, whole periods in a buffer of at most 256. */
[[nodiscard]] bool supportedParameters(
    const protocol::PcmSetParameters& parameters,
    std::uint8_t minimumChannels,
    std::uint8_t maximumChannels) noexcept
{
    return parameters.bufferBytes != 0 && parameters.periodBytes != 0 &&
        parameters.bufferBytes <= protocol::maximumBufferBytes &&
        parameters.bufferBytes % parameters.periodBytes == 0 &&
        parameters.bufferBytes / parameters.periodBytes <=
            protocol::maximumPeriods &&
        parameters.channels >= minimumChannels &&
        parameters.channels <= maximumChannels &&
        parameters.periodBytes %
                (parameters.channels * protocol::bytesPerSample) == 0 &&
        parameters.features == 0 &&
        parameters.format == protocol::PcmFormat::signed16 &&
        parameters.rate == protocol::PcmRate::rate48000 &&
        parameters.padding == 0;
}

/* A request for `count` consecutive entries of `entrySize` bytes each, of
 * `available` entries, all of which exist. */
[[nodiscard]] bool validQuery(
    const protocol::QueryInfo& query,
    std::size_t entrySize,
    std::uint32_t available) noexcept
{
    return query.count != 0 && query.startId < available &&
        query.count <= available - query.startId &&
        query.size == entrySize;
}

/* The idle count is exact: a span of time is that many nanoseconds times the
 * output's rate in units, and a frame is a billion of them. */
constexpr std::uint64_t unitsPerFrame = 1'000'000'000;

// The shortest wait the clock is asked for. A guest that chooses periods
// shorter than this is served in batches rather than woken for each one.
constexpr auto minimumWake = std::chrono::microseconds(250);

/* A guest waits for the answer to a control message, and one that comes late
 * can cost it the stream: say which one it was. */
void reportSlowAnswer(
    std::span<const std::uint8_t> request, ClockTime::duration taken) noexcept
{
    constexpr auto slow = std::chrono::milliseconds {300};
    if (taken < slow || request.size() < sizeof(protocol::Header))
        return;
    std::fprintf(stderr, "Audio: control message 0x%04x answered after %lld ms\n",
        fromBytes<protocol::Header>(request).code,
        static_cast<long long>(
            std::chrono::duration_cast<std::chrono::milliseconds>(taken).count()));
}

} // namespace

VirtioSoundDevice::VirtioSoundDevice(
    std::unique_ptr<PlaybackSink> sink,
    PlaybackSinkFactory secondSink,
    std::unique_ptr<CaptureSource> capture,
    std::shared_ptr<PeriodClock> clock,
    std::shared_ptr<AudioBackground> background)
    : teardown_(background)
    , capture_(std::move(capture))
    , clock_(std::move(clock))
    , background_(std::move(background))
{
    if (!sink || !secondSink) {
        throw std::invalid_argument(
            "Virtio Sound requires a playback sink for each stream");
    }
    playback_[0].sink = std::move(sink);
    // The second stream's output is made when the guest first sets the stream
    // up: until then nothing of it exists to claim the audio session.
    playback_[1].sink = makeNullPlaybackSink();
    playback_[1].make = std::move(secondSink);
    if (!capture_)
        throw std::invalid_argument("Virtio Sound requires a capture source");
    if (!clock_)
        throw std::invalid_argument("Virtio Sound requires a period clock");
    if (background_) {
        for (auto& stream : playback_)
            stream.flushesSeen = background_->cushionFlushes();
        background_->setWaker(clock_);
        // A new device holds no claim and has no thread that could take one,
        // so a hold in force is applied as it stands.
        if (const auto hold = background_->hold(); hold.on)
            background_->acknowledgeHold(hold.generation);
    }
}

VirtioSoundDevice::~VirtioSoundDevice()
{
    teardown_.arm();
    if (background_)
        background_->clearWaker(clock_.get());
    // The clock's one deadline may be the device's (the minute's end, a paced
    // period); nothing is left to serve it.
    clock_->cancel();
}

/* At the end of every call into the device: a hold in force is acknowledged
 * when the output has applied it. */
void VirtioSoundDevice::endCall() const noexcept
{
    if (!background_)
        return;
    const auto hold = background_->hold();
    if (!hold.on)
        return;
    // Both outputs have applied the hold, and neither holds a claim.
    for (const auto& stream : playback_) {
        if (!stream.sink->quietUnderHold(hold.generation))
            return;
    }
    background_->acknowledgeHold(hold.generation);
}

bool VirtioSoundDevice::answersKicksBeforeRunning() const noexcept
{
    const Call call(*this);
    return true;
}

/* Publishes the output's state, then reports the event: the application that
 * hears a hint and asks for the state gets at least what the hint says. */
void VirtioSoundDevice::announce(ActivityEvent event, int detail) noexcept
{
    if (!background_)
        return;
    switch (event) {
    case ActivityEvent::started:
    case ActivityEvent::stopped:
    case ActivityEvent::released:
        streamActivity_ = event;
        break;
    case ActivityEvent::silent:
    case ActivityEvent::sound:
        silenceActivity_ = event;
        break;
    default:
        break;
    }
    background_->publishActivity({streamActivity_, silenceActivity_});
    background_->report(event, detail);
}

std::size_t VirtioSoundDevice::outstandingLimit(
    const PlaybackStream& stream) noexcept
{
    if (stream.parameters.periodBytes == 0)
        return 0;
    return std::max<std::size_t>(
        1, stream.parameters.bufferBytes / stream.parameters.periodBytes);
}

bool VirtioSoundDevice::anyRunning() const noexcept
{
    return std::any_of(playback_.begin(), playback_.end(),
        [](const PlaybackStream& stream) {
            return stream.state == StreamState::running;
        });
}

bool VirtioSoundDevice::anyLive() const noexcept
{
    return std::any_of(playback_.begin(), playback_.end(),
        [](const PlaybackStream& stream) {
            return stream.state == StreamState::running ||
                stream.state == StreamState::prepared ||
                stream.state == StreamState::stopped;
        });
}

bool VirtioSoundDevice::runningSilent() const noexcept
{
    bool running = false;
    for (const auto& stream : playback_) {
        if (stream.state != StreamState::running)
            continue;
        if (stream.tally.level != ActivityEvent::silent)
            return false;
        running = true;
    }
    return running;
}

bool VirtioSoundDevice::fold(
    SilenceTally& tally, bool silent, std::uint64_t frames) const noexcept
{
    if (!silent) {
        tally.frames = 0;
        tally.carry = 0;
        if (tally.level != ActivityEvent::silent)
            return false;
        tally.level = ActivityEvent::sound;
        return true;
    }
    if (tally.level == ActivityEvent::silent)
        return false;
    tally.frames += frames;
    if (tally.frames < silenceFrames)
        return false;
    tally.level = ActivityEvent::silent;
    return true;
}

void VirtioSoundDevice::applySilence(
    PlaybackStream& stream, bool silent, std::uint64_t frames) noexcept
{
    if (fold(stream.tally, silent, frames))
        levelChanged(stream);
}

/* The output's silence follows its streams' counts. A stream's audible period
 * ends it at once, whichever stream gave it; it is said once the streams that
 * run have all counted their minute, so that a stream that plays is never
 * called silent because the other one is. The silence the output says stays
 * through the time no stream runs. */
void VirtioSoundDevice::levelChanged(const PlaybackStream& stream) noexcept
{
    if (stream.tally.level == ActivityEvent::sound) {
        if (silenceActivity_ == ActivityEvent::silent)
            announce(ActivityEvent::sound);
        return;
    }
    if (silenceActivity_ == ActivityEvent::sound && runningSilent())
        announce(ActivityEvent::silent);
}

void VirtioSoundDevice::settleLevel() noexcept
{
    if (silenceActivity_ == ActivityEvent::sound && runningSilent())
        announce(ActivityEvent::silent);
}

/* The count a stream that starts begins from. The output's silence is the one
 * the guest hears, so the stream agrees with it: a stream that starts while
 * the output is silent joins the silence, and only its own audible period ends
 * it, as with the one stream the output had; a stream whose own count is
 * silent that starts while the output is sound starts a fresh count, since an
 * audible period anywhere restarts the minute. With one stream its count is
 * always the output's, and nothing changes. */
VirtioSoundDevice::SilenceTally VirtioSoundDevice::entryTally(
    const PlaybackStream& stream) const noexcept
{
    if (silenceActivity_ == ActivityEvent::silent &&
        stream.tally.level != ActivityEvent::silent) {
        return {.frames = silenceFrames, .carry = 0,
            .level = ActivityEvent::silent};
    }
    if (silenceActivity_ == ActivityEvent::sound &&
        stream.tally.level == ActivityEvent::silent) {
        return {.frames = 0, .carry = 0, .level = ActivityEvent::sound};
    }
    return stream.tally;
}

/* The periods handed in while the stream prepared reach it as the running
 * count would fold them: the silent frames before the first audible period
 * first, against the count the stream starts with (which only the start knows:
 * the output's silence may have changed since the first of them came), then
 * that period, then the level changes the rest of them made, in their order. */
void VirtioSoundDevice::replayPrepared(
    PlaybackStream& stream, const PreparedPeriods& prepared) noexcept
{
    if (!prepared.any)
        return;
    if (prepared.leadFrames != 0 &&
        fold(stream.tally, true, prepared.leadFrames))
        levelChanged(stream);
    if (!prepared.audible)
        return;
    if (fold(stream.tally, false, 0))
        levelChanged(stream);
    auto level = ActivityEvent::sound;
    for (std::size_t index = 0; index < prepared.changes; ++index) {
        level = level == ActivityEvent::silent ? ActivityEvent::sound
                                               : ActivityEvent::silent;
        stream.tally.level = level;
        levelChanged(stream);
    }
    stream.tally = prepared.after;
}

/* Counts one period the guest gave a running stream, and says so once a minute
 * of digital silence has passed, and again when sound returns. The silence is a
 * fact of the output, not of one stream: the minute accumulates across the
 * streams the guest runs one after the other (one that is stopped, released and
 * opened again does not restart it), an audible period on any stream ends it,
 * and only a device reset starts the count over. Streams that run together each
 * count their own minute, and the output is silent when they all have. A
 * period counts when the guest gives it to the running stream, whatever the
 * output does with it after; the periods handed in while the stream only
 * prepared count in their order when it starts. The period also covers its own
 * length of the stream's time, up to the buffer's worth ahead of now, so that
 * the time after it is the only time in which the stream was given nothing. */
void VirtioSoundDevice::countGiven(PlaybackStream& stream, bool silent) noexcept
{
    if (!background_)
        return;
    const auto now = clock_->now();
    // The time with nothing given until this period is counted first: the
    // minute it completes is said before the sound that follows it.
    settleIdle(stream, now);
    applySilence(stream, silent,
        stream.parameters.periodBytes / protocol::frameBytes);
    const auto period = playbackPeriod(stream);
    stream.fedUntil = std::min(
        std::max(stream.fedUntil, now) + period,
        now + period * static_cast<std::int64_t>(outstandingLimit(stream)));
    rearmClock();
}

void VirtioSoundDevice::settleIdle(ClockTime now) noexcept
{
    for (auto& stream : playback_)
        settleIdle(stream, now);
}

/* The time in which a running stream is given nothing counts toward the same
 * minute as digital silence, frame for frame, on the host's monotonic clock:
 * from the end of the time the given periods cover (or the last time counted,
 * whichever is later) to now. The host's hold on the guest stops it, and the
 * time the hold lasts is not counted: a hold that begins is first seen by the
 * count that finds it on, which counts the time up to that moment, and the
 * time from then to the hold's end is dropped. A hold the device never saw on
 * costs the time since the count before it, and every call into the device
 * counts at its start, so that is at most one call. */
void VirtioSoundDevice::settleIdle(PlaybackStream& stream, ClockTime now) noexcept
{
    if (!background_ || stream.state != StreamState::running)
        return;
    const auto hold = background_->hold();
    const bool begins = hold.on && !stream.holdSeen.on &&
        hold.generation == stream.holdSeen.generation + 1;
    const bool held = hold.on || stream.holdSeen.on ||
        hold.generation != stream.holdSeen.generation;
    stream.holdSeen = hold;
    if (held && !begins) {
        // The held time passes for nothing, and the time the given periods
        // still cover waits through it.
        if (stream.fedUntil > stream.settledAt)
            stream.fedUntil += now - stream.settledAt;
        stream.settledAt = std::max(stream.settledAt, now);
        return;
    }
    const auto from = std::max(stream.settledAt, stream.fedUntil);
    // Covered by the given periods, or counted below: the time is accounted
    // for, and a hold that begins here starts from this moment.
    stream.settledAt = std::max(stream.settledAt, now);
    if (now <= from)
        return;
    countIdle(stream,
        std::chrono::duration_cast<std::chrono::nanoseconds>(now - from));
}

/* Counts a span of idle time in frames. What is less than a frame is carried
 * to the next count, so that no pattern of short spans loses any time. More
 * than the minute saturates the count, and the rest is dropped. */
void VirtioSoundDevice::countIdle(
    PlaybackStream& stream, std::chrono::nanoseconds span) noexcept
{
    span = std::min(span, std::chrono::nanoseconds(std::chrono::minutes(2)));
    const auto units = stream.tally.carry +
        static_cast<std::uint64_t>(span.count()) * protocol::sampleRate;
    stream.tally.carry = units % unitsPerFrame;
    applySilence(stream, true, units / unitsPerFrame);
}

std::optional<ClockTime> VirtioSoundDevice::silenceDeadline(
    const PlaybackStream& stream) const noexcept
{
    // While the host holds the guest nothing counts, and the end of the hold
    // wakes the device.
    if (!background_ || stream.state != StreamState::running ||
        stream.tally.level == ActivityEvent::silent ||
        background_->hold().on) {
        return std::nullopt;
    }
    const auto remaining = silenceFrames > stream.tally.frames
        ? silenceFrames - stream.tally.frames
        : 0;
    const auto missing = remaining * unitsPerFrame;
    const auto units =
        missing > stream.tally.carry ? missing - stream.tally.carry : 0;
    // Rounded up, so that a wake on the deadline finds all of it past.
    return std::max(stream.settledAt, stream.fedUntil) +
        std::chrono::nanoseconds(static_cast<std::int64_t>(
            (units + protocol::sampleRate - 1) / protocol::sampleRate));
}

/* A period handed in while the stream only prepared is kept as far as the
 * start needs it (PreparedPeriods), and nothing is said until the start,
 * which folds them against the count the stream starts with: nothing counts
 * between the first of them and the start, and the output's silence may
 * change meanwhile. */
void VirtioSoundDevice::countPrepared(
    PlaybackStream& stream, bool silent) noexcept
{
    auto& prepared = stream.prepared;
    prepared.any = true;
    ++prepared.periods;
    const std::uint64_t frames =
        stream.parameters.periodBytes / protocol::frameBytes;
    if (!prepared.audible) {
        if (silent) {
            prepared.leadFrames += frames;
            return;
        }
        prepared.audible = true;
        prepared.after = {
            .frames = 0, .carry = 0, .level = ActivityEvent::sound};
        return;
    }
    if (fold(prepared.after, silent, frames))
        ++prepared.changes;
}

const char* VirtioSoundDevice::name() const noexcept
{
    const Call call(*this);
    return "Virtio Sound";
}

std::uint64_t VirtioSoundDevice::features() const noexcept
{
    const Call call(*this);
    return 0;
}

std::size_t VirtioSoundDevice::queueCount() const noexcept
{
    const Call call(*this);
    return protocol::queueCount;
}

std::vector<std::uint8_t> VirtioSoundDevice::configuration() const
{
    const Call call(*this);
    const protocol::Configuration configuration {
        .jacks = 0,
        .streams = protocol::streamCount,
        .channelMaps = protocol::channelMapCount,
        .controls = 0,
    };
    return toBytes(configuration);
}

void VirtioSoundDevice::writeConfiguration(
    std::uint32_t,
    std::uint32_t,
    std::span<const std::uint8_t> bytes)
{
    const Call call(*this);
    if (!bytes.empty())
        throw std::runtime_error("Virtio Sound configuration is read-only");
}

uml::virtio::VhostUserQueueResult VirtioSoundDevice::processControl(
    std::span<const std::uint8_t> request,
    std::size_t responseCapacity)
{
    if (request.size() < sizeof(protocol::Header))
        return status(protocol::Status::badMessage, responseCapacity);
    const auto header = fromBytes<protocol::Header>(request);
    switch (static_cast<protocol::Request>(header.code)) {
    case protocol::Request::pcmInfo: {
        if (request.size() != sizeof(protocol::QueryInfo))
            return status(protocol::Status::badMessage, responseCapacity);
        const auto query = fromBytes<protocol::QueryInfo>(request);
        if (!validQuery(query, sizeof(protocol::PcmInfo),
                protocol::streamCount))
            return status(protocol::Status::badMessage, responseCapacity);
        auto response = toBytes(protocol::Header {
            .code = static_cast<std::uint32_t>(protocol::Status::ok),
        });
        for (std::uint32_t id = query.startId;
             id < query.startId + query.count; ++id) {
            const bool input = id == protocol::inputStreamId;
            const auto info = toBytes(protocol::PcmInfo {
                .header = {.functionGroupNodeId = 0},
                .features = 0,
                .formats = 1ULL << static_cast<std::uint8_t>(
                    protocol::PcmFormat::signed16),
                .rates = 1ULL << static_cast<std::uint8_t>(
                    protocol::PcmRate::rate48000),
                .direction = input ? protocol::Direction::input
                                   : protocol::Direction::output,
                .minimumChannels =
                    input ? std::uint8_t {1} : protocol::channelCount,
                .maximumChannels = protocol::channelCount,
                .padding = {},
            });
            response.insert(response.end(), info.begin(), info.end());
        }
        if (responseCapacity < response.size())
            return status(protocol::Status::badMessage, responseCapacity);
        return complete(std::move(response));
    }
    case protocol::Request::channelMapInfo: {
        if (request.size() != sizeof(protocol::QueryInfo))
            return status(protocol::Status::badMessage, responseCapacity);
        const auto query = fromBytes<protocol::QueryInfo>(request);
        if (!validQuery(query, sizeof(protocol::ChannelMapInfo),
                protocol::channelMapCount))
            return status(protocol::Status::badMessage, responseCapacity);
        auto response = toBytes(protocol::Header {
            .code = static_cast<std::uint32_t>(protocol::Status::ok),
        });
        for (std::uint32_t id = query.startId;
             id < query.startId + query.count; ++id) {
            protocol::ChannelMapInfo info {
                .header = {.functionGroupNodeId = 0},
                .direction = id == protocol::inputChannelMapId
                    ? protocol::Direction::input
                    : protocol::Direction::output,
                .channels = protocol::channelCount,
                .positions = {},
            };
            info.positions[0] = static_cast<std::uint8_t>(
                protocol::ChannelPosition::frontLeft);
            info.positions[1] = static_cast<std::uint8_t>(
                protocol::ChannelPosition::frontRight);
            const auto bytes = toBytes(info);
            response.insert(response.end(), bytes.begin(), bytes.end());
        }
        if (responseCapacity < response.size())
            return status(protocol::Status::badMessage, responseCapacity);
        return complete(std::move(response));
    }
    case protocol::Request::pcmSetParameters: {
        if (request.size() != sizeof(protocol::PcmSetParameters))
            return status(protocol::Status::badMessage, responseCapacity);
        const auto parameters = fromBytes<protocol::PcmSetParameters>(request);
        if (parameters.header.streamId == protocol::inputStreamId) {
            return processCaptureControl(
                header.code, request, responseCapacity);
        }
        const auto index = playbackIndex(parameters.header.streamId);
        if (!index)
            return status(protocol::Status::badMessage, responseCapacity);
        return processPlaybackControl(
            playback_[*index], header.code, request, responseCapacity);
    }
    case protocol::Request::pcmPrepare:
    case protocol::Request::pcmRelease:
    case protocol::Request::pcmStart:
    case protocol::Request::pcmStop: {
        if (request.size() != sizeof(protocol::PcmHeader))
            return status(protocol::Status::badMessage, responseCapacity);
        const auto pcm = fromBytes<protocol::PcmHeader>(request);
        if (pcm.streamId == protocol::inputStreamId) {
            return processCaptureControl(
                header.code, request, responseCapacity);
        }
        const auto index = playbackIndex(pcm.streamId);
        if (!index)
            return status(protocol::Status::badMessage, responseCapacity);
        return processPlaybackControl(
            playback_[*index], header.code, request, responseCapacity);
    }
    default:
        return status(protocol::Status::notSupported, responseCapacity);
    }
}

/* The playback stream a request names, by the index of its output: stream 0 is
 * the first and stream 2 the second. */
std::optional<std::size_t> VirtioSoundDevice::playbackIndex(
    std::uint32_t streamId) noexcept
{
    for (std::size_t index = 0; index < protocol::playbackStreamCount; ++index) {
        if (protocol::playbackStreamIds[index] == streamId)
            return index;
    }
    return std::nullopt;
}

uml::virtio::VhostUserQueueResult VirtioSoundDevice::processPlaybackControl(
    PlaybackStream& stream,
    std::uint32_t code,
    std::span<const std::uint8_t> request,
    std::size_t responseCapacity)
{
    // The other playback stream, whose state decides what the output as a
    // whole reports.
    const auto& other = playback_[&stream == &playback_[0] ? 1 : 0];
    switch (static_cast<protocol::Request>(code)) {
    case protocol::Request::pcmSetParameters: {
        const auto parameters = fromBytes<protocol::PcmSetParameters>(request);
        if (stream.deferredTransfers != 0)
            return status(protocol::Status::ioError, responseCapacity);
        if (stream.state == StreamState::running ||
            stream.state == StreamState::stopped ||
            !supportedParameters(
                parameters, protocol::channelCount, protocol::channelCount)) {
            return status(protocol::Status::notSupported, responseCapacity);
        }
        PlaybackParameters selected {
            .bufferBytes = parameters.bufferBytes,
            .periodBytes = parameters.periodBytes,
            .sampleRate = protocol::sampleRate,
            .channels = protocol::channelCount,
            .bytesPerSample = protocol::bytesPerSample,
        };
        // A stream with sound held for Play sets up again with the same
        // geometry: the new stream continues behind the held sound.
        if (stream.heldRelease && stream.releaseDeferred &&
            stream.state == StreamState::released &&
            parameters.bufferBytes == stream.parameters.bufferBytes &&
            parameters.periodBytes == stream.parameters.periodBytes) {
            dropPreparedPeriods(stream);
            stream.adopted = true;
            stream.awaitsStart = false;
            stream.state = StreamState::configured;
            return status(protocol::Status::ok, responseCapacity);
        }
        // New parameters end what the media cushion was playing out, and
        // every period it counted.
        abandonPlayout(stream, clock_->now());
        stream.awaitsStart = false;
        stream.cushion.clear();
        stream.cushionCapable = false;
        stream.reserved = 0;
        if (stream.holdApplied) {
            stream.sink->hold(false);
            stream.holdApplied = false;
        }
        // The output of a stream that has none yet is made now.
        if (stream.make && !stream.made) {
            auto made = stream.make();
            if (!made)
                return status(protocol::Status::ioError, responseCapacity);
            stream.idle = std::move(stream.sink);
            stream.sink = std::move(made);
            stream.made = true;
        }
        if (!stream.sink->configure(selected))
            return status(protocol::Status::ioError, responseCapacity);
        stream.parameters = selected;
        dropPreparedPeriods(stream);
        stream.state = StreamState::configured;
        return status(protocol::Status::ok, responseCapacity);
    }
    case protocol::Request::pcmPrepare:
    case protocol::Request::pcmRelease:
    case protocol::Request::pcmStart:
    case protocol::Request::pcmStop: {
        const auto command = static_cast<protocol::Request>(code);
        const bool waitedForStart = stream.adopted;
        if (command == protocol::Request::pcmPrepare) {
            // A stream with sound held for Play may prepare again without
            // new parameters: it continues the same way.
            if (!stream.adopted && stream.heldRelease &&
                stream.releaseDeferred && stream.state == StreamState::released) {
                stream.adopted = true;
                stream.awaitsStart = false;
            }
            // A stream that continues behind the held sound finds its sink
            // prepared.
            if (!stream.adopted &&
                (stream.state == StreamState::configured ||
                    stream.state == StreamState::prepared ||
                    stream.state == StreamState::released)) {
                // A stream that sets up again ends what was playing out.
                abandonPlayout(stream, clock_->now());
            }
            if ((stream.state != StreamState::configured &&
                 stream.state != StreamState::prepared &&
                 stream.state != StreamState::released) ||
                (!stream.adopted && !stream.sink->prepare())) {
                return status(protocol::Status::ioError, responseCapacity);
            }
            stream.state = StreamState::prepared;
        } else if (command == protocol::Request::pcmStart) {
            // A STOP still playing out needs no start. An adopted stream
            // asks the sink again in case it faulted since PREPARE.
            const bool playingOut = stream.stopDeferred &&
                stream.state == StreamState::stopped;
            if ((stream.state != StreamState::prepared &&
                 stream.state != StreamState::stopped) ||
                (!playingOut && !stream.sink->start())) {
                return status(protocol::Status::ioError, responseCapacity);
            }
            // Nothing of the earlier stream is left to end.
            stream.stopDeferred = false;
            stream.releaseDeferred = false;
            // The sound kept for Play retains its deadline, if any, while
            // the hold stands.
            if (!stream.holdApplied) {
                reportKeptSoundEnd(
                    stream, "handed to the stream", stream.cushion.ahead());
                stream.heldRelease = false;
            }
            stream.adopted = false;
            stream.awaitsStart = false;
            stream.state = StreamState::running;
            timePacedTransfers(stream);
            // The output starts when its first stream does.
            if (other.state != StreamState::running)
                announce(ActivityEvent::started);
            // The stream joins the output's silence (entryTally), and the
            // periods handed in while it only prepared reach it now, in the
            // order they came, against the count it starts with.
            const auto prepared = stream.prepared;
            dropPreparedPeriods(stream);
            stream.tally = entryTally(stream);
            replayPrepared(stream, prepared);
            // The stream runs: the streams that run agree on the silence.
            settleLevel();
            // The stream's time counts from here: the periods it holds cover
            // their length of it, up to its buffer, and the time before the
            // start counted for nothing.
            if (background_) {
                const auto now = clock_->now();
                // What was handed in while it only prepared sounds now.
                if (prepared.audible)
                    background_->noteHeard(now);
                const auto period = playbackPeriod(stream);
                const auto limit =
                    static_cast<std::int64_t>(outstandingLimit(stream));
                stream.settledAt = now;
                stream.fedUntil = now + std::min(
                    stream.coverLeft + period *
                        static_cast<std::int64_t>(std::min(
                            prepared.periods, outstandingLimit(stream))),
                    period * limit);
                stream.holdSeen = background_->hold();
            }
            stream.coverLeft = {};
        } else if (command == protocol::Request::pcmStop) {
            if (stream.state != StreamState::running)
                return status(protocol::Status::ioError, responseCapacity);
            // The time the stream ran was counted at the start of this call
            // and none after it counts; what the given periods still cover
            // waits for the start.
            const auto now = clock_->now();
            stream.coverLeft = stream.fedUntil > now
                ? std::chrono::duration_cast<std::chrono::nanoseconds>(
                      stream.fedUntil - now)
                : std::chrono::nanoseconds {};
            stream.state = StreamState::stopped;
            // The period held back is let go; a sink that holds the cushion
            // plays it out and stops when it has.
            std::vector<MediaCushion::Completion> letGo;
            stream.cushion.releaseHeld(letGo);
            queueEarlyCompletions(stream, letGo);
            keepHeldSound(stream, now + MediaCushion::heldReleaseBound);
            if (aheadInSink(stream) == 0)
                stream.sink->stop();
            else
                stream.stopDeferred = true;
            for (auto& transfer : stream.paced) {
                // The sound the host holds keeps its time.
                if (!(stream.heldRelease &&
                        stream.cushion.isAhead(transfer.requestId))) {
                    transfer.timed = false;
                }
            }
            // The output stops when its last running stream does.
            if (other.state != StreamState::running)
                announce(ActivityEvent::stopped);
            settleLevel();
        } else {
            if (stream.state != StreamState::prepared &&
                stream.state != StreamState::stopped) {
                return status(protocol::Status::ioError, responseCapacity);
            }
            stream.state = StreamState::released;
            // A stream released before its START gives up the sink it adopted.
            stream.adopted = false;
            dropPreparedPeriods(stream);
            stream.coverLeft = {};
            if (!retainsSound(stream)) {
                // Nothing of the cushion is the sink's to play out: the
                // periods the device times itself are the guest's to be told.
                for (auto transfer = stream.paced.begin();
                     transfer != stream.paced.end();) {
                    if (stream.cushion.isAhead(transfer->requestId)) {
                        (void)stream.cushion.consumed(
                            transfer->requestId, clock_->now());
                        transfer = stream.paced.erase(transfer);
                    } else {
                        stream.cushion.dropOutstanding(transfer->requestId);
                        ++transfer;
                    }
                }
                stream.cushion.flush();
                stream.sink->release();
                // A release returns every queued period at once.
                for (const auto& transfer : stream.paced)
                    stream.ready.push_back({.requestId = transfer.requestId});
                stream.paced.clear();
            } else {
                releaseCushion(stream);
            }
            // The output is released when no stream is left to run or to
            // start again.
            if (other.state != StreamState::running &&
                other.state != StreamState::stopped) {
                announce(ActivityEvent::released);
            }
            settleLevel();
        }
        // What the guest offered while the stream waited for its START is on
        // the ring: the transport asks for it again when it is woken.
        if (waitedForStart && (command == protocol::Request::pcmStart ||
                                  command == protocol::Request::pcmRelease)) {
            clock_->notify();
        }
        rearmClock();
        return status(protocol::Status::ok, responseCapacity);
    }
    default:
        return status(protocol::Status::notSupported, responseCapacity);
    }
}

uml::virtio::VhostUserQueueResult VirtioSoundDevice::processTransmit(
    std::uint64_t requestId,
    std::span<const std::uint8_t> request,
    std::size_t responseCapacity)
{
    if (responseCapacity < sizeof(protocol::PcmStatus))
        return complete({});
    if (request.size() < sizeof(protocol::PcmTransfer))
        return complete(toBytes(protocol::PcmStatus {
            .status = protocol::Status::badMessage,
            .latencyBytes = 0,
        }));
    const auto transfer = fromBytes<protocol::PcmTransfer>(request);
    const auto pcm = request.subspan(sizeof(transfer));
    const auto index = playbackIndex(transfer.streamId);
    // What the guest offered while its stream waited for the START, and still
    // lies on its ring when the stream is released, is returned as the
    // released stream's periods are: played, at no delay.
    if (index && playback_[*index].awaitsStart &&
        playback_[*index].state == StreamState::released &&
        pcm.size() == playback_[*index].parameters.periodBytes) {
        return complete(toBytes(protocol::PcmStatus {
            .status = protocol::Status::ok,
            .latencyBytes = 0,
        }));
    }
    if (!index ||
        (playback_[*index].state != StreamState::prepared &&
         playback_[*index].state != StreamState::running) ||
        pcm.size() != playback_[*index].parameters.periodBytes) {
        return complete(toBytes(protocol::PcmStatus {
            .status = protocol::Status::badMessage,
            .latencyBytes = 0,
        }));
    }
    auto& stream = playback_[*index];
    // A stream that continues behind the held sound plays nothing of its own
    // before it starts: its periods wait for the START.
    if (stream.adopted && stream.state != StreamState::running) {
        stream.awaitsStart = true;
        return {};
    }
    // The guest has its buffer's worth of periods outstanding at most, whoever
    // holds them: a sink that discards, or a stream that waits to start, takes
    // no more than one that plays.
    if (stream.deferredTransfers >= outstandingLimit(stream))
        return {};
    const auto enqueueResult = stream.sink->enqueue(requestId, pcm);
    if (enqueueResult == PlaybackEnqueueResult::retry)
        return {};
    if (enqueueResult == PlaybackEnqueueResult::failed) {
        return complete(toBytes(protocol::PcmStatus {
            .status = protocol::Status::ioError,
            .latencyBytes = 0,
        }));
    }
    ++stream.deferredTransfers;
    // The guest's periods are accounted from their arrival, whether or not the
    // cushion builds yet: it may begin at any time, and takes them in order.
    if (background_ && mediaStream(stream))
        stream.cushion.arrived(requestId);
    if (background_) {
        const bool silent = digitalSilence(pcm);
        if (stream.state == StreamState::running) {
            if (!silent)
                background_->noteHeard(clock_->now());
            countGiven(stream, silent);
        } else {
            countPrepared(stream, silent);
        }
    }
    if (enqueueResult == PlaybackEnqueueResult::discarded)
        pace(stream, requestId);
    return {
        .action = uml::virtio::VhostUserQueueAction::defer,
        .response = {},
    };
}

uml::virtio::VhostUserQueueResult VirtioSoundDevice::processQueue(
    std::uint32_t index,
    std::uint64_t requestId,
    std::span<const std::uint8_t> request,
    std::size_t responseCapacity)
{
    const Call call(*this);
    settleIdle(clock_->now());
    syncCushion(clock_->now());
    switch (index) {
    case protocol::controlQueue: {
        const auto asked = clock_->now();
        auto answer = processControl(request, responseCapacity);
        reportSlowAnswer(request, clock_->now() - asked);
        return answer;
    }
    case protocol::eventQueue:
        return {};
    case protocol::transmitQueue:
        return processTransmit(requestId, request, responseCapacity);
    case protocol::receiveQueue:
        return processReceive(request, responseCapacity);
    default:
        throw std::runtime_error("invalid Virtio Sound queue index");
    }
}

void VirtioSoundDevice::reset() noexcept
{
    const Call call(*this);
    // The output is back to released and sound in one publication, and then
    // the streams end as the guest would end them.
    const bool running = anyRunning();
    const bool live = anyLive();
    for (auto& stream : playback_) {
        stream.tally = {};
        stream.coverLeft = {};
        dropPreparedPeriods(stream);
    }
    if (background_) {
        streamActivity_ = ActivityEvent::released;
        silenceActivity_ = ActivityEvent::sound;
        background_->publishActivity({streamActivity_, silenceActivity_});
        background_->forgetHeard();
        if (running)
            background_->report(ActivityEvent::stopped, 0);
        if (live)
            background_->report(ActivityEvent::released, 0);
    }
    for (auto& stream : playback_) {
        reportKeptSoundEnd(stream, "dropped (reset)", stream.cushion.ahead());
        stream.sink->reset();
        if (stream.made) {
            // The output goes with the guest it served; the next one is made
            // when the next guest sets the stream up.
            auto served = std::move(stream.sink);
            stream.sink = std::move(stream.idle);
            stream.made = false;
            served.reset();
        }
        stream.state = StreamState::unconfigured;
        stream.parameters = {};
        stream.deferredTransfers = 0;
        stream.paced.clear();
        stream.ready.clear();
        // The cushion goes with the guest it served.
        stream.cushion.clear();
        stream.cushionCapable = false;
        stream.reserved = 0;
        stream.holdApplied = false;
        stream.stopDeferred = false;
        stream.releaseDeferred = false;
        stream.heldRelease = false;
        stream.adopted = false;
        stream.awaitsStart = false;
        if (background_)
            stream.flushesSeen = background_->cushionFlushes();
    }
    capture_->reset();
    captureState_ = StreamState::unconfigured;
    captureParameters_ = {};
    captureBufferBytes_ = 0;
    captureCredit_ = 0;
    clock_->cancel();
    armed_.reset();
}

int VirtioSoundDevice::eventDescriptor() const noexcept
{
    const Call call(*this);
    return clock_->descriptor();
}

void VirtioSoundDevice::drainEventSource()
{
    const Call call(*this);
    clock_->drain();
    const auto now = clock_->now();
    // A deadline that has passed has fired; one still ahead is still armed,
    // and this wake was the sink's.
    if (armed_ && *armed_ <= now)
        armed_.reset();
    settleIdle(now);
    for (auto& stream : playback_)
        stream.sink->handleEvents();
    capture_->handleEvents();
    syncCushion(now);
    releasePacedTransfers(now);
    advanceCapture(now);
    rearmClock();
}

bool VirtioSoundDevice::takeQueueCompletion(
    uml::virtio::VhostUserQueueCompletion& completion)
{
    const Call call(*this);
    settleIdle(clock_->now());
    syncCushion(clock_->now());
    releasePacedTransfers(clock_->now());
    for (auto& stream : playback_) {
        if (takeStreamCompletion(stream, completion))
            return true;
    }
    rearmClock();
    return false;
}

/* The next period of one stream that has completed, the ones the device
 * completes itself first. */
bool VirtioSoundDevice::takeStreamCompletion(
    PlaybackStream& stream,
    uml::virtio::VhostUserQueueCompletion& completion)
{
    for (;;) {
        // What the output consumed since the last turn is accounted before the
        // cushion's completions are due, so that a late worker reports the
        // sound that is really ahead.
        if (stream.cushionCapable || stream.cushion.ahead() != 0)
            swallowSinkCompletions(stream, clock_->now());
        settleCushion(stream, clock_->now());
        std::uint32_t latencyBytes {};
        auto outcome = PlaybackOutcome::played;
        std::uint64_t requestId {};
        if (!stream.ready.empty()) {
            requestId = stream.ready.front().requestId;
            latencyBytes = stream.ready.front().latencyBytes;
            stream.ready.pop_front();
        } else {
            PlaybackCompletion playback;
            if (!stream.sink->takeCompletion(playback))
                return false;
            if (!sinkCompletion(
                    stream, playback, clock_->now(), latencyBytes, outcome))
                continue;
            requestId = playback.requestId;
        }
        if (stream.deferredTransfers != 0)
            --stream.deferredTransfers;
        completion = {
            .requestId = requestId,
            .response = toBytes(protocol::PcmStatus {
                .status = outcome == PlaybackOutcome::failed
                    ? protocol::Status::ioError
                    : protocol::Status::ok,
                .latencyBytes = latencyBytes,
            }),
        };
        return true;
    }
}

/* What the sink reports of a period it held, as the guest's completion: false
 * when the guest owes none now (it was told already, or the period is held
 * back, or the device times it itself). A stream the cushion does not count
 * completes as it always did. */
bool VirtioSoundDevice::sinkCompletion(
    PlaybackStream& stream,
    const PlaybackCompletion& playback,
    ClockTime now,
    std::uint32_t& latencyBytes,
    PlaybackOutcome& outcome)
{
    const bool live = stream.state == StreamState::running ||
        stream.state == StreamState::prepared ||
        stream.state == StreamState::stopped;
    auto& cushion = stream.cushion;
    if (cushion.empty() || !cushion.knows(playback.requestId)) {
        if (playback.outcome == PlaybackOutcome::discarded && live) {
            // The output dropped the period; the guest still waits for a
            // period of real time to pass, and a stream that has not
            // started, or is stopped, holds it until it runs again.
            pace(stream, playback.requestId);
            return false;
        }
        latencyBytes = playback.latencyBytes;
        if (!cushion.empty() && cushion.ahead() != 0)
            latencyBytes = cushionLatency(stream, cushion.ahead(), false) +
                playback.latencyBytes;
        outcome = playback.outcome;
        return true;
    }
    switch (playback.outcome) {
    case PlaybackOutcome::discarded:
        if (cushion.isAhead(playback.requestId)) {
            if (stream.keptSoundReported)
                ++stream.keptPeriodsDiscarded;
            // The sound is gone and the guest was told: nothing is owed.
            (void)cushion.consumed(playback.requestId, now);
            return false;
        }
        if (live) {
            pace(stream, playback.requestId);
            return false;
        }
        cushion.dropOutstanding(playback.requestId);
        latencyBytes = 0;
        outcome = playback.outcome;
        return true;
    case PlaybackOutcome::failed:
        cushion.dropOutstanding(playback.requestId);
        latencyBytes = 0;
        outcome = playback.outcome;
        return true;
    case PlaybackOutcome::played:
        if (stream.keptSoundReported && cushion.isAhead(playback.requestId))
            ++stream.keptPeriodsPlayed;
        break;
    }
    if (cushion.consumed(playback.requestId, now,
            stream.state == StreamState::running) !=
        MediaCushion::Fate::complete) {
        return false;
    }
    latencyBytes = playback.latencyBytes;
    if (cushion.ahead() != 0)
        latencyBytes = cushionLatency(stream, cushion.ahead(), false) +
            playback.latencyBytes;
    outcome = PlaybackOutcome::played;
    return true;
}

/* A media stream: a stream whose period is long, as the deep output's is. */
bool VirtioSoundDevice::mediaStream(const PlaybackStream& stream) noexcept
{
    return stream.parameters.periodBytes / protocol::frameBytes >=
        MediaCushion::mediaPeriodFrames;
}

void VirtioSoundDevice::syncCushion(ClockTime now)
{
    if (!background_)
        return;
    for (auto& stream : playback_)
        syncCushion(stream, now);
}

/* Reads the hub's levels for one stream: whether it has a cushion and how
 * deep, whether the host holds the guest's media, and whether the cushion was
 * dropped. A process whose application never set a depth does nothing here,
 * so that the output is what it always was. */
void VirtioSoundDevice::syncCushion(PlaybackStream& stream, ClockTime now)
{
    const auto depth = background_->cushionMilliseconds();
    const auto flushes = background_->cushionFlushes();
    if (depth == 0 && !stream.cushionCapable && stream.cushion.empty() &&
        !stream.holdApplied && !stream.stopDeferred &&
        !stream.releaseDeferred && !stream.heldRelease && !stream.adopted) {
        stream.flushesSeen = flushes;
        return;
    }
    // A stream with sound held for Play is still the media's.
    const bool live = stream.state == StreamState::prepared ||
        stream.state == StreamState::running ||
        stream.state == StreamState::stopped || stream.heldRelease ||
        stream.adopted || stream.releaseDeferred || stream.stopDeferred;
    const bool media = live && depth != 0 && mediaStream(stream);
    std::size_t periods = 0;
    if (media) {
        const std::size_t periodFrames =
            stream.parameters.periodBytes / protocol::frameBytes;
        const std::size_t wanted = static_cast<std::size_t>(depth) *
            (protocol::sampleRate / 1000U) / periodFrames;
        // The sink's slots are bounded: what is left beyond the guest's.
        const auto guest = outstandingLimit(stream);
        const std::size_t room =
            protocol::maximumPeriods > guest ? protocol::maximumPeriods - guest : 0;
        periods = std::min(wanted, room);
    }
    // A hold or a flush is the cushion's: in front, a stream that owns none
    // (nothing ahead, no hold, no sound kept for a pause) is not touched, so
    // that the person's pause or seek there stays the guest's own.
    const bool owns = stream.holdApplied || stream.heldRelease ||
        stream.cushion.ahead() != 0 || stream.releaseDeferred ||
        stream.stopDeferred;
    // A flush published after a return to front must see that mode before
    // deciding whether the cushion owns the sound.
    const auto mode = background_->modeWord();
    const bool behindTheScreen = mode.mode == BackgroundMode::media;
    const bool held = media && mode.playbackHeld &&
        (owns || behindTheScreen);
    // The cushion builds only while the application keeps media going behind
    // its edge, and the host neither holds the guest nor its media.
    const bool allowed = media && !held &&
        behindTheScreen &&
        !background_->hold().on;
    if (periods != 0 && allowed && stream.reserved < periods) {
        if (stream.sink->reserve(periods))
            stream.reserved = periods;
        else
            periods = 0;
    }
    stream.cushionCapable = media && periods != 0;
    stream.cushion.configure(periods, allowed);
    // A flush drops the sound before the player is let go again: the old
    // sound is not heard in between.
    if (flushes != stream.flushesSeen) {
        stream.flushesSeen = flushes;
        if (live && (owns || (stream.cushionCapable && behindTheScreen))) {
            reportKeptSoundEnd(
                stream, "dropped (flush)", stream.cushion.ahead());
            flushCushion(stream, now);
        }
    }
    if (held != stream.holdApplied) {
        stream.holdApplied = held;
        stream.sink->hold(held);
        holdPaced(stream, held, now);
        // A deferred STOP can still keep the tail at RELEASE. After RELEASE,
        // let a new background hold keep the tail for same-geometry setup.
        // RELEASE marks guest-ring tickets ahead, so the tail is bounded by
        // reserved cushion slots plus guest slots, capped at maximumPeriods.
        if (held && mode.mode != BackgroundMode::front && stream.releaseDeferred)
            keepHeldSound(stream, ClockTime::max());
        // The sound kept for a pause is the stream's own again once the hold
        // ends (a stream that plays), or plays out (one that does not).
        if (!held && stream.state == StreamState::running) {
            reportKeptSoundEnd(
                stream, "handed to the stream", stream.cushion.ahead());
            stream.heldRelease = false;
        }
    }
    // A timed hold drops its sound once at the deadline.
    if (stream.heldRelease && stream.holdApplied &&
        stream.heldReleaseDeadline != ClockTime::max() &&
        now >= stream.heldReleaseDeadline) {
        reportKeptSoundEnd(
            stream, "dropped (10 minutes)", stream.cushion.ahead());
        stream.heldRelease = false;
        flushCushion(stream, now);
        settleCushion(stream, now);
    }
    reportCushion(stream, now);
}

/* The periods the device paces play as a sink's output does: while the host
 * holds the media they stand still, and when it plays again they go on from
 * where they were, so the hold's time is added to their due times. */
void VirtioSoundDevice::holdPaced(
    PlaybackStream& stream, bool held, ClockTime now)
{
    if (held) {
        stream.heldAt = now;
        return;
    }
    const auto span = now - stream.heldAt;
    if (span <= ClockTime::duration::zero())
        return;
    for (auto& transfer : stream.paced) {
        if (transfer.timed)
            transfer.due += span;
    }
    stream.playHead += span;
    rearmClock();
}

/* The cushion's level, for the console: "Audio cushion: <state>, <ms> ms ahead
 * of <ms> ms (<periods> of <periods>), the guest holds <n>". The state is
 * "building", "full", "draining", "held" or "empty". */
void VirtioSoundDevice::reportCushion(PlaybackStream& stream, ClockTime now)
{
    enum : std::uint8_t { none, building, full, draining, held, empty };
    const auto ahead = stream.cushion.ahead();
    std::uint8_t state = none;
    if (stream.holdApplied && (ahead != 0 || stream.cushionCapable)) {
        state = held;
    } else if (stream.cushion.on()) {
        // A full cushion hovers a few periods below its target while the
        // guest refills it: that is still full, so the line does not flap.
        const auto target = stream.cushion.target();
        const auto slack = std::max<std::size_t>(1, target / 8);
        state = ahead + slack >= target ? full : building;
    } else if (ahead != 0) {
        state = draining;
    } else if (stream.cushionReported != none) {
        state = empty;
    }
    const bool moving = state == building || state == draining;
    if (state == stream.cushionReported &&
        !(moving && now - stream.cushionReportedAt >= std::chrono::seconds(2))) {
        return;
    }
    stream.cushionReported = state;
    stream.cushionReportedAt = now;
    if (state == none)
        return;
    static constexpr const char* names[] = {
        "none", "building", "full", "draining", "held", "empty"};
    const auto periodMs =
        static_cast<double>(playbackPeriod(stream).count()) / 1e6;
    std::fprintf(stderr,
        "Audio cushion: %s, %.0f ms ahead of %.0f ms (%zu of %zu periods), "
        "the guest holds %zu\n",
        names[state], static_cast<double>(ahead) * periodMs,
        static_cast<double>(stream.cushion.target()) * periodMs, ahead,
        stream.cushion.target(), stream.cushion.outstanding());
}

std::uint32_t VirtioSoundDevice::cushionLatency(
    const PlaybackStream& stream, std::size_t ahead, bool played) const noexcept
{
    std::uint64_t bytes =
        static_cast<std::uint64_t>(ahead) * stream.parameters.periodBytes;
    if (played)
        bytes += stream.sink->outputLatencyBytes();
    return static_cast<std::uint32_t>(
        std::min<std::uint64_t>(bytes, 0xffff'ffffULL));
}

void VirtioSoundDevice::queueEarlyCompletions(
    PlaybackStream& stream,
    const std::vector<MediaCushion::Completion>& completions)
{
    for (const auto& early : completions) {
        stream.ready.push_back({.requestId = early.requestId,
            .latencyBytes = cushionLatency(stream, early.aheadAfter, true)});
        stream.sink->markAhead(early.requestId);
    }
}

/* Whether the sink plays sound out or holds it for the person's pause: the
 * sound a release leaves to it. A stream that has none is released at once, as
 * every stream is without a cushion. */
bool VirtioSoundDevice::retainsSound(const PlaybackStream& stream) noexcept
{
    return stream.stopDeferred || stream.heldRelease ||
        (stream.holdApplied && stream.cushion.ahead() != 0);
}

std::size_t VirtioSoundDevice::aheadInSink(
    const PlaybackStream& stream) noexcept
{
    // The sound held for the person's pause is the output's whichever way
    // the device times it.
    if (stream.heldRelease)
        return stream.cushion.ahead();
    std::size_t paced = 0;
    for (const auto& transfer : stream.paced) {
        if (stream.cushion.isAhead(transfer.requestId))
            ++paced;
    }
    const auto ahead = stream.cushion.ahead();
    return ahead > paced ? ahead - paced : 0;
}

/* The periods the guest owes that the sink holds: the ones the device paces
 * itself (a sink that gave up discarded them) are not, and a stopped stream
 * never completes them. */
std::size_t VirtioSoundDevice::outstandingInSink(
    const PlaybackStream& stream) noexcept
{
    std::size_t paced = 0;
    for (const auto& transfer : stream.paced) {
        if (!stream.cushion.isAhead(transfer.requestId) &&
            stream.cushion.knows(transfer.requestId)) {
            ++paced;
        }
    }
    const auto outstanding = stream.cushion.outstanding();
    return outstanding > paced ? outstanding - paced : 0;
}

/* The completions the cushion owes, and the end of a play-out that has played
 * out. */
void VirtioSoundDevice::settleCushion(PlaybackStream& stream, ClockTime now)
{
    if (!stream.cushionCapable && stream.cushion.empty() &&
        !stream.cushion.active() && !stream.stopDeferred &&
        !stream.releaseDeferred) {
        return;
    }
    std::vector<MediaCushion::Completion> due;
    stream.cushion.settle(stream.state == StreamState::running, now, due);
    queueEarlyCompletions(stream, due);
    if ((stream.stopDeferred || stream.releaseDeferred) &&
        aheadInSink(stream) == 0 && outstandingInSink(stream) == 0) {
        finishPlayout(stream);
    }
}

/* The sound the sink holds waits for Play, and the guest's next stream
 * continues behind it. */
void VirtioSoundDevice::keepHeldSound(
    PlaybackStream& stream, ClockTime deadline) noexcept
{
    if (stream.heldRelease || !stream.holdApplied ||
        stream.cushion.ahead() == 0) {
        return;
    }
    stream.heldRelease = true;
    stream.heldReleaseDeadline = deadline;
    stream.keptSoundReported = true;
    stream.keptPeriodsPlayed = 0;
    stream.keptPeriodsDiscarded = 0;
    std::fprintf(stderr, "Audio cushion: %zu periods kept for the Play\n",
        stream.cushion.ahead());
}

void VirtioSoundDevice::reportKeptSoundEnd(
    PlaybackStream& stream, const char* reason, std::size_t periods) noexcept
{
    if (!stream.keptSoundReported)
        return;
    char mixed[32];
    if (periods == 0) {
        // When the sink has already retired the tail, report its outcome
        // rather than the action that closes the episode.
        const std::size_t played = stream.keptPeriodsPlayed;
        const std::size_t discarded = stream.keptPeriodsDiscarded;
        periods = played + discarded;
        if (played != 0 && discarded != 0) {
            std::snprintf(mixed, sizeof(mixed), "mixed (played %zu)", played);
            reason = mixed;
        } else {
            reason = discarded != 0 ? "discarded" : "played out";
        }
    }
    if (periods != 0) {
        std::fprintf(stderr, "Audio cushion: kept sound %s, %zu periods\n",
            reason, periods);
    }
    stream.keptSoundReported = false;
    stream.keptPeriodsPlayed = 0;
    stream.keptPeriodsDiscarded = 0;
}

void VirtioSoundDevice::finishPlayout(PlaybackStream& stream) noexcept
{
    const bool release = stream.releaseDeferred;
    const bool stop = stream.stopDeferred;
    stream.releaseDeferred = false;
    stream.stopDeferred = false;
    reportKeptSoundEnd(stream, "played out", 0);
    stream.heldRelease = false;
    // A stream that continues behind the held sound keeps its sink: it runs
    // and is not set up again, so there is nothing to release.
    if (stream.adopted)
        return;
    if (release)
        stream.sink->release();
    else if (stop)
        stream.sink->stop();
}

/* Drops the cushion: its sound is gone, the guest was told it is played. The
 * periods the guest still owes are paced as the sink's discards are. */
void VirtioSoundDevice::flushCushion(PlaybackStream& stream, ClockTime now)
{
    // The periods the device times itself end with the cushion; the others
    // are timed again from now.
    const auto ahead = stream.cushion.aheadIds();
    bool timed = false;
    for (auto transfer = stream.paced.begin(); transfer != stream.paced.end();) {
        if (std::find(ahead.begin(), ahead.end(), transfer->requestId) !=
            ahead.end()) {
            (void)stream.cushion.consumed(transfer->requestId, now);
            transfer = stream.paced.erase(transfer);
            timed = true;
        } else {
            ++transfer;
        }
    }
    if (timed && stream.state == StreamState::running)
        timePacedTransfers(stream);
    stream.sink->flushQueued();
    swallowSinkCompletions(stream, now);
    stream.cushion.flush();
    rearmClock();
}

/* Takes what the sink gave back when it dropped its sound: periods that were
 * ahead are gone, the guest's own are timed. */
void VirtioSoundDevice::swallowSinkCompletions(
    PlaybackStream& stream, ClockTime now)
{
    PlaybackCompletion playback;
    while (stream.sink->takeCompletion(playback)) {
        std::uint32_t latencyBytes {};
        auto outcome = PlaybackOutcome::played;
        if (sinkCompletion(stream, playback, now, latencyBytes, outcome)) {
            // A period the sink played or failed meanwhile completes.
            stream.ready.push_back({.requestId = playback.requestId,
                .latencyBytes = latencyBytes});
        }
    }
}

/* A new setup, or a reset, ends what the sink was playing out. */
void VirtioSoundDevice::abandonPlayout(PlaybackStream& stream, ClockTime now)
{
    const bool deferred = stream.stopDeferred || stream.releaseDeferred;
    stream.adopted = false;
    if (stream.cushion.ahead() == 0 && !deferred) {
        reportKeptSoundEnd(stream, "dropped (new geometry)", 0);
        stream.heldRelease = false;
        return;
    }
    if (stream.cushion.ahead() != 0) {
        reportKeptSoundEnd(
            stream, "dropped (new geometry)", stream.cushion.ahead());
        flushCushion(stream, now);
    }
    finishPlayout(stream);
}

/* The guest released a stream the cushion counts. The periods the device
 * times itself end with it, and what was ahead of them is gone. The rest
 * complete at once, as a release requires, and stay ahead: the sink plays
 * them out and is released when it has. */
void VirtioSoundDevice::releaseCushion(PlaybackStream& stream)
{
    const auto now = clock_->now();
    const auto deadline = now + MediaCushion::heldReleaseBound;
    keepHeldSound(stream, deadline);
    for (auto transfer = stream.paced.begin(); transfer != stream.paced.end();) {
        if (stream.cushion.isAhead(transfer->requestId)) {
            // The sound the host holds waits for the Play, on the device's
            // clock when it times the sound itself.
            if (stream.heldRelease) {
                ++transfer;
                continue;
            }
            (void)stream.cushion.consumed(transfer->requestId, now);
        } else {
            // The ring of a stream the host holds is sound, and kept.
            if (stream.heldRelease) {
                ++transfer;
                continue;
            }
            stream.cushion.dropOutstanding(transfer->requestId);
            stream.ready.push_back({.requestId = transfer->requestId});
        }
        transfer = stream.paced.erase(transfer);
    }
    std::vector<MediaCushion::Completion> all;
    stream.cushion.releaseAll(all);
    queueEarlyCompletions(stream, all);
    // The cushion can drain before RELEASE while the sink still holds
    // the guest's ring. Those tickets become adoptable when marked ahead.
    if (stream.stopDeferred && stream.holdApplied && background_) {
        const auto mode = background_->modeWord();
        if (mode.playbackHeld && mode.mode != BackgroundMode::front)
            keepHeldSound(stream, ClockTime::max());
    }
    if (stream.heldRelease)
        timePacedTransfers(stream);
    if (aheadInSink(stream) == 0) {
        stream.cushion.flush();
        stream.sink->release();
    } else {
        stream.releaseDeferred = true;
    }
}

std::chrono::nanoseconds VirtioSoundDevice::playbackPeriod(
    const PlaybackStream& stream) noexcept
{
    const std::int64_t frames =
        stream.parameters.periodBytes / protocol::frameBytes;
    return std::chrono::nanoseconds(
        frames * 1'000'000'000LL / protocol::sampleRate);
}

void VirtioSoundDevice::pace(PlaybackStream& stream, std::uint64_t requestId)
{
    PacedTransfer transfer {.requestId = requestId};
    if (stream.state == StreamState::running) {
        // A hold of the media stops the clock the periods are timed by.
        const auto from =
            stream.holdApplied ? stream.heldAt : clock_->now();
        stream.playHead =
            std::max(stream.playHead, from) + playbackPeriod(stream);
        transfer.due = stream.playHead;
        transfer.timed = true;
    }
    stream.paced.push_back(transfer);
    rearmClock();
}

/* A stream that starts plays what it has queued from now on, one period
 * after another. */
void VirtioSoundDevice::timePacedTransfers(PlaybackStream& stream)
{
    stream.playHead = stream.holdApplied ? stream.heldAt : clock_->now();
    for (auto& transfer : stream.paced) {
        stream.playHead += playbackPeriod(stream);
        transfer.due = stream.playHead;
        transfer.timed = true;
    }
}

void VirtioSoundDevice::releasePacedTransfers(ClockTime now)
{
    for (auto& stream : playback_) {
        // The media is held: its periods wait for the hold to end.
        if (stream.holdApplied)
            continue;
        while (!stream.paced.empty() && stream.paced.front().timed &&
               stream.paced.front().due <= now) {
            const auto requestId = stream.paced.front().requestId;
            stream.paced.pop_front();
            if (!stream.cushion.knows(requestId)) {
                stream.ready.push_back({.requestId = requestId});
            } else if (stream.cushion.consumed(requestId, now) ==
                MediaCushion::Fate::complete) {
                // The time the output would have taken to play it has
                // passed.
                stream.ready.push_back({.requestId = requestId,
                    .latencyBytes = cushionLatency(
                        stream, stream.cushion.ahead(), false)});
            }
        }
    }
}

std::chrono::nanoseconds VirtioSoundDevice::capturePeriod() const noexcept
{
    const std::int64_t frames = captureParameters_.periodBytes /
        (captureParameters_.channels * captureParameters_.bytesPerSample);
    return std::chrono::nanoseconds(
        frames * 1'000'000'000LL / captureParameters_.sampleRate);
}

/* Credits the periods of real time that have passed since the last tick. */
void VirtioSoundDevice::advanceCapture(ClockTime now)
{
    if (captureState_ != StreamState::running || now < captureNextTick_)
        return;
    const auto period = capturePeriod();
    const auto elapsed = (now - captureNextTick_) / period + 1;
    captureNextTick_ += elapsed * period;
    const auto credit = static_cast<std::uint64_t>(captureCredit_) +
        static_cast<std::uint64_t>(elapsed) * captureParameters_.periodBytes;
    captureCredit_ = static_cast<std::uint32_t>(
        std::min<std::uint64_t>(credit, captureBufferBytes_));
}

void VirtioSoundDevice::rearmClock()
{
    std::optional<ClockTime> next;
    const auto earlier = [&next](ClockTime time) {
        if (!next || time < *next)
            next = time;
    };
    for (const auto& stream : playback_) {
        if (!stream.paced.empty() && stream.paced.front().timed &&
            !stream.holdApplied) {
            earlier(stream.paced.front().due);
        }
        // The bound of a period held back.
        if (const auto bound = stream.cushion.deadline())
            earlier(*bound);
        // The bound of the sound held for a pause the guest's stream outlived.
        if (stream.heldRelease && stream.holdApplied &&
            stream.heldReleaseDeadline != ClockTime::max()) {
            earlier(stream.heldReleaseDeadline);
        }
    }
    if (captureState_ == StreamState::running)
        earlier(captureNextTick_);
    // The minute's end, while a running stream could still reach it.
    for (const auto& stream : playback_) {
        if (const auto silence = silenceDeadline(stream))
            earlier(*silence);
    }
    if (next == armed_)
        return;
    armed_ = next;
    if (next)
        clock_->wakeAt(std::max(*next, clock_->now() + minimumWake));
    else
        clock_->cancel();
}

uml::virtio::VhostUserQueueResult VirtioSoundDevice::processCaptureControl(
    std::uint32_t code,
    std::span<const std::uint8_t> request,
    std::size_t responseCapacity)
{
    switch (static_cast<protocol::Request>(code)) {
    case protocol::Request::pcmSetParameters: {
        const auto parameters = fromBytes<protocol::PcmSetParameters>(request);
        if (captureState_ == StreamState::running ||
            captureState_ == StreamState::stopped ||
            !supportedParameters(parameters, 1, protocol::channelCount)) {
            return status(protocol::Status::notSupported, responseCapacity);
        }
        captureParameters_ = {
            .periodBytes = parameters.periodBytes,
            .sampleRate = protocol::sampleRate,
            .channels = parameters.channels,
            .bytesPerSample = protocol::bytesPerSample,
        };
        captureBufferBytes_ = parameters.bufferBytes;
        capture_->configure(captureParameters_);
        captureState_ = StreamState::configured;
        return status(protocol::Status::ok, responseCapacity);
    }
    case protocol::Request::pcmPrepare:
        if (captureState_ != StreamState::configured &&
            captureState_ != StreamState::prepared &&
            captureState_ != StreamState::released) {
            return status(protocol::Status::ioError, responseCapacity);
        }
        capture_->prepare();
        captureCredit_ = 0;
        captureState_ = StreamState::prepared;
        return status(protocol::Status::ok, responseCapacity);
    case protocol::Request::pcmStart:
        if (captureState_ != StreamState::prepared &&
            captureState_ != StreamState::stopped) {
            return status(protocol::Status::ioError, responseCapacity);
        }
        capture_->start();
        captureState_ = StreamState::running;
        captureCredit_ = 0;
        captureNextTick_ = clock_->now() + capturePeriod();
        break;
    case protocol::Request::pcmStop:
        if (captureState_ != StreamState::running)
            return status(protocol::Status::ioError, responseCapacity);
        capture_->stop();
        captureState_ = StreamState::stopped;
        captureCredit_ = 0;
        // The buffers still queued come back empty on the next pass.
        clock_->notify();
        break;
    case protocol::Request::pcmRelease:
        if (captureState_ != StreamState::prepared &&
            captureState_ != StreamState::stopped) {
            return status(protocol::Status::ioError, responseCapacity);
        }
        capture_->release();
        captureState_ = StreamState::released;
        captureCredit_ = 0;
        clock_->notify();
        break;
    default:
        return status(protocol::Status::notSupported, responseCapacity);
    }
    rearmClock();
    return status(protocol::Status::ok, responseCapacity);
}

/* A receive buffer is the data the guest asks for followed by a status. */
uml::virtio::VhostUserQueueResult VirtioSoundDevice::processReceive(
    std::span<const std::uint8_t> request,
    std::size_t responseCapacity)
{
    if (responseCapacity < sizeof(protocol::PcmStatus))
        return complete({});
    const auto reply = [&](protocol::Status value,
                           std::vector<std::uint8_t> pcm = {}) {
        const auto tail = toBytes(protocol::PcmStatus {
            .status = value,
            .latencyBytes = 0,
        });
        pcm.insert(pcm.end(), tail.begin(), tail.end());
        return complete(std::move(pcm));
    };
    if (request.size() < sizeof(protocol::PcmTransfer))
        return reply(protocol::Status::badMessage);
    const auto transfer = fromBytes<protocol::PcmTransfer>(request);
    if (transfer.streamId != protocol::inputStreamId)
        return reply(protocol::Status::badMessage);
    switch (captureState_) {
    case StreamState::prepared:
        // The driver queues its buffers before it starts the stream.
        return {};
    case StreamState::running:
        break;
    case StreamState::stopped:
    case StreamState::released:
        // A stream that is not recording returns its buffers without data.
        return reply(protocol::Status::ok);
    default:
        return reply(protocol::Status::badMessage);
    }
    const std::size_t pcmBytes = responseCapacity - sizeof(protocol::PcmStatus);
    if (pcmBytes != captureParameters_.periodBytes)
        return reply(protocol::Status::badMessage);
    advanceCapture(clock_->now());
    if (captureCredit_ < pcmBytes) {
        // The next period of real time has not passed yet; the clock wakes
        // the transport when it has.
        rearmClock();
        return {};
    }
    captureCredit_ -= captureParameters_.periodBytes;
    std::vector<std::uint8_t> pcm(pcmBytes);
    const auto filled = std::min(
        capture_->read(pcm), pcm.size());
    // What the source did not supply is silence.
    std::fill(pcm.begin() + static_cast<std::ptrdiff_t>(filled), pcm.end(), 0);
    return reply(protocol::Status::ok, std::move(pcm));
}

} // namespace uml::audio
