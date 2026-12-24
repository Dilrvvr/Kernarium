// SPDX-License-Identifier: GPL-2.0-or-later

#include "audio_background.hpp"
#include "capture_source.hpp"
#include "period_clock.hpp"
#include "protocol.hpp"
#include "require.hpp"
#include "test_clock.hpp"
#include "virtio_sound_device.hpp"
#include "wire_bytes.hpp"

#include <poll.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace {

namespace protocol = uml::audio::protocol;

using uml::testing::bytes;
using uml::testing::load;
using uml::testing::require;

using uml::audio_testing::TestClock;

using namespace std::chrono_literals;

class TestSink final : public uml::audio::PlaybackSink {
public:
    bool configure(const uml::audio::PlaybackParameters& parameters) override
    {
        ++configureCount;
        configured = parameters;
        if (onConfigure)
            onConfigure();
        return configureResult;
    }

    bool prepare() override
    {
        ++prepareCount;
        return prepareResult;
    }

    bool start() override
    {
        ++startCount;
        return startResult;
    }

    void stop() noexcept override { ++stopCount; }
    void release() noexcept override { ++releaseCount; }
    void reset() noexcept override { ++resetCount; }

    uml::audio::PlaybackEnqueueResult enqueue(
        std::uint64_t requestId,
        std::span<const std::uint8_t> pcm) override
    {
        if (enqueueResult != uml::audio::PlaybackEnqueueResult::accepted)
            return enqueueResult;
        enqueuedRequest = requestId;
        enqueued.assign(pcm.begin(), pcm.end());
        return uml::audio::PlaybackEnqueueResult::accepted;
    }

    void handleEvents() override { ++drainCount; }

    bool quietUnderHold(std::uint64_t) noexcept override { return quiet; }

    bool takeCompletion(uml::audio::PlaybackCompletion& completion) override
    {
        if (completions.empty())
            return false;
        completion = completions.front();
        completions.pop_front();
        return true;
    }

    uml::audio::PlaybackParameters configured {};
    std::vector<std::uint8_t> enqueued;
    std::deque<uml::audio::PlaybackCompletion> completions;
    std::uint64_t enqueuedRequest {};
    unsigned configureCount {};
    unsigned prepareCount {};
    unsigned startCount {};
    unsigned stopCount {};
    unsigned releaseCount {};
    unsigned resetCount {};
    unsigned drainCount {};
    // Times the device dropped the output this test double stood in for.
    unsigned dropped {};
    bool quiet {true};
    bool configureResult {true};
    // What the set-up takes, as the test's clock sees it.
    std::function<void()> onConfigure;
    bool prepareResult {true};
    bool startResult {true};
    uml::audio::PlaybackEnqueueResult enqueueResult {
        uml::audio::PlaybackEnqueueResult::accepted};
};

/* A capture source that holds whatever the test gives it. */
class TestCapture final : public uml::audio::CaptureSource {
public:
    void configure(const uml::audio::CaptureParameters& chosen) noexcept override
    {
        ++configureCount;
        configured = chosen;
    }
    void prepare() noexcept override { ++prepareCount; }
    void start() noexcept override { ++startCount; }
    void stop() noexcept override { ++stopCount; }
    void release() noexcept override { ++releaseCount; }
    void reset() noexcept override { ++resetCount; }

    std::size_t read(std::span<std::uint8_t> pcm) noexcept override
    {
        ++readCount;
        const auto count = std::min(pcm.size(), supply.size());
        std::memcpy(pcm.data(), supply.data(), count);
        supply.erase(supply.begin(), supply.begin() + static_cast<long>(count));
        return count;
    }

    uml::audio::CaptureParameters configured {};
    std::vector<std::uint8_t> supply;
    unsigned configureCount {};
    unsigned prepareCount {};
    unsigned startCount {};
    unsigned stopCount {};
    unsigned releaseCount {};
    unsigned resetCount {};
    unsigned readCount {};
};

/* The output the device makes for the second playback stream: it forwards to
 * the fixture's one test double for it, which outlives the output the device
 * drops at a reset, so that a test follows the stream across them. */
class SecondOutput final : public uml::audio::PlaybackSink {
public:
    explicit SecondOutput(std::shared_ptr<TestSink> target)
        : target_(std::move(target))
    {
    }
    ~SecondOutput() override { ++target_->dropped; }

    bool configure(const uml::audio::PlaybackParameters& parameters) override
    {
        return target_->configure(parameters);
    }
    bool prepare() override { return target_->prepare(); }
    bool start() override { return target_->start(); }
    void stop() noexcept override { target_->stop(); }
    void release() noexcept override { target_->release(); }
    void reset() noexcept override { target_->reset(); }
    uml::audio::PlaybackEnqueueResult enqueue(
        std::uint64_t requestId, std::span<const std::uint8_t> pcm) override
    {
        return target_->enqueue(requestId, pcm);
    }
    void handleEvents() override { target_->handleEvents(); }
    bool quietUnderHold(std::uint64_t generation) noexcept override
    {
        return target_->quietUnderHold(generation);
    }
    bool takeCompletion(uml::audio::PlaybackCompletion& completion) override
    {
        return target_->takeCompletion(completion);
    }

private:
    std::shared_ptr<TestSink> target_;
};

struct Fixture final {
    explicit Fixture(
        std::shared_ptr<uml::audio::AudioBackground> background = {})
        : secondTarget(std::make_shared<TestSink>())
        , made(std::make_shared<unsigned>(0))
        , clock(std::make_shared<TestClock>())
    {
        auto owned = std::make_unique<TestSink>();
        sink = owned.get();
        second = secondTarget.get();
        auto source = std::make_unique<TestCapture>();
        capture = source.get();
        device = std::make_unique<uml::audio::VirtioSoundDevice>(
            std::move(owned),
            [target = secondTarget, count = made] {
                ++*count;
                return std::make_unique<SecondOutput>(target);
            },
            std::move(source), clock, std::move(background));
    }

    // The sink of the first playback stream, and the test double of the
    // second's, which the device makes an output for when the stream is first
    // set up (`made` counts them).
    TestSink* sink {};
    TestSink* second {};
    std::shared_ptr<TestSink> secondTarget;
    std::shared_ptr<unsigned> made;
    TestCapture* capture {};
    std::shared_ptr<TestClock> clock;
    std::unique_ptr<uml::audio::VirtioSoundDevice> device;
    // The clock's notifications the device has been served for.
    unsigned notified {};
};

uml::virtio::VhostUserQueueResult control(
    uml::audio::VirtioSoundDevice& device,
    std::span<const std::uint8_t> request,
    std::size_t capacity = 256)
{
    const auto result = device.processQueue(
        protocol::controlQueue, 1, request, capacity);
    require(result.action == uml::virtio::VhostUserQueueAction::complete);
    return result;
}

protocol::Status responseStatus(
    const uml::virtio::VhostUserQueueResult& result)
{
    return static_cast<protocol::Status>(
        load<protocol::Header>(result.response).code);
}

protocol::PcmSetParameters parameters()
{
    return {
        .header = {
            .header = {
                .code = static_cast<std::uint32_t>(
                    protocol::Request::pcmSetParameters),
            },
            .streamId = protocol::streamId,
        },
        .bufferBytes = 4096,
        .periodBytes = 1024,
        .features = 0,
        .channels = protocol::channelCount,
        .format = protocol::PcmFormat::signed16,
        .rate = protocol::PcmRate::rate48000,
        .padding = 0,
    };
}

protocol::PcmHeader pcmCommand(protocol::Request request)
{
    return {
        .header = {.code = static_cast<std::uint32_t>(request)},
        .streamId = protocol::streamId,
    };
}

void exposesOneStereoPlaybackStream()
{
    Fixture fixture;
    require(fixture.device->features() == 0);
    require(fixture.device->queueCount() == protocol::queueCount);
    const auto configuration = fixture.device->configuration();
    const auto config = load<protocol::Configuration>(configuration);
    require(config.jacks == 0);
    require(config.streams == 3);
    require(config.channelMaps == 2);
    require(config.controls == 0);

    const protocol::QueryInfo query {
        .header = {
            .code = static_cast<std::uint32_t>(protocol::Request::pcmInfo),
        },
        .startId = 0,
        .count = 1,
        .size = sizeof(protocol::PcmInfo),
    };
    const auto result = control(*fixture.device, bytes(query));
    require(responseStatus(result) == protocol::Status::ok);
    const auto info = load<protocol::PcmInfo>(
        result.response, sizeof(protocol::Header));
    require(info.direction == protocol::Direction::output);
    require(info.minimumChannels == 2 && info.maximumChannels == 2);
    require((info.formats &
             (1ULL << static_cast<unsigned>(protocol::PcmFormat::signed16))) !=
            0);
    require((info.rates &
             (1ULL << static_cast<unsigned>(protocol::PcmRate::rate48000))) !=
            0);
}

void exposesFrontLeftAndRightChannelMap()
{
    Fixture fixture;
    const protocol::QueryInfo query {
        .header = {
            .code = static_cast<std::uint32_t>(
                protocol::Request::channelMapInfo),
        },
        .startId = 0,
        .count = 1,
        .size = sizeof(protocol::ChannelMapInfo),
    };
    const auto result = control(*fixture.device, bytes(query));
    require(responseStatus(result) == protocol::Status::ok);
    const auto info = load<protocol::ChannelMapInfo>(
        result.response, sizeof(protocol::Header));
    require(info.direction == protocol::Direction::output);
    require(info.channels == 2);
    require(info.positions[0] == static_cast<std::uint8_t>(
        protocol::ChannelPosition::frontLeft));
    require(info.positions[1] == static_cast<std::uint8_t>(
        protocol::ChannelPosition::frontRight));
}

void rejectsMalformedAndOutOfOrderControlRequests()
{
    Fixture fixture;
    const std::array<std::uint8_t, 3> shortHeader {};
    require(responseStatus(control(*fixture.device, shortHeader)) ==
            protocol::Status::badMessage);

    require(responseStatus(control(
                *fixture.device,
                bytes(pcmCommand(protocol::Request::pcmStart)))) ==
            protocol::Status::ioError);

    const protocol::QueryInfo invalidQuery {
        .header = {
            .code = static_cast<std::uint32_t>(protocol::Request::pcmInfo),
        },
        .startId = 0,
        .count = 4,
        .size = sizeof(protocol::PcmInfo),
    };
    require(responseStatus(control(*fixture.device, bytes(invalidQuery))) ==
            protocol::Status::badMessage);
    auto pastTheEnd = invalidQuery;
    pastTheEnd.startId = 3;
    pastTheEnd.count = 1;
    require(responseStatus(control(*fixture.device, bytes(pastTheEnd))) ==
            protocol::Status::badMessage);
    auto empty = invalidQuery;
    empty.count = 0;
    require(responseStatus(control(*fixture.device, bytes(empty))) ==
            protocol::Status::badMessage);

    const auto event = fixture.device->processQueue(
        protocol::eventQueue, 2, {}, sizeof(protocol::Header));
    require(event.action == uml::virtio::VhostUserQueueAction::retry);
    const auto receive = fixture.device->processQueue(
        protocol::receiveQueue, 3, {}, 0);
    require(receive.action == uml::virtio::VhostUserQueueAction::complete);
    require(receive.response.empty());
    // A receive buffer for a stream that is not capturing is refused.
    const auto strayReceive = fixture.device->processQueue(
        protocol::receiveQueue, 4,
        bytes(protocol::PcmTransfer {.streamId = protocol::streamId}),
        sizeof(protocol::PcmStatus));
    require(strayReceive.action ==
            uml::virtio::VhostUserQueueAction::complete);
    require(responseStatus(strayReceive) == protocol::Status::badMessage);
}

void playbackDefersUntilTheAppleSinkConsumesAPeriod()
{
    Fixture fixture;
    const auto selected = parameters();
    require(responseStatus(control(*fixture.device, bytes(selected))) ==
            protocol::Status::ok);
    require(fixture.sink->configured.bufferBytes == selected.bufferBytes);
    require(fixture.sink->configured.sampleRate == protocol::sampleRate);
    require(responseStatus(control(
                *fixture.device,
                bytes(pcmCommand(protocol::Request::pcmPrepare)))) ==
            protocol::Status::ok);
    require(responseStatus(control(
                *fixture.device,
                bytes(pcmCommand(protocol::Request::pcmStart)))) ==
            protocol::Status::ok);

    const protocol::PcmTransfer transfer {.streamId = protocol::streamId};
    std::vector<std::uint8_t> pcm(selected.periodBytes, 0x5a);
    auto request = bytes(transfer);
    request.insert(request.end(), pcm.begin(), pcm.end());
    const auto queued = fixture.device->processQueue(
        protocol::transmitQueue, 42, request, sizeof(protocol::PcmStatus));
    require(queued.action == uml::virtio::VhostUserQueueAction::defer);
    require(fixture.sink->enqueuedRequest == 42);
    require(fixture.sink->enqueued == pcm);

    fixture.sink->completions.push_back({
        .requestId = 42,
        .latencyBytes = selected.periodBytes,
    });
    uml::virtio::VhostUserQueueCompletion completion;
    require(fixture.device->takeQueueCompletion(completion));
    require(completion.requestId == 42);
    const auto status = load<protocol::PcmStatus>(completion.response);
    require(status.status == protocol::Status::ok);
    require(status.latencyBytes == selected.periodBytes);
    require(!fixture.device->takeQueueCompletion(completion));

    require(responseStatus(control(
                *fixture.device,
                bytes(pcmCommand(protocol::Request::pcmStop)))) ==
            protocol::Status::ok);
    require(responseStatus(control(
                *fixture.device,
                bytes(pcmCommand(protocol::Request::pcmRelease)))) ==
            protocol::Status::ok);
    require(fixture.sink->stopCount == 1);
    require(fixture.sink->releaseCount == 1);
}

void acceptsTheVirtioPcmLifecycleTransitions()
{
    Fixture fixture;
    auto selected = parameters();
    require(responseStatus(control(*fixture.device, bytes(selected))) ==
            protocol::Status::ok);
    require(responseStatus(control(*fixture.device, bytes(selected))) ==
            protocol::Status::ok);
    require(fixture.sink->configureCount == 2);

    const auto prepare = bytes(pcmCommand(protocol::Request::pcmPrepare));
    require(responseStatus(control(*fixture.device, prepare)) ==
            protocol::Status::ok);
    require(responseStatus(control(*fixture.device, prepare)) ==
            protocol::Status::ok);
    require(fixture.sink->prepareCount == 2);

    selected.periodBytes = 2048;
    require(responseStatus(control(*fixture.device, bytes(selected))) ==
            protocol::Status::ok);
    require(fixture.sink->configured.periodBytes == selected.periodBytes);
    require(responseStatus(control(*fixture.device, prepare)) ==
            protocol::Status::ok);

    const auto release = bytes(pcmCommand(protocol::Request::pcmRelease));
    require(responseStatus(control(*fixture.device, release)) ==
            protocol::Status::ok);
    require(fixture.sink->releaseCount == 1);
    require(responseStatus(control(*fixture.device, prepare)) ==
            protocol::Status::ok);
    require(fixture.sink->prepareCount == 4);
}

void rejectsUnsupportedParametersAndRetriesWhenFull()
{
    Fixture fixture;
    auto selected = parameters();
    selected.rate = static_cast<protocol::PcmRate>(6);
    require(responseStatus(control(*fixture.device, bytes(selected))) ==
            protocol::Status::notSupported);

    selected = parameters();
    require(responseStatus(control(*fixture.device, bytes(selected))) ==
            protocol::Status::ok);
    require(responseStatus(control(
                *fixture.device,
                bytes(pcmCommand(protocol::Request::pcmPrepare)))) ==
            protocol::Status::ok);
    fixture.sink->enqueueResult = uml::audio::PlaybackEnqueueResult::retry;
    const protocol::PcmTransfer transfer {.streamId = protocol::streamId};
    std::vector<std::uint8_t> pcm(selected.periodBytes);
    auto request = bytes(transfer);
    request.insert(request.end(), pcm.begin(), pcm.end());
    const auto result = fixture.device->processQueue(
        protocol::transmitQueue, 99, request, sizeof(protocol::PcmStatus));
    require(result.action == uml::virtio::VhostUserQueueAction::retry);

    fixture.sink->enqueueResult = uml::audio::PlaybackEnqueueResult::failed;
    const auto failed = fixture.device->processQueue(
        protocol::transmitQueue, 100, request, sizeof(protocol::PcmStatus));
    require(failed.action == uml::virtio::VhostUserQueueAction::complete);
    require(load<protocol::PcmStatus>(failed.response).status ==
            protocol::Status::ioError);
}

/* A transfer's buffer belongs to the parameters it was queued under, so new
 * parameters wait until every queued transfer has come back. */
void refusesParametersWhileTransfersAreQueued()
{
    Fixture fixture;
    const auto selected = parameters();
    require(responseStatus(control(*fixture.device, bytes(selected))) ==
            protocol::Status::ok);
    require(responseStatus(control(
                *fixture.device,
                bytes(pcmCommand(protocol::Request::pcmPrepare)))) ==
            protocol::Status::ok);
    const protocol::PcmTransfer transfer {.streamId = protocol::streamId};
    std::vector<std::uint8_t> pcm(selected.periodBytes);
    auto request = bytes(transfer);
    request.insert(request.end(), pcm.begin(), pcm.end());
    require(fixture.device->processQueue(
                protocol::transmitQueue, 7, request,
                sizeof(protocol::PcmStatus)).action ==
            uml::virtio::VhostUserQueueAction::defer);

    require(responseStatus(control(*fixture.device, bytes(selected))) ==
            protocol::Status::ioError);
    require(fixture.sink->configureCount == 1);

    fixture.sink->completions.push_back({
        .requestId = 7,
        .latencyBytes = selected.periodBytes,
    });
    uml::virtio::VhostUserQueueCompletion completion;
    require(fixture.device->takeQueueCompletion(completion) &&
            completion.requestId == 7);
    require(responseStatus(control(*fixture.device, bytes(selected))) ==
            protocol::Status::ok);
    require(fixture.sink->configureCount == 2);

    /* A device reset drops whatever the sink still held. */
    require(responseStatus(control(
                *fixture.device,
                bytes(pcmCommand(protocol::Request::pcmPrepare)))) ==
            protocol::Status::ok);
    require(fixture.device->processQueue(
                protocol::transmitQueue, 8, request,
                sizeof(protocol::PcmStatus)).action ==
            uml::virtio::VhostUserQueueAction::defer);
    fixture.device->reset();
    require(responseStatus(control(*fixture.device, bytes(selected))) ==
            protocol::Status::ok);
}


protocol::PcmSetParameters pacedParameters()
{
    auto selected = parameters();
    selected.bufferBytes = 3840;
    selected.periodBytes = 960;  // 5 ms of 48 kHz stereo S16.
    return selected;
}

std::vector<std::uint8_t> transferOf(std::uint32_t periodBytes)
{
    const protocol::PcmTransfer transfer {.streamId = protocol::streamId};
    std::vector<std::uint8_t> pcm(periodBytes, 0x5a);
    auto request = bytes(transfer);
    request.insert(request.end(), pcm.begin(), pcm.end());
    return request;
}

void prepareStream(Fixture& fixture, const protocol::PcmSetParameters& selected)
{
    require(responseStatus(control(*fixture.device, bytes(selected))) ==
            protocol::Status::ok);
    require(responseStatus(control(
                *fixture.device,
                bytes(pcmCommand(protocol::Request::pcmPrepare)))) ==
            protocol::Status::ok);
}

void command(Fixture& fixture, protocol::Request request)
{
    require(responseStatus(control(
                *fixture.device, bytes(pcmCommand(request)))) ==
            protocol::Status::ok);
}

/* The device runs when the transport finds the descriptor readable: it
 * drains the event source, then takes every completion. */
std::vector<std::pair<std::uint64_t, protocol::PcmStatus>> serve(
    Fixture& fixture)
{
    fixture.clock->fire();
    fixture.device->drainEventSource();
    fixture.notified = fixture.clock->notifyCount;
    std::vector<std::pair<std::uint64_t, protocol::PcmStatus>> completed;
    uml::virtio::VhostUserQueueCompletion completion;
    while (fixture.device->takeQueueCompletion(completion)) {
        completed.emplace_back(
            completion.requestId,
            load<protocol::PcmStatus>(completion.response));
    }
    return completed;
}

/* An output that cannot play must not make the guest's stream run fast:
 * each discarded period completes one period of real time after the one
 * before it, whatever the sink does. */
