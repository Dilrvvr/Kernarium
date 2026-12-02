// SPDX-License-Identifier: GPL-2.0-or-later
//
// The Bluetooth HAL's state machine (android/lineage-24/overlay/bluetooth/
// hal_core.hpp) against a host stream that closes, stalls, answers late or not
// at all: what it writes to the host, and what it asks its owner to do.
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include "bounded_write.hpp"
#include "client_binding.hpp"
#include "hal_core.hpp"
#include "require.hpp"

using namespace andarium::bluetooth;
using uml::testing::require;
using Bytes = std::vector<uint8_t>;
using Kind = Action::Kind;

namespace {
// The host's end: it keeps what the HAL writes, and reads it as the host does (the reader of the guest's
// stream is the rules the host closes the stream by), so that whatever the HAL does, it never writes a frame the
// host would close the stream on.
struct FakeWriter final : HostWriter {
    std::vector<Bytes> frames;
    bool accept = true;
    FrameReader host_reader{Direction::from_guest};
    FakeWriter() { require(host_reader.feed(hello(), [](const Frame&) {}), "the hello"); }
    bool write(std::span<const uint8_t> frame) override {
        if (!accept) return false;
        std::size_t seen = 0;
        require(host_reader.feed(frame, [&](const Frame&) { ++seen; }) && seen == 1,
                "the host reads every frame the HAL writes, as exactly one frame");
        frames.emplace_back(frame.begin(), frame.end());
        return true;
    }
};

const Bytes open_frame{0x80, 0x01, 0x00};
const Bytes ready_packet{0x02, 0x00};
const Bytes closed_frame{0x80, 0x03, 0x00};

std::vector<Kind> kinds(const Actions& actions) {
    std::vector<Kind> all;
    for (const auto& action : actions) all.push_back(action.kind);
    return all;
}

struct Rig {
    FakeWriter writer;
    HalCore core{writer};
    Actions out;
    Millis now = 1000;
    ClientId client = 0;  // the id the last initialize was given
    InitStatus init() {
        const auto status = core.initialize(now, out, client + 1);
        if (status == InitStatus::success) ++client;
        return status;
    }

