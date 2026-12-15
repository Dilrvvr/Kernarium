// SPDX-License-Identifier: Apache-2.0
//
// One frame to the host stream in at most `timeout` (a copy of the Bluetooth HAL's helper), whatever the descriptor
// does: the clock is read at the point of every decision, so that a send that
// moves a few bytes at a time, one that is interrupted, or one that is held up
// between the clock and the system call cannot carry the write past its
// deadline. A frame that has not gone whole by the deadline is not completed,
// and one whose last byte went after it is no success either: the caller ends
// the stream in both cases, so the host never reads half of a frame and then
// another, nor a frame it was not given in time. A send that would block ends
// the write at once when the deadline has passed by then, and otherwise waits
// for what is left at that moment. The system calls are the caller's:
// `send(ptr, size)` is send(2) with MSG_DONTWAIT (errno set when it returns
// below zero), `wait(ms)` waits for the stream to be writable for at most that
// long, and `now()` is the monotonic clock. No Android dependency.
#pragma once

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <span>
#include <sys/types.h>

namespace andarium::biometric {
template <typename Send, typename Wait, typename Now>
bool write_bounded(std::span<const uint8_t> frame, int64_t timeout, Send&& send, Wait&& wait, Now&& now) {
    const int64_t deadline = now() + timeout;
    std::size_t done = 0;
    while (done < frame.size()) {
        if (deadline - now() <= 0) return false;
        const ssize_t sent = send(frame.data() + done, frame.size() - done);
        if (sent > 0) {
            done += std::size_t(sent);
            // The last send is judged by the clock after it, not by the one before it.
            if (done == frame.size()) return now() <= deadline;
            continue;
        }
        if (sent < 0 && errno == EINTR) continue;
        if (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            // What is left is read after the attempt that found the buffer full.
            const int64_t remaining = deadline - now();
            if (remaining <= 0) return false;
            wait(remaining);
            continue;
        }
        return false;
    }
    return true;
}
}  // namespace andarium::biometric
