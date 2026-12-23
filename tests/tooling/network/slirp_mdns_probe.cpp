/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * The guest's multicast DNS questions are answered from the system's DNS
 * service discovery, for the listed types only and only while the setting is
 * on.
 *
 * The probe confines the bridge to kDNSServiceInterfaceIndexLocalOnly and
 * registers the services and the host it looks for in the system's local-only
 * registry, so nothing goes to any network and no other machine's service is
 * seen. It drives the provider as a guest does: nothing is answered while the
 * setting is off; a listed type is answered with the pointer, the service, the
 * text and the address; another type is not answered; a service that leaves is
 * taken back; and the setting changes while the link runs and lasts across a
 * stop and an open. The wire rules and the bounds are the unit test
 * network-mdns-bridge.
 */
#include "dns_message.hpp"
#include "provider.hpp"
#include "slirp_tcp_harness.hpp"

#include <dns_sd.h>

#include <arpa/inet.h>
#include <poll.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace {

using namespace slirp_harness;
namespace dns = uml::network::dns;
using Address = std::array<std::uint8_t, 4>;
using Bytes = std::vector<std::uint8_t>;
using Clock = std::chrono::steady_clock;

constexpr std::uint32_t local_only = kDNSServiceInterfaceIndexLocalOnly;
constexpr Address group{224, 0, 0, 251};
constexpr Address responder{10, 0, 2, 2};
constexpr Address printer_address{192, 0, 2, 10};
constexpr std::uint16_t mdns_port = 5353;
constexpr std::uint16_t type_ptr = 12;
constexpr std::uint16_t type_txt = 16;
constexpr std::uint16_t type_srv = 33;
constexpr const char* listed = "_umlbridge._tcp";
constexpr const char* unlisted = "_umlother._tcp";
constexpr std::string_view txt_entry = "rp=ipp/print";

int failures;

void check(bool passed, const char* what) {
    if (passed) {
        std::printf("ok: %s\n", what);
        return;
    }
    std::fprintf(stderr, "failed: %s\n", what);
    failures++;
}

Bytes wire(const std::string& presentation) {
    return dns::wire_name(presentation).value_or(Bytes{});
}

/* --- the probe's local-only registrations ------------------------------- */

void DNSSD_API registered(DNSServiceRef, DNSServiceFlags, DNSServiceErrorType, const char*,
    const char*, const char*, void*) {}

void DNSSD_API recorded(DNSServiceRef, DNSRecordRef, DNSServiceFlags, DNSServiceErrorType, void*) {}

class Registry final {
public:
    Registry() {
        if (DNSServiceCreateConnection(&connection_) != kDNSServiceErr_NoError)
            connection_ = nullptr;
    }
    Registry(const Registry&) = delete;
    Registry& operator=(const Registry&) = delete;
    ~Registry() {
        /* The shared connection ends every registration with it. */
        if (connection_ != nullptr)
            DNSServiceRefDeallocate(connection_);
    }

    bool add_host(const std::string& name, const Address& address) {
        if (connection_ == nullptr)
            return false;
        DNSRecordRef record = nullptr;
        const auto error = DNSServiceRegisterRecord(connection_, &record, kDNSServiceFlagsUnique,
            local_only, name.c_str(), kDNSServiceType_A, kDNSServiceClass_IN,
            static_cast<std::uint16_t>(address.size()), address.data(), 120, &recorded, nullptr);
        process();
        return error == kDNSServiceErr_NoError;
    }

    DNSServiceRef add_service(const std::string& instance, const char* type,
        const std::string& host, std::uint16_t port) {
        if (connection_ == nullptr)
            return nullptr;
        std::string txt(1, static_cast<char>(txt_entry.size()));
        txt += txt_entry;
        DNSServiceRef reference = connection_;
        const auto error = DNSServiceRegister(&reference, kDNSServiceFlagsShareConnection,
            local_only, instance.c_str(), type, "local.", host.c_str(), htons(port),
            static_cast<std::uint16_t>(txt.size()), txt.data(), &registered, nullptr);
        process();
        return error == kDNSServiceErr_NoError ? reference : nullptr;
    }

