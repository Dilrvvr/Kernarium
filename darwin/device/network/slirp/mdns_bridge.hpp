// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

/*
 * The guest's Wi-Fi is a virtual link, so its multicast DNS reaches nobody.
 * For the service types the application lists, and no others, this bridge
 * answers the guest's questions from the host's DNS service discovery: a
 * question about a listed type starts a browse, and what the browse finds is
 * told to the guest as a multicast DNS answer from the gateway.
 *
 * What leaves the guest is a listed type's name alone, as a browse. Nothing the
 * guest announces, probes for, answers or asks about another type is passed on,
 * and an address is looked up only for a host that a found service names.
 *
 * Everything the guest and the network send is bounded: the listed types, the
 * instances, hosts, records and record bytes kept, the questions read from one
 * packet and the frames sent in a second. A type that nobody has asked about
 * for idle_limit loses its browse and everything found by it. No name from the
 * network is looked up unless it is in the local domain.
 *
 * The bridge is a function of the guest's datagrams, the discovery results and
 * a clock, and it starts no thread: a test drives it with a scripted Discovery.
 */

#include "dns_frames.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace uml::network::mdns {

using Clock = std::chrono::steady_clock;
using Bytes = std::vector<std::uint8_t>;

inline constexpr std::size_t type_limit = 64;
inline constexpr std::size_t instance_limit = 128;
/* One type cannot fill the instances, the hosts or the stored bytes: 32 of them
 * name at most 64 hosts and hold at most 87 KB. */
inline constexpr std::size_t type_instance_limit = 32;
inline constexpr std::size_t host_limit = 96;
/* Addresses of one host, and the SRV or TXT records of one instance. */
inline constexpr std::size_t address_limit = 8;
inline constexpr std::size_t record_variant_limit = 2;
/* The record data kept for all instances and hosts together. */
inline constexpr std::size_t stored_byte_limit = 128 * 1024;
/* A longer TXT record keeps the keys Android's print service reads and then the
 * others while they fit; a malformed or missing one is told as an empty one.
 * With the longest name of a listed instance (140 bytes), twice for a legacy
 * question, a record of this length fits one frame of 1472 bytes. */
inline constexpr std::size_t txt_limit = 1100;
/* One life for every record: a pointer the guest still holds, and so asks
 * about without expecting an answer, never outlives the records that go with
 * it. */
inline constexpr std::chrono::seconds record_life{120};
inline constexpr std::size_t question_limit = 32;
inline constexpr std::size_t known_answer_limit = 128;
/* Answer and announcement frames per second. */
inline constexpr std::size_t frame_budget = 32;
/* Android repeats a question about a service it knows after 0.8 of its TTL of
 * 120 s at most. */
inline constexpr std::chrono::seconds idle_limit{150};
/* SRV, TXT and A results usually arrive together. */
inline constexpr std::chrono::milliseconds settle{60};
/* Android takes a service with a TXT record for complete and tells an app of no
 * later one: the empty one is not told before the real one had this long. */
inline constexpr std::chrono::seconds text_wait{2};
/* A browse the system refused, as when local network access is not allowed, is
 * tried again no sooner than this. */
inline constexpr std::chrono::seconds retry_delay{10};
inline constexpr std::chrono::seconds reconnect_delay{1};

/* The service types of a comma-separated list such as "_ipp._tcp,_scanner._tcp".
 * Nothing when an entry is not "_name._tcp" or "_name._udp" or there are more
 * than type_limit. An empty list gives no types. */
[[nodiscard]] std::optional<std::vector<std::string>> parse_types(std::string_view list);

/*
 * The part of DNS service discovery the bridge uses. Names are in the escaped
 * presentation form dns_sd speaks. Results come to the Client from the
 * implementation's own processing, on the thread that drives the bridge.
 */
class Discovery {
public:
    using Token = std::uint32_t;

