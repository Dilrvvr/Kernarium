// SPDX-License-Identifier: Apache-2.0

#include "options.hpp"

#include <android-base/unique_fd.h>
#include <cutils/sockets.h>
#include <selinux/selinux.h>

#include <sys/socket.h>
#include <linux/vm_sockets.h>
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdio>
#include <utility>

namespace {

using android::base::unique_fd;
using kernarium::relay::Clock;
using kernarium::relay::Frame;
using kernarium::relay::HostArrival;
using kernarium::relay::Options;
using kernarium::relay::Profile;
using kernarium::relay::acceptsPeer;
using kernarium::relay::acceptsUid;
using kernarium::relay::forwardPair;
using kernarium::relay::hostArrival;
using kernarium::relay::hostListenerFirst;
using kernarium::relay::hostReplacementDeadline;
using kernarium::relay::parseArguments;
using kernarium::relay::pollTimeout;

unique_fd acceptMonitor(int listener, const Options& options) {
    unique_fd socket(accept4(listener, nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK));
    if (socket.get() < 0) {
        return {};
    }
    ucred credential{};
    socklen_t length = sizeof(credential);
    if (getsockopt(socket.get(), SOL_SOCKET, SO_PEERCRED, &credential, &length) != 0
            || length != sizeof(credential) || !acceptsUid(options, credential.uid)) {
        return {};
    }
    char* context = nullptr;
    if (getpeercon(socket.get(), &context) != 0) {
        return {};
    }
    const bool allowed = acceptsPeer(options, credential.uid, context);
    freecon(context);
    return allowed ? std::move(socket) : unique_fd{};
}

unique_fd acceptHost(int listener) {
    sockaddr_vm peer{};
    socklen_t length = sizeof(peer);
    unique_fd socket(accept4(listener, reinterpret_cast<sockaddr*>(&peer), &length,
                             SOCK_CLOEXEC | SOCK_NONBLOCK));
    if (length != sizeof(peer) || peer.svm_family != AF_VSOCK || peer.svm_cid != VMADDR_CID_HOST) {
        return {};
    }
    return socket;
}

short events(const Frame& incoming, const Frame& outgoing) {
    return static_cast<short>((incoming.ready() ? POLLOUT : 0) | (outgoing.ready() ? 0 : POLLIN));
}

bool failed(short events) {
    return (events & (POLLERR | POLLHUP | POLLNVAL | POLLRDHUP)) != 0;
}

void run(const Profile& profile, const Options& options, int unixListener, int hostListener) {
    unique_fd monitor;
    unique_fd host;
    Frame toMonitor(profile);
    Frame toHost(profile);
    auto replacementDeadline = Clock::time_point::max();
    const auto reset = [&] {
        monitor.reset();
        host.reset();
        toMonitor.clear();
        toHost.clear();
        replacementDeadline = Clock::time_point::max();
    };

    // Section 3.6. A relay process owns exactly one pair and no queued frames.
    for (;;) {
        const bool paired = monitor.get() >= 0 && host.get() >= 0;
        std::array<pollfd, 4> polls{{
            {unixListener, POLLIN, 0},
            {hostListener, POLLIN, 0},
            {monitor.get(), static_cast<short>(POLLRDHUP | (paired ? events(toMonitor, toHost) : 0)), 0},
            {host.get(), static_cast<short>(POLLRDHUP | (paired ? events(toHost, toMonitor) : 0)), 0},
        }};
        const auto deadline = std::min({replacementDeadline, toMonitor.deadline(), toHost.deadline()});
        if (poll(polls.data(), polls.size(), pollTimeout(deadline)) < 0) {
            if (errno == EINTR) {
                continue;
            }
            return;
        }
        if (failed(polls[0].revents) || failed(polls[1].revents)) {
            return;
        }
        if (Clock::now() >= deadline
                || (paired && !forwardPair(polls[2], polls[3], toMonitor, toHost, POLLHUP | POLLRDHUP))
                || (!paired && (failed(polls[2].revents) || failed(polls[3].revents)))) {
            reset();
            continue;
        }
        if (hostListenerFirst(options, monitor.get() >= 0, host.get() >= 0,
                              polls[0].revents & POLLIN, polls[1].revents & POLLIN)) {
            // Repoll before pairing so the guest gets the newest waiting host.
            auto next = acceptHost(hostListener);
            if (next.get() >= 0) {
                host = std::move(next);
            }
            continue;
        }
        if (polls[0].revents & POLLIN) {
            auto next = acceptMonitor(unixListener, options);
            if (next.get() >= 0 && monitor.get() < 0) {
                monitor = std::move(next);
                replacementDeadline = Clock::time_point::max();
                continue;
            }
        }
        if (polls[1].revents & POLLIN) {
            auto next = acceptHost(hostListener);
            if (next.get() < 0) {
                continue;
            }
            const auto arrival = hostArrival(options, monitor.get() >= 0, host.get() >= 0);
            if (arrival == HostArrival::drop) {
                continue;
            }
            if (arrival == HostArrival::resetAndHold || arrival == HostArrival::resetWithDeadline) {
                // The replacement must start with a fresh guest handshake.
                reset();
                replacementDeadline = hostReplacementDeadline(arrival, Clock::now());
            }
            host = std::move(next);
        }
    }
}

}  // namespace

int main(int argc, char** argv) {
    const auto args = parseArguments(argc, argv);
    if (!args) {
        return 1;
    }
    unique_fd unixListener(android_get_control_socket(args->socketName));
    unique_fd hostListener(socket(AF_VSOCK, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0));
    sockaddr_vm address{};
    address.svm_family = AF_VSOCK;
    address.svm_cid = VMADDR_CID_ANY;
    address.svm_port = args->profile.port;
    if (unixListener.get() < 0 || hostListener.get() < 0
            || fcntl(unixListener.get(), F_SETFL, O_NONBLOCK) != 0
            || listen(unixListener.get(), 1) != 0
            || bind(hostListener.get(), reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0
            || listen(hostListener.get(), 1) != 0) {
        std::fprintf(stderr, "clipboard relay listener setup failed: %d\n", errno);
        return 1;
    }
    run(args->profile, args->options, unixListener.get(), hostListener.get());
    return 1;
}
