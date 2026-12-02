// SPDX-License-Identifier: Apache-2.0
//
// The wire format of the private Bluetooth stream between the host application
// and the guest's Bluetooth HAL: vsock port 5561, the HAL listening and the
// host connecting from CID 2, as for the other private streams. The host
// application is the LE controller; the HAL passes the stack's HCI packets
// to it and its answers back.
//
// Both directions start with an 8-byte hello: "KBLE", the version as a u16
// (1) and the flags as a u16 (0). Then come frames, each one a type byte and a
// packet in H4 form, or a private control frame:
//
//   0x01 command  guest to host  opcode u16 LE, plen u8, params[plen]
//   0x02 ACL      both           handle and flags u16 LE, dlen u16 LE, data[dlen <= 251]
//   0x04 event    host to guest  code u8, plen u8, params[plen]
//   0x80 control  both           kind u8, len u8 <= 32, body[len]
//
// Control kinds: 1 OPEN (guest to host: the stack called initialize), 2 READY
// (host to guest: the controller was reset and is ready) and 3 CLOSED (guest to
// host: the stack closed the HAL, or died). The guest sends OPEN and CLOSED
// only, and the host ends the stream on any other kind from it, on a body over
// 32 bytes and on an ACL over 251; it ignores a body on either, and the HAL
// sends none. A control frame of another kind from the host is skipped by the
// HAL, whatever its body, so that the control frames can grow without a new
// version. SCO (0x03) and ISO (0x05) are never carried, and any other type byte
// ends the stream, as does a bad hello and a type that does not belong in the
// direction.
//
// The golden frames in tests/unit/andarium/fixtures/bluetooth-golden-frames.txt
// are the shared contract, and Andarium/AndariumCore's Bluetooth wire is the
// host side.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace andarium::bluetooth {
constexpr uint32_t port = 5561;
constexpr std::size_t hello_size = 8;
constexpr std::array<uint8_t, 4> hello_magic{'K', 'B', 'L', 'E'};
constexpr uint16_t wire_version = 1;

constexpr std::size_t max_acl_data = 251;
constexpr std::size_t max_control_body = 32;
constexpr std::size_t command_header_size = 3;
constexpr std::size_t acl_header_size = 4;
constexpr std::size_t event_header_size = 2;
constexpr std::size_t control_header_size = 2;
// The longest packet after the type byte: a command or an event with 255
// parameter bytes.
constexpr std::size_t max_packet_size = command_header_size + 255;

enum class FrameType : uint8_t { command = 0x01, acl = 0x02, event = 0x04, control = 0x80 };
enum class ControlKind : uint8_t { open = 1, ready = 2, closed = 3 };

// Which end wrote the stream a reader reads: the types that may appear in it.
enum class Direction : uint8_t { from_host, from_guest };

constexpr std::array<uint8_t, hello_size> hello() {
    return {hello_magic[0], hello_magic[1], hello_magic[2], hello_magic[3], uint8_t(wire_version), 0, 0, 0};
}

// Whether `byte` may stand at `position` of a hello, so that a bad hello is
// known as soon as its wrong byte arrives.
constexpr bool acceptable_hello_byte(std::size_t position, uint8_t byte) {
    return byte == hello()[position];
}

constexpr bool type_belongs(Direction direction, uint8_t type) {
    switch (FrameType(type)) {
        case FrameType::command:
            return direction == Direction::from_guest;
        case FrameType::event:
            return direction == Direction::from_host;
        case FrameType::acl:
        case FrameType::control:
            return true;
    }
    return false;
}

// One frame read from the stream. `packet` is what follows the type byte: the
// HCI packet as the stack sees it, or for a control frame the kind, the length
// and the body. It lives until the next byte is fed.
struct Frame {
    FrameType type;
    std::span<const uint8_t> packet;
};

// The frames out of a byte stream that arrives in any pieces, with the hello
// first. A byte that breaks the rules ends the stream's use: `feed` returns
// false, the bytes after it are dropped and the owner closes the connection.
// The frames that arrived before the bad byte still count. The reader holds
// one frame at most: its memory is fixed.
class FrameReader {
public:
    explicit FrameReader(Direction direction) : direction_(direction) {}

    // Calls `on_frame(Frame)` for each frame the bytes complete.
    template <typename OnFrame>
    bool feed(std::span<const uint8_t> bytes, OnFrame&& on_frame) {
        for (const auto byte : bytes) {
            if (failed_) return false;
            if (!accept(byte, on_frame)) {
                failed_ = true;
                return false;
            }
        }
        return !failed_;
    }

    bool failed() const { return failed_; }
    // True from the byte that completes the hello.
    bool hello_done() const { return stage_ != Stage::hello; }