    class Client {
    public:
        /* A browse found or lost an instance on one interface. */
        virtual void discovered(Token token, bool added, std::uint32_t interface_index,
            std::string_view instance) noexcept = 0;
        /* A query has a record, or lost it, on one interface. */
        virtual void resolved(Token token, bool added, std::uint32_t interface_index,
            std::uint16_t type, std::span<const std::uint8_t> data) noexcept = 0;
        /* A browse or a query ended with `error`. */
        virtual void failed(Token token, std::int32_t error) noexcept = 0;

    protected:
        ~Client() = default;
    };

    virtual ~Discovery() = default;

    /* Both calls return 0 or the system's error, and set `token` on 0. */
    virtual std::int32_t browse(const std::string& type, Token& token) noexcept = 0;
    virtual std::int32_t query(
        const std::string& name, std::uint16_t type, Token& token) noexcept = 0;
    /* Ends one browse or query; no result of it arrives afterwards. */
    virtual void release(Token token) noexcept = 0;
    /* Ends the connection to the discovery service and every token. */
    virtual void close() noexcept = 0;
    /* Where results go; set once, before the first browse. */
    virtual void set_client(Client& client) noexcept = 0;
};

/* What the bridge needs from the provider around it. */
struct Surroundings {
    /* One Ethernet frame for the guest. */
    std::function<void(std::span<const std::uint8_t>)> send;
    /* Whether `address` belongs to this host: the guest is never told one. */
    std::function<bool(const dns::Ipv4Address& address)> own_address;
    std::function<Clock::time_point()> now;
    /* A line for the log: counts and error codes, never a name or an address. */
    std::function<void(const char* what, std::int32_t code)> report;
};

struct Statistics {
    std::size_t browses{};
    std::size_t instances{};
    std::size_t hosts{};
    std::size_t stored_bytes{};
    std::uint64_t refused_questions{};
    std::uint64_t ignored_probes{};
    std::uint64_t suppressed{};
    std::uint64_t dropped_records{};
    std::uint64_t frames{};
};

class Bridge final : public Discovery::Client {
public:
    Bridge(Discovery& discovery, std::vector<std::string> types, Surroundings surroundings);
    Bridge(const Bridge&) = delete;
    Bridge& operator=(const Bridge&) = delete;
    ~Bridge();

    /* A UDP payload the guest sent to the multicast DNS group. */
    void question(const dns::Endpoints& from, std::span<const std::uint8_t> message) noexcept;
    /* Announces what is due, ends what is idle and retries what failed. */
    void tick() noexcept;
    /* The setting changes: takes back the services the guest was told of whose
     * type `kept` lacks. */
    void withdraw(const std::vector<std::string>& kept) noexcept;
    /* When tick() next has something to do; nothing while nothing is kept. */
    [[nodiscard]] std::optional<Clock::time_point> deadline() const noexcept;
    /* The connection to the discovery service is gone, as after the app was
     * suspended: the guest is told that the services are gone, and the types it
     * still wants are browsed again. */
    void connection_lost() noexcept;

    [[nodiscard]] Statistics statistics() const noexcept;

    void discovered(Discovery::Token token, bool added, std::uint32_t interface_index,
        std::string_view instance) noexcept override;
    void resolved(Discovery::Token token, bool added, std::uint32_t interface_index,
        std::uint16_t type, std::span<const std::uint8_t> data) noexcept override;
    void failed(Discovery::Token token, std::int32_t error) noexcept override;

private:
    /* One record's data, and the interfaces it was seen on. */
    struct Record {
        Bytes data;
        std::set<std::uint32_t> interfaces;
    };
    struct Type {
        std::string name; /* "_ipp._tcp" */
        Bytes wire; /* the type's name in the local domain */
        std::string key;
        Discovery::Token browse{};
        bool wanted{};
        Clock::time_point asked{};
        Clock::time_point retry_at{};
        std::size_t instances{};
    };
    struct Instance {
        std::size_t type{};
        Bytes wire;
        std::set<std::uint32_t> interfaces;
        Discovery::Token srv{};
        Discovery::Token txt{};
        Clock::time_point text_due{}; /* until then a TXT record is awaited */
        std::vector<Record> srv_records;
        std::vector<Record> txt_records;
        bool announced{};
        bool changed{};
        std::optional<Clock::time_point> pointer_sent; /* last sent to the guest */
    };
    struct Host {
        Bytes wire;
        Discovery::Token query{};
        std::vector<Record> addresses;
        std::size_t users{}; /* SRV records that name it */
    };
    enum class Operation { browse, srv, txt, address };
    struct Pending {
        Operation operation{};
        std::size_t type{};
        std::string key;
    };
    struct Answer {
        Bytes name;
        std::uint16_t type{};
        Bytes data;
        std::uint32_t ttl{};
    };
    /* The PTR records the guest says it already holds: (type, instance). */
    using Known = std::set<std::pair<std::string, std::string>>;

