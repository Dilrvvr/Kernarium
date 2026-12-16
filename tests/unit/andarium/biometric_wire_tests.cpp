// SPDX-License-Identifier: GPL-2.0-or-later
//
// The fingerprint sensor's end of the host stream (vsock 706): the wire format
// against the golden frames that the host side and the proof's responder read
// too (the fixture is the contract; argv[1] is
// tests/unit/andarium/fixtures/biometric-golden-frames.txt), the reader that
// turns a byte stream into frames, and the protocol state that judges what the
// host sends. What each line is for is in the fixture's header.
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

#include "biometric_wire.hpp"
#include "host_protocol.hpp"
#include "require.hpp"

using namespace andarium::biometric;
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

std::map<std::string, Bytes> read_fixture(const char* path) {
    std::ifstream file(path);
    require(file.is_open(), "the golden-frame fixture opens");
    std::map<std::string, Bytes> frames;
    std::string line;
    while (std::getline(file, line)) {
        if (line.empty() || line[0] == '#')
            continue;
        const auto colon = line.find(':');
        require(colon != std::string::npos, "a fixture line is name: bytes");
        require(frames.emplace(line.substr(0, colon), parse_hex(line.substr(colon + 1))).second,
            "fixture names are unique");
    }
    return frames;
}

bool starts_with(const std::string& text, const std::string& prefix) {
    return text.rfind(prefix, 0) == 0;
}

template <std::size_t N> std::array<uint8_t, N> sequence(uint8_t first) {
    std::array<uint8_t, N> out{};
    for (std::size_t i = 0; i < N; i++)
        out[i] = uint8_t(first + i);
    return out;
}

// The values every fixture frame is made of.
const BootNonce fixture_nonce = sequence<nonce_size>(0x00);
const Secret fixture_enrolment_nonce = sequence<secret_size>(0x20);
const Secret fixture_tag = sequence<secret_size>(0x40);

struct Read {
    bool intact = true;
    std::vector<Frame> frames;
};

Read read(Direction direction, const Bytes& bytes, std::size_t chunk) {
    FrameReader reader(direction);
    Read result;
    for (std::size_t at = 0; at < bytes.size() && result.intact; at += chunk) {
        const std::size_t take = std::min(chunk, bytes.size() - at);
        result.intact = reader.feed(std::span<const uint8_t>(bytes.data() + at, take),
            [&](const Frame& frame) { result.frames.push_back(frame); });
    }
    return result;
}

void test_guest_frames_are_the_goldens(const std::map<std::string, Bytes>& golden) {
    const auto expect = [&](const char* name, const Frame& frame) {
        require(golden.count(name) == 1, std::string("the fixture has ") + name);
        require(encode(frame) == golden.at(name), std::string("the encoder produces ") + name);
        // The host's reader takes every frame the sensor encodes.
        const Read read_back =
            read(Direction::from_sensor, golden.at(name), golden.at(name).size());
        require(read_back.intact && read_back.frames.size() == 1,
            std::string("the host reads ") + name);
        require(read_back.frames[0].kind == frame.kind &&
                read_back.frames[0].number == frame.number &&
                read_back.frames[0].payload == frame.payload &&
                read_back.frames[0].nonce == frame.nonce,
            std::string("the host reads ") + name + " back whole");
    };
    expect("guest-hello", Frame{Kind::hello, fixture_nonce, 0, {}});
    expect("guest-enrol",
        Frame{
            Kind::enrol, fixture_nonce, 1, enrol_payload(10, 0x01020304, fixture_enrolment_nonce)});
    expect("guest-auth",
        Frame{Kind::auth, fixture_nonce, 2,
            auth_payload(10, 0x01020304, fixture_enrolment_nonce, fixture_tag)});
    expect("guest-cancel", Frame{Kind::cancel, fixture_nonce, 2, {}});
}

