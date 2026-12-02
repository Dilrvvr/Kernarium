// SPDX-License-Identifier: GPL-2.0-or-later
//
// The guest's end of the Bluetooth wire (vsock 5561) against the golden frames
// of the host's controller (the fixture is owned by the host side and is the
// contract), and the reader that turns the stream into frames. argv[1] is the
// fixture, tests/unit/andarium/fixtures/bluetooth-golden-frames.txt.
//
// What each line is for, as the fixture's header says: the guest's encoder
// produces every `guest-` frame, its decoder reads every `host-` frame, and
// the host's decoder closes the stream on every `reject-` frame, which the
// guest never sends; the reader of the guest's stream below is that decoder's
// rules, so that nothing the HAL encodes can be one.
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <map>
#include <sstream>
#include <string>
#include <vector>

#include "bluetooth_wire.hpp"
#include "require.hpp"

using namespace andarium::bluetooth;
using uml::testing::require;
using Bytes = std::vector<uint8_t>;

namespace {
Bytes parse_hex(const std::string& text) {
    Bytes bytes;
    std::istringstream stream(text);
    std::string token;
    while (stream >> token) {
        require(token.size() == 2, "a fixture byte is two hex digits");
        bytes.push_back(uint8_t(std::stoul(token, nullptr, 16)));
    }
    return bytes;
}

// `name: <hex bytes>` per line; a line that starts with # is a comment.
std::map<std::string, Bytes> read_fixture(const char* path) {
    std::ifstream file(path);
    require(file.is_open(), "the golden-frame fixture opens");
    std::map<std::string, Bytes> frames;
    std::string line;
    while (std::getline(file, line)) {
        if (line.empty() || line[0] == '#') continue;
        const auto colon = line.find(':');
        require(colon != std::string::npos, "a fixture line is name: bytes");
        require(frames.emplace(line.substr(0, colon), parse_hex(line.substr(colon + 1))).second,
                "fixture names are unique");
    }
    return frames;
}

struct Read {
    bool intact = true;
    std::vector<Bytes> packets;  // the packet of each frame, after the type byte
    std::vector<FrameType> types;
};

Read read_all(FrameReader& reader, std::span<const uint8_t> bytes) {
    Read result;
    result.intact = reader.feed(bytes, [&](const Frame& frame) {
        result.types.push_back(frame.type);
        result.packets.emplace_back(frame.packet.begin(), frame.packet.end());
    });
    return result;
}

Bytes join(std::initializer_list<Bytes> parts) {
    Bytes all;
    for (const auto& part : parts) all.insert(all.end(), part.begin(), part.end());
    return all;
}

Bytes hello_bytes() {
    const auto bytes = hello();
    return Bytes(bytes.begin(), bytes.end());
}

// What a frame written whole (type byte first) holds, worked out here from the
// fixture's header, independently of the reader: the oracle for what an end
// may read. The guest's stream is read by the host.
struct Oracle {
    bool valid;
    FrameType type;
    Bytes packet;
};

Oracle oracle(Direction direction, const Bytes& frame) {
    const Oracle bad{false, FrameType::control, {}};
    if (frame.empty()) return bad;
    const uint8_t type = frame[0];
    std::size_t header = 0;
    std::size_t length = 0;
    switch (type) {
        case 0x01:
            if (direction != Direction::from_guest || frame.size() < 4) return bad;
            header = 3;
            length = frame[3];
            break;
        case 0x02:
            if (frame.size() < 5) return bad;
            header = 4;
            length = frame[3] | frame[4] << 8;
            if (length > 251) return bad;
            break;
        case 0x04:
            if (direction != Direction::from_host || frame.size() < 3) return bad;
            header = 2;
            length = frame[2];
            break;
        case 0x80:
            if (frame.size() < 3) return bad;
            header = 2;
            length = frame[2];
            if (length > 32) return bad;
            if (direction == Direction::from_guest && frame[1] != 1 && frame[1] != 3) return bad;
            break;
        default:
            return bad;
    }
    if (frame.size() != 1 + header + length) return bad;
    return {true, FrameType(type), Bytes(frame.begin() + 1, frame.end())};
}

void check_constants() {
    require(port == 5561, "the Bluetooth stream is vsock port 5561");
    require(hello_size == 8, "the hello is 8 bytes");
    require(hello() == std::array<uint8_t, 8>({'K', 'B', 'L', 'E', 1, 0, 0, 0}), "the hello's bytes");
    require(max_acl_data == 251 && max_control_body == 32, "the bounds of the wire");
    require(uint8_t(FrameType::command) == 1 && uint8_t(FrameType::acl) == 2 && uint8_t(FrameType::event) == 4 &&
                uint8_t(FrameType::control) == 0x80,
            "the frame types");
    require(uint8_t(ControlKind::open) == 1 && uint8_t(ControlKind::ready) == 2 && uint8_t(ControlKind::closed) == 3,
            "the control kinds");
    require(max_packet_size == 258, "the longest packet is a command with 255 parameters");
}

const Bytes& frame_named(const std::map<std::string, Bytes>& fixture, const std::string& name) {
    const auto found = fixture.find(name);
    require(found != fixture.end(), name);
    return found->second;
}

bool starts(const std::string& name, const char* prefix) { return name.starts_with(prefix); }

// What an encoder writes for a `guest-` frame: the packet after the type byte through the encoder of its type.
std::optional<Bytes> encode_guest(const Bytes& frame) {
    const std::span<const uint8_t> packet = std::span(frame).subspan(1);
    switch (frame[0]) {
        case 0x01:
            return frame_command(packet);
        case 0x02:
            return frame_acl(packet);
        case 0x80:
            // the length byte says how long the body is
            if (packet.size() < 2 || packet[1] != packet.size() - 2) return std::nullopt;
            return frame_control(ControlKind(packet[0]), packet.subspan(2));
    }
    return std::nullopt;
}

void check_fixture(const std::map<std::string, Bytes>& fixture) {
    require(frame_named(fixture, "hello") == hello_bytes(), "the fixture's hello is the header's");
    std::size_t guest = 0, host = 0, reject = 0, reject_hello = 0;
    for (const auto& [name, bytes] : fixture) {
        if (name == "hello") continue;
        if (starts(name, "reject-hello-")) {
            ++reject_hello;
            // A hello that is wrong in the byte it says: refused by either end, at the byte or the end of it.
            for (const auto direction : {Direction::from_host, Direction::from_guest}) {
                FrameReader reader(direction);
                const auto read = read_all(reader, bytes);
                require(!read.intact && reader.failed() && !reader.hello_done(), "the reader refuses " + name);
            }
        } else if (starts(name, "guest-")) {
            ++guest;
            // The host reads it, so the reader of the guest's stream accepts exactly this
            FrameReader reader(Direction::from_guest);
            const auto read = read_all(reader, join({hello_bytes(), bytes}));
            const auto expected = oracle(Direction::from_guest, bytes);
            require(expected.valid, "the oracle accepts " + name);
            require(read.intact && read.packets.size() == 1 && read.types[0] == expected.type &&
                        read.packets[0] == expected.packet,
                    "the reader of the guest's stream reads " + name);
            // and the encoder of its type writes it
            const auto encoded = encode_guest(bytes);
            require(encoded && *encoded == bytes, "the encoder writes " + name);
        } else if (starts(name, "host-")) {
            ++host;
            FrameReader reader(Direction::from_host);
            const auto read = read_all(reader, join({hello_bytes(), bytes}));
            const auto expected = oracle(Direction::from_host, bytes);
            require(expected.valid, "the oracle accepts " + name);
            require(read.intact && read.packets.size() == 1 && read.types[0] == expected.type &&
                        read.packets[0] == expected.packet,
                    "the guest's reader reads " + name);
            // the guest's own end does not accept it as a frame of its own stream, unless the type is shared
            if (bytes[0] == 0x04) {
                FrameReader other(Direction::from_guest);
                require(!read_all(other, join({hello_bytes(), bytes})).intact, name + " is not a guest frame");
            }
        } else if (starts(name, "reject-")) {
            ++reject;
            // The host closes the stream on it: the reader of the guest's stream refuses it, and so does the oracle
            FrameReader reader(Direction::from_guest);
            const auto read = read_all(reader, join({hello_bytes(), bytes}));
            require(!oracle(Direction::from_guest, bytes).valid, "the oracle refuses " + name);
            require(!read.intact && reader.failed() && read.packets.empty(), "the reader refuses " + name);
            // and no encoder writes it
            require(!encode_guest(bytes), "no encoder writes " + name);
        } else {
            require(false, "a fixture name starts guest-, host- or reject-: " + name);
        }
    }
    require(guest >= 5 && host >= 5 && reject >= 6 && reject_hello >= 3, "the fixture has every kind of line");
}

// Specific frames of the fixture are what they are, whatever the reader says.
void check_named(const std::map<std::string, Bytes>& fixture) {
    require(frame_named(fixture, "guest-control-open") == Bytes({0x80, 1, 0}), "OPEN");
    require(frame_named(fixture, "guest-control-closed") == Bytes({0x80, 3, 0}), "CLOSED");
    require(frame_named(fixture, "host-control-ready") == Bytes({0x80, 2, 0}), "READY");
    const auto open = frame_open();
    require(Bytes(open.begin(), open.end()) == frame_named(fixture, "guest-control-open"),
            "frame_open is the fixture's OPEN");
    const auto closed = frame_closed();
    require(Bytes(closed.begin(), closed.end()) == frame_named(fixture, "guest-control-closed"),
            "frame_closed is the fixture's CLOSED");
    // a body on OPEN is something the host ignores: the encoder can write it
    const auto with_body = frame_control(ControlKind::open, Bytes{0xaa, 0xbb});
    require(with_body && *with_body == frame_named(fixture, "guest-control-open-body"), "OPEN with a body");

    // What the guest may not send is not encoded.
    require(!frame_control(ControlKind::ready), "READY is the host's");
    require(!frame_control(ControlKind(4)) && !frame_control(ControlKind(0)) && !frame_control(ControlKind(0x80)),
            "no kind but OPEN and CLOSED");
    require(!frame_control(ControlKind::open, Bytes(33)), "a body over 32");
    require(frame_control(ControlKind::closed, Bytes(32)).has_value(), "a body of 32");

    // A packet whose length field does not match its size is no frame.
    require(!frame_command(Bytes{}), "an empty command");
    require(!frame_command(Bytes{0x03, 0x0c}), "a command without its length byte");
    require(!frame_command(Bytes{0x03, 0x0c, 0x01}), "a command short of its parameters");
    require(!frame_command(Bytes{0x03, 0x0c, 0x00, 0x00}), "a command with a byte more");
    Bytes too_many_parameters(3 + 255 + 1);
    too_many_parameters[2] = 255;
    require(!frame_command(too_many_parameters), "a command longer than its 255 parameters");
    Bytes longest_command(3 + 255);
    longest_command[2] = 255;
    require(frame_command(longest_command).has_value(), "a command of 255 parameters");
    require(!frame_acl(Bytes{}) && !frame_acl(Bytes{1, 0x20, 0}), "an ACL packet short of its header");
    require(!frame_acl(Bytes{1, 0x20, 1, 0}), "an ACL packet short of its data");
    require(!frame_acl(Bytes{1, 0x20, 0, 0, 0}), "an ACL packet with a byte more");
    Bytes over(4 + 252);
    over[2] = 252;
    require(!frame_acl(over), "an ACL packet over 251 bytes of data");
    over.resize(4 + 251);
    over[2] = 251;
    require(frame_acl(over).has_value(), "an ACL packet of exactly 251 bytes of data");
}

// The reader against the oracle over every value of the bytes that decide.
void check_every_byte() {
    // Every type byte, in each direction, at the start of a frame.
    for (const auto direction : {Direction::from_host, Direction::from_guest}) {
        for (unsigned type = 0; type < 256; ++type) {
            FrameReader reader(direction);
            require(reader.feed(hello(), [](const Frame&) {}), "the hello is read");
            const std::array<uint8_t, 1> byte{uint8_t(type)};
            const bool intact = reader.feed(byte, [](const Frame&) {});
            const bool belongs = type == 0x02 || type == 0x80 ||
                                 (type == 0x01 && direction == Direction::from_guest) ||
                                 (type == 0x04 && direction == Direction::from_host);
            require(intact == belongs, "type " + std::to_string(type) + " against the direction");
        }
    }
    // Every value of every byte of the hello.
    for (std::size_t position = 0; position < hello_size; ++position) {
        for (unsigned value = 0; value < 256; ++value) {
            auto bytes = hello_bytes();
            bytes[position] = uint8_t(value);
            FrameReader reader(Direction::from_host);
            const bool intact = reader.feed(bytes, [](const Frame&) {});
            require(intact == (bytes == hello_bytes()), "hello byte against the oracle");
            require(reader.hello_done() == intact, "hello_done follows the hello");
        }
    }
    // Every length of an ACL header and of a control header: the bound is on the value.
    for (unsigned length = 0; length < 0x300; ++length) {
        Bytes acl_frame{0x02, 0x01, 0x20, uint8_t(length & 0xff), uint8_t(length >> 8)};
        acl_frame.resize(5 + std::min<unsigned>(length, 300), 0xaa);
        for (const auto direction : {Direction::from_host, Direction::from_guest}) {
            FrameReader reader(direction);
            const auto read = read_all(reader, join({hello_bytes(), acl_frame}));
            const bool allowed = length <= 251;
            require(read.intact == allowed, "ACL length " + std::to_string(length));
            require(read.packets.size() == (allowed ? 1u : 0u), "ACL frames for length " + std::to_string(length));
        }
    }
    for (unsigned length = 0; length < 256; ++length) {
        Bytes control_frame{0x80, 0x01, uint8_t(length)};
        control_frame.resize(3 + length, 0x55);
        FrameReader reader(Direction::from_guest);
        const auto read = read_all(reader, join({hello_bytes(), control_frame}));
        const bool allowed = length <= 32;
        require(read.intact == allowed, "control length " + std::to_string(length));
        require(read.packets.size() == (allowed ? 1u : 0u), "control frames for length " + std::to_string(length));
    }
    // Every control kind: the guest's stream carries OPEN and CLOSED, the host's whatever kind (the HAL skips
    // the ones it has no use for).
    for (unsigned kind = 0; kind < 256; ++kind) {
        const Bytes control_frame{0x80, uint8_t(kind), 0};
        FrameReader guest(Direction::from_guest);
        require(read_all(guest, join({hello_bytes(), control_frame})).intact == (kind == 1 || kind == 3),
                "guest control kind " + std::to_string(kind));
        FrameReader host(Direction::from_host);
        require(read_all(host, join({hello_bytes(), control_frame})).intact, "host control kind " + std::to_string(kind));
    }
    // Command and event lengths are one byte: every value is a frame of that many parameters.
    for (unsigned length = 0; length < 256; ++length) {
        Bytes command{0x01, 0x03, 0x0c, uint8_t(length)};
        command.resize(4 + length, 0x11);
        FrameReader guest(Direction::from_guest);
        const auto from_guest = read_all(guest, join({hello_bytes(), command}));
        require(from_guest.intact && from_guest.packets.size() == 1 && from_guest.packets[0].size() == 3 + length,
                "command parameters " + std::to_string(length));
        Bytes event{0x04, 0x0e, uint8_t(length)};
        event.resize(3 + length, 0x22);
        FrameReader host(Direction::from_host);
        const auto from_host = read_all(host, join({hello_bytes(), event}));
        require(from_host.intact && from_host.packets.size() == 1 && from_host.packets[0].size() == 2 + length,
                "event parameters " + std::to_string(length));
    }
}

void check_reader(const std::map<std::string, Bytes>& fixture) {
    // A stream of the host's frames: whole, one byte at a time and in uneven pieces.
    Bytes longest_event{0x04, 0x0e, 255};
    longest_event.resize(3 + 255, 0x33);
    Bytes longest_acl{0x02, 0x01, 0x20, 251, 0};
    longest_acl.resize(5 + 251, 0x44);
    const Bytes all = join({hello_bytes(), frame_named(fixture, "host-control-ready"),
                            frame_named(fixture, "host-event-command-complete-reset"), frame_named(fixture, "host-acl"),
                            frame_named(fixture, "host-event-le-advertising-report"), longest_acl, longest_event,
                            frame_named(fixture, "host-event-le-connection-complete"),
                            frame_named(fixture, "host-event-disconnection-complete")});
    FrameReader whole(Direction::from_host);
    const auto expected = read_all(whole, all);
    require(expected.intact && expected.packets.size() == 8 && whole.hello_done(), "whole stream");
    require(expected.packets[4].size() == 4 + 251 && expected.packets[5].size() == 2 + 255, "the longest frames");

    FrameReader single(Direction::from_host);
    Read seen;
    for (const auto byte : all) {
        const auto read = read_all(single, std::span(&byte, 1));
        require(read.intact, "one byte at a time");
        seen.packets.insert(seen.packets.end(), read.packets.begin(), read.packets.end());
        seen.types.insert(seen.types.end(), read.types.begin(), read.types.end());
    }
    require(seen.packets == expected.packets && seen.types == expected.types, "one byte at a time gives the frames");

    FrameReader pieces(Direction::from_host);
    seen = {};
    for (std::size_t at = 0, size = 5; at < all.size(); at += size, size = size % 11 + 3) {
        const auto piece = std::span(all).subspan(at, std::min(size, all.size() - at));
        const auto read = read_all(pieces, piece);
        require(read.intact, "uneven pieces");
        seen.packets.insert(seen.packets.end(), read.packets.begin(), read.packets.end());
        seen.types.insert(seen.types.end(), read.types.begin(), read.types.end());
    }
    require(seen.packets == expected.packets && seen.types == expected.types, "uneven pieces give the frames");

    require(expected.types == std::vector<FrameType>({FrameType::control, FrameType::event, FrameType::acl,
                                                       FrameType::event, FrameType::acl, FrameType::event,
                                                       FrameType::event, FrameType::event}),
            "frame types in order");
    require(expected.packets[0] == Bytes({2, 0}), "READY is kind 2 with no body");

    // A frame that stops half way is held, and the rest completes it.
    FrameReader split(Direction::from_host);
    const auto& event = frame_named(fixture, "host-event-command-complete-reset");
    require(read_all(split, join({hello_bytes(), Bytes(event.begin(), event.begin() + 4)})).packets.empty(),
            "half a frame is held");
    const auto rest = read_all(split, std::span(event).subspan(4));
    require(rest.intact && rest.packets.size() == 1, "the rest completes it");

    // The frames before a bad byte count, the bad byte ends the use, the bytes after it are dropped.
    for (const auto& [name, bytes] : fixture) {
        if (!starts(name, "reject-") || starts(name, "reject-hello-")) continue;
        FrameReader reader(Direction::from_guest);
        const auto read = read_all(reader, join({hello_bytes(), frame_named(fixture, "guest-control-open"), bytes,
                                                 frame_named(fixture, "guest-control-closed")}));
        require(!read.intact && reader.failed(), "a stream with " + name + " fails");
        require(read.packets.size() == 1, "only the frame before " + name + " counts");
        const auto later = read_all(reader, frame_named(fixture, "guest-control-closed"));
        require(!later.intact && later.packets.empty(), "a failed reader gives nothing");
    }
    // The bad byte is known when it arrives, before the frame is complete.
    FrameReader early(Direction::from_host);
    require(early.feed(hello(), [](const Frame&) {}), "the hello");
    const std::array<uint8_t, 5> long_acl{0x02, 0x01, 0x20, 252, 0};
    require(!early.feed(long_acl, [](const Frame&) {}), "an ACL length over the bound fails at its last header byte");
    FrameReader early_hello(Direction::from_host);
    const std::array<uint8_t, 4> bad_magic{'K', 'B', 'L', 'F'};
    require(!early_hello.feed(bad_magic, [](const Frame&) {}), "a wrong magic byte fails at once");

    // After a failure the owner closes the stream and resets the reader: the next stream starts with its hello.
    FrameReader reused(Direction::from_host);
    require(!read_all(reused, join({hello_bytes(), frame_named(fixture, "reject-type-sco")})).intact, "bad");
    reused.reset();
    require(!reused.failed() && !reused.hello_done(), "reset starts at the hello");
    const auto fresh = read_all(reused, join({hello_bytes(), frame_named(fixture, "host-control-ready")}));
    require(fresh.intact && fresh.packets.size() == 1, "reset starts clean");
    // A half frame is dropped by a reset too.
    FrameReader abandoned(Direction::from_host);
    require(read_all(abandoned, join({hello_bytes(), Bytes(event.begin(), event.begin() + 3)})).packets.empty(),
            "a held half frame");
    abandoned.reset();
    const auto after = read_all(abandoned, join({hello_bytes(), frame_named(fixture, "host-control-ready")}));
    require(after.intact && after.packets.size() == 1 && after.packets[0] == Bytes({2, 0}), "a reset drops a half frame");

    // Frames before the hello is whole are not frames: a frame's bytes where the hello belongs fail.
    FrameReader early_frame(Direction::from_host);
    require(!early_frame.feed(frame_named(fixture, "host-control-ready"), [](const Frame&) {}),
            "no frame before the hello");

    // A control frame of a kind the HAL has no use for is read whole from the host, whatever its body, up to 32
    // bytes: the HAL skips it.
    Bytes unknown_kind{0x80, 0x7f, 32};
    unknown_kind.resize(3 + 32, 0x5a);
    FrameReader reader(Direction::from_host);
    const auto read = read_all(reader, join({hello_bytes(), unknown_kind, frame_named(fixture, "host-control-ready")}));
    require(read.intact && read.packets.size() == 2 && read.packets[0].size() == 2 + 32 && read.packets[0][0] == 0x7f,
            "a control frame of an unknown kind is read whole");

    // The reader's memory is fixed: a frame is held whole only up to the longest packet.
    require(sizeof(FrameReader) < 400, "the reader holds one frame");
}

// The host frames the controller lane's fix round added: an event with two completed-packet handles and the LE advertising
// reports of an active scan (a report, and its scan response as the second report of the same event). The HAL reads each as
// one event whose packet is the bytes after the type byte, whole, a byte at a time and with the HAL's own hello first.
void check_controller_events(const std::map<std::string, Bytes>& fixture) {
    const char* const names[] = {"host-event-number-of-completed-packets-two-handles",
                                 "host-event-le-advertising-report-active-connectable-with-response",
                                 "host-event-le-advertising-report-active-connectable-without-response",
                                 "host-event-le-advertising-report-active-scannable",
                                 "host-event-le-advertising-report-active-nonconnectable"};
    Bytes all = hello_bytes();
    for (const auto* name : names) {
        const auto& frame = frame_named(fixture, name);
        require(frame.size() >= 3 && frame[0] == 0x04 && frame[2] == frame.size() - 3,
                std::string(name) + " is an event whose length byte covers its parameters");
        FrameReader reader(Direction::from_host);
        const auto read = read_all(reader, join({hello_bytes(), frame}));
        require(read.intact && read.packets.size() == 1 && read.types[0] == FrameType::event &&
                    read.packets[0] == Bytes(frame.begin() + 1, frame.end()),
                std::string("the guest's reader reads ") + name);
        all.insert(all.end(), frame.begin(), frame.end());
    }
    // All of them in one stream, in uneven pieces: the reader finds each frame's end from its own length byte.
    FrameReader pieces(Direction::from_host);
    Read seen;
    for (std::size_t at = 0, size = 3; at < all.size(); at += size, size = size % 7 + 2) {
        const auto read = read_all(pieces, std::span(all).subspan(at, std::min(size, all.size() - at)));
        require(read.intact, "the controller's events in uneven pieces");
        seen.packets.insert(seen.packets.end(), read.packets.begin(), read.packets.end());
    }
    require(seen.packets.size() == std::size(names), "five events come out of the stream");
    // The completed-packets event: two handle numbers, then two counts, as the golden line says: handle 1 with 4, handle 2 with 1.
    require(seen.packets[0] == Bytes({0x13, 0x09, 0x02, 0x01, 0x00, 0x04, 0x00, 0x02, 0x00, 0x01, 0x00}),
            "the completed-packets event is read as it is written");
}
}  // namespace

int main(int argc, char** argv) {
    require(argc == 2, "usage: bluetooth_wire_tests <bluetooth-golden-frames.txt>");
    const auto fixture = read_fixture(argv[1]);
    check_constants();
    check_fixture(fixture);
    check_named(fixture);
    check_every_byte();
    check_reader(fixture);
    check_controller_events(fixture);
    std::puts("bluetooth wire: ok");
    return 0;
}
