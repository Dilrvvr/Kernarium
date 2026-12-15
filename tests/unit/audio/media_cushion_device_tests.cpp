// SPDX-License-Identifier: GPL-2.0-or-later

// The media cushion in the device (media_cushion.hpp, virtio_sound_device.cpp):
// a media stream completes its periods before the output consumes them while
// the application keeps media going behind its edge, holds the last one back,
// reports the sound ahead with every completion, plays out at a stop, drains in
// front and drops at a flush. The output is a model of the player on a test
// clock: it consumes one period of real time per period.

#include "audio_background.hpp"
#include "capture_source.hpp"
#include "period_clock.hpp"
#include "playback_sink.hpp"
#include "protocol.hpp"
#include "require.hpp"
#include "test_clock.hpp"
#include "virtio_sound_device.hpp"
#include "wire_bytes.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <iterator>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include <unistd.h>

namespace {

namespace protocol = uml::audio::protocol;

using uml::audio::AudioBackground;
using uml::audio::ActivityEvent;
using uml::audio::BackgroundMode;
using uml::audio::PlaybackCompletion;
using uml::audio::PlaybackEnqueueResult;
using uml::audio::PlaybackOutcome;
using uml::testing::bytes;
using uml::testing::load;
using uml::testing::require;
using uml::audio_testing::TestClock;

using namespace std::chrono_literals;

// The deep output: 2048-frame periods (42.67 ms), four in the guest's ring.
constexpr std::uint32_t periodFrames = 2048;
constexpr std::uint32_t periodBytes = periodFrames * protocol::frameBytes;
constexpr std::uint32_t ringPeriods = 4;
constexpr auto period = std::chrono::nanoseconds(
    static_cast<std::int64_t>(periodFrames) * 1'000'000'000LL /
    protocol::sampleRate);
// What the player's own output takes to be heard.
constexpr std::uint32_t outputLatencyFrames = 2400;
constexpr std::size_t threeSeconds = 70;

/* The player of the Apple output, as the cushion needs it: it holds the
 * periods the guest gave (and the ones reserved beyond them) and consumes one
 * per period of real time while it plays. */
class PlayerSink final : public uml::audio::PlaybackSink {
public:
    explicit PlayerSink(std::shared_ptr<TestClock> clockToFollow)
        : clock(std::move(clockToFollow))
    {
        head = clock->time;
    }

    bool configure(const uml::audio::PlaybackParameters& parameters) override
    {
        ++configures;
        guest = parameters.bufferBytes / parameters.periodBytes;
        capacity = guest;
        each = std::chrono::nanoseconds(
            static_cast<std::int64_t>(
                parameters.periodBytes / protocol::frameBytes) *
            1'000'000'000LL / protocol::sampleRate);
        return true;
    }
    bool prepare() override
    {
        ++prepares;
        return true;
    }
    bool start() override
    {
        if (started)
            return true;
        ++starts;
        started = true;
        faulted = false;
        playing = true;
        head = clock->time;
        return true;
    }
    void stop() noexcept override
    {
        ++stops;
        started = false;
        playing = false;
    }
    void release() noexcept override
    {
        ++releases;
        started = false;
        playing = false;
        dropAll();
    }
    void reset() noexcept override
    {
        ++resets;
        started = false;
        faulted = false;
        playing = false;
        queue.clear();
        completions.clear();
        capacity = 0;
        held = false;
    }
    PlaybackEnqueueResult enqueue(
        std::uint64_t requestId, std::span<const std::uint8_t>) override
    {
        if (faulted)
            return PlaybackEnqueueResult::discarded;
        if (queue.size() >= capacity)
            return PlaybackEnqueueResult::retry;
        if (queue.empty()) {
            head = std::max(head, clock->time);
            dry = false;
        }
        queue.push_back(requestId);
        return PlaybackEnqueueResult::accepted;
    }
    void handleEvents() override {}
    bool takeCompletion(PlaybackCompletion& completion) override
    {
        if (completions.empty())
            return false;
        completion = completions.front();
        completions.pop_front();
        return true;
    }
    bool reserve(std::size_t periods) override
    {
        reserveCalls.push_back(periods);
        capacity = guest + periods;
        return true;
    }
    void markAhead(std::uint64_t requestId) noexcept override
    {
        marked.insert(requestId);
    }
    void hold(bool value) noexcept override
    {
        held = value;
        holds.push_back(value);
        trace.push_back(value ? 'h' : 'r');
        // A resumed player consumes from now.
        head = std::max(head, clock->time);
    }
    void flushQueued() noexcept override
    {
        ++flushes;
        trace.push_back('f');
        dropAll();
    }
    std::uint32_t outputLatencyBytes() const noexcept override
    {
        return outputLatencyFrames * protocol::frameBytes;
    }

    /* Time passes: the player consumes what it would have, and runs dry when
     * it has nothing. */
    void advance()
    {
        const auto time = clock->time;
        while (playing && !held) {
            if (queue.empty()) {
                if (time > head) {
                    if (!dry) {
                        dry = true;
                        ++underruns;
                    }
                    head = time;
                }
                break;
            }
            if (head + each > time)
                break;
            head += each;
            completions.push_back({
                .requestId = queue.front(),
                .latencyBytes = outputLatencyFrames * protocol::frameBytes,
                .outcome = PlaybackOutcome::played,
            });
            playedOrder.push_back(queue.front());
            queue.pop_front();
            ++consumed;
        }
    }

    // Everything it holds goes back, discarded.
    void dropAll()
    {
        for (const auto id : queue) {
            completions.push_back({
                .requestId = id,
                .latencyBytes = 0,
                .outcome = PlaybackOutcome::discarded,
            });
        }
        queue.clear();
    }

    // A terminal output fault stops the player and returns its tickets.
    void failOutput()
    {
        started = false;
        playing = false;
        faulted = true;
        dropAll();
    }

    std::shared_ptr<TestClock> clock;
    std::deque<std::uint64_t> queue;
    std::deque<PlaybackCompletion> completions;
    std::set<std::uint64_t> marked;
    std::vector<std::size_t> reserveCalls;
    std::vector<bool> holds;
    // What it was asked, in order: hold ('h'), resume ('r'), flush ('f').
    std::string trace;
    std::size_t guest {};
    std::size_t capacity {};
    std::chrono::nanoseconds each {period};
    uml::audio::ClockTime head {};
    bool started {};
    bool faulted {};
    bool playing {};
    bool held {};
    bool dry {};
    std::vector<std::uint64_t> playedOrder;
    unsigned configures {};
    unsigned prepares {};
    unsigned starts {};
    unsigned stops {};
    unsigned releases {};
    unsigned resets {};
    unsigned flushes {};
    unsigned consumed {};
    unsigned underruns {};
};

/* The sink that plays nothing: the device times the periods itself. */
using NullSink = std::unique_ptr<uml::audio::PlaybackSink>;

struct Completed final {
    std::uint64_t id {};
    std::uint32_t latencyFrames {};
    uml::audio::ClockTime at {};
};

struct Rig final {
    explicit Rig(bool null = false)
        : clock(std::make_shared<TestClock>())
        , background(std::make_shared<AudioBackground>())
    {
        std::unique_ptr<uml::audio::PlaybackSink> first;
        if (null) {
            first = uml::audio::makeNullPlaybackSink();
        } else {
            auto player = std::make_unique<PlayerSink>(clock);
            sink = player.get();
            first = std::move(player);
        }
        device = std::make_unique<uml::audio::VirtioSoundDevice>(
            std::move(first),
            [this] {
                auto player = std::make_unique<PlayerSink>(clock);
                second = player.get();
                return std::unique_ptr<uml::audio::PlaybackSink>(
                    std::move(player));
            },
            uml::audio::makeSilentCaptureSource(), clock, background);
        sync();
    }

    // The player's time follows the clock.
    void sync()
    {
        if (sink != nullptr)
            sink->advance();
    }

    uml::virtio::VhostUserQueueResult control(
        std::span<const std::uint8_t> request)
    {
        const auto result = device->processQueue(
            protocol::controlQueue, 1, request, 256);
        require(result.action == uml::virtio::VhostUserQueueAction::complete);
        return result;
    }

    void command(protocol::Request request, std::uint32_t stream = protocol::streamId)
    {
        const protocol::PcmHeader header {
            .header = {.code = static_cast<std::uint32_t>(request)},
            .streamId = stream,
        };
        const auto result = control(bytes(header));
        require(static_cast<protocol::Status>(
                    load<protocol::Header>(result.response).code) ==
                protocol::Status::ok);
    }

    void setUp(std::uint32_t period = periodBytes,
        std::uint32_t periods = ringPeriods, std::uint32_t stream = protocol::streamId)
    {
        const protocol::PcmSetParameters selected {
            .header = {
                .header = {.code = static_cast<std::uint32_t>(
                               protocol::Request::pcmSetParameters)},
                .streamId = stream,
            },
            .bufferBytes = period * periods,
            .periodBytes = period,
            .features = 0,
            .channels = protocol::channelCount,
            .format = protocol::PcmFormat::signed16,
            .rate = protocol::PcmRate::rate48000,
            .padding = 0,
        };
        const auto result = control(bytes(selected));
        require(static_cast<protocol::Status>(
                    load<protocol::Header>(result.response).code) ==
                protocol::Status::ok);
        command(protocol::Request::pcmPrepare, stream);
    }

    void start(std::uint32_t stream = protocol::streamId)
    {
        command(protocol::Request::pcmStart, stream);
    }

    /* The application keeps media going behind its edge, with a cushion of
     * `milliseconds`. */
    void media(std::uint32_t milliseconds = 3000)
    {
        background->setMode(BackgroundMode::media);
        background->setCushion(milliseconds);
    }

    /* The guest hands in one period; false when the device leaves it
     * waiting (the guest's ring is full). With `transportRetries` the period
     * stays on the guest's ring, as the transport keeps it, and is offered
     * again when the device wakes the transport (`serve`). */
    bool give(std::uint8_t value = 0x5a,
        std::uint32_t stream = protocol::streamId,
        std::uint32_t period = periodBytes)
    {
        if (offer(value, stream, period))
            return true;
        if (transportRetries)
            ring.push_back({value, stream, period});
        return false;
    }

    bool offer(std::uint8_t value, std::uint32_t stream, std::uint32_t period)
    {
        const std::uint64_t id = nextId;
        const protocol::PcmTransfer transfer {.streamId = stream};
        std::vector<std::uint8_t> request = bytes(transfer);
        request.resize(request.size() + period, value);
        const auto result = device->processQueue(
            protocol::transmitQueue, id, request, sizeof(protocol::PcmStatus));
        if (result.action == uml::virtio::VhostUserQueueAction::complete) {
            // Answered at once, as a stream that is gone answers: played.
            const auto status = load<protocol::PcmStatus>(result.response);
            require(status.status == protocol::Status::ok,
                "a period returned with the released stream is played");
            ++nextId;
            given.push_back(id);
            finished.insert(id);
            all.push_back({id, status.latencyBytes / protocol::frameBytes,
                clock->time});
            return true;
        }
        if (result.action != uml::virtio::VhostUserQueueAction::defer) {
            // The ring is full: the guest waits.
            require(result.action == uml::virtio::VhostUserQueueAction::retry);
            return false;
        }
        ++nextId;
        given.push_back(id);
        return true;
    }