void test_host_frames_are_read(const std::map<std::string, Bytes>& golden) {
    std::size_t seen = 0;
    for (const auto& [name, bytes] : golden) {
        if (!starts_with(name, "host-"))
            continue;
        seen++;
        // Whole, and a byte at a time: the frame does not depend on how the stream is cut.
        for (const std::size_t chunk : {bytes.size(), std::size_t(1), std::size_t(7)}) {
            const Read result = read(Direction::from_host, bytes, chunk);
            require(result.intact && result.frames.size() == 1, name + " is one frame");
            require(result.frames[0].nonce == fixture_nonce, name + " carries the boot nonce");
            const Frame& frame = result.frames[0];
            require(encode(frame) == bytes, name + " encodes back to its bytes");
        }
        // The sensor's own reader of the sensor's stream refuses the host's frames.
        require(!read(Direction::from_sensor, bytes, bytes.size()).intact,
            name + " is not a sensor frame");
    }
    require(seen == 7, "the fixture holds seven host frames");
}

void test_rejected_frames(const std::map<std::string, Bytes>& golden) {
    std::size_t host = 0, guest = 0;
    for (const auto& [name, bytes] : golden) {
        const bool from_host = starts_with(name, "reject-host-");
        const bool from_sensor = starts_with(name, "reject-guest-");
        if (!from_host && !from_sensor)
            continue;
        (from_host ? host : guest)++;
        const Direction direction = from_host ? Direction::from_host : Direction::from_sensor;
        for (const std::size_t chunk : {bytes.size(), std::size_t(1)}) {
            const Read result = read(direction, bytes, chunk);
            require(!result.intact && result.frames.empty(),
                name + " ends the stream and yields no frame");
        }
    }
    require(host == 15 && guest == 12, "the fixture holds the rejected frames of both directions");
}

void test_reader_edges() {
    FrameReader reader(Direction::from_host);
    require(!reader.mid_frame(), "a new reader is between frames");
    const Bytes ready = encode(Frame{Kind::ready, fixture_nonce, 0, {}});
    std::size_t seen = 0;
    const auto count = [&](const Frame&) { seen++; };
    require(reader.feed(std::span<const uint8_t>(ready.data(), 10), count) && seen == 0 &&
            reader.mid_frame(),
        "ten bytes are half a header");
    require(reader.feed(std::span<const uint8_t>(ready.data() + 10, ready.size() - 10), count) &&
            seen == 1 && !reader.mid_frame(),
        "the rest completes the frame");
    // Two frames in one buffer.
    Bytes two = ready;
    two.insert(two.end(), ready.begin(), ready.end());
    seen = 0;
    require(reader.feed(two, count) && seen == 2, "two frames in one read are two frames");
    // The header is judged as soon as it is complete, before any payload arrives.
    FrameReader early(Direction::from_host);
    Bytes header = encode(Frame{Kind::result, fixture_nonce, 1, Bytes(1, 1)});
    header[2] = 0x01;  // length 256
    header[3] = 0x00;
    require(!early.feed(std::span<const uint8_t>(header.data(), header_size), count),
        "an oversize length ends at the header");
    // The stream stays ended: the refused length is not kept, whatever follows.
    require(!early.feed(Bytes(300, 0), count), "a refused header leaves the reader ended");
    // The encoder refuses a payload that is too long.
    require(encode(Frame{Kind::result, fixture_nonce, 1, Bytes(max_payload + 1, 0)}).empty(),
        "no frame is longer than 128");
    // reset() forgets half a frame.
    FrameReader partial(Direction::from_host);
    require(partial.feed(std::span<const uint8_t>(ready.data(), 5), count) && partial.mid_frame(),
        "half a header");
    partial.reset();
    require(!partial.mid_frame(), "reset forgets it");
}

Bytes result_frame(
    const BootNonce& nonce, uint64_t number, Outcome outcome, bool with_tag = false) {
    Bytes payload{uint8_t(outcome)};
    if (with_tag)
        payload.insert(payload.end(), fixture_tag.begin(), fixture_tag.end());
    return encode(Frame{Kind::result, nonce, number, payload});
}

