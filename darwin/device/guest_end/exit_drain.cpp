// SPDX-License-Identifier: GPL-2.0-or-later
#include "exit_drain.hpp"

#include <array>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <fcntl.h>
#include <mutex>
#include <pthread.h>
#include <signal.h>
#include <stdexcept>
#include <thread>
#include <unistd.h>

namespace uml::device {
namespace {

/* One device serves the guest of a process, and the unit tests build a few
 * side by side. */
constexpr std::size_t maximum_callbacks = 8;

struct Slot final {
	ExitDrainRegistration::Callback callback{};
	void *context{};
	/* When it registered: the callbacks run in this order, whichever slot a
	 * registration reused. */
	std::uint64_t order{};
};

/* Constant-initialized, so no guard variable stands on a path that may run in
 * a signal handler. The callbacks run under the lock, which makes
 * unregistering wait for a callback that is running. */
std::mutex table_mutex;
std::array<Slot, maximum_callbacks> table{};
std::uint64_t registrations = 0;

enum Phase : int { idle, running, done };

std::atomic<int> phase{idle};
std::atomic<int> outcome_of_first{static_cast<int>(ExitDrainOutcome::timed_out)};
/* The wake-up channel's write end, published once the thread is reading. */
std::atomic<int> wake_descriptor{-1};
/* Whether the callbacks have all returned, and the deadline the first caller
 * set, in nanoseconds of the steady clock. */
std::atomic<bool> callbacks_returned{false};
std::atomic<std::int64_t> deadline_nanoseconds{0};
/* The thread the first caller ran on. */
std::atomic<std::uintptr_t> caller_thread{0};
std::atomic<bool> thread_started{false};
std::atomic<HostFaultObserver> fault_observer{nullptr};
int wake_read_descriptor = -1;

[[nodiscard]] std::int64_t now_nanoseconds() noexcept
{
	return std::chrono::duration_cast<std::chrono::nanoseconds>(
		ExitDrainRegistration::Clock::now().time_since_epoch()).count();
}

void run_callbacks() noexcept
{
	using Clock = ExitDrainRegistration::Clock;
	const auto deadline = Clock::time_point{std::chrono::nanoseconds{
		deadline_nanoseconds.load(std::memory_order_acquire)}};
	std::lock_guard lock{table_mutex};
	/* In the order they registered, which a slot that was freed and taken
	 * again does not keep. */
	std::array<std::size_t, maximum_callbacks> order{};
	std::size_t count = 0;
	for (std::size_t index = 0; index < table.size(); ++index) {
		if (table[index].callback == nullptr)
			continue;
		std::size_t at = count++;
		while (at != 0 &&
		       table[order[at - 1]].order > table[index].order) {
			order[at] = order[at - 1];
			--at;
		}
		order[at] = index;
	}
	for (std::size_t position = 0; position < count; ++position) {
		const auto &slot = table[order[position]];
		const auto now = Clock::now();
		/* What the bound has used up is not started again. */
		if (now >= deadline)
			break;
		/* An equal share of what is left, and all of it for the last: a
		 * callback that does not settle takes its share and no more, and
		 * one that settles early leaves its time to the rest. */
		const auto share = (deadline - now) /
			static_cast<std::int64_t>(count - position);
		slot.callback(slot.context, now + share);
	}
}

void drain_thread() noexcept
{
	/* A signal goes to a thread that can answer it, not to this one. */
	sigset_t everything;
	sigfillset(&everything);
	(void)pthread_sigmask(SIG_BLOCK, &everything, nullptr);
	for (;;) {
		char request = 0;
		const ssize_t count = ::read(wake_read_descriptor, &request, 1);
		if (count < 0 && errno == EINTR)
			continue;
		if (count <= 0)
			return;
		run_callbacks();
		callbacks_returned.store(true, std::memory_order_release);
	}
}

} // namespace

void set_host_fault_observer(HostFaultObserver observer) noexcept
{
	fault_observer.store(observer, std::memory_order_release);
}

HostFaultObserver host_fault_observer() noexcept
{
	return fault_observer.load(std::memory_order_acquire);
}

ExitDrainRegistration::ExitDrainRegistration(Callback callback, void *context)
{
	if (callback == nullptr)
		throw std::invalid_argument("exit drain callback is null");
	std::lock_guard lock{table_mutex};
	for (std::size_t index = 0; index < table.size(); ++index) {
		if (table[index].callback != nullptr)
			continue;
		table[index] = {callback, context, ++registrations};
		slot_ = static_cast<int>(index);
		return;
	}
	throw std::length_error("no free exit drain callback slot");
}

ExitDrainRegistration::~ExitDrainRegistration()
{
	std::lock_guard lock{table_mutex};
	table[static_cast<std::size_t>(slot_)] = {};
}

std::uintptr_t exit_drain_caller() noexcept
{
	return caller_thread.load(std::memory_order_acquire);
}

std::uintptr_t exit_drain_thread_token() noexcept
{
	return reinterpret_cast<std::uintptr_t>(::pthread_self());
}

bool start_exit_drain() noexcept
{
	if (thread_started.exchange(true, std::memory_order_acq_rel))
		return wake_descriptor.load(std::memory_order_acquire) >= 0;
	int channel[2];
	if (::pipe(channel) != 0)
		return false;
	for (const int descriptor : channel)
		(void)::fcntl(descriptor, F_SETFD, FD_CLOEXEC);
	wake_read_descriptor = channel[0];
	/* The thread starts with every signal blocked, not a moment later: a
	 * signal that reached it before its own mask was set would stand in its
	 * handler waiting for the callbacks that only this thread runs. The
	 * mask is the creating thread's at that point, restored once the thread
	 * exists. */
	sigset_t everything, previous;
	sigfillset(&everything);
	(void)pthread_sigmask(SIG_BLOCK, &everything, &previous);
	bool created = true;
	try {
		std::thread{drain_thread}.detach();
	} catch (...) {
		created = false;
	}
	(void)pthread_sigmask(SIG_SETMASK, &previous, nullptr);
	if (!created) {
		::close(channel[0]);
		::close(channel[1]);
		return false;
	}
	wake_descriptor.store(channel[1], std::memory_order_release);
	return true;
}

ExitDrainOutcome drain_before_exit(std::chrono::milliseconds bound) noexcept
{
	const int descriptor = wake_descriptor.load(std::memory_order_acquire);
	if (descriptor < 0)
		return ExitDrainOutcome::not_started;
	int expected = idle;
	if (!phase.compare_exchange_strong(expected, running,
		    std::memory_order_acq_rel)) {
		if (expected == running)
			return ExitDrainOutcome::already_under_way;
		return static_cast<ExitDrainOutcome>(
			outcome_of_first.load(std::memory_order_acquire));
	}
	caller_thread.store(exit_drain_thread_token(), std::memory_order_release);
	const auto begun = now_nanoseconds();
	const auto limit = begun +
		std::chrono::duration_cast<std::chrono::nanoseconds>(bound).count();
	deadline_nanoseconds.store(limit, std::memory_order_release);
	const char request = 1;
	while (::write(descriptor, &request, 1) < 0 && errno == EINTR) {
	}
	/* The wait is a sleep in slices, which a signal handler may do and a
	 * condition variable may not. */
	constexpr timespec slice{0, 500'000};
	bool returned = callbacks_returned.load(std::memory_order_acquire);
	while (!returned && now_nanoseconds() < limit) {
		(void)::nanosleep(&slice, nullptr);
		returned = callbacks_returned.load(std::memory_order_acquire);
	}
	const auto result = returned ? ExitDrainOutcome::settled :
					  ExitDrainOutcome::timed_out;
	outcome_of_first.store(static_cast<int>(result), std::memory_order_release);
	/* A drain that timed out is still running: a later caller is told so,
	 * and ends the process. */
	if (returned)
		phase.store(done, std::memory_order_release);
	return result;
}

} // namespace uml::device
