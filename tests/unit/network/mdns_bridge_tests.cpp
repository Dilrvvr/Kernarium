// SPDX-License-Identifier: GPL-2.0-or-later
//
// What the guest's multicast DNS is told, and what it may not make the host
// ask: the bridge between the guest's questions and the host's DNS service
// discovery, with a scripted Discovery in place of the system's and a clock the
// test moves. No socket and no system service.

#include "dns_frames.hpp"
#include "dns_message.hpp"
#include "mdns_bridge.hpp"
#include "require.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <set>
#include <string>
#include <tuple>
#include <vector>

namespace {

using uml::testing::require;
namespace dns = uml::network::dns;
namespace mdns = uml::network::mdns;
using namespace std::chrono_literals;
using Bytes = std::vector<std::uint8_t>;
using mdns::Clock;

constexpr std::uint16_t type_a = 1;
constexpr std::uint16_t type_ptr = 12;
constexpr std::uint16_t type_txt = 16;
constexpr std::uint16_t type_aaaa = 28;
constexpr std::uint16_t type_srv = 33;
constexpr std::uint16_t type_any = 255;

const std::string ipp = "_ipp._tcp.local.";
const std::string instance_name = "Front\\032Desk._ipp._tcp.local.";
const std::string host_name = "printer.local.";

Bytes wire(const std::string& name) {
    const auto made = dns::wire_name(name);
    require(made.has_value(), "test name");
    return *made;
}

void put16(Bytes& bytes, std::uint16_t value) {
    bytes.push_back(static_cast<std::uint8_t>(value >> 8));
    bytes.push_back(static_cast<std::uint8_t>(value));
}

void put32(Bytes& bytes, std::uint32_t value) {
    put16(bytes, static_cast<std::uint16_t>(value >> 16));
    put16(bytes, static_cast<std::uint16_t>(value));
}

std::uint16_t get16(const Bytes& bytes, std::size_t at) {
    require(at + 2 <= bytes.size(), "short field");
    return static_cast<std::uint16_t>((bytes[at] << 8) | bytes[at + 1]);
}

std::uint32_t get32(const Bytes& bytes, std::size_t at) {
    return (static_cast<std::uint32_t>(get16(bytes, at)) << 16) | get16(bytes, at + 2);
}

/* --- the scripted discovery --------------------------------------------- */

class FakeDiscovery final : public mdns::Discovery {
public:
    struct Operation {
        bool browse{};
        std::string name;
        std::uint16_t type{};
    };

    std::int32_t browse(const std::string& type, Token& token) noexcept override {
        ++browses;
        if (next_error != 0) {
            gone = gone || lose_on_error;
            return next_error;
        }
        operations[next] = {true, type, 0};
        token = next++;
        return 0;
    }
    std::int32_t query(
        const std::string& name, std::uint16_t type, Token& token) noexcept override {
        operations[next] = {false, name, type};
        token = next++;
        return 0;
    }
    void release(Token token) noexcept override {
        require(operations.erase(token) == 1, "released an unknown operation");
    }
    void close() noexcept override {
        operations.clear();
        ++closes;
        gone = false;
    }
    /* What the relay's thread asks of a connection (mdns::turn). */
    void process() noexcept {
        if (on_process)
            on_process();
    }
    [[nodiscard]] bool lost() const noexcept {
        return gone;
    }
    void set_client(Client& value) noexcept override {
        client = &value;
    }

    /* The operation the bridge has for `name` and `type`; 0 without one. */
    [[nodiscard]] Token find(const std::string& name, std::uint16_t type) const {
        for (const auto& [token, operation] : operations)
            if (!operation.browse && operation.name == name && operation.type == type)
                return token;
        return 0;
    }
    [[nodiscard]] Token browse_of(const std::string& type) const {
        for (const auto& [token, operation] : operations)
            if (operation.browse && operation.name == type)
                return token;
        return 0;
    }
    [[nodiscard]] std::size_t browsing() const {
        return static_cast<std::size_t>(std::ranges::count_if(
            operations, [](const auto& entry) { return entry.second.browse; }));
    }

    std::map<Token, Operation> operations;
    Client* client{};
    std::int32_t next_error{};
    std::size_t browses{};
    std::size_t closes{};
    Token next{1};
    std::function<void()> on_process;
    bool gone{};
    bool lose_on_error{};
};

/* --- what the guest gets ------------------------------------------------- */

struct Record {
    Bytes name;
    std::uint16_t type{};
    std::uint16_t klass{};
    std::uint32_t ttl{};
    Bytes data;
};

struct Reply {
    std::array<std::uint8_t, 6> mac{};
    std::array<std::uint8_t, 4> source{};
    std::array<std::uint8_t, 4> destination{};
    std::uint16_t source_port{};
    std::uint16_t destination_port{};
    std::uint16_t id{};
    std::uint16_t flags{};
    std::uint16_t questions{};
    std::uint8_t hops{};
    Bytes asked;
    std::vector<Record> answers;
    std::vector<Record> extra;
};

Bytes take_name(const Bytes& message, std::size_t& at) {
    const std::size_t start = at;
    while (true) {
        require(at < message.size(), "name runs out");
        require((message[at] & 0xc0) == 0, "the bridge does not compress");
        if (message[at] == 0)
            break;
        at += message[at] + 1U;
    }
    ++at;
    return {message.begin() + static_cast<std::ptrdiff_t>(start),
        message.begin() + static_cast<std::ptrdiff_t>(at)};
}

Reply parse(const Bytes& frame) {
    require(frame.size() >= 14 + 20 + 8 + 12, "short frame");
    require(frame.size() <= 14 + 1500, "larger than the link");
    Reply reply;
    std::copy_n(frame.begin(), 6, reply.mac.begin());
    require(get16(frame, 12) == 0x0800, "not IPv4");
    require(frame[14 + 9] == 17, "not UDP");
    reply.hops = frame[14 + 8];
    std::copy_n(frame.begin() + 14 + 12, 4, reply.source.begin());
    std::copy_n(frame.begin() + 14 + 16, 4, reply.destination.begin());
    reply.source_port = get16(frame, 34);
    reply.destination_port = get16(frame, 36);
    const Bytes message(frame.begin() + 42, frame.end());
    reply.id = get16(message, 0);
    reply.flags = get16(message, 2);
    reply.questions = get16(message, 4);
    const std::uint16_t answer_count = get16(message, 6);
    require(get16(message, 8) == 0, "no authority records");
    const std::uint16_t extra_count = get16(message, 10);
    std::size_t at = 12;
    for (unsigned index = 0; index < reply.questions; ++index) {
        reply.asked = take_name(message, at);
        at += 4;
    }
    for (unsigned index = 0; index < answer_count + extra_count; ++index) {
        Record record;
        record.name = take_name(message, at);
        record.type = get16(message, at);
        record.klass = get16(message, at + 2);
        record.ttl = get32(message, at + 4);
        const std::uint16_t length = get16(message, at + 8);
        at += 10;
        require(at + length <= message.size(), "record runs out");
        record.data.assign(message.begin() + static_cast<std::ptrdiff_t>(at),
            message.begin() + static_cast<std::ptrdiff_t>(at + length));
        at += length;
        (index < answer_count ? reply.answers : reply.extra).push_back(std::move(record));
    }
    require(at == message.size(), "trailing bytes");
    return reply;
}

const Record* record_of(const std::vector<Record>& records, std::uint16_t type) {
    const auto found = std::ranges::find(records, type, &Record::type);
    return found == records.end() ? nullptr : &*found;
}

std::size_t count_of(const std::vector<Record>& records, std::uint16_t type) {
    return static_cast<std::size_t>(std::ranges::count(records, type, &Record::type));
}

/* --- the guest's questions ----------------------------------------------- */

struct Question {
    std::string name;
    std::uint16_t type{};
    std::uint16_t klass{1};
};

struct Query {
    std::vector<Question> questions;
    /* PTR records the guest says it holds: (type name, instance name, TTL). */
    std::vector<std::tuple<std::string, std::string, std::uint32_t>> known;
    std::uint16_t id{0};
    std::uint16_t flags{0};
    std::uint16_t authority{0};
};

Bytes message_of(const Query& query) {
    Bytes message;
    put16(message, query.id);
    put16(message, query.flags);
    put16(message, static_cast<std::uint16_t>(query.questions.size()));
    put16(message, static_cast<std::uint16_t>(query.known.size()));
    put16(message, query.authority);
    put16(message, 0);
    for (const auto& question : query.questions) {
        const auto name = wire(question.name);
        message.insert(message.end(), name.begin(), name.end());
        put16(message, question.type);
        put16(message, question.klass);
    }
    for (const auto& [type, instance, ttl] : query.known) {
        const auto owner = wire(type);
        const auto target = wire(instance);
        message.insert(message.end(), owner.begin(), owner.end());
        put16(message, type_ptr);
        put16(message, 1);
        put32(message, ttl);
        put16(message, static_cast<std::uint16_t>(target.size()));
        message.insert(message.end(), target.begin(), target.end());
    }
    return message;
}

dns::Endpoints from_guest(std::uint16_t port = 5353) {
    dns::Endpoints from;
    from.guest_mac = {0x52, 0x54, 0x00, 0x12, 0x34, 0x56};
    from.server_mac = {0x01, 0x00, 0x5e, 0x00, 0x00, 0xfb};
    from.guest_address = {10, 0, 2, 15};
    from.server_address = {224, 0, 0, 251};
    from.guest_port = port;
    from.server_port = 5353;
    return from;
}

Bytes srv_data(std::uint16_t port, const std::string& target) {
    Bytes data;
    put16(data, 0);
    put16(data, 0);
    put16(data, port);
    const auto name = wire(target);
    data.insert(data.end(), name.begin(), name.end());
    return data;
}

Bytes txt_data(const std::string& entry) {
    Bytes data{static_cast<std::uint8_t>(entry.size())};
    data.insert(data.end(), entry.begin(), entry.end());
    return data;
}

/* --- the bridge under test ----------------------------------------------- */

struct Harness {
    explicit Harness(std::vector<std::string> types = {"_ipp._tcp"}) {
        bridge = std::make_unique<mdns::Bridge>(discovery, std::move(types), surroundings());
    }
    mdns::Surroundings surroundings() {
        return {
            .send =
                [this](std::span<const std::uint8_t> frame) {
                    frames.emplace_back(frame.begin(), frame.end());
                },
            .own_address = [this](
                               const dns::Ipv4Address& address) { return own.contains(address); },
            .now = [this] { return now; },
            .report = [this](const char* what,
                          std::int32_t code) { reports.emplace_back(what, code); },
        };
    }