void pacesPlaybackWhileTheSinkCannotPlay()
{
    Fixture fixture;
    const auto selected = pacedParameters();
    prepareStream(fixture, selected);
    fixture.sink->enqueueResult = uml::audio::PlaybackEnqueueResult::discarded;
    const auto request = transferOf(selected.periodBytes);
    const auto start = fixture.clock->time;

    // Periods queued before the stream starts wait for it.
    for (const std::uint64_t id : {1, 2}) {
        require(fixture.device->processQueue(
                    protocol::transmitQueue, id, request,
                    sizeof(protocol::PcmStatus)).action ==
                uml::virtio::VhostUserQueueAction::defer);
    }
    require(!fixture.clock->armed);
    require(serve(fixture).empty());
    require(fixture.sink->enqueuedRequest == 0);

    command(fixture, protocol::Request::pcmStart);
    require(fixture.clock->armed && *fixture.clock->armed == start + 5ms);

    fixture.clock->time = start + 4900us;
    require(serve(fixture).empty());
    fixture.clock->time = start + 5ms;
    auto completed = serve(fixture);
    require(completed.size() == 1 && completed[0].first == 1);
    require(completed[0].second.status == protocol::Status::ok);
    // Nothing of a paced period is heard after it completes, and the guest
    // counts the periods it still has queued itself: no latency.
    require(completed[0].second.latencyBytes == 0);
    require(*fixture.clock->armed == start + 10ms);

    // The guest refills as its periods complete; the clock keeps its pace.
    require(fixture.device->processQueue(
                protocol::transmitQueue, 3, request,
                sizeof(protocol::PcmStatus)).action ==
            uml::virtio::VhostUserQueueAction::defer);
    fixture.clock->time = start + 10ms;
    completed = serve(fixture);
    require(completed.size() == 1 && completed[0].first == 2);
    require(completed[0].second.latencyBytes == 0);
    fixture.clock->time = start + 15ms;
    completed = serve(fixture);
    require(completed.size() == 1 && completed[0].first == 3);
    require(completed[0].second.latencyBytes == 0);
    require(!fixture.clock->armed);

    // After an underrun the next period starts from now, not from the past.
    fixture.clock->time = start + 100ms;
    require(fixture.device->processQueue(
                protocol::transmitQueue, 4, request,
                sizeof(protocol::PcmStatus)).action ==
            uml::virtio::VhostUserQueueAction::defer);
    require(*fixture.clock->armed == start + 105ms);
    fixture.clock->time = start + 105ms;
    completed = serve(fixture);
    require(completed.size() == 1 && completed[0].first == 4);
    require(fixture.sink->enqueuedRequest == 0);
}

/* A period that falls behind by more than one tick completes in order, one
 * per period, however late the device runs. */
void pacedPlaybackCatchesUpOnePeriodAtATime()
{
    Fixture fixture;
    const auto selected = pacedParameters();
    prepareStream(fixture, selected);
    fixture.sink->enqueueResult = uml::audio::PlaybackEnqueueResult::discarded;
    command(fixture, protocol::Request::pcmStart);
    const auto request = transferOf(selected.periodBytes);
    const auto start = fixture.clock->time;
    for (const std::uint64_t id : {1, 2, 3, 4}) {
        require(fixture.device->processQueue(
                    protocol::transmitQueue, id, request,
                    sizeof(protocol::PcmStatus)).action ==
                uml::virtio::VhostUserQueueAction::defer);
    }
    fixture.clock->time = start + 12ms;
    auto completed = serve(fixture);
    require(completed.size() == 2 && completed[0].first == 1 &&
            completed[1].first == 2);
    require(*fixture.clock->armed == start + 15ms);
    fixture.clock->time = start + 500ms;
    completed = serve(fixture);
    require(completed.size() == 2 && completed[0].first == 3 &&
            completed[1].first == 4);
    require(!fixture.clock->armed);
}

/* A sink that fails on a period it already accepted, a route change for
 * one, hands it back unplayed; the device paces it like any other. */
void pacesPeriodsTheSinkHandsBackUnplayed()
{
    Fixture fixture;
    const auto selected = pacedParameters();
    prepareStream(fixture, selected);
    command(fixture, protocol::Request::pcmStart);
    const auto start = fixture.clock->time;
    const auto request = transferOf(selected.periodBytes);
    for (const std::uint64_t id : {1, 2}) {
        require(fixture.device->processQueue(
                    protocol::transmitQueue, id, request,
                    sizeof(protocol::PcmStatus)).action ==
                uml::virtio::VhostUserQueueAction::defer);
    }
    require(!fixture.clock->armed);

    fixture.clock->time = start + 1ms;
    for (const std::uint64_t id : {1, 2}) {
        fixture.sink->completions.push_back({
            .requestId = id,
            .latencyBytes = 0,
            .outcome = uml::audio::PlaybackOutcome::discarded,
        });
    }
    require(serve(fixture).empty());
    require(*fixture.clock->armed == start + 6ms);
    fixture.clock->time = start + 6ms;
    auto completed = serve(fixture);
    require(completed.size() == 1 && completed[0].first == 1 &&
            completed[0].second.status == protocol::Status::ok);
    fixture.clock->time = start + 11ms;
    completed = serve(fixture);
    require(completed.size() == 1 && completed[0].first == 2);

    // A period the sink played keeps the sink's own latency.
    require(fixture.device->processQueue(
                protocol::transmitQueue, 5, request,
                sizeof(protocol::PcmStatus)).action ==
            uml::virtio::VhostUserQueueAction::defer);
    fixture.sink->completions.push_back({
        .requestId = 5,
        .latencyBytes = 1920,
    });
    completed = serve(fixture);
    require(completed.size() == 1 && completed[0].first == 5 &&
            completed[0].second.latencyBytes == 1920);

    // A period the sink could not handle is an error, and is not delayed.
    require(fixture.device->processQueue(
                protocol::transmitQueue, 6, request,
                sizeof(protocol::PcmStatus)).action ==
            uml::virtio::VhostUserQueueAction::defer);
    fixture.sink->completions.push_back({
        .requestId = 6,
        .outcome = uml::audio::PlaybackOutcome::failed,
    });
    completed = serve(fixture);
    require(completed.size() == 1 && completed[0].first == 6 &&
            completed[0].second.status == protocol::Status::ioError);
}

/* Stopping holds the queued periods and starting plays them from then on; a
 * release hands every one back at once, as the specification requires. */
void stoppedAndReleasedStreamsReturnPacedPeriods()
{
    Fixture fixture;
    const auto selected = pacedParameters();
    prepareStream(fixture, selected);
    fixture.sink->enqueueResult = uml::audio::PlaybackEnqueueResult::discarded;
    command(fixture, protocol::Request::pcmStart);
    const auto request = transferOf(selected.periodBytes);
    for (const std::uint64_t id : {1, 2, 3}) {
        require(fixture.device->processQueue(
                    protocol::transmitQueue, id, request,
                    sizeof(protocol::PcmStatus)).action ==
                uml::virtio::VhostUserQueueAction::defer);
    }
    fixture.clock->time += 5ms;
    require(serve(fixture).size() == 1);

    command(fixture, protocol::Request::pcmStop);
    require(!fixture.clock->armed);
    fixture.clock->time += 1s;
    require(serve(fixture).empty());

    command(fixture, protocol::Request::pcmStart);
    require(*fixture.clock->armed == fixture.clock->time + 5ms);
    fixture.clock->time += 5ms;
    auto completed = serve(fixture);
    require(completed.size() == 1 && completed[0].first == 2);

    command(fixture, protocol::Request::pcmStop);
    command(fixture, protocol::Request::pcmRelease);
    require(!fixture.clock->armed);
    completed = serve(fixture);
    require(completed.size() == 1 && completed[0].first == 3 &&
            completed[0].second.status == protocol::Status::ok);

    // Nothing is outstanding, so the stream can be configured again.
    require(responseStatus(control(*fixture.device, bytes(selected))) ==
            protocol::Status::ok);
}

/* A device reset drops the schedule with everything else. */
void resetClearsThePacedSchedule()
{
    Fixture fixture;
    const auto selected = pacedParameters();
    prepareStream(fixture, selected);
    fixture.sink->enqueueResult = uml::audio::PlaybackEnqueueResult::discarded;
    command(fixture, protocol::Request::pcmStart);
    require(fixture.device->processQueue(
                protocol::transmitQueue, 1, transferOf(selected.periodBytes),
                sizeof(protocol::PcmStatus)).action ==
            uml::virtio::VhostUserQueueAction::defer);
    require(fixture.clock->armed.has_value());
    fixture.device->reset();
    require(!fixture.clock->armed);
    fixture.clock->time += 1s;
    require(serve(fixture).empty());
}

/* The null output discards every period, and the device paces it. */
void nullOutputPlaysNothingInRealTime()
{
    auto clock = std::make_shared<TestClock>();
    uml::audio::VirtioSoundDevice device(
        uml::audio::makeNullPlaybackSink(),
        [] { return uml::audio::makeNullPlaybackSink(); },
        uml::audio::makeSilentCaptureSource(), clock);
    const auto selected = pacedParameters();
    require(responseStatus(control(device, bytes(selected))) ==
            protocol::Status::ok);
    for (const auto request : {protocol::Request::pcmPrepare,
                               protocol::Request::pcmStart}) {
        require(responseStatus(control(
                    device, bytes(pcmCommand(request)))) ==
                protocol::Status::ok);
    }
    const auto start = clock->time;
    const auto request = transferOf(selected.periodBytes);
    for (const std::uint64_t id : {1, 2}) {
        require(device.processQueue(
                    protocol::transmitQueue, id, request,
                    sizeof(protocol::PcmStatus)).action ==
                uml::virtio::VhostUserQueueAction::defer);
    }
    uml::virtio::VhostUserQueueCompletion completion;
    device.drainEventSource();
    require(!device.takeQueueCompletion(completion));
    clock->time = start + 5ms;
    device.drainEventSource();
    require(device.takeQueueCompletion(completion) &&
            completion.requestId == 1);
    require(load<protocol::PcmStatus>(completion.response).status ==
            protocol::Status::ok);
    require(!device.takeQueueCompletion(completion));
    clock->time = start + 10ms;
    device.drainEventSource();
    require(device.takeQueueCompletion(completion) &&
            completion.requestId == 2);
}


protocol::PcmSetParameters captureParameters(
    std::uint8_t channels = protocol::channelCount)
{
    auto selected = pacedParameters();
    selected.header.streamId = protocol::inputStreamId;
    selected.channels = channels;
    // 5 ms at either channel count.
    selected.periodBytes = 480U * channels;
    selected.bufferBytes = selected.periodBytes * 4;
    return selected;
}

protocol::PcmHeader captureCommand(protocol::Request request)
{
    return {
        .header = {.code = static_cast<std::uint32_t>(request)},
        .streamId = protocol::inputStreamId,
    };
}

protocol::Status captureControl(Fixture& fixture, protocol::Request request)
{
    return responseStatus(control(
        *fixture.device, bytes(captureCommand(request))));
}

void prepareCapture(Fixture& fixture, const protocol::PcmSetParameters& chosen)
{
    require(responseStatus(control(*fixture.device, bytes(chosen))) ==
            protocol::Status::ok);
    require(captureControl(fixture, protocol::Request::pcmPrepare) ==
            protocol::Status::ok);
}

/* One receive buffer: the period of data and the status behind it. */
uml::virtio::VhostUserQueueResult receive(
    Fixture& fixture,
    std::uint64_t id,
    std::uint32_t periodBytes)
{
    return fixture.device->processQueue(
        protocol::receiveQueue, id,
        bytes(protocol::PcmTransfer {.streamId = protocol::inputStreamId}),
        periodBytes + sizeof(protocol::PcmStatus));
}

bool isRetry(const uml::virtio::VhostUserQueueResult& result)
{
    return result.action == uml::virtio::VhostUserQueueAction::retry;
}

/* The transport finds the descriptor readable, drains the device, and runs
 * every queue again. */
void wake(Fixture& fixture)
{
    fixture.clock->fire();
    fixture.device->drainEventSource();
}

/* Returns the data of a completed receive buffer, checking its status. */
std::vector<std::uint8_t> filled(
    const uml::virtio::VhostUserQueueResult& result,
    std::uint32_t periodBytes)
{
    require(result.action == uml::virtio::VhostUserQueueAction::complete);
    require(result.response.size() == periodBytes + sizeof(protocol::PcmStatus));
    const auto status = load<protocol::PcmStatus>(result.response, periodBytes);
    require(status.status == protocol::Status::ok && status.latencyBytes == 0);
    return {result.response.begin(), result.response.begin() + periodBytes};
}

void capturePcmInfoNamesAnInputStream()
{
    Fixture fixture;
    protocol::QueryInfo query {
        .header = {
            .code = static_cast<std::uint32_t>(protocol::Request::pcmInfo),
        },
        .startId = 0,
        .count = 2,
        .size = sizeof(protocol::PcmInfo),
    };
    auto result = control(*fixture.device, bytes(query));
    require(responseStatus(result) == protocol::Status::ok);
    require(result.response.size() ==
            sizeof(protocol::Header) + 2 * sizeof(protocol::PcmInfo));
    const auto output = load<protocol::PcmInfo>(
        result.response, sizeof(protocol::Header));
    const auto input = load<protocol::PcmInfo>(
        result.response, sizeof(protocol::Header) + sizeof(protocol::PcmInfo));
    require(output.direction == protocol::Direction::output);
    require(input.direction == protocol::Direction::input);
    // One function group, so the guest pairs them as PCM device 0.
    require(output.header.functionGroupNodeId == 0 &&
            input.header.functionGroupNodeId == 0);
    require(input.minimumChannels == 1 && input.maximumChannels == 2);
    require(input.formats == output.formats && input.rates == output.rates);

    query.startId = 1;
    query.count = 1;
    result = control(*fixture.device, bytes(query));
    require(result.response.size() ==
            sizeof(protocol::Header) + sizeof(protocol::PcmInfo));
    require(load<protocol::PcmInfo>(
                result.response, sizeof(protocol::Header)).direction ==
            protocol::Direction::input);

    const protocol::QueryInfo maps {
        .header = {
            .code = static_cast<std::uint32_t>(
                protocol::Request::channelMapInfo),
        },
        .startId = 0,
        .count = 2,
        .size = sizeof(protocol::ChannelMapInfo),
    };
    result = control(*fixture.device, bytes(maps));
    require(responseStatus(result) == protocol::Status::ok);
    require(result.response.size() ==
            sizeof(protocol::Header) + 2 * sizeof(protocol::ChannelMapInfo));
    require(load<protocol::ChannelMapInfo>(
                result.response, sizeof(protocol::Header)).direction ==
            protocol::Direction::output);
    const auto inputMap = load<protocol::ChannelMapInfo>(
        result.response,
        sizeof(protocol::Header) + sizeof(protocol::ChannelMapInfo));
    require(inputMap.direction == protocol::Direction::input);
    require(inputMap.channels == 2 &&
            inputMap.header.functionGroupNodeId == 0);

    // A response buffer too small for both entries is refused.
    require(responseStatus(fixture.device->processQueue(
                protocol::controlQueue, 1, bytes(maps),
                sizeof(protocol::Header) + sizeof(protocol::ChannelMapInfo))) ==
            protocol::Status::badMessage);
}

void captureNegotiatesItsParametersApartFromPlayback()
{
    Fixture fixture;
    auto chosen = captureParameters();
    require(responseStatus(control(*fixture.device, bytes(chosen))) ==
            protocol::Status::ok);
    require(fixture.capture->configureCount == 1);
    require(fixture.capture->configured.periodBytes == chosen.periodBytes);
    require(fixture.capture->configured.channels == 2);
    require(fixture.capture->configured.sampleRate == protocol::sampleRate);
    require(fixture.capture->configured.bytesPerSample == 2);
    // Playback is not involved.
    require(fixture.sink->configureCount == 0);

    chosen = captureParameters(1);
    require(responseStatus(control(*fixture.device, bytes(chosen))) ==
            protocol::Status::ok);
    require(fixture.capture->configured.channels == 1);
    require(fixture.capture->configured.periodBytes == 480);

    // Mono playback is not offered, mono capture is; neither takes other
    // rates, formats, channel counts or a ragged period.
    auto playback = parameters();
    playback.channels = 1;
    require(responseStatus(control(*fixture.device, bytes(playback))) ==
            protocol::Status::notSupported);
    for (const auto& change : std::vector<
             std::pair<const char*, void (*)(protocol::PcmSetParameters&)>> {
             {"three channels",
              [](protocol::PcmSetParameters& p) { p.channels = 3; }},
             {"zero channels",
              [](protocol::PcmSetParameters& p) { p.channels = 0; }},
             {"rate",
              [](protocol::PcmSetParameters& p) {
                  p.rate = static_cast<protocol::PcmRate>(6);
              }},
             {"format",
              [](protocol::PcmSetParameters& p) {
                  p.format = static_cast<protocol::PcmFormat>(4);
              }},
             {"ragged period",
              [](protocol::PcmSetParameters& p) { p.periodBytes -= 2; }},
             {"feature flags",
              [](protocol::PcmSetParameters& p) { p.features = 1; }},
             {"too many periods",
              [](protocol::PcmSetParameters& p) {
                  p.bufferBytes = p.periodBytes * 300;
              }},
         }) {
        auto bad = captureParameters();
        change.second(bad);
        require(responseStatus(control(*fixture.device, bytes(bad))) ==
                    protocol::Status::notSupported,
                change.first);
    }
    require(fixture.capture->configureCount == 2);
}

/* The capture stream delivers a period for each period of real time, from
 * the moment it starts, whatever the guest or the source does. */
void captureDeliversPeriodsInRealTime()
{
    Fixture fixture;
    const auto chosen = captureParameters();
    prepareCapture(fixture, chosen);
    const auto period = chosen.periodBytes;

    // The driver queues buffers before it starts the stream.
    require(isRetry(receive(fixture, 1, period)));
    require(!fixture.clock->armed);
    require(captureControl(fixture, protocol::Request::pcmStart) ==
            protocol::Status::ok);
    const auto start = fixture.clock->time;
    require(fixture.capture->startCount == 1);
    require(fixture.clock->armed && *fixture.clock->armed == start + 5ms);

    fixture.clock->time = start + 4ms;
    wake(fixture);
    require(isRetry(receive(fixture, 1, period)));
    fixture.clock->time = start + 5ms;
    wake(fixture);
    const auto first = receive(fixture, 1, period);
    const auto data = filled(first, period);
    require(std::all_of(data.begin(), data.end(),
                        [](std::uint8_t byte) { return byte == 0; }));
    require(isRetry(receive(fixture, 2, period)));
    require(*fixture.clock->armed == start + 10ms);

    // A guest that keeps up receives one period per five milliseconds: two
    // seconds of real time are 400 periods, not one more or less.
    unsigned delivered = 1;
    for (int tick = 2; tick <= 400; ++tick) {
        fixture.clock->time = start + tick * 5ms;
        wake(fixture);
        require(*fixture.clock->armed == start + (tick + 1) * 5ms);
        const auto result = receive(fixture, 100 + tick, period);
        require(!isRetry(result));
        (void)filled(result, period);
        ++delivered;
        require(isRetry(receive(fixture, 7, period)));
    }
    require(delivered == 400);
    require(fixture.capture->readCount == 400);
}

/* A guest that stalls loses the oldest audio, not the clock: the credit is
 * the stream's buffer, and the next period still falls on the old grid. */
void captureOverrunDropsTheOldestAudio()
{
    Fixture fixture;
    const auto chosen = captureParameters();
    prepareCapture(fixture, chosen);
    const auto period = chosen.periodBytes;
    require(captureControl(fixture, protocol::Request::pcmStart) ==
            protocol::Status::ok);
    const auto start = fixture.clock->time;

    fixture.clock->time = start + 10s + 1ms;
    wake(fixture);
    for (std::uint64_t id = 1; id <= 4; ++id)
        (void)filled(receive(fixture, id, period), period);
    require(isRetry(receive(fixture, 5, period)));
    // 10.001 s is 2000 periods and a fifth; the next tick is the 2001st.
    require(*fixture.clock->armed == start + 10s + 5ms);
}

/* What the source supplies leads the period and the rest is zero. */
void captureSourceDataIsPaddedWithSilence()
{
    Fixture fixture;
    const auto chosen = captureParameters();
    prepareCapture(fixture, chosen);
    const auto period = chosen.periodBytes;
    require(captureControl(fixture, protocol::Request::pcmStart) ==
            protocol::Status::ok);
    fixture.capture->supply.assign(period + 100, 0xab);

    fixture.clock->time += 5ms;
    wake(fixture);
    auto data = filled(receive(fixture, 1, period), period);
    require(std::all_of(data.begin(), data.end(),
                        [](std::uint8_t byte) { return byte == 0xab; }));
    fixture.clock->time += 5ms;
    wake(fixture);
    data = filled(receive(fixture, 2, period), period);
    require(std::all_of(data.begin(), data.begin() + 100,
                        [](std::uint8_t byte) { return byte == 0xab; }));
    require(std::all_of(data.begin() + 100, data.end(),
                        [](std::uint8_t byte) { return byte == 0; }));
    fixture.clock->time += 5ms;
    wake(fixture);
    data = filled(receive(fixture, 3, period), period);
    require(std::all_of(data.begin(), data.end(),
                        [](std::uint8_t byte) { return byte == 0; }));
}

/* A stopped or released stream returns the buffers the driver still holds,
 * empty, and wakes the transport to collect them. */