    void remove(DNSServiceRef reference) {
        if (reference != nullptr)
            DNSServiceRefDeallocate(reference);
    }

private:
    /* Reads the daemon's replies, so none is left in the way. */
    void process() {
        pollfd waiting{DNSServiceRefSockFD(connection_), POLLIN, 0};
        const auto deadline = Clock::now() + std::chrono::seconds{2};
        while (Clock::now() < deadline && ::poll(&waiting, 1, 200) > 0) {
            if (DNSServiceProcessResult(connection_) != kDNSServiceErr_NoError)
                return;
        }
    }

    DNSServiceRef connection_{};
};

/* --- the guest ---------------------------------------------------------- */

/* A PTR question for `type`, asking for a unicast reply as Android does at
 * first. */
Bytes question_frame(const std::string& type, bool unicast) {
    Bytes message(12, 0);
    put16(message, 4, 1);
    const auto name = wire(type + ".local.");
    message.insert(message.end(), name.begin(), name.end());
    message.resize(message.size() + 4);
    put16(message, message.size() - 4, type_ptr);
    put16(message, message.size() - 2, static_cast<std::uint16_t>(unicast ? 0x8001 : 1));

    const std::size_t udp_length = 8 + message.size();
    Bytes frame(14 + 20 + udp_length, 0);
    const std::uint8_t group_mac[] = {0x01, 0x00, 0x5e, 0x00, 0x00, 0xfb};
    std::copy(std::begin(group_mac), std::end(group_mac), frame.begin());
    std::copy(guest_mac.begin(), guest_mac.end(), frame.begin() + 6);
    put16(frame, 12, 0x0800);
    frame[14] = 0x45;
    put16(frame, 16, static_cast<std::uint16_t>(20 + udp_length));
    put16(frame, 20, 0x4000);
    frame[22] = 255;
    frame[23] = IPPROTO_UDP;
    std::copy(guest_ip.begin(), guest_ip.end(), frame.begin() + 26);
    std::copy(group.begin(), group.end(), frame.begin() + 30);
    put16(frame, 24, checksum_fold(checksum_add(0, &frame[14], 20)));
    put16(frame, 34, mdns_port);
    put16(frame, 36, mdns_port);
    put16(frame, 38, static_cast<std::uint16_t>(udp_length));
    std::copy(message.begin(), message.end(), frame.begin() + 42);
    std::uint32_t sum = checksum_add(0, &frame[26], 8);
    sum += IPPROTO_UDP;
    sum += static_cast<std::uint32_t>(udp_length);
    sum = checksum_add(sum, &frame[34], udp_length);
    put16(frame, 40, checksum_fold(sum));
    return frame;
}

struct Record {
    Bytes name;
    std::uint16_t type{};
    std::uint32_t ttl{};
    Bytes data;
};

/* The records of a multicast DNS response from the gateway, or nothing for
 * any other frame. The bridge does not compress its names. */
