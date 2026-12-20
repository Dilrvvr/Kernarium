// SPDX-License-Identifier: GPL-2.0-or-later

#include "gpu_vhost_user_server.hpp"

#include "busy_context_parking.hpp"
#include "deferred_fences.hpp"
#include "platform/descriptor.hpp"
#include "platform/graphics_wait_figures.hpp"
#include "protocol.hpp"
#include "unique_descriptor.hpp"
#include "vhost_user_device.hpp"
#include "virtio_gpu_device.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <sys/event.h>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#if UML_GPU_DEVICE_TESTING
#include "gpu_vhost_user_server_testing.hpp"
#endif

namespace uml::gpu {
namespace {

/* The kqueue's identifier for the timer that trims idle guest contexts. The
 * fence timer's is deferred_fences.hpp's. */
constexpr std::uintptr_t idleTrimTimerIdentifier = 2;
/* The timers of the memory report: a change of graphics memory arms the first
 * for a short coalescing delay on whichever thread made it, and a refused
 * allocation for a millisecond; the second is armed on this thread for the
 * moment a sustained pressure, a calm or a held-back refusal event is due. */
constexpr std::uintptr_t memoryTickTimerIdentifier = 3;
constexpr std::uintptr_t memoryDeadlineTimerIdentifier = 4;
constexpr std::int64_t memoryTickMicroseconds = 250'000;
constexpr std::int64_t memoryRefusalTickMicroseconds = 1'000;
/* How often a flushed scanout whose texture is not ready is looked at again:
 * a frame shown within this of its texture's completion is on time at 60 Hz
 * with room to spare, and each look costs a few atomic reads. */
constexpr std::intptr_t pendingScanoutPollMicroseconds = 500;

template<typename Value>
Value loadUnaligned(const void* address)
{
    Value value {};
    std::memcpy(&value, address, sizeof(value));
    return value;
}

using uml::platform::GraphicsActivity;
using uml::platform::ScopedGraphicsCall;

[[nodiscard]] uml::platform::GraphicsWaitFigures& waitFiguresOfGpu() noexcept
{
    return uml::platform::graphicsWaitFigures();
}

/* The command, context and, for a creation, the size a request asks for, as
 * the wait figures name a call (platform/graphics_wait_figures.hpp). */
struct CallSubject final {
    std::uint32_t command {};
    std::uint32_t context {};
    std::uint64_t sizeA {};
    std::uint64_t sizeB {};
};

[[nodiscard]] CallSubject callSubject(
    std::span<const std::uint8_t> request) noexcept
{
    CallSubject subject;
    if (request.size() < sizeof(protocol::GpuControlHeader))
        return subject;
    const auto header =
        loadUnaligned<protocol::GpuControlHeader>(request.data());
    subject.command = header.type;
    subject.context = header.contextId;
    const auto pair = [](std::uint32_t low, std::uint32_t high) {
        return static_cast<std::uint64_t>(low) |
            static_cast<std::uint64_t>(high) << 32U;
    };
    switch (static_cast<protocol::GpuCommand>(header.type)) {
    case protocol::GpuCommand::resourceCreate2d:
        if (request.size() >= sizeof(protocol::GpuResourceCreate2d)) {
            const auto create =
                loadUnaligned<protocol::GpuResourceCreate2d>(request.data());
            subject.sizeA = pair(create.width, create.height);
            subject.sizeB = pair(1, create.format);
        }
        break;
    case protocol::GpuCommand::resourceCreate3d:
        if (request.size() >= sizeof(protocol::GpuResourceCreate3d)) {
            const auto create =
                loadUnaligned<protocol::GpuResourceCreate3d>(request.data());
            subject.sizeA = pair(create.width, create.height);
            subject.sizeB = pair(create.depth, create.format);
        }
        break;
    case protocol::GpuCommand::resourceCreateBlob:
        if (request.size() >= sizeof(protocol::GpuResourceCreateBlob)) {
            subject.sizeA =
                loadUnaligned<protocol::GpuResourceCreateBlob>(request.data())
                    .size;
        }
        break;
    default:
        break;
    }
    return subject;
}

/* The response type of an error reply, or 0. */
[[nodiscard]] std::uint32_t errorReplyType(
    const std::vector<std::uint8_t>& response) noexcept
{
    if (response.size() < sizeof(protocol::GpuControlHeader))
        return 0;
    const auto type =
        loadUnaligned<protocol::GpuControlHeader>(response.data()).type;
    return type >= static_cast<std::uint32_t>(
                       protocol::GpuResponse::errorUnspecified)
        ? type
        : 0;
}

class GpuVhostUserDevice final : public uml::virtio::VhostUserDevice {
public:
    GpuVhostUserDevice(
        std::shared_ptr<Display> display,
        std::string vncBindAddress,
        std::uint32_t dotsPerInch,
        BusyContextParking parking,
        DeferredFences::Clock::duration fenceWindow
#if UML_GPU_DEVICE_TESTING
        ,
        testing::VirtioGpuDeviceDependencies& dependencies
#endif
        )
        : sharedDisplay_(std::move(display))
        , display_(*sharedDisplay_)
        , vncBindAddress_(std::move(vncBindAddress))
        , gpu_(
#if UML_GPU_DEVICE_TESTING
              dependencies,
#else
              display_,
#endif
              [this](
                  std::uint64_t address,
                  std::span<std::uint8_t> destination) {
                  return readGuest(address, destination);
              },
              [this](std::uint64_t address, std::size_t length) {
                  return mapper_(address, length);
              },
              dotsPerInch)
        , hasEdid_(dotsPerInch != 0)
        , parking_(parking)
        , eventQueue_(::kqueue())
        , fences_(fenceWindow)
#if UML_GPU_DEVICE_TESTING
        , dependencies_(dependencies)
#endif
    {
        if (eventQueue_.get() < 0)
            throw std::runtime_error("creating GPU event queue failed");
        uml::platform::configureDescriptorOrThrow(
            eventQueue_.get(),
            {.closeOnExec = true},
            "close-on-exec descriptor");
        addFenceTimer(eventQueue_.get());
        fences_.publishTo(&waitFiguresOfGpu());
#if UML_GPU_DEVICE_TESTING
        observeFenceTimer(eventQueue_.get(), [this](std::intptr_t microseconds) {
            dependencies_.fenceTimerArmed(microseconds);
        });
#endif
        const int resizeDescriptor = display_.resizeEventDescriptor();
        if (resizeDescriptor >= 0) {
            struct kevent change {};
            EV_SET(
                &change,
                static_cast<std::uintptr_t>(resizeDescriptor),
                EVFILT_READ,
                EV_ADD | EV_ENABLE,
                0,
                0,
                nullptr);
            int result;
            do {
                result = ::kevent(
                    eventQueue_.get(), &change, 1, nullptr, 0, nullptr);
            } while (result < 0 && errno == EINTR);
            if (result < 0) {
                throw std::runtime_error(
                    "registering GPU display-resize event failed");
            }
        }
        gpu_.setMemoryWake([this](VirtioGpuDevice::MemoryWake wake) {
            armMemoryTick(wake == VirtioGpuDevice::MemoryWake::immediate);
        });
    }

    /* The ledger's observer reaches this device's queue from other threads,
     * so it goes before the queue does. */
    ~GpuVhostUserDevice() override
    {
        gpu_.setMemoryWake({});
#if UML_GPU_DEVICE_TESTING
        observeFenceTimer(eventQueue_.get(), {});
#endif
    }

    [[nodiscard]] const char* name() const noexcept override
    {
        return "Virtio-GPU";
    }

    [[nodiscard]] std::uint64_t features() const noexcept override
    {
        return protocol::virtioGpuFeatureVirgl |
            (hasEdid_ ? protocol::virtioGpuFeatureEdid : 0U) |
            protocol::virtioGpuFeatureResourceBlob |
            protocol::virtioGpuFeatureContextInit |
            protocol::virtioGpuFeatureUmlVirglContextFence |
            (gpu_.offersMemoryReport()
                    ? protocol::virtioGpuFeatureUmlMemoryReport
                    : 0U) |
            protocol::virtioGpuFeatureUmlColor |
            (gpu_.offersScanout10Bit()
                    ? protocol::virtioGpuFeatureUmlScanout10Bit
                    : 0U);
    }

    void featuresNegotiated(std::uint64_t features) noexcept override
    {
        gpu_.featuresNegotiated(features);
    }

