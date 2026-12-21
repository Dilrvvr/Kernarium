// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <chrono>
#include <cstdint>

namespace uml::device {

/*
 * A device's way to settle what it has handed to the host before the process
 * ends on a path that unwinds nothing.
 *
 * A clean stop tears the devices down in order and then leaves through
 * _Exit(). Every other end skips that: the guest kernel's _exit() (which its
 * own SIGINT and SIGTERM handler reaches), a terminating signal of the host,
 * a fault, a guest kernel crash. The process then ends with whatever the host
 * GPU was given still running, and the host's kernel finishes the exit only
 * when that work is over. A device that owns such work registers a callback
 * here; the exits above call drain_before_exit() last, after the state that
 * outlives the process (socket paths, the session record) is dealt with.
 *
 * The callbacks run on a thread of their own, in registration order, and
 * each returns by the deadline it is given or earlier. A callback's deadline
 * is an equal share of the time that is left among the callbacks not yet run,
 * so the last has all of it and one that settles early passes its time on:
 * a callback that cannot settle costs the others no more than its share. The
 * caller waits for them at most `bound`, so that a device which cannot settle
 * delays the end by the bound and no more. A second caller, or a second
 * signal while the first waits, does not wait: the process ends as it would
 * have without this.
 *
 * The drain begins on the thread of the signal or fault that ends the
 * process, which stands in its handler until the callbacks return. A callback
 * does not wait for what that thread alone would finish (exit_drain_caller()):
 * a thread of a device that is in its handler runs nothing more.
 */
class ExitDrainRegistration final {
public:
	using Clock = std::chrono::steady_clock;
	/* Quick to start and bounded by `deadline`. It may block on the
	 * device's own locks, never on the guest, and neither registers nor
	 * unregisters a callback. */
	using Callback = void (*)(void *context, Clock::time_point deadline) noexcept;

	/* Throws std::length_error when every slot is taken. */
	ExitDrainRegistration(Callback callback, void *context);
	/* Unregisters. When this returns the callback is not running and is not
	 * called again. */
	~ExitDrainRegistration();

	ExitDrainRegistration(const ExitDrainRegistration &) = delete;
	ExitDrainRegistration &operator=(const ExitDrainRegistration &) = delete;

private:
	int slot_{-1};
};

/* How long the process waits, on the first termination signal or the guest
 * kernel's exit, for the devices to settle. A healthy device settles in
 * milliseconds (a command buffer that the host GPU runs is a frame long); the
 * bound is for one that does not. It is the order of the host's other bounded
 * waits (the display's frame waits, the launcher's service bound) and below
 * the time a supervisor gives a process before it kills it. */
inline constexpr std::chrono::milliseconds exit_drain_bound{5000};

/* The bound for a path that has no reason to trust the process any more: a
 * fault or a guest kernel crash. */
inline constexpr std::chrono::milliseconds exit_drain_fault_bound{2000};

enum class ExitDrainOutcome {
	/* start_exit_drain() has not run, or could not. Nothing was waited for. */
	not_started,
	/* Another caller holds the drain: this one ends the process now. */
	already_under_way,
	/* Every callback returned in time. */
	settled,
	/* The bound ran out first. */
	timed_out,
};

/* The thread on which the drain began, as a token that pthread_self() gives
 * (compare it with a thread's own), or zero before one has. For a callback,
 * which runs on the drain thread: when the drain began on a thread of the
 * device it settles, that thread stands in its handler and finishes nothing,
 * so a wait for it is a wait for the bound. */
[[nodiscard]] std::uintptr_t exit_drain_caller() noexcept;

/* The token of the calling thread, as exit_drain_caller() reports one. */
[[nodiscard]] std::uintptr_t exit_drain_thread_token() noexcept;

/* What the process tells the owner of its session record of a fault of the
 * host's own code (device/guest_end/host_fault.hpp), once, from the handler:
 * the signal, the interrupted instruction and the faulting address. The
 * handler calls it after it has said what happened and before the socket
 * paths are removed and the host's GPU work is settled, so it only formats
 * into static storage and makes system calls. The device layer knows nothing
 * of the runtime that owns the record: the runtime names the observer. */
using HostFaultObserver = void (*)(int signal, std::uintptr_t program_counter,
	std::uintptr_t address) noexcept;

/* Names the observer from now on; null for none. Any thread. */
void set_host_fault_observer(HostFaultObserver observer) noexcept;

/* The observer, or null. Async-signal-safe. */
[[nodiscard]] HostFaultObserver host_fault_observer() noexcept;

/* Starts the thread that runs the callbacks. Once per process, before any
 * path that drains; false when the thread or its wake-up channel cannot be
 * made, and drain_before_exit() then reports not_started. */
[[nodiscard]] bool start_exit_drain() noexcept;

/* Runs every registered callback and waits for them, for at most `bound`.
 * Async-signal-safe: an atomic, write(), nanosleep() and the clock; the
 * callbacks run on the drain thread, not here. Only the first call drains;
 * a later one returns already_under_way while that is still going and the
 * first one's outcome after. */
ExitDrainOutcome drain_before_exit(std::chrono::milliseconds bound) noexcept;

} // namespace uml::device
