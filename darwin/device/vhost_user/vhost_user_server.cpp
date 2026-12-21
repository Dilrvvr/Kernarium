// SPDX-License-Identifier: GPL-2.0-or-later

#include "vhost_user_server.hpp"
#include "platform/graphics_wait_figures.hpp"

#include "memory/shared_backing.hpp"
#include "platform/apple/autorelease_scope.hpp"
#include "platform/descriptor.hpp"
#include "platform/guest_timer_mask.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <exception>
#include <fcntl.h>
#include <limits>
#include <mutex>
#include <optional>
#include <poll.h>
#include <pthread.h>
#include <stdexcept>
#include <string>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <type_traits>
#include <utility>
#include <unistd.h>

#ifndef UML_GPU_STARTUP_TESTING
#define UML_GPU_STARTUP_TESTING 0
#endif

#if UML_GPU_STARTUP_TESTING
#include "in_process_service_testing.hpp"
#endif

#ifndef UML_VHOST_USER_WAIT_TESTING
#define UML_VHOST_USER_WAIT_TESTING 0
#endif

#if UML_VHOST_USER_WAIT_TESTING
#include "vhost_user_server_testing.hpp"
#endif

namespace uml::gpu {
namespace {

using WaitClock = std::chrono::steady_clock;
constexpr auto startupReportPeriod = std::chrono::seconds{30};

void reportStartupWait(
    const std::string& label, const std::string& threadName, std::chrono::seconds waited) noexcept {
    std::array<char, 256> line{};
    const int count =
        std::snprintf(line.data(), line.size(), "%s (%s) service still starting after %lld s\n",
            label.c_str(), threadName.c_str(), static_cast<long long>(waited.count()));
    if (count <= 0 || static_cast<std::size_t>(count) >= line.size())
        return;
    // Best effort: skip a sink that cannot take the line now, otherwise use ordinary stderr.
    pollfd writable{STDERR_FILENO, POLLOUT, 0};
    if (::poll(&writable, 1, 0) == 1 && writable.revents == POLLOUT)
        (void)::write(STDERR_FILENO, line.data(), static_cast<std::size_t>(count));
}

#if UML_VHOST_USER_WAIT_TESTING
std::atomic<WaitClock::time_point (*)() noexcept> testingWaitClock{nullptr};
std::atomic<std::int64_t> testingWaitBoundMilliseconds{0};
std::atomic<int> testingWaitIntervalMilliseconds{0};
std::atomic<std::int64_t> testingStartupReportMilliseconds{0};
#endif

[[nodiscard]] WaitClock::duration startupReportInterval() noexcept {
#if UML_VHOST_USER_WAIT_TESTING
    if (const auto milliseconds = testingStartupReportMilliseconds.load(); milliseconds > 0) {
        return std::chrono::milliseconds{milliseconds};
    }
#endif
    return startupReportPeriod;
}

/* Whether the server says, when a closed gate opens, what its requests were
 * (`logWaitingRequests`). A debug aid for the study of what a held guest
 * queued: off unless the variable is set. */
[[nodiscard]] bool heldRequestLogEnabled() noexcept {
    static const bool enabled = std::getenv("UML_GPU_HELD_REQUEST_LOG") != nullptr;
    return enabled;
}

/* What a held gate keeps out of its rings for a device that parks requests is
 * bounded twice. A ring parks no more requests than it has descriptors (a
 * driver that follows the protocol cannot have more in flight, and one that
 * republishes a chain gets no more than that held for it), and the host memory
 * the parked requests keep is counted in bytes: each one's request, the
 * descriptor segments of its chain, its keys and owners and a fixed cost for
 * its entries. A request that would pass either stays in its ring, with the
 * ones behind it, as it does for a device that does not park. */
constexpr std::size_t maximumParkedRequestBytes = std::size_t{4} << 20U;
constexpr std::size_t parkedEntryCost = 512;

/* The clock the polls of a backend wait are timed by. It measures one poll at a
 * time and is never compared with an earlier reading, so it needs no property
 * but running while the process does. */
[[nodiscard]] WaitClock::time_point waitNow() noexcept {
#if UML_VHOST_USER_WAIT_TESTING
    if (const auto clock = testingWaitClock.load(std::memory_order_acquire))
        return clock();
#endif
    return WaitClock::now();
}

constexpr std::uint32_t maximumGuestMemoryRegions =
    static_cast<std::uint32_t>(maximumVhostUserDescriptors);
#ifndef UML_GPU_STOP_POLL_TIMEOUT_MILLISECONDS
#define UML_GPU_STOP_POLL_TIMEOUT_MILLISECONDS 100
#endif
constexpr int socketPollTimeoutMilliseconds = UML_GPU_STOP_POLL_TIMEOUT_MILLISECONDS;
static_assert(socketPollTimeoutMilliseconds > 0);

[[nodiscard]] WaitClock::duration waitBound() noexcept {
#if UML_VHOST_USER_WAIT_TESTING
    if (const auto bound = testingWaitBoundMilliseconds.load(std::memory_order_acquire);
        bound > 0) {
        return std::chrono::milliseconds{bound};
    }
#endif
    return backendAcknowledgementBound;
}

/* How long one poll of a backend wait asks for. */
[[nodiscard]] int waitInterval() noexcept {
#if UML_VHOST_USER_WAIT_TESTING
    if (const auto interval = testingWaitIntervalMilliseconds.load(std::memory_order_acquire);
        interval > 0) {
        return interval;
    }
#endif
    return socketPollTimeoutMilliseconds;
}
/* The start of the line written when a ring disable resets a device that
 * holds deferred requests, followed by ` device=<name> ring=<index>
 * deferred=<count>`. The Android runners match it. */
constexpr const char* ringDisableResetPrefix = "Vhost-user: device reset at ring disable:";
/* How many such resets are each reported before only the doublings are. */
constexpr unsigned reportedDisableResets = 256;
constexpr std::uint64_t transportFeatures =
    protocol::vhostFeatureProtocol | protocol::virtioFeatureVersion1;
constexpr std::uint64_t baseOfferedProtocolFeatures = protocol::protocolFeatureMultipleQueues |
    protocol::protocolFeatureReplyAck | protocol::protocolFeatureSlaveRequest |
    protocol::protocolFeatureConfig | protocol::protocolFeatureInbandNotifications;

class ConnectionStopped final {};

/* The front-end has closed a socket of the connection, which it does only
 * when it lets the device go. This ends the connection as end of file on the
 * main socket does, without reporting a failure. */
class ConnectionClosed final {};

/* What a write goes to. A socket of the connection whose peer has closed it
 * fails a write in the ways writeFailureMeansPeerClosed() lists, and each
 * means the front-end closed the connection. */
enum class WriteTarget : bool {
    descriptor,
    socket,
};

[[noreturn]] void throwWriteFailure(WriteTarget target, const char* operation, int error) {
    if (target == WriteTarget::socket && writeFailureMeansPeerClosed(error))
        throw ConnectionClosed{};
    throw std::runtime_error(std::string(operation) + ": " + std::strerror(error));
}

/* A front-end request whose reply the front-end reads from the main socket
 * without draining the backend channel, so it can be answered while a backend
 * request is outstanding. Most only read state. GET_FEATURES, which ends a
 * driver, also retires the disabled rings, a flag flip with no I/O; when it
 * would reset held requests as well it is not answered inside the wait
 * (awaitBackendAcknowledgement). */
[[nodiscard]] bool answeredDuringBackendWait(std::uint32_t request) noexcept {
    switch (static_cast<protocol::VhostRequest>(request)) {
    case protocol::VhostRequest::getFeatures:
    case protocol::VhostRequest::getProtocolFeatures:
    case protocol::VhostRequest::getQueueNum:
    case protocol::VhostRequest::getSharedMemoryConfig:
    case protocol::VhostRequest::getConfig:
        return true;
    default:
        return false;
    }
}

/* Whether the front-end blocks until the server sends a reply to `request`:
 * a query always has one, and any other request that asks for one. A kick and
 * the other requests that ask for none leave the front-end running. */
[[nodiscard]] bool frontendAwaitsReply(const protocol::VhostHeader& request) noexcept {
    if ((request.flags & protocol::vhostUserNeedReply) != 0)
        return true;
    switch (static_cast<protocol::VhostRequest>(request.request)) {
    case protocol::VhostRequest::getFeatures:
    case protocol::VhostRequest::getProtocolFeatures:
    case protocol::VhostRequest::getQueueNum:
    case protocol::VhostRequest::getSharedMemoryConfig:
    case protocol::VhostRequest::getVringBase:
    case protocol::VhostRequest::getConfig:
        return true;
    default:
        return false;
    }
}

void setCloseOnExec(int descriptor) {
    uml::platform::configureDescriptorOrThrow(
        descriptor, {.closeOnExec = true}, "close-on-exec descriptor");
}

void setNonblocking(int descriptor) {
    uml::platform::configureDescriptorOrThrow(
        descriptor, {.nonblocking = true}, "nonblocking vhost-user descriptor");
}

void configureOutputDescriptor(int descriptor) {
    setNonblocking(descriptor);
    uml::platform::configureDescriptorOrThrow(
        descriptor, {.noSigpipe = true}, "no-signal vhost-user descriptor");
}

void flushReadinessOutput() {
    if (std::fflush(stdout) == 0)
        return;
    const int flushError = errno;
    throw std::runtime_error(
        "GPU readiness output flush failed: " + std::string(std::strerror(flushError)));
}

/* Waits until `descriptor` takes output, throwing ConnectionStopped once the
 * connection is asked to stop. Returns false when the wait was interrupted or
 * timed out; the caller then waits again, which checks the stop request. */
[[nodiscard]] bool awaitWritable(int descriptor, const std::atomic_bool* stopRequested) {
    if (stopRequested != nullptr && stopRequested->load(std::memory_order_acquire)) {
        throw ConnectionStopped{};
    }
    pollfd output{
        .fd = descriptor,
        .events = POLLOUT,
        .revents = 0,
    };
    const int pollResult =
        ::poll(&output, 1, stopRequested == nullptr ? -1 : socketPollTimeoutMilliseconds);
    if (pollResult < 0) {
        if (errno == EINTR)
            return false;
        throw std::runtime_error(
            "vhost-user write poll failed: " + std::string(std::strerror(errno)));
    }
    if (pollResult == 0)
        return false;
    if ((output.revents & POLLNVAL) != 0)
        throw std::runtime_error("invalid vhost-user write descriptor");
    return true;
}

void writeExact(WriteTarget target, int descriptor, const void* source, std::size_t length,
    const std::atomic_bool* stopRequested = nullptr) {
    const auto* bytes = static_cast<const std::uint8_t*>(source);
    while (length != 0) {
        if (!awaitWritable(descriptor, stopRequested))
            continue;
        const auto count = ::write(descriptor, bytes, length);
        if (count < 0) {
            if (errno == EINTR)
                continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                continue;
            throwWriteFailure(target, "vhost-user write failed", errno);
        }
        if (count == 0)
            throw std::runtime_error("short vhost-user write");
        bytes += count;
        length -= static_cast<std::size_t>(count);
    }
}

void writeFrame(int descriptor, const protocol::VhostHeader& header,
    std::span<const std::uint8_t> payload, const std::atomic_bool* stopRequested) {
    std::array<iovec, 2> vectors{{
        {
            .iov_base = const_cast<protocol::VhostHeader*>(&header),
            .iov_len = sizeof(header),
        },
        {
            .iov_base = const_cast<std::uint8_t*>(payload.data()),
            .iov_len = payload.size(),
        },
    }};
    std::size_t current = 0;
    const std::size_t vectorCount = payload.empty() ? 1U : vectors.size();
    while (current < vectorCount) {
        if (!awaitWritable(descriptor, stopRequested))
            continue;

        const auto count =
            ::writev(descriptor, vectors.data() + current, static_cast<int>(vectorCount - current));
        if (count < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
                continue;
            throwWriteFailure(WriteTarget::socket, "vhost-user frame write failed", errno);
        }
        if (count == 0)
            throw std::runtime_error("short vhost-user frame write");

        auto consumed = static_cast<std::size_t>(count);
        while (current < vectorCount && consumed >= vectors[current].iov_len) {
            consumed -= vectors[current].iov_len;
            ++current;
        }
        if (current < vectorCount && consumed != 0) {
            vectors[current].iov_base =
                static_cast<std::uint8_t*>(vectors[current].iov_base) + consumed;
            vectors[current].iov_len -= consumed;
        }
    }
}

void writeFrameWithDescriptor(int socket, const protocol::VhostHeader& header,
    std::span<const std::uint8_t> payload, int transferredDescriptor,
    const std::atomic_bool* stopRequested) {
    if (transferredDescriptor < 0)
        throw std::runtime_error("invalid vhost-user transfer descriptor");
    std::vector<std::uint8_t> frame(sizeof(header) + payload.size());
    std::memcpy(frame.data(), &header, sizeof(header));
    std::memcpy(frame.data() + sizeof(header), payload.data(), payload.size());

    for (;;) {
        if (!awaitWritable(socket, stopRequested))
            continue;

        iovec vector{
            .iov_base = frame.data(),
            .iov_len = frame.size(),
        };
        alignas(cmsghdr) std::array<std::uint8_t, CMSG_SPACE(sizeof(int))> control{};
        msghdr message{
            .msg_name = nullptr,
            .msg_namelen = 0,
            .msg_iov = &vector,
            .msg_iovlen = 1,
            .msg_control = control.data(),
            .msg_controllen = control.size(),
            .msg_flags = 0,
        };
        auto* ancillary = CMSG_FIRSTHDR(&message);
        ancillary->cmsg_level = SOL_SOCKET;
        ancillary->cmsg_type = SCM_RIGHTS;
        ancillary->cmsg_len = CMSG_LEN(sizeof(int));
        std::memcpy(CMSG_DATA(ancillary), &transferredDescriptor, sizeof(transferredDescriptor));
        const auto count = ::sendmsg(socket, &message, MSG_DONTWAIT);
        if (count < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
                continue;
            throwWriteFailure(WriteTarget::socket, "vhost-user descriptor send failed", errno);
        }
        if (count == 0)
            throw std::runtime_error("short vhost-user descriptor send");
        const auto consumed = static_cast<std::size_t>(count);
        if (consumed < frame.size()) {
            writeExact(WriteTarget::socket, socket, frame.data() + consumed,
                frame.size() - consumed, stopRequested);
        }
        return;
    }
}

template <typename Payload>
void writeEmulatorMessage(int socket, const protocol::VhostHeader& header, const Payload& payload,
    const std::atomic_bool* stopRequested) {
    static_assert(std::is_trivially_copyable_v<Payload>);
    std::array<std::uint8_t, sizeof(header) + sizeof(payload)> message{};
    std::memcpy(message.data(), &header, sizeof(header));
    std::memcpy(message.data() + sizeof(header), &payload, sizeof(payload));
    /*
     * Keep the complete frame in one small write.  In the same-process
     * transport, writing only the header can synchronously deliver SIGIO and
     * enter the guest receiver on this thread.  That receiver cannot wait for
     * a payload the interrupted thread has not written yet.
     */
    writeExact(WriteTarget::socket, socket, message.data(), message.size(), stopRequested);
}

template <typename Value> Value loadUnaligned(const void* address) {
    Value value{};
    std::memcpy(&value, address, sizeof(value));
    return value;
}

template <typename Value> void storeUnaligned(void* address, Value value) {
    std::memcpy(address, &value, sizeof(value));
}

std::uint16_t loadSharedRingValue(const std::uint8_t* address, std::memory_order order) {
    static_assert(std::atomic_ref<std::uint16_t>::is_always_lock_free);
    auto* value = reinterpret_cast<std::uint16_t*>(const_cast<std::uint8_t*>(address));
    return std::atomic_ref<std::uint16_t>(*value).load(order);
}

void storeSharedRingValue(std::uint8_t* address, std::uint16_t value, std::memory_order order) {
    static_assert(std::atomic_ref<std::uint16_t>::is_always_lock_free);
    auto* destination = reinterpret_cast<std::uint16_t*>(address);
    std::atomic_ref<std::uint16_t>(*destination).store(value, order);
}

template <typename Value> Value payloadAs(const std::vector<std::uint8_t>& payload) {
    if (payload.size() < sizeof(Value))
        throw std::runtime_error("short vhost-user payload");
    return loadUnaligned<Value>(payload.data());
}

void requirePayloadSize(
    const VhostUserMessage& message, std::size_t expected, const char* request) {
    if (message.payload.size() != expected)
        throw std::runtime_error(std::string("invalid ") + request + " payload size");
}

void requireDescriptorCount(
    const VhostUserMessage& message, std::size_t expected, const char* request) {
    if (message.descriptors.size() != expected)
        throw std::runtime_error(std::string("invalid ") + request + " descriptor count");
}

void requireNoDescriptors(const VhostUserMessage& message, const char* request) {
    requireDescriptorCount(message, 0, request);
}

} // namespace

#if UML_VHOST_USER_WAIT_TESTING
namespace testing {

void setBackendWaitClock(WaitClock::time_point (*now)() noexcept) noexcept {
    testingWaitClock.store(now, std::memory_order_release);
}

void setBackendWaitTiming(std::chrono::milliseconds bound, int pollIntervalMilliseconds) noexcept {
    testingWaitBoundMilliseconds.store(bound.count(), std::memory_order_release);
    testingWaitIntervalMilliseconds.store(pollIntervalMilliseconds, std::memory_order_release);
}

void setStartupReportInterval(std::chrono::milliseconds interval) noexcept {
    testingStartupReportMilliseconds.store(interval.count());
}

} // namespace testing
#endif

VhostUserServer::VhostUserServer(std::unique_ptr<uml::virtio::VhostUserDevice> device)
    : device_(std::move(device)) {
    constexpr std::size_t maximumQueueCount = protocol::vhostVringIndexMask + 1U;
    if (!device_ || device_->queueCount() == 0 || device_->queueCount() > maximumQueueCount)
        throw std::invalid_argument("invalid vhost-user device queue count");
    device_->setGuestMapper([this](std::uint64_t address, std::size_t length) {
        auto* pointer = translate(address, length, false);
        return pointer ? std::span(pointer, length) : std::span<std::uint8_t>{};
    });
    queues_.resize(device_->queueCount());
    figures_ = device_->waitFigures();
}

VhostUserServer::~VhostUserServer() {
    resetConnection();
}

void VhostUserServer::setSharedMemoryRegions(
    std::shared_ptr<uml::virtio::SharedMemoryRegions> regions) {
    sharedMemoryRegions_ = std::move(regions);
    device_->setSharedMemoryRegions(sharedMemoryRegions_);
}

void VhostUserServer::setRequestGate(std::shared_ptr<RequestGate> gate) {
    requestGate_ = std::move(gate);
    if (requestGate_) {
        requestGate_->noticeHolds(device_->wantsHoldNotice());
        holdsNoticed_ = requestGate_->holds();
    }
}

void VhostUserServer::noticeHold() {
    if (!requestGate_ || !device_->wantsHoldNotice())
        return;
    const auto holds = requestGate_->holds();
    if (holds == holdsNoticed_ || !requestGate_->held())
        return;
    holdsNoticed_ = holds;
    for (const auto& request : keyed_)
        trackWaiter(request.queueIndex, request.request, false);
    const bool settled = device_->holdBegun(requestGate_->noticeDeadline());
    drainQueueCompletions();
    requestGate_->noticeDone(holds, settled);
}

void VhostUserServer::setStopShutsDownConnection() noexcept {
    stopShutsDownConnection_ = true;
}

void VhostUserServer::revokeOwnedSharedMemory() noexcept {
    if (sharedMemoryRegions_ && device_ && device_->sharedMemoryRegion())
        sharedMemoryRegions_->revokeAll();
}

void VhostUserServer::resetConnection() noexcept {
    resetDeviceState();
    slaveRequestDescriptor_.reset();
    revokeOwnedSharedMemory();
    clearMappings();
    resetQueues();
    negotiatedFeatures_ = 0;
    device_->featuresNegotiated(0);
    negotiatedProtocolFeatures_ = 0;
    featuresConfigured_ = false;
    configChangeWithheld_ = false;
}

void VhostUserServer::resetDeviceState() noexcept {
    device_->prepareReset();
    // Fail closed if an acknowledgement is missing, late or negative. Closing
    // the backend-request channel makes the front-end revoke every map, so the
    // host index drops every range this backend owns with it, not only those
    // whose unmap was already sent; local teardown must still retire each
    // renderer owner below.
    const auto failClosed = [this] {
        slaveRequestDescriptor_.reset();
        revokeOwnedSharedMemory();
    };
    try {
        dispatchSharedMemoryActions();
    } catch (const VhostUserTimeout& error) {
        std::fprintf(stderr, "%s vhost-user reset: %s\n", device_->name(), error.what());
        failClosed();
    } catch (...) {
        failClosed();
    }
    device_->reset();
    pendingRequests_.clear();
    parked_.clear();
    parkedBytes_ = 0;
    forgetKeyed();
    /* What waited went with it. */
    if (requestGate_)
        requestGate_->clearWaiters();
    parkedBlocking_ = 0;
    parkedCounts_ = {};
    parkedReadbacks_ = 0;
    parkedResources_.clear();
    heldCompletions_.clear();
    changeDeferredOwed(0);
}

/* What the request gate is told of the requests the device still owes an
 * answer: a guest that waits behind a renderer fence is not quiet. */
void VhostUserServer::changeDeferredOwed(std::size_t count) noexcept {
    deferredOwed_ = count;
    if (requestGate_)
        requestGate_->setOwed(count);
}

/* The one reset a guest's suspend can cause without a word, and it loses
 * what the guest holds: each is said in one line, which the test runners
 * match by `ringDisableResetPrefix` (see the constant). A guest that did it
 * more than `reportedDisableResets` times is told of each doubling only, so
 * a loop cannot flood the log. */
void VhostUserServer::reportDisableReset(std::uint32_t ring) noexcept {
    const auto count = ++disableResets_;
    if (count > reportedDisableResets && (count & (count - 1U)) != 0)
        return;
    std::fprintf(stderr, "%s device=%s ring=%u deferred=%zu\n", ringDisableResetPrefix,
        device_->name(), ring, pendingRequests_.size());
}

bool VhostUserServer::requestsAreHeld() const noexcept {
    if (pendingRequests_.empty() || !device_->keepsDeferredRequestsWhileDisabled())
        return false;
    return std::any_of(queues_.begin(), queues_.end(),
        [](const Queue& queue) { return queue.size != 0 && !queue.enabled; });
}

void VhostUserServer::retireHeldRequests() noexcept {
    if (requestsAreHeld())
        resetDeviceState();
}

/* A ring still disabled when the driver ends is one the guest frees: what it
 * puts in that memory afterwards is not a ring, so the ring is read no more
 * until the front-end starts it again with its kick. A ring that is enabled,
 * and a disabled one whose driver has not ended, stay read and stay refused
 * when their flags are reserved. */
void VhostUserServer::retireDisabledRings() noexcept {
    for (std::uint32_t index = 0; index < queues_.size(); ++index) {
        if (!queues_[index].enabled) {
            queues_[index].started = false;
            dropNotification(index);
            if (index == 0)
                withdrawRing();
        }
    }
}

bool VhostUserServer::everyConfiguredRingIsEnabled() const noexcept {
    return std::all_of(queues_.begin(), queues_.end(),
        [](const Queue& queue) { return queue.size == 0 || queue.enabled; });
}

void VhostUserServer::resetQueues() noexcept {
    withdrawRing();
    /* The watch lets go of a descriptor before it closes. */
    if (figures_ != nullptr)
        figures_->setKickDescriptor(-1);
    for (auto& queue : queues_)
        queue = Queue{};
    if (figures_ != nullptr)
        figures_->noteQueuesReset();
    publishKickSource();
}

/* What the graphics wait watch polls for a kick nobody has read: queue 0's
 * kick descriptor, or with in-band kicks the connection's socket, which every
 * message of the front end arrives on. */
void VhostUserServer::publishKickSource() noexcept {
    if (figures_ == nullptr)
        return;
    int descriptor = queues_[0].kickDescriptor.get();
    if (descriptor < 0 &&
        (negotiatedProtocolFeatures_ & protocol::protocolFeatureInbandNotifications) != 0)
        descriptor = frontendDescriptor_;
    figures_->setKickDescriptor(descriptor);
}

void VhostUserServer::clearMappings() noexcept {
    withdrawRing();
    mappings_.clear();
}

void VhostUserServer::withdrawRing() noexcept {
    if (!ringPublished_)
        return;
    figures_->withdrawRing();
    ringPublished_ = false;
}

void VhostUserServer::sendReply(
    int socket, const protocol::VhostHeader& request, std::span<const std::uint8_t> payload) {
    protocol::VhostHeader header{
        .request = request.request,
        .flags = protocol::vhostUserVersion | protocol::vhostUserReply,
        .size = static_cast<std::uint32_t>(payload.size()),
    };
    writeFrame(socket, header, payload, connectionStopRequested_);
    /* The reply the request being handled was owed is on the socket. */
    if (handling_ != nullptr)
        handling_->replyOwed = false;
}

void VhostUserServer::sendIntegerReply(
    int socket, const protocol::VhostHeader& request, std::uint64_t value) {
    sendReply(
        socket, request, std::span(reinterpret_cast<const std::uint8_t*>(&value), sizeof(value)));
}

void VhostUserServer::sendAcknowledgement(
    int socket, const protocol::VhostHeader& request, std::uint64_t status) {
    sendIntegerReply(socket, request, status);
}

void VhostUserServer::configureMemory(VhostUserMessage& message) {
    if (message.payload.size() < sizeof(protocol::MemoryTableHeader))
        throw std::runtime_error("short SET_MEM_TABLE payload");
    const auto table = loadUnaligned<protocol::MemoryTableHeader>(message.payload.data());
    if (table.padding != 0 || table.regionCount == 0 ||
        table.regionCount > maximumGuestMemoryRegions ||
        message.payload.size() !=
            sizeof(table) +
                static_cast<std::size_t>(table.regionCount) * sizeof(protocol::MemoryRegion) ||
        message.descriptors.size() != table.regionCount) {
        throw std::runtime_error("invalid SET_MEM_TABLE region list");
    }

    std::vector<Mapping> replacements;
    const auto releaseReplacements = [&replacements] { replacements.clear(); };
    try {
        replacements.reserve(table.regionCount);
        for (std::uint32_t index = 0; index < table.regionCount; ++index) {
            const auto region = loadUnaligned<protocol::MemoryRegion>(message.payload.data() +
                sizeof(table) + static_cast<std::size_t>(index) * sizeof(protocol::MemoryRegion));
            if (region.size == 0 || region.size > std::numeric_limits<std::size_t>::max() ||
                region.mmapOffset > static_cast<std::uint64_t>(std::numeric_limits<off_t>::max()) ||
                region.mmapOffset > std::numeric_limits<std::uint64_t>::max() - region.size ||
                region.guestAddress > std::numeric_limits<std::uint64_t>::max() - region.size ||
                region.userAddress > std::numeric_limits<std::uint64_t>::max() - region.size) {
                throw std::runtime_error("invalid guest-memory region size");
            }
            const auto overlaps = [&region](const Mapping& existing) {
                const bool guestOverlap =
                    region.guestAddress < existing.guestAddress + existing.size &&
                    existing.guestAddress < region.guestAddress + region.size;
                const bool userOverlap =
                    region.userAddress < existing.userAddress + existing.size &&
                    existing.userAddress < region.userAddress + region.size;
                return guestOverlap || userOverlap;
            };
            if (std::ranges::any_of(replacements, overlaps))
                throw std::runtime_error("overlapping guest-memory regions");
            const int descriptor = message.descriptors[index].get();
            struct stat descriptorStatus{};
            if (::fstat(descriptor, &descriptorStatus) != 0) {
                throw std::runtime_error("guest-memory descriptor inspection failed: " +
                    std::string(std::strerror(errno)));
            }
            if (S_ISREG(descriptorStatus.st_mode) &&
                (descriptorStatus.st_size < 0 ||
                    region.mmapOffset > static_cast<std::uint64_t>(descriptorStatus.st_size) ||
                    region.size >
                        static_cast<std::uint64_t>(descriptorStatus.st_size) - region.mmapOffset)) {
                throw std::runtime_error("guest-memory region exceeds its backing descriptor");
            }
            auto backing = ::uml::memory::acquire_shared_backing_view(descriptor, region.mmapOffset,
                static_cast<std::size_t>(region.size), PROT_READ | PROT_WRITE);
            if (!backing)
                throw std::runtime_error(
                    "guest-memory mmap failed: " + std::string(std::strerror(errno)));
            Mapping mapping{
                .guestAddress = region.guestAddress,
                .userAddress = region.userAddress,
                .size = region.size,
                .mmapOffset = region.mmapOffset,
                .backing = std::move(backing),
            };
            replacements.push_back(std::move(mapping));
            replacements.back().descriptor = std::move(message.descriptors[index]);
        }
    } catch (...) {
        releaseReplacements();
        throw;
    }

    // Renderer backing can retain pointers into the old mappings. Retire that
    // device state before unmapping, then commit the replacement without any
    // operation that can throw or lose a descriptor.
    resetDeviceState();
    clearMappings();
    resetQueues();
    if (featuresConfigured_ && (negotiatedFeatures_ & protocol::vhostFeatureProtocol) == 0) {
        for (auto& queue : queues_)
            queue.enabled = true;
    }
    mappings_ = std::move(replacements);
}

void VhostUserServer::configureKick(VhostUserMessage& message) {
    requirePayloadSize(message, sizeof(std::uint64_t), "SET_VRING_KICK");
    const auto encodedQueue = payloadAs<std::uint64_t>(message.payload);
    const auto index = static_cast<std::size_t>(encodedQueue & protocol::vhostVringIndexMask);
    const bool noDescriptor = (encodedQueue & protocol::vhostVringNoDescriptor) != 0;
    if (index >= queues_.size() || (encodedQueue & ~protocol::vhostVringDescriptorMask) != 0 ||
        (noDescriptor && !message.descriptors.empty()) ||
        (!noDescriptor && message.descriptors.size() != 1)) {
        throw std::runtime_error("invalid SET_VRING_KICK");
    }

    auto& queue = queues_[index];
    /* The watch lets go of a descriptor before it closes. */
    if (figures_ != nullptr && index == 0)
        figures_->setKickDescriptor(-1);
    if (noDescriptor) {
        queue.kickDescriptor.reset();
        queue.polling = true;
    } else {
        setNonblocking(message.descriptors[0].get());
        queue.kickDescriptor = std::move(message.descriptors[0]);
        queue.polling = false;
    }
    queue.started = true;
    publishKickSource();
}

void VhostUserServer::drainKick(std::uint32_t index) {
    if (index >= queues_.size())
        throw std::runtime_error("invalid vhost-user kick queue");
    auto& queue = queues_[index];
    std::array<std::uint8_t, 64> values{};
    bool consumed = false;
    for (;;) {
        const auto count = ::read(queue.kickDescriptor.get(), values.data(), values.size());
        if (count > 0) {
            consumed = true;
            continue;
        }
        if (count == 0) {
            if (consumed)
                processQueue(index);
            throw std::runtime_error("closed vhost-user kick descriptor");
        }
        if (errno == EINTR)
            continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK)
            break;
        throw std::runtime_error(
            "vhost-user kick read failed: " + std::string(std::strerror(errno)));
    }
    if (consumed) {
        if (figures_ != nullptr && index == 0)
            figures_->noteKick();
        processQueue(index);
    }
}

