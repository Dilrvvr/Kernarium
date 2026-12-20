// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "deferred_fences.hpp"
#include "held_spool_limits.hpp"
#include "protocol.hpp"
#include "unique_descriptor.hpp"
#include "virgl_renderer.hpp"
#include "display.hpp"
#include "memory_pressure.hpp"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <optional>
#include <span>
#include <string_view>
#include <unordered_set>
#include <unordered_map>
#include <variant>
#include <vector>
#include <sys/uio.h>

#ifndef UML_GPU_DEVICE_TESTING
#define UML_GPU_DEVICE_TESTING 0
#endif

namespace uml::gpu {

#if UML_GPU_DEVICE_TESTING
namespace testing {
class VirtioGpuDeviceDependencies;
}
#endif

class VirtioGpuDevice {
public:
    using GuestReader =
        std::function<bool(std::uint64_t, std::span<std::uint8_t>)>;
    using GuestMapper =
        std::function<std::span<std::uint8_t>(std::uint64_t, std::size_t)>;
    using DeferredFence = gpu::DeferredFence;
    struct ProcessResult {
        std::vector<std::uint8_t> response;
        std::optional<DeferredFence> fence;
        /* The context this command destroyed. Its renderer fence state is
         * gone, so nothing the transport holds for it can retire any more. */
        std::optional<std::uint32_t> destroyedContextId;
    };

    struct SharedMemoryAction {
        enum class Type : std::uint8_t {
            map,
            unmap,
        };

        Type type {};
        std::uint64_t actionId {};
        std::uint32_t resourceId {};
        std::uint8_t regionId {};
        std::uint64_t descriptorOffset {};
        std::uint64_t regionOffset {};
        std::uint64_t length {};
        bool writable {};
        UniqueDescriptor descriptor;
    };
#if UML_GPU_DEVICE_TESTING
    VirtioGpuDevice(
        testing::VirtioGpuDeviceDependencies& dependencies,
        GuestReader guestReader,
        GuestMapper guestMapper,
        std::uint32_t dotsPerInch = 0);
#else
    VirtioGpuDevice(
        Display& display,
        GuestReader guestReader,
        GuestMapper guestMapper,
        std::uint32_t dotsPerInch = 0);
#endif
    ~VirtioGpuDevice();