std::optional<std::vector<Record>> response_records(const Bytes& frame) {
    if (frame.size() < 42 + 12 || get16(frame, 12) != 0x0800 || frame[23] != IPPROTO_UDP ||
        get16(frame, 34) != mdns_port ||
        !std::equal(responder.begin(), responder.end(), frame.begin() + 26))
        return std::nullopt;
    const Bytes message(frame.begin() + 42, frame.end());
    if ((message[2] & 0x80) == 0)
        return std::nullopt;
    std::size_t at = 12;
    const auto skip_name = [&]() -> std::optional<Bytes> {
        const std::size_t start = at;
        while (at < message.size() && message[at] != 0) {
            if ((message[at] & 0xc0) != 0)
                return std::nullopt;
            at += message[at] + 1U;
        }
        if (at >= message.size())
            return std::nullopt;
        ++at;
        return Bytes(message.begin() + static_cast<std::ptrdiff_t>(start),
            message.begin() + static_cast<std::ptrdiff_t>(at));
    };
    for (std::uint16_t index = 0; index < get16(message, 4); ++index) {
        if (!skip_name())
            return std::nullopt;
        at += 4;
    }
    const std::size_t count = get16(message, 6) + get16(message, 8) + get16(message, 10);
    std::vector<Record> records;
    for (std::size_t index = 0; index < count; ++index) {
        auto name = skip_name();
        if (!name || at + 10 > message.size())
            return std::nullopt;
        Record record{std::move(*name), get16(message, at), get32(message, at + 4), {}};
        const std::size_t length = get16(message, at + 8);
        at += 10;
        if (at + length > message.size())
            return std::nullopt;
        record.data.assign(message.begin() + static_cast<std::ptrdiff_t>(at),
            message.begin() + static_cast<std::ptrdiff_t>(at + length));
        at += length;
        records.push_back(std::move(record));
    }
    return records;
}

class Guest final {
public:
    explicit Guest(uml::network::SlirpProvider& provider) : provider_(provider) {}

    bool send(const Bytes& frame) {
        return provider_.write({reinterpret_cast<const std::byte*>(frame.data()), frame.size()}) ==
            0;
    }

    /* Every record the gateway sends in `time`, or until `enough` says the
	 * records seen so far will do. */
    template <class Enough>
    std::vector<Record> listen(std::chrono::milliseconds time, Enough enough) {
        const auto deadline = Clock::now() + time;
        std::array<std::byte, 2048> buffer{};
        std::vector<Record> seen;
        while (Clock::now() < deadline && !enough(seen)) {
            const int length = provider_.read(buffer);
            if (length <= 0) {
                pollfd descriptor{provider_.irq_fd(), POLLIN, 0};
                (void)::poll(&descriptor, 1, 10);
                continue;
            }
            const auto* bytes = reinterpret_cast<const std::uint8_t*>(buffer.data());
            auto records = response_records(Bytes(bytes, bytes + length));
            if (records)
                seen.insert(seen.end(), records->begin(), records->end());
        }
        return seen;
    }

    std::vector<Record> listen(std::chrono::milliseconds time) {
        return listen(time, [](const std::vector<Record>&) { return false; });
    }

private:
    uml::network::SlirpProvider& provider_;
};

const Record* find(const std::vector<Record>& records, std::uint16_t type, const Bytes& name) {
    for (const auto& record : records)
        if (record.type == type && dns::same_name(record.name, name))
            return &record;
    return nullptr;
}

/* The pointer from `type` to `instance`, with a time to live of zero when
 * `gone`. */
bool points(
    const std::vector<Record>& records, const Bytes& type, const Bytes& instance, bool gone) {
    return std::any_of(records.begin(), records.end(), [&](const Record& record) {
        return record.type == type_ptr && (record.ttl == 0) == gone &&
            dns::same_name(record.name, type) && dns::same_name(record.data, instance);
    });
}

struct Names {
    Bytes type;
    Bytes instance;
    Bytes host;
};

/* Whether the records say all there is to say about the printer. */
bool complete(const std::vector<Record>& records, const Names& names) {
    const auto* service = find(records, type_srv, names.instance);
    const auto* text = find(records, type_txt, names.instance);
    const auto* address = find(records, dns::type_a, names.host);
    return points(records, names.type, names.instance, false) && service != nullptr &&
        service->data.size() > 6 && get16(service->data, 4) == 631 &&
        dns::same_name(Bytes(service->data.begin() + 6, service->data.end()), names.host) &&
        text != nullptr &&
        std::search(text->data.begin(), text->data.end(), txt_entry.begin(), txt_entry.end()) !=
        text->data.end() &&
        address != nullptr &&
        address->data == Bytes(printer_address.begin(), printer_address.end());
}

