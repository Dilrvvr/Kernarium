// SPDX-License-Identifier: GPL-2.0-or-later

/* A hardware device behind the real vhost-user transport: the configuration
 * change the front end is sent for a plug and for an unplug, and the event
 * bitmaps it reads after each; and the stylus across the ring disable and
 * enable a guest's suspend sends. The front end is the GPU tests', so their
 * support header is on the path; the GPU protocol it includes must be the one
 * that header finds, which is why its directory comes before the input
 * library's. */

#include "gpu_test_support.hpp"
#include "stylus.hpp"
#include "virtio_input_device.hpp"

#include <array>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <memory>
#include <thread>
#include <utility>
#include <vector>

namespace {

using namespace uml::gpu::testing;
using uml::gpu::VhostUserServer;
using uml::input::virtio::DeviceKind;
using uml::input::virtio::EventQueue;
using uml::input::virtio::StylusSample;
using uml::input::virtio::VirtioInputDevice;
namespace gpu = uml::gpu::protocol;
namespace input = uml::input::virtio::protocol;

constexpr std::uint64_t protocolFeatures = gpu::protocolFeatureReplyAck |
    gpu::protocolFeatureSlaveRequest | gpu::protocolFeatureConfig;

/* The configuration the front end reads after it selected the event bitmap of
 * `type`. */
input::InputConfig readEventBits(int socket, std::uint8_t type)
{
    const std::array<std::uint8_t, 2> selection {input::configEventBits, type};
    const gpu::ConfigHeader header {
        .offset = 0,
        .size = selection.size(),
        .flags = gpu::configFlagWritable,
    };
    sendRequestAndReadAcknowledgement(
        socket, gpu::VhostRequest::setConfig, configPayload(header, selection));
    return readConfig(socket, 0, sizeof(input::InputConfig))
        .as<input::InputConfig>();
}

bool hasEvents(int socket)
{
    return readEventBits(socket, input::eventKey).size != 0;
}

void requireNoRequest(int channel)
{
    pollfd quiet {.fd = channel, .events = POLLIN};
    require(::poll(&quiet, 1, 150) == 0);
}

/* One request on the backend channel, answered as a front end does. */
void expectOneChange(int channel)
{
    const auto request =
        readBackendRequest(channel, gpu::VhostSlaveRequest::configChange);
    replyToBackend(channel, request);
}

void aPlugAndAnUnplugEachSendOneConfigurationChange()
{
    auto queue = std::make_shared<EventQueue>(EventQueue::Attachment::pluggable);
    queue->eventBufferPosted();
    auto device = std::make_unique<VirtioInputDevice>(
        DeviceKind::hardwareKeyboard, queue);
    auto* source = device.get();
    VhostUserServer server {std::move(device)};
    withServerConnection(server, [&](int socket) {
        const auto backend = openBackendChannel(socket, protocolFeatures);
        const int channel = backend.descriptors[0].get();
        requireNoRequest(channel);
        require(!hasEvents(socket));

        require(queue->setConnected(true));
        expectOneChange(channel);
        awaitCondition([&] { return !source->configChangePending(); });
        require(hasEvents(socket));
        // Plugging a plugged device sends nothing.
        require(!queue->setConnected(true));
        requireNoRequest(channel);

        require(queue->setConnected(false));
        expectOneChange(channel);
        awaitCondition([&] { return !source->configChangePending(); });
        require(!hasEvents(socket));
        require(!queue->setConnected(false));
        requireNoRequest(channel);

        // Nothing but a plug or an unplug sends one: not the guest's status,
        // and not what the host sends.
        require(queue->setConnected(true));
        expectOneChange(channel);
        awaitCondition([&] { return !source->configChangePending(); });
        const std::array<input::InputEvent, 2> press {
            input::InputEvent {input::eventKey, 30, 1},
            input::InputEvent {input::eventSynchronize,
                               input::synchronizeReport, 0}};
        (void)queue->enqueue(press);
        requireNoRequest(channel);
    });
}

void aPlugBeforeTheDriverProbesSendsItsChangeWithTheFirstBuffer()
{
    // The application plugs before the guest's kernel has probed: the front
    // end reads no events, is sent nothing, and is told when the driver's
    // first event buffer finds the device plugged.
    auto queue = std::make_shared<EventQueue>(EventQueue::Attachment::pluggable);
    auto device = std::make_unique<VirtioInputDevice>(
        DeviceKind::mouse, queue);
    auto* source = device.get();
    VhostUserServer server {std::move(device)};
    withServerConnection(server, [&](int socket) {
        const auto backend = openBackendChannel(socket, protocolFeatures);
        const int channel = backend.descriptors[0].get();
        require(queue->setConnected(true));
        requireNoRequest(channel);
        require(!hasEvents(socket));

        queue->eventBufferPosted();
        expectOneChange(channel);
        awaitCondition([&] { return !source->configChangePending(); });
        require(hasEvents(socket));
        requireNoRequest(channel);
    });
}

/* A guest's event queue: eight buffers of one event each, which the guest
 * posts again as the device uses them, as virtio-input's driver does. */
class GuestEvents {
public:
    static constexpr std::size_t bufferCount = 8;
    static constexpr std::size_t buffersOffset = 0x300;