    void ask(const Query& query, std::uint16_t port = 5353) {
        const auto message = message_of(query);
        bridge->question(from_guest(port), message);
    }
    void ask_type(const std::string& type = ipp) {
        ask({.questions = {{type, type_ptr}}});
    }
    void advance(Clock::duration time) {
        now += time;
        bridge->tick();
    }
    /* The frames sent since the last call. */
    std::vector<Reply> replies() {
        std::vector<Reply> out;
        for (const auto& frame : frames)
            out.push_back(parse(frame));
        frames.clear();
        return out;
    }

    mdns::Discovery::Token browse_token(const std::string& type = "_ipp._tcp") {
        const auto token = discovery.browse_of(type);
        require(token != 0, "no browse");
        return token;
    }
    void find_instance(const std::string& instance = instance_name,
        std::uint32_t interface_index = 4, bool added = true) {
        bridge->discovered(browse_token(), added, interface_index, instance);
    }
    void answer_srv(const std::string& instance = instance_name,
        const Bytes& data = srv_data(631, host_name), bool added = true,
        std::uint32_t interface_index = 4) {
        const auto token = discovery.find(instance, type_srv);
        require(token != 0, "no SRV query");
        bridge->resolved(token, added, interface_index, type_srv, data);
    }
    void answer_txt(
        const Bytes& data, const std::string& instance = instance_name, bool added = true) {
        const auto token = discovery.find(instance, type_txt);
        require(token != 0, "no TXT query");
        bridge->resolved(token, added, 4, type_txt, data);
    }
    void answer_address(const std::array<std::uint8_t, 4>& address,
        const std::string& host = host_name, bool added = true, std::uint32_t interface_index = 4) {
        const auto token = discovery.find(host, type_a);
        require(token != 0, "no A query");
        bridge->resolved(token, added, interface_index, type_a, address);
    }
    /* Instance `index` of `type`, with an SRV record naming `target`; false when
     * the bridge did not take it. */
    bool serve_instance(
        const std::string& type, std::size_t index, const std::string& target = host_name) {
        const auto name = "p" + std::to_string(index) + "." + type + ".local.";
        bridge->discovered(browse_token(type), true, 4, name);
        if (discovery.find(name, type_srv) == 0)
            return false;
        answer_srv(name, srv_data(631, target));
        return true;
    }
    /* One instance, fully known, and announced. */
    void show_printer() {
        find_instance();
        answer_srv();
        answer_txt(txt_data("rp=ipp/print"));
        answer_address({192, 0, 2, 20});
        advance(mdns::settle);
    }