std::uint8_t* VhostUserServer::translate(
    std::uint64_t address, std::size_t length, bool userAddress) {
    for (auto& mapping : mappings_) {
        const auto base = userAddress ? mapping.userAddress : mapping.guestAddress;
        if (address < base)
            continue;
        const std::uint64_t offset = address - base;
        if (offset <= mapping.size && length <= mapping.size - offset) {
            auto* data = static_cast<std::uint8_t*>(mapping.backing.data());
            return data + offset;
        }
    }
    return nullptr;
}

bool VhostUserServer::readGuest(std::uint64_t address, std::span<std::uint8_t> destination) {
    auto* source = translate(address, destination.size(), false);
    if (source == nullptr)
        return false;
    std::memcpy(destination.data(), source, destination.size());
    return true;
}

std::vector<VhostUserServer::DescriptorSegment> VhostUserServer::descriptorChain(
    const Queue& queue, std::uint16_t head) {
    if (head >= queue.size)
        throw std::runtime_error("virtqueue head is outside the ring");
    auto* descriptors = translate(queue.descriptorAddress,
        static_cast<std::size_t>(queue.size) * sizeof(protocol::VirtqueueDescriptor), true);
    if (descriptors == nullptr)
        throw std::runtime_error("virtqueue descriptor table is unmapped");

    std::vector<DescriptorSegment> segments;
    std::uint16_t index = head;
    bool sawWritable = false;
    for (std::uint32_t visited = 0; visited < queue.size; ++visited) {
        const auto descriptor = loadUnaligned<protocol::VirtqueueDescriptor>(
            descriptors + static_cast<std::size_t>(index) * sizeof(protocol::VirtqueueDescriptor));
        constexpr std::uint16_t knownDescriptorFlags =
            protocol::descriptorNext | protocol::descriptorWrite | protocol::descriptorIndirect;
        if ((descriptor.flags & ~knownDescriptorFlags) != 0)
            throw std::runtime_error("virtqueue descriptor has reserved flags");
        if ((descriptor.flags & protocol::descriptorIndirect) != 0)
            throw std::runtime_error("indirect descriptors were not negotiated");
        const bool writable = (descriptor.flags & protocol::descriptorWrite) != 0;
        if (!writable && sawWritable) {
            throw std::runtime_error("device-readable descriptor follows a writable descriptor");
        }
        sawWritable = sawWritable || writable;
        if (translate(descriptor.address, descriptor.length, false) == nullptr)
            throw std::runtime_error("virtqueue buffer is outside guest memory");
        segments.push_back({
            .address = descriptor.address,
            .length = descriptor.length,
            .writable = writable,
        });
        if ((descriptor.flags & protocol::descriptorNext) == 0)
            return segments;
        index = descriptor.next;
        if (index >= queue.size)
            throw std::runtime_error("virtqueue next index is outside the ring");
    }
    throw std::runtime_error("virtqueue descriptor cycle");
}

