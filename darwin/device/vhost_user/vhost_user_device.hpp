// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "shared_memory_regions.hpp"
#include "unique_descriptor.hpp"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

namespace uml::platform {
class GraphicsWaitFigures;
}

namespace uml::virtio {

enum class VhostUserQueueAction : std::uint8_t {
    retry,
    complete,
    defer,
};

struct VhostUserQueueResult final {
    VhostUserQueueAction action {VhostUserQueueAction::retry};
    std::vector<std::uint8_t> response;
};

struct VhostUserQueueCompletion final {
    std::uint64_t requestId {};
    std::vector<std::uint8_t> response;
};

/* The bytes of trivially copyable values laid end to end, as a response or
 * a configuration carries them. */
template<typename... Values>
[[nodiscard]] std::vector<std::uint8_t> toBytes(const Values&... values)
{
    static_assert((std::is_trivially_copyable_v<Values> && ...));
    std::vector<std::uint8_t> result((sizeof(Values) + ... + 0U));
    std::size_t offset = 0;
    ((std::memcpy(result.data() + offset, &values, sizeof(Values)),
      offset += sizeof(Values)),
     ...);
    return result;
}

/* The trivially copyable value at the start of `bytes`. The caller has
 * checked that `bytes` holds at least sizeof(Value). */
template<typename Value>
[[nodiscard]] Value fromBytes(std::span<const std::uint8_t> bytes)
{
    static_assert(std::is_trivially_copyable_v<Value>);
    Value value {};
    std::memcpy(&value, bytes.data(), sizeof(value));
    return value;
}

struct VhostUserSharedMemoryRegion final {
    std::uint8_t id {};
    std::uint64_t size {};
};

struct VhostUserSharedMemoryAction final {
    enum class Type : std::uint8_t {
        map,
        unmap,
    };

    Type type {};
    std::uint64_t actionId {};
    std::uint8_t regionId {};
    std::uint64_t descriptorOffset {};
    std::uint64_t regionOffset {};
    std::uint64_t length {};
    bool writable {};
    uml::gpu::UniqueDescriptor descriptor;
};

class VhostUserDevice {
public:
    using GuestMapper = std::function<std::span<std::uint8_t>(std::uint64_t, std::size_t)>;
    virtual ~VhostUserDevice() = default;

