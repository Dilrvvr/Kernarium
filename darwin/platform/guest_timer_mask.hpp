// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <pthread.h>
#include <signal.h>

namespace uml::platform {

/* Blocks SIGALRM on the calling thread until the end of the scope.
 *
 * ITIMER_REAL is UML's guest clock and must reach only the guest's own CPU
 * threads. Darwin may deliver it to any thread that leaves it unblocked, which
 * would enter the Linux scheduler on a foreign host stack. A thread created
 * inside the scope inherits the blocked mask, so host service threads are
 * started inside one.
 */
class ScopedGuestTimerBlock final {
public:
    explicit ScopedGuestTimerBlock(const char*) noexcept
    {
        sigset_t blocked;
        sigemptyset(&blocked);
        sigaddset(&blocked, SIGALRM);
        (void)::pthread_sigmask(SIG_BLOCK, &blocked, &previous_);
    }

    ~ScopedGuestTimerBlock()
    {
        (void)::pthread_sigmask(SIG_SETMASK, &previous_, nullptr);
    }

    ScopedGuestTimerBlock(const ScopedGuestTimerBlock&) = delete;
    ScopedGuestTimerBlock& operator=(const ScopedGuestTimerBlock&) = delete;

private:
    sigset_t previous_ {};
};

/* Blocks, on the calling thread until the end of the scope, what a host
 * service thread must not take: SIGALRM, as ScopedGuestTimerBlock does, and
 * the signals that end the process (SIGHUP, SIGINT, SIGQUIT, SIGTERM).
 *
 * The handler of a terminating signal stands on the thread it interrupted
 * until the exit drain (device/guest_end/exit_drain.hpp) has settled what the
 * devices hold, and the drain waits for the service threads to run what is
 * theirs to run: a signal that Darwin delivered to such a thread would hold the
 * drain for its bound, with nothing settled. The signal goes to the main
 * thread and the guest's own threads, which answer it. A thread created inside
 * the scope inherits the mask, so a service starts its thread, and the
 * threads that one starts, inside one. A fault is not blocked: it comes from
 * the thread that made it, and the drain meets it there (exit_drain_caller()).
 */
class ScopedServiceThreadMask final {
public:
    explicit ScopedServiceThreadMask(const char*) noexcept
    {
        sigset_t blocked;
        sigemptyset(&blocked);
        sigaddset(&blocked, SIGALRM);
        sigaddset(&blocked, SIGHUP);
        sigaddset(&blocked, SIGINT);
        sigaddset(&blocked, SIGQUIT);
        sigaddset(&blocked, SIGTERM);
        (void)::pthread_sigmask(SIG_BLOCK, &blocked, &previous_);
    }

    ~ScopedServiceThreadMask()
    {
        (void)::pthread_sigmask(SIG_SETMASK, &previous_, nullptr);
    }

    ScopedServiceThreadMask(const ScopedServiceThreadMask&) = delete;
    ScopedServiceThreadMask& operator=(const ScopedServiceThreadMask&) = delete;

private:
    sigset_t previous_ {};
};

} // namespace uml::platform