void VhostUserServer::signalQueue(std::uint32_t index) {
    if (index >= queues_.size())
        throw std::runtime_error("invalid vhost-user completion queue");
    if (queues_[index].callDescriptor.get() >= 0) {
        if (device_->keepsBlockedNotificationsPending()) {
            queues_[index].notificationPending = true;
            flushNotification(index);
            return;
        }
        constexpr std::uint64_t completionCount = 1;
        writeExact(WriteTarget::descriptor, queues_[index].callDescriptor.get(), &completionCount,
            sizeof(completionCount), connectionStopRequested_);
        if (figures_ != nullptr && index == 0)
            figures_->noteSignal(uml::platform::GraphicsSignal::written);
        return;
    }
    if (queues_[index].callPolling) {
        return;
    }
    constexpr std::uint64_t requiredInbandFeatures = protocol::protocolFeatureInbandNotifications |
        protocol::protocolFeatureSlaveRequest | protocol::protocolFeatureReplyAck;
    if ((negotiatedProtocolFeatures_ & requiredInbandFeatures) != requiredInbandFeatures ||
        slaveRequestDescriptor_.get() < 0) {
        throw std::runtime_error("no negotiated vhost-user in-band completion channel");
    }
    protocol::VhostHeader header{
        .request = static_cast<std::uint32_t>(protocol::VhostSlaveRequest::vringCall),
        .flags = protocol::vhostUserVersion | protocol::vhostUserNeedReply,
        .size = sizeof(protocol::VringState),
    };
    protocol::VringState state{
        .index = index,
        .value = 0,
    };
    writeEmulatorMessage(slaveRequestDescriptor_.get(), header, state, connectionStopRequested_);

    awaitBackendAcknowledgement(header, "in-band completion");
}

void VhostUserServer::signalPendingConfigChange() {
    configChangeWithheld_ = false;
    if (!device_->configChangePending())
        return;
    constexpr std::uint64_t requiredFeatures = protocol::protocolFeatureReplyAck |
        protocol::protocolFeatureSlaveRequest | protocol::protocolFeatureConfig;
    /* Only a message from the front-end changes what this waits for, and
     * every message ends in another attempt at the top of the loop. */
    if ((negotiatedProtocolFeatures_ & requiredFeatures) != requiredFeatures ||
        slaveRequestDescriptor_.get() < 0) {
        return;
    }
    if (!device_->claimConfigChange()) {
        /* The device is not ready to announce it, and what it waits for may
         * end without an event on its descriptor. */
        configChangeWithheld_ = true;
        return;
    }

    const protocol::VhostHeader header{
        .request = static_cast<std::uint32_t>(protocol::VhostSlaveRequest::configChange),
        .flags = protocol::vhostUserVersion | protocol::vhostUserNeedReply,
        .size = 0,
    };
    try {
        writeFrame(slaveRequestDescriptor_.get(), header, {}, connectionStopRequested_);
    } catch (...) {
        device_->releaseConfigChange();
        throw;
    }
    /* Publication is the transition boundary. The UI can begin resizing once
     * the complete request is on the backend channel; it need not wait for a
     * potentially slow frontend acknowledgement. */
    device_->releaseConfigChange();

    awaitBackendAcknowledgement(header, "config-change");
    device_->clearConfigChange();
    /* A claim may announce one part of the change while the device holds
     * another back; that part is withheld too. */
    configChangeWithheld_ = device_->configChangePending();
}

int VhostUserServer::mainPollTimeout(bool activePolling) const noexcept {
    // A queue in polling mode has no kick to wait for.
    if (activePolling)
        return 1;
    if (stopShutsDownConnection_ && !configChangeWithheld_)
        return -1;
    return socketPollTimeoutMilliseconds;
}

bool VhostUserServer::frontendWaitsForReply() const noexcept {
    /* No main socket: the connection has ended and the server is tearing the
     * device down, which only the acknowledgements it waits for let it finish. */
    if (frontendDescriptor_ < 0)
        return true;
    for (const auto* message = handling_; message != nullptr; message = message->outer) {
        if (message->replyOwed)
            return true;
    }
    return std::any_of(deferredFrontendMessages_.begin(), deferredFrontendMessages_.end(),
        [](const VhostUserMessage& message) { return frontendAwaitsReply(message.header); });
}

void VhostUserServer::awaitBackendAcknowledgement(
    const protocol::VhostHeader& request, const char* channel) {
    try {
        waitForBackendAcknowledgement(request, channel);
    } catch (const ConnectionStopped&) {
        // Every later wait and write ends at once for the same stop.
        throw;
    } catch (...) {
        /* The request is unanswered. A reply that came later could not be told
         * from the answer to the next request, and must not release this one's
         * work, so the channel goes: the front-end then drops the device, and
         * the teardown that follows has no unmap left to wait for. */
        slaveRequestDescriptor_.reset();
        throw;
    }
}

void VhostUserServer::waitForBackendAcknowledgement(
    const protocol::VhostHeader& request, const char* channel) {
    /* The front-end reads the reply to a query such as GET_CONFIG from the
     * main socket without draining this backend channel, and on UML the CPU
     * that would drain it can be the one waiting for that reply. Blocking
     * here on the backend channel alone would leave each side waiting for
     * the other, so the queries are answered while the backend request is
     * outstanding. Any other request waits until the reply has arrived: its
     * sender drains the backend channel while it waits for an
     * acknowledgement, and handling it here could start another backend
     * request inside this one.
     *
     * A budget is spent only while a reply the front-end waits for depends on
     * this wait: that front-end drains the channel as it waits, so the
     * acknowledgement is due at once. It is spent by the polls of the wait, each
     * charged at most the interval it asked for, not by the clock: a stretch in
     * which the whole process could not run, such as an application the system
     * suspended mid-wait, costs one poll. A wait with nothing behind it, such as
     * a notification the guest has not read because its suspend came first,
     * takes as long as the guest does; the end of the main socket, the end of
     * the channel and a stop end it. An acknowledgement that has already
     * arrived is read, whatever the budget. */
    const auto bound = waitBound();
    const int interval = waitInterval();
    std::optional<WaitBudget> budget;
    const auto armIfRepliesAreOwed = [&] {
        if (!budget && frontendWaitsForReply()) {
            budget.emplace(bound,
                std::string("vhost-user ") + channel + " acknowledgement missing for " +
                    describeWaitTime(bound));
        }
    };
    const auto boundFor = [&](int watch) {
        return FrameBound{
            .allowance = bound,
            .now = &waitNow,
            .pollIntervalMilliseconds = interval,
            .wait = budget ? &*budget : nullptr,
            .watch = watch,
        };
    };
    armIfRepliesAreOwed();
    for (;;) {
        std::array<pollfd, 2> descriptors{{
            {
                .fd = slaveRequestDescriptor_.get(),
                .events = POLLIN,
                .revents = 0,
            },
            {
                .fd = frontendDescriptor_,
                .events = POLLIN,
                .revents = 0,
            },
        }};
        /* A poll that finds nothing after the budget is spent is the one
         * that fails the wait, so whatever had arrived by then was read. */
        const bool spentBefore = budget && budget->spent();
        const int asked = budget ? budget->pollTimeout(interval) : interval;
        const auto started = budget ? waitNow() : WaitClock::time_point{};
        const int ready =
            ::poll(descriptors.data(), static_cast<nfds_t>(descriptors.size()), asked);
        if (budget)
            budget->charge(waitNow() - started, asked);
        if (connectionStopRequested_ != nullptr &&
            connectionStopRequested_->load(std::memory_order_acquire)) {
            throw ConnectionStopped{};
        }
        if (ready < 0) {
            if (errno == EINTR)
                continue;
            throw std::runtime_error(std::string("vhost-user ") + channel + " poll failed");
        }
        if (ready == 0) {
            if (spentBefore)
                budget->fail();
            continue;
        }
        if ((descriptors[0].revents & POLLNVAL) != 0 || (descriptors[1].revents & POLLNVAL) != 0) {
            throw std::runtime_error(
                std::string("invalid descriptor while waiting on the vhost-user ") + channel +
                " channel");
        }
        /* The main socket is read first: once the front-end has let the device
         * go, the acknowledgement releases nothing to write to. */
        if (descriptors[1].revents != 0) {
            VhostUserMessage frontendRequest;
            const auto frontendBound = boundFor(-1);
            if (!receiveVhostUserMessage(frontendDescriptor_, frontendRequest,
                    connectionStopRequested_, &frontendBound)) {
                if (connectionStopRequested_ != nullptr &&
                    connectionStopRequested_->load(std::memory_order_acquire)) {
                    throw ConnectionStopped{};
                }
                /* The front-end closed the socket: the operation that waits
                 * here is over, and the connection ends. */
                throw ConnectionClosed{};
            }
            /* A GET_FEATURES that retires held requests resets the device: it
             * would send the unmaps of the device's shared memory while this
             * request's reply is still owed, and clear the requests under the
             * loop that waits here. The front-end drains the backend channel
             * while it waits for the reply, so the acknowledgement arrives and
             * the GET_FEATURES is answered once the wait is over. It also stays
             * behind every message already queued: those can be the ring
             * disables that make it retire the requests, sent without a reply
             * for it to follow, and its own reply tells the driver that the
             * disables and everything before them have taken effect. */
            const bool mustFollowQueued =
                static_cast<protocol::VhostRequest>(frontendRequest.header.request) ==
                    protocol::VhostRequest::getFeatures &&
                (requestsAreHeld() || !deferredFrontendMessages_.empty());
            if (answeredDuringBackendWait(frontendRequest.header.request) && !mustFollowQueued) {
                handleMessage(frontendDescriptor_, frontendRequest);
            } else {
                deferredFrontendMessages_.push_back(std::move(frontendRequest));
                armIfRepliesAreOwed();
            }
        }
        if (descriptors[0].revents != 0) {
            VhostUserMessage reply;
            /* The reception watches the main socket: an acknowledgement that
             * arrives as the front-end lets the device go releases nothing,
             * whether it comes in one piece or in several. */
            const auto backendBound = boundFor(frontendDescriptor_);
            bool received = false;
            try {
                received = receiveVhostUserMessage(
                    slaveRequestDescriptor_.get(), reply, connectionStopRequested_, &backendBound);
            } catch (const VhostUserWatchedPeerEnded&) {
                if (connectionStopRequested_ != nullptr &&
                    connectionStopRequested_->load(std::memory_order_acquire)) {
                    throw ConnectionStopped{};
                }
                throw ConnectionClosed{};
            }
            if (!received) {
                if (connectionStopRequested_ != nullptr &&
                    connectionStopRequested_->load(std::memory_order_acquire)) {
                    throw ConnectionStopped{};
                }
                /* A guest that powers off with a configuration change still
                 * unanswered closes this channel, and it may do so before it
                 * closes the main socket. */
                throw ConnectionClosed{};
            }
            if (vhostUserPeerHasEnded(frontendDescriptor_))
                throw ConnectionClosed{};
            constexpr std::uint32_t expectedReplyFlags =
                protocol::vhostUserVersion | protocol::vhostUserReply;
            if (reply.header.request != request.request ||
                reply.header.flags != expectedReplyFlags ||
                reply.payload.size() != sizeof(std::uint64_t) || !reply.descriptors.empty() ||
                payloadAs<std::uint64_t>(reply.payload) != 0) {
                throw std::runtime_error(
                    std::string("invalid vhost-user ") + channel + " acknowledgement");
            }
            return;
        }
        if (spentBefore)
            budget->fail();
    }
}

void VhostUserServer::handleDeferredFrontendMessages(int socket) {
    // Handling one can defer more; they all keep their arrival order.
    while (!deferredFrontendMessages_.empty()) {
        VhostUserMessage message = std::move(deferredFrontendMessages_.front());
        deferredFrontendMessages_.pop_front();
        handleMessage(socket, message);
    }
}

std::uint64_t VhostUserServer::allocateRequestId() {
    if (nextRequestId_ == 0)
        throw std::runtime_error("vhost-user request identifier exhausted");
    return nextRequestId_++;
}

void VhostUserServer::completeRequest(
    const PendingRequest& request, std::span<const std::uint8_t> response) {
    if (request.queueIndex >= queues_.size() || response.size() > request.responseCapacity ||
        response.size() > std::numeric_limits<std::uint32_t>::max()) {
        throw std::runtime_error("invalid deferred virtio completion");
    }
    auto& queue = queues_[request.queueIndex];
    if (queue.size == 0)
        throw std::runtime_error("completion targets an unconfigured virtqueue");

    std::size_t responseOffset = 0;
    for (const auto& segment : request.segments) {
        if (!segment.writable || responseOffset == response.size())
            continue;
        const auto count = std::min<std::size_t>(segment.length, response.size() - responseOffset);
        if (count == 0)
            continue;
        auto* destination = translate(segment.address, count, false);
        if (destination == nullptr)
            throw std::runtime_error("completion buffer is outside guest memory");
        std::memcpy(destination, response.data() + responseOffset, count);
        responseOffset += count;
    }
    if (responseOffset != response.size())
        throw std::runtime_error("incomplete virtio response write");

    auto* used = translate(queue.usedAddress,
        protocol::splitRingHeaderSize +
            static_cast<std::size_t>(queue.size) * sizeof(protocol::VirtqueueUsedElement),
        true);
    if (used == nullptr || reinterpret_cast<std::uintptr_t>(used) % alignof(std::uint16_t) != 0) {
        throw std::runtime_error("virtqueue used ring is unavailable");
    }
    const auto usedIndex =
        loadSharedRingValue(used + sizeof(std::uint16_t), std::memory_order_relaxed);
    const protocol::VirtqueueUsedElement element{
        .id = request.head,
        .length = static_cast<std::uint32_t>(responseOffset),
    };
    const auto usedOffset = protocol::splitRingHeaderSize +
        static_cast<std::size_t>(usedIndex % queue.size) * sizeof(element);
    storeUnaligned(used + usedOffset, element);
    storeSharedRingValue(used + sizeof(std::uint16_t), static_cast<std::uint16_t>(usedIndex + 1U),
        std::memory_order_release);
    if (figures_ != nullptr && request.queueIndex == 0)
        figures_->noteCompleted(static_cast<std::uint16_t>(usedIndex + 1U));
}