    /* A guest that slept describes its frames again when it wakes. */
    void ringEnabledAgain(std::uint32_t queueIndex) noexcept override
    {
        if (queueIndex == protocol::gpuControlQueue)
            gpu_.controlQueueResumed();
    }

    [[nodiscard]] std::size_t queueCount() const noexcept override
    {
        return protocol::gpuQueueCount;
    }

    [[nodiscard]] std::vector<std::uint8_t> configuration() const override
    {
        const auto config = gpu_.config();
        const auto* bytes = reinterpret_cast<const std::uint8_t*>(&config);
        return {bytes, bytes + sizeof(config)};
    }

    void configurationRead(
        std::uint32_t offset,
        std::uint32_t size) noexcept override
    {
        gpu_.recordConfigRead(offset, size);
    }

    void writeConfiguration(
        std::uint32_t offset,
        std::uint32_t flags,
        std::span<const std::uint8_t> bytes) override
    {
        constexpr std::uint32_t configSize = sizeof(protocol::GpuConfig);
        constexpr std::uint32_t eventsClearOffset =
            offsetof(protocol::GpuConfig, eventsClear);
        constexpr std::uint32_t eventsClearEnd =
            eventsClearOffset + sizeof(protocol::GpuConfig::eventsClear);
        const bool validFlag =
            flags == protocol::configFlagWritable ||
            flags == protocol::configFlagMigration;
        const bool validRange =
            !bytes.empty() && offset <= configSize &&
            bytes.size() <= configSize - offset;
        const bool writableRange =
            offset >= eventsClearOffset && offset <= eventsClearEnd &&
            bytes.size() <= eventsClearEnd - offset;
        if (!validFlag || !validRange ||
            (flags == protocol::configFlagWritable && !writableRange)) {
            throw std::runtime_error("invalid Virtio-GPU config write");
        }
        if (flags == protocol::configFlagWritable) {
            std::uint32_t clearEvents = 0;
            const auto relativeOffset =
                static_cast<std::size_t>(offset - eventsClearOffset);
            std::memcpy(
                reinterpret_cast<std::uint8_t*>(&clearEvents) + relativeOffset,
                bytes.data(),
                bytes.size());
            gpu_.clearEvents(clearEvents);
            if ((clearEvents & protocol::gpuEventDisplay) != 0 &&
                gpu_.displayEventPending()) {
                configChangePending_ = true;
            }
            if ((clearEvents & protocol::gpuEventMemory) != 0 &&
                gpu_.memoryEventPending()) {
                memoryChangePending_ = true;
            }
        }
    }

    [[nodiscard]] uml::platform::GraphicsWaitFigures*
        waitFigures() noexcept override
    {
        return &waitFiguresOfGpu();
    }

    [[nodiscard]] uml::virtio::VhostUserQueueResult processQueue(
        std::uint32_t index,
        std::uint64_t requestId,
        std::span<const std::uint8_t> request,
        std::size_t responseCapacity) override
    {
        const bool cursorQueue = index == protocol::gpuCursorQueue;
        /* A control request with no room even for an error header does not
         * run: it completes with nothing written. */
        if (!cursorQueue &&
            responseCapacity < sizeof(protocol::GpuControlHeader)) {
            return {.action = uml::virtio::VhostUserQueueAction::complete};
        }
        if (!fences_.empty() && !fences_.orderingRelaxed() &&
            fences_.gatesQueue() &&
            !gpu_.canProcessWhileFencesPending(request, cursorQueue)) {
            return {.action = uml::virtio::VhostUserQueueAction::retry};
        }

        const bool mayDefer = canDeferFence(cursorQueue, request);
        /* A fence on the device's timeline that the host answers at once
         * would reach the guest before an earlier one that is still held, and
         * the guest takes the earlier one as done with it. */
        if (!mayDefer && fences_.holdsDeviceTimeline() &&
            !fences_.orderingRelaxed() &&
            fencesDeviceTimeline(cursorQueue, request)) {
            return {.action = uml::virtio::VhostUserQueueAction::retry};
        }
        /* A fenced command answers on its timeline whether or not the
         * renderer takes its fence, and an answer that goes ahead of an
         * older held fence on the timeline completes that fence for the
         * guest. A command that fails has no fence to hold, so its answer is
         * held in the fence's place. */
        const auto timeline = fenceTimelineOf(cursorQueue, request);
        const bool answerOrdered =
            timeline && fences_.holdsFenceOn(*timeline);
        if ((mayDefer || answerOrdered) && fences_.full())
            return {.action = uml::virtio::VhostUserQueueAction::retry};
        /* Holding the command once the device has run it must not fail. */
        if (mayDefer)
            fences_.reserveDefer();
        /* Fences held already have the poll timer running. */
        const bool pollRunning = !fences_.empty();

        auto result = [&] {
            const auto subject = callSubject(request);
            const ScopedGraphicsCall call(waitFiguresOfGpu(),
                GraphicsActivity::command, subject.command, subject.context,
                subject.sizeA, subject.sizeB);
            return gpu_.processWithDeferredFence(
                request, cursorQueue, requestId, responseCapacity);
        }();
        if (const auto error = errorReplyType(result.response))
            waitFiguresOfGpu().noteErrorReply(error);
        if (isMemoryQuery(cursorQueue, request))
            armMemoryDeadline();
        if (result.destroyedContextId) {
            released_.erase(*result.destroyedContextId);
            /* The context's held commands complete on the next tick. */
            const bool held = !fences_.empty();
            fences_.forgetContext(*result.destroyedContextId);
            if (held)
                bringPollForward();
        }
        /* A command that hands the host work may be what a held fence waits
         * for, so a fence is likely to retire soon after it. */
        const bool handedWork = result.fence.has_value() ||
            (isSubmit3d(cursorQueue, request) &&
             answeredOk(result.response));
        if (result.fence) {
            if (!mayDefer)
                throw std::runtime_error("invalid deferred GPU fence");
            fences_.defer(
                requestId,
                loadUnaligned<protocol::GpuControlHeader>(request.data()),
                std::move(result.response),
                *result.fence,
                DeferredFences::Clock::now());
        }
        bool answerHeld = false;
        if (!result.fence && answerOrdered && fences_.holdsFenceOn(*timeline)) {
            fences_.deferAnswered(
                requestId,
                loadUnaligned<protocol::GpuControlHeader>(request.data()),
                std::move(result.response),
                *timeline,
                DeferredFences::Clock::now());
            answerHeld = true;
        }
        if (handedWork && !fences_.empty()) {
            /* The poll starts once the fence is held: a timer armed before
             * the device ran the command would spend its first interval on
             * the host's own encoding of that command, which the fence is not
             * waiting for yet. Every command that hands the host work starts
             * the intervals over, and brings a tick that is due later than
             * the first interval forward to it; a tick due sooner stays, so
             * that no run of commands can put a completion off. */
            fences_.restartBackoff();
            if (pollRunning)
                bringPollForward();
            else
                armPoll(fences_.nextPollMicroseconds());
        }
        if (result.fence || answerHeld) {
            armIdleTrimTimer();
            return {.action = uml::virtio::VhostUserQueueAction::defer};
        }
        if (fences_.empty() && gpu_.rendererHasPendingWork())
            bringPollForward();
        armIdleTrimTimer();
        return {
            .action = uml::virtio::VhostUserQueueAction::complete,
            .response = std::move(result.response),
        };
    }