    [[nodiscard]] virtual const char* name() const noexcept = 0;
    [[nodiscard]] virtual std::uint64_t features() const noexcept = 0;
    [[nodiscard]] virtual std::size_t queueCount() const noexcept = 0;
    [[nodiscard]] virtual std::vector<std::uint8_t> configuration() const = 0;
    /* Where the transport records what it does on queue 0, for a device whose
     * guest's waits the runtime watches (platform/graphics_wait_figures.hpp);
     * null for every other. */
    [[nodiscard]] virtual uml::platform::GraphicsWaitFigures*
        waitFigures() noexcept
    {
        return nullptr;
    }
    virtual void configurationRead(
        std::uint32_t,
        std::uint32_t) noexcept
    {
    }
    virtual void writeConfiguration(
        std::uint32_t offset,
        std::uint32_t flags,
        std::span<const std::uint8_t> bytes) = 0;
    [[nodiscard]] virtual VhostUserQueueResult processQueue(
        std::uint32_t index,
        std::uint64_t requestId,
        std::span<const std::uint8_t> request,
        std::size_t responseCapacity) = 0;
    /* Whether a buffer with no readable bytes is a request to the gate. A
     * device whose queues hold buffers it only fills (events) leaves them out
     * of it, as without a gate; one whose guest sends such a buffer only by
     * mistake has it held, answered or discarded like any other request. */
    [[nodiscard]] virtual bool gatesRequestsWithoutReadableBytes() const noexcept
    {
        return false;
    }
    /* The answer to a request that is not run because the guest that sent
     * it is ending and its gate has been told to discard (request_gate.hpp).
     * The guest's own shutdown waits for these completions, so the answer is
     * the one a guest cannot tell from success while nothing has happened:
     * the bytes of a response that reports no error, carrying whatever the
     * request needs echoed for its sender to retire it, a fence above all.
     * Empty for a request whose queue returns no response. The device is not
     * called otherwise; this reads the request and changes nothing. */
    [[nodiscard]] virtual std::vector<std::uint8_t> discardedResponse(
        std::uint32_t /* queueIndex */,
        std::span<const std::uint8_t> /* request */) const
    {
        return {};
    }
    /* What a device does with a request while the gate is held
     * (request_gate.hpp), when it can answer without the host's GPU: the
     * request is `answered`, and the response is what it completes with (empty
     * for a request that has none), or it is not, and waits for the gate's
     * opening. Called on the server's thread for a request on an enabled
     * queue, in the order the guest sent them.
     *
     * A request that is not answered stays in its ring with the ones behind it
     * unless the device parks requests (parksRequestsWhileHeld()), in which
     * case the server takes it out of the ring, keeps it in arrival order
     * with what the device answered, and the requests behind it are offered
     * to the device as well. `ahead` says what the parked requests that are
     * still waiting are: one that `blocksLater` means a request that must not
     * be answered before it (a guest's fences retire in order) is left
     * unanswered too, and a device that keeps what it answers to run later
     * must not let it overtake a parked request that could change what it
     * keeps: one that writes the guest's memory (`readback`), or one that names
     * a resource (`resources`). */
    struct HeldAhead final {
        bool fenced {};
        bool readback {};
        const std::unordered_map<std::uint32_t, std::uint32_t>* resources {};
        [[nodiscard]] bool names(std::uint32_t resource) const
        {
            return resources != nullptr && resources->contains(resource);
        }
    };
    struct HeldAnswer final {
        bool answered {};
        std::vector<std::uint8_t> response;
        /* For a request left unanswered: whether the requests that must not
         * be answered before it have to wait for it. */
        bool blocksLater {};
        /* For a request left unanswered: what the device says it may change
         * of what later requests keep, as `HeldAhead` gives it back. */
        bool readback {};
        std::uint32_t resource {};
    };
    [[nodiscard]] virtual HeldAnswer answerWhileHeld(
        std::uint32_t /* queueIndex */,
        std::span<const std::uint8_t> /* request */,
        std::size_t /* responseCapacity */,
        const HeldAhead& /* ahead */)
    {
        return {};
    }
    /* Who a request belongs to, in the device's own numbering (the GPU's
     * context), for the requesters the gate says are waiting
     * (RequestGate::waiters): `id` is nonzero for a request the device can
     * name the requester of, and `ends` says the request ends the requester
     * (a context's destruction), so that nobody waits on its behalf. Reads the
     * request and changes nothing; called on the server's thread for each
     * request it offers to answerWhileHeld(), whose answer it is given. */
    struct Requester final {
        std::uint32_t id {};
        bool ends {};
    };
    [[nodiscard]] virtual Requester requesterOf(
        std::uint32_t /* queueIndex */,
        std::span<const std::uint8_t> /* request */) const noexcept
    {
        return {};
    }
    /* Whether the device asks to be told when the request gate closes, on the
     * server's thread: it wants to settle what it owes the guest before it
     * answers a request while held. A device that does not ask is not told,
     * and the gate does not wake the server for it. */
    [[nodiscard]] virtual bool wantsHoldNotice() const noexcept { return false; }
    /* The gate has closed (once for each closing, before the device is asked
     * anything while held). What the device completes here is published
     * (takeQueueCompletion) before the requests that wait. The device also
     * settles here what it has handed to threads of its own, so that nothing
     * it started reaches the host's GPU after the hold: `deadline` is when
     * the hold stops waiting. False when it could not in time, which the
     * hold reports as not drained. */
    [[nodiscard]] virtual bool holdBegun(
        std::chrono::steady_clock::time_point /* deadline */) noexcept
    {
        return true;
    }
    /* The orders a device keeps requests in while their owner is busy. A
     * request that joins an order (a key) waits behind every earlier request
     * of that key, so that what one owner does stays in the order it sent
     * and does not hold the thread, or the requests of the other owners,
     * while it is busy. `ParkedKeys` has, for each key, how many requests
     * wait, how many bytes they cost the server, and since when the key has
     * had a request waiting without a break. */
    struct ParkedKey final {
        std::uint32_t requests {};
        std::size_t bytes {};
        std::chrono::steady_clock::time_point since;
        /* Whom the requests that wait under this key belong to, or wait
         * behind, each with how many of them do (ParkVerdict::owners). */
        std::vector<std::pair<std::uint64_t, std::uint32_t>> owners;
    };
    using ParkedKeys = std::unordered_map<std::uint64_t, ParkedKey>;
    struct ParkVerdict final {
        enum class Kind : std::uint8_t {
            /* Offer it to processQueue() now. */
            run,
            /* Take it out of its ring and keep it in each of `keys`. */
            park,
            /* Leave it at its ring head: nothing behind it is read. The
             * device asks for this only when it has done what lets the
             * request through, and the server offers it again at its next
             * pass, or on an event of the device's. */
            retry,
        };
        Kind kind {Kind::run};
        std::vector<std::uint64_t> keys;
        /* Whom the kept request belongs to, or waits behind: the server
         * keeps it with each key of the request (ParkedKey::owners), for the
         * device to read when a later request names the same thing. Only for
         * `park`. */
        std::vector<std::uint64_t> owners;
    };
    /* What to do with a request taken from an enabled ring while the gate is
     * open, before it is offered to processQueue(). Called on the server's
     * thread, after the device has looked at what is due. A request that
     * parks runs again, with no second verdict, once parkedMayRun() holds for
     * each of its keys and no earlier request of any of them waits. The
     * server bounds what it keeps with the bytes the held gate's parking is
     * bounded by, and a request that would pass them is left in its ring, as
     * for `retry`, after parkRefused(). */
    [[nodiscard]] virtual ParkVerdict parkVerdict(
        std::uint32_t /* queueIndex */,
        std::span<const std::uint8_t> /* request */,
        const ParkedKeys& /* parked */)
    {
        return {};
    }
    /* Whether a parked request of this key may run now. */
    [[nodiscard]] virtual bool parkedMayRun(
        std::uint64_t /* key */, const ParkedKey& /* use */)
    {
        return true;
    }
    /* The server could not keep a request the device parked, since what it
     * keeps is at its bounds. The request stays at its ring head, and nothing
     * behind it is read until the device lets what waits run: the device
     * answers with the keys that may run now (parkedMayRun()), so that the
     * list drains and the request is offered again. */
    virtual void parkRefused(
        std::span<const std::uint64_t> /* keys */,
        const ParkedKeys& /* parked */)
    {
    }
    /* Whether the server parks what the device does not answer while the gate
     * is held, so that later requests can be answered. The requests wait in
     * the server, not in the ring, in the order they came, and run when the
     * gate opens, each in its place among what the device answered
     * meanwhile (heldWorkRun()). A device that does not opt in has what it
     * does not answer, and everything behind it, stay in the ring. */
    [[nodiscard]] virtual bool parksRequestsWhileHeld() const noexcept
    {
        return false;
    }
    /* How many pieces of held work (hasHeldWork()) the device has taken in all
     * and how many it has run or dropped, which only grow: the server runs a
     * parked request once the device has run as many as it had taken when the
     * request arrived. */
    [[nodiscard]] virtual std::uint64_t heldWorkAdded() const noexcept { return 0; }
    [[nodiscard]] virtual std::uint64_t heldWorkRun() const noexcept { return 0; }
    /* Whether the device holds work it answered while the gate was held and has
     * yet to do. The server has it run before any request it takes once the
     * gate is open, one call of runHeldWork() in each entry of the gate, so
     * that a gate that closes again between two stops after the one: the work
     * that is left waits for the next opening. It is dropped, never run, when
     * the gate discards or the device resets; a device that owes the guest an
     * answer for it completes that without the host's GPU, since the gate
     * leaves its event source masked until the guest has gone. */
    [[nodiscard]] virtual bool hasHeldWork() const noexcept { return false; }
    virtual void runHeldWork() {}
    virtual void dropHeldWork() noexcept {}
    /* What the device did while the gate was held, for the one line the server
     * prints when the gate opens, and the figures start again; empty when it
     * did nothing. `waiting` is how many requests the hold left in the rings. */
    [[nodiscard]] virtual std::string takeHeldReport(std::size_t /* waiting */)
    {
        return {};
    }
    /* A short description of a request for the debug log of the requests a
     * closed gate held back (`UML_GPU_HELD_REQUEST_LOG`, vhost_user_server.cpp):
     * its kind and what tells it from another of that kind. Reads the request
     * and changes nothing; empty when the device has nothing to say. */
    [[nodiscard]] virtual std::string describeRequest(
        std::uint32_t /* queueIndex */,
        std::span<const std::uint8_t> /* request */) const
    {
        return {};
    }
    virtual void reset() noexcept = 0;
    virtual void prepareReset() noexcept {}
    /* The guest enables a ring it had disabled, before any buffer on it is
     * served: the resume of a suspend, or a driver that probes again, neither
     * of which resets the device. What the device queued for a ring the guest
     * was not reading is stale by then, and a guest that slept keeps the state
     * it held. A device that must lead with a known state, as the stylus
     * leads with its neutral report, restores it here. */
    virtual void ringEnabledAgain(std::uint32_t /* queueIndex */) noexcept {}
    /* The features the guest's driver negotiated with SET_FEATURES, which a
     * device whose behaviour depends on them keeps until the next call; none
     * (0) when the connection ends. It is not called by a reset of the device
     * alone, which a guest that negotiates again follows. */
    virtual void featuresNegotiated(std::uint64_t /* features */) noexcept {}
    /* Whether a request buffer on a disabled ring stays there until the ring
     * is enabled again, rather than being completed empty at once. A guest
     * suspends by disabling its rings and sends nothing after, so a device
     * whose requests are asynchronous, like the GPU's, keeps what a late
     * submission or a held request left behind and runs it in order after
     * the resume. A device whose guest can wait for a request synchronously,
     * as a console's output waits with interrupts off, must not: a buffer it
     * never completes would hang the guest's suspend. */
    [[nodiscard]] virtual bool keepsRequestsOnDisabledRing() const noexcept
    {
        return false;
    }
    /* Whether a request the device deferred survives the disable of its
     * ring. A guest suspends by disabling its rings one after another and
     * resumes by enabling them in the same order, sending nothing else but
     * kicks, which keep or drop a disabled ring's request buffers as below,
     * so a device that holds a request across the suspend, a codec stream's
     * queued buffer, is not reset by the disable: the transport keeps what
     * the device completes meanwhile and writes it to the ring when the ring
     * is enabled again. A message that changes the memory, the features, a
     * ring's layout or base, or ends the connection resets such a device
     * first, as does the GET_FEATURES that closes a driver's teardown.
     * Without it, disabling a ring while the device holds a request resets
     * the device. Setting it also keeps the request buffers on a disabled
     * ring, as keepsRequestsOnDisabledRing() does, since the guest can post
     * one before the ring's enable reaches the transport. A device that
     * names a shared-memory region may set it: the GET_FEATURES that would
     * reset the device is not answered while the transport waits for the
     * acknowledgement of a map or unmap, but once the wait is over, behind
     * the messages queued before it. The wait ends with the acknowledgement,
     * the end of the backend-request channel, the end of the main socket or a
     * service stop, and fails when backendAcknowledgementBound of its polls
     * is spent once a reply the front-end waits for is behind it. */
    [[nodiscard]] virtual bool keepsDeferredRequestsWhileDisabled() const noexcept
    {
        return false;
    }
    /* Whether the transport runs a kicked queue with the guest's
     * notifications off: it tells the guest not to kick
     * (VRING_USED_F_NO_NOTIFY) while the queue runs, looks for the buffers
     * the guest adds meanwhile before it finishes, and answers a kick that
     * asks for an answer before it runs the queue rather than after. Only a
     * console's kick asks for one; every other driver's asks for none, so its
     * vCPU never waits for the backend. A device whose requests can run long,
     * or whose guest waits for their completions anyway, sets it, so the
     * guest's kicks do not pile up behind the work. */
    [[nodiscard]] virtual bool answersKicksBeforeRunning() const noexcept
    {
        return false;
    }
    // Called only on the transport worker. Returned spans are borrowed until
    // reset; devices must release all retained guest state in reset().
    virtual void setGuestMapper(GuestMapper) {}
    /* The shared-memory ranges published to this guest, for a device whose
     * guest names buffers by region and offset instead of by guest-physical
     * address. Shared with the backend that owns the region. */
    virtual void setSharedMemoryRegions(
        std::shared_ptr<const SharedMemoryRegions>)
    {
    }