void VhostUserServer::notifyQueue(std::uint32_t index) {
    if (index >= queues_.size())
        throw std::runtime_error("invalid virtqueue notification index");
    const auto& queue = queues_[index];
    auto* available = translate(queue.availableAddress,
        protocol::splitRingHeaderSize +
            static_cast<std::size_t>(queue.size) * sizeof(std::uint16_t),
        true);
    if (available == nullptr ||
        reinterpret_cast<std::uintptr_t>(available) % alignof(std::uint16_t) != 0) {
        throw std::runtime_error("virtqueue available ring is unavailable");
    }
    // Notification suppression is sampled after publishing used entries.
    const auto flags = loadSharedRingValue(available, std::memory_order_acquire);
    if ((flags & ~protocol::availableSuppressInterrupt) != 0)
        throw std::runtime_error("virtqueue available ring has reserved flags");
    if ((flags & protocol::availableSuppressInterrupt) == 0) {
        signalQueue(index);
    } else if (figures_ != nullptr && index == 0) {
        figures_->noteSignal(uml::platform::GraphicsSignal::suppressed);
    }
}

void VhostUserServer::drainQueueCompletions() {
    std::array<bool, protocol::vhostVringIndexMask + 1U> completedQueues{};
    uml::virtio::VhostUserQueueCompletion completion;
    while (device_->takeQueueCompletion(completion)) {
        const auto found = pendingRequests_.find(completion.requestId);
        if (found == pendingRequests_.end()) {
            completion = {};
            continue;
        }
        const auto queueIndex = found->second.queueIndex;
        /* The device has answered, whether or not the ring can take it now. */
        if (deferredOwed_ != 0)
            changeDeferredOwed(deferredOwed_ - 1U);
        if (queueIndex < queues_.size() && !queues_[queueIndex].enabled &&
            device_->keepsDeferredRequestsWhileDisabled()) {
            /* The guest suspended its ring while the device held this
             * request. The used ring is not written while the ring is
             * disabled; the answer waits for the enable. */
            heldCompletions_.push_back({completion.requestId, std::move(completion.response)});
            completion = {};
            continue;
        }
        completeRequest(found->second, completion.response);
        pendingRequests_.erase(found);
        completedQueues[queueIndex] = true;
        completion = {};
    }
    for (std::uint32_t index = 0; index < queues_.size(); ++index) {
        if (completedQueues[index])
            notifyQueue(index);
    }
}

bool VhostUserServer::notifiesInBand() const noexcept {
    return std::any_of(queues_.begin(), queues_.end(), [](const Queue& queue) {
        return queue.started && queue.callDescriptor.get() < 0 && !queue.callPolling;
    });
}

void VhostUserServer::flushNotification(std::uint32_t index) {
    auto& queue = queues_[index];
    if (!queue.notificationPending)
        return;
    const int descriptor = queue.callDescriptor.get();
    if (descriptor < 0) {
        dropNotification(index);
        return;
    }
    constexpr std::uint64_t completionCount = 1;
    const auto* bytes = reinterpret_cast<const std::uint8_t*>(&completionCount);
    while (queue.notificationPending) {
        const auto count = ::write(descriptor, bytes + queue.notificationWritten,
            sizeof(completionCount) - queue.notificationWritten);
        if (count < 0) {
            if (errno == EINTR)
                continue;
            /* The guest has not read what it was sent. The descriptor's
             * entry in the main poll set wakes the loop when it takes more;
             * nothing else retries, so a guest that never reads costs no
             * work. */
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                if (figures_ != nullptr && index == 0)
                    figures_->noteSignal(uml::platform::GraphicsSignal::blocked);
                return;
            }
            throwWriteFailure(WriteTarget::descriptor, "vhost-user write failed", errno);
        }
        if (count == 0)
            throw std::runtime_error("short vhost-user write");
        queue.notificationWritten = static_cast<std::uint8_t>(queue.notificationWritten + count);
        if (queue.notificationWritten == sizeof(completionCount)) {
            queue.notificationWritten = 0;
            queue.notificationPending = false;
            if (figures_ != nullptr && index == 0)
                figures_->noteSignal(uml::platform::GraphicsSignal::written);
        }
    }
}

void VhostUserServer::dropNotification(std::uint32_t index) noexcept {
    queues_[index].notificationPending = false;
    queues_[index].notificationWritten = 0;
    if (figures_ != nullptr && index == 0)
        figures_->noteInterruptDropped();
}

void VhostUserServer::publishHeldCompletions(std::uint32_t index) {
    bool published = false;
    for (auto held = heldCompletions_.begin(); held != heldCompletions_.end();) {
        const auto found = pendingRequests_.find(held->requestId);
        if (found == pendingRequests_.end()) {
            held = heldCompletions_.erase(held);
            continue;
        }
        if (found->second.queueIndex != index) {
            ++held;
            continue;
        }
        completeRequest(found->second, held->response);
        pendingRequests_.erase(found);
        held = heldCompletions_.erase(held);
        published = true;
    }
    if (published)
        notifyQueue(index);
}

void VhostUserServer::resumeQueues() {
    for (std::uint32_t index = 0; index < queues_.size(); ++index) {
        if (queues_[index].enabled)
            publishHeldCompletions(index);
    }
    drainQueueCompletions();
    for (std::uint32_t index = 0; index < queues_.size(); ++index)
        processQueue(index);
}

void VhostUserServer::dispatchSharedMemoryActions() {
    uml::virtio::VhostUserSharedMemoryAction action;
    while (device_->takeSharedMemoryAction(action)) {
        bool completed = false;
        try {
            constexpr std::uint64_t requiredSharedMemoryFeatures =
                protocol::protocolFeatureSharedMemoryMap | protocol::protocolFeatureSlaveRequest |
                protocol::protocolFeatureReplyAck;
            if ((negotiatedProtocolFeatures_ & requiredSharedMemoryFeatures) !=
                    requiredSharedMemoryFeatures ||
                slaveRequestDescriptor_.get() < 0) {
                throw std::runtime_error("GPU shared-memory action was not negotiated");
            }
            const auto region = device_->sharedMemoryRegion();
            if (!region || action.regionId != region->id || action.length == 0 ||
                (action.descriptorOffset | action.regionOffset | action.length) %
                        protocol::sharedMemoryMapAlignment !=
                    0 ||
                action.regionOffset > region->size ||
                action.length > region->size - action.regionOffset) {
                throw std::runtime_error("invalid GPU shared-memory action range");
            }
            const bool map = action.type == uml::virtio::VhostUserSharedMemoryAction::Type::map;
            if (map) {
                struct stat descriptorStatus{};
                if (action.descriptor.get() < 0 ||
                    ::fstat(action.descriptor.get(), &descriptorStatus) != 0 ||
                    descriptorStatus.st_size < 0 ||
                    action.descriptorOffset >
                        static_cast<std::uint64_t>(descriptorStatus.st_size) ||
                    action.length > static_cast<std::uint64_t>(descriptorStatus.st_size) -
                            action.descriptorOffset) {
                    throw std::runtime_error("invalid GPU shared-memory action descriptor");
                }
            } else if (action.descriptor.get() >= 0 || action.descriptorOffset != 0 ||
                action.writable) {
                throw std::runtime_error("invalid GPU shared-memory unmap action");
            }
            const protocol::SharedMemoryMap payload{
                .regionId = action.regionId,
                .descriptorOffset = action.descriptorOffset,
                .regionOffset = action.regionOffset,
                .length = action.length,
                .flags = action.writable ? protocol::sharedMemoryMapReadWrite
                                         : protocol::sharedMemoryMapReadOnly,
            };
            const protocol::VhostHeader header{
                .request = static_cast<std::uint32_t>(map
                        ? protocol::VhostSlaveRequest::sharedMemoryMap
                        : protocol::VhostSlaveRequest::sharedMemoryUnmap),
                .flags = protocol::vhostUserVersion | protocol::vhostUserNeedReply,
                .size = sizeof(payload),
            };
            const auto bytes = std::span{
                reinterpret_cast<const std::uint8_t*>(&payload),
                sizeof(payload),
            };
            /* A revoked range leaves the index before the guest is told
             * to unmap it, and a published one enters only once the guest
             * holds it, so no other backend can resolve a range the guest
             * does not have. */
            if (sharedMemoryRegions_ && !map) {
                sharedMemoryRegions_->revoke(action.regionId, action.regionOffset, action.length);
            }
            {
                /* The guest answers this one, so a wait on it is named in the
                 * graphics wait records. */
                std::optional<uml::platform::ScopedGraphicsCall> waiting;
                if (figures_ != nullptr) {
                    waiting.emplace(*figures_, uml::platform::GraphicsActivity::mapping);
                }
                if (map) {
                    writeFrameWithDescriptor(slaveRequestDescriptor_.get(), header, bytes,
                        action.descriptor.get(), connectionStopRequested_);
                } else {
                    writeFrame(
                        slaveRequestDescriptor_.get(), header, bytes, connectionStopRequested_);
                }

                // Do not expose the Virtio-GPU mapping transition until the
                // front-end has installed or revoked the corresponding GPA range.
                awaitBackendAcknowledgement(header, "shared-memory");
            }
            if (sharedMemoryRegions_ && map &&
                !sharedMemoryRegions_->publish(action.regionId, action.regionOffset, action.length,
                    action.descriptor.get(), action.descriptorOffset)) {
                throw std::runtime_error("shared-memory range could not be published to the host");
            }
            device_->completeSharedMemoryAction(action.actionId, true);
            completed = true;
        } catch (...) {
            if (!completed) {
                device_->completeSharedMemoryAction(action.actionId, false);
            }
            throw;
        }
        action = {};
    }
}

std::size_t VhostUserServer::waitingBuffers(std::uint32_t index) {
    if (index >= queues_.size())
        return 0;
    const auto& queue = queues_[index];
    if (!queue.started || queue.size == 0)
        return 0;
    const auto* available = translate(queue.availableAddress,
        protocol::splitRingHeaderSize +
            static_cast<std::size_t>(queue.size) * sizeof(std::uint16_t),
        true);
    if (available == nullptr ||
        reinterpret_cast<std::uintptr_t>(available) % alignof(std::uint16_t) != 0) {
        return 0;
    }
    const auto availableIndex =
        loadSharedRingValue(available + sizeof(std::uint16_t), std::memory_order_acquire);
    const auto waiting = static_cast<std::uint16_t>(availableIndex - queue.lastAvailable);
    return waiting > queue.size ? 0U : waiting;
}

std::string VhostUserServer::describeWaiting(
    std::uint32_t index, std::size_t from, std::size_t& count) {
    count = 0;
    const auto waiting = waitingBuffers(index);
    if (waiting <= from)
        return {};
    const auto& queue = queues_[index];
    const auto* available = translate(queue.availableAddress,
        protocol::splitRingHeaderSize +
            static_cast<std::size_t>(queue.size) * sizeof(std::uint16_t),
        true);
    if (available == nullptr)
        return {};
    std::string line;
    std::string run;
    std::size_t runLength = 0;
    const auto endRun = [&] {
        if (runLength == 0)
            return;
        if (!line.empty())
            line += "; ";
        line += run;
        if (runLength > 1)
            line += " x" + std::to_string(runLength);
        runLength = 0;
    };
    try {
        for (std::size_t position = from; position < waiting; ++position) {
            const auto slot =
                static_cast<std::uint16_t>((queue.lastAvailable + position) % queue.size);
            const auto head =
                loadUnaligned<std::uint16_t>(available + protocol::splitRingHeaderSize +
                    static_cast<std::size_t>(slot) * sizeof(std::uint16_t));
            const auto segments = descriptorChain(queue, head);
            std::size_t requestSize = 0;
            for (const auto& segment : segments) {
                if (!segment.writable)
                    requestSize += segment.length;
            }
            if (requestSize > maximumVhostUserMessagePayload)
                break;
            auto text = device_->describeRequest(index, readRequest(segments, requestSize));
            if (text.empty())
                text = requestSize == 0 ? "buffer" : "request";
            if (runLength != 0 && text != run)
                endRun();
            run = std::move(text);
            ++runLength;
            ++count;
        }
    } catch (const std::exception&) {
        /* A debug log gives up on a chain it cannot read. */
    }
    endRun();
    return line;
}

/* The wall-clock time of day, to the millisecond, so that the log lines of
 * the host and those of a test that runs beside it can be put in order. */
static std::string logTimeOfDay() {
    const auto now = std::chrono::system_clock::now();
    const auto time = std::chrono::system_clock::to_time_t(now);
    const auto milliseconds =
        std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count() %
        1000;
    std::tm local{};
    ::localtime_r(&time, &local);
    char text[32];
    std::snprintf(text, sizeof(text), "%02d:%02d:%02d.%03d", local.tm_hour, local.tm_min,
        local.tm_sec, static_cast<int>(milliseconds));
    return text;
}

void VhostUserServer::logParkedRequests(std::uint32_t index) {
    if (index >= queues_.size())
        return;
    if (heldLogged_.size() < queues_.size())
        heldLogged_.resize(queues_.size(), 0);
    const auto waiting = waitingBuffers(index);
    auto& logged = heldLogged_[index];
    if (waiting < logged)
        logged = 0;
    if (waiting == logged)
        return;
    std::size_t count = 0;
    const auto line = describeWaiting(index, logged, count);
    logged = waiting;
    std::fprintf(stdout, "[%s] %s request gate held: queue %u, %zu parked now, %zu new: %s\n",
        logTimeOfDay().c_str(), device_->name(), index, waiting, count, line.c_str());
    (void)std::fflush(stdout);
}

/* Says on stdout what a pass parked: the descriptions of the requests it took
 * out of the ring, runs of one description counted, and how many are parked
 * now, in the ring and out of it. */
void VhostUserServer::logParkedBatch(std::uint32_t index, const std::vector<std::string>& texts) {
    std::string line;
    std::size_t runLength = 0;
    std::string run;
    const auto endRun = [&] {
        if (runLength == 0)
            return;
        if (!line.empty())
            line += "; ";
        line += run;
        if (runLength > 1)
            line += " x" + std::to_string(runLength);
        runLength = 0;
    };
    for (const auto& text : texts) {
        if (runLength != 0 && text != run)
            endRun();
        run = text;
        ++runLength;
    }
    endRun();
    std::fprintf(stdout, "[%s] %s request gate held: queue %u, %zu parked now, %zu new: %s\n",
        logTimeOfDay().c_str(), device_->name(), index, parked_.size() + waitingBuffers(index),
        texts.size(), line.c_str());
    (void)std::fflush(stdout);
}

void VhostUserServer::logWaitingRequests() {
    heldLogged_.assign(queues_.size(), 0);
    for (std::uint32_t index = 0; index < queues_.size(); ++index) {
        /* What the device kept for a key comes first, then what the gate took
         * out of the ring, as they run in that order. */
        std::vector<std::string> parkedTexts;
        for (const auto& keyed : keyed_) {
            if (keyed.queueIndex != index)
                continue;
            auto text = device_->describeRequest(index, keyed.request);
            if (text.empty())
                text = keyed.request.empty() ? "buffer" : "request";
            parkedTexts.push_back(std::move(text));
        }
        for (const auto& parked : parked_) {
            if (parked.queueIndex != index)
                continue;
            auto text = device_->describeRequest(index, parked.request);
            if (text.empty())
                text = parked.request.empty() ? "buffer" : "request";
            parkedTexts.push_back(std::move(text));
        }
        std::size_t count = 0;
        auto line = describeWaiting(index, 0, count);
        if (!parkedTexts.empty()) {
            std::string head;
            std::size_t runLength = 0;
            std::string run;
            const auto endRun = [&] {
                if (runLength == 0)
                    return;
                if (!head.empty())
                    head += "; ";
                head += run;
                if (runLength > 1)
                    head += " x" + std::to_string(runLength);
                runLength = 0;
            };
            for (const auto& text : parkedTexts) {
                if (runLength != 0 && text != run)
                    endRun();
                run = text;
                ++runLength;
            }
            endRun();
            line = line.empty() ? head : head + "; " + line;
            count += parkedTexts.size();
        }
        if (count == 0)
            continue;
        std::fprintf(stdout, "[%s] %s request gate opened, queue %u, %zu waiting, in order: %s\n",
            logTimeOfDay().c_str(), device_->name(), index, count, line.c_str());
    }
    (void)std::fflush(stdout);
}

std::vector<std::uint8_t> VhostUserServer::readRequest(
    std::span<const DescriptorSegment> segments, std::size_t requestSize) {
    std::vector<std::uint8_t> request(requestSize);
    std::size_t requestOffset = 0;
    for (const auto& segment : segments) {
        if (segment.writable || segment.length == 0)
            continue;
        auto* source = translate(segment.address, segment.length, false);
        std::memcpy(request.data() + requestOffset, source, segment.length);
        requestOffset += segment.length;
    }
    return request;
}

