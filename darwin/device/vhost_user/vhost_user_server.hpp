// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "in_process_vhost_user_service.hpp"
#include "request_gate.hpp"
#include "unique_descriptor.hpp"
#include "vhost_user_device.hpp"
#include "vhost_user_message.hpp"
#include "vhost_user_protocol.hpp"
#include "../../memory/shared_backing.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace uml::gpu {

/* The time the server waits for the front-end to acknowledge a backend
 * request once a reply the front-end itself waits for depends on that: a
 * query, or a request that asks for an acknowledgement, which the server
 * answers only after the backend request is, or the end of the connection,
 * when nothing else will. A front-end blocked on such a reply drains the
 * backend channel meanwhile and answers within microseconds, so this is far
 * beyond what an answer takes, and it is below one 15 second window of the
 * GPU's fence timer (DeferredFences::maximumFenceWait), which the thread that
 * waits here cannot run meanwhile.
 *
 * The wait's own polls spend it, each charged at most the interval it asked
 * for plus a small slack (WaitBudget), not the clock: an interval in which the
 * whole process could not run costs one poll. An awake front-end that stays
 * silent therefore gets this much charged poll time; real time is longer by
 * the work between polls and by an overrun beyond a poll's cap. Only the
 * frames received during such a wait are timed, from their first byte, and an
 * armed wait's budget covers them too; ordinary
 * request reception is not. A wait that nothing waits behind, such as an
 * acknowledgement a suspended guest has not yet sent, has no budget. */
inline constexpr std::chrono::seconds backendAcknowledgementBound {10};

class VhostUserServer {
public:
    explicit VhostUserServer(
        std::unique_ptr<uml::virtio::VhostUserDevice> device);
    ~VhostUserServer();

    VhostUserServer(const VhostUserServer&) = delete;
    VhostUserServer& operator=(const VhostUserServer&) = delete;

    void runConnected(
        int connection,
        const std::atomic_bool& stopRequested,
        const std::function<void()>& ready = {});

    /* Shares one shared-memory index with the other backends of the same
     * guest. The backend that owns a region publishes its ranges here; a
     * device whose guest names buffers inside a region resolves them here.
     * Call before runConnected(). */
    void setSharedMemoryRegions(
        std::shared_ptr<uml::virtio::SharedMemoryRegions> regions);

    /* Lets another thread hold back this server's requests: while the gate
     * is closed none is handed to the device, and each stays in its ring
     * until the gate opens, unless the gate discards them, in which case the
     * server completes each with the device's answer for a request that did
     * not run. Call before runConnected(). */
    void setRequestGate(std::shared_ptr<RequestGate> gate);

    /* Declares that whoever sets the stop flag that runConnected() is given
     * also shuts down the connection's socket, which wakes a poll of the main
     * socket. An idle loop then blocks until a message, a kick, an event of
     * the device (a device signals eventDescriptor() for work that no message
     * starts; see vhost_user_device.hpp), the request gate or the stop.
     * Otherwise it also wakes every UML_GPU_STOP_POLL_TIMEOUT_MILLISECONDS to
     * look at the flag. Call before runConnected(). */
    void setStopShutsDownConnection() noexcept;

private:
    struct Mapping {
        std::uint64_t guestAddress {};
        std::uint64_t userAddress {};
        std::uint64_t size {};
        std::uint64_t mmapOffset {};
        UniqueDescriptor descriptor;
        uml::memory::SharedBackingView backing;
    };

    struct Queue {
        std::uint32_t size {};
        std::uint16_t lastAvailable {};
        std::uint64_t descriptorAddress {};
        std::uint64_t availableAddress {};
        std::uint64_t usedAddress {};
        UniqueDescriptor kickDescriptor;
        UniqueDescriptor callDescriptor;
        bool enabled {};
        /* The guest disabled the ring after it was enabled; the next enable
         * is its resume. */
        bool suspended {};
        bool started {};
        bool polling {};
        bool callPolling {};
        /* A notification the call descriptor has not taken yet, for a device
         * that keeps them pending: one however many entries were published,
         * with the bytes of its count already written when the descriptor
         * took part of it. */
        bool notificationPending {};
        std::uint8_t notificationWritten {};
    };

    struct DescriptorSegment {
        std::uint64_t address {};
        std::uint32_t length {};
        bool writable {};
    };

    struct PendingRequest {
        std::uint64_t requestId {};
        std::uint32_t queueIndex {};
        std::uint16_t head {};
        std::size_t responseCapacity {};
        std::vector<DescriptorSegment> segments;
    };

    /* A completion of a deferred request whose ring was disabled when the
     * device finished it, kept until the ring is enabled again. */
    struct HeldCompletion {
        std::uint64_t requestId {};
        std::vector<std::uint8_t> response;
    };