void captureStopAndReleaseReturnTheQueuedBuffers()
{
    Fixture fixture;
    const auto chosen = captureParameters();
    prepareCapture(fixture, chosen);
    const auto period = chosen.periodBytes;
    require(captureControl(fixture, protocol::Request::pcmStart) ==
            protocol::Status::ok);
    require(isRetry(receive(fixture, 1, period)));

    const auto before = fixture.clock->notifyCount;
    require(captureControl(fixture, protocol::Request::pcmStop) ==
            protocol::Status::ok);
    require(fixture.clock->notifyCount == before + 1);
    require(fixture.capture->stopCount == 1);
    require(!fixture.clock->armed);
    auto returned = receive(fixture, 1, period);
    require(returned.action == uml::virtio::VhostUserQueueAction::complete);
    require(returned.response.size() == sizeof(protocol::PcmStatus));
    require(responseStatus(returned) == protocol::Status::ok);
    fixture.clock->time += 1s;
    wake(fixture);

    // Starting again begins a fresh stream; the stalled second is not
    // credited.
    require(captureControl(fixture, protocol::Request::pcmStart) ==
            protocol::Status::ok);
    require(isRetry(receive(fixture, 2, period)));
    fixture.clock->time += 5ms;
    wake(fixture);
    (void)filled(receive(fixture, 2, period), period);
    require(isRetry(receive(fixture, 3, period)));

    require(captureControl(fixture, protocol::Request::pcmStop) ==
            protocol::Status::ok);
    require(captureControl(fixture, protocol::Request::pcmRelease) ==
            protocol::Status::ok);
    require(fixture.capture->releaseCount == 1);
    require(fixture.clock->notifyCount == before + 3);
    returned = receive(fixture, 3, period);
    require(returned.response.size() == sizeof(protocol::PcmStatus));
    require(responseStatus(returned) == protocol::Status::ok);

    // Released, the stream can be configured and prepared once more.
    prepareCapture(fixture, captureParameters(1));
    require(fixture.capture->prepareCount == 2);
    require(isRetry(receive(fixture, 4, 480)));
}

void captureLifecycleFollowsThePlaybackRules()
{
    Fixture fixture;
    const auto chosen = captureParameters();
    for (const auto request : {protocol::Request::pcmPrepare,
                               protocol::Request::pcmStart,
                               protocol::Request::pcmStop,
                               protocol::Request::pcmRelease}) {
        require(captureControl(fixture, request) == protocol::Status::ioError);
    }
    // A buffer for a stream nobody configured is refused.
    require(responseStatus(receive(fixture, 1, chosen.periodBytes)) ==
            protocol::Status::badMessage);

    prepareCapture(fixture, chosen);
    require(captureControl(fixture, protocol::Request::pcmPrepare) ==
            protocol::Status::ok);
    require(captureControl(fixture, protocol::Request::pcmStop) ==
            protocol::Status::ioError);
    require(captureControl(fixture, protocol::Request::pcmStart) ==
            protocol::Status::ok);
    // A running stream takes no new parameters and starts only once.
    require(responseStatus(control(*fixture.device, bytes(chosen))) ==
            protocol::Status::notSupported);
    require(captureControl(fixture, protocol::Request::pcmStart) ==
            protocol::Status::ioError);
    require(captureControl(fixture, protocol::Request::pcmRelease) ==
            protocol::Status::ioError);
    // A buffer of the wrong size is refused rather than half filled.
    fixture.clock->time += 5ms;
    wake(fixture);
    require(responseStatus(receive(fixture, 2, chosen.periodBytes / 2)) ==
            protocol::Status::badMessage);
    (void)filled(receive(fixture, 3, chosen.periodBytes), chosen.periodBytes);

    // Playback is untouched by all of it.
    require(fixture.sink->prepareCount == 0 && fixture.sink->startCount == 0);
}

/* The two streams share the clock: it wakes for whichever is due first. */
void captureAndPlaybackShareTheClock()
{
    Fixture fixture;
    const auto playback = pacedParameters();
    prepareStream(fixture, playback);
    fixture.sink->enqueueResult = uml::audio::PlaybackEnqueueResult::discarded;
    command(fixture, protocol::Request::pcmStart);
    const auto start = fixture.clock->time;
    require(fixture.device->processQueue(
                protocol::transmitQueue, 1, transferOf(playback.periodBytes),
                sizeof(protocol::PcmStatus)).action ==
            uml::virtio::VhostUserQueueAction::defer);
    require(*fixture.clock->armed == start + 5ms);

    // Capture starts a millisecond later, so its first period falls at
    // start + 6 ms, after the playback period that is already queued.
    fixture.clock->time = start + 1ms;
    const auto chosen = captureParameters();
    prepareCapture(fixture, chosen);
    require(captureControl(fixture, protocol::Request::pcmStart) ==
            protocol::Status::ok);
    require(*fixture.clock->armed == start + 5ms);

    fixture.clock->time = start + 5ms;
    const auto completed = serve(fixture);
    require(completed.size() == 1 && completed[0].first == 1);
    require(*fixture.clock->armed == start + 6ms);

    fixture.clock->time = start + 6ms;
    wake(fixture);
    (void)filled(receive(fixture, 9, chosen.periodBytes), chosen.periodBytes);
    require(*fixture.clock->armed == start + 11ms);

    // With capture stopped the clock has nothing left to do.
    require(captureControl(fixture, protocol::Request::pcmStop) ==
            protocol::Status::ok);
    require(!fixture.clock->armed);
}

void deviceResetStopsCapture()
{
    Fixture fixture;
    const auto chosen = captureParameters();
    prepareCapture(fixture, chosen);
    require(captureControl(fixture, protocol::Request::pcmStart) ==
            protocol::Status::ok);
    require(fixture.clock->armed.has_value());
    fixture.device->reset();
    require(fixture.capture->resetCount == 1);
    require(!fixture.clock->armed);
    fixture.clock->time += 1s;
    wake(fixture);
    require(responseStatus(receive(fixture, 1, chosen.periodBytes)) ==
            protocol::Status::badMessage);
    // The guest can negotiate again from the start.
    prepareCapture(fixture, chosen);
}

/* The silent source: the default of the product. */
void silentSourceReadsNothing()
{
    const auto source = uml::audio::makeSilentCaptureSource();
    source->configure({.periodBytes = 960, .sampleRate = 48000,
                       .channels = 2, .bytesPerSample = 2});
    source->prepare();
    source->start();
    std::array<std::uint8_t, 960> pcm {};
    pcm.fill(0x55);
    require(source->read(pcm) == 0);
    source->stop();
    source->release();
    source->reset();
}

bool readable(int descriptor, std::chrono::milliseconds timeout)
{
    pollfd entry {descriptor, POLLIN, 0};
    return ::poll(&entry, 1, static_cast<int>(timeout.count())) == 1;
}

/* The production clock: a descriptor that reads ready when notified or when
 * the deadline passes, and never before. */
void productionClockWakesOnNotifyAndOnDeadline()
{
    const auto clock = uml::audio::makePeriodClock();
    const int descriptor = clock->descriptor();
    require(descriptor >= 0);
    require(!readable(descriptor, 0ms));

    clock->notify();
    require(readable(descriptor, 1s));
    clock->drain();
    require(!readable(descriptor, 0ms));

    const auto deadline = clock->now() + 30ms;
    clock->wakeAt(deadline);
    require(!readable(descriptor, 0ms));
    require(readable(descriptor, 5s), "the deadline never woke the clock");
    require(clock->now() >= deadline - 1ms);
    clock->drain();
    require(!readable(descriptor, 0ms));

    // A deadline in the past wakes at once; a cancelled one never does.
    clock->wakeAt(clock->now() - 1s);
    require(readable(descriptor, 5s));
    clock->drain();
    clock->wakeAt(clock->now() + 20ms);
    clock->cancel();
    require(!readable(descriptor, 200ms));

    // A later deadline replaces an earlier one.
    clock->wakeAt(clock->now() + 20ms);
    clock->wakeAt(clock->now() + 400ms);
    require(!readable(descriptor, 150ms));
    require(readable(descriptor, 5s));
    clock->drain();
}

/* What the host hears of the guest's playback stream, in order. */
struct Heard final {
    using Event = std::pair<uml::audio::ActivityEvent, int>;

    explicit Heard(uml::audio::AudioBackground& background)
    {
        background.setObserver(
            [this](uml::audio::ActivityEvent event, int detail) {
                events.emplace_back(event, detail);
            });
    }

    [[nodiscard]] bool is(
        std::initializer_list<uml::audio::ActivityEvent> expected) const
    {
        if (events.size() != expected.size())
            return false;
        auto next = expected.begin();
        for (const auto& event : events) {
            if (event.first != *next++)
                return false;
        }
        return true;
    }

    std::vector<Event> events;
};

using uml::audio::ActivityEvent;

std::vector<std::uint8_t> periodOf(std::uint32_t periodBytes, std::uint8_t value)
{
    const protocol::PcmTransfer transfer {.streamId = protocol::streamId};
    std::vector<std::uint8_t> pcm(periodBytes, value);
    auto request = bytes(transfer);
    request.insert(request.end(), pcm.begin(), pcm.end());
    return request;
}

/* The guest hands in one period and the stream plays it: the sink accepts it
 * and completes it as played, and the device hands the completion back. */
void play(Fixture& fixture, std::uint32_t periodBytes, std::uint8_t value)
{
    static std::uint64_t next = 1000;
    const auto id = next++;
    const auto result = fixture.device->processQueue(
        protocol::transmitQueue, id, periodOf(periodBytes, value),
        sizeof(protocol::PcmStatus));
    require(result.action == uml::virtio::VhostUserQueueAction::defer);
    fixture.sink->completions.push_back({.requestId = id});
    const auto completed = serve(fixture);
    require(completed.size() == 1 && completed[0].first == id);
}

/* The guest hands in one period that nobody plays yet. */
std::uint64_t handIn(Fixture& fixture, std::uint32_t periodBytes,
    std::uint8_t value)
{
    static std::uint64_t next = 5000;
    const auto id = next++;
    require(fixture.device->processQueue(
                protocol::transmitQueue, id, periodOf(periodBytes, value),
                sizeof(protocol::PcmStatus)).action ==
            uml::virtio::VhostUserQueueAction::defer);
    return id;
}

void reportsTheGuestsStreamToTheBackground()
{
    const auto background = std::make_shared<uml::audio::AudioBackground>();
    Heard heard(*background);
    Fixture fixture(background);
    prepareStream(fixture, parameters());
    // Nothing is reported before the stream runs.
    require(heard.events.empty());
    command(fixture, protocol::Request::pcmStart);
    command(fixture, protocol::Request::pcmStop);
    command(fixture, protocol::Request::pcmStart);
    command(fixture, protocol::Request::pcmStop);
    command(fixture, protocol::Request::pcmRelease);
    require(heard.is({ActivityEvent::started, ActivityEvent::stopped,
        ActivityEvent::started, ActivityEvent::stopped,
        ActivityEvent::released}));
    for (const auto& event : heard.events)
        require(event.second == 0);

    // A prepared stream is released without having run.
    heard.events.clear();
    prepareStream(fixture, parameters());
    command(fixture, protocol::Request::pcmRelease);
    require(heard.is({ActivityEvent::released}));
}

void aRefusedOrMisplacedCommandReportsNothing()
{
    const auto background = std::make_shared<uml::audio::AudioBackground>();
    Heard heard(*background);
    Fixture fixture(background);
    prepareStream(fixture, parameters());
    // The sink cannot start the output: the guest's start fails.
    fixture.sink->startResult = false;
    require(responseStatus(control(
                *fixture.device,
                bytes(pcmCommand(protocol::Request::pcmStart)))) ==
            protocol::Status::ioError);
    // Stopping a stream that does not run is refused too.
    require(responseStatus(control(
                *fixture.device,
                bytes(pcmCommand(protocol::Request::pcmStop)))) ==
            protocol::Status::ioError);
    require(heard.events.empty());

    // The capture stream is not the guest's playback: it reports nothing.
    prepareCapture(fixture, captureParameters());
    for (const auto request : {protocol::Request::pcmStart,
             protocol::Request::pcmStop, protocol::Request::pcmRelease}) {
        require(captureControl(fixture, request) == protocol::Status::ok);
    }
    require(heard.events.empty());
}

void aDeviceResetEndsTheStreamTheWayTheGuestWould()
{
    const auto background = std::make_shared<uml::audio::AudioBackground>();
    Heard heard(*background);
    Fixture fixture(background);

    // Nothing runs, nothing is reported.
    fixture.device->reset();
    require(heard.events.empty());
    require(responseStatus(control(*fixture.device, bytes(parameters()))) ==
            protocol::Status::ok);
    fixture.device->reset();
    require(heard.events.empty());

    prepareStream(fixture, parameters());
    fixture.device->reset();
    require(heard.is({ActivityEvent::released}));

    heard.events.clear();
    prepareStream(fixture, parameters());
    command(fixture, protocol::Request::pcmStart);
    heard.events.clear();
    fixture.device->reset();
    require(heard.is({ActivityEvent::stopped, ActivityEvent::released}));

    heard.events.clear();
    prepareStream(fixture, parameters());
    command(fixture, protocol::Request::pcmStart);
    command(fixture, protocol::Request::pcmStop);
    heard.events.clear();
    fixture.device->reset();
    require(heard.is({ActivityEvent::released}));

    // A stream the guest released has nothing left to report.
    heard.events.clear();
    prepareStream(fixture, parameters());
    command(fixture, protocol::Request::pcmRelease);
    heard.events.clear();
    fixture.device->reset();
    require(heard.events.empty());
}

/* A minute of digital silence is reported once, and so is the sound that ends
 * it; the minute counts from the stream's start, in frames of periods that
 * went through their time, whatever the clock does. */
void reportsDigitalSilenceOnceAndTheSoundThatEndsIt()
{
    const auto background = std::make_shared<uml::audio::AudioBackground>();
    Heard heard(*background);
    Fixture fixture(background);
    const auto selected = parameters();
    const std::uint32_t periodBytes = selected.periodBytes;
    const std::uint64_t periodFrames = periodBytes / protocol::frameBytes;
    const std::uint64_t periodsPerMinute =
        uml::audio::silenceFrames / periodFrames;
    require(periodsPerMinute * periodFrames == uml::audio::silenceFrames);

    prepareStream(fixture, selected);
    command(fixture, protocol::Request::pcmStart);
    heard.events.clear();

    for (std::uint64_t index = 0; index + 1 < periodsPerMinute; ++index)
        play(fixture, periodBytes, 0);
    require(heard.events.empty());
    play(fixture, periodBytes, 0);
    require(heard.is({ActivityEvent::silent}));
    // More silence says nothing more.
    for (int index = 0; index < 100; ++index)
        play(fixture, periodBytes, 0);
    require(heard.is({ActivityEvent::silent}));
    // One sample of sound is sound, and it is reported once.
    play(fixture, periodBytes, 0x01);
    require(heard.is({ActivityEvent::silent, ActivityEvent::sound}));
    play(fixture, periodBytes, 0x01);
    require(heard.events.size() == 2);

    // The silence is counted afresh, a whole minute of it.
    for (std::uint64_t index = 0; index + 1 < periodsPerMinute; ++index)
        play(fixture, periodBytes, 0);
    require(heard.events.size() == 2);
    play(fixture, periodBytes, 0);
    require(heard.is({ActivityEvent::silent, ActivityEvent::sound,
        ActivityEvent::silent}));

    // The device's reset is what starts the count over: a sound a period
    // short of the minute ends it unreported.
    fixture.device->reset();
    prepareStream(fixture, selected);
    command(fixture, protocol::Request::pcmStart);
    heard.events.clear();
    for (std::uint64_t index = 0; index + 1 < periodsPerMinute; ++index)
        play(fixture, periodBytes, 0);
    play(fixture, periodBytes, 0x80);
    for (std::uint64_t index = 0; index + 1 < periodsPerMinute; ++index)
        play(fixture, periodBytes, 0);
    require(heard.events.empty());
}

/* The silent and sound events of what the host heard, without the stream's
 * own. */
std::vector<ActivityEvent> silenceEvents(const Heard& heard)
{
    std::vector<ActivityEvent> events;
    for (const auto& [event, detail] : heard.events) {
        (void)detail;
        if (event == ActivityEvent::silent || event == ActivityEvent::sound)
            events.push_back(event);
    }
    return events;
}

/* The guest ends a stream the way a game that cycles its stream does, and
 * opens another. */
void reopenTheStream(Fixture& fixture, const protocol::PcmSetParameters& selected)
{
    command(fixture, protocol::Request::pcmStop);
    command(fixture, protocol::Request::pcmRelease);
    prepareStream(fixture, selected);
    command(fixture, protocol::Request::pcmStart);
}

/* The silence is the output's: a minute of it on one stream, then sound on a
 * brand-new stream that was never reported itself, is the sound that ends it,
 * at that stream's first played period. */
void soundOnAFreshStreamEndsTheSilenceOfTheStreamBefore()
{
    const auto background = std::make_shared<uml::audio::AudioBackground>();
    Heard heard(*background);
    Fixture fixture(background);
    const auto selected = parameters();
    const std::uint32_t periodBytes = selected.periodBytes;
    const std::uint64_t periodsPerMinute = uml::audio::silenceFrames /
        (periodBytes / protocol::frameBytes);
    prepareStream(fixture, selected);
    command(fixture, protocol::Request::pcmStart);
    for (std::uint64_t index = 0; index < periodsPerMinute; ++index)
        play(fixture, periodBytes, 0);
    require(silenceEvents(heard) == std::vector {ActivityEvent::silent});

    reopenTheStream(fixture, selected);
    require(silenceEvents(heard) == std::vector {ActivityEvent::silent});
    // Its first played period is audible: that is the sound.
    play(fixture, periodBytes, 0x01);
    require(silenceEvents(heard) ==
        (std::vector {ActivityEvent::silent, ActivityEvent::sound}));
    play(fixture, periodBytes, 0x01);
    require(silenceEvents(heard).size() == 2);
}

/* Forty seconds of silence on one stream, the stream opened again and twenty
 * more seconds, is a minute: one report. */
void silenceAddsUpAcrossStreams()
{
    const auto background = std::make_shared<uml::audio::AudioBackground>();
    Heard heard(*background);
    Fixture fixture(background);
    const auto selected = parameters();
    const std::uint32_t periodBytes = selected.periodBytes;
    const std::uint64_t periodsPerMinute = uml::audio::silenceFrames /
        (periodBytes / protocol::frameBytes);
    const auto first = periodsPerMinute * 2 / 3;
    prepareStream(fixture, selected);
    command(fixture, protocol::Request::pcmStart);
    for (std::uint64_t index = 0; index < first; ++index)
        play(fixture, periodBytes, 0);
    require(silenceEvents(heard).empty());

    reopenTheStream(fixture, selected);
    // The time between the streams, with nothing playing, counts for nothing.
    for (std::uint64_t index = first; index + 1 < periodsPerMinute; ++index)
        play(fixture, periodBytes, 0);
    require(silenceEvents(heard).empty());
    play(fixture, periodBytes, 0);
    require(silenceEvents(heard) == std::vector {ActivityEvent::silent});
    for (int index = 0; index < 50; ++index)
        play(fixture, periodBytes, 0);
    require(silenceEvents(heard) == std::vector {ActivityEvent::silent});
}

/* Sound on the next stream before any report restarts the accumulated time. */
void soundBeforeAReportRestartsTheAccumulatedSilence()
{
    const auto background = std::make_shared<uml::audio::AudioBackground>();
    Heard heard(*background);
    Fixture fixture(background);
    const auto selected = parameters();
    const std::uint32_t periodBytes = selected.periodBytes;
    const std::uint64_t periodsPerMinute = uml::audio::silenceFrames /
        (periodBytes / protocol::frameBytes);
    const auto first = periodsPerMinute * 2 / 3;
    prepareStream(fixture, selected);
    command(fixture, protocol::Request::pcmStart);
    for (std::uint64_t index = 0; index < first; ++index)
        play(fixture, periodBytes, 0);
    reopenTheStream(fixture, selected);
    play(fixture, periodBytes, 0x01);
    // The forty seconds are gone: a minute short of a period still reports
    // nothing, and the minute that follows is a whole one.
    for (std::uint64_t index = 0; index + 1 < periodsPerMinute; ++index)
        play(fixture, periodBytes, 0);
    require(silenceEvents(heard).empty());
    play(fixture, periodBytes, 0);
    require(silenceEvents(heard) == std::vector {ActivityEvent::silent});
}

/* A silent stream after the report says nothing more, and no sound. */
void silenceOnTheNextStreamAfterAReportSaysNothingMore()
{
    const auto background = std::make_shared<uml::audio::AudioBackground>();
    Heard heard(*background);
    Fixture fixture(background);
    const auto selected = parameters();
    const std::uint32_t periodBytes = selected.periodBytes;
    const std::uint64_t periodsPerMinute = uml::audio::silenceFrames /
        (periodBytes / protocol::frameBytes);
    prepareStream(fixture, selected);
    command(fixture, protocol::Request::pcmStart);
    for (std::uint64_t index = 0; index < periodsPerMinute; ++index)
        play(fixture, periodBytes, 0);
    require(silenceEvents(heard) == std::vector {ActivityEvent::silent});

    reopenTheStream(fixture, selected);
    for (std::uint64_t index = 0; index < 2 * periodsPerMinute; ++index)
        play(fixture, periodBytes, 0);
    require(silenceEvents(heard) == std::vector {ActivityEvent::silent});

    // The device's reset is back to not silent, with nothing accumulated.
    fixture.device->reset();
    heard.events.clear();
    prepareStream(fixture, selected);
    command(fixture, protocol::Request::pcmStart);
    play(fixture, periodBytes, 0x01);
    require(silenceEvents(heard).empty());
    for (std::uint64_t index = 0; index < periodsPerMinute; ++index)
        play(fixture, periodBytes, 0);
    require(silenceEvents(heard) == std::vector {ActivityEvent::silent});
}

/* The question the application asks before it sends a volume key: whether the
 * guest gave a running stream anything audible just now, which the time since
 * the last such period answers. */