bool VhostUserServer::holdsWork() const noexcept {
    return device_->hasHeldWork() || !parked_.empty();
}

void VhostUserServer::forgetParkedEffect(const ParkedRequest& request) noexcept {
    if (request.readback && parkedReadbacks_ != 0)
        --parkedReadbacks_;
    if (request.resource != 0) {
        if (const auto named = parkedResources_.find(request.resource);
            named != parkedResources_.end() && --named->second == 0)
            parkedResources_.erase(named);
    }
}

void VhostUserServer::trackWaiter(
    std::uint32_t index, std::span<const std::uint8_t> request, bool answered) noexcept {
    if (!requestGate_)
        return;
    const auto requester = device_->requesterOf(index, request);
    if (requester.id == 0)
        return;
    if (requester.ends) {
        if (answered)
            requestGate_->forgetWaiter(requester.id);
        return;
    }
    if (!answered)
        requestGate_->noteWaiter(requester.id);
}

void VhostUserServer::forgetParkedFront() noexcept {
    const auto& front = parked_.front();
    forgetParkedEffect(front);
    parkedBytes_ -= front.cost;
    if (front.queueIndex < parkedCounts_.size() && parkedCounts_[front.queueIndex] != 0)
        --parkedCounts_[front.queueIndex];
    if (front.blocksLater)
        --parkedBlocking_;
    parked_.pop_front();
}

bool VhostUserServer::runParkedFront(
    std::array<bool, protocol::vhostVringIndexMask + 1U>& completedQueues) {
    /* The device offers the answers that were ready before this request began
     * first, as it does before a request taken from a ring. */
    if (device_->retireDueWork() && !notifiesInBand())
        drainQueueCompletions();
    const auto requestId = parked_.front().requestId;
    const auto queueIndex = parked_.front().queueIndex;
    const auto found = pendingRequests_.find(requestId);
    if (found == pendingRequests_.end()) {
        /* A reset took it. */
        forgetParkedFront();
        return true;
    }
    /* A ring the guest has suspended takes nothing: the request runs once the
     * ring is enabled again, in its place. */
    if (queueIndex >= queues_.size() || !queues_[queueIndex].enabled)
        return false;
    uml::virtio::VhostUserQueueResult result;
    try {
        result = device_->processQueue(
            queueIndex, requestId, parked_.front().request, found->second.responseCapacity);
        dispatchSharedMemoryActions();
    } catch (...) {
        pendingRequests_.erase(requestId);
        forgetParkedFront();
        throw;
    }
    switch (result.action) {
    case uml::virtio::VhostUserQueueAction::retry:
        return false;
    case uml::virtio::VhostUserQueueAction::defer:
        if (!result.response.empty())
            throw std::runtime_error("deferred request returned a response");
        changeDeferredOwed(deferredOwed_ + 1U);
        forgetParkedFront();
        return true;
    case uml::virtio::VhostUserQueueAction::complete:
        if (result.response.size() > found->second.responseCapacity)
            throw std::runtime_error("short virtio response buffer");
        completeRequest(found->second, result.response);
        pendingRequests_.erase(found);
        forgetParkedFront();
        completedQueues[queueIndex] = true;
        return true;
    }
    return false;
}

bool VhostUserServer::mayKeep(std::uint32_t index, std::size_t cost) const noexcept {
    return index < queues_.size() &&
        keyedCounts_[index] + parkedCounts_[index] < queues_[index].size &&
        parkedBytes_ + keyedBytes_ + cost <= maximumParkedRequestBytes;
}

void VhostUserServer::forgetKeyedEntry(std::deque<KeyedRequest>::iterator entry) noexcept {
    keyedBytes_ -= std::min(keyedBytes_, entry->cost);
    if (entry->queueIndex < keyedCounts_.size() && keyedCounts_[entry->queueIndex] != 0)
        --keyedCounts_[entry->queueIndex];
    for (const auto key : entry->keys) {
        const auto waiting = keyedKeys_.find(key);
        if (waiting == keyedKeys_.end())
            continue;
        waiting->second.bytes -= std::min(waiting->second.bytes, entry->cost);
        for (const auto owner : entry->owners) {
            auto& owners = waiting->second.owners;
            const auto held = std::find_if(owners.begin(), owners.end(),
                [owner](const auto& use) { return use.first == owner; });
            if (held != owners.end() && --held->second == 0)
                owners.erase(held);
        }
        if (--waiting->second.requests == 0)
            keyedKeys_.erase(waiting);
    }
    keyed_.erase(entry);
}

void VhostUserServer::forgetKeyed(std::optional<std::uint32_t> index) noexcept {
    for (std::size_t position = 0; position < keyed_.size();) {
        if (index && keyed_[position].queueIndex != *index) {
            ++position;
            continue;
        }
        forgetKeyedEntry(keyed_.begin() + static_cast<std::ptrdiff_t>(position));
    }
}

void VhostUserServer::runKeyedRequests() {
    if (keyed_.empty())
        return;
    const auto state = requestGate_ ? requestGate_->state() : RequestGate::State::open;
    if (state == RequestGate::State::held)
        return;
    const auto erase = [this](std::size_t position) noexcept {
        forgetKeyedEntry(keyed_.begin() + static_cast<std::ptrdiff_t>(position));
    };
    std::array<bool, protocol::vhostVringIndexMask + 1U> completedQueues{};
    if (state == RequestGate::State::discarding) {
        /* As the requests that wait in a ring are, on the queues that are
         * enabled; those of a disabled ring stay for its enabling. */
        for (std::size_t position = 0; position < keyed_.size();) {
            const auto& entry = keyed_[position];
            const auto queueIndex = entry.queueIndex;
            const auto found = pendingRequests_.find(entry.requestId);
            if (found == pendingRequests_.end()) {
                erase(position);
                continue;
            }
            if (queueIndex >= queues_.size() || !queues_[queueIndex].enabled) {
                ++position;
                continue;
            }
            auto response = device_->discardedResponse(queueIndex, entry.request);
            if (response.size() > found->second.responseCapacity)
                response.clear();
            completeRequest(found->second, response);
            completedQueues[queueIndex] = true;
            pendingRequests_.erase(found);
            erase(position);
        }
    } else if (!holdsWork()) {
        /* What the renderer has finished is retired before any waiting
         * request is asked whether it may run: a pass that follows a kick
         * would otherwise find the fences a tick behind. */
        {
            RequestGate::Entry looking;
            if (requestGate_)
                looking = requestGate_->enter();
            if ((!requestGate_ || looking) && device_->retireDueWork() && !notifiesInBand())
                drainQueueCompletions();
        }
        /* The keys of the requests that stay: whatever of theirs is younger
         * waits too. */
        auto& waiting = keyedWaiting_;
        waiting.clear();
        for (std::size_t position = 0; position < keyed_.size();) {
            const auto& entry = keyed_[position];
            const auto found = pendingRequests_.find(entry.requestId);
            if (found == pendingRequests_.end()) {
                /* A reset took it. */
                erase(position);
                continue;
            }
            const auto stays = [&] {
                waiting.insert(entry.keys.begin(), entry.keys.end());
                ++position;
            };
            const bool behind = std::any_of(entry.keys.begin(), entry.keys.end(),
                [&waiting](std::uint64_t key) { return waiting.contains(key); });
            /* A ring the guest has suspended takes nothing: the request runs
             * once the ring is enabled again, in its place. */
            if (behind || entry.queueIndex >= queues_.size() ||
                !queues_[entry.queueIndex].enabled ||
                !std::all_of(entry.keys.begin(), entry.keys.end(),
                    [this](std::uint64_t key) {
                        return device_->parkedMayRun(key, keyedKeys_[key]);
                    })) {
                stays();
                continue;
            }
            RequestGate::Entry gateEntry;
            if (requestGate_) {
                gateEntry = requestGate_->enter();
                if (!gateEntry)
                    break;
            }
            if (device_->retireDueWork() && !notifiesInBand())
                drainQueueCompletions();
            const auto requestId = entry.requestId;
            const auto queueIndex = entry.queueIndex;
            uml::virtio::VhostUserQueueResult result;
            try {
                result = device_->processQueue(
                    queueIndex, requestId, entry.request, found->second.responseCapacity);
                dispatchSharedMemoryActions();
            } catch (...) {
                pendingRequests_.erase(requestId);
                erase(position);
                throw;
            }
            switch (result.action) {
            case uml::virtio::VhostUserQueueAction::retry:
                /* It asks to be offered again once what it waits for is
                 * done, and what is behind it waits too. */
                stays();
                continue;
            case uml::virtio::VhostUserQueueAction::defer:
                if (!result.response.empty())
                    throw std::runtime_error("deferred request returned a response");
                changeDeferredOwed(deferredOwed_ + 1U);
                break;
            case uml::virtio::VhostUserQueueAction::complete:
                if (result.response.size() > found->second.responseCapacity)
                    throw std::runtime_error("short virtio response buffer");
                completeRequest(found->second, result.response);
                pendingRequests_.erase(found);
                completedQueues[queueIndex] = true;
                break;
            }
            erase(position);
        }
    }
    for (std::uint32_t index = 0; index < queues_.size(); ++index) {
        if (completedQueues[index])
            notifyQueue(index);
    }
}

void VhostUserServer::adoptParked(std::deque<ParkedRequest> parked) noexcept {
    parked_ = std::move(parked);
    parkedBytes_ = 0;
    parkedBlocking_ = 0;
    parkedCounts_ = {};
    parkedReadbacks_ = 0;
    parkedResources_.clear();
    for (const auto& request : parked_) {
        parkedBytes_ += request.cost;
        ++parkedCounts_[request.queueIndex];
        if (request.blocksLater)
            ++parkedBlocking_;
        if (request.readback)
            ++parkedReadbacks_;
        if (request.resource != 0)
            ++parkedResources_[request.resource];
    }
}

/* The ring is stopped (GET_VRING_BASE) while the gate holds requests that a
 * device parks: the chains the ring had taken and not answered end with the
 * stop, as those a deferred request holds do at a reset, and the base the front
 * end is given counts them as taken, so that it does not offer them again.
 * What other rings parked keeps its place and its answer, and the device is not
 * reset, so that nothing reaches its renderer while the gate is held. */
void VhostUserServer::retireParkedRequests(std::uint32_t index) {
    for (auto pending = pendingRequests_.begin(); pending != pendingRequests_.end();) {
        if (pending->second.queueIndex == index)
            pending = pendingRequests_.erase(pending);
        else
            ++pending;
    }
    std::erase_if(heldCompletions_,
        [this](const HeldCompletion& held) { return !pendingRequests_.contains(held.requestId); });
    forgetKeyed(index);
    std::deque<ParkedRequest> remaining;
    for (auto& request : parked_) {
        if (request.queueIndex != index)
            remaining.push_back(std::move(request));
    }
    adoptParked(std::move(remaining));
}

void VhostUserServer::discardParked() {
    std::array<bool, protocol::vhostVringIndexMask + 1U> completedQueues{};
    std::deque<ParkedRequest> remaining;
    for (auto& parked : parked_) {
        const auto found = pendingRequests_.find(parked.requestId);
        if (found == pendingRequests_.end())
            continue;
        const auto queueIndex = found->second.queueIndex;
        if (queueIndex >= queues_.size() || !queues_[queueIndex].enabled) {
            /* A ring the guest disabled is one it no longer waits on, and its
             * requests are left alone, as those still in the ring are: the
             * request is completed if the ring is enabled again. */
            remaining.push_back(std::move(parked));
            continue;
        }
        auto response = device_->discardedResponse(queueIndex, parked.request);
        if (response.size() > found->second.responseCapacity)
            response.clear();
        completeRequest(found->second, response);
        completedQueues[queueIndex] = true;
        pendingRequests_.erase(found);
    }
    adoptParked(std::move(remaining));
    for (std::uint32_t index = 0; index < queues_.size(); ++index) {
        if (completedQueues[index])
            notifyQueue(index);
    }
}

bool VhostUserServer::runDeviceHeldWork() {
    const auto state = requestGate_ ? requestGate_->state() : RequestGate::State::discarding;
    if (state == RequestGate::State::discarding) {
        device_->dropHeldWork();
        discardParked();
        return true;
    }
    if (state == RequestGate::State::held)
        return false;
    /* What the device kept and what it parked run in the order they came: a
     * parked request runs once the device has run what it had taken before the
     * request. */
    std::array<bool, protocol::vhostVringIndexMask + 1U> completedQueues{};
    bool done = true;
    while (holdsWork()) {
        auto entry = requestGate_->enter();
        if (!entry) {
            done = false;
            break;
        }
        const bool parkedNext = !parked_.empty() &&
            (!device_->hasHeldWork() || device_->heldWorkRun() >= parked_.front().keptBefore);
        if (parkedNext) {
            if (!runParkedFront(completedQueues)) {
                done = false;
                break;
            }
        } else {
            device_->runHeldWork();
            /* What a kept command asked of the front-end's memory (the
             * unmap of a blob a parked request mapped, say) goes out now, as
             * it does for a request that runs. */
            dispatchSharedMemoryActions();
        }
    }
    for (std::uint32_t index = 0; index < queues_.size(); ++index) {
        if (completedQueues[index])
            notifyQueue(index);
    }
    return done;
}