    /* The private memory report (kernel/common/gpu): the guest asks how near
     * the device memory budget is and which of its processes hold it, and may
     * subscribe to an event for a change. It is offered while the renderer has
     * a budget. */
    [[nodiscard]] bool offersMemoryReport() const noexcept;
    /* The private colour extension (kernel/common/gpu): the guest describes
     * the colour of the frames of its scanout, and gets an EDID with colour
     * blocks when the display has a wide-colour or HDR capability. The device
     * always offers it. The 10-bit scanout formats it also carries are offered
     * only to a run that states wide colour (`DisplayColourOptions::wideRun`),
     * when the product does (protocol::productOffersScanout10Bit) or a test
     * launcher says so. */
    [[nodiscard]] bool offersScanout10Bit() const noexcept;
    /* The features the guest's driver negotiated, as the transport learns
     * them with SET_FEATURES, and none when the connection ends. The colour
     * EDID blocks and the description command go to a driver that negotiated
     * the colour feature only, and the 10-bit formats to one that negotiated
     * that feature too. The device's reset keeps them: a guest that resets
     * its device negotiates again. */
    void featuresNegotiated(std::uint64_t features) noexcept;
    /* The guest enabled its control queue again after a suspend. The
     * description stays in force, as do the requests kept across the suspend
     * that were made under it; the first description after it is said as
     * the first of the resume. */
    void controlQueueResumed() noexcept;
    /* The description the next flush of the guest's scanout will have, and
     * how many flushes of the scanout the device has seen: a description is
     * in force from the flush after the last one it saw. The count runs for
     * the device's life, across the guest's resets. */
    [[nodiscard]] const FrameDescription& frameDescription() const noexcept
    {
        return description_;
    }
    [[nodiscard]] std::uint64_t scanoutFlushCount() const noexcept
    {
        return scanoutFlushes_;
    }
    /* How soon a wake asks the transport to evaluate the subscription. */
    enum class MemoryWake {
        /* Graphics memory changed: once a burst of changes has passed. */
        coalesced,
        /* An allocation was refused: at once, so that the guest's reclaimer
         * hears of it while the allocation's caller still waits. */
        immediate,
    };
    /* Called, on whichever thread made the change and with no lock held,
     * when graphics memory changes or an allocation is refused while a guest
     * is subscribed; the transport sets it before the guest runs, and it must
     * be quick. */
    void setMemoryWake(std::function<void(MemoryWake)> wake);
    /* Evaluates the subscription at `now` (MemoryPressure), on the transport
     * thread; returns whether it raised the event. */
    bool evaluateMemory(std::chrono::steady_clock::time_point now) noexcept;
    /* When to evaluate again if nothing changes before; nothing while calm or
     * unsubscribed. */
    [[nodiscard]] std::optional<std::chrono::steady_clock::time_point>
        memoryDeadline() const noexcept;
    /* Whether the guest has yet to clear the memory event. */
    [[nodiscard]] bool memoryEventPending() const noexcept;
    [[nodiscard]] protocol::GpuConfig config() const noexcept;
    void recordConfigRead(
        std::uint32_t offset,
        std::uint32_t size) noexcept;
    void notifyDisplayChanged() noexcept;
    void clearEvents(std::uint32_t events) noexcept;
    [[nodiscard]] bool displayEventPending() const noexcept;
    // The caller owns this flag and must keep it alive until it clears the
    // registration after process() has returned.
    void setStopRequest(const std::atomic_bool* stopRequested) noexcept;
    void reset() noexcept;
#if UML_GPU_DEVICE_TESTING
    /* The bounds of reset()'s teardown wait, for a test that holds one. */
    void setTeardownBoundsForTesting(
        std::chrono::milliseconds limit,
        std::chrono::milliseconds grace) noexcept
    {
        teardownLimit_ = limit;
        teardownGrace_ = grace;
    }
#endif
    [[nodiscard]] std::vector<std::uint8_t> process(
        std::span<const std::uint8_t> request,
        bool cursorQueue);
    /* A control command whose reply would not fit in `responseCapacity`, the
     * bytes the guest left for it, is refused with errorInvalidParameter and
     * changes nothing: before it runs, or for GET_CAPSET, which changes
     * nothing anyway, once its reply is built. The caller has checked that a
     * response header fits. */
    [[nodiscard]] ProcessResult processWithDeferredFence(
        std::span<const std::uint8_t> request,
        bool cursorQueue,
        std::uint64_t fenceCookie,
        std::size_t responseCapacity);
    [[nodiscard]] bool canProcessWhileFencesPending(
        std::span<const std::uint8_t> request,
        bool cursorQueue) const noexcept;
    /* The answer to a request that will not run, because the guest that sent
     * it is ending: a control header of type OK_NODATA that echoes the
     * request's fence flag, fence id, context id and ring index, with the rest
     * zero, so the guest retires the request's fence and goes on. Nothing is
     * created, submitted or changed. A cursor command, which has no response,
     * and a request too short for a header get nothing. */
    [[nodiscard]] std::vector<std::uint8_t> discardedResponse(
        std::span<const std::uint8_t> request,
        bool cursorQueue) const;
    /* The request's answer while the request gate is held (request_gate.hpp),
     * when the guest can be given it without the host's GPU, or none, which
     * leaves the request in its ring for the gate's opening. Nothing here
     * reaches the renderer or the display.
     *
     * Answered at once from the device's own figures: the display and EDID
     * queries, the memory report, a capability set already fetched by an open
     * gate, and a cursor command, which the device only consumes.
     *
     * Answered as a success, kept in order and run when the gate opens (the
     * spool): a submission of Virgl commands that change state or draw, and
     * the creation and destruction of Virgl contexts and resources, their
     * backing and their attachment to a context. A later command is checked
     * against the device as the commands kept before it will have left it, so
     * that it is answered as it would be after them, and the answer to a
     * command that fails when it runs is lost: that failure is logged. A
     * fence the command carries is answered with it and not run, so that
     * the guest's wait for it ends; the guest's fences retire in order, which
     * is why a fenced request is not answered behind one that waits.
     *
     * Everything else waits, and the server parks it: every Venus command,
     * transfers between the host's resources and the guest's memory, the
     * commands that return host data, resource mapping, the scanout, and a
     * request that would pass heldSpoolMaximumEntries or
     * heldSpoolMaximumBytes. */
    struct HeldAnswer {
        bool answered {};
        std::vector<std::uint8_t> response;
        /* A request left unanswered carries a fence: the fenced requests
         * that come after it wait for it. */
        bool fenced {};
        /* A request left unanswered may write the guest's pages (a readback),
         * and the resource it names: what a later transfer to the host would
         * copy from them is not copied while one waits. */
        bool readback {};
        std::uint32_t resource {};
    };
    /* What the earlier requests that wait (they are parked) are. `fenced`
     * says that one carries a fence: a request that carries a fence is not
     * answered before it, whatever it is, and one that carries none is
     * answered as usual. A transfer to the host is not kept while a request
     * that may write the guest's pages (`readback`) waits, or one that names
     * its resource (`resources`), because the bytes it would copy are not yet
     * what the guest's order makes them. */
    struct HeldAhead {
        bool fenced {};
        bool readback {};
        const std::unordered_map<std::uint32_t, std::uint32_t>* resources {};
        [[nodiscard]] bool names(std::uint32_t resource) const
        {
            return resources != nullptr && resources->contains(resource);
        }
    };
    /* The caller has answered the fences the guest was owed when the gate
     * closed: none is owed while it is closed. */
    [[nodiscard]] HeldAnswer processHeld(
        std::span<const std::uint8_t> request,
        bool cursorQueue,
        const HeldAhead& ahead,
        std::size_t responseCapacity);
    [[nodiscard]] HeldAnswer processHeld(
        std::span<const std::uint8_t> request,
        bool cursorQueue,
        bool fenceBlocked,
        std::size_t responseCapacity)
    {
        return processHeld(
            request, cursorQueue, HeldAhead {.fenced = fenceBlocked},
            responseCapacity);
    }
    [[nodiscard]] bool hasSpooledWork() const noexcept
    {
        return !spool_.empty();
    }
    /* Whether the kept commands made or ended the context, which the ledger
     * (and so the process it names) learns only when they run: its owner, as
     * the ledger has it now, is not the owner of the context the guest means. */
    [[nodiscard]] bool contextChangedWhileHeld(std::uint32_t contextId) const noexcept
    {
        return heldContexts_.contains(contextId);
    }
    /* How many commands the spool has taken and run or dropped in all. */
    [[nodiscard]] std::uint64_t spoolAdded() const noexcept { return spoolAdded_; }
    [[nodiscard]] std::uint64_t spoolRun() const noexcept { return spoolRun_; }
    /* Runs the oldest kept command, on the renderer, without the fence it
     * carried; a command that fails is counted and the next one runs. Called
     * with the gate open, and once the spool is empty the device's view of
     * what the kept commands leave is released. Returns the context the
     * command destroyed, which the transport forgets as it does for a
     * command that came from the guest. */
    std::optional<std::uint32_t> replayOneSpooled() noexcept;
    /* Forgets the kept commands, which never run: the connection is ending. */
    void discardSpool() noexcept;
    /* What the device did while the gate was held, since the last call. */
    struct HeldFigures {
        std::size_t answered {};
        std::size_t spooled {};
        std::size_t peakEntries {};
        std::size_t peakBytes {};
        bool boundReached {};
    };
    [[nodiscard]] HeldFigures takeHeldFigures() noexcept;
    [[nodiscard]] int pollContextFences(
        std::uint32_t contextId) noexcept;
    [[nodiscard]] int pollRenderer() noexcept;
    /* Work that only a poll completes: a waiting query, which a guest spins
     * on and wants polled quickly, and a flushed scanout whose texture is
     * not ready. */
    [[nodiscard]] bool rendererHasPendingWork() noexcept;
    [[nodiscard]] bool rendererHasWaitingQueries() noexcept;
    /* A flush of a Virgl scanout whose texture a context's driver thread has
     * not finished producing does not wait for it: the display keeps the
     * picture it has, and the flushed one is shown by the first
     * pollPendingScanout() that finds the texture ready. The flushes that
     * come meanwhile add to it, and a change of the scanout drops it. */
    [[nodiscard]] bool hasPendingScanout() const noexcept
    {
        return pendingScanout_.has_value();
    }
    void pollPendingScanout() noexcept;
    /* Whether the context runs on the Venus render server, whose fences
     * retire per context, and not on the Virgl renderer, whose fences retire
     * together. */
    [[nodiscard]] bool isVenusContext(std::uint32_t contextId) const noexcept
    {
        return venusContexts_.contains(contextId);
    }
    /* Whether the guest has made the context, of either kind, and not yet
     * destroyed it. */
    [[nodiscard]] bool hasContext(std::uint32_t contextId) const noexcept
    {
        return contexts_.contains(contextId);
    }
    /* What a request orders itself by while the server keeps requests of
     * busy contexts waiting (parkVerdict): the resource it names, or 0,
     * whether it changes or presents the scanout, whether it maps or unmaps
     * in the host-visible aperture, and whether it releases the resource. One
     * statement for every command: a command added to GpuCommand has no key
     * set, and so does not compile, until it states one. Empty for a type that
     * is no command. */
    struct OrderingKeys final {
        std::uint32_t resource {};
        bool scanout {};
        /* The host-visible aperture, which a mapping and an unmapping share. */
        bool aperture {};
        /* It releases its resource, which ends more than the resource when
         * the resource is shown or mapped (releaseEffects). */
        bool releases {};
        [[nodiscard]] friend bool operator==(
            const OrderingKeys&, const OrderingKeys&) noexcept = default;
    };
    [[nodiscard]] static std::optional<OrderingKeys> orderingKeys(
        std::span<const std::uint8_t> request) noexcept;
    /* What the release of this resource would end beyond the resource: the
     * picture on the scanout when it is the resource shown, and the mapping
     * of a blob in the host-visible aperture. State the request does not name,
     * read when the request is met. */
    struct ReleaseEffects final {
        bool scanout {};
        bool aperture {};
    };
    [[nodiscard]] ReleaseEffects releaseEffects(
        std::uint32_t resourceId) const noexcept;
    /* The contexts that hold the resource, as the ledger has it. */
    [[nodiscard]] std::vector<std::uint32_t> contextsHolding(
        std::uint32_t resourceId) const;
    /* Idle guest contexts release what the host GL driver keeps for them
     * (VirglRenderer::trimIdleContexts): how long until the next could be
     * idle, and the call to make when that time has passed. */
    [[nodiscard]] std::optional<std::chrono::steady_clock::duration>
        nextIdleTrimDelay() const noexcept;
    void trimIdleContexts() noexcept;
    /* Every held fence has been answered without the renderer, so the idle
     * trim stops waiting for them (VirglRenderer::noteFencesAnswered). */
    void noteFencesAnswered() noexcept;
    /* Waits up to `timeout` until nothing the guest's contexts started is
     * still on its way to the host GPU, or running on it. Whether that
     * happened. The thread that drives the renderer calls it. */
    [[nodiscard]] bool quiesceRenderer(std::chrono::milliseconds timeout) noexcept;
    [[nodiscard]] int contextFenceStatus(
        const DeferredFence& fence) noexcept;
    [[nodiscard]] std::optional<SharedMemoryAction>
        takeSharedMemoryAction() noexcept;
    void completeSharedMemoryAction(
        std::uint64_t actionId,
        bool success) noexcept;
    void prepareReset() noexcept;

private:
    struct BackingEntry {
        std::uint64_t address {};
        std::uint32_t length {};
    };