    /* A Virgl context whose commands the host has not finished is kept from
     * handing it more once it has `fenceLimit` of them in flight, and what it
     * sends meanwhile waits in the server, in order, until its fences retire.
     * Its driver thread queues a command's work in a ring of 24 batches and a
     * command that finds the ring full sleeps in the call that is run, on
     * this thread, which then reads nothing else while a shader compiles: no
     * other context's request, no fence, no scanout. Every guest submission
     * carries a fence, so the fences held are the commands in flight; the
     * ring takes about two batches for each, so a few fences leave a wide
     * margin for one more. What no count of fences can see is a single
     * command that fills the ring by itself.
     *
     * A request orders itself by what it touches (parking_key): its context,
     * each resource it names, the scanout when it changes or presents it or
     * releases the resource that is shown, and the aperture when it maps,
     * unmaps or releases a mapped blob. It waits behind every earlier waiting
     * request that shares a key, whether or not its own context is busy, so
     * that nothing it does goes ahead of what came before it on the same
     * context, resource, scanout or aperture. Only a busy Virgl context
     * starts a wait. A request of the device's own context that names a
     * resource also waits behind the contexts that hold it, by the host's
     * ledger and by the requests that wait to attach it, except one that
     * changes or presents the scanout: a guest that parks orders what a
     * context drew by fences, and a compositor's frame is not held for what
     * another context has still to draw.
     *
     * What cannot wait is let through, never left at the head of the ring
     * for long: a request that carries a fence on the device's timeline
     * answers in order across contexts and cannot be moved behind others, and
     * a context that has as many requests waiting as it may, or that the
     * server's bounds ask to drain, has the contexts it waits for released:
     * those that have requests waiting under its keys, and those the requests
     * there wait behind (ParkVerdict::owners). A released context runs as it
     * did before any limit, until its fences fall below the limit; the head
     * of the ring waits for what it ran ahead of to run, one pass of the
     * server. */
    [[nodiscard]] ParkVerdict parkVerdict(
        std::uint32_t index,
        std::span<const std::uint8_t> request,
        const ParkedKeys& parked) override
    {
        if (parking_.fenceLimit == 0 || index == protocol::gpuCursorQueue ||
            request.size() < sizeof(protocol::GpuControlHeader)) {
            return {};
        }
        const auto header =
            loadUnaligned<protocol::GpuControlHeader>(request.data());
        const auto context = header.contextId;
        /* A command on the device's timeline of a context that has as many
         * fences in flight as it may, released or not, is held at the head of
         * the ring while a driver thread is inside a compile, for the bound at
         * the most: run now, its call would wait on the compiling thread, and
         * the service would read no other request, fence or scanout. A
         * context let run earlier is held in a later compile as well; a
         * command that was let run is not held again. Outside a compile, or
         * past the bound, it runs by the rules below. */
        if (fencesDeviceTimeline(false, request) && inFlightLimitReached(context) &&
            holdsForCompile(index, header)) {
            return {.kind = ParkVerdict::Kind::retry};
        }
        /* With nothing waiting, only a busy context starts a wait. */
        if (parked.empty() && !startsWaiting(context))
            return {};
        std::vector<std::uint64_t> keys;
        keys.reserve(4);
        bool waits = false;
        const auto join = [&](std::uint64_t key) {
            if (std::find(keys.begin(), keys.end(), key) != keys.end())
                return;
            keys.push_back(key);
            waits = waits || parked.contains(key);
        };
        if (context != 0)
            join(parking_key::context(context));
        if (const auto names = VirtioGpuDevice::orderingKeys(request)) {
            bool scanout = names->scanout;
            bool aperture = names->aperture;
            if (names->resource != 0) {
                join(parking_key::resource(names->resource));
                if (names->releases) {
                    /* What the release ends beyond the resource is state of
                     * the device, not of the request: what the device shows
                     * or maps of it now, and what a request that waits for
                     * it will show or map by the time the release runs. Such
                     * a request carries the resource's key and the
                     * scanout's or the aperture's, so a release of a
                     * resource with requests waiting joins either key that
                     * has requests waiting. */
                    const auto effects = gpu_.releaseEffects(names->resource);
                    const bool waitingOnIt =
                        parked.contains(parking_key::resource(names->resource));
                    scanout = scanout || effects.scanout ||
                        (waitingOnIt && parked.contains(parking_key::scanout));
                    aperture = aperture || effects.aperture ||
                        (waitingOnIt && parked.contains(parking_key::aperture));
                }
            }
            if (scanout)
                join(parking_key::scanout);
            if (aperture)
                join(parking_key::aperture);
            if (context == 0 && names->resource != 0 && !names->scanout) {
                /* The contexts that hold the resource, by the host's ledger
                 * and by the requests that wait to make it theirs: the
                 * ledger does not know a context holds a resource until the
                 * request that attaches it has run. */
                for (const auto holder : gpu_.contextsHolding(names->resource)) {
                    if (parked.contains(parking_key::context(holder)))
                        join(parking_key::context(holder));
                }
                if (const auto kept = parked.find(parking_key::resource(names->resource));
                    kept != parked.end()) {
                    for (const auto& [owner, count] : kept->second.owners)
                        join(owner);
                }
            }
        }
        if (!waits && !startsWaiting(context))
            return {};
        if (fencesDeviceTimeline(false, request)) {
            /* It answers in order across the contexts and cannot be moved
             * behind others. */
            letRun(context, keys, parked);
            return waits ? ParkVerdict {.kind = ParkVerdict::Kind::retry} : ParkVerdict {};
        }
        if (context != 0) {
            const auto held = parked.find(parking_key::context(context));
            if (held != parked.end() &&
                (held->second.requests >= parking_.contextRequests ||
                    held->second.bytes + request.size() > parking_.contextBytes)) {
                letRun(context, keys, parked);
                return {.kind = ParkVerdict::Kind::retry};
            }
        }
        ParkVerdict verdict {.kind = ParkVerdict::Kind::park};
        const auto belongTo = [&](std::uint64_t owner) {
            if (std::find(verdict.owners.begin(), verdict.owners.end(), owner) ==
                verdict.owners.end()) {
                verdict.owners.push_back(owner);
            }
        };
        for (const auto key : keys) {
            /* A context key is its context's own. */
            if (parking_key::isContext(key))
                belongTo(key);
            if (const auto kept = parked.find(key); kept != parked.end()) {
                for (const auto& [owner, count] : kept->second.owners)
                    belongTo(owner);
            }
        }
        verdict.keys = std::move(keys);
        waitFiguresOfGpu().noteParked();
        return verdict;
    }

    [[nodiscard]] bool parkedMayRun(
        std::uint64_t key, const ParkedKey& use) override
    {
        if (parking_.fenceLimit == 0 || !parking_key::isContext(key))
            return true;
        const auto context = static_cast<std::uint32_t>(key);
        if (fences_.busyCount(context) < parking_.fenceLimit) {
            if (!released_.empty())
                released_.erase(context);
            return true;
        }
        if (released_.contains(context))
            return true;
        /* What has waited as long as a fence is kept waits no longer. */
        if (std::chrono::steady_clock::now() - use.since < parking_.wait)
            return false;
        releaseContext(context);
        return true;
    }

    /* What the server keeps is at its bounds: every context that has requests
     * waiting is released, so that the list drains and the request at the head
     * of the ring is offered again. */
    void parkRefused(
        std::span<const std::uint64_t> /* keys */,
        const ParkedKeys& parked) override
    {
        for (const auto& [key, use] : parked) {
            if (parking_key::isContext(key))
                releaseContext(static_cast<std::uint32_t>(key));
        }
    }

    [[nodiscard]] bool keepsRequestsOnDisabledRing() const noexcept override
    {
        return true;
    }

    /* Neither queue holds a buffer the device only fills. */
    [[nodiscard]] bool gatesRequestsWithoutReadableBytes() const noexcept override
    {
        return true;
    }

    /* A fenced command can still be running on the host when the guest
     * suspends, and the guest's contexts and resources are alive across the
     * suspend: a ring disable must not reset the device under it. The
     * command's answer waits for the ring's enable. */
    [[nodiscard]] bool keepsDeferredRequestsWhileDisabled() const noexcept override
    {
        return true;
    }

    /* This worker also serves the renderer's fence timer and its commands. A
     * guest that does not read its interrupts keeps its notifications pending
     * and delays neither: the used entries are published, and the interrupt
     * is written when the guest's descriptor takes it. */
    [[nodiscard]] bool keepsBlockedNotificationsPending() const noexcept override
    {
        return true;
    }

    // A submission can run for hundreds of milliseconds on the host.
    [[nodiscard]] bool answersKicksBeforeRunning() const noexcept override
    {
        return true;
    }

    [[nodiscard]] std::vector<std::uint8_t> discardedResponse(
        std::uint32_t index,
        std::span<const std::uint8_t> request) const override
    {
        return gpu_.discardedResponse(
            request, index == protocol::gpuCursorQueue);
    }

    [[nodiscard]] HeldAnswer answerWhileHeld(
        std::uint32_t index,
        std::span<const std::uint8_t> request,
        std::size_t responseCapacity,
        const HeldAhead& ahead) override
    {
        const bool cursorQueue = index == protocol::gpuCursorQueue;
        auto answer = gpu_.processHeld(
            request,
            cursorQueue,
            VirtioGpuDevice::HeldAhead {
                .fenced = ahead.fenced,
                .readback = ahead.readback,
                .resources = ahead.resources,
            },
            responseCapacity);
        if (!answer.answered) {
            if (heldFirstParked_.empty())
                heldFirstParked_ = describeRequest(index, request);
            return {
                .blocksLater = answer.fenced,
                .readback = answer.readback,
                .resource = answer.resource,
            };
        }
        /* The evaluation of the memory report is a timer that waits in the
         * event source, which a held gate does not read. */
        if (isMemoryQuery(cursorQueue, request))
            armMemoryDeadline();
        return {.answered = true, .response = std::move(answer.response)};
    }

