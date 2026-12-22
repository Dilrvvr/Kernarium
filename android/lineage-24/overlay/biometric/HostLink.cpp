// SPDX-License-Identifier: Apache-2.0

#define LOG_TAG "andarium.fingerprint"

#include "HostLink.hpp"

#include <linux/vm_sockets.h>
#include <log/log.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <utility>

#include "bounded_write.hpp"

namespace andarium::biometric {
using android::base::unique_fd;

namespace {
constexpr int64_t frame_timeout_ms = 2000;
constexpr int64_t ready_timeout_ms = 5000;

int64_t monotonic_ms() {
    timespec now{};
    clock_gettime(CLOCK_MONOTONIC, &now);
    return int64_t(now.tv_sec) * 1000 + now.tv_nsec / 1000000;
}

BootNonce make_nonce() {
    BootNonce nonce{};
    std::size_t have = 0;
    while (have < nonce.size()) {
        const ssize_t count = getrandom(nonce.data() + have, nonce.size() - have, 0);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) {
            ALOGE("no random bytes for the boot nonce: %s", strerror(errno));
            _exit(1);
        }
        have += std::size_t(count);
    }
    return nonce;
}
}  // namespace

HostLink::HostLink() : wake_(eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)), protocol_(make_nonce()) {}

HostLink::~HostLink() {
    if (thread_.joinable()) {
        quit_ = true;
        eventfd_write(wake_.get(), 1);
        thread_.join();
    }
}