void saysWhetherASoundWasHeardJustNow()
{
    const auto background = std::make_shared<uml::audio::AudioBackground>();
    Fixture fixture(background);
    const auto selected = parameters();
    const std::uint32_t periodBytes = selected.periodBytes;
    const auto heard = [&] {
        return background->heardWithin(fixture.clock->time, 500ms);
    };
    require(!heard());
    prepareStream(fixture, selected);
    command(fixture, protocol::Request::pcmStart);
    require(!heard());
    // Digital silence is not heard.
    play(fixture, periodBytes, 0);
    require(!heard());
    play(fixture, periodBytes, 0x01);
    require(heard());
    fixture.clock->time += 499ms;
    require(heard());
    fixture.clock->time += 1ms;
    require(!heard());
    // Silence after a sound does not extend it.
    play(fixture, periodBytes, 0x01);
    fixture.clock->time += 300ms;
    play(fixture, periodBytes, 0);
    fixture.clock->time += 200ms;
    require(!heard());
    // A stream that stops keeps the half second, and a device reset forgets
    // it.
    play(fixture, periodBytes, 0x01);
    command(fixture, protocol::Request::pcmStop);
    command(fixture, protocol::Request::pcmRelease);
    require(heard());
    fixture.device->reset();
    require(!heard());
}

/* A sound handed in while the stream only prepared is heard when the stream
 * starts, not before. */
void hearsAPreparedSoundFromTheStart()
{
    const auto background = std::make_shared<uml::audio::AudioBackground>();
    Fixture fixture(background);
    const auto selected = parameters();
    const std::uint32_t periodBytes = selected.periodBytes;
    const auto heard = [&] {
        return background->heardWithin(fixture.clock->time, 500ms);
    };
    prepareStream(fixture, selected);
    handIn(fixture, periodBytes, 0x01);
    require(!heard());
    fixture.clock->time += 2s;
    command(fixture, protocol::Request::pcmStart);
    require(heard());
    fixture.clock->time += 500ms;
    require(!heard());
}

/* The pair the output published, as one value. */
std::pair<ActivityEvent, ActivityEvent> published(
    const uml::audio::AudioBackground& background)
{
    const auto activity = background.activity();
    return {activity.stream, activity.silence};
}

/* A to SILENT: a stream plays a minute of silence, stops and is released. The
 * pair of the output is then (RELEASED, SILENT). Returns the periods in a
 * minute. */
std::uint64_t silenceOnStreamA(Fixture& fixture,
    const protocol::PcmSetParameters& selected, std::uint64_t periods)
{
    const std::uint32_t periodBytes = selected.periodBytes;
    const std::uint64_t periodsPerMinute = uml::audio::silenceFrames /
        (periodBytes / protocol::frameBytes);
    prepareStream(fixture, selected);
    command(fixture, protocol::Request::pcmStart);
    for (std::uint64_t index = 0; index < periods; ++index)
        play(fixture, periodBytes, 0);
    command(fixture, protocol::Request::pcmStop);
    command(fixture, protocol::Request::pcmRelease);
    return periodsPerMinute;
}

/* T2.1 A period accepted while the stream only prepared counts when the
 * stream starts, not before: periods that are never started on are dropped
 * with the release. */
void preparedPeriodsCountOnlyAtTheStart()
{
    const auto selected = parameters();
    const std::uint32_t periodBytes = selected.periodBytes;
    const std::uint64_t minute = uml::audio::silenceFrames /
        (periodBytes / protocol::frameBytes);
    for (const bool started : {false, true}) {
        const auto background = std::make_shared<uml::audio::AudioBackground>();
        Heard heard(*background);
        Fixture fixture(background);
        (void)silenceOnStreamA(fixture, selected, minute);
        require(published(*background) ==
            std::pair(ActivityEvent::released, ActivityEvent::silent));
        require(silenceEvents(heard) == std::vector {ActivityEvent::silent});

        // B: audible periods handed in while prepared.
        prepareStream(fixture, selected);
        const auto first = handIn(fixture, periodBytes, 0x01);
        const auto second = handIn(fixture, periodBytes, 0x01);
        require(published(*background).second == ActivityEvent::silent);
        require(silenceEvents(heard) == std::vector {ActivityEvent::silent});
        if (started) {
            // The control: they count at START.
            command(fixture, protocol::Request::pcmStart);
            require(silenceEvents(heard) ==
                (std::vector {ActivityEvent::silent, ActivityEvent::sound}));
            require(published(*background) ==
                std::pair(ActivityEvent::started, ActivityEvent::sound));
            command(fixture, protocol::Request::pcmStop);
            command(fixture, protocol::Request::pcmRelease);
        } else {
            // Released without a start: they never reached a running stream.
            command(fixture, protocol::Request::pcmRelease);
            require(silenceEvents(heard) == std::vector {ActivityEvent::silent});
            require(published(*background) ==
                std::pair(ActivityEvent::released, ActivityEvent::silent));
            // Nor are they replayed by the stream that follows; the sink
            // hands the periods back unplayed at the release and the guest
            // takes them first.
            for (const auto id : {first, second})
                fixture.sink->completions.push_back({.requestId = id,
                    .outcome = uml::audio::PlaybackOutcome::discarded});
            require(serve(fixture).size() == 2);
            prepareStream(fixture, selected);
            command(fixture, protocol::Request::pcmStart);
            require(silenceEvents(heard) == std::vector {ActivityEvent::silent});
        }
    }
}

/* T2.2 A running stream counts the period it is given at once, whatever the
 * sink does with it afterwards: SOUND is published and reported before
 * anything completes, and stays after the sink discards the period, and the
 * stream stops and is released. */
void soundIsJudgedFromThePeriodTheGuestGivesARunningStream()
{
    const auto background = std::make_shared<uml::audio::AudioBackground>();
    Heard heard(*background);
    Fixture fixture(background);
    const auto selected = parameters();
    const std::uint32_t periodBytes = selected.periodBytes;
    (void)silenceOnStreamA(fixture, selected,
        uml::audio::silenceFrames / (periodBytes / protocol::frameBytes));
    require(published(*background).second == ActivityEvent::silent);

    // B: silent prefill only, then START.
    prepareStream(fixture, selected);
    std::vector<std::uint64_t> prefill;
    prefill.push_back(handIn(fixture, periodBytes, 0));
    prefill.push_back(handIn(fixture, periodBytes, 0));
    command(fixture, protocol::Request::pcmStart);
    require(silenceEvents(heard) == std::vector {ActivityEvent::silent});
    require(published(*background) ==
        std::pair(ActivityEvent::started, ActivityEvent::silent));
    // One audible period, accepted while running: nothing has completed.
    require(fixture.sink->completions.empty());
    const auto audible = handIn(fixture, periodBytes, 0x01);
    require(fixture.sink->completions.empty());
    require(published(*background) ==
        std::pair(ActivityEvent::started, ActivityEvent::sound));
    require(silenceEvents(heard) ==
        (std::vector {ActivityEvent::silent, ActivityEvent::sound}));

    // The sink then discards what it was given; the stream stops and ends.
    for (const auto id : prefill)
        fixture.sink->completions.push_back(
            {.requestId = id, .outcome = uml::audio::PlaybackOutcome::discarded});
    fixture.sink->completions.push_back(
        {.requestId = audible,
            .outcome = uml::audio::PlaybackOutcome::discarded});
    (void)serve(fixture);
    command(fixture, protocol::Request::pcmStop);
    command(fixture, protocol::Request::pcmRelease);
    require(published(*background) ==
        std::pair(ActivityEvent::released, ActivityEvent::sound));
    require(silenceEvents(heard) ==
        (std::vector {ActivityEvent::silent, ActivityEvent::sound}));
}

/* T2.3 The periods handed in while prepared replay in their order: the same
 * two periods, one silent and one audible, end differently. */
void preparedPeriodsReplayInTheirOrder()
{
    const auto selected = parameters();
    const std::uint32_t periodBytes = selected.periodBytes;
    const std::uint64_t minute = uml::audio::silenceFrames /
        (periodBytes / protocol::frameBytes);
    {
        // [silent, audible]: the silent period completes the minute.
        const auto background = std::make_shared<uml::audio::AudioBackground>();
        Heard heard(*background);
        Fixture fixture(background);
        (void)silenceOnStreamA(fixture, selected, minute - 1);
        prepareStream(fixture, selected);
        (void)handIn(fixture, periodBytes, 0);
        (void)handIn(fixture, periodBytes, 0x01);
        command(fixture, protocol::Request::pcmStart);
        require(silenceEvents(heard) ==
            (std::vector {ActivityEvent::silent, ActivityEvent::sound}));
        require(published(*background).second == ActivityEvent::sound);
    }
    {
        // [audible, silent]: the audible one starts the count over.
        const auto background = std::make_shared<uml::audio::AudioBackground>();
        Heard heard(*background);
        Fixture fixture(background);
        (void)silenceOnStreamA(fixture, selected, minute - 1);
        prepareStream(fixture, selected);
        (void)handIn(fixture, periodBytes, 0x01);
        (void)handIn(fixture, periodBytes, 0);
        command(fixture, protocol::Request::pcmStart);
        require(silenceEvents(heard).empty());
        // One silent running period makes two toward the minute.
        play(fixture, periodBytes, 0);
        require(silenceEvents(heard).empty());
        for (std::uint64_t index = 2; index + 1 < minute; ++index)
            play(fixture, periodBytes, 0);
        require(silenceEvents(heard).empty());
        play(fixture, periodBytes, 0);
        require(silenceEvents(heard) == std::vector {ActivityEvent::silent});
    }
}

/* T2.5 The periods handed in while prepared count in full, however many the
 * output returns before the stream starts. An output that gives its periods
 * back early (a configuration change does) lets the guest hand in more than the
 * buffer's worth before the start: a bound of the periods outstanding at one
 * time is no bound of the periods accepted. */
void preparedPeriodsCountAcrossEarlyCompletions()
{
    const auto selected = parameters();
    const std::uint32_t periodBytes = selected.periodBytes;
    const std::uint64_t minute = uml::audio::silenceFrames /
        (periodBytes / protocol::frameBytes);
    // More than protocol::maximumPeriods, which sized the record of them.
    const std::uint64_t many = protocol::maximumPeriods + 44;
    {
        // A: a minute of silence, then many silent periods and one audible,
        // each given back before the start. The start reports sound.
        const auto background = std::make_shared<uml::audio::AudioBackground>();
        Heard heard(*background);
        Fixture fixture(background);
        (void)silenceOnStreamA(fixture, selected, minute);
        require(silenceEvents(heard) == std::vector {ActivityEvent::silent});
        prepareStream(fixture, selected);
        for (std::uint64_t index = 0; index < many; ++index)
            play(fixture, periodBytes, 0);
        play(fixture, periodBytes, 0x01);
        require(silenceEvents(heard) == std::vector {ActivityEvent::silent});
        command(fixture, protocol::Request::pcmStart);
        require(silenceEvents(heard) ==
            (std::vector {ActivityEvent::silent, ActivityEvent::sound}));
        require(published(*background) ==
            std::pair(ActivityEvent::started, ActivityEvent::sound));
    }
    {
        // B: a minute of silence handed in while prepared, in pieces the
        // record could not have held, completes at the start.
        const auto background = std::make_shared<uml::audio::AudioBackground>();
        Heard heard(*background);
        Fixture fixture(background);
        prepareStream(fixture, selected);
        for (std::uint64_t index = 0; index < minute; ++index)
            play(fixture, periodBytes, 0);
        require(silenceEvents(heard).empty());
        command(fixture, protocol::Request::pcmStart);
        require(silenceEvents(heard) == std::vector {ActivityEvent::silent});
        require(published(*background) ==
            std::pair(ActivityEvent::started, ActivityEvent::silent));
    }
    {
        // C: the same many periods with the last one handed in, not yet
        // given back, is no different.
        const auto background = std::make_shared<uml::audio::AudioBackground>();
        Heard heard(*background);
        Fixture fixture(background);
        (void)silenceOnStreamA(fixture, selected, minute);
        prepareStream(fixture, selected);
        for (std::uint64_t index = 0; index < many; ++index)
            play(fixture, periodBytes, 0);
        (void)handIn(fixture, periodBytes, 0x01);
        command(fixture, protocol::Request::pcmStart);
        require(silenceEvents(heard) ==
            (std::vector {ActivityEvent::silent, ActivityEvent::sound}));
    }
}

/* T2.4 A minute across two streams is one report, and a device reset
 * publishes the pair back to (RELEASED, SOUND) in one value. */
void aMinuteAcrossTwoStreamsIsOneReportAndAResetPublishesOnePair()
{
    const auto background = std::make_shared<uml::audio::AudioBackground>();
    Heard heard(*background);
    Fixture fixture(background);
    const auto selected = parameters();
    const std::uint32_t periodBytes = selected.periodBytes;
    const std::uint64_t minute = uml::audio::silenceFrames /
        (periodBytes / protocol::frameBytes);
    (void)silenceOnStreamA(fixture, selected, minute / 2);
    require(silenceEvents(heard).empty());
    require(published(*background) ==
        std::pair(ActivityEvent::released, ActivityEvent::sound));
    prepareStream(fixture, selected);
    command(fixture, protocol::Request::pcmStart);
    for (std::uint64_t index = 0; index + 1 < minute - minute / 2; ++index)
        play(fixture, periodBytes, 0);
    require(silenceEvents(heard).empty());
    play(fixture, periodBytes, 0);
    require(silenceEvents(heard) == std::vector {ActivityEvent::silent});
    require(published(*background) ==
        std::pair(ActivityEvent::started, ActivityEvent::silent));
    fixture.device->reset();
    require(published(*background) ==
        std::pair(ActivityEvent::released, ActivityEvent::sound));
    require(silenceEvents(heard) == std::vector {ActivityEvent::silent});
}

/* A period the sink discards while the stream runs counts all the same: the
 * guest gave it to a running stream. */
void aDiscardedPeriodOfARunningStreamStillCounts()
{
    const auto background = std::make_shared<uml::audio::AudioBackground>();
    Heard heard(*background);
    Fixture fixture(background);
    const auto selected = pacedParameters();
    const std::uint32_t periodBytes = selected.periodBytes;
    const std::uint64_t minute = uml::audio::silenceFrames /
        (periodBytes / protocol::frameBytes);
    prepareStream(fixture, selected);
    fixture.sink->enqueueResult = uml::audio::PlaybackEnqueueResult::discarded;
    command(fixture, protocol::Request::pcmStart);
    for (std::uint64_t index = 0; index < minute; ++index) {
        (void)handIn(fixture, periodBytes, 0);
        fixture.clock->time += 5ms;
        (void)serve(fixture);
    }
    require(silenceEvents(heard) == std::vector {ActivityEvent::silent});
}

void aPeriodTheSinkWillNotTakeYetIsNotCountedAsSilence()
{
    const auto background = std::make_shared<uml::audio::AudioBackground>();
    Heard heard(*background);
    Fixture fixture(background);
    const auto selected = parameters();
    prepareStream(fixture, selected);
    command(fixture, protocol::Request::pcmStart);
    heard.events.clear();
    // The sink has no room: the period is offered again later, and it counts
    // when it is taken, not when it is offered.
    fixture.sink->enqueueResult = uml::audio::PlaybackEnqueueResult::retry;
    const std::uint64_t periodsPerMinute = uml::audio::silenceFrames /
        (selected.periodBytes / protocol::frameBytes);
    for (std::uint64_t index = 0; index < periodsPerMinute + 10; ++index) {
        require(fixture.device->processQueue(
                    protocol::transmitQueue, 1,
                    periodOf(selected.periodBytes, 0),
                    sizeof(protocol::PcmStatus)).action ==
                uml::virtio::VhostUserQueueAction::retry);
    }
    require(heard.events.empty());
}

/* The guest has its buffer's worth of periods outstanding at most, whoever
 * holds them: a sink that discards them, and a stream that has not started,
 * take no more than one that plays. */
void aSinkThatDiscardsCannotBeFloodedWithPeriods()
{
    Fixture fixture;
    const auto selected = pacedParameters();   // four periods of 5 ms
    const auto periods = selected.bufferBytes / selected.periodBytes;
    prepareStream(fixture, selected);
    fixture.sink->enqueueResult = uml::audio::PlaybackEnqueueResult::discarded;
    const auto request = transferOf(selected.periodBytes);
    for (std::uint64_t id = 1; id <= periods; ++id) {
        require(fixture.device->processQueue(
                    protocol::transmitQueue, id, request,
                    sizeof(protocol::PcmStatus)).action ==
                uml::virtio::VhostUserQueueAction::defer);
    }
    // The stream has not started and nothing completes: more is refused, the
    // same way every time, however long the guest insists.
    for (std::uint64_t id = periods + 1; id < periods + 1000; ++id) {
        require(fixture.device->processQueue(
                    protocol::transmitQueue, id, request,
                    sizeof(protocol::PcmStatus)).action ==
                uml::virtio::VhostUserQueueAction::retry);
    }
    require(fixture.sink->enqueuedRequest == 0);

    // Starting plays the queue on the clock, and the guest refills as it goes.
    command(fixture, protocol::Request::pcmStart);
    fixture.clock->time += 5ms;
    require(serve(fixture).size() == 1);
    require(fixture.device->processQueue(
                protocol::transmitQueue, 77, request,
                sizeof(protocol::PcmStatus)).action ==
            uml::virtio::VhostUserQueueAction::defer);
    require(fixture.device->processQueue(
                protocol::transmitQueue, 78, request,
                sizeof(protocol::PcmStatus)).action ==
            uml::virtio::VhostUserQueueAction::retry);
}

/* Periods the sink hands back unplayed while the stream has not started, or is
 * stopped, are held: the guest sees them complete when the stream runs, one
 * period of real time each, not at once. */
void periodsHandedBackBeforeTheStartWaitForIt()
{
    Fixture fixture;
    const auto selected = pacedParameters();
    prepareStream(fixture, selected);
    const auto request = transferOf(selected.periodBytes);
    for (const std::uint64_t id : {1, 2}) {
        require(fixture.device->processQueue(
                    protocol::transmitQueue, id, request,
                    sizeof(protocol::PcmStatus)).action ==
                uml::virtio::VhostUserQueueAction::defer);
    }
    // The output stopped holding them (a pause): both come back unplayed
    // while the stream is only prepared.
    for (const std::uint64_t id : {1, 2}) {
        fixture.sink->completions.push_back({
            .requestId = id,
            .outcome = uml::audio::PlaybackOutcome::discarded,
        });
    }
    require(serve(fixture).empty());
    fixture.clock->time += 1s;
    require(serve(fixture).empty());

    command(fixture, protocol::Request::pcmStart);
    const auto start = fixture.clock->time;
    require(serve(fixture).empty());
    fixture.clock->time = start + 5ms;
    auto completed = serve(fixture);
    require(completed.size() == 1 && completed[0].first == 1);
    fixture.clock->time = start + 10ms;
    completed = serve(fixture);
    require(completed.size() == 1 && completed[0].first == 2);

    // The same for a stream that is stopped.
    for (const std::uint64_t id : {3, 4}) {
        require(fixture.device->processQueue(
                    protocol::transmitQueue, id, request,
                    sizeof(protocol::PcmStatus)).action ==
                uml::virtio::VhostUserQueueAction::defer);
    }
    command(fixture, protocol::Request::pcmStop);
    for (const std::uint64_t id : {3, 4}) {
        fixture.sink->completions.push_back({
            .requestId = id,
            .outcome = uml::audio::PlaybackOutcome::discarded,
        });
    }
    fixture.clock->time += 1s;
    require(serve(fixture).empty());
    // A release hands everything back at once.
    command(fixture, protocol::Request::pcmRelease);
    completed = serve(fixture);
    require(completed.size() == 2);
}

/* T8 The pair the query reads is always one the device published. A driver
 * runs the real device through a repeating sequence of the guest's output
 * while readers call the query as fast as they can, and each pair a reader
 * gets must be one that the step the driver was in (or the steps it moved
 * through during the read) publishes. A stream and a silence in two separate
 * atomics would give a reader the stream of one moment with the silence of
 * another, such as released with sound before the first audible period after
 * a silence.
 *
 * The sequence, from released and silent:
 *   1 START on audible periods handed in while prepared: started, then sound
 *   2 STOP: stopped
 *   3 RELEASE: released
 *   4 a minute of silent periods on a new stream: started, then silent
 *   5 STOP: stopped
 *   6 RELEASE: released and silent, where it began.
 * A period is 240000 frames, so a minute is twelve of them. */