// Hands a frame of the host to the protocol the way the link does: through the reader.
bool deliver(HostProtocol& protocol, HostProtocol::Event& event, const Bytes& bytes) {
    FrameReader reader(Direction::from_host);
    bool allowed = true;
    const bool intact =
        reader.feed(bytes, [&](const Frame& frame) { allowed = protocol.on_frame(frame, event); });
    return intact && allowed;
}

void test_protocol(const std::map<std::string, Bytes>& golden) {
    const Secret nonce = fixture_enrolment_nonce;
    HostProtocol protocol(fixture_nonce);
    HostProtocol::Event event;
    require(protocol.hello() == golden.at("guest-hello"), "the hello is the golden one");

    Bytes frame;
    require(
        protocol.enrol(10, 1, nonce, frame) == 0, "no request before the host answers the hello");
    require(!deliver(protocol, event, result_frame(fixture_nonce, 1, Outcome::match)),
        "a RESULT before READY is refused");

    HostProtocol::Event ready_event;
    require(deliver(protocol, ready_event, golden.at("host-ready")) && protocol.ready() &&
            ready_event.kind == HostProtocol::Event::Kind::ready,
        "READY is taken once");
    require(!deliver(protocol, event, golden.at("host-ready")), "a second READY is refused");

    // A second protocol, since the refusal ended the link of the first.
    HostProtocol live(fixture_nonce);
    require(deliver(live, event, golden.at("host-ready")), "READY");
    require(live.enrol(10, 0x01020304, nonce, frame) == 1, "the first request is number 1");
    require(frame == golden.at("guest-enrol"), "the ENROL is the golden one");
    require(live.outstanding() == 1, "it is outstanding");
    Bytes second;
    require(live.auth(10, 0x01020304, nonce, fixture_tag, second) == 0, "one request at a time");

    // A match of an enrolment carries the tag and only that carries it.
    require(!deliver(live, event, result_frame(fixture_nonce, 1, Outcome::match)),
        "an enrolment's match without a tag is refused");
    HostProtocol enrolling(fixture_nonce);
    require(deliver(enrolling, event, golden.at("host-ready")), "READY");
    require(enrolling.enrol(10, 0x01020304, nonce, frame) == 1, "request 1");
    require(deliver(enrolling, event, result_frame(fixture_nonce, 1, Outcome::match, true)) &&
            event.kind == HostProtocol::Event::Kind::result && event.outcome == Outcome::match &&
            event.tag == fixture_tag && event.number == 1,
        "the match of an enrolment brings the tag");
    require(enrolling.outstanding() == 0, "the answer ends the request");
    require(!deliver(enrolling, event, result_frame(fixture_nonce, 1, Outcome::match, true)),
        "a second answer to the same request is refused");

    // An authentication's answer never has a tag, and numbers rise.
    HostProtocol authing(fixture_nonce);
    require(deliver(authing, event, golden.at("host-ready")), "READY");
    require(authing.auth(10, 0x01020304, nonce, fixture_tag, frame) == 1, "request 1");
    require(frame.size() == header_size + auth_payload_size,
        "an AUTH carries the user, template, nonce and tag");
    require(!deliver(authing, event, result_frame(fixture_nonce, 1, Outcome::match, true)),
        "an authentication's match with a tag is refused");
    HostProtocol authing2(fixture_nonce);
    require(deliver(authing2, event, golden.at("host-ready")), "READY");
    require(authing2.auth(10, 1, nonce, fixture_tag, frame) == 1, "request 1");
    require(deliver(authing2, event, result_frame(fixture_nonce, 1, Outcome::miss)) &&
            event.outcome == Outcome::miss && !event.tag.has_value(),
        "a miss");
    require(authing2.auth(10, 1, nonce, fixture_tag, frame) == 2, "the next request is number 2");
    require(!deliver(authing2, event, result_frame(fixture_nonce, 3, Outcome::miss)),
        "a number never sent is refused");

    // Another boot's nonce is refused.
    HostProtocol other(fixture_nonce);
    require(deliver(other, event, golden.at("host-ready")), "READY");
    require(other.auth(10, 1, nonce, fixture_tag, frame) == 1, "request 1");
    BootNonce wrong = fixture_nonce;
    wrong[15] ^= 1;
    require(!deliver(other, event, result_frame(wrong, 1, Outcome::miss)),
        "a RESULT with another boot's nonce is refused");
    HostProtocol wrong_ready(fixture_nonce);
    require(!deliver(wrong_ready, event, encode(Frame{Kind::ready, wrong, 0, {}})),
        "a READY with another nonce is refused");
}

