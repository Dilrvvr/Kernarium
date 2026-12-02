// SPDX-License-Identifier: Apache-2.0

#define LOG_TAG "andarium.bluetooth"

#include "HostLink.hpp"

#include <linux/vm_sockets.h>
#include <log/log.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <utility>

#include "bounded_write.hpp"

namespace andarium::bluetooth {
using android::base::unique_fd;

namespace {
Millis monotonic_ms() {
    timespec now{};
    clock_gettime(CLOCK_MONOTONIC, &now);
    return Millis(now.tv_sec) * 1000 + now.tv_nsec / 1000000;
}
}  // namespace

HostLink::HostLink(StackPort& port)
    : port_(port), wake_(eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)), core_(*this) {}

HostLink::~HostLink() {
    if (thread_.joinable()) {
        quit_ = true;
        eventfd_write(wake_.get(), 1);
        thread_.join();
    }
}

bool HostLink::start() {
    if (wake_ < 0) {
        ALOGE("cannot create the wake descriptor: %s", strerror(errno));
        return false;
    }
    unique_fd listener(socket(AF_VSOCK, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0));
    sockaddr_vm address{};
    address.svm_family = AF_VSOCK;
    address.svm_cid = VMADDR_CID_ANY;
    address.svm_port = port;
    if (listener < 0 || bind(listener.get(), reinterpret_cast<sockaddr*>(&address), sizeof(address)) ||
        listen(listener.get(), 1)) {
        ALOGE("cannot listen on vsock port %u: %s", port, strerror(errno));
        return false;
    }
    thread_ = std::thread([this, fd = std::move(listener)]() mutable { serve(std::move(fd)); });
    return true;
}

InitStatus HostLink::initialize(ClientId client) {
    Actions actions;
    InitStatus status;
    {
        std::lock_guard lock(mutex_);
        status = core_.initialize(monotonic_ms(), actions, client);
    }
    run(actions);
    // The link thread wakes to learn of the READY deadline.
    eventfd_write(wake_.get(), 1);
    return status;
}

void HostLink::close() {
    Actions actions;
    {
        std::lock_guard lock(mutex_);
        core_.close(actions);
    }
    run(actions);
}

void HostLink::command(std::span<const uint8_t> packet) {
    Actions actions;
    {
        std::lock_guard lock(mutex_);
        core_.command_from_stack(packet, actions);
    }
    run(actions);
}

void HostLink::acl(std::span<const uint8_t> packet) {
    Actions actions;
    {
        std::lock_guard lock(mutex_);
        core_.acl_from_stack(packet, actions);
    }
    run(actions);
}

// Called with the mutex held, by the core. The descriptor is not blocking: a
// full socket buffer is waited out for write_timeout at most, a frame that has
// not gone whole by then ends the stream, and the clock is read before every
// attempt (write_bounded), so the host never reads half of a frame and then
// another.
bool HostLink::write(std::span<const uint8_t> frame) {
    if (stream_fd_ < 0) return false;
    const int fd = stream_fd_;
    const bool whole = write_bounded(
        frame, write_timeout,
        [fd](const uint8_t* data, std::size_t size) { return ::send(fd, data, size, MSG_DONTWAIT | MSG_NOSIGNAL); },
        [fd](int64_t milliseconds) {
            pollfd waiting{fd, POLLOUT, 0};
            poll(&waiting, 1, int(milliseconds));
        },
        monotonic_ms);
    if (!whole) ALOGW("a frame did not go whole to the host: %s", strerror(errno));
    return whole;
}

void HostLink::run(Actions& actions) {
    for (const auto& action : actions) {
        switch (action.kind) {
            case Action::Kind::init_complete:
                port_.init_complete(action.client, action.status);
                break;
            case Action::Kind::event_to_stack:
                port_.event(action.client, action.packet);
                break;
            case Action::Kind::acl_to_stack:
                port_.acl(action.client, action.packet);
                break;
            case Action::Kind::drop_stream: {
                // The link thread sees the end of the stream and closes it. Only
                // the stream the action was for: by now it may be gone, and the
                // host's next connection is another.
                std::lock_guard lock(mutex_);
                if (stream_fd_ >= 0 && stream_gen_ == action.stream) shutdown(stream_fd_, SHUT_RDWR);
                break;
            }
            case Action::Kind::exit_process:
                // A stack is open and the host is gone, or the link failed: the
                // stack hears of its HAL's death, restarts Bluetooth, and init
                // restarts this HAL.
                ALOGW("the HAL cannot go on (the host is gone while a stack is open, or the link failed): exiting");
                _exit(1);
        }
    }
    actions.clear();
}

void HostLink::end_stream(unique_fd& stream, FrameReader& reader, bool& hello_seen) {
    Actions actions;
    {
        std::lock_guard lock(mutex_);
        stream_fd_ = -1;
        stream_gen_ = 0;
        core_.stream_lost(actions);
    }
    stream.reset();
    reader.reset();
    hello_seen = false;
    run(actions);
}