void theQueryOnlyEverReadsAPairTheDevicePublished()
{
    using Pair = std::pair<ActivityEvent, ActivityEvent>;
    constexpr Pair releasedSilent {ActivityEvent::released, ActivityEvent::silent};
    constexpr Pair startedSilent {ActivityEvent::started, ActivityEvent::silent};
    constexpr Pair startedSound {ActivityEvent::started, ActivityEvent::sound};
    constexpr Pair stoppedSound {ActivityEvent::stopped, ActivityEvent::sound};
    constexpr Pair releasedSound {ActivityEvent::released, ActivityEvent::sound};
    constexpr Pair stoppedSilent {ActivityEvent::stopped, ActivityEvent::silent};
    constexpr std::size_t stepCount = 6;
    // What each step may publish while it runs, and the pair it leaves.
    const std::array<std::vector<Pair>, stepCount> during {{
        {releasedSilent, startedSilent, startedSound},
        {startedSound, stoppedSound},
        {stoppedSound, releasedSound},
        {releasedSound, startedSound, startedSilent},
        {startedSilent, stoppedSilent},
        {stoppedSilent, releasedSilent},
    }};
    const std::array<Pair, stepCount> after {
        startedSound, stoppedSound, releasedSound, startedSilent,
        stoppedSilent, releasedSilent};
    // The phase counts the driver's moves: odd while a step runs and even
    // when it has left its pair, so that a reader knows which steps its read
    // may have overlapped.
    const auto stepOf = [](std::uint64_t phase) -> std::size_t {
        return phase % 2 == 1 ? (phase / 2) % stepCount
                              : (phase / 2 + stepCount - 1) % stepCount;
    };
    const auto allowed = [&](std::uint64_t first, std::uint64_t last,
                             const Pair& pair) {
        if (last - first >= 2 * stepCount)
            last = first + 2 * stepCount - 1;
        for (auto phase = first; phase <= last; ++phase) {
            const auto step = stepOf(phase);
            if (phase % 2 == 0) {
                if (pair == after[step])
                    return true;
            } else if (std::find(during[step].begin(), during[step].end(),
                           pair) != during[step].end()) {
                return true;
            }
        }
        return false;
    };

    const auto background = std::make_shared<uml::audio::AudioBackground>();
    Fixture fixture(background);
    auto selected = parameters();
    constexpr std::uint32_t periodFrames = 240000;
    selected.periodBytes = periodFrames * protocol::frameBytes;
    selected.bufferBytes = selected.periodBytes;
    const std::uint64_t minute = uml::audio::silenceFrames / periodFrames;
    require(minute * periodFrames == uml::audio::silenceFrames);
    const auto audible = periodOf(selected.periodBytes, 0x01);
    const auto silent = periodOf(selected.periodBytes, 0);
    const auto playRequest = [&](const std::vector<std::uint8_t>& request) {
        static std::uint64_t next = 900000;
        const auto id = next++;
        require(fixture.device->processQueue(
                    protocol::transmitQueue, id, request,
                    sizeof(protocol::PcmStatus)).action ==
            uml::virtio::VhostUserQueueAction::defer);
        fixture.sink->completions.push_back({.requestId = id});
        require(serve(fixture).size() == 1);
    };
    const auto handInRequest = [&](const std::vector<std::uint8_t>& request) {
        static std::uint64_t next = 800000;
        const auto id = next++;
        require(fixture.device->processQueue(
                    protocol::transmitQueue, id, request,
                    sizeof(protocol::PcmStatus)).action ==
            uml::virtio::VhostUserQueueAction::defer);
        return id;
    };

    // From a minute of silence to released and silent.
    prepareStream(fixture, selected);
    command(fixture, protocol::Request::pcmStart);
    for (std::uint64_t index = 0; index < minute; ++index)
        playRequest(silent);
    command(fixture, protocol::Request::pcmStop);
    command(fixture, protocol::Request::pcmRelease);
    (void)serve(fixture);
    require(published(*background) == releasedSilent);

    std::atomic<std::uint64_t> phase {0};
    std::atomic<bool> finished {false};
    std::atomic<bool> bad {false};
    std::atomic<std::uint64_t> badPair {0};
    std::atomic<std::uint64_t> badPhase {0};
    std::array<std::atomic<std::uint64_t>, 6> seen {};
    std::atomic<std::uint64_t> reads {0};
    const auto readerLoop = [&] {
        std::uint64_t mine = 0;
        std::array<std::uint64_t, 6> kinds {};
        while (!finished.load(std::memory_order_acquire)) {
            const auto first = phase.load(std::memory_order_seq_cst);
            const auto pair = published(*background);
            const auto last = phase.load(std::memory_order_seq_cst);
            ++mine;
            if (!allowed(first, last, pair) &&
                !bad.exchange(true, std::memory_order_acq_rel)) {
                badPair.store(
                    (static_cast<std::uint64_t>(pair.first) << 8U) |
                        static_cast<std::uint64_t>(pair.second),
                    std::memory_order_release);
                badPhase.store(first, std::memory_order_release);
            }
            const std::array<Pair, 6> every {releasedSilent, startedSilent,
                startedSound, stoppedSound, releasedSound, stoppedSilent};
            for (std::size_t kind = 0; kind < every.size(); ++kind)
                kinds[kind] += pair == every[kind] ? 1U : 0U;
        }
        reads += mine;
        for (std::size_t kind = 0; kind < kinds.size(); ++kind)
            seen[kind] += kinds[kind];
    };
    std::array<std::thread, 2> readers;
    for (auto& reader : readers)
        reader = std::thread(readerLoop);

    constexpr std::uint64_t cycles = 10000;
    std::uint64_t moves = 0;
    const auto step = [&](auto&& body) {
        phase.store(++moves, std::memory_order_seq_cst);
        body();
        phase.store(++moves, std::memory_order_seq_cst);
    };
    for (std::uint64_t cycle = 0; cycle < cycles && !bad.load(); ++cycle) {
        step([&] {
            prepareStream(fixture, selected);
            const auto id = handInRequest(audible);
            command(fixture, protocol::Request::pcmStart);
            fixture.sink->completions.push_back({.requestId = id});
            require(serve(fixture).size() == 1);
        });
        step([&] { command(fixture, protocol::Request::pcmStop); });
        step([&] {
            command(fixture, protocol::Request::pcmRelease);
            (void)serve(fixture);
        });
        step([&] {
            prepareStream(fixture, selected);
            command(fixture, protocol::Request::pcmStart);
            for (std::uint64_t index = 0; index < minute; ++index)
                playRequest(silent);
        });
        step([&] { command(fixture, protocol::Request::pcmStop); });
        step([&] {
            command(fixture, protocol::Request::pcmRelease);
            (void)serve(fixture);
        });
    }
    finished.store(true, std::memory_order_release);
    for (auto& reader : readers)
        reader.join();

    if (bad.load()) {
        std::fprintf(stderr,
            "the query gave stream %u with silence %u in phase %llu\n",
            static_cast<unsigned>(badPair.load() >> 8U),
            static_cast<unsigned>(badPair.load() & 0xffU),
            static_cast<unsigned long long>(badPhase.load()));
    }
    require(!bad.load());
    // The readers saw the pairs of the sequence, so they read while the
    // driver ran.
    for (const auto& count : seen)
        require(count.load() != 0);
    require(reads.load() > cycles);
    require(published(*background) == releasedSilent);
}

void theBackgroundWakesTheDeviceWhileItLives()
{
    const auto background = std::make_shared<uml::audio::AudioBackground>();
    {
        Fixture fixture(background);
        require(fixture.clock->notifyCount == 0);
        background->setMode(uml::audio::BackgroundMode::media);
        require(fixture.clock->notifyCount == 1);
        background->setMode(uml::audio::BackgroundMode::media);
        require(fixture.clock->notifyCount == 2);
        require(background->modeWord().sets == 2);
        // A hold is a wake too, once; ending one that is not on is none.
        require(background->beginHold());
        require(fixture.clock->notifyCount == 3);
        require(!background->beginHold());
        require(fixture.clock->notifyCount == 3);
        background->endHold();
        require(fixture.clock->notifyCount == 4);
        background->endHold();
        require(fixture.clock->notifyCount == 4);
    }
    // The device is gone, and with it the wake-up; the mode still holds.
    background->setMode(uml::audio::BackgroundMode::paused);
    require(background->mode() == uml::audio::BackgroundMode::paused);
}

void aDeviceWithoutABackgroundReportsAndWakesNothing()
{
    Fixture fixture;
    prepareStream(fixture, parameters());
    command(fixture, protocol::Request::pcmStart);
    play(fixture, parameters().periodBytes, 0);
    command(fixture, protocol::Request::pcmStop);
    command(fixture, protocol::Request::pcmRelease);
    fixture.device->reset();
}

