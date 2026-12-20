// SPDX-License-Identifier: GPL-2.0-or-later

#include "gpu_test_support.hpp"
#include "gpu_vhost_user_server.hpp"
#include "wait_until.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdio>
#include <deque>
#include <map>
#include <mutex>
#include <set>
#include <optional>
#include <poll.h>
#include <thread>

namespace uml::gpu::testing {
namespace {

template<typename Operation>
void expectRejected(VhostUserServer& server, Operation operation)
{
    withServerConnection(server, [&](int socket) {
        operation(socket);
        waitForConnectionClose(socket);
    });
}

class DeferredQueueDevice final : public FixtureDevice {
public:
    DeferredQueueDevice() : FixtureDevice("deferred queue fixture", 4, true) {}

    [[nodiscard]] uml::virtio::VhostUserQueueResult processQueue(
        std::uint32_t index,
        std::uint64_t requestId,
        std::span<const std::uint8_t> request,
        std::size_t responseCapacity) override
    {
        require(index == 3);
        require(std::ranges::equal(
            request, std::array<std::uint8_t, 4> {1, 2, 3, 4}));
        require(responseCapacity == 4);
        requestId_.store(requestId, std::memory_order_release);
        return {.action = uml::virtio::VhostUserQueueAction::defer};
    }
    void reset() noexcept override
    {
        requestId_.store(0, std::memory_order_release);
        std::lock_guard lock(completionMutex_);
        completion_.reset();
    }
    [[nodiscard]] bool takeQueueCompletion(
        uml::virtio::VhostUserQueueCompletion& completion) override
    {
        std::lock_guard lock(completionMutex_);
        if (!completion_)
            return false;
        completion = std::move(*completion_);
        completion_.reset();
        return true;
    }

    void complete()
    {
        const auto requestId = requestId_.load(std::memory_order_acquire);
        require(requestId != 0);
        {
            std::lock_guard lock(completionMutex_);
            completion_ = uml::virtio::VhostUserQueueCompletion {
                .requestId = requestId,
                .response = {9, 8, 7, 6},
            };
        }
        signalReadiness();
    }

private:
    std::atomic<std::uint64_t> requestId_ {};
    std::mutex completionMutex_;
    std::optional<uml::virtio::VhostUserQueueCompletion> completion_;
};

class MultiDeferredQueueDevice final : public FixtureDevice {
public:
    MultiDeferredQueueDevice()
        : FixtureDevice("multi-deferred queue fixture", 1, true)
    {
    }

    [[nodiscard]] uml::virtio::VhostUserQueueResult processQueue(
        std::uint32_t index,
        std::uint64_t requestId,
        std::span<const std::uint8_t> request,
        std::size_t responseCapacity) override
    {
        require(index == 0);
        require(request.size() == 1);
        require(responseCapacity == 1);
        std::lock_guard lock(mutex_);
        requestIds_.push_back(requestId);
        requestValues_.push_back(request.front());
        return {.action = uml::virtio::VhostUserQueueAction::defer};
    }
    void reset() noexcept override
    {
        std::lock_guard lock(mutex_);
        requestIds_.clear();
        requestValues_.clear();
        completions_.clear();
    }
    [[nodiscard]] bool takeQueueCompletion(
        uml::virtio::VhostUserQueueCompletion& completion) override
    {
        std::lock_guard lock(mutex_);
        if (completions_.empty())
            return false;
        completion = std::move(completions_.front());
        completions_.pop_front();
        return true;
    }

    void complete(std::span<const std::size_t> order)
    {
        {
            std::lock_guard lock(mutex_);
            require(requestIds_.size() == 3);
            require(requestValues_.size() == 3);
            require(std::ranges::equal(
                requestValues_, std::array<std::uint8_t, 3> {1, 2, 3}));
            for (const auto index : order) {
                require(index < requestIds_.size());
                completions_.push_back(
                    uml::virtio::VhostUserQueueCompletion {
                        .requestId = requestIds_[index],
                        .response = {
                            static_cast<std::uint8_t>(0xa0U + index)},
                    });
            }
        }
        signalReadiness();
    }

private:
    std::mutex mutex_;
    std::vector<std::uint64_t> requestIds_;
    std::vector<std::uint8_t> requestValues_;
    std::deque<uml::virtio::VhostUserQueueCompletion> completions_;
};

class CompleteThenRetryDevice final : public FixtureDevice {
public:
    CompleteThenRetryDevice() : FixtureDevice("complete-then-retry fixture", 1)
    {
    }

    [[nodiscard]] uml::virtio::VhostUserQueueResult processQueue(
        std::uint32_t index,
        std::uint64_t,
        std::span<const std::uint8_t> request,
        std::size_t responseCapacity) override
    {
        require(index == 0);
        require(request.empty());
        require(responseCapacity == 4);
        const auto attempt = attempts_.fetch_add(1, std::memory_order_relaxed);
        if (attempt == 0) {
            return {
                .action = uml::virtio::VhostUserQueueAction::complete,
                .response = {9, 8, 7, 6},
            };
        }
        return {.action = uml::virtio::VhostUserQueueAction::retry};
    }
    void reset() noexcept override
    {
        attempts_.store(0, std::memory_order_relaxed);
    }
    [[nodiscard]] unsigned attempts() const noexcept
    {
        return attempts_.load(std::memory_order_relaxed);
    }

private:
    std::atomic_uint attempts_ {};
};

class ConfigChangeDevice final : public FixtureDevice {
public:
    ConfigChangeDevice() : FixtureDevice("config change fixture", 1, true) {}

    [[nodiscard]] std::vector<std::uint8_t> configuration() const override
    {
        protocol::GpuConfig config {
            .eventsRead = 0,
            .eventsClear = 0,
            .scanoutCount = 1,
            .capsetCount = 0,
        };
        const auto generation =
            generation_.load(std::memory_order_acquire);
        if (generation !=
            clearedGeneration_.load(std::memory_order_acquire)) {
            config.eventsRead = protocol::gpuEventDisplay;
        }
        const auto* first = reinterpret_cast<const std::uint8_t*>(&config);
        return {first, first + sizeof(config)};
    }
    void configurationRead(
        std::uint32_t offset,
        std::uint32_t size) noexcept override
    {
        constexpr std::uint32_t eventsReadOffset =
            offsetof(protocol::GpuConfig, eventsRead);
        constexpr std::uint32_t eventsReadEnd =
            eventsReadOffset + sizeof(protocol::GpuConfig::eventsRead);
        const auto readEnd =
            static_cast<std::uint64_t>(offset) + size;
        if (offset <= eventsReadOffset && readEnd >= eventsReadEnd) {
            reportedGeneration_.store(
                generation_.load(std::memory_order_acquire),
                std::memory_order_release);
        }
    }
    void writeConfiguration(
        std::uint32_t offset,
        std::uint32_t flags,
        std::span<const std::uint8_t> bytes) override
    {
        require(offset == offsetof(protocol::GpuConfig, eventsClear));
        require(flags == protocol::configFlagWritable);
        require(bytes.size() == sizeof(std::uint32_t));
        std::uint32_t events {};
        std::memcpy(&events, bytes.data(), sizeof(events));
        if ((events & protocol::gpuEventDisplay) == 0)
            return;
        clearedGeneration_.store(
            reportedGeneration_.load(std::memory_order_acquire),
            std::memory_order_release);
        if (generation_.load(std::memory_order_acquire) !=
            clearedGeneration_.load(std::memory_order_acquire)) {
            pending_.store(true, std::memory_order_release);
        }
    }
    [[nodiscard]] uml::virtio::VhostUserQueueResult processQueue(
        std::uint32_t,
        std::uint64_t,
        std::span<const std::uint8_t>,
        std::size_t) override
    {
        return {};
    }
    void reset() noexcept override
    {
        pending_.store(false, std::memory_order_release);
        generation_.store(0, std::memory_order_release);
        reportedGeneration_.store(0, std::memory_order_release);
        clearedGeneration_.store(0, std::memory_order_release);
    }
    void drainEventSource() override
    {
        FixtureDevice::drainEventSource();
        pending_.store(true, std::memory_order_release);
    }
    [[nodiscard]] bool configChangePending() const noexcept override
    {
        return pending_.load(std::memory_order_acquire);
    }
    void clearConfigChange() noexcept override
    {
        pending_.store(false, std::memory_order_release);
    }

    void trigger()
    {
        generation_.fetch_add(1, std::memory_order_acq_rel);
        signalReadiness();
    }

    [[nodiscard]] bool pending() const noexcept
    {
        return pending_.load(std::memory_order_acquire);
    }

private:
    std::atomic_bool pending_ {};
    std::atomic_uint64_t generation_ {};
    mutable std::atomic_uint64_t reportedGeneration_ {};
    std::atomic_uint64_t clearedGeneration_ {};
};

void configChangeWaitsForTheBackendChannelAndRequiresAcknowledgement()
{
    auto device = std::make_unique<ConfigChangeDevice>();
    auto* source = device.get();
    VhostUserServer server {std::move(device)};
    withServerConnection(server, [&](int socket) {
        constexpr std::uint64_t features =
            protocol::protocolFeatureReplyAck |
            protocol::protocolFeatureSlaveRequest |
            protocol::protocolFeatureConfig;
        negotiateProtocolFeatures(socket, features);

        /* Publish before SET_SLAVE_REQ_FD to prove the transport retains the
         * notification until it has a channel on which to deliver it. */
        source->trigger();
        const auto backend = attachBackendChannel(socket);
        const int channel = backend.descriptors[0].get();

        const auto notification = readBackendRequest(
            channel, protocol::VhostSlaveRequest::configChange);
        require(source->pending());

        const auto waitUntilDelivered = [&](
            const std::source_location location =
                std::source_location::current()) {
            awaitCondition([&] { return !source->pending(); }, location);
        };
        const auto readGpuConfig = [&] {
            return readConfig(socket, 0, sizeof(protocol::GpuConfig))
                .as<protocol::GpuConfig>();
        };
        const auto clearDisplayEvent = [&] {
            constexpr std::uint32_t events = protocol::gpuEventDisplay;
            const protocol::ConfigHeader header {
                .offset = offsetof(protocol::GpuConfig, eventsClear),
                .size = sizeof(events),
                .flags = protocol::configFlagWritable,
            };
            sendRequestAndReadAcknowledgement(
                socket,
                protocol::VhostRequest::setConfig,
                configPayload(header, bytesOf(events)));
        };
        const auto readScanoutCount = [&] {
            return readConfig(
                       socket,
                       offsetof(protocol::GpuConfig, scanoutCount),
                       sizeof(protocol::GpuConfig::scanoutCount))
                .as<std::uint32_t>();
        };

        replyToBackend(channel, notification);
        waitUntilDelivered();
        require(readGpuConfig().eventsRead == protocol::gpuEventDisplay);

        /* A second resize reaches the IRQ path while the first config work is
         * still represented by its old events_read snapshot. Its interrupt
         * may coalesce, so clearing that snapshot must enqueue another
         * backend notification after SET_CONFIG has been acknowledged. */
        source->trigger();
        const auto coalesced = readBackendRequest(
            channel, protocol::VhostSlaveRequest::configChange);
        replyToBackend(channel, coalesced);
        waitUntilDelivered();
        require(readScanoutCount() == 1);
        clearDisplayEvent();
        const auto rearmed = readBackendRequest(
            channel, protocol::VhostSlaveRequest::configChange);
        replyToBackend(channel, rearmed);
        waitUntilDelivered();

        require(readGpuConfig().eventsRead == protocol::gpuEventDisplay);
        clearDisplayEvent();
        pollfd unexpected {.fd = channel, .events = POLLIN};
        require(::poll(&unexpected, 1, 100) == 0);
    });
}

/* A UML front-end reads a GET_CONFIG reply from the main socket without
 * draining the backend channel, and the guest CPU that drains it can be the
 * one waiting. A config change still waiting for its acknowledgement must
 * therefore not stop the server from answering; a request that is not a
 * query waits for the acknowledgement and keeps its order. */
void configChangeWaitStillAnswersConfigReads()
{
    auto device = std::make_unique<ConfigChangeDevice>();
    auto* source = device.get();
    VhostUserServer server {std::move(device)};
    withServerConnection(server, [&](int socket) {
        constexpr std::uint64_t features =
            protocol::protocolFeatureReplyAck |
            protocol::protocolFeatureSlaveRequest |
            protocol::protocolFeatureConfig;
        const auto backend = openBackendChannel(socket, features);

        source->trigger();
        const auto notification = readBackendRequest(
            backend.descriptors[0].get(),
            protocol::VhostSlaveRequest::configChange);

        // The acknowledgement is withheld: the server is now waiting.
        const auto config = readConfig(socket, 0, sizeof(protocol::GpuConfig))
                                .as<protocol::GpuConfig>();
        require(config.eventsRead == protocol::gpuEventDisplay);

        // GET_VRING_BASE changes queue state, so it waits for the reply.
        const protocol::VringState ring {.index = 0, .value = 0};
        sendRequest(
            socket,
            protocol::VhostRequest::getVringBase,
            bytesOf(ring),
            {},
            false);
        pollfd early {.fd = socket, .events = POLLIN};
        require(::poll(&early, 1, 200) == 0);
        require(source->pending());

        replyToBackend(backend.descriptors[0].get(), notification);
        const auto base = readValueReply<protocol::VringState>(
            socket, protocol::VhostRequest::getVringBase);
        require(base.index == 0 && base.value == 0);
        awaitCondition([&] { return !source->pending(); });
    });
}

/* Holds what the process writes to stderr, where the server reports a failed
 * connection, until finish(). A failed requirement would vanish into it, so
 * none is checked until it has finished. */
class StandardErrorCapture final {
public:
    StandardErrorCapture()
    {
        require(file_ != nullptr);
        std::fflush(stderr);
        saved_ = UniqueDescriptor {::dup(STDERR_FILENO)};
        require(saved_.get() >= 0);
        require(::dup2(::fileno(file_), STDERR_FILENO) == STDERR_FILENO);
    }
    StandardErrorCapture(const StandardErrorCapture&) = delete;
    StandardErrorCapture& operator=(const StandardErrorCapture&) = delete;
    ~StandardErrorCapture()
    {
        restore();
        if (file_ != nullptr)
            std::fclose(file_);
    }

    /* Restores stderr, copies what was captured to it, and returns that. */
    [[nodiscard]] std::string finish()
    {
        restore();
        std::string text;
        std::rewind(file_);
        std::array<char, 512> buffer {};
        std::size_t count = 0;
        while ((count = std::fread(buffer.data(), 1, buffer.size(), file_)) !=
               0) {
            text.append(buffer.data(), count);
        }
        std::fputs(text.c_str(), stderr);
        return text;
    }

private:
    void restore() noexcept
    {
        if (saved_.get() < 0)
            return;
        std::fflush(stderr);
        (void)::dup2(saved_.get(), STDERR_FILENO);
        saved_.reset();
    }

    std::FILE* file_ {std::tmpfile()};
    UniqueDescriptor saved_;
};

/* A guest that powers off with a configuration change unanswered closes the
 * backend channel, possibly before the main socket, and one that has already
 * closed it fails the server's next request on it with EPIPE. Either way the
 * front-end has let the device go, so the server ends the connection as it
 * does at end of file on the main socket, without reporting a failure. */
void closedBackendChannelEndsTheConnectionQuietly()
{
    for (const bool closedBeforeTheChange : {false, true}) {
        auto device = std::make_unique<ConfigChangeDevice>();
        auto* source = device.get();
        VhostUserServer server {std::move(device)};
        std::optional<StandardErrorCapture> capture;
        bool notified = false;
        bool connectionClosed = false;
        withServerConnection(server, [&](int socket) {
            constexpr std::uint64_t features =
                protocol::protocolFeatureReplyAck |
                protocol::protocolFeatureSlaveRequest |
                protocol::protocolFeatureConfig;
            auto backend = openBackendChannel(socket, features);
            backend.descriptors[1].reset();

            capture.emplace();
            if (closedBeforeTheChange) {
                backend.descriptors[0].reset();
                source->trigger();
                notified = true;
            } else {
                source->trigger();
                pollfd ready {
                    .fd = backend.descriptors[0].get(),
                    .events = POLLIN,
                };
                protocol::VhostHeader notification {};
                notified = ::poll(&ready, 1, 2000) == 1 &&
                    ::recv(
                        backend.descriptors[0].get(),
                        &notification,
                        sizeof(notification),
                        MSG_WAITALL) == sizeof(notification) &&
                    notification.request == static_cast<std::uint32_t>(
                        protocol::VhostSlaveRequest::configChange);
                // Unanswered, as the guest leaves it.
                backend.descriptors[0].reset();
            }
            // The main socket stays open: the backend channel alone ends it.
            pollfd closed {.fd = socket, .events = POLLIN};
            std::uint8_t byte {};
            connectionClosed = ::poll(&closed, 1, 2000) == 1 &&
                ::read(socket, &byte, sizeof(byte)) == 0;
        });
        const auto reported = capture->finish();
        require(notified);
        require(connectionClosed);
        require(
            reported.find("connection failed") == std::string::npos,
            "a front-end that closed the connection was reported as a "
            "failure");
    }
}

/* A write to a socket the front-end has closed fails with EPIPE, with
 * ECONNRESET when it left data unread, or with ENOTCONN when the write lands
 * between the kernel's disconnect of the socket and its shutdown for sending,
 * a window Darwin opens only for a moment. Each means the front-end let the
 * device go, which ends the connection without a failure report; any other
 * error is a failure. */
void aWriteFailureThatMeansTheFrontEndLeftIsNotAFailure()
{
    for (const int error : {EPIPE, ECONNRESET, ENOTCONN})
        require(
            uml::gpu::writeFailureMeansPeerClosed(error),
            "a write error that shows the peer closed was a failure");
    for (const int error :
         {EAGAIN, EINTR, EBADF, EINVAL, EMSGSIZE, ENOBUFS, EIO, ETIMEDOUT})
        require(
            !uml::gpu::writeFailureMeansPeerClosed(error),
            "a write error that does not show the peer closed was quiet");
}

class SharedMemoryDevice final : public FixtureDevice {
public:
    explicit SharedMemoryDevice(std::size_t actionCount = 1)
        : FixtureDevice("shared-memory fixture", 1), actionCount_(actionCount)
    {
    }