    [[nodiscard]] virtual std::optional<VhostUserSharedMemoryRegion>
        sharedMemoryRegion() const noexcept
    {
        return std::nullopt;
    }
    [[nodiscard]] virtual bool takeSharedMemoryAction(
        VhostUserSharedMemoryAction&)
    {
        return false;
    }
    virtual void completeSharedMemoryAction(
        std::uint64_t,
        bool) noexcept
    {
    }

    // A device with asynchronous device-to-driver data can expose one
    // readiness descriptor. The transport drains it on its worker and then
    // retries queues which may previously have had no device data available.
    // An in-process transport blocks while it is idle, so a device must make
    // this descriptor readable whenever it has work that no message from the
    // guest starts: data for a buffer the guest queued, a completion for
    // takeQueueCompletion(), a config change for configChangePending(), or a
    // timer. A device with no such work returns -1.
    [[nodiscard]] virtual int eventDescriptor() const noexcept { return -1; }
    virtual void drainEventSource() {}
    /* Called before each request the device is about to run. A device whose
     * answers wait on work that finishes by itself can look at that work
     * here and offer what finished through takeQueueCompletion(); the
     * transport publishes it before the request runs, so a request that takes
     * long does not hold back the answers that were ready before it began.
     * Returns whether a completion is waiting. */
    [[nodiscard]] virtual bool retireDueWork() { return false; }
    /* Whether a notification that the guest's interrupt descriptor cannot
     * take yet is kept pending for its queue and written when the
     * descriptor takes it, instead of waited for. The used entries are
     * published at once either way; a queue has one notification pending
     * however many entries were published since. A device whose worker also
     * serves the renderer's timers sets it, so that a guest which does not
     * read its interrupts delays only its own. Every other device waits for
     * the descriptor. A notification in-band always waits for the
     * front-end. */
    [[nodiscard]] virtual bool keepsBlockedNotificationsPending() const noexcept
    {
        return false;
    }
    [[nodiscard]] virtual bool takeQueueCompletion(
        VhostUserQueueCompletion&)
    {
        return false;
    }
    /* A device event may also require a transport-level Virtio config
     * interrupt rather than a virtqueue retry or completion. */
    [[nodiscard]] virtual bool configChangePending() const noexcept
    {
        return false;
    }
    /* Whether the change is announced now. A claim that fails while the change
     * stays pending, or that announces part of it and leaves the rest pending
     * after clearConfigChange(), is made again every 100 ms, for a device
     * whose wait ends without an event on its descriptor. */
    [[nodiscard]] virtual bool claimConfigChange() noexcept
    {
        return configChangePending();
    }
    virtual void releaseConfigChange() noexcept {}
    virtual void clearConfigChange() noexcept {}
    virtual void setStopRequest(const std::atomic_bool*) noexcept {}
    /* Printed after the transport's own readiness line when the device has
     * more to announce, such as where its display can be reached. */
    [[nodiscard]] virtual std::string readinessDescription() const
    {
        return {};
    }
};

} // namespace uml::virtio