void VhostUserServer::processQueue(std::uint32_t index) {
    if (index >= queues_.size())
        throw std::runtime_error("invalid virtqueue index");
    noticeHold();
    auto& queue = queues_[index];
    if (!queue.started || queue.size == 0)
        return;

    auto* available = translate(queue.availableAddress,
        protocol::splitRingHeaderSize +
            static_cast<std::size_t>(queue.size) * sizeof(std::uint16_t),
        true);
    auto* used = translate(queue.usedAddress,
        protocol::splitRingHeaderSize +
            static_cast<std::size_t>(queue.size) * sizeof(protocol::VirtqueueUsedElement),
        true);
    if (available == nullptr || used == nullptr)
        throw std::runtime_error("virtqueue rings are outside guest memory");
    if (reinterpret_cast<std::uintptr_t>(available) % alignof(std::uint16_t) != 0 ||
        reinterpret_cast<std::uintptr_t>(used) % alignof(std::uint16_t) != 0) {
        /* Vhost-user addresses are opaque values from the front-end. Their
         * wire alignment does not guarantee that subtracting a skewed memory
         * region base produces an aligned host pointer. Shared ring indices
         * are accessed atomically, so reject such a translation before use. */
        throw std::runtime_error("virtqueue rings translate to misaligned memory");
    }
    const bool watched = figures_ != nullptr && index == 0;
    if (watched && !ringPublished_) {
        figures_->publishRing(
            reinterpret_cast<const std::uint16_t*>(available + sizeof(std::uint16_t)),
            reinterpret_cast<const std::uint16_t*>(used + sizeof(std::uint16_t)));
        ringPublished_ = true;
    }

    const auto initialAvailableFlags = loadSharedRingValue(available, std::memory_order_relaxed);
    if ((initialAvailableFlags & ~protocol::availableSuppressInterrupt) != 0)
        throw std::runtime_error("virtqueue available ring has reserved flags");
    const auto availableIndex =
        loadSharedRingValue(available + sizeof(std::uint16_t), std::memory_order_acquire);
    const auto pending = static_cast<std::uint16_t>(availableIndex - queue.lastAvailable);
    if (pending > queue.size)
        throw std::runtime_error("virtqueue producer advanced beyond ring size");

    /* What the device answered while the gate was held and has yet to do runs
     * before any request taken now, whatever order the gate's opening and the
     * kicks come in. */
    bool heldWorkPossible = holdsWork();
    if (heldWorkPossible && (!requestGate_ || requestGate_->state() != RequestGate::State::held)) {
        heldWorkPossible = !runDeviceHeldWork();
    }
    /* What the device parked while the gate was open, and lets run now,
     * runs before any request taken now: those in the ring came later. */
    runKeyedRequests();

    bool completed = false;
    /* What this pass parked, for the debug log. */
    std::vector<std::string> parkedLog;
    while (queue.lastAvailable != availableIndex) {
        if (watched)
            figures_->noteDispatched(queue.lastAvailable);
        const auto ringOffset = protocol::splitRingHeaderSize +
            static_cast<std::size_t>(queue.lastAvailable % queue.size) * sizeof(std::uint16_t);
        const auto head = loadUnaligned<std::uint16_t>(available + ringOffset);
        auto segments = descriptorChain(queue, head);

        std::size_t requestSize = 0;
        std::size_t responseCapacity = 0;
        for (const auto& segment : segments) {
            if (segment.writable)
                responseCapacity += segment.length;
            else
                requestSize += segment.length;
        }
        if (requestSize > maximumVhostUserMessagePayload)
            throw std::runtime_error("oversized virtio request");

        /* A closed gate keeps every request where it is, in a disabled ring
         * as in an enabled one, so a guest that suspends and resumes meanwhile
         * finds each still waiting. The requests behind it wait too, which
         * keeps them in order. A gate that discards, because the guest is
         * ending, consumes them instead, from an enabled ring: the guest's
         * shutdown waits for the ring to drain, and a disabled ring is one it
         * no longer waits on. */
        const bool gated =
            requestGate_ && (requestSize != 0 || device_->gatesRequestsWithoutReadableBytes());
        const auto gateState = gated ? requestGate_->state() : RequestGate::State::open;
        /* A gate that opened while this pass answered requests puts what the
         * device did for them ahead of the next request. */
        if (heldWorkPossible && gateState != RequestGate::State::held) {
            if (!runDeviceHeldWork())
                break;
            heldWorkPossible = false;
        }
        if (gateState == RequestGate::State::held && queue.enabled && !keyed_.empty()) {
            /* What the device parked with the gate open runs before anything
             * answered or kept now, so the requests behind it stay in their
             * ring until the gate opens. */
            noticeHold();
            trackWaiter(index, readRequest(segments, requestSize), false);
        } else if (gateState == RequestGate::State::held && queue.enabled) {
            /* A device may answer what needs no GPU while the gate is held.
             * What it does not answer stays, and so do the requests behind
             * it, unless the device parks requests: then the request is taken
             * out of the ring and kept in order, and the ones behind it are
             * offered to the device in their turn. */
            /* The gate may have closed while this pass ran an earlier request
             * (a gate that waits for a busy guest does that): what the device
             * owes the guest is settled before it is offered anything held. */
            noticeHold();
            auto request = readRequest(segments, requestSize);
            const bool parks = device_->parksRequestsWhileHeld();
            auto answer = device_->answerWhileHeld(index, request, responseCapacity,
                {.fenced = parkedBlocking_ != 0,
                    .readback = parkedReadbacks_ != 0,
                    .resources = &parkedResources_});
            trackWaiter(index, request, answer.answered);
            if (answer.answered && answer.response.size() <= responseCapacity) {
                const PendingRequest answered{
                    .requestId = 0,
                    .queueIndex = index,
                    .head = head,
                    .responseCapacity = responseCapacity,
                    .segments = std::move(segments),
                };
                completeRequest(answered, answer.response);
                ++queue.lastAvailable;
                completed = true;
                heldWorkPossible = true;
                continue;
            }
            const auto cost =
                request.size() + segments.size() * sizeof(DescriptorSegment) + parkedEntryCost;
            if (parks && mayKeep(index, cost)) {
                /* Its chain is pending, as a deferred request's is: the ring
                 * state messages that refuse to change under such a request
                 * refuse under this one. */
                const auto requestId = allocateRequestId();
                const auto [position, inserted] = pendingRequests_.emplace(requestId,
                    PendingRequest{
                        .requestId = requestId,
                        .queueIndex = index,
                        .head = head,
                        .responseCapacity = responseCapacity,
                        .segments = std::move(segments),
                    });
                (void)position;
                if (!inserted)
                    throw std::runtime_error("duplicate vhost-user request identifier");
                if (heldRequestLogEnabled()) {
                    auto text = device_->describeRequest(index, request);
                    if (text.empty())
                        text = request.empty() ? "buffer" : "request";
                    parkedLog.push_back(std::move(text));
                }
                parkedBytes_ += cost;
                ++parkedCounts_[index];
                if (answer.blocksLater)
                    ++parkedBlocking_;
                if (answer.readback)
                    ++parkedReadbacks_;
                if (answer.resource != 0)
                    ++parkedResources_[answer.resource];
                parked_.push_back(ParkedRequest{
                    .requestId = requestId,
                    .queueIndex = index,
                    .request = std::move(request),
                    .keptBefore = device_->heldWorkAdded(),
                    .blocksLater = answer.blocksLater,
                    .cost = cost,
                    .readback = answer.readback,
                    .resource = answer.resource,
                });
                ++queue.lastAvailable;
                heldWorkPossible = true;
                continue;
            }
        }
        if (gateState == RequestGate::State::held ||
            (gateState == RequestGate::State::discarding && !queue.enabled)) {
            if (gateState == RequestGate::State::held && heldRequestLogEnabled())
                logParkedRequests(index);
            break;
        }
        if (gateState == RequestGate::State::discarding) {
            /* A gate that turned to discarding after this pass looked at what
             * waits for a key: those requests are older, and complete first. */
            runKeyedRequests();
            const auto request = readRequest(segments, requestSize);
            auto response = device_->discardedResponse(index, request);
            if (response.size() > responseCapacity)
                response.clear();
            const PendingRequest discarded{
                .requestId = 0,
                .queueIndex = index,
                .head = head,
                .responseCapacity = responseCapacity,
                .segments = std::move(segments),
            };
            completeRequest(discarded, response);
            ++queue.lastAvailable;
            completed = true;
            continue;
        }

        if (!queue.enabled) {
            /* A disabled ring is given no new data: a buffer the device only
             * fills waits in the ring until it is enabled again. Returning it
             * empty would not do, because a front end such as virtio-input
             * reads a used buffer whatever its length, and would replay the
             * event that buffer held before. A buffer carrying a request is
             * consumed and dropped, as a disabled ring's outgoing data is,
             * unless its device asks to have it kept: a guest waits for such
             * a request's response only after the ring is enabled again. */
            if (requestSize == 0 && responseCapacity != 0)
                break;
            if (requestSize != 0 &&
                (device_->keepsRequestsOnDisabledRing() ||
                    device_->keepsDeferredRequestsWhileDisabled()))
                break;
            const PendingRequest disabled{
                .requestId = 0,
                .queueIndex = index,
                .head = head,
                .responseCapacity = responseCapacity,
                .segments = std::move(segments),
            };
            completeRequest(disabled, {});
            ++queue.lastAvailable;
            completed = true;
            continue;
        }

        auto request = readRequest(segments, requestSize);

        /* The device call and the shared-memory map or unmap it can raise are
         * the work a closed gate waits out. */
        RequestGate::Entry gateEntry;
        if (gated) {
            gateEntry = requestGate_->enter();
            if (!gateEntry) {
                /* The gate closed since it was read, which sent the first
                 * request it kept here. This one is met again under the
                 * state the gate has now: what a held gate answers, it
                 * answers, and what it does not stays in the ring. */
                continue;
            }
        }

        /* Answers that were ready before this request began go out before
         * it runs, however long it takes. A queue notified in-band waits for
         * the front-end's handshake, which this does not start: the device
         * keeps what it retired, and the drain that follows the request
         * publishes it as it always did. */
        if (device_->retireDueWork() && !notifiesInBand())
            drainQueueCompletions();

        /* The device may keep the request until what it waits behind is done,
         * and the thread goes on with the requests of the others. */
        if (auto verdict = device_->parkVerdict(index, request, keyedKeys_);
            verdict.kind != uml::virtio::VhostUserDevice::ParkVerdict::Kind::run) {
            const auto cost = request.size() + segments.size() * sizeof(DescriptorSegment) +
                (verdict.keys.size() + verdict.owners.size()) * sizeof(std::uint64_t) +
                parkedEntryCost;
            const bool retry =
                verdict.kind == uml::virtio::VhostUserDevice::ParkVerdict::Kind::retry ||
                verdict.keys.empty();
            const bool keep = !retry && mayKeep(index, cost);
            if (!retry && !keep) {
                /* What is kept is at its bounds: the device lets it drain. */
                device_->parkRefused(verdict.keys, keyedKeys_);
            }
            if (!keep) {
                /* It stays at the head of its ring, and nothing behind it is
                 * read until the device lets it through or an event offers
                 * it again. */
                if (completed)
                    notifyQueue(index);
                return;
            }
            const auto requestId = allocateRequestId();
            const auto [kept, inserted] = pendingRequests_.emplace(requestId,
                PendingRequest{
                    .requestId = requestId,
                    .queueIndex = index,
                    .head = head,
                    .responseCapacity = responseCapacity,
                    .segments = std::move(segments),
                });
            (void)kept;
            if (!inserted)
                throw std::runtime_error("duplicate vhost-user request identifier");
            for (const auto key : verdict.keys) {
                auto& use = keyedKeys_[key];
                if (use.requests++ == 0)
                    use.since = std::chrono::steady_clock::now();
                use.bytes += cost;
                for (const auto owner : verdict.owners) {
                    const auto held = std::find_if(use.owners.begin(), use.owners.end(),
                        [owner](const auto& entry) { return entry.first == owner; });
                    if (held != use.owners.end())
                        ++held->second;
                    else
                        use.owners.emplace_back(owner, 1U);
                }
            }
            keyedBytes_ += cost;
            ++keyedCounts_[index];
            keyed_.push_back(KeyedRequest{
                .requestId = requestId,
                .queueIndex = index,
                .request = std::move(request),
                .keys = std::move(verdict.keys),
                .owners = std::move(verdict.owners),
                .cost = cost,
            });
            ++queue.lastAvailable;
            continue;
        }

        const auto requestId = allocateRequestId();
        PendingRequest accepted{
            .requestId = requestId,
            .queueIndex = index,
            .head = head,
            .responseCapacity = responseCapacity,
            .segments = std::move(segments),
        };
        auto [position, inserted] = pendingRequests_.emplace(requestId, std::move(accepted));
        if (!inserted)
            throw std::runtime_error("duplicate vhost-user request identifier");

        uml::virtio::VhostUserQueueResult result;
        try {
            result = device_->processQueue(index, requestId, request, responseCapacity);
            // Map/unmap backend requests must be visible before the matching
            // Virtio-GPU control response is published to the guest.
            dispatchSharedMemoryActions();
        } catch (...) {
            pendingRequests_.erase(position);
            throw;
        }
        switch (result.action) {
        case uml::virtio::VhostUserQueueAction::retry:
            pendingRequests_.erase(position);
            // A device may consume one descriptor and then run out of data on
            // the next descriptor in the same available-ring snapshot.  The
            // completed prefix must be visible to the driver before waiting
            // for the external source to become ready again.
            if (completed)
                notifyQueue(index);
            return;
        case uml::virtio::VhostUserQueueAction::defer:
            if (!result.response.empty())
                throw std::runtime_error("deferred request returned a response");
            /* Counted before the gate entry ends, so that the guest is never
             * seen quiet with this request neither running nor owed. */
            changeDeferredOwed(deferredOwed_ + 1U);
            ++queue.lastAvailable;
            break;
        case uml::virtio::VhostUserQueueAction::complete:
            if (result.response.size() > responseCapacity)
                throw std::runtime_error("short virtio response buffer");
            completeRequest(position->second, result.response);
            pendingRequests_.erase(position);
            ++queue.lastAvailable;
            completed = true;
            break;
        }
    }
    if (watched)
        figures_->noteDispatched(queue.lastAvailable);
    if (!parkedLog.empty())
        logParkedBatch(index, parkedLog);
    if (completed)
        notifyQueue(index);
}

void VhostUserServer::suppressKicks(std::uint32_t index, bool suppress) noexcept {
    if (index >= queues_.size())
        return;
    const auto& queue = queues_[index];
    if (queue.size == 0)
        return;
    auto* used = translate(queue.usedAddress, protocol::splitRingHeaderSize, true);
    if (used == nullptr || reinterpret_cast<std::uintptr_t>(used) % alignof(std::uint16_t) != 0)
        return;
    storeSharedRingValue(used, suppress ? protocol::usedSuppressNotification : std::uint16_t{0},
        std::memory_order_release);
    /* The guest publishes a buffer and then reads this flag; the server
     * clears the flag and then reads the published index. */
    if (!suppress)
        std::atomic_thread_fence(std::memory_order_seq_cst);
}

void VhostUserServer::runAnsweredKick(std::uint32_t index) {
    if (index >= queues_.size())
        throw std::runtime_error("invalid virtqueue index");
    for (;;) {
        const auto taken = queues_[index].lastAvailable;
        suppressKicks(index, true);
        /* Counted once the guest is told not to kick: a buffer it publishes
         * from here on may come without one. */
        const auto waitingBefore = waitingBuffers(index);
        try {
            processQueue(index);
        } catch (...) {
            suppressKicks(index, false);
            throw;
        }
        suppressKicks(index, false);
        if (waitingBuffers(index) == 0)
            return;
        /* A pass that took nothing of buffers already waiting when it began
         * declined them: their device, gate or enable runs the queue again.
         * A pass that began on an empty ring, because another run had
         * drained it, declined nothing, and what waits now came unkicked
         * while kicks were off. */
        if (queues_[index].lastAvailable == taken && waitingBefore != 0)
            return;
    }
}