    [[nodiscard]] uml::virtio::VhostUserQueueResult processQueue(
        std::uint32_t,
        std::uint64_t,
        std::span<const std::uint8_t>,
        std::size_t) override
    {
        return {.action = uml::virtio::VhostUserQueueAction::retry};
    }
    void prepareReset() noexcept override
    {
        if (actionIssued_)
            return;
        actionIssued_ = true;
        try {
            actions_.reserve(actionCount_);
            for (std::size_t index = 0; index < actionCount_; ++index) {
                FILE* file = std::tmpfile();
                if (file == nullptr)
                    return;
                const int descriptor = ::dup(::fileno(file));
                const bool sized = descriptor >= 0 &&
                    ::ftruncate(descriptor, 0x8000) == 0;
                std::fclose(file);
                if (!sized) {
                    if (descriptor >= 0)
                        ::close(descriptor);
                    return;
                }
                actions_.push_back(
                    uml::virtio::VhostUserSharedMemoryAction {
                        .type = uml::virtio::VhostUserSharedMemoryAction::Type::map,
                        .actionId = 77 + index,
                        .regionId = protocol::hostVisibleSharedMemoryRegionId,
                        .descriptorOffset = 0x4000,
                        .regionOffset = 0x8000 + index * 0x4000,
                        .length = 0x4000,
                        .writable = true,
                        .descriptor = UniqueDescriptor {descriptor},
                    });
            }
        } catch (...) {
            actions_.clear();
        }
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
        uml::virtio::VhostUserSharedMemoryAction& action) override
    {
        if (actions_.empty())
            return false;
        action = std::move(actions_.front());
        actions_.erase(actions_.begin());
        return true;
    }
    void completeSharedMemoryAction(
        std::uint64_t actionId,
        bool success) noexcept override
    {
        completedAction_ = actionId;
        ++completedActionCount_;
        actionSucceeded_ = actionSucceeded_ && success;
    }
    [[nodiscard]] std::uint64_t completedAction() const noexcept
    {
        return completedAction_;
    }
    [[nodiscard]] bool actionSucceeded() const noexcept
    {
        return actionSucceeded_;
    }
    [[nodiscard]] std::size_t completedActionCount() const noexcept
    {
        return completedActionCount_;
    }

private:
    std::size_t actionCount_;
    std::vector<uml::virtio::VhostUserSharedMemoryAction> actions_;
    bool actionIssued_ {};
    std::uint64_t completedAction_ {};
    std::size_t completedActionCount_ {};
    bool actionSucceeded_ {true};
};

void sharedMemoryRequiresBackendAcknowledgements()
{
    auto device = std::make_unique<SharedMemoryDevice>();
    VhostUserServer server {std::move(device)};
    expectRejected(server, [](int socket) {
        sendDeviceFeatures(socket);
        constexpr std::uint64_t incompleteFeatures =
            protocol::protocolFeatureSharedMemoryMap |
            protocol::protocolFeatureSlaveRequest;
        sendRequest(
            socket,
            protocol::VhostRequest::setProtocolFeatures,
            bytesOf(incompleteFeatures));
    });
}

void sharedMemoryConfigurationRequiresNegotiation()
{
    auto device = std::make_unique<SharedMemoryDevice>();
    VhostUserServer server {std::move(device)};
    expectRejected(server, [](int socket) {
        sendRequest(
            socket,
            protocol::VhostRequest::getSharedMemoryConfig,
            {},
            {},
            false);
    });
}

void standardizedSharedMemoryNegotiationBatchesBackendRequestsBeforeReply()
{
    auto device = std::make_unique<SharedMemoryDevice>(2);
    auto* observed = device.get();
    VhostUserServer server {std::move(device)};
    withServerConnection(server, [&](int socket) {
        sendRequest(
            socket,
            protocol::VhostRequest::getProtocolFeatures,
            {},
            {},
            false);
        const auto offered = readValueReply<std::uint64_t>(
            socket, protocol::VhostRequest::getProtocolFeatures);
        require((offered & protocol::protocolFeatureSharedMemoryMap) != 0);

        constexpr std::uint64_t protocolFeatures =
            protocol::protocolFeatureReplyAck |
            protocol::protocolFeatureSlaveRequest |
            protocol::protocolFeatureSharedMemoryMap;
        const auto backend = openBackendChannel(socket, protocolFeatures);
        const int backendClient = backend.descriptors[0].get();

        sendRequest(
            socket,
            protocol::VhostRequest::getSharedMemoryConfig,
            {},
            {},
            false);
        const auto config = readValueReply<protocol::SharedMemoryConfig>(
            socket, protocol::VhostRequest::getSharedMemoryConfig);
        require(config.regionCount == 1);
        require(config.regionSizes[0] == 0);
        require(config.regionSizes[protocol::hostVisibleSharedMemoryRegionId] ==
            protocol::hostVisibleSharedMemoryRegionSize);

        sendRequest(
            socket, protocol::VhostRequest::resetOwner, {});
        for (std::size_t index = 0; index < 2; ++index) {
            pollfd prematureReply {.fd = socket, .events = POLLIN};
            require(::poll(&prematureReply, 1, 50) == 0);

            VhostUserMessage backendMessage;
            require(receiveVhostUserMessage(backendClient, backendMessage));
            require(backendMessage.header.request == static_cast<std::uint32_t>(
                protocol::VhostSlaveRequest::sharedMemoryMap));
            require(backendMessage.header.flags ==
                (protocol::vhostUserVersion | protocol::vhostUserNeedReply));
            require(backendMessage.descriptors.size() == 1);
            require(backendMessage.payload.size() ==
                sizeof(protocol::SharedMemoryMap));
            protocol::SharedMemoryMap map {};
            std::memcpy(&map, backendMessage.payload.data(), sizeof(map));
            require(map.regionId == protocol::hostVisibleSharedMemoryRegionId);
            require(map.descriptorOffset == 0x4000);
            require(map.regionOffset == 0x8000 + index * 0x4000);
            require(map.length == 0x4000);
            require(map.flags == protocol::sharedMemoryMapReadWrite);

            replyToBackend(backendClient, backendMessage.header);
        }
        readAcknowledgement(socket, protocol::VhostRequest::resetOwner);
        (void)getFeatures(socket);
        require(observed->completedAction() == 78);
        require(observed->completedActionCount() == 2);
        require(observed->actionSucceeded());
    });
}

void rejectedSharedMemoryActionClosesBackendChannel()
{
    auto device = std::make_unique<SharedMemoryDevice>();
    auto* observed = device.get();
    VhostUserServer server {std::move(device)};
    withServerConnection(server, [&](int socket) {
        constexpr std::uint64_t protocolFeatures =
            protocol::protocolFeatureReplyAck |
            protocol::protocolFeatureSlaveRequest |
            protocol::protocolFeatureSharedMemoryMap;
        auto backend = openBackendChannel(socket, protocolFeatures);
        backend.descriptors[1].reset();
        const int backendClient = backend.descriptors[0].get();

        sendRequest(socket, protocol::VhostRequest::resetOwner, {});
        VhostUserMessage backendMessage;
        require(receiveVhostUserMessage(backendClient, backendMessage));
        require(backendMessage.descriptors.size() == 1);

        replyToBackend(backendClient, backendMessage.header, 1);
        waitForConnectionClose(backendClient);
        // The server closes the channel before it completes the rejected
        // action, so the close does not order the callback's state: the reset's
        // own reply, which follows its cleanup, does.
        readAcknowledgement(socket, protocol::VhostRequest::resetOwner);
        require(observed->completedAction() == 77);
        require(!observed->actionSucceeded());
    });
}

void deferredCompletionSupportsFourQueues()
{
    auto device = std::make_unique<DeferredQueueDevice>();
    auto* completionSource = device.get();
    VhostUserServer server {std::move(device)};
    const SplitRing ring;
    const auto memory = ring.memory();

    constexpr std::uint32_t queueIndex = 3;
    constexpr std::size_t requestOffset = 0x300;
    constexpr std::size_t responseOffset = 0x400;
    const auto descriptors =
        requestChain(requestOffset, 4, responseOffset, 4);
    const std::array<std::uint8_t, 4> request {1, 2, 3, 4};
    std::memcpy(memory.data() + requestOffset, request.data(), request.size());
    std::memset(memory.data() + responseOffset, 0xa5, 4);
    constexpr std::array<std::uint16_t, 1> heads {0};
    ring.publish(descriptors, heads);

    withServerConnection(server, [&](int socket) {
        sendRequest(socket, protocol::VhostRequest::getQueueNum, {}, {}, false);
        require(readValueReply<std::uint64_t>(
                    socket, protocol::VhostRequest::getQueueNum) == 4);
        negotiateProtocolFeatures(socket, protocol::protocolFeatureReplyAck);
        configureMemory(socket, ring.descriptor());
        const auto channels = startQueue(socket, ring, queueIndex);
        (void)getFeatures(socket);

        require(ring.usedIndex() == 0);
        completionSource->complete();
        awaitCall(channels.call.readEnd.get());
        require(ring.usedIndex() == 1);
        require(std::ranges::equal(
            memory.subspan(responseOffset, 4),
            std::array<std::uint8_t, 4> {9, 8, 7, 6}));
    });
}

void multipleDeferredCompletionsRetainTheirDescriptorChains()
{
    auto device = std::make_unique<MultiDeferredQueueDevice>();
    auto* completionSource = device.get();
    VhostUserServer server {std::move(device)};
    const SplitRing ring;
    const auto memory = ring.memory();

    constexpr std::array<std::size_t, 3> requestOffsets {
        0x300, 0x310, 0x320};
    constexpr std::array<std::size_t, 3> responseOffsets {
        0x400, 0x410, 0x420};
    std::array<protocol::VirtqueueDescriptor, 6> descriptors {};
    std::array<std::uint16_t, 3> heads {};
    for (std::size_t index = 0; index < requestOffsets.size(); ++index) {
        const auto requestDescriptor = static_cast<std::uint16_t>(index * 2U);
        heads[index] = requestDescriptor;
        const auto chain = requestChain(
            requestOffsets[index], 1, responseOffsets[index], 1,
            requestDescriptor);
        descriptors[requestDescriptor] = chain[0];
        descriptors[requestDescriptor + 1U] = chain[1];
        memory[requestOffsets[index]] = static_cast<std::uint8_t>(index + 1U);
        memory[responseOffsets[index]] = 0x5a;
    }
    ring.publish(descriptors, heads);

    withServerConnection(server, [&](int socket) {
        negotiateProtocolFeatures(socket, protocol::protocolFeatureReplyAck);
        configureMemory(socket, ring.descriptor());
        const auto channels = startQueue(socket, ring);

        require(ring.usedIndex() == 0);
        constexpr std::array<std::size_t, 3> completionOrder {2, 0, 1};
        completionSource->complete(completionOrder);
        awaitCall(channels.call.readEnd.get());
        require(ring.usedIndex() == 3);

        for (std::size_t used = 0; used < completionOrder.size(); ++used) {
            const auto element = ring.usedElement(used);
            require(element.id == heads[completionOrder[used]]);
            require(element.length == 1);
        }
        for (std::size_t index = 0; index < responseOffsets.size(); ++index) {
            require(memory[responseOffsets[index]] ==
                static_cast<std::uint8_t>(0xa0U + index));
        }
    });
}

void completedPrefixNotifiesBeforeRetry()
{
    auto device = std::make_unique<CompleteThenRetryDevice>();
    auto* observed = device.get();
    VhostUserServer server {std::move(device)};
    const SplitRing ring;
    const auto memory = ring.memory();

    constexpr std::size_t firstResponseOffset = 0x300;
    constexpr std::size_t secondResponseOffset = 0x400;
    const std::array descriptors {
        protocol::VirtqueueDescriptor {
            .address = SplitRing::guestBase + firstResponseOffset,
            .length = 4,
            .flags = protocol::descriptorWrite,
            .next = 0,
        },
        protocol::VirtqueueDescriptor {
            .address = SplitRing::guestBase + secondResponseOffset,
            .length = 4,
            .flags = protocol::descriptorWrite,
            .next = 0,
        },
    };
    constexpr std::array<std::uint16_t, 2> heads {0, 1};
    ring.publish(descriptors, heads);
    constexpr std::uint8_t responseSentinel = 0xa5;
    std::memset(memory.data() + firstResponseOffset, responseSentinel, 4);
    std::memset(memory.data() + secondResponseOffset, responseSentinel, 4);

    withServerConnection(server, [&](int socket) {
        negotiateProtocolFeatures(socket, protocol::protocolFeatureReplyAck);
        configureMemory(socket, ring.descriptor());
        const auto channels = startQueue(socket, ring);

        awaitCall(channels.call.readEnd.get());
        require(ring.usedIndex() == 1);
        require(observed->attempts() == 2);
        require(std::ranges::equal(
            memory.subspan(firstResponseOffset, 4),
            std::array<std::uint8_t, 4> {9, 8, 7, 6}));
        require(std::ranges::all_of(
            memory.subspan(secondResponseOffset, 4),
            [](std::uint8_t byte) { return byte == responseSentinel; }));
    });
}

/* Holds events for its one queue, like virtio-input's event queue, and
 * delivers each into a buffer the front end only lets it fill. */
class EventSourceDevice final : public FixtureDevice {
public:
    EventSourceDevice() : FixtureDevice("event source fixture", 1, true) {}

    void raise()
    {
        pending_.fetch_add(1, std::memory_order_relaxed);
        signalReadiness();
    }
    [[nodiscard]] uml::virtio::VhostUserQueueResult processQueue(
        std::uint32_t index,
        std::uint64_t,
        std::span<const std::uint8_t> request,
        std::size_t responseCapacity) override
    {
        require(index == 0);
        require(request.empty());
        require(responseCapacity == event.size());
        if (pending_.load(std::memory_order_relaxed) == 0)
            return {.action = uml::virtio::VhostUserQueueAction::retry};
        pending_.fetch_sub(1, std::memory_order_relaxed);
        delivered_.fetch_add(1, std::memory_order_relaxed);
        return {
            .action = uml::virtio::VhostUserQueueAction::complete,
            .response = {event.begin(), event.end()},
        };
    }
    void drainEventSource() override
    {
        FixtureDevice::drainEventSource();
        drained_.fetch_add(1, std::memory_order_release);
    }
    [[nodiscard]] unsigned delivered() const noexcept
    {
        return delivered_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] unsigned drained() const noexcept
    {
        return drained_.load(std::memory_order_acquire);
    }

    static constexpr std::array<std::uint8_t, 8> event {1, 0, 116, 0, 1, 0, 0, 0};

private:
    std::atomic_uint pending_ {};
    std::atomic_uint delivered_ {};
    std::atomic_uint drained_ {};
};

/* A suspended guest disables its rings. An event raised meanwhile must wait
 * in the device rather than come back as an empty used buffer, which a
 * virtio-input front end would read as the event that buffer held before;
 * once the ring is enabled again the event is delivered, once. */
void aDisabledRingKeepsTheBuffersTheDeviceFills()
{
    auto device = std::make_unique<EventSourceDevice>();
    auto* source = device.get();
    VhostUserServer server {std::move(device)};
    const SplitRing ring;
    const auto memory = ring.memory();

    constexpr std::size_t eventOffset = 0x300;
    constexpr std::uint8_t staleByte = 0x5a;
    const std::array descriptors {
        protocol::VirtqueueDescriptor {
            .address = SplitRing::guestBase + eventOffset,
            .length = EventSourceDevice::event.size(),
            .flags = protocol::descriptorWrite,
            .next = 0,
        },
    };
    constexpr std::array<std::uint16_t, 1> heads {0};
    ring.publish(descriptors, heads);
    std::memset(memory.data() + eventOffset, staleByte,
        EventSourceDevice::event.size());

    withServerConnection(server, [&](int socket) {
        negotiateProtocolFeatures(socket, protocol::protocolFeatureReplyAck);
        configureMemory(socket, ring.descriptor());
        const auto channels = startQueue(socket, ring, 0, false);

        source->raise();
        awaitCondition([&] { return source->drained() != 0; });
        require(source->drained() == 1);
        pollfd call {.fd = channels.call.readEnd.get(), .events = POLLIN};
        require(::poll(&call, 1, 200) == 0);
        require(ring.usedIndex() == 0);
        require(source->delivered() == 0);
        require(std::ranges::all_of(
            memory.subspan(eventOffset, EventSourceDevice::event.size()),
            [](std::uint8_t byte) { return byte == staleByte; }));

        const protocol::VringState enabled {.index = 0, .value = 1};
        sendRequestAndReadAcknowledgement(
            socket, protocol::VhostRequest::setVringEnable, bytesOf(enabled));
        awaitCall(channels.call.readEnd.get());
        require(ring.usedIndex() == 1);
        require(ring.usedElement(0).length == EventSourceDevice::event.size());
        require(std::ranges::equal(
            memory.subspan(eventOffset, EventSourceDevice::event.size()),
            EventSourceDevice::event));
        require(source->delivered() == 1);
    });
}

/* A driver's teardown disables its rings, sends GET_FEATURES to know that
 * the disables were handled, and frees the rings. What the guest then leaves
 * in that memory is no ring, and an event the device raises meanwhile must not
 * have the server read it as one. A ring that is enabled, or disabled with no
 * teardown behind it, as a suspended guest's is, is one the guest may still
 * use: it stays read, and its reserved flags stay refused. */
enum class RingStage { enabled, disabled, tornDown };

void reservedFlagsOnARing(RingStage stage)
{
    auto device = std::make_unique<EventSourceDevice>();
    auto* source = device.get();
    VhostUserServer server {std::move(device)};
    const SplitRing ring;
    const auto memory = ring.memory();

    withServerConnection(server, [&](int socket) {
        negotiateProtocolFeatures(socket, protocol::protocolFeatureReplyAck);
        configureMemory(socket, ring.descriptor());
        const auto channels = startQueue(socket, ring, 0, true);
        if (stage != RingStage::enabled) {
            const protocol::VringState disabled {.index = 0, .value = 0};
            sendRequestAndReadAcknowledgement(
                socket,
                protocol::VhostRequest::setVringEnable,
                bytesOf(disabled));
        }
        if (stage == RingStage::tornDown)
            (void)getFeatures(socket);

        // The page the guest freed and reused for something else.
        constexpr std::uint16_t reusedPage = 0xe000;
        std::memcpy(
            memory.data() + SplitRing::availableOffset,
            &reusedPage,
            sizeof(reusedPage));
        source->raise();
        awaitCondition([&] { return source->drained() != 0; });
        if (stage == RingStage::tornDown) {
            // A reply shows the pass over the rings is over, and the
            // connection is still served.
            (void)getFeatures(socket);
            require(ring.usedIndex() == 0);
        } else {
            waitForConnectionClose(socket);
        }
        require(channels.call.readEnd.get() >= 0);
    });
}

/* The kick of the next driver starts a retired ring again, laid out afresh,
 * and the event the device raised while it was retired reaches it. */
void aRetiredRingServesTheNextDriver()
{
    auto device = std::make_unique<EventSourceDevice>();
    auto* source = device.get();
    VhostUserServer server {std::move(device)};
    const SplitRing ring;
    const auto memory = ring.memory();

    constexpr std::size_t eventOffset = 0x300;
    const std::array descriptors {
        protocol::VirtqueueDescriptor {
            .address = SplitRing::guestBase + eventOffset,
            .length = EventSourceDevice::event.size(),
            .flags = protocol::descriptorWrite,
            .next = 0,
        },
    };
    constexpr std::array<std::uint16_t, 1> heads {0};

    withServerConnection(server, [&](int socket) {
        negotiateProtocolFeatures(socket, protocol::protocolFeatureReplyAck);
        configureMemory(socket, ring.descriptor());
        const auto first = startQueue(socket, ring, 0, true);
        const protocol::VringState disabled {.index = 0, .value = 0};
        sendRequestAndReadAcknowledgement(
            socket,
            protocol::VhostRequest::setVringEnable,
            bytesOf(disabled));
        (void)getFeatures(socket);

        constexpr std::uint16_t reusedPage = 0xe000;
        std::memcpy(
            memory.data() + SplitRing::availableOffset,
            &reusedPage,
            sizeof(reusedPage));
        source->raise();
        awaitCondition([&] { return source->drained() != 0; });
        (void)getFeatures(socket);
        require(source->delivered() == 0);

        std::memset(memory.data(), 0, SplitRing::size);
        ring.publish(descriptors, heads);
        const auto second = startQueue(socket, ring, 0, true);
        awaitCall(second.call.readEnd.get());
        require(ring.usedIndex() == 1);
        require(source->delivered() == 1);
        require(first.call.readEnd.get() >= 0);
    });
}

/* A device whose requests are one byte long and answered with that byte plus
 * 0xa0, or with that byte plus 0xd0 when the request is discarded. It records
 * the order in which it saw them, can be told to block inside a request, and
 * has an event source to raise. */
class OrderedRequestDevice final : public FixtureDevice {
public:
    OrderedRequestDevice(
        bool keepsRequestsOnDisabledRing,
        bool signalsReadiness,
        bool answersKicksBeforeRunning = false)
        : FixtureDevice("ordered request fixture", 1, signalsReadiness)
        , keeps_(keepsRequestsOnDisabledRing)
        , answersFirst_(answersKicksBeforeRunning)
    {
    }

    [[nodiscard]] bool keepsRequestsOnDisabledRing() const noexcept override
    {
        return keeps_;
    }
    [[nodiscard]] bool answersKicksBeforeRunning() const noexcept override
    {
        return answersFirst_;
    }
    [[nodiscard]] std::vector<std::uint8_t> discardedResponse(
        std::uint32_t index,
        std::span<const std::uint8_t> request) const override
    {
        require(index == 0);
        require(request.size() == 1);
        return {static_cast<std::uint8_t>(0xd0U + request.front())};
    }
    [[nodiscard]] uml::virtio::VhostUserQueueResult processQueue(
        std::uint32_t index,
        std::uint64_t,
        std::span<const std::uint8_t> request,
        std::size_t responseCapacity) override
    {
        require(index == 0);
        require(request.size() == 1);
        require(responseCapacity == 1);
        std::unique_lock lock(mutex_);
        calls_.push_back(request.front());
        changed_.notify_all();
        if (blockNext_) {
            blockNext_ = false;
            blocked_ = true;
            changed_.notify_all();
            changed_.wait(lock, [this] { return !blocked_; });
        }
        return {
            .action = uml::virtio::VhostUserQueueAction::complete,
            .response = {static_cast<std::uint8_t>(0xa0U + request.front())},
        };
    }
    void drainEventSource() override
    {
        FixtureDevice::drainEventSource();
        drained_.fetch_add(1, std::memory_order_release);
    }

    /* The request carrying `value` is the one this device answers while the
     * gate is held (0xb0 plus its byte), whatever else is waiting; with
     * `parks` it also takes what it does not answer out of the ring. */
    void answerWhileHeld(std::uint8_t value, bool parks, bool blocksLater = false)
    {
        answersHeld_ = value;
        parks_ = parks;
        blocks_ = blocksLater;
    }
    [[nodiscard]] HeldAnswer answerWhileHeld(
        std::uint32_t index,
        std::span<const std::uint8_t> request,
        std::size_t,
        const HeldAhead& ahead) override
    {
        require(index == 0);
        require(request.size() == 1);
        {
            std::lock_guard lock(mutex_);
            blockedAheadSeen_.push_back(ahead.fenced);
            noticesAtOffers_.push_back(holdsBegun());
        }
        if (answersHeld_ != 0 && request.front() == answersHeld_) {
            return {
                .answered = true,
                .response = {static_cast<std::uint8_t>(0xb0U + request.front())},
            };
        }
        return {.blocksLater = blocks_};
    }
    /* What the server said, for each request it offered while held, of the
     * requests that must not be overtaken: waiting ahead of it. */
    [[nodiscard]] std::vector<bool> blockedAheadSeen() const
    {
        std::lock_guard lock(mutex_);
        return blockedAheadSeen_;
    }
    void forgetBlockedAhead()
    {
        std::lock_guard lock(mutex_);
        blockedAheadSeen_.clear();
    }
    [[nodiscard]] bool parksRequestsWhileHeld() const noexcept override
    {
        return parks_;
    }
    /* The device asks to be told when the gate closes. */
    void wantsNotice(bool wanted) { wantsNotice_ = wanted; }
    [[nodiscard]] bool wantsHoldNotice() const noexcept override { return wantsNotice_; }
    [[nodiscard]] bool holdBegun(
        std::chrono::steady_clock::time_point deadline) noexcept override
    {
        holdsBegun_.fetch_add(1, std::memory_order_acq_rel);
        {
            std::lock_guard lock(mutex_);
            noticeDeadlines_.push_back(deadline);
        }
        const auto delay = noticeDelay_.load(std::memory_order_acquire);
        if (delay.count() != 0)
            std::this_thread::sleep_for(delay);
        return noticeSettles_.load(std::memory_order_acquire);
    }
    /* What the device reports to the closing: whether it settled what it had
     * in flight, and how long that takes it. */
    void noticeSettles(bool settles) { noticeSettles_.store(settles, std::memory_order_release); }
    void noticeTakes(std::chrono::milliseconds delay) { noticeDelay_.store(delay, std::memory_order_release); }
    [[nodiscard]] std::vector<std::chrono::steady_clock::time_point> noticeDeadlines() const
    {
        std::lock_guard lock(mutex_);
        return noticeDeadlines_;
    }
    [[nodiscard]] unsigned holdsBegun() const noexcept
    {
        return holdsBegun_.load(std::memory_order_acquire);
    }
    /* How many closings the device had been told of at each request it was
     * offered while held. */
    [[nodiscard]] std::vector<unsigned> noticesAtOffers() const
    {
        std::lock_guard lock(mutex_);
        return noticesAtOffers_;
    }
    /* A parked request is one the device owes an answer, as the GPU's are:
     * a disable of the ring does not reset the device under it. */
    [[nodiscard]] bool keepsDeferredRequestsWhileDisabled() const noexcept override
    {
        return parks_;
    }

    void raise() const { signalReadiness(); }
    [[nodiscard]] unsigned drained() const noexcept
    {
        return drained_.load(std::memory_order_acquire);
    }
    void blockNextRequest()
    {
        std::lock_guard lock(mutex_);
        blockNext_ = true;
    }
    /* Returns once a request is blocked inside the device. */
    void awaitBlocked()
    {
        std::unique_lock lock(mutex_);
        require(changed_.wait_for(
            lock, std::chrono::seconds {2}, [this] { return blocked_; }));
    }
    void unblock()
    {
        {
            std::lock_guard lock(mutex_);
            blocked_ = false;
        }
        changed_.notify_all();
    }
    [[nodiscard]] std::vector<std::uint8_t> calls() const
    {
        std::lock_guard lock(mutex_);
        return calls_;
    }

    /* The device's next reset does not return until unblockReset(): the
     * teardown of a connection, or a reset of the owner, is then running on the
     * server's thread for as long as a test wants it to. */
    void blockNextReset()
    {
        std::lock_guard lock(mutex_);
        blockReset_ = true;
    }
    void awaitResetBlocked()
    {
        std::unique_lock lock(mutex_);
        require(changed_.wait_for(
            lock, std::chrono::seconds {5}, [this] { return resetBlocked_; }),
            "the device was never reset");
    }
    void unblockReset()
    {
        {
            std::lock_guard lock(mutex_);
            resetBlocked_ = false;
        }
        changed_.notify_all();
    }
    void reset() noexcept override
    {
        std::unique_lock lock(mutex_);
        if (!blockReset_)
            return;
        blockReset_ = false;
        resetBlocked_ = true;
        changed_.notify_all();
        changed_.wait(lock, [this] { return !resetBlocked_; });
    }

private:
    bool keeps_;
    bool answersFirst_;
    bool blockReset_ {};
    bool resetBlocked_ {};
    std::uint8_t answersHeld_ {};
    bool parks_ {};
    bool blocks_ {};
    std::vector<bool> blockedAheadSeen_;
    std::vector<unsigned> noticesAtOffers_;
    bool wantsNotice_ {};
    std::atomic_uint holdsBegun_ {};
    std::atomic_bool noticeSettles_ {true};
    std::atomic<std::chrono::milliseconds> noticeDelay_ {std::chrono::milliseconds {0}};
    std::vector<std::chrono::steady_clock::time_point> noticeDeadlines_;
    mutable std::mutex mutex_;
    std::condition_variable changed_;
    std::vector<std::uint8_t> calls_;
    bool blockNext_ {};
    bool blocked_ {};
    std::atomic_uint drained_ {};
};

/* A ring with `count` requests queued, request i carrying the byte i + 1. */
class OrderedRequestRing {
public:
    static constexpr std::size_t requestOffset = 0x300;
    static constexpr std::size_t responseOffset = 0x400;

    explicit OrderedRequestRing(std::uint16_t count)
        : count_(count)
    {
        for (std::uint16_t request = 0; request < count; ++request)
            append(request);
    }

    /* Queues the request carrying byte `value`, after those already queued. */
    void append(std::uint16_t value)
    {
        const std::uint16_t index = published_;
        const std::uint16_t first = static_cast<std::uint16_t>(2U * index);
        const auto descriptors = requestChain(
            requestOffset + index, 1, responseOffset + index, 1, first);
        std::memcpy(
            ring_.memory().data() + SplitRing::descriptorOffset +
                first * sizeof(protocol::VirtqueueDescriptor),
            descriptors.data(),
            descriptors.size() * sizeof(protocol::VirtqueueDescriptor));
        ring_.memory()[requestOffset + index] =
            static_cast<std::uint8_t>(value + 1U);
        ring_.memory()[responseOffset + index] = 0;
        const std::array<std::uint16_t, 1> head {first};
        ring_.writeHeads(head, index);
        ++published_;
        ring_.setAvailableIndex(published_);
    }