    struct Resource {
        protocol::GpuFormat format {};
        std::uint32_t width {};
        std::uint32_t height {};
        std::vector<std::uint8_t> pixels;
        std::vector<BackingEntry> backing;
    };

    struct VirglResource {
        protocol::GpuFormat format {};
        std::uint32_t target {};
        std::uint32_t width {};
        std::uint32_t height {};
        std::vector<iovec> vectors;
        /* A buffer the renderer keeps in the guest's pages (guestPageBuffer):
         * a held gate leaves its backing and end in the ring. */
        bool guestPages {};
    };

    struct BlobResource {
        enum class MappingState : std::uint8_t {
            unmapped,
            mapping,
            mapped,
            unmapping,
        };

        std::uint32_t contextId {};
        bool venus {};
        std::uint32_t memory {};
        std::uint32_t flags {};
        std::uint64_t size {};
        std::uint64_t chargedSize {};
        std::uint64_t regionOffset {};
        std::uint64_t pendingActionId {};
        MappingState mappingState {MappingState::unmapped};
        bool retireAfterAction {};
    };

    [[nodiscard]] std::vector<std::uint8_t> response(
        const protocol::GpuControlHeader& request,
        protocol::GpuResponse type) const;
    /* The answer to a memory query whose reply may use `capacity` bytes. */
    [[nodiscard]] std::vector<std::uint8_t> memoryReport(
        const protocol::GpuControlHeader& request,
        std::span<const std::uint8_t> bytes,
        std::size_t capacity);
    [[nodiscard]] std::uint64_t guestMemoryRefusals() const noexcept;
    [[nodiscard]] MemoryPressure::Reading memoryReading() const noexcept;
    /* The ledger's observer that calls memoryWake_, or none without one. */
    [[nodiscard]] std::function<void()> memoryObserver();
    [[nodiscard]] std::vector<std::uint8_t> displayInfo(
        const protocol::GpuControlHeader& request) const;
    [[nodiscard]] std::vector<std::uint8_t> edid(
        const protocol::GpuGetEdid& request) const;
    /* SET_SCANOUT_DESCRIPTION: refused with the description unchanged unless
     * the driver negotiated the colour feature and the body is whole. */
    [[nodiscard]] std::vector<std::uint8_t> scanoutDescription(
        const protocol::GpuControlHeader& header,
        std::span<const std::uint8_t> request);
    /* Puts `next` in force from the next flush of the scanout, and says so
     * once if it differs (or when `announce`): `cause` is what changed it. */
    void setDescription(
        const FrameDescription& next, std::string_view cause,
        bool announce = false) noexcept;
    /* Whether a resource or a scanout may have `format`: one of the formats
     * the device converts, or a 10-bit one the driver negotiated. */
    [[nodiscard]] bool acceptsFormat(std::uint32_t format) const noexcept;
    /* Whether `format` is a private 10-bit one the driver did not negotiate:
     * the one test admission to a held gate and the command itself share. */
    [[nodiscard]] bool refusesPrivateFormat(std::uint32_t format) const noexcept;
    /* Whether the format of the resource the scanout shows is still one the
     * driver has. */
    [[nodiscard]] bool scanoutFormatAccepted() const noexcept;
    /* One line of the device's log. */
    void log(std::string_view line) const noexcept;
    /* Says why RESOURCE_CREATE_BLOB was refused: `rc` is the renderer's
     * answer, or zero where the device refused it. `create` is null for a
     * request too short to hold the command. */
    void logBlobRefusal(
        const char* reason, int rc, std::uint32_t contextId,
        const protocol::GpuResourceCreateBlob* create) noexcept;
    [[nodiscard]] bool readBacking(
        const Resource& resource,
        std::uint64_t offset,
        std::span<std::uint8_t> destination) const;
    [[nodiscard]] bool parseBacking(
        std::span<const std::uint8_t> request,
        std::size_t entriesOffset,
        std::uint32_t entryCount,
        std::vector<iovec>& vectors) const;
    /* The renderer's capability set, or the response a query for it fails
     * with. */
    [[nodiscard]] std::variant<VirglRenderer::Capset, protocol::GpuResponse>
    rendererCapset(std::uint32_t capsetId) const;
    [[nodiscard]] std::vector<std::uint8_t> capsetInfo(
        const protocol::GpuGetCapsetInfo& request) const;
    [[nodiscard]] std::vector<std::uint8_t> capset(
        const protocol::GpuGetCapset& request) const;
    [[nodiscard]] std::vector<std::uint8_t> processInternal(
        std::span<const std::uint8_t> request,
        bool cursorQueue,
        std::uint64_t fenceCookie,
        std::optional<DeferredFence>* deferredFence,
        std::optional<std::uint32_t>* destroyedContextId);
    /* What the kept commands will have made of a resource, which is what the
     * device has for it unless a kept command made, changed or ended it. */
    struct ResourceView {
        enum class Kind : std::uint8_t {
            none,
            virgl,
            blob,
            twoDimensional,
        };