/* Whether the guest hears all about the printer after asking for its type. */
bool finds(Guest& guest, const Names& names) {
    if (!guest.send(question_frame(listed, true)))
        return false;
    const auto records = guest.listen(std::chrono::seconds{5},
        [&](const std::vector<Record>& seen) { return complete(seen, names); });
    return complete(records, names);
}

/* Whether nothing at all answers a question for `type`. */
bool silent(Guest& guest, const char* type) {
    return guest.send(question_frame(type, true)) &&
        guest.listen(std::chrono::milliseconds{700}).empty();
}

int run() {
    const std::string suffix = std::to_string(::getpid());
    const std::string instance = "Bridge probe " + suffix;
    const std::string host = "uml-bridge-probe-" + suffix + ".local.";
    const Names names{
        wire(std::string{listed} + ".local."),
        wire("Bridge\\032probe\\032" + suffix + "." + listed + ".local."),
        wire(host),
    };

    Registry registry;
    check(registry.add_host(host, printer_address), "the host is registered for this machine only");
    DNSServiceRef printer = registry.add_service(instance, listed, host, 631);
    DNSServiceRef other = registry.add_service(instance, unlisted, host, 632);
    check(printer != nullptr && other != nullptr,
        "the services are registered for this machine only");

    uml::network::SlirpProvider provider;
    provider.set_dns_interface_for_testing(local_only);
    provider.set_discovery_interface_for_testing(local_only);
    std::array<unsigned char, 6> mac{};
    unsigned int mtu = 0;
    if (provider.open(mac, mtu) != 0) {
        check(false, "the provider opens");
        return 1;
    }
    Guest guest{provider};

    check(
        !provider.discovery_running_for_testing(), "the setting is off from the start: no thread");
    check(silent(guest, listed), "off: a question is not answered");

    check(provider.set_discovery("_umlbridge") == -EINVAL &&
            !provider.discovery_running_for_testing(),
        "a list that is not of service types changes nothing");
    check(provider.set_discovery(listed) == 0 && provider.discovery_running_for_testing(),
        "the setting goes on while the link runs");
    check(finds(guest, names), "a listed type is answered in full");
    check(silent(guest, unlisted), "another type is not answered");

    registry.remove(printer);
    const auto left = guest.listen(std::chrono::seconds{5}, [&](const std::vector<Record>& seen) {
        return points(seen, names.type, names.instance, true);
    });
    check(points(left, names.type, names.instance, true), "a service that leaves is taken back");
    printer = registry.add_service(instance, listed, host, 631);
    check(printer != nullptr && finds(guest, names), "a service that comes back is found again");

    const auto told_gone = [&](const std::vector<Record>& seen) {
        return points(seen, names.type, names.instance, true);
    };
    check(provider.set_discovery("") == 0 && !provider.discovery_running_for_testing(),
        "the setting goes off while the link runs");
    check(told_gone(guest.listen(std::chrono::milliseconds{500}, told_gone)),
        "switched off: the service is taken back");
    check(silent(guest, listed), "off again: a question is not answered");

    check(provider.set_discovery(listed) == 0 && finds(guest, names),
        "on again: the type is answered");
    check(provider.set_discovery(unlisted) == 0 &&
            told_gone(guest.listen(std::chrono::seconds{2}, told_gone)),
        "a type leaves the list: its service is taken back");
    check(provider.set_discovery(listed) == 0 && finds(guest, names),
        "the type is listed again: answered");
    provider.stop();
    check(!provider.discovery_running_for_testing(), "a stopped link runs no thread");
    if (provider.open(mac, mtu) != 0) {
        check(false, "the provider opens again");
        return 1;
    }
    check(provider.discovery_running_for_testing() && finds(guest, names),
        "the setting lasts across a stop and an open");
    provider.stop();

    std::printf("%d failure(s)\n", failures);
    return failures == 0 ? 0 : 1;
}

} // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    /* Every wait above is bounded; this bounds the whole. */
    ::alarm(60);
    return run();
}