/* The time the frames take at the output's rate, rounded down. */
std::chrono::nanoseconds timeOfFrames(std::uint64_t frames)
{
    return std::chrono::nanoseconds(static_cast<std::int64_t>(
        frames * 1'000'000'000ULL / protocol::sampleRate));
}

/* Time passes on the host's clock and the transport serves the device, as it
 * does when the descriptor is readable. */
void passTime(Fixture& fixture, std::chrono::nanoseconds duration)
{
    fixture.clock->time += duration;
    (void)serve(fixture);
}

/* Time passes as it does in production: the transport serves the device when
 * the clock's deadline has come or when the clock was notified, and at no
 * other time. */
void runFor(Fixture& fixture, std::chrono::nanoseconds duration)
{
    const auto end = fixture.clock->time + duration;
    const auto serveIfWoken = [&] {
        if (fixture.clock->notifyCount != fixture.notified)
            (void)serve(fixture);
    };
    serveIfWoken();
    while (fixture.clock->armed && *fixture.clock->armed <= end) {
        fixture.clock->time =
            std::max(fixture.clock->time, *fixture.clock->armed);
        (void)serve(fixture);
        serveIfWoken();
    }
    fixture.clock->time = end;
}

/* A request the device refuses: any call into the device is a count. */
void refusedRequest(Fixture& fixture)
{
    (void)fixture.device->processQueue(
        protocol::transmitQueue, 9100, std::vector<std::uint8_t>(3, 0xff),
        sizeof(protocol::PcmStatus));
}

/* The host's hold counts the time before it, not the time it lasts: a stream
 * given nothing for 45 seconds and held for 30 has 45 to the minute's 60 when
 * the hold ends, whether the device was woken when the hold began or was in a
 * call (and counted at the start of that call). */
void aHoldCountsTheTimeBeforeItAndNotTheHeldTime()
{
    {
        // The hold's beginning wakes the device, which counts to that
        // moment.
        const auto background = std::make_shared<uml::audio::AudioBackground>();
        Heard heard(*background);
        Fixture fixture(background);
        prepareStream(fixture, parameters());
        command(fixture, protocol::Request::pcmStart);
        runFor(fixture, 45s);
        require(background->beginHold());
        runFor(fixture, 0ns);
        // The guest is stopped, and nothing is served, for 30 seconds.
        fixture.clock->time += 30s;
        background->endHold();
        runFor(fixture, 0ns);
        require(silenceEvents(heard).empty());
        runFor(fixture, 14s);
        require(silenceEvents(heard).empty());
        runFor(fixture, 1100ms);
        require(silenceEvents(heard) == std::vector {ActivityEvent::silent});
    }
    {
        // The hold began while the device was in a call: that call counted
        // at its start, and the device was not served again until the hold
        // ended.
        const auto background = std::make_shared<uml::audio::AudioBackground>();
        Heard heard(*background);
        Fixture fixture(background);
        prepareStream(fixture, parameters());
        command(fixture, protocol::Request::pcmStart);
        runFor(fixture, 45s);
        refusedRequest(fixture);
        require(background->beginHold());
        fixture.clock->time += 30s;
        background->endHold();
        runFor(fixture, 0ns);
        require(silenceEvents(heard).empty());
        runFor(fixture, 14s);
        require(silenceEvents(heard).empty());
        runFor(fixture, 1100ms);
        require(silenceEvents(heard) == std::vector {ActivityEvent::silent});
    }
}

/* A period of a second, four to the buffer. */
protocol::PcmSetParameters secondPeriodParameters()
{
    auto chosen = parameters();
    chosen.periodBytes = protocol::sampleRate * protocol::frameBytes;
    chosen.bufferBytes = 4 * chosen.periodBytes;
    return chosen;
}

/* A period covers its own length of the stream's time, and the part of it
 * that has not passed when the stream stops, or the host holds the guest,
 * still covers the stream's time after: it was counted once, as a period. */
void theUnexpiredTimeOfAPeriodIsNotCountedAgainAfterAStopOrAHold()
{
    const auto selected = secondPeriodParameters();
    for (const bool hold : {false, true}) {
        const auto background = std::make_shared<uml::audio::AudioBackground>();
        Heard heard(*background);
        Fixture fixture(background);
        prepareStream(fixture, selected);
        command(fixture, protocol::Request::pcmStart);
        play(fixture, selected.periodBytes, 0);
        runFor(fixture, 500ms);
        if (hold) {
            require(background->beginHold());
            runFor(fixture, 0ns);
        } else {
            command(fixture, protocol::Request::pcmStop);
        }
        fixture.clock->time += 10s;
        if (hold) {
            background->endHold();
            runFor(fixture, 0ns);
        } else {
            command(fixture, protocol::Request::pcmStart);
        }
        // The 500 milliseconds of the period that remain, and then the 59
        // seconds of the minute that are left.
        runFor(fixture, 59s + 400ms);
        require(silenceEvents(heard).empty());
        runFor(fixture, 200ms);
        require(silenceEvents(heard) == std::vector {ActivityEvent::silent});
    }
}

/* What a stopped stream's periods still cover is for its start only: a
 * release or a device reset ends the stream they covered. */
void theCoverOfAStoppedStreamEndsWithTheStream()
{
    const auto selected = secondPeriodParameters();
    for (const bool reset : {false, true}) {
        const auto background = std::make_shared<uml::audio::AudioBackground>();
        Heard heard(*background);
        Fixture fixture(background);
        prepareStream(fixture, selected);
        command(fixture, protocol::Request::pcmStart);
        play(fixture, selected.periodBytes, 0);
        runFor(fixture, 500ms);
        command(fixture, protocol::Request::pcmStop);
        if (reset)
            fixture.device->reset();
        else
            command(fixture, protocol::Request::pcmRelease);
        prepareStream(fixture, selected);
        command(fixture, protocol::Request::pcmStart);
        // The second of silence the period gave is kept by a release and
        // gone with a reset; the half second it still covered is neither's.
        const auto left = reset ? 60s : 59s;
        runFor(fixture, left - 100ms);
        require(silenceEvents(heard).empty());
        runFor(fixture, 200ms);
        require(silenceEvents(heard) == std::vector {ActivityEvent::silent});
    }
}

/* A hold that came and went before the device was called again, right after
 * a start, costs the time since the start and not the time before the stop
 * the stream was started from. */
void aHoldRightAfterAStartCostsOnlyTheTimeSinceTheStart()
{
    const auto selected = secondPeriodParameters();
    const auto background = std::make_shared<uml::audio::AudioBackground>();
    Heard heard(*background);
    Fixture fixture(background);
    prepareStream(fixture, selected);
    command(fixture, protocol::Request::pcmStart);
    play(fixture, selected.periodBytes, 0);
    runFor(fixture, 100ms);
    command(fixture, protocol::Request::pcmStop);
    fixture.clock->time += 10s;
    command(fixture, protocol::Request::pcmStart);
    const auto start = fixture.clock->time;
    require(background->beginHold());
    background->endHold();
    fixture.clock->time += 1s;
    refusedRequest(fixture);
    // The 900 milliseconds the period still covers, the second of the hold
    // they wait through, and the 59 seconds of the minute.
    runFor(fixture, 59s);
    require(silenceEvents(heard).empty());
    runFor(fixture, 1s);
    require(silenceEvents(heard) == std::vector {ActivityEvent::silent});
    require(fixture.clock->time == start + 61s);
}

/* An audible period leaves nothing of the tally: not the silent frames, and
 * not the part of a frame the idle time before it had left over. Fifteen
 * microseconds of idle time are 0.72 of a frame; after a second-long audible
 * period, the minute is silence that ends 59.99999 seconds after the period's
 * cover, ten microseconds short of it, and so is no silence at all. The
 * period is given to a running stream, or to one that only prepared. */
void anAudiblePeriodLeavesNothingOfTheTally()
{
    const auto selected = secondPeriodParameters();
    for (const bool prepared : {false, true}) {
        const auto background = std::make_shared<uml::audio::AudioBackground>();
        Heard heard(*background);
        Fixture fixture(background);
        prepareStream(fixture, selected);
        command(fixture, protocol::Request::pcmStart);
        fixture.clock->time += 15us;
        if (prepared) {
            // The stop counts the 15 microseconds, and a new stream takes
            // the period before it starts.
            command(fixture, protocol::Request::pcmStop);
            command(fixture, protocol::Request::pcmRelease);
            prepareStream(fixture, selected);
            play(fixture, selected.periodBytes, 0x01);
            command(fixture, protocol::Request::pcmStart);
        } else {
            play(fixture, selected.periodBytes, 0x01);
        }
        // The second the period covers, and the silence short of a minute.
        runFor(fixture, 1s + 59s + 999990us);
        require(silenceEvents(heard).empty());
        play(fixture, selected.periodBytes, 0x01);
        require(silenceEvents(heard).empty());
    }
}

/* Time shorter than a frame is carried, not dropped: a guest that stops and
 * starts the stream, or hands in a period of one frame, at intervals shorter
 * than a frame of the output's time cannot postpone the minute without bound.
 * Both begin ten milliseconds, 480 frames, short of it. */
void idleTimeShorterThanAFrameIsNeverLost()
{
    const auto nearTheMinute = [](Fixture& fixture,
                                   const protocol::PcmSetParameters& chosen) {
        prepareStream(fixture, chosen);
        command(fixture, protocol::Request::pcmStart);
        runFor(fixture, 59s + 990ms);
    };
    {
        // Ten microseconds are 0.48 of a frame.
        const auto background = std::make_shared<uml::audio::AudioBackground>();
        Heard heard(*background);
        Fixture fixture(background);
        nearTheMinute(fixture, parameters());
        for (int cycle = 0; cycle < 999; ++cycle) {
            fixture.clock->time += 10us;
            command(fixture, protocol::Request::pcmStop);
            command(fixture, protocol::Request::pcmStart);
        }
        require(silenceEvents(heard).empty());
        fixture.clock->time += 10us;
        command(fixture, protocol::Request::pcmStop);
        require(silenceEvents(heard) == std::vector {ActivityEvent::silent});
    }
    {
        // A period of one frame every 100 microseconds is 4.8 frames of the
        // stream's time, one of them given.
        auto chosen = parameters();
        chosen.periodBytes = protocol::frameBytes;
        chosen.bufferBytes = 4 * protocol::frameBytes;
        const auto background = std::make_shared<uml::audio::AudioBackground>();
        Heard heard(*background);
        Fixture fixture(background);
        nearTheMinute(fixture, chosen);
        for (int cycle = 0; cycle < 99; ++cycle) {
            fixture.clock->time += 100us;
            play(fixture, chosen.periodBytes, 0);
        }
        require(silenceEvents(heard).empty());
        fixture.clock->time += 100us;
        play(fixture, chosen.periodBytes, 0);
        require(silenceEvents(heard) == std::vector {ActivityEvent::silent});
    }
    {
        // A device reset ends the carry with the count: a new stream's
        // minute is sixty seconds from its start, to the nanosecond.
        const auto background = std::make_shared<uml::audio::AudioBackground>();
        Fixture fixture(background);
        prepareStream(fixture, parameters());
        command(fixture, protocol::Request::pcmStart);
        fixture.clock->time += 100us;
        command(fixture, protocol::Request::pcmStop);
        fixture.device->reset();
        prepareStream(fixture, parameters());
        command(fixture, protocol::Request::pcmStart);
        require(fixture.clock->armed &&
                *fixture.clock->armed == fixture.clock->time + 60s);
    }
}

/* The minute's deadline is not asked for while the host holds the guest:
 * nothing counts then, so a deadline a frame ahead would only wake the sound
 * thread again and again. Ending the hold wakes the device. */
void aHoldAsksNoDeadlineForTheMinute()
{
    const auto background = std::make_shared<uml::audio::AudioBackground>();
    Heard heard(*background);
    Fixture fixture(background);
    prepareStream(fixture, parameters());
    command(fixture, protocol::Request::pcmStart);
    // One frame, and less, short of the minute.
    runFor(fixture, 60s - 20us);
    require(background->beginHold());
    runFor(fixture, 0ns);
    require(silenceEvents(heard).empty());
    require(!fixture.clock->armed);
    const auto drains = fixture.clock->drainCount;
    runFor(fixture, 1s);
    require(fixture.clock->drainCount == drains);
    require(!fixture.clock->armed);
    require(silenceEvents(heard).empty());
    background->endHold();
    runFor(fixture, 1ms);
    require(silenceEvents(heard) == std::vector {ActivityEvent::silent});
}

/* The minute ends at its own deadline when nothing calls the device: the
 * clock wakes it, and nothing else does. The device is served as production
 * serves it, when the clock's deadline has come or the clock was notified,
 * after silent periods, after gaps between periods, after a stop and after
 * periods handed in while the stream only prepared. */
void theMinuteEndsAtItsOwnDeadlineWhenNothingCallsTheDevice()
{
    const auto selected = parameters();
    const auto periodBytes = selected.periodBytes;
    const std::uint64_t periodFrames = periodBytes / protocol::frameBytes;
    const auto periodsIn = [&](std::uint64_t seconds) {
        return seconds * protocol::sampleRate / periodFrames;
    };
    // What a buffer of four periods covers after the last of them.
    const auto covered = 4 * timeOfFrames(periodFrames);
    {
        // Twenty seconds of silent periods in a burst, and then nothing.
        const auto background = std::make_shared<uml::audio::AudioBackground>();
        Heard heard(*background);
        Fixture fixture(background);
        prepareStream(fixture, selected);
        command(fixture, protocol::Request::pcmStart);
        for (std::uint64_t index = 0; index < periodsIn(20); ++index)
            play(fixture, periodBytes, 0);
        runFor(fixture, 40s + covered - 2ms);
        require(silenceEvents(heard).empty());
        runFor(fixture, 4ms);
        require(silenceEvents(heard) == std::vector {ActivityEvent::silent});
    }
    {
        // A period and a second, fifty-nine times.
        const auto background = std::make_shared<uml::audio::AudioBackground>();
        Heard heard(*background);
        Fixture fixture(background);
        prepareStream(fixture, selected);
        command(fixture, protocol::Request::pcmStart);
        for (int cycle = 0; cycle < 59; ++cycle) {
            play(fixture, periodBytes, 0);
            runFor(fixture, 1s);
        }
        require(silenceEvents(heard).empty());
        // The sixtieth second ends the minute, between two periods, and the
        // first wake on the deadline the device asked for finds it ended.
        require(fixture.clock->armed.has_value());
        const auto deadline = *fixture.clock->armed;
        require(deadline > fixture.clock->time + 900ms &&
                deadline < fixture.clock->time + 1100ms);
        runFor(fixture, deadline - fixture.clock->time - 1us);
        require(silenceEvents(heard).empty());
        runFor(fixture, 1us);
        require(silenceEvents(heard) == std::vector {ActivityEvent::silent});
    }
    {
        // Thirty seconds of silent periods, a stop, and a start long after.
        const auto background = std::make_shared<uml::audio::AudioBackground>();
        Heard heard(*background);
        Fixture fixture(background);
        prepareStream(fixture, selected);
        command(fixture, protocol::Request::pcmStart);
        for (std::uint64_t index = 0; index < periodsIn(30); ++index)
            play(fixture, periodBytes, 0);
        command(fixture, protocol::Request::pcmStop);
        fixture.clock->time += 5s;
        command(fixture, protocol::Request::pcmStart);
        runFor(fixture, 30s + covered - 2ms);
        require(silenceEvents(heard).empty());
        runFor(fixture, 4ms);
        require(silenceEvents(heard) == std::vector {ActivityEvent::silent});
    }
    {
        // Twenty seconds of silent periods handed in while the stream only
        // prepared, and a start.
        const auto background = std::make_shared<uml::audio::AudioBackground>();
        Heard heard(*background);
        Fixture fixture(background);
        prepareStream(fixture, selected);
        for (std::uint64_t index = 0; index < periodsIn(20); ++index)
            play(fixture, periodBytes, 0);
        fixture.clock->time += 5s;
        command(fixture, protocol::Request::pcmStart);
        runFor(fixture, 40s + covered - 2ms);
        require(silenceEvents(heard).empty());
        runFor(fixture, 4ms);
        require(silenceEvents(heard) == std::vector {ActivityEvent::silent});
    }
}

/* The minute's deadline and the capture stream's ticks share the clock, and
 * each comes on time: the minute falls a millisecond after a tick, and SILENT
 * does not wait for the next one. */
void theMinutesDeadlineAndTheCaptureTickBothComeOnTime()
{
    const auto background = std::make_shared<uml::audio::AudioBackground>();
    Heard heard(*background);
    Fixture fixture(background);
    prepareStream(fixture, parameters());
    prepareCapture(fixture, captureParameters());
    const auto base = fixture.clock->time;
    require(captureControl(fixture, protocol::Request::pcmStart) ==
            protocol::Status::ok);
    runFor(fixture, 1ms);
    command(fixture, protocol::Request::pcmStart);
    // The capture ticks fall at multiples of five milliseconds from `base`;
    // the minute ends a millisecond after the tick that is sixty seconds in.
    runFor(fixture, 60s - 100us);
    require(silenceEvents(heard).empty());
    runFor(fixture, 300us);
    require(silenceEvents(heard) == std::vector {ActivityEvent::silent});
    require(fixture.clock->armed && *fixture.clock->armed == base + 60s + 5ms);
}

/* A stream that was started and is handed no period reaches SILENT a minute
 * after the start, on the host's clock, in every mode of the output; the one
 * deadline the device asks of the clock is that minute's end. */
void aRunningStreamThatIsGivenNothingReachesSilentAtTheMinute()
{
    for (const auto mode : {uml::audio::BackgroundMode::front,
             uml::audio::BackgroundMode::paused,
             uml::audio::BackgroundMode::media}) {
        const auto background = std::make_shared<uml::audio::AudioBackground>();
        background->setMode(mode);
        Heard heard(*background);
        Fixture fixture(background);
        prepareStream(fixture, parameters());
        command(fixture, protocol::Request::pcmStart);
        const auto start = fixture.clock->time;
        heard.events.clear();
        require(fixture.clock->armed && *fixture.clock->armed == start + 60s);

        passTime(fixture, 59s + 999ms);
        require(heard.events.empty());
        require(published(*background) ==
            std::pair(ActivityEvent::started, ActivityEvent::sound));
        passTime(fixture, 1ms);
        require(heard.is({ActivityEvent::silent}));
        require(published(*background) ==
            std::pair(ActivityEvent::started, ActivityEvent::silent));

        // It is said once, and the clock has nothing left to wake the device
        // for.
        passTime(fixture, 10min);
        require(heard.is({ActivityEvent::silent}));
        require(!fixture.clock->armed);
    }
}

/* The sound that follows the drained silence is published once, and the
 * count starts over from it. */
void anAudiblePeriodAfterTheDrainedSilencePublishesSoundOnce()
{
    const auto background = std::make_shared<uml::audio::AudioBackground>();
    Heard heard(*background);
    Fixture fixture(background);
    const auto periodBytes = parameters().periodBytes;
    prepareStream(fixture, parameters());
    command(fixture, protocol::Request::pcmStart);
    passTime(fixture, 60s);
    require(silenceEvents(heard) == std::vector {ActivityEvent::silent});

    // The period is handed in and not yet played: the minute's deadline is
    // back on the clock at once, whatever the output does next.
    const auto id = handIn(fixture, periodBytes, 0x01);
    require(silenceEvents(heard) ==
        (std::vector {ActivityEvent::silent, ActivityEvent::sound}));
    require(published(*background) ==
        std::pair(ActivityEvent::started, ActivityEvent::sound));
    require(fixture.clock->armed.has_value());
    fixture.sink->completions.push_back({.requestId = id});
    (void)serve(fixture);
    play(fixture, periodBytes, 0x01);
    require(silenceEvents(heard).size() == 2);

    // The silence that follows is a whole minute, said once.
    passTime(fixture, 59s);
    require(silenceEvents(heard).size() == 2);
    passTime(fixture, 2s);
    require(silenceEvents(heard) ==
        (std::vector {ActivityEvent::silent, ActivityEvent::sound,
            ActivityEvent::silent}));
    passTime(fixture, 5min);
    require(silenceEvents(heard).size() == 3);
}

/* Stopping and starting a stream does not restart the count: the time the
 * stream ran counts at the stop, and the time it did not run counts for
 * nothing. */
void stopAndStartCyclesCannotPostponeTheDrain()
{
    const auto background = std::make_shared<uml::audio::AudioBackground>();
    Heard heard(*background);
    Fixture fixture(background);
    prepareStream(fixture, parameters());
    // Nine runs of six seconds, each ended by a stop that nobody served in
    // between, and an hour with the stream stopped after each.
    for (int cycle = 0; cycle < 9; ++cycle) {
        command(fixture, protocol::Request::pcmStart);
        fixture.clock->time += 6s;
        command(fixture, protocol::Request::pcmStop);
        passTime(fixture, 1h);
        require(silenceEvents(heard).empty());
        require(!fixture.clock->armed);
    }
    // The tenth run reaches the minute at its stop, before the stop is said.
    command(fixture, protocol::Request::pcmStart);
    fixture.clock->time += 6s + 1ms;
    heard.events.clear();
    command(fixture, protocol::Request::pcmStop);
    require(heard.is({ActivityEvent::silent, ActivityEvent::stopped}));
    require(published(*background) ==
        std::pair(ActivityEvent::stopped, ActivityEvent::silent));
}

/* Periods handed in while a stream only prepared add to the count when they
 * are silent; the time it waits to start counts for nothing; and a release
 * between streams restarts nothing. */
void aPreparedStreamCannotPostponeTheDrain()
{
    const auto background = std::make_shared<uml::audio::AudioBackground>();
    Heard heard(*background);
    Fixture fixture(background);
    const auto periodBytes = parameters().periodBytes;
    prepareStream(fixture, parameters());
    command(fixture, protocol::Request::pcmStart);
    passTime(fixture, 59s);
    command(fixture, protocol::Request::pcmStop);
    command(fixture, protocol::Request::pcmRelease);

    prepareStream(fixture, parameters());
    for (int index = 0; index < 100; ++index)
        play(fixture, periodBytes, 0);
    passTime(fixture, 1h);
    require(silenceEvents(heard).empty());
    require(!fixture.clock->armed);
    command(fixture, protocol::Request::pcmStart);
    require(silenceEvents(heard).empty());

    // A minute less the 59 seconds and the hundred periods is what is left,
    // counted from the periods' own time after the start.
    heard.events.clear();
    passTime(fixture, 450ms);
    require(heard.events.empty());
    passTime(fixture, 50ms);
    require(heard.is({ActivityEvent::silent}));
}

/* The time a stream is stopped or released does not count. */
void timeWhileStoppedOrReleasedDoesNotCount()
{
    const auto background = std::make_shared<uml::audio::AudioBackground>();
    Heard heard(*background);
    Fixture fixture(background);
    prepareStream(fixture, parameters());
    command(fixture, protocol::Request::pcmStart);
    passTime(fixture, 30s);
    command(fixture, protocol::Request::pcmStop);
    passTime(fixture, 2h);
    require(silenceEvents(heard).empty());
    require(!fixture.clock->armed);
    command(fixture, protocol::Request::pcmRelease);
    passTime(fixture, 2h);
    require(silenceEvents(heard).empty());
    require(!fixture.clock->armed);

    prepareStream(fixture, parameters());
    passTime(fixture, 2h);
    require(silenceEvents(heard).empty());
    command(fixture, protocol::Request::pcmStart);
    passTime(fixture, 29s);
    require(silenceEvents(heard).empty());
    passTime(fixture, 1100ms);
    require(silenceEvents(heard) == std::vector {ActivityEvent::silent});
}

/* Silent periods given and time with nothing given add up to the same
 * minute, each frame once. */
void silentPeriodsAndGapsAddUpToTheMinute()
{
    const auto periodBytes = parameters().periodBytes;
    const std::uint64_t periodFrames = periodBytes / protocol::frameBytes;
    {
        // Twenty seconds of silence in a burst, and forty of nothing.
        const auto background = std::make_shared<uml::audio::AudioBackground>();
        Heard heard(*background);
        Fixture fixture(background);
        prepareStream(fixture, parameters());
        command(fixture, protocol::Request::pcmStart);
        const auto start = fixture.clock->time;
        for (std::uint64_t index = 0;
             index < 20ULL * protocol::sampleRate / periodFrames; ++index) {
            play(fixture, periodBytes, 0);
        }
        require(silenceEvents(heard).empty());
        // The burst covers what a buffer holds, four periods, and nothing
        // more; the forty seconds start after it.
        const auto covered = timeOfFrames(4 * periodFrames);
        passTime(fixture, 40s - 100ms);
        require(silenceEvents(heard).empty());
        passTime(fixture, 101ms + covered);
        require(silenceEvents(heard) == std::vector {ActivityEvent::silent});
        require(fixture.clock->time >= start + 40s);
    }
    {
        // A period and a gap, a hundred milliseconds in all, six hundred
        // times. A frame counted as given and as time would end it sooner.
        const auto background = std::make_shared<uml::audio::AudioBackground>();
        Heard heard(*background);
        Fixture fixture(background);
        prepareStream(fixture, parameters());
        command(fixture, protocol::Request::pcmStart);
        for (int iteration = 0; iteration < 595; ++iteration) {
            play(fixture, periodBytes, 0);
            passTime(fixture, 100ms);
        }
        require(silenceEvents(heard).empty());
        for (int iteration = 595; iteration < 605; ++iteration) {
            play(fixture, periodBytes, 0);
            passTime(fixture, 100ms);
        }
        require(silenceEvents(heard) == std::vector {ActivityEvent::silent});
    }
}

/* A stream the guest feeds at the rate of audio has no time with nothing
 * given: the minute is its silent frames, once, not its frames and its
 * time. */
void aStreamFedInRealTimeIsNotCountedTwice()
{
    const auto background = std::make_shared<uml::audio::AudioBackground>();
    Heard heard(*background);
    Fixture fixture(background);
    const auto periodBytes = parameters().periodBytes;
    const std::uint64_t periodFrames = periodBytes / protocol::frameBytes;
    const std::uint64_t periods = uml::audio::silenceFrames / periodFrames;
    prepareStream(fixture, parameters());
    command(fixture, protocol::Request::pcmStart);
    heard.events.clear();
    for (std::uint64_t index = 0; index + 50 < periods; ++index) {
        play(fixture, periodBytes, 0);
        fixture.clock->time += timeOfFrames(periodFrames);
    }
    require(silenceEvents(heard).empty());
    for (std::uint64_t index = periods - 50; index < periods + 10; ++index) {
        play(fixture, periodBytes, 0);
        fixture.clock->time += timeOfFrames(periodFrames);
    }
    require(silenceEvents(heard) == std::vector {ActivityEvent::silent});
}

/* A guest that hands in periods faster than the stream plays them has no more
 * of the stream's time covered than its buffer holds, so a burst cannot buy
 * the idle time that follows it. */
void aBurstOfPeriodsBuysNoMoreTimeThanTheBuffer()
{
    const auto background = std::make_shared<uml::audio::AudioBackground>();
    Heard heard(*background);
    Fixture fixture(background);
    const auto periodBytes = parameters().periodBytes;
    prepareStream(fixture, parameters());
    command(fixture, protocol::Request::pcmStart);
    // 26 and two thirds of a second of silence, all at one instant.
    for (std::uint64_t index = 0; index < 5000; ++index)
        play(fixture, periodBytes, 0);
    require(silenceEvents(heard).empty());
    // 33 and a third seconds are left of the minute: with the buffer's four
    // periods covered, they run out a few milliseconds after that.
    passTime(fixture, 33s + 300ms);
    require(silenceEvents(heard).empty());
    passTime(fixture, 100ms);
    require(silenceEvents(heard) == std::vector {ActivityEvent::silent});
}

/* Periods handed in while the stream only prepared cover the stream's time
 * from its start, up to its buffer. */
void aPreparedPeriodCoversTheTimeAfterTheStart()
{
    const auto background = std::make_shared<uml::audio::AudioBackground>();
    Heard heard(*background);
    Fixture fixture(background);
    const auto periodBytes = parameters().periodBytes;
    prepareStream(fixture, parameters());
    for (int index = 0; index < 3; ++index)
        play(fixture, periodBytes, 0x01);
    command(fixture, protocol::Request::pcmStart);
    heard.events.clear();
    passTime(fixture, 60s);
    require(heard.events.empty());
    passTime(fixture, 20ms);
    require(heard.is({ActivityEvent::silent}));
}

/* A period that is malformed, too small, or for another stream is refused,
 * and gives the count nothing: the minute still ends at the minute. */
void malformedAndTinyPeriodsCannotPostponeTheDrain()
{
    const auto background = std::make_shared<uml::audio::AudioBackground>();
    Heard heard(*background);
    Fixture fixture(background);
    const auto periodBytes = parameters().periodBytes;
    prepareStream(fixture, parameters());
    command(fixture, protocol::Request::pcmStart);
    heard.events.clear();

    const auto refused = [&](std::vector<std::uint8_t> request) {
        const auto result = fixture.device->processQueue(
            protocol::transmitQueue, 9000, request,
            sizeof(protocol::PcmStatus));
        require(result.action != uml::virtio::VhostUserQueueAction::defer);
    };
    const protocol::PcmTransfer other {.streamId = protocol::inputStreamId};
    auto otherStream = bytes(other);
    otherStream.resize(otherStream.size() + periodBytes, 0x7f);
    for (int index = 0; index < 12; ++index) {
        refused(periodOf(periodBytes - 4, 0x7f));
        refused(periodOf(4, 0x7f));
        refused(std::vector<std::uint8_t>(3, 0xff));
        refused(otherStream);
        if (index + 1 < 12) {
            passTime(fixture, 5s);
            require(heard.events.empty());
        }
    }
    passTime(fixture, 5s);
    require(heard.is({ActivityEvent::silent}));
}

/* The host's hold on the guest, which stops it for as long as the host
 * pleases, is not time the guest had nothing to give. */
void aHoldDoesNotCountAsTimeWithNothingGiven()
{
    {
        const auto background = std::make_shared<uml::audio::AudioBackground>();
        Heard heard(*background);
        Fixture fixture(background);
        prepareStream(fixture, parameters());
        command(fixture, protocol::Request::pcmStart);
        // Nothing serves the device for the thirty seconds before the hold,
        // so the count that finds the hold has them to count.
        runFor(fixture, 30s);
        require(background->beginHold());
        runFor(fixture, 0ns);
        fixture.clock->time += 10min;
        background->endHold();
        runFor(fixture, 1ms);
        require(silenceEvents(heard).empty());
        // The thirty seconds before the hold and the thirty after it.
        runFor(fixture, 29s);
        require(silenceEvents(heard).empty());
        runFor(fixture, 1100ms);
        require(silenceEvents(heard) == std::vector {ActivityEvent::silent});
    }
    {
        // A hold that began and ended with the device never called in it:
        // the count before it, at thirty seconds, is all the device knew.
        const auto background = std::make_shared<uml::audio::AudioBackground>();
        Heard heard(*background);
        Fixture fixture(background);
        prepareStream(fixture, parameters());
        command(fixture, protocol::Request::pcmStart);
        passTime(fixture, 30s);
        require(background->beginHold());
        background->endHold();
        passTime(fixture, 10min);
        require(silenceEvents(heard).empty());
        passTime(fixture, 29s);
        require(silenceEvents(heard).empty());
        passTime(fixture, 1100ms);
        require(silenceEvents(heard) == std::vector {ActivityEvent::silent});
    }
}

/* Nothing is said after the stream or the device ends, and the clock holds no
 * deadline of the device's once it is gone. */
void nothingIsSaidAfterAReleaseOrAResetOrWhenTheDeviceIsGone()
{
    {
        const auto background = std::make_shared<uml::audio::AudioBackground>();
        Heard heard(*background);
        Fixture fixture(background);
        prepareStream(fixture, parameters());
        command(fixture, protocol::Request::pcmStart);
        passTime(fixture, 30s);
        command(fixture, protocol::Request::pcmStop);
        command(fixture, protocol::Request::pcmRelease);
        passTime(fixture, 10min);
        require(silenceEvents(heard).empty());
        require(!fixture.clock->armed);
    }
    {
        const auto background = std::make_shared<uml::audio::AudioBackground>();
        Heard heard(*background);
        Fixture fixture(background);
        prepareStream(fixture, parameters());
        command(fixture, protocol::Request::pcmStart);
        passTime(fixture, 30s);
        fixture.device->reset();
        passTime(fixture, 10min);
        require(silenceEvents(heard).empty());
        require(!fixture.clock->armed);
        // The count starts over at the reset: a whole minute again.
        prepareStream(fixture, parameters());
        command(fixture, protocol::Request::pcmStart);
        passTime(fixture, 59s);
        require(silenceEvents(heard).empty());
        passTime(fixture, 1100ms);
        require(silenceEvents(heard) == std::vector {ActivityEvent::silent});
    }
    {
        const auto background = std::make_shared<uml::audio::AudioBackground>();
        Fixture fixture(background);
        prepareStream(fixture, parameters());
        command(fixture, protocol::Request::pcmStart);
        require(fixture.clock->armed.has_value());
        fixture.device.reset();
        require(!fixture.clock->armed);
    }
}

/* A device with no hub says nothing and asks nothing of the clock. */
void aDeviceWithoutABackgroundAsksNoDeadlineForTheSilence()
{
    Fixture fixture;
    prepareStream(fixture, parameters());
    command(fixture, protocol::Request::pcmStart);
    require(!fixture.clock->armed);
    passTime(fixture, 10min);
    require(!fixture.clock->armed);
}

/* The minute's deadline is the clock's one deadline: a paced period that falls
 * due sooner takes it, and it returns when that period is served. */
void theMinutesDeadlineYieldsToPacingAndComesBack()
{
    const auto background = std::make_shared<uml::audio::AudioBackground>();
    Heard heard(*background);
    Fixture fixture(background);
    prepareStream(fixture, parameters());
    fixture.sink->enqueueResult = uml::audio::PlaybackEnqueueResult::discarded;
    command(fixture, protocol::Request::pcmStart);
    const auto start = fixture.clock->time;
    (void)handIn(fixture, parameters().periodBytes, 0x01);
    const auto period = timeOfFrames(
        parameters().periodBytes / protocol::frameBytes);
    require(fixture.clock->armed && *fixture.clock->armed == start + period);
    passTime(fixture, period);
    require(fixture.clock->armed &&
        *fixture.clock->armed > fixture.clock->time + 59s);
    passTime(fixture, 61s);
    require(silenceEvents(heard) == std::vector {ActivityEvent::silent});
}

} // namespace

/* UML_TEST_ONLY=<name> runs one test, to see that a test fails without the
 * code it checks. */

// ---- The second playback stream ---------------------------------------------

/* The sink of a playback stream: stream 0's, or stream 2's. */
TestSink& sinkOf(Fixture& fixture, std::uint32_t streamId)
{
    require(streamId == protocol::streamId ||
            streamId == protocol::secondStreamId);
    return streamId == protocol::streamId ? *fixture.sink : *fixture.second;
}

protocol::PcmSetParameters parametersOn(std::uint32_t streamId,
    std::uint32_t bufferBytes = 4096, std::uint32_t periodBytes = 1024)
{
    auto selected = parameters();
    selected.header.streamId = streamId;
    selected.bufferBytes = bufferBytes;
    selected.periodBytes = periodBytes;
    return selected;
}

protocol::PcmHeader commandOn(std::uint32_t streamId, protocol::Request request)
{
    auto header = pcmCommand(request);
    header.streamId = streamId;
    return header;
}

protocol::Status send(
    Fixture& fixture, std::uint32_t streamId, protocol::Request request)
{
    return responseStatus(control(
        *fixture.device, bytes(commandOn(streamId, request))));
}

void drive(Fixture& fixture, std::uint32_t streamId, protocol::Request request)
{
    require(send(fixture, streamId, request) == protocol::Status::ok);
}

void prepareOn(Fixture& fixture, const protocol::PcmSetParameters& selected)
{
    require(responseStatus(control(*fixture.device, bytes(selected))) ==
            protocol::Status::ok);
    drive(fixture, selected.header.streamId, protocol::Request::pcmPrepare);
}

std::vector<std::uint8_t> periodOn(
    std::uint32_t streamId, std::uint32_t periodBytes, std::uint8_t value)
{
    const protocol::PcmTransfer transfer {.streamId = streamId};
    std::vector<std::uint8_t> pcm(periodBytes, value);
    auto request = bytes(transfer);
    request.insert(request.end(), pcm.begin(), pcm.end());
    return request;
}

std::uint64_t handInOn(Fixture& fixture, std::uint32_t streamId,
    std::uint32_t periodBytes, std::uint8_t value)
{
    static std::uint64_t next = 70000;
    const auto id = next++;
    require(fixture.device->processQueue(
                protocol::transmitQueue, id,
                periodOn(streamId, periodBytes, value),
                sizeof(protocol::PcmStatus)).action ==
            uml::virtio::VhostUserQueueAction::defer);
    return id;
}

/* The guest hands a period to a stream, and that stream's output plays it. */
void playOn(Fixture& fixture, std::uint32_t streamId,
    std::uint32_t periodBytes, std::uint8_t value)
{
    const auto id = handInOn(fixture, streamId, periodBytes, value);
    sinkOf(fixture, streamId).completions.push_back({.requestId = id});
    const auto completed = serve(fixture);
    require(completed.size() == 1 && completed[0].first == id);
}

/* The device advertises a second playback stream after the capture stream, so
 * that the ids of the first two stay where a guest that knows only them
 * expects them. */
void advertisesASecondPlaybackStreamAfterTheCaptureStream()
{
    Fixture fixture;
    const auto configuration = fixture.device->configuration();
    // The configuration is the same four words as before, with one more
    // stream: jacks, streams, channel maps, controls.
    require(configuration ==
            bytes(protocol::Configuration {
                .jacks = 0, .streams = 3, .channelMaps = 2, .controls = 0}));

    protocol::QueryInfo query {
        .header = {
            .code = static_cast<std::uint32_t>(protocol::Request::pcmInfo),
        },
        .startId = 0,
        .count = 3,
        .size = sizeof(protocol::PcmInfo),
    };
    const auto result = control(*fixture.device, bytes(query));
    require(responseStatus(result) == protocol::Status::ok);
    require(result.response.size() ==
            sizeof(protocol::Header) + 3 * sizeof(protocol::PcmInfo));
    const auto at = [&](std::size_t index) {
        return load<protocol::PcmInfo>(result.response,
            sizeof(protocol::Header) + index * sizeof(protocol::PcmInfo));
    };
    require(at(0).direction == protocol::Direction::output);
    require(at(1).direction == protocol::Direction::input);
    require(at(2).direction == protocol::Direction::output);
    // The second stream is the first one's twin in the same function group,
    // which is what makes it a second substream of PCM device 0.
    require(bytes(at(2)) == bytes(at(0)));
    require(at(2).header.functionGroupNodeId == 0);

    // Stream 3 does not exist.
    query.startId = 3;
    query.count = 1;
    require(responseStatus(control(*fixture.device, bytes(query))) ==
            protocol::Status::badMessage);
    // A command naming it is refused without touching a sink.
    require(send(fixture, 3, protocol::Request::pcmPrepare) ==
            protocol::Status::badMessage);
    require(fixture.sink->prepareCount == 0 && fixture.second->prepareCount == 0);

    // One channel map per direction still serves both playback streams.
    const protocol::QueryInfo maps {
        .header = {
            .code = static_cast<std::uint32_t>(
                protocol::Request::channelMapInfo),
        },
        .startId = 0,
        .count = 3,
        .size = sizeof(protocol::ChannelMapInfo),
    };
    require(responseStatus(control(*fixture.device, bytes(maps))) ==
            protocol::Status::badMessage);
}

/* Each playback stream has its parameters, its state and its output, and a
 * transfer goes to the output of the stream it names. */
void theStreamsNegotiateStartAndStopApartFromEachOther()
{
    Fixture fixture;
    const auto first = parametersOn(protocol::streamId, 4096, 1024);
    const auto second = parametersOn(protocol::secondStreamId, 16384, 4096);
    prepareOn(fixture, second);
    require(fixture.second->configureCount == 1 && fixture.sink->configureCount == 0);
    require(fixture.second->configured.bufferBytes == 16384 &&
            fixture.second->configured.periodBytes == 4096);
    prepareOn(fixture, first);
    require(fixture.sink->configured.bufferBytes == 4096 &&
            fixture.sink->configured.periodBytes == 1024);
    require(fixture.second->configured.periodBytes == 4096);

    drive(fixture, protocol::secondStreamId, protocol::Request::pcmStart);
    require(fixture.second->startCount == 1 && fixture.sink->startCount == 0);
    drive(fixture, protocol::streamId, protocol::Request::pcmStart);
    require(fixture.sink->startCount == 1);

    // A period's size is its own stream's: a first stream's period is not
    // taken by the second.
    require(fixture.device->processQueue(
                protocol::transmitQueue, 1,
                periodOn(protocol::secondStreamId, 1024, 1),
                sizeof(protocol::PcmStatus)).action ==
            uml::virtio::VhostUserQueueAction::complete);
    const auto firstRequest = handInOn(fixture, protocol::streamId, 1024, 0x11);
    require(fixture.sink->enqueuedRequest == firstRequest &&
            fixture.second->enqueuedRequest == 0);
    const auto secondRequest =
        handInOn(fixture, protocol::secondStreamId, 4096, 0x22);
    require(fixture.second->enqueuedRequest == secondRequest &&
            fixture.sink->enqueuedRequest == firstRequest);
    require(fixture.second->enqueued.size() == 4096 &&
            fixture.second->enqueued[0] == 0x22);

    // Each output completes its own period with its own latency.
    fixture.second->completions.push_back(
        {.requestId = secondRequest, .latencyBytes = 7680});
    fixture.sink->completions.push_back(
        {.requestId = firstRequest, .latencyBytes = 1024});
    const auto completed = serve(fixture);
    require(completed.size() == 2);
    for (const auto& [id, status] : completed) {
        require(status.status == protocol::Status::ok);
        require(status.latencyBytes == (id == secondRequest ? 7680U : 1024U));
    }

    // Stopping one leaves the other running: it still takes periods.
    drive(fixture, protocol::streamId, protocol::Request::pcmStop);
    require(fixture.sink->stopCount == 1 && fixture.second->stopCount == 0);
    require(send(fixture, protocol::streamId, protocol::Request::pcmStop) ==
            protocol::Status::ioError);
    playOn(fixture, protocol::secondStreamId, 4096, 0x23);
    drive(fixture, protocol::secondStreamId, protocol::Request::pcmStop);
    require(fixture.second->stopCount == 1);
}

/* The guest's output goes to standby, and releases its stream, while the media
 * stream plays: nothing of the one touches the other. */
void aStreamStandsByWhileTheOtherPlays()
{
    Fixture fixture;
    const auto first = parametersOn(protocol::streamId);
    const auto second = parametersOn(protocol::secondStreamId, 16384, 4096);
    prepareOn(fixture, first);
    prepareOn(fixture, second);
    drive(fixture, protocol::streamId, protocol::Request::pcmStart);
    drive(fixture, protocol::secondStreamId, protocol::Request::pcmStart);
    playOn(fixture, protocol::streamId, 1024, 0x11);

    // A period of the second stream is queued with its output.
    const auto queued = handInOn(fixture, protocol::secondStreamId, 4096, 0x22);
    // The first stream goes to standby: stop, release, and then new
    // parameters, which the second stream's queued period does not hold up.
    drive(fixture, protocol::streamId, protocol::Request::pcmStop);
    drive(fixture, protocol::streamId, protocol::Request::pcmRelease);
    require(responseStatus(control(*fixture.device, bytes(first))) ==
            protocol::Status::ok);
    require(fixture.sink->releaseCount == 1 && fixture.second->releaseCount == 0);
    require(fixture.second->stopCount == 0 && fixture.second->resetCount == 0);
    // The second stream's own parameters are refused while its period is
    // queued, as the stream's, and not the first's.
    require(responseStatus(control(*fixture.device,
                bytes(parametersOn(protocol::secondStreamId, 16384, 4096)))) ==
            protocol::Status::ioError);
    fixture.second->completions.push_back({.requestId = queued});
    const auto completed = serve(fixture);
    require(completed.size() == 1 && completed[0].first == queued);
    // It plays on, and the first stream starts again beside it.
    playOn(fixture, protocol::secondStreamId, 4096, 0x24);
    drive(fixture, protocol::streamId, protocol::Request::pcmPrepare);
    drive(fixture, protocol::streamId, protocol::Request::pcmStart);
    playOn(fixture, protocol::streamId, 1024, 0x12);
    playOn(fixture, protocol::secondStreamId, 4096, 0x25);
}

/* A device reset ends both streams, and tells both outputs. */
void aResetEndsBothStreams()
{
    Fixture fixture;
    prepareOn(fixture, parametersOn(protocol::streamId));
    prepareOn(fixture, parametersOn(protocol::secondStreamId));
    drive(fixture, protocol::secondStreamId, protocol::Request::pcmStart);
    fixture.device->reset();
    require(fixture.sink->resetCount == 1 && fixture.second->resetCount == 1);
    // Both are unconfigured again.
    require(send(fixture, protocol::streamId, protocol::Request::pcmStart) ==
            protocol::Status::ioError);
    require(send(fixture, protocol::secondStreamId, protocol::Request::pcmStart) ==
            protocol::Status::ioError);
    require(fixture.device->processQueue(
                protocol::transmitQueue, 3,
                periodOn(protocol::secondStreamId, 1024, 1),
                sizeof(protocol::PcmStatus)).action ==
            uml::virtio::VhostUserQueueAction::complete);
}

/* With both outputs unable to play, each stream is paced on the clock at its
 * own period, and a stream's release returns only its own periods. */
void eachStreamIsPacedAtItsOwnPeriod()
{
    Fixture fixture;
    const auto first = parametersOn(protocol::streamId, 3840, 960);
    const auto second = parametersOn(protocol::secondStreamId, 15360, 3840);
    prepareOn(fixture, first);
    prepareOn(fixture, second);
    fixture.sink->enqueueResult = uml::audio::PlaybackEnqueueResult::discarded;
    fixture.second->enqueueResult = uml::audio::PlaybackEnqueueResult::discarded;
    drive(fixture, protocol::streamId, protocol::Request::pcmStart);
    drive(fixture, protocol::secondStreamId, protocol::Request::pcmStart);
    const auto start = fixture.clock->time;
    // 5 ms periods on the first stream and 20 ms periods on the second, handed
    // in together.
    const auto a1 = handInOn(fixture, protocol::streamId, 960, 1);
    const auto a2 = handInOn(fixture, protocol::streamId, 960, 1);
    const auto b1 = handInOn(fixture, protocol::secondStreamId, 3840, 1);
    const auto b2 = handInOn(fixture, protocol::secondStreamId, 3840, 1);
    require(fixture.clock->armed && *fixture.clock->armed == start + 5ms);

    fixture.clock->time = start + 5ms;
    auto completed = serve(fixture);
    require(completed.size() == 1 && completed[0].first == a1);
    fixture.clock->time = start + 10ms;
    completed = serve(fixture);
    require(completed.size() == 1 && completed[0].first == a2);
    require(*fixture.clock->armed == start + 20ms);
    fixture.clock->time = start + 20ms;
    completed = serve(fixture);
    require(completed.size() == 1 && completed[0].first == b1);
    fixture.clock->time = start + 40ms;
    completed = serve(fixture);
    require(completed.size() == 1 && completed[0].first == b2);

    // Periods held by both: stopping the first stream stops its clock only.
    const auto c1 = handInOn(fixture, protocol::streamId, 960, 1);
    const auto d1 = handInOn(fixture, protocol::secondStreamId, 3840, 1);
    drive(fixture, protocol::streamId, protocol::Request::pcmStop);
    fixture.clock->time = start + 100ms;
    completed = serve(fixture);
    require(completed.size() == 1 && completed[0].first == d1);
    // A release returns the first stream's period at once, and the second's
    // are not its to return.
    const auto d2 = handInOn(fixture, protocol::secondStreamId, 3840, 1);
    drive(fixture, protocol::streamId, protocol::Request::pcmRelease);
    completed = serve(fixture);
    require(completed.size() == 1 && completed[0].first == c1);
    fixture.clock->time = start + 130ms;
    completed = serve(fixture);
    require(completed.size() == 1 && completed[0].first == d2);
}

/* The output reports started while either stream runs, stopped while one is
 * stopped and none runs, and released when none is left. */
void theOutputIsAsActiveAsItsMostActiveStream()
{
    const auto background = std::make_shared<uml::audio::AudioBackground>();
    Heard heard(*background);
    Fixture fixture(background);
    const auto first = parametersOn(protocol::streamId);
    const auto second = parametersOn(protocol::secondStreamId);
    const auto pair = [&] { return background->activity().stream; };
    prepareOn(fixture, first);
    prepareOn(fixture, second);
    require(heard.events.empty());

    drive(fixture, protocol::secondStreamId, protocol::Request::pcmStart);
    require(heard.is({ActivityEvent::started}) &&
            pair() == ActivityEvent::started);
    // A second running stream is not a new start of the output.
    drive(fixture, protocol::streamId, protocol::Request::pcmStart);
    require(heard.is({ActivityEvent::started}));
    // Nor is the stop of one while the other runs.
    drive(fixture, protocol::secondStreamId, protocol::Request::pcmStop);
    require(heard.is({ActivityEvent::started}) &&
            pair() == ActivityEvent::started);
    drive(fixture, protocol::streamId, protocol::Request::pcmStop);
    require(heard.is({ActivityEvent::started, ActivityEvent::stopped}) &&
            pair() == ActivityEvent::stopped);
    // A stopped stream is still held for a start: releasing the other does not
    // release the output.
    drive(fixture, protocol::streamId, protocol::Request::pcmRelease);
    require(heard.events.size() == 2 && pair() == ActivityEvent::stopped);
    drive(fixture, protocol::secondStreamId, protocol::Request::pcmRelease);
    require(heard.is({ActivityEvent::started, ActivityEvent::stopped,
                ActivityEvent::released}) &&
            pair() == ActivityEvent::released);

    // A reset with both running reports one stop and one release.
    prepareOn(fixture, first);
    prepareOn(fixture, second);
    drive(fixture, protocol::streamId, protocol::Request::pcmStart);
    drive(fixture, protocol::secondStreamId, protocol::Request::pcmStart);
    heard.events.clear();
    fixture.device->reset();
    require(heard.is({ActivityEvent::stopped, ActivityEvent::released}) &&
            pair() == ActivityEvent::released);

    // The first stream alone reports what the one stream always did.
    prepareOn(fixture, first);
    heard.events.clear();
    drive(fixture, protocol::streamId, protocol::Request::pcmStart);
    drive(fixture, protocol::streamId, protocol::Request::pcmStop);
    drive(fixture, protocol::streamId, protocol::Request::pcmRelease);
    require(heard.is({ActivityEvent::started, ActivityEvent::stopped,
        ActivityEvent::released}));
}

/* A minute of silence of one stream is not the output's while the other one
 * plays; the output is silent when the streams that run all have counted it,
 * and any audible period of either ends it. */
void aStreamThatPlaysIsNeverCalledSilentBecauseTheOtherIs()
{
    const auto background = std::make_shared<uml::audio::AudioBackground>();
    Heard heard(*background);
    Fixture fixture(background);
    const auto first = parametersOn(protocol::streamId);
    const auto second = parametersOn(protocol::secondStreamId);
    const std::uint32_t periodBytes = first.periodBytes;
    const std::uint64_t periodsPerMinute =
        uml::audio::silenceFrames / (periodBytes / protocol::frameBytes);
    prepareOn(fixture, first);
    prepareOn(fixture, second);
    drive(fixture, protocol::streamId, protocol::Request::pcmStart);
    drive(fixture, protocol::secondStreamId, protocol::Request::pcmStart);
    heard.events.clear();

    // The first stream plays a minute of silence, and the second keeps
    // giving sound.
    for (std::uint64_t index = 0; index < periodsPerMinute; ++index)
        playOn(fixture, protocol::streamId, periodBytes, 0);
    playOn(fixture, protocol::secondStreamId, periodBytes, 0x30);
    require(silenceEvents(heard).empty());
    // The second one then goes silent for a minute of its own: now the output
    // is silent, once.
    for (std::uint64_t index = 0; index + 1 < periodsPerMinute; ++index)
        playOn(fixture, protocol::secondStreamId, periodBytes, 0);
    require(silenceEvents(heard).empty());
    playOn(fixture, protocol::secondStreamId, periodBytes, 0);
    require(silenceEvents(heard) ==
            std::vector<ActivityEvent> {ActivityEvent::silent});
    require(background->activity().silence == ActivityEvent::silent);
    // More silence of either says nothing; sound on either ends it, once.
    playOn(fixture, protocol::streamId, periodBytes, 0);
    playOn(fixture, protocol::secondStreamId, periodBytes, 0);
    require(silenceEvents(heard).size() == 1);
    playOn(fixture, protocol::streamId, periodBytes, 0x01);
    require(silenceEvents(heard) ==
            (std::vector<ActivityEvent> {
                ActivityEvent::silent, ActivityEvent::sound}));
    playOn(fixture, protocol::secondStreamId, periodBytes, 0x01);
    require(silenceEvents(heard).size() == 2);
    require(background->activity().silence == ActivityEvent::sound);
}

/* The stream that kept the output from being silent stops: what is left is
 * the silence of the stream that still runs. */
void theOutputIsSilentWhenTheStreamThatPlayedStops()
{
    const auto background = std::make_shared<uml::audio::AudioBackground>();
    Heard heard(*background);
    Fixture fixture(background);
    const auto first = parametersOn(protocol::streamId);
    const auto second = parametersOn(protocol::secondStreamId);
    const std::uint32_t periodBytes = first.periodBytes;
    const std::uint64_t periodsPerMinute =
        uml::audio::silenceFrames / (periodBytes / protocol::frameBytes);
    prepareOn(fixture, first);
    prepareOn(fixture, second);
    drive(fixture, protocol::streamId, protocol::Request::pcmStart);
    drive(fixture, protocol::secondStreamId, protocol::Request::pcmStart);
    heard.events.clear();

    playOn(fixture, protocol::streamId, periodBytes, 0x40);
    for (std::uint64_t index = 0; index < periodsPerMinute; ++index)
        playOn(fixture, protocol::secondStreamId, periodBytes, 0);
    require(silenceEvents(heard).empty());
    // The stream that played ends: the silent one is all that runs.
    drive(fixture, protocol::streamId, protocol::Request::pcmStop);
    require(silenceEvents(heard) ==
            std::vector<ActivityEvent> {ActivityEvent::silent});
    require(background->activity().silence == ActivityEvent::silent);

    // The same after a reset, and the release that follows the stop says
    // nothing more.
    fixture.device->reset();
    heard.events.clear();
    prepareOn(fixture, first);
    prepareOn(fixture, second);
    drive(fixture, protocol::streamId, protocol::Request::pcmStart);
    drive(fixture, protocol::secondStreamId, protocol::Request::pcmStart);
    playOn(fixture, protocol::streamId, periodBytes, 0x40);
    for (std::uint64_t index = 0; index < periodsPerMinute; ++index)
        playOn(fixture, protocol::secondStreamId, periodBytes, 0);
    drive(fixture, protocol::streamId, protocol::Request::pcmStop);
    drive(fixture, protocol::streamId, protocol::Request::pcmRelease);
    require(silenceEvents(heard) ==
            std::vector<ActivityEvent> {ActivityEvent::silent});
}

/* A stream that starts while the output is silent joins the silence: only its
 * own audible period ends it. */
void aStreamThatStartsInSilenceJoinsIt()
{
    const auto background = std::make_shared<uml::audio::AudioBackground>();
    Heard heard(*background);
    Fixture fixture(background);
    const auto first = parametersOn(protocol::streamId);
    const auto second = parametersOn(protocol::secondStreamId);
    const std::uint32_t periodBytes = first.periodBytes;
    const std::uint64_t periodsPerMinute =
        uml::audio::silenceFrames / (periodBytes / protocol::frameBytes);
    prepareOn(fixture, first);
    drive(fixture, protocol::streamId, protocol::Request::pcmStart);
    for (std::uint64_t index = 0; index < periodsPerMinute; ++index)
        playOn(fixture, protocol::streamId, periodBytes, 0);
    require(silenceEvents(heard) ==
            std::vector<ActivityEvent> {ActivityEvent::silent});
    drive(fixture, protocol::streamId, protocol::Request::pcmStop);

    // The second stream starts, and gives silence: nothing is said.
    prepareOn(fixture, second);
    drive(fixture, protocol::secondStreamId, protocol::Request::pcmStart);
    playOn(fixture, protocol::secondStreamId, periodBytes, 0);
    require(silenceEvents(heard).size() == 1);
    // Its first audible period is the sound.
    playOn(fixture, protocol::secondStreamId, periodBytes, 0x20);
    require(silenceEvents(heard) ==
            (std::vector<ActivityEvent> {
                ActivityEvent::silent, ActivityEvent::sound}));

    // The same for periods handed in before the start.
    drive(fixture, protocol::secondStreamId, protocol::Request::pcmStop);
    drive(fixture, protocol::secondStreamId, protocol::Request::pcmRelease);
    fixture.device->reset();
    heard.events.clear();
    prepareOn(fixture, first);
    drive(fixture, protocol::streamId, protocol::Request::pcmStart);
    for (std::uint64_t index = 0; index < periodsPerMinute; ++index)
        playOn(fixture, protocol::streamId, periodBytes, 0);
    drive(fixture, protocol::streamId, protocol::Request::pcmStop);
    heard.events.clear();
    prepareOn(fixture, second);
    (void)handInOn(fixture, protocol::secondStreamId, periodBytes, 0);
    (void)handInOn(fixture, protocol::secondStreamId, periodBytes, 0x20);
    require(heard.events.empty());
    drive(fixture, protocol::secondStreamId, protocol::Request::pcmStart);
    require(silenceEvents(heard) ==
            std::vector<ActivityEvent> {ActivityEvent::sound});
}

/* The host's hold is acknowledged only when both outputs are quiet, and an
 * output that does not exist yet is not waited for. */
void aHoldWaitsForBothOutputs()
{
    const auto background = std::make_shared<uml::audio::AudioBackground>();
    Fixture fixture(background);
    // The second stream has no output until the guest sets it up: nothing of
    // it holds the hold.
    fixture.second->quiet = false;
    require(background->beginHold());
    (void)fixture.device->features();
    require(background->holdSettled());
    background->endHold();

    prepareOn(fixture, parametersOn(protocol::secondStreamId));
    require(background->beginHold());
    (void)fixture.device->features();
    require(!background->holdSettled());
    fixture.second->quiet = true;
    fixture.sink->quiet = false;
    (void)fixture.device->features();
    require(!background->holdSettled());
    fixture.sink->quiet = true;
    (void)fixture.device->features();
    require(background->holdSettled());
}

/* The second stream, never opened, leaves the first as the one stream was. */
void theSecondStreamNeverOpenedIsNeverTouched()
{
    const auto background = std::make_shared<uml::audio::AudioBackground>();
    Heard heard(*background);
    Fixture fixture(background);
    prepareStream(fixture, parameters());
    command(fixture, protocol::Request::pcmStart);
    play(fixture, 1024, 0x11);
    command(fixture, protocol::Request::pcmStop);
    command(fixture, protocol::Request::pcmRelease);
    require(heard.is({ActivityEvent::started, ActivityEvent::stopped,
        ActivityEvent::released}));
    require(fixture.second->configureCount == 0 &&
            fixture.second->prepareCount == 0 &&
            fixture.second->startCount == 0 &&
            fixture.second->stopCount == 0 &&
            fixture.second->releaseCount == 0 &&
            fixture.second->resetCount == 0 &&
            fixture.second->enqueuedRequest == 0);
}


/* A period the second stream was given while it prepared is heard at its
 * start as the level the output is in then, not as the one it was in when the
 * period came: the first stream's minute ended in between. */
void preparedPeriodsAreFoldedAgainstTheLevelAtStart()
{
    const auto background = std::make_shared<uml::audio::AudioBackground>();
    Heard heard(*background);
    Fixture fixture(background);
    const auto first = parametersOn(protocol::streamId);
    const auto second = parametersOn(protocol::secondStreamId);
    const std::uint32_t periodBytes = first.periodBytes;
    const std::uint64_t periodsPerMinute =
        uml::audio::silenceFrames / (periodBytes / protocol::frameBytes);
    prepareOn(fixture, first);
    drive(fixture, protocol::streamId, protocol::Request::pcmStart);
    // The first stream is one period short of its minute of silence when the
    // second is given audible sound while it only prepares.
    for (std::uint64_t index = 0; index + 1 < periodsPerMinute; ++index)
        playOn(fixture, protocol::streamId, periodBytes, 0);
    prepareOn(fixture, second);
    (void)handInOn(fixture, protocol::secondStreamId, periodBytes, 0x30);
    require(silenceEvents(heard).empty());
    // The minute ends: the output is silent.
    playOn(fixture, protocol::streamId, periodBytes, 0);
    require(silenceEvents(heard) ==
            std::vector<ActivityEvent> {ActivityEvent::silent});
    // The second stream starts, and the sound it was given is heard now.
    drive(fixture, protocol::secondStreamId, protocol::Request::pcmStart);
    require(silenceEvents(heard) ==
            (std::vector<ActivityEvent> {
                ActivityEvent::silent, ActivityEvent::sound}));
    require(background->activity().silence == ActivityEvent::sound);
    // More sound says nothing more.
    for (std::uint64_t index = 0; index < 8; ++index)
        playOn(fixture, protocol::secondStreamId, periodBytes, 0x30);
    require(silenceEvents(heard).size() == 2);
}

/* The other order: the second stream's periods were silent when they came and
 * the output was silent; sound arrives from the first stream before the
 * start. The second stream has not counted a minute of its own. */
void silentPreparedPeriodsAreNotAMinuteWhenTheOutputSoundedBeforeTheStart()
{
    const auto background = std::make_shared<uml::audio::AudioBackground>();
    Heard heard(*background);
    Fixture fixture(background);
    const auto first = parametersOn(protocol::streamId);
    const auto second = parametersOn(protocol::secondStreamId);
    const std::uint32_t periodBytes = first.periodBytes;
    const std::uint64_t periodsPerMinute =
        uml::audio::silenceFrames / (periodBytes / protocol::frameBytes);
    prepareOn(fixture, first);
    drive(fixture, protocol::streamId, protocol::Request::pcmStart);
    for (std::uint64_t index = 0; index < periodsPerMinute; ++index)
        playOn(fixture, protocol::streamId, periodBytes, 0);
    require(silenceEvents(heard) ==
            std::vector<ActivityEvent> {ActivityEvent::silent});
    prepareOn(fixture, second);
    for (std::uint64_t index = 0; index < 3; ++index)
        (void)handInOn(fixture, protocol::secondStreamId, periodBytes, 0);
    // Sound from the first stream, then the second starts and the first ends.
    playOn(fixture, protocol::streamId, periodBytes, 0x40);
    drive(fixture, protocol::secondStreamId, protocol::Request::pcmStart);
    drive(fixture, protocol::streamId, protocol::Request::pcmStop);
    const auto sounded = std::vector<ActivityEvent> {
        ActivityEvent::silent, ActivityEvent::sound};
    require(silenceEvents(heard) == sounded);
    // The three periods it was given count toward its own minute, which ends
    // with the rest of it.
    for (std::uint64_t index = 3 + 1; index < periodsPerMinute; ++index)
        playOn(fixture, protocol::secondStreamId, periodBytes, 0);
    require(silenceEvents(heard) == sounded);
    playOn(fixture, protocol::secondStreamId, periodBytes, 0);
    require(silenceEvents(heard) ==
            (std::vector<ActivityEvent> {ActivityEvent::silent,
                ActivityEvent::sound, ActivityEvent::silent}));
}

/* A stream whose own count is silent starts while the output is sound: the
 * output is silent only when the guest has given it a minute of silence, and
 * that minute begins with the start. Neither stream's stale count says it
 * early or never. */
void aSilentStreamThatStartsWhileTheOutputSoundsStartsAFreshCount()
{
    using namespace std::chrono_literals;
    const auto first = parametersOn(protocol::streamId);
    const auto second = parametersOn(protocol::secondStreamId);
    const std::uint32_t periodBytes = first.periodBytes;
    const std::uint64_t periodsPerMinute =
        uml::audio::silenceFrames / (periodBytes / protocol::frameBytes);

    // The first stream ran a silent minute with nothing given, and the second
    // sounded: the output is sound. Both end, and the first alone runs again
    // with a period of silence, then nothing.
    {
        const auto background = std::make_shared<uml::audio::AudioBackground>();
        Heard heard(*background);
        Fixture fixture(background);
        prepareOn(fixture, first);
        drive(fixture, protocol::streamId, protocol::Request::pcmStart);
        runFor(fixture, 61s);
        require(silenceEvents(heard) ==
                std::vector<ActivityEvent> {ActivityEvent::silent});
        prepareOn(fixture, second);
        drive(fixture, protocol::secondStreamId, protocol::Request::pcmStart);
        playOn(fixture, protocol::secondStreamId, periodBytes, 0x33);
        require(background->activity().silence == ActivityEvent::sound);
        for (const auto id : {protocol::streamId, protocol::secondStreamId}) {
            drive(fixture, id, protocol::Request::pcmStop);
            drive(fixture, id, protocol::Request::pcmRelease);
        }
        prepareOn(fixture, first);
        (void)handInOn(fixture, protocol::streamId, periodBytes, 0);
        drive(fixture, protocol::streamId, protocol::Request::pcmStart);
        heard.events.clear();
        runFor(fixture, 59s);
        require(silenceEvents(heard).empty());
        runFor(fixture, 2s);
        require(silenceEvents(heard) ==
                std::vector<ActivityEvent> {ActivityEvent::silent});
        require(background->activity().silence == ActivityEvent::silent);
    }

    // The second stream counted a silent minute and stopped; the first sounded
    // and stopped; the second runs again with silence only.
    for (const bool standby : {false, true}) {
        const auto background = std::make_shared<uml::audio::AudioBackground>();
        Heard heard(*background);
        Fixture fixture(background);
        prepareOn(fixture, second);
        drive(fixture, protocol::secondStreamId, protocol::Request::pcmStart);
        for (std::uint64_t index = 0; index < periodsPerMinute; ++index)
            playOn(fixture, protocol::secondStreamId, periodBytes, 0);
        require(background->activity().silence == ActivityEvent::silent);
        drive(fixture, protocol::secondStreamId, protocol::Request::pcmStop);
        if (standby) {
            drive(fixture, protocol::secondStreamId, protocol::Request::pcmRelease);
            prepareOn(fixture, second);
        }
        prepareOn(fixture, first);
        drive(fixture, protocol::streamId, protocol::Request::pcmStart);
        playOn(fixture, protocol::streamId, periodBytes, 0x40);
        drive(fixture, protocol::streamId, protocol::Request::pcmStop);
        drive(fixture, protocol::streamId, protocol::Request::pcmRelease);
        require(background->activity().silence == ActivityEvent::sound);
        heard.events.clear();
        drive(fixture, protocol::secondStreamId, protocol::Request::pcmStart);
        for (std::uint64_t index = 0; index + 1 < periodsPerMinute; ++index)
            playOn(fixture, protocol::secondStreamId, periodBytes, 0);
        require(silenceEvents(heard).empty());
        playOn(fixture, protocol::secondStreamId, periodBytes, 0);
        require(silenceEvents(heard) ==
                std::vector<ActivityEvent> {ActivityEvent::silent});
    }
}

/* The second stream's output does not exist until the guest sets the stream
 * up: with one stream, nothing reaches it and it makes no call into the host's
 * audio session, which is what the one stream always did. Its output goes with
 * the guest at a reset, and the next guest's setup makes another. */
void theSecondOutputIsMadeWhenItsStreamIsFirstSetUp()
{
    const auto background = std::make_shared<uml::audio::AudioBackground>();
    Fixture fixture(background);
    // The first stream alone, through a whole life, with the device woken for
    // the sinks and a host's mode set in between.
    prepareStream(fixture, parameters());
    command(fixture, protocol::Request::pcmStart);
    play(fixture, 1024, 0x11);
    background->setMode(uml::audio::BackgroundMode::media);
    wake(fixture);
    command(fixture, protocol::Request::pcmStop);
    command(fixture, protocol::Request::pcmRelease);
    wake(fixture);
    require(fixture.sink->drainCount >= 2);
    require(*fixture.made == 0);
    require(fixture.second->drainCount == 0 &&
            fixture.second->configureCount == 0 &&
            fixture.second->resetCount == 0);

    // Setting the second stream up makes its output, once.
    prepareOn(fixture, parametersOn(protocol::secondStreamId));
    require(*fixture.made == 1 && fixture.second->configureCount == 1 &&
            fixture.second->prepareCount == 1);
    wake(fixture);
    require(fixture.second->drainCount == 1);
    drive(fixture, protocol::secondStreamId, protocol::Request::pcmRelease);
    prepareOn(fixture, parametersOn(protocol::secondStreamId, 16384, 4096));
    require(*fixture.made == 1 && fixture.second->configureCount == 2);

    // The guest ends: the output goes with it, and nothing reaches it after.
    fixture.device->reset();
    require(fixture.second->resetCount == 1 && fixture.second->dropped == 1);
    wake(fixture);
    require(fixture.second->drainCount == 1);
    // The next guest's setup makes the next one.
    prepareOn(fixture, parametersOn(protocol::secondStreamId));
    require(*fixture.made == 2 && fixture.second->configureCount == 3);
}

/* What `operation` writes to the standard error; a few short lines, which the
 * pipe holds until they are read. */
std::string standardErrorOf(const std::function<void()>& operation)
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
    char buffer[256];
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

// The guest waits for the answer: a late one is named, from 300 ms on.
void aControlMessageAnsweredLateIsNamed()
{
    Fixture fixture;
    const auto setUp = [&](std::chrono::milliseconds taking) {
        fixture.sink->onConfigure = [&, taking] {
            fixture.clock->time += taking;
        };
        return standardErrorOf([&] {
            require(responseStatus(control(*fixture.device,
                        bytes(parameters()))) == protocol::Status::ok);
        });
    };
    require(setUp(299ms).empty());
    require(setUp(300ms) ==
        "Audio: control message 0x0101 answered after 300 ms\n");
    require(setUp(1503ms) ==
        "Audio: control message 0x0101 answered after 1503 ms\n");
}

int main()
{
    const char* const only = std::getenv("UML_TEST_ONLY");
#define RUN(test)                                                       \
    do {                                                                \
        if (only == nullptr || std::strcmp(only, #test) == 0)           \
            test();                                                     \
    } while (false)
    RUN(exposesOneStereoPlaybackStream);
    RUN(exposesFrontLeftAndRightChannelMap);
    RUN(rejectsMalformedAndOutOfOrderControlRequests);
    RUN(playbackDefersUntilTheAppleSinkConsumesAPeriod);
    RUN(acceptsTheVirtioPcmLifecycleTransitions);
    RUN(rejectsUnsupportedParametersAndRetriesWhenFull);
    RUN(refusesParametersWhileTransfersAreQueued);
    RUN(pacesPlaybackWhileTheSinkCannotPlay);
    RUN(pacedPlaybackCatchesUpOnePeriodAtATime);
    RUN(pacesPeriodsTheSinkHandsBackUnplayed);
    RUN(stoppedAndReleasedStreamsReturnPacedPeriods);
    RUN(resetClearsThePacedSchedule);
    RUN(nullOutputPlaysNothingInRealTime);
    RUN(capturePcmInfoNamesAnInputStream);
    RUN(captureNegotiatesItsParametersApartFromPlayback);
    RUN(captureDeliversPeriodsInRealTime);
    RUN(captureOverrunDropsTheOldestAudio);
    RUN(captureSourceDataIsPaddedWithSilence);
    RUN(captureStopAndReleaseReturnTheQueuedBuffers);
    RUN(captureLifecycleFollowsThePlaybackRules);
    RUN(captureAndPlaybackShareTheClock);
    RUN(deviceResetStopsCapture);
    RUN(silentSourceReadsNothing);
    RUN(productionClockWakesOnNotifyAndOnDeadline);
    RUN(reportsTheGuestsStreamToTheBackground);
    RUN(aRefusedOrMisplacedCommandReportsNothing);
    RUN(aDeviceResetEndsTheStreamTheWayTheGuestWould);
    RUN(reportsDigitalSilenceOnceAndTheSoundThatEndsIt);
    RUN(soundOnAFreshStreamEndsTheSilenceOfTheStreamBefore);
    RUN(silenceAddsUpAcrossStreams);
    RUN(soundBeforeAReportRestartsTheAccumulatedSilence);
    RUN(silenceOnTheNextStreamAfterAReportSaysNothingMore);
    RUN(preparedPeriodsCountOnlyAtTheStart);
    RUN(soundIsJudgedFromThePeriodTheGuestGivesARunningStream);
    RUN(preparedPeriodsReplayInTheirOrder);
    RUN(preparedPeriodsCountAcrossEarlyCompletions);
    RUN(aMinuteAcrossTwoStreamsIsOneReportAndAResetPublishesOnePair);
    RUN(aDiscardedPeriodOfARunningStreamStillCounts);
    RUN(aPeriodTheSinkWillNotTakeYetIsNotCountedAsSilence);
    RUN(aSinkThatDiscardsCannotBeFloodedWithPeriods);
    RUN(periodsHandedBackBeforeTheStartWaitForIt);
    RUN(theQueryOnlyEverReadsAPairTheDevicePublished);
    RUN(saysWhetherASoundWasHeardJustNow);
    RUN(hearsAPreparedSoundFromTheStart);
    RUN(theBackgroundWakesTheDeviceWhileItLives);
    RUN(aDeviceWithoutABackgroundReportsAndWakesNothing);
    RUN(aRunningStreamThatIsGivenNothingReachesSilentAtTheMinute);
    RUN(aHoldCountsTheTimeBeforeItAndNotTheHeldTime);
    RUN(theUnexpiredTimeOfAPeriodIsNotCountedAgainAfterAStopOrAHold);
    RUN(theCoverOfAStoppedStreamEndsWithTheStream);
    RUN(aHoldRightAfterAStartCostsOnlyTheTimeSinceTheStart);
    RUN(anAudiblePeriodLeavesNothingOfTheTally);
    RUN(idleTimeShorterThanAFrameIsNeverLost);
    RUN(aHoldAsksNoDeadlineForTheMinute);
    RUN(theMinuteEndsAtItsOwnDeadlineWhenNothingCallsTheDevice);
    RUN(theMinutesDeadlineAndTheCaptureTickBothComeOnTime);
    RUN(anAudiblePeriodAfterTheDrainedSilencePublishesSoundOnce);
    RUN(stopAndStartCyclesCannotPostponeTheDrain);
    RUN(aPreparedStreamCannotPostponeTheDrain);
    RUN(timeWhileStoppedOrReleasedDoesNotCount);
    RUN(silentPeriodsAndGapsAddUpToTheMinute);
    RUN(aStreamFedInRealTimeIsNotCountedTwice);
    RUN(aBurstOfPeriodsBuysNoMoreTimeThanTheBuffer);
    RUN(aPreparedPeriodCoversTheTimeAfterTheStart);
    RUN(malformedAndTinyPeriodsCannotPostponeTheDrain);
    RUN(aHoldDoesNotCountAsTimeWithNothingGiven);
    RUN(nothingIsSaidAfterAReleaseOrAResetOrWhenTheDeviceIsGone);
    RUN(aDeviceWithoutABackgroundAsksNoDeadlineForTheSilence);
    RUN(theMinutesDeadlineYieldsToPacingAndComesBack);
    RUN(advertisesASecondPlaybackStreamAfterTheCaptureStream);
    RUN(theStreamsNegotiateStartAndStopApartFromEachOther);
    RUN(aStreamStandsByWhileTheOtherPlays);
    RUN(aResetEndsBothStreams);
    RUN(eachStreamIsPacedAtItsOwnPeriod);
    RUN(theOutputIsAsActiveAsItsMostActiveStream);
    RUN(aStreamThatPlaysIsNeverCalledSilentBecauseTheOtherIs);
    RUN(theOutputIsSilentWhenTheStreamThatPlayedStops);
    RUN(aStreamThatStartsInSilenceJoinsIt);
    RUN(aHoldWaitsForBothOutputs);
    RUN(theSecondStreamNeverOpenedIsNeverTouched);
    RUN(preparedPeriodsAreFoldedAgainstTheLevelAtStart);
    RUN(silentPreparedPeriodsAreNotAMinuteWhenTheOutputSoundedBeforeTheStart);
    RUN(aSilentStreamThatStartsWhileTheOutputSoundsStartsAFreshCount);
    RUN(theSecondOutputIsMadeWhenItsStreamIsFirstSetUp);
    RUN(aControlMessageAnsweredLateIsNamed);
#undef RUN
    return EXIT_SUCCESS;
}
