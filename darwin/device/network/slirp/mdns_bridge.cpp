// SPDX-License-Identifier: GPL-2.0-or-later
#include "mdns_bridge.hpp"

#include "dns_message.hpp"

#include <algorithm>
#include <tuple>
#include <utility>

namespace uml::network::mdns {
namespace {

constexpr std::uint16_t type_ptr = 12;
constexpr std::uint16_t type_txt = 16;
constexpr std::uint16_t type_srv = 33;
/* The class's top bit asks for a unicast answer in a question and flushes the
 * cache in a record (RFC 6762 5.4 and 10.2). */
constexpr std::uint16_t class_flag = 0x8000;
constexpr std::uint16_t mdns_port = 5353;
/* The gateway: it is on the guest's link, so Android accepts its answers. */
constexpr dns::Ipv4Address responder_address{10, 0, 2, 2};
constexpr dns::Ipv4Address group_address{224, 0, 0, 251};
constexpr dns::MacAddress group_mac{0x01, 0x00, 0x5e, 0x00, 0x00, 0xfb};
/* What fits one 1500-byte IPv4 and UDP packet. */
constexpr std::size_t packet_limit = 1500 - 20 - 8;
constexpr std::size_t header_size = 12;
constexpr std::size_t name_limit = 255;
constexpr std::size_t label_limit = 63;
constexpr auto ttl_seconds = static_cast<std::uint32_t>(record_life.count());
/* A legacy resolver that asks from another port caches for no longer. */
constexpr std::uint32_t legacy_ttl = 10;

std::uint16_t get16(std::span<const std::uint8_t> bytes, std::size_t at) {
    return static_cast<std::uint16_t>((bytes[at] << 8) | bytes[at + 1]);
}

std::uint32_t get32(std::span<const std::uint8_t> bytes, std::size_t at) {
    return (static_cast<std::uint32_t>(get16(bytes, at)) << 16) | get16(bytes, at + 2);
}

void put16(Bytes& bytes, std::uint16_t value) {
    bytes.push_back(static_cast<std::uint8_t>(value >> 8));
    bytes.push_back(static_cast<std::uint8_t>(value));
}

void put32(Bytes& bytes, std::uint32_t value) {
    put16(bytes, static_cast<std::uint16_t>(value >> 16));
    put16(bytes, static_cast<std::uint16_t>(value));
}

/* A wire name as a key: ASCII case folded. A label's length byte is below 'A',
 * so folding every byte leaves the lengths as they are. */
std::string key_of(std::span<const std::uint8_t> name) {
    std::string key(name.begin(), name.end());
    for (auto& c : key)
        if (c >= 'A' && c <= 'Z')
            c = static_cast<char>(c - 'A' + 'a');
    return key;
}

/* The name at `at`, decompressed, with `at` moved past it. A pointer must lead
 * backwards, so a loop of pointers ends. */
std::optional<Bytes> read_name(std::span<const std::uint8_t> message, std::size_t& at) {
    Bytes name;
    std::size_t here = at;
    std::size_t limit = message.size();
    bool jumped = false;
    for (;;) {
        if (here >= message.size())
            return std::nullopt;
        const std::uint8_t length = message[here];
        if ((length & 0xc0) == 0xc0) {
            if (here + 1 >= message.size())
                return std::nullopt;
            const auto target =
                static_cast<std::size_t>(((length & 0x3f) << 8) | message[here + 1]);
            if (target < header_size || target >= here || target >= limit)
                return std::nullopt;
            if (!jumped)
                at = here + 2;
            jumped = true;
            limit = target;
            here = target;
            continue;
        }
        if (length > label_limit || here + length + 1 > message.size() ||
            name.size() + length + 1 > name_limit)
            return std::nullopt;
        const auto first = message.begin() + static_cast<std::ptrdiff_t>(here);
        name.insert(name.end(), first, first + length + 1);
        here += length + 1U;
        if (length == 0) {
            if (!jumped)
                at = here;
            return name;
        }
    }
}

/* An uncompressed wire name that is exactly `name`, with a label before
 * "local": the rule for every name that comes from the network, so that none of
 * them is looked up beyond the local link. */
bool local_name(std::span<const std::uint8_t> name) {
    std::size_t at = 0;
    std::size_t last = 0;
    while (at < name.size() && name[at] != 0) {
        if (name[at] > label_limit)
            return false;
        last = at;
        at += name[at] + 1U;
    }
    return last > 0 && name.size() <= name_limit && at + 1 == name.size() &&
        key_of(name.subspan(last)) == std::string_view{"\5local", 7};
}

/* SRV data: priority, weight, port and the target's name. */
bool valid_srv(std::span<const std::uint8_t> data) {
    return data.size() > 6 && local_name(data.subspan(6));
}

/* TXT data: strings, each after its length, together exactly the data. */
bool valid_txt(std::span<const std::uint8_t> data) {
    std::size_t at = 0;
    while (at < data.size())
        at += data[at] + 1U;
    return !data.empty() && at == data.size();
}

/* Whether a TXT string holds one of the keys a print service looks for. */
bool needed_key(std::span<const std::uint8_t> entry) {
    const auto text = entry.subspan(1);
    const std::string key = key_of(text.first(
        static_cast<std::size_t>(std::ranges::find(text, std::uint8_t{'='}) - text.begin())));
    for (const std::string_view wanted :
        {"txtvers", "rp", "uuid", "note", "ty", "pdl", "print_wfds"})
        if (key == wanted)
            return true;
    return false;
}

/* A record that fits, or the strings that do: those with a needed key first. */
Bytes trimmed_txt(std::span<const std::uint8_t> data) {
    if (data.size() <= txt_limit)
        return {data.begin(), data.end()};
    Bytes out;
    for (const bool needed : {true, false})
        for (std::size_t at = 0; at < data.size(); at += data[at] + 1U) {
            const auto entry = data.subspan(at, data[at] + 1U);
            if (needed_key(entry) == needed && out.size() + entry.size() <= txt_limit)
                out.insert(out.end(), entry.begin(), entry.end());
        }
    return out;
}

/* An address the guest can reach through the network: not this machine's
 * loopback, none of the guest's own network, no group or reserved address. */
bool reachable_from_guest(std::span<const std::uint8_t> address) {
    if (address[0] == 0 || address[0] == 127 || address[0] >= 224)
        return false;
    return !(address[0] == 10 && address[1] == 0 && address[2] == 2);
}

Bytes encode_record(
    const Bytes& name, std::uint16_t type, const Bytes& data, std::uint32_t ttl, bool legacy) {
    Bytes out{name};
    put16(out, type);
    const bool unique = type != type_ptr && !legacy;
    put16(out, static_cast<std::uint16_t>(dns::class_in | (unique ? class_flag : 0)));
    put32(out, legacy ? std::min(ttl, legacy_ttl) : ttl);
    put16(out, static_cast<std::uint16_t>(data.size()));
    out.insert(out.end(), data.begin(), data.end());
    return out;
}

} // namespace

std::optional<std::vector<std::string>> parse_types(std::string_view list) {
    std::vector<std::string> types;
    std::set<std::string> seen;
    if (list.empty())
        return types;
    for (std::size_t start = 0;;) {
        const auto comma = list.find(',', start);
        const auto entry =
            list.substr(start, comma == std::string_view::npos ? comma : comma - start);
        const auto suffix = entry.size() > 5 ? entry.substr(entry.size() - 5) : std::string_view{};
        if (suffix != "._tcp" && suffix != "._udp")
            return std::nullopt;
        const auto service = entry.substr(0, entry.size() - 5);
        if (service.size() < 2 || service.size() > label_limit || service.front() != '_')
            return std::nullopt;
        const bool plain = std::ranges::all_of(service.substr(1), [](char c) {
            return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                c == '-';
        });
        if (!plain)
            return std::nullopt;
        std::string folded{entry};
        for (auto& c : folded)
            if (c >= 'A' && c <= 'Z')
                c = static_cast<char>(c - 'A' + 'a');
        if (seen.insert(std::move(folded)).second) {
            if (types.size() == type_limit)
                return std::nullopt;
            types.emplace_back(entry);
        }
        if (comma == std::string_view::npos)
            return types;
        start = comma + 1;
    }
}

Bridge::Bridge(Discovery& discovery, std::vector<std::string> types, Surroundings surroundings)
    : discovery_(discovery), surroundings_(std::move(surroundings)) {
    for (auto& name : types) {
        if (types_.size() == type_limit)
            break;
        auto wire = dns::wire_name(name + ".local");
        if (!wire)
            continue;
        Type type;
        type.key = key_of(*wire);
        type.wire = std::move(*wire);
        type.name = std::move(name);
        types_.push_back(std::move(type));
    }
    discovery_.set_client(*this);
}

Bridge::~Bridge() {
    discovery_.close();
}

void Bridge::question(const dns::Endpoints& from, std::span<const std::uint8_t> message) noexcept {
    try {
        handle_question(from, message);
    } catch (...) {
        /* Out of memory: the guest asks again. */
    }
}

void Bridge::handle_question(const dns::Endpoints& from, std::span<const std::uint8_t> message) {
    /* An answer or announcement is the guest's own, and stays in it. */
    if (message.size() < header_size || (get16(message, 2) & 0xf800) != 0)
        return;
    const std::size_t questions = get16(message, 4);
    const std::size_t known_count = get16(message, 6);
    /* A query with records under authority probes a name before claiming it. */
    if (get16(message, 8) != 0) {
        ++counted_.ignored_probes;
        return;
    }
    if (questions == 0)
        return;
    guest_ = from;
    const bool legacy = from.guest_port != mdns_port;
    bool unicast = legacy;
    std::size_t at = header_size;
    Bytes echoed;
    std::vector<std::tuple<Bytes, std::uint16_t, std::uint16_t>> asked; /* name, type, class */
    const std::size_t read = std::min(questions, question_limit);
    for (std::size_t index = 0; index < read; ++index) {
        auto name = read_name(message, at);
        if (!name || at + 4 > message.size())
            return;
        const std::uint16_t type = get16(message, at);
        const std::uint16_t klass = get16(message, at + 2);
        at += 4;
        unicast = unicast || (klass & class_flag) != 0;
        const std::uint16_t plain = klass & static_cast<std::uint16_t>(~class_flag);
        if (plain != dns::class_in && plain != dns::type_any)
            continue;
        const auto key = key_of(*name);
        if (type == type_ptr) {
            const auto found = std::ranges::find(types_, key, &Type::key);
            if (found == types_.end()) {
                ++counted_.refused_questions;
                continue;
            }
            want(static_cast<std::size_t>(found - types_.begin()));
        } else if (type == dns::type_a) {
            /* Only a host that a found service names. */
            if (!hosts_.contains(key)) {
                ++counted_.refused_questions;
                continue;
            }
            for (const auto& [instance_key, instance] : instances_)
                for (const auto& record : instance.srv_records)
                    if (key_of(std::span{record.data}.subspan(6)) == key)
                        want(instance.type);
        } else if (type == type_srv || type == type_txt || type == dns::type_any) {
            const auto found = type_of(*name);
            if (!found) {
                ++counted_.refused_questions;
                continue;
            }
            want(*found);
        } else {
            continue; /* AAAA and the rest: the guest has no IPv6 to reach */
        }
        const bool again = std::ranges::any_of(asked, [&](const auto& other) {
            return std::get<1>(other) == type && key_of(std::get<0>(other)) == key;
        });
        if (!again)
            asked.emplace_back(std::move(*name), type, klass);
    }
    Known known;
    if (questions <= question_limit) {
        for (std::size_t index = 0; index < std::min(known_count, known_answer_limit); ++index) {
            const auto name = read_name(message, at);
            if (!name || at + 10 > message.size())
                break;
            const std::uint16_t type = get16(message, at);
            const std::uint32_t ttl = get32(message, at + 4);
            const std::size_t length = get16(message, at + 8);
            at += 10;
            if (at + length > message.size())
                break;
            /* RFC 6762 7.1: the guest holds it for at least half its time. */
            if (type == type_ptr && ttl >= ttl_seconds / 2) {
                std::size_t inside = at;
                const auto target = read_name(message, inside);
                if (target && inside == at + length)
                    known.emplace(key_of(*name), key_of(*target));
            }
            at += length;
        }
    }

    std::vector<Answer> answers;
    std::vector<Answer> extra;
    const auto add = [](std::vector<Answer>& to, Answer answer) {
        const bool have = std::ranges::any_of(to, [&](const Answer& other) {
            return other.type == answer.type && other.data == answer.data &&
                other.name == answer.name;
        });
        if (!have)
            to.push_back(std::move(answer));
    };
    const auto now = surroundings_.now();
    for (const auto& [name, type, klass] : asked) {
        const auto key = key_of(name);
        if (type == type_ptr) {
            for (auto& [instance_key, instance] : instances_) {
                if (types_[instance.type].key != key || !usable(instance))
                    continue;
                /* A querier may claim more time on a record than is left of it
                 * (Android's does) and then let it expire: only a pointer that
                 * was sent less than half a life ago is held back. */
                if (known.contains({key, instance_key}) && instance.pointer_sent &&
                    now - *instance.pointer_sent < record_life / 2) {
                    ++counted_.suppressed;
                    told(instance);
                    continue;
                }
                add(answers, {types_[instance.type].wire, type_ptr, instance.wire, ttl_seconds});
                collect(instance, extra);
            }
        } else if (type == dns::type_a) {
            for (const auto& [instance_key, instance] : instances_) {
                std::vector<Answer> all;
                collect(instance, all);
                for (auto& answer : all)
                    if (answer.type == dns::type_a && key_of(answer.name) == key)
                        add(answers, std::move(answer));
            }
        } else {
            const auto instance = instances_.find(key);
            if (instance == instances_.end() || !usable(instance->second))
                continue;
            std::vector<Answer> all;
            collect(instance->second, all);
            for (auto& answer : all) {
                const bool of_instance = answer.type != dns::type_a;
                if (of_instance && (type == dns::type_any || type == answer.type))
                    add(answers, std::move(answer));
                else if (answer.type == dns::type_a && type != type_txt)
                    add(extra, std::move(answer));
            }
        }
        /* A legacy resolver is told the question that is answered. */
        if (legacy && echoed.empty() && !answers.empty()) {
            echoed = name;
            put16(echoed, type);
            put16(echoed, klass);
        }
    }
    /* Each record once: what is answered is not repeated beside it. */
    std::vector<Answer> beside;
    for (auto& answer : extra) {
        const auto same = [&](const Answer& other) {
            return other.type == answer.type && other.data == answer.data &&
                other.name == answer.name;
        };
        if (std::ranges::none_of(answers, same) && std::ranges::none_of(beside, same))
            beside.push_back(std::move(answer));
    }
    if (answers.empty())
        return;
    const std::size_t sent =
        announce(answers, beside, unicast ? &from : nullptr, legacy, get16(message, 0), echoed);
    /* What the second's frames cannot hold follows in the next ones. */
    answers.insert(answers.end(), beside.begin(), beside.end());
    for (const auto& left : std::span{answers}.subspan(sent))
        for (auto& [key, instance] : instances_)
            if (instance.wire == left.name)
                mark_changed(instance);
    /* Only a service whose pointer went out counts as told. */
    for (const auto& gone_out : std::span{answers}.first(sent))
        if (gone_out.type == type_ptr)
            for (auto& [key, instance] : instances_)
                if (instance.wire == gone_out.data) {
                    told(instance);
                    /* A legacy resolver's short cache is another one. */
                    if (!legacy)
                        instance.pointer_sent = now;
                }
}

void Bridge::want(std::size_t index) {
    auto& type = types_[index];
    const auto now = surroundings_.now();
    type.wanted = true;
    type.asked = now;
    if (type.browse == 0 && now >= type.retry_at)
        browse(index);
}

void Bridge::browse(std::size_t index) {
    auto& type = types_[index];
    Discovery::Token token{};
    const std::int32_t error = discovery_.browse(type.name, token);
    if (error != 0) {
        type.retry_at = surroundings_.now() + retry_delay;
        if (surroundings_.report)
            surroundings_.report("local discovery cannot browse", error);
        return;
    }
    type.browse = token;
    pending_[token] = {Operation::browse, index, {}};
}

std::optional<std::size_t> Bridge::type_of(std::span<const std::uint8_t> name) const {
    /* An instance name is one label before the type. */
    if (name.empty() || name[0] == 0 || name[0] + 1U >= name.size())
        return std::nullopt;
    const auto key = key_of(name.subspan(name[0] + 1U));
    const auto found = std::ranges::find(types_, key, &Type::key);
    if (found == types_.end())
        return std::nullopt;
    return static_cast<std::size_t>(found - types_.begin());
}

void Bridge::discovered(Discovery::Token token, bool added, std::uint32_t interface_index,
    std::string_view instance) noexcept {
    try {
        const auto found = pending_.find(token);
        if (found == pending_.end() || found->second.operation != Operation::browse)
            return;
        const std::size_t type = found->second.type;
        const auto name = dns::wire_name(instance);
        if (!name || !local_name(*name) || type_of(*name) != type) {
            ++counted_.dropped_records;
            return;
        }
        const auto key = key_of(*name);
        const auto existing = instances_.find(key);
        if (added) {
            if (existing == instances_.end())
                add_instance(type, interface_index, *name);
            else if (existing->second.interfaces.insert(interface_index).second)
                mark_changed(existing->second);
        } else if (existing != instances_.end()) {
            existing->second.interfaces.erase(interface_index);
            if (existing->second.interfaces.empty()) {
                remove_instance(key, true);
                flush_goodbyes();
            } else {
                mark_changed(existing->second);
            }
        }
    } catch (...) {
    }
}

void Bridge::add_instance(std::size_t type, std::uint32_t interface_index, const Bytes& name) {
    if (instances_.size() >= instance_limit || types_[type].instances >= type_instance_limit) {
        ++counted_.dropped_records;
        return;
    }
    const auto key = key_of(name);
    auto& instance = instances_[key];
    instance.type = type;
    instance.wire = name;
    instance.interfaces.insert(interface_index);
    instance.text_due = surroundings_.now() + text_wait;
    ++types_[type].instances;
    const auto text = dns::presentation_name(name);
    for (const auto& [kind, operation, token] :
        {std::tuple{type_srv, Operation::srv, &instance.srv},
            std::tuple{type_txt, Operation::txt, &instance.txt}}) {
        const std::int32_t error = discovery_.query(text, kind, *token);
        if (error == 0)
            pending_[*token] = {operation, type, key};
        else
            *token = 0;
    }
}

void Bridge::release(Discovery::Token& token) noexcept {
    if (token == 0)
        return;
    discovery_.release(token);
    pending_.erase(token);
    token = 0;
}

/* RFC 6762 10.1: a record that went away is announced once with TTL 0. */
void Bridge::goodbye(const Instance& instance) {
    if (leaving_.size() < instance_limit)
        leaving_.push_back({types_[instance.type].wire, type_ptr, instance.wire, 0});
}

void Bridge::flush_goodbyes() {
    const std::size_t sent = announce(leaving_, {}, nullptr, false, 0, {});
    leaving_.erase(leaving_.begin(), leaving_.begin() + static_cast<std::ptrdiff_t>(sent));
    if (!leaving_.empty())
        wake_at(window_ + std::chrono::seconds{1});
}

/* A service that is told again is not taken back afterwards. */
void Bridge::told(Instance& instance) {
    instance.announced = true;
    std::erase_if(leaving_, [&](const Answer& gone) { return gone.data == instance.wire; });
}

void Bridge::withdraw(const std::vector<std::string>& kept) noexcept {
    try {
        for (auto& [key, instance] : instances_)
            if (instance.announced &&
                std::ranges::find(kept, types_[instance.type].name) == kept.end()) {
                goodbye(instance);
                instance.announced = false;
            }
        /* The bridge ends after this, so its last words get frames of their
         * own: every instance it may hold fits in them. */
        window_frames_ = 0;
        flush_goodbyes();
    } catch (...) {
    }
}

void Bridge::remove_instance(const std::string& key, bool say_goodbye) {
    const auto found = instances_.find(key);
    if (found == instances_.end())
        return;
    auto& instance = found->second;
    if (say_goodbye && instance.announced)
        goodbye(instance);
    release(instance.srv);
    release(instance.txt);
    for (const auto* records : {&instance.srv_records, &instance.txt_records})
        for (const auto& record : *records)
            stored_bytes_ -= record.data.size();
    --types_[instance.type].instances;
    instances_.erase(found);
    sync_hosts();
}

/* A host is kept, and its address asked, while an SRV record names it. */
void Bridge::sync_hosts() {
    std::map<std::string, Bytes> named;
    for (const auto& [key, instance] : instances_)
        for (const auto& record : instance.srv_records) {
            const auto target = std::span{record.data}.subspan(6);
            named.try_emplace(key_of(target), target.begin(), target.end());
        }
    for (auto host = hosts_.begin(); host != hosts_.end();) {
        if (named.contains(host->first)) {
            ++host;
            continue;
        }
        release(host->second.query);
        for (const auto& record : host->second.addresses)
            stored_bytes_ -= record.data.size();
        host = hosts_.erase(host);
    }
    for (const auto& [key, wire] : named) {
        if (hosts_.contains(key))
            continue;
        if (hosts_.size() >= host_limit) {
            ++counted_.dropped_records;
            continue;
        }
        auto& host = hosts_[key];
        host.wire = wire;
        const std::int32_t error =
            discovery_.query(dns::presentation_name(wire), dns::type_a, host.query);
        if (error == 0)
            pending_[host.query] = {Operation::address, 0, key};
        else
            host.query = 0;
    }
}

bool Bridge::change_record(std::vector<Record>& records, bool added, std::uint32_t interface_index,
    Bytes data, std::size_t limit) {
    const auto found = std::ranges::find(records, data, &Record::data);
    if (added) {
        if (found != records.end()) {
            found->interfaces.insert(interface_index);
            return false;
        }
        if (records.size() >= limit || stored_bytes_ + data.size() > stored_byte_limit) {
            ++counted_.dropped_records;
            return false;
        }
        stored_bytes_ += data.size();
        records.push_back({std::move(data), {interface_index}});
        return true;
    }
    if (found == records.end())
        return false;
    found->interfaces.erase(interface_index);
    if (!found->interfaces.empty())
        return false;
    stored_bytes_ -= found->data.size();
    records.erase(found);
    return true;
}

void Bridge::resolved(Discovery::Token token, bool added, std::uint32_t interface_index,
    std::uint16_t type, std::span<const std::uint8_t> data) noexcept {
    try {
        const auto found = pending_.find(token);
        if (found == pending_.end())
            return;
        const auto operation = found->second.operation;
        const auto key = found->second.key;
        if (operation == Operation::address) {
            const auto host = hosts_.find(key);
            if (type != dns::type_a || data.size() != 4 || host == hosts_.end())
                return;
            const dns::Ipv4Address address{data[0], data[1], data[2], data[3]};
            if (added && (!reachable_from_guest(data) || surroundings_.own_address(address))) {
                ++counted_.dropped_records;
                return;
            }
            if (change_record(host->second.addresses, added, interface_index,
                    {data.begin(), data.end()}, address_limit))
                mark_host_changed(key);
            return;
        }
        const auto instance = instances_.find(key);
        if (instance == instances_.end())
            return;
        if (operation == Operation::srv) {
            if (type != type_srv)
                return;
            if (!valid_srv(data)) {
                ++counted_.dropped_records;
                return;
            }
            if (change_record(instance->second.srv_records, added, interface_index,
                    {data.begin(), data.end()}, record_variant_limit)) {
                sync_hosts();
                mark_changed(instance->second);
            }
        } else if (operation == Operation::txt) {
            if (type != type_txt)
                return;
            /* The same replacement for the record's removal, so that it finds
             * what its addition stored. */
            Bytes text{0};
            if (valid_txt(data))
                text = trimmed_txt(data);
            else if (added)
                ++counted_.dropped_records;
            if (change_record(instance->second.txt_records, added, interface_index, std::move(text),
                    record_variant_limit))
                mark_changed(instance->second);
        }
    } catch (...) {
    }
}

void Bridge::wake_at(Clock::time_point when) {
    if (!announce_at_ || when < *announce_at_)
        announce_at_ = when;
}

void Bridge::mark_changed(Instance& instance) {
    instance.changed = true;
    wake_at(surroundings_.now() + settle);
}

void Bridge::mark_host_changed(const std::string& key) {
    for (auto& [instance_key, instance] : instances_)
        for (const auto& record : instance.srv_records)
            if (key_of(std::span{record.data}.subspan(6)) == key)
                mark_changed(instance);
}

/* An address of another link than the service's is not one of its host. */
bool Bridge::on_link(const Instance& instance, const Record& address) {
    return std::ranges::any_of(address.interfaces,
        [&](std::uint32_t index) { return instance.interfaces.contains(index); });
}

/* Not yet told, no TXT record yet, and the query for one may still bring it. */
bool Bridge::awaits_text(const Instance& instance) const {
    return !instance.announced && instance.txt_records.empty() && instance.txt != 0 &&
        surroundings_.now() < instance.text_due;
}

/* A service that awaits its TXT record, or has no address the guest can use, is
 * not told. */
bool Bridge::usable(const Instance& instance) const {
    return !awaits_text(instance) &&
        std::ranges::any_of(instance.srv_records, [&](const Record& record) {
            const auto host = hosts_.find(key_of(std::span{record.data}.subspan(6)));
            return host != hosts_.end() &&
                std::ranges::any_of(host->second.addresses,
                    [&](const Record& address) { return on_link(instance, address); });
        });
}

void Bridge::collect(const Instance& instance, std::vector<Answer>& into) const {
    for (const auto& record : instance.srv_records)
        into.push_back({instance.wire, type_srv, record.data, ttl_seconds});
    for (const auto& record : instance.txt_records)
        into.push_back({instance.wire, type_txt, record.data, ttl_seconds});
    /* Android resolves a service only with a TXT record, so an empty one. */
    if (instance.txt_records.empty())
        into.push_back({instance.wire, type_txt, {0}, ttl_seconds});
    for (const auto& record : instance.srv_records) {
        const auto host = hosts_.find(key_of(std::span{record.data}.subspan(6)));
        if (host == hosts_.end())
            continue;
        for (const auto& address : host->second.addresses) {
            const bool have = std::ranges::any_of(into, [&](const Answer& other) {
                return other.type == dns::type_a && other.data == address.data &&
                    other.name == host->second.wire;
            });
            if (!have && on_link(instance, address))
                into.push_back({host->second.wire, dns::type_a, address.data, ttl_seconds});
        }
    }
}

bool Bridge::spend_frame() noexcept {
    const auto now = surroundings_.now();
    if (now - window_ >= std::chrono::seconds{1}) {
        window_ = now;
        window_frames_ = 0;
    }
    if (window_frames_ >= frame_budget)
        return false;
    ++window_frames_;
    return true;
}

/* Sends `answers`, then `extra`, each record once, in as many frames as they
 * need and the budget allows. */
std::size_t Bridge::announce(const std::vector<Answer>& answers, const std::vector<Answer>& extra,
    const dns::Endpoints* unicast, bool legacy, std::uint16_t id,
    std::span<const std::uint8_t> echoed) {
    const std::size_t fixed = header_size + echoed.size();
    const std::size_t total = answers.size() + extra.size();
    std::size_t first = 0;
    while (first < total) {
        Bytes body;
        std::uint16_t answer_count = 0;
        std::uint16_t extra_count = 0;
        std::size_t next = first;
        for (; next < total; ++next) {
            const bool main = next < answers.size();
            const auto& answer = main ? answers[next] : extra[next - answers.size()];
            const auto one =
                encode_record(answer.name, answer.type, answer.data, answer.ttl, legacy);
            if (fixed + body.size() + one.size() > packet_limit)
                break;
            body.insert(body.end(), one.begin(), one.end());
            ++(main ? answer_count : extra_count);
        }
        if (next == first) {
            ++first; /* larger than a packet, which the limits preclude */
            continue;
        }
        if (!spend_frame())
            break;
        /* What did not fit beside the answers goes as answers of its own. */
        if (answer_count == 0)
            std::swap(answer_count, extra_count);
        Bytes packet;
        put16(packet, legacy ? id : 0);
        put16(packet, 0x8400);
        put16(packet, legacy && !echoed.empty() ? 1 : 0);
        put16(packet, answer_count);
        put16(packet, 0);
        put16(packet, extra_count);
        packet.insert(packet.end(), echoed.begin(), echoed.end());
        packet.insert(packet.end(), body.begin(), body.end());
        dns::Endpoints to = unicast != nullptr ? *unicast : guest_;
        to.server_address = responder_address;
        to.server_port = mdns_port;
        if (unicast == nullptr) {
            to.guest_mac = group_mac;
            to.guest_address = group_address;
            to.guest_port = mdns_port;
        }
        const auto frame = dns::udp_reply_frame(to, packet, identification_++);
        ++counted_.frames;
        surroundings_.send(frame);
        first = next;
    }
    return first;
}

/* Tells the guest about the instances that changed since the last time, one
 * frame for each, so that the budget never cuts an instance from its records. */
void Bridge::announce_changed() {
    for (auto& [key, instance] : instances_) {
        if (!instance.changed)
            continue;
        if (!usable(instance)) {
            if (instance.announced)
                goodbye(instance);
            instance.announced = false;
            instance.changed = awaits_text(instance);
            if (instance.changed)
                wake_at(instance.text_due);
            continue;
        }
        std::vector<Answer> extra;
        collect(instance, extra);
        const std::size_t sent =
            announce({{types_[instance.type].wire, type_ptr, instance.wire, ttl_seconds}}, extra,
                nullptr, false, 0, {});
        if (sent > 0) {
            told(instance);
            instance.pointer_sent = surroundings_.now();
        }
        if (sent <= extra.size()) {
            /* The budget is spent: the rest waits for the next second. */
            wake_at(window_ + std::chrono::seconds{1});
            break;
        }
        instance.changed = false;
    }
    flush_goodbyes();
}

void Bridge::forget(std::size_t index, bool say_goodbye) {
    std::vector<std::string> keys;
    for (const auto& [key, instance] : instances_)
        if (instance.type == index)
            keys.push_back(key);
    for (const auto& key : keys)
        remove_instance(key, say_goodbye);
    flush_goodbyes();
}

void Bridge::tick() noexcept {
    try {
        const auto now = surroundings_.now();
        for (std::size_t index = 0; index < types_.size(); ++index) {
            auto& type = types_[index];
            if (!type.wanted)
                continue;
            if (now - type.asked >= idle_limit) {
                /* The guest stopped asking: nothing is taken back, for it
                 * forgets on its own. */
                release(type.browse);
                forget(index, false);
                type.wanted = false;
                type.retry_at = {};
            } else if (type.browse == 0 && now >= type.retry_at) {
                browse(index);
            }
        }
        if (announce_at_ && now >= *announce_at_) {
            announce_at_.reset();
            announce_changed();
        }
    } catch (...) {
    }
}

std::optional<Clock::time_point> Bridge::deadline() const noexcept {
    std::optional<Clock::time_point> next = announce_at_;
    const auto earlier = [&](Clock::time_point when) {
        if (!next || when < *next)
            next = when;
    };
    for (const auto& type : types_) {
        if (!type.wanted)
            continue;
        earlier(type.asked + idle_limit);
        if (type.browse == 0)
            earlier(type.retry_at);
    }
    return next;
}

void Bridge::connection_lost() noexcept {
    try {
        for (const auto& [key, instance] : instances_)
            if (instance.announced)
                goodbye(instance);
    } catch (...) {
    }
    discovery_.close();
    pending_.clear();
    instances_.clear();
    hosts_.clear();
    stored_bytes_ = 0;
    announce_at_.reset();
    for (auto& type : types_) {
        type.browse = 0;
        type.instances = 0;
        type.retry_at = surroundings_.now() + reconnect_delay;
    }
    try {
        flush_goodbyes();
    } catch (...) {
    }
}

void Bridge::failed(Discovery::Token token, std::int32_t error) noexcept {
    try {
        const auto found = pending_.find(token);
        if (found == pending_.end())
            return;
        const auto operation = found->second.operation;
        const auto index = found->second.type;
        if (operation == Operation::browse) {
            auto& type = types_[index];
            release(type.browse);
            forget(index, true);
            type.retry_at = surroundings_.now() + retry_delay;
            if (surroundings_.report)
                surroundings_.report("local discovery browse failed", error);
            return;
        }
        Discovery::Token copy = token;
        release(copy);
        for (auto& [key, instance] : instances_) {
            if (instance.srv == token)
                instance.srv = 0;
            if (instance.txt == token) {
                instance.txt = 0;
                mark_changed(instance);
            }
        }
        for (auto& [key, host] : hosts_)
            if (host.query == token)
                host.query = 0;
    } catch (...) {
    }
}

Statistics Bridge::statistics() const noexcept {
    Statistics statistics = counted_;
    for (const auto& type : types_)
        if (type.browse != 0)
            ++statistics.browses;
    statistics.instances = instances_.size();
    statistics.hosts = hosts_.size();
    statistics.stored_bytes = stored_bytes_;
    return statistics;
}

} // namespace uml::network::mdns