    /* The context a request belongs to, for the requesters the gate says are
     * waiting; a context that the kept commands made or ended has an owner
     * the host does not know yet, and is not named. */
    [[nodiscard]] Requester requesterOf(
        std::uint32_t index,
        std::span<const std::uint8_t> request) const noexcept override
    {
        if (index == protocol::gpuCursorQueue ||
            request.size() < sizeof(protocol::GpuControlHeader))
            return {};
        const auto header =
            loadUnaligned<protocol::GpuControlHeader>(request.data());
        const bool ends = static_cast<protocol::GpuCommand>(header.type) ==
            protocol::GpuCommand::contextDestroy;
        if (header.contextId == 0 ||
            (!ends && gpu_.contextChangedWhileHeld(header.contextId)))
            return {};
        return {.id = header.contextId, .ends = ends};
    }

    /* What the device does not answer while the gate is held is taken out of
     * its ring, so that a glFinish or a teardown behind it is answered. */
    [[nodiscard]] bool parksRequestsWhileHeld() const noexcept override
    {
        return true;
    }

    [[nodiscard]] std::uint64_t heldWorkAdded() const noexcept override
    {
        return gpu_.spoolAdded();
    }

    [[nodiscard]] std::uint64_t heldWorkRun() const noexcept override
    {
        return gpu_.spoolRun();
    }

    [[nodiscard]] bool hasHeldWork() const noexcept override
    {
        return gpu_.hasSpooledWork();
    }

    /* One command of the spool runs on the renderer. What the last of them
     * handed it is what the idle trim and the fence poll are for, as for a
     * command that came from the guest. */
    void runHeldWork() override
    {
        const auto destroyed = [this] {
            const ScopedGraphicsCall call(
                waitFiguresOfGpu(), GraphicsActivity::replay);
            return gpu_.replayOneSpooled();
        }();
        if (destroyed) {
            /* As for a context the guest destroyed with the gate open. */
            released_.erase(*destroyed);
            const bool held = !fences_.empty();
            fences_.forgetContext(*destroyed);
            if (held)
                bringPollForward();
        }
        if (gpu_.hasSpooledWork())
            return;
        if (fences_.empty() && gpu_.rendererHasPendingWork())
            bringPollForward();
        armIdleTrimTimer();
    }

    /* The guest is ending while the gate keeps the host's GPU from it: what
     * was kept never runs. What the guest was owed behind a fence was
     * answered when the gate closed (holdBegun()), so its shutdown can
     * finish. */
    void dropHeldWork() noexcept override
    {
        gpu_.discardSpool();
    }

    [[nodiscard]] bool wantsHoldNotice() const noexcept override
    {
        return true;
    }

    /* The gate has closed with the host's GPU about to be taken from the
     * guest, so no fence the guest is owed can retire for as long as it is
     * closed: they are answered now, without the renderer, and nothing is
     * owed for the length of a hold. A guest thread that waits for one (a
     * glFinish at a context's teardown) goes on, and the fenced requests of
     * the other threads are answered as the device answers any, by the order
     * the guest sent them, with no earlier fence left to retire behind.
     *
     * The risk is the job in flight at the closing, which is more than one
     * frame: a fence answered here may still have its host work queued, so the
     * guest may read or write mapped blob memory while that job runs (wrong
     * readback or compute data for it), and a layer the job was to draw that
     * iOS dropped stays missing until the guest draws it again. Host memory is
     * safe: the commands that end what the job uses are kept and run after
     * it. The job is waited for, with whatever the contexts' driver threads
     * had queued, within the time the hold has: nothing of the guest's
     * reaches the host's GPU after the hold is done, and one that cannot be
     * waited for makes the hold report that it is not. */
    [[nodiscard]] bool holdBegun(
        std::chrono::steady_clock::time_point deadline) noexcept override
    {
        const ScopedGraphicsCall call(
            waitFiguresOfGpu(), GraphicsActivity::hold);
        try {
            (void)fences_.completeAll();
        } catch (const std::exception&) {
            /* A completion that cannot be queued is not answered, and the
             * guest is not left waiting on a fence the device has forgotten:
             * it is the same loss as the end of a guest's context. */
            fences_.clear();
        }
        /* The idle trim would wait for these fences for as long as their
         * context lives: nothing may ever read them retired. What it then
         * owes runs once the gate opens, as the event source is not read
         * before that. */
        gpu_.noteFencesAnswered();
        /* What the guest's contexts handed to their driver threads has not
         * all reached the host GPU, and no call of the device is running
         * that would show it: the hold is not quiet until it has, or says
         * so when the time it has runs out. A notice that comes after that
         * time (the server was busy with a request that ran past it) finds
         * the hold answered already, and runs nothing on the renderer. */
        const auto now = std::chrono::steady_clock::now();
        const bool settled = deadline > now &&
            gpu_.quiesceRenderer(
                std::chrono::ceil<std::chrono::milliseconds>(deadline - now));
        armIdleTrimTimer();
        return settled;
    }

    [[nodiscard]] std::string takeHeldReport(std::size_t waiting) override
    {
        const auto figures = gpu_.takeHeldFigures();
        const auto firstParked = std::move(heldFirstParked_);
        heldFirstParked_.clear();
        if (waiting == 0 && figures.answered == 0 && figures.spooled == 0 &&
            firstParked.empty()) {
            return {};
        }
        char text[512];
        (void)std::snprintf(
            text,
            sizeof(text),
            "held requests: waited=%zu answered=%zu spooled=%zu "
            "peak_entries=%zu peak_bytes=%zu%s first_parked=%s",
            waiting,
            figures.answered,
            figures.spooled,
            figures.peakEntries,
            figures.peakBytes,
            figures.boundReached ? " bound_reached=1" : "",
            firstParked.empty() ? "none" : firstParked.c_str());
        return text;
    }