void VhostUserServer::handleMessage(int socket, VhostUserMessage& message) {
    constexpr std::uint32_t allowedRequestFlags =
        protocol::vhostUserVersionMask | protocol::vhostUserNeedReply;
    if ((message.header.flags & ~allowedRequestFlags) != 0)
        throw std::runtime_error("invalid vhost-user request flags");
    /* While this request is handled, a wait for the front-end is a wait the
     * front-end's reply is behind, until sendReply() has sent it. */
    HandledMessage handled{
        .replyOwed = frontendAwaitsReply(message.header),
        .outer = handling_,
    };
    handling_ = &handled;
    struct HandlingScope final {
        VhostUserServer& server;
        HandledMessage& handled;
        ~HandlingScope() {
            server.handling_ = handled.outer;
        }
    } handlingScope{*this, handled};
    const auto request = static_cast<protocol::VhostRequest>(message.header.request);
    /* Asked of the device by the two messages that need it, not by every
     * message: the GPU's answer reads the host's graphics memory. */
    const auto offeredFeatures = [this] { return transportFeatures | device_->features(); };
    const auto sharedMemoryRegion = device_->sharedMemoryRegion();
    if (sharedMemoryRegion && sharedMemoryRegion->size == 0) {
        throw std::runtime_error("invalid shared-memory region declaration");
    }
    const std::uint64_t offeredProtocolFeatures = baseOfferedProtocolFeatures |
        (sharedMemoryRegion ? protocol::protocolFeatureSharedMemoryMap : 0U);
    bool sentReply = false;
    const auto acknowledgeAcceptedRequest = [&] {
        if (sentReply || (message.header.flags & protocol::vhostUserNeedReply) == 0) {
            return;
        }
        sendAcknowledgement(socket, message.header, 0);
        sentReply = true;
    };
    const auto processAcceptedQueue = [&](std::uint32_t index) {
        try {
            processQueue(index);
        } catch (...) {
            // Once a kick is accepted, release the front-end's synchronous
            // sender before the connection is closed for a queue-side error.
            acknowledgeAcceptedRequest();
            throw;
        }
    };
    /* The enable of a ring the device held requests across: its held
     * completions go to the used ring, in order, before the ring runs. */
    const auto enableAcceptedQueue = [&](std::uint32_t index) {
        try {
            if (device_->keepsDeferredRequestsWhileDisabled())
                publishHeldCompletions(index);
            processQueue(index);
            if (device_->keepsDeferredRequestsWhileDisabled() && everyConfiguredRingIsEnabled()) {
                resumeQueues();
            }
        } catch (...) {
            acknowledgeAcceptedRequest();
            throw;
        }
    };
    switch (request) {
    case protocol::VhostRequest::getFeatures:
        requirePayloadSize(message, 0, "GET_FEATURES");
        requireNoDescriptors(message, "GET_FEATURES");
        /* A driver's teardown sends it after disabling its rings, to know
         * that the disables were handled, and then frees the rings. A
         * suspend never sends it. */
        retireHeldRequests();
        retireDisabledRings();
        sendIntegerReply(socket, message.header, offeredFeatures());
        sentReply = true;
        break;
    case protocol::VhostRequest::setFeatures:
        requirePayloadSize(message, sizeof(std::uint64_t), "SET_FEATURES");
        requireNoDescriptors(message, "SET_FEATURES");
        retireHeldRequests();
        negotiatedFeatures_ = payloadAs<std::uint64_t>(message.payload);
        if ((negotiatedFeatures_ & ~offeredFeatures()) != 0)
            throw std::runtime_error("guest negotiated unknown features");
        featuresConfigured_ = true;
        device_->featuresNegotiated(negotiatedFeatures_);
        if ((negotiatedFeatures_ & protocol::vhostFeatureProtocol) == 0) {
            for (auto& queue : queues_)
                queue.enabled = true;
        }
        break;
    case protocol::VhostRequest::getProtocolFeatures:
        requirePayloadSize(message, 0, "GET_PROTOCOL_FEATURES");
        requireNoDescriptors(message, "GET_PROTOCOL_FEATURES");
        sendIntegerReply(socket, message.header, offeredProtocolFeatures);
        sentReply = true;
        break;
    case protocol::VhostRequest::setProtocolFeatures: {
        requirePayloadSize(message, sizeof(std::uint64_t), "SET_PROTOCOL_FEATURES");
        requireNoDescriptors(message, "SET_PROTOCOL_FEATURES");
        retireHeldRequests();
        const auto requestedProtocolFeatures = payloadAs<std::uint64_t>(message.payload);
        if ((requestedProtocolFeatures & ~offeredProtocolFeatures) != 0) {
            throw std::runtime_error("guest negotiated unknown protocol features");
        }
        constexpr std::uint64_t requiredInbandFeatures =
            protocol::protocolFeatureInbandNotifications | protocol::protocolFeatureSlaveRequest |
            protocol::protocolFeatureReplyAck;
        if ((requestedProtocolFeatures & protocol::protocolFeatureInbandNotifications) != 0 &&
            (requestedProtocolFeatures & requiredInbandFeatures) != requiredInbandFeatures) {
            // The protocol explicitly requires closing the connection for
            // this invalid combination because there is no earlier error
            // channel on which to report the negotiation failure.
            throw std::runtime_error(
                "in-band notifications require backend requests and reply ack");
        }
        constexpr std::uint64_t requiredSharedMemoryFeatures =
            protocol::protocolFeatureSharedMemoryMap | protocol::protocolFeatureSlaveRequest |
            protocol::protocolFeatureReplyAck;
        if ((requestedProtocolFeatures & protocol::protocolFeatureSharedMemoryMap) != 0 &&
            (requestedProtocolFeatures & requiredSharedMemoryFeatures) !=
                requiredSharedMemoryFeatures) {
            throw std::runtime_error(
                "shared-memory mapping requires backend requests and reply ack");
        }
        negotiatedProtocolFeatures_ = requestedProtocolFeatures;
        publishKickSource();
        break;
    }
    case protocol::VhostRequest::getQueueNum:
        requirePayloadSize(message, 0, "GET_QUEUE_NUM");
        requireNoDescriptors(message, "GET_QUEUE_NUM");
        // GET_QUEUE_NUM is itself part of protocol-feature discovery. The
        // front-end is allowed to issue it after seeing MQ in the queried
        // feature mask and before SET_PROTOCOL_FEATURES.
        sendIntegerReply(socket, message.header, queues_.size());
        sentReply = true;
        break;
    case protocol::VhostRequest::getSharedMemoryConfig: {
        requirePayloadSize(message, 0, "GET_SHMEM_CONFIG");
        requireNoDescriptors(message, "GET_SHMEM_CONFIG");
        if (!sharedMemoryRegion ||
            (negotiatedProtocolFeatures_ & protocol::protocolFeatureSharedMemoryMap) == 0) {
            throw std::runtime_error("GET_SHMEM_CONFIG was not negotiated");
        }
        protocol::SharedMemoryConfig config{};
        // num_regions counts non-zero entries; the array index remains the
        // Virtio shared-memory region identifier.
        config.regionCount = 1;
        config.regionSizes[sharedMemoryRegion->id] = sharedMemoryRegion->size;
        const auto bytes =
            std::span{reinterpret_cast<const std::uint8_t*>(&config), sizeof(config)};
        sendReply(socket, message.header, bytes);
        sentReply = true;
        break;
    }
    case protocol::VhostRequest::setOwner:
        requirePayloadSize(message, 0, "SET_OWNER");
        requireNoDescriptors(message, "SET_OWNER");
        break;
    case protocol::VhostRequest::resetOwner:
        requirePayloadSize(message, 0, "RESET_OWNER");
        requireNoDescriptors(message, "RESET_OWNER");
        /* RESET_OWNER is deprecated, but a front-end that still sends it is
         * explicitly relinquishing device ownership.  Keep the reusable
         * transport mappings and descriptors, while retiring every renderer
         * object that may refer to guest memory before disabling the rings.
         */
        resetDeviceState();
        withdrawRing();
        for (std::uint32_t index = 0; index < queues_.size(); ++index) {
            queues_[index].started = false;
            queues_[index].enabled = false;
            dropNotification(index);
        }
        break;
    case protocol::VhostRequest::setSlaveRequestFd:
        requirePayloadSize(message, 0, "SET_SLAVE_REQ_FD");
        requireDescriptorCount(message, 1, "SET_SLAVE_REQ_FD");
        if ((negotiatedProtocolFeatures_ & protocol::protocolFeatureSlaveRequest) == 0) {
            throw std::runtime_error("SET_SLAVE_REQ_FD was not negotiated");
        }
        configureOutputDescriptor(message.descriptors[0].get());
        slaveRequestDescriptor_ = std::move(message.descriptors[0]);
        break;
    case protocol::VhostRequest::setMemTable:
        configureMemory(message);
        break;
    case protocol::VhostRequest::setVringNum: {
        requirePayloadSize(message, sizeof(protocol::VringState), "SET_VRING_NUM");
        requireNoDescriptors(message, "SET_VRING_NUM");
        const auto state = payloadAs<protocol::VringState>(message.payload);
        retireHeldRequests();
        if (!pendingRequests_.empty())
            throw std::runtime_error("SET_VRING_NUM while deferred requests are pending");
        if (state.index >= queues_.size() || state.value == 0 ||
            state.value > protocol::maximumVirtqueueSize || (state.value & (state.value - 1U)) != 0)
            throw std::runtime_error("invalid SET_VRING_NUM");
        if (state.index == 0)
            withdrawRing();
        queues_[state.index].size = state.value;
        break;
    }
    case protocol::VhostRequest::setVringBase: {
        requirePayloadSize(message, sizeof(protocol::VringState), "SET_VRING_BASE");
        requireNoDescriptors(message, "SET_VRING_BASE");
        const auto state = payloadAs<protocol::VringState>(message.payload);
        retireHeldRequests();
        if (!pendingRequests_.empty())
            throw std::runtime_error("SET_VRING_BASE while deferred requests are pending");
        if (state.index >= queues_.size() ||
            state.value > std::numeric_limits<std::uint16_t>::max())
            throw std::runtime_error("invalid SET_VRING_BASE");
        queues_[state.index].lastAvailable = static_cast<std::uint16_t>(state.value);
        if (figures_ != nullptr && state.index == 0)
            figures_->noteDispatched(queues_[0].lastAvailable);
        break;
    }
    case protocol::VhostRequest::getVringBase: {
        requirePayloadSize(message, sizeof(protocol::VringState), "GET_VRING_BASE");
        requireNoDescriptors(message, "GET_VRING_BASE");
        const auto state = payloadAs<protocol::VringState>(message.payload);
        if (state.index >= queues_.size() || state.value != 0)
            throw std::runtime_error("invalid GET_VRING_BASE");
        if (!pendingRequests_.empty()) {
            if (requestGate_ && requestGate_->held() && device_->parksRequestsWhileHeld()) {
                /* What the device owed the guest when the gate closed is
                 * answered first, and then only this ring's parked chains end
                 * with it. */
                noticeHold();
                retireParkedRequests(state.index);
            } else {
                resetDeviceState();
            }
        }
        const protocol::VringState reply{
            .index = state.index,
            .value = queues_[state.index].lastAvailable,
        };
        if (state.index == 0)
            withdrawRing();
        queues_[state.index].started = false;
        dropNotification(state.index);
        sendReply(socket, message.header,
            std::span(reinterpret_cast<const std::uint8_t*>(&reply), sizeof(reply)));
        sentReply = true;
        break;
    }
    case protocol::VhostRequest::setVringAddr: {
        requirePayloadSize(message, sizeof(protocol::VringAddress), "SET_VRING_ADDR");
        requireNoDescriptors(message, "SET_VRING_ADDR");
        const auto address = payloadAs<protocol::VringAddress>(message.payload);
        retireHeldRequests();
        if (!pendingRequests_.empty())
            throw std::runtime_error("SET_VRING_ADDR while deferred requests are pending");
        if (address.index >= queues_.size() || address.flags != 0 ||
            address.descriptor % 16U != 0 || address.available % alignof(std::uint16_t) != 0 ||
            address.used % alignof(std::uint32_t) != 0) {
            throw std::runtime_error("invalid SET_VRING_ADDR");
        }
        if (address.index == 0)
            withdrawRing();
        auto& queue = queues_[address.index];
        queue.descriptorAddress = address.descriptor;
        queue.availableAddress = address.available;
        queue.usedAddress = address.used;
        break;
    }
    case protocol::VhostRequest::setVringEnable: {
        requirePayloadSize(message, sizeof(protocol::VringState), "SET_VRING_ENABLE");
        requireNoDescriptors(message, "SET_VRING_ENABLE");
        const auto state = payloadAs<protocol::VringState>(message.payload);
        if ((negotiatedFeatures_ & protocol::vhostFeatureProtocol) == 0)
            throw std::runtime_error("SET_VRING_ENABLE was not negotiated");
        if (state.index >= queues_.size() || state.value > 1)
            throw std::runtime_error("invalid SET_VRING_ENABLE");
        /* A device that keeps its deferred requests across the disable is
         * reset only by a message that changes what they refer to. */
        if (state.value == 0 && !pendingRequests_.empty() &&
            !device_->keepsDeferredRequestsWhileDisabled()) {
            reportDisableReset(state.index);
            resetDeviceState();
        }
        auto& ring = queues_[state.index];
        const bool resumes = state.value != 0 && ring.suspended;
        ring.suspended = state.value == 0 ? ring.suspended || ring.enabled : false;
        ring.enabled = state.value != 0;
        if (resumes)
            device_->ringEnabledAgain(state.index);
        if (ring.enabled)
            enableAcceptedQueue(state.index);
        break;
    }
    case protocol::VhostRequest::setVringKick:
        configureKick(message);
        processAcceptedQueue(static_cast<std::uint32_t>(
            payloadAs<std::uint64_t>(message.payload) & protocol::vhostVringIndexMask));
        break;
    case protocol::VhostRequest::vringKick: {
        requirePayloadSize(message, sizeof(protocol::VringState), "VRING_KICK");
        requireNoDescriptors(message, "VRING_KICK");
        if ((negotiatedProtocolFeatures_ & protocol::protocolFeatureInbandNotifications) == 0) {
            throw std::runtime_error("VRING_KICK was not negotiated");
        }
        // A kick may ask for no acknowledgement, so that the kicking vCPU
        // never waits for the queue; a kick that asks for one gets it.
        const auto state = payloadAs<protocol::VringState>(message.payload);
        if (state.index >= queues_.size() || state.value != 0)
            throw std::runtime_error("invalid VRING_KICK");
        queues_[state.index].started = true;
        if (figures_ != nullptr && state.index == 0)
            figures_->noteKick();
        if (device_->answersKicksBeforeRunning()) {
            acknowledgeAcceptedRequest();
            runAnsweredKick(state.index);
        } else {
            processAcceptedQueue(state.index);
        }
        break;
    }
    case protocol::VhostRequest::setVringCall: {
        requirePayloadSize(message, sizeof(std::uint64_t), "SET_VRING_CALL");
        const auto encodedQueue = payloadAs<std::uint64_t>(message.payload);
        const auto index = static_cast<std::size_t>(encodedQueue & protocol::vhostVringIndexMask);
        const bool noDescriptor = (encodedQueue & protocol::vhostVringNoDescriptor) != 0;
        if (index >= queues_.size() || (encodedQueue & ~protocol::vhostVringDescriptorMask) != 0 ||
            (noDescriptor && !message.descriptors.empty()) ||
            (!noDescriptor && message.descriptors.size() != 1)) {
            throw std::runtime_error("invalid SET_VRING_CALL");
        }
        /* What was pending was for the descriptor being replaced. */
        dropNotification(static_cast<std::uint32_t>(index));
        if (noDescriptor) {
            queues_[index].callDescriptor.reset();
            queues_[index].callPolling = true;
        } else {
            configureOutputDescriptor(message.descriptors[0].get());
            queues_[index].callDescriptor = std::move(message.descriptors[0]);
            queues_[index].callPolling = false;
        }
        break;
    }
    case protocol::VhostRequest::getConfig: {
        requireNoDescriptors(message, "GET_CONFIG");
        if ((negotiatedProtocolFeatures_ & protocol::protocolFeatureConfig) == 0) {
            throw std::runtime_error("GET_CONFIG was not negotiated");
        }
        if (message.payload.size() < sizeof(protocol::ConfigHeader))
            throw std::runtime_error("short GET_CONFIG payload");
        const auto configRequest = payloadAs<protocol::ConfigHeader>(message.payload);
        if (message.payload.size() != sizeof(protocol::ConfigHeader) + configRequest.size) {
            throw std::runtime_error("invalid Virtio-GPU config request size");
        }
        if (configRequest.flags != protocol::configFlagWritable) {
            sendReply(socket, message.header, {});
            sentReply = true;
            break;
        }
        const auto configuration = device_->configuration();
        if (configRequest.offset > configuration.size() ||
            configRequest.size > configuration.size() - configRequest.offset) {
            sendReply(socket, message.header, {});
            sentReply = true;
            break;
        }
        std::vector<std::uint8_t> payload(sizeof(protocol::ConfigHeader) + configRequest.size);
        auto responseHeader = configRequest;
        responseHeader.flags = 0;
        std::memcpy(payload.data(), &responseHeader, sizeof(responseHeader));
        std::memcpy(payload.data() + sizeof(responseHeader),
            configuration.data() + configRequest.offset, configRequest.size);
        sendReply(socket, message.header, payload);
        device_->configurationRead(configRequest.offset, configRequest.size);
        sentReply = true;
        break;
    }
    case protocol::VhostRequest::setConfig: {
        requireNoDescriptors(message, "SET_CONFIG");
        if ((negotiatedProtocolFeatures_ & protocol::protocolFeatureConfig) == 0) {
            throw std::runtime_error("SET_CONFIG was not negotiated");
        }
        if (message.payload.size() < sizeof(protocol::ConfigHeader))
            throw std::runtime_error("short SET_CONFIG payload");
        const auto configRequest = payloadAs<protocol::ConfigHeader>(message.payload);
        if (message.payload.size() != sizeof(protocol::ConfigHeader) + configRequest.size) {
            throw std::runtime_error("invalid virtio config write size");
        }
        device_->writeConfiguration(configRequest.offset, configRequest.flags,
            std::span(message.payload.data() + sizeof(protocol::ConfigHeader), configRequest.size));
        break;
    }
    default:
        throw std::runtime_error(
            "unsupported vhost-user request " + std::to_string(message.header.request));
    }

    if (!sentReply && (message.header.flags & protocol::vhostUserNeedReply) != 0) {
        sendAcknowledgement(socket, message.header, 0);
    }
}