bool HostLink::start(OnResult on_result, OnLost on_lost) {
    if (wake_ < 0) {
        ALOGE("cannot create the wake descriptor: %s", strerror(errno));
        return false;
    }
    on_result_ = std::move(on_result);
    on_lost_ = std::move(on_lost);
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

bool HostLink::ready() {
    std::lock_guard lock(mutex_);
    return !dead_ && stream_fd_ >= 0 && protocol_.ready();
}

// Called with the mutex held. The descriptor is not blocking: a full buffer is waited out for
// frame_timeout_ms at most, and a frame that has not gone whole by then ends the stream.
bool HostLink::send(const std::vector<uint8_t>& frame) {
    if (stream_fd_ < 0) return false;
    const int fd = stream_fd_;
    const bool whole = write_bounded(
        frame, frame_timeout_ms,
        [fd](const uint8_t* data, std::size_t size) { return ::send(fd, data, size, MSG_DONTWAIT | MSG_NOSIGNAL); },
        [fd](int64_t milliseconds) {
            pollfd waiting{fd, POLLOUT, 0};
            poll(&waiting, 1, int(milliseconds));
        },
        monotonic_ms);
    if (!whole) {
        ALOGW("a frame did not go whole to the host");
        shutdown(fd, SHUT_RDWR);
    }
    return whole;
}

uint64_t HostLink::enrol(uint32_t user, uint32_t template_id, const Secret& nonce) {
    std::lock_guard lock(mutex_);
    std::vector<uint8_t> frame;
    if (dead_ || stream_fd_ < 0) return 0;
    const uint64_t number = protocol_.enrol(user, template_id, nonce, frame);
    return number != 0 && send(frame) ? number : 0;
}

uint64_t HostLink::auth(uint32_t user, uint32_t template_id, const Secret& nonce, const Secret& tag) {
    std::lock_guard lock(mutex_);
    std::vector<uint8_t> frame;
    if (dead_ || stream_fd_ < 0) return 0;
    const uint64_t number = protocol_.auth(user, template_id, nonce, tag, frame);
    return number != 0 && send(frame) ? number : 0;
}

void HostLink::cancel(uint64_t number) {
    std::lock_guard lock(mutex_);
    std::vector<uint8_t> frame;
    if (!dead_ && stream_fd_ >= 0 && protocol_.cancel(number, frame)) send(frame);
}

void HostLink::lose(unique_fd& stream, const char* why) {
    {
        std::lock_guard lock(mutex_);
        if (dead_) return;
        dead_ = true;
        stream_fd_ = -1;
    }
    stream.reset();
    ALOGW("the host link is over until the next boot: %s", why);
    on_lost_();
}

void HostLink::accept_host(int listener, unique_fd& stream) {
    sockaddr_vm peer{};
    socklen_t length = sizeof(peer);
    unique_fd accepted(accept4(listener, reinterpret_cast<sockaddr*>(&peer), &length, SOCK_CLOEXEC | SOCK_NONBLOCK));
    if (accepted < 0) {
        if (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK && errno != ECONNABORTED) {
            ALOGW("accept failed: %s", strerror(errno));
        }
        return;
    }
    // Only the host may connect, and only once per boot.
    if (peer.svm_cid != VMADDR_CID_HOST) {
        ALOGW("a connection from CID %u was refused", peer.svm_cid);
        return;
    }
    bool took = false;
    bool sent = false;
    {
        std::lock_guard lock(mutex_);
        if (!dead_ && stream_fd_ < 0 && !accepted_once_) {
            took = true;
            accepted_once_ = true;
            stream = std::move(accepted);
            stream_fd_ = stream.get();
            reader_.reset();
            sent = send(protocol_.hello());
        }
    }
    if (!took) {
        ALOGW("a second host connection was refused");
    } else if (!sent) {
        lose(stream, "the HELLO did not go");
    } else {
        ALOGI("host connected");
    }
}

bool HostLink::read_stream(unique_fd& stream) {
    std::array<uint8_t, 512> buffer;
    const auto count = recv(stream.get(), buffer.data(), buffer.size(), MSG_DONTWAIT);
    if (count < 0 && (errno == EINTR || errno == EAGAIN)) return true;
    if (count <= 0) {
        lose(stream, "the host closed the stream");
        return false;
    }
    std::vector<HostProtocol::Event> events;
    bool allowed = true;
    {
        std::lock_guard lock(mutex_);
        const bool whole = reader_.feed(std::span(buffer).first(std::size_t(count)), [&](const Frame& frame) {
            HostProtocol::Event event;
            ++frames_in_;
            if (!allowed || !protocol_.on_frame(frame, event)) {
                allowed = false;
            } else if (event.kind != HostProtocol::Event::Kind::none) {
                events.push_back(event);
            }
        });
        allowed = allowed && whole;
    }
    for (const auto& event : events) {
        if (event.kind == HostProtocol::Event::Kind::result) on_result_(event.number, event.outcome, event.tag);
    }
    if (!allowed) {
        lose(stream, "the host sent a frame the wire does not allow");
        return false;
    }
    return true;
}

void HostLink::serve(unique_fd listener) {
    unique_fd stream;
    int64_t ready_deadline = 0;
    int64_t frame_deadline = 0;
    uint64_t frames_seen = 0;
    for (;;) {
        const int64_t now = monotonic_ms();
        int timeout = -1;
        if (stream >= 0) {
            int64_t next = -1;
            bool ready;
            {
                std::lock_guard lock(mutex_);
                ready = protocol_.ready();
            }
            if (!ready) next = ready_deadline;
            if (reader_.mid_frame()) {
                if (frame_deadline == 0) frame_deadline = now + frame_timeout_ms;
                next = next < 0 ? frame_deadline : std::min(next, frame_deadline);
            } else {
                frame_deadline = 0;
            }
            if (next >= 0) timeout = int(std::clamp<int64_t>(next - now, 0, 60000));
        }
        pollfd descriptors[] = {{wake_.get(), POLLIN, 0}, {listener.get(), POLLIN, 0}, {stream.get(), POLLIN, 0}};
        const int ready = poll(descriptors, 3, timeout);
        if (ready < 0 && errno == EINTR) continue;
        if (ready < 0) {
            ALOGE("poll failed, the link ends: %s", strerror(errno));
            lose(stream, "poll failed");
            return;
        }
        if (descriptors[0].revents & POLLIN) {
            eventfd_t value = 0;
            eventfd_read(wake_.get(), &value);
            if (quit_) return;
        }
        if (descriptors[1].revents & (POLLERR | POLLHUP | POLLNVAL)) {
            ALOGE("the listener failed (poll events %#x), the link ends", descriptors[1].revents);
            lose(stream, "the listener failed");
            return;
        }
        if (stream >= 0 && descriptors[2].revents != 0 && !read_stream(stream)) {
            ready_deadline = frame_deadline = 0;
        }
        if (frames_in_ != frames_seen) {
            // A frame ended: the one that may now have begun has its own deadline.
            frames_seen = frames_in_;
            frame_deadline = 0;
        }
        if (descriptors[1].revents & POLLIN) {
            const bool had_stream = stream >= 0;
            accept_host(listener.get(), stream);
            if (!had_stream && stream >= 0) ready_deadline = monotonic_ms() + ready_timeout_ms;
        }
        if (stream >= 0) {
            const int64_t after = monotonic_ms();
            bool ready_now;
            {
                std::lock_guard lock(mutex_);
                ready_now = protocol_.ready();
            }
            if (!ready_now && after >= ready_deadline) {
                lose(stream, "no READY within five seconds");
            } else if (reader_.mid_frame() && frame_deadline != 0 && after >= frame_deadline) {
                lose(stream, "a frame did not arrive whole within two seconds");
            }
            if (stream < 0) ready_deadline = frame_deadline = 0;
        }
    }
}
}  // namespace andarium::biometric