    /* The command, its context and fence, and for a submission its size and
     * first command word, which is a Virgl command's header: the command in
     * its low byte, its length in words above bit 16. */
    [[nodiscard]] std::string describeRequest(
        std::uint32_t index,
        std::span<const std::uint8_t> request) const override
    {
        if (request.size() < sizeof(protocol::GpuControlHeader))
            return "short";
        const auto header =
            loadUnaligned<protocol::GpuControlHeader>(request.data());
        const char* name = nullptr;
        switch (static_cast<protocol::GpuCommand>(header.type)) {
        case protocol::GpuCommand::getDisplayInfo: name = "GET_DISPLAY_INFO"; break;
        case protocol::GpuCommand::resourceCreate2d: name = "RESOURCE_CREATE_2D"; break;
        case protocol::GpuCommand::resourceUnref: name = "RESOURCE_UNREF"; break;
        case protocol::GpuCommand::setScanout: name = "SET_SCANOUT"; break;
        case protocol::GpuCommand::resourceFlush: name = "RESOURCE_FLUSH"; break;
        case protocol::GpuCommand::transferToHost2d: name = "TRANSFER_TO_HOST_2D"; break;
        case protocol::GpuCommand::resourceAttachBacking: name = "RESOURCE_ATTACH_BACKING"; break;
        case protocol::GpuCommand::resourceDetachBacking: name = "RESOURCE_DETACH_BACKING"; break;
        case protocol::GpuCommand::getCapsetInfo: name = "GET_CAPSET_INFO"; break;
        case protocol::GpuCommand::getCapset: name = "GET_CAPSET"; break;
        case protocol::GpuCommand::getEdid: name = "GET_EDID"; break;
        case protocol::GpuCommand::resourceCreateBlob: name = "RESOURCE_CREATE_BLOB"; break;
        case protocol::GpuCommand::setScanoutBlob: name = "SET_SCANOUT_BLOB"; break;
        case protocol::GpuCommand::contextCreate: name = "CTX_CREATE"; break;
        case protocol::GpuCommand::contextDestroy: name = "CTX_DESTROY"; break;
        case protocol::GpuCommand::contextAttachResource: name = "CTX_ATTACH_RESOURCE"; break;
        case protocol::GpuCommand::contextDetachResource: name = "CTX_DETACH_RESOURCE"; break;
        case protocol::GpuCommand::resourceCreate3d: name = "RESOURCE_CREATE_3D"; break;
        case protocol::GpuCommand::transferToHost3d: name = "TRANSFER_TO_HOST_3D"; break;
        case protocol::GpuCommand::transferFromHost3d: name = "TRANSFER_FROM_HOST_3D"; break;
        case protocol::GpuCommand::submit3d: name = "SUBMIT_3D"; break;
        case protocol::GpuCommand::resourceMapBlob: name = "RESOURCE_MAP_BLOB"; break;
        case protocol::GpuCommand::resourceUnmapBlob: name = "RESOURCE_UNMAP_BLOB"; break;
        case protocol::GpuCommand::updateCursor: name = "UPDATE_CURSOR"; break;
        case protocol::GpuCommand::moveCursor: name = "MOVE_CURSOR"; break;
        case protocol::GpuCommand::umlGetMemory: name = "UML_GET_MEMORY"; break;
        case protocol::GpuCommand::umlSetScanoutDescription:
            name = "UML_SET_SCANOUT_DESCRIPTION";
            break;
        }
        char text[320];
        int length = name != nullptr
            ? std::snprintf(text, sizeof(text), "%s", name)
            : std::snprintf(text, sizeof(text), "0x%04x", header.type);
        length += std::snprintf(
            text + length,
            sizeof(text) - static_cast<std::size_t>(length),
            "%s ctx=%u%s",
            index == protocol::gpuCursorQueue ? " cursorq" : "",
            header.contextId,
            (header.flags & protocol::gpuFlagFence) != 0 ? " fence" : "");
        if (header.type ==
                static_cast<std::uint32_t>(protocol::GpuCommand::submit3d) &&
            request.size() >= sizeof(protocol::GpuSubmit3d)) {
            const auto submit =
                loadUnaligned<protocol::GpuSubmit3d>(request.data());
            length += std::snprintf(
                text + length,
                sizeof(text) - static_cast<std::size_t>(length),
                " size=%u",
                submit.size);
            if (submit.size >= sizeof(std::uint32_t) &&
                request.size() >=
                    sizeof(protocol::GpuSubmit3d) + sizeof(std::uint32_t)) {
                const auto word = loadUnaligned<std::uint32_t>(
                    request.data() + sizeof(protocol::GpuSubmit3d));
                length += std::snprintf(
                    text + length,
                    sizeof(text) - static_cast<std::size_t>(length),
                    " first=cmd%u/len%u",
                    word & 0xffU,
                    word >> 16U);
                /* The commands the buffer holds, walked by their lengths:
                 * each command once in the order it first appears, with its
                 * count. A buffer that does not walk to its end says so. */
                std::array<std::pair<std::uint32_t, std::size_t>, 12> kinds {};
                std::size_t kindCount = 0;
                bool tooMany = false;
                bool walked = true;
                /* The walk is bounded by the bytes that arrived: a size that
                 * lies about them, or is not whole words, does not walk. */
                const auto arrived =
                    request.size() - sizeof(protocol::GpuSubmit3d);
                const bool framed = submit.size <= arrived &&
                    submit.size % sizeof(std::uint32_t) == 0;
                const std::size_t words =
                    framed ? submit.size / sizeof(std::uint32_t) : 0;
                const auto* commands =
                    request.data() + sizeof(protocol::GpuSubmit3d);
                for (std::size_t at = 0, steps = 0; at < words; ++steps) {
                    const auto header = loadUnaligned<std::uint32_t>(
                        commands + at * sizeof(std::uint32_t));
                    const auto commandLength = header >> 16U;
                    if (at + 1U + commandLength > words || steps > (1U << 20U)) {
                        walked = false;
                        break;
                    }
                    const auto command = header & 0xffU;
                    auto found = std::find_if(
                        kinds.begin(),
                        kinds.begin() + static_cast<std::ptrdiff_t>(kindCount),
                        [&](const auto& kind) { return kind.first == command; });
                    if (found != kinds.begin() + static_cast<std::ptrdiff_t>(kindCount)) {
                        ++found->second;
                    } else if (kindCount < kinds.size()) {
                        kinds[kindCount++] = {command, 1U};
                    } else {
                        tooMany = true;
                    }
                    at += 1U + commandLength;
                }
                length += std::snprintf(
                    text + length,
                    sizeof(text) - static_cast<std::size_t>(length),
                    " cmds=");
                for (std::size_t kind = 0; kind < kindCount; ++kind) {
                    const char* const separator = kind == 0 ? "" : ",";
                    if (kinds[kind].second > 1) {
                        length += std::snprintf(
                            text + length,
                            sizeof(text) - static_cast<std::size_t>(length),
                            "%s%ux%zu",
                            separator,
                            kinds[kind].first,
                            kinds[kind].second);
                    } else {
                        length += std::snprintf(
                            text + length,
                            sizeof(text) - static_cast<std::size_t>(length),
                            "%s%u",
                            separator,
                            kinds[kind].first);
                    }
                    if (length >= static_cast<int>(sizeof(text)) - 24)
                        break;
                }
                (void)std::snprintf(
                    text + length,
                    sizeof(text) - static_cast<std::size_t>(length),
                    "%s%s",
                    tooMany ? ",..." : "",
                    !framed ? " (does not walk)"
                            : walked ? "" : " (not walked to the end)");
            }
        }
        return text;
    }

    void reset() noexcept override
    {
        cancelFenceTimer(eventQueue_.get());
        pollDeadline_.disarmed();
        fences_.clear();
        gpu_.reset();
        released_.clear();
        heldFirstParked_.clear();
        configChangePending_ = false;
        memoryChangePending_ = false;
    }

    [[nodiscard]] int eventDescriptor() const noexcept override
    {
        return eventQueue_.get();
    }

    void drainEventSource() override
    {
        std::array<struct kevent, 5> events {};
        const timespec timeout {};
        int eventCount;
        do {
            eventCount = ::kevent(
                eventQueue_.get(),
                nullptr,
                0,
                events.data(),
                static_cast<int>(events.size()),
                &timeout);
        } while (eventCount < 0 && errno == EINTR);
        if (eventCount < 0)
            throw std::runtime_error("draining GPU events failed");

        bool resizeReady = false;
        bool fenceTimerReady = false;
        bool idleTrimTimerReady = false;
        bool memoryTickReady = false;
        bool memoryDeadlineReady = false;
        const int resizeDescriptor = display_.resizeEventDescriptor();
        for (int index = 0; index < eventCount; ++index) {
            const auto& event = events[static_cast<std::size_t>(index)];
            if ((event.flags & EV_ERROR) != 0)
                throw std::runtime_error("GPU event source failed");
            if (event.filter == EVFILT_TIMER &&
                event.ident == fenceTimerIdentifier) {
                fenceTimerReady = true;
                continue;
            }
            if (event.filter == EVFILT_TIMER &&
                event.ident == idleTrimTimerIdentifier) {
                idleTrimTimerReady = true;
                continue;
            }
            if (event.filter == EVFILT_TIMER &&
                event.ident == memoryTickTimerIdentifier) {
                memoryTickReady = true;
                continue;
            }
            if (event.filter == EVFILT_TIMER &&
                event.ident == memoryDeadlineTimerIdentifier) {
                memoryDeadlineReady = true;
                continue;
            }
            if (resizeDescriptor >= 0 && event.filter == EVFILT_READ &&
                event.ident ==
                    static_cast<std::uintptr_t>(resizeDescriptor)) {
                resizeReady = true;
                continue;
            }
            throw std::runtime_error("unexpected GPU event source");
        }

        if (resizeReady && display_.drainResizeEvent()) {
            const ScopedGraphicsCall call(
                waitFiguresOfGpu(), GraphicsActivity::display);
            gpu_.notifyDisplayChanged();
            configChangePending_ = true;
        }
        if (memoryTickReady || memoryDeadlineReady) {
            /* Disarmed before the figures are read, so a change that follows
             * arms the next evaluation. */
            if (memoryTickReady)
                memoryTickArmed_.store(false, std::memory_order_release);
            const ScopedGraphicsCall call(
                waitFiguresOfGpu(), GraphicsActivity::memory);
            if (gpu_.evaluateMemory(std::chrono::steady_clock::now()))
                memoryChangePending_ = true;
            armMemoryDeadline();
        }
        if (idleTrimTimerReady) {
            /* A one-shot timer is gone once it has fired. */
            idleTrimTimerArmed_ = false;
            {
                const ScopedGraphicsCall call(
                    waitFiguresOfGpu(), GraphicsActivity::idleTrim);
                gpu_.trimIdleContexts();
            }
            /* What a trim gives back reaches the pool's figure without
             * passing the ledger, so the memory report reads it again. */
            armMemoryTick(false);
            armIdleTrimTimer();
        }
        if (!fenceTimerReady)
            return;
        /* A dispatched timer is disabled once it has fired. */
        pollDeadline_.disarmed();
        if (fences_.empty()) {
            /* A guest thread blocked on a query result spins on the buffer
             * the renderer fills and issues no further commands, so no fence
             * of its own is left to drive the scan that completes the query.
             * Keep polling for as long as the renderer owns such work. */
            if (!gpu_.rendererHasPendingWork())
                return;
            const ScopedGraphicsCall call(
                waitFiguresOfGpu(), GraphicsActivity::fencePoll);
            if (gpu_.pollRenderer() != 0)
                throw std::runtime_error("polling GPU fences failed");
            gpu_.pollPendingScanout();
            if (gpu_.rendererHasPendingWork())
                armRendererPoll();
            return;
        }

        (void)pollHeldFences(DeferredFences::Clock::now(), true);
        if (!fences_.empty())
            armPoll(fences_.nextPollMicroseconds());
        else if (gpu_.rendererHasPendingWork())
            armRendererPoll();
    }

