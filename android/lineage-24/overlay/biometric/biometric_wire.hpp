// SPDX-License-Identifier: Apache-2.0
//
// The private stream between the guest's fingerprint sensor and the host
// application's phone-side approval (vsock port 706; the guest listens and the
// host, CID 2, connects). Every number is big endian. A frame is a 28-byte
// header and at most 128 bytes of payload:
//   u8 version (1), u8 kind, u16 payload length, 16-byte boot nonce, u64 request number.
// Kinds: 1 HELLO and 3 ENROL, 4 AUTH, 5 CANCEL go from the sensor to the host;
// 2 READY and 6 RESULT go from the host to the sensor. HELLO and READY carry
// number zero and no payload, and READY echoes the nonce of the HELLO. A request
// number is one or more and rises; one request is outstanding at a time. The
// operation id of an authentication never goes on the wire.
//   ENROL  payload: u32 user, u32 template, 32-byte enrolment nonce.
//   AUTH   payload: ENROL's, then the 32-byte tag the host returned at enrolment.
//   CANCEL payload: none, the nonce and number of the request it withdraws.
//   RESULT payload: one byte (1 match, 2 miss, 3 cancel, 4 unavailable, 5 timeout),
//          then, only for a matching ENROL, 32 bytes of tag.
// No Android dependency.
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace andarium::biometric {
inline constexpr uint32_t port = 706;
inline constexpr uint8_t wire_version = 1;
inline constexpr std::size_t header_size = 28;
inline constexpr std::size_t max_payload = 128;
inline constexpr std::size_t nonce_size = 16;
inline constexpr std::size_t secret_size = 32;

using BootNonce = std::array<uint8_t, nonce_size>;
using Secret = std::array<uint8_t, secret_size>;

enum class Kind : uint8_t { hello = 1, ready = 2, enrol = 3, auth = 4, cancel = 5, result = 6 };
enum class Outcome : uint8_t { match = 1, miss = 2, cancel = 3, unavailable = 4, timeout = 5 };
// The side that sends the frames a reader reads.
enum class Direction { from_host, from_sensor };

struct Frame {
    Kind kind{};
    BootNonce nonce{};
    uint64_t number = 0;
    std::vector<uint8_t> payload;
};

inline constexpr std::size_t enrol_payload_size = 4 + 4 + secret_size;
inline constexpr std::size_t auth_payload_size = enrol_payload_size + secret_size;

namespace detail {
inline void put32(std::vector<uint8_t>& out, uint32_t value) {
    for (int shift = 24; shift >= 0; shift -= 8) out.push_back(uint8_t(value >> shift));
}
inline uint64_t get64(const uint8_t* bytes) {
    uint64_t value = 0;
    for (int i = 0; i < 8; i++) value = value << 8 | bytes[i];
    return value;
}
}  // namespace detail

inline std::vector<uint8_t> enrol_payload(uint32_t user, uint32_t template_id, const Secret& nonce) {
    std::vector<uint8_t> out;
    detail::put32(out, user);
    detail::put32(out, template_id);
    out.insert(out.end(), nonce.begin(), nonce.end());
    return out;
}

inline std::vector<uint8_t> auth_payload(uint32_t user, uint32_t template_id, const Secret& nonce,
                                         const Secret& tag) {
    std::vector<uint8_t> out = enrol_payload(user, template_id, nonce);
    out.insert(out.end(), tag.begin(), tag.end());
    return out;
}

// The bytes of a frame; empty when the payload is too long.
inline std::vector<uint8_t> encode(const Frame& frame) {
    if (frame.payload.size() > max_payload) return {};
    std::vector<uint8_t> out;
    out.reserve(header_size + frame.payload.size());
    out.push_back(wire_version);
    out.push_back(uint8_t(frame.kind));
    out.push_back(uint8_t(frame.payload.size() >> 8));
    out.push_back(uint8_t(frame.payload.size()));
    out.insert(out.end(), frame.nonce.begin(), frame.nonce.end());
    for (int shift = 56; shift >= 0; shift -= 8) out.push_back(uint8_t(frame.number >> shift));
    out.insert(out.end(), frame.payload.begin(), frame.payload.end());
    return out;
}

// Whether a frame of this kind, number and payload length is well formed in
// that direction. Which RESULT shape fits the request it answers is the
// protocol's to judge.
inline bool shape_valid(Direction direction, Kind kind, uint64_t number, std::span<const uint8_t> payload) {
    const bool is_result = kind == Kind::result;
    if (direction == Direction::from_host) {
        if (kind == Kind::ready) return number == 0 && payload.empty();
        if (!is_result || number == 0) return false;
        if (payload.size() == 1) return payload[0] >= 1 && payload[0] <= 5;
        return payload.size() == 1 + secret_size && payload[0] == uint8_t(Outcome::match);
    }
    switch (kind) {
        case Kind::hello:
            return number == 0 && payload.empty();
        case Kind::enrol:
            return number != 0 && payload.size() == enrol_payload_size;
        case Kind::auth:
            return number != 0 && payload.size() == auth_payload_size;
        case Kind::cancel:
            return number != 0 && payload.empty();
        default:
            return false;
    }
}

// Turns a stream of bytes into frames, one frame at a time: nothing is queued
// beyond the frame being read. A header that cannot start a frame (version,
// kind for the direction, length) ends the stream as soon as it is complete.
class FrameReader {
public:
    explicit FrameReader(Direction direction) : direction_(direction) {}

    // Calls `on_frame(const Frame&)` for each whole frame. False when the bytes
    // are not a frame of the wire: the stream must be closed.
    template <typename OnFrame>
    bool feed(std::span<const uint8_t> bytes, OnFrame&& on_frame) {
        while (!bytes.empty()) {
            const std::size_t want = have_ < header_size ? header_size : header_size + length_;
            const std::size_t take = std::min(want - have_, bytes.size());
            std::copy_n(bytes.begin(), take, buffer_.begin() + have_);
            have_ += take;
            bytes = bytes.subspan(take);
            if (have_ == header_size && !header_done_ && !parse_header()) return false;
            if (header_done_ && have_ == header_size + length_) {
                Frame frame;
                frame.kind = Kind(buffer_[1]);
                std::copy_n(buffer_.begin() + 4, nonce_size, frame.nonce.begin());
                frame.number = detail::get64(buffer_.data() + 20);
                frame.payload.assign(buffer_.begin() + header_size, buffer_.begin() + header_size + length_);
                reset();
                if (!shape_valid(direction_, frame.kind, frame.number, frame.payload)) return false;
                on_frame(frame);
            }
        }
        return true;
    }

    // Bytes of a frame have arrived and the frame is not whole.
    bool mid_frame() const { return have_ > 0; }

    void reset() {
        have_ = 0;
        length_ = 0;
        header_done_ = false;
    }

private:
    bool parse_header() {
        const std::size_t length = std::size_t(buffer_[2]) << 8 | buffer_[3];
        if (buffer_[0] != wire_version || length > max_payload) return false;
        const auto kind = Kind(buffer_[1]);
        const bool fits = direction_ == Direction::from_host
                              ? kind == Kind::ready || kind == Kind::result
                              : kind == Kind::hello || kind == Kind::enrol || kind == Kind::auth || kind == Kind::cancel;
        if (!fits) return false;
        length_ = length;
        header_done_ = true;
        return true;
    }

    Direction direction_;
    std::array<uint8_t, header_size + max_payload> buffer_{};
    std::size_t have_ = 0;
    std::size_t length_ = 0;
    bool header_done_ = false;
};
}  // namespace andarium::biometric
