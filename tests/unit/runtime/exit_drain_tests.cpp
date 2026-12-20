// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * The exit drain: the bounded wait, before the process ends without unwinding,
 * for what a device handed to the host's GPU. A process that ends with that
 * work open stays in the host's kernel until it is over, so every end that
 * unwinds nothing (the guest kernel's exit, a terminating signal) settles it
 * first, after what must outlive the process is dealt with, and within a
 * bound.
 *
 * Each case runs in a forked child, because the drain is once per process and
 * the ends under test end the process. The device is a stand-in: a callback
 * that notes when it runs and what it finds, and may never return. Nothing
 * here touches a GPU.
 *
 * The cases fail when the callbacks do not run in registration order and off
 * the caller's thread; when a callback that never returns holds the caller
 * past the bound, or a second caller waits; when the signal path runs the
 * drain before the socket paths are removed, or not at all; when a second
 * signal waits for the first one's bound; and when the guest kernel's exit
 * skips the drain or runs it before the socket paths are removed; when a host
 * fault, the guest kernel's crash or a hibernation that cannot be restored
 * ends without settling the device (after the socket paths, within the fault
 * bound), or a fault on a thread of the device does not say where it began, or
 * the end that leaves the crash report to the system does not hand the signal
 * on.
 */
#include "device/guest_end/end_on_unwind.hpp"
#include "device/guest_end/exit_drain.hpp"
#include "device/guest_end/host_fault.hpp"
#include "device/sockets/socket_paths.hpp"
#include "guest_hibernation.hpp"
#include "platform/guest_timer_mask.hpp"
#include "require.hpp"
#include "scratch_directory.hpp"
#include "uml_darwin_host.h"

#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <optional>
#include <pthread.h>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/ucontext.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <sysexits.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <poll.h>

namespace {

using namespace std::chrono_literals;
using uml::device::ExitDrainOutcome;
using uml::device::ExitDrainRegistration;
using uml::testing::require;
using Clock = std::chrono::steady_clock;

/* The write end of the pipe the child reports on; async-signal-safe to use. */
int events = -1;

void emit(std::string_view line) noexcept
{
	(void)::write(events, line.data(), line.size());
	(void)::write(events, "\n", 1);
}

[[nodiscard]] const char *name_of(ExitDrainOutcome outcome) noexcept
{
	switch (outcome) {
	case ExitDrainOutcome::not_started: return "not_started";
	case ExitDrainOutcome::already_under_way: return "already_under_way";
	case ExitDrainOutcome::settled: return "settled";
	case ExitDrainOutcome::timed_out: return "timed_out";
	}
	return "?";
}

/* A stand-in for a device with work on the host's GPU. */
struct StandIn final {
	const char *name = "device";
	/* The path whose presence the callback reports. */
	const char *watched = nullptr;
	/* Never returns, and ignores its deadline. */
	bool never_returns = false;
	/* Returns at its deadline, as a callback that keeps its contract does. */
	bool until_deadline = false;
	/* Keeps working past its deadline, as one that breaks its contract
	 * does. */
	bool sleeps_past_deadline = false;
	std::thread::id caller;
	/* The token of the thread the drain is expected to begin on. */
	std::uintptr_t caller_token = 0;
};

void stand_in(void *context, Clock::time_point deadline) noexcept
{
	auto &self = *static_cast<StandIn *>(context);
	std::string line = std::string{"callback "} + self.name;
	line += std::this_thread::get_id() == self.caller ? " on-caller" :
							    " off-caller";
	if (self.watched != nullptr) {
		struct stat status {};
		line += ::lstat(self.watched, &status) == 0 ? " path=present" :
							     " path=gone";
	}
	const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
		deadline - Clock::now()).count();
	line += left > 0 ? " deadline=ahead" : " deadline=passed";
	line += " share=" + std::to_string(left);
	if (self.caller_token != 0)
		line += uml::device::exit_drain_caller() == self.caller_token ?
				" began=expected" : " began=elsewhere";
	sigset_t mask;
	(void)::pthread_sigmask(SIG_BLOCK, nullptr, &mask);
	line += sigismember(&mask, SIGTERM) == 1 ? " mask=blocked" :
						    " mask=open";
	emit(line);
	if (self.never_returns)
		for (;;)
			::sleep(1);
	if (self.until_deadline)
		std::this_thread::sleep_until(deadline);
	if (self.sleeps_past_deadline)
		std::this_thread::sleep_until(deadline + 200ms);
	emit(std::string{"returned "} + self.name);
}

struct Result final {
	std::string events;
	int status = 0;
	std::chrono::milliseconds waited{};
};

class Child final {
public:
	/* Runs `body` in a forked child with the events pipe; the child ends
	 * with the status the body's exit gives, or 99 if it returns. */
	template<typename Body> explicit Child(Body &&body)
	{
		int channel[2];
		require(::pipe(channel) == 0, "pipe failed");
		std::fflush(nullptr);
		pid_ = ::fork();
		require(pid_ >= 0, "fork failed");
		if (pid_ == 0) {
			(void)::close(channel[0]);
			events = channel[1];
			/* A case that fails ends its binary at once and cannot end
			 * this child, which would wait for a signal or a device that
			 * never settles for ever. */
			(void)::alarm(60);
			body();
			::_exit(99);
		}
		(void)::close(channel[1]);
		read_ = channel[0];
	}

	~Child()
	{
		if (!reaped_) {
			/* A child the case did not finish is ended: it is this
			 * test's own, by the pid fork() returned. */
			(void)::kill(pid_, SIGKILL);
			int ignored = 0;
			(void)::waitpid(pid_, &ignored, 0);
		}
		(void)::close(read_);
	}

	Child(const Child &) = delete;
	Child &operator=(const Child &) = delete;

	/* Reads until `needle` shows in what the child has said, or `limit`. */
	[[nodiscard]] bool wait_for(std::string_view needle,
		std::chrono::milliseconds limit)
	{
		const auto deadline = Clock::now() + limit;
		while (text_.find(needle) == std::string::npos) {
			const auto left = std::chrono::duration_cast<
				std::chrono::milliseconds>(deadline - Clock::now());
			if (left.count() <= 0)
				return false;
			pollfd wait{read_, POLLIN, 0};
			if (::poll(&wait, 1, static_cast<int>(left.count())) <= 0)
				continue;
			char buffer[512];
			const auto count = ::read(read_, buffer, sizeof(buffer));
			if (count <= 0)
				return text_.find(needle) != std::string::npos;
			text_.append(buffer, static_cast<std::size_t>(count));
		}
		return true;
	}

	void signal(int number) { require(::kill(pid_, number) == 0); }

	/* The child's end within `limit`, with everything it said. */
	[[nodiscard]] Result finish(std::chrono::milliseconds limit)
	{
		const auto begun = Clock::now();
		int status = 0;
		for (;;) {
			const pid_t done = ::waitpid(pid_, &status, WNOHANG);
			if (done == pid_) {
				reaped_ = true;
				break;
			}
			require(done == 0, "waitpid failed");
			require(Clock::now() - begun < limit,
				"the child did not end in time");
			std::this_thread::sleep_for(2ms);
		}
		const auto waited = std::chrono::duration_cast<
			std::chrono::milliseconds>(Clock::now() - begun);
		/* What it wrote before it ended. */
		(void)wait_for("\x01never", 0ms);
		for (;;) {
			pollfd wait{read_, POLLIN, 0};
			if (::poll(&wait, 1, 0) <= 0)
				break;
			char buffer[512];
			const auto count = ::read(read_, buffer, sizeof(buffer));
			if (count <= 0)
				break;
			text_.append(buffer, static_cast<std::size_t>(count));
		}
		return Result{text_, status, waited};
	}

private:
	pid_t pid_ = -1;
	int read_ = -1;
	bool reaped_ = false;
	std::string text_;
};

[[nodiscard]] bool has(const Result &result, std::string_view text)
{
	return result.events.find(text) != std::string::npos;
}

[[nodiscard]] std::size_t where(const Result &result, std::string_view text)
{
	return result.events.find(text);
}

[[nodiscard]] bool died_of(const Result &result, int signal)
{
	return WIFSIGNALED(result.status) && WTERMSIG(result.status) == signal;
}

void require_events(const Result &result, bool condition,
	std::string_view message)
{
	if (!condition) {
		std::fprintf(stderr, "child said:\n%s\n", result.events.c_str());
		uml::testing::fail(message);
	}
}

/* A bound Unix socket at `path`, adopted, so that the termination path has
 * something to remove. */
int bound_socket(const std::string &path)
{
	::unlink(path.c_str());
	const int descriptor = ::socket(AF_UNIX, SOCK_STREAM, 0);
	require(descriptor >= 0);
	sockaddr_un address {};
	address.sun_family = AF_UNIX;
	require(path.size() < sizeof(address.sun_path));
	std::memcpy(address.sun_path, path.c_str(), path.size() + 1U);
	require(::bind(descriptor, reinterpret_cast<const sockaddr *>(&address),
		       sizeof(address)) == 0);
	return descriptor;
}

[[nodiscard]] const std::filesystem::path &socket_directory()
{
	static const uml::testing::ScratchSubdirectory directory {
		"uml-exit-drain.XXXXXX", uml::testing::socket_scratch_parent()};
	return directory.path();
}

/* Before start_exit_drain() a drain waits for nothing. */
void test_nothing_is_started_nothing_is_waited_for()
{
	Child child{[] {
		const auto outcome = uml::device::drain_before_exit(10s);
		emit(std::string{"outcome "} + name_of(outcome));
		::_exit(0);
	}};
	const auto result = child.finish(20s);
	require_events(result, has(result, "outcome not_started"),
		"a drain with no thread was not reported as not started");
}

/* The callbacks run in registration order, on the drain thread, with a
 * deadline ahead of them; the caller returns once they have; a later call
 * runs nothing again. */
void test_the_callbacks_run_in_order_off_the_callers_thread()
{
	Child child{[] {
		require(uml::device::start_exit_drain());
		StandIn first{.name = "first", .caller = std::this_thread::get_id()};
		StandIn second{.name = "second", .caller = std::this_thread::get_id()};
		const ExitDrainRegistration one{stand_in, &first};
		const ExitDrainRegistration two{stand_in, &second};
		const auto begun = Clock::now();
		const auto outcome = uml::device::drain_before_exit(10s);
		emit(std::string{"outcome "} + name_of(outcome));
		emit(Clock::now() - begun < 5s ? "quick" : "slow");
		const auto again = uml::device::drain_before_exit(10s);
		emit(std::string{"again "} + name_of(again));
		::_exit(0);
	}};
	const auto result = child.finish(30s);
	require_events(result, has(result, "outcome settled"),
		"the drain did not settle");
	require_events(result, has(result, "callback first off-caller"),
		"the first callback did not run off the caller's thread");
	require_events(result, has(result, "callback second off-caller"),
		"the second callback did not run off the caller's thread");
	require_events(result,
		where(result, "callback first") < where(result, "callback second"),
		"the callbacks did not run in registration order");
	require_events(result, has(result, "deadline=ahead"),
		"a callback was given no time");
	require_events(result, has(result, "quick"),
		"a drain of ready callbacks was slow");
	require_events(result, has(result, "again settled"),
		"a later drain did not report the first one's outcome");
	require_events(result,
		result.events.find("callback first") ==
			result.events.rfind("callback first"),
		"a later drain ran the callbacks again");
}

void test_an_unregistered_callback_is_not_called()
{
	Child child{[] {
		require(uml::device::start_exit_drain());
		StandIn gone{.name = "gone", .caller = std::this_thread::get_id()};
		{
			const ExitDrainRegistration registration{stand_in, &gone};
		}
		StandIn kept{.name = "kept", .caller = std::this_thread::get_id()};
		const ExitDrainRegistration registration{stand_in, &kept};
		(void)uml::device::drain_before_exit(10s);
		::_exit(0);
	}};
	const auto result = child.finish(30s);
	require_events(result, !has(result, "callback gone"),
		"an unregistered callback was called");
	require_events(result, has(result, "callback kept"),
		"a registered callback was not called");
}

/* A device that never settles holds the caller for the bound and no longer;
 * a second caller does not wait at all. */
void test_the_bound_holds_when_nothing_settles()
{
	Child child{[] {
		require(uml::device::start_exit_drain());
		StandIn stuck{.name = "stuck", .never_returns = true,
			.caller = std::this_thread::get_id()};
		const ExitDrainRegistration registration{stand_in, &stuck};
		const auto begun = Clock::now();
		const auto outcome = uml::device::drain_before_exit(400ms);
		const auto waited = std::chrono::duration_cast<
			std::chrono::milliseconds>(Clock::now() - begun).count();
		emit(std::string{"outcome "} + name_of(outcome));
		emit("waited " + std::to_string(waited));
		const auto second_begun = Clock::now();
		const auto second = uml::device::drain_before_exit(10s);
		const auto second_waited = std::chrono::duration_cast<
			std::chrono::milliseconds>(Clock::now() - second_begun)
							   .count();
		emit(std::string{"second "} + name_of(second));
		emit("second_waited " + std::to_string(second_waited));
		::_exit(0);
	}};
	const auto result = child.finish(30s);
	require_events(result, has(result, "outcome timed_out"),
		"a drain that nothing settled was not reported as timed out");
	const auto at = where(result, "waited ");
	require_events(result, at != std::string::npos, "no wait was reported");
	const auto waited = std::stoll(result.events.substr(at + 7));
	require_events(result, waited >= 380 && waited < 4000,
		"the caller was not held for the bound and no longer");
	require_events(result, has(result, "second already_under_way"),
		"a second caller did not find the drain taken");
	const auto second_at = where(result, "second_waited ");
	require_events(result, std::stoll(result.events.substr(second_at + 14)) < 200,
		"a second caller waited");
}

/* What the bound has used up is not started: the first callback works past
 * the whole bound (which its contract forbids), the second has none left. */
void test_a_callback_the_bound_has_used_up_is_not_started()
{
	Child child{[] {
		require(uml::device::start_exit_drain());
		StandIn slow{.name = "slow", .sleeps_past_deadline = true,
			.caller = std::this_thread::get_id()};
		StandIn late{.name = "late", .caller = std::this_thread::get_id()};
		const ExitDrainRegistration one{stand_in, &slow};
		const ExitDrainRegistration two{stand_in, &late};
		const auto outcome = uml::device::drain_before_exit(300ms);
		emit(std::string{"outcome "} + name_of(outcome));
		/* Long enough for a callback wrongly started at the deadline to
		 * say so. */
		std::this_thread::sleep_for(500ms);
		::_exit(0);
	}};
	const auto result = child.finish(30s);
	require_events(result, has(result, "callback slow"),
		"the first callback did not run");
	require_events(result, !has(result, "callback late"),
		"a callback was started after the bound had run out");
}

/* A callback has an equal share of what is left and the last one has all of
 * it: the first that keeps to its deadline leaves the second the rest, so a
 * callback that cannot settle cannot starve the one behind it. */
void test_a_callback_gets_a_share_and_the_next_one_the_rest()
{
	Child child{[] {
		require(uml::device::start_exit_drain());
		StandIn slow{.name = "slow", .until_deadline = true,
			.caller = std::this_thread::get_id()};
		StandIn last{.name = "last", .caller = std::this_thread::get_id()};
		const ExitDrainRegistration one{stand_in, &slow};
		const ExitDrainRegistration two{stand_in, &last};
		const auto outcome = uml::device::drain_before_exit(2000ms);
		emit(std::string{"outcome "} + name_of(outcome));
		::_exit(0);
	}};
	const auto result = child.finish(30s);
	require_events(result, has(result, "callback slow") &&
			has(result, "callback last"),
		"a callback that used its whole share starved the next one");
	require_events(result, has(result, "outcome settled"),
		"the drain did not settle");
	const auto share_of = [&](std::string_view name) {
		const auto line = where(result, std::string{"callback "}.append(name));
		const auto at = result.events.find("share=", line);
		return std::stoll(result.events.substr(at + 6));
	};
	const auto first_share = share_of("slow");
	const auto last_share = share_of("last");
	require_events(result, first_share > 700 && first_share <= 1000,
		"the first of two callbacks was not given half of the bound");
	require_events(result, last_share > 700,
		"the last callback was not given what the first left");
}

/* The callbacks run in the order they registered, which a slot that was freed
 * and taken again does not keep. */
void test_callbacks_run_in_registration_order_after_a_slot_is_reused()
{
	Child child{[] {
		require(uml::device::start_exit_drain());
		StandIn a{.name = "a", .caller = std::this_thread::get_id()};
		StandIn b{.name = "b", .caller = std::this_thread::get_id()};
		StandIn c{.name = "c", .caller = std::this_thread::get_id()};
		std::optional<ExitDrainRegistration> first{std::in_place, stand_in, &a};
		const ExitDrainRegistration second{stand_in, &b};
		/* a's slot is free and c takes it, ahead of b in the table. */
		first.reset();
		const ExitDrainRegistration third{stand_in, &c};
		(void)uml::device::drain_before_exit(10s);
		::_exit(0);
	}};
	const auto result = child.finish(30s);
	require_events(result, !has(result, "callback a"),
		"an unregistered callback was called");
	require_events(result, has(result, "callback b") &&
			has(result, "callback c"),
		"a registered callback was not called");
	require_events(result,
		where(result, "callback b") < where(result, "callback c"),
		"a callback that registered later ran first, in a reused slot");
}

/* The drain tells its callbacks which thread it began on, which is the
 * caller's in the one case and another thread's in the other. */
void test_the_drain_reports_the_thread_it_began_on()
{
	Child child{[] {
		require(uml::device::start_exit_drain());
		require(uml::device::exit_drain_caller() == 0,
			"a caller before any drain");
		StandIn device{.name = "gpu", .caller = std::this_thread::get_id(),
			.caller_token = 0};
		device.caller_token = uml::device::exit_drain_thread_token();
		const ExitDrainRegistration registration{stand_in, &device};
		/* Begun on a thread of its own, as a fault in a device's thread is. */
		std::thread other{[&] {
			device.caller_token = uml::device::exit_drain_thread_token();
			(void)uml::device::drain_before_exit(10s);
		}};
		other.join();
		emit(uml::device::exit_drain_caller() ==
				     uml::device::exit_drain_thread_token() ?
			     "main=caller" : "main=not-caller");
		::_exit(0);
	}};
	const auto result = child.finish(30s);
	require_events(result, has(result, "began=expected"),
		"the callback was not told which thread the drain began on");
	require_events(result, has(result, "main=not-caller"),
		"the caller was reported as the thread that did not begin it");
}

/* The drain thread starts with every signal blocked, and the thread that
 * started it keeps its own mask. */
void test_the_drain_thread_starts_blocked_and_the_creator_keeps_its_mask()
{
	Child child{[] {
		sigset_t mine;
		sigemptyset(&mine);
		sigaddset(&mine, SIGUSR1);
		require(::pthread_sigmask(SIG_SETMASK, &mine, nullptr) == 0);
		require(uml::device::start_exit_drain());
		sigset_t now;
		require(::pthread_sigmask(SIG_BLOCK, nullptr, &now) == 0);
		emit(sigismember(&now, SIGUSR1) == 1 &&
				     sigismember(&now, SIGTERM) == 0 ?
			     "creator=unchanged" : "creator=changed");
		StandIn device{.name = "gpu", .caller = std::this_thread::get_id()};
		const ExitDrainRegistration registration{stand_in, &device};
		(void)uml::device::drain_before_exit(10s);
		::_exit(0);
	}};
	const auto result = child.finish(30s);
	require_events(result, has(result, "creator=unchanged"),
		"starting the drain changed the creating thread's mask");
	require_events(result, has(result, "mask=blocked"),
		"the drain thread does not block the termination signals");
}

/* A thread a service starts inside the scope never takes a signal that ends
 * the process (nor the guest's timer); the thread that made it gets its own
 * mask back. */
void test_a_service_thread_blocks_the_signals_that_end_the_process()
{
	std::atomic<int> seen{0};
	{
		const uml::platform::ScopedServiceThreadMask mask{"a test thread"};
		std::thread service{[&] {
			sigset_t blocked;
			(void)::pthread_sigmask(SIG_BLOCK, nullptr, &blocked);
			int count = 0;
			for (const int signal : {SIGALRM, SIGHUP, SIGINT, SIGQUIT, SIGTERM})
				count += sigismember(&blocked, signal) == 1;
			seen = count;
		}};
		service.join();
	}
	require(seen == 5, "a service thread does not block every signal that "
			   "ends the process and the guest's timer");
	sigset_t creator;
	(void)::pthread_sigmask(SIG_BLOCK, nullptr, &creator);
	for (const int signal : {SIGALRM, SIGHUP, SIGINT, SIGQUIT, SIGTERM})
		require(sigismember(&creator, signal) == 0,
			"the creating thread kept a signal blocked");
	/* A fault is not among them: it comes from the thread that made it. */
	std::thread other{[&] {
		sigset_t blocked;
		(void)::pthread_sigmask(SIG_BLOCK, nullptr, &blocked);
		seen = sigismember(&blocked, SIGSEGV) == 1 ? 1 : 0;
	}};
	other.join();
	require(seen == 0, "a thread created outside the scope blocks a fault");
}

struct Signalled final {
	StandIn device;
	std::chrono::milliseconds bound;
};
Signalled signalled;

void drain_with_signalled_bound(int) noexcept
{
	const auto outcome = uml::device::drain_before_exit(signalled.bound);
	emit(std::string{"hook "} + name_of(outcome));
}

/* A child that adopts a socket path, installs the signal path with the
 * drain as its hook, registers `device` and waits to be signalled. */
template<bool WithHook> void signal_child(StandIn device,
	std::chrono::milliseconds bound, const std::string &path)
{
	const int descriptor = bound_socket(path);
	uml::device::SocketPath guard{path};
	guard.adopt();
	require(uml::device::start_exit_drain());
	device.caller = std::this_thread::get_id();
	device.watched = path.c_str();
	signalled = Signalled{device, bound};
	const ExitDrainRegistration registration{stand_in, &signalled.device};
	if constexpr (WithHook)
		uml::device::install_socket_path_signal_cleanup(
			drain_with_signalled_bound);
	else
		uml::device::install_socket_path_signal_cleanup();
	(void)descriptor;
	emit("ready");
	for (;;)
		::pause();
}

/* The first termination signal settles the device after the socket paths are
 * gone and before the default action, which still ends the process by that
 * signal. */
void test_a_termination_signal_settles_after_the_paths_and_before_the_end()
{
	const auto path = (socket_directory() / "signal.sock").string();
	Child child{[&] { signal_child<true>(StandIn{.name = "gpu"}, 5s, path); }};
	require(child.wait_for("ready", 20s), "the child did not start");
	child.signal(SIGTERM);
	const auto result = child.finish(30s);
	require_events(result, died_of(result, SIGTERM),
		"the process did not end by the signal that was sent");
	require_events(result, has(result, "callback gpu"),
		"the signal did not reach the device");
	require_events(result, has(result, "path=gone"),
		"the device was settled before the socket paths were removed");
	require_events(result, has(result, "hook settled"),
		"the signal path did not wait for the device");
	require_events(result,
		where(result, "returned gpu") < where(result, "hook settled"),
		"the signal path did not wait for the device's return");
}

/* Without a hook the signal path is what it was: at once, and the device is
 * never asked. */
void test_without_a_hook_the_signal_path_ends_at_once()
{
	const auto path = (socket_directory() / "plain.sock").string();
	Child child{[&] { signal_child<false>(StandIn{.name = "gpu"}, 5s, path); }};
	require(child.wait_for("ready", 20s), "the child did not start");
	child.signal(SIGTERM);
	const auto result = child.finish(30s);
	require_events(result, died_of(result, SIGTERM),
		"the process did not end by the signal that was sent");
	require_events(result, !has(result, "callback gpu"),
		"a signal path with no hook asked the device");
}

/* A device that never settles delays the first signal's end by the bound. */
void test_the_signal_path_waits_the_bound_when_nothing_settles()
{
	const auto path = (socket_directory() / "bound.sock").string();
	Child child{[&] {
		signal_child<true>(StandIn{.name = "gpu", .never_returns = true},
			500ms, path);
	}};
	require(child.wait_for("ready", 20s), "the child did not start");
	child.signal(SIGTERM);
	const auto result = child.finish(30s);
	require_events(result, died_of(result, SIGTERM),
		"the process did not end by the signal that was sent");
	require_events(result, has(result, "hook timed_out"),
		"the bound was not reported");
	require_events(result, result.waited < 8s,
		"the signal path outlasted its bound");
}

/* The second signal does not wait for the first one's bound. */
void test_a_second_signal_ends_the_process_without_waiting()
{
	const auto path = (socket_directory() / "second.sock").string();
	Child child{[&] {
		signal_child<true>(StandIn{.name = "gpu", .never_returns = true},
			60s, path);
	}};
	require(child.wait_for("ready", 20s), "the child did not start");
	child.signal(SIGTERM);
	require(child.wait_for("callback gpu", 20s),
		"the first signal did not reach the device");
	const auto second = Clock::now();
	child.signal(SIGTERM);
	const auto result = child.finish(30s);
	require_events(result, died_of(result, SIGTERM),
		"the process did not end by the signal that was sent");
	require_events(result, Clock::now() - second < 10s,
		"the second signal waited for the first one's bound");
	/* The second signal's own entry into the handler finds the drain taken
	 * and ends the process; the first one's wait never finished. */
	require_events(result, has(result, "hook already_under_way"),
		"the second signal did not find the drain taken");
	require_events(result, !has(result, "hook settled") &&
			!has(result, "hook timed_out"),
		"the first signal's wait finished before the second ended it");
}

/* A different second signal is a second signal too. */
void test_a_different_second_signal_ends_the_process_without_waiting()
{
	const auto path = (socket_directory() / "other.sock").string();
	Child child{[&] {
		signal_child<true>(StandIn{.name = "gpu", .never_returns = true},
			60s, path);
	}};
	require(child.wait_for("ready", 20s), "the child did not start");
	child.signal(SIGTERM);
	require(child.wait_for("callback gpu", 20s),
		"the first signal did not reach the device");
	child.signal(SIGINT);
	const auto result = child.finish(30s);
	require_events(result, WIFSIGNALED(result.status),
		"the process did not end by a signal");
	require_events(result, has(result, "hook already_under_way"),
		"the second signal did not find the drain taken");
	require_events(result, !has(result, "hook settled") &&
			!has(result, "hook timed_out"),
		"the first signal's wait finished before the second ended it");
	require_events(result, result.waited < 10s,
		"the second signal waited for the first one's bound");
}

/* The guest kernel's exit (its own SIGINT and SIGTERM handler ends in it)
 * settles the device after the socket paths are gone, and ends with the
 * kernel's status. */
void test_the_guest_kernels_exit_settles_after_the_paths()
{
	const auto path = (socket_directory() / "exit.sock").string();
	Child child{[&] {
		const int descriptor = bound_socket(path);
		uml::device::SocketPath guard{path};
		guard.adopt();
		require(uml::device::start_exit_drain());
		StandIn device{.name = "gpu", .watched = path.c_str(),
			.caller = std::this_thread::get_id()};
		const ExitDrainRegistration registration{stand_in, &device};
		(void)descriptor;
		darwin_uml_exit(7, nullptr);
	}};
	const auto result = child.finish(30s);
	require_events(result, WIFEXITED(result.status) &&
			WEXITSTATUS(result.status) == 7,
		"the exit did not end with the kernel's status");
	require_events(result, has(result, "callback gpu"),
		"the kernel's exit did not settle the device");
	require_events(result, has(result, "path=gone"),
		"the device was settled before the socket paths were removed");
	require_events(result, has(result, "returned gpu"),
		"the exit did not wait for the device");
}

/* A launch that an exception leaves is ended once, as its own end is; one that
 * is left without an exception is not ended by the guard. */
struct EndedOnce final {
	int finished = 0;
	void finish() noexcept { ++finished; }
};

void test_a_launch_an_exception_leaves_is_ended()
{
	EndedOnce launch;
	try {
		const uml::device::EndOnUnwind guard{launch};
		throw std::runtime_error("the run failed");
	} catch (const std::runtime_error &) {
	}
	require(launch.finished == 1, "a launch that an exception left was not ended");

	EndedOnce normal;
	{
		const uml::device::EndOnUnwind guard{normal};
	}
	require(normal.finished == 0, "a launch left without an exception was ended");

	/* A guard destroyed while another exception unwinds above it, as in a
	 * destructor that runs during an unwind, does not end it. */
	EndedOnce nested;
	struct Inner final {
		EndedOnce &launch;
		~Inner() { const uml::device::EndOnUnwind guard{launch}; }
	};
	try {
		const Inner inner{nested};
		throw std::runtime_error("the run failed");
	} catch (const std::runtime_error &) {
	}
	require(nested.finished == 0, "a guard built during an unwind ended the launch");
}

/* ---- The ends that have a handler of their own: host faults, the guest
 * kernel's crash, and a hibernation that cannot be restored. */

/* A child that has adopted a socket path and registered a device, with its
 * standard error on the events pipe: the fault line is one of the events. */
void prepare_fault_child(const StandIn &device_template,
	const std::string &path, StandIn &device, int &descriptor,
	uml::device::SocketPath &guard)
{
	(void)::dup2(events, STDERR_FILENO);
	descriptor = bound_socket(path);
	guard.adopt();
	require(uml::device::start_exit_drain());
	device = device_template;
	device.caller = std::this_thread::get_id();
	device.watched = path.c_str();
}

/* A fault settles the device after the socket paths are gone, says what
 * happened, and the process ends with the status the launcher reports. */
void test_a_fault_settles_the_device_and_ends_with_the_status()
{
	const auto path = (socket_directory() / "fault.sock").string();
	Child child{[&] {
		StandIn device;
		int descriptor = -1;
		uml::device::SocketPath guard{path};
		prepare_fault_child(StandIn{.name = "gpu"}, path, device,
			descriptor, guard);
		const ExitDrainRegistration registration{stand_in, &device};
		uml::device::install_host_faults(
			uml::device::HostFaultEnd::exit_process);
		(void)descriptor;
		(void)::pthread_kill(::pthread_self(), SIGSEGV);
		::pause();
	}};
	const auto result = child.finish(30s);
	require_events(result, WIFEXITED(result.status) &&
			WEXITSTATUS(result.status) == 128 + SIGSEGV,
		"a fault did not end with the status of its signal");
	require_events(result, has(result, "Darwin UML host signal 11 at pc=0x"),
		"a fault did not say what happened");
	require_events(result, has(result, "callback gpu"),
		"a fault did not settle the device");
	require_events(result, has(result, "path=gone"),
		"the device was settled before the socket paths were removed");
	require_events(result, has(result, "returned gpu"),
		"a fault did not wait for the device");
}

/* The path the observer looks at when a fault tells it. */
const char *observed_path = nullptr;

void observe_fault(int signal, std::uintptr_t program_counter,
	std::uintptr_t address) noexcept
{
	struct stat status {};
	char line[96];
	(void)std::snprintf(line, sizeof(line),
		"observer signal=%d pc=%s address=%s path=%s", signal,
		program_counter != 0 ? "set" : "zero",
		address == 0 ? "zero" : "set",
		::lstat(observed_path, &status) == 0 ? "present" : "gone");
	emit(line);
}

/* Whatever owns the record of the session is told of a fault, with the
 * signal and where it was taken, before the socket paths are removed and the
 * device is settled: the rest of the end may take the process with it. */
void test_a_fault_tells_the_observer_first()
{
	const auto path = (socket_directory() / "observer.sock").string();
	Child child{[&] {
		StandIn device;
		int descriptor = -1;
		uml::device::SocketPath guard{path};
		prepare_fault_child(StandIn{.name = "gpu"}, path, device,
			descriptor, guard);
		const ExitDrainRegistration registration{stand_in, &device};
		observed_path = path.c_str();
		uml::device::set_host_fault_observer(&observe_fault);
		uml::device::install_host_faults(
			uml::device::HostFaultEnd::exit_process);
		(void)descriptor;
		(void)::pthread_kill(::pthread_self(), SIGSEGV);
		::pause();
	}};
	const auto result = child.finish(30s);
	require_events(result, has(result, "observer signal=11 pc=set"),
		"the observer was not told of the fault");
	require_events(result, has(result, "path=present"),
		"the observer was told after the socket paths were removed");
	require_events(result,
		where(result, "observer signal=11") < where(result, "callback gpu"),
		"the observer was told after the device was settled");
	require_events(result, WIFEXITED(result.status) &&
			WEXITSTATUS(result.status) == 128 + SIGSEGV,
		"a fault with an observer did not end with the status of its signal");
}

/* A fault with no observer ends as it did. */
void test_a_fault_with_no_observer_ends_as_before()
{
	require(uml::device::host_fault_observer() == nullptr,
		"an observer was named before any was set");
	uml::device::set_host_fault_observer(&observe_fault);
	require(uml::device::host_fault_observer() == &observe_fault,
		"the observer was not kept");
	uml::device::set_host_fault_observer(nullptr);
	require(uml::device::host_fault_observer() == nullptr,
		"the observer was not cleared");
}

/* The renderer's or a driver's fault is raised on the thread that made it,
 * which stands in the handler: the drain says so to the device, and a device
 * that would wait for that thread does not. */
void test_a_fault_on_a_thread_of_the_device_says_where_it_began()
{
	const auto path = (socket_directory() / "thread.sock").string();
	Child child{[&] {
		StandIn device;
		int descriptor = -1;
		uml::device::SocketPath guard{path};
		prepare_fault_child(StandIn{.name = "gpu"}, path, device,
			descriptor, guard);
		const ExitDrainRegistration registration{stand_in, &device};
		uml::device::install_host_faults(
			uml::device::HostFaultEnd::exit_process);
		(void)descriptor;
		std::thread faulting{[&] {
			device.caller_token = uml::device::exit_drain_thread_token();
			(void)::pthread_kill(::pthread_self(), SIGSEGV);
			::pause();
		}};
		faulting.join();
	}};
	const auto result = child.finish(30s);
	require_events(result, has(result, "began=expected"),
		"the drain did not report the thread the fault was raised on");
	require_events(result, has(result, "returned gpu"),
		"a fault on that thread did not settle the device");
	require_events(result, WIFEXITED(result.status) &&
			WEXITSTATUS(result.status) == 128 + SIGSEGV,
		"a fault on another thread did not end with its status");
}

/* A device that never settles delays a fault's end by the fault bound. */
void test_a_fault_waits_the_fault_bound_when_nothing_settles()
{
	const auto path = (socket_directory() / "faultbound.sock").string();
	Child child{[&] {
		StandIn device;
		int descriptor = -1;
		uml::device::SocketPath guard{path};
		prepare_fault_child(StandIn{.name = "gpu", .never_returns = true},
			path, device, descriptor, guard);
		const ExitDrainRegistration registration{stand_in, &device};
		uml::device::install_host_faults(
			uml::device::HostFaultEnd::exit_process);
		(void)descriptor;
		std::abort();
	}};
	const auto result = child.finish(30s);
	require_events(result, WIFEXITED(result.status) &&
			WEXITSTATUS(result.status) == 128 + SIGABRT,
		"an abort did not end with the status of its signal");
	require_events(result, result.waited >= 1800ms &&
			result.waited < 8000ms,
		"the fault did not wait the fault bound for the device");
}

/* Where the system makes the crash report, the handler settles the device,
 * hands the signal to the handler that was there, and the default action
 * ends the process by the signal when none was. */
void test_a_fault_hands_the_signal_on()
{
	const auto path = (socket_directory() / "handon.sock").string();
	Child child{[&] {
		StandIn device;
		int descriptor = -1;
		uml::device::SocketPath guard{path};
		prepare_fault_child(StandIn{.name = "gpu"}, path, device,
			descriptor, guard);
		const ExitDrainRegistration registration{stand_in, &device};
		struct sigaction before{};
		before.sa_handler = [](int) { emit("previous handler"); ::_exit(33); };
		sigemptyset(&before.sa_mask);
		require(::sigaction(SIGSEGV, &before, nullptr) == 0);
		uml::device::install_host_faults(
			uml::device::HostFaultEnd::default_action);
		(void)descriptor;
		(void)::pthread_kill(::pthread_self(), SIGSEGV);
		::pause();
	}};
	const auto result = child.finish(30s);
	require_events(result, has(result, "returned gpu"),
		"the device was not settled before the signal was handed on");
	require_events(result, has(result, "previous handler"),
		"the signal was not handed to the handler that was there");
	require_events(result, where(result, "returned gpu") <
			where(result, "previous handler"),
		"the signal was handed on before the device was settled");
	require_events(result, WIFEXITED(result.status) &&
			WEXITSTATUS(result.status) == 33,
		"the handler that was there did not end the process");
}

void test_a_fault_ends_by_its_signal_where_nothing_was_there()
{
	const auto path = (socket_directory() / "default.sock").string();
	Child child{[&] {
		StandIn device;
		int descriptor = -1;
		uml::device::SocketPath guard{path};
		prepare_fault_child(StandIn{.name = "gpu"}, path, device,
			descriptor, guard);
		const ExitDrainRegistration registration{stand_in, &device};
		uml::device::install_host_faults(
			uml::device::HostFaultEnd::default_action);
		/* A second install does nothing: it would hand the signal to
		 * this handler for ever. */
		uml::device::install_host_faults(
			uml::device::HostFaultEnd::exit_process);
		(void)descriptor;
		std::abort();
	}};
	const auto result = child.finish(30s);
	require_events(result, has(result, "returned gpu"),
		"an abort did not settle the device");
	require_events(result, died_of(result, SIGABRT),
		"an abort did not end by its signal");
}

/* The address a fault is expected to come back with, for the witness. */
std::uintptr_t expected_fault_address = 0;

/* What the fault meets when it comes back: the handler a program installed
 * that the first look of the previous handler left in place. */
void witness(int signal, siginfo_t *info, void *context)
{
	/* The exception syndrome of the thread's last exception says where the
	 * signal came from: a system call (0x15) is a signal that was raised in
	 * software, as raise() does, whatever address it carries. */
	const auto syndrome = static_cast<ucontext_t *>(context)
				      ->uc_mcontext->__es.__esr;
	emit(std::string{"witness signal "} + std::to_string(signal) + " " +
	     (reinterpret_cast<std::uintptr_t>(info->si_addr) ==
				      expected_fault_address
		      ? "address=expected"
		      : "address=other") +
	     ((syndrome >> 26U) == 0x15U ? " origin=raised" : " origin=fault"));
	::_exit(34);
}

/* The handler that was there before: it sees the fault first and puts the
 * witness where the default disposition was. */
void first_look(int signal, siginfo_t *info, void *)
{
	emit(std::string{"previous handler address="} +
	     (reinterpret_cast<std::uintptr_t>(info->si_addr) ==
				      expected_fault_address
		      ? "expected"
		      : "other"));
	struct sigaction again{};
	again.sa_sigaction = witness;
	again.sa_flags = SA_SIGINFO;
	sigemptyset(&again.sa_mask);
	(void)::sigaction(signal, &again, nullptr);
}

/* A child with the previous handler above, the host fault handler over it, and
 * `fault` to run: what the witness saw is in the events. */
template<typename Fault>
Result run_fault_with_a_witness(const std::string &name, int signal,
	Fault fault)
{
	const auto path = (socket_directory() / (name + ".sock")).string();
	Child child{[&] {
		StandIn device;
		int descriptor = -1;
		uml::device::SocketPath guard{path};
		prepare_fault_child(StandIn{.name = "gpu"}, path, device,
			descriptor, guard);
		const ExitDrainRegistration registration{stand_in, &device};
		struct sigaction before{};
		before.sa_sigaction = first_look;
		before.sa_flags = SA_SIGINFO;
		sigemptyset(&before.sa_mask);
		require(::sigaction(signal, &before, nullptr) == 0);
		uml::device::install_host_faults(
			uml::device::HostFaultEnd::default_action);
		(void)descriptor;
		fault();
		::pause();
	}};
	return child.finish(30s);
}

/* A fault the hardware raised comes back when the handler returns, with its
 * own address, where the system makes the crash report: it is not raised again
 * from the handler, which would report the handler's frame and no address. */
void test_a_fault_of_the_hardware_comes_back_with_its_own_address()
{
	const auto segv = run_fault_with_a_witness("hardware-segv", SIGSEGV, [] {
		expected_fault_address = 0x10;
		*reinterpret_cast<volatile int *>(expected_fault_address) = 1;
	});
	require_events(segv, has(segv, "returned gpu"),
		"a fault did not settle the device");
	require_events(segv, has(segv, "previous handler address=expected"),
		"the handler that was there did not see the fault's address");
	require_events(segv, has(segv, "witness signal 11 address=expected origin=fault"),
		"a fault of the hardware did not come back with its own address");
	require_events(segv, WIFEXITED(segv.status) && WEXITSTATUS(segv.status) == 34,
		"the fault that came back did not reach the handler it was left");

	const auto ill = run_fault_with_a_witness("hardware-ill", SIGILL, [] {
		/* The address of the instruction that is no instruction, taken
		 * before it runs. */
		asm volatile("adr x9, 1f\n"
			     "str x9, [%0]\n"
			     "1: .inst 0x00000000"
			     :
			     : "r"(&expected_fault_address)
			     : "x9", "memory");
	});
	require_events(ill, has(ill, "witness signal 4 address=expected origin=fault"),
		"an illegal instruction did not come back with its own address");
}

/* What counts as the hardware's: each signal a processor exception raises,
 * paired with the exception classes that raise it and no other, and the
 * address the signal carries being the one the syndrome names (an abort's
 * fault address, or the instruction for the others). Anything else, the
 * syndrome of a system call or of an earlier fault, or none at all (a thread
 * that has made no exception has 0), is a signal that was sent. */
void test_the_hardwares_signals_are_told_from_the_ones_that_were_sent()
{
	using uml::device::signal_raised_by_the_hardware;
	constexpr auto exception = [](std::uint32_t exception_class) {
		/* A synchronous exception from a 32-bit instruction: the
		 * instruction-length bit is set. */
		return (exception_class << 26U) | (1U << 25U);
	};
	constexpr std::uint32_t instruction_abort_lower = 0x20;
	constexpr std::uint32_t instruction_abort = 0x21;
	constexpr std::uint32_t data_abort_lower = 0x24;
	constexpr std::uint32_t data_abort = 0x25;
	constexpr std::uint32_t unknown = 0x00;
	constexpr std::uint32_t system_call = 0x15;
	constexpr std::uint32_t fp_trap_32 = 0x28;
	constexpr std::uint32_t fp_trap = 0x2c;
	constexpr std::uint32_t pc_alignment = 0x22;
	constexpr std::uint32_t sp_alignment = 0x26;
	/* The address of the faulting instruction in every row, and a fault
	 * address that is not it. */
	constexpr std::uintptr_t pc = 0x4000;
	constexpr std::uintptr_t other = 0x5000;
	struct Row {
		const char *what;
		int signal;
		std::uint32_t syndrome;
		std::uint64_t fault_address;
		std::uintptr_t signal_address;
		bool hardware;
	};
	const Row rows[] = {
		/* SIGSEGV: the four aborts, at the address the signal carries. */
		{"a segv of an instruction abort from a lower level", SIGSEGV,
		 exception(instruction_abort_lower), 0x1000, 0x1000, true},
		{"a segv of an instruction abort", SIGSEGV,
		 exception(instruction_abort), 0x1000, 0x1000, true},
		{"a segv of a data abort from a lower level", SIGSEGV,
		 exception(data_abort_lower), 0x10, 0x10, true},
		{"a segv of a data abort", SIGSEGV, exception(data_abort), 0x10,
		 0x10, true},
		{"a segv of an instruction abort of another address", SIGSEGV,
		 exception(instruction_abort), 0x1000, 0x2000, false},
		{"a segv of an instruction abort of another address (lower)",
		 SIGSEGV, exception(instruction_abort_lower), 0x1000, 0x2000, false},
		{"a segv of a data abort of an earlier fault", SIGSEGV,
		 exception(data_abort), 0x10, 0x20, false},
		{"a segv of a data abort of another address (lower)", SIGSEGV,
		 exception(data_abort_lower), 0x10, 0x20, false},
		{"a segv that found a system call", SIGSEGV, exception(system_call),
		 0, pc, false},
		{"a segv that found the syndrome of a system call as read", SIGSEGV,
		 0x56000080U, 0, 0, false},
		{"a segv that found no syndrome", SIGSEGV, 0, 0, 0, false},
		{"a segv that found no syndrome at the instruction", SIGSEGV, 0, 0,
		 pc, false},
		{"a segv that found an illegal instruction", SIGSEGV,
		 exception(unknown), 0, pc, false},
		{"a segv that found a misaligned program counter", SIGSEGV,
		 exception(pc_alignment), pc, pc, false},
		{"a segv that found a misaligned stack pointer", SIGSEGV,
		 exception(sp_alignment), pc, pc, false},
		{"a segv that found a floating-point exception", SIGSEGV,
		 exception(fp_trap), 0, pc, false},
		/* SIGBUS: the aborts, and the two alignment faults. */
		{"a bus error of a data abort", SIGBUS, exception(data_abort), 0x30,
		 0x30, true},
		{"a bus error of a data abort from a lower level", SIGBUS,
		 exception(data_abort_lower), 0x30, 0x30, true},
		{"a bus error of an instruction abort", SIGBUS,
		 exception(instruction_abort), 0x30, 0x30, true},
		{"a bus error of an instruction abort from a lower level", SIGBUS,
		 exception(instruction_abort_lower), 0x30, 0x30, true},
		{"a bus error of a data abort of an earlier fault", SIGBUS,
		 exception(data_abort), 0x30, 0x40, false},
		{"a bus error of an instruction abort of another address", SIGBUS,
		 exception(instruction_abort), 0x30, 0x40, false},
		{"a bus error of a misaligned program counter", SIGBUS,
		 exception(pc_alignment), pc, pc, true},
		{"a bus error of a misaligned program counter, elsewhere", SIGBUS,
		 exception(pc_alignment), pc, other, false},
		{"a bus error of a misaligned stack pointer", SIGBUS,
		 exception(sp_alignment), 0, pc, true},
		{"a bus error that found a system call", SIGBUS,
		 exception(system_call), 0, pc, false},
		{"a bus error that found no syndrome", SIGBUS, 0, 0, 0, false},
		{"a bus error that found no syndrome at the instruction", SIGBUS, 0,
		 0, pc, false},
		{"a bus error that found an illegal instruction", SIGBUS,
		 exception(unknown), 0, pc, false},
		{"a bus error that found a floating-point exception", SIGBUS,
		 exception(fp_trap), 0, pc, false},
		/* SIGILL: an instruction that is none, which is a syndrome of
		 * that class with its length bit, and the classes that trap an
		 * instruction, all at the instruction. */
		{"an instruction that is none", SIGILL, exception(unknown), 0, pc,
		 true},
		{"an instruction that is none, elsewhere", SIGILL, exception(unknown),
		 0, other, false},
		{"a zero syndrome at the instruction", SIGILL, 0, 0, pc, false},
		{"a zero syndrome elsewhere", SIGILL, 0, 0, other, false},
		{"the class of an unknown instruction without its length bit", SIGILL,
		 0x1U, 0, pc, false},
		{"an unusable vector register", SIGILL, exception(0x07), 0, pc, true},
		{"a branch to where no landing pad is", SIGILL, exception(0x0d), 0,
		 pc, true},
		{"an illegal execution state", SIGILL, exception(0x0e), 0, pc, true},
		{"a system register that traps", SIGILL, exception(0x18), 0, pc, true},
		{"a scalable vector instruction that traps", SIGILL, exception(0x19),
		 0, pc, true},
		{"a pointer authentication that fails", SIGILL, exception(0x1c), 0,
		 pc, true},
		{"a streaming vector instruction that traps", SIGILL, exception(0x1d),
		 0, pc, true},
		{"an unusable vector register, elsewhere", SIGILL, exception(0x07), 0,
		 other, false},
		{"a branch to where no landing pad is, elsewhere", SIGILL,
		 exception(0x0d), 0, other, false},
		{"an illegal execution state, elsewhere", SIGILL, exception(0x0e), 0,
		 other, false},
		{"a system register that traps, elsewhere", SIGILL, exception(0x18),
		 0, other, false},
		{"a scalable vector instruction that traps, elsewhere", SIGILL,
		 exception(0x19), 0, other, false},
		{"a pointer authentication that fails, elsewhere", SIGILL,
		 exception(0x1c), 0, other, false},
		{"a streaming vector instruction that traps, elsewhere", SIGILL,
		 exception(0x1d), 0, other, false},
		{"an illegal instruction that found a system call", SIGILL,
		 exception(system_call), 0, pc, false},
		{"an illegal instruction that found a data abort at its address",
		 SIGILL, exception(data_abort), pc, pc, false},
		{"an illegal instruction that found an instruction abort", SIGILL,
		 exception(instruction_abort), pc, pc, false},
		{"an illegal instruction that found a floating-point exception",
		 SIGILL, exception(fp_trap), 0, pc, false},
		{"an illegal instruction that found a misaligned program counter",
		 SIGILL, exception(pc_alignment), pc, pc, false},
		/* SIGFPE: the floating-point exceptions, at the instruction. */
		{"a floating-point exception", SIGFPE, exception(fp_trap), 0, pc,
		 true},
		{"a floating-point exception of a 32-bit program", SIGFPE,
		 exception(fp_trap_32), 0, pc, true},
		{"a floating-point exception, elsewhere", SIGFPE, exception(fp_trap),
		 0, other, false},
		{"a floating-point exception of a 32-bit program, elsewhere", SIGFPE,
		 exception(fp_trap_32), 0, other, false},
		{"a floating-point signal that found a system call", SIGFPE,
		 exception(system_call), 0, pc, false},
		{"a floating-point signal that found no syndrome", SIGFPE, 0, 0, pc,
		 false},
		{"a floating-point signal that found an illegal instruction", SIGFPE,
		 exception(unknown), 0, pc, false},
		{"a floating-point signal that found a data abort", SIGFPE,
		 exception(data_abort), pc, pc, false},
		{"a floating-point signal that found an unusable vector register",
		 SIGFPE, exception(0x07), 0, pc, false},
		/* The signals no processor exception raises. */
		{"an abort over a data abort", SIGABRT, exception(data_abort), 0x10,
		 0x10, false},
		{"an abort over an illegal instruction", SIGABRT, exception(unknown),
		 0, pc, false},
		{"an abort over a floating-point exception", SIGABRT,
		 exception(fp_trap), 0, pc, false},
		{"a termination signal over an illegal instruction", SIGTERM,
		 exception(unknown), 0, pc, false},
		{"a trap signal over an instruction abort", SIGTRAP,
		 exception(instruction_abort), 0x1000, 0x1000, false},
		{"a bad system call signal over a data abort", SIGSYS,
		 exception(data_abort), 0x10, 0x10, false},
		{"a hangup over nothing", SIGHUP, 0, 0, 0, false},
	};
	for (const auto &row : rows) {
		require(signal_raised_by_the_hardware(row.signal, row.syndrome,
				row.fault_address, row.signal_address, pc) ==
				row.hardware,
			std::string{row.what} +
				(row.hardware ? " is the hardware's"
					      : " is a signal that was sent"));
	}

	/* Every exception class against every signal, with the fault address,
	 * the signal's and the instruction all agreeing, so that only the
	 * pairing decides: a signal is the hardware's for its own classes and
	 * for no other. */
	const std::pair<int, std::set<std::uint32_t>> pairings[] = {
		{SIGSEGV, {0x20, 0x21, 0x24, 0x25}},
		{SIGBUS, {0x20, 0x21, 0x24, 0x25, 0x22, 0x26}},
		{SIGILL, {0x00, 0x07, 0x0d, 0x0e, 0x18, 0x19, 0x1c, 0x1d}},
		{SIGFPE, {0x28, 0x2c}},
		{SIGABRT, {}},
		{SIGTRAP, {}},
		{SIGTERM, {}},
	};
	for (const auto &[signal, classes] : pairings) {
		for (std::uint32_t exception_class = 0; exception_class < 64;
		     ++exception_class) {
			require(signal_raised_by_the_hardware(signal,
					exception(exception_class), pc, pc,
					pc) == classes.contains(exception_class),
				"signal " + std::to_string(signal) +
					" is told wrongly from exception class " +
					std::to_string(exception_class));
		}
	}
}

/* A thread that does nothing from its first instruction, the target of a
 * signal that is only sent. */
void *spin_at_once(void *)
{
	for (;;)
		asm volatile("");
}

/* A signal that was only sent is not a fault: nothing runs again for it, so
 * the handler raises it, and the process ends by it as before. */
void test_a_signal_that_was_only_sent_is_raised_again()
{
	const auto sent = run_fault_with_a_witness("sent-segv", SIGSEGV, [] {
		expected_fault_address = 0x10;
		(void)::pthread_kill(::pthread_self(), SIGSEGV);
	});
	require_events(sent, has(sent, "witness signal 11 address=other origin=raised"),
		"a signal that was only sent was not raised again");
	require_events(sent, WIFEXITED(sent.status) && WEXITSTATUS(sent.status) == 34,
		"a signal that was only sent did not end the process");

	const auto outside = run_fault_with_a_witness("sent-bus", SIGBUS, [] {
		expected_fault_address = 0x10;
		(void)::kill(::getpid(), SIGBUS);
	});
	require_events(outside, has(outside, "witness signal 10 address=other origin=raised"),
		"a bus signal that was only sent was not raised again");

	/* A thread that spins from its first instruction has made no exception
	 * of its own, and a signal sent to it finds the syndrome 0: it carries
	 * no class, and an illegal-instruction signal sent there names the
	 * thread's own instruction as a fault of that class would. It is not a
	 * fault, and nothing runs again for it. */
	for (const int signal : {SIGSEGV, SIGILL, SIGBUS, SIGFPE}) {
		const auto fresh = run_fault_with_a_witness(
			"sent-to-a-new-thread-" + std::to_string(signal), signal,
			[signal] {
				expected_fault_address = 0x10;
				pthread_t thread;
				require(::pthread_create(&thread, nullptr, spin_at_once,
						nullptr) == 0,
					"pthread_create failed");
				(void)::pthread_kill(thread, signal);
			});
		require_events(fresh,
			has(fresh, "witness signal " + std::to_string(signal) +
					   " address=other origin=raised"),
			"a signal sent to a thread with no exception was not raised again");
	}
}

/* The guest kernel's crash: the device is settled after the socket paths are
 * gone and before the abort that makes the crash report. */
void test_a_guest_kernel_crash_settles_the_device_before_the_abort()
{
	const auto path = (socket_directory() / "abort.sock").string();
	Child child{[&] {
		StandIn device;
		int descriptor = -1;
		uml::device::SocketPath guard{path};
		prepare_fault_child(StandIn{.name = "gpu"}, path, device,
			descriptor, guard);
		const ExitDrainRegistration registration{stand_in, &device};
		(void)descriptor;
		darwin_uml_abort();
	}};
	const auto result = child.finish(30s);
	require_events(result, died_of(result, SIGABRT),
		"the crash did not end by the abort");
	require_events(result, has(result, "callback gpu"),
		"the guest kernel's crash did not settle the device");
	require_events(result, has(result, "path=gone"),
		"the device was settled before the socket paths were removed");
	require_events(result, has(result, "returned gpu"),
		"the crash did not wait for the device");
}

/* A hibernation that cannot be restored ends the process with the status of
 * a software failure, after the same settling. */
void test_a_failed_hibernation_restore_settles_the_device_before_the_end()
{
	const auto path = (socket_directory() / "restore.sock").string();
	Child child{[&] {
		StandIn device;
		int descriptor = -1;
		uml::device::SocketPath guard{path};
		prepare_fault_child(StandIn{.name = "gpu"}, path, device,
			descriptor, guard);
		const ExitDrainRegistration registration{stand_in, &device};
		(void)descriptor;
		uml::runtime::GuestHibernation::end_process();
	}};
	const auto result = child.finish(30s);
	require_events(result, WIFEXITED(result.status) &&
			WEXITSTATUS(result.status) == EX_SOFTWARE,
		"the failed restore did not end with the software failure status");
	require_events(result, has(result, "path=gone"),
		"the device was settled before the socket paths were removed");
	require_events(result, has(result, "returned gpu"),
		"the failed restore did not wait for the device");
}

} // namespace