    explicit GuestEvents(const SplitRing& ring)
        : ring_(ring)
    {
        std::array<gpu::VirtqueueDescriptor, bufferCount> descriptors {};
        std::array<std::uint16_t, bufferCount> heads {};
        for (std::size_t index = 0; index < bufferCount; ++index) {
            descriptors[index] = {
                .address = SplitRing::guestBase + buffersOffset +
                    index * sizeof(input::InputEvent),
                .length = sizeof(input::InputEvent),
                .flags = gpu::descriptorWrite,
                .next = 0,
            };
            heads[index] = static_cast<std::uint16_t>(index);
        }
        ring_.publish(descriptors, heads);
        posted_ = bufferCount;
    }

    /* Waits for `count` more events, posting each buffer again as it is read,
     * and kicks as the guest does. A report longer than the queue is read in
     * parts. */
    std::vector<input::InputEvent> await(std::size_t count, const Pipe& kick)
    {
        std::vector<input::InputEvent> events;
        while (events.size() < count) {
            awaitCondition([&] { return unread() != 0; });
            const auto part = read();
            events.insert(events.end(), part.begin(), part.end());
            repost(kick);
        }
        require(events.size() == count, "the device sent more than awaited");
        return events;
    }

    /* Requires that nothing arrives for a while. */
    void requireQuiet()
    {
        std::this_thread::sleep_for(std::chrono::milliseconds {200});
        require(unread() == 0, "the device sent events nobody awaited");
    }

    [[nodiscard]] std::size_t unread() const
    {
        return static_cast<std::uint16_t>(ring_.usedIndex() - consumed_);
    }

    /* The guest makes the buffers it read available again and kicks. */
    void repost(const Pipe& kick)
    {
        ring_.setAvailableIndex(posted_);
        writeKick(kick);
    }