    FakeDiscovery discovery;
    std::vector<Bytes> frames;
    std::vector<std::pair<std::string, std::int32_t>> reports;
    std::set<dns::Ipv4Address> own;
    Clock::time_point now{Clock::time_point{} + std::chrono::hours{1}};
    std::unique_ptr<mdns::Bridge> bridge;
};

/* --- tests --------------------------------------------------------------- */

void typeListsAreValidated() {
    const auto two = mdns::parse_types("_ipp._tcp,_scanner._udp");
    require(two.has_value() && two->size() == 2 && (*two)[1] == "_scanner._udp");
    const auto none = mdns::parse_types("");
    require(none.has_value() && none->empty());
    const auto once = mdns::parse_types("_ipp._tcp,_IPP._tcp");
    require(once.has_value() && once->size() == 1);
    /* Longer than the 15 characters of RFC 6335, which real services exceed. */
    require(mdns::parse_types("_androidtvremote2._tcp").has_value());
    for (const std::string& bad : {"_ipp._tcp,", ",_ipp._tcp", "ipp._tcp", "_ipp._sctp", "_ipp",
             "_ipp._tcp.local.", "_._tcp", "_i pp._tcp", "_ipp._tcp, _ipps._tcp", "_i.pp._tcp",
             "_ipp._tcp\n", "_services._dns-sd._udp"})
        require(!mdns::parse_types(bad).has_value(), bad);
    require(!mdns::parse_types("_" + std::string(63, 'a') + "._tcp").has_value());
    require(mdns::parse_types("_" + std::string(62, 'a') + "._tcp").has_value());
    std::string many;
    for (std::size_t index = 0; index < mdns::type_limit; ++index)
        many += (index == 0 ? "_t" : ",_t") + std::to_string(index) + "._tcp";
    require(mdns::parse_types(many).has_value());
    require(!mdns::parse_types(many + ",_one-more._tcp").has_value());
}

void aListedTypeIsBrowsedAndAnswered() {
    Harness guest;
    require(!guest.bridge->deadline().has_value(), "idle before a question");
    guest.ask_type();
    require(guest.discovery.browsing() == 1 && guest.frames.empty());
    require(guest.discovery.browse_of("_ipp._tcp") != 0);
    guest.ask_type();
    require(guest.discovery.browses == 1, "one browse for repeated questions");

    guest.find_instance();
    require(guest.discovery.find(instance_name, type_srv) != 0);
    require(guest.discovery.find(instance_name, type_txt) != 0);
    guest.answer_srv();
    require(guest.discovery.find(host_name, type_a) != 0);
    guest.answer_txt(txt_data("rp=ipp/print"));
    guest.advance(mdns::settle);
    require(guest.frames.empty(), "no address yet: not told");
    guest.answer_address({192, 0, 2, 20});
    require(guest.bridge->deadline() == guest.now + mdns::settle);
    guest.advance(mdns::settle);
    const auto replies = guest.replies();
    require(replies.size() == 1);
    const auto& reply = replies[0];
    require(reply.mac == std::array<std::uint8_t, 6>{1, 0, 0x5e, 0, 0, 0xfb});
    require(reply.source == std::array<std::uint8_t, 4>{10, 0, 2, 2});
    require(reply.destination == std::array<std::uint8_t, 4>{224, 0, 0, 251});
    require(reply.source_port == 5353 && reply.destination_port == 5353);
    require(reply.id == 0 && reply.flags == 0x8400 && reply.questions == 0);
    require(reply.answers.size() == 1);
    require(reply.answers[0].type == type_ptr && reply.answers[0].klass == 1);
    require(reply.answers[0].ttl == 120);
    require(reply.hops == 255, "multicast DNS is sent with TTL 255");
    require(reply.answers[0].name == wire(ipp));
    require(reply.answers[0].data == wire(instance_name));
    const auto* srv = record_of(reply.extra, type_srv);
    const auto* txt = record_of(reply.extra, type_txt);
    const auto* address = record_of(reply.extra, type_a);
    require(srv != nullptr && txt != nullptr && address != nullptr);
    require(srv->data == srv_data(631, host_name) && srv->ttl == 120 && srv->klass == 0x8001);
    require(txt->data == txt_data("rp=ipp/print") && txt->klass == 0x8001);
    require(address->data == Bytes{192, 0, 2, 20} && address->name == wire(host_name));
    require(address->ttl == 120 && address->klass == 0x8001);

    /* Now it is known: the next question is answered at once. */
    guest.ask_type();
    const auto again = guest.replies();
    require(again.size() == 1 && again[0].answers.size() == 1 && again[0].extra.size() == 3);
}

void knownAnswersAreNotRepeated() {
    Harness guest;
    guest.ask_type();
    guest.show_printer();
    guest.frames.clear();
    guest.ask({.questions = {{ipp, type_ptr}}, .known = {{ipp, instance_name, 120}}});
    require(guest.frames.empty() && guest.bridge->statistics().suppressed == 1);
    /* Held for less than half its life: told again. */
    guest.ask({.questions = {{ipp, type_ptr}}, .known = {{ipp, instance_name, 59}}});
    require(guest.replies().size() == 1);
    /* Another instance's name does not suppress this one. */
    guest.ask({.questions = {{ipp, type_ptr}}, .known = {{ipp, "Other._ipp._tcp.local.", 120}}});
    require(guest.replies().size() == 1);
}

/* A querier may claim more time on a record than is left of it: only a pointer
 * that was sent less than half a life ago is held back. */
void aClaimedTimeDoesNotLetARecordExpire() {
    Harness guest;
    guest.ask_type();
    guest.show_printer();
    const Query repeat{.questions = {{ipp, type_ptr}}, .known = {{ipp, instance_name, 143}}};
    guest.frames.clear();
    guest.advance(mdns::record_life / 2 - 1ms);
    guest.ask(repeat);
    require(guest.frames.empty());
    guest.advance(1ms);
    guest.ask(repeat);
    require(guest.replies().size() == 1);
    /* Sent again: held back again. */
    guest.frames.clear();
    guest.advance(1s);
    guest.ask(repeat);
    require(guest.frames.empty());
}

void onlyListedTypesReachTheHost() {
    Harness guest;
    guest.ask_type("_airplay._tcp.local.");
    guest.ask_type("_services._dns-sd._udp.local.");
    guest.ask({.questions = {{"Somebody._airplay._tcp.local.", type_srv}}});
    guest.ask({.questions = {{"Somebody._airplay._tcp.local.", type_any}}});
    guest.ask({.questions = {{"somehost.local.", type_a}}});
    guest.ask({.questions = {{"_ipp._tcp.example.com", type_ptr}}});
    guest.ask({.questions = {{"a.b._ipp._tcp.local.", type_srv}}});
    guest.ask({.questions = {{"_ipp._tcp.local.", type_srv}}});
    guest.ask({.questions = {{"host.local.", type_aaaa}}});
    require(guest.discovery.browses == 0 && guest.discovery.operations.empty());
    require(guest.bridge->statistics().refused_questions == 8);
    require(guest.frames.empty() && !guest.bridge->deadline().has_value());
    /* Names are compared without regard to case. */
    guest.ask_type("_IPP._TCP.LOCAL");
    require(guest.discovery.browses == 1);
}

void theGuestsOwnMulticastIsNotPassedOn() {
    Harness guest;
    /* An announcement (an answer), a probe and an opcode other than a query. */
    guest.ask({.questions = {{ipp, type_ptr}}, .flags = 0x8400});
    guest.ask({.questions = {{ipp, type_ptr}}, .authority = 1});
    guest.ask({.questions = {{ipp, type_ptr}}, .flags = 0x0800});
    guest.ask({.questions = {}});
    require(guest.discovery.browses == 0 && guest.frames.empty());
    require(guest.bridge->statistics().ignored_probes == 1);
}

void unicastAndLegacyAsking() {
    Harness guest;
    guest.ask_type();
    guest.show_printer();
    guest.frames.clear();
    /* The unicast-response bit sends the answer back to the asker alone. */
    guest.ask({.questions = {{ipp, type_ptr, 0x8001}}});
    auto replies = guest.replies();
    require(replies.size() == 1);
    require(replies[0].destination == std::array<std::uint8_t, 4>{10, 0, 2, 15});
    require(replies[0].mac == std::array<std::uint8_t, 6>{0x52, 0x54, 0, 0x12, 0x34, 0x56});
    require(replies[0].destination_port == 5353 && replies[0].id == 0);
    require(replies[0].answers[0].ttl == 120);
    /* A resolver on another port is answered as RFC 6762 6.7 says: its id and
     * question, no cache flush and short lives. */
    guest.ask({.questions = {{ipp, type_ptr}}, .id = 0x1234}, 40000);
    replies = guest.replies();
    require(replies.size() == 1 && replies[0].destination_port == 40000);
    require(replies[0].id == 0x1234 && replies[0].questions == 1);
    for (const auto* records : {&replies[0].answers, &replies[0].extra})
        for (const auto& record : *records)
            require(record.ttl <= 10 && record.klass == 1);
}

void anInstanceAskedByNameBrowsesItsType() {
    for (const std::uint16_t asked : {type_srv, type_txt, type_any}) {
        Harness guest;
        guest.ask({.questions = {{"Front\\032Desk._ipp._tcp.local.", asked}}});
        require(guest.discovery.browse_of("_ipp._tcp") != 0);
    }
    Harness guest;
    guest.ask_type();
    guest.show_printer();
    guest.frames.clear();
    guest.ask({.questions = {{instance_name, type_srv}}});
    auto replies = guest.replies();
    require(replies.size() == 1 && replies[0].answers.size() == 1);
    require(replies[0].answers[0].type == type_srv);
    require(count_of(replies[0].extra, type_a) == 1);
    guest.ask({.questions = {{instance_name, type_txt}}});
    replies = guest.replies();
    require(replies.size() == 1 && replies[0].answers[0].type == type_txt);
    require(replies[0].extra.empty());
    guest.ask({.questions = {{instance_name, type_any}}});
    replies = guest.replies();
    require(replies.size() == 1 && replies[0].answers.size() == 2);
    require(count_of(replies[0].extra, type_a) == 1);
    /* The host a service names may be asked for its address, and no other. */
    guest.ask({.questions = {{host_name, type_a}}});
    replies = guest.replies();
    require(replies.size() == 1 && replies[0].answers[0].data == Bytes{192, 0, 2, 20});
    guest.ask({.questions = {{"nas.local.", type_a}}});
    require(guest.frames.empty());
}

void aServiceThatLeavesIsTakenBack() {
    Harness guest;
    guest.ask_type();
    guest.find_instance(instance_name, 4);
    guest.find_instance(instance_name, 9);
    guest.answer_srv();
    guest.answer_txt(txt_data("rp=ipp/print"));
    guest.answer_address({192, 0, 2, 20});
    guest.answer_address({192, 0, 2, 20}, host_name, true, 9);
    guest.advance(mdns::settle);
    guest.frames.clear();
    /* An address seen on two links stays while one of them still has it. */
    const auto stored = guest.bridge->statistics().stored_bytes;
    guest.answer_address({192, 0, 2, 20}, host_name, false, 9);
    require(guest.bridge->statistics().stored_bytes == stored);
    /* Seen on two interfaces: leaving one of them changes nothing. */
    guest.find_instance(instance_name, 4, false);
    require(guest.frames.empty() && guest.bridge->statistics().instances == 1);
    guest.find_instance(instance_name, 9, false);
    const auto replies = guest.replies();
    require(replies.size() == 1 && replies[0].answers.size() == 1);
    require(replies[0].answers[0].type == type_ptr && replies[0].answers[0].ttl == 0);
    require(replies[0].answers[0].data == wire(instance_name));
    require(replies[0].extra.empty());
    require(guest.bridge->statistics().instances == 0);
    require(guest.bridge->statistics().hosts == 0, "its host is no longer named");
    require(guest.discovery.operations.size() == 1, "only the browse is left");
    require(guest.bridge->statistics().stored_bytes == 0);
}

void anAddressOrPortThatChangesIsToldAgain() {
    Harness guest;
    guest.ask_type();
    guest.show_printer();
    guest.frames.clear();
    guest.answer_address({192, 0, 2, 20}, host_name, false);
    guest.answer_address({192, 0, 2, 21});
    guest.advance(mdns::settle);
    auto replies = guest.replies();
    require(replies.size() == 1);
    require(record_of(replies[0].extra, type_a)->data == Bytes{192, 0, 2, 21});
    guest.answer_srv(instance_name, srv_data(631, host_name), false);
    guest.answer_srv(instance_name, srv_data(9100, host_name));
    guest.answer_address({192, 0, 2, 21});
    guest.advance(mdns::settle);
    replies = guest.replies();
    require(replies.size() == 1);
    require(record_of(replies[0].extra, type_srv)->data == srv_data(9100, host_name));
    /* An instance with no address left is taken back. */
    guest.answer_address({192, 0, 2, 21}, host_name, false);
    guest.advance(mdns::settle);
    replies = guest.replies();
    require(replies.size() == 1 && replies[0].answers[0].ttl == 0);
}

void anAddressTheGuestCannotUseIsNotTold() {
    Harness guest;
    guest.own.insert({192, 0, 2, 30});
    guest.ask_type();
    guest.find_instance();
    guest.answer_srv();
    guest.answer_txt(txt_data("rp=ipp/print"));
    const std::array<std::array<std::uint8_t, 4>, 7> unusable{{{192, 0, 2, 30}, {127, 0, 0, 1},
        {0, 0, 0, 0}, {224, 0, 0, 251}, {255, 255, 255, 255}, {10, 0, 2, 2}, {10, 0, 2, 15}}};
    for (const auto& address : unusable)
        guest.answer_address(address);
    guest.advance(mdns::settle);
    require(guest.frames.empty());
    require(guest.bridge->statistics().dropped_records == unusable.size());
    /* A link-local address is one the host's connections can reach. */
    guest.answer_address({169, 254, 3, 4});
    guest.advance(mdns::settle);
    require(guest.replies().size() == 1);
}

void theBrowseEndsAfterTheLastQuestion() {
    Harness guest;
    guest.ask_type();
    guest.show_printer();
    guest.frames.clear();
    guest.advance(mdns::idle_limit - mdns::settle - 1s);
    require(guest.discovery.browsing() == 1);
    guest.ask_type(); /* keeps it */
    guest.frames.clear();
    guest.advance(mdns::idle_limit - 1ms);
    require(guest.discovery.browsing() == 1);
    require(guest.bridge->deadline() == guest.now + 1ms);
    guest.advance(1ms);
    require(guest.discovery.operations.empty(), "browse and queries ended");
    require(guest.bridge->statistics().instances == 0 && guest.bridge->statistics().hosts == 0);
    require(guest.bridge->statistics().stored_bytes == 0);
    require(guest.frames.empty(), "nothing is taken back");
    require(!guest.bridge->deadline().has_value());
    guest.ask_type();
    require(guest.discovery.browsing() == 1);
}

void aRefusedBrowseIsNotRepeatedAtOnce() {
    constexpr std::int32_t denied = -65570;
    Harness guest;
    guest.discovery.next_error = denied;
    guest.ask_type();
    require(guest.discovery.browses == 1 && guest.reports.size() == 1);
    require(guest.reports[0].second == denied);
    for (int index = 0; index < 50; ++index)
        guest.ask_type();
    require(guest.discovery.browses == 1);
    guest.advance(mdns::retry_delay - 1ms);
    require(guest.discovery.browses == 1);
    guest.discovery.next_error = 0;
    guest.advance(1ms);
    require(guest.discovery.browses == 2 && guest.discovery.browsing() == 1);

    /* An error that comes with a result, as when access is refused while the
     * browse runs: it ends, and what it found is taken back. */
    guest.show_printer();
    guest.frames.clear();
    guest.bridge->failed(guest.browse_token(), denied);
    require(guest.discovery.operations.empty());
    const auto replies = guest.replies();
    require(replies.size() == 1 && replies[0].answers[0].ttl == 0);
    require(guest.reports.size() == 2);
    guest.advance(mdns::retry_delay);
    require(guest.discovery.browsing() == 1);
    /* The guest stopped asking: no more retries. */
    guest.bridge->failed(guest.browse_token(), denied);
    guest.advance(mdns::idle_limit);
    const auto browses = guest.discovery.browses;
    guest.advance(mdns::retry_delay * 3);
    require(guest.discovery.browses == browses && !guest.bridge->deadline().has_value());
}

void aLostConnectionIsRenewed() {
    Harness guest;
    guest.ask_type();
    guest.show_printer();
    guest.frames.clear();
    guest.bridge->connection_lost();
    require(guest.discovery.closes == 1 && guest.discovery.operations.empty());
    const auto replies = guest.replies();
    require(replies.size() == 1 && replies[0].answers[0].ttl == 0);
    require(guest.bridge->statistics().instances == 0);
    guest.advance(mdns::reconnect_delay - 1ms);
    require(guest.discovery.browsing() == 0);
    guest.advance(1ms);
    require(guest.discovery.browsing() == 1);
    guest.show_printer();
    require(guest.replies().size() == 1);
}

void everythingEndsWithTheBridge() {
    Harness guest;
    guest.ask_type();
    guest.show_printer();
    require(!guest.discovery.operations.empty());
    guest.bridge.reset();
    require(guest.discovery.closes == 1 && guest.discovery.operations.empty());
}

/* A network that fills the browse with instances, hosts and records. */
void aFloodOfAnswersIsBounded() {
    const std::vector<std::string> types{
        "_ipp._tcp", "_t1._tcp", "_t2._tcp", "_t3._tcp", "_t4._tcp"};
    Harness guest(types);
    for (const auto& type : types)
        guest.ask_type(type + ".local.");
    std::vector<std::string> names;
    for (const auto& type : types)
        for (std::size_t index = 0; index < mdns::type_instance_limit + 8; ++index) {
            const auto name = "p" + std::to_string(index) + "." + type + ".local.";
            guest.bridge->discovered(guest.browse_token(type), true, 4, name);
            if (guest.discovery.find(name, type_srv) != 0)
                names.push_back(name);
        }
    require(guest.bridge->statistics().instances == mdns::instance_limit);
    require(names.size() == mdns::instance_limit);
    require(guest.bridge->statistics().dropped_records ==
        types.size() * (mdns::type_instance_limit + 8) - mdns::instance_limit);
    require(guest.discovery.operations.size() == types.size() + 2 * mdns::instance_limit);

    /* Each names a host of its own: no more than host_limit are looked up. */
    for (std::size_t index = 0; index < names.size(); ++index)
        guest.answer_srv(names[index], srv_data(631, "h" + std::to_string(index) + ".local."));
    require(guest.bridge->statistics().hosts == mdns::host_limit);
    require(guest.discovery.operations.size() ==
        types.size() + 2 * mdns::instance_limit + mdns::host_limit);

    /* Records of one kind for one instance, and addresses of one host. */
    const std::string first = names.front();
    for (int index = 0; index < 20; ++index)
        guest.answer_srv(first, srv_data(static_cast<std::uint16_t>(1000 + index), "h0.local."));
    for (int index = 0; index < 20; ++index)
        guest.answer_address({198, 51, 100, static_cast<std::uint8_t>(index + 1)}, "h0.local.");
    for (int index = 0; index < 20; ++index)
        guest.answer_txt(txt_data("k=" + std::to_string(index)), first);
    guest.advance(mdns::settle);
    bool seen = false;
    for (const auto& reply : guest.replies())
        if (reply.answers[0].data == wire(first)) {
            seen = true;
            require(count_of(reply.extra, type_a) <= mdns::address_limit);
            require(count_of(reply.extra, type_srv) <= mdns::record_variant_limit);
            require(count_of(reply.extra, type_txt) <= mdns::record_variant_limit);
        }
    require(seen);
    require(guest.bridge->statistics().stored_bytes <= mdns::stored_byte_limit);

    /* Large TXT records fill the byte budget and go no further. */
    const Bytes large = [] {
        Bytes data;
        while (data.size() + 200 <= mdns::txt_limit) {
            data.push_back(199);
            data.insert(data.end(), 199, 'x');
        }
        return data;
    }();
    for (const auto& name : names) {
        guest.answer_txt(large, name);
        guest.answer_txt(Bytes(large.begin(), large.end() - 200), name);
    }
    require(guest.bridge->statistics().stored_bytes <= mdns::stored_byte_limit);
    require(guest.bridge->statistics().stored_bytes > mdns::stored_byte_limit - 2000);
}

void aHostileRecordIsNotBelieved() {
    Harness guest;
    guest.ask_type();
    guest.find_instance();
    /* SRV data too short, a root target, a truncated and a compressed one. */
    for (const Bytes& bad : {Bytes{}, Bytes{0, 0, 0, 0, 2, 119}, Bytes{0, 0, 0, 0, 2, 119, 0},
             Bytes{0, 0, 0, 0, 2, 119, 5, 'a', 0}, Bytes{0, 0, 0, 0, 2, 119, 0xc0, 0x0c},
             Bytes{0, 0, 0, 0, 2, 119, 1, 'a', 0, 0}})
        guest.answer_srv(instance_name, bad);
    require(guest.bridge->statistics().hosts == 0);
    require(guest.bridge->statistics().stored_bytes == 0);
    guest.answer_srv();
    guest.answer_address({192, 0, 2, 20});
    /* A TXT too large keeps the strings that fit; one whose lengths run past
     * its end, or an empty one, is told as an empty TXT. */
    Bytes huge;
    for (int string = 0; string < 10; ++string) {
        huge.push_back(199);
        huge.insert(huge.end(), 199, 'x');
    }
    guest.answer_txt(huge);
    guest.advance(mdns::settle);
    auto replies = guest.replies();
    require(replies.size() == 1);
    require(
        record_of(replies[0].extra, type_txt)->data == Bytes(huge.begin(), huge.begin() + 1000));
    guest.answer_txt(huge, instance_name, false);
    require(guest.bridge->statistics().stored_bytes == srv_data(631, host_name).size() + 4);
    guest.answer_txt(Bytes{5, 'a', 'b'});
    guest.answer_txt(Bytes{});
    guest.advance(mdns::settle);
    replies = guest.replies();
    require(replies.size() == 1);
    require(record_of(replies[0].extra, type_txt)->data == Bytes{0});
    require(count_of(replies[0].extra, type_txt) == 1);

    /* Names: a zero byte, a byte above ASCII, a dot inside a label. */
    for (const std::string& name : {"a\\000b._ipp._tcp.local.", "Caf\\195\\169._ipp._tcp.local.",
             "Room\\.2._ipp._tcp.local."}) {
        guest.find_instance(name);
        require(guest.discovery.find(name, type_srv) != 0, name);
        guest.answer_srv(name);
    }
    guest.advance(mdns::text_wait);
    bool zero = false;
    for (const auto& reply : guest.replies())
        for (const auto& answer : reply.answers)
            zero = zero ||
                answer.data ==
                    Bytes{3, 'a', 0, 'b', 4, '_', 'i', 'p', 'p', 4, '_', 't', 'c', 'p', 5, 'l', 'o',
                        'c', 'a', 'l', 0};
    require(zero, "a name with a zero byte keeps it");

    /* A query that failed is released once, also when its instance leaves. */
    guest.bridge->failed(guest.discovery.find("Room\\.2._ipp._tcp.local.", type_txt), -1);
    guest.find_instance("Room\\.2._ipp._tcp.local.", 4, false);

    /* Names that are not an instance of the browsed type are dropped. */
    const auto before = guest.bridge->statistics().instances;
    for (const std::string& bad :
        {std::string{}, std::string{"_ipp._tcp.local."}, std::string{"a._airplay._tcp.local."},
            std::string{"a.b._ipp._tcp.local."}, std::string{"a\\300._ipp._tcp.local."},
            std::string{"a\\"}, std::string(300, 'a') + "._ipp._tcp.local.",
            std::string(64, 'a') + "._ipp._tcp.local."})
        guest.find_instance(bad);
    require(guest.bridge->statistics().instances == before);

    /* Results for operations the bridge does not have are ignored. */
    guest.bridge->discovered(9999, true, 1, "x._ipp._tcp.local.");
    guest.bridge->resolved(9999, true, 1, type_a, Bytes{1, 2, 3, 4});
    guest.bridge->failed(9999, -1);
    require(guest.bridge->statistics().instances == before);
}

void aFloodOfQuestionsIsBounded() {
    Harness guest;
    guest.ask_type();
    guest.show_printer();
    guest.frames.clear();
    for (int index = 0; index < 2000; ++index)
        guest.ask_type();
    require(guest.frames.size() == mdns::frame_budget - 1, "the announcement spent one");
    require(guest.discovery.browses == 1 && guest.discovery.operations.size() == 4);
    guest.frames.clear();
    guest.now += 1s;
    guest.ask_type();
    require(guest.frames.size() == 1);

    /* A packet of many questions is read up to the limit, and its known
     * answers, which follow them all, are not read. */
    Query many;
    for (std::size_t index = 0; index < mdns::question_limit + 10; ++index)
        many.questions.push_back({"_t" + std::to_string(index) + "._tcp.local.", type_ptr});
    many.known.push_back({ipp, instance_name, 4500});
    const auto refused = guest.bridge->statistics().refused_questions;
    guest.ask(many);
    require(guest.bridge->statistics().refused_questions == refused + mdns::question_limit);
}

/* The budget for announcements holds them back and does not lose them. */
void announcementsWaitForTheBudget() {
    Harness guest({"_ipp._tcp", "_t1._tcp"});
    guest.ask_type();
    guest.ask_type("_t1._tcp.local.");
    for (std::size_t index = 0; index < mdns::frame_budget + 8; ++index)
        require(guest.serve_instance(
            index < mdns::type_instance_limit ? "_ipp._tcp" : "_t1._tcp", index));
    guest.answer_address({192, 0, 2, 20});
    guest.advance(mdns::text_wait);
    require(guest.frames.size() == mdns::frame_budget);
    require(guest.bridge->deadline().has_value());
    guest.advance(1s);
    require(guest.frames.size() == mdns::frame_budget + 8);
    std::set<Bytes> told;
    for (const auto& reply : guest.replies())
        told.insert(reply.answers[0].data);
    require(told.size() == mdns::frame_budget + 8);
}

/* Bytes that are not a query, or are a broken one, ask nothing of the host. */
void brokenMessagesAskNothing() {
    Harness guest;
    const Bytes good = message_of({.questions = {{ipp, type_ptr}}});
    for (std::size_t length = 0; length < good.size(); ++length) {
        const Bytes cut(good.begin(), good.begin() + static_cast<std::ptrdiff_t>(length));
        guest.bridge->question(from_guest(), cut);
    }
    require(guest.discovery.browses == 0);
    /* A name that points to itself, and two that point at each other. */
    const Bytes self{0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0xc0, 12, 0, 12, 0, 1};
    const Bytes pair{0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 1, 'a', 0xc0, 16, 0xc0, 12, 0, 12, 0, 1};
    guest.bridge->question(from_guest(), self);
    guest.bridge->question(from_guest(), pair);
    require(guest.discovery.browses == 0);
    /* Seeded noise over a header that claims every count. */
    std::mt19937 random{12345};
    for (int round = 0; round < 3000; ++round) {
        Bytes noise(12 + random() % 80);
        for (auto& byte : noise)
            byte = static_cast<std::uint8_t>(random());
        noise[2] = 0;
        noise[3] = 0;
        noise[8] = 0;
        noise[9] = 0;
        noise[4] = 0;
        noise[5] = static_cast<std::uint8_t>(random() % 40);
        noise[6] = 0xff;
        noise[7] = 0xff;
        guest.bridge->question(from_guest(), noise);
    }
    require(guest.discovery.browses == 0);
    /* The same noise with a sound question in front. */
    for (int round = 0; round < 1000; ++round) {
        Bytes noise = good;
        noise[7] = 3;
        const std::size_t extra = random() % 60;
        for (std::size_t index = 0; index < extra; ++index)
            noise.push_back(static_cast<std::uint8_t>(random()));
        guest.bridge->question(from_guest(), noise);
    }
    require(guest.discovery.browses == 1);
}

/* The frames the provider reads as multicast DNS questions. */
Bytes frame_to(const std::array<std::uint8_t, 4>& destination, std::uint16_t port,
    const Bytes& payload, std::uint16_t fragment = 0x4000, std::uint8_t protocol = 17) {
    Bytes udp;
    put16(udp, 5353);
    put16(udp, port);
    put16(udp, static_cast<std::uint16_t>(8 + payload.size()));
    put16(udp, 0);
    udp.insert(udp.end(), payload.begin(), payload.end());
    Bytes frame{0x01, 0x00, 0x5e, 0x00, 0x00, 0xfb, 0x52, 0x54, 0x00, 0x12, 0x34, 0x56};
    put16(frame, 0x0800);
    Bytes ip{0x45, 0};
    put16(ip, static_cast<std::uint16_t>(20 + udp.size()));
    put16(ip, 7);
    put16(ip, fragment);
    ip.push_back(255);
    ip.push_back(protocol);
    put16(ip, 0);
    ip.insert(ip.end(), {10, 0, 2, 15});
    ip.insert(ip.end(), destination.begin(), destination.end());
    std::uint32_t sum = 0;
    for (std::size_t index = 0; index + 1 < ip.size(); index += 2)
        sum += get16(ip, index);
    while ((sum >> 16) != 0)
        sum = (sum & 0xffff) + (sum >> 16);
    ip[10] = static_cast<std::uint8_t>(~sum >> 8);
    ip[11] = static_cast<std::uint8_t>(~sum);
    frame.insert(frame.end(), ip.begin(), ip.end());
    frame.insert(frame.end(), udp.begin(), udp.end());
    return frame;
}

void onlyTheMulticastDnsGroupIsRead() {
    const Bytes payload = message_of({.questions = {{ipp, type_ptr}}});
    const std::array<std::uint8_t, 4> group{224, 0, 0, 251};
    const auto frame = frame_to(group, 5353, payload);
    const auto read = dns::multicast_dns_question(frame);
    require(read.has_value());
    require(read->endpoints.guest_port == 5353 && read->endpoints.server_port == 5353);
    require(read->endpoints.guest_address == dns::Ipv4Address{10, 0, 2, 15});
    require(read->payload.size() == payload.size() && std::ranges::equal(read->payload, payload));
    /* The same frame stays dropped by the classifier every frame passes. */
    const dns::Servers servers{{10, 0, 2, 3}, {10, 0, 2, 2}, true, true};
    require(dns::classify_guest_frame(frame, servers).action == dns::FrameAction::drop);

    require(!dns::multicast_dns_question(frame_to({224, 0, 0, 252}, 5353, payload)));
    require(!dns::multicast_dns_question(frame_to({239, 255, 255, 250}, 5353, payload)));
    require(!dns::multicast_dns_question(frame_to({10, 0, 2, 2}, 5353, payload)));
    require(!dns::multicast_dns_question(frame_to(group, 1900, payload)));
    require(!dns::multicast_dns_question(frame_to(group, 5353, payload, 0x2000)));
    require(!dns::multicast_dns_question(frame_to(group, 5353, payload, 0x0001)));
    require(!dns::multicast_dns_question(frame_to(group, 5353, payload, 0x4000, 6)));
    for (std::size_t length = 0; length < frame.size(); ++length)
        require(!dns::multicast_dns_question(std::span{frame}.first(length)).has_value());
    auto damaged = frame;
    damaged[24] ^= 0x40; /* the IPv4 checksum */
    require(!dns::multicast_dns_question(damaged));
    damaged = frame;
    put16(damaged, 0);
    damaged.resize(frame.size());
    auto unsummed = frame;
    unsummed[40] = 0x12; /* a UDP checksum that does not hold */
    unsummed[41] = 0x34;
    require(!dns::multicast_dns_question(unsummed));
}

/* Every record of every reply; a record that is there twice fails. */
std::vector<Record> once(const std::vector<Reply>& replies) {
    std::vector<Record> all;
    std::set<std::tuple<Bytes, std::uint16_t, Bytes>> seen;
    for (const auto& reply : replies)
        for (const auto* records : {&reply.answers, &reply.extra})
            for (const auto& record : *records) {
                require(seen.emplace(record.name, record.type, record.data).second, "sent twice");
                all.push_back(record);
            }
    return all;
}

void onlyNamesOfTheLocalDomainAreLookedUp() {
    Harness guest;
    guest.ask_type();
    guest.find_instance();
    for (const std::string& target : {"tag.attacker.example.", "host.corp.internal.", "local.",
             "printer.local.example.", "printer.localx."})
        guest.answer_srv(instance_name, srv_data(631, target));
    require(guest.discovery.operations.size() == 3, "only the browse, SRV and TXT");
    require(guest.bridge->statistics().hosts == 0);
    guest.answer_srv(instance_name, srv_data(631, "PRINTER.Local."));
    require(guest.bridge->statistics().hosts == 1);
}

void goodbyesSpendTheBudget() {
    const std::vector<std::string> types{"_ipp._tcp", "_t1._tcp", "_t2._tcp", "_t3._tcp"};
    Harness guest(types);
    for (const auto& type : types)
        guest.ask_type(type + ".local.");
    for (std::size_t index = 0; index < 100; ++index)
        require(guest.serve_instance(types[index / 32], index));
    guest.answer_address({192, 0, 2, 20});
    for (int second = 0; second < 6; ++second)
        guest.advance(1s);
    guest.frames.clear();
    guest.now += 2s;
    guest.bridge->connection_lost();
    require(guest.frames.size() <= mdns::frame_budget, "within the budget");
    const auto gone = once(guest.replies());
    require(std::ranges::count(gone, 0U, &Record::ttl) == 100, "each is taken back");

    /* With the second's frames gone, a goodbye waits for the next one. */
    Harness busy;
    busy.ask_type();
    busy.show_printer();
    busy.now += 2s;
    busy.frames.clear();
    for (std::size_t index = 0; index < mdns::frame_budget; ++index)
        busy.ask({.questions = {{ipp, type_ptr}}});
    busy.find_instance(instance_name, 4, false);
    require(busy.frames.size() == mdns::frame_budget, "no frame for the goodbye yet");
    busy.frames.clear();
    busy.advance(1s);
    const auto late = busy.replies();
    require(late.size() == 1 && late[0].answers.size() == 1 && late[0].answers[0].ttl == 0);
}

/* A bridge that is withdrawn ends right after: what it takes back does not
 * wait for the next second's frames. */
void aWithdrawnBridgeSaysEveryGoodbye() {
    Harness guest;
    guest.ask_type();
    guest.show_printer();
    guest.now += 2s;
    guest.frames.clear();
    for (std::size_t index = 0; index < mdns::frame_budget; ++index)
        guest.ask({.questions = {{ipp, type_ptr}}});
    require(guest.frames.size() == mdns::frame_budget, "the second's frames are gone");
    guest.frames.clear();
    guest.bridge->withdraw({});
    const auto gone = guest.replies();
    require(gone.size() == 1 && gone[0].answers.size() == 1 && gone[0].answers[0].ttl == 0,
        "the printer is taken back");
}

/* A service counts as told when it was sent: only then is it taken back, and
 * once. */
void onlyWhatWasSentIsTakenBack() {
    Harness guest;
    guest.ask_type();
    guest.show_printer();
    guest.now += 2s;
    guest.frames.clear();
    for (std::size_t index = 0; index < mdns::frame_budget; ++index)
        guest.ask({.questions = {{ipp, type_ptr}}});
    require(guest.serve_instance("_ipp._tcp", 1));
    guest.answer_txt(txt_data("rp=ipp/print"), "p1._ipp._tcp.local.");
    guest.frames.clear();
    guest.ask({.questions = {{ipp, type_ptr}}});
    require(guest.frames.empty(), "a question with the second's frames gone");
    guest.bridge->withdraw({});
    const auto gone = guest.replies();
    require(gone.size() == 1 && gone[0].answers.size() == 1,
        "the printer that was told is taken back, and it alone");
    guest.now += 2s;
    guest.bridge->withdraw({});
    require(guest.replies().empty(), "a service is taken back once");
}

void eachRecordIsSentOnce() {
    Harness guest;
    guest.ask_type();
    for (std::size_t index = 0; index < 20; ++index)
        require(guest.serve_instance("_ipp._tcp", index));
    guest.answer_address({192, 0, 2, 20});
    for (std::size_t index = 0; index < 20; ++index)
        guest.answer_txt(txt_data("rp=" + std::string(200, 'p')),
            "p" + std::to_string(index) + "._ipp._tcp.local.");
    guest.advance(1s);
    guest.frames.clear();
    guest.now += 2s;
    Query many;
    many.questions.assign(mdns::question_limit, {ipp, type_ptr});
    guest.ask(many);
    require(guest.frames.size() > 2);
    const auto all = once(guest.replies());
    for (const auto type : {type_ptr, type_srv, type_txt})
        require(count_of(all, type) == 20, "all of them, over several frames");
    guest.now += 2s;
    guest.ask({.questions = {{ipp, type_ptr}, {"p3._ipp._tcp.local.", type_srv}}});
    (void)once(guest.replies());
}

void aLongTextKeepsThePrintKeys() {
    Harness guest;
    guest.ask_type();
    guest.find_instance();
    guest.answer_srv();
    guest.answer_address({192, 0, 2, 20});
    Bytes text;
    const auto append = [&](const std::string& entry) {
        const auto data = txt_data(entry);
        text.insert(text.end(), data.begin(), data.end());
    };
    append("txtvers=1");
    for (int index = 0; index < 8; ++index)
        append("x" + std::to_string(index) + "=" + std::string(180, 'f'));
    const std::vector<std::string> needed{
        "rp=ipp/print", "UUID=0000", "note=Room", "pdl=application/pdf", "ty=Printer"};
    for (const auto& entry : needed)
        append(entry);
    guest.answer_txt(text);
    guest.advance(mdns::settle);
    const auto replies = guest.replies();
    require(replies.size() == 1);
    const Bytes& told = record_of(replies[0].extra, type_txt)->data;
    require(told.size() <= mdns::txt_limit && told.size() > 900, "as much as fits");
    for (const auto& entry : needed)
        require(
            std::search(told.begin(), told.end(), entry.begin(), entry.end()) != told.end(), entry);
    std::size_t at = 0;
    while (at < told.size())
        at += told[at] + 1U;
    require(at == told.size(), "whole strings");
    guest.answer_txt(text, instance_name, false);
    require(guest.bridge->statistics().stored_bytes == srv_data(631, host_name).size() + 4);
}

void aTextThatDoesNotFitBesideTheServiceFollows() {
    const std::string host =
        std::string(63, 'a') + "." + std::string(63, 'b') + "." + std::string(63, 'c') + ".local.";
    const std::string instance = std::string(63, 'i') + "._ipp._tcp.local.";
    Harness guest;
    guest.ask_type();
    guest.find_instance(instance);
    guest.answer_srv(instance, srv_data(631, host));
    Bytes text;
    for (int index = 0; index < 5; ++index) {
        text.push_back(219);
        text.insert(text.end(), 219, static_cast<std::uint8_t>('a' + index));
    }
    guest.answer_txt(text, instance);
    guest.answer_address({192, 0, 2, 20}, host);
    guest.advance(mdns::settle);
    require(guest.frames.size() == 2);
    const auto all = once(guest.replies());
    require(record_of(all, type_txt) != nullptr && record_of(all, type_txt)->data == text);
    require(all.size() == 4);
}

void aLegacyAskerIsToldTheAnsweredQuestion() {
    Harness guest{{"_ipp._tcp", "_airplay._tcp"}};
    guest.ask_type();
    guest.show_printer();
    guest.frames.clear();
    /* Neither a type that is not listed nor one with nothing to say. */
    guest.ask({.questions = {{"_http._tcp.local.", type_ptr}, {"_airplay._tcp.local.", type_ptr},
                   {ipp, type_ptr}},
                  .id = 7},
        40000);
    const auto replies = guest.replies();
    require(replies.size() == 1 && replies[0].questions == 1 && replies[0].asked == wire(ipp));
}

void aPointerNeverOutlivesItsService() {
    Harness guest;
    guest.ask_type();
    guest.show_printer();
    guest.frames.clear();
    guest.ask_type();
    auto replies = guest.replies();
    require(replies.size() == 1);
    const std::uint32_t held = replies[0].answers[0].ttl;
    require(held <= record_of(replies[0].extra, type_srv)->ttl, "pointer against service");
    require(held <= record_of(replies[0].extra, type_a)->ttl);
    /* Android asks again at 0.8 of the service's life and names what it holds. */
    guest.advance(96s);
    guest.ask({.questions = {{ipp, type_ptr}}, .known = {{ipp, instance_name, held - 96}}});
    replies = guest.replies();
    require(replies.size() == 1 && record_of(replies[0].extra, type_srv) != nullptr);
}

void aKnownAnswerWithoutDataSuppressesNothing() {
    Harness guest;
    guest.ask_type();
    guest.show_printer();
    guest.frames.clear();
    Bytes message = message_of({.questions = {{ipp, type_ptr}}});
    message[7] = 1;
    const auto owner = wire(ipp);
    message.insert(message.end(), owner.begin(), owner.end());
    put16(message, type_ptr);
    put16(message, 1);
    put32(message, 4500);
    put16(message, 0); /* no data: what follows is not its target */
    const auto next = wire(instance_name);
    message.insert(message.end(), next.begin(), next.end());
    guest.bridge->question(from_guest(), message);
    require(guest.replies().size() == 1);
}

void compressedNamesAreReadAndNoneFromTheHeader() {
    Harness guest;
    guest.ask_type();
    guest.show_printer();
    guest.frames.clear();
    /* A second question and a known answer that point back to the first. */
    Bytes message = message_of({.questions = {{ipp, type_ptr}}});
    message[5] = 2;
    message[7] = 1;
    for (const std::uint16_t value : {0xc00c, 12, 1, 0xc00c, 12, 1, 0, 4500, 13})
        put16(message, value);
    message.push_back(10);
    for (const char c : std::string{"Front Desk"})
        message.push_back(static_cast<std::uint8_t>(c));
    put16(message, 0xc00c);
    guest.bridge->question(from_guest(), message);
    require(guest.frames.empty() && guest.bridge->statistics().suppressed == 1);

    Harness other;
    Bytes bad{0, 0, 0, 0, 0, 2, 0, 0, 0, 0, 0, 0, 0xc0, 0x00, 0, 12, 0, 1};
    const auto name = wire(ipp);
    bad.insert(bad.end(), name.begin(), name.end());
    put16(bad, type_ptr);
    put16(bad, 1);
    other.bridge->question(from_guest(), bad);
    require(other.discovery.browses == 0, "a pointer into the header");
}

void oneTypeCannotStarveTheOthers() {
    Harness guest({"_ipp._tcp", "_t1._tcp"});
    guest.ask_type();
    guest.ask_type("_t1._tcp.local.");
    Bytes large;
    for (int index = 0; index < 5; ++index) {
        large.push_back(199);
        large.insert(large.end(), 199, 'x');
    }
    for (std::size_t index = 0; index < 140; ++index) {
        const auto name = "p" + std::to_string(index) + "._ipp._tcp.local.";
        if (!guest.serve_instance("_ipp._tcp", index, "a" + std::to_string(index) + ".local."))
            continue;
        guest.answer_srv(name, srv_data(9100, "b" + std::to_string(index) + ".local."));
        guest.answer_txt(large, name);
        guest.answer_txt(Bytes(large.begin(), large.end() - 200), name);
    }
    require(guest.serve_instance("_t1._tcp", 0, "other.local."), "an instance is left");
    guest.answer_txt(large, "p0._t1._tcp.local.");
    guest.answer_address({192, 0, 2, 20}, "other.local.");
    guest.advance(mdns::settle);
    const auto replies = guest.replies();
    require(replies.size() == 1 && record_of(replies[0].extra, type_txt)->data == large);
}

void anAddressOfAnotherLinkIsNotTold() {
    Harness guest;
    guest.ask_type();
    guest.find_instance(instance_name, 4);
    guest.answer_srv();
    guest.answer_txt(txt_data("rp=ipp/print"));
    guest.answer_address({192, 0, 2, 99}, host_name, true, 9);
    guest.advance(mdns::settle);
    require(guest.frames.empty(), "only an address of another link");
    guest.answer_address({192, 0, 2, 20});
    guest.advance(mdns::settle);
    auto replies = guest.replies();
    require(replies.size() == 1 && count_of(replies[0].extra, type_a) == 1);
    require(record_of(replies[0].extra, type_a)->data == Bytes{192, 0, 2, 20});
    guest.ask({.questions = {{host_name, type_a}}});
    replies = guest.replies();
    require(replies.size() == 1 && replies[0].answers.size() == 1);
    /* The service found on that link too: its address there is the host's. */
    guest.find_instance(instance_name, 9);
    guest.advance(mdns::settle);
    replies = guest.replies();
    require(replies.size() == 1 && count_of(replies[0].extra, type_a) == 2);
}

void aServiceWithoutTextIsToldWithAnEmptyOne() {
    /* The query is not answered, is refused before the service would be told,
     * or is refused while it waits. */
    for (const int refused : {0, 1, 2}) {
        Harness guest;
        guest.ask_type();
        guest.find_instance();
        const auto asked = guest.now;
        guest.answer_srv();
        if (refused == 1)
            guest.bridge->failed(guest.discovery.find(instance_name, type_txt), -65554);
        guest.answer_address({192, 0, 2, 20});
        guest.advance(mdns::settle);
        if (refused == 0) {
            require(guest.frames.empty(), "not yet known to have none");
            require(guest.bridge->deadline() == asked + 2s, "waits until then");
            guest.advance(asked + 2s - guest.now - 1ms);
            require(guest.frames.empty());
            guest.advance(1ms);
        } else if (refused == 2) {
            require(guest.frames.empty());
            guest.bridge->failed(guest.discovery.find(instance_name, type_txt), -65554);
            guest.advance(mdns::settle);
        }
        const auto replies = guest.replies();
        require(replies.size() == 1);
        const auto* text = record_of(replies[0].extra, type_txt);
        require(text != nullptr && text->data == Bytes{0});
    }
}

void aTextThatComesLateIsToldAtOnce() {
    Harness guest;
    guest.ask_type();
    guest.find_instance();
    guest.answer_srv();
    guest.answer_address({192, 0, 2, 20});
    guest.advance(mdns::settle);
    guest.advance(200ms - mdns::settle);
    require(guest.frames.empty());
    guest.answer_txt(txt_data("rp=ipp/print"));
    guest.advance(mdns::settle);
    const auto replies = guest.replies();
    require(replies.size() == 1, "one announcement");
    require(record_of(replies[0].extra, type_txt)->data == txt_data("rp=ipp/print"));
    /* Once told, a record that goes does not take the service back. */
    guest.answer_txt(txt_data("rp=ipp/print"), instance_name, false);
    guest.advance(mdns::settle);
    const auto without = guest.replies();
    require(without.size() == 1 && without[0].answers[0].ttl == 120);
    guest.advance(2s);
    require(guest.frames.empty());
}

void aQuestionWhileTheTextIsAwaitedIsNotAnswered() {
    Harness guest;
    guest.ask_type();
    guest.find_instance();
    guest.answer_srv();
    guest.answer_address({192, 0, 2, 20});
    guest.advance(mdns::settle);
    guest.ask_type();
    guest.ask({.questions = {{instance_name, type_srv}}});
    guest.ask({.questions = {{instance_name, type_txt}}});
    guest.ask({.questions = {{instance_name, type_any}}});
    require(guest.frames.empty(), "no stand-in in the gap");
}

/* What the frames of one second cannot hold follows in the next ones. */
void aCutAnswerFollowsInTheNextSecond() {
    Harness guest({"_ipp._tcp", "_t1._tcp"});
    guest.ask_type();
    guest.ask_type("_t1._tcp.local.");
    Bytes large;
    for (int index = 0; index < 5; ++index) {
        large.push_back(199);
        large.insert(large.end(), 199, 'x');
    }
    std::set<Bytes> names;
    for (std::size_t index = 0; index < 2 * mdns::type_instance_limit; ++index) {
        const std::string type = index < mdns::type_instance_limit ? "_ipp._tcp" : "_t1._tcp";
        const auto name = "p" + std::to_string(index) + "." + type + ".local.";
        require(guest.serve_instance(type, index));
        guest.answer_txt(large, name);
        names.insert(wire(name));
    }
    guest.answer_address({192, 0, 2, 20});
    for (int second = 0; second < 4; ++second)
        guest.advance(1s);
    guest.frames.clear();
    guest.now += 2s;
    guest.ask({.questions = {{ipp, type_ptr}, {"_t1._tcp.local.", type_ptr}}});
    require(guest.frames.size() == mdns::frame_budget, "cut");
    for (int second = 0; second < 3; ++second)
        guest.advance(1s);
    std::set<Bytes> services;
    std::set<Bytes> texts;
    for (const auto& reply : guest.replies())
        for (const auto* records : {&reply.answers, &reply.extra})
            for (const auto& record : *records) {
                if (record.type == type_srv)
                    services.insert(record.name);
                if (record.type == type_txt)
                    texts.insert(record.name);
            }
    require(services == names && texts == names, "each follows");
}

/* The relay's thread, without the thread (mdns::turn). */
struct Asked {
    dns::Endpoints from;
    Bytes message;
};

struct Driven {
    Harness guest;
    std::optional<mdns::Bridge> bridge;

