// SPDX-License-Identifier: GPL-2.0-or-later
//
// The key store's wire (KNKS frames, version 1) as the guest's builder reads
// it: the golden file that Andarium's GuestKeyStoreProtocol.swift is checked
// against (argv[1], tests/unit/andarium/fixtures/keystore-golden.txt), read
// here by a reader of its own layouts that shares nothing with the Swift
// codec. Every `frame` reads as its `expect` line and encodes back to its
// bytes, every `reject` is refused for its reason, and the HELLO proofs and
// the MATCH assertions are HMAC-SHA256s that this file computes itself. The
// Weaver record has a line kind of its own (`recordlayout weaver_record v1`) and one
// golden record, read with the same walker. The reader ignores entries it does
// not know, so the file may grow, and the lines that the file had at d87ec0ef are
// pinned by their digest: the guest image is staged against them.
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include "require.hpp"

using uml::testing::fail;
using uml::testing::require;
using Bytes = std::vector<uint8_t>;

namespace {

// SHA-256 (FIPS 180-4) and HMAC (RFC 2104), written for this test so that the
// proofs and assertions of the file are checked by a computation that is not
// the codec's.
constexpr uint32_t kRounds[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
};

uint32_t rotr(uint32_t value, int count) { return (value >> count) | (value << (32 - count)); }

Bytes sha256(const Bytes& message) {
    uint32_t state[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                         0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    Bytes data = message;
    data.push_back(0x80);
    while (data.size() % 64 != 56) data.push_back(0);
    const uint64_t bits = uint64_t(message.size()) * 8;
    for (int shift = 56; shift >= 0; shift -= 8) data.push_back(uint8_t(bits >> shift));
    for (std::size_t block = 0; block < data.size(); block += 64) {
        uint32_t w[64];
        for (std::size_t i = 0; i < 16; ++i) {
            w[i] = uint32_t(data[block + 4 * i]) << 24 | uint32_t(data[block + 4 * i + 1]) << 16 |
                   uint32_t(data[block + 4 * i + 2]) << 8 | uint32_t(data[block + 4 * i + 3]);
        }
        for (std::size_t i = 16; i < 64; ++i) {
            const uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
            const uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        uint32_t a = state[0], b = state[1], c = state[2], d = state[3];
        uint32_t e = state[4], f = state[5], g = state[6], h = state[7];
        for (std::size_t i = 0; i < 64; ++i) {
            const uint32_t big1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
            const uint32_t choose = (e & f) ^ (~e & g);
            const uint32_t t1 = h + big1 + choose + kRounds[i] + w[i];
            const uint32_t big0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
            const uint32_t majority = (a & b) ^ (a & c) ^ (b & c);
            const uint32_t t2 = big0 + majority;
            h = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
        }
        state[0] += a; state[1] += b; state[2] += c; state[3] += d;
        state[4] += e; state[5] += f; state[6] += g; state[7] += h;
    }
    Bytes digest;
    for (const uint32_t word : state) {
        for (int shift = 24; shift >= 0; shift -= 8) digest.push_back(uint8_t(word >> shift));
    }
    return digest;
}

Bytes hmac_sha256(const Bytes& key, const Bytes& message) {
    Bytes block = key.size() > 64 ? sha256(key) : key;
    block.resize(64, 0);
    Bytes inner(64), outer(64);
    for (std::size_t i = 0; i < 64; ++i) {
        inner[i] = block[i] ^ 0x36;
        outer[i] = block[i] ^ 0x5c;
    }
    inner.insert(inner.end(), message.begin(), message.end());
    const Bytes inner_digest = sha256(inner);
    outer.insert(outer.end(), inner_digest.begin(), inner_digest.end());
    return sha256(outer);
}

Bytes text_bytes(std::string_view text) { return Bytes(text.begin(), text.end()); }

int nibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    fail("a fixture hex digit is 0-9 or a-f in lowercase");
}

Bytes compact_hex(const std::string& text) {
    require(text.size() % 2 == 0, "compact hex has an even number of digits");
    Bytes bytes;
    for (std::size_t i = 0; i < text.size(); i += 2) bytes.push_back(uint8_t(nibble(text[i]) << 4 | nibble(text[i + 1])));
    return bytes;
}

std::string hex(const Bytes& bytes) {
    static const char digits[] = "0123456789abcdef";
    std::string text;
    for (const uint8_t byte : bytes) {
        text.push_back(digits[byte >> 4]);
        text.push_back(digits[byte & 15]);
    }
    return text;
}

std::string hex_or_dash(const Bytes& bytes) { return bytes.empty() ? "-" : hex(bytes); }

std::vector<std::string> split(const std::string& text, char separator) {
    std::vector<std::string> pieces;
    std::string piece;
    for (const char c : text) {
        if (c == separator) {
            if (!piece.empty()) pieces.push_back(piece);
            piece.clear();
        } else {
            piece.push_back(c);
        }
    }
    if (!piece.empty()) pieces.push_back(piece);
    return pieces;
}

Bytes spaced_hex(const std::string& text) {
    Bytes bytes;
    for (const auto& token : split(text, ' ')) {
        require(token.size() == 2, "a fixture byte is two hex digits");
        bytes.push_back(uint8_t(nibble(token[0]) << 4 | nibble(token[1])));
    }
    return bytes;
}

// MARK: Layouts

struct Field;
using Fields = std::vector<Field>;

struct Field {
    enum class Kind { integer, fixed, bytes, list };
    Kind kind = Kind::integer;
    std::string name;
    std::size_t width = 0;  // integer: its bytes; fixed: its bytes; bytes and list: the length or count prefix
    std::set<uint64_t> allowed;
    std::optional<uint64_t> minimum;
    std::optional<uint64_t> maximum;
    std::size_t low = 0;
    std::size_t high = 0;
    Fields item;
};

void parse_range(const std::string& text, std::size_t& low, std::size_t& high) {
    const auto dash = text.find('-');
    require(dash != std::string::npos, "a range is MIN-MAX");
    low = std::stoul(text.substr(0, dash));
    high = std::stoul(text.substr(dash + 1));
    require(low <= high, "a range runs upward");
}

Field parse_field(const std::string& token) {
    const auto colon = token.find(':');
    require(colon != std::string::npos, "a field is name:kind");
    Field field;
    field.name = token.substr(0, colon);
    const std::string spec = token.substr(colon + 1);
    if (spec.starts_with("list")) {
        const auto open = spec.find('(');
        require(open != std::string::npos && spec.back() == ')', "a list names its entry in parentheses");
        const auto head = split(spec.substr(0, open), ':');
        require(head.size() == 2 && (head[0] == "list8" || head[0] == "list16"), "a list is list8 or list16");
        field.kind = Field::Kind::list;
        field.width = head[0] == "list8" ? 1 : 2;
        parse_range(head[1], field.low, field.high);
        for (const auto& part : split(spec.substr(open + 1, spec.size() - open - 2), '|')) {
            field.item.push_back(parse_field(part));
        }
        require(!field.item.empty(), "a list entry has fields");
        return field;
    }
    if (spec.starts_with("b8:") || spec.starts_with("b16:")) {
        const auto head = split(spec, ':');
        require(head.size() == 2, "a byte field is b8:MIN-MAX or b16:MIN-MAX");
        field.kind = Field::Kind::bytes;
        field.width = head[0] == "b8" ? 1 : 2;
        parse_range(head[1], field.low, field.high);
        return field;
    }
    if (spec.starts_with("fixed")) {
        field.kind = Field::Kind::fixed;
        field.width = std::stoul(spec.substr(5));
        return field;
    }
    std::string base = spec;
    if (const auto open = spec.find('{'); open != std::string::npos) {
        require(spec.back() == '}', "an allowed list closes");
        base = spec.substr(0, open);
        for (const auto& value : split(spec.substr(open + 1, spec.size() - open - 2), ',')) {
            field.allowed.insert(std::stoull(value));
        }
    } else if (const auto at_least = spec.find(">="); at_least != std::string::npos) {
        base = spec.substr(0, at_least);
        field.minimum = std::stoull(spec.substr(at_least + 2));
    } else if (const auto at_most = spec.find("<="); at_most != std::string::npos) {
        base = spec.substr(0, at_most);
        field.maximum = std::stoull(spec.substr(at_most + 2));
    }
    const std::map<std::string, std::size_t> widths = {{"u8", 1}, {"u16", 2}, {"u32", 4}, {"u64", 8}};
    require(widths.count(base) == 1, "an integer is u8, u16, u32 or u64");
    field.kind = Field::Kind::integer;
    field.width = widths.at(base);
    return field;
}

struct Value {
    uint64_t number = 0;
    Bytes bytes;
    std::vector<std::vector<Value>> entries;
};

struct Refusal {
    std::string reason;
};

struct Cursor {
    const Bytes& bytes;
    std::size_t offset = 0;

    bool at_end() const { return offset == bytes.size(); }

    const uint8_t* take(std::size_t count) {
        if (bytes.size() - offset < count) throw Refusal{"field"};
        const uint8_t* start = bytes.data() + offset;
        offset += count;
        return start;
    }

    uint64_t number(std::size_t width) {
        const uint8_t* start = take(width);
        uint64_t value = 0;
        for (std::size_t i = 0; i < width; ++i) value |= uint64_t(start[i]) << (8 * i);
        return value;
    }
};

std::vector<Value> walk(const Fields& fields, Cursor& cursor) {
    std::vector<Value> values;
    for (const Field& field : fields) {
        Value value;
        switch (field.kind) {
        case Field::Kind::integer:
            value.number = cursor.number(field.width);
            if (!field.allowed.empty() && field.allowed.count(value.number) == 0) throw Refusal{"field"};
            if (field.minimum && value.number < *field.minimum) throw Refusal{"field"};
            if (field.maximum && value.number > *field.maximum) throw Refusal{"field"};
            break;
        case Field::Kind::fixed: {
            const uint8_t* start = cursor.take(field.width);
            value.bytes.assign(start, start + field.width);
            break;
        }
        case Field::Kind::bytes: {
            const uint64_t count = cursor.number(field.width);
            if (count < field.low || count > field.high) throw Refusal{"field"};
            const uint8_t* start = cursor.take(std::size_t(count));
            value.bytes.assign(start, start + count);
            break;
        }
        case Field::Kind::list: {
            const uint64_t count = cursor.number(field.width);
            if (count < field.low || count > field.high) throw Refusal{"field"};
            for (uint64_t i = 0; i < count; ++i) value.entries.push_back(walk(field.item, cursor));
            break;
        }
        }
        values.push_back(std::move(value));
    }
    return values;
}

std::string join(const std::vector<std::string>& parts, const char* separator) {
    std::string text;
    for (std::size_t i = 0; i < parts.size(); ++i) {
        if (i != 0) text += separator;
        text += parts[i];
    }
    return text;
}

std::vector<std::string> show(const Fields& fields, const std::vector<Value>& values) {
    require(fields.size() == values.size(), "a value for every field");
    std::vector<std::string> parts;
    for (std::size_t i = 0; i < fields.size(); ++i) {
        const Field& field = fields[i];
        const Value& value = values[i];
        if (field.kind == Field::Kind::integer) {
            parts.push_back(field.name + "=" + std::to_string(value.number));
        } else if (field.kind == Field::Kind::list) {
            std::vector<std::string> entries;
            for (const auto& entry : value.entries) entries.push_back(join(show(field.item, entry), ","));
            parts.push_back(field.name + "=[" + join(entries, ";") + "]");
        } else {
            parts.push_back(field.name + "=" + hex_or_dash(value.bytes));
        }
    }
    return parts;
}

void put_number(Bytes& out, uint64_t value, std::size_t width) {
    for (std::size_t i = 0; i < width; ++i) out.push_back(uint8_t(value >> (8 * i)));
}

void put(const Fields& fields, const std::vector<Value>& values, Bytes& out) {
    require(fields.size() == values.size(), "a value for every field");
    for (std::size_t i = 0; i < fields.size(); ++i) {
        const Field& field = fields[i];
        const Value& value = values[i];
        switch (field.kind) {
        case Field::Kind::integer:
            put_number(out, value.number, field.width);
            break;
        case Field::Kind::fixed:
            out.insert(out.end(), value.bytes.begin(), value.bytes.end());
            break;
        case Field::Kind::bytes:
            put_number(out, value.bytes.size(), field.width);
            out.insert(out.end(), value.bytes.begin(), value.bytes.end());
            break;
        case Field::Kind::list:
            put_number(out, value.entries.size(), field.width);
            for (const auto& entry : value.entries) put(field.item, entry, out);
            break;
        }
    }
}

// MARK: The golden file

struct Layout {
    std::string type;
    Bytes selector;
    Fields fields;
};

struct Route {
    std::string type;
    std::string sender;
    std::set<unsigned> ports;
};

struct Frame {
    std::string name;
    std::string sender;
    unsigned port = 0;
    Bytes bytes;
    std::string expect;
};

struct Reject {
    std::string name;
    std::string sender;
    unsigned port = 0;
    std::string reason;
    Bytes bytes;
};

struct Proof {
    Bytes key;
    Bytes input;
    Bytes mac;
};

struct Decoded {
    std::string type;
    uint32_t request = 0;
    const Layout* layout = nullptr;
    std::vector<Value> values;
    Bytes payload;
};

struct Outcome {
    std::optional<Decoded> frame;
    std::string text;
    std::string reason;
};

// What a RESULT may say on the fingerprint port (1 FAILED, 3 THROTTLE, 7 TEMPORARY), by hand.
const std::set<uint64_t> kResultStatusesOn703 = {1, 3, 7};

struct Golden {
    std::vector<std::pair<std::string, uint8_t>> types;
    std::map<unsigned, uint64_t> port_roles;
    std::vector<Route> routes;
    std::vector<Layout> layouts;
    std::vector<Frame> frames;
    std::vector<Reject> rejects;
    std::map<std::string, Proof> proofs;
    std::map<std::string, Proof> assertions;
    Fields record_layout;                          // `recordlayout weaver_record v1`
    std::map<std::string, Bytes> records;          // `record NAME: BYTES`
    std::map<std::string, std::string> record_expects;
    std::map<std::string, Proof> record_macs;      // `recordmac NAME: key=... input=... mac=...`
    std::size_t ignored = 0;

    std::optional<std::string> type_name(uint8_t code) const {
        for (const auto& [name, value] : types) {
            if (value == code) return name;
        }
        return std::nullopt;
    }

    uint8_t type_code(const std::string& name) const {
        for (const auto& [type, value] : types) {
            if (type == name) return value;
        }
        fail("a frame type of that name: " + name);
    }

    const Frame& frame(const std::string& name) const {
        for (const Frame& frame : frames) {
            if (frame.name == name) return frame;
        }
        fail("a frame of that name: " + name);
    }

    // What the layouts say a frame is, or the first check it fails: magic,
    // version, reserved, type, size, sender, port, then the fields and the role.
    Outcome read(const Bytes& bytes, const std::string& sender, unsigned port) const {
        Outcome outcome;
        auto refuse = [&](const char* reason) {
            outcome.reason = reason;
            return outcome;
        };
        if (bytes.size() < 16) return refuse("size");
        if (bytes[0] != 'K' || bytes[1] != 'N' || bytes[2] != 'K' || bytes[3] != 'S') return refuse("magic");
        if (bytes[4] != 1) return refuse("version");
        if (bytes[6] != 0 || bytes[7] != 0) return refuse("reserved");
        const auto name = type_name(bytes[5]);
        if (!name) return refuse("type");
        uint32_t request = 0;
        uint32_t length = 0;
        for (int i = 0; i < 4; ++i) {
            request |= uint32_t(bytes[8 + i]) << (8 * i);
            length |= uint32_t(bytes[12 + i]) << (8 * i);
        }
        if (length > 16384 || bytes.size() != 16 + std::size_t(length)) return refuse("size");
        bool sender_has_route = false;
        bool port_allowed = false;
        for (const Route& route : routes) {
            if (route.type != *name || route.sender != sender) continue;
            sender_has_route = true;
            if (route.ports.count(port) != 0) port_allowed = true;
        }
        if (!sender_has_route) return refuse("sender");
        if (!port_allowed) return refuse("port");
        const Bytes payload(bytes.begin() + 16, bytes.end());
        const Layout* chosen = nullptr;
        for (const Layout& layout : layouts) {
            if (layout.type != *name || payload.size() < layout.selector.size()) continue;
            if (!std::equal(layout.selector.begin(), layout.selector.end(), payload.begin())) continue;
            if (chosen != nullptr) return refuse("field");
            chosen = &layout;
        }
        if (chosen == nullptr) return refuse("field");
        Decoded decoded;
        decoded.type = *name;
        decoded.request = request;
        decoded.layout = chosen;
        decoded.payload = payload;
        try {
            Cursor cursor{payload};
            decoded.values = walk(chosen->fields, cursor);
            if (!cursor.at_end()) return refuse("field");
        } catch (const Refusal&) {
            return refuse("field");
        }
        // A RESULT on 703 answers an AUTH or an ENROLL: FAILED, THROTTLE or TEMPORARY, nothing else.
        if (*name == "result" && port == 703 && kResultStatusesOn703.count(decoded.values.front().number) == 0) {
            return refuse("field");
        }
        if (!chosen->fields.empty() && chosen->fields.front().name == "role") {
            const auto role = port_roles.find(port);
            if (role == port_roles.end() || role->second != decoded.values.front().number) return refuse("role");
        }
        auto parts = show(chosen->fields, decoded.values);
        parts.insert(parts.begin(), *name + " request=" + std::to_string(request));
        outcome.text = join(parts, " ");
        outcome.frame = std::move(decoded);
        return outcome;
    }

    // The layouts' own encoder: a frame of this type with these values.
    Bytes encode(const Decoded& decoded) const {
        Bytes payload;
        put(decoded.layout->fields, decoded.values, payload);
        Bytes out = {'K', 'N', 'K', 'S', 1, type_code(decoded.type), 0, 0};
        put_number(out, decoded.request, 4);
        put_number(out, payload.size(), 4);
        out.insert(out.end(), payload.begin(), payload.end());
        return out;
    }
};

Golden load(std::istream& stream) {
    static const std::set<std::string> known = {"type", "portrole", "route", "layout", "frame", "expect",
                                                "reject", "proof", "assertion", "recordlayout", "record",
                                                "recordexpect", "recordmac"};
    Golden golden;
    std::map<std::string, std::string> expects;
    std::vector<Frame> pending;
    std::string line;
    while (std::getline(stream, line)) {
        if (line.empty() || line[0] == '#') continue;
        const auto colon = line.find(':');
        const auto head = split(line.substr(0, colon), ' ');
        if (head.empty() || known.count(head[0]) == 0) {
            ++golden.ignored;
            continue;
        }
        require(colon != std::string::npos, "an entry is `kind name ...: value`");
        const std::string rest = line.substr(colon + 1);
        const auto trimmed = rest.find_first_not_of(' ');
        const std::string value = trimmed == std::string::npos ? "" : rest.substr(trimmed);
        const std::string& kind = head[0];
        if (kind == "type") {
            require(head.size() == 2, "type NAME: CODE");
            golden.types.emplace_back(head[1], spaced_hex(value).at(0));
        } else if (kind == "portrole") {
            require(head.size() == 2, "portrole PORT: ROLE");
            golden.port_roles[unsigned(std::stoul(head[1]))] = std::stoull(value);
        } else if (kind == "route") {
            const auto parts = split(value, ' ');
            require(head.size() == 2 && parts.size() == 2, "route TYPE: SENDER PORTS");
            Route route{head[1], parts[0], {}};
            for (const auto& port : split(parts[1], ',')) route.ports.insert(unsigned(std::stoul(port)));
            golden.routes.push_back(std::move(route));
        } else if (kind == "layout") {
            require(head.size() == 3, "layout TYPE SELECTOR: FIELDS");
            Layout layout{head[1], head[2] == "-" ? Bytes{} : compact_hex(head[2]), {}};
            if (value != "-") {
                for (const auto& token : split(value, ' ')) layout.fields.push_back(parse_field(token));
            }
            golden.layouts.push_back(std::move(layout));
        } else if (kind == "recordlayout") {
            // The record is no frame: its own kind, name and version label, and the fields of a layout.
            require(head.size() == 3 && head[1] == "weaver_record" && head[2] == "v1" && golden.record_layout.empty(),
                    "one recordlayout weaver_record v1: FIELDS");
            for (const auto& token : split(value, ' ')) golden.record_layout.push_back(parse_field(token));
        } else if (kind == "frame") {
            require(head.size() == 4, "frame NAME SENDER PORT: BYTES");
            pending.push_back({head[1], head[2], unsigned(std::stoul(head[3])), spaced_hex(value), ""});
        } else if (kind == "expect") {
            require(head.size() == 2, "expect NAME: TEXT");
            expects[head[1]] = value;
        } else if (kind == "record") {
            require(head.size() == 2, "record NAME: BYTES");
            require(golden.records.emplace(head[1], spaced_hex(value)).second, "record names are unique");
        } else if (kind == "recordexpect") {
            require(head.size() == 2, "recordexpect NAME: TEXT");
            golden.record_expects[head[1]] = value;
        } else if (kind == "reject") {
            require(head.size() == 5, "reject NAME SENDER PORT REASON: BYTES");
            golden.rejects.push_back({head[1], head[2], unsigned(std::stoul(head[3])), head[4], spaced_hex(value)});
        } else {
            // proof NAME / assertion NAME: key=HEX (or token=HEX) input=HEX mac=HEX
            require(head.size() == 2, "proof NAME: key=... input=... mac=...");
            std::map<std::string, Bytes> pairs;
            for (const auto& part : split(value, ' ')) {
                const auto equals = part.find('=');
                require(equals != std::string::npos, "a pair is key=HEX");
                pairs[part.substr(0, equals)] = compact_hex(part.substr(equals + 1));
            }
            require(pairs.count("input") == 1 && pairs.count("mac") == 1, "a proof has an input and a mac");
            const char* key_name = pairs.count("token") == 1 ? "token" : "key";
            require(pairs.count(key_name) == 1, "a proof has a key");
            auto& table = kind == "proof" ? golden.proofs : kind == "assertion" ? golden.assertions : golden.record_macs;
            table[head[1]] = {pairs[key_name], pairs["input"], pairs["mac"]};
        }
    }
    for (Frame& frame : pending) {
        const auto expect = expects.find(frame.name);
        require(expect != expects.end(), "every frame has its expect line: " + frame.name);
        frame.expect = expect->second;
        golden.frames.push_back(std::move(frame));
    }
    return golden;
}

std::string read_text(const char* path) {
    std::ifstream file(path);
    require(file.is_open(), "the golden file opens");
    std::stringstream text;
    text << file.rdbuf();
    return text.str();
}

Golden load_text(const std::string& text) {
    std::istringstream stream(text);
    return load(stream);
}

// MARK: What this file pins by hand, independent of the golden file

// The frame types, in code order from 1.
const std::vector<std::string> kTypes = {
    "bootstrap", "bootstrap_ack", "nonce", "hello", "welcome", "deliver", "ack", "ready", "epoch", "locked",
    "bindings", "pending_op", "op_end", "open", "chip_make", "chip_sign", "chip_agree", "weaver_write",
    "weaver_read", "rekey_begin", "rekey_record", "rekey_replace", "rekey_skip", "rekey_lost", "rekey_done",
    "auth", "enroll", "cancel", "match", "enrolled", "invalidated", "remove", "status", "result",
};

struct Expected {
    const char* type;
    const char* sender;
    std::set<unsigned> ports;
};

// Who sends each frame, and on which ports.
const std::vector<Expected> kRoutes = {
    {"bootstrap", "host", {704}},          {"bootstrap_ack", "guest", {704}},
    {"nonce", "host", {700, 702, 703}},    {"hello", "guest", {700, 702, 703}},
    {"welcome", "host", {700, 702, 703}},  {"deliver", "host", {700}},
    {"ack", "guest", {700}},               {"ack", "host", {700, 702, 703}},
    {"ready", "guest", {700, 702, 703}},   {"epoch", "guest", {700}},
    {"locked", "host", {700}},             {"bindings", "host", {700}},
    {"pending_op", "guest", {700}},        {"op_end", "guest", {700}},
    {"open", "guest", {700}},              {"chip_make", "guest", {700}},
    {"chip_sign", "guest", {700}},         {"chip_agree", "guest", {700}},
    {"weaver_write", "guest", {702}},      {"weaver_read", "guest", {702}},
    {"rekey_begin", "host", {702}},        {"rekey_record", "guest", {702}},
    {"rekey_replace", "host", {702}},      {"rekey_skip", "host", {702}},
    {"rekey_lost", "host", {702}},         {"rekey_done", "host", {702}},
    {"auth", "guest", {703}},              {"enroll", "guest", {703}},
    {"cancel", "guest", {703}},            {"match", "host", {703}},
    {"enrolled", "host", {703}},           {"invalidated", "host", {703}},
    {"remove", "host", {703}},             {"remove", "guest", {703}},
    {"status", "guest", {700, 702, 703}},  {"result", "host", {700, 702, 703}},
};

const std::set<std::string> kReasons = {"magic", "version", "reserved", "type", "size", "sender", "port", "role", "field"};

const Decoded& decoded_of(const Outcome& outcome) {
    require(outcome.frame.has_value(), "the frame is accepted");
    return *outcome.frame;
}

const Value& get(const Decoded& decoded, const std::string& name) {
    for (std::size_t i = 0; i < decoded.layout->fields.size(); ++i) {
        if (decoded.layout->fields[i].name == name) return decoded.values[i];
    }
    fail("a field of that name: " + name);
}

Bytes with_payload(const Bytes& frame, const Bytes& payload) {
    Bytes out(frame.begin(), frame.begin() + 12);
    put_number(out, payload.size(), 4);
    out.insert(out.end(), payload.begin(), payload.end());
    return out;
}

// MARK: Tests

void test_primitives() {
    require(hex(sha256({})) == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855", "sha256 of nothing");
    require(hex(sha256(text_bytes("abc"))) == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad", "sha256 of abc");
    require(hex(sha256(text_bytes("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq"))) ==
                "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1",
            "sha256 of the two-block message");
    require(hex(hmac_sha256(Bytes(20, 0x0b), text_bytes("Hi There"))) ==
                "b0344c61d8db38535ca8afceaf0bf12b881dc200c9833da726e9376c2e32cff7",
            "RFC 4231 case 1");
    require(hex(hmac_sha256(text_bytes("Jefe"), text_bytes("what do ya want for nothing?"))) ==
                "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843",
            "RFC 4231 case 2");
    require(hex(hmac_sha256(Bytes(131, 0xaa), text_bytes("Test Using Larger Than Block-Size Key - Hash Key First"))) ==
                "60e431591ee0b67f0d8a26aacbf5b77f8e0bc6213728c5140546040f0ee37f54",
            "RFC 4231 case 6, a key longer than the block");
}

void test_tables(const Golden& golden) {
    require(golden.types.size() == kTypes.size(), "34 frame types");
    for (std::size_t i = 0; i < kTypes.size(); ++i) {
        require(golden.types[i].first == kTypes[i] && std::size_t(golden.types[i].second) == i + 1, "type " + kTypes[i] + " has code " + std::to_string(i + 1));
    }
    require(golden.port_roles == (std::map<unsigned, uint64_t>{{700, 1}, {702, 2}, {703, 3}}), "ports 700, 702 and 703 are roles 1, 2 and 3");

    std::set<std::pair<std::string, std::string>> routed;
    for (const Route& route : golden.routes) {
        require(route.sender == "guest" || route.sender == "host", "a route's sender is guest or host");
        require(routed.insert({route.type, route.sender}).second, "one route per type and sender: " + route.type);
        bool found = false;
        for (const Expected& expected : kRoutes) {
            if (route.type == expected.type && route.sender == expected.sender) {
                found = true;
                require(route.ports == expected.ports, "the ports of " + route.type + " from the " + route.sender);
            }
        }
        require(found, "a route nobody expects: " + route.type + " from the " + route.sender);
    }
    require(golden.routes.size() == kRoutes.size(), "every expected route is in the file");

    for (const std::string& type : kTypes) {
        std::vector<const Layout*> own;
        for (const Layout& layout : golden.layouts) {
            if (layout.type == type) own.push_back(&layout);
        }
        require(!own.empty(), "a layout for " + type);
        // No selector may be the start of another's: a payload picks one layout at most.
        for (std::size_t i = 0; i < own.size(); ++i) {
            for (std::size_t j = i + 1; j < own.size(); ++j) {
                const Bytes& a = own[i]->selector;
                const Bytes& b = own[j]->selector;
                const std::size_t common = std::min(a.size(), b.size());
                require(!std::equal(a.begin(), a.begin() + common, b.begin()), "the selectors of " + type + " are told apart");
            }
        }
        if (own.size() > 1) {
            for (const Layout* layout : own) require(!layout->selector.empty(), "a type with several layouts selects between them: " + type);
        }
    }
    for (const Layout& layout : golden.layouts) {
        require(std::count(kTypes.begin(), kTypes.end(), layout.type) == 1, "a layout of a known type: " + layout.type);
    }

    std::set<std::string> frame_names, reject_names, frame_types, reasons;
    for (const Frame& frame : golden.frames) {
        require(frame_names.insert(frame.name).second, "frame names are unique: " + frame.name);
        frame_types.insert(golden.type_name(frame.bytes.at(5)).value_or("?"));
    }
    for (const Reject& reject : golden.rejects) {
        require(reject_names.insert(reject.name).second, "reject names are unique: " + reject.name);
        require(kReasons.count(reject.reason) == 1, "a known reason: " + reject.reason);
        reasons.insert(reject.reason);
    }
    for (const std::string& type : kTypes) require(frame_types.count(type) == 1, "a valid frame of type " + type);
    require(reasons == kReasons, "a reject for every reason");
}

void test_frames(const Golden& golden) {
    for (const Frame& frame : golden.frames) {
        const Outcome outcome = golden.read(frame.bytes, frame.sender, frame.port);
        require(outcome.frame.has_value(), "the frame is accepted: " + frame.name + " (" + outcome.reason + ")");
        require(outcome.text == frame.expect, "the frame reads as its expect line: " + frame.name + "\n  read:   " + outcome.text + "\n  expect: " + frame.expect);
        require(golden.encode(decoded_of(outcome)) == frame.bytes, "the frame encodes back to its bytes: " + frame.name);
    }
}

void test_rejects(const Golden& golden) {
    for (const Reject& reject : golden.rejects) {
        const Outcome outcome = golden.read(reject.bytes, reject.sender, reject.port);
        require(!outcome.frame.has_value(), "the frame is refused: " + reject.name);
        require(outcome.reason == reject.reason, "the frame is refused for its reason: " + reject.name + ", read " + outcome.reason + ", expected " + reject.reason);
    }
}

// Every frame on every port from either sender is read as the routes allow it
// and refused for the right reason otherwise.
void test_routes_swept(const Golden& golden) {
    for (const Frame& frame : golden.frames) {
        const std::string type = *golden.type_name(frame.bytes[5]);
        for (const std::string sender : {"guest", "host"}) {
            for (const unsigned port : {700u, 702u, 703u, 704u}) {
                const Outcome outcome = golden.read(frame.bytes, sender, port);
                bool sender_routed = false;
                bool port_routed = false;
                for (const Expected& expected : kRoutes) {
                    if (type != expected.type || sender != expected.sender) continue;
                    sender_routed = true;
                    port_routed = port_routed || expected.ports.count(port) != 0;
                }
                const auto decoded = golden.read(frame.bytes, frame.sender, frame.port);
                const auto& fields = decoded_of(decoded).layout->fields;
                const bool has_role = !fields.empty() && fields.front().name == "role";
                const uint64_t role = has_role ? decoded_of(decoded).values.front().number : 0;
                const std::map<unsigned, uint64_t> roles = {{700, 1}, {702, 2}, {703, 3}};
                const std::string where = frame.name + " from the " + sender + " on " + std::to_string(port);
                if (!sender_routed) {
                    require(outcome.reason == "sender", "refused for its sender: " + where);
                } else if (!port_routed) {
                    require(outcome.reason == "port", "refused for its port: " + where);
                } else if (type == "result" && port == 703 && kResultStatusesOn703.count(get(decoded_of(decoded), "status").number) == 0) {
                    require(outcome.reason == "field", "refused for a status that does not travel on 703: " + where);
                } else if (has_role && roles.at(port) != role) {
                    require(outcome.reason == "role", "refused for its role: " + where);
                } else {
                    require(outcome.frame.has_value(), "accepted: " + where);
                    require(outcome.text == frame.expect, "read as it is: " + where);
                }
            }
        }
    }
}

// A frame is its header and exactly its payload: cut or lengthened at any
// point it is refused, whatever the payload is; the header's other fields each
// have their own refusal.
void test_frames_mutated(const Golden& golden) {
    for (const Frame& frame : golden.frames) {
        const Bytes payload(frame.bytes.begin() + 16, frame.bytes.end());
        for (std::size_t cut = 0; cut < payload.size(); ++cut) {
            const Bytes shorter(payload.begin(), payload.begin() + cut);
            const Outcome outcome = golden.read(with_payload(frame.bytes, shorter), frame.sender, frame.port);
            require(outcome.reason == "field", "a payload cut to " + std::to_string(cut) + " bytes is refused: " + frame.name);
            // The length says more than the frame has.
            require(golden.read(Bytes(frame.bytes.begin(), frame.bytes.end() - std::ptrdiff_t(payload.size() - cut)), frame.sender, frame.port).reason == "size",
                    "a frame shorter than its length says is refused: " + frame.name);
        }
        Bytes longer = payload;
        longer.push_back(0);
        require(golden.read(with_payload(frame.bytes, longer), frame.sender, frame.port).reason == "field", "a payload with a byte to spare is refused: " + frame.name);
        Bytes padded = frame.bytes;
        padded.push_back(0);
        require(golden.read(padded, frame.sender, frame.port).reason == "size", "a frame with a byte past its length is refused: " + frame.name);

        const struct { std::size_t offset; uint8_t value; const char* reason; } edits[] = {
            {0, 'X', "magic"}, {3, 'T', "magic"}, {4, 0, "version"}, {4, 2, "version"}, {6, 1, "reserved"}, {7, 0x80, "reserved"},
            {5, 0, "type"}, {5, 0x23, "type"}, {5, 0xff, "type"},
        };
        for (const auto& edit : edits) {
            Bytes edited = frame.bytes;
            edited[edit.offset] = edit.value;
            require(golden.read(edited, frame.sender, frame.port).reason == edit.reason,
                    std::string("a header edit is refused as ") + edit.reason + ": " + frame.name);
        }
        for (const uint32_t request : {0u, 1u, 0x7fffffffu, 0xffffffffu}) {
            Bytes edited = frame.bytes;
            for (int i = 0; i < 4; ++i) edited[8 + i] = uint8_t(request >> (8 * i));
            const Outcome outcome = golden.read(edited, frame.sender, frame.port);
            require(outcome.frame.has_value() && outcome.frame->request == request, "any request id is carried: " + frame.name);
            require(golden.encode(*outcome.frame) == edited, "any request id encodes back: " + frame.name);
        }
        // The largest payload a header may announce is 16384 bytes: at the limit the layout refuses
        // the payload, over it the header does.
        for (const std::size_t length : {std::size_t(16384), std::size_t(16385)}) {
            Bytes big(frame.bytes.begin(), frame.bytes.begin() + 12);
            put_number(big, length, 4);
            big.resize(16 + length, 0);
            require(golden.read(big, frame.sender, frame.port).reason == (length == 16384 ? "field" : "size"),
                    "a payload of " + std::to_string(length) + " bytes is refused as the limit says: " + frame.name);
        }
    }
}

void test_hello_proofs(const Golden& golden) {
    struct Role { const char* name; uint8_t role; uint16_t port; };
    const Role roles[] = {{"keymint", 1, 700}, {"weaver", 2, 702}, {"fingerprint", 3, 703}};
    const Bytes label = text_bytes("kernarium ks hello v1");
    require(golden.proofs.size() == 3, "a proof for each role");
    const Decoded nonce = decoded_of(golden.read(golden.frame("nonce").bytes, "host", 700));
    for (const Role& role : roles) {
        const std::string name = std::string("hello-") + role.name;
        const Proof& proof = golden.proofs.at(name);
        const Decoded hello = decoded_of(golden.read(golden.frame(name).bytes, "guest", role.port));
        Bytes expected = label;
        expected.push_back(role.role);
        expected.push_back(uint8_t(role.port & 0xff));
        expected.push_back(uint8_t(role.port >> 8));
        const Bytes& boot = get(hello, "boot").bytes;
        const Bytes& nonce_bytes = get(nonce, "nonce").bytes;
        expected.insert(expected.end(), boot.begin(), boot.end());
        expected.insert(expected.end(), nonce_bytes.begin(), nonce_bytes.end());
        require(proof.input == expected, "the proof input is the label, the role, the port, the boot id and the nonce: " + name);
        require(get(hello, "role").number == role.role, "the hello names its role: " + name);
        require(hmac_sha256(proof.key, proof.input) == proof.mac, "the proof is the HMAC of its input: " + name);
        require(get(hello, "proof").bytes == proof.mac, "the hello carries the proof: " + name);
        // The proof is of this input, under this key, and nothing else.
        for (std::size_t i = 0; i < proof.input.size(); ++i) {
            Bytes tampered = proof.input;
            tampered[i] ^= 1;
            require(hmac_sha256(proof.key, tampered) != proof.mac, "a changed input byte changes the proof: " + name);
        }
        Bytes other_key = proof.key;
        other_key[0] ^= 1;
        require(hmac_sha256(other_key, proof.input) != proof.mac, "another key gives another proof: " + name);
    }
    require(golden.proofs.at("hello-keymint").mac != golden.proofs.at("hello-weaver").mac, "the roles' proofs differ");
}

void test_match_assertions(const Golden& golden) {
    require(golden.assertions.size() == 2, "an assertion for the match with an operation and the one without");
    for (const auto& [name, proof] : golden.assertions) {
        const Frame& frame = golden.frame(name);
        const Decoded match = decoded_of(golden.read(frame.bytes, "host", 703));
        require(match.type == "match", "the assertion's frame is a match: " + name);
        require(match.payload.size() > 32, "a match carries its assertion last");
        const Bytes before(match.payload.begin(), match.payload.end() - 32);
        require(proof.input == before, "the assertion input is the payload before the last 32 bytes: " + name);
        require(hmac_sha256(proof.key, proof.input) == proof.mac, "the assertion is the HMAC of its input: " + name);
        require(get(match, "assertion").bytes == proof.mac, "the match carries the assertion: " + name);
        const Bytes tail(match.payload.end() - 32, match.payload.end());
        require(tail == proof.mac, "the assertion is the last field of the payload: " + name);
        for (std::size_t i = 0; i < proof.input.size(); ++i) {
            Bytes tampered = proof.input;
            tampered[i] ^= 1;
            require(hmac_sha256(proof.key, tampered) != proof.mac, "a changed byte of the match changes the assertion: " + name + " at " + std::to_string(i));
        }
    }
    // The operation-free match has challenge 0 and an empty key ref.
    const Decoded bare = decoded_of(golden.read(golden.frame("match-no-operation").bytes, "host", 703));
    require(get(bare, "challenge").number == 0 && get(bare, "ref").bytes.empty(), "a match with no operation has challenge 0 and no key ref");
}

// RESULT on 703 answers an AUTH or an ENROLL: FAILED, THROTTLE and TEMPORARY only. On 700 and 702 all eight
// statuses read; a ninth is refused everywhere.
void test_result_on_fingerprint_port(const Golden& golden) {
    const Frame& failed = golden.frame("result-failed");
    for (unsigned status = 0; status < 9; ++status) {
        Bytes bytes = failed.bytes;
        bytes[16] = uint8_t(status);  // the status is the payload's first byte
        const bool travels = status == 1 || status == 3 || status == 7;
        const Outcome fingerprint = golden.read(bytes, "host", 703);
        require(fingerprint.frame.has_value() == travels, "RESULT status " + std::to_string(status) + " on 703");
        if (!travels) require(fingerprint.reason == "field", "a RESULT status that does not travel on 703 is refused as a field");
        for (const unsigned port : {700u, 702u}) {
            require(golden.read(bytes, "host", port).frame.has_value() == (status < 8),
                    "RESULT status " + std::to_string(status) + " on " + std::to_string(port));
        }
    }
    require(golden.read(failed.bytes, "guest", 703).reason == "sender", "RESULT is the host's");
    require(golden.read(failed.bytes, "host", 704).reason == "port", "RESULT does not travel on 704");

    const struct { const char* name; uint64_t status; uint64_t timeout; const char* question; } answers[] = {
        {"result-failed", 1, 0, "auth"}, {"result-throttle", 3, 60000, "auth"}, {"result-temporary", 7, 0, "enroll"},
    };
    for (const auto& answer : answers) {
        const Decoded result = decoded_of(golden.read(golden.frame(answer.name).bytes, "host", 703));
        require(get(result, "status").number == answer.status, std::string("the status of ") + answer.name);
        require(get(result, "timeout").number == answer.timeout, std::string("the timeout of ") + answer.name);
        require(get(result, "body").bytes.empty(), std::string("no body in ") + answer.name);
        const Decoded question = decoded_of(golden.read(golden.frame(answer.question).bytes, "guest", 703));
        require(result.request == question.request, std::string(answer.name) + " echoes the request id of the " + answer.question);
    }
}

// The answers on 700 to OPEN and CHIP_*, and the EPOCH that comes before a READY.
void test_keymint_answers(const Golden& golden) {
    const auto request_of = [&](const std::string& name, const std::string& sender, unsigned port) {
        return decoded_of(golden.read(golden.frame(name).bytes, sender, port)).request;
    };
    const struct { const char* name; uint64_t status; const char* question; std::size_t body; } results[] = {
        {"result-ok", 0, "open", 32},
        {"result-chip-make", 0, "chip-make", 65},
        {"result-chip-sign", 0, "chip-sign", 70},
        {"result-chip-agree", 0, "chip-agree", 32},
        {"result-cap", 4, "chip-make", 0},
        {"result-not-authenticated", 5, "open", 0},
        {"result-invalidated", 6, "chip-sign", 0},
        {"result-keymint-temporary", 7, "chip-make", 0},
    };
    for (const auto& answer : results) {
        const Decoded result = decoded_of(golden.read(golden.frame(answer.name).bytes, "host", 700));
        require(get(result, "status").number == answer.status, std::string("the status of ") + answer.name);
        require(get(result, "body").bytes.size() == answer.body, std::string("the body of ") + answer.name);
        require(result.request == request_of(answer.question, "guest", 700), std::string(answer.name) + " echoes the request id of the " + answer.question);
    }
    const Bytes key = get(decoded_of(golden.read(golden.frame("result-chip-make").bytes, "host", 700)), "body").bytes;
    require(key.front() == 0x04, "a CHIP_MAKE answer carries an uncompressed point");
    const Bytes der = get(decoded_of(golden.read(golden.frame("result-chip-sign").bytes, "host", 700)), "body").bytes;
    require(der.size() > 2 && der[0] == 0x30 && der[1] == der.size() - 2 && der[2] == 0x02, "a CHIP_SIGN answer is a DER sequence of integers");

    // EPOCH {count}, then READY with the same count; the host's ACK echoes the READY.
    const auto count_of = [&](const std::string& name) { return get(decoded_of(golden.read(golden.frame(name).bytes, "guest", 700)), "count").number; };
    const auto epoch_of = [&](const std::string& name) { return get(decoded_of(golden.read(golden.frame(name).bytes, "guest", 700)), "epoch").number; };
    require(count_of("epoch-first") == 1 && epoch_of("ready-keymint") == 1, "the first EPOCH counts 1 and its READY says 1");
    require(count_of("epoch") == 2 && epoch_of("ready-keymint-epoch-2") == 2, "the second EPOCH counts 2 and its READY says 2");
    require(request_of("epoch-first", "guest", 700) < request_of("ready-keymint", "guest", 700), "the EPOCH comes before its READY");
    require(request_of("epoch", "guest", 700) < request_of("ready-keymint-epoch-2", "guest", 700), "the second EPOCH comes before its READY");
    require(request_of("ack-ready-epoch-2", "host", 700) == request_of("ready-keymint-epoch-2", "guest", 700), "the ACK echoes the READY");

    // K_root, the store tag and the generation come from DELIVER, which WELCOME names the store of.
    const Decoded deliver = decoded_of(golden.read(golden.frame("deliver").bytes, "host", 700));
    const Decoded welcome = decoded_of(golden.read(golden.frame("welcome-keymint").bytes, "host", 700));
    require(get(deliver, "tag").bytes == get(welcome, "tag").bytes && get(deliver, "generation").number == get(welcome, "generation").number,
            "DELIVER names the store that WELCOME names");
}

// The Weaver record: its layout line, the golden record read with it, its MAC, and the frames that carry it.
void test_weaver_record(const Golden& golden) {
    // The layout, by hand: the clear header, then the rest, then the MAC.
    const std::vector<std::string> names = {"magic", "version", "tag", "generation", "pin", "slot", "rounds",
                                            "nonce", "iv", "value", "escrow", "mac"};
    require(golden.record_layout.size() == names.size(), "the record layout has twelve fields");
    for (std::size_t i = 0; i < names.size(); ++i) require(golden.record_layout[i].name == names[i], "record field " + names[i]);
    const std::size_t widths[] = {8, 1, 8, 4, 16, 4, 2, 16, 12};
    for (std::size_t i = 0; i < 9; ++i) {
        const Field& field = golden.record_layout[i];
        require(field.width == widths[i] && (field.kind == Field::Kind::fixed || field.kind == Field::Kind::integer),
                "the width of record field " + names[i]);
    }
    require(golden.record_layout[9].kind == Field::Kind::bytes && golden.record_layout[9].width == 2 &&
                golden.record_layout[9].low == 17 && golden.record_layout[9].high == 271, "the value is 17-271 bytes behind a 2-byte length");
    require(golden.record_layout[10].kind == Field::Kind::bytes && golden.record_layout[10].width == 2 &&
                golden.record_layout[10].low == 1 && golden.record_layout[10].high == 4096, "the escrow is 1-4096 bytes behind a 2-byte length");
    require(golden.record_layout[11].kind == Field::Kind::fixed && golden.record_layout[11].width == 32, "the MAC is 32 bytes");
    require(golden.record_layout[1].allowed == std::set<uint64_t>{1}, "the version is 1");
    require(golden.record_layout[6].minimum == std::optional<uint64_t>(1), "the rounds are at least 1");

    require(golden.records.size() == 1 && golden.record_expects.size() == 1 && golden.record_macs.size() == 1, "one golden record");
    const Bytes& record = golden.records.at("weaver-record");
    // The whole record is at most 4096 bytes, the limit of the frame fields that carry it.
    constexpr std::size_t record_limit = 4096;
    const auto reads = [&](const Bytes& bytes, std::vector<Value>* values) {
        if (bytes.size() > record_limit) return false;
        try {
            Cursor cursor{bytes};
            auto read = walk(golden.record_layout, cursor);
            if (!cursor.at_end()) return false;
            if (values != nullptr) *values = std::move(read);
            return true;
        } catch (const Refusal&) {
            return false;
        }
    };
    std::vector<Value> values;
    require(reads(record, &values), "the golden record reads with its layout");
    require("weaver_record " + join(show(golden.record_layout, values), " ") == golden.record_expects.at("weaver-record"), "the record reads as its recordexpect line");
    Bytes again;
    put(golden.record_layout, values, again);
    require(again == record, "the record encodes back to its bytes");
    require(record.size() == 316, "the golden record is 316 bytes");
    require(Bytes(record.begin(), record.begin() + 8) == text_bytes("KNKS-WVR"), "the magic is KNKS-WVR");
    require(values[1].number == 1, "version 1");
    require(values[9].bytes.size() == 48 && values[10].bytes.size() == 161, "a 48-byte value and a 161-byte escrow");

    // The fields the guest reads are the ones WELCOME names for the store, and the slot of the write.
    const Decoded welcome = decoded_of(golden.read(golden.frame("welcome-weaver").bytes, "host", 702));
    require(values[2].bytes == get(welcome, "tag").bytes && values[3].number == get(welcome, "generation").number &&
                values[4].bytes == get(welcome, "pin").bytes, "the header names WELCOME's store tag, generation and pin key id: not foreign");
    const Decoded write = decoded_of(golden.read(golden.frame("weaver-write").bytes, "guest", 702));
    require(values[5].number == get(write, "slot").number, "the record is for the slot of the write");

    // The MAC covers every byte before it.
    const Proof& mac = golden.record_macs.at("weaver-record");
    require(mac.input == Bytes(record.begin(), record.end() - 32), "the MAC input is every byte before the MAC");
    require(hmac_sha256(mac.key, mac.input) == mac.mac, "the MAC is the HMAC of its input");
    require(Bytes(record.end() - 32, record.end()) == mac.mac && values[11].bytes == mac.mac, "the MAC is the record's last field");
    for (std::size_t i = 0; i < mac.input.size(); ++i) {
        Bytes tampered = mac.input;
        tampered[i] ^= 1;
        require(hmac_sha256(mac.key, tampered) != mac.mac, "a changed byte of the record changes its MAC: " + std::to_string(i));
    }

    // The frames that carry it.
    const Decoded written = decoded_of(golden.read(golden.frame("result-weaver-write").bytes, "host", 702));
    require(get(written, "body").bytes == record && get(written, "status").number == 0, "the answer to WEAVER_WRITE carries the record");
    require(written.request == write.request, "and echoes the request id of the write");
    const Decoded read = decoded_of(golden.read(golden.frame("weaver-read-record").bytes, "guest", 702));
    require(get(read, "record").bytes == record && get(read, "slot").number == values[5].number, "WEAVER_READ carries the record and its slot");

    // The layout bounds.
    for (std::size_t cut = 0; cut < record.size(); ++cut) {
        require(!reads(Bytes(record.begin(), record.begin() + std::ptrdiff_t(cut)), nullptr), "a record cut to " + std::to_string(cut) + " bytes is refused");
    }
    Bytes longer = record;
    longer.push_back(0);
    require(!reads(longer, nullptr), "a record with a byte to spare is refused");
    const auto rebuilt = [&](const std::function<void(std::vector<Value>&)>& change) {
        std::vector<Value> edited = values;
        change(edited);
        Bytes out;
        put(golden.record_layout, edited, out);
        return reads(out, nullptr);
    };
    require(rebuilt([](auto&) {}), "the rebuilt record reads");
    require(!rebuilt([](auto& v) { v[1].number = 0; }), "version 0 is refused");
    require(!rebuilt([](auto& v) { v[1].number = 2; }), "version 2 is refused");
    require(!rebuilt([](auto& v) { v[6].number = 0; }), "0 rounds are refused");
    require(rebuilt([](auto& v) { v[6].number = 1; }), "1 round is read");
    require(rebuilt([](auto& v) { v[6].number = 65535; }), "65535 rounds are read");
    require(!rebuilt([](auto& v) { v[9].bytes.resize(16); }), "a 16-byte value is refused: it cannot hold the tag");
    require(rebuilt([](auto& v) { v[9].bytes.resize(17); }), "a 17-byte value is read");
    require(rebuilt([](auto& v) { v[9].bytes.resize(271); }), "a 271-byte value is read");
    require(!rebuilt([](auto& v) { v[9].bytes.resize(272); }), "a 272-byte value is refused");
    require(!rebuilt([](auto& v) { v[10].bytes.clear(); }), "an empty escrow is refused");
    require(rebuilt([](auto& v) { v[10].bytes.resize(1); }), "a 1-byte escrow is read");
    require(!rebuilt([](auto& v) { v[10].bytes.resize(4097); }), "a 4097-byte escrow is refused");
    // The escrow's own limit is not the record's: the whole record is at most 4096 bytes.
    const std::size_t without_escrow = record.size() - values[10].bytes.size();
    require(rebuilt([&](auto& v) { v[10].bytes.resize(record_limit - without_escrow); }), "a record of 4096 bytes is read");
    require(!rebuilt([&](auto& v) { v[10].bytes.resize(record_limit - without_escrow + 1); }), "a record of 4097 bytes is refused");
    require(!rebuilt([](auto& v) { v[4].bytes.resize(15); }), "a 15-byte pin key id is refused");
}

// The fixture at commit d87ec0ef is what the guest image is staged against: every line of it is still there,
// unchanged and in its order. The lines added since are named here.
void test_first_lines_unchanged(const char* path, const Golden& golden) {
    const std::set<std::string> added_frames = {
        "epoch-first", "ready-keymint-epoch-2", "ack-ready-epoch-2", "result-failed", "result-throttle",
        "result-temporary", "result-chip-make", "result-chip-sign", "result-chip-agree", "result-not-authenticated",
        "result-invalidated", "result-keymint-temporary", "result-weaver-write", "weaver-read-record"};
    for (const std::string& name : added_frames) (void)golden.frame(name);
    require(golden.frames.size() == 50 + added_frames.size(), "the 50 frames of d87ec0ef and the added ones");
    require(golden.rejects.size() == 44, "the 44 rejects of d87ec0ef");

    std::istringstream stream(read_text(path));
    std::string line, kept;
    std::size_t count = 0;
    while (std::getline(stream, line)) {
        if (line.empty() || line[0] == '#') continue;
        const auto head = split(line.substr(0, line.find(':')), ' ');
        if (head.empty()) continue;
        if (head[0] == "recordlayout" || head[0] == "record" || head[0] == "recordexpect" || head[0] == "recordmac") continue;
        if ((head[0] == "frame" || head[0] == "expect") && head.size() > 1 && added_frames.count(head[1]) != 0) continue;
        kept += line + "\n";
        ++count;
    }
    require(count == 260, "260 lines of d87ec0ef remain: " + std::to_string(count));
    require(hex(sha256(text_bytes(kept))) == "5f48bf27924115abf6114f360483b3e0d8d4cd76f93e1c19ad28fc231b97d887",
            "the lines of d87ec0ef are unchanged and in their order");
}

// A file that grows is read by an older reader: entries it does not know, and
// lines that are not entries, change nothing.
void test_unknown_entries(const char* path, const Golden& golden) {
    const std::string text = read_text(path);
    const std::string extended = text +
        "\nfuture-entry something 1: a b c\n"
        "future-entry with-no-colon\n"
        "kdf vector-1: input=00ff output=ee\n"
        "seal-header vector-2 x: 4b 4e 4b 53\n";
    const Golden grown = load_text(extended);
    require(grown.ignored == golden.ignored + 4, "the four unknown entries are ignored");
    require(grown.types == golden.types && grown.routes.size() == golden.routes.size(), "the tables are the same");
    require(grown.layouts.size() == golden.layouts.size(), "the layouts are the same");
    require(grown.frames.size() == golden.frames.size() && grown.rejects.size() == golden.rejects.size(), "the frames and rejects are the same");
    require(grown.proofs.size() == golden.proofs.size() && grown.assertions.size() == golden.assertions.size(), "the proofs are the same");
    test_frames(grown);
    test_rejects(grown);
}

}  // namespace

int main(int argc, char** argv) {
    require(argc == 2, "usage: keystore_protocol_tests <keystore-golden.txt>");
    test_primitives();
    const Golden golden = load_text(read_text(argv[1]));
    require(golden.ignored == 0, "the current file has no entry that this reader does not know");
    test_tables(golden);
    test_frames(golden);
    test_rejects(golden);
    test_routes_swept(golden);
    test_frames_mutated(golden);
    test_hello_proofs(golden);
    test_match_assertions(golden);
    test_result_on_fingerprint_port(golden);
    test_keymint_answers(golden);
    test_weaver_record(golden);
    test_first_lines_unchanged(argv[1], golden);
    test_unknown_entries(argv[1], golden);
    std::printf("keystore protocol: %zu frames, %zu rejects, %zu proofs, %zu assertions, %zu record\n", golden.frames.size(),
                golden.rejects.size(), golden.proofs.size(), golden.assertions.size(), golden.records.size());
    return 0;
}