    std::vector<input::InputEvent> read()
    {
        std::vector<input::InputEvent> events;
        while (unread() != 0) {
            const auto id = ring_.usedElement(consumed_ % bufferCount).id;
            input::InputEvent event {};
            std::memcpy(
                &event,
                ring_.memory().data() + buffersOffset +
                    id * sizeof(input::InputEvent),
                sizeof(event));
            events.push_back(event);
            const std::array<std::uint16_t, 1> head {
                static_cast<std::uint16_t>(id)};
            ring_.writeHeads(head, posted_ % bufferCount);
            ++posted_;
            ++consumed_;
        }
        return events;
    }

private:
    const SplitRing& ring_;
    std::uint16_t consumed_ {};
    std::uint16_t posted_ {};
};

void requireEvents(
    const std::vector<input::InputEvent>& got,
    std::span<const input::InputEvent> expected)
{
    require(got.size() == expected.size(), "the wrong number of events");
    for (std::size_t index = 0; index < got.size(); ++index) {
        require(got[index].type == expected[index].type &&
                    got[index].code == expected[index].code &&
                    got[index].value == expected[index].value,
                "an event differs");
    }
}

StylusSample contact(double x, double y)
{
    StylusSample sample;
    sample.x = x;
    sample.y = y;
    sample.force = 0.5;
    sample.inRange = true;
    sample.contact = true;
    return sample;
}

StylusSample hover(double x, double y)
{
    StylusSample sample;
    sample.x = x;
    sample.y = y;
    sample.distance = 0.5;
    sample.inRange = true;
    return sample;
}

StylusSample away(double x, double y)
{
    StylusSample sample;
    sample.x = x;
    sample.y = y;
    return sample;
}

void send(EventQueue& queue, const StylusSample& sample)
{
    const auto report = uml::input::virtio::encodeStylus(sample);
    require(report.has_value());
    require(!queue.enqueue(report->span()));
}

void setRing(int socket, bool enabled)
{
    const gpu::VringState state {
        .index = input::eventQueue, .value = enabled ? 1U : 0U};
    sendRequestAndReadAcknowledgement(
        socket, gpu::VhostRequest::setVringEnable, bytesOf(state));
}

/* The guest sleeps with its rings disabled and wakes by enabling them: no
 * reset, no new memory table. Whatever the host queued while it slept is not
 * delivered, and the first thing the guest reads is the neutral report. */
void aRingResumeLeadsTheStylusWithItsNeutralReport()
{
    auto queue = std::make_shared<EventQueue>();
    queue->setResetReport(uml::input::virtio::stylusNeutralReport());
    const auto neutral = uml::input::virtio::stylusNeutralReport();
    SplitRing ring;
    GuestEvents guest {ring};
    VhostUserServer server {
        std::make_unique<VirtioInputDevice>(DeviceKind::stylus, queue)};
    withServerConnection(server, [&](int socket) {
        negotiateProtocolFeatures(
            socket, gpu::protocolFeatureReplyAck | gpu::protocolFeatureConfig);
        configureMemory(socket, ring.descriptor());
        const auto channels = startQueue(socket, ring, input::eventQueue);
        requireEvents(guest.await(neutral.size(), channels.kick), neutral);
        guest.requireQuiet();

        // A resume after silence: the guest holds nothing, and reads the
        // neutral report all the same, before anything new.
        setRing(socket, false);
        guest.requireQuiet();
        setRing(socket, true);
        requireEvents(guest.await(neutral.size(), channels.kick), neutral);
        guest.requireQuiet();

        // The tap made while the guest sleeps: the contact, then the lift.
        setRing(socket, false);
        send(*queue, contact(100, 200));
        send(*queue, away(100, 200));
        guest.requireQuiet();
        setRing(socket, true);
        requireEvents(guest.await(neutral.size(), channels.kick), neutral);
        guest.requireQuiet();

        // What the host sends after the resume is delivered, in order.
        const auto stroke = uml::input::virtio::encodeStylus(hover(300, 400));
        send(*queue, hover(300, 400));
        requireEvents(guest.await(stroke->count, channels.kick), stroke->span());
    });
}

/* A stroke the guest holds when it sleeps ends with the neutral report. */
void aStrokeHeldAcrossASuspendEndsWithTheNeutralReport()
{
    auto queue = std::make_shared<EventQueue>();
    queue->setResetReport(uml::input::virtio::stylusNeutralReport());
    const auto neutral = uml::input::virtio::stylusNeutralReport();
    SplitRing ring;
    GuestEvents guest {ring};
    VhostUserServer server {
        std::make_unique<VirtioInputDevice>(DeviceKind::stylus, queue)};
    withServerConnection(server, [&](int socket) {
        negotiateProtocolFeatures(
            socket, gpu::protocolFeatureReplyAck | gpu::protocolFeatureConfig);
        configureMemory(socket, ring.descriptor());
        const auto channels = startQueue(socket, ring, input::eventQueue);
        requireEvents(guest.await(neutral.size(), channels.kick), neutral);

        const auto touching = uml::input::virtio::encodeStylus(contact(5, 6));
        send(*queue, contact(5, 6));
        requireEvents(guest.await(touching->count, channels.kick), touching->span());

        setRing(socket, false);
        setRing(socket, true);
        const auto after = guest.await(neutral.size(), channels.kick);
        requireEvents(after, neutral);
    });
}

/* The other devices keep what the host queued for a sleeping guest: only the
 * stylus's reports are state a replay harms. */
void aRingResumeKeepsWhatAnotherDeviceQueued()
{
    auto queue = std::make_shared<EventQueue>();
    SplitRing ring;
    GuestEvents guest {ring};
    VhostUserServer server {
        std::make_unique<VirtioInputDevice>(DeviceKind::touchscreen, queue)};
    withServerConnection(server, [&](int socket) {
        negotiateProtocolFeatures(
            socket, gpu::protocolFeatureReplyAck | gpu::protocolFeatureConfig);
        configureMemory(socket, ring.descriptor());
        const auto channels = startQueue(socket, ring, input::eventQueue);
        guest.requireQuiet();
        setRing(socket, false);
        const std::array<input::InputEvent, 2> key {
            input::InputEvent {input::eventKey, 30, 1},
            input::InputEvent {input::eventSynchronize,
                               input::synchronizeReport, 0}};
        (void)queue->enqueue(key);
        guest.requireQuiet();
        setRing(socket, true);
        requireEvents(guest.await(key.size(), channels.kick), key);
    });
}

} // namespace

int main()
{
    try {
        aPlugAndAnUnplugEachSendOneConfigurationChange();
        aPlugBeforeTheDriverProbesSendsItsChangeWithTheFirstBuffer();
        aRingResumeLeadsTheStylusWithItsNeutralReport();
        aStrokeHeldAcrossASuspendEndsWithTheNeutralReport();
        aRingResumeKeepsWhatAnotherDeviceQueued();
    } catch (const std::exception& error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
    std::puts("virtio input transport ok");
    return 0;
}