void VhostUserServer::serveConnection(int connection, const std::atomic_bool& stopRequested) {
    UniqueDescriptor ownedConnection{connection};
    /* Every arriving descriptor is installed in this process's file table, and
     * a backend that publishes a shared-memory region hands the guest one more
     * for every host-visible blob it maps. Take the ceiling the host is willing
     * to give before the first connection serves a request; the platform
     * default is an application's, not a machine's.
     */
    static std::once_flag descriptorCeilingOnce;
    std::call_once(descriptorCeilingOnce, [] {
        (void)raiseDescriptorCeiling();
        // A plain flush: this note must never be able to fail a connection.
        std::fprintf(stdout, "vhost-user transport: %s\n", describeDescriptorCeiling().c_str());
        (void)std::fflush(stdout);
    });
    struct StopRegistration final {
        const std::atomic_bool*& slot;
        uml::virtio::VhostUserDevice& device;
        StopRegistration(const std::atomic_bool*& target,
            uml::virtio::VhostUserDevice& registeredDevice, const std::atomic_bool& stop)
            : slot(target), device(registeredDevice) {
            slot = &stop;
            device.setStopRequest(&stop);
        }
        ~StopRegistration() {
            device.setStopRequest(nullptr);
            slot = nullptr;
        }
    } stopRegistration{connectionStopRequested_, *device_, stopRequested};
    std::vector<pollfd> descriptors(queues_.size() * 2U + 3U);
    const std::size_t deviceEventIndex = queues_.size() + 1U;
    const std::size_t gateWakeIndex = queues_.size() + 2U;
    const std::size_t callIndex = queues_.size() + 3U;
    frontendDescriptor_ = ownedConnection.get();
    /* Closings before this moment found no connection to notice and were
     * answered; the one after it are noticed. */
    if (requestGate_)
        holdsNoticed_ = requestGate_->serving(true);
    try {
        while (!stopRequested.load(std::memory_order_acquire)) {
            /* The renderer drives Metal from this thread, and Metal
             * autoreleases per submission. This thread has no run loop to
             * drain that for it, so bound a pool to the work of one pass;
             * otherwise the objects live as long as the connection and the
             * process grows by gigabytes within a minute of a GL workload. */
            const uml::platform::apple::AutoreleaseScope autoreleaseScope;

            // Requests read while a backend reply was outstanding come
            // before anything still unread on the socket.
            handleDeferredFrontendMessages(ownedConnection.get());

            /* This also publishes a resize which arrived before the guest
             * installed its backend-request descriptor. Running it at the
             * loop boundary ensures any SET_SLAVE_REQ_FD acknowledgement was
             * sent on the main channel before waiting for this reply. */
            signalPendingConfigChange();
            bool activePolling = false;
            for (std::uint32_t index = 0; index < queues_.size(); ++index) {
                auto& queue = queues_[index];
                if (queue.started && queue.polling) {
                    activePolling = true;
                    processQueue(index);
                }
            }
            // Queue work can complete an earlier deferred request without an
            // external readiness edge (for example a decoder produces a frame
            // for a capture buffer already queued by the guest).
            drainQueueCompletions();
            // A backend wait in this pass may have deferred requests, and
            // they must be handled before the socket is read again.
            if (!deferredFrontendMessages_.empty())
                continue;

            descriptors[0] = {
                .fd = ownedConnection.get(),
                .events = POLLIN,
                .revents = 0,
            };
            for (std::size_t index = 0; index < queues_.size(); ++index) {
                const auto& queue = queues_[index];
                descriptors[index + 1U] = {
                    .fd = queue.started ? queue.kickDescriptor.get() : -1,
                    .events = POLLIN,
                    .revents = 0,
                };
            }
            /* A notification the guest has not taken waits for its
             * descriptor to take output. */
            for (std::size_t index = 0; index < queues_.size(); ++index) {
                const auto& queue = queues_[index];
                descriptors[callIndex + index] = {
                    .fd = queue.notificationPending ? queue.callDescriptor.get() : -1,
                    .events = POLLOUT,
                    .revents = 0,
                };
            }
            /* A closed gate holds the device's own work as it holds the
             * guest's requests: its timers (the idle trim, the memory report,
             * the poll of the host's fences) and its completions touch the
             * host's GPU, which the application may not use meanwhile. The
             * event source stays readable and is taken up after the release.
             * A discarding gate keeps it masked as well: the guest is ending,
             * but the application is no nearer the host's GPU, and what the
             * guest is owed is answered without it. */
            descriptors[deviceEventIndex] = {
                .fd = requestGate_ && requestGate_->held() ? -1 : device_->eventDescriptor(),
                .events = POLLIN,
                .revents = 0,
            };
            descriptors[gateWakeIndex] = {
                .fd = requestGate_ ? requestGate_->wakeDescriptor() : -1,
                .events = POLLIN,
                .revents = 0,
            };
            const int peerPoll = ::poll(descriptors.data(), static_cast<nfds_t>(descriptors.size()),
                mainPollTimeout(activePolling));
            if (peerPoll < 0) {
                if (errno == EINTR)
                    continue;
                throw std::runtime_error("vhost-user peer poll failed");
            }
            if (peerPoll == 0)
                continue;
            if ((descriptors[0].revents & POLLNVAL) != 0)
                throw std::runtime_error("invalid vhost-user peer descriptor");
            if (descriptors[0].revents != 0) {
                VhostUserMessage message;
                if (!receiveVhostUserMessage(ownedConnection.get(), message, &stopRequested))
                    break;
                handleMessage(ownedConnection.get(), message);
                // A control message can replace queue descriptors. Rebuild the
                // poll set before interpreting any queue events from this pass.
                continue;
            }
            for (std::uint32_t index = 0; index < queues_.size(); ++index) {
                const auto events = descriptors[callIndex + index].revents;
                if ((events & POLLNVAL) != 0) {
                    throw std::runtime_error("invalid vhost-user call descriptor");
                }
                if (events == 0)
                    continue;
                /* Output, or a peer that closed, which the write reports. */
                flushNotification(index);
            }
            for (std::uint32_t index = 0; index < queues_.size(); ++index) {
                const auto events = descriptors[index + 1U].revents;
                if ((events & POLLNVAL) != 0)
                    throw std::runtime_error("invalid vhost-user kick descriptor");
                if (events != 0)
                    drainKick(index);
            }
            const auto deviceEvents = descriptors[deviceEventIndex].revents;
            if ((deviceEvents & POLLNVAL) != 0)
                throw std::runtime_error("invalid virtio device event descriptor");
            if (deviceEvents != 0 && !(requestGate_ && requestGate_->held())) {
                /* The device's own work, its timers and its fences, is a call
                 * like a request's: it runs inside the gate's entry, and a
                 * gate that closed since the poll leaves it for the release.
                 * The entry covers that work alone, and it is not the
                 * guest's activity, so a timer that fires often does not keep
                 * a hold waiting for the guest to be quiet. What the work
                 * completed is published, and what is waiting is taken up,
                 * outside it, each request under an entry of its own. */
                bool ran = true;
                if (requestGate_) {
                    auto eventEntry = requestGate_->enter(RequestGate::Activity::timer);
                    ran = static_cast<bool>(eventEntry);
                    if (ran)
                        device_->drainEventSource();
                } else {
                    device_->drainEventSource();
                }
                if (ran) {
                    signalPendingConfigChange();
                    drainQueueCompletions();
                    for (std::uint32_t index = 0; index < queues_.size(); ++index)
                        processQueue(index);
                }
            }
            const auto gateEvents = descriptors[gateWakeIndex].revents;
            if ((gateEvents & POLLNVAL) != 0)
                throw std::runtime_error("invalid request gate descriptor");
            if (gateEvents != 0) {
                /* The gate opened, and the requests it held back run now, or
                 * it turned to discarding, and they complete without
                 * running: either way every queue in turn, as a device event
                 * would run them. A gate that closed again meanwhile has
                 * nothing for the server to do. */
                requestGate_->acknowledgeWake();
                noticeHold();
                const auto gateState = requestGate_->state();
                std::size_t waiting = parked_.size() + keyed_.size();
                for (std::uint32_t index = 0; index < queues_.size(); ++index)
                    waiting += waitingBuffers(index);
                if (gateState != RequestGate::State::held) {
                    std::fprintf(stdout, "%s request gate %s with %zu request(s) waiting\n",
                        device_->name(),
                        gateState == RequestGate::State::discarding ? "discarding" : "opened",
                        waiting);
                    (void)std::fflush(stdout);
                    if (const auto report = device_->takeHeldReport(waiting); !report.empty()) {
                        std::fprintf(stdout, "%s %s\n", device_->name(), report.c_str());
                        (void)std::fflush(stdout);
                    }
                    if (waiting != 0 && heldRequestLogEnabled())
                        logWaitingRequests();
                }
                if (gateState == RequestGate::State::discarding) {
                    /* What the guest is owed behind a fence completes
                     * without the host, and is published before the requests
                     * that wait are consumed: the device's event source stays
                     * masked while the gate is not open. */
                    device_->dropHeldWork();
                    drainQueueCompletions();
                }
                for (std::uint32_t index = 0; index < queues_.size(); ++index)
                    processQueue(index);
            }
        }
    } catch (const ConnectionStopped&) {
        // Normal cooperative shutdown while a peer is not draining output.
    } catch (const ConnectionClosed&) {
        // The front-end let the device go while a write or a wait was on it.
    } catch (const std::exception& error) {
        std::fprintf(
            stderr, "%s vhost-user connection failed: %s\n", device_->name(), error.what());
    } catch (...) {
        std::fprintf(
            stderr, "%s vhost-user connection failed: unknown host error\n", device_->name());
    }
    // Teardown can still wait on the backend channel; the socket is gone.
    frontendDescriptor_ = -1;
    /* The socket closes below: the watch lets go of it first. */
    if (figures_ != nullptr)
        figures_->noteConnectionEnded();
    deferredFrontendMessages_.clear();
    /* The in-process service holds a second descriptor of this socket, for
     * stop(), so closing this one alone would leave the front-end sending to a
     * socket nobody reads until a send blocks its CPU for good. */
    (void)::shutdown(ownedConnection.get(), SHUT_RDWR);
    ownedConnection.reset();
    resetConnection();
    /* Nobody reads the gate any more, and the device's reset has settled what
     * it had: a closing that waited for the notice during the teardown is
     * answered now, not before. */
    if (requestGate_)
        (void)requestGate_->serving(false);
}

void VhostUserServer::runConnected(
    int connection, const std::atomic_bool& stopRequested, const std::function<void()>& ready) {
    if (connection < 0)
        throw std::invalid_argument("invalid in-process vhost-user socket");
    UniqueDescriptor guard{connection};
    setCloseOnExec(connection);
    configureOutputDescriptor(connection);
    std::fprintf(stdout, "%s vhost-user transport: in-process socketpair\n", device_->name());
    if (const auto readiness = device_->readinessDescription(); !readiness.empty()) {
        std::fputs(readiness.c_str(), stdout);
    }
    flushReadinessOutput();
    if (ready)
        ready();
    const int transferred = guard.release();
    serveConnection(transferred, stopRequested);
}

InProcessVhostUserService::InProcessVhostUserService(std::string label, std::string threadName,
    DeviceFactory makeDevice, std::shared_ptr<uml::virtio::SharedMemoryRegions> sharedMemoryRegions,
    std::shared_ptr<RequestGate> requestGate)
    : InProcessVhostUserService(std::move(label), std::move(threadName),
          ServerFactory([makeDevice = std::move(makeDevice)] {
              return std::make_unique<VhostUserServer>(makeDevice());
          }),
          std::move(sharedMemoryRegions), std::move(requestGate)) {}

struct InProcessVhostUserService::ThreadState {
    std::string threadName;
    ServerFactory makeServer;
    std::shared_ptr<uml::virtio::SharedMemoryRegions> sharedMemoryRegions;
    std::shared_ptr<RequestGate> requestGate;
    UniqueDescriptor serverEnd;
    std::atomic_bool stopRequested {};
    std::atomic<std::uintptr_t> threadToken {};
    std::mutex mutex;
    std::condition_variable changed;
    bool ready {};
    bool finished {};
    std::exception_ptr failure;
};

InProcessVhostUserService::InProcessVhostUserService(std::string label, std::string threadName,
    ServerFactory makeServer, std::shared_ptr<uml::virtio::SharedMemoryRegions> sharedMemoryRegions,
    std::shared_ptr<RequestGate> requestGate)
    : label_(std::move(label)), state_(std::make_shared<ThreadState>()) {
    state_->threadName = std::move(threadName);
    state_->makeServer = std::move(makeServer);
    state_->sharedMemoryRegions = std::move(sharedMemoryRegions);
    state_->requestGate = std::move(requestGate);
    /* The timer stays blocked on this thread until the service has started,
     * as it always has. */
    const uml::platform::ScopedGuestTimerBlock timerBlock(
        "blocking the UML timer around an in-process device thread");
    {
        /* The service thread inherits this mask, which also holds back the
         * signals that end the process: its handler waits for the devices to
         * settle, which that thread does, and it would not run them there.
         * This thread takes them again once the thread exists. The wait below
         * lasts as long as the device's factory does (the encoder's waits for
         * its capability discovery), and a signal in that time is answered at
         * once. */
        const uml::platform::ScopedServiceThreadMask threadMask(
            "blocking the termination signals around the start of an "
            "in-process device thread");
        std::array<int, 2> descriptors{-1, -1};
        if (::socketpair(AF_UNIX, SOCK_STREAM, 0, descriptors.data()) != 0) {
            throw std::runtime_error("in-process " + label_ +
                " socketpair failed: " + std::string(std::strerror(errno)));
        }
        state_->serverEnd.reset(descriptors[0]);
        descriptors_[1].reset(descriptors[1]);
        setCloseOnExec(state_->serverEnd.get());
        setCloseOnExec(descriptors_[1].get());
#if UML_GPU_STARTUP_TESTING
        testing::startupCheckpoint(testing::StartupFailure::afterTransportSocketPair);
#endif
        stopDescriptor_.reset(::fcntl(state_->serverEnd.get(), F_DUPFD_CLOEXEC, 0));
        if (stopDescriptor_.get() < 0) {
            throw std::runtime_error("duplicating in-process " + label_ +
                " stop descriptor failed: " + std::string(std::strerror(errno)));
        }
        connectionName_ = "fd=" + std::to_string(descriptors_[1].get());
        thread_ = std::thread([state = state_] { run(state); });
    }

    std::unique_lock lock(state_->mutex);
    const auto interval = startupReportInterval();
    auto waited = std::chrono::seconds::zero();
    while (!state_->changed.wait_for(
        lock, interval, [this] { return state_->ready || state_->failure; })) {
        waited += startupReportPeriod;
        lock.unlock();
        reportStartupWait(label_, state_->threadName, waited);
        lock.lock();
    }
    if (state_->failure) {
        lock.unlock();
        thread_.join();
        std::rethrow_exception(state_->failure);
    }
}

InProcessVhostUserService::~InProcessVhostUserService() {
    stop();
}

UniqueDescriptor InProcessVhostUserService::takeConnectionDescriptor() {
    if (descriptors_[1].get() < 0)
        throw std::logic_error(label_ + " endpoint already transferred");
    return std::move(descriptors_[1]);
}

std::string InProcessVhostUserService::takeConnectionName() {
    if (descriptors_[1].get() < 0)
        throw std::logic_error(label_ + " endpoint already transferred");
    auto name = connectionName_;
    (void)descriptors_[1].release();
    return name;
}

std::uintptr_t InProcessVhostUserService::threadToken() const noexcept {
    return state_->threadToken.load(std::memory_order_acquire);
}

void InProcessVhostUserService::requestStop() noexcept {
    state_->stopRequested.store(true, std::memory_order_release);
    if (stopDescriptor_.get() >= 0)
        (void)::shutdown(stopDescriptor_.get(), SHUT_RDWR);
}

void InProcessVhostUserService::stop() noexcept {
    requestStop();
    if (thread_.joinable())
        thread_.join();
}

bool InProcessVhostUserService::joinBefore(std::chrono::steady_clock::time_point deadline) noexcept {
    requestStop();
    if (!thread_.joinable())
        return true;
    bool ended = false;
    try {
        std::unique_lock lock(state_->mutex);
        ended = state_->changed.wait_until(lock, deadline, [this] { return state_->finished; });
    } catch (...) {
    }
    if (ended)
        thread_.join();
    else
        thread_.detach();
    return ended;
}

void InProcessVhostUserService::run(const std::shared_ptr<ThreadState>& state) noexcept {
    (void)::pthread_setname_np(state->threadName.c_str());
    state->threadToken.store(
        reinterpret_cast<std::uintptr_t>(::pthread_self()), std::memory_order_release);
    try {
        const auto server = state->makeServer();
        if (state->sharedMemoryRegions)
            server->setSharedMemoryRegions(state->sharedMemoryRegions);
        if (state->requestGate)
            server->setRequestGate(state->requestGate);
        // stop() shuts the connection down, which wakes the server wherever
        // it polls the main socket.
        server->setStopShutsDownConnection();
        server->runConnected(state->serverEnd.release(), state->stopRequested, [&state] {
            {
                std::lock_guard lock(state->mutex);
                state->ready = true;
            }
            state->changed.notify_one();
        });
    } catch (...) {
        {
            std::lock_guard lock(state->mutex);
            state->failure = std::current_exception();
        }
        state->changed.notify_one();
    }
    {
        std::lock_guard lock(state->mutex);
        state->finished = true;
    }
    state->changed.notify_all();
}

} // namespace uml::gpu