    /* A command is about to run, and it may run for long. If a look at the
     * held fences is due, a fence that is ready is completed and published
     * before it, as the tick that the command would delay would have. A look
     * that finds every fence busy leaves the poll's intervals as they are;
     * one that retires a fence starts them over. */
    [[nodiscard]] bool retireDueWork() override
    {
        if (fences_.empty())
            return false;
        const auto now = DeferredFences::Clock::now();
        if (!fences_.lookDue(now))
            return false;
        const bool retired = pollHeldFences(now, false);
        if (retired && !fences_.empty())
            bringPollForward();
        return fences_.hasCompletion();
    }

    [[nodiscard]] bool takeQueueCompletion(
        uml::virtio::VhostUserQueueCompletion& completion) override
    {
        DeferredFences::Completion completed;
        if (!fences_.takeCompletion(completed))
            return false;
        completion = {
            .requestId = completed.requestId,
            .response = std::move(completed.response),
        };
        return true;
    }

    [[nodiscard]] bool configChangePending() const noexcept override
    {
        return configChangePending_ || memoryChangePending_;
    }

    /* A display change waits for the display's resize lifecycle; a memory
     * change does not. What a claim covers is what the acknowledgement
     * clears, so a display change the lifecycle held back stays pending. */
    [[nodiscard]] bool claimConfigChange() noexcept override
    {
        displayLocked_ =
            configChangePending_ && display_.claimResizeNotification();
        deliveredDisplay_ = displayLocked_;
        deliveredMemory_ = memoryChangePending_;
        return deliveredDisplay_ || deliveredMemory_;
    }

    void releaseConfigChange() noexcept override
    {
        if (displayLocked_) {
            displayLocked_ = false;
            display_.releaseResizeNotification();
        }
    }

    void clearConfigChange() noexcept override
    {
        if (deliveredDisplay_)
            configChangePending_ = false;
        if (deliveredMemory_)
            memoryChangePending_ = false;
        deliveredDisplay_ = false;
        deliveredMemory_ = false;
    }

    void prepareReset() noexcept override
    {
        gpu_.prepareReset();
    }

    [[nodiscard]] std::optional<uml::virtio::VhostUserSharedMemoryRegion>
        sharedMemoryRegion() const noexcept override
    {
        return uml::virtio::VhostUserSharedMemoryRegion {
            .id = protocol::hostVisibleSharedMemoryRegionId,
            .size = protocol::hostVisibleSharedMemoryRegionSize,
        };
    }

    [[nodiscard]] bool takeSharedMemoryAction(
        uml::virtio::VhostUserSharedMemoryAction& destination) override
    {
        auto action = gpu_.takeSharedMemoryAction();
        if (!action)
            return false;
        destination = uml::virtio::VhostUserSharedMemoryAction {
            .type = action->type ==
                    VirtioGpuDevice::SharedMemoryAction::Type::map
                ? uml::virtio::VhostUserSharedMemoryAction::Type::map
                : uml::virtio::VhostUserSharedMemoryAction::Type::unmap,
            .actionId = action->actionId,
            .regionId = action->regionId,
            .descriptorOffset = action->descriptorOffset,
            .regionOffset = action->regionOffset,
            .length = action->length,
            .writable = action->writable,
            .descriptor = std::move(action->descriptor),
        };
        return true;
    }

    void completeSharedMemoryAction(
        std::uint64_t actionId,
        bool success) noexcept override
    {
        gpu_.completeSharedMemoryAction(actionId, success);
    }

    void setStopRequest(
        const std::atomic_bool* stopRequested) noexcept override
    {
        gpu_.setStopRequest(stopRequested);
    }

    void setGuestMapper(GuestMapper mapper) override
    {
        mapper_ = std::move(mapper);
    }

    [[nodiscard]] std::string readinessDescription() const override
    {
        const auto size = std::to_string(display_.width()) + "x" +
            std::to_string(display_.height());
        if (const auto port = display_.vncPort()) {
            return "VNC display: " + vncBindAddress_ + ":" +
                std::to_string(static_cast<unsigned int>(*port)) + " (" +
                size + ")\n";
        }
        return "Native Metal display: " + size + "\n";
    }

private:
    /* Looks at the held fences once: polls the renderer for them, and
     * completes those it has retired. A Virgl context retires through the
     * renderer-wide fence scan, so one poll drains every Virgl context. A
     * Venus context owns its own render-server timeline and retires only
     * when it is polled itself, so each distinct pending Venus context needs
     * its own poll. `backOff` is a tick of the poll timer, which waits longer
     * after a look that finds everything busy. Whether a fence retired. */
    bool pollHeldFences(DeferredFences::Clock::time_point now, bool backOff)
    {
        const ScopedGraphicsCall call(
            waitFiguresOfGpu(), GraphicsActivity::fencePoll);
        /* A flushed scanout whose texture was not ready shares the tick. */
        gpu_.pollPendingScanout();
        bool polledVirgl = false;
        fences_.forEachContext([this, &polledVirgl](std::uint32_t contextId) {
            if (!gpu_.isVenusContext(contextId)) {
                if (polledVirgl)
                    return;
                polledVirgl = true;
            }
            if (gpu_.pollContextFences(contextId) != 0)
                throw std::runtime_error("polling GPU fences failed");
        });
        /* Only a Virgl context's poll goes through the renderer's own, which
         * is what checks a waiting query: held Venus fences alone would leave
         * it until a fence of the other kind came. */
        if (!polledVirgl && gpu_.rendererHasWaitingQueries()) {
            if (gpu_.pollRenderer() != 0)
                throw std::runtime_error("polling GPU fences failed");
        }
        const bool retired = fences_.retire(
            now,
            [this](const DeferredFence& fence) {
                return gpu_.contextFenceStatus(fence);
            },
            backOff);
        /* A context that waits for a fence is not due for an idle trim, so
         * the trim's timer may be disarmed while one is held. The guest may
         * send nothing more: the retirement is where its quiet period
         * starts, and arms the timer. */
        if (retired)
            armIdleTrimTimer();
        return retired;
    }

    /* Arms the poll timer to fire `microseconds` from now, restarting a timer
     * that is armed. */
    void armPoll(std::intptr_t microseconds)
    {
        pollDeadline_.arm(
            DeferredFences::Clock::now(),
            microseconds,
            [this](std::intptr_t interval) {
                armFenceTimer(eventQueue_.get(), interval);
            });
    }

    /* The renderer has work that only a poll completes, and no fence of the
     * guest's drives one. A waiting query is a guest that spins on the buffer
     * the renderer fills, and is polled within the first interval; a flushed
     * scanout whose texture is not ready is looked at every half
     * millisecond. */
    void armRendererPoll()
    {
        armPoll(
            gpu_.rendererHasWaitingQueries() ? fencePollSchedule.front()
                                             : pendingScanoutPollMicroseconds);
    }

    /* Has the poll timer fire within the first interval, unless it is due
     * sooner already: arming it again would restart it and put its tick off. */
    void bringPollForward()
    {
        if (pollDeadline_.needsBringingForward(DeferredFences::Clock::now()))
            armPoll(fencePollSchedule.front());
    }