void test_withdrawn_requests() {
    const Secret nonce = fixture_enrolment_nonce;
    HostProtocol protocol(fixture_nonce);
    HostProtocol::Event event;
    Bytes frame;
    require(deliver(protocol, event, encode(Frame{Kind::ready, fixture_nonce, 0, {}})), "READY");
    require(protocol.auth(10, 1, nonce, fixture_tag, frame) == 1, "request 1");
    Bytes cancel;
    require(!protocol.cancel(2, cancel), "only the outstanding request is withdrawn");
    require(protocol.cancel(1, cancel), "the outstanding request is withdrawn");
    require(cancel == encode(Frame{Kind::cancel, fixture_nonce, 1, {}}),
        "the CANCEL names the request");
    require(protocol.outstanding() == 0, "nothing is outstanding");
    require(!protocol.cancel(1, cancel), "a request is withdrawn once");

    require(protocol.auth(10, 1, nonce, fixture_tag, frame) == 2, "the next request is number 2");
    // The host answered request 1 before it saw the CANCEL: the late answer changes nothing.
    require(deliver(protocol, event, result_frame(fixture_nonce, 1, Outcome::match)) &&
            event.kind == HostProtocol::Event::Kind::none,
        "a late RESULT for a withdrawn request is ignored");
    require(protocol.outstanding() == 2, "request 2 is still outstanding");
    require(!deliver(protocol, event, result_frame(fixture_nonce, 1, Outcome::match)),
        "a second late RESULT for the same request is refused");
    require(deliver(protocol, event, result_frame(fixture_nonce, 2, Outcome::miss)) &&
            event.kind == HostProtocol::Event::Kind::result && event.number == 2,
        "the answer to request 2 is taken");

    // A late answer to a withdrawn enrolment has the shape of an enrolment's: a match carries its tag.
    HostProtocol enrolling(fixture_nonce);
    require(deliver(enrolling, event, encode(Frame{Kind::ready, fixture_nonce, 0, {}})), "READY");
    require(enrolling.enrol(10, 1, nonce, frame) == 1, "enrolment 1");
    require(enrolling.cancel(1, cancel), "withdrawn");
    require(!deliver(enrolling, event, result_frame(fixture_nonce, 1, Outcome::match)),
        "a late match of an enrolment without its tag is refused");
    HostProtocol enrolled(fixture_nonce);
    require(deliver(enrolled, event, encode(Frame{Kind::ready, fixture_nonce, 0, {}})), "READY");
    require(enrolled.enrol(10, 1, nonce, frame) == 1 && enrolled.cancel(1, cancel), "withdrawn");
    require(deliver(enrolled, event, result_frame(fixture_nonce, 1, Outcome::match, true)) &&
            event.kind == HostProtocol::Event::Kind::none,
        "a late match of an enrolment with its tag is ignored");
}
} // namespace

int main(int argc, char** argv) {
    require(argc == 2, "usage: biometric_wire_tests <biometric-golden-frames.txt>");
    require(port == 706 && wire_version == 1 && header_size == 28 && max_payload == 128,
        "the port and the frame limits are the wire's");
    const auto golden = read_fixture(argv[1]);
    test_guest_frames_are_the_goldens(golden);
    test_host_frames_are_read(golden);
    test_rejected_frames(golden);
    test_reader_edges();
    test_protocol(golden);
    test_withdrawn_requests();
    std::puts("biometric wire tests passed");
    return 0;
}