    /* A request the gate held and the device did not answer, for a device that
     * parks them (VhostUserDevice::parksRequestsWhileHeld). Its ring entry is
     * taken, so that the requests behind it can be answered, and `pendingRequests_`
     * has its chain under `requestId`. It is run when the gate opens, or
     * completed as discarded when the guest ends. */
    struct ParkedRequest {
        std::uint64_t requestId {};
        std::uint32_t queueIndex {};
        std::vector<std::uint8_t> request;
        /* How many pieces of held work the device had taken when it came. */
        std::uint64_t keptBefore {};
        /* The device said the requests that must not overtake it wait for it. */
        bool blocksLater {};
        /* What it counts against the parked bytes: its request, the chain
         * it keeps and a fixed cost for its entries. */
        std::size_t cost {};
        /* What the device said it may change of what later requests keep
         * (VhostUserDevice::HeldAnswer). */
        bool readback {};
        std::uint32_t resource {};
    };

    /* A request the device parked with the gate open (VhostUserDevice::
     * parkVerdict): its chain is pending, as a deferred request's is, and it
     * runs, in the order it came among the requests of each of its keys, when
     * the device lets it. */
    struct KeyedRequest {
        std::uint64_t requestId {};
        std::uint32_t queueIndex {};
        std::vector<std::uint8_t> request;
        std::vector<std::uint64_t> keys;
        std::vector<std::uint64_t> owners;
        /* What it counts against the parked bytes. */
        std::size_t cost {};
    };