    void handle_question(const dns::Endpoints& from, std::span<const std::uint8_t> message);
    void want(std::size_t type);
    void browse(std::size_t type);
    /* Drops everything a type's browse found. */
    void forget(std::size_t type, bool say_goodbye);
    void add_instance(std::size_t type, std::uint32_t interface_index, const Bytes& name);
    void remove_instance(const std::string& key, bool say_goodbye);
    void sync_hosts();
    [[nodiscard]] bool change_record(std::vector<Record>& records, bool added,
        std::uint32_t interface_index, Bytes data, std::size_t limit);
    void release(Discovery::Token& token) noexcept;
    /* Has tick() announce no later than `when`. */
    void wake_at(Clock::time_point when);
    void mark_changed(Instance& instance);
    void mark_host_changed(const std::string& key);
    [[nodiscard]] std::optional<std::size_t> type_of(std::span<const std::uint8_t> name) const;
    [[nodiscard]] bool awaits_text(const Instance& instance) const;
    [[nodiscard]] bool usable(const Instance& instance) const;
    void collect(const Instance& instance, std::vector<Answer>& into) const;
    [[nodiscard]] static bool on_link(const Instance& instance, const Record& address);
    /* Returns how many of the records left, answers first. */
    std::size_t announce(const std::vector<Answer>& answers, const std::vector<Answer>& extra,
        const dns::Endpoints* unicast, bool legacy, std::uint16_t id,
        std::span<const std::uint8_t> echoed);
    [[nodiscard]] bool spend_frame() noexcept;
    /* goodbye() queues the pointer's removal; flush_goodbyes() sends what the
     * budget allows. */
    void goodbye(const Instance& instance);
    void flush_goodbyes();
    void told(Instance& instance);
    void announce_changed();

    Discovery& discovery_;
    Surroundings surroundings_;
    std::vector<Type> types_;
    std::map<std::string, Instance> instances_;
    std::map<std::string, Host> hosts_;
    std::map<Discovery::Token, Pending> pending_;
    std::vector<Answer> leaving_;
    std::size_t stored_bytes_{};
    std::optional<Clock::time_point> announce_at_;
    Clock::time_point window_{};
    std::size_t window_frames_{};
    dns::Endpoints guest_{};
    std::uint16_t identification_{};
    Statistics counted_{};
};

/* One wake-up of the thread that drives a bridge. `types` holds the list when
 * the setting changed since the last one: the old bridge takes back what the
 * new list lacks and ends before anything is read or answered. A lost
 * connection is seen before the questions, and again after the work that may
 * have lost it. */
template <class Connection, class Questions>
void turn(std::optional<Bridge>& bridge, Connection& connection, const Surroundings& surroundings,
    std::optional<std::vector<std::string>> types, bool readable, const Questions& questions) {
    if (types) {
        if (bridge)
            bridge->withdraw(*types);
        bridge.reset();
        bridge.emplace(connection, std::move(*types), surroundings);
    }
    if (!bridge)
        return;
    if (readable)
        connection.process();
    if (connection.lost())
        bridge->connection_lost();
    for (const auto& question : questions)
        bridge->question(question.from, question.message);
    bridge->tick();
    if (connection.lost())
        bridge->connection_lost();
}

} // namespace uml::network::mdns
