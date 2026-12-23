// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

/*
 * The thread that runs the multicast DNS bridge (mdns_bridge.hpp) for the
 * provider, over the system's DNS service discovery (dns_sd). It exists only
 * while the link is open and a list of types is set: with neither, nothing
 * runs, nothing is asked of the system and the guest's multicast is dropped as
 * any other.
 *
 * One thread owns every dns_sd reference and the bridge. The other threads tell
 * it the list, the link's state and the guest's questions.
 */

#include "dns_frames.hpp"
#include "mdns_bridge.hpp"
#include "platform/descriptor.hpp"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <span>
#include <stop_token>
#include <string>
#include <thread>
#include <vector>

#ifndef UML_SLIRP_TESTING
#define UML_SLIRP_TESTING 0
#endif

typedef struct _DNSServiceRef_t* DNSServiceRef;

namespace uml::network::mdns {

/* dns_sd over one shared connection. */
class SystemDiscovery final : public Discovery {
public:
    explicit SystemDiscovery(std::uint32_t interface_index) noexcept;
    SystemDiscovery(const SystemDiscovery&) = delete;
    SystemDiscovery& operator=(const SystemDiscovery&) = delete;
    ~SystemDiscovery() override;

    std::int32_t browse(const std::string& type, Token& token) noexcept override;
    std::int32_t query(const std::string& name, std::uint16_t type, Token& token) noexcept override;
    void release(Token token) noexcept override;
    void close() noexcept override;
    void set_client(Client& client) noexcept override {
        client_ = &client;
    }

    /* The connection to poll, or -1 without one. */
    [[nodiscard]] int descriptor() const noexcept;
    /* Reads what the service sent, when the descriptor is readable. */
    void process() noexcept;
    /* Whether the connection is gone since the last close. */
    [[nodiscard]] bool lost() const noexcept {
        return lost_;
    }

private:
    struct Operation;

    [[nodiscard]] std::int32_t connect() noexcept;
    void note(std::int32_t error) noexcept;
    [[nodiscard]] std::int32_t start(
        Token& token, const std::function<std::int32_t(Operation&)>& ask) noexcept;

    std::uint32_t interface_index_{};
    DNSServiceRef connection_{};
    Client* client_{};
    std::map<Token, std::unique_ptr<Operation>> operations_;
    Token next_{1};
    bool lost_{};
};

/* Guest datagrams waiting for the thread; more are dropped, as the guest
 * repeats its questions. */
inline constexpr std::size_t inbox_limit = 32;

class Relay final {
public:
    using FrameSink = std::function<void(std::span<const std::uint8_t>)>;

    Relay() = default;
    Relay(const Relay&) = delete;
    Relay& operator=(const Relay&) = delete;
    ~Relay();

    /* The types to answer, as parse_types gives them; none turns the relay off.
     * A change takes effect at once and lasts across stop and start. Any
     * thread. */
    void configure(std::vector<std::string> types) noexcept;
    /* The link opened: frames for the guest go to `sink`, which the relay's
     * thread calls. The caller blocks the guest timer around this call, as for
     * any host thread. */
    void start(FrameSink sink) noexcept;
    /* The link closed: every browse ends and no frame reaches the sink after
     * this returns. */
    void stop() noexcept;
    /* Whether the guest's multicast DNS questions are for the relay. */
    [[nodiscard]] bool active() const noexcept {
        return active_.load(std::memory_order_acquire);
    }
    /* A guest question. It copies `message`. */
    void submit(const dns::Endpoints& from, std::span<const std::uint8_t> message) noexcept;

#if UML_SLIRP_TESTING
    /* kDNSServiceInterfaceIndexLocalOnly keeps a test off the network. Applies
     * to the next thread the relay starts. */
    void set_interface_for_testing(std::uint32_t index) noexcept {
        interface_index_ = index;
    }
    /* Whether a thread is running. */
    [[nodiscard]] bool running_for_testing() noexcept;
#endif

private:
    struct Incoming {
        dns::Endpoints from;
        std::vector<std::uint8_t> message;
    };

    /* Starts or ends the thread to match the list and the link; holds
     * control_mutex_. */
    void settle_thread() noexcept;
    void end_thread() noexcept;
    void run(std::stop_token stop_token) noexcept;
    void wake() noexcept;

    /* Serializes configure, start and stop, and owns the thread. */
    std::mutex control_mutex_;
    std::jthread worker_;
    std::array<uml::platform::UniqueDescriptor, 2> wake_pipe_;
    bool open_{};
    FrameSink sink_;

    /* What the thread reads. */
    std::mutex inbox_mutex_;
    std::vector<std::string> types_;
    std::deque<Incoming> inbox_;
    std::uint64_t revision_{};

    std::atomic<bool> active_{};
    std::uint32_t interface_index_{};
};

} // namespace uml::network::mdns
