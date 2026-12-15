// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <poll.h>
#include <sys/socket.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <string_view>
#include <vector>

namespace kernarium::relay {

using Clock = std::chrono::steady_clock;
inline constexpr auto kDeadline = std::chrono::seconds(2);
inline constexpr unsigned kMaxFrame = 44 + 4 + 393216;

struct Profile {
    unsigned port;
    std::string_view magic;
    unsigned version;
    unsigned header;
    unsigned maximum;
};

class Frame {
public:
    explicit Frame(const Profile& profile) : profile_(profile), bytes_(profile.maximum) {}

    bool ready() const { return received_ == size_; }
    Clock::time_point deadline() const { return deadline_; }

    void clear() {
        std::fill_n(static_cast<volatile unsigned char*>(bytes_.data()), received_, 0);
        received_ = 0;
        written_ = 0;
        size_ = profile_.header;
        deadline_ = Clock::time_point::max();
    }

    // Section 3.3 and 3.6. Read just the fixed header before trusting its length.
    bool read(int fd) {
        const ssize_t count = recv(fd, bytes_.data() + received_, size_ - received_, MSG_DONTWAIT);
        if (count <= 0) {
            return count < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK);
        }
        if (received_ == 0) {
            deadline_ = Clock::now() + kDeadline;
        }
        received_ += static_cast<size_t>(count);
        if (received_ == profile_.header) {
            uint32_t length = 0;
            for (unsigned index = 0; index < 4; ++index) {
                length |= static_cast<uint32_t>(bytes_[index]) << (8 * index);
            }
            if (length < profile_.header - 4 || length > profile_.maximum - 4
                    || !std::equal(profile_.magic.begin(), profile_.magic.end(), bytes_.begin() + 4)
                    || bytes_[4 + profile_.magic.size()] != profile_.version) {
                return false;
            }
            size_ = length + 4;
        }
        if (ready()) {
            deadline_ = Clock::now() + kDeadline;
        }
        return true;
    }

    // Section 3.6. A pending write prevents reading the next frame in this direction.
    bool write(int fd) {
        const ssize_t count = send(fd, bytes_.data() + written_, size_ - written_,
                                   MSG_DONTWAIT | MSG_NOSIGNAL);
        if (count <= 0) {
            return count < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK);
        }
        written_ += static_cast<size_t>(count);
        if (written_ == size_) {
            clear();
        }
        return true;
    }

private:
    const Profile& profile_;
    std::vector<unsigned char> bytes_;
    size_t received_ = 0;
    size_t written_ = 0;
    size_t size_ = profile_.header;
    Clock::time_point deadline_ = Clock::time_point::max();
};

inline int pollTimeout(Clock::time_point deadline) {
    if (deadline == Clock::time_point::max()) {
        return -1;
    }
    return static_cast<int>(std::max(std::chrono::milliseconds::zero(),
            std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now())).count());
}

// G15/G17. A closed writer can still have a complete final STATE in the socket.
// Drain only that leg, within the first pending frame's deadline and a single
// close window. The caller resets the pair and wipes any incomplete frame.
inline void drainClosedLeg(int source, int destination, Frame& frame) {
    const auto deadline = std::min(frame.deadline(), Clock::now() + kDeadline);
    while (Clock::now() < deadline) {
        if (!frame.ready()) {
            if (!frame.read(source)) {
                return;
            }
            continue;
        }
        pollfd writable{destination, POLLOUT, 0};
        const int result = poll(&writable, 1, pollTimeout(deadline));
        if (result < 0 && errno == EINTR) {
            continue;
        }
        if (result <= 0 || Clock::now() >= deadline
                || (writable.revents & (POLLERR | POLLHUP | POLLNVAL))
                || !frame.write(destination)) {
            return;
        }
    }
}

inline bool forwardPair(const pollfd& monitor, const pollfd& host,
                        Frame& toMonitor, Frame& toHost, short hangup) {
    if ((monitor.revents | host.revents) & (POLLERR | POLLNVAL)) {
        return false;
    }
    const bool monitorClosed = (monitor.revents & hangup) != 0;
    const bool hostClosed = (host.revents & hangup) != 0;
    if (monitorClosed || hostClosed) {
        if (monitorClosed != hostClosed) {
            if (monitorClosed) {
                drainClosedLeg(monitor.fd, host.fd, toHost);
            } else {
                drainClosedLeg(host.fd, monitor.fd, toMonitor);
            }
        }
        return false;
    }
    return (!(monitor.revents & POLLIN) || toHost.read(monitor.fd))
            && (!(host.revents & POLLIN) || toMonitor.read(host.fd))
            && (!(monitor.revents & POLLOUT) || toMonitor.write(monitor.fd))
            && (!(host.revents & POLLOUT) || toHost.write(host.fd));
}

}  // namespace kernarium::relay
