// SPDX-License-Identifier: GPL-2.0-or-later

#include "gpu_test_support.hpp"
#include "emulator_test_support.hpp"
#include "exit_drain.hpp"
#include "start_descriptors.hpp"
#include "guest_end.hpp"
#include "in_process_service.hpp"
#include "in_process_service_testing.hpp"
#include "platform/graphics_wait_figures.hpp"
#include "virgl_renderer.hpp"

#include <array>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <memory>
#include <poll.h>
#include <stdexcept>
#include <string_view>

namespace uml::gpu::testing {
namespace {

void forceRepeatedFailure(StartupFailure failure)
{
    for (unsigned iteration = 0; iteration < 16; ++iteration) {
        const auto before = descriptorCount();
        failNextStartup(failure);
        requireThrows<std::runtime_error>([] {
            InProcessGpuService service {InProcessGpuOptions {}};
        });
        require(descriptorCount() == before);
    }
}

void endpointsTransferExactlyOnce()
{
    InProcessGpuOptions options;
    options.vncPort = 0;
    options.width = 64;
    options.height = 64;
    InProcessGpuService service {std::move(options)};
    const auto transportName = service.takeConnectionName();
    const auto inputName = service.takeInputConnectionName();
    const int transport = descriptorFromName(transportName);
    const int input = descriptorFromName(inputName);
    require(transport >= 0 && input >= 0);

    requireThrows<std::logic_error>(
        [&] { (void)service.takeConnectionName(); });
    requireThrows<std::logic_error>(
        [&] { (void)service.takeInputConnectionName(); });
    require(::close(transport) == 0);
    require(::close(input) == 0);
    service.stop();
}

void refusedStartClosesBothGpuEndpoints()
{
    const auto emulator = uml::testing::make_emulator(
        [](int, char* const[], char* const[]) -> int {
            uml::testing::fail("the refused launch entered the kernel");
        });
    const auto before = descriptorCount();
    {
        InProcessGpuOptions options;
        options.vncPort = 0;
        options.width = 64;
        options.height = 64;
        InProcessGpuService service {std::move(options)};
        std::vector<std::string> arguments {"uml-test", "--execution-engine=invalid"};
        uml::emulator::StartDescriptors descriptors;
        descriptors.append_virtio(arguments, service.takeConnectionDescriptor(),
            protocol::virtioGpuDeviceId);
        descriptors.append(arguments, "uml_vnc_input.fd=",
            service.takeInputConnectionDescriptor());
        const char* argv[]{arguments[0].c_str(), arguments[1].c_str(),
            arguments[2].c_str(), arguments[3].c_str()};
        require(uml::emulator::run_with_descriptors(emulator.get(), 4, argv,
                    nullptr, std::move(descriptors)) == -UML_EMULATOR_INVALID_ARGUMENT,
            "the GPU launch was not refused");
        service.stopConnection();
    }
    // Both service threads are gone. The input datagram has no stream EOF.
    require(descriptorCount() == before,
        "the refused GPU launch retained a transport or input endpoint");
}

void transferredEndpointsAreNotClosedByService()
{
    const auto before = descriptorCount();
    std::vector<UniqueDescriptor> replacements;
    int transport = -1;
    int input = -1;
    {
        InProcessGpuOptions options;
        options.vncPort = 0;
        options.width = 64;
        options.height = 64;
        auto service = std::make_unique<InProcessGpuService>(
            std::move(options));
        transport = descriptorFromName(service->takeConnectionName());
        input = descriptorFromName(service->takeInputConnectionName());
        require(transport != input);
        require(::close(transport) == 0);
        require(::close(input) == 0);

        bool reusedTransport = false;
        bool reusedInput = false;
        for (unsigned attempt = 0;
             attempt < 64 && (!reusedTransport || !reusedInput);
             ++attempt) {
            auto replacement = openTestDescriptor();
            reusedTransport = reusedTransport ||
                replacement.get() == transport;
            reusedInput = reusedInput || replacement.get() == input;
            replacements.push_back(std::move(replacement));
        }
        require(reusedTransport && reusedInput);
        service->stop();
        service.reset();
        for (const auto& replacement : replacements)
            require(::fcntl(replacement.get(), F_GETFD) >= 0);
    }
    replacements.clear();
    require(descriptorCount() == before);
}

void stopWithoutEndpointTransferIsBalanced()
{
    const auto before = descriptorCount();
    {
        InProcessGpuOptions options;
        options.vncPort = 0;
        options.width = 64;
        options.height = 64;
        InProcessGpuService service {std::move(options)};
        service.stop();
        service.stop();
    }
    require(descriptorCount() == before);
}

void partialFrameStopUsesOwnedWake(bool partialPayload)
{
    const auto before = descriptorCount();
    {
        InProcessGpuOptions options;
        options.vncPort = 0;
        options.width = 64;
        options.height = 64;
        InProcessGpuService service {std::move(options)};
        const int transport =
            descriptorFromName(service.takeConnectionName());
        require(transport >= 0);
        writePartialFrame(transport, partialPayload);

        service.stop();
        require(::close(transport) == 0);
    }
    require(descriptorCount() == before);
}

/*
 * The guest endpoint of the vhost-user control socket must stay blocking.
 *
 * With in-band notifications negotiated the front-end's only queue
 * notification is a synchronous VHOST_USER_VRING_KICK round trip on this
 * socket, and virtqueue_notify() latches vq->broken permanently and
 * irreversibly the moment that round trip reports a failure. A blocking
 * endpoint is what makes every remaining failure a genuine one: there is no
 * would-block to mistake for a dead backend, and a reply delayed behind GPU
 * work -- a request that arrives while a queue runs waits for it -- is
 * waited out rather than failed.
 */
void guestTransportEndpointBlocks()
{
    InProcessGpuOptions options;
    options.vncPort = 0;
    options.width = 64;
    options.height = 64;
    InProcessGpuService service {std::move(options)};
    const int transport = descriptorFromName(service.takeConnectionName());
    require(transport >= 0);

    const int flags = ::fcntl(transport, F_GETFL);
    require(flags >= 0);
    require((flags & O_NONBLOCK) == 0);

    service.stop();
    require(::close(transport) == 0);
}

/* A request the guest queues while the service holds its requests must stay
 * in the ring, and the held service must run it once released. The release
 * must wake a server that has nothing else to do. `socket` is the guest end of
 * the connection the request travels on. */
void heldRequestRunsAfterRelease(InProcessGpuService& service, int socket)
{
    const SplitRing ring;
    publishHeldRequest(ring);
    constexpr std::uint8_t sentinel = 0x5a;
    std::memset(ring.memory().data() + displayInfoResponseOffset, sentinel,
        sizeof(protocol::GpuControlHeader));
    const auto responseType = [&] {
        protocol::GpuControlHeader response {};
        std::memcpy(
            &response,
            ring.memory().data() + displayInfoResponseOffset,
            sizeof(response));
        return response.type;
    };

    negotiateProtocolFeatures(socket, protocol::protocolFeatureReplyAck);
    configureMemory(socket, ring.descriptor());
    const auto channels = startQueue(socket, ring);
    writeKick(channels.kick);
    pollfd call {.fd = channels.call.readEnd.get(), .events = POLLIN};
    require(::poll(&call, 1, 200) == 0);
    require(ring.usedIndex() == 0);
    require(ring.memory()[displayInfoResponseOffset] == sentinel);

    service.releaseRequests();
    awaitCall(channels.call.readEnd.get());
    require(ring.usedIndex() == 1);
    require(responseType() == static_cast<std::uint32_t>(
        protocol::GpuResponse::errorInvalidResource));
}

/* The application holds the GPU's requests before it enters the background,
 * through the service it created. */
void holdRequestsHoldsTheServicesRequests()
{
    InProcessGpuOptions options;
    options.vncPort = 0;
    options.width = 64;
    options.height = 64;
    InProcessGpuService service {std::move(options)};
    UniqueDescriptor transport {descriptorFromName(service.takeConnectionName())};
    UniqueDescriptor input {descriptorFromName(service.takeInputConnectionName())};
    require(service.holdRequests(std::chrono::milliseconds {100}));
    /* The guest's display is a question the service answers whether or not its
     * requests are held. Nothing has bound a scanout, so it is not on, whether
     * or not the service has made its display yet. */
    require(!service.guestScanoutActive().value_or(false));

    heldRequestRunsAfterRelease(service, transport.get());

    /* Holding again, with nothing running, is quiet and holds the next one. */
    require(service.holdRequests(std::chrono::milliseconds {100}));
    service.releaseRequests();
    require(!uml::platform::graphicsWaitFigures().snapshot().held);
    /* One stopped while held is not released: the graphics wait record must
     * not take the next one for held. */
    require(service.holdRequests(std::chrono::milliseconds {100}));
    require(uml::platform::graphicsWaitFigures().snapshot().held);
    service.stop();
    require(!uml::platform::graphicsWaitFigures().snapshot().held,
            "a stopped service left the record's hold set");
}

/* A service that is destroyed without stop() does not leave the process's
 * background hold (the flag that keeps the renderer's memory reclaim from the
 * host's GPU) set for the next one. */
void aServiceDestroyedWithoutStopLeavesNoBackgroundHold()
{
    {
        InProcessGpuOptions options;
        options.vncPort = 0;
        options.width = 64;
        options.height = 64;
        InProcessGpuService service {std::move(options)};
        UniqueDescriptor transport {descriptorFromName(service.takeConnectionName())};
        UniqueDescriptor input {descriptorFromName(service.takeInputConnectionName())};
        require(service.holdRequests(std::chrono::milliseconds {100}));
        require(VirglRenderer::backgroundHeld(), "a held service did not set the background hold");
    }
    require(!VirglRenderer::backgroundHeld(),
            "a service destroyed without stop() left the background hold set");
    require(!uml::platform::graphicsWaitFigures().snapshot().held,
            "a destroyed service left the record's hold set");
}

/* The hold that waits for the guest's requests to be quiet closes the same gate:
 * a service with no request in sight is held at once, and what the guest sent
 * behind it runs after the release, as for any hold; a service that is held
 * says so and is left as it is. */
void holdRequestsWhenQuietHoldsTheServicesRequests()
{
    InProcessGpuOptions options;
    options.vncPort = 0;
    options.width = 64;
    options.height = 64;
    InProcessGpuService service {std::move(options)};
    UniqueDescriptor transport {descriptorFromName(service.takeConnectionName())};
    UniqueDescriptor input {descriptorFromName(service.takeInputConnectionName())};
    const auto quiet = service.holdRequestsWhenQuiet(
        std::chrono::milliseconds {20},
        RequestGate::Clock::now() + std::chrono::milliseconds {2000},
        std::chrono::milliseconds {100});
    require(quiet.outcome == RequestGate::Quiet::idle && quiet.drained,
        "a service with no request was not quiet");
    require(service.requestsHeld());

    heldRequestRunsAfterRelease(service, transport.get());

    require(service.holdRequests(std::chrono::milliseconds {100}));
    const auto held = service.holdRequestsWhenQuiet(
        std::chrono::milliseconds {20},
        RequestGate::Clock::now() + std::chrono::milliseconds {2000},
        std::chrono::milliseconds {100});
    require(held.outcome == RequestGate::Quiet::alreadyHeld, "a held service was waited on");
    service.releaseRequests();
    service.stop();
}

/* The display's frame counters are the display's own: the service has them
 * as soon as it has its display, whether or not its requests are held, and
 * none once it has let the display go. */
void displayStatisticsBelongToTheDisplay()
{
    InProcessGpuOptions options;
    options.vncPort = 0;
    options.width = 64;
    options.height = 64;
    InProcessGpuService service {std::move(options)};
    const auto before = service.displayStatistics();
    require(before.has_value());
    require(before->guestFrames == 0 && before->presentedFrames == 0 &&
        before->droppedFrames == 0 && before->cpuFallbackFrames == 0);
    require(service.holdRequests(std::chrono::milliseconds {100}));
    require(service.displayStatistics().has_value());
    service.releaseRequests();
    service.stop();
    require(!service.displayStatistics().has_value());
}

/* The rate the run was granted is the display's own too: the options state it,
 * the service reports it while it has its display, and nothing after. */
void displayRefreshRateBelongsToTheDisplay()
{
    InProcessGpuOptions options;
    options.vncPort = 0;
    options.width = 64;
    options.height = 64;
    InProcessGpuService sixty {std::move(options)};
    require(sixty.displayRefreshRate() == std::optional<std::uint32_t> {60U},
        "a display granted nothing has the 60 Hz mode");
    sixty.stop();
    require(!sixty.displayRefreshRate().has_value());
}

/* A guest that restarts itself is a new guest on the same machine. The next
 * connection serves it like the first, the old guest's endpoints are the
 * guest's to close, and a hold the application placed before the restart is
 * still in place, because the new device starts closed to the guest. */
void nextConnectionServesTheNextGuest()
{
    const auto before = descriptorCount();
    {
        InProcessGpuOptions options;
        options.vncPort = 0;
        options.width = 64;
        options.height = 64;
        InProcessGpuService service {std::move(options)};
        {
            UniqueDescriptor transport {
                descriptorFromName(service.takeConnectionName())};
            UniqueDescriptor input {
                descriptorFromName(service.takeInputConnectionName())};
            require(service.holdRequests(std::chrono::milliseconds {100}));
            heldRequestRunsAfterRelease(service, transport.get());
            require(service.holdRequests(std::chrono::milliseconds {100}));
            /* The old guest goes: its endpoints close here. */
        }
        service.startNextConnection();
        require(service.requestsHeld());

        UniqueDescriptor transport {
            descriptorFromName(service.takeConnectionName())};
        UniqueDescriptor input {
            descriptorFromName(service.takeInputConnectionName())};
        requireThrows<std::logic_error>(
            [&] { (void)service.takeConnectionName(); });
        requireThrows<std::logic_error>(
            [&] { (void)service.takeInputConnectionName(); });
        heldRequestRunsAfterRelease(service, transport.get());
        require(!service.requestsHeld());

        /* And again: the connection after that one is as good. */
        transport = {};
        input = {};
        service.startNextConnection();
        require(!service.requestsHeld());
        UniqueDescriptor last {
            descriptorFromName(service.takeConnectionName())};
        UniqueDescriptor lastInput {
            descriptorFromName(service.takeInputConnectionName())};
        require(service.holdRequests(std::chrono::milliseconds {100}));
        heldRequestRunsAfterRelease(service, last.get());
        service.stop();
    }
    require(descriptorCount() == before);
}

/* Fenced control requests a rendering guest has in flight, queued in `ring`
 * one after another: a SUBMIT_3D on a Venus ring, header only, so a device
 * that ran it would answer with an error and not with success. */
class FencedRequests {
public:
    static constexpr std::size_t requestsOffset = 0x300;
    static constexpr std::size_t responsesOffset = 0x800;
    static constexpr std::size_t stride = 0x40;
    static constexpr std::uint32_t flags =
        protocol::gpuFlagFence | protocol::gpuFlagInfoRingIndex;