    [[nodiscard]] static bool isSubmit3d(
        bool cursorQueue, std::span<const std::uint8_t> request) noexcept
    {
        if (cursorQueue || request.size() < sizeof(protocol::GpuControlHeader))
            return false;
        return loadUnaligned<protocol::GpuControlHeader>(request.data()).type ==
            static_cast<std::uint32_t>(protocol::GpuCommand::submit3d);
    }

    [[nodiscard]] static bool answeredOk(
        const std::vector<std::uint8_t>& response) noexcept
    {
        if (response.size() < sizeof(protocol::GpuControlHeader))
            return false;
        return loadUnaligned<protocol::GpuControlHeader>(response.data()).type ==
            static_cast<std::uint32_t>(protocol::GpuResponse::okNoData);
    }

    /* Arms the evaluation of the memory report, unless it is armed already.
     * Any thread: the ledger's observer calls it when graphics memory changes
     * while the guest is subscribed. A burst of changes costs one evaluation,
     * a quarter of a second after the first. A refusal (`immediate`) moves
     * the evaluation to now, armed or not. */
    void armMemoryTick(bool immediate) noexcept
    {
        if (immediate) {
            memoryTickArmed_.store(true, std::memory_order_release);
            if (!armOneShot(
                    memoryTickTimerIdentifier, memoryRefusalTickMicroseconds))
                memoryTickArmed_.store(false, std::memory_order_release);
            return;
        }
        if (memoryTickArmed_.exchange(true, std::memory_order_acq_rel))
            return;
        if (!armOneShot(memoryTickTimerIdentifier, memoryTickMicroseconds))
            memoryTickArmed_.store(false, std::memory_order_release);
    }

    /* Arms the timer for the moment the memory report's evaluator next has
     * something due, or leaves it alone when nothing is. Transport thread. */
    void armMemoryDeadline() noexcept
    {
        const auto deadline = gpu_.memoryDeadline();
        if (!deadline)
            return;
        constexpr std::int64_t shortest = 1000;
        const auto remaining = std::chrono::duration_cast<std::chrono::microseconds>(
            *deadline - std::chrono::steady_clock::now());
        (void)armOneShot(
            memoryDeadlineTimerIdentifier,
            std::max<std::int64_t>(shortest, remaining.count() + shortest));
    }

    [[nodiscard]] bool armOneShot(
        std::uintptr_t identifier, std::int64_t microseconds) noexcept
    {
        struct kevent change {};
        EV_SET(
            &change,
            identifier,
            EVFILT_TIMER,
            EV_ADD | EV_ENABLE | EV_ONESHOT,
            NOTE_USECONDS,
            static_cast<std::intptr_t>(microseconds),
            nullptr);
        int result;
        do {
            result = ::kevent(
                eventQueue_.get(), &change, 1, nullptr, 0, nullptr);
        } while (result < 0 && errno == EINTR);
        return result == 0;
    }

    [[nodiscard]] static bool isMemoryQuery(
        bool cursorQueue, std::span<const std::uint8_t> request) noexcept
    {
        if (cursorQueue || request.size() < sizeof(protocol::GpuControlHeader))
            return false;
        return loadUnaligned<protocol::GpuControlHeader>(request.data()).type ==
            static_cast<std::uint32_t>(protocol::GpuCommand::umlGetMemory);
    }

    /* Arms the timer that trims the guest contexts that have gone quiet, for
     * the earliest moment one could be, unless it is armed already: a timer
     * that fires early only finds nothing due and arms the next. Trimming is a
     * courtesy to the host's memory, so a queue that cannot take the timer
     * costs the trim and nothing else. */
    void armIdleTrimTimer() noexcept
    {
        if (idleTrimTimerArmed_)
            return;
        const auto delay = gpu_.nextIdleTrimDelay();
        if (!delay)
            return;
        constexpr std::int64_t shortest = 1000;
        const auto microseconds = std::max<std::int64_t>(
            shortest,
            std::chrono::duration_cast<std::chrono::microseconds>(*delay)
                    .count() +
                shortest);
        struct kevent change {};
        EV_SET(
            &change,
            idleTrimTimerIdentifier,
            EVFILT_TIMER,
            EV_ADD | EV_ENABLE | EV_ONESHOT,
            NOTE_USECONDS,
            static_cast<std::intptr_t>(microseconds),
            nullptr);
        int result;
        do {
            result = ::kevent(
                eventQueue_.get(), &change, 1, nullptr, 0, nullptr);
        } while (result < 0 && errno == EINTR);
        idleTrimTimerArmed_ = result == 0;
    }

    /* The transport's own translation: a range that one mapped region holds
     * whole, copied out. */
    [[nodiscard]] bool readGuest(
        std::uint64_t address,
        std::span<std::uint8_t> destination)
    {
        const auto source = mapper_(address, destination.size());
        if (source.data() == nullptr)
            return false;
        std::memcpy(destination.data(), source.data(), destination.size());
        return true;
    }

    /* A command of this context starts a wait: the context is a Virgl one
     * that has as many fences in flight as it may, and has not been released.
     * A context below the limit is released no longer. */
    [[nodiscard]] bool startsWaiting(std::uint32_t context)
    {
        if (context == 0 || gpu_.isVenusContext(context))
            return false;
        if (fences_.empty()) {
            /* Nothing is in flight, so nobody is let run any longer. */
            released_.clear();
            return false;
        }
        if (fences_.busyCount(context) < parking_.fenceLimit) {
            if (!released_.empty())
                released_.erase(context);
            return false;
        }
        return !released_.contains(context);
    }

    /* The context runs without waiting from here on. Only a context the
     * guest has made is remembered: a number a request names is not a context
     * of its own accord, and the set holds what is alive. */
    void releaseContext(std::uint32_t context)
    {
        if (context != 0 && gpu_.hasContext(context))
            released_.insert(context);
    }

    /* A request that cannot wait lets run what it would wait behind: its own
     * context, if it is busy, the contexts that have requests waiting under
     * its keys, and those that the requests under its keys wait behind or
     * belong to (ParkVerdict::owners), as far as they were known when those
     * were kept. */
    void letRun(
        std::uint32_t context,
        const std::vector<std::uint64_t>& keys,
        const ParkedKeys& parked)
    {
        if (fences_.busyCount(context) >= parking_.fenceLimit)
            releaseContext(context);
        for (const auto key : keys) {
            const auto kept = parked.find(key);
            if (kept == parked.end())
                continue;
            /* The owners of a context's key include the context. */
            for (const auto& [owner, count] : kept->second.owners)
                releaseContext(static_cast<std::uint32_t>(owner));
        }
    }

    /* A Virgl context has as many fences in flight as it may, whether or not
     * it was let run: the state startsWaiting() leaves aside. */
    [[nodiscard]] bool inFlightLimitReached(std::uint32_t context) const
    {
        return context != 0 && !fences_.empty() && !gpu_.isVenusContext(context) &&
            fences_.busyCount(context) >= parking_.fenceLimit;
    }

    /* The host's driver has a thread inside a Metal compile: looked for at
     * most once in `compileLook`, so that a request offered again at every
     * pass of the server costs a look at a time. */
    [[nodiscard]] bool compileSpan(std::chrono::steady_clock::time_point now)
    {
        if (!compileLooked_ || now - compileLookedAt_ >= parking_.compileLook) {
            compileSeen_ = parking_.compiling ? parking_.compiling()
                                              : waitFiguresOfGpu().metalCompileInProgress();
            compileLooked_ = true;
            compileLookedAt_ = now;
        }
        return compileSeen_;
    }

    /* Whether the request at the head of the control ring stays there for
     * the compile its busy context is inside. A request is held while the
     * compile goes on and for less than `compileHold` since the first time it
     * was held; once it is let run, it is not held again. */
    [[nodiscard]] bool holdsForCompile(
        std::uint32_t index, const protocol::GpuControlHeader& header)
    {
        if (parking_.compileHold <= std::chrono::steady_clock::duration::zero())
            return false;
        const auto now = std::chrono::steady_clock::now();
        if (!heldHead_ || heldHead_->index != index ||
            heldHead_->context != header.contextId || heldHead_->fenceId != header.fenceId) {
            if (!compileSpan(now))
                return false;
            heldHead_ = HeldHead {
                .index = index,
                .context = header.contextId,
                .fenceId = header.fenceId,
                .since = now,
            };
            waitFiguresOfGpu().noteParked();
            return true;
        }
        if (heldHead_->done)
            return false;
        if (now - heldHead_->since >= parking_.compileHold) {
            heldHead_->done = true;
            waitFiguresOfGpu().noteParkReleasedByBound();
            return false;
        }
        if (!compileSpan(now)) {
            heldHead_->done = true;
            return false;
        }
        return true;
    }