void HostLink::fail(unique_fd& stream) {
    Actions actions;
    {
        std::lock_guard lock(mutex_);
        stream_fd_ = -1;
        stream_gen_ = 0;
        core_.link_failed(actions);
    }
    stream.reset();
    run(actions);
}

void HostLink::read_stream(unique_fd& stream, FrameReader& reader, bool& hello_seen) {
    std::array<uint8_t, 512> buffer;
    const auto count = recv(stream.get(), buffer.data(), buffer.size(), MSG_DONTWAIT);
    if (count < 0 && (errno == EINTR || errno == EAGAIN)) return;
    if (count <= 0) {
        ALOGI("host disconnected");
        end_stream(stream, reader, hello_seen);
        return;
    }
    // The bytes are judged at the time they were read: a hello or a READY that
    // comes after its deadline is a timeout.
    const Millis now = monotonic_ms();
    Actions actions;
    const auto intact = [&] {
        std::lock_guard lock(mutex_);
        const auto first = [&] {
            if (!hello_seen) {
                hello_seen = true;
                core_.host_hello(now, actions);
            }
        };
        const bool good = reader.feed(std::span(buffer).first(std::size_t(count)), [&](const Frame& frame) {
            first();
            core_.host_frame(frame, now, actions);
        });
        if (good && reader.hello_done()) first();
        return good;
    }();
    run(actions);
    if (!intact) {
        ALOGW("host sent bytes that are not a frame of the wire");
        end_stream(stream, reader, hello_seen);
    }
}

// False when the link cannot go on (the process ends).
bool HostLink::accept_peer(int listener, unique_fd& stream, FrameReader& reader, bool& hello_seen) {
    sockaddr_vm peer{};
    socklen_t length = sizeof(peer);
    unique_fd accepted(accept4(listener, reinterpret_cast<sockaddr*>(&peer), &length, SOCK_CLOEXEC | SOCK_NONBLOCK));
    if (accepted < 0) {
        if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK || errno == ECONNABORTED) return true;
        ALOGE("accept failed, the link ends: %s", strerror(errno));
        fail(stream);
        return false;
    }
    // Only the host application may connect, and only one at a time.
    if (peer.svm_cid != VMADDR_CID_HOST) {
        ALOGW("a connection from CID %u was refused", peer.svm_cid);
        return true;
    }
    if (stream >= 0) {
        ALOGW("a second host connection was refused");
        return true;
    }
    stream = std::move(accepted);
    reader.reset();
    hello_seen = false;
    bool sent;
    {
        std::lock_guard lock(mutex_);
        stream_fd_ = stream.get();
        stream_gen_ = core_.stream_accepted(monotonic_ms());
        sent = write(hello());
    }
    if (sent) {
        ALOGI("host connected");
    } else {
        end_stream(stream, reader, hello_seen);
    }
    return true;
}

// Waits for a connection, a frame, a deadline or the wake descriptor. The
// service starts at boot whether or not a host ever connects and then blocks
// with no timeout.
void HostLink::serve(unique_fd listener) {
    unique_fd stream;
    FrameReader reader(Direction::from_host);
    bool hello_seen = false;
    for (;;) {
        int timeout = -1;
        {
            std::lock_guard lock(mutex_);
            if (const auto deadline = core_.deadline()) {
                timeout = int(std::clamp<Millis>(*deadline - monotonic_ms(), 0, 60000));
            }
        }
        pollfd descriptors[] = {{wake_.get(), POLLIN, 0}, {listener.get(), POLLIN, 0}, {stream.get(), POLLIN, 0}};
        const auto ready = poll(descriptors, 3, timeout);
        if (ready < 0 && errno == EINTR) continue;
        if (ready < 0) {
            ALOGE("poll failed, the link ends: %s", strerror(errno));
            fail(stream);
            return;
        }
        if (descriptors[0].revents & POLLIN) {
            // The destructor sets quit_ and writes; initialize writes alone, to
            // have the deadline it set looked at.
            eventfd_t value = 0;
            eventfd_read(wake_.get(), &value);
            if (quit_) return;
        }
        if (descriptors[1].revents & (POLLERR | POLLHUP | POLLNVAL)) {
            ALOGE("the listener failed (poll events %#x), the link ends", descriptors[1].revents);
            fail(stream);
            return;
        }
        {
            Actions actions;
            {
                std::lock_guard lock(mutex_);
                core_.tick(monotonic_ms(), actions);
            }
            run(actions);
        }
        // The stream first, so that a host that dropped is seen to have gone
        // before another one is turned away for the sake of it, and then the
        // listener in the same round, so that a second host is refused at once
        // even while the first one keeps the stream readable.
        if (stream >= 0 && descriptors[2].revents != 0) read_stream(stream, reader, hello_seen);
        if ((descriptors[1].revents & POLLIN) && !accept_peer(listener.get(), stream, reader, hello_seen)) return;
    }
}
}  // namespace andarium::bluetooth