    [[nodiscard]] const SplitRing& ring() const noexcept { return ring_; }
    [[nodiscard]] std::uint16_t count() const noexcept { return count_; }
    /* Requires the used ring to hold every request in order, each answered
     * with the byte the device derives from it. */
    void requireAnswered(std::uint16_t answered) const
    {
        require(ring_.usedIndex() == answered);
        for (std::uint16_t request = 0; request < answered; ++request) {
            require(ring_.usedElement(request).id == 2U * request);
            require(ring_.usedElement(request).length == 1);
            require(ring_.memory()[responseOffset + request] ==
                0xa0U + request + 1U);
        }
    }

    /* Requires the used ring to hold `discarded` requests in order, each
     * completed with the byte the device derives for a request it did not
     * run. */
    void requireDiscarded(std::uint16_t discarded) const
    {
        require(ring_.usedIndex() == discarded);
        for (std::uint16_t request = 0; request < discarded; ++request) {
            require(ring_.usedElement(request).id == 2U * request);
            require(ring_.usedElement(request).length == 1);
            require(ring_.memory()[responseOffset + request] ==
                0xd0U + request + 1U);
        }
    }

private:
    SplitRing ring_;
    std::uint16_t count_;
    std::uint16_t published_ {};
};

[[nodiscard]] bool nothingRuns(
    const OrderedRequestRing& requests,
    const OrderedRequestDevice& device,
    int callRead)
{
    pollfd call {.fd = callRead, .events = POLLIN};
    return ::poll(&call, 1, 200) == 0 && requests.ring().usedIndex() == 0 &&
        device.calls().empty();
}

/* Starts queue 0 of `requests` for in-band kicks, with a call pipe. */
struct InbandQueue {
    SocketPair backend;
    Pipe call;
};

/* Starts queue 0 of `requests` with in-band kicks and a call pipe. */
[[nodiscard]] InbandQueue startInbandQueue(
    int socket,
    const OrderedRequestRing& requests)
{
    InbandQueue started {
        .backend = openBackendChannel(
            socket,
            protocol::protocolFeatureInbandNotifications |
                protocol::protocolFeatureSlaveRequest |
                protocol::protocolFeatureReplyAck),
        .call = makePipe(),
    };
    configureMemory(socket, requests.ring().descriptor());
    configureQueue(socket, requests.ring(), 0);
    constexpr std::uint64_t queue = 0;
    const std::array callDescriptors {started.call.writeEnd.get()};
    sendRequestAndReadAcknowledgement(
        socket,
        protocol::VhostRequest::setVringCall,
        bytesOf(queue),
        callDescriptors);
    return started;
}

[[nodiscard]] bool replyWaiting(int socket, int timeoutMilliseconds)
{
    pollfd reply {.fd = socket, .events = POLLIN};
    return ::poll(&reply, 1, timeoutMilliseconds) == 1;
}

/* An in-band kick to a device that answers kicks first is answered while the
 * device still runs the queue. The guest is told not to kick meanwhile, and a
 * request it queues then runs without a kick, after which kicks are wanted
 * again. */
void answeredKickRunsAfterItsReply()
{
    auto device = std::make_unique<OrderedRequestDevice>(false, false, true);
    auto* recorder = device.get();
    VhostUserServer server {std::move(device)};
    OrderedRequestRing requests {1};

    withServerConnection(server, [&](int socket) {
        const auto queue = startInbandQueue(socket, requests);
        recorder->blockNextRequest();
        const protocol::VringState kick {.index = 0, .value = 0};
        sendRequest(socket, protocol::VhostRequest::vringKick, bytesOf(kick));
        recorder->awaitBlocked();
        require(replyWaiting(socket, 2000));
        readAcknowledgement(socket, protocol::VhostRequest::vringKick);
        require(requests.ring().usedFlags() ==
            protocol::usedSuppressNotification);

        requests.append(1);
        recorder->unblock();
        awaitCondition([&] { return requests.ring().usedIndex() == 2; });
        requests.requireAnswered(2);
        require(std::ranges::equal(
            recorder->calls(), std::array<std::uint8_t, 2> {1, 2}));
        awaitCondition([&] { return requests.ring().usedFlags() == 0; });
        (void)getFeatures(socket);
    });
}

/* Any other device answers an in-band kick only once the queue has run, and
 * never tells the guest not to kick. */
void unansweredKickWaitsForTheQueue()
{
    auto device = std::make_unique<OrderedRequestDevice>(false, false);
    auto* recorder = device.get();
    VhostUserServer server {std::move(device)};
    const OrderedRequestRing requests {1};

    withServerConnection(server, [&](int socket) {
        const auto queue = startInbandQueue(socket, requests);
        recorder->blockNextRequest();
        const protocol::VringState kick {.index = 0, .value = 0};
        sendRequest(socket, protocol::VhostRequest::vringKick, bytesOf(kick));
        recorder->awaitBlocked();
        require(!replyWaiting(socket, 200));
        require(requests.ring().usedFlags() == 0);
        recorder->unblock();
        readAcknowledgement(socket, protocol::VhostRequest::vringKick);
        requests.requireAnswered(1);
    });
}

/* An in-band kick that asks for no acknowledgement runs the queue and gets no
 * reply, so the next reply on the socket is the next request's. */
void kickWithoutAcknowledgementRunsTheQueue()
{
    for (const bool answersFirst : {false, true}) {
        auto device =
            std::make_unique<OrderedRequestDevice>(false, false, answersFirst);
        auto* recorder = device.get();
        VhostUserServer server {std::move(device)};
        const OrderedRequestRing requests {1};

        withServerConnection(server, [&](int socket) {
            const auto queue = startInbandQueue(socket, requests);
            const protocol::VringState kick {.index = 0, .value = 0};
            sendRequest(
                socket,
                protocol::VhostRequest::vringKick,
                bytesOf(kick),
                {},
                false);
            awaitCondition([&] { return requests.ring().usedIndex() == 1; });
            requests.requireAnswered(1);
            require(std::ranges::equal(
                recorder->calls(), std::array<std::uint8_t, 1> {1}));
            require(!replyWaiting(socket, 200));
            (void)getFeatures(socket);
        });
    }
}

/* A closed gate keeps every request in its ring, and opening it runs them in
 * the order they were queued, each once. The server is idle in poll when the
 * gate opens, with no kick to follow, so the open itself must wake it. */
void heldRequestsRunInOrderAfterRelease()
{
    auto device = std::make_unique<OrderedRequestDevice>(false, false);
    const auto* recorder = device.get();
    const auto gate = std::make_shared<RequestGate>();
    VhostUserServer server {std::move(device)};
    server.setRequestGate(gate);
    const OrderedRequestRing requests {3};
    require(gate->hold(std::chrono::milliseconds {100}));

    withServerConnection(server, [&](int socket) {
        negotiateProtocolFeatures(socket, protocol::protocolFeatureReplyAck);
        configureMemory(socket, requests.ring().descriptor());
        const auto channels = startQueue(socket, requests.ring());
        writeKick(channels.kick);
        require(nothingRuns(requests, *recorder, channels.call.readEnd.get()));

        gate->release();
        awaitCall(channels.call.readEnd.get());
        requests.requireAnswered(3);
        require(std::ranges::equal(
            recorder->calls(), std::array<std::uint8_t, 3> {1, 2, 3}));
    });
}

/* A device that does not park keeps a request it does not answer in its
 * ring with everything behind it, as the server always has: the second
 * request, which the device would answer while held, waits behind the first,
 * and all run in order when the gate opens. Every other vhost-user device is
 * this one.
 * Mutant: the server parks what a device does not answer, whatever the
 * device says. */
void aDeviceThatDoesNotParkLeavesEveryRequestBehindAWaitingOne()
{
    auto device = std::make_unique<OrderedRequestDevice>(false, false);
    const auto* recorder = device.get();
    device->answerWhileHeld(2, false);
    const auto gate = std::make_shared<RequestGate>();
    VhostUserServer server {std::move(device)};
    server.setRequestGate(gate);
    const OrderedRequestRing requests {3};
    require(gate->hold(std::chrono::milliseconds {100}));

    withServerConnection(server, [&](int socket) {
        negotiateProtocolFeatures(socket, protocol::protocolFeatureReplyAck);
        configureMemory(socket, requests.ring().descriptor());
        const auto channels = startQueue(socket, requests.ring());
        writeKick(channels.kick);
        require(nothingRuns(requests, *recorder, channels.call.readEnd.get()));

        gate->release();
        awaitCall(channels.call.readEnd.get());
        requests.requireAnswered(3);
        require(std::ranges::equal(
            recorder->calls(), std::array<std::uint8_t, 3> {1, 2, 3}));
    });
}

/* A device that parks has the requests behind a waiting one offered to it:
 * the second is answered while the gate is held, ahead of the first and the
 * third, which run, in order, when it opens.
 * Mutant: the server leaves a parked request in its ring. */
void aDeviceThatParksIsAnsweredBehindAWaitingRequest()
{
    auto device = std::make_unique<OrderedRequestDevice>(true, false);
    const auto* recorder = device.get();
    device->answerWhileHeld(2, true);
    const auto gate = std::make_shared<RequestGate>();
    VhostUserServer server {std::move(device)};
    server.setRequestGate(gate);
    const OrderedRequestRing requests {3};
    require(gate->hold(std::chrono::milliseconds {100}));

    withServerConnection(server, [&](int socket) {
        negotiateProtocolFeatures(socket, protocol::protocolFeatureReplyAck);
        configureMemory(socket, requests.ring().descriptor());
        const auto channels = startQueue(socket, requests.ring());
        writeKick(channels.kick);
        awaitCall(channels.call.readEnd.get());
        require(requests.ring().usedIndex() == 1 && recorder->calls().empty(),
                "the request behind the waiting one was not answered alone");
        require(requests.ring().usedElement(0).id == 2U &&
                    requests.ring().memory()[OrderedRequestRing::responseOffset + 1U] == 0xb2U,
                "the request answered while held is not the second");

        gate->release();
        awaitCondition([&] { return requests.ring().usedIndex() == 3; });
        require(std::ranges::equal(recorder->calls(), std::array<std::uint8_t, 2> {1, 3}));
        require(requests.ring().usedElement(1).id == 0U && requests.ring().usedElement(2).id == 4U,
                "the parked requests did not run in the order they came");
    });
}

/* Four requests arrive while the gate is held, a device that parks answers
 * the second and parks the others; `body` then does what a row tests with the
 * rings and the gate. The used ring holds the second request's answer first,
 * and the others have not run. */
template<typename Body>
void withAParkedList(Body&& body, bool blocksLater = false)
{
    auto device = std::make_unique<OrderedRequestDevice>(true, false);
    auto* recorder = device.get();
    device->answerWhileHeld(2, true, blocksLater);
    const auto gate = std::make_shared<RequestGate>();
    VhostUserServer server {std::move(device)};
    server.setRequestGate(gate);
    const OrderedRequestRing requests {4};
    require(gate->hold(std::chrono::milliseconds {100}));

    withServerConnection(server, [&](int socket) {
        negotiateProtocolFeatures(socket, protocol::protocolFeatureReplyAck);
        configureMemory(socket, requests.ring().descriptor());
        const auto channels = startQueue(socket, requests.ring());
        writeKick(channels.kick);
        awaitCall(channels.call.readEnd.get());
        require(requests.ring().usedIndex() == 1 && recorder->calls().empty(),
                "the second request was not answered alone");
        body(socket, channels, requests, *recorder, *gate);
    });
}

/* What the used ring of `requests` holds at `position`: the head of the
 * request, and the byte it was answered with. */
void requireUsed(
    const OrderedRequestRing& requests,
    std::uint16_t position,
    std::uint16_t request,
    std::uint8_t answer)
{
    require(requests.ring().usedElement(position).id == 2U * request,
            "the used ring holds another request than the expected one");
    require(requests.ring().memory()[OrderedRequestRing::responseOffset + request] == answer,
            "the request was answered with another byte than the expected one");
}

/* The gate opens, and closes again while the first parked request runs: the
 * rest of the parked list stays parked, in its order, and runs when the gate
 * opens again, each request once.
 * Mutant: the server runs the parked list to its end although the gate closed
 * again, or drops what it has not run. */
void aGateThatClosesAgainKeepsTheRestOfTheParkedList()
{
    withAParkedList([](int, const auto& channels, const OrderedRequestRing& requests,
                       OrderedRequestDevice& recorder, RequestGate& gate) {
        recorder.blockNextRequest();
        gate.release();
        recorder.awaitBlocked();
        /* Closed, with a request inside the device: not yet quiet. */
        require(!gate.hold(std::chrono::milliseconds {50}));
        recorder.unblock();
        require(gate.hold(std::chrono::seconds {2}));
        awaitCall(channels.call.readEnd.get());
        require(std::ranges::equal(recorder.calls(), std::array<std::uint8_t, 1> {1}));
        pollfd call {.fd = channels.call.readEnd.get(), .events = POLLIN};
        require(::poll(&call, 1, 200) == 0);
        require(requests.ring().usedIndex() == 2 && recorder.calls().size() == 1,
                "the parked list ran on after the gate closed again");

        gate.release();
        awaitCondition([&] { return requests.ring().usedIndex() == 4; });
        require(std::ranges::equal(recorder.calls(), std::array<std::uint8_t, 3> {1, 3, 4}));
        requireUsed(requests, 0, 1, 0xb2U);
        requireUsed(requests, 1, 0, 0xa1U);
        requireUsed(requests, 2, 2, 0xa3U);
        requireUsed(requests, 3, 3, 0xa4U);
    });
}

/* A gate that discards completes the parked requests, in the order they came,
 * each once with the answer for a request that did not run, and the device
 * runs none of them; opening the gate afterwards completes nothing again.
 * Mutant: the discarded requests are completed twice, or run. */
void aDiscardingGateCompletesTheParkedListOnce()
{
    withAParkedList([](int, const auto& channels, const OrderedRequestRing& requests,
                       OrderedRequestDevice& recorder, RequestGate& gate) {
        require(gate.discard());
        awaitCall(channels.call.readEnd.get());
        awaitCondition([&] { return requests.ring().usedIndex() == 4; });
        requireUsed(requests, 0, 1, 0xb2U);
        requireUsed(requests, 1, 0, 0xd1U);
        requireUsed(requests, 2, 2, 0xd3U);
        requireUsed(requests, 3, 3, 0xd4U);
        require(recorder.calls().empty());

        gate.release();
        pollfd call {.fd = channels.call.readEnd.get(), .events = POLLIN};
        (void)::poll(&call, 1, 200);
        require(requests.ring().usedIndex() == 4 && recorder.calls().empty(),
                "a discarded request completed again, or ran, when the gate opened");
    });
}

/* The guest's suspend disables the ring while requests are parked, and
 * enabling it again changes nothing while the gate is closed: the parked
 * requests are not completed, not run and not lost, and run in their order
 * once the gate is open and the ring enabled, also when the gate opens first.
 * Mutant: a disabled ring completes the parked requests empty, or the parked
 * list runs on a disabled ring. */
void aDisabledRingKeepsTheParkedListUntilItIsEnabled()
{
    withAParkedList([](int socket, const auto& channels, const OrderedRequestRing& requests,
                       OrderedRequestDevice& recorder, RequestGate& gate) {
        const protocol::VringState disabled {.index = 0, .value = 0};
        sendRequestAndReadAcknowledgement(
            socket, protocol::VhostRequest::setVringEnable, bytesOf(disabled));
        writeKick(channels.kick);
        sendRequestAndReadAcknowledgement(
            socket, protocol::VhostRequest::setVringEnable, bytesOf(disabled));
        pollfd call {.fd = channels.call.readEnd.get(), .events = POLLIN};
        require(::poll(&call, 1, 200) == 0 && requests.ring().usedIndex() == 1 &&
                    recorder.calls().empty(),
                "a disabled ring completed or ran a parked request");

        /* The gate opens while the ring is disabled: the parked requests wait
         * for the ring, whatever they were doing there. */
        gate.release();
        require(::poll(&call, 1, 200) == 0 && requests.ring().usedIndex() == 1 &&
                    recorder.calls().empty(),
                "the parked list ran on a disabled ring");

        const protocol::VringState enabled {.index = 0, .value = 1};
        sendRequestAndReadAcknowledgement(
            socket, protocol::VhostRequest::setVringEnable, bytesOf(enabled));
        awaitCondition([&] { return requests.ring().usedIndex() == 4; });
        require(std::ranges::equal(recorder.calls(), std::array<std::uint8_t, 3> {1, 3, 4}));
        requireUsed(requests, 1, 0, 0xa1U);
        requireUsed(requests, 2, 2, 0xa3U);
        requireUsed(requests, 3, 3, 0xa4U);
    });
}

/* The front-end stops the ring (GET_VRING_BASE) with requests parked: they are
 * the driver's no more, so they are neither completed nor run when the gate
 * opens.
 * Mutant: the parked list outlives the stopped ring. */
void aStoppedRingDropsTheParkedList()
{
    withAParkedList([](int socket, const auto& channels, const OrderedRequestRing& requests,
                       OrderedRequestDevice& recorder, RequestGate& gate) {
        const protocol::VringState state {.index = 0, .value = 0};
        sendRequest(socket, protocol::VhostRequest::getVringBase, bytesOf(state), {}, false);
        (void)readValueReply<protocol::VringState>(socket, protocol::VhostRequest::getVringBase);

        gate.release();
        pollfd call {.fd = channels.call.readEnd.get(), .events = POLLIN};
        require(::poll(&call, 1, 300) == 0 && requests.ring().usedIndex() == 1 &&
                    recorder.calls().empty(),
                "a request parked on a stopped ring was completed or run");
    });
}

/* A gate that discards while the ring is disabled leaves the parked requests
 * of that ring alone, as it does the requests still in a disabled ring, and
 * completes them, discarded and not run, when the ring is enabled.
 * Mutant: the discard completes, or forgets, the requests of a disabled ring. */
void aDiscardingGateLeavesTheParkedListOfADisabledRingAlone()
{
    withAParkedList([](int socket, const auto& channels, const OrderedRequestRing& requests,
                       OrderedRequestDevice& recorder, RequestGate& gate) {
        const protocol::VringState disabled {.index = 0, .value = 0};
        sendRequestAndReadAcknowledgement(
            socket, protocol::VhostRequest::setVringEnable, bytesOf(disabled));
        require(gate.discard());
        pollfd call {.fd = channels.call.readEnd.get(), .events = POLLIN};
        require(::poll(&call, 1, 300) == 0 && requests.ring().usedIndex() == 1,
                "the discard completed the parked requests of a disabled ring");

        const protocol::VringState enabled {.index = 0, .value = 1};
        sendRequestAndReadAcknowledgement(
            socket, protocol::VhostRequest::setVringEnable, bytesOf(enabled));
        awaitCondition([&] { return requests.ring().usedIndex() == 4; });
        requireUsed(requests, 1, 0, 0xd1U);
        requireUsed(requests, 2, 2, 0xd3U);
        requireUsed(requests, 3, 3, 0xd4U);
        require(recorder.calls().empty());
    });
}

/* A ring the front-end stopped and started again begins with no parked
 * request: what the server tells the device of the requests that wait ahead
 * of one does not outlive them.
 * Mutant: the count of the waiting requests that block the later ones is kept
 * across the stop. */
void aRestartedRingHasNoParkedListBehindIt()
{
    withAParkedList([](int socket, const auto&, const OrderedRequestRing& requests,
                       OrderedRequestDevice& recorder, RequestGate&) {
        /* The first request is parked and blocks the later ones: the offers
         * that followed it were told so, and it was not offered itself. */
        const auto seen = recorder.blockedAheadSeen();
        require(seen.size() >= 4 && !seen[0] && seen[1] && seen[2],
                "the server did not tell the device of a waiting request ahead");

        const protocol::VringState state {.index = 0, .value = 0};
        sendRequest(socket, protocol::VhostRequest::getVringBase, bytesOf(state), {}, false);
        (void)readValueReply<protocol::VringState>(socket, protocol::VhostRequest::getVringBase);
        recorder.forgetBlockedAhead();
        /* The front-end starts the ring at its first request again. */
        sendRequestAndReadAcknowledgement(
            socket, protocol::VhostRequest::setVringBase, bytesOf(state));
        const auto restarted = startQueue(socket, requests.ring());
        writeKick(restarted.kick);
        awaitCondition([&] { return !recorder.blockedAheadSeen().empty(); });
        require(!recorder.blockedAheadSeen().front(),
                "a request waiting before the ring was stopped still blocks the ones after it");
    }, true);
}

/* The gate wakes the server at a closing only when the device asked to be
 * told of it, and counts every closing from open, whoever asked, whatever
 * the gate did between.
 * Mutant: the gate wakes the server at every closing, or at none. */
void aGateWakesTheServerAtAClosingOnlyWhenAsked()
{
    RequestGate gate;
    const auto wakes = [&] {
        pollfd wake {.fd = gate.wakeDescriptor(), .events = POLLIN};
        const bool readable = ::poll(&wake, 1, 50) == 1;
        gate.acknowledgeWake();
        return readable;
    };
    require(gate.holds() == 0 && !wakes());
    require(gate.hold(std::chrono::milliseconds {10}));
    require(gate.holds() == 1 && !wakes(), "an unasked gate woke the server at a closing");
    gate.release();
    require(wakes());

    gate.noticeHolds(true);
    require(gate.hold(std::chrono::milliseconds {10}));
    require(gate.holds() == 2 && wakes(), "the gate did not wake the server at a closing");
    /* A closed gate closed again is not a closing, and neither is its
     * discarding or its return to a hold. */
    require(gate.hold(std::chrono::milliseconds {10}));
    require(gate.discard());
    gate.acknowledgeWake();
    gate.returnToHold();
    require(gate.holds() == 2 && !wakes());
    gate.release();
    gate.acknowledgeWake();

    const auto quiet = gate.holdWhenQuiet(
        std::chrono::milliseconds {0},
        RequestGate::Clock::now() + std::chrono::seconds {1},
        std::chrono::milliseconds {10});
    require(quiet.outcome == RequestGate::Quiet::idle);
    require(gate.holds() == 3 && wakes(), "a closing that waited for quiet did not wake the server");
    const auto again = gate.holdWhenQuiet(
        std::chrono::milliseconds {0},
        RequestGate::Clock::now() + std::chrono::seconds {1},
        std::chrono::milliseconds {10});
    require(again.outcome == RequestGate::Quiet::alreadyHeld && gate.holds() == 3 && !wakes());
}

/* A device that asks is told of each closing, once, on the server's thread,
 * with no request to prompt it, and before it is offered any request while
 * the gate is held. A device that does not ask is never told, and its gate does
 * not wake the server, so that it behaves as it always has.
 * Mutant: the server tells the device of every closing, asked or not, or only
 * when a request arrives, or twice for one closing. */
void aDeviceIsToldOfEachClosingOnlyWhenItAsks()
{
    for (const bool asks : {false, true}) {
        auto device = std::make_unique<OrderedRequestDevice>(true, false);
        auto* recorder = device.get();
        device->wantsNotice(asks);
        device->answerWhileHeld(2, true);
        const auto gate = std::make_shared<RequestGate>();
        VhostUserServer server {std::move(device)};
        server.setRequestGate(gate);
        OrderedRequestRing requests {0};

        withServerConnection(server, [&](int socket) {
            negotiateProtocolFeatures(socket, protocol::protocolFeatureReplyAck);
            configureMemory(socket, requests.ring().descriptor());
            const auto channels = startQueue(socket, requests.ring());
            /* The first closing, with the guest idle. */
            require(gate->hold(std::chrono::milliseconds {100}));
            if (asks)
                awaitCondition([&] { return recorder->holdsBegun() == 1; });
            else
                std::this_thread::sleep_for(std::chrono::milliseconds {200});
            require(recorder->holdsBegun() == (asks ? 1U : 0U),
                    "the device was told of a closing it did not ask for, or not told of the one it did");
            /* Closing a closed gate, and discarding it, are no new closing. */
            require(gate->hold(std::chrono::milliseconds {100}));
            requests.append(0);
            requests.append(1);
            writeKick(channels.kick);
            awaitCall(channels.call.readEnd.get());
            require(requests.ring().usedIndex() == 1);
            require(recorder->holdsBegun() == (asks ? 1U : 0U));
            require(recorder->noticesAtOffers().front() == (asks ? 1U : 0U),
                    "a request was offered before the device was told of the closing");
            require(gate->discard());
            gate->release();
            awaitCondition([&] { return requests.ring().usedIndex() == 2; });

            /* A second closing is told again. */
            require(gate->hold(std::chrono::milliseconds {100}));
            if (asks)
                awaitCondition([&] { return recorder->holdsBegun() == 2; });
            else
                std::this_thread::sleep_for(std::chrono::milliseconds {200});
            require(recorder->holdsBegun() == (asks ? 2U : 0U));
            gate->release();
        });
    }
}

/* A closing the device asked to be told of is not done until the device has
 * settled what it had in flight, on the server's thread, within the hold's
 * budget: the hold returns when the device says so, false when it says it
 * could not, and false at the budget when it is still at it. The device is
 * given the hold's own deadline.
 * Mutant: the gate counts a closing done once no call is running, or the
 * server does not report what the device said, or gives it no deadline. */
void aHoldWaitsForTheDevicesNotice()
{
    auto device = std::make_unique<OrderedRequestDevice>(true, false);
    auto* recorder = device.get();
    device->wantsNotice(true);
    const auto gate = std::make_shared<RequestGate>();
    VhostUserServer server {std::move(device)};
    server.setRequestGate(gate);
    OrderedRequestRing requests {0};

    withServerConnection(server, [&](int socket) {
        negotiateProtocolFeatures(socket, protocol::protocolFeatureReplyAck);
        configureMemory(socket, requests.ring().descriptor());
        const auto channels = startQueue(socket, requests.ring());
        (void)channels;

        /* The device takes its time, and the hold waits for it. */
        recorder->noticeTakes(std::chrono::milliseconds {200});
        auto began = std::chrono::steady_clock::now();
        require(gate->hold(std::chrono::seconds {20}),
                "the hold gave up on a device that settled");
        require(std::chrono::steady_clock::now() - began >= std::chrono::milliseconds {190},
                "the hold was done before the device had settled");
        require(recorder->holdsBegun() == 1);
        {
            const auto deadlines = recorder->noticeDeadlines();
            require(deadlines.size() == 1 && deadlines.front() > began &&
                        deadlines.front() <= began + std::chrono::seconds {21},
                    "the device was not given the hold's deadline");
        }
        gate->release();

        /* A device that could not settle makes the hold say so. */
        recorder->noticeTakes(std::chrono::milliseconds {0});
        recorder->noticeSettles(false);
        require(!gate->hold(std::chrono::seconds {20}),
                "a device that could not settle was taken for settled");
        require(recorder->holdsBegun() == 2);
        gate->release();

        /* One still at it when the budget ends. */
        recorder->noticeSettles(true);
        recorder->noticeTakes(std::chrono::milliseconds {600});
        began = std::chrono::steady_clock::now();
        require(!gate->hold(std::chrono::milliseconds {100}),
                "a hold was done while the device was still settling");
        require(std::chrono::steady_clock::now() - began < std::chrono::milliseconds {550},
                "the hold waited past its budget");
        awaitCondition([&] { return recorder->holdsBegun() == 3; });
        gate->release();
        /* Its late answer, after the release, is no answer to the next closing:
         * the hold that follows waits for the device's own. */
        recorder->noticeTakes(std::chrono::milliseconds {400});
        began = std::chrono::steady_clock::now();
        require(gate->hold(std::chrono::seconds {20}));
        require(std::chrono::steady_clock::now() - began >= std::chrono::milliseconds {750},
                "a late notice of an earlier closing settled the next");
        require(recorder->holdsBegun() == 4);
        gate->release();
    });
}

/* A closing that found no connection to tell (between the gate's setup and
 * the first connection, or between two connections) was answered quiet at
 * once, and the connection that begins afterwards does not run the device's
 * work for it: the server counts the closings from where it begins to serve.
 * A closing of the served connection is told as ever.
 * Mutant: the server counts from the last closing it saw (or from the gate's
 * setup), so it tells the device of a closing that was answered already. */
void aClosingThatFoundNoConnectionIsNotNoticedLater()
{
    auto device = std::make_unique<OrderedRequestDevice>(true, false);
    auto* recorder = device.get();
    device->wantsNotice(true);
    const auto gate = std::make_shared<RequestGate>();
    VhostUserServer server {std::move(device)};
    server.setRequestGate(gate);
    OrderedRequestRing requests {0};

    require(gate->hold(std::chrono::seconds {20}), "a gate nobody serves waited for the device");
    withServerConnection(server, [&](int socket) {
        negotiateProtocolFeatures(socket, protocol::protocolFeatureReplyAck);
        configureMemory(socket, requests.ring().descriptor());
        const auto channels = startQueue(socket, requests.ring());
        (void)channels;
        std::this_thread::sleep_for(std::chrono::milliseconds {300});
        require(recorder->holdsBegun() == 0,
                "a closing answered before the connection began was noticed after it did");
        gate->release();
        require(gate->hold(std::chrono::seconds {20}));
        require(recorder->holdsBegun() == 1, "a closing of the served connection was not noticed");
        gate->release();
    });

    require(gate->hold(std::chrono::seconds {20}), "a gate nobody serves waited for the device");
    withServerConnection(server, [&](int socket) {
        negotiateProtocolFeatures(socket, protocol::protocolFeatureReplyAck);
        configureMemory(socket, requests.ring().descriptor());
        const auto channels = startQueue(socket, requests.ring());
        (void)channels;
        std::this_thread::sleep_for(std::chrono::milliseconds {300});
        require(recorder->holdsBegun() == 1,
                "a closing between two connections was noticed by the second");
        gate->release();
    });
}

/* A closing that lands while the connection is being torn down is not answered
 * before the device's reset has ended: the reset is what settles whatever the
 * device had in flight, and it runs on the server's thread after the loop
 * ended. The server tells the device nothing of it (nobody reads the gate any
 * more), and the hold returns once the reset has.
 * Mutant: the gate stops waiting for a notice when the loop ends, before the
 * reset runs. */
void aClosingDuringTheTeardownWaitsForTheDevicesReset()
{
    auto device = std::make_unique<OrderedRequestDevice>(true, false);
    auto* recorder = device.get();
    device->wantsNotice(true);
    const auto gate = std::make_shared<RequestGate>();
    VhostUserServer server {std::move(device)};
    server.setRequestGate(gate);
    OrderedRequestRing requests {0};

    std::atomic<bool> answered {false};
    std::atomic<bool> answeredDuringReset {false};
    std::atomic<bool> result {false};
    std::thread holder;
    std::thread controller;
    withServerConnection(server, [&](int socket) {
        negotiateProtocolFeatures(socket, protocol::protocolFeatureReplyAck);
        configureMemory(socket, requests.ring().descriptor());
        const auto channels = startQueue(socket, requests.ring());
        (void)channels;
        recorder->blockNextReset();
        holder = std::thread([&] {
            recorder->awaitResetBlocked();
            result = gate->hold(std::chrono::seconds {20});
            answered = true;
        });
        controller = std::thread([&] {
            recorder->awaitResetBlocked();
            std::this_thread::sleep_for(std::chrono::milliseconds {300});
            answeredDuringReset = answered.load();
            recorder->unblockReset();
        });
    });
    holder.join();
    controller.join();
    require(!answeredDuringReset,
            "a closing during the teardown was answered while the device's reset was running");
    require(result, "a closing during the teardown was not answered once the reset had ended");
    require(recorder->holdsBegun() == 0, "the device was told of a closing during the teardown");
    gate->release();
}

/* A closing that lands while the device is being reset in the middle of a
 * connection waits for the device's notice, which the server gives once the
 * reset has ended and it reads the gate again.
 * Mutant: the closing is answered while the reset runs, or never told to the
 * device afterwards. */
void aClosingDuringAResetWaitsForTheNotice()
{
    auto device = std::make_unique<OrderedRequestDevice>(true, false);
    auto* recorder = device.get();
    device->wantsNotice(true);
    const auto gate = std::make_shared<RequestGate>();
    VhostUserServer server {std::move(device)};
    server.setRequestGate(gate);
    OrderedRequestRing requests {0};

    withServerConnection(server, [&](int socket) {
        negotiateProtocolFeatures(socket, protocol::protocolFeatureReplyAck);
        configureMemory(socket, requests.ring().descriptor());
        const auto channels = startQueue(socket, requests.ring());
        (void)channels;
        recorder->blockNextReset();
        sendRequest(socket, protocol::VhostRequest::resetOwner, {});
        recorder->awaitResetBlocked();
        std::atomic<bool> done {false};
        std::atomic<bool> result {false};
        std::thread holds([&] {
            result = gate->hold(std::chrono::seconds {20});
            done = true;
        });
        while (gate->holds() < 1)
            std::this_thread::sleep_for(std::chrono::milliseconds {1});
        std::this_thread::sleep_for(std::chrono::milliseconds {150});
        const bool early = done;
        recorder->unblockReset();
        holds.join();
        require(!early, "a closing during the device's reset was answered while it ran");
        require(result, "the closing was not settled once the reset had ended");
        require(recorder->holdsBegun() == 1,
                "the device was not told of a closing that landed during its reset");
        readAcknowledgement(socket, protocol::VhostRequest::resetOwner);
        gate->release();
    });
}

/* A front end that publishes one chain in every available entry of a ring,
 * ring after ring while the gate is held, gets no more requests parked than
 * the ring has descriptors: the ninth offer of an eight-entry ring stays in the
 * ring, with the rest, and nothing is copied for it. At the release every
 * entry gets exactly one completion.
 * Mutant: the server parks a request whatever the ring's parked count. */
void aRingParksNoMoreThanItsSize()
{
    auto device = std::make_unique<OrderedRequestDevice>(true, false);
    auto* recorder = device.get();
    device->answerWhileHeld(0, true);
    const auto gate = std::make_shared<RequestGate>();
    VhostUserServer server {std::move(device)};
    server.setRequestGate(gate);
    SplitRing ring;
    constexpr std::size_t requestOffset = 0x300;
    constexpr std::size_t responseOffset = 0x400;
    ring.writeDescriptors(requestChain(requestOffset, 1, responseOffset, 1, 0));
    ring.memory()[requestOffset] = 7;
    const std::array<std::uint16_t, 8> heads {};
    ring.writeHeads(heads);
    require(gate->hold(std::chrono::milliseconds {100}));

    withServerConnection(server, [&](int socket) {
        negotiateProtocolFeatures(socket, protocol::protocolFeatureReplyAck);
        configureMemory(socket, ring.descriptor());
        const auto channels = startQueue(socket, ring);
        ring.setAvailableIndex(8);
        writeKick(channels.kick);
        awaitCondition([&] { return recorder->blockedAheadSeen().size() == 8; });
        /* The same chain once more in every entry of the ring. */
        ring.setAvailableIndex(16);
        writeKick(channels.kick);
        awaitCondition([&] { return recorder->blockedAheadSeen().size() == 9; });
        std::this_thread::sleep_for(std::chrono::milliseconds {200});
        require(recorder->blockedAheadSeen().size() == 9,
                "the ring parked more requests than it has descriptors");
        require(ring.usedIndex() == 0 && recorder->calls().empty());

        gate->release();
        awaitCondition([&] { return ring.usedIndex() == 16; });
        std::this_thread::sleep_for(std::chrono::milliseconds {200});
        require(ring.usedIndex() == 16 && recorder->calls().size() == 16,
                "a request was answered twice or not at all");
        for (std::size_t entry = 0; entry < 8; ++entry)
            require(ring.usedElement(entry).id == 0 && ring.usedElement(entry).length == 1);
    });
}

/* A device that parks every request it is offered while held, each of them a
 * large one. */
class LargeRequestDevice final : public FixtureDevice {
public:
    static constexpr std::size_t requestSize = 640U * 1024U;

