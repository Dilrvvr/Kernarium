// SPDX-License-Identifier: Apache-2.0
//
// The state machine of the Bluetooth HAL, with no Android dependency: what the
// stack's calls (initialize, close, the packets it sends) and the host stream's
// events (it came up, the host's hello, READY, frames, it went away) do to each
// other. It is driven from several threads by one owner that holds one mutex
// around every call, and it never calls out while it is called: it writes to
// the host stream through the HostWriter it was given, and asks for everything
// else (a call into the stack, closing the stream, ending the process) through
// the Actions it appends to a list, which the owner carries out after it has
// let go of its mutex, so that no call into another process holds a lock.
//
// Every action belongs to the stack opening (the client, named by the id the
// owner gave initialize) or to the host stream (named by the id the core gave
// it) that caused it, and the owner carries it out only for that one: an
// action that was queued for a client that has closed since, or for a stream
// that has been replaced, reaches neither the next client nor the next stream.
//
// The rules (the wire is bluetooth_wire.hpp):
//  - initialize records the stack as opening. When the host's hello is in, the
//    HAL sends OPEN, and when the host answers READY the stack is told
//    initialization is complete. ready_timeout without READY is a hardware
//    initialization error, and ends the host stream: the host answers every OPEN
//    with one READY, in order, and an OPEN it left unanswered cannot be told
//    from one it answers late, so the next OPEN goes out on a new stream, whose
//    count of unanswered OPENs starts at zero. A second initialize while one is
//    open is refused.
//  - close, or the death of the stack, sends CLOSED and forgets the stack.
//  - the stack's commands and ACL data go to the host only while the stack is
//    open (READY seen); until then they are dropped, as are the host's
//    packets while no stack is open.
//  - a host that goes away (the stream ends, a write does not go whole, a hello
//    or frame is wrong or late) leaves the HAL with no stream. If a stack is
//    open or opening the HAL exits: the stack's own death handling then restarts
//    Bluetooth, the one way to bring the stack and the controller's fresh state
//    together again. With no stack the HAL goes back to listening.
//  - a deadline is checked when the frame or hello it governs is taken in, not
//    only when the owner's timer ticks: a reply that comes after its deadline is
//    a timeout.
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "bluetooth_wire.hpp"

namespace andarium::bluetooth {
// The statuses of IBluetoothHciCallbacks' initializationComplete, in the
// AIDL's order.
enum class InitStatus : uint8_t {
    success,
    already_initialized,
    unable_to_open_interface,
    hardware_initialization_error,
    unknown,
};

// One initialize of the stack, numbered by the owner (0 is no client), and one
// accepted host stream, numbered by the core (0 is no stream).
using ClientId = uint64_t;
using StreamId = uint64_t;

// Times are milliseconds on a monotonic clock.
using Millis = int64_t;
// The host's hello must follow ours within this.
constexpr Millis hello_timeout = 5000;
// READY must follow OPEN within this, counted from initialize. The host
// answers READY as soon as it has parsed OPEN, but the host stream may have to
// be made first: after a loss it is back within 9 s (the host's reconnect
// backoff is 8 s at most, and a connect takes 1 s). The stack gives up on its
// HAL, and aborts, after 8 s times ro.hw_timeout_multiplier (the launcher
// passes 3 from six vCPUs and 5 below: 24 s or 40 s), and a status other than
// success aborts it as well, so this only decides which message comes first.
// It is below the shortest of those waits by more than the margin the HAL's
// own timer needs, and above the stream's 9 s by a margin as well.
constexpr Millis ready_timeout = 16000;
// A write to the host that has not gone whole after this is a lost link.
constexpr Millis write_timeout = 1000;
// A host that has left this many OPENs unanswered is not answering at all.
constexpr uint32_t max_unanswered_opens = 16;

struct Action {
    enum class Kind : uint8_t {
        init_complete,  // initializationComplete(status) to the stack
        event_to_stack,
        acl_to_stack,
        drop_stream,    // shut the host stream down
        exit_process,   // the HAL cannot go on: a stack is open and the host is gone, or the link failed
    };
    Kind kind;
    InitStatus status;
    std::vector<uint8_t> packet;
    // init_complete, event_to_stack and acl_to_stack: the client they are for.
    ClientId client = 0;
    // drop_stream: the stream to end.
    StreamId stream = 0;

