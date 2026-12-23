// SPDX-License-Identifier: GPL-2.0-or-later
#include "mdns_relay.hpp"

#include "dns_message.hpp"
#include "host_addresses.hpp"
#include "platform/guest_timer_mask.hpp"

#include <dns_sd.h>
#include <poll.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <optional>
#include <system_error>
#include <utility>

namespace uml::network::mdns {
namespace {

/* The host's addresses are read again after this long. */
constexpr std::chrono::seconds address_age{1};

bool connection_is_gone(DNSServiceErrorType error) noexcept {
    return error == kDNSServiceErr_ServiceNotRunning || error == kDNSServiceErr_DefunctConnection;
}

void report_line(const char* what, std::int32_t code) noexcept {
    if (code == 0)
        std::fprintf(stderr, "Darwin user network: %s\n", what);
    else
        std::fprintf(stderr, "Darwin user network: %s (%d)\n", what, code);
}

/* The host's own addresses, which the guest is never told. */
class OwnAddresses final {
public:
    [[nodiscard]] bool contains(const dns::Ipv4Address& address) noexcept {
        const auto now = Clock::now();
        if (!table_ || now - read_at_ >= address_age) {
            try {
                table_ = read_host_addresses();
            } catch (...) {
                table_.reset();
            }
            read_at_ = now;
        }
        /* A table that cannot be read refuses every address. */
        return !table_ || table_->contains(address);
    }

private:
    std::optional<HostAddresses> table_;
    Clock::time_point read_at_{};
};

bool create_wake_pipe(std::array<uml::platform::UniqueDescriptor, 2>& ends) noexcept {
    std::array<int, 2> descriptors{};
    if (::pipe(descriptors.data()) != 0)
        return false;
    ends[0].reset(descriptors[0]);
    ends[1].reset(descriptors[1]);
    for (const auto& end : ends)
        if (!uml::platform::configureDescriptor(
                end.get(), {.closeOnExec = true, .nonblocking = true}))
            return false;
    return true;
}

} // namespace

struct SystemDiscovery::Operation {
    SystemDiscovery* owner{};
    Token token{};
    DNSServiceRef reference{};

    static void DNSSD_API browsed(DNSServiceRef, DNSServiceFlags flags,
        std::uint32_t interface_index, DNSServiceErrorType error, const char* name,
        const char* type, const char* domain, void* context) noexcept {
        const auto& operation = *static_cast<Operation*>(context);
        /* The client may release this operation in the call. */
        auto* const client = operation.owner->client_;
        const Token token = operation.token;
        operation.owner->note(error);
        if (client == nullptr)
            return;
        if (error != kDNSServiceErr_NoError) {
            client->failed(token, error);
            return;
        }
        char full[kDNSServiceMaxDomainName];
        if (DNSServiceConstructFullName(full, name, type, domain) == kDNSServiceErr_NoError)
            client->discovered(token, (flags & kDNSServiceFlagsAdd) != 0, interface_index, full);
    }