int main(int argc, char **argv)
{
	const std::string_view mode = argc > 1 ? argv[1] : "";
	if (mode == "drain") {
		test_nothing_is_started_nothing_is_waited_for();
		test_the_callbacks_run_in_order_off_the_callers_thread();
		test_an_unregistered_callback_is_not_called();
		test_the_bound_holds_when_nothing_settles();
		test_a_callback_the_bound_has_used_up_is_not_started();
		test_a_callback_gets_a_share_and_the_next_one_the_rest();
		test_callbacks_run_in_registration_order_after_a_slot_is_reused();
		test_the_drain_reports_the_thread_it_began_on();
		test_the_drain_thread_starts_blocked_and_the_creator_keeps_its_mask();
		test_a_service_thread_blocks_the_signals_that_end_the_process();
		test_a_launch_an_exception_leaves_is_ended();
	} else if (mode == "signal") {
		test_a_termination_signal_settles_after_the_paths_and_before_the_end();
		test_without_a_hook_the_signal_path_ends_at_once();
		test_the_signal_path_waits_the_bound_when_nothing_settles();
		test_a_second_signal_ends_the_process_without_waiting();
		test_a_different_second_signal_ends_the_process_without_waiting();
	} else if (mode == "exit") {
		test_the_guest_kernels_exit_settles_after_the_paths();
		test_a_guest_kernel_crash_settles_the_device_before_the_abort();
		test_a_failed_hibernation_restore_settles_the_device_before_the_end();
	} else if (mode == "fault") {
		test_a_fault_settles_the_device_and_ends_with_the_status();
		test_a_fault_tells_the_observer_first();
		test_a_fault_with_no_observer_ends_as_before();
		test_a_fault_on_a_thread_of_the_device_says_where_it_began();
		test_a_fault_waits_the_fault_bound_when_nothing_settles();
		test_a_fault_hands_the_signal_on();
		test_a_fault_ends_by_its_signal_where_nothing_was_there();
		test_a_fault_of_the_hardware_comes_back_with_its_own_address();
		test_a_signal_that_was_only_sent_is_raised_again();
		test_the_hardwares_signals_are_told_from_the_ones_that_were_sent();
	} else {
		std::fputs("usage: exit_drain_tests drain|signal|exit|fault\n", stderr);
		return 2;
	}
	std::puts("exit drain tests passed");
	return 0;
}