    explicit Action(Kind action, InitStatus action_status = InitStatus::success,
                    std::span<const uint8_t> bytes = {})
        : kind(action), status(action_status), packet(bytes.begin(), bytes.end()) {}
};
using Actions = std::vector<Action>;

class HostWriter {
public:
    virtual ~HostWriter() = default;
    // Writes one whole frame to the host stream without waiting longer than
    // write_timeout; false when it did not go whole (or there is no stream).
    virtual bool write(std::span<const uint8_t> frame) = 0;
};

class HalCore {
public:
    enum class Client : uint8_t { closed, opening, open };
    enum class Stream : uint8_t { none, greeting, up };

    // What the HAL counts, for its log lines and its tests. None of it is ever
    // a packet's content.
    struct Counters {
        uint32_t dropped_from_stack = 0;
        uint32_t dropped_from_host = 0;
        uint32_t unexpected_ready = 0;
    };

    explicit HalCore(HostWriter& writer) : writer_(writer) {}

    // ---- the stack's calls
    // `already_initialized` when a stack is already opening or open: the new
    // caller is told so and is not recorded.
    InitStatus initialize(Millis now, Actions& out, ClientId id = 1) {
        if (client_ != Client::closed) return InitStatus::already_initialized;
        client_ = Client::opening;
        client_id_ = id;
        ready_deadline_ = now + ready_timeout;
        if (stream_ == Stream::up) send_open(out);
        return InitStatus::success;
    }

    void close(Actions& out) {
        if (client_ == Client::closed) return;
        client_ = Client::closed;
        client_id_ = 0;
        ready_deadline_.reset();
        if (open_sent_) {
            open_sent_ = false;
            send(frame_closed(), out);
        }
    }

    // The stack died: the same as close, which the host would not otherwise
    // learn of.
    void client_died(Actions& out) { close(out); }

    void command_from_stack(std::span<const uint8_t> command, Actions& out) {
        if (client_ != Client::open) return drop_from_stack();
        const auto frame = frame_command(command);
        if (!frame) return drop_from_stack();
        send(*frame, out);
    }

    void acl_from_stack(std::span<const uint8_t> acl, Actions& out) {
        if (client_ != Client::open) return drop_from_stack();
        const auto frame = frame_acl(acl);
        if (!frame) return drop_from_stack();
        send(*frame, out);
    }

    // ---- the host stream
    // The owner accepted the host (CID 2, no other stream live), and has
    // written its hello. Returns the stream's number.
    StreamId stream_accepted(Millis now) {
        stream_ = Stream::greeting;
        stream_id_ = ++streams_;
        pending_ready_ = 0;
        open_sent_ = false;
        hello_deadline_ = now + hello_timeout;
        return stream_id_;
    }

    // The host's hello was valid, and read at `now`.
    void host_hello(Millis now, Actions& out) {
        if (stream_ != Stream::greeting) return;
        tick(now, out);
        if (stream_ != Stream::greeting) return;
        stream_ = Stream::up;
        hello_deadline_.reset();
        if (client_ == Client::opening) send_open(out);
    }

    // The stream ended or must end: EOF or an error on read, a frame that
    // breaks the rules, a hello that never came.
    void stream_lost(Actions& out) {
        if (stream_ == Stream::none) return;
        drop(out);
        stream_ = Stream::none;
        hello_deadline_.reset();
        pending_ready_ = 0;
        open_sent_ = false;
        if (client_ != Client::closed) {
            client_ = Client::closed;
            client_id_ = 0;
            ready_deadline_.reset();
            out.emplace_back(Action::Kind::exit_process);
        }
    }

    // The link thread cannot go on (a failed poll): the stack that waits for
    // its initialization is told it failed, and the HAL ends, to be started by
    // init again, since nothing else would serve its stream.
    void link_failed(Actions& out) {
        if (client_ == Client::opening) complete(out, InitStatus::unable_to_open_interface, client_id_);
        if (stream_ != Stream::none) drop(out);
        stream_ = Stream::none;
        client_ = Client::closed;
        client_id_ = 0;
        hello_deadline_.reset();
        ready_deadline_.reset();
        out.emplace_back(Action::Kind::exit_process);
    }