    Driven() {
        guest.bridge.reset();
    }
    void step(std::optional<std::vector<std::string>> types,
        const std::vector<std::string>& questions = {}, bool readable = false) {
        std::vector<Asked> asked;
        for (const auto& type : questions)
            asked.push_back({from_guest(), message_of({.questions = {{type, type_ptr}}})});
        mdns::turn(
            bridge, guest.discovery, guest.surroundings(), std::move(types), readable, asked);
    }
    /* A printer the guest was told of. */
    void printer() {
        step({{"_ipp._tcp"}}, {ipp});
        auto& discovery = guest.discovery;
        bridge->discovered(discovery.browse_of("_ipp._tcp"), true, 4, instance_name);
        bridge->resolved(
            discovery.find(instance_name, type_srv), true, 4, type_srv, srv_data(631, host_name));
        bridge->resolved(
            discovery.find(instance_name, type_txt), true, 4, type_txt, txt_data("rp=ipp/print"));
        bridge->resolved(discovery.find(host_name, type_a), true, 4, type_a,
            std::array<std::uint8_t, 4>{192, 0, 2, 20});
        guest.now += mdns::settle;
        step(std::nullopt);
        require(guest.replies().size() == 1);
    }
};

void aChangedListIsAppliedBeforeAnythingElse() {
    Driven driven;
    driven.printer();
    driven.step({{"_airplay._tcp"}}, {ipp, "_airplay._tcp.local."});
    require(driven.guest.discovery.browse_of("_ipp._tcp") == 0, "asked by the old list");
    require(driven.guest.discovery.browse_of("_airplay._tcp") != 0);
    require(driven.bridge->statistics().refused_questions == 1);
    const auto gone = once(driven.guest.replies());
    require(gone.size() == 1 && gone[0].ttl == 0 && gone[0].data == wire(instance_name));
    /* A type that stays listed is not taken back; switching off takes all. */
    Driven kept;
    kept.printer();
    kept.step({{"_ipp._tcp", "_airplay._tcp"}});
    require(kept.guest.frames.empty());
    Driven off;
    off.printer();
    off.step({std::vector<std::string>{}});
    require(off.guest.replies().size() == 1);
}

void aLostConnectionIsSeenBeforeTheQuestions() {
    Driven driven;
    driven.printer();
    auto& discovery = driven.guest.discovery;
    discovery.on_process = [&] { discovery.gone = true; };
    driven.step(std::nullopt, {ipp}, true);
    for (const auto& record : once(driven.guest.replies()))
        require(record.type == type_ptr && record.ttl == 0, "nothing from the dead connection");
    /* A browse that finds the service gone is retried soon, not after a
     * refusal's delay. */
    discovery.on_process = nullptr;
    discovery.next_error = -65563;
    discovery.lose_on_error = true;
    driven.guest.now += mdns::reconnect_delay;
    driven.step(std::nullopt);
    require(driven.bridge->deadline() == driven.guest.now + mdns::reconnect_delay, "retry");
}

} // namespace