    /* The device's wait figures (VhostUserDevice::waitFigures) follow queue
     * 0: its ring indices are published for the runtime's watch when the
     * queue is first run, and withdrawn before the ring memory or its
     * addresses change. */
    void withdrawRing() noexcept;
    void publishKickSource() noexcept;
    void resetConnection() noexcept;
    void resetDeviceState() noexcept;
    /* Drops every shared-memory range this backend published from the host
     * index, when its device owns a region. */
    void revokeOwnedSharedMemory() noexcept;
    /* Says on stderr that a ring disable is resetting the device under
     * deferred requests. */
    void reportDisableReset(std::uint32_t ring) noexcept;
    /* Whether the device holds deferred requests across a ring disable that
     * has happened: it opts in, a request is pending and a configured ring is
     * disabled. */
    [[nodiscard]] bool requestsAreHeld() const noexcept;
    /* Resets the device first when requestsAreHeld(): the caller is about to
     * change what the held requests refer to, or the guest is tearing down. */
    void retireHeldRequests() noexcept;
    void changeDeferredOwed(std::size_t count) noexcept;
    /* Stops reading every ring that is disabled: the driver that disabled it
     * has ended and frees its memory. Only a SET_VRING_KICK or an in-band
     * VRING_KICK starts it again. */
    void retireDisabledRings() noexcept;
    [[nodiscard]] bool everyConfiguredRingIsEnabled() const noexcept;
    /* Writes the held completions of queue `index` to its used ring, in the
     * order the device finished them, and notifies the guest once. */
    void publishHeldCompletions(std::uint32_t index);
    /* The queues have been enabled again: whatever the device finished or
     * raised while one could not run is published and run. */
    void resumeQueues();
    void resetQueues() noexcept;
    void clearMappings() noexcept;
    void handleMessage(int socket, VhostUserMessage& message);
    void sendReply(
        int socket,
        const protocol::VhostHeader& request,
        std::span<const std::uint8_t> payload);
    void sendIntegerReply(
        int socket,
        const protocol::VhostHeader& request,
        std::uint64_t value);
    void sendAcknowledgement(
        int socket,
        const protocol::VhostHeader& request,
        std::uint64_t status);
    void configureMemory(VhostUserMessage& message);
    void configureKick(VhostUserMessage& message);
    void drainKick(std::uint32_t index);
    void processQueue(std::uint32_t index);
    /* Runs what the device answered while the gate was held and has yet to do,
     * one call in each entry of the gate; drops it when the gate discards.
     * Returns whether none is left, which it is not when the gate closes
     * again meanwhile. */
    [[nodiscard]] bool runDeviceHeldWork();
    /* The device has held work, or requests are parked. */
    [[nodiscard]] bool holdsWork() const noexcept;
    /* Runs the oldest parked request, as a request taken from its ring runs.
     * False when it cannot run now: its ring is disabled, or the device asks
     * to be offered it again once what it waits for is done. */
    [[nodiscard]] bool runParkedFront(
        std::array<bool, protocol::vhostVringIndexMask + 1U>& completedQueues);
    void forgetParkedFront() noexcept;
    /* Runs the requests the device parked with the gate open that it now lets
     * run, each in an entry of the gate and in the order they came; those
     * that cannot wait, with the requests of their keys behind them. A gate
     * that discards completes them as discarded. */
    void runKeyedRequests();
    /* Whether a request taken from queue `index` may park: the bytes and ring
     * space the parked requests may use are not spent. */
    [[nodiscard]] bool mayKeep(std::uint32_t index, std::size_t cost) const noexcept;
    /* Takes the requests of `index`, or of every queue with no `index`, off
     * the list without answering them. */
    void forgetKeyed(std::optional<std::uint32_t> index = std::nullopt) noexcept;
    void forgetKeyedEntry(std::deque<KeyedRequest>::iterator entry) noexcept;
    /* Takes a request off the account of what the parked ones may change. */
    void forgetParkedEffect(const ParkedRequest& request) noexcept;
    /* Tells the gate whose request the device left waiting, or that a
     * requester is gone, for a request offered to the device while the gate
     * is held (`RequestGate::waiters`). */
    void trackWaiter(
        std::uint32_t index,
        std::span<const std::uint8_t> request,
        bool answered) noexcept;
    /* Tells a device that asked for it that the gate has closed, once for
     * each closing, and publishes what that completes. */
    void noticeHold();
    /* Completes every parked request as the gate discards it, without running
     * it, on the queues that are enabled; those of a disabled ring stay for its
     * enabling. */
    void discardParked();
    /* Takes `parked` as the list and counts what it holds. */
    void adoptParked(std::deque<ParkedRequest> parked) noexcept;
    /* Ends what `index` parked, for a ring that is stopped while the gate is
     * held. */
    void retireParkedRequests(std::uint32_t index);
    /* Runs queue `index` after its kick was answered, with the guest's kicks
     * suppressed meanwhile, until no buffer is waiting that the guest added
     * while kicks were off. */
    void runAnsweredKick(std::uint32_t index);
    void suppressKicks(std::uint32_t index, bool suppress) noexcept;
    /* How many buffers the guest has made available on queue `index` that the
     * server has not yet taken, or zero if the queue is not running. */
    [[nodiscard]] std::size_t waitingBuffers(std::uint32_t index);
    /* The debug log of the requests a closed gate holds
     * (`UML_GPU_HELD_REQUEST_LOG`): the device's description of the requests
     * waiting on queue `index` from the `from`th on, in the order they run,
     * as one line with runs of the same description counted. Reads the rings
     * and takes no request. `logParkedRequests` says what arrived since it
     * last did, as the gate holds it; `logWaitingRequests` says all that
     * waits, as the gate opens. */
    void logParkedRequests(std::uint32_t index);
    void logParkedBatch(
        std::uint32_t index, const std::vector<std::string>& texts);
    void logWaitingRequests();
    [[nodiscard]] std::string describeWaiting(
        std::uint32_t index, std::size_t from, std::size_t& count);
    void dispatchSharedMemoryActions();
    void drainQueueCompletions();
    /* Whether a queue that is running is notified in-band, whose handshake
     * waits for the front-end. */
    [[nodiscard]] bool notifiesInBand() const noexcept;
    /* Writes the notification queue `index` has pending, as much as its call
     * descriptor takes now; what it does not take stays pending. */
    void flushNotification(std::uint32_t index);
    /* Drops the notification queue `index` has pending, and the part of it
     * already written, when the queue stops or its descriptor is replaced. */
    void dropNotification(std::uint32_t index) noexcept;
    void signalPendingConfigChange();
    /* How long the main poll of serveConnection() may wait: until a stop
     * when nothing can need the loop but an event, and otherwise for the
     * time a stop check or a retry takes. */
    [[nodiscard]] int mainPollTimeout(bool activePolling) const noexcept;
    void completeRequest(
        const PendingRequest& request,
        std::span<const std::uint8_t> response);
    void notifyQueue(std::uint32_t index);
    void signalQueue(std::uint32_t index);
    /* Waits for the front-end's acknowledgement of the backend request
     * `request` while still answering every front-end request whose reply
     * it awaits without reading the backend channel; other requests are
     * deferred, as is a GET_FEATURES that retires held requests or follows
     * a message already deferred. Throws unless the reply acknowledges
     * `request` with a zero status. It also throws when the front-end closes
     * the main socket, even while the acknowledgement is being received and
     * before anything it would have released is done, and, once a reply the
     * front-end waits for depends on the wait (frontendWaitsForReply()), when
     * the budget (backendAcknowledgementBound) is spent without the
     * acknowledgement. A throw other than a stop closes the backend channel:
     * the request is unanswered, so no later reply on the channel can be paired
     * with it or may complete anything. */
    void awaitBackendAcknowledgement(
        const protocol::VhostHeader& request,
        const char* channel);
    void waitForBackendAcknowledgement(
        const protocol::VhostHeader& request,
        const char* channel);
    /* Whether the front-end is blocked on a reply the server has yet to send,
     * or has no connection left for the server to wait on: a message being
     * handled or deferred that asks for a reply, a teardown. */
    [[nodiscard]] bool frontendWaitsForReply() const noexcept;
    void handleDeferredFrontendMessages(int socket);
    void serveConnection(
        int connection,
        const std::atomic_bool& stopRequested);