    explicit FencedRequests(const SplitRing& ring) : ring_(ring) {}

    void append(std::uint64_t fenceId)
    {
        const std::uint16_t index = published_;
        const std::uint16_t first = static_cast<std::uint16_t>(2U * index);
        const auto chain = requestChain(
            requestsOffset + index * stride,
            sizeof(protocol::GpuControlHeader),
            responsesOffset + index * stride,
            sizeof(protocol::GpuControlHeader),
            first);
        descriptors_[first] = chain[0];
        descriptors_[first + 1U] = chain[1];
        protocol::GpuControlHeader request {};
        request.type =
            static_cast<std::uint32_t>(protocol::GpuCommand::submit3d);
        request.flags = flags;
        request.fenceId = fenceId;
        request.contextId = 7;
        request.ringIndex = 2;
        std::memcpy(
            ring_.memory().data() + requestsOffset + index * stride,
            &request,
            sizeof(request));
        std::memset(
            ring_.memory().data() + responsesOffset + index * stride,
            0xa5,
            sizeof(request));
        ring_.writeDescriptors(descriptors_);
        const std::array<std::uint16_t, 1> head {first};
        ring_.writeHeads(head, index);
        ++published_;
        ring_.setAvailableIndex(published_);
    }

    /* Requires request `index`, queued with `fenceId`, to have completed with
     * success that carries its fence back. */
    void requireAnswered(std::uint16_t index, std::uint64_t fenceId) const
    {
        require(ring_.usedIndex() > index);
        require(ring_.usedElement(index).id == 2U * index);
        require(ring_.usedElement(index).length ==
            sizeof(protocol::GpuControlHeader));
        protocol::GpuControlHeader answer {};
        std::memcpy(
            &answer,
            ring_.memory().data() + responsesOffset + index * stride,
            sizeof(answer));
        require(answer.type ==
            static_cast<std::uint32_t>(protocol::GpuResponse::okNoData));
        require(answer.flags == flags);
        require(answer.fenceId == fenceId);
        require(answer.contextId == 7);
        require(answer.ringIndex == 2);
    }

private:
    const SplitRing& ring_;
    std::array<protocol::VirtqueueDescriptor, 8> descriptors_ {};
    std::uint16_t published_ {};
};

/* A guest that ends behind the application's hold, as an Android guest that
 * reboots in the background does, cannot finish stopping while its GPU
 * requests wait in the ring: its shutdown waits for them. The guest's end,
 * reported through the registry the runtime calls, turns the hold to
 * discarding: each request, those waiting and those that arrive, completes as
 * success with its fence, and none reaches the renderer. The hold itself stays:
 * the next guest finds it as a plain one. */
void theGuestEndingDiscardsTheHeldRequests()
{
    const auto before = descriptorCount();
    {
        InProcessGpuOptions options;
        options.vncPort = 0;
        options.width = 64;
        options.height = 64;
        InProcessGpuService service {std::move(options)};
        {
            UniqueDescriptor transport {
                descriptorFromName(service.takeConnectionName())};
            UniqueDescriptor input {
                descriptorFromName(service.takeInputConnectionName())};
            require(service.holdRequests(std::chrono::milliseconds {100}));

            const SplitRing ring;
            FencedRequests requests {ring};
            requests.append(0x1000'0000'0000'0001ULL);
            negotiateProtocolFeatures(
                transport.get(), protocol::protocolFeatureReplyAck);
            configureMemory(transport.get(), ring.descriptor());
            const auto channels = startQueue(transport.get(), ring);
            writeKick(channels.kick);
            pollfd call {.fd = channels.call.readEnd.get(), .events = POLLIN};
            require(::poll(&call, 1, 200) == 0);
            require(ring.usedIndex() == 0);

            uml::device::notify_guest_end();
            awaitCall(channels.call.readEnd.get());
            require(ring.usedIndex() == 1);
            requests.requireAnswered(0, 0x1000'0000'0000'0001ULL);
            require(service.requestsHeld());

            requests.append(0x1000'0000'0000'0002ULL);
            writeKick(channels.kick);
            awaitCall(channels.call.readEnd.get());
            require(ring.usedIndex() == 2);
            requests.requireAnswered(1, 0x1000'0000'0000'0002ULL);
            /* The old guest goes: its endpoints close here. */
        }
        service.startNextConnection();
        require(service.requestsHeld());

        UniqueDescriptor transport {
            descriptorFromName(service.takeConnectionName())};
        UniqueDescriptor input {
            descriptorFromName(service.takeInputConnectionName())};
        /* A plain hold again: the request waits, and runs when it opens. */
        heldRequestRunsAfterRelease(service, transport.get());
        require(!service.requestsHeld());
        service.stop();
    }
    require(descriptorCount() == before);
}

/* A guest that ends with the gate open has nothing held, and everything it
 * sent runs. */
void aGuestThatEndsBehindAnOpenGateRunsItsRequests()
{
    const auto before = descriptorCount();
    {
        InProcessGpuOptions options;
        options.vncPort = 0;
        options.width = 64;
        options.height = 64;
        InProcessGpuService service {std::move(options)};
        UniqueDescriptor transport {
            descriptorFromName(service.takeConnectionName())};
        UniqueDescriptor input {
            descriptorFromName(service.takeInputConnectionName())};
        const SplitRing ring;
        publishDisplayInfoRequest(ring);
        negotiateProtocolFeatures(
            transport.get(), protocol::protocolFeatureReplyAck);
        configureMemory(transport.get(), ring.descriptor());
        const auto channels = startQueue(transport.get(), ring);

        uml::device::notify_guest_end();
        require(!service.requestsHeld());
        writeKick(channels.kick);
        awaitCall(channels.call.readEnd.get());
        protocol::GpuControlHeader response {};
        std::memcpy(
            &response,
            ring.memory().data() + displayInfoResponseOffset,
            sizeof(response));
        require(response.type == static_cast<std::uint32_t>(
            protocol::GpuResponse::okDisplayInfo));
        service.stop();
    }
    require(descriptorCount() == before);
}

/* The application can enter the background just after the guest said it is
 * ending, and a hold placed then holds a guest that can no longer stop: it
 * discards from the start. The next guest finds a plain hold. */
void aHoldAfterTheGuestEndedDiscards()
{
    const auto before = descriptorCount();
    {
        InProcessGpuOptions options;
        options.vncPort = 0;
        options.width = 64;
        options.height = 64;
        InProcessGpuService service {std::move(options)};
        {
            UniqueDescriptor transport {
                descriptorFromName(service.takeConnectionName())};
            UniqueDescriptor input {
                descriptorFromName(service.takeInputConnectionName())};
            uml::device::notify_guest_end();
            require(!service.requestsHeld());
            require(service.holdRequests(std::chrono::milliseconds {100}));
            require(service.requestsHeld());

            const SplitRing ring;
            FencedRequests requests {ring};
            requests.append(0x42);
            negotiateProtocolFeatures(
                transport.get(), protocol::protocolFeatureReplyAck);
            configureMemory(transport.get(), ring.descriptor());
            const auto channels = startQueue(transport.get(), ring);
            writeKick(channels.kick);
            awaitCall(channels.call.readEnd.get());
            require(ring.usedIndex() == 1);
            requests.requireAnswered(0, 0x42);
        }
        service.startNextConnection();
        require(service.requestsHeld());
        UniqueDescriptor transport {
            descriptorFromName(service.takeConnectionName())};
        UniqueDescriptor input {
            descriptorFromName(service.takeInputConnectionName())};
        heldRequestRunsAfterRelease(service, transport.get());
        service.stop();
    }
    require(descriptorCount() == before);
}

/* A hold of that kind that lands after the guest said it is ending discards, as
 * the plain hold does. */
void aQuietHoldAfterTheGuestEndedDiscards()
{
    InProcessGpuOptions options;
    options.vncPort = 0;
    options.width = 64;
    options.height = 64;
    InProcessGpuService service {std::move(options)};
    UniqueDescriptor transport {descriptorFromName(service.takeConnectionName())};
    UniqueDescriptor input {descriptorFromName(service.takeInputConnectionName())};
    uml::device::notify_guest_end();
    require(!service.requestsHeld());
    const auto result = service.holdRequestsWhenQuiet(
        std::chrono::milliseconds {20},
        RequestGate::Clock::now() + std::chrono::milliseconds {2000},
        std::chrono::milliseconds {100});
    require(result.outcome == RequestGate::Quiet::idle && service.requestsHeld());

    const SplitRing ring;
    FencedRequests requests {ring};
    requests.append(0x42);
    negotiateProtocolFeatures(transport.get(), protocol::protocolFeatureReplyAck);
    configureMemory(transport.get(), ring.descriptor());
    const auto channels = startQueue(transport.get(), ring);
    writeKick(channels.kick);
    awaitCall(channels.call.readEnd.get());
    require(ring.usedIndex() == 1, "the held guest's request was not completed by the discarding gate");
    requests.requireAnswered(0, 0x42);
    service.stop();
}

/* A connection that cannot be opened leaves the service as it says it does.
 * One that fails before the old connection is touched leaves that connection
 * in place; one that fails after leaves none, with its descriptors given
 * back, and the call can be made again. */
void failedNextConnectionLeavesTheServiceRecoverable()
{
    const auto before = descriptorCount();
    {
        InProcessGpuOptions options;
        options.vncPort = 0;
        options.width = 64;
        options.height = 64;
        InProcessGpuService service {std::move(options)};

        failNextStartup(StartupFailure::afterInputSocketPair);
        requireThrows<std::runtime_error>(
            [&] { service.startNextConnection(); });
        /* The connection that was there is untouched, endpoints included. */
        UniqueDescriptor transport {
            descriptorFromName(service.takeConnectionName())};
        UniqueDescriptor input {
            descriptorFromName(service.takeInputConnectionName())};
        require(::fcntl(transport.get(), F_GETFD) >= 0);

        for (const auto failure :
             {StartupFailure::afterTransportSocketPair,
              StartupFailure::workerEntry}) {
            failNextStartup(failure);
            requireThrows<std::runtime_error>(
                [&] { service.startNextConnection(); });
            requireThrows<std::logic_error>(
                [&] { (void)service.takeConnectionName(); });
            /* And it says why: there is no connection, not that its endpoint
             * went already. */
            try {
                (void)service.takeInputConnectionName();
                require(false, "a service without a connection has an input");
            } catch (const std::logic_error& error) {
                require(
                    std::string_view {error.what()}.find("no connection") !=
                        std::string_view::npos,
                    "the error does not say there is no connection");
            }
        }
        transport = {};
        input = {};

        service.startNextConnection();
        transport = UniqueDescriptor {
            descriptorFromName(service.takeConnectionName())};
        input = UniqueDescriptor {
            descriptorFromName(service.takeInputConnectionName())};
        require(service.holdRequests(std::chrono::milliseconds {100}));
        heldRequestRunsAfterRelease(service, transport.get());
        service.stop();
        /* A stopped service has no display to carry on. */
        requireThrows<std::logic_error>(
            [&] { service.startNextConnection(); });
    }
    require(descriptorCount() == before);
}

} // namespace

/* The process is about to end with nothing unwound (a signal, the guest
 * kernel's exit): the service is among the callbacks the exit drain runs, and
 * it holds the guest's requests, so that nothing more reaches the host's GPU,
 * and waits for what the renderer has. The drain is once per process, so
 * this is the last test. */
void theExitDrainHoldsTheServicesRequests()
{
    require(uml::device::start_exit_drain());
    InProcessGpuOptions options;
    options.vncPort = 0;
    options.width = 64;
    options.height = 64;
    InProcessGpuService service {std::move(options)};
    UniqueDescriptor transport {descriptorFromName(service.takeConnectionName())};
    UniqueDescriptor input {descriptorFromName(service.takeInputConnectionName())};
    require(!service.requestsHeld());
    const auto outcome = uml::device::drain_before_exit(
        std::chrono::milliseconds {5000});
    require(outcome == uml::device::ExitDrainOutcome::settled,
        "the exit drain did not settle a service with nothing running");
    require(service.requestsHeld(),
        "the exit drain left the service's requests open to the guest");
    /* A service that is gone is not called: its registration ended with it. */
    service.stop();
}

void runInProcessServiceTests()
{
    holdRequestsHoldsTheServicesRequests();
    aServiceDestroyedWithoutStopLeavesNoBackgroundHold();
    holdRequestsWhenQuietHoldsTheServicesRequests();
    aQuietHoldAfterTheGuestEndedDiscards();
    displayStatisticsBelongToTheDisplay();
    displayRefreshRateBelongsToTheDisplay();
    nextConnectionServesTheNextGuest();
    theGuestEndingDiscardsTheHeldRequests();
    aGuestThatEndsBehindAnOpenGateRunsItsRequests();
    aHoldAfterTheGuestEndedDiscards();
    failedNextConnectionLeavesTheServiceRecoverable();
    guestTransportEndpointBlocks();
    forceRepeatedFailure(StartupFailure::afterTransportSocketPair);
    forceRepeatedFailure(StartupFailure::afterInputSocketPair);
    forceRepeatedFailure(StartupFailure::workerEntry);
    endpointsTransferExactlyOnce();
    refusedStartClosesBothGpuEndpoints();
    transferredEndpointsAreNotClosedByService();
    stopWithoutEndpointTransferIsBalanced();
    partialFrameStopUsesOwnedWake(false);
    partialFrameStopUsesOwnedWake(true);
    theExitDrainHoldsTheServicesRequests();
}

} // namespace uml::gpu::testing
