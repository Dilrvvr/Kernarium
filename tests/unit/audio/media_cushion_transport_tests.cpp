// SPDX-License-Identifier: GPL-2.0-or-later

// A stream the guest sets up again behind the sound the host holds takes no
// period before its START. What it offers meanwhile lies on the guest's ring,
// and the real transport asks for it again only when the device wakes it: the
// START and a RELEASE that abandons the stream must wake it, or the periods
// wait for the device's next deadline. The device runs behind the real
// vhost-user transport, over the production clock and the null output.

#include "audio_background.hpp"
#include "capture_source.hpp"
#include "held_request_harness.hpp"
#include "period_clock.hpp"
#include "playback_sink.hpp"
#include "require.hpp"
#include "virtio_sound_device.hpp"
#include "wire_bytes.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <thread>
#include <vector>

#include <unistd.h>

namespace {

namespace a = uml::audio;
namespace ap = a::protocol;
namespace front = uml::gpu::testing;
namespace harness = uml::virtio::held_request_harness;
using uml::testing::require;
using namespace std::chrono_literals;

constexpr unsigned pcmSize = 8192;
constexpr auto stream = ap::secondStreamId;
constexpr unsigned pcmOffset = 4096;

/* The front end's end of one queue: requests posted on its split ring. */
struct Posting final {
    const front::SplitRing& ring;
    harness::Layout layout;
    harness::TestQueue channel;
    std::uint16_t posted {};

    Posting(const front::SplitRing& ring, harness::Layout layout, unsigned id)
        : ring(ring), layout(layout), channel(ring, id, layout) {}

    void post(unsigned offset, unsigned length, unsigned response)
    {
        const std::uint16_t head = static_cast<std::uint16_t>(2 * (posted % 4));
        const auto chain = front::requestChain(offset, length, response, 8, head);
        auto memory = ring.memory().data();
        std::memcpy(memory + layout.descriptors + head * sizeof(chain[0]),
            chain.data(), sizeof(chain));
        std::memcpy(memory + layout.available + 4 + 2 * (posted % 8), &head,
            sizeof(head));
        ++posted;
        std::atomic_ref<std::uint16_t>(*reinterpret_cast<std::uint16_t*>(
            memory + layout.available + 2)).store(posted, std::memory_order_release);
    }
};

/* The guest's stream ends while the host holds the media and sets up again
 * with four periods that wait for its START; then it is released (`abandon`)
 * or started after the held sound has played out. */
void thePeriodsOnTheRingAreAskedForAgain(bool abandon)
{
    auto state = std::make_shared<a::AudioBackground>();
    auto clock = a::makePeriodClock();
    auto device = std::make_unique<a::VirtioSoundDevice>(
        a::makeNullPlaybackSink(), a::makeNullPlaybackSink,
        a::makeSilentCaptureSource(), clock, state);
    uml::gpu::VhostUserServer server {std::move(device)};
    front::SplitRing ring;
    require(::ftruncate(ring.descriptor(), 16384) == 0);
    std::vector<std::uint8_t> payload = uml::testing::bytes(ap::PcmTransfer {stream});
    payload.resize(payload.size() + pcmSize, 0x5a);
    require(::pwrite(ring.descriptor(), payload.data(), payload.size(),
                pcmOffset) == static_cast<ssize_t>(payload.size()));
    Posting control(ring, harness::requestLayout, ap::controlQueue);
    Posting transmit(ring, harness::eventLayout, ap::transmitQueue);
    front::withServerConnection(server, [&](int socket) {
        front::negotiateProtocolFeatures(socket, harness::negotiatedInband);
        front::configureMemory(socket, ring.descriptor(), 16384);
        control.channel.start(socket, true, true);
        transmit.channel.start(socket, true, true);
        const auto ask = [&](const auto& request) {
            std::memcpy(ring.memory().data() + 0x800, &request, sizeof(request));
            control.post(0x800, sizeof(request), 0x880);
            control.channel.kick(socket, false);
            require(control.channel.usedIndex() == control.posted,
                "the control request completed");
            ap::Header reply {};
            std::memcpy(&reply, ring.memory().data() + 0x880, sizeof(reply));
            require(reply.code == static_cast<unsigned>(ap::Status::ok),
                "and was answered ok");
        };
        const auto command = [&](ap::Request request) {
            ask(ap::PcmHeader {
                .header = {.code = static_cast<unsigned>(request)},
                .streamId = stream});
        };
        const auto setUp = [&] {
            ask(ap::PcmSetParameters {
                .header = {.header = {.code = static_cast<unsigned>(
                               ap::Request::pcmSetParameters)},
                    .streamId = stream},
                .bufferBytes = pcmSize * 4,
                .periodBytes = pcmSize,
                .features = 0,
                .channels = ap::channelCount,
                .format = ap::PcmFormat::signed16,
                .rate = ap::PcmRate::rate48000,
                .padding = 0});
            command(ap::Request::pcmPrepare);
        };
        const auto give = [&] {
            transmit.post(pcmOffset, static_cast<unsigned>(payload.size()),
                0x900 + 8 * (transmit.posted % 4));
            transmit.channel.kick(socket, false);
        };
        state->setMode(a::BackgroundMode::media);
        state->setCushion(3000);
        setUp();
        for (unsigned index = 0; index < 4; ++index)
            give();
        command(ap::Request::pcmStart);
        for (unsigned index = 0; index < 12; ++index) {
            front::awaitCondition([&] {
                return transmit.posted - transmit.channel.usedIndex() < 4;
            });
            give();
        }
        // The host holds the media, and the guest ends its stream.
        state->setPlaybackHeld(true);
        command(ap::Request::pcmStop);
        command(ap::Request::pcmRelease);
        front::awaitCondition(
            [&] { return transmit.channel.usedIndex() == transmit.posted; });
        // It sets up again; what it offers waits for the START.
        setUp();
        const auto before = transmit.posted;
        for (unsigned index = 0; index < 4; ++index)
            give();
        require(transmit.channel.usedIndex() == before,
            "the periods wait on the ring");
        if (abandon) {
            command(ap::Request::pcmRelease);
        } else {
            // The Play: the held sound plays out; then the guest starts.
            state->setPlaybackHeld(false);
            std::this_thread::sleep_for(1200ms);
            command(ap::Request::pcmStart);
        }
        // The wake brings them back at once (the wait is bounded by two
        // seconds, the device's own deadline is five).
        const unsigned owed = abandon ? 4 : 3;
        front::awaitCondition([&] {
            return transmit.channel.usedIndex() >= before + owed;
        });
        // Exactly the periods owed come back: the START holds the last one
        // back, and the RELEASE returns all four.
        std::this_thread::sleep_for(150ms);
        require(transmit.channel.usedIndex() == before + owed,
            "no more and no fewer periods are answered");
        for (unsigned index = 0; index < owed; ++index) {
            ap::PcmStatus reply {};
            std::memcpy(&reply,
                ring.memory().data() + 0x900 + 8 * ((before + index) % 4),
                sizeof(reply));
            require(reply.status == ap::Status::ok,
                "a period of the waiting stream is answered ok");
            if (abandon) {
                require(reply.latencyBytes == 0,
                    "a period returned with the released stream has no delay");
            }
        }
    });
}

} // namespace

int main()
{
    thePeriodsOnTheRingAreAskedForAgain(true);
    thePeriodsOnTheRingAreAskedForAgain(false);
    return EXIT_SUCCESS;
}