    void clear() { out.clear(); }
    void connect() {  // the host's stream comes up, and its hello is read
        core.stream_accepted(now);
        core.host_hello(now, out);
    }
    void ready() {
        const Frame frame{FrameType::control, ready_packet};
        core.host_frame(frame, now, out);
    }
    // A stack opened over a stream that is up, READY answered.
    void opened() {
        connect();
        require(core.initialize(now, out) == InitStatus::success, "initialize");
        ready();
        clear();
        writer.frames.clear();
    }
};

// -- the open handshake, in both orders
void check_handshake() {
    {  // the stack first, the stream later
        Rig rig;
        require(rig.core.initialize(rig.now, rig.out) == InitStatus::success, "initialize succeeds");
        require(rig.core.client() == HalCore::Client::opening && rig.core.stream() == HalCore::Stream::none,
                "opening, no stream");
        require(rig.out.empty() && rig.writer.frames.empty(), "nothing is written before there is a stream");
        require(rig.core.deadline() == rig.now + ready_timeout, "READY is awaited for ready_timeout");
        rig.core.stream_accepted(rig.now + 10);
        require(rig.core.stream() == HalCore::Stream::greeting, "greeting");
        require(rig.writer.frames.empty(), "OPEN waits for the host's hello");
        require(rig.core.deadline() == rig.now + 10 + hello_timeout, "the hello is awaited for 5 s");
        rig.core.host_hello(rig.now, rig.out);
        require(rig.core.stream() == HalCore::Stream::up && rig.writer.frames == std::vector<Bytes>{open_frame},
                "the hello brings OPEN");
        require(rig.out.empty() && rig.core.client() == HalCore::Client::opening, "still opening");
        rig.ready();
        require(rig.core.client() == HalCore::Client::open, "READY opens the stack");
        require(kinds(rig.out) == std::vector<Kind>{Kind::init_complete} && rig.out[0].status == InitStatus::success,
                "initializationComplete(SUCCESS)");
        require(!rig.core.deadline(), "no deadline once open");
    }
    {  // the stream first: initialize writes OPEN at once
        Rig rig;
        rig.connect();
        require(rig.writer.frames.empty(), "a stream alone writes nothing");
        require(!rig.core.deadline(), "no deadline with an up stream and no stack");
        require(rig.core.initialize(rig.now, rig.out) == InitStatus::success, "initialize");
        require(rig.writer.frames == std::vector<Bytes>{open_frame}, "OPEN at once");
        rig.ready();
        require(kinds(rig.out) == std::vector<Kind>{Kind::init_complete}, "complete");
    }
    {  // a second initialize is refused, whether opening or open, and changes nothing
        Rig rig;
        rig.connect();
        rig.core.initialize(rig.now, rig.out);
        require(rig.core.initialize(rig.now, rig.out) == InitStatus::already_initialized, "refused while opening");
        require(rig.writer.frames.size() == 1, "no second OPEN");
        rig.ready();
        require(rig.core.initialize(rig.now, rig.out) == InitStatus::already_initialized, "refused while open");
        require(rig.writer.frames.size() == 1 && rig.core.client() == HalCore::Client::open, "state unchanged");
    }
    {  // hello is ignored outside the greeting
        Rig rig;
        rig.core.host_hello(rig.now, rig.out);
        require(rig.core.stream() == HalCore::Stream::none, "no stream from a stray hello");
        rig.connect();
        rig.core.host_hello(rig.now, rig.out);
        require(rig.core.stream() == HalCore::Stream::up && rig.out.empty(), "a second hello changes nothing");
    }
}

// -- the stack's packets
void check_stack_packets() {
    Rig rig;
    rig.connect();
    // before the stack is open, a command is dropped
    rig.core.command_from_stack(Bytes{0x03, 0x0c, 0x00}, rig.out);
    rig.core.acl_from_stack(Bytes{0x01, 0x20, 0x00, 0x00}, rig.out);
    require(rig.writer.frames.empty() && rig.core.counters().dropped_from_stack == 2, "dropped before open");
    rig.core.initialize(rig.now, rig.out);
    rig.core.command_from_stack(Bytes{0x03, 0x0c, 0x00}, rig.out);
    require(rig.writer.frames.size() == 1 && rig.core.counters().dropped_from_stack == 3, "dropped while opening");
    rig.ready();
    rig.writer.frames.clear();
    rig.clear();

    rig.core.command_from_stack(Bytes{0x03, 0x0c, 0x00}, rig.out);
    rig.core.acl_from_stack(Bytes{0x01, 0x20, 0x01, 0x00, 0xaa}, rig.out);
    require(rig.writer.frames == (std::vector<Bytes>{{0x01, 0x03, 0x0c, 0x00}, {0x02, 0x01, 0x20, 0x01, 0x00, 0xaa}}),
            "an open stack's packets are framed, in order");
    require(rig.out.empty(), "writing asks for nothing");
    // a packet whose own length field is wrong is dropped, not written
    rig.core.command_from_stack(Bytes{0x03, 0x0c, 0x05}, rig.out);
    rig.core.command_from_stack(Bytes{}, rig.out);
    rig.core.acl_from_stack(Bytes{0x01, 0x20, 0x09, 0x00}, rig.out);
    Bytes long_acl(4 + 252);
    long_acl[2] = 252;
    rig.core.acl_from_stack(long_acl, rig.out);
    require(rig.writer.frames.size() == 2 && rig.core.counters().dropped_from_stack == 3 + 4, "bad packets dropped");
    require(rig.core.client() == HalCore::Client::open && rig.core.stream() == HalCore::Stream::up,
            "a bad packet from the stack does not end the link");
}

// -- the host's packets
void check_host_packets() {
    Rig rig;
    rig.connect();
    const Bytes event{0x0e, 0x04, 0x01, 0x03, 0x0c, 0x00};
    const Bytes acl{0x01, 0x20, 0x02, 0x00, 0x04, 0x05};
    const auto deliver = [&](FrameType type, const Bytes& packet) {
        rig.core.host_frame(Frame{type, packet}, rig.now, rig.out);
    };
    deliver(FrameType::event, event);
    deliver(FrameType::acl, acl);
    require(rig.out.empty() && rig.core.counters().dropped_from_host == 2, "dropped while no stack is open");
    rig.core.initialize(rig.now, rig.out);
    deliver(FrameType::event, event);
    require(rig.out.empty() && rig.core.counters().dropped_from_host == 3, "dropped while the stack is opening");
    rig.ready();
    rig.clear();
    deliver(FrameType::event, event);
    deliver(FrameType::acl, acl);
    deliver(FrameType::event, event);
    require(kinds(rig.out) == std::vector<Kind>{Kind::event_to_stack, Kind::acl_to_stack, Kind::event_to_stack},
            "delivered in order");
    require(rig.out[0].packet == event && rig.out[1].packet == acl && rig.out[2].packet == event, "with their bytes");
    rig.clear();
    // a control frame of another kind is skipped, a command from the host is ignored, an extra READY counted
    rig.core.host_frame(Frame{FrameType::control, Bytes{0x7f, 0x01, 0x00}}, rig.now, rig.out);
    rig.core.host_frame(Frame{FrameType::control, Bytes{0x03, 0x00}}, rig.now, rig.out);
    rig.core.host_frame(Frame{FrameType::command, Bytes{0x03, 0x0c, 0x00}}, rig.now, rig.out);
    require(rig.out.empty() && rig.core.client() == HalCore::Client::open, "skipped");
    require(rig.core.counters().unexpected_ready == 0, "none unexpected yet");
    rig.ready();
    require(rig.out.empty() && rig.core.counters().unexpected_ready == 1, "a READY nobody asked for is counted");
    require(rig.core.client() == HalCore::Client::open, "and changes nothing");
}

// -- the deadlines
void check_deadlines() {
    {  // READY never comes: the stack is told, and the host stream ends so that the next OPEN is counted afresh
        Rig rig;
        rig.connect();
        rig.core.initialize(rig.now, rig.out, 7);
        const auto stream = rig.core.stream_id();
        rig.writer.frames.clear();
        rig.core.tick(rig.now + ready_timeout - 1, rig.out);
        require(rig.out.empty() && rig.core.client() == HalCore::Client::opening, "one millisecond short waits");
        rig.core.tick(rig.now + ready_timeout, rig.out);
        require(kinds(rig.out) == (std::vector<Kind>{Kind::init_complete, Kind::drop_stream}) &&
                    rig.out[0].status == InitStatus::hardware_initialization_error,
                "the deadline is a hardware initialization error and ends the stream");
        require(rig.out[0].client == 7 && rig.out[1].stream == stream, "for that stack and that stream");
        require(rig.writer.frames == std::vector<Bytes>{closed_frame}, "the host is told CLOSED");
        require(rig.core.client() == HalCore::Client::closed && !rig.core.deadline(), "closed, no deadline");
        require(rig.core.stream() == HalCore::Stream::none, "no stream: the next OPEN is on a new one");
    }
    {  // there is no host at all: the stack is told, no frame is written, the stream is not made up
        Rig rig;
        rig.core.initialize(rig.now, rig.out);
        rig.core.tick(rig.now + ready_timeout, rig.out);
        require(kinds(rig.out) == std::vector<Kind>{Kind::init_complete} &&
                    rig.out[0].status == InitStatus::hardware_initialization_error,
                "no host: error");
        require(rig.writer.frames.empty() && rig.core.client() == HalCore::Client::closed, "nothing written");
    }
    {  // the host's hello never comes: the stream is dropped, and the stack that waits for it is ended
        Rig rig;
        rig.core.initialize(rig.now, rig.out);
        rig.core.stream_accepted(rig.now);
        rig.core.tick(rig.now + hello_timeout - 1, rig.out);
        require(rig.out.empty(), "4.999 s waits");
        rig.core.tick(rig.now + hello_timeout, rig.out);
        require(kinds(rig.out) == std::vector<Kind>{Kind::drop_stream, Kind::exit_process}, "5 s ends the stream");
        require(rig.core.stream() == HalCore::Stream::none && rig.core.client() == HalCore::Client::closed,
                "no stream, no stack");
        require(!rig.core.deadline(), "no deadline");
    }
    {  // the same with no stack: the stream is dropped and the HAL goes on
        Rig rig;
        rig.core.stream_accepted(rig.now);
        rig.core.tick(rig.now + hello_timeout, rig.out);
        require(kinds(rig.out) == std::vector<Kind>{Kind::drop_stream}, "no exit with no stack");
        rig.core.stream_accepted(rig.now + 9000);  // the next host is welcome
        require(rig.core.stream() == HalCore::Stream::greeting, "listening again");
    }
    {  // the nearest deadline is reported; when both are past the hello's wins
        Rig rig;
        rig.core.initialize(rig.now, rig.out);
        rig.core.stream_accepted(rig.now + 100);
        require(rig.core.deadline() == rig.now + 100 + hello_timeout, "the hello comes first");
        rig.core.tick(rig.now + 100 + ready_timeout, rig.out);
        require(kinds(rig.out) == std::vector<Kind>{Kind::drop_stream, Kind::exit_process}, "the hello's deadline wins");
    }
}

// -- close and death of the stack
void check_close() {
    {
        Rig rig;
        rig.opened();
        rig.core.close(rig.out);
        require(rig.writer.frames == std::vector<Bytes>{closed_frame} && rig.out.empty(), "CLOSED to the host");
        require(rig.core.client() == HalCore::Client::closed && rig.core.stream() == HalCore::Stream::up,
                "closed; the stream stays for the next stack");
        rig.core.close(rig.out);
        require(rig.writer.frames.size() == 1, "a second close writes nothing");
        rig.core.command_from_stack(Bytes{0x03, 0x0c, 0x00}, rig.out);
        rig.core.host_frame(Frame{FrameType::event, Bytes{0x3e, 0x00}}, rig.now, rig.out);
        require(rig.writer.frames.size() == 1 && rig.out.empty(), "nothing flows after close");
        // the next stack opens on the same stream
        require(rig.core.initialize(rig.now, rig.out) == InitStatus::success, "initialize again");
        require(rig.writer.frames.size() == 2 && rig.writer.frames[1] == open_frame, "a new OPEN");
        rig.ready();
        require(rig.core.client() == HalCore::Client::open, "open again");
    }
    {  // the stack dies: the host hears CLOSED and the HAL stays
        Rig rig;
        rig.opened();
        rig.core.client_died(rig.out);
        require(rig.writer.frames == std::vector<Bytes>{closed_frame} && rig.out.empty(), "death is a close");
        require(rig.core.client() == HalCore::Client::closed, "closed");
    }
    {  // close while opening and no OPEN sent: nothing to say
        Rig rig;
        rig.core.initialize(rig.now, rig.out);
        rig.core.close(rig.out);
        require(rig.writer.frames.empty() && !rig.core.deadline(), "nothing written, no deadline");
    }
    {  // close while opening, OPEN sent: CLOSED follows; both READYs the host owes are absorbed in order
        Rig rig;
        rig.connect();
        rig.core.initialize(rig.now, rig.out);
        rig.core.close(rig.out);
        require(rig.writer.frames == (std::vector<Bytes>{open_frame, closed_frame}), "OPEN then CLOSED");
        rig.core.initialize(rig.now, rig.out);
        require(rig.writer.frames.size() == 3 && rig.writer.frames[2] == open_frame, "a second OPEN");
        rig.ready();
        require(rig.core.client() == HalCore::Client::opening && rig.out.empty(),
                "the first READY answers the first OPEN");
        rig.ready();
        require(rig.core.client() == HalCore::Client::open && kinds(rig.out) == std::vector<Kind>{Kind::init_complete},
                "the second opens");
        rig.ready();
        require(rig.core.counters().unexpected_ready == 1, "a third is unexpected");
    }
}

// -- the stream ends, or a write does not go
void check_stream_loss() {
    {  // with a stack open the HAL exits
        Rig rig;
        rig.opened();
        rig.core.stream_lost(rig.out);
        require(kinds(rig.out) == std::vector<Kind>{Kind::drop_stream, Kind::exit_process}, "drop and exit");
        require(rig.core.stream() == HalCore::Stream::none && rig.core.client() == HalCore::Client::closed &&
                    !rig.core.deadline(),
                "no stream, no stack, no deadline");
        rig.clear();
        rig.core.stream_lost(rig.out);
        require(rig.out.empty(), "a second loss says nothing");
    }
    {  // with a stack opening, too
        Rig rig;
        rig.core.initialize(rig.now, rig.out);
        rig.core.stream_accepted(rig.now);
        rig.core.stream_lost(rig.out);
        require(kinds(rig.out) == std::vector<Kind>{Kind::drop_stream, Kind::exit_process}, "opening: exit");
    }
    {  // with no stack the HAL listens again
        Rig rig;
        rig.connect();
        rig.core.stream_lost(rig.out);
        require(kinds(rig.out) == std::vector<Kind>{Kind::drop_stream}, "drop only");
        rig.clear();
        rig.connect();
        require(rig.core.stream() == HalCore::Stream::up, "a new host");
        require(rig.core.initialize(rig.now, rig.out) == InitStatus::success && rig.writer.frames.back() == open_frame,
                "and a new stack");
    }
    {  // a reconnect forgets the last stream's unanswered OPEN
        Rig rig;
        rig.connect();
        rig.core.initialize(rig.now, rig.out);
        rig.core.close(rig.out);
        rig.core.stream_lost(rig.out);
        rig.clear();
        rig.connect();
        rig.ready();
        require(rig.core.counters().unexpected_ready == 1, "a READY on a new stream with no OPEN is unexpected");
    }
    {  // a write that fails is a lost link, whichever frame it was
        Rig rig;
        rig.opened();
        rig.writer.accept = false;
        rig.core.command_from_stack(Bytes{0x03, 0x0c, 0x00}, rig.out);
        require(kinds(rig.out) == std::vector<Kind>{Kind::drop_stream, Kind::exit_process}, "a command's write");
        rig.clear();
        rig.writer.accept = true;
        rig.core.command_from_stack(Bytes{0x03, 0x0c, 0x00}, rig.out);
        require(rig.out.empty() && rig.writer.frames.empty(), "a lost link writes nothing, the stack is gone");
    }
    {
        Rig rig;
        rig.opened();
        rig.writer.accept = false;
        rig.core.acl_from_stack(Bytes{0x01, 0x20, 0x00, 0x00}, rig.out);
        require(kinds(rig.out) == std::vector<Kind>{Kind::drop_stream, Kind::exit_process}, "an ACL write");
    }
    {  // OPEN not written
        Rig rig;
        rig.core.stream_accepted(rig.now);
        rig.core.host_hello(rig.now, rig.out);
        rig.writer.accept = false;
        rig.core.initialize(rig.now, rig.out);
        require(kinds(rig.out) == std::vector<Kind>{Kind::drop_stream, Kind::exit_process}, "OPEN's write");
        require(rig.core.client() == HalCore::Client::closed, "the stack is gone");
    }
    {  // CLOSED not written: the stack has left already, so the HAL only drops the stream
        Rig rig;
        rig.opened();
        rig.writer.accept = false;
        rig.core.close(rig.out);
        require(kinds(rig.out) == std::vector<Kind>{Kind::drop_stream}, "CLOSED's write");
        require(rig.core.client() == HalCore::Client::closed && rig.core.stream() == HalCore::Stream::none, "gone");
    }
}
// -- the READY deadline sits between what the host needs and what the stack waits
static_assert(ready_timeout >= 12000 && ready_timeout <= 20000, "READY: at least 9 s for a stream plus 3 s, at most 24 s less 4 s");
static_assert(ready_timeout > 9000 + 3000 && ready_timeout < 8000 * 3 - 4000, "READY against the stream's 9 s and the stack's 24 s");

// -- a READY that answers an OPEN that timed out is never taken for the answer to the next OPEN (a retry stayed one
// behind for ever when the host had left the first OPEN unanswered)
void check_late_ready_recovery() {
    Rig rig;
    for (int round = 0; round < 6; ++round) {
        rig.connect();
        rig.writer.frames.clear();
        rig.clear();
        require(rig.init() == InitStatus::success, "initialize");
        require(rig.writer.frames == std::vector<Bytes>{open_frame}, "OPEN on the new stream");
        // the host leaves this OPEN unanswered
        rig.now += ready_timeout;
        rig.core.tick(rig.now, rig.out);
        require(kinds(rig.out) == (std::vector<Kind>{Kind::init_complete, Kind::drop_stream}) &&
                    rig.out[0].status == InitStatus::hardware_initialization_error && rig.out[0].client == rig.client,
                "the stack is told, the stream ends");
        require(rig.core.stream() == HalCore::Stream::none, "no stream");
        rig.clear();
        // the host's answer, however late, is on a stream that is gone: it is nobody's
        rig.ready();
        require(rig.out.empty() && rig.core.client() == HalCore::Client::closed && rig.core.counters().unexpected_ready == 0,
                "a late READY of the old stream changes nothing");
    }
    // a host that answers each OPEN once now opens the stack at the first try
    rig.connect();
    rig.clear();
    require(rig.init() == InitStatus::success, "initialize");
    rig.ready();
    require(rig.core.client() == HalCore::Client::open && kinds(rig.out) == std::vector<Kind>{Kind::init_complete} &&
                rig.out[0].status == InitStatus::success && rig.out[0].client == rig.client,
            "one READY for the one OPEN of the new stream opens it");
}

// -- a host that answers no OPEN at all is bounded: the count never grows past max_unanswered_opens
void check_unanswered_opens_bounded() {
    Rig rig;
    rig.connect();
    for (uint32_t cycle = 0; cycle < max_unanswered_opens; ++cycle) {
        require(rig.init() == InitStatus::success, "initialize");
        rig.core.close(rig.out);
    }
    require(rig.core.stream() == HalCore::Stream::up && rig.writer.frames.size() == 2 * max_unanswered_opens &&
                rig.out.empty(),
            "OPEN and CLOSED for each cycle");
    require(rig.init() == InitStatus::success, "the next initialize is taken");
    require(kinds(rig.out) == (std::vector<Kind>{Kind::drop_stream, Kind::exit_process}),
            "but a host that has left 16 OPENs unanswered is not answering: the stream ends, with a stack opening the HAL exits");
    require(rig.core.stream() == HalCore::Stream::none && rig.core.client() == HalCore::Client::closed, "nothing left");
    rig.clear();
    rig.connect();
    require(rig.init() == InitStatus::success && rig.writer.frames.back() == open_frame, "a new stream counts afresh");
}

// -- a deadline governs the frame or the hello that comes after it, whatever the timer has done
void check_deadlines_at_transitions() {
    {  // the hello's last byte arrives at the deadline, before any tick
        Rig rig;
        rig.core.stream_accepted(rig.now);
        rig.core.host_hello(rig.now + hello_timeout, rig.out);
        require(kinds(rig.out) == std::vector<Kind>{Kind::drop_stream} && rig.core.stream() == HalCore::Stream::none,
                "a hello after its deadline is a timeout");
    }
    {  // one millisecond earlier it is the hello
        Rig rig;
        rig.core.stream_accepted(rig.now);
        rig.core.host_hello(rig.now + hello_timeout - 1, rig.out);
        require(rig.out.empty() && rig.core.stream() == HalCore::Stream::up, "a hello in time");
    }
    {  // a stack opening on the stream whose late hello it waits for: the HAL exits
        Rig rig;
        rig.core.initialize(rig.now, rig.out, 3);
        rig.core.stream_accepted(rig.now);
        rig.core.host_hello(rig.now + hello_timeout, rig.out);
        require(kinds(rig.out) == (std::vector<Kind>{Kind::drop_stream, Kind::exit_process}), "late hello, stack opening");
        require(rig.writer.frames.empty(), "no OPEN went to a host that never said hello in time");
    }
    {  // READY at the deadline is not the answer: it is read before the tick has run
        Rig rig;
        rig.connect();
        rig.init();
        rig.now += ready_timeout;
        rig.ready();
        require(kinds(rig.out) == (std::vector<Kind>{Kind::init_complete, Kind::drop_stream}) &&
                    rig.out[0].status == InitStatus::hardware_initialization_error,
                "a READY after its deadline is a timeout");
        require(rig.core.client() == HalCore::Client::closed && rig.core.stream() == HalCore::Stream::none, "closed");
    }
    {  // one millisecond earlier it is the answer
        Rig rig;
        rig.connect();
        rig.init();
        rig.now += ready_timeout - 1;
        rig.ready();
        require(rig.core.client() == HalCore::Client::open && rig.out.size() == 1 &&
                    rig.out[0].status == InitStatus::success,
                "a READY in time");
    }
    {  // an event after the deadline of a stack that is open is delivered: the deadline is READY's alone
        Rig rig;
        rig.opened();
        rig.now += 10 * ready_timeout;
        rig.core.host_frame(Frame{FrameType::event, Bytes{0x0e, 0x04, 0x01, 0x03, 0x0c, 0x00}}, rig.now, rig.out);
        require(kinds(rig.out) == std::vector<Kind>{Kind::event_to_stack}, "an open stack hears the host at any time");
    }
}

// -- every action names the stack and the stream it is for
void check_action_ids() {
    {
        Rig rig;
        rig.connect();
        require(rig.core.initialize(rig.now, rig.out, 41) == InitStatus::success && rig.core.client_id() == 41, "id 41");
        rig.ready();
        require(rig.out.size() == 1 && rig.out[0].kind == Kind::init_complete && rig.out[0].client == 41, "completion for 41");
        rig.clear();
        rig.core.host_frame(Frame{FrameType::event, Bytes{0x0e, 0x04, 0x01, 0x03, 0x0c, 0x00}}, rig.now, rig.out);
        rig.core.host_frame(Frame{FrameType::acl, Bytes{0x01, 0x20, 0x01, 0x00, 0xaa}}, rig.now, rig.out);
        require(rig.out.size() == 2 && rig.out[0].client == 41 && rig.out[1].client == 41, "packets for 41");
        rig.core.close(rig.out);
        require(rig.core.client_id() == 0, "no client when closed");
        require(rig.core.initialize(rig.now, rig.out, 42) == InitStatus::success && rig.core.client_id() == 42, "id 42");
        // what was queued for 41 still says 41: the owner delivers it to 41 or to nobody, never to 42
        require(rig.out[0].client == 41 && rig.out[1].client == 41, "queued actions keep their client");
    }
    {  // a refused initialize records nothing
        Rig rig;
        rig.connect();
        rig.core.initialize(rig.now, rig.out, 5);
        require(rig.core.initialize(rig.now, rig.out, 6) == InitStatus::already_initialized && rig.core.client_id() == 5,
                "the recorded client stays");
    }
    {  // streams: the drop belongs to the stream that failed, and the next stream is another
        Rig rig;
        rig.opened();
        const auto first = rig.core.stream_id();
        rig.writer.accept = false;
        rig.core.command_from_stack(Bytes{0x03, 0x0c, 0x00}, rig.out);
        require(rig.out.size() == 2 && rig.out[0].kind == Kind::drop_stream && rig.out[0].stream == first, "drop of the first");
        rig.writer.accept = true;
        const auto second = rig.core.stream_accepted(rig.now);
        require(second != first && second == rig.core.stream_id(), "the next stream has another number");
        // the owner sees the first stream's drop only now: it names the first, which is not the second
        require(rig.out[0].stream != rig.core.stream_id(), "a deferred drop does not name the replacement");
        rig.clear();
        rig.core.stream_lost(rig.out);
        require(rig.out.size() == 1 && rig.out[0].stream == second, "and the second's own drop names it");
    }
}

// -- the link fails: the stack that waits is told, and the HAL ends
void check_link_failed() {
    {  // opening
        Rig rig;
        rig.connect();
        rig.core.initialize(rig.now, rig.out, 9);
        const auto stream = rig.core.stream_id();
        rig.clear();
        rig.core.link_failed(rig.out);
        require(kinds(rig.out) == (std::vector<Kind>{Kind::init_complete, Kind::drop_stream, Kind::exit_process}),
                "the stack is told, the stream dropped, the process ends");
        require(rig.out[0].status == InitStatus::unable_to_open_interface && rig.out[0].client == 9, "an error for that stack");
        require(rig.out[1].stream == stream, "for that stream");
        require(rig.core.client() == HalCore::Client::closed && rig.core.stream() == HalCore::Stream::none &&
                    !rig.core.deadline(),
                "nothing is left");
    }
    {  // open: the process ends and the stack hears of its HAL's death
        Rig rig;
        rig.opened();
        rig.core.link_failed(rig.out);
        require(kinds(rig.out) == (std::vector<Kind>{Kind::drop_stream, Kind::exit_process}), "open: drop and exit");
    }
    {  // nothing at all: the process still ends, since no thread would serve the next host
        Rig rig;
        rig.core.link_failed(rig.out);
        require(kinds(rig.out) == std::vector<Kind>{Kind::exit_process}, "exit");
    }
}

// -- the stack as the service object holds it: nothing reaches a later stack
struct Probe {
    int completions = 0;
    int events = 0;
};

void check_client_binding() {
    using Binding = ClientBinding<Probe>;
    const auto a = std::make_shared<Probe>();
    const auto b = std::make_shared<Probe>();
    {  // a completion queued for A, A closes, B initializes: B hears nothing and stays recorded
        Binding binding;
        require(binding.bind(1, a) && binding.bound(), "A is recorded");
        require(!binding.bind(2, b), "B is not recorded while A is");
        const auto [closed_id, closed] = binding.release_any();
        require(closed_id == 1 && closed == a && !binding.bound(), "A closed");
        require(binding.bind(2, b), "B is recorded");
        require(binding.callback(1) == nullptr, "A's completion finds nobody: not B");
        require(binding.release(1) == nullptr && binding.callback(2) == b && binding.bound(),
                "and A's failure does not forget B");
    }
    {  // a death notice that arrives late for A while B is recorded
        Binding binding;
        binding.bind(1, a);
        binding.release_any();
        binding.bind(2, b);
        require(binding.release(1) == nullptr && binding.callback(2) == b, "A's death does not close B");
        require(binding.release(2) == b && !binding.bound(), "B's own does");
    }
    {  // the leftover frames of one read, queued for A, after A closed and before B opens
        Binding binding;
        binding.bind(1, a);
        binding.release(1);
        require(binding.callback(1) == nullptr, "no stack, no delivery");
    }
    {  // the stack's own: delivery goes to it, and a release for it empties the record
        Binding binding;
        binding.bind(7, a);
        require(binding.callback(7) == a && binding.callback(8) == nullptr && binding.callback(0) == nullptr, "only 7");
        require(binding.release(7) == a && binding.release(7) == nullptr, "released once");
    }
}

// -- a frame to the host goes whole by its deadline or not at all, whatever the descriptor does
void check_bounded_write() {
    const Bytes frame{0x01, 0x03, 0x0c, 0x00, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff};
    {  // whole in one send
        int64_t now = 0;
        std::size_t sent = 0;
        require(write_bounded(
                    frame, write_timeout,
                    [&](const uint8_t*, std::size_t size) -> ssize_t { sent += size; return ssize_t(size); },
                    [](int64_t) {}, [&] { return now; }),
                "whole");
        require(sent == frame.size(), "all of it");
    }
    {  // one byte per send, each costing 300 ms: the deadline ends it, not the end of the frame
        int64_t now = 0;
        int calls = 0;
        require(!write_bounded(
                    frame, write_timeout,
                    [&](const uint8_t*, std::size_t) -> ssize_t { ++calls; now += 300; return 1; },
                    [](int64_t) {}, [&] { return now; }),
                "a trickle past the deadline is a failure");
        require(calls == 4, "four sends fit in the second");
    }
    {  // interrupted for ever: the clock still ends it
        int64_t now = 0;
        int calls = 0;
        require(!write_bounded(
                    frame, write_timeout,
                    [&](const uint8_t*, std::size_t) -> ssize_t { ++calls; now += 10; errno = EINTR; return -1; },
                    [](int64_t) {}, [&] { return now; }),
                "EINTR for ever fails");
        require(calls == 100, "at the deadline");
    }
    {  // a full buffer that drains: the wait is given the time left
        int64_t now = 0;
        int calls = 0;
        int64_t waited = -1;
        require(write_bounded(
                    frame, write_timeout,
                    [&](const uint8_t*, std::size_t size) -> ssize_t {
                        if (calls++ == 0) { errno = EAGAIN; return -1; }
                        return ssize_t(size);
                    },
                    [&](int64_t milliseconds) { waited = milliseconds; now += 250; }, [&] { return now; }),
                "a buffer that drains");
        require(waited == write_timeout, "the whole second is the longest wait");
    }
    {  // a full buffer that never drains
        int64_t now = 0;
        require(!write_bounded(
                    frame, write_timeout,
                    [&](const uint8_t*, std::size_t) -> ssize_t { errno = EAGAIN; return -1; },
                    [&](int64_t milliseconds) { now += milliseconds; }, [&] { return now; }),
                "EAGAIN to the deadline fails");
    }
    {  // the final send is what crosses the deadline: the frame went whole, but not within the second, so the stream is
       // retired (the host has read a frame it was not given in time); a send that ends exactly on it is in time
        int64_t now = 0;
        require(!write_bounded(
                    frame, write_timeout,
                    [&](const uint8_t*, std::size_t size) -> ssize_t { now += write_timeout + 1; return ssize_t(size); },
                    [](int64_t) {}, [&] { return now; }),
                "a last send that returns after the deadline is a failure");
        now = 0;
        require(write_bounded(
                    frame, write_timeout,
                    [&](const uint8_t*, std::size_t size) -> ssize_t { now += write_timeout; return ssize_t(size); },
                    [](int64_t) {}, [&] { return now; }),
                "a last send that ends on the deadline is in time");
        now = 0;
        int calls = 0;
        require(!write_bounded(
                    frame, write_timeout,
                    [&](const uint8_t*, std::size_t size) -> ssize_t {
                        if (calls++ == 0) { now += 900; return 4; }
                        now += 200;
                        return ssize_t(size);
                    },
                    [](int64_t) {}, [&] { return now; }),
                "a partial send then a last one past the deadline is a failure");
    }
    {  // a send that would block after the deadline finishes at once: it is not given another second to poll
        int64_t now = 0;
        int waits = 0;
        require(!write_bounded(
                    frame, write_timeout,
                    [&](const uint8_t*, std::size_t) -> ssize_t { now += write_timeout + 1; errno = EAGAIN; return -1; },
                    [&](int64_t) { ++waits; }, [&] { return now; }),
                "EAGAIN after the deadline fails");
        require(waits == 0, "and waits for nothing");
    }
    {  // the poll budget is what is left when the wait begins, not what was left before the send
        int64_t now = 0;
        int calls = 0;
        int64_t waited = -1;
        require(write_bounded(
                    frame, write_timeout,
                    [&](const uint8_t*, std::size_t size) -> ssize_t {
                        if (calls++ == 0) { now += 400; errno = EAGAIN; return -1; }
                        return ssize_t(size);
                    },
                    [&](int64_t milliseconds) { waited = milliseconds; now += 100; }, [&] { return now; }),
                "a buffer that drains after a slow attempt");
        require(waited == write_timeout - 400, "the wait is given the time left after the attempt");
    }
    {  // an error, and a send that takes nothing
        int64_t now = 0;
        require(!write_bounded(
                    frame, write_timeout, [&](const uint8_t*, std::size_t) -> ssize_t { errno = EPIPE; return -1; },
                    [](int64_t) {}, [&] { return now; }),
                "a broken stream");
        require(!write_bounded(
                    frame, write_timeout, [&](const uint8_t*, std::size_t) -> ssize_t { return 0; }, [](int64_t) {},
                    [&] { return now; }),
                "a send of nothing");
    }
}

// -- random walks: every call, in any order, with failing writes
// The invariants hold after each step whatever came before: an open stack is on an up stream, the HAL exits only
// with a stack that was open or opening, one initialize is completed at most once and only by a READY, a closed
// stack has no deadline of its own, and every frame written is one the host reads (FakeWriter).
void check_random_walks() {
    for (uint64_t seed = 1; seed <= 60; ++seed) {
        Rig rig;
        uint64_t state = seed * 0x9e3779b97f4a7c15ULL;
        const auto next = [&] {
            state ^= state << 13;
            state ^= state >> 7;
            state ^= state << 17;
            return state;
        };
        const Bytes command{0x03, 0x0c, 0x00};
        const Bytes acl_packet{0x01, 0x20, 0x01, 0x00, 0xaa};
        const Bytes event{0x0e, 0x04, 0x01, 0x03, 0x0c, 0x00};
        uint32_t completed = 0;  // completions since the stack last opened
        StreamId stream_now = 0;  // the stream the owner accepted last
        for (int step = 0; step < 3000; ++step) {
            rig.out.clear();
            const auto client_before = rig.core.client();
            bool initialized = false;  // the step opened a stack
            switch (next() % 15) {
                case 0:
                    if (rig.init() == InitStatus::success) completed = 0, initialized = true;
                    break;
                case 1: rig.core.close(rig.out); break;
                case 2: rig.core.client_died(rig.out); break;
                case 3: rig.core.command_from_stack(command, rig.out); break;
                case 4: rig.core.acl_from_stack(acl_packet, rig.out); break;
                case 5:
                    // the owner accepts a host only when no stream is live
                    if (rig.core.stream() == HalCore::Stream::none) {
                        stream_now = rig.core.stream_accepted(rig.now);
                        rig.writer.accept = (next() % 8) != 0;
                    }
                    break;
                case 6: rig.core.host_hello(rig.now, rig.out); break;
                case 7: rig.ready(); break;
                case 8: rig.core.host_frame(Frame{FrameType::event, event}, rig.now, rig.out); break;
                case 9: rig.core.host_frame(Frame{FrameType::acl, acl_packet}, rig.now, rig.out); break;
                case 10: rig.core.stream_lost(rig.out); break;
                case 11: rig.now += Millis(next() % 12000); rig.core.tick(rig.now, rig.out); break;
                case 12: rig.writer.accept = !rig.writer.accept; break;
                case 13: rig.core.host_frame(Frame{FrameType::control, Bytes{0x7f, 0x00}}, rig.now, rig.out); break;
                case 14: rig.now += Millis(next() % 40000); rig.core.tick(rig.now, rig.out); break;
            }
            std::size_t exits = 0, completes = 0;
            for (const auto& action : rig.out) {
                exits += action.kind == Kind::exit_process;
                // every action names the stack and the stream it is for: the latest ones, since the core holds one of each
                if (action.kind == Kind::init_complete || action.kind == Kind::event_to_stack || action.kind == Kind::acl_to_stack) {
                    require(action.client == rig.client, "an action names its client");
                }
                if (action.kind == Kind::drop_stream) require(action.stream == stream_now, "a drop names its stream");
                if (action.kind == Kind::init_complete) {
                    ++completes;
                    if (action.status == InitStatus::success) {
                        require(client_before == HalCore::Client::opening && rig.core.client() == HalCore::Client::open,
                                "success completes an opening stack, and opens it");
                    } else {
                        require(client_before == HalCore::Client::opening && rig.core.client() == HalCore::Client::closed,
                                "an error completes an opening stack, and leaves none");
                    }
                }
            }
            require(exits <= 1 && completes <= 1, "one exit and one completion at most per step");
            if (exits) {
                require((client_before != HalCore::Client::closed || initialized) &&
                            rig.core.client() == HalCore::Client::closed,
                        "the HAL exits only for a stack that was there, and leaves none");
            }
            completed += uint32_t(completes);
            require(completed <= 1, "an initialize is completed once");
            if (rig.core.client() == HalCore::Client::open) {
                require(rig.core.stream() == HalCore::Stream::up, "an open stack is on an up stream");
                require(!rig.core.deadline(), "an open stack waits for nothing");
            }
            if (rig.core.client() == HalCore::Client::opening) require(rig.core.deadline().has_value(), "an opening stack has its deadline");
            if (rig.core.stream() == HalCore::Stream::greeting) require(rig.core.deadline().has_value(), "a greeting stream has its deadline");
            if (rig.core.stream() == HalCore::Stream::none && rig.core.client() == HalCore::Client::closed) {
                require(!rig.core.deadline(), "nothing to wait for");
            }
        }
    }
}
}  // namespace

int main() {
    check_handshake();
    check_stack_packets();
    check_host_packets();
    check_deadlines();
    check_close();
    check_stream_loss();
    check_late_ready_recovery();
    check_unanswered_opens_bounded();
    check_deadlines_at_transitions();
    check_action_ids();
    check_link_failed();
    check_client_binding();
    check_bounded_write();
    check_random_walks();
    std::puts("bluetooth core: ok");
    return 0;
}