    /* The request carries a fence on the device's timeline. */
    [[nodiscard]] static bool fencesDeviceTimeline(
        bool cursorQueue,
        std::span<const std::uint8_t> request) noexcept
    {
        if (cursorQueue || request.size() < sizeof(protocol::GpuControlHeader))
            return false;
        const auto header =
            loadUnaligned<protocol::GpuControlHeader>(request.data());
        return (header.flags & protocol::gpuFlagFence) != 0 &&
            (header.flags & protocol::gpuFlagInfoRingIndex) == 0;
    }

    /* The timeline the request's fence completes on, from its header: the
     * device's, or the ring of its context. Empty for a command with no
     * fence. */
    [[nodiscard]] static std::optional<DeferredFence> fenceTimelineOf(
        bool cursorQueue,
        std::span<const std::uint8_t> request) noexcept
    {
        if (cursorQueue || request.size() < sizeof(protocol::GpuControlHeader))
            return std::nullopt;
        const auto header =
            loadUnaligned<protocol::GpuControlHeader>(request.data());
        if ((header.flags & protocol::gpuFlagFence) == 0)
            return std::nullopt;
        const bool own = (header.flags & protocol::gpuFlagInfoRingIndex) != 0;
        return DeferredFence {
            .contextId = header.contextId,
            .ringIndex = own ? static_cast<std::uint32_t>(header.ringIndex) : 0U,
            .ownTimeline = own,
        };
    }

    [[nodiscard]] bool canDeferFence(
        bool cursorQueue,
        std::span<const std::uint8_t> request) const noexcept
    {
        if (cursorQueue || request.size() < sizeof(protocol::GpuControlHeader))
            return false;
        const auto header =
            loadUnaligned<protocol::GpuControlHeader>(request.data());
        const auto command = static_cast<protocol::GpuCommand>(header.type);
        const bool fence = (header.flags & protocol::gpuFlagFence) != 0;
        const bool pipelineCommand =
            command == protocol::GpuCommand::submit3d ||
            command == protocol::GpuCommand::transferToHost3d ||
            command == protocol::GpuCommand::transferFromHost3d;
        /* Virgl retires one fence timeline per context and Venus one per
         * guest ring. The device knows each context's capset, so it decides
         * which rings defer and completes the rest synchronously. */
        return pipelineCommand && fence && header.contextId != 0;
    }

    /* The display may outlive this device: a service that serves one guest
     * after another keeps it, and each device only borrows it. It is declared
     * before the device so that the device resets it before it can go. */
    std::shared_ptr<Display> sharedDisplay_;
    Display& display_;
    std::string vncBindAddress_;
    GuestMapper mapper_;
    VirtioGpuDevice gpu_;
    bool hasEdid_;
    bool configChangePending_ {};
    /* The memory event is pending, and what the claim now in flight covers. */
    bool memoryChangePending_ {};
    bool displayLocked_ {};
    bool deliveredDisplay_ {};
    bool deliveredMemory_ {};
    /* The first request a held gate left in its ring, until the gate's
     * opening reports it. */
    std::string heldFirstParked_;
    /* When a context's commands wait (parkVerdict()), and how many. */
    BusyContextParking parking_;
    /* The request held at the head of the ring for a compile, by what names
     * it: it is offered again until it runs, and `done` says it was let run. */
    struct HeldHead final {
        std::uint32_t index {};
        std::uint32_t context {};
        std::uint64_t fenceId {};
        std::chrono::steady_clock::time_point since;
        bool done {};
    };
    std::optional<HeldHead> heldHead_;
    std::chrono::steady_clock::time_point compileLookedAt_;
    bool compileLooked_ {};
    bool compileSeen_ {};
    /* The contexts whose commands the server keeps waiting no more until
     * their fences fall below the limit: a context that cannot be kept
     * waiting, or that the server's bounds ask to let run, runs as it did
     * before any limit rather than hold the head of the ring or the server's
     * memory. */
    std::unordered_set<std::uint32_t> released_;
    std::atomic_bool memoryTickArmed_ {};
    bool idleTrimTimerArmed_ {};
    UniqueDescriptor eventQueue_;
    DeferredFences fences_;
    /* When the fence poll timer is due, as this thread last programmed it. */
    FencePollDeadline pollDeadline_;
#if UML_GPU_DEVICE_TESTING
    testing::VirtioGpuDeviceDependencies& dependencies_;
#endif
};

} // namespace

#if UML_GPU_DEVICE_TESTING
namespace testing {

std::unique_ptr<VhostUserServer> makeGpuVhostUserServerOnDependencies(
    std::shared_ptr<Display> display,
    VirtioGpuDeviceDependencies& dependencies,
    std::uint32_t dotsPerInch,
    BusyContextParking parking,
    std::chrono::steady_clock::duration fenceWindow)
{
    if (!display)
        throw std::invalid_argument("Virtio-GPU server requires a display");
    return std::make_unique<VhostUserServer>(
        std::make_unique<GpuVhostUserDevice>(
            std::move(display), "127.0.0.1", dotsPerInch, parking, fenceWindow,
            dependencies));
}

} // namespace testing
#else
namespace {

/* How many unfinished fences a Virgl context may hold, when the guest lets the
 * host park the commands of a busy one, before its next command waits
 * (parkVerdict). An app with three frames in flight and a submit a frame stays
 * under it; the limit times the batches of a submit, with the one to run, stays
 * within the 24 that the guest's threaded context has before it waits. */
constexpr std::size_t busyContextFenceLimit = 4;

} // namespace

std::unique_ptr<VhostUserServer> makeGpuVhostUserServer(
    std::shared_ptr<Display> display,
    std::string vncBindAddress,
    std::uint32_t dotsPerInch,
    bool selfTestPattern,
    bool parkBusyContexts)
{
    if (!display)
        throw std::invalid_argument("Virtio-GPU server requires a display");
    auto& presented = *display;
    const BusyContextParking parking {
        .fenceLimit = parkBusyContexts ? busyContextFenceLimit : 0,
        .wait = DeferredFences::maximumFenceWait};
    auto server = std::make_unique<VhostUserServer>(
        std::make_unique<GpuVhostUserDevice>(
            std::move(display), std::move(vncBindAddress), dotsPerInch, parking,
            DeferredFences::maximumFenceWait));
    if (selfTestPattern)
        presented.fillSelfTestPattern();
    return server;
}

std::unique_ptr<VhostUserServer> makeGpuVhostUserServer(
    std::string vncBindAddress,
    std::uint16_t vncPort,
    std::string vncPassword,
    std::uint32_t width,
    std::uint32_t height,
    bool selfTestPattern,
    uml::input::vnc::VncInputSink inputSink,
    DisplayMode displayMode,
    void* nativeView,
    std::uint32_t dotsPerInch,
    uml::input::vnc::PointerMode pointerMode,
    bool autoResizeGuest,
    OffscreenDisplayOptions offscreen)
{
    std::shared_ptr<Display> display = makeGpuDisplay(
        vncBindAddress,
        vncPort,
        std::move(vncPassword),
        width,
        height,
        std::move(inputSink),
        displayMode,
        nativeView,
        dotsPerInch,
        pointerMode,
        autoResizeGuest,
        offscreen);
    return makeGpuVhostUserServer(
        std::move(display),
        std::move(vncBindAddress),
        dotsPerInch,
        selfTestPattern);
}
#endif

std::unique_ptr<Display> makeGpuDisplay(
    const std::string& vncBindAddress,
    std::uint16_t vncPort,
    std::string vncPassword,
    std::uint32_t width,
    std::uint32_t height,
    uml::input::vnc::VncInputSink inputSink,
    DisplayMode displayMode,
    void* nativeView,
    std::uint32_t dotsPerInch,
    uml::input::vnc::PointerMode pointerMode,
    bool autoResizeGuest,
    OffscreenDisplayOptions offscreen,
    std::uint32_t refreshRate)
{
    return makeDisplay(
        displayMode,
        vncBindAddress,
        vncPort,
        std::move(vncPassword),
        width,
        height,
        std::move(inputSink),
        nativeView,
        pointerMode,
        dotsPerInch == 0 ?
            protocol::maximumDisplayDimension :
            protocol::maximumEdidDimension,
        autoResizeGuest,
        offscreen,
        refreshRate);
}

} // namespace uml::gpu