    void reset() {
        stage_ = Stage::hello;
        used_ = 0;
        failed_ = false;
    }

private:
    enum class Stage : uint8_t { hello, type, header, body };

    template <typename OnFrame>
    bool accept(uint8_t byte, OnFrame& on_frame) {
        switch (stage_) {
            case Stage::hello:
                if (!acceptable_hello_byte(used_, byte)) return false;
                if (++used_ == hello_size) {
                    used_ = 0;
                    stage_ = Stage::type;
                }
                return true;
            case Stage::type:
                if (!type_belongs(direction_, byte)) return false;
                type_ = FrameType(byte);
                switch (type_) {
                    case FrameType::command: header_ = command_header_size; break;
                    case FrameType::acl: header_ = acl_header_size; break;
                    case FrameType::event: header_ = event_header_size; break;
                    case FrameType::control: header_ = control_header_size; break;
                }
                used_ = 0;
                stage_ = Stage::header;
                return true;
            case Stage::header:
                packet_[used_++] = byte;
                if (used_ < header_) return true;
                if (!body_length()) return false;
                stage_ = Stage::body;
                break;
            case Stage::body:
                packet_[used_++] = byte;
                break;
        }
        // The header is in, and every body byte so far: complete when all are.
        if (used_ == header_ + body_) {
            const Frame frame{type_, std::span<const uint8_t>(packet_.data(), used_)};
            used_ = 0;
            stage_ = Stage::type;
            on_frame(frame);
        }
        return true;
    }

    // The body length the header states, or false when it is over its bound.
    bool body_length() {
        switch (type_) {
            case FrameType::command:
                body_ = packet_[2];
                return true;
            case FrameType::event:
                body_ = packet_[1];
                return true;
            case FrameType::acl:
                body_ = std::size_t(packet_[2]) | std::size_t(packet_[3]) << 8;
                return body_ <= max_acl_data;
            case FrameType::control:
                body_ = packet_[1];
                // The host's reading of the guest's stream: only OPEN and CLOSED are the guest's.
                if (direction_ == Direction::from_guest && packet_[0] != uint8_t(ControlKind::open) &&
                    packet_[0] != uint8_t(ControlKind::closed)) {
                    return false;
                }
                return body_ <= max_control_body;
        }
        return false;
    }

    Direction direction_;
    Stage stage_ = Stage::hello;
    FrameType type_ = FrameType::control;
    std::size_t used_ = 0;
    std::size_t header_ = 0;
    std::size_t body_ = 0;
    bool failed_ = false;
    std::array<uint8_t, max_packet_size> packet_{};
};

// The frames the HAL writes. The stack hands the HAL HCI packets without their
// type byte; a packet whose own length field does not match its size, or an
// ACL packet over the bound, is not a frame and the HAL drops it.
inline std::optional<std::vector<uint8_t>> frame_command(std::span<const uint8_t> command) {
    if (command.size() < command_header_size || command.size() != command_header_size + command[2]) {
        return std::nullopt;
    }
    std::vector<uint8_t> frame{uint8_t(FrameType::command)};
    frame.insert(frame.end(), command.begin(), command.end());
    return frame;
}

inline std::optional<std::vector<uint8_t>> frame_acl(std::span<const uint8_t> acl) {
    if (acl.size() < acl_header_size) return std::nullopt;
    const std::size_t length = std::size_t(acl[2]) | std::size_t(acl[3]) << 8;
    if (length > max_acl_data || acl.size() != acl_header_size + length) return std::nullopt;
    std::vector<uint8_t> frame{uint8_t(FrameType::acl)};
    frame.insert(frame.end(), acl.begin(), acl.end());
    return frame;
}

// A control frame the guest sends: OPEN or CLOSED, with a body that the host
// ignores. Nothing else is the guest's to send.
inline std::optional<std::vector<uint8_t>> frame_control(ControlKind kind, std::span<const uint8_t> body = {}) {
    if ((kind != ControlKind::open && kind != ControlKind::closed) || body.size() > max_control_body) {
        return std::nullopt;
    }
    std::vector<uint8_t> frame{uint8_t(FrameType::control), uint8_t(kind), uint8_t(body.size())};
    frame.insert(frame.end(), body.begin(), body.end());
    return frame;
}

// The two the HAL sends, with no body.
constexpr std::array<uint8_t, 3> frame_open() { return {uint8_t(FrameType::control), uint8_t(ControlKind::open), 0}; }
constexpr std::array<uint8_t, 3> frame_closed() {
    return {uint8_t(FrameType::control), uint8_t(ControlKind::closed), 0};
}
}  // namespace andarium::bluetooth