    // A frame of the host, read at `now`. One from a stream that is not up is
    // none.
    void host_frame(const Frame& frame, Millis now, Actions& out) {
        if (stream_ != Stream::up) return;
        tick(now, out);
        if (stream_ != Stream::up) return;
        switch (frame.type) {
            case FrameType::control:
                if (ControlKind(frame.packet[0]) == ControlKind::ready) host_ready(out);
                // Other kinds are skipped (bluetooth_wire.hpp).
                return;
            case FrameType::event:
                if (client_ != Client::open) return drop_from_host();
                to_stack(out, Action::Kind::event_to_stack, frame.packet);
                return;
            case FrameType::acl:
                if (client_ != Client::open) return drop_from_host();
                to_stack(out, Action::Kind::acl_to_stack, frame.packet);
                return;
            case FrameType::command:
                // The reader never yields one from the host.
                return;
        }
    }

    // Deadlines: the host's hello, READY.
    void tick(Millis now, Actions& out) {
        if (hello_deadline_ && now >= *hello_deadline_) {
            stream_lost(out);
            return;
        }
        if (ready_deadline_ && now >= *ready_deadline_ && client_ == Client::opening) {
            const ClientId failed = client_id_;
            client_ = Client::closed;
            client_id_ = 0;
            ready_deadline_.reset();
            if (open_sent_) {
                open_sent_ = false;
                send(frame_closed(), out);
            }
            complete(out, InitStatus::hardware_initialization_error, failed);
            // The host that has not answered cannot be told from one that answers
            // late, and its answers could no longer be matched with the next
            // OPEN: the next stack opens on a new stream.
            stream_lost(out);
        }
    }

    // The earliest time `tick` has something to do, if any.
    std::optional<Millis> deadline() const {
        if (hello_deadline_ && ready_deadline_) return std::min(*hello_deadline_, *ready_deadline_);
        return hello_deadline_ ? hello_deadline_ : ready_deadline_;
    }

    Client client() const { return client_; }
    ClientId client_id() const { return client_id_; }
    Stream stream() const { return stream_; }
    StreamId stream_id() const { return stream_id_; }
    const Counters& counters() const { return counters_; }

private:
    void send_open(Actions& out) {
        if (pending_ready_ >= max_unanswered_opens) {
            // Not an answer to any of them: the host is not reading the stream.
            stream_lost(out);
            return;
        }
        open_sent_ = true;
        ++pending_ready_;
        send(frame_open(), out);
    }

    void host_ready(Actions& out) {
        if (pending_ready_ == 0) {
            ++counters_.unexpected_ready;
            return;
        }
        // One READY answers each OPEN, in order; the stack is open when the
        // last OPEN it caused is answered.
        if (--pending_ready_ == 0 && client_ == Client::opening) {
            client_ = Client::open;
            ready_deadline_.reset();
            complete(out, InitStatus::success, client_id_);
        }
    }

    void complete(Actions& out, InitStatus status, ClientId client) {
        Action action(Action::Kind::init_complete, status);
        action.client = client;
        out.push_back(std::move(action));
    }

    void drop(Actions& out) {
        Action action(Action::Kind::drop_stream);
        action.stream = stream_id_;
        out.push_back(std::move(action));
    }

    void to_stack(Actions& out, Action::Kind kind, std::span<const uint8_t> packet) {
        Action action(kind, InitStatus::success, packet);
        action.client = client_id_;
        out.push_back(std::move(action));
    }

    void send(std::span<const uint8_t> frame, Actions& out) {
        if (stream_ == Stream::none) return;
        if (!writer_.write(frame)) stream_lost(out);
    }

    void drop_from_stack() { ++counters_.dropped_from_stack; }
    void drop_from_host() { ++counters_.dropped_from_host; }

    HostWriter& writer_;
    Client client_ = Client::closed;
    ClientId client_id_ = 0;
    Stream stream_ = Stream::none;
    StreamId stream_id_ = 0;
    StreamId streams_ = 0;
    bool open_sent_ = false;
    uint32_t pending_ready_ = 0;
    std::optional<Millis> hello_deadline_;
    std::optional<Millis> ready_deadline_;
    Counters counters_;
};
}  // namespace andarium::bluetooth