int main() {
    typeListsAreValidated();
    aListedTypeIsBrowsedAndAnswered();
    knownAnswersAreNotRepeated();
    aClaimedTimeDoesNotLetARecordExpire();
    onlyListedTypesReachTheHost();
    theGuestsOwnMulticastIsNotPassedOn();
    unicastAndLegacyAsking();
    anInstanceAskedByNameBrowsesItsType();
    aServiceThatLeavesIsTakenBack();
    anAddressOrPortThatChangesIsToldAgain();
    anAddressTheGuestCannotUseIsNotTold();
    theBrowseEndsAfterTheLastQuestion();
    aRefusedBrowseIsNotRepeatedAtOnce();
    aLostConnectionIsRenewed();
    everythingEndsWithTheBridge();
    aFloodOfAnswersIsBounded();
    aHostileRecordIsNotBelieved();
    aFloodOfQuestionsIsBounded();
    announcementsWaitForTheBudget();
    brokenMessagesAskNothing();
    onlyTheMulticastDnsGroupIsRead();
    onlyNamesOfTheLocalDomainAreLookedUp();
    goodbyesSpendTheBudget();
    aWithdrawnBridgeSaysEveryGoodbye();
    onlyWhatWasSentIsTakenBack();
    eachRecordIsSentOnce();
    aLongTextKeepsThePrintKeys();
    aTextThatDoesNotFitBesideTheServiceFollows();
    aLegacyAskerIsToldTheAnsweredQuestion();
    aPointerNeverOutlivesItsService();
    aKnownAnswerWithoutDataSuppressesNothing();
    compressedNamesAreReadAndNoneFromTheHeader();
    oneTypeCannotStarveTheOthers();
    anAddressOfAnotherLinkIsNotTold();
    aServiceWithoutTextIsToldWithAnEmptyOne();
    aTextThatComesLateIsToldAtOnce();
    aQuestionWhileTheTextIsAwaitedIsNotAnswered();
    aCutAnswerFollowsInTheNextSecond();
    aChangedListIsAppliedBeforeAnythingElse();
    aLostConnectionIsSeenBeforeTheQuestions();
    return 0;
}