    /* The transport: the descriptor is readable, the device drains and every
     * completion is taken. */
    std::vector<Completed> serve()
    {
        clock->fire();
        device->drainEventSource();
        // The transport asks for what lies on the guest's ring when the
        // device woke it, and not otherwise.
        if (transportRetries && clock->notifyCount != wokenAt) {
            wokenAt = clock->notifyCount;
            while (!ring.empty() &&
                offer(ring.front().value, ring.front().stream, ring.front().period)) {
                ring.pop_front();
            }
        }
        std::vector<Completed> out;
        uml::virtio::VhostUserQueueCompletion completion;
        while (device->takeQueueCompletion(completion)) {
            const auto status = load<protocol::PcmStatus>(completion.response);
            require(status.status == protocol::Status::ok);
            out.push_back({completion.requestId,
                status.latencyBytes / protocol::frameBytes, clock->time});
            // No period completes twice, and none that was never given.
            require(finished.insert(completion.requestId).second,
                "a period completed twice");
            require(std::find(given.begin(), given.end(),
                        completion.requestId) != given.end(),
                "a period nobody gave completed");
            all.push_back(out.back());
        }
        return out;
    }

    // Time passes; the player and the device see it.
    std::vector<Completed> advance(std::chrono::nanoseconds time)
    {
        clock->time += time;
        sync();
        return serve();
    }

    // The periods the guest has not been given back.
    [[nodiscard]] std::size_t outstanding() const
    {
        return given.size() - finished.size();
    }

    /* One period of real time: the guest, which refills `rate` periods of real
     * time, gives what it can, and the device and the output run. */
    void tick(bool guestRuns, double rate = 2.0)
    {
        advance(period);
        if (guestRuns) {
            budget += rate;
            while (budget >= 1.0 && give(value)) {
                budget -= 1.0;
                (void)serve();
            }
            // A guest that is waiting for its ring does not save the time.
            budget = std::min(budget, rate);
        }
        minOutstanding = std::min(minOutstanding, outstanding());
    }

    /* The periods the guest was told are played and the output has not. */
    [[nodiscard]] std::size_t ahead() const
    {
        if (sink == nullptr)
            return 0;
        const auto queued = sink->queue.size();
        return queued > outstanding() ? queued - outstanding() : 0;
    }

    struct OnTheRing final {
        std::uint8_t value {};
        std::uint32_t stream {};
        std::uint32_t period {};
    };