    LargeRequestDevice() : FixtureDevice("large request fixture", 1) {}

    [[nodiscard]] bool keepsRequestsOnDisabledRing() const noexcept override
    {
        return true;
    }
    [[nodiscard]] bool parksRequestsWhileHeld() const noexcept override
    {
        return true;
    }
    [[nodiscard]] bool keepsDeferredRequestsWhileDisabled() const noexcept override
    {
        return true;
    }
    [[nodiscard]] HeldAnswer answerWhileHeld(
        std::uint32_t,
        std::span<const std::uint8_t> request,
        std::size_t,
        const HeldAhead&) override
    {
        require(request.size() == requestSize);
        std::lock_guard lock(mutex_);
        ++offers_;
        return {};
    }
    [[nodiscard]] uml::virtio::VhostUserQueueResult processQueue(
        std::uint32_t,
        std::uint64_t,
        std::span<const std::uint8_t> request,
        std::size_t responseCapacity) override
    {
        require(request.size() == requestSize);
        require(responseCapacity == 0);
        std::lock_guard lock(mutex_);
        ++runs_;
        return {.action = uml::virtio::VhostUserQueueAction::complete};
    }
    [[nodiscard]] std::size_t offers() const
    {
        std::lock_guard lock(mutex_);
        return offers_;
    }
    [[nodiscard]] std::size_t runs() const
    {
        std::lock_guard lock(mutex_);
        return runs_;
    }

private:
    mutable std::mutex mutex_;
    std::size_t offers_ {};
    std::size_t runs_ {};
};

/* A connection parks requests while held up to a bound on the bytes it keeps,
 * whatever their number: eight requests of 640 KiB make 5 MiB, so that the
 * seventh and the eighth stay in the ring (4 MiB holds six), and all eight are
 * answered once when the gate opens.
 * Mutant: the bytes a connection keeps parked are not bounded. */
void aRingParksNoMoreBytesThanItsBound()
{
    auto device = std::make_unique<LargeRequestDevice>();
    auto* recorder = device.get();
    const auto gate = std::make_shared<RequestGate>();
    VhostUserServer server {std::move(device)};
    server.setRequestGate(gate);
    SplitRing ring;
    const ScratchBacking large {memoryBackingName, 1U << 20U};
    void* const mapped = ::mmap(
        nullptr, 1U << 20U, PROT_READ | PROT_WRITE, MAP_SHARED, large.descriptor(), 0);
    require(mapped != MAP_FAILED, "mmap");
    std::memset(mapped, 0x5c, 1U << 20U);
    require(::munmap(mapped, 1U << 20U) == 0);
    constexpr std::uint64_t largeGuestBase = 0x10'0000;
    /* Each request is one readable descriptor over the same large region. */
    std::array<protocol::VirtqueueDescriptor, 8> descriptors {};
    for (auto& descriptor : descriptors) {
        descriptor = {
            .address = largeGuestBase,
            .length = LargeRequestDevice::requestSize,
            .flags = 0,
            .next = 0,
        };
    }
    const std::array<std::uint16_t, 8> heads {0, 1, 2, 3, 4, 5, 6, 7};
    ring.writeDescriptors(descriptors);
    ring.writeHeads(heads);
    require(gate->hold(std::chrono::milliseconds {100}));

    withServerConnection(server, [&](int socket) {
        negotiateProtocolFeatures(socket, protocol::protocolFeatureReplyAck);
        const std::array regions {
            protocol::MemoryRegion {
                .guestAddress = SplitRing::guestBase,
                .size = SplitRing::size,
                .userAddress = SplitRing::userBase,
                .mmapOffset = 0,
            },
            protocol::MemoryRegion {
                .guestAddress = largeGuestBase,
                .size = 1U << 20U,
                .userAddress = 0x2000'0000,
                .mmapOffset = 0,
            },
        };
        const std::array memoryDescriptors {ring.descriptor(), large.descriptor()};
        sendRequestAndReadAcknowledgement(
            socket,
            protocol::VhostRequest::setMemTable,
            memoryTablePayload(regions),
            memoryDescriptors);
        const auto channels = startQueue(socket, ring);
        ring.setAvailableIndex(8);
        writeKick(channels.kick);
        awaitCondition([&] { return recorder->offers() >= 7; });
        std::this_thread::sleep_for(std::chrono::milliseconds {200});
        require(recorder->offers() == 7,
                "the parked list took more than its bound of bytes, or less");
        require(ring.usedIndex() == 0 && recorder->runs() == 0);

        gate->release();
        awaitCondition([&] { return ring.usedIndex() == 8; });
        std::this_thread::sleep_for(std::chrono::milliseconds {200});
        require(ring.usedIndex() == 8 && recorder->runs() == 8,
                "a request was answered twice or not at all");
        for (std::size_t entry = 0; entry < 8; ++entry) {
            require(ring.usedElement(entry).id == entry &&
                ring.usedElement(entry).length == 0);
        }
    });
}

/* A device that keeps requests in orders by key (VhostUserDevice::parkVerdict):
 * the request carrying byte b is tag b - 1, and joins the keys the test gave
 * its tag, or `keysOfAll` for every request, when one of them has a request
 * waiting already or is busy. A key stays busy until the test frees it. */
class KeyedRequestDevice final : public FixtureDevice {
public:
    KeyedRequestDevice() : FixtureDevice("keyed request fixture", 1, true) {}