        Kind kind {Kind::none};
        bool backed {};
        bool venus {};
        bool unmapped {};
        bool guestPages {};
    };
    struct HeldEffect {
        enum class Type : std::uint8_t {
            none,
            contextMade,
            contextEnded,
            resourceMade,
            resourceEnded,
            resourceBacked,
            resourceUnbacked,
            /* A transfer to the host, with its `payload`. */
            transferToHost,
        };

        Type type {};
        std::uint32_t id {};
        /* For a transfer to the host, the bytes of the guest's backing that it
         * reads, from its offset. */
        std::vector<std::uint8_t> payload {};
    };
    [[nodiscard]] ResourceView resourceInView(std::uint32_t id) const;
    [[nodiscard]] bool contextInView(std::uint32_t id) const;
    /* The effect on the device's view of a command the spool may keep, or
     * none when the command stays in its ring. Changes nothing of the view;
     * a transfer to the host reads the guest's backing. */
    [[nodiscard]] std::optional<HeldEffect> heldEffect(
        std::span<const std::uint8_t> request,
        const protocol::GpuControlHeader& header,
        const HeldAhead& ahead);
    /* What a request that waits may change, for the requests behind it. */
    void describeParked(
        std::span<const std::uint8_t> request,
        const protocol::GpuControlHeader& header,
        HeldAnswer& answer) const;
    [[nodiscard]] bool capsetReadyWithoutRenderer(
        std::span<const std::uint8_t> request,
        const protocol::GpuControlHeader& header) const;
    /* Whether a 2D, Virgl or blob resource already holds the ID. */
    [[nodiscard]] bool resourceIdInUse(std::uint32_t id) const noexcept
    {
        return resources_.contains(id) || virglResources_.contains(id) ||
            blobResources_.contains(id);
    }
    /* Queues the shared-memory action that unmaps a mapped blob and marks
     * the resource unmapping, or returns the error to answer: the action IDs
     * are exhausted, or the queue ran out of memory. An action ID that was
     * taken is spent either way. */
    [[nodiscard]] std::optional<protocol::GpuResponse> queueUnmap(
        std::uint32_t resourceId, BlobResource& resource);
    /* Finishes a fenced command: defers it to the caller's fence cookie when
     * its ring can be, otherwise waits for the renderer to retire it. Returns
     * whether the renderer took the fence. */
    [[nodiscard]] bool completeFence(
        const protocol::GpuControlHeader& header,
        std::uint64_t fenceCookie,
        std::optional<DeferredFence>* deferredFence);
    void releaseBlobScanout() noexcept;
    void clearScanout() noexcept;
    [[nodiscard]] protocol::GpuResponse presentReadback(
        std::uint32_t resourceId,
        protocol::GpuFormat format,
        const protocol::GpuRectangle& damage,
        const FrameDescription& description);
    /* What a flush of a Virgl scanout shows: the resource's Metal texture, or
     * a readback of it where the display takes none. */
    struct VirglScanoutSource {
        std::uint32_t width {};
        std::uint32_t height {};
        protocol::GpuFormat format {};
        /* A Virgl context's blob, whose texture must also match the
         * scanout's offset and format. */
        bool blob {};
    };
    void holdPendingScanout(
        std::uint32_t resourceId,
        const protocol::GpuRectangle& damage,
        const FrameDescription& description);
    /* Shows the resource, with the damage of the flush and of the flushes of it
     * that were held back. A texture that is not ready leaves the
     * display as it is and records the flush as pending; the answer is then
     * success, as for any frame that is shown later. A flush that arrives
     * after the same resource has been held back for pendingScanoutPatience
     * waits for the texture instead, for the GPU to finish it and for about a
     * frame at most: a picture that a context keeps drawing into is never
     * found idle by a poll. A picture still busy after that stays held. */
    [[nodiscard]] protocol::GpuResponse presentVirglScanout(
        std::uint32_t resourceId,
        const VirglScanoutSource& source,
        const protocol::GpuRectangle& flushed,
        const FrameDescription& description,
        bool fromPoll = false);
    [[nodiscard]] std::span<std::uint32_t> blobMappingPages(
        std::uint64_t offset, std::uint64_t size) noexcept;

#if UML_GPU_DEVICE_TESTING
    testing::VirtioGpuDeviceDependencies& dependencies_;
#else
    Display& display_;
#endif
    GuestReader guestReader_;
    GuestMapper guestMapper_;
    std::uint32_t dotsPerInch_;
    /* How long the whole of a reset may take, the settling in it included,
     * before a Venus device's teardown stops waiting for its queues and loses
     * the device: a guest that keeps the host GPU busy cannot hold a clean
     * stop past it. The reset then waits a moment more for the render server
     * to have ended the contexts' workers, which a device that gave up at the
     * limit needs to finish; one stuck beyond it does not hold the guest's
     * next session. */
    std::chrono::milliseconds teardownLimit_ {VirglRenderer::venusTeardownLimit};
    std::chrono::milliseconds teardownGrace_ {5'000};
#if !UML_GPU_DEVICE_TESTING
    VirglRenderer renderer_;
#endif
    /* The capability sets the renderer gave, kept for the connection: a held
     * gate answers a query for one from here and leaves the others waiting. */
    mutable std::unordered_map<std::uint32_t, VirglRenderer::Capset> capsetCache_;
    /* The commands a held gate answered and left to run (processHeld), with
     * their bytes, and what they will have made of the contexts and resources
     * by the time they have all run: a context or a resource that exists after
     * them (true) or not, and a resource's backing. Cleared when they have. */
    /* A kept command's bytes, and for a transfer to the host the bytes it
     * reads from the guest's backing, copied when it arrived. */
    struct Spooled {
        std::vector<std::uint8_t> bytes;
        std::vector<std::uint8_t> payload;
    };
    std::deque<Spooled> spool_;
    /* The bytes of the kept transfer that is running (replayOneSpooled). */
    const std::vector<std::uint8_t>* replayPayload_ {};
    std::size_t spoolBytes_ {};
    std::uint64_t spoolAdded_ {};
    std::uint64_t spoolRun_ {};
    std::unordered_map<std::uint32_t, bool> heldContexts_;
    std::unordered_map<std::uint32_t, std::optional<bool>> heldResources_;
    HeldFigures heldFigures_;
    std::size_t replayFailures_ {};
    std::uint32_t firstReplayFailureCommand_ {};
    std::uint32_t firstReplayFailureResponse_ {};
    std::unordered_map<std::uint32_t, Resource> resources_;
    std::unordered_map<std::uint32_t, VirglResource> virglResources_;
    std::unordered_map<std::uint32_t, BlobResource> blobResources_;
    /* The blob creations refused, which bounds the lines that say so. */
    std::uint32_t blobRefusals_ {};
    std::vector<std::uint32_t> blobMappingOwners_;
    std::unordered_set<std::uint32_t> contexts_;
    std::unordered_set<std::uint32_t> venusContexts_;
    std::vector<std::uint8_t> transferStaging_;
    /* A Virgl scanout's CPU readback. The first flush that reads back sizes
     * it to the whole scanout; it is released when the scanout changes size,
     * becomes a 2D or native Metal scanout, or is disabled. */
    std::vector<std::uint8_t> readbackStaging_;
    const std::atomic_bool* stopRequested_ {};
    std::uint64_t displayGeneration_ {};
    std::uint64_t reportedDisplayGeneration_ {};
    std::uint64_t clearedDisplayGeneration_ {};
    /* The memory event, kept as the display event is. */
    std::uint64_t memoryGeneration_ {};
    std::uint64_t reportedMemoryGeneration_ {};
    std::uint64_t clearedMemoryGeneration_ {};
    /* How many events this connection has raised. */
    std::uint32_t memoryEventsRaised_ {};
    MemoryPressure memoryPressure_;
    std::function<void(MemoryWake)> memoryWake_;
    /* The refusals the last wake knew of, which the ledger's observer reads
     * and updates. */
    std::atomic<std::uint64_t> wokenRefusals_ {};
    std::vector<SharedMemoryAction> sharedMemoryActions_;
    std::uint64_t nextSharedMemoryActionId_ {1};
    /* The colour extension: what the driver negotiated, the description in
     * force for the scanout, and how many flushes of the scanout have come. */
    bool colourNegotiated_ {};
    bool scanout10BitNegotiated_ {};
    mutable bool colourNotOfferedReported_ {};
    /* Whether a description the display did not advertise has been refused
     * and said so since the features were negotiated. */
    bool descriptionNotAdvertisedReported_ {};
    /* Whether a description command has come since the connection was made,
     * reset or resumed. */
    bool descriptionReceived_ {};
    FrameDescription description_ {};
    /* The changes of description since the connection was made or reset. */
    std::uint32_t descriptionChangesSeen_ {};
    std::uint64_t scanoutFlushes_ {};
    std::uint32_t scanoutResource_ {};
    protocol::GpuRectangle scanoutRectangle_ {};
    protocol::GpuFormat scanoutFormat_ {};
    std::uint32_t scanoutWidth_ {};
    std::uint32_t scanoutHeight_ {};
    std::uint32_t scanoutStride_ {};
    std::uint32_t scanoutOffset_ {};
    void* scanoutTexture_ {};
    /* The scanout is a Virgl context's blob: each flush looks up the Metal
     * texture that stores it and reads it back only when there is none. */
    bool scanoutVirglBlob_ {};
    struct PendingScanout {
        std::uint32_t resourceId {};
        protocol::GpuRectangle damage {};
        FrameDescription description {};
        /* When the resource was first held back without being shown. */
        std::chrono::steady_clock::time_point firstHeldAt {};
    };
    std::optional<PendingScanout> pendingScanout_;
    void* scanoutMapping_ {};
    std::uint64_t scanoutMappingSize_ {};
};

} // namespace uml::gpu