    static void DNSSD_API answered(DNSServiceRef, DNSServiceFlags flags,
        std::uint32_t interface_index, DNSServiceErrorType error, const char*, std::uint16_t type,
        std::uint16_t, std::uint16_t length, const void* data, std::uint32_t,
        void* context) noexcept {
        const auto& operation = *static_cast<Operation*>(context);
        auto* const client = operation.owner->client_;
        const Token token = operation.token;
        operation.owner->note(error);
        if (client == nullptr)
            return;
        if (error != kDNSServiceErr_NoError) {
            client->failed(token, error);
            return;
        }
        client->resolved(token, (flags & kDNSServiceFlagsAdd) != 0, interface_index, type,
            {static_cast<const std::uint8_t*>(data), length});
    }
};

SystemDiscovery::SystemDiscovery(std::uint32_t interface_index) noexcept
    : interface_index_(interface_index) {}

SystemDiscovery::~SystemDiscovery() {
    close();
}

std::int32_t SystemDiscovery::connect() noexcept {
    if (connection_ != nullptr)
        return kDNSServiceErr_NoError;
    DNSServiceRef connection{};
    const auto error = DNSServiceCreateConnection(&connection);
    if (error == kDNSServiceErr_NoError)
        connection_ = connection;
    return error;
}

void SystemDiscovery::note(std::int32_t error) noexcept {
    if (connection_is_gone(error))
        lost_ = true;
}

std::int32_t SystemDiscovery::start(
    Token& token, const std::function<std::int32_t(Operation&)>& ask) noexcept {
    try {
        if (const auto error = connect(); error != kDNSServiceErr_NoError) {
            note(error);
            return error;
        }
        auto operation = std::make_unique<Operation>();
        operation->owner = this;
        operation->token = next_;
        operation->reference = connection_;
        /* The entry is made first: an operation the system holds is never
         * left without one. */
        auto& slot = operations_[next_];
        slot = std::move(operation);
        const std::int32_t error = ask(*slot);
        if (error != kDNSServiceErr_NoError) {
            operations_.erase(next_);
            note(error);
            return error;
        }
        token = next_++;
        if (next_ == 0)
            next_ = 1;
        return kDNSServiceErr_NoError;
    } catch (...) {
        operations_.erase(next_);
        return kDNSServiceErr_NoMemory;
    }
}

std::int32_t SystemDiscovery::browse(const std::string& type, Token& token) noexcept {
    return start(token, [&](Operation& operation) {
        return DNSServiceBrowse(&operation.reference, kDNSServiceFlagsShareConnection,
            interface_index_, type.c_str(), "local.", &Operation::browsed, &operation);
    });
}

std::int32_t SystemDiscovery::query(
    const std::string& name, std::uint16_t type, Token& token) noexcept {
    return start(token, [&](Operation& operation) {
        return DNSServiceQueryRecord(&operation.reference, kDNSServiceFlagsShareConnection,
            interface_index_, name.c_str(), type, kDNSServiceClass_IN, &Operation::answered,
            &operation);
    });
}

void SystemDiscovery::release(Token token) noexcept {
    const auto found = operations_.find(token);
    if (found == operations_.end())
        return;
    /* A connection that is gone takes its operations with it, in close(). */
    if (!lost_)
        DNSServiceRefDeallocate(found->second->reference);
    operations_.erase(found);
}

void SystemDiscovery::close() noexcept {
    /* Deallocating the shared connection ends every operation it carries. */
    if (connection_ != nullptr)
        DNSServiceRefDeallocate(connection_);
    connection_ = nullptr;
    operations_.clear();
    lost_ = false;
}

int SystemDiscovery::descriptor() const noexcept {
    return connection_ != nullptr && !lost_ ? DNSServiceRefSockFD(connection_) : -1;
}

void SystemDiscovery::process() noexcept {
    if (connection_ != nullptr && DNSServiceProcessResult(connection_) != kDNSServiceErr_NoError)
        lost_ = true;
}

Relay::~Relay() {
    stop();
}

void Relay::configure(std::vector<std::string> types) noexcept {
    std::lock_guard control{control_mutex_};
    {
        std::lock_guard lock{inbox_mutex_};
        if (types == types_)
            return;
        types_ = std::move(types);
        ++revision_;
    }
    settle_thread();
}

void Relay::start(FrameSink sink) noexcept {
    std::lock_guard control{control_mutex_};
    try {
        sink_ = std::move(sink);
    } catch (...) {
        return;
    }
    open_ = true;
    settle_thread();
}

void Relay::stop() noexcept {
    std::lock_guard control{control_mutex_};
    open_ = false;
    settle_thread();
    sink_ = nullptr;
}

void Relay::settle_thread() noexcept {
    bool wanted = false;
    {
        std::lock_guard lock{inbox_mutex_};
        wanted = open_ && !types_.empty();
    }
    if (!wanted) {
        end_thread();
        return;
    }
    if (worker_.joinable()) {
        wake();
        return;
    }
    {
        std::lock_guard lock{inbox_mutex_};
        if (!create_wake_pipe(wake_pipe_)) {
            report_line("local discovery cannot start", errno);
            return;
        }
    }
    try {
        /* The guest's clock is SIGALRM on its CPU thread alone. */
        const uml::platform::ScopedGuestTimerBlock timer_block(
            "blocking the UML timer around the local discovery thread");
        worker_ = std::jthread{[this](std::stop_token stop_token) { run(stop_token); }};
    } catch (const std::system_error& error) {
        report_line("local discovery cannot start", error.code().value());
        return;
    }
    active_.store(true, std::memory_order_release);
    report_line("local discovery is on for listed service types", 0);
}

void Relay::end_thread() noexcept {
    active_.store(false, std::memory_order_release);
    if (worker_.joinable()) {
        worker_.request_stop();
        wake();
        worker_.join();
    }
    std::lock_guard lock{inbox_mutex_};
    wake_pipe_[0].reset();
    wake_pipe_[1].reset();
    inbox_.clear();
}

void Relay::submit(const dns::Endpoints& from, std::span<const std::uint8_t> message) noexcept {
    try {
        /* The pipe is made and closed under the same lock. */
        std::lock_guard lock{inbox_mutex_};
        if (inbox_.size() >= inbox_limit)
            return;
        inbox_.push_back({from, {message.begin(), message.end()}});
        wake();
    } catch (...) {
    }
}

void Relay::wake() noexcept {
    const std::uint8_t value = 1;
    if (wake_pipe_[1].get() >= 0)
        (void)::write(wake_pipe_[1].get(), &value, sizeof(value));
}

#if UML_SLIRP_TESTING
bool Relay::running_for_testing() noexcept {
    std::lock_guard control{control_mutex_};
    return worker_.joinable();
}
#endif

void Relay::run(std::stop_token stop_token) noexcept {
    try {
        SystemDiscovery discovery{interface_index_};
        OwnAddresses own;
        bool told = false;
        const Surroundings surroundings{
            .send =
                [this, &told](std::span<const std::uint8_t> frame) {
                    if (!std::exchange(told, true))
                        report_line("local discovery sent the guest its first answer", 0);
                    sink_(frame);
                },
            .own_address = [&own](
                               const dns::Ipv4Address& address) { return own.contains(address); },
            .now = [] { return Clock::now(); },
            .report = report_line,
        };
        std::optional<Bridge> bridge;
        std::uint64_t revision = 0;
        while (!stop_token.stop_requested()) {
            {
                std::vector<std::string> types;
                bool changed = false;
                {
                    std::lock_guard lock{inbox_mutex_};
                    changed = revision != revision_;
                    revision = revision_;
                    if (changed)
                        types = types_;
                }
                /* The list changed: everything found under the old one ends. */
                if (changed) {
                    bridge.reset();
                    bridge.emplace(discovery, std::move(types), surroundings);
                }
            }
            std::array<pollfd, 2> descriptors{
                {{wake_pipe_[0].get(), POLLIN, 0}, {discovery.descriptor(), POLLIN, 0}}};
            int timeout = -1;
            if (bridge)
                if (const auto next = bridge->deadline()) {
                    const auto left =
                        std::chrono::ceil<std::chrono::milliseconds>(*next - Clock::now()).count();
                    timeout = static_cast<int>(std::clamp<decltype(left)>(left, 0, 60'000));
                }
            const int ready = ::poll(descriptors.data(), descriptors.size(), timeout);
            if (stop_token.stop_requested())
                break;
            if (ready < 0 && errno != EINTR) {
                report_line("local discovery stops", errno);
                break;
            }
            if ((descriptors[0].revents & POLLIN) != 0) {
                std::array<std::uint8_t, 64> buffer{};
                while (::read(wake_pipe_[0].get(), buffer.data(), buffer.size()) > 0)
                    ;
            }
            std::deque<Incoming> incoming;
            {
                std::lock_guard lock{inbox_mutex_};
                incoming.swap(inbox_);
            }
            if (!bridge)
                continue;
            if (ready > 0 && (descriptors[1].revents & (POLLIN | POLLERR | POLLHUP)) != 0)
                discovery.process();
            for (const auto& question : incoming)
                bridge->question(question.from, question.message);
            if (discovery.lost())
                bridge->connection_lost();
            bridge->tick();
        }
    } catch (...) {
        report_line("local discovery stops", ENOMEM);
    }
    active_.store(false, std::memory_order_release);
}

} // namespace uml::network::mdns
