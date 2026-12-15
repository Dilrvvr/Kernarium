// SPDX-License-Identifier: GPL-2.0-or-later
//
// The clipboard wire (vsock 5562, frame version 1) as the guest's builder reads
// it: the golden file that Andarium's ClipboardProtocol.swift is checked against
// (argv[1], tests/unit/andarium/fixtures/clipboard-golden-frames.txt), read here
// by a reader of its own layouts that shares nothing with the Swift codec.
// Every `frame` reads as its `expect` line and is built back to its bytes from
// that line, every `reject` is refused for its stated reason, and the limits
// the file describes in words are built here. The reader ignores lines it does
// not know, so the file may grow.
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include "require.hpp"

using uml::testing::fail;
using uml::testing::require;
using Bytes = std::vector<uint8_t>;

namespace {

struct KindInfo {
    unsigned code = 0;
    bool to_guest = false;
    uint16_t flags = 0;
    bool body = false;
};

struct Frame {
    std::string kind;
    uint64_t epoch = 0, session = 0, id = 0, ref = 0;
    uint16_t flags = 0;
    unsigned elig = 0, clip = 0, reason = 0;
    Bytes plain;
    std::optional<Bytes> html;
};

struct Fixture {
    std::map<std::string, uint64_t> constants;
    std::map<std::string, KindInfo> kinds;
    std::vector<std::pair<std::string, Bytes>> frames;
    std::map<std::string, std::string> expects;
    struct Reject {
        std::string name, by, reason;
        Bytes bytes;
    };
    std::vector<Reject> rejects;
};

const std::map<std::string, uint16_t> kFlagBits = {
    {"sensitive", 1u << 0}, {"has-html", 1u << 1}, {"applied", 1u << 2}, {"reconcile", 1u << 3},
    {"based", 1u << 4},     {"deferred", 1u << 5}, {"release", 1u << 6},
};

std::vector<std::string> words(const std::string& line) {
    std::vector<std::string> out;
    std::istringstream stream(line);
    std::string word;
    while (stream >> word) out.push_back(word);
    return out;
}

Bytes parse_hex_words(const std::vector<std::string>& tokens, std::size_t from) {
    Bytes bytes;
    for (std::size_t i = from; i < tokens.size(); ++i) {
        require(tokens[i].size() == 2, "a fixture byte is two hex digits");
        bytes.push_back(uint8_t(std::stoul(tokens[i], nullptr, 16)));
    }
    return bytes;
}

Bytes parse_hex_run(const std::string& text) {
    require(text.size() % 2 == 0, "a text is whole bytes");
    Bytes bytes;
    for (std::size_t i = 0; i < text.size(); i += 2) bytes.push_back(uint8_t(std::stoul(text.substr(i, 2), nullptr, 16)));
    return bytes;
}

Fixture read_fixture(const char* path) {
    std::ifstream file(path);
    require(file.is_open(), "the golden-frame fixture opens");
    Fixture fixture;
    std::string line;
    while (std::getline(file, line)) {
        if (line.empty() || line[0] == '#') continue;
        const auto tokens = words(line);
        if (tokens.empty()) continue;
        const std::string& head = tokens[0];
        if (head == "const") {
            require(tokens.size() == 3, "a const line");
            fixture.constants[tokens[1]] = std::stoull(tokens[2]);
        } else if (head == "kind") {
            require(tokens.size() == 6, "a kind line");
            KindInfo info;
            info.code = unsigned(std::stoul(tokens[2]));
            info.to_guest = tokens[3] == "host-to-guest";
            require(info.to_guest || tokens[3] == "guest-to-host", "a direction");
            const std::string list = tokens[4].substr(std::string("flags=").size());
            if (list != "-") {
                std::istringstream names(list);
                std::string name;
                while (std::getline(names, name, ',')) {
                    require(kFlagBits.count(name) == 1, "a known flag");
                    info.flags |= kFlagBits.at(name);
                }
            }
            info.body = tokens[5] == "body=yes";
            require(fixture.kinds.emplace(tokens[1], info).second, "kind names are unique");
        } else if (head == "frame") {
            std::string name = tokens[1];
            require(name.back() == ':', "frame NAME:");
            name.pop_back();
            fixture.frames.emplace_back(name, parse_hex_words(tokens, 2));
        } else if (head == "expect") {
            std::string name = tokens[1];
            require(name.back() == ':', "expect NAME:");
            name.pop_back();
            fixture.expects[name] = line.substr(line.find(':') + 1);
        } else if (head == "reject") {
            require(tokens.size() >= 5 && tokens[2].rfind("by=", 0) == 0 && tokens[3].rfind("reason=", 0) == 0,
                    "a reject line");
            Fixture::Reject reject;
            reject.name = tokens[1];
            reject.by = tokens[2].substr(3);
            reject.reason = tokens[3].substr(7);
            require(reject.reason.back() == ':', "reject ... reason=R:");
            reject.reason.pop_back();
            reject.bytes = parse_hex_words(tokens, 4);
            fixture.rejects.push_back(std::move(reject));
        }
    }
    return fixture;
}

uint64_t le(const Bytes& bytes, std::size_t offset, std::size_t width) {
    uint64_t value = 0;
    for (std::size_t i = 0; i < width; ++i) value |= uint64_t(bytes[offset + i]) << (8 * i);
    return value;
}

void put(Bytes& bytes, uint64_t value, std::size_t width) {
    for (std::size_t i = 0; i < width; ++i) bytes.push_back(uint8_t(value >> (8 * i)));
}

// UTF-8 as the wire requires it: no overlong form, no surrogate, nothing above U+10FFFF. Returns the number of
// UTF-16 code units, or -1 when the bytes are not valid.
long utf16_units(const Bytes& bytes) {
    long units = 0;
    std::size_t i = 0;
    while (i < bytes.size()) {
        const uint8_t lead = bytes[i];
        std::size_t length;
        uint32_t code;
        if (lead < 0x80) { length = 1; code = lead; }
        else if (lead >= 0xc2 && lead <= 0xdf) { length = 2; code = lead & 0x1f; }
        else if (lead >= 0xe0 && lead <= 0xef) { length = 3; code = lead & 0x0f; }
        else if (lead >= 0xf0 && lead <= 0xf4) { length = 4; code = lead & 0x07; }
        else return -1;
        if (i + length > bytes.size()) return -1;
        for (std::size_t k = 1; k < length; ++k) {
            if ((bytes[i + k] & 0xc0) != 0x80) return -1;
            code = (code << 6) | (bytes[i + k] & 0x3f);
        }
        if (length == 3 && (code < 0x800 || (code >= 0xd800 && code <= 0xdfff))) return -1;
        if (length == 4 && (code < 0x10000 || code > 0x10ffff)) return -1;
        units += code >= 0x10000 ? 2 : 1;
        i += length;
    }
    return units;
}

struct Result {
    std::string refused;  // the reason, or empty when the frame was read
    Frame frame;
    long units = 0;
};

// What the end `to_guest ? guest : host` does with bytes it reads, written from the layouts in the fixture's
// head and its kind lines.
Result read_frame(const Fixture& fixture, const Bytes& bytes, bool to_guest) {
    Result result;
    const uint64_t min_length = fixture.constants.at("min-length");
    const uint64_t max_length = fixture.constants.at("max-length");
    if (bytes.size() < 4) { result.refused = "length"; return result; }
    const uint64_t length = le(bytes, 0, 4);
    if (length < min_length || length > max_length || bytes.size() != 4 + length) { result.refused = "length"; return result; }
    if (bytes[4] != fixture.constants.at("version")) { result.refused = "version"; return result; }
    const std::string* name = nullptr;
    const KindInfo* info = nullptr;
    for (const auto& [kind_name, kind] : fixture.kinds) {
        if (kind.code == bytes[5] && kind.to_guest == to_guest) { name = &kind_name; info = &kind; }
    }
    if (!info) { result.refused = "kind"; return result; }
    if (!info->body && length != min_length) { result.refused = "length"; return result; }
    Frame& frame = result.frame;
    frame.kind = *name;
    frame.flags = uint16_t(le(bytes, 6, 2));
    if (frame.flags & ~info->flags) { result.refused = "flags"; return result; }
    if (bytes[43] != 0) { result.refused = "reserved"; return result; }
    frame.elig = bytes[40];
    frame.clip = bytes[41];
    frame.reason = bytes[42];
    if (to_guest ? frame.elig != 0 : frame.elig > 4) { result.refused = "elig"; return result; }
    if (to_guest ? frame.clip != 0 : frame.clip > 2) { result.refused = "clip"; return result; }
    const bool applied = frame.flags & kFlagBits.at("applied");
    bool reason_ok;
    if (*name == "NOTICE") reason_ok = frame.reason >= 1 && frame.reason <= 8;
    else if (*name == "ACK") reason_ok = applied ? frame.reason == 0 : (frame.reason >= 1 && frame.reason <= 9);
    else reason_ok = frame.reason == 0;
    if (!reason_ok) { result.refused = "reason"; return result; }
    frame.epoch = le(bytes, 8, 8);
    frame.session = le(bytes, 16, 8);
    frame.id = le(bytes, 24, 8);
    frame.ref = le(bytes, 32, 8);
    if (frame.epoch == 0 || frame.session == 0) { result.refused = "identity"; return result; }
    if (info->body) {
        if (bytes.size() < 48) { result.refused = "body"; return result; }
        const uint64_t plain_length = le(bytes, 44, 4);
        if (plain_length > bytes.size() - 48) { result.refused = "body"; return result; }
        const bool has_html = frame.flags & kFlagBits.at("has-html");
        if (!has_html && 48 + plain_length != bytes.size()) { result.refused = "body"; return result; }
        frame.plain.assign(bytes.begin() + 48, bytes.begin() + 48 + plain_length);
        long units = utf16_units(frame.plain);
        if (units < 0) { result.refused = "utf8"; return result; }
        if (has_html) {
            Bytes html(bytes.begin() + 48 + plain_length, bytes.end());
            const long html_units = utf16_units(html);
            if (html_units < 0) { result.refused = "utf8"; return result; }
            if (frame.plain.empty()) { result.refused = "html-without-text"; return result; }
            units += html_units;
            frame.html = std::move(html);
        }
        result.units = units;
        if (*name == "CLIP" && units > long(fixture.constants.at("max-utf16"))) { result.refused = "cap"; return result; }
    }
    return result;
}

std::map<std::string, std::string> fields_of(const std::string& text, std::string& kind) {
    std::map<std::string, std::string> fields;
    const auto tokens = words(text);
    require(!tokens.empty(), "an expect line has a kind");
    kind = tokens[0];
    for (std::size_t i = 1; i < tokens.size(); ++i) {
        const auto equals = tokens[i].find('=');
        require(equals != std::string::npos, "key=value");
        fields[tokens[i].substr(0, equals)] = tokens[i].substr(equals + 1);
    }
    // `plain=` with nothing after it is a word of its own: words() keeps it, so the value is empty.
    return fields;
}

// The bytes an expect line describes, built from the layouts of the head.
Bytes build_from_expect(const Fixture& fixture, const std::string& text) {
    std::string kind;
    const auto fields = fields_of(text, kind);
    const KindInfo& info = fixture.kinds.at(kind);
    uint16_t flags = 0;
    if (fields.at("flags") != "-") {
        std::istringstream names(fields.at("flags"));
        std::string name;
        while (std::getline(names, name, ',')) flags |= kFlagBits.at(name);
    }
    Bytes body;
    if (info.body) {
        const Bytes plain = parse_hex_run(fields.at("plain"));
        put(body, plain.size(), 4);
        body.insert(body.end(), plain.begin(), plain.end());
        if (fields.at("html") != "-") {
            const Bytes html = parse_hex_run(fields.at("html"));
            body.insert(body.end(), html.begin(), html.end());
        }
    }
    Bytes bytes;
    put(bytes, fixture.constants.at("min-length") + body.size(), 4);
    put(bytes, fixture.constants.at("version"), 1);
    put(bytes, info.code, 1);
    put(bytes, flags, 2);
    put(bytes, std::stoull(fields.at("epoch")), 8);
    put(bytes, std::stoull(fields.at("session")), 8);
    put(bytes, std::stoull(fields.at("id")), 8);
    put(bytes, std::stoull(fields.at("ref")), 8);
    put(bytes, std::stoul(fields.at("elig")), 1);
    put(bytes, std::stoul(fields.at("clip")), 1);
    put(bytes, std::stoul(fields.at("reason")), 1);
    put(bytes, 0, 1);
    bytes.insert(bytes.end(), body.begin(), body.end());
    return bytes;
}

Bytes sentence(const std::string& unit, std::size_t count) {
    Bytes bytes;
    for (std::size_t i = 0; i < count; ++i) bytes.insert(bytes.end(), unit.begin(), unit.end());
    return bytes;
}

// A SET (to the guest) or a CLIP (to the host) with a plain text of `plain` and no HTML.
Bytes frame_with_plain(const Fixture& fixture, const char* kind, const Bytes& plain) {
    const KindInfo& info = fixture.kinds.at(kind);
    Bytes bytes;
    put(bytes, fixture.constants.at("min-length") + 4 + plain.size(), 4);
    put(bytes, 1, 1);
    put(bytes, info.code, 1);
    put(bytes, 0, 2);
    put(bytes, 7, 8);
    put(bytes, 9, 8);
    put(bytes, 1, 8);
    put(bytes, 0, 8);
    put(bytes, 0, 4);
    if (std::string(kind) == "CLIP") bytes[41] = 1;
    put(bytes, plain.size(), 4);
    bytes.insert(bytes.end(), plain.begin(), plain.end());
    return bytes;
}

void check_constants(const Fixture& fixture) {
    const auto& c = fixture.constants;
    require(c.at("port") == 5562, "the clipboard port");
    require(c.at("version") == 1 && c.at("header-bytes") == 44 && c.at("min-length") == 40, "the header");
    require(c.at("max-utf16") == 131072 && c.at("max-body-bytes") == 3 * c.at("max-utf16"), "the cap");
    require(c.at("max-length") == c.at("min-length") + 4 + c.at("max-body-bytes"), "the largest frame");
    require(fixture.kinds.size() == 9, "nine kinds");
    std::set<unsigned> codes;
    for (const auto& [name, kind] : fixture.kinds) codes.insert(kind.code);
    require(codes.size() == 9, "kind codes are unique");
}

void check_frames(const Fixture& fixture) {
    require(fixture.frames.size() >= 20, "the fixture has its frames");
    std::set<std::string> kinds_seen;
    for (const auto& [name, bytes] : fixture.frames) {
        require(fixture.expects.count(name) == 1, "every frame has an expect line");
        std::string kind;
        const auto fields = fields_of(fixture.expects.at(name), kind);
        const bool to_guest = fixture.kinds.at(kind).to_guest;
        kinds_seen.insert(kind);
        const Result read = read_frame(fixture, bytes, to_guest);
        require(read.refused.empty(), "a golden frame is read: " + name + " (" + read.refused + ")");
        const Frame& frame = read.frame;
        require(frame.kind == kind, "kind of " + name);
        require(frame.epoch == std::stoull(fields.at("epoch")) && frame.session == std::stoull(fields.at("session")), "identity of " + name);
        require(frame.id == std::stoull(fields.at("id")) && frame.ref == std::stoull(fields.at("ref")), "id and ref of " + name);
        require(frame.elig == std::stoul(fields.at("elig")) && frame.clip == std::stoul(fields.at("clip")) &&
                    frame.reason == std::stoul(fields.at("reason")),
                "elig, clip and reason of " + name);
        if (fixture.kinds.at(kind).body) {
            require(frame.plain == parse_hex_run(fields.at("plain")), "plain text of " + name);
            if (fields.at("html") == "-") require(!frame.html, "no HTML in " + name);
            else require(frame.html && *frame.html == parse_hex_run(fields.at("html")), "HTML of " + name);
        }
        // The bytes built from the expect line are the frame's.
        require(build_from_expect(fixture, fixture.expects.at(name)) == bytes, "the bytes of " + name);
        // The other end refuses it, for its kind.
        require(read_frame(fixture, bytes, !to_guest).refused == "kind", "the other direction refuses " + name);
    }
    require(kinds_seen.size() == 9, "every kind has a golden frame");
}

void check_rejects(const Fixture& fixture) {
    require(fixture.rejects.size() >= 40, "the fixture has its rejects");
    std::set<std::string> reasons;
    for (const auto& reject : fixture.rejects) {
        require(reject.by == "host" || reject.by == "guest", "a reject names its end");
        const Result read = read_frame(fixture, reject.bytes, reject.by == "guest");
        require(read.refused == reject.reason, "reject " + reject.name + " is refused for " + reject.reason +
                                                    " (got '" + read.refused + "')");
        reasons.insert(reject.reason);
    }
    require(reasons.size() == 12, "every reason of the fixture is exercised");
}

void check_limits(const Fixture& fixture) {
    const std::size_t cap = fixture.constants.at("max-utf16");
    const std::string euro = "\xe2\x82\xac";
    // A SET of exactly the largest frame is read, and a CLIP of the same size too.
    const Bytes largest = frame_with_plain(fixture, "SET", sentence(euro, cap));
    require(largest.size() == 4 + fixture.constants.at("max-length"), "the largest frame's size");
    require(read_frame(fixture, largest, true).refused.empty(), "the largest SET is read");
    require(read_frame(fixture, frame_with_plain(fixture, "CLIP", sentence(euro, cap)), false).refused.empty(), "the largest CLIP is read");
    // One byte more is refused by its length, from the first four bytes alone.
    Bytes over = largest;
    over.push_back('a');
    over[0] = uint8_t((le(over, 0, 4) + 1) & 0xff);
    require(le(over, 0, 4) == fixture.constants.at("max-length") + 1, "one byte more");
    require(read_frame(fixture, over, true).refused == "length", "one byte more than the largest frame");
    // The cap on code units: at the cap read, above it a legal SET and an illegal CLIP.
    require(read_frame(fixture, frame_with_plain(fixture, "CLIP", sentence("a", cap)), false).refused.empty(), "a CLIP at the cap");
    const Bytes set_over = frame_with_plain(fixture, "SET", sentence("a", cap + 1));
    const Result set_read = read_frame(fixture, set_over, true);
    require(set_read.refused.empty() && set_read.units == long(cap + 1), "a SET above the cap is a legal frame");
    require(read_frame(fixture, frame_with_plain(fixture, "CLIP", sentence("a", cap + 1)), false).refused == "cap", "a CLIP above the cap");
    // A surrogate pair is two code units.
    const Bytes pairs = sentence("\xf0\x9f\x99\x82", cap / 2 + 1);
    const Result pairs_read = read_frame(fixture, frame_with_plain(fixture, "CLIP", pairs), false);
    require(pairs_read.refused == "cap", "emoji count two code units each");
}
}  // namespace

int main(int argc, char** argv) {
    if (argc != 2) fail("usage: clipboard_protocol_tests <clipboard-golden-frames.txt>");
    const auto fixture = read_fixture(argv[1]);
    check_constants(fixture);
    check_frames(fixture);
    check_rejects(fixture);
    check_limits(fixture);
    return EXIT_SUCCESS;
}