    std::shared_ptr<TestClock> clock;
    std::shared_ptr<AudioBackground> background;
    bool transportRetries {};
    std::deque<OnTheRing> ring;
    unsigned wokenAt {};
    PlayerSink* sink {};
    PlayerSink* second {};
    std::unique_ptr<uml::audio::VirtioSoundDevice> device;
    std::uint64_t nextId = 100;
    std::vector<std::uint64_t> given;
    std::set<std::uint64_t> finished;
    std::vector<Completed> all;
    double budget {};
    std::uint8_t value {0x5a};
    std::size_t minOutstanding {1000};
};

/* Builds the cushion: the guest refills at `rate` times real time until the
 * cushion is `periods` deep; returns the periods of real time it took. */
std::size_t build(Rig& rig, std::size_t periods, double rate)
{
    for (int index = 0; index < 4 * 24 * 60; ++index) {
        if (rig.ahead() >= periods)
            return static_cast<std::size_t>(index);
        rig.tick(true, rate);
    }
    return 100000;
}

void startMedia(Rig& rig, std::uint32_t milliseconds = 3000)
{
    rig.media(milliseconds);
    rig.setUp();
    // The guest fills its ring before it starts.
    for (std::uint32_t index = 0; index < ringPeriods; ++index)
        require(rig.give());
    rig.start();
}

// --- the rules --------------------------------------------------------------

void aStreamWithNoDepthIsExactlyToday()
{
    Rig rig;
    rig.background->setMode(BackgroundMode::media);
    rig.setUp();
    for (std::uint32_t index = 0; index < ringPeriods; ++index)
        require(rig.give());
    rig.start();
    require(rig.serve().empty(), "nothing completes before the output plays");
    require(rig.sink->reserveCalls.empty(), "no room is reserved");
    // The guest's ring is full: one more waits.
    require(!rig.give(), "the ring is the guest's four periods");
    for (int index = 0; index < 8; ++index) {
        const auto done = rig.advance(period);
        require(done.size() == 1, "one period completes as the output consumes it");
        require(done[0].latencyFrames == outputLatencyFrames,
            "reporting the output's own latency, nothing else");
        require(rig.give(), "and the guest gives another");
    }
    // The last outstanding period completes too: nothing is held back.
    for (int index = 0; index < 5; ++index)
        (void)rig.advance(period);
    require(rig.outstanding() == 0, "everything completed as it played");
    require(rig.sink->holds.empty() && rig.sink->flushes == 0,
        "nothing of the cushion was asked of the output");
    rig.background->setPlaybackHeld(true);
    rig.background->flushCushion();
    (void)rig.advance(period);
    require(rig.sink->holds.empty() && rig.sink->flushes == 0,
        "the host's words need a depth");
}

void aCushionThatIsNotAllowedInFrontChangesNothing()
{
    Rig rig;
    rig.background->setCushion(3000);
    rig.setUp();
    for (std::uint32_t index = 0; index < ringPeriods; ++index)
        require(rig.give());
    rig.start();
    require(rig.serve().empty(), "front: nothing completes early");
    const auto done = rig.advance(period);
    require(done.size() == 1 && done[0].latencyFrames == outputLatencyFrames,
        "front: one completion per consumed period");
}

void theCushionBuildsAndEveryCompletionReportsTheSoundAhead()
{
    Rig rig;
    startMedia(rig);
    const auto early = rig.serve();
    require(early.size() == 3, "the ring gives three periods back");
    require(rig.sink->reserveCalls.size() == 1 &&
            rig.sink->reserveCalls[0] == threeSeconds,
        "room for three seconds of the stream's periods");
    for (std::size_t index = 0; index < early.size(); ++index) {
        require(early[index].latencyFrames ==
                (index + 1) * periodFrames + outputLatencyFrames,
            "the periods ahead plus the output's own latency");
        require(rig.sink->marked.count(early[index].id) == 1,
            "the sink was told the sound is the cushion");
    }
    require(rig.outstanding() == 1, "one period is held back");
    // The output consumes the periods the guest already has: no completion.
    const auto done = rig.advance(period);
    require(done.empty(), "consuming a period the guest was told of completes nothing");
    // The guest refills; each period lets one go.
    require(rig.give(), "a free place in the ring");
    const auto next = rig.serve();
    require(next.size() == 1, "an arrival lets the oldest go");
    require(next[0].latencyFrames == (3 - 1 + 1) * periodFrames + outputLatencyFrames,
        "the sound ahead: three, less the one consumed, plus the one completed");
}

void theHoldBackKeepsTheGuestsRingFromEverRunningEmpty()
{
    for (const double rate : {1.07, 1.5, 2.0}) {
        Rig rig;
        startMedia(rig);
        (void)rig.serve();
        for (int index = 0; index < 4000; ++index) {
            rig.tick(true, rate);
            require(rig.outstanding() >= 1,
                "the guest's ring is never empty while the cushion is on");
        }
    }
}

void aStallShorterThanTheCushionLosesNoSoundAndRestartsNothing()
{
    for (const int milliseconds : {500, 1000, 2000, 2900}) {
        Rig rig;
        startMedia(rig);
        (void)rig.serve();
        require(build(rig, threeSeconds, 2.0) < 100000, "the cushion builds");
        const auto starts = rig.sink->starts;
        const auto stops = rig.sink->stops;
        const auto releases = rig.sink->releases;
        const auto before = rig.sink->underruns;
        const int stall = milliseconds * 1000 / 42667;
        for (int index = 0; index < stall; ++index) {
            rig.tick(false);
            require(rig.outstanding() >= 1, "the guest's ring never empties");
            require(!rig.sink->queue.empty(), "the output never runs dry");
        }
        require(rig.sink->underruns == before, "no sound is lost");
        // The guest comes back and refills.
        for (int index = 0; index < 60; ++index)
            rig.tick(true);
        require(rig.sink->underruns == before, "and none after");
        require(rig.sink->starts == starts && rig.sink->stops == stops &&
                rig.sink->releases == releases,
            "the stream is never restarted");
        require(rig.sink->flushes == 0, "nothing was dropped");
    }
}

/* Past the cushion the output runs dry, which no cushion prevents; the
 * guest's ring still keeps its last period until the hold-back's bound. */
void aStallLongerThanTheCushionKeepsTheRingUntilTheBound()
{
    Rig rig;
    startMedia(rig);
    (void)rig.serve();
    require(build(rig, threeSeconds, 2.0) < 100000);
    // The cushion, the guest's ring and four seconds more.
    for (int index = 0; index < 164; ++index) {
        rig.tick(false);
        require(rig.outstanding() >= 1, "the ring keeps a period");
    }
    require(rig.sink->underruns > 0, "the output ran dry, which no cushion prevents");
    // The guest comes back: one period waits for the next arrival.
    for (int index = 0; index < 30; ++index)
        rig.tick(true);
    require(rig.outstanding() >= 1);
}

void aLateWorkerLosesNoCushionSoundAndOnlySlowsTheRefill()
{
    for (const int milliseconds : {500, 1000, 2000}) {
        Rig rig;
        startMedia(rig);
        (void)rig.serve();
        require(build(rig, threeSeconds, 2.0) < 100000);
        const auto before = rig.sink->underruns;
        // The service thread does not run: the player consumes on, and the
        // device hears of it late.
        rig.clock->time += std::chrono::milliseconds(milliseconds);
        rig.sink->advance();
        require(rig.sink->underruns == before && !rig.sink->queue.empty(),
            "the cushion plays without the worker");
        // The worker runs again: it takes what happened in one go.
        (void)rig.serve();
        require(rig.outstanding() >= 1, "the guest's ring is whole");
        // The refill goes on, from a cushion that is lower by what played.
        const auto low = rig.ahead();
        for (int index = 0; index < 4 * 24; ++index)
            rig.tick(true);
        require(rig.ahead() > low, "and builds again");
        require(rig.sink->underruns == before, "without a gap");
    }
}

void aCushionBuildsAtTheRateTheGuestRefillsAbovePlayback()
{
    // About depth / (rate - 1) of real time: the figures the hand-back names.
    const std::pair<double, std::size_t> cases[] = {{1.07, 1000}, {1.5, 140}, {2.0, 70}};
    for (const auto& [rate, expected] : cases) {
        Rig rig;
        startMedia(rig);
        (void)rig.serve();
        const auto took = build(rig, threeSeconds, rate);
        std::printf("a three second cushion builds in %zu periods (%.1f s) at %.2fx\n",
            took, static_cast<double>(took) * 42.667 / 1000.0, rate);
        require(took + 5 >= expected - expected / 10 &&
                took <= expected + expected / 10 + 8,
            "the build takes the depth over the surplus");
    }
}

void theLastPeriodTheOutputConsumesIsHeldBackUntilTheNextArrival()
{
    Rig rig;
    rig.media();
    rig.setUp();
    require(rig.give());
    rig.start();
    require(rig.serve().empty());
    // The output consumes the only period: the guest is not told.
    require(rig.advance(period).empty(), "the last outstanding period is kept");
    require(rig.outstanding() == 1);
    // The next arrival lets it go.
    require(rig.give());
    const auto done = rig.serve();
    require(done.size() == 1 && done[0].latencyFrames == outputLatencyFrames,
        "released by the arrival, with nothing ahead");
}

void aHeldBackPeriodIsLetGoAfterItsBoundAndAtAStop()
{
    {
        Rig rig;
        rig.media();
        rig.setUp();
        require(rig.give());
        rig.start();
        (void)rig.advance(period);
        require(rig.outstanding() == 1);
        require(rig.advance(4s).empty(), "not before five seconds");
        const auto done = rig.advance(1s + 50ms);
        require(done.size() == 1, "an ALSA drain that waits for it is let go");
        require(rig.clock->armed.value_or(rig.clock->time) >= rig.clock->time,
            "and no deadline is left");
    }
    {
        Rig rig;
        rig.media();
        rig.setUp();
        require(rig.give());
        rig.start();
        (void)rig.advance(period);
        rig.command(protocol::Request::pcmStop);
        const auto done = rig.serve();
        require(done.size() == 1, "a stop lets it go");
    }
}

void aFullCushionGivesOnePeriodBackForEveryOneThePlayerConsumes()
{
    Rig rig;
    startMedia(rig);
    (void)rig.serve();
    require(build(rig, threeSeconds, 2.0) < 100000);
    const auto before = rig.all.size();
    for (int index = 0; index < 100; ++index)
        rig.tick(true);
    const auto completed = rig.all.size() - before;
    require(completed >= 98 && completed <= 102,
        "the guest runs at real time once the cushion is full");
    require(rig.ahead() >= threeSeconds - 1 && rig.ahead() <= threeSeconds + 1,
        "and the cushion stays at its depth");
    // Every completion reports the sound ahead: three seconds, about.
    const auto& last = rig.all.back();
    require(last.latencyFrames + periodFrames >= threeSeconds * periodFrames &&
            last.latencyFrames <= (threeSeconds + 2) * periodFrames + outputLatencyFrames,
        "three seconds ahead, reported");
}

void theCushionDrainsQuietlyInFront()
{
    Rig rig;
    startMedia(rig);
    (void)rig.serve();
    require(build(rig, threeSeconds, 2.0) < 100000);
    // The application returns to the front.
    rig.background->setMode(BackgroundMode::front);
    const auto start = rig.all.size();
    std::vector<std::uint32_t> latencies;
    std::size_t gap = 0;
    std::size_t longestGap = 0;
    int ticks = 0;
    while (rig.ahead() > 1 && ticks < 4000) {
        const auto before = rig.all.size();
        rig.tick(true);
        if (rig.all.size() == before) {
            ++gap;
            longestGap = std::max(longestGap, gap);
        } else {
            gap = 0;
            latencies.push_back(rig.all.back().latencyFrames);
        }
        ++ticks;
    }
    require(ticks >= 2 * static_cast<int>(threeSeconds) - 6 &&
            ticks <= 2 * static_cast<int>(threeSeconds) + 6,
        "a three second cushion drains in six seconds");
    const auto completed = rig.all.size() - start;
    require(completed >= static_cast<std::size_t>(ticks) / 2 - 3 &&
            completed <= static_cast<std::size_t>(ticks) / 2 + 3,
        "the guest ran at half of real time meanwhile");
    require(longestGap <= 3, "no jump: a completion at least every few periods");
    require(latencies.front() > latencies.back() + 30 * periodFrames,
        "the reported delay shrinks with the cushion");
    // The guest's ring never empties on the way out either.
    require(rig.minOutstanding >= 1);
    // Later, a period completes as the player consumes it.
    for (int index = 0; index < 20; ++index)
        rig.tick(true);
    const auto done = rig.advance(period);
    require(rig.ahead() <= 1);
    (void)done;
}

void thePersonsPauseHoldsThePlayerAndKeepsTheCushion()
{
    Rig rig;
    startMedia(rig);
    (void)rig.serve();
    require(build(rig, threeSeconds, 2.0) < 100000);
    const auto ahead = rig.ahead();
    rig.background->setPlaybackHeld(true);
    (void)rig.serve();
    require(rig.sink->held && rig.sink->holds.size() == 1 && rig.sink->holds[0],
        "the player was told to wait");
    // The guest writes the silence of its own pause; nothing is consumed and
    // the cushion does not grow.
    for (int index = 0; index < 40; ++index)
        rig.tick(true);
    require(rig.ahead() <= ahead + 1, "the cushion does not grow while held");
    require(rig.sink->queue.size() >= ahead, "and none of it is lost");
    require(rig.outstanding() >= 1, "the guest's ring keeps a period");
    // Resume: the sound plays on where it was.
    rig.background->setPlaybackHeld(false);
    (void)rig.serve();
    require(!rig.sink->held && rig.sink->holds.size() == 2);
    const auto consumed = rig.sink->consumed;
    for (int index = 0; index < 10; ++index)
        rig.tick(true);
    require(rig.sink->consumed >= consumed + 9, "the player consumes again");
    require(rig.sink->flushes == 0, "nothing was dropped");
}

void aFlushDropsTheCushionAndEveryPeriodCompletesOnce()
{
    Rig rig;
    startMedia(rig);
    (void)rig.serve();
    require(build(rig, threeSeconds, 2.0) < 100000);
    rig.background->flushCushion();
    (void)rig.serve();
    require(rig.sink->flushes == 1, "the player dropped what it held");
    require(rig.ahead() == 0, "nothing is ahead");
    // The periods the guest still owed are timed, not completed at once.
    const auto owed = rig.outstanding();
    require(owed >= 1 && owed <= ringPeriods);
    for (int index = 0; index < 12; ++index)
        rig.tick(true);
    // The latency no longer holds the seconds that were dropped.
    require(rig.all.back().latencyFrames < 20 * periodFrames,
        "the reported delay is the new sound's");
    require(rig.minOutstanding >= 1);
    // A second flush with the same generation does nothing.
    (void)rig.serve();
    require(rig.sink->flushes == 1);
}

void aStopPlaysTheCushionOutAndTheSinkStopsWhenItHas()
{
    Rig rig;
    startMedia(rig);
    (void)rig.serve();
    require(build(rig, 20, 2.0) < 100000);
    rig.command(protocol::Request::pcmStop);
    (void)rig.serve();
    require(rig.sink->stops == 0, "the output plays on after the guest's stop");
    // The guest starts again before it ends: no start of the sink.
    const auto starts = rig.sink->starts;
    rig.command(protocol::Request::pcmStart);
    require(rig.sink->starts == starts, "a sink that never stopped needs no start");
    rig.command(protocol::Request::pcmStop);
    for (int index = 0; index < 100 && rig.sink->stops == 0; ++index)
        (void)rig.advance(period);
    require(rig.sink->stops == 1, "stopped once the sound has played");
    require(rig.sink->flushes == 0 && rig.sink->consumed > 20,
        "and the sound played, not dropped");
    require(rig.sink->queue.empty(),
        "with the guest's own periods played too, not cut off");
}

/* The output's wait ended while the guest was stopped: everything the sink
 * held went back discarded. The periods the guest still owes are the device's
 * to pace, and a stopped stream never completes them, so the stop is made when
 * only they remain, and they stay owed for the guest's start, which starts the
 * sink again. */
void aSinkThatGaveUpDuringTheGuestsStopIsStoppedAndStartedAgain()
{
    Rig rig;
    startMedia(rig);
    (void)rig.serve();
    require(build(rig, 20, 2.0) < 100000);
    const auto owed = rig.outstanding();
    require(owed > 0, "the guest owes periods");
    rig.command(protocol::Request::pcmStop);
    (void)rig.serve();
    require(rig.sink->stops == 0, "the output plays on after the guest's stop");
    rig.sink->dropAll();
    for (int index = 0; index < 100 && rig.sink->stops == 0; ++index)
        (void)rig.advance(period);
    require(rig.sink->stops == 1, "the sink is stopped once only paced periods remain");
    require(rig.outstanding() == owed, "and what the guest owes stays owed");
    const auto starts = rig.sink->starts;
    rig.command(protocol::Request::pcmStart);
    require(rig.sink->starts == starts + 1, "the guest's start starts the sink");
    for (int index = 0; index < 100 && rig.outstanding() != 0; ++index)
        (void)rig.advance(period);
    require(rig.outstanding() <= 1, "and the periods it owed are completed by the stream");
}

void aReleasePlaysOutAndANewSetupEndsIt()
{
    {
        Rig rig;
        startMedia(rig);
        (void)rig.serve();
        require(build(rig, 20, 2.0) < 100000);
        rig.command(protocol::Request::pcmStop);
        rig.command(protocol::Request::pcmRelease);
        (void)rig.serve();
        require(rig.outstanding() == 0,
            "a release returns every period at once");
        require(rig.sink->releases == 0, "the sink plays what it holds");
        for (int index = 0; index < 100 && rig.sink->releases == 0; ++index)
            (void)rig.advance(period);
        require(rig.sink->releases == 1 && rig.sink->flushes == 0,
            "released when it has played out");
    }
    {
        Rig rig;
        startMedia(rig);
        (void)rig.serve();
        require(build(rig, 20, 2.0) < 100000);
        rig.command(protocol::Request::pcmStop);
        rig.command(protocol::Request::pcmRelease);
        // The next track sets the stream up again while the sink plays out.
        rig.command(protocol::Request::pcmPrepare);
        require(rig.sink->flushes == 1 && rig.sink->releases == 1,
            "a new setup ends the play-out");
        (void)rig.serve();
        require(rig.outstanding() == 0, "and the guest owes nothing");
    }
}

void aResetDropsTheCushion()
{
    Rig rig;
    startMedia(rig);
    (void)rig.serve();
    require(build(rig, 30, 2.0) < 100000);
    rig.device->reset();
    require(rig.sink->resets == 1);
    rig.setUp();
    for (std::uint32_t index = 0; index < ringPeriods; ++index)
        require(rig.give());
    rig.start();
    // A fresh stream: three periods early, none left over from before.
    require(rig.serve().size() <= 3);
}

void theStreamsOwnPeriodDecidesWhetherItIsMedia()
{
    {
        // The low-latency output: 240-frame periods, in the media mode with a
        // depth: no cushion.
        Rig rig;
        rig.media();
        rig.setUp(960, 4);
        for (int index = 0; index < 4; ++index)
            require(rig.give(0x5a, protocol::streamId, 960));
        rig.start();
        require(rig.serve().empty(), "a short period is not a media stream");
        require(rig.sink->reserveCalls.empty());
        require(rig.advance(5ms).size() == 1, "completes as it plays");
    }
    {
        // The long period decides, not the stream's number: a short stream 0
        // has none and the long stream 2 has one (deep-only playback rides
        // stream 0, which every row above covers).
        Rig rig;
        rig.media();
        rig.setUp(960, 4, protocol::streamId);
        rig.setUp(periodBytes, ringPeriods, protocol::secondStreamId);
        require(rig.second != nullptr);
        for (std::uint32_t index = 0; index < ringPeriods; ++index) {
            require(rig.give(0x5a, protocol::streamId, 960));
            require(rig.give(0x5a, protocol::secondStreamId, periodBytes));
        }
        rig.start(protocol::streamId);
        rig.start(protocol::secondStreamId);
        (void)rig.serve();
        require(rig.sink->reserveCalls.empty() &&
                rig.second->reserveCalls.size() == 1,
            "the second stream, with the long period, has the cushion");
    }
}

void theNullOutputModelsTheCushionToo()
{
    Rig rig(true);
    rig.media();
    rig.setUp();
    for (std::uint32_t index = 0; index < ringPeriods; ++index)
        require(rig.give());
    rig.start();
    const auto early = rig.serve();
    require(early.size() == 3, "three periods early on the output that plays nothing");
    for (std::size_t index = 0; index < early.size(); ++index)
        require(early[index].latencyFrames == (index + 1) * periodFrames);
    // The guest runs at twice real time for a while; the device times the
    // periods as the output would have played them.
    std::size_t minimum = 1000;
    for (int index = 0; index < 400; ++index) {
        rig.advance(period);
        for (int again = 0; again < 2; ++again)
            (void)rig.give();
        (void)rig.serve();
        minimum = std::min(minimum, rig.outstanding());
    }
    require(minimum >= 1, "the guest's ring never empties");
    require(!rig.all.empty() && rig.all.back().latencyFrames >= 60 * periodFrames,
        "the reported delay is the cushion: about three seconds");
    // A stall of the guest: the model keeps its time, and the cushion pays.
    const auto full = rig.all.back().latencyFrames;
    for (int index = 0; index < 35; ++index) {
        (void)rig.advance(period);
        require(rig.outstanding() >= 1, "the guest's ring keeps a period");
    }
    for (int index = 0; index < 4; ++index)
        (void)rig.give();
    const auto after = rig.serve();
    require(!after.empty(), "the guest's periods complete again");
    require(after.back().latencyFrames + 25 * periodFrames <= full,
        "the delay fell by what the stall played");
}

void theNullOutputHoldsTheCushionWhileTheMediaIsHeld()
{
    Rig rig(true);
    rig.media();
    rig.setUp();
    for (std::uint32_t index = 0; index < ringPeriods; ++index)
        require(rig.give());
    rig.start();
    (void)rig.serve();
    for (int index = 0; index < 400; ++index) {
        rig.advance(period);
        for (int again = 0; again < 2; ++again)
            (void)rig.give();
        (void)rig.serve();
    }
    require(!rig.all.empty() && rig.all.back().latencyFrames >= 60 * periodFrames,
        "the cushion is full");
    const auto full = rig.all.back().latencyFrames;
    // The person pauses: ten seconds in which the output plays nothing, so
    // the guest is told nothing is played.
    rig.background->setPlaybackHeld(true);
    const auto before = rig.all.size();
    for (int index = 0; index < 240; ++index) {
        (void)rig.advance(period);
        (void)rig.give();
    }
    require(rig.all.size() == before, "no period completes while it is held");
    // It plays again: the cushion is where it was, and the guest's delay
    // with it.
    rig.background->setPlaybackHeld(false);
    for (int index = 0; index < 20; ++index) {
        (void)rig.advance(period);
        (void)rig.give();
    }
    require(rig.all.size() > before, "the periods complete again");
    require(rig.all.back().latencyFrames + 3 * periodFrames >= full,
        "the cushion the hold kept is still ahead");
    // And the output goes on in real time from there: the periods the cushion
    // held play out over their own time.
    std::size_t completed = 0;
    const auto start = rig.all.size();
    for (int index = 0; index < 50; ++index) {
        (void)rig.advance(period);
        (void)rig.give();
        (void)rig.serve();
        completed = rig.all.size() - start;
    }
    require(completed >= 40 && completed <= 55,
        "about one period completes per period of time");
}


// --- the sound held for the person's pause, across the guest's stream ------

/* What the guest's own pause does to its stream: the audio server stops
 * writing, and after its wait stops and releases the stream. */
void theGuestEndsItsStream(Rig& rig)
{
    for (int index = 0; index < 4; ++index)
        rig.tick(true);
    rig.command(protocol::Request::pcmStop);
    rig.command(protocol::Request::pcmRelease);
    (void)rig.serve();
}

/* The guest sets its stream up again, as the audio server does when the track
 * plays: parameters, prepare, the ring filled, start. */
void theGuestSetsItsStreamUpAgain(Rig& rig,
    std::uint32_t period = periodBytes)
{
    rig.setUp(period);
    // The ring behind the held sound has room only as the output plays it, and
    // a stream that continues behind it takes nothing before its start: what
    // waits stays on the guest's ring, and the transport offers it again when
    // the start wakes it.
    rig.transportRetries = true;
    for (std::uint32_t index = 0; index < ringPeriods; ++index)
        (void)rig.give(0x5a, protocol::streamId, period);
    rig.start();
    (void)rig.serve();
    rig.transportRetries = false;
    rig.ring.clear();
}

void aStreamTheGuestEndsWhileTheMediaIsHeldKeepsItsSoundForThePlay()
{
    Rig rig;
    startMedia(rig);
    (void)rig.serve();
    require(build(rig, threeSeconds, 2.0) < 100000);
    rig.background->setPlaybackHeld(true);
    (void)rig.serve();
    theGuestEndsItsStream(rig);
    require(rig.outstanding() == 0, "the guest owes nothing");
    const std::vector<std::uint64_t> held(
        rig.sink->queue.begin(), rig.sink->queue.end());
    const auto playedAtHold = rig.sink->playedOrder.size();
    const auto givenAtHold = rig.given.size();
    // The depth and the guest's ring: the retained sound at most.
    require(held.size() >= threeSeconds &&
            held.size() <= threeSeconds + ringPeriods,
        "the sink holds the cushion and the guest's ring, no more");
    require(rig.sink->stops == 0 && rig.sink->releases == 0 &&
            rig.sink->flushes == 0,
        "the sink is neither stopped, released nor flushed");
    require(rig.sink->held && rig.sink->holds.size() == 1,
        "and it still waits: the hold does not end with the stream");
    // A pause of a minute: the sound is where it was.
    const auto consumedWhileHeld = rig.sink->consumed;
    for (int index = 0; index < 60 * 1000 / 42; ++index)
        (void)rig.advance(period);
    require(rig.sink->queue.size() == held.size() &&
            rig.sink->consumed == consumedWhileHeld,
        "nothing of it plays or goes");
    // The Play: the host resumes first, the guest's new stream follows.
    rig.background->setPlaybackHeld(false);
    (void)rig.serve();
    const auto consumedAtResume = rig.sink->consumed;
    const auto completedBefore = rig.all.size();
    (void)rig.advance(period * 3);
    theGuestSetsItsStreamUpAgain(rig);
    require(rig.sink->configures == 1 && rig.sink->prepares == 1 &&
            rig.sink->starts == 1 && rig.sink->releases == 0 &&
            rig.sink->flushes == 0,
        "the sink is not set up again: the new stream continues behind the sound");
    // The new stream plays on: the sound is the held one first, then the new,
    // in order, with nothing missing.
    std::int64_t worst = 0;
    for (int index = 0; index < 4 * 80; ++index) {
        rig.tick(true, 1.0);
        // The position the guest derives from its completions (the frames it
        // was told played, less the delay of the latest completion) against
        // the new stream's frames the output has played: the held sound is the
        // delay's, and the guest's delay shrinks as it plays.
        if (rig.all.size() > completedBefore + 4) {
            const auto& last = rig.all.back();
            const std::int64_t told =
                static_cast<std::int64_t>(rig.all.size() - completedBefore) *
                periodFrames;
            const std::int64_t delay =
                static_cast<std::int64_t>(last.latencyFrames) -
                outputLatencyFrames;
            const std::int64_t playedNew =
                (static_cast<std::int64_t>(rig.sink->consumed) -
                    static_cast<std::int64_t>(consumedAtResume) -
                    static_cast<std::int64_t>(held.size())) *
                periodFrames;
            worst = std::max<std::int64_t>(
                worst, std::llabs(told - delay - playedNew));
        }
    }
    require(worst <= static_cast<std::int64_t>(periodFrames),
        "the position the guest derives is what the output played");
    const std::vector<std::uint64_t> fresh(
        rig.given.begin() + static_cast<std::ptrdiff_t>(givenAtHold),
        rig.given.end());
    const auto& played = rig.sink->playedOrder;
    require(played.size() > playedAtHold + held.size() + 20);
    for (std::size_t index = 0; index < held.size(); ++index)
        require(played[playedAtHold + index] == held[index],
            "the held sound plays first, in order");
    for (std::size_t index = 0; index < 20; ++index) {
        require(played[playedAtHold + held.size() + index] == fresh[index],
            "then the new stream's, with no gap and no skip");
    }
    std::printf("held release: %zu held periods, worst position error %lld frames\n",
        held.size(), static_cast<long long>(worst));
}

std::vector<std::uint64_t> holdAfterTheGuestReleases(
    Rig& rig, BackgroundMode mode)
{
    startMedia(rig);
    (void)rig.serve();
    require(build(rig, threeSeconds, 2.0) < 100000);
    rig.background->setMode(mode);
    if (mode == BackgroundMode::paused)
        rig.sink->playing = false;
    (void)rig.serve();
    theGuestEndsItsStream(rig);
    require(rig.outstanding() == 0 && rig.sink->stops == 0 &&
            rig.sink->releases == 0 && rig.sink->flushes == 0 &&
            rig.sink->queue.size() >= threeSeconds && !rig.sink->held,
        "STOP and RELEASE were deferred with sound still in the sink");
    const std::vector<std::uint64_t> tail(
        rig.sink->queue.begin(), rig.sink->queue.end());
    rig.background->setPlaybackHeld(true);
    (void)rig.serve();
    require(rig.sink->held, "the hold arrived after the deferred release");
    return tail;
}

void aLateBackgroundHoldKeepsTheTailForAMatchingRestart()
{
    Rig rig;
    auto tail = holdAfterTheGuestReleases(rig, BackgroundMode::paused);
    require(tail.size() == threeSeconds + ringPeriods,
        "the paused output retained both the cushion and the released ring");
    const auto playedAtHold = rig.sink->playedOrder.size();
    rig.setUp();
    rig.start();
    (void)rig.advance(period);
    require(rig.sink->configures == 1 && rig.sink->prepares == 1 &&
            rig.sink->starts == 1 && rig.sink->flushes == 0 &&
            rig.sink->releases == 0 && rig.sink->held &&
            std::equal(tail.begin(), tail.end(),
                rig.sink->queue.begin(), rig.sink->queue.end()) &&
            rig.sink->playedOrder.size() == playedAtHold,
        "late background hold: matching setup adopts the whole held tail");

    rig.sink->playing = true;
    rig.background->setMode(BackgroundMode::media);
    rig.background->setPlaybackHeld(false);
    (void)rig.serve();
    (void)rig.advance(period);
    tail.push_back(rig.nextId);
    require(rig.give(), "the new stream can write behind the tail");
    (void)rig.advance(period * (tail.size() - 1));
    const auto& played = rig.sink->playedOrder;
    require(std::equal(tail.begin(), tail.end(),
                played.begin() + playedAtHold, played.end()),
        "late background hold: every old period plays once in order, then new sound");
    std::printf("late background hold: played all %zu old periods once in order\n",
        tail.size() - 1);
}

void aLateFrontHoldStillDropsTheTailAtAMatchingRestart()
{
    Rig rig;
    const auto tail = holdAfterTheGuestReleases(rig, BackgroundMode::front);
    const auto playedAtHold = rig.sink->playedOrder.size();
    rig.setUp();
    require(rig.sink->flushes == 1 && rig.sink->releases == 1 &&
            rig.sink->configures == 2 && rig.sink->queue.empty(),
        "late front hold: matching setup flushes and configures a fresh sink");
    rig.background->setPlaybackHeld(false);
    (void)rig.serve();
    rig.start();
    const auto fresh = rig.nextId;
    require(rig.give());
    (void)rig.advance(period);
    const auto& played = rig.sink->playedOrder;
    require(played.size() == playedAtHold + 1 && played.back() == fresh,
        "late front hold: only the fresh stream plays after setup");
    std::printf("late front hold: matching setup dropped %zu old periods\n",
        tail.size());
}

void aLateBackgroundHoldDoesNotExpireTheReleasedTail()
{
    Rig rig;
    const auto tail = holdAfterTheGuestReleases(rig, BackgroundMode::media);
    const auto playedAtHold = rig.sink->playedOrder.size();
    const auto armedWhileHeld = rig.clock->armed;
    (void)rig.advance(uml::audio::MediaCushion::heldReleaseBound + 1s);
    require(rig.sink->flushes == 0 && rig.sink->releases == 0 &&
            rig.sink->held && std::equal(tail.begin(), tail.end(),
                rig.sink->queue.begin(), rig.sink->queue.end()),
        "late hold past the deadline: the worker leaves the released tail queued");
    require(!armedWhileHeld, "late hold past the deadline: no timed wake was armed");

    rig.background->setPlaybackHeld(false);
    (void)rig.serve();
    (void)rig.advance(period * tail.size());
    const auto& played = rig.sink->playedOrder;
    require(rig.sink->configures == 1 && rig.sink->releases == 1 &&
            rig.sink->flushes == 0 && rig.sink->queue.empty() &&
            std::equal(tail.begin(), tail.end(),
                played.begin() + playedAtHold, played.end()),
        "late hold past the deadline: unhold plays the original tail and releases");
    std::printf("late hold past the deadline: played all %zu old periods without setup\n",
        tail.size());
}

void aLateBackgroundHoldStillDropsTheTailAtADifferentGeometry()
{
    Rig rig;
    const auto tail = holdAfterTheGuestReleases(rig, BackgroundMode::paused);
    rig.setUp(periodBytes / 2);
    require(rig.sink->flushes == 1 && rig.sink->releases == 1 &&
            rig.sink->configures == 2 && rig.sink->queue.empty(),
        "late hold with different geometry: setup flushes the original tail");
    std::printf("late hold with different geometry: setup dropped %zu old periods\n",
        tail.size());
}

void aFaultBeforeAnAdoptedStartRestartsTheSink()
{
    bool recovered = true;
    for (const bool prepareOnly : {false, true}) {
        Rig rig;
        const auto tail = holdAfterTheGuestReleases(rig, BackgroundMode::media);
        if (prepareOnly)
            rig.command(protocol::Request::pcmPrepare);
        else
            rig.setUp();
        require(rig.sink->configures == 1 && rig.sink->prepares == 1 &&
                rig.sink->queue.size() == tail.size(),
            "the prepared stream adopted the healthy tail before the fault");
        rig.sink->failOutput();
        (void)rig.serve();
        require(rig.outstanding() == 0 && rig.sink->queue.empty());
        const auto playedAtFault = rig.sink->playedOrder.size();

        rig.background->setPlaybackHeld(false);
        (void)rig.serve();
        rig.start();
        const auto fresh = rig.nextId;
        require(rig.give());
        (void)rig.advance(period);
        (void)rig.advance(uml::audio::MediaCushion::holdBackBound);
        const auto& played = rig.sink->playedOrder;
        const bool renderedOnce = rig.sink->starts == 2 &&
            played.size() == playedAtFault + 1 && played.back() == fresh &&
            rig.finished.contains(fresh);
        recovered &= renderedOnce;
        std::printf("fault after %s: %s\n",
            prepareOnly ? "PREPARE alone" : "SET_PARAMS and PREPARE",
            renderedOnce ? "fresh period rendered and completed once"
                         : "fresh period did not render and complete once");
    }
    require(recovered,
        "fault after adoption: the next START renders the fresh period once");
}

void aHoldPublishedDuringTheReturnToFrontDoesNotAdoptTheTail()
{
    Rig rig;
    startMedia(rig);
    (void)rig.serve();
    require(build(rig, threeSeconds, 2.0) < 100000);
    theGuestEndsItsStream(rig);
    require(rig.sink->queue.size() >= threeSeconds && rig.sink->releases == 0);

    // Enter the worker turn in media mode. Only after front is published
    // does a hold exist. A split reader across this boundary sees media/held.
    rig.clock->onDrain = [&] {
        const auto before = rig.background->modeWord();
        require(before.mode == BackgroundMode::media && !before.playbackHeld);
        rig.background->setMode(BackgroundMode::front);
        rig.background->setPlaybackHeld(true);
    };
    (void)rig.serve();
    require(rig.sink->held);
    rig.setUp();
    require(rig.sink->flushes == 1 && rig.sink->queue.empty(),
        "front published before hold: matching setup flushes the tail once");
    std::printf("front published before hold: one flush, no periods queued\n");
}

void aFlushPublishedDuringTheReturnToFrontKeepsTheGuestRing()
{
    bool preserved = true;
    for (const auto queued : {1U, ringPeriods}) {
        Rig rig;
        rig.background->setCushion(3000);
        if (queued == 1)
            rig.background->setMode(BackgroundMode::media);
        rig.setUp();
        rig.start();
        for (unsigned index = 0; index < queued; ++index)
            require(rig.give());
        require(rig.outstanding() == queued && rig.sink->queue.size() == queued &&
                rig.sink->marked.empty() && !rig.sink->held);
        const std::vector<std::uint64_t> ring(
            rig.sink->queue.begin(), rig.sink->queue.end());

        // With a full ring, request media just before the worker enters.
        // In both cases front and then the flush arrive during that turn.
        if (queued == ringPeriods)
            rig.background->setMode(BackgroundMode::media);
        rig.clock->onDrain = [&] {
            const auto before = rig.background->modeWord();
            require(before.mode == BackgroundMode::media && !before.playbackHeld);
            rig.background->setMode(BackgroundMode::front);
            rig.background->flushCushion();
        };
        (void)rig.serve();
        (void)rig.advance(period * queued);
        preserved &= rig.sink->flushes == 0 && rig.sink->playedOrder == ring &&
            rig.outstanding() == 0;
        std::printf("front published before flush: %u queued, %zu rendered, %u flushes\n",
            queued, rig.sink->playedOrder.size(), rig.sink->flushes);
    }
    require(preserved, "front published before flush: every guest period plays once without a flush");
}

std::vector<std::uint64_t> holdTheRingAfterTheStoppedCushionDrains(
    Rig& rig, BackgroundMode mode = BackgroundMode::media)
{
    startMedia(rig);
    (void)rig.serve();
    require(build(rig, threeSeconds, 2.0) < 100000);
    for (auto queued = rig.outstanding(); queued < ringPeriods; ++queued)
        require(rig.give());
    rig.command(protocol::Request::pcmStop);
    (void)rig.serve();
    require(rig.sink->stops == 0 && rig.ahead() == threeSeconds);
    (void)rig.advance(period * threeSeconds);
    require(rig.sink->stops == 0 && rig.outstanding() == ringPeriods &&
            rig.sink->queue.size() == ringPeriods,
        "STOP remains deferred with only unmarked guest tickets");

    rig.background->setMode(mode);
    rig.background->setPlaybackHeld(true);
    (void)rig.serve();
    return {rig.sink->queue.begin(), rig.sink->queue.end()};
}

void releaseHeldRing(Rig& rig)
{
    rig.command(protocol::Request::pcmRelease);
    (void)rig.serve();
    require(rig.sink->held && rig.outstanding() == 0 &&
            rig.sink->queue.size() == ringPeriods);
}

void unholdRing(Rig& rig)
{
    rig.background->setPlaybackHeld(false);
    (void)rig.serve();
    (void)rig.advance(period * ringPeriods);
}

void aHeldRingPlaysOutAfterTenMinutesWithoutSetup()
{
    Rig rig;
    const auto ring = holdTheRingAfterTheStoppedCushionDrains(rig);
    const auto playedAtHold = rig.sink->playedOrder.size();
    releaseHeldRing(rig);
    const auto armed = rig.clock->armed;
    (void)rig.advance(uml::audio::MediaCushion::heldReleaseBound + 1s);
    unholdRing(rig);
    const auto& played = rig.sink->playedOrder;
    require(!armed && rig.sink->flushes == 0 && rig.sink->releases == 1 &&
            rig.sink->configures == 1 && rig.sink->queue.empty() &&
            std::equal(ring.begin(), ring.end(),
                played.begin() + playedAtHold, played.end()),
        "ring-only hold past ten minutes: no wake or flush, all four periods play in order");
    std::printf("ring-only hold past ten minutes: four played in order without setup\n");
}

void aHoldAfterTheStoppedCushionDrainsKeepsTheRingAtRelease()
{
    for (const auto mode : {BackgroundMode::media, BackgroundMode::front}) {
        Rig rig;
        auto tail = holdTheRingAfterTheStoppedCushionDrains(rig, mode);
        const auto playedAtHold = rig.sink->playedOrder.size();
        releaseHeldRing(rig);
        require(!rig.clock->armed, "ring-only release: no wake is armed");
        rig.setUp();
        if (mode == BackgroundMode::front) {
            require(rig.sink->flushes == 1 && rig.sink->queue.empty(),
                "front hold before ring release: matching setup flushes once");
            continue;
        }
        require(rig.sink->flushes == 0 && rig.sink->configures == 1 &&
                rig.sink->queue.size() == ringPeriods,
            "ring-only release: matching setup keeps the four released periods");

        rig.start();
        rig.background->setPlaybackHeld(false);
        (void)rig.serve();
        (void)rig.advance(period);
        tail.push_back(rig.nextId);
        require(rig.give());
        (void)rig.advance(period * ringPeriods);
        const auto& played = rig.sink->playedOrder;
        require(std::equal(tail.begin(), tail.end(),
                    played.begin() + playedAtHold, played.end()),
            "ring-only release: all four old periods play once in order before fresh audio");
        std::printf("ring-only release: four old periods played once in order before fresh audio\n");
    }
}

// These operations emit only a few lines, so the pipe fits them before reading.
template<typename Operation>
std::string captureCushionLog(Operation operation)
{
    int channel[2];
    require(::pipe(channel) == 0);
    std::fflush(stderr);
    const auto saved = ::dup(STDERR_FILENO);
    require(saved >= 0 && ::dup2(channel[1], STDERR_FILENO) == STDERR_FILENO);
    ::close(channel[1]);
    operation();
    std::fflush(stderr);
    require(::dup2(saved, STDERR_FILENO) == STDERR_FILENO);
    ::close(saved);

    std::string output;
    char buffer[512];
    for (;;) {
        const auto count = ::read(channel[0], buffer, sizeof(buffer));
        require(count >= 0);
        if (count == 0)
            break;
        output.append(buffer, static_cast<std::size_t>(count));
    }
    ::close(channel[0]);
    return output;
}

void theDeviceReportsTheKeptRingOnce()
{
    Rig rig;
    (void)holdTheRingAfterTheStoppedCushionDrains(rig);
    const auto log = captureCushionLog([&] { releaseHeldRing(rig); });
    constexpr auto line = "Audio cushion: 4 periods kept for the Play\n";
    const auto first = log.find(line);
    require(first != std::string::npos && log.find(line, first + 1) == std::string::npos,
        "kept-ring log: one line naming the four periods kept for the Play");
    std::fputs(line, stdout);
}

void theDeviceReportsHowKeptSoundEnds()
{
    for (const auto* reason : {
             "played out", "dropped (flush)", "dropped (new geometry)",
             "dropped (reset)", "handed to the stream"}) {
        Rig rig;
        (void)holdTheRingAfterTheStoppedCushionDrains(rig);
        releaseHeldRing(rig);
        const auto log = captureCushionLog([&] {
            const std::string_view end(reason);
            if (end == "played out") {
                unholdRing(rig);
            } else if (end == "dropped (flush)") {
                rig.background->flushCushion();
                (void)rig.serve();
            } else if (end == "dropped (new geometry)") {
                rig.setUp(periodBytes / 2);
            } else if (end == "dropped (reset)") {
                rig.device->reset();
            } else {
                rig.setUp();
                rig.start();
                rig.background->setPlaybackHeld(false);
                (void)rig.serve();
            }
        });
        const std::string line =
            std::string("Audio cushion: kept sound ") + reason + ", 4 periods\n";
        const auto first = log.find("Audio cushion: kept sound ");
        require(first != std::string::npos && log.compare(first, line.size(), line) == 0 &&
                log.find("Audio cushion: kept sound ", first + 1) == std::string::npos,
            "kept-ring end log: one line with the disposition and period count");
        std::fputs(line.c_str(), stdout);
    }
}

void requireKeptRingFaultLog(
    const std::string& log, std::string_view end, std::string_view message)
{
    constexpr std::string_view keep = "Audio cushion: 4 periods kept for the Play\n";
    constexpr std::string_view endPrefix = "Audio cushion: kept sound ";
    const auto first = log.find(keep);
    const auto last = log.find(endPrefix);
    require(first != std::string::npos && last != std::string::npos &&
            first < last && log.find(keep, first + keep.size()) == std::string::npos &&
            log.compare(last, end.size(), end) == 0 &&
            log.find(endPrefix, last + endPrefix.size()) == std::string::npos,
        message);
    std::fputs(std::string(end).c_str(), stdout);
}

void theDeviceReportsWhenAFaultDiscardsTheWholeKeptRing()
{
    Rig rig;
    (void)holdTheRingAfterTheStoppedCushionDrains(rig);
    const auto playedAtHold = rig.sink->playedOrder.size();
    const auto log = captureCushionLog([&] {
        releaseHeldRing(rig);
        rig.sink->failOutput();
        (void)rig.serve();
        require(rig.sink->queue.empty() && rig.sink->releases == 1 &&
                rig.sink->playedOrder.size() == playedAtHold);
        rig.device->reset();
    });
    requireKeptRingFaultLog(log, "Audio cushion: kept sound discarded, 4 periods\n",
        "all-discarded kept ring: one discarded end line");
}

void theDeviceReportsPlayedAndDiscardedPeriodsOfAKeptRing()
{
    Rig rig;
    const auto ring = holdTheRingAfterTheStoppedCushionDrains(rig);
    const auto playedAtHold = rig.sink->playedOrder.size();
    const auto log = captureCushionLog([&] {
        releaseHeldRing(rig);
        rig.background->setPlaybackHeld(false);
        (void)rig.serve();
        (void)rig.advance(period * 2);
        require(rig.sink->queue.size() == 2 && rig.sink->releases == 0);
        rig.sink->failOutput();
        (void)rig.serve();
        const auto& played = rig.sink->playedOrder;
        require(rig.sink->queue.empty() && rig.sink->releases == 1 &&
                std::equal(ring.begin(), ring.begin() + 2,
                    played.begin() + playedAtHold, played.end()));
        rig.device->reset();
    });
    requireKeptRingFaultLog(log, "Audio cushion: kept sound mixed (played 2), 4 periods\n",
        "mixed kept ring: one end line with the played count and total");
}

void abandoningAnEmptyAdoptedTailClosesItsLogEpisode()
{
    Rig rig;
    (void)holdTheRingAfterTheStoppedCushionDrains(rig);
    const auto kept = captureCushionLog([&] { releaseHeldRing(rig); });
    rig.setUp();
    rig.start();
    const auto beforeAbandon = captureCushionLog([&] {
        rig.sink->failOutput();
        (void)rig.serve();
        rig.command(protocol::Request::pcmStop);
        rig.command(protocol::Request::pcmRelease);
        (void)rig.serve();
    });
    require(rig.sink->queue.empty() && rig.sink->held &&
            beforeAbandon.find("Audio cushion: kept sound ") == std::string::npos);
    const auto atAbandon = captureCushionLog([&] { rig.setUp(periodBytes / 2); });
    const auto afterAbandon = captureCushionLog([&] { rig.device->reset(); });
    requireKeptRingFaultLog(kept + beforeAbandon + atAbandon,
        "Audio cushion: kept sound discarded, 4 periods\n",
        "abandon empty adopted tail: one discarded end line");
    require(afterAbandon.find("Audio cushion: kept sound ") == std::string::npos);
}

void aFlushEndsTheSoundAStreamThatEndedWasKeeping()
{
    // A seek, a skip, a track change and a session that ends all reach the
    // device as the hub's flush.
    {
        Rig rig;
        startMedia(rig);
        (void)rig.serve();
        require(build(rig, threeSeconds, 2.0) < 100000);
        rig.background->setPlaybackHeld(true);
        (void)rig.serve();
        theGuestEndsItsStream(rig);
        rig.background->flushCushion();
        (void)rig.serve();
        require(rig.sink->flushes == 1 && rig.sink->releases == 1,
            "the held sound is dropped and the sink released at once");
        rig.background->setPlaybackHeld(false);
        (void)rig.advance(period);
        require(rig.sink->queue.empty());
        // The guest's next stream is a plain new one.
        theGuestSetsItsStreamUpAgain(rig);
        require(rig.sink->configures == 2 && rig.sink->starts == 2,
            "set up again from scratch");
        for (int index = 0; index < 20; ++index)
            rig.tick(true, 1.0);
        require(rig.sink->consumed >= 10, "and it plays");
    }
    // The flush arrives between the new setup and the start.
    {
        Rig rig;
        startMedia(rig);
        (void)rig.serve();
        require(build(rig, threeSeconds, 2.0) < 100000);
        rig.background->setPlaybackHeld(true);
        (void)rig.serve();
        theGuestEndsItsStream(rig);
        rig.setUp();
        rig.background->flushCushion();
        (void)rig.serve();
        require(!rig.give(), "nothing is taken before the stream starts");
        rig.start();
        for (std::uint32_t index = 0; index < ringPeriods; ++index)
            require(rig.give());
        require(rig.sink->flushes == 1 && rig.sink->queue.size() <= ringPeriods);
        rig.background->setPlaybackHeld(false);
        for (int index = 0; index < 20; ++index)
            rig.tick(true, 1.0);
        require(rig.sink->consumed >= 10, "the new stream plays");
    }
    // The flush arrives once the new stream runs.
    {
        Rig rig;
        startMedia(rig);
        (void)rig.serve();
        require(build(rig, threeSeconds, 2.0) < 100000);
        rig.background->setPlaybackHeld(true);
        (void)rig.serve();
        theGuestEndsItsStream(rig);
        theGuestSetsItsStreamUpAgain(rig);
        rig.background->flushCushion();
        rig.background->setPlaybackHeld(false);
        (void)rig.advance(period);
        require(rig.sink->flushes == 1 && rig.sink->configures == 1,
            "dropped from the running stream");
        for (int index = 0; index < 20; ++index)
            rig.tick(true, 1.0);
        require(rig.sink->consumed >= 10 && rig.outstanding() <= ringPeriods);
    }
}

void aNewSetupOfAnotherFormatDropsTheHeldSound()
{
    Rig rig;
    startMedia(rig);
    (void)rig.serve();
    require(build(rig, threeSeconds, 2.0) < 100000);
    rig.background->setPlaybackHeld(true);
    (void)rig.serve();
    theGuestEndsItsStream(rig);
    // The guest's next stream has half the period.
    rig.setUp(periodBytes / 2);
    require(rig.sink->flushes == 1 && rig.sink->releases == 1 &&
            rig.sink->configures == 2,
        "the held sound ends and the sink is set up for the new format");
    require(rig.sink->queue.empty());
}

void aPauseNobodyAnswersDoesNotHoldTheSoundForEver()
{
    Rig rig;
    startMedia(rig);
    (void)rig.serve();
    require(build(rig, threeSeconds, 2.0) < 100000);
    rig.background->setPlaybackHeld(true);
    (void)rig.serve();
    theGuestEndsItsStream(rig);
    const auto bound = uml::audio::MediaCushion::heldReleaseBound;
    // Just inside the bound the sound is still there.
    (void)rig.advance(std::chrono::duration_cast<std::chrono::nanoseconds>(
                          bound - std::chrono::seconds(30)));
    require(rig.sink->flushes == 0 && rig.sink->releases == 0 &&
        rig.sink->queue.size() >= threeSeconds);
    const std::string expiry = "Audio cushion: kept sound dropped (10 minutes), " +
        std::to_string(rig.sink->queue.size()) + " periods\n";
    const auto log = captureCushionLog(
        [&] { (void)rig.advance(std::chrono::seconds(60)); });
    require(log.find(expiry) != std::string::npos,
        "the timed keep reports why its sound was dropped");
    require(rig.sink->flushes == 1 && rig.sink->releases == 1,
        "past it the sound goes and the sink is released");
    require(rig.sink->queue.empty());
}

/* The ordinary flow: media plays behind the screen, the person pauses from
 * the lock screen, the guest is quiesced about ten seconds on (the host's
 * hold; its stream still runs), a long time passes, and the person presses
 * Play: the guest wakes and the hub's level falls, in either order, with the
 * device syncing in between or not. The hold stands until the Play: the held
 * periods all play and nothing is flushed. */
void aLongPauseWithTheGuestQuiescedLosesNothingAtThePlay()
{
    for (const auto pause : {std::chrono::minutes(15), std::chrono::minutes(120)}) {
        for (const bool syncsInBetween : {false, true}) {
            for (const bool wakeFirst : {false, true}) {
                Rig rig;
                startMedia(rig);
                (void)rig.serve();
                require(build(rig, threeSeconds, 2.0) < 100000);
                rig.background->setPlaybackHeld(true);
                (void)rig.serve();
                const std::vector<std::uint64_t> held(
                    rig.sink->queue.begin(), rig.sink->queue.end());
                const auto playedAtHold = rig.sink->playedOrder.size();
                require(held.size() >= threeSeconds, "a cushion is held");
                (void)rig.advance(std::chrono::seconds(10));
                require(rig.background->beginHold(), "the guest is quiesced");
                (void)rig.serve();
                if (syncsInBetween) {
                    for (int minute = 0; minute < pause.count(); ++minute)
                        (void)rig.advance(std::chrono::minutes(1));
                } else {
                    rig.clock->time += pause;
                    rig.sync();
                }
                require(rig.sink->flushes == 0 && rig.sink->held,
                    "the hold stands through the pause");
                if (wakeFirst) {
                    rig.background->endHold();
                    (void)rig.serve();
                    rig.background->setPlaybackHeld(false);
                    (void)rig.serve();
                } else {
                    rig.background->setPlaybackHeld(false);
                    rig.background->endHold();
                    (void)rig.serve();
                }
                for (int index = 0; index < 4 * 80; ++index)
                    rig.tick(true);
                require(rig.sink->flushes == 0, "a long pause flushes nothing");
                const auto& played = rig.sink->playedOrder;
                require(played.size() >= playedAtHold + held.size(),
                    "the held periods play");
                for (std::size_t index = 0; index < held.size(); ++index)
                    require(played[playedAtHold + index] == held[index],
                        "the held periods play in order");
            }
        }
    }
}

void thePlayWithNoNewStreamPlaysTheHeldSoundOutAndReleasesTheSink()
{
    Rig rig;
    startMedia(rig);
    (void)rig.serve();
    require(build(rig, threeSeconds, 2.0) < 100000);
    rig.background->setPlaybackHeld(true);
    (void)rig.serve();
    theGuestEndsItsStream(rig);
    const auto held = rig.sink->queue.size();
    rig.background->setPlaybackHeld(false);
    (void)rig.serve();
    for (int index = 0; index < 120 && rig.sink->releases == 0; ++index)
        (void)rig.advance(period);
    require(rig.sink->releases == 1 && rig.sink->flushes == 0,
        "released once it has played out");
    require(rig.sink->consumed >= held - 1, "all of it was played");
    // A stream that begins afterwards is a plain new one.
    theGuestSetsItsStreamUpAgain(rig);
    require(rig.sink->configures == 2 && rig.sink->starts == 2);
}

void aStreamThatSetsUpWhileTheHeldSoundPlaysOutContinuesBehindIt()
{
    Rig rig;
    startMedia(rig);
    (void)rig.serve();
    require(build(rig, threeSeconds, 2.0) < 100000);
    rig.background->setPlaybackHeld(true);
    (void)rig.serve();
    theGuestEndsItsStream(rig);
    const std::vector<std::uint64_t> held(
        rig.sink->queue.begin(), rig.sink->queue.end());
    const auto playedAtHold = rig.sink->playedOrder.size();
    // The host resumes at the Play; the guest's stream follows a second later.
    rig.background->setPlaybackHeld(false);
    (void)rig.serve();
    for (int index = 0; index < 24; ++index)
        (void)rig.advance(period);
    require(rig.sink->consumed > 10 && rig.sink->releases == 0);
    theGuestSetsItsStreamUpAgain(rig);
    require(rig.sink->flushes == 0 && rig.sink->configures == 1,
        "the sound that was left plays on, and nothing is cut");
    for (int index = 0; index < 4 * 80; ++index)
        rig.tick(true, 1.0);
    const auto& played = rig.sink->playedOrder;
    for (std::size_t index = 0; index < held.size(); ++index)
        require(played[playedAtHold + index] == held[index],
            "the held sound plays in order");
    require(played.size() > playedAtHold + held.size() + 10,
        "and the new stream's follows");
}

void aHeldSoundSurvivesTheReturnToTheFrontAndDrainsAfterThePlay()
{
    Rig rig;
    startMedia(rig);
    (void)rig.serve();
    require(build(rig, threeSeconds, 2.0) < 100000);
    rig.background->setPlaybackHeld(true);
    (void)rig.serve();
    theGuestEndsItsStream(rig);
    const std::vector<std::uint64_t> held(
        rig.sink->queue.begin(), rig.sink->queue.end());
    const auto playedAtHold = rig.sink->playedOrder.size();
    // The person opens the application: the cushion is no more, the pause
    // is.
    rig.background->setMode(BackgroundMode::front);
    (void)rig.serve();
    (void)rig.advance(std::chrono::seconds(20));
    require(rig.sink->queue.size() == held.size() && rig.sink->flushes == 0,
        "the sound waits for the Play in front too");
    rig.background->setPlaybackHeld(false);
    (void)rig.serve();
    (void)rig.advance(period * 4);
    theGuestSetsItsStreamUpAgain(rig);
    for (int index = 0; index < 4 * 120; ++index)
        rig.tick(true, 1.0);
    const auto& played = rig.sink->playedOrder;
    for (std::size_t index = 0; index < held.size(); ++index)
        require(played[playedAtHold + index] == held[index],
            "the held sound plays in order");
    require(rig.sink->flushes == 0 && rig.sink->configures == 1);
    require(rig.outstanding() <= ringPeriods, "the guest's ring is not stranded");
    // The cushion that the front does not build is gone once the held sound
    // has played; the guest runs on at real time.
    require(rig.ahead() == 0, "nothing is left ahead in front");
}

void theNullOutputKeepsTheHeldSoundAcrossTheGuestsStreamToo()
{
    Rig rig(true);
    rig.media();
    rig.setUp();
    for (std::uint32_t index = 0; index < ringPeriods; ++index)
        require(rig.give());
    rig.start();
    (void)rig.serve();
    for (int index = 0; index < 400; ++index) {
        rig.advance(period);
        for (int again = 0; again < 2; ++again)
            (void)rig.give();
        (void)rig.serve();
    }
    require(!rig.all.empty() && rig.all.back().latencyFrames >= 60 * periodFrames);
    const auto full = rig.all.back().latencyFrames;
    rig.background->setPlaybackHeld(true);
    (void)rig.serve();
    theGuestEndsItsStream(rig);
    const auto before = rig.all.size();
    for (int index = 0; index < 2400; ++index)
        (void)rig.advance(period);
    require(rig.all.size() == before, "the held sound keeps its place");
    rig.background->setPlaybackHeld(false);
    (void)rig.serve();
    (void)rig.advance(period * 3);
    theGuestSetsItsStreamUpAgain(rig);
    for (int index = 0; index < 30; ++index) {
        (void)rig.advance(period);
        (void)rig.give();
        (void)rig.serve();
    }
    require(rig.all.size() > before, "the new stream's periods complete");
    // The delay the guest is told includes what was held: at the first
    // completions it is nearly all of it.
    require(rig.all[before].latencyFrames + 2 * periodFrames >= full,
        "the delay includes the held sound");
    // Once it has played, the guest's delay is its own again.
    for (int index = 0; index < 400; ++index) {
        (void)rig.advance(period);
        for (int again = 0; again < 2; ++again)
            (void)rig.give();
        (void)rig.serve();
    }
    require(rig.all.back().latencyFrames >= 60 * periodFrames,
        "and the cushion builds again behind it");
}

/* The stream the guest ended while the host held its media, with a full
 * cushion: the state every row of a held release starts from. */
void aHeldReleaseOf(Rig& rig)
{
    startMedia(rig);
    (void)rig.serve();
    require(build(rig, threeSeconds, 2.0) < 100000);
    rig.background->setPlaybackHeld(true);
    (void)rig.serve();
    theGuestEndsItsStream(rig);
}

void aStreamThatIsInFrontIsExactlyAStreamWithNoDepth()
{
    // The media is not held or flushed, and its stop and release leave
    // nothing behind, in front: the person's pause and seek there are the
    // guest's own. The default depth makes no difference.
    for (const std::uint32_t depth : {0U, 3000U}) {
        {
            Rig rig;
            rig.background->setCushion(depth);
            rig.setUp();
            rig.start();
            for (std::uint32_t index = 0; index < ringPeriods; ++index)
                require(rig.give());
            (void)rig.serve();
            rig.background->setPlaybackHeld(true);
            (void)rig.serve();
            rig.background->flushCushion();
            (void)rig.serve();
            require(!rig.sink->held && rig.sink->flushes == 0 &&
                    rig.sink->queue.size() == ringPeriods,
                "in front a hold and a flush touch nothing");
            (void)rig.advance(period * 2);
            require(rig.sink->consumed >= 1, "and the stream plays on");
        }
        {
            Rig rig;
            rig.background->setCushion(depth);
            rig.setUp();
            rig.start();
            for (std::uint32_t index = 0; index < ringPeriods; ++index)
                require(rig.give());
            (void)rig.serve();
            rig.command(protocol::Request::pcmStop);
            rig.command(protocol::Request::pcmRelease);
            const auto done = rig.serve();
            require(done.size() == ringPeriods, "every period is returned");
            for (const auto& completion : done)
                require(completion.latencyFrames == 0,
                    "with no delay, as there is no sound");
            require(rig.sink->releases == 1 && rig.sink->queue.empty(),
                "and the sink is released at once");
            (void)rig.advance(std::chrono::minutes(11));
            require(rig.sink->releases == 1 && rig.outstanding() == 0);
        }
    }
    // A cushion that was built behind the screen is the output's still in
    // front: a seek drops it there.
    Rig rig;
    startMedia(rig);
    (void)rig.serve();
    require(build(rig, threeSeconds, 2.0) < 100000);
    rig.background->setMode(BackgroundMode::front);
    (void)rig.serve();
    rig.background->flushCushion();
    (void)rig.serve();
    require(rig.sink->flushes == 1, "the cushion that was built is flushed");
}

void aCushionThatBeginsMidStreamTakesTheGuestsPeriodsInOrder()
{
    // The stream runs in front and the application then goes behind the
    // screen: the guest has four periods outstanding when the cushion begins.
    Rig rig;
    rig.setUp();
    rig.start();
    for (std::uint32_t index = 0; index < ringPeriods; ++index)
        require(rig.give());
    (void)rig.serve();
    rig.media();
    for (int index = 0; index < 3; ++index) {
        (void)rig.advance(period);
        require(rig.give());
        (void)rig.serve();
    }
    // The first the cushion completes early is the oldest the guest owes.
    for (std::size_t index = 0; index < rig.all.size(); ++index)
        require(rig.all[index].id == rig.given[index],
            "the guest's periods complete in the order it gave them");
    rig.background->setPlaybackHeld(true);
    (void)rig.serve();
    rig.command(protocol::Request::pcmStop);
    rig.command(protocol::Request::pcmRelease);
    (void)rig.serve();
    (void)rig.advance(std::chrono::seconds(30));
    require(rig.outstanding() == 0, "no period is left owed at the release");
}

void aStreamThatContinuesBehindTheHeldSoundPlaysNothingBeforeItsStart()
{
    Rig rig;
    aHeldReleaseOf(rig);
    const auto playedAtHold = rig.sink->playedOrder.size();
    rig.setUp();
    require(!rig.give(), "its periods wait for the start");
    // The Play: the held sound plays; nothing of the new stream does.
    rig.background->setPlaybackHeld(false);
    (void)rig.serve();
    for (int index = 0; index < 4 * 12; ++index) {
        (void)rig.advance(period);
        require(!rig.give(), "still waiting for the start");
    }
    require(rig.sink->playedOrder.size() > playedAtHold,
        "the held sound plays meanwhile");
    require(rig.outstanding() == 0 && rig.sink->starts == 1);
    rig.start();
    for (std::uint32_t index = 0; index < ringPeriods; ++index)
        require(rig.give(), "and are taken once it has started");
}

void theBoundOfTheHeldSoundEndsOnceAndASecondReleaseGivesTheSinkUp()
{
    // Past the bound with the stream prepared again and no start: the sound
    // goes once, and a release then returns the sink.
    {
        Rig rig;
        aHeldReleaseOf(rig);
        rig.setUp();
        (void)rig.advance(uml::audio::MediaCushion::heldReleaseBound + std::chrono::seconds(1));
        const auto flushes = rig.sink->flushes;
        require(flushes == 1, "the sound goes at the bound");
        for (int index = 0; index < 8; ++index)
            (void)rig.advance(std::chrono::microseconds(250));
        require(rig.sink->flushes == 1 && rig.outstanding() == 0,
            "once: the bound is not met again");
        rig.command(protocol::Request::pcmRelease);
        (void)rig.serve();
        require(rig.sink->releases == 1, "the released stream gives the sink up");
    }
    // A second release before the start, the hold standing: the sound waits
    // for the Play and the sink is released when it has played.
    {
        Rig rig;
        aHeldReleaseOf(rig);
        rig.setUp();
        rig.command(protocol::Request::pcmRelease);
        (void)rig.serve();
        require(rig.sink->releases == 0 && rig.sink->flushes == 0,
            "the sound is still the pause's");
        rig.background->setPlaybackHeld(false);
        (void)rig.serve();
        (void)rig.advance(period * 90);
        require(rig.sink->releases == 1 && rig.sink->queue.empty(),
            "the sink is released once the held sound has played");
    }
}

void aStartAloneDoesNotCancelTheBoundOfTheHeldSound()
{
    Rig rig;
    aHeldReleaseOf(rig);
    const std::vector<std::uint64_t> held(
        rig.sink->queue.begin(), rig.sink->queue.end());
    const auto playedAtHold = rig.sink->playedOrder.size();
    theGuestSetsItsStreamUpAgain(rig);
    (void)rig.advance(uml::audio::MediaCushion::heldReleaseBound + std::chrono::seconds(1));
    require(rig.sink->flushes == 1,
        "the sound a pause kept goes at the bound, the new stream running");
    rig.background->setPlaybackHeld(false);
    (void)rig.serve();
    (void)rig.advance(period * 8);
    const auto& played = rig.sink->playedOrder;
    for (std::size_t index = playedAtHold; index < played.size(); ++index)
        require(std::find(held.begin(), held.end(), played[index]) == held.end(),
            "none of the old sound plays on a later Play");
}

void thePeriodsOnTheRingWaitForTheStartAndTheStartWakesTheTransport()
{
    Rig rig;
    aHeldReleaseOf(rig);
    const auto givenBefore = rig.given.size();
    rig.transportRetries = true;
    rig.setUp();
    for (std::uint32_t index = 0; index < ringPeriods; ++index)
        require(!rig.give(), "its periods stay on the guest's ring");
    require(rig.ring.size() == ringPeriods);
    // The Play: the held sound plays out, and the periods still wait.
    rig.background->setPlaybackHeld(false);
    (void)rig.serve();
    (void)rig.advance(period * 90);
    require(rig.ring.size() == ringPeriods && rig.outstanding() == 0,
        "the transport has no reason to ask again before the start");
    // The start wakes the transport; no kick of the guest's is needed.
    const auto before = rig.clock->notifyCount;
    rig.start();
    require(rig.clock->notifyCount != before, "the start wakes the transport");
    (void)rig.serve();
    require(rig.ring.empty(), "and what lay on the ring is offered again");
    require(rig.given.size() == givenBefore + ringPeriods, "and taken");
}

void thePeriodsOnTheRingOfAnAbandonedStreamAreReturnedAtTheRelease()
{
    Rig rig;
    aHeldReleaseOf(rig);
    const auto finishedBefore = rig.finished.size();
    const auto completedBefore = rig.all.size();
    rig.transportRetries = true;
    rig.setUp();
    for (std::uint32_t index = 0; index < ringPeriods; ++index)
        require(!rig.give());
    require(rig.ring.size() == ringPeriods);
    const auto before = rig.clock->notifyCount;
    rig.command(protocol::Request::pcmRelease);
    require(rig.clock->notifyCount != before, "the release wakes the transport");
    const auto completed = rig.serve();
    // The periods are returned as the released stream's are: played, at no
    // delay (serve requires the status to be ok).
    require(rig.ring.empty() &&
            rig.finished.size() == finishedBefore + ringPeriods,
        "every period the guest offered is returned");
    for (auto entry = rig.all.begin() +
             static_cast<std::ptrdiff_t>(completedBefore);
         entry != rig.all.end(); ++entry) {
        require(entry->latencyFrames == 0, "at no delay");
    }
    (void)completed;
    // The sound the pause kept is still the pause's.
    require(rig.sink->releases == 0 && rig.sink->flushes == 0);
}

void aFlushReachesTheSoundAReleasedStreamPlaysOut()
{
    // An ordinary stop and release, the sink playing the cushion out.
    {
        Rig rig;
        startMedia(rig);
        (void)rig.serve();
        require(build(rig, threeSeconds, 2.0) < 100000);
        theGuestEndsItsStream(rig);
        const auto queued = rig.sink->queue.size();
        require(queued >= threeSeconds && rig.sink->releases == 0);
        rig.background->flushCushion();
        (void)rig.serve();
        const auto played = rig.sink->playedOrder.size();
        (void)rig.advance(std::chrono::seconds(4));
        require(rig.sink->flushes == 1 && rig.sink->queue.empty() &&
                rig.sink->playedOrder.size() == played,
            "the old sound is dropped, none of it plays");
        require(rig.sink->releases == 1, "and the sink is released");
    }
    // A flush and the end of the hold together: the sound is dropped before
    // the player is let go.
    {
        Rig rig;
        aHeldReleaseOf(rig);
        const auto played = rig.sink->playedOrder.size();
        rig.background->flushCushion();
        rig.background->setPlaybackHeld(false);
        (void)rig.serve();
        (void)rig.advance(period * 4);
        require(rig.sink->playedOrder.size() == played,
            "nothing of the old sound is heard");
        const auto& trace = rig.sink->trace;
        require(trace.find("fr") != std::string::npos,
            "the flush comes before the resume");
    }
}

void aLateWorkerReportsTheSoundThatIsReallyAhead()
{
    Rig rig;
    startMedia(rig);
    (void)rig.serve();
    require(build(rig, threeSeconds, 2.0) < 100000);
    for (int index = 0; index < 8; ++index)
        rig.tick(true);
    const auto before = rig.all.size();
    // The worker did not run for 40 periods; the player did.
    rig.clock->time += period * 40;
    rig.sync();
    const auto played = rig.sink->playedOrder.size();
    const auto done = rig.serve();
    require(done.size() >= 3);
    for (std::size_t index = 0; index < 3; ++index) {
        const auto reported =
            (done[index].latencyFrames - outputLatencyFrames) / periodFrames;
        const auto really = static_cast<long>(before + index + 1) -
            static_cast<long>(played);
        require(static_cast<long>(reported) == really,
            "the reply says exactly what is ahead after the backlog");
    }
}

void theNullOutputAndThePlayerAgreeAtAnAdoption()
{
    std::uint32_t delays[2] {};
    for (int model = 0; model < 2; ++model) {
        Rig rig(model == 1);
        startMedia(rig);
        (void)rig.serve();
        for (int index = 0; index < 200; ++index)
            rig.tick(true);
        rig.background->setPlaybackHeld(true);
        (void)rig.serve();
        theGuestEndsItsStream(rig);
        (void)rig.advance(std::chrono::seconds(90));
        rig.background->setPlaybackHeld(false);
        (void)rig.serve();
        (void)rig.advance(period * 8);
        const auto before = rig.all.size();
        theGuestSetsItsStreamUpAgain(rig);
        require(rig.all.size() > before);
        const auto hardware = model == 1 ? 0U : outputLatencyFrames;
        delays[model] = (rig.all[before].latencyFrames - hardware) / periodFrames;
    }
    require(delays[0] == delays[1],
        "the null output keeps the guest's ring like the player does");
}

/* What the host hears of the guest's sound: the events, and when each came
 * relative to the start of the digital silence the guest gave. */
struct Heard final {
    ActivityEvent event {};
    std::int64_t milliseconds {};
};

std::vector<Heard> activityWith(std::uint32_t depth)
{
    Rig rig;
    std::vector<Heard> heard;
    std::optional<uml::audio::ClockTime> silenceFrom;
    rig.background->setObserver([&](ActivityEvent event, int) {
        heard.push_back({event,
            silenceFrom ? std::chrono::duration_cast<std::chrono::milliseconds>(
                              rig.clock->time - *silenceFrom).count()
                        : -1});
    });
    rig.media(depth);
    rig.setUp();
    for (std::uint32_t index = 0; index < ringPeriods; ++index)
        require(rig.give());
    rig.start();
    (void)rig.serve();
    // Music, with the cushion built meanwhile when there is one.
    for (int index = 0; index < 160; ++index)
        rig.tick(true, 2.0);
    // The guest goes quiet and gives digital silence for 70 s.
    silenceFrom = rig.clock->time;
    rig.value = 0;
    for (int index = 0; index < 70 * 1000 / 42 ; ++index)
        rig.tick(true, 1.0);
    // The music comes back.
    rig.value = 0x40;
    for (int index = 0; index < 6; ++index)
        rig.tick(true, 1.0);
    rig.command(protocol::Request::pcmStop);
    rig.command(protocol::Request::pcmRelease);
    (void)rig.serve();
    return heard;
}

void theActivityTheBackgroundHearsIsTheGuestsOwn()
{
    const auto without = activityWith(0);
    const auto with = activityWith(3000);
    std::printf("activity: %zu events without a cushion, %zu with one\n",
        without.size(), with.size());
    require(without.size() == with.size(), "the same events");
    for (std::size_t index = 0; index < with.size(); ++index) {
        require(with[index].event == without[index].event,
            "in the same order");
    }
    const ActivityEvent expected[] = {ActivityEvent::started,
        ActivityEvent::silent, ActivityEvent::sound, ActivityEvent::stopped,
        ActivityEvent::released};
    require(with.size() == std::size(expected));
    for (std::size_t index = 0; index < with.size(); ++index)
        require(with[index].event == expected[index], "started, silent, sound, stopped, released");
    // A minute of silence the guest gave is said once, a minute after it
    // began; the cushion's sound ahead was the music's, not the silence's.
    const auto silent = with[1].milliseconds;
    const auto plain = without[1].milliseconds;
    std::printf("silent after %lld ms (%lld ms without a cushion)\n",
        static_cast<long long>(silent), static_cast<long long>(plain));
    require(silent >= 59'000 && silent <= 61'500,
        "a minute of silence after the silence began");
    require(std::abs(silent - plain) <= 1000, "as without a cushion");
    // The sound that returns is heard at once.
    require(with[2].milliseconds >= 69'000);
}

} // namespace

int main()
{
    aStreamWithNoDepthIsExactlyToday();
    aCushionThatIsNotAllowedInFrontChangesNothing();
    theCushionBuildsAndEveryCompletionReportsTheSoundAhead();
    theHoldBackKeepsTheGuestsRingFromEverRunningEmpty();
    aStallShorterThanTheCushionLosesNoSoundAndRestartsNothing();
    aStallLongerThanTheCushionKeepsTheRingUntilTheBound();
    aLateWorkerLosesNoCushionSoundAndOnlySlowsTheRefill();
    aCushionBuildsAtTheRateTheGuestRefillsAbovePlayback();
    theLastPeriodTheOutputConsumesIsHeldBackUntilTheNextArrival();
    aHeldBackPeriodIsLetGoAfterItsBoundAndAtAStop();
    aFullCushionGivesOnePeriodBackForEveryOneThePlayerConsumes();
    theCushionDrainsQuietlyInFront();
    thePersonsPauseHoldsThePlayerAndKeepsTheCushion();
    aFlushDropsTheCushionAndEveryPeriodCompletesOnce();
    aStopPlaysTheCushionOutAndTheSinkStopsWhenItHas();
    aSinkThatGaveUpDuringTheGuestsStopIsStoppedAndStartedAgain();
    aReleasePlaysOutAndANewSetupEndsIt();
    aResetDropsTheCushion();
    theStreamsOwnPeriodDecidesWhetherItIsMedia();
    theNullOutputModelsTheCushionToo();
    theNullOutputHoldsTheCushionWhileTheMediaIsHeld();
    aStreamTheGuestEndsWhileTheMediaIsHeldKeepsItsSoundForThePlay();
    aLateFrontHoldStillDropsTheTailAtAMatchingRestart();
    aLateBackgroundHoldDoesNotExpireTheReleasedTail();
    aLateBackgroundHoldStillDropsTheTailAtADifferentGeometry();
    aLateBackgroundHoldKeepsTheTailForAMatchingRestart();
    aFaultBeforeAnAdoptedStartRestartsTheSink();
    aHoldPublishedDuringTheReturnToFrontDoesNotAdoptTheTail();
    aFlushPublishedDuringTheReturnToFrontKeepsTheGuestRing();
    aHeldRingPlaysOutAfterTenMinutesWithoutSetup();
    aHoldAfterTheStoppedCushionDrainsKeepsTheRingAtRelease();
    theDeviceReportsTheKeptRingOnce();
    theDeviceReportsHowKeptSoundEnds();
    theDeviceReportsWhenAFaultDiscardsTheWholeKeptRing();
    theDeviceReportsPlayedAndDiscardedPeriodsOfAKeptRing();
    abandoningAnEmptyAdoptedTailClosesItsLogEpisode();
    aFlushEndsTheSoundAStreamThatEndedWasKeeping();
    aNewSetupOfAnotherFormatDropsTheHeldSound();
    aPauseNobodyAnswersDoesNotHoldTheSoundForEver();
    aLongPauseWithTheGuestQuiescedLosesNothingAtThePlay();
    thePlayWithNoNewStreamPlaysTheHeldSoundOutAndReleasesTheSink();
    aStreamThatSetsUpWhileTheHeldSoundPlaysOutContinuesBehindIt();
    aHeldSoundSurvivesTheReturnToTheFrontAndDrainsAfterThePlay();
    theNullOutputKeepsTheHeldSoundAcrossTheGuestsStreamToo();
    aStreamThatIsInFrontIsExactlyAStreamWithNoDepth();
    aCushionThatBeginsMidStreamTakesTheGuestsPeriodsInOrder();
    aStreamThatContinuesBehindTheHeldSoundPlaysNothingBeforeItsStart();
    theBoundOfTheHeldSoundEndsOnceAndASecondReleaseGivesTheSinkUp();
    aStartAloneDoesNotCancelTheBoundOfTheHeldSound();
    thePeriodsOnTheRingWaitForTheStartAndTheStartWakesTheTransport();
    thePeriodsOnTheRingOfAnAbandonedStreamAreReturnedAtTheRelease();
    aFlushReachesTheSoundAReleasedStreamPlaysOut();
    aLateWorkerReportsTheSoundThatIsReallyAhead();
    theNullOutputAndThePlayerAgreeAtAnAdoption();
    theActivityTheBackgroundHearsIsTheGuestsOwn();
    return EXIT_SUCCESS;
}
