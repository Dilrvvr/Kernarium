// SPDX-License-Identifier: Apache-2.0
//
// The guest end of the private Bluetooth stream (bluetooth_wire.hpp): the HAL
// listens on vsock port 5561, accepts the host application (CID 2) and nothing
// else, and holds one host stream at a time. A second host connection while one
// is live is closed at once. Everything about what the stream means is the
// HalCore's; this class owns the descriptors, the one thread that reads the
// stream, and the mutex around the core.
//
// The link thread polls the listener, the stream and a wake descriptor with a
// timeout only when the core has a deadline, so an idle HAL never wakes. It
// reads in chunks of at most 512 bytes into a reader that holds one frame, so
// no queue of host bytes exists, and it makes every call into the stack in the
// order the frames arrived. In each round it serves the stream and then the
// listener, so that a second host is turned away at once even while the first
// keeps sending. A thread that cannot go on ends the process (the core's
// link_failed), so that init starts the HAL again: the service is never
// registered without a link, since start() fails when the listener cannot be
// made.
#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <span>
#include <thread>

#include <android-base/unique_fd.h>

#include "bluetooth_wire.hpp"
#include "hal_core.hpp"

namespace andarium::bluetooth {
// What the HAL does to the stack. Called with no lock of the link held.
class StackPort {
public:
    virtual ~StackPort() = default;
    // Each is for the stack `client` (the id its initialize was given): the
    // port delivers it to that stack or to nobody.
    virtual void init_complete(ClientId client, InitStatus status) = 0;
    virtual void event(ClientId client, std::span<const uint8_t> packet) = 0;
    virtual void acl(ClientId client, std::span<const uint8_t> packet) = 0;
};

class HostLink final : private HostWriter {
public:
    explicit HostLink(StackPort& port);
    ~HostLink();

    HostLink(const HostLink&) = delete;
    HostLink& operator=(const HostLink&) = delete;

    // Makes the wake descriptor and the listener and starts the link thread;
    // false (the reason is logged) when any of it fails. Called once, after
    // everything the port touches exists.
    [[nodiscard]] bool start();

    // The stack's calls, from binder threads. Each returns at once, or after a
    // write to the host of at most write_timeout.
    InitStatus initialize(ClientId client);
    void close();
    void command(std::span<const uint8_t> packet);
    void acl(std::span<const uint8_t> packet);

private:
    bool write(std::span<const uint8_t> frame) override;
    void serve(android::base::unique_fd listener);
    // Carries out what the core asked for, in order, with no lock held.
    void run(Actions& actions);
    // One round's work for the stream and for the listener.
    void read_stream(android::base::unique_fd& stream, FrameReader& reader, bool& hello_seen);
    [[nodiscard]] bool accept_peer(int listener, android::base::unique_fd& stream, FrameReader& reader, bool& hello_seen);
    void end_stream(android::base::unique_fd& stream, FrameReader& reader, bool& hello_seen);
    // The thread cannot go on: the pending stack is told, the descriptor is let
    // go of, and the process ends.
    void fail(android::base::unique_fd& stream);

    StackPort& port_;
    // Declared before the thread, so it outlives the join in the destructor.
    android::base::unique_fd wake_;
    std::atomic<bool> quit_{false};
    std::mutex mutex_;
    HalCore core_;
    // The connected host's descriptor, or -1, and the core's number of that
    // stream. The link thread owns the descriptor and clears both before it
    // closes one; every write holds the mutex.
    int stream_fd_ = -1;
    StreamId stream_gen_ = 0;
    std::thread thread_;
};
}  // namespace andarium::bluetooth