    [[nodiscard]] std::uint8_t* translate(
        std::uint64_t address,
        std::size_t length,
        bool userAddress);
    [[nodiscard]] bool readGuest(
        std::uint64_t address,
        std::span<std::uint8_t> destination);
    [[nodiscard]] std::vector<DescriptorSegment> descriptorChain(
        const Queue& queue,
        std::uint16_t head);
    /* The device-readable bytes of a chain, `requestSize` of them. */
    [[nodiscard]] std::vector<std::uint8_t> readRequest(
        std::span<const DescriptorSegment> segments,
        std::size_t requestSize);
    [[nodiscard]] std::uint64_t allocateRequestId();

    std::unique_ptr<uml::virtio::VhostUserDevice> device_;
    uml::platform::GraphicsWaitFigures* figures_ {};
    bool ringPublished_ {};
    UniqueDescriptor slaveRequestDescriptor_;
    std::shared_ptr<uml::virtio::SharedMemoryRegions> sharedMemoryRegions_;
    std::shared_ptr<RequestGate> requestGate_;
    std::vector<Mapping> mappings_;
    std::vector<Queue> queues_;
    /* How many waiting requests of each queue the debug log has told of. */
    std::vector<std::size_t> heldLogged_;
    std::unordered_map<std::uint64_t, PendingRequest> pendingRequests_;
    /* The requests parked while the gate is held, in arrival order, the bytes
     * of their requests and how many of them block later ones. */
    std::deque<ParkedRequest> parked_;
    /* The closings of the gate the device has been told of. */
    std::uint64_t holdsNoticed_ {};
    std::size_t parkedBytes_ {};
    /* The requests parked with the gate open, in arrival order, how many wait
     * for each key and from each ring, and their bytes. */
    std::deque<KeyedRequest> keyed_;
    uml::virtio::VhostUserDevice::ParkedKeys keyedKeys_;
    /* The keys of the requests that stayed in the pass of runKeyedRequests()
     * under way; kept so that a pass allocates nothing once it has grown. */
    std::unordered_set<std::uint64_t> keyedWaiting_;
    std::array<std::size_t, protocol::vhostVringIndexMask + 1U> keyedCounts_ {};
    std::size_t keyedBytes_ {};
    std::size_t parkedBlocking_ {};
    /* The requests parked from each ring, which its size bounds. */
    std::array<std::size_t, protocol::vhostVringIndexMask + 1U> parkedCounts_ {};
    /* What the requests parked now say they may change: how many are
     * readbacks, and how many name each resource. */
    std::size_t parkedReadbacks_ {};
    std::unordered_map<std::uint32_t, std::uint32_t> parkedResources_;
    /* How many requests the device deferred and has not completed: the ones
     * of `pendingRequests_` that the device still owes an answer. The request
     * gate is told each time it changes (`setOwed`). */
    std::size_t deferredOwed_ {};
    std::deque<HeldCompletion> heldCompletions_;
    std::uint64_t nextRequestId_ {1};
    std::uint64_t negotiatedFeatures_ {};
    std::uint64_t negotiatedProtocolFeatures_ {};
    bool featuresConfigured_ {};
    /* How many ring disables reset the device under deferred requests. */
    unsigned disableResets_ {};
    bool stopShutsDownConnection_ {};
    /* The device has a config change pending that it would not claim at the
     * last attempt, or that the last claim left partly pending (the GPU's
     * display is mid-resize), and signals no edge when it will. The loop asks
     * again until it does. */
    bool configChangeWithheld_ {};
    const std::atomic_bool* connectionStopRequested_ {};
    /* The connection's main socket, while one is being served. */
    int frontendDescriptor_ {-1};
    /* Front-end requests read during a backend wait, in arrival order. */
    std::deque<VhostUserMessage> deferredFrontendMessages_;

    /* A front-end request being handled, and whether its reply is still owed,
     * innermost last: a wait inside the handling of it blocks the front-end. */
    struct HandledMessage {
        bool replyOwed {};
        HandledMessage* outer {};
    };
    HandledMessage* handling_ {};
};

} // namespace uml::gpu