    void keysOf(std::uint8_t tag, std::vector<std::uint64_t> keys)
    {
        std::lock_guard lock(mutex_);
        keys_[tag] = std::move(keys);
    }
    void keysOfAll(std::vector<std::uint64_t> keys)
    {
        std::lock_guard lock(mutex_);
        allKeys_ = std::move(keys);
    }
    /* Whom the request of this tag belongs to when it is kept. */
    void ownersOf(std::uint8_t tag, std::vector<std::uint64_t> owners)
    {
        std::lock_guard lock(mutex_);
        owners_[tag] = std::move(owners);
    }
    /* A key that becomes free wakes the server, as the GPU's fence poll does
     * when a context's fences retire. */
    void busy(std::uint64_t key, bool on)
    {
        {
            std::lock_guard lock(mutex_);
            if (on)
                busy_.insert(key);
            else
                busy_.erase(key);
        }
        if (!on)
            signalReadiness();
    }
    /* The server's pass over what waits runs now, as when a key frees. */
    void wake() { signalReadiness(); }
    /* The device asks to be offered the request of this tag again, in place
     * of running it, until told otherwise. */
    void retryTag(std::uint8_t tag, bool on)
    {
        std::lock_guard lock(mutex_);
        if (on)
            retried_.insert(tag);
        else
            retried_.erase(tag);
    }
    [[nodiscard]] ParkVerdict parkVerdict(
        std::uint32_t,
        std::span<const std::uint8_t> request,
        const ParkedKeys& parked) override
    {
        std::lock_guard lock(mutex_);
        ++offers_;
        offered_.push_back(parked);
        std::vector<std::uint64_t> keys = allKeys_;
        std::vector<std::uint64_t> owners;
        if (!request.empty()) {
            const auto tag = static_cast<std::uint8_t>(request.front() - 1U);
            if (keys.empty()) {
                const auto found = keys_.find(tag);
                if (found != keys_.end())
                    keys = found->second;
            }
            const auto owned = owners_.find(tag);
            if (owned != owners_.end())
                owners = owned->second;
        }
        const bool waits = std::any_of(keys.begin(), keys.end(), [&](std::uint64_t key) {
            return parked.contains(key) || busy_.contains(key);
        });
        if (!waits)
            return {};
        return {
            .kind = ParkVerdict::Kind::park,
            .keys = std::move(keys),
            .owners = std::move(owners)};
    }
    [[nodiscard]] bool parkedMayRun(std::uint64_t key, const ParkedKey& use) override
    {
        std::lock_guard lock(mutex_);
        asked_.emplace_back(key, use);
        order_.push_back('a');
        return !busy_.contains(key);
    }
    [[nodiscard]] bool retireDueWork() override
    {
        std::lock_guard lock(mutex_);
        order_.push_back('r');
        return false;
    }
    /* 'r' for each time the server asked the device to retire what is due,
     * 'a' for each time it asked whether a key may run, in order. */
    [[nodiscard]] std::string order() const
    {
        std::lock_guard lock(mutex_);
        return order_;
    }
    void parkRefused(std::span<const std::uint64_t> keys, const ParkedKeys& parked) override
    {
        std::lock_guard lock(mutex_);
        refusals_.push_back({std::vector<std::uint64_t>(keys.begin(), keys.end()), parked});
    }
    [[nodiscard]] bool keepsRequestsOnDisabledRing() const noexcept override
    {
        return true;
    }
    [[nodiscard]] bool parksRequestsWhileHeld() const noexcept override
    {
        return true;
    }
    [[nodiscard]] bool keepsDeferredRequestsWhileDisabled() const noexcept override
    {
        return true;
    }
    [[nodiscard]] HeldAnswer answerWhileHeld(
        std::uint32_t,
        std::span<const std::uint8_t>,
        std::size_t,
        const HeldAhead&) override
    {
        std::lock_guard lock(mutex_);
        ++heldOffers_;
        return {};
    }
    [[nodiscard]] std::vector<std::uint8_t> discardedResponse(
        std::uint32_t,
        std::span<const std::uint8_t> request) const override
    {
        return {static_cast<std::uint8_t>(0xd0U + request.front())};
    }
    [[nodiscard]] uml::virtio::VhostUserQueueResult processQueue(
        std::uint32_t,
        std::uint64_t,
        std::span<const std::uint8_t> request,
        std::size_t responseCapacity) override
    {
        std::lock_guard lock(mutex_);
        if (retried_.contains(static_cast<std::uint8_t>(request.front() - 1U)))
            return {.action = uml::virtio::VhostUserQueueAction::retry};
        calls_.push_back(static_cast<std::uint8_t>(request.front() - 1U));
        if (responseCapacity == 0)
            return {.action = uml::virtio::VhostUserQueueAction::complete};
        return {
            .action = uml::virtio::VhostUserQueueAction::complete,
            .response = {static_cast<std::uint8_t>(0xa0U + request.front())},
        };
    }
    /* The tags of the requests the device ran, in order. */
    [[nodiscard]] std::vector<std::uint8_t> calls() const
    {
        std::lock_guard lock(mutex_);
        return calls_;
    }
    [[nodiscard]] std::size_t offers() const
    {
        std::lock_guard lock(mutex_);
        return offers_;
    }
    [[nodiscard]] std::size_t heldOffers() const
    {
        std::lock_guard lock(mutex_);
        return heldOffers_;
    }
    /* What the server said waited for each key when it offered each request. */
    [[nodiscard]] std::vector<ParkedKeys> offered() const
    {
        std::lock_guard lock(mutex_);
        return offered_;
    }
    /* The keys the device was asked about, and what the server kept for each. */
    [[nodiscard]] std::vector<std::pair<std::uint64_t, ParkedKey>> asked() const
    {
        std::lock_guard lock(mutex_);
        return asked_;
    }
    struct Refusal {
        std::vector<std::uint64_t> keys;
        ParkedKeys parked;
    };
    [[nodiscard]] std::vector<Refusal> refusals() const
    {
        std::lock_guard lock(mutex_);
        return refusals_;
    }

private:
    mutable std::mutex mutex_;
    std::vector<ParkedKeys> offered_;
    std::vector<std::pair<std::uint64_t, ParkedKey>> asked_;
    std::vector<Refusal> refusals_;
    std::set<std::uint8_t> retried_;
    std::map<std::uint8_t, std::vector<std::uint64_t>> keys_;
    std::map<std::uint8_t, std::vector<std::uint64_t>> owners_;
    std::vector<std::uint64_t> allKeys_;
    std::set<std::uint64_t> busy_;
    std::vector<std::uint8_t> calls_;
    std::string order_;
    std::size_t offers_ {};
    std::size_t heldOffers_ {};
};

/* A request of a busy key is taken out of its ring and kept, and the
 * requests of the other keys, and those with none, run past it. When the key
 * is free, what waited for it runs in the order it came, each once, and is
 * answered then.
 * Mutant: the server reads nothing behind a request the device parked. */
void aBusyKeyKeepsItsRequestsInOrderAndNotTheOthers()
{
    auto device = std::make_unique<KeyedRequestDevice>();
    auto* recorder = device.get();
    for (const std::uint8_t tag : {0, 1, 3})
        device->keysOf(tag, {1});
    device->keysOf(2, {2});
    device->busy(1, true);
    VhostUserServer server {std::move(device)};
    OrderedRequestRing requests {4};

    withServerConnection(server, [&](int socket) {
        negotiateProtocolFeatures(socket, protocol::protocolFeatureReplyAck);
        configureMemory(socket, requests.ring().descriptor());
        const auto channels = startQueue(socket, requests.ring());
        writeKick(channels.kick);
        awaitCondition([&] { return recorder->calls().size() == 1; });
        std::this_thread::sleep_for(std::chrono::milliseconds {150});
        require(recorder->calls() == std::vector<std::uint8_t>({2}),
                "a request of a free key waited, or one of the busy key ran");
        require(requests.ring().usedIndex() == 1);
        require(requests.ring().usedElement(0).id == 4);

        recorder->busy(1, false);
        awaitCondition([&] { return requests.ring().usedIndex() == 4; });
        require(recorder->calls() == std::vector<std::uint8_t>({2, 0, 1, 3}),
                "what waited did not run in the order it came");
        const std::array<std::uint16_t, 4> heads {4, 0, 2, 6};
        for (std::size_t entry = 0; entry < heads.size(); ++entry) {
            require(requests.ring().usedElement(entry).id == heads[entry] &&
                requests.ring().usedElement(entry).length == 1);
        }
        require(requests.ring().memory()[OrderedRequestRing::responseOffset + 0] == 0xa1U &&
                requests.ring().memory()[OrderedRequestRing::responseOffset + 3] == 0xa4U);
    });
}

/* A request that names two keys waits behind the requests of both, and the
 * later requests of either wait behind it, though the key of such a request
 * is free.
 * Mutant: a request of a free key passes one that waits for another. */
void aRequestOfTwoKeysWaitsForBothAndHoldsBackTheLater()
{
    auto device = std::make_unique<KeyedRequestDevice>();
    auto* recorder = device.get();
    device->keysOf(0, {1});
    device->keysOf(1, {1, 2});
    device->keysOf(2, {2});
    device->keysOf(3, {3});
    device->busy(1, true);
    VhostUserServer server {std::move(device)};
    OrderedRequestRing requests {4};

    withServerConnection(server, [&](int socket) {
        negotiateProtocolFeatures(socket, protocol::protocolFeatureReplyAck);
        configureMemory(socket, requests.ring().descriptor());
        const auto channels = startQueue(socket, requests.ring());
        writeKick(channels.kick);
        awaitCondition([&] { return recorder->calls().size() == 1; });
        std::this_thread::sleep_for(std::chrono::milliseconds {150});
        require(recorder->calls() == std::vector<std::uint8_t>({3}),
                "a request ran ahead of one of its keys' older requests");
        recorder->busy(1, false);
        awaitCondition([&] { return requests.ring().usedIndex() == 4; });
        require(recorder->calls() == std::vector<std::uint8_t>({3, 0, 1, 2}));
    });
}

/* What a connection keeps for a device that parks with the gate open is bounded
 * in bytes, as the held gate's list is: six requests of 640 KiB fit 4 MiB, so
 * that the seventh and the eighth stay in their ring, are offered again, and
 * all eight are answered once, in order, when the key is free.
 * Mutant: the bytes parked with the gate open are not bounded. */
void theBytesKeptForAKeyAreBounded()
{
    auto device = std::make_unique<KeyedRequestDevice>();
    auto* recorder = device.get();
    device->keysOfAll({1});
    device->busy(1, true);
    VhostUserServer server {std::move(device)};
    SplitRing ring;
    const ScratchBacking large {memoryBackingName, 1U << 20U};
    void* const mapped = ::mmap(
        nullptr, 1U << 20U, PROT_READ | PROT_WRITE, MAP_SHARED, large.descriptor(), 0);
    require(mapped != MAP_FAILED, "mmap");
    std::memset(mapped, 0x5c, 1U << 20U);
    require(::munmap(mapped, 1U << 20U) == 0);
    constexpr std::uint64_t largeGuestBase = 0x10'0000;
    std::array<protocol::VirtqueueDescriptor, 8> descriptors {};
    for (auto& descriptor : descriptors) {
        descriptor = {
            .address = largeGuestBase,
            .length = 640U * 1024U,
            .flags = 0,
            .next = 0,
        };
    }
    const std::array<std::uint16_t, 8> heads {0, 1, 2, 3, 4, 5, 6, 7};
    ring.writeDescriptors(descriptors);
    ring.writeHeads(heads);

    withServerConnection(server, [&](int socket) {
        negotiateProtocolFeatures(socket, protocol::protocolFeatureReplyAck);
        const std::array regions {
            protocol::MemoryRegion {
                .guestAddress = SplitRing::guestBase,
                .size = SplitRing::size,
                .userAddress = SplitRing::userBase,
                .mmapOffset = 0,
            },
            protocol::MemoryRegion {
                .guestAddress = largeGuestBase,
                .size = 1U << 20U,
                .userAddress = 0x2000'0000,
                .mmapOffset = 0,
            },
        };
        const std::array memoryDescriptors {ring.descriptor(), large.descriptor()};
        sendRequestAndReadAcknowledgement(
            socket,
            protocol::VhostRequest::setMemTable,
            memoryTablePayload(regions),
            memoryDescriptors);
        const auto channels = startQueue(socket, ring);
        ring.setAvailableIndex(8);
        writeKick(channels.kick);
        awaitCondition([&] { return recorder->offers() >= 7; });
        std::this_thread::sleep_for(std::chrono::milliseconds {200});
        require(recorder->offers() == 7,
                "the requests kept for a key were not bounded at six, or were");
        require(ring.usedIndex() == 0 && recorder->calls().empty());
        const auto refusals = recorder->refusals();
        require(refusals.size() == 1 && refusals.front().keys == std::vector<std::uint64_t> {1} &&
                    refusals.front().parked.at(1).requests == 6,
                "the device was not told that what it asked to keep was at the server's bounds");
        require(recorder->offered().back().at(1).requests == 6,
                "the request that was not kept left a trace in the keys of what waits");

        recorder->busy(1, false);
        awaitCondition([&] { return ring.usedIndex() == 8; });
        std::this_thread::sleep_for(std::chrono::milliseconds {200});
        require(ring.usedIndex() == 8 && recorder->calls().size() == 8,
                "a request was answered twice or not at all");
        for (std::size_t entry = 0; entry < 8; ++entry) {
            require(ring.usedElement(entry).id == entry &&
                ring.usedElement(entry).length == 0);
        }
    });
}

/* The bytes kept for a request are counted with what the device says it
 * belongs to: a request that carries a thousand owners costs the server
 * what they take, so that five of them, which fit 4 MiB without the owners,
 * do not, and the fifth stays in its ring until the key is free.
 * Mutant: the owners of a request are not counted in what it costs. */
void theBytesKeptForTheOwnersOfARequestAreCounted()
{
    constexpr std::size_t requests = 5;
    constexpr std::uint32_t length = 836'308;
    auto device = std::make_unique<KeyedRequestDevice>();
    auto* recorder = device.get();
    device->keysOfAll({1});
    std::vector<std::uint64_t> owners(1000);
    for (std::size_t owner = 0; owner < owners.size(); ++owner)
        owners[owner] = owner + 1U;
    device->ownersOf(0x5b, owners);
    device->busy(1, true);
    VhostUserServer server {std::move(device)};
    SplitRing ring;
    const ScratchBacking large {memoryBackingName, 1U << 20U};
    void* const mapped = ::mmap(
        nullptr, 1U << 20U, PROT_READ | PROT_WRITE, MAP_SHARED, large.descriptor(), 0);
    require(mapped != MAP_FAILED, "mmap");
    std::memset(mapped, 0x5c, 1U << 20U);
    require(::munmap(mapped, 1U << 20U) == 0);
    constexpr std::uint64_t largeGuestBase = 0x10'0000;
    std::array<protocol::VirtqueueDescriptor, requests> descriptors {};
    for (auto& descriptor : descriptors) {
        descriptor = {
            .address = largeGuestBase,
            .length = length,
            .flags = 0,
            .next = 0,
        };
    }
    const std::array<std::uint16_t, requests> heads {0, 1, 2, 3, 4};
    ring.writeDescriptors(descriptors);
    ring.writeHeads(heads);

    withServerConnection(server, [&](int socket) {
        negotiateProtocolFeatures(socket, protocol::protocolFeatureReplyAck);
        const std::array regions {
            protocol::MemoryRegion {
                .guestAddress = SplitRing::guestBase,
                .size = SplitRing::size,
                .userAddress = SplitRing::userBase,
                .mmapOffset = 0,
            },
            protocol::MemoryRegion {
                .guestAddress = largeGuestBase,
                .size = 1U << 20U,
                .userAddress = 0x2000'0000,
                .mmapOffset = 0,
            },
        };
        const std::array memoryDescriptors {ring.descriptor(), large.descriptor()};
        sendRequestAndReadAcknowledgement(
            socket,
            protocol::VhostRequest::setMemTable,
            memoryTablePayload(regions),
            memoryDescriptors);
        const auto channels = startQueue(socket, ring);
        ring.setAvailableIndex(requests);
        writeKick(channels.kick);
        awaitCondition([&] { return recorder->offers() >= requests; });
        std::this_thread::sleep_for(std::chrono::milliseconds {200});
        const auto refusals = recorder->refusals();
        require(refusals.size() == 1 && refusals.front().parked.at(1).requests == requests - 1U,
                "the owners of the requests kept were not counted in what they cost");

        recorder->busy(1, false);
        awaitCondition([&] { return ring.usedIndex() == requests; });
        std::this_thread::sleep_for(std::chrono::milliseconds {200});
        require(ring.usedIndex() == requests && recorder->calls().size() == requests,
                "a request was answered twice or not at all");
    });
}

/* A gate that closes while requests wait for a key leaves the requests behind
 * them in their ring: none is offered to the device as held, which would answer
 * or keep it ahead of what waits. When the gate opens, and the key is free,
 * the request that waited runs first.
 * Mutant: a closed gate answers or parks the requests that arrive after the
 * ones that wait for a key. */
void aClosedGateKeepsLaterRequestsBehindThoseThatWaitForAKey()
{
    auto device = std::make_unique<KeyedRequestDevice>();
    auto* recorder = device.get();
    device->keysOf(0, {1});
    device->keysOf(1, {1});
    device->busy(1, true);
    const auto gate = std::make_shared<RequestGate>();
    VhostUserServer server {std::move(device)};
    server.setRequestGate(gate);
    OrderedRequestRing requests {1};

    withServerConnection(server, [&](int socket) {
        negotiateProtocolFeatures(socket, protocol::protocolFeatureReplyAck);
        configureMemory(socket, requests.ring().descriptor());
        const auto channels = startQueue(socket, requests.ring());
        writeKick(channels.kick);
        awaitCondition([&] { return recorder->offers() == 1; });
        require(gate->hold(std::chrono::milliseconds {100}));
        requests.append(1);
        writeKick(channels.kick);
        std::this_thread::sleep_for(std::chrono::milliseconds {200});
        require(recorder->heldOffers() == 0,
                "a request that came behind one that waits was offered to the held gate");
        require(requests.ring().usedIndex() == 0 && recorder->calls().empty());

        gate->release();
        std::this_thread::sleep_for(std::chrono::milliseconds {150});
        require(requests.ring().usedIndex() == 0 && recorder->calls().empty(),
                "a request ran ahead of the one that waits for its key");
        recorder->busy(1, false);
        awaitCondition([&] { return requests.ring().usedIndex() == 2; });
        require(recorder->calls() == std::vector<std::uint8_t>({0, 1}));
    });
}

/* A guest that ends behind a gate that discards cannot stop until its requests
 * are answered: what waits for a key completes with the device's answer for a
 * request that did not run, once, and never runs.
 * Mutant: a discarding gate leaves the requests that wait for a key. */
void aDiscardingGateCompletesWhatWaitsForAKey()
{
    auto device = std::make_unique<KeyedRequestDevice>();
    auto* recorder = device.get();
    device->keysOf(0, {1});
    device->busy(1, true);
    const auto gate = std::make_shared<RequestGate>();
    VhostUserServer server {std::move(device)};
    server.setRequestGate(gate);
    OrderedRequestRing requests {1};

    withServerConnection(server, [&](int socket) {
        negotiateProtocolFeatures(socket, protocol::protocolFeatureReplyAck);
        configureMemory(socket, requests.ring().descriptor());
        const auto channels = startQueue(socket, requests.ring());
        writeKick(channels.kick);
        awaitCondition([&] { return recorder->offers() == 1; });
        require(gate->hold(std::chrono::milliseconds {100}));
        require(gate->discard());
        awaitCall(channels.call.readEnd.get());
        requests.requireDiscarded(1);
        recorder->busy(1, false);
        std::this_thread::sleep_for(std::chrono::milliseconds {150});
        require(recorder->calls().empty() && requests.ring().usedIndex() == 1,
                "a request that waited was run, or answered twice, after the discard");
    });
}

/* The owner's reset drops what waits for a key: once the queue is started
 * again with the key free, none of it runs, and only the request that came
 * after the reset is answered.
 * Mutant: the requests that wait are offered to the device after a reset. */
void aResetDropsWhatWaitsForAKey()
{
    auto device = std::make_unique<KeyedRequestDevice>();
    auto* recorder = device.get();
    device->keysOf(0, {1});
    device->busy(1, true);
    VhostUserServer server {std::move(device)};
    OrderedRequestRing requests {1};

    withServerConnection(server, [&](int socket) {
        negotiateProtocolFeatures(socket, protocol::protocolFeatureReplyAck);
        configureMemory(socket, requests.ring().descriptor());
        const auto channels = startQueue(socket, requests.ring());
        writeKick(channels.kick);
        awaitCondition([&] { return recorder->offers() == 1; });

        sendRequestAndReadAcknowledgement(socket, protocol::VhostRequest::resetOwner, {});
        const protocol::VringState enable {.index = 0, .value = 1};
        sendRequestAndReadAcknowledgement(
            socket, protocol::VhostRequest::setVringEnable, bytesOf(enable));
        constexpr std::uint64_t queue = 0;
        const std::array kickDescriptors {channels.kick.readEnd.get()};
        sendRequestAndReadAcknowledgement(
            socket, protocol::VhostRequest::setVringKick, bytesOf(queue), kickDescriptors);
        recorder->busy(1, false);
        requests.append(1);
        writeKick(channels.kick);
        awaitCondition([&] { return requests.ring().usedIndex() == 1; });
        std::this_thread::sleep_for(std::chrono::milliseconds {150});
        require(recorder->calls() == std::vector<std::uint8_t>({1}) &&
                    requests.ring().usedIndex() == 1,
                "a request that waited for a key before the reset ran after it");
    });
}

/* What the server says waits for each key is what it keeps: the count and the
 * bytes of the requests that hold the key, since when it has been held, and
 * nothing once the requests have run, or of a request it did not keep.
 * Mutant: a request that ran leaves its key held, or the count of a key is
 * not kept. */
void theKeysOfWhatWaitsLiveAndDieWithItsEntries()
{
    auto device = std::make_unique<KeyedRequestDevice>();
    auto* recorder = device.get();
    device->keysOf(0, {1});
    device->keysOf(1, {1, 2});
    device->keysOf(3, {1});
    device->busy(1, true);
    VhostUserServer server {std::move(device)};
    OrderedRequestRing requests {3};

    withServerConnection(server, [&](int socket) {
        negotiateProtocolFeatures(socket, protocol::protocolFeatureReplyAck);
        configureMemory(socket, requests.ring().descriptor());
        const auto channels = startQueue(socket, requests.ring());
        writeKick(channels.kick);
        awaitCondition([&] { return recorder->offers() == 3; });
        const auto seen = recorder->offered();
        require(seen[0].empty(), "something waited before the first request did");
        require(seen[1].size() == 1 && seen[1].at(1).requests == 1 && seen[1].at(1).bytes > 0,
                "the first request that waits is not counted for its key");
        require(seen[2].at(1).requests == 2 && seen[2].at(2).requests == 1 &&
                    seen[2].at(1).bytes > seen[1].at(1).bytes &&
                    seen[2].at(1).since == seen[1].at(1).since &&
                    seen[2].at(1).since != std::chrono::steady_clock::time_point {},
                "the keys of a second request that waits are not counted, or the key's wait did not "
                "begin when its first request did");

        recorder->busy(1, false);
        awaitCondition([&] { return requests.ring().usedIndex() == 3; });
        require(recorder->calls() == std::vector<std::uint8_t>({2, 0, 1}));
        std::this_thread::sleep_for(std::chrono::milliseconds {100});
        requests.append(3);
        writeKick(channels.kick);
        awaitCondition([&] { return requests.ring().usedIndex() == 4; });
        require(recorder->offered().back().empty(),
                "a request that ran left its keys held for the next");
        for (const auto& [key, use] : recorder->asked())
            require(use.requests >= 1 && use.since != std::chrono::steady_clock::time_point {},
                    "the device was asked about a key that nothing waited for");
    });
}

/* What the server says waits for each key includes whom the requests that
 * wait belong to, with how many of them do: the device reads it when a later
 * request names the same thing. Each owner is counted once for each request
 * that carries it, under each of the request's keys, and is gone from a key
 * as the requests that carried it run.
 * Mutant: the owners are not kept, or are not counted for each request, or
 * outlive the requests. */
void theOwnersOfWhatWaitsAreKeptAndCounted()
{
    auto device = std::make_unique<KeyedRequestDevice>();
    auto* recorder = device.get();
    device->keysOf(0, {1, 2});
    device->keysOf(1, {1});
    device->keysOf(2, {1});
    device->keysOf(3, {1});
    device->ownersOf(0, {10});
    device->ownersOf(1, {10, 11});
    device->ownersOf(2, {12});
    device->busy(1, true);
    VhostUserServer server {std::move(device)};
    OrderedRequestRing requests {4};

    const auto countOf = [](const uml::virtio::VhostUserDevice::ParkedKey& use, std::uint64_t owner) {
        for (const auto& [name, count] : use.owners) {
            if (name == owner)
                return count;
        }
        return std::uint32_t {0};
    };
    withServerConnection(server, [&](int socket) {
        negotiateProtocolFeatures(socket, protocol::protocolFeatureReplyAck);
        configureMemory(socket, requests.ring().descriptor());
        const auto channels = startQueue(socket, requests.ring());
        writeKick(channels.kick);
        awaitCondition([&] { return recorder->offers() == 4; });
        const auto seen = recorder->offered();
        /* The fourth request is offered with the keys of the three before it
         * and their owners: one count for each request that carries one. */
        require(seen[3].at(1).owners.size() == 3 && countOf(seen[3].at(1), 10) == 2 &&
                    countOf(seen[3].at(1), 11) == 1 && countOf(seen[3].at(1), 12) == 1,
                "the owners of the requests that wait for a key are not counted for each");
        require(seen[3].at(2).owners.size() == 1 && countOf(seen[3].at(2), 10) == 1,
                "the owners of a request are not kept under each of its keys");

        recorder->busy(1, false);
        awaitCondition([&] { return requests.ring().usedIndex() == 4; });
        /* What the server kept when it asked, each time the key's requests
         * had one fewer: the owners go as their requests run. */
        std::vector<uml::virtio::VhostUserDevice::ParkedKey> asked;
        for (const auto& [key, use] : recorder->asked()) {
            if (key == 1)
                asked.push_back(use);
        }
        require(asked.size() >= 4, "the device was not asked about every request that waited");
        require(countOf(asked[0], 10) == 2 && countOf(asked[0], 12) == 1,
                "the first request that ran was asked about without its owners");
        require(countOf(asked[1], 10) == 1 && countOf(asked[1], 11) == 1 &&
                    countOf(asked[1], 12) == 1,
                "the owners of a request that ran were not taken from the key");
        require(asked[2].owners.size() == 1 && countOf(asked[2], 12) == 1,
                "the owners of the requests that ran were left under the key");
        require(asked[3].owners.empty(), "the owners outlived the requests that carried them");
    });
}

/* A pass over what waits for a key retires what the device has finished
 * before it asks whether a key may run, whether or not a request gate is
 * set: a pass that follows a wake would otherwise find the device's fences a
 * tick behind and keep what could run.
 * Mutant: the pass retires only with a gate set. */
void aPassRetiresWhatIsDueBeforeItAsksWhetherAKeyMayRun()
{
    auto device = std::make_unique<KeyedRequestDevice>();
    auto* recorder = device.get();
    device->keysOfAll({1});
    device->busy(1, true);
    VhostUserServer server {std::move(device)};
    OrderedRequestRing requests {2};

    withServerConnection(server, [&](int socket) {
        negotiateProtocolFeatures(socket, protocol::protocolFeatureReplyAck);
        configureMemory(socket, requests.ring().descriptor());
        const auto channels = startQueue(socket, requests.ring());
        writeKick(channels.kick);
        awaitCondition([&] { return recorder->offers() == 2; });
        const auto before = recorder->order().size();
        recorder->busy(1, false);
        awaitCondition([&] { return requests.ring().usedIndex() == 2; });
        const auto pass = recorder->order().substr(before);
        const auto asked = pass.find('a');
        require(asked != std::string::npos, "the key was never asked about");
        require(pass.substr(0, asked).find('r') != std::string::npos,
                "a pass asked whether a key may run before it retired what the device had finished");
    });
}

/* A ring that stops while the gate is held, with requests of it waiting for a
 * key, forgets them: the ring started again is offered to the held gate and
 * is not kept behind what is gone, and the bytes kept for them are free.
 * Mutant: a stop of the ring leaves what waited for a key in the list. */
void aRingStoppedWhileTheGateIsHeldForgetsWhatWaitedForAKey()
{
    auto device = std::make_unique<KeyedRequestDevice>();
    auto* recorder = device.get();
    device->keysOfAll({1});
    device->busy(1, true);
    const auto gate = std::make_shared<RequestGate>();
    VhostUserServer server {std::move(device)};
    server.setRequestGate(gate);
    OrderedRequestRing requests {1};

    withServerConnection(server, [&](int socket) {
        negotiateProtocolFeatures(socket, protocol::protocolFeatureReplyAck);
        configureMemory(socket, requests.ring().descriptor());
        const auto channels = startQueue(socket, requests.ring());
        writeKick(channels.kick);
        awaitCondition([&] { return recorder->offers() == 1; });
        require(gate->hold(std::chrono::milliseconds {100}), "the gate did not close");
        const protocol::VringState stop {.index = 0, .value = 0};
        sendRequest(socket, protocol::VhostRequest::getVringBase, bytesOf(stop), {}, false);
        const auto base = readValueReply<protocol::VringState>(
            socket, protocol::VhostRequest::getVringBase);
        require(recorder->calls().empty() && requests.ring().usedIndex() == 0,
                "a request that waited ran, or was answered, when its ring stopped");
        /* The ring starts again after the request the stop took, with the
         * gate still held: its next request is offered to the gate. */
        sendRequestAndReadAcknowledgement(
            socket, protocol::VhostRequest::setVringBase, bytesOf(base));
        requests.append(1);
        const auto restarted = startQueue(socket, requests.ring());
        writeKick(restarted.kick);
        awaitCondition([&] { return recorder->heldOffers() == 1; });
        gate->release();
    });
}

/* With nothing waiting for a key, a request costs the server one question to
 * the device and is answered in its place: the device is never asked whether a
 * key may run, never told of a refusal, and nothing of the request is kept.
 * Mutant: the server keeps or asks about a request that waits for nothing. */
void aRequestWithNothingWaitingIsOfferedOnceAndRunsAtOnce()
{
    auto device = std::make_unique<KeyedRequestDevice>();
    auto* recorder = device.get();
    device->keysOfAll({1});
    VhostUserServer server {std::move(device)};
    OrderedRequestRing requests {3};

    withServerConnection(server, [&](int socket) {
        negotiateProtocolFeatures(socket, protocol::protocolFeatureReplyAck);
        configureMemory(socket, requests.ring().descriptor());
        const auto channels = startQueue(socket, requests.ring());
        writeKick(channels.kick);
        awaitCondition([&] { return requests.ring().usedIndex() == 3; });
        std::this_thread::sleep_for(std::chrono::milliseconds {100});
        require(recorder->offers() == 3 && recorder->asked().empty() &&
                    recorder->refusals().empty() &&
                    recorder->calls() == std::vector<std::uint8_t>({0, 1, 2}),
                "a request that waited for nothing was offered more than once, asked about, or "
                "ran out of its place");
        for (const auto& seen : recorder->offered())
            require(seen.empty(), "something waited while nothing was kept");
    });
}

/* A request of a key that is free, behind one of two keys that waits, stays
 * behind it when the server looks at what waits while the other key is busy:
 * nothing of the free key's runs ahead.
 * Mutant: the pass over what waits lets a request of a free key go ahead of
 * the older request that shares its key with a busy one. */
void aPassWhileOneKeyIsBusyKeepsTheRequestOfTheFreeKeyBehind()
{
    auto device = std::make_unique<KeyedRequestDevice>();
    auto* recorder = device.get();
    device->keysOf(0, {1});
    device->keysOf(1, {1, 2});
    device->keysOf(2, {2});
    device->busy(1, true);
    VhostUserServer server {std::move(device)};
    OrderedRequestRing requests {3};

    withServerConnection(server, [&](int socket) {
        negotiateProtocolFeatures(socket, protocol::protocolFeatureReplyAck);
        configureMemory(socket, requests.ring().descriptor());
        const auto channels = startQueue(socket, requests.ring());
        writeKick(channels.kick);
        awaitCondition([&] { return recorder->offers() == 3; });
        for (int pass = 0; pass < 3; ++pass) {
            recorder->wake();
            std::this_thread::sleep_for(std::chrono::milliseconds {50});
        }
        require(recorder->calls().empty() && requests.ring().usedIndex() == 0,
                "a request ran ahead of the older one that shares its key with a busy one");
        recorder->busy(1, false);
        awaitCondition([&] { return requests.ring().usedIndex() == 3; });
        require(recorder->calls() == std::vector<std::uint8_t>({0, 1, 2}));
    });
}

/* What waits is bounded by the ring, and the ring's whole size is within the
 * bound: a ring of eight requests of one descriptor each has all eight kept,
 * the device is not told of a refusal, and all eight run once, in order, when
 * the key is free.
 * Mutant: the bound on what is kept leaves the last entry of a ring out. */
void aRingFullOfRequestsIsKeptWhole()
{
    auto device = std::make_unique<KeyedRequestDevice>();
    auto* recorder = device.get();
    device->keysOfAll({1});
    device->busy(1, true);
    VhostUserServer server {std::move(device)};
    SplitRing ring;
    std::array<protocol::VirtqueueDescriptor, 8> descriptors {};
    std::array<std::uint16_t, 8> heads {};
    for (std::uint16_t request = 0; request < 8; ++request) {
        descriptors[request] = {
            .address = SplitRing::guestBase + 0x300U + request,
            .length = 1,
            .flags = 0,
            .next = 0,
        };
        heads[request] = request;
        ring.memory()[0x300U + request] = static_cast<std::uint8_t>(request + 1U);
    }
    ring.writeDescriptors(descriptors);
    ring.writeHeads(heads);

    withServerConnection(server, [&](int socket) {
        negotiateProtocolFeatures(socket, protocol::protocolFeatureReplyAck);
        configureMemory(socket, ring.descriptor());
        const auto channels = startQueue(socket, ring);
        ring.setAvailableIndex(8);
        writeKick(channels.kick);
        awaitCondition([&] { return recorder->offers() >= 8; });
        std::this_thread::sleep_for(std::chrono::milliseconds {100});
        require(recorder->offers() == 8 && recorder->refusals().empty() &&
                    recorder->offered().back().at(1).requests == 7,
                "a request of a full ring was refused");
        recorder->busy(1, false);
        awaitCondition([&] { return ring.usedIndex() == 8; });
        require(recorder->calls() == std::vector<std::uint8_t>({0, 1, 2, 3, 4, 5, 6, 7}),
                "the requests did not run once each, in order");
    });
}

/* The owner's reset with the gate held drops what waited too: a request that
 * arrives after it is offered to the device as held, and not kept behind the
 * requests of before the reset.
 * Mutant: a reset leaves the requests that wait in the server's list. */
void aResetWithTheGateHeldLeavesNothingOfWhatWaited()
{
    auto device = std::make_unique<KeyedRequestDevice>();
    auto* recorder = device.get();
    device->keysOf(0, {1});
    device->busy(1, true);
    const auto gate = std::make_shared<RequestGate>();
    VhostUserServer server {std::move(device)};
    server.setRequestGate(gate);
    OrderedRequestRing requests {1};

    withServerConnection(server, [&](int socket) {
        negotiateProtocolFeatures(socket, protocol::protocolFeatureReplyAck);
        configureMemory(socket, requests.ring().descriptor());
        const auto channels = startQueue(socket, requests.ring());
        writeKick(channels.kick);
        awaitCondition([&] { return recorder->offers() == 1; });
        require(gate->hold(std::chrono::milliseconds {100}));

        sendRequestAndReadAcknowledgement(socket, protocol::VhostRequest::resetOwner, {});
        const protocol::VringState enable {.index = 0, .value = 1};
        sendRequestAndReadAcknowledgement(
            socket, protocol::VhostRequest::setVringEnable, bytesOf(enable));
        constexpr std::uint64_t queue = 0;
        const std::array kickDescriptors {channels.kick.readEnd.get()};
        sendRequestAndReadAcknowledgement(
            socket, protocol::VhostRequest::setVringKick, bytesOf(queue), kickDescriptors);
        requests.append(1);
        writeKick(channels.kick);
        awaitCondition([&] { return recorder->heldOffers() == 1; });
        gate->release();
        awaitCondition([&] { return requests.ring().usedIndex() == 1; });
        require(recorder->calls() == std::vector<std::uint8_t>({1}),
                "a request that waited before the reset ran after it");
    });
}

/* The front-end stops the ring with requests waiting for a key: they are the
 * driver's no more, and none runs, or is answered, when the key frees.
 * Mutant: what waits for a key outlives the stopped ring. */
void aStoppedRingDropsWhatWaitsForAKey()
{
    auto device = std::make_unique<KeyedRequestDevice>();
    auto* recorder = device.get();
    device->keysOfAll({1});
    device->busy(1, true);
    VhostUserServer server {std::move(device)};
    OrderedRequestRing requests {2};

    withServerConnection(server, [&](int socket) {
        negotiateProtocolFeatures(socket, protocol::protocolFeatureReplyAck);
        configureMemory(socket, requests.ring().descriptor());
        const auto channels = startQueue(socket, requests.ring());
        writeKick(channels.kick);
        awaitCondition([&] { return recorder->offers() == 2; });
        const protocol::VringState state {.index = 0, .value = 0};
        sendRequest(socket, protocol::VhostRequest::getVringBase, bytesOf(state), {}, false);
        (void)readValueReply<protocol::VringState>(socket, protocol::VhostRequest::getVringBase);
        recorder->busy(1, false);
        std::this_thread::sleep_for(std::chrono::milliseconds {200});
        require(recorder->calls().empty() && requests.ring().usedIndex() == 0,
                "a request that waited on a stopped ring ran, or was answered");
        /* The ring started again reads its requests from its start, and each
         * runs once: none that waited before the stop runs a second time. */
        sendRequestAndReadAcknowledgement(
            socket, protocol::VhostRequest::setVringBase, bytesOf(state));
        const auto restarted = startQueue(socket, requests.ring());
        writeKick(restarted.kick);
        awaitCondition([&] { return requests.ring().usedIndex() == 2; });
        std::this_thread::sleep_for(std::chrono::milliseconds {100});
        require(recorder->calls() == std::vector<std::uint8_t>({0, 1}) &&
                    requests.ring().usedIndex() == 2,
                "a request that waited before the stop ran again");
    });
}

/* A ring the guest suspends keeps what waits for a key and runs it, once and
 * in order, when the ring is enabled again, whatever happened to the key
 * meanwhile.
 * Mutant: what waits for a key runs on a disabled ring, or not after it. */
void aDisabledRingKeepsWhatWaitsForAKeyUntilItIsEnabled()
{
    auto device = std::make_unique<KeyedRequestDevice>();
    auto* recorder = device.get();
    device->keysOfAll({1});
    device->busy(1, true);
    VhostUserServer server {std::move(device)};
    OrderedRequestRing requests {2};

    withServerConnection(server, [&](int socket) {
        negotiateProtocolFeatures(socket, protocol::protocolFeatureReplyAck);
        configureMemory(socket, requests.ring().descriptor());
        const auto channels = startQueue(socket, requests.ring());
        writeKick(channels.kick);
        awaitCondition([&] { return recorder->offers() == 2; });
        const protocol::VringState disabled {.index = 0, .value = 0};
        sendRequestAndReadAcknowledgement(
            socket, protocol::VhostRequest::setVringEnable, bytesOf(disabled));
        recorder->busy(1, false);
        std::this_thread::sleep_for(std::chrono::milliseconds {150});
        require(recorder->calls().empty() && requests.ring().usedIndex() == 0,
                "what waited for a key ran on a disabled ring");
        const protocol::VringState enabled {.index = 0, .value = 1};
        sendRequestAndReadAcknowledgement(
            socket, protocol::VhostRequest::setVringEnable, bytesOf(enabled));
        awaitCondition([&] { return requests.ring().usedIndex() == 2; });
        std::this_thread::sleep_for(std::chrono::milliseconds {100});
        require(recorder->calls() == std::vector<std::uint8_t>({0, 1}) &&
                    requests.ring().usedIndex() == 2,
                "what waited for a key did not run once, in order, when the ring was enabled");
    });
}

/* The front-end replaces the guest's memory with requests waiting for a key:
 * they refer to the memory that goes, so they are neither completed nor run,
 * and a ring started again reads the requests from its start.
 * Mutant: what waits for a key outlives the memory it was read from. */
void aNewMemoryTableEndsWhatWaitsForAKey()
{
    auto device = std::make_unique<KeyedRequestDevice>();
    auto* recorder = device.get();
    device->keysOfAll({1});
    device->busy(1, true);
    VhostUserServer server {std::move(device)};
    OrderedRequestRing requests {3};

    withServerConnection(server, [&](int socket) {
        negotiateProtocolFeatures(socket, protocol::protocolFeatureReplyAck);
        configureMemory(socket, requests.ring().descriptor());
        const auto channels = startQueue(socket, requests.ring());
        writeKick(channels.kick);
        awaitCondition([&] { return recorder->offers() == 3; });
        configureMemory(socket, requests.ring().descriptor());
        recorder->busy(1, false);
        std::this_thread::sleep_for(std::chrono::milliseconds {150});
        require(recorder->calls().empty() && requests.ring().usedIndex() == 0,
                "a request that waited under the old memory ran, or was answered");
        const auto restarted = startQueue(socket, requests.ring());
        (void)restarted;
        awaitCondition([&] { return requests.ring().usedIndex() == 3; });
        std::this_thread::sleep_for(std::chrono::milliseconds {100});
        require(recorder->calls() == std::vector<std::uint8_t>({0, 1, 2}) &&
                    requests.ring().usedIndex() == 3,
                "a request that waited under the old memory ran again");
    });
}

/* A front-end that goes away with requests waiting for a key takes them with
 * it: the next connection starts with nothing waiting, and what it sends runs
 * once.
 * Mutant: what waits for a key outlives the connection. */
void aSecondConnectionHasNothingWaitingForAKeyBehindIt()
{
    auto device = std::make_unique<KeyedRequestDevice>();
    auto* recorder = device.get();
    device->keysOfAll({1});
    device->busy(1, true);
    VhostUserServer server {std::move(device)};
    {
        const OrderedRequestRing first {3};
        withServerConnection(server, [&](int socket) {
            negotiateProtocolFeatures(socket, protocol::protocolFeatureReplyAck);
            configureMemory(socket, first.ring().descriptor());
            const auto channels = startQueue(socket, first.ring());
            writeKick(channels.kick);
            awaitCondition([&] { return recorder->offers() == 3; });
        });
    }
    recorder->busy(1, false);
    const OrderedRequestRing second {2};
    withServerConnection(server, [&](int socket) {
        negotiateProtocolFeatures(socket, protocol::protocolFeatureReplyAck);
        configureMemory(socket, second.ring().descriptor());
        const auto channels = startQueue(socket, second.ring());
        writeKick(channels.kick);
        awaitCondition([&] { return second.ring().usedIndex() == 2; });
        std::this_thread::sleep_for(std::chrono::milliseconds {100});
        require(recorder->calls() == std::vector<std::uint8_t>({0, 1}) &&
                    recorder->offered().back().empty(),
                "what waited on the first connection ran on the second, or was held against it");
    });
}

/* A request the device asks to be offered again, once the key is free, stays
 * where it is, with those behind it, and runs once, in its place, when the
 * device is ready.
 * Mutant: such a request is completed, or dropped, or the ones behind it run
 * ahead of it. */
void aRequestTheDeviceAsksToRetryKeepsItsPlace()
{
    auto device = std::make_unique<KeyedRequestDevice>();
    auto* recorder = device.get();
    device->keysOfAll({1});
    device->busy(1, true);
    device->retryTag(0, true);
    VhostUserServer server {std::move(device)};
    OrderedRequestRing requests {3};

    withServerConnection(server, [&](int socket) {
        negotiateProtocolFeatures(socket, protocol::protocolFeatureReplyAck);
        configureMemory(socket, requests.ring().descriptor());
        const auto channels = startQueue(socket, requests.ring());
        writeKick(channels.kick);
        awaitCondition([&] { return recorder->offers() == 3; });
        recorder->busy(1, false);
        std::this_thread::sleep_for(std::chrono::milliseconds {150});
        require(recorder->calls().empty() && requests.ring().usedIndex() == 0,
                "a request ran ahead of one the device asked to be offered again");
        recorder->retryTag(0, false);
        recorder->wake();
        awaitCondition([&] { return requests.ring().usedIndex() == 3; });
        std::this_thread::sleep_for(std::chrono::milliseconds {100});
        require(recorder->calls() == std::vector<std::uint8_t>({0, 1, 2}) &&
                    requests.ring().usedIndex() == 3,
                "the requests did not run once each, in order, after the retry");
    });
}


/* The gate closes while the first request of a pass is inside the device, and
 * the second request of the same pass is offered to it while held: the device
 * has been told of the closing by then, so that what it owes the guest is
 * settled before it answers anything held.
 * Mutant: the server tells the device of a closing only when a pass starts or
 * the gate wakes it. */
void aClosingInTheMiddleOfAPassIsToldBeforeTheNextRequestIsOffered()
{
    auto device = std::make_unique<OrderedRequestDevice>(true, false);
    auto* recorder = device.get();
    device->wantsNotice(true);
    device->answerWhileHeld(0, true);
    const auto gate = std::make_shared<RequestGate>();
    VhostUserServer server {std::move(device)};
    server.setRequestGate(gate);
    OrderedRequestRing requests {0};

    withServerConnection(server, [&](int socket) {
        negotiateProtocolFeatures(socket, protocol::protocolFeatureReplyAck);
        configureMemory(socket, requests.ring().descriptor());
        const auto channels = startQueue(socket, requests.ring());
        recorder->blockNextRequest();
        requests.append(0);
        requests.append(1);
        writeKick(channels.kick);
        recorder->awaitBlocked();
        /* The first request is inside the device: the gate closes behind it. */
        require(!gate->hold(std::chrono::milliseconds {50}));
        recorder->unblock();
        awaitCondition([&] { return recorder->noticesAtOffers().size() == 1; });
        require(recorder->noticesAtOffers().front() == 1,
                "a request was offered while held before the device was told of the closing");
        require(recorder->holdsBegun() == 1);
        gate->release();
        awaitCondition([&] { return requests.ring().usedIndex() == 2; });
    });
}

/* The front-end replaces the guest's memory (SET_MEM_TABLE) with requests
 * parked: they refer to the memory that goes, so they are neither completed nor
 * run when the gate opens.
 * Mutant: the parked list outlives the memory it was read from. */
void aNewMemoryTableEndsTheParkedList()
{
    withAParkedList([](int socket, const auto& channels, const OrderedRequestRing& requests,
                       OrderedRequestDevice& recorder, RequestGate& gate) {
        configureMemory(socket, requests.ring().descriptor());
        gate.release();
        pollfd call {.fd = channels.call.readEnd.get(), .events = POLLIN};
        require(::poll(&call, 1, 300) == 0 && requests.ring().usedIndex() == 1 &&
                    recorder.calls().empty(),
                "a request parked under the old memory was completed or run");
        /* A ring started again reads the four requests from its start, and each
         * runs once: nothing parked under the old memory runs before them. */
        const auto restarted = startQueue(socket, requests.ring());
        (void)restarted;
        awaitCondition([&] { return requests.ring().usedIndex() == 5; });
        std::this_thread::sleep_for(std::chrono::milliseconds {200});
        require(requests.ring().usedIndex() == 5 &&
                    std::ranges::equal(recorder.calls(), std::array<std::uint8_t, 4> {1, 2, 3, 4}),
                "a request parked under the old memory ran again");
    });
}

/* A front-end that goes away with requests parked takes them with it: the next
 * connection starts with no parked list, and what it sends runs once, in the
 * order it came, with nothing of the first connection's.
 * Mutant: the parked list outlives the connection. */
void aSecondConnectionHasNoParkedListBehindIt()
{
    auto device = std::make_unique<OrderedRequestDevice>(true, false);
    auto* recorder = device.get();
    device->answerWhileHeld(2, true);
    const auto gate = std::make_shared<RequestGate>();
    VhostUserServer server {std::move(device)};
    server.setRequestGate(gate);
    require(gate->hold(std::chrono::milliseconds {100}));
    {
        const OrderedRequestRing first {4};
        withServerConnection(server, [&](int socket) {
            negotiateProtocolFeatures(socket, protocol::protocolFeatureReplyAck);
            configureMemory(socket, first.ring().descriptor());
            const auto channels = startQueue(socket, first.ring());
            writeKick(channels.kick);
            awaitCall(channels.call.readEnd.get());
            require(first.ring().usedIndex() == 1 && recorder->calls().empty());
        });
    }
    gate->release();
    const OrderedRequestRing second {2};
    withServerConnection(server, [&](int socket) {
        negotiateProtocolFeatures(socket, protocol::protocolFeatureReplyAck);
        configureMemory(socket, second.ring().descriptor());
        const auto channels = startQueue(socket, second.ring());
        writeKick(channels.kick);
        awaitCondition([&] { return second.ring().usedIndex() == 2; });
        second.requireAnswered(2);
        require(std::ranges::equal(recorder->calls(), std::array<std::uint8_t, 2> {1, 2}),
                "the first connection's parked requests ran on the second");
    });
}

/* The gate closes and turns to discarding before the server has told the
 * device of the closing: the device is still told, once, since a guest that
 * ends is owed what it was owed when the gate closed, and the request that was
 * waiting is completed as discarded.
 * Mutant: the server tells the device of a closing only while the gate is
 * not discarding. */
void aHoldThatBecomesADiscardIsStillToldToTheDevice()
{
    auto device = std::make_unique<OrderedRequestDevice>(true, false);
    auto* recorder = device.get();
    device->wantsNotice(true);
    device->answerWhileHeld(0, true);
    const auto gate = std::make_shared<RequestGate>();
    VhostUserServer server {std::move(device)};
    server.setRequestGate(gate);
    OrderedRequestRing requests {0};

    withServerConnection(server, [&](int socket) {
        negotiateProtocolFeatures(socket, protocol::protocolFeatureReplyAck);
        configureMemory(socket, requests.ring().descriptor());
        const auto channels = startQueue(socket, requests.ring());
        recorder->blockNextRequest();
        requests.append(0);
        requests.append(1);
        writeKick(channels.kick);
        recorder->awaitBlocked();
        /* The first request is inside the device when the gate closes and
         * turns to discarding. */
        require(!gate->hold(std::chrono::milliseconds {50}));
        require(gate->discard());
        recorder->unblock();
        awaitCondition([&] { return requests.ring().usedIndex() == 2; });
        awaitCondition([&] { return recorder->holdsBegun() == 1; });
        require(requests.ring().usedElement(0).id == 0 &&
                    requests.ring().memory()[OrderedRequestRing::responseOffset] == 0xa1U,
                "the request inside the device was not answered as it ran");
        require(requests.ring().memory()[OrderedRequestRing::responseOffset + 1U] == 0xd2U,
                "the request behind the first was not completed as discarded");
        require(recorder->holdsBegun() == 1, "the closing was told more than once");
        gate->release();
    });
}

/* The guest's suspend disables its rings. A request held meanwhile is not
 * answered empty by a pass over the disabled ring, and enabling the ring
 * again does not run it while the gate is closed: it runs, in order, when the
 * gate opens. */
void heldRequestsSurviveADisabledRing(bool deviceKeepsRequests)
{
    auto device = std::make_unique<OrderedRequestDevice>(
        deviceKeepsRequests, true);
    auto* recorder = device.get();
    const auto gate = std::make_shared<RequestGate>();
    VhostUserServer server {std::move(device)};
    server.setRequestGate(gate);
    const OrderedRequestRing requests {3};
    require(gate->hold(std::chrono::milliseconds {100}));

    withServerConnection(server, [&](int socket) {
        negotiateProtocolFeatures(socket, protocol::protocolFeatureReplyAck);
        configureMemory(socket, requests.ring().descriptor());
        const auto channels = startQueue(socket, requests.ring());
        writeKick(channels.kick);
        require(nothingRuns(requests, *recorder, channels.call.readEnd.get()));

        /* A kick takes the server over the rings. The device's event source
         * is the gate's too, so an event the device raises is not taken up
         * until the gate opens. The server has handled the kick once the
         * message sent after it is answered. */
        const auto passOverTheRings = [&](const protocol::VringState& state) {
            const auto before = recorder->drained();
            recorder->raise();
            writeKick(channels.kick);
            sendRequestAndReadAcknowledgement(
                socket, protocol::VhostRequest::setVringEnable, bytesOf(state));
            require(recorder->drained() == before,
                    "the device's event source ran while the gate was held");
        };
        const protocol::VringState disabled {.index = 0, .value = 0};
        sendRequestAndReadAcknowledgement(
            socket, protocol::VhostRequest::setVringEnable, bytesOf(disabled));
        passOverTheRings(disabled);
        require(nothingRuns(requests, *recorder, channels.call.readEnd.get()));

        const protocol::VringState enabled {.index = 0, .value = 1};
        sendRequestAndReadAcknowledgement(
            socket, protocol::VhostRequest::setVringEnable, bytesOf(enabled));
        passOverTheRings(enabled);
        require(nothingRuns(requests, *recorder, channels.call.readEnd.get()));

        gate->release();
        awaitCall(channels.call.readEnd.get());
        requests.requireAnswered(3);
        require(std::ranges::equal(
            recorder->calls(), std::array<std::uint8_t, 3> {1, 2, 3}));
    });
}

/* The gate waits out the request the device is already running and runs
 * nothing after it. */
void holdWaitsForTheRunningRequestAndStopsTheNext()
{
    auto device = std::make_unique<OrderedRequestDevice>(false, false);
    auto* recorder = device.get();
    const auto gate = std::make_shared<RequestGate>();
    VhostUserServer server {std::move(device)};
    server.setRequestGate(gate);
    OrderedRequestRing requests {0};
    recorder->blockNextRequest();

    withServerConnection(server, [&](int socket) {
        negotiateProtocolFeatures(socket, protocol::protocolFeatureReplyAck);
        configureMemory(socket, requests.ring().descriptor());
        const auto channels = startQueue(socket, requests.ring());
        requests.append(0);
        writeKick(channels.kick);
        recorder->awaitBlocked();

        /* Closed, but a request is inside the device: not yet quiet. */
        require(!gate->hold(std::chrono::milliseconds {50}));
        require(gate->held());
        recorder->unblock();
        require(gate->hold(std::chrono::seconds {2}));
        awaitCall(channels.call.readEnd.get());
        requests.requireAnswered(1);

        requests.append(1);
        writeKick(channels.kick);
        pollfd call {.fd = channels.call.readEnd.get(), .events = POLLIN};
        require(::poll(&call, 1, 200) == 0);
        require(requests.ring().usedIndex() == 1);
        require(recorder->calls().size() == 1);

        gate->release();
        awaitCall(channels.call.readEnd.get());
        requests.requireAnswered(2);
        require(std::ranges::equal(
            recorder->calls(), std::array<std::uint8_t, 2> {1, 2}));
    });
}

/* Without a gate, a request on a disabled ring is completed empty at once,
 * which a console's output relies on: its writer waits for the completion
 * with interrupts off. A device whose requests are asynchronous asks to have
 * them kept instead, and they run in order once the ring is enabled. */
void aDisabledRingKeepsRequestsOnlyForADeviceThatAsksForThem()
{
    for (const bool keeps : {false, true}) {
        auto device = std::make_unique<OrderedRequestDevice>(keeps, true);
        auto* recorder = device.get();
        VhostUserServer server {std::move(device)};
        const OrderedRequestRing requests {2};

        withServerConnection(server, [&](int socket) {
            negotiateProtocolFeatures(
                socket, protocol::protocolFeatureReplyAck);
            configureMemory(socket, requests.ring().descriptor());
            const auto channels =
                startQueue(socket, requests.ring(), 0, false);

            const auto before = recorder->drained();
            recorder->raise();
            awaitCondition([&] { return recorder->drained() != before; });
            require(recorder->drained() == before + 1U);
            require(recorder->calls().empty());

            if (!keeps) {
                awaitCall(channels.call.readEnd.get());
                require(requests.ring().usedIndex() == 2);
                require(requests.ring().usedElement(0).length == 0);
                require(requests.ring().usedElement(1).length == 0);
                return;
            }
            pollfd call {.fd = channels.call.readEnd.get(), .events = POLLIN};
            require(::poll(&call, 1, 200) == 0);
            require(requests.ring().usedIndex() == 0);

            const protocol::VringState enabled {.index = 0, .value = 1};
            sendRequestAndReadAcknowledgement(
                socket,
                protocol::VhostRequest::setVringEnable,
                bytesOf(enabled));
            awaitCall(channels.call.readEnd.get());
            requests.requireAnswered(2);
            require(std::ranges::equal(
                recorder->calls(), std::array<std::uint8_t, 2> {1, 2}));
        });
    }
}

/* Only a closed gate discards, and opening it ends the discarding. */
void aGateDiscardsOnlyWhileItIsClosed()
{
    RequestGate gate;
    require(gate.state() == RequestGate::State::open);
    require(!gate.discard());
    require(!gate.held() && !gate.discarding());

    require(gate.hold(std::chrono::milliseconds {10}));
    require(gate.state() == RequestGate::State::held);
    require(gate.discard());
    require(gate.held() && gate.discarding());
    /* Closing it again, and discarding again, change nothing. */
    require(gate.hold(std::chrono::milliseconds {10}));
    require(gate.discard());
    require(gate.state() == RequestGate::State::discarding);
    require(!gate.enter());

    gate.returnToHold();
    require(gate.state() == RequestGate::State::held);
    gate.returnToHold();
    require(gate.state() == RequestGate::State::held);
    require(!gate.enter());

    require(gate.discard());
    gate.release();
    require(gate.state() == RequestGate::State::open);
    require(!gate.discard());
    gate.returnToHold();
    require(gate.state() == RequestGate::State::open);
    require(static_cast<bool>(gate.enter()));
}

/* A guest that ends behind a closed gate cannot stop until its GPU requests
 * complete, so a discarding gate completes each one, those already waiting and
 * those that arrive, with the device's answer for a request that did not run,
 * and never calls the device. The next guest finds a plain closed gate: its
 * requests wait and run, in order, when the gate opens. */
void aDiscardingGateCompletesRequestsWithoutRunningThem()
{
    auto device = std::make_unique<OrderedRequestDevice>(true, false);
    const auto* recorder = device.get();
    const auto gate = std::make_shared<RequestGate>();
    VhostUserServer server {std::move(device)};
    server.setRequestGate(gate);
    OrderedRequestRing requests {2};
    require(gate->hold(std::chrono::milliseconds {100}));

    withServerConnection(server, [&](int socket) {
        negotiateProtocolFeatures(socket, protocol::protocolFeatureReplyAck);
        configureMemory(socket, requests.ring().descriptor());
        const auto channels = startQueue(socket, requests.ring());
        writeKick(channels.kick);
        require(nothingRuns(requests, *recorder, channels.call.readEnd.get()));

        require(gate->discard());
        awaitCall(channels.call.readEnd.get());
        requests.requireDiscarded(2);
        require(recorder->calls().empty());

        requests.append(2);
        writeKick(channels.kick);
        awaitCall(channels.call.readEnd.get());
        requests.requireDiscarded(3);
        require(recorder->calls().empty());

        gate->returnToHold();
        requests.append(3);
        writeKick(channels.kick);
        pollfd call {.fd = channels.call.readEnd.get(), .events = POLLIN};
        require(::poll(&call, 1, 200) == 0);
        require(requests.ring().usedIndex() == 3);
        require(recorder->calls().empty());

        gate->release();
        awaitCall(channels.call.readEnd.get());
        require(requests.ring().usedIndex() == 4);
        require(requests.ring().usedElement(3).length == 1);
        require(requests.ring().memory()
                [OrderedRequestRing::responseOffset + 3] == 0xa0U + 4U);
        require(std::ranges::equal(
            recorder->calls(), std::array<std::uint8_t, 1> {4}));
    });
}

/* A ring the guest disabled is one it no longer waits on: a discarding gate
 * leaves its requests where they are, as a closed gate does, until the ring is
 * enabled again. */
void aDiscardingGateLeavesADisabledRingAlone()
{
    auto device = std::make_unique<OrderedRequestDevice>(true, true);
    auto* recorder = device.get();
    const auto gate = std::make_shared<RequestGate>();
    VhostUserServer server {std::move(device)};
    server.setRequestGate(gate);
    const OrderedRequestRing requests {2};
    require(gate->hold(std::chrono::milliseconds {100}));

    withServerConnection(server, [&](int socket) {
        negotiateProtocolFeatures(socket, protocol::protocolFeatureReplyAck);
        configureMemory(socket, requests.ring().descriptor());
        const auto channels = startQueue(socket, requests.ring(), 0, false);
        /* The gate's wake and a kick take the server over the rings; the
         * device's event source stays masked while the gate discards. */
        require(gate->discard());
        writeKick(channels.kick);
        require(nothingRuns(requests, *recorder, channels.call.readEnd.get()));

        const protocol::VringState enabled {.index = 0, .value = 1};
        sendRequestAndReadAcknowledgement(
            socket, protocol::VhostRequest::setVringEnable, bytesOf(enabled));
        awaitCall(channels.call.readEnd.get());
        requests.requireDiscarded(2);
        require(recorder->calls().empty());
    });
}

/* The Virtio-GPU control request a guest sends while it renders, header only:
 * a command that could not run as it stands, so that an answer that is not an
 * error shows it was not run. */
struct DiscardedControlRequest {
    protocol::GpuCommand command;
    std::uint32_t flags;
    std::uint64_t fenceId;
    std::uint32_t contextId;
    std::uint8_t ringIndex;
};

void aDiscardingGateAnswersGpuRequestsWithTheirFences()
{
    constexpr std::uint32_t header = sizeof(protocol::GpuControlHeader);
    constexpr std::size_t requestsOffset = 0x300;
    constexpr std::size_t responsesOffset = 0x800;
    constexpr std::size_t stride = 0x40;
    constexpr std::uint32_t both =
        protocol::gpuFlagFence | protocol::gpuFlagInfoRingIndex;
    /* Two requests wait, the second behind the first because both carry
     * fences, and one arrives afterwards. A display query, which the device
     * answers while the gate is held, is not one of them. */
    const std::array<DiscardedControlRequest, 3> discarded {{
        {protocol::GpuCommand::submit3d, both, 0x1000'0000'0000'0001ULL, 7, 2},
        {protocol::GpuCommand::resourceFlush, protocol::gpuFlagFence, 0x66, 0, 0},
        {protocol::GpuCommand::resourceFlush, protocol::gpuFlagFence, 0x77, 0, 0},
    }};
    const SplitRing ring;
    const auto memory = ring.memory();
    std::array<protocol::VirtqueueDescriptor, 8> descriptors {};
    std::uint16_t published = 0;
    const auto append = [&](const DiscardedControlRequest& request) {
        const std::uint16_t index = published;
        const std::uint16_t first = static_cast<std::uint16_t>(2U * index);
        const auto chain = requestChain(
            requestsOffset + index * stride, header,
            responsesOffset + index * stride, header, first);
        descriptors[first] = chain[0];
        descriptors[first + 1U] = chain[1];
        protocol::GpuControlHeader wire {};
        wire.type = static_cast<std::uint32_t>(request.command);
        wire.flags = request.flags;
        wire.fenceId = request.fenceId;
        wire.contextId = request.contextId;
        wire.ringIndex = request.ringIndex;
        wire.padding = {1, 2, 3};
        std::memcpy(memory.data() + requestsOffset + index * stride,
            &wire, sizeof(wire));
        std::memset(memory.data() + responsesOffset + index * stride, 0xa5,
            header);
        ring.writeDescriptors(descriptors);
        const std::array<std::uint16_t, 1> head {first};
        ring.writeHeads(head, index);
        ++published;
        ring.setAvailableIndex(published);
    };
    const auto requireAnswered = [&](std::uint16_t index) {
        const auto& request = discarded[index];
        require(ring.usedElement(index).id == 2U * index);
        require(ring.usedElement(index).length == header);
        protocol::GpuControlHeader answer {};
        std::memcpy(&answer, memory.data() + responsesOffset + index * stride,
            sizeof(answer));
        require(answer.type ==
            static_cast<std::uint32_t>(protocol::GpuResponse::okNoData));
        require(answer.flags == (request.flags & both));
        require(answer.fenceId == request.fenceId);
        require(answer.contextId == request.contextId);
        require(answer.ringIndex == request.ringIndex);
        require(answer.padding == std::array<std::uint8_t, 3> {});
    };

    const auto gate = std::make_shared<RequestGate>();
    const auto ownedServer =
        makeGpuVhostUserServer("127.0.0.1", 0, {}, 64, 64, false);
    ownedServer->setRequestGate(gate);
    require(gate->hold(std::chrono::milliseconds {100}));
    append(discarded[0]);
    append(discarded[1]);

    withServerConnection(*ownedServer, [&](int socket) {
        negotiateProtocolFeatures(socket, protocol::protocolFeatureReplyAck);
        configureMemory(socket, ring.descriptor());
        const auto channels = startQueue(socket, ring);
        writeKick(channels.kick);
        pollfd call {.fd = channels.call.readEnd.get(), .events = POLLIN};
        require(::poll(&call, 1, 200) == 0);
        require(ring.usedIndex() == 0);

        require(gate->discard());
        awaitCall(channels.call.readEnd.get());
        require(ring.usedIndex() == 2);
        requireAnswered(0);
        requireAnswered(1);

        append(discarded[2]);
        writeKick(channels.kick);
        awaitCall(channels.call.readEnd.get());
        require(ring.usedIndex() == 3);
        requireAnswered(2);

        /* The next guest finds a plain closed gate, and a request the host
         * must run (a flush) waits for the gate to open and then runs. */
        gate->returnToHold();
        const std::uint16_t index = published;
        const std::uint16_t first = static_cast<std::uint16_t>(2U * index);
        const auto chain = requestChain(
            requestsOffset + index * stride,
            sizeof(protocol::GpuResourceFlush),
            responsesOffset + index * stride, header, first);
        descriptors[first] = chain[0];
        descriptors[first + 1U] = chain[1];
        protocol::GpuResourceFlush wire {};
        wire.header.type =
            static_cast<std::uint32_t>(protocol::GpuCommand::resourceFlush);
        wire.rectangle = {.x = 0, .y = 0, .width = 1, .height = 1};
        wire.resourceId = 0x99;
        std::memcpy(memory.data() + requestsOffset + index * stride,
            &wire, sizeof(wire));
        ring.writeDescriptors(descriptors);
        const std::array<std::uint16_t, 1> head {first};
        ring.writeHeads(head, index);
        ++published;
        ring.setAvailableIndex(published);
        writeKick(channels.kick);
        require(::poll(&call, 1, 200) == 0);
        require(ring.usedIndex() == 3);

        gate->release();
        awaitCall(channels.call.readEnd.get());
        require(ring.usedIndex() == 4);
        require(ring.usedElement(3).length == header);
        protocol::GpuControlHeader answer {};
        std::memcpy(&answer, memory.data() + responsesOffset + index * stride,
            sizeof(answer));
        require(answer.type == static_cast<std::uint32_t>(
            protocol::GpuResponse::errorInvalidResource));
    });
}

/* The cursor queue has no response: its commands are consumed and completed
 * empty, whether the gate is held (the device has no cursor plane, so they
 * need nothing from the host) or discarding. */
void aClosedGateCompletesCursorCommandsEmpty()
{
    constexpr std::uint32_t header = sizeof(protocol::GpuControlHeader);
    constexpr std::size_t requestsOffset = 0x300;
    const SplitRing ring;
    const auto memory = ring.memory();
    std::array<protocol::VirtqueueDescriptor, 4> descriptors {};
    const auto writeCommand = [&](std::uint16_t index) {
        descriptors[index] = {
            .address = SplitRing::guestBase + requestsOffset + index * 0x40U,
            .length = header,
            .flags = 0,
            .next = 0,
        };
        protocol::GpuControlHeader wire {};
        wire.type = static_cast<std::uint32_t>(
            index == 1 ? protocol::GpuCommand::moveCursor
                       : protocol::GpuCommand::updateCursor);
        std::memcpy(memory.data() + requestsOffset + index * 0x40U,
            &wire, sizeof(wire));
    };
    for (std::uint16_t index = 0; index < 3; ++index)
        writeCommand(index);
    const std::array<std::uint16_t, 4> heads {0, 1, 2, 3};
    ring.writeDescriptors(descriptors);
    ring.writeHeads(std::span<const std::uint16_t> {heads}.first(3), 0);
    ring.setAvailableIndex(3);

    const auto gate = std::make_shared<RequestGate>();
    const auto ownedServer =
        makeGpuVhostUserServer("127.0.0.1", 0, {}, 64, 64, false);
    ownedServer->setRequestGate(gate);
    require(gate->hold(std::chrono::milliseconds {100}));

    withServerConnection(*ownedServer, [&](int socket) {
        negotiateProtocolFeatures(socket, protocol::protocolFeatureReplyAck);
        configureMemory(socket, ring.descriptor());
        const auto channels =
            startQueue(socket, ring, protocol::gpuCursorQueue);
        writeKick(channels.kick);
        awaitCall(channels.call.readEnd.get());
        require(ring.usedIndex() == 3);
        for (std::size_t index = 0; index < 3; ++index) {
            require(ring.usedElement(index).id == heads[index]);
            require(ring.usedElement(index).length == 0);
        }

        require(gate->discard());
        writeCommand(3);
        ring.writeDescriptors(descriptors);
        ring.writeHeads(std::span<const std::uint16_t> {heads}.subspan(3, 1), 3);
        ring.setAvailableIndex(4);
        writeKick(channels.kick);
        awaitCall(channels.call.readEnd.get());
        require(ring.usedIndex() == 4);
        require(ring.usedElement(3).id == heads[3]);
        require(ring.usedElement(3).length == 0);
    });
}

void validConfigurationProtocol(VhostUserServer& server)
{
    withServerConnection(server, [](int socket) {
        // A back-end that advertises VHOST_USER_F_PROTOCOL_FEATURES must
        // support protocol-feature discovery before SET_FEATURES.
        sendRequest(
            socket,
            protocol::VhostRequest::getProtocolFeatures,
            {},
            {},
            false);
        const auto offered = readValueReply<std::uint64_t>(
            socket, protocol::VhostRequest::getProtocolFeatures);
        require(
            (offered & protocol::protocolFeatureMultipleQueues) != 0);

        // MQ queue-count discovery is permitted after the feature was queried
        // and before the selected protocol-feature mask is sent.
        sendRequest(
            socket, protocol::VhostRequest::getQueueNum, {}, {}, false);
        require(readValueReply<std::uint64_t>(
                    socket, protocol::VhostRequest::getQueueNum) ==
                protocol::gpuQueueCount);

        constexpr std::uint64_t features =
            protocol::protocolFeatureMultipleQueues |
            protocol::protocolFeatureConfig;
        negotiateProtocolFeatures(socket, features);

        const auto reply = readConfig(socket, 0, sizeof(protocol::GpuConfig));
        const auto configuration = reply.as<protocol::GpuConfig>();
        require(reply.header.offset == 0);
        require(reply.header.size == sizeof(configuration));
        require(reply.header.flags == protocol::configFlagWritable);
        require(configuration.eventsRead == 0);
        require(configuration.scanoutCount == 1);
        require(configuration.capsetCount == protocol::venusCapsetIndex + 1U);

        const std::uint32_t clearEvents = UINT32_MAX;
        const protocol::ConfigHeader clearHeader {
            .offset = offsetof(protocol::GpuConfig, eventsClear),
            .size = sizeof(clearEvents),
            .flags = protocol::configFlagWritable,
        };
        const auto clearPayload = configPayload(clearHeader, bytesOf(clearEvents));
        sendRequestAndReadAcknowledgement(
            socket, protocol::VhostRequest::setConfig, clearPayload);

        const std::uint32_t restoredScanoutCount = 1;
        const protocol::ConfigHeader migrationHeader {
            .offset = offsetof(protocol::GpuConfig, scanoutCount),
            .size = sizeof(restoredScanoutCount),
            .flags = protocol::configFlagMigration,
        };
        const auto migrationPayload =
            configPayload(migrationHeader, bytesOf(restoredScanoutCount));
        sendRequestAndReadAcknowledgement(
            socket, protocol::VhostRequest::setConfig, migrationPayload);
    });
}

void invalidControlMessagesAreRejected(VhostUserServer& server)
{
    expectRejected(server, [](int socket) {
        auto descriptor = openTestDescriptor();
        const std::array descriptors {descriptor.get()};
        sendRequest(
            socket,
            protocol::VhostRequest::getFeatures,
            {},
            descriptors);
    });
    expectRejected(server, [](int socket) {
        sendDeviceFeatures(socket);
        const protocol::VringState enable {.index = 0, .value = 2};
        sendRequest(
            socket,
            protocol::VhostRequest::setVringEnable,
            bytesOf(enable));
    });
    expectRejected(server, [](int socket) {
        const protocol::VringState enable {.index = 0, .value = 1};
        sendRequest(
            socket,
            protocol::VhostRequest::setVringEnable,
            bytesOf(enable));
    });
    expectRejected(server, [](int socket) {
        const protocol::VringState queueSize {.index = 0, .value = 3};
        sendRequest(
            socket,
            protocol::VhostRequest::setVringNum,
            bytesOf(queueSize));
    });
    expectRejected(server, [](int socket) {
        protocol::VringAddress address {};
        address.flags = 1;
        sendRequest(
            socket,
            protocol::VhostRequest::setVringAddr,
            bytesOf(address));
    });
    expectRejected(server, [](int socket) {
        constexpr std::uint64_t encoded =
            protocol::vhostVringNoDescriptor | (1ULL << 9U);
        sendRequest(
            socket,
            protocol::VhostRequest::setVringCall,
            bytesOf(encoded));
    });
    expectRejected(server, [](int socket) {
        constexpr std::uint64_t queue = 0;
        sendRequest(
            socket,
            protocol::VhostRequest::setVringKick,
            bytesOf(queue));
    });
    expectRejected(server, [](int socket) {
        auto descriptor = openTestDescriptor();
        constexpr std::uint64_t queue = protocol::vhostVringNoDescriptor;
        const std::array descriptors {descriptor.get()};
        sendRequest(
            socket,
            protocol::VhostRequest::setVringKick,
            bytesOf(queue),
            descriptors);
    });
    expectRejected(server, [](int socket) {
        const protocol::VringState kick {.index = 0, .value = 0};
        sendRequest(
            socket,
            protocol::VhostRequest::vringKick,
            bytesOf(kick));
    });
    expectRejected(server, [](int socket) {
        sendDeviceFeatures(socket);
        constexpr std::uint64_t invalidFeatures =
            protocol::protocolFeatureInbandNotifications;
        sendRequest(
            socket,
            protocol::VhostRequest::setProtocolFeatures,
            bytesOf(invalidFeatures));
    });
    expectRejected(server, [](int socket) {
        constexpr std::uint64_t features =
            protocol::protocolFeatureInbandNotifications |
            protocol::protocolFeatureSlaveRequest |
            protocol::protocolFeatureReplyAck;
        negotiateProtocolFeatures(socket, features);
        const protocol::VringState kick {.index = 0, .value = 1};
        sendRequest(
            socket,
            protocol::VhostRequest::vringKick,
            bytesOf(kick));
    });
    expectRejected(server, [](int socket) {
        const protocol::VringState state {.index = 0, .value = 1};
        sendRequest(
            socket,
            protocol::VhostRequest::getVringBase,
            bytesOf(state));
    });
    expectRejected(server, [](int socket) {
        const ScratchBacking memory {memoryBackingName, 4096};
        const protocol::MemoryTableHeader table {
            .regionCount = 1,
            .padding = 1,
        };
        const protocol::MemoryRegion region {
            .guestAddress = 0x1000,
            .size = 4096,
            .userAddress = 0x1000'0000,
            .mmapOffset = 0,
        };
        std::array<std::uint8_t, sizeof(table) + sizeof(region)> payload {};
        std::memcpy(payload.data(), &table, sizeof(table));
        std::memcpy(
            payload.data() + sizeof(table), &region, sizeof(region));
        const std::array descriptors {memory.descriptor()};
        sendRequest(
            socket,
            protocol::VhostRequest::setMemTable,
            payload,
            descriptors);
    });
}

void invalidConfigurationMessagesAreRejected(VhostUserServer& server)
{
    const auto rejectSet = [&server](protocol::ConfigHeader header,
                                     std::span<const std::uint8_t> contents) {
        expectRejected(server, [&](int socket) {
            negotiateProtocolFeatures(
                socket, protocol::protocolFeatureConfig);
            const auto payload = configPayload(header, contents);
            sendRequest(
                socket, protocol::VhostRequest::setConfig, payload);
        });
    };

    const std::uint32_t value = 1;
    rejectSet(
        {
            .offset = offsetof(protocol::GpuConfig, eventsRead),
            .size = sizeof(value),
            .flags = protocol::configFlagWritable,
        },
        bytesOf(value));
    rejectSet(
        {
            .offset = offsetof(protocol::GpuConfig, eventsClear),
            .size = sizeof(value),
            .flags = 2,
        },
        bytesOf(value));
    rejectSet(
        {
            .offset = sizeof(protocol::GpuConfig) + 1U,
            .size = sizeof(value),
            .flags = protocol::configFlagMigration,
        },
        bytesOf(value));
    rejectSet(
        {
            .offset = offsetof(protocol::GpuConfig, eventsClear),
            .size = sizeof(value) + 1U,
            .flags = protocol::configFlagWritable,
        },
        bytesOf(value));

    withServerConnection(server, [](int socket) {
        negotiateProtocolFeatures(socket, protocol::protocolFeatureConfig);
        const protocol::ConfigHeader header {
            .offset = 0,
            .size = sizeof(protocol::GpuConfig),
            .flags = protocol::configFlagMigration,
        };
        const std::array<std::uint8_t, sizeof(protocol::GpuConfig)> zeros {};
        const auto payload = configPayload(header, zeros);
        sendRequest(
            socket,
            protocol::VhostRequest::getConfig,
            payload,
            {},
            false);
        protocol::VhostHeader response {};
        readExact(socket, &response, sizeof(response));
        require(
            response.request ==
            static_cast<std::uint32_t>(protocol::VhostRequest::getConfig));
        require((response.flags & protocol::vhostUserReply) != 0);
        require(response.size == 0);
    });
    expectRejected(server, [](int socket) {
        negotiateProtocolFeatures(socket, protocol::protocolFeatureConfig);
        const protocol::ConfigHeader header {
            .offset = 0,
            .size = sizeof(protocol::GpuConfig),
            .flags = protocol::configFlagWritable,
        };
        sendRequest(
            socket,
            protocol::VhostRequest::getConfig,
            bytesOf(header));
    });
}

void misalignedTranslatedRingsAreRejected(VhostUserServer& server)
{
    const ScratchBacking memoryDescriptor {memoryBackingName, 4096};
    expectRejected(server, [&](int socket) {
        negotiateProtocolFeatures(socket, protocol::protocolFeatureReplyAck);

        constexpr std::uint64_t guestBase = 0x1000;
        constexpr std::uint64_t skewedUserBase = 0x1000'0001;
        const protocol::MemoryRegion region {
            .guestAddress = guestBase,
            .size = 4096,
            .userAddress = skewedUserBase,
            .mmapOffset = 0,
        };
        const auto payload = memoryTablePayload(std::span {&region, 1U});
        const std::array memoryDescriptors {memoryDescriptor.descriptor()};
        sendRequestAndReadAcknowledgement(
            socket,
            protocol::VhostRequest::setMemTable,
            payload,
            memoryDescriptors);

        const protocol::VringState queueSize {.index = 0, .value = 8};
        sendRequestAndReadAcknowledgement(
            socket,
            protocol::VhostRequest::setVringNum,
            bytesOf(queueSize));
        /* Each opaque address satisfies its wire alignment, but translation
         * through the odd region base would produce odd host pointers. */
        const protocol::VringAddress addresses {
            .index = 0,
            .flags = 0,
            .descriptor = 0x1000'0010,
            .used = 0x1000'0200,
            .available = 0x1000'0100,
            .log = 0,
        };
        sendRequestAndReadAcknowledgement(
            socket,
            protocol::VhostRequest::setVringAddr,
            bytesOf(addresses));
        const protocol::VringState enable {.index = 0, .value = 1};
        sendRequestAndReadAcknowledgement(
            socket,
            protocol::VhostRequest::setVringEnable,
            bytesOf(enable));
        constexpr std::uint64_t pollingQueue =
            protocol::vhostVringNoDescriptor;
        sendRequest(
            socket,
            protocol::VhostRequest::setVringKick,
            bytesOf(pollingQueue));
        readAcknowledgement(
            socket, protocol::VhostRequest::setVringKick);
    });
}

enum class QueueDeviceCommand {
    displayInfo,
    contextCreate,
    resourceCreate2d,
};

struct QueueScenario final {
    bool descriptorNotification {true};
    std::uint16_t availableIndex {1};
    bool reservedDescriptorFlag {};
    bool reservedAvailableFlag {};
    bool pollingCompletion {};
    bool resetOwnerBeforeStart {};
    bool resetOwnerRecreatesContext {};
    bool reversedDescriptorOrder {};
    bool suppressInterrupt {};
    bool enableQueue {true};
    bool inbandNotification {};
    bool legacyFeatureNegotiation {};
    QueueDeviceCommand command {QueueDeviceCommand::displayInfo};
};

void queueNotificationProcessesQueue(
    VhostUserServer& server,
    QueueScenario scenario)
{
    const SplitRing ring;
    const auto memory = ring.memory();

    constexpr std::uint64_t guestBase = SplitRing::guestBase;
    constexpr std::size_t availableOffset = SplitRing::availableOffset;
    constexpr std::size_t requestOffset = 0x300;
    constexpr std::size_t responseOffset = 0x400;
    const bool createContext = scenario.resetOwnerRecreatesContext ||
        scenario.command == QueueDeviceCommand::contextCreate;
    const bool createResource =
        scenario.command == QueueDeviceCommand::resourceCreate2d;
    const auto requestLength = createContext ?
        sizeof(protocol::GpuContextCreate) :
        createResource ? sizeof(protocol::GpuResourceCreate2d) :
                         sizeof(protocol::GpuControlHeader);
    const std::uint32_t responseLength =
        createContext || createResource ?
        sizeof(protocol::GpuControlHeader) :
        sizeof(protocol::GpuDisplayInfo);
    auto descriptors = requestChain(
        requestOffset,
        static_cast<std::uint32_t>(requestLength),
        responseOffset,
        responseLength);
    if (scenario.reservedDescriptorFlag) {
        descriptors[0].flags =
            static_cast<std::uint16_t>(descriptors[0].flags | 8U);
    }
    if (scenario.reversedDescriptorOrder) {
        descriptors = {
            protocol::VirtqueueDescriptor {
                .address = guestBase + responseOffset,
                .length = responseLength,
                .flags = static_cast<std::uint16_t>(
                    protocol::descriptorWrite | protocol::descriptorNext),
                .next = 1,
            },
            protocol::VirtqueueDescriptor {
                .address = guestBase + requestOffset,
                .length = static_cast<std::uint32_t>(requestLength),
                .flags = 0,
                .next = 0,
            },
        };
    }
    ring.writeDescriptors(descriptors);
    if (createContext) {
        protocol::GpuContextCreate request {};
        request.header.type =
            static_cast<std::uint32_t>(protocol::GpuCommand::contextCreate);
        request.header.contextId = 41;
        request.contextInit = protocol::virglCapsetId;
        std::memcpy(memory.data() + requestOffset, &request, sizeof(request));
    } else if (createResource) {
        protocol::GpuResourceCreate2d request {};
        request.header.type = static_cast<std::uint32_t>(
            protocol::GpuCommand::resourceCreate2d);
        request.resourceId = 73;
        request.format = static_cast<std::uint32_t>(
            protocol::GpuFormat::b8g8r8a8Unorm);
        request.width = 4;
        request.height = 4;
        std::memcpy(memory.data() + requestOffset, &request, sizeof(request));
    } else {
        protocol::GpuControlHeader request {};
        request.type =
            static_cast<std::uint32_t>(protocol::GpuCommand::getDisplayInfo);
        std::memcpy(memory.data() + requestOffset, &request, sizeof(request));
    }
    constexpr std::array<std::uint16_t, 1> head {0};
    const std::uint16_t availableFlags =
        static_cast<std::uint16_t>(
            (scenario.suppressInterrupt ?
                 protocol::availableSuppressInterrupt : 0U) |
            (scenario.reservedAvailableFlag ? 2U : 0U));
    const std::uint16_t initialAvailableFlags = 0;
    std::memcpy(
        memory.data() + availableOffset,
        &initialAvailableFlags,
        sizeof(initialAvailableFlags));
    ring.writeHeads(head);
    constexpr std::uint8_t responseSentinel = 0xa5;
    std::memset(
        memory.data() + responseOffset,
        responseSentinel,
        sizeof(protocol::GpuDisplayInfo));

    withServerConnection(server, [&](int socket) {
        if (scenario.legacyFeatureNegotiation) {
            constexpr std::uint64_t deviceFeatures =
                protocol::virtioFeatureVersion1;
            sendRequest(
                socket,
                protocol::VhostRequest::setFeatures,
                bytesOf(deviceFeatures),
                {},
                false);
        } else {
            std::uint64_t protocolFeatures =
                protocol::protocolFeatureReplyAck;
            if (scenario.inbandNotification) {
                protocolFeatures |=
                    protocol::protocolFeatureInbandNotifications |
                    protocol::protocolFeatureSlaveRequest;
            }
            negotiateProtocolFeatures(socket, protocolFeatures);
        }
        configureMemory(socket, ring.descriptor());
        configureQueue(
            socket,
            ring,
            0,
            scenario.enableQueue && !scenario.legacyFeatureNegotiation);
        const protocol::VringState enable {.index = 0, .value = 1};

        constexpr std::uint64_t queue = 0;
        Pipe call;
        SocketPair backendChannel;
        if (scenario.inbandNotification) {
            backendChannel = attachBackendChannel(socket);
        } else if (scenario.pollingCompletion) {
            constexpr std::uint64_t pollingQueue =
                protocol::vhostVringNoDescriptor;
            sendRequestAndReadAcknowledgement(
                socket,
                protocol::VhostRequest::setVringCall,
                bytesOf(pollingQueue));
        } else {
            call = makePipe();
            const std::array callDescriptors {call.writeEnd.get()};
            sendRequestAndReadAcknowledgement(
                socket,
                protocol::VhostRequest::setVringCall,
                bytesOf(queue),
                callDescriptors);
        }

        if (scenario.resetOwnerBeforeStart) {
            sendRequestAndReadAcknowledgement(
                socket, protocol::VhostRequest::resetOwner, {});
            sendRequestAndReadAcknowledgement(
                socket,
                protocol::VhostRequest::setVringEnable,
                bytesOf(enable));
        }

        Pipe kick;
        if (scenario.inbandNotification) {
            // VRING_KICK travels over the main channel below.
        } else if (scenario.descriptorNotification) {
            kick = makePipe();
            const std::array kickDescriptors {kick.readEnd.get()};
            sendRequestAndReadAcknowledgement(
                socket,
                protocol::VhostRequest::setVringKick,
                bytesOf(queue),
                kickDescriptors);
        } else {
            constexpr std::uint64_t pollingQueue =
                protocol::vhostVringNoDescriptor;
            sendRequestAndReadAcknowledgement(
                socket,
                protocol::VhostRequest::setVringKick,
                bytesOf(pollingQueue));
        }

        auto& sharedAvailableFlags = *reinterpret_cast<std::uint16_t*>(
            memory.data() + availableOffset);
        std::atomic_ref<std::uint16_t>(sharedAvailableFlags)
            .store(availableFlags, std::memory_order_relaxed);
        ring.setAvailableIndex(scenario.availableIndex);
        if (scenario.inbandNotification) {
            const protocol::VringState inbandKick {.index = 0, .value = 0};
            sendRequest(
                socket,
                protocol::VhostRequest::vringKick,
                bytesOf(inbandKick));
            const int backend = backendChannel.descriptors[0].get();
            protocol::VhostHeader notification {};
            protocol::VringState notifiedQueue {};
            readExact(backend, &notification, sizeof(notification));
            readExact(backend, &notifiedQueue, sizeof(notifiedQueue));
            require(
                notification.request == static_cast<std::uint32_t>(
                    protocol::VhostSlaveRequest::vringCall));
            require(
                notification.flags ==
                (protocol::vhostUserVersion |
                 protocol::vhostUserNeedReply));
            require(notification.size == sizeof(notifiedQueue));
            require(notifiedQueue.index == 0);
            require(notifiedQueue.value == 0);

            replyToBackend(backend, notification);
            readAcknowledgement(
                socket, protocol::VhostRequest::vringKick);
            (void)getFeatures(socket);
        } else if (scenario.descriptorNotification) {
            writeKick(kick);
        }
        if (scenario.availableIndex > 8 ||
            scenario.reservedDescriptorFlag ||
            scenario.reservedAvailableFlag ||
            scenario.reversedDescriptorOrder) {
            waitForConnectionClose(socket);
            return;
        }
        if (scenario.inbandNotification) {
            // The subsequent main-channel reply above is the completion
            // synchronization point after the backend acknowledgement.
        } else if (scenario.pollingCompletion || scenario.suppressInterrupt) {
            require(::uml::testing::waitUntil(
                [&] { return ring.usedIndex() == 1; },
                std::chrono::seconds(2),
                std::chrono::steady_clock::duration::zero()));
            if (scenario.suppressInterrupt &&
                !scenario.pollingCompletion) {
                pollfd completion {.fd = call.readEnd.get(), .events = POLLIN};
                require(::poll(&completion, 1, 50) == 0);
            }
        } else {
            if (!scenario.enableQueue && !scenario.legacyFeatureNegotiation) {
                /* The GPU keeps a request on a ring the front end has not
                 * enabled, untouched, and answers it once it is. */
                pollfd completion {.fd = call.readEnd.get(), .events = POLLIN};
                require(::poll(&completion, 1, 200) == 0);
                require(ring.usedIndex() == 0);
                require(std::ranges::all_of(
                    memory.subspan(
                        responseOffset, sizeof(protocol::GpuDisplayInfo)),
                    [](std::uint8_t byte) {
                        return byte == responseSentinel;
                    }));
                sendRequestAndReadAcknowledgement(
                    socket,
                    protocol::VhostRequest::setVringEnable,
                    bytesOf(enable));
            }
            awaitCall(call.readEnd.get());
        }

        require(ring.usedIndex() == 1);
        protocol::GpuControlHeader response {};
        std::memcpy(
            &response, memory.data() + responseOffset, sizeof(response));
        require(
            response.type == static_cast<std::uint32_t>(
                createContext || createResource ?
                    protocol::GpuResponse::okNoData :
                    protocol::GpuResponse::okDisplayInfo));

        if (scenario.resetOwnerRecreatesContext) {
            /* The second identical context creation succeeds only if
             * RESET_OWNER retired device state, while retaining the reusable
             * memory table and notification endpoints. */
            sendRequestAndReadAcknowledgement(
                socket, protocol::VhostRequest::resetOwner, {});
            sendRequestAndReadAcknowledgement(
                socket,
                protocol::VhostRequest::setVringEnable,
                bytesOf(enable));
            const std::array kickDescriptors {kick.readEnd.get()};
            sendRequestAndReadAcknowledgement(
                socket,
                protocol::VhostRequest::setVringKick,
                bytesOf(queue),
                kickDescriptors);

            constexpr std::array<std::uint16_t, 1> secondHead {0};
            ring.writeHeads(secondHead, 1);
            std::memset(
                memory.data() + responseOffset,
                responseSentinel,
                sizeof(protocol::GpuControlHeader));
            ring.setAvailableIndex(2);
            writeKick(kick);

            awaitCall(call.readEnd.get());
            require(ring.usedIndex() == 2);
            std::memcpy(
                &response, memory.data() + responseOffset, sizeof(response));
            require(response.type == static_cast<std::uint32_t>(
                protocol::GpuResponse::okNoData));
        }
    });
}

void disconnectReconnectIsPristine(VhostUserServer& server)
{
    // Each helper invocation opens and closes a distinct transport connection.
    // The second identical command can succeed only if disconnect retired both
    // host bookkeeping and the corresponding renderer object from the first.
    for (unsigned connection = 0; connection < 2; ++connection) {
        queueNotificationProcessesQueue(
            server, {.command = QueueDeviceCommand::contextCreate});
    }
    for (unsigned connection = 0; connection < 2; ++connection) {
        queueNotificationProcessesQueue(
            server, {.command = QueueDeviceCommand::resourceCreate2d});
    }
}

/* A control request whose writable descriptors cannot hold its reply does not
 * run, and the connection survives it: with room for a response header it is
 * answered with an invalid-parameter error, and with less it completes with
 * nothing written. The repeated context create shows that the unanswered one
 * did not run, since it would have taken the ID. */
void shortResponseBuffersAreAnsweredWithoutRunningTheCommand(
    VhostUserServer& server)
{
    const SplitRing ring;
    const auto memory = ring.memory();
    struct Chain {
        std::size_t requestOffset;
        std::uint32_t requestLength;
        std::size_t responseOffset;
        std::uint32_t responseLength;
    };
    constexpr std::uint32_t header = sizeof(protocol::GpuControlHeader);
    constexpr std::uint32_t create = sizeof(protocol::GpuContextCreate);
    constexpr std::uint32_t displayInfo = sizeof(protocol::GpuDisplayInfo);
    constexpr std::size_t responsesOffset = 0x400;
    constexpr std::array chains {
        Chain {0x300, header, responsesOffset, header},
        Chain {0x320, create, 0x600, header - 1},
        Chain {0x380, create, 0x700, header},
        Chain {0x3e0, header, 0x800, displayInfo},
    };
    std::array<protocol::VirtqueueDescriptor, 2 * chains.size()> descriptors {};
    std::array<std::uint16_t, chains.size()> heads {};
    for (std::size_t index = 0; index < chains.size(); ++index) {
        const auto& chain = chains[index];
        const auto first = static_cast<std::uint16_t>(2 * index);
        heads[index] = first;
        const auto pair = requestChain(
            chain.requestOffset,
            chain.requestLength,
            chain.responseOffset,
            chain.responseLength,
            first);
        descriptors[first] = pair[0];
        descriptors[first + 1U] = pair[1];
    }
    for (const auto& chain : {chains[0], chains[3]}) {
        protocol::GpuControlHeader request {};
        request.type =
            static_cast<std::uint32_t>(protocol::GpuCommand::getDisplayInfo);
        std::memcpy(
            memory.data() + chain.requestOffset, &request, sizeof(request));
    }
    for (const auto& chain : {chains[1], chains[2]}) {
        protocol::GpuContextCreate request {};
        request.header.type =
            static_cast<std::uint32_t>(protocol::GpuCommand::contextCreate);
        request.header.contextId = 51;
        request.contextInit = protocol::virglCapsetId;
        std::memcpy(
            memory.data() + chain.requestOffset, &request, sizeof(request));
    }
    constexpr std::uint8_t responseSentinel = 0xa5;
    std::memset(memory.data() + responsesOffset, responseSentinel,
        memory.size() - responsesOffset);
    ring.publish(descriptors, heads);

    const auto responseType = [&](const Chain& chain) {
        protocol::GpuControlHeader response {};
        std::memcpy(
            &response, memory.data() + chain.responseOffset, sizeof(response));
        return static_cast<protocol::GpuResponse>(response.type);
    };
    const auto untouched = [&](std::size_t offset, std::size_t size) {
        return std::ranges::all_of(
            memory.subspan(offset, size),
            [](std::uint8_t byte) { return byte == responseSentinel; });
    };
    withServerConnection(server, [&](int socket) {
        negotiateProtocolFeatures(socket, protocol::protocolFeatureReplyAck);
        configureMemory(socket, ring.descriptor());
        const auto channels = startQueue(socket, ring);
        awaitCall(channels.call.readEnd.get());
        require(ring.usedIndex() == chains.size());
        for (std::size_t index = 0; index < chains.size(); ++index)
            require(ring.usedElement(index).id == heads[index]);

        require(ring.usedElement(0).length == header);
        require(responseType(chains[0]) ==
            protocol::GpuResponse::errorInvalidParameter);
        require(untouched(
            chains[0].responseOffset + header, displayInfo - header));

        require(ring.usedElement(1).length == 0);
        require(untouched(chains[1].responseOffset, header));

        require(ring.usedElement(2).length == header);
        require(responseType(chains[2]) == protocol::GpuResponse::okNoData);

        require(ring.usedElement(3).length == displayInfo);
        require(responseType(chains[3]) ==
            protocol::GpuResponse::okDisplayInfo);
    });
}

} // namespace

void runVhostUserProtocolTests()
{
    const auto before = descriptorCount();
    multipleDeferredCompletionsRetainTheirDescriptorChains();
    deferredCompletionSupportsFourQueues();
    completedPrefixNotifiesBeforeRetry();
    aDisabledRingKeepsTheBuffersTheDeviceFills();
    reservedFlagsOnARing(RingStage::enabled);
    reservedFlagsOnARing(RingStage::disabled);
    reservedFlagsOnARing(RingStage::tornDown);
    aRetiredRingServesTheNextDriver();
    aDisabledRingKeepsRequestsOnlyForADeviceThatAsksForThem();
    aGateDiscardsOnlyWhileItIsClosed();
    aDiscardingGateCompletesRequestsWithoutRunningThem();
    aDiscardingGateLeavesADisabledRingAlone();
    aDiscardingGateAnswersGpuRequestsWithTheirFences();
    aClosedGateCompletesCursorCommandsEmpty();
    heldRequestsRunInOrderAfterRelease();
    aDeviceThatDoesNotParkLeavesEveryRequestBehindAWaitingOne();
    aDeviceThatParksIsAnsweredBehindAWaitingRequest();
    aGateThatClosesAgainKeepsTheRestOfTheParkedList();
    aDiscardingGateCompletesTheParkedListOnce();
    aDisabledRingKeepsTheParkedListUntilItIsEnabled();
    aStoppedRingDropsTheParkedList();
    aDiscardingGateLeavesTheParkedListOfADisabledRingAlone();
    aRestartedRingHasNoParkedListBehindIt();
    aGateWakesTheServerAtAClosingOnlyWhenAsked();
    aDeviceIsToldOfEachClosingOnlyWhenItAsks();
    aHoldWaitsForTheDevicesNotice();
    aClosingThatFoundNoConnectionIsNotNoticedLater();
    aClosingDuringTheTeardownWaitsForTheDevicesReset();
    aClosingDuringAResetWaitsForTheNotice();
    aRingParksNoMoreThanItsSize();
    aRingParksNoMoreBytesThanItsBound();
    aBusyKeyKeepsItsRequestsInOrderAndNotTheOthers();
    aRequestOfTwoKeysWaitsForBothAndHoldsBackTheLater();
    theBytesKeptForAKeyAreBounded();
    theBytesKeptForTheOwnersOfARequestAreCounted();
    aClosedGateKeepsLaterRequestsBehindThoseThatWaitForAKey();
    aDiscardingGateCompletesWhatWaitsForAKey();
    aResetDropsWhatWaitsForAKey();
    theKeysOfWhatWaitsLiveAndDieWithItsEntries();
    theOwnersOfWhatWaitsAreKeptAndCounted();
    aPassRetiresWhatIsDueBeforeItAsksWhetherAKeyMayRun();
    aRingStoppedWhileTheGateIsHeldForgetsWhatWaitedForAKey();
    aPassWhileOneKeyIsBusyKeepsTheRequestOfTheFreeKeyBehind();
    aRingFullOfRequestsIsKeptWhole();
    aResetWithTheGateHeldLeavesNothingOfWhatWaited();
    aStoppedRingDropsWhatWaitsForAKey();
    aDisabledRingKeepsWhatWaitsForAKeyUntilItIsEnabled();
    aNewMemoryTableEndsWhatWaitsForAKey();
    aSecondConnectionHasNothingWaitingForAKeyBehindIt();
    aRequestTheDeviceAsksToRetryKeepsItsPlace();
    aRequestWithNothingWaitingIsOfferedOnceAndRunsAtOnce();
    aClosingInTheMiddleOfAPassIsToldBeforeTheNextRequestIsOffered();
    aNewMemoryTableEndsTheParkedList();
    aSecondConnectionHasNoParkedListBehindIt();
    aHoldThatBecomesADiscardIsStillToldToTheDevice();
    answeredKickRunsAfterItsReply();
    unansweredKickWaitsForTheQueue();
    kickWithoutAcknowledgementRunsTheQueue();
    heldRequestsSurviveADisabledRing(false);
    heldRequestsSurviveADisabledRing(true);
    holdWaitsForTheRunningRequestAndStopsTheNext();
    configChangeWaitsForTheBackendChannelAndRequiresAcknowledgement();
    configChangeWaitStillAnswersConfigReads();
    closedBackendChannelEndsTheConnectionQuietly();
    aWriteFailureThatMeansTheFrontEndLeftIsNotAFailure();
    sharedMemoryRequiresBackendAcknowledgements();
    sharedMemoryConfigurationRequiresNegotiation();
    standardizedSharedMemoryNegotiationBatchesBackendRequestsBeforeReply();
    rejectedSharedMemoryActionClosesBackendChannel();
    {
        const auto ownedServer = makeGpuVhostUserServer(
            "127.0.0.1", 0, {}, 64, 64, false);
        auto& server = *ownedServer;
        validConfigurationProtocol(server);
        invalidControlMessagesAreRejected(server);
        invalidConfigurationMessagesAreRejected(server);
        misalignedTranslatedRingsAreRejected(server);
        queueNotificationProcessesQueue(server, {});
        queueNotificationProcessesQueue(
            server, {.descriptorNotification = false});
        queueNotificationProcessesQueue(
            server, {.availableIndex = 9});
        queueNotificationProcessesQueue(
            server, {.reservedDescriptorFlag = true});
        queueNotificationProcessesQueue(
            server, {.reservedAvailableFlag = true});
        queueNotificationProcessesQueue(
            server, {.pollingCompletion = true});
        queueNotificationProcessesQueue(
            server, {.resetOwnerBeforeStart = true});
        queueNotificationProcessesQueue(
            server, {.resetOwnerRecreatesContext = true});
        disconnectReconnectIsPristine(server);
        shortResponseBuffersAreAnsweredWithoutRunningTheCommand(server);
        queueNotificationProcessesQueue(
            server, {.reversedDescriptorOrder = true});
        queueNotificationProcessesQueue(
            server, {.suppressInterrupt = true});
        queueNotificationProcessesQueue(
            server, {.enableQueue = false});
        queueNotificationProcessesQueue(
            server, {.inbandNotification = true});
        queueNotificationProcessesQueue(
            server, {.legacyFeatureNegotiation = true});
    }
    require(descriptorCount() == before);
}

} // namespace uml::gpu::testing
