// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * The graphics wait watch (runtime/graphics_wait_watch) on a real thread: what
 * it writes into the session record, that it sleeps when there is nothing to
 * wait for and wakes for work and for a kick nobody reads, and the stacks the
 * host's probe takes.
 */
#include "graphics_wait_watch.hpp"
#include "require.hpp"
#include "scratch_directory.hpp"
#include "session_record.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <mutex>
#include <pthread.h>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {

using namespace std::chrono_literals;
using uml::platform::GraphicsActivity;
using uml::platform::GraphicsWaitFigures;
using uml::runtime::GraphicsWaitWatch;
using uml::runtime::graphics_wait::Stack;
using uml::testing::require;

constexpr std::uint64_t second = 1'000'000'000ULL;

std::atomic<std::uint64_t> fake_now{100 * second};
/* The watch reads the clock once as each look begins. */
std::atomic<std::uint64_t> clock_reads{};

std::uint64_t fake_clock() noexcept
{
	clock_reads.fetch_add(1, std::memory_order_acq_rel);
	return fake_now.load(std::memory_order_relaxed);
}

/* The test's writes of the ring positions the watch reads. */
void set_ring(std::uint16_t &position, std::uint16_t value) noexcept
{
	__atomic_store_n(&position, value, __ATOMIC_RELEASE);
}

/* The slots the watch wrote, newest last. */
class Written final {
public:
	void take(std::string_view slot)
	{
		bool slow = false;
		{
			const std::lock_guard lock{mutex_};
			last_ = slot;
			++count_;
			slow = !slowed_ && slot.find("\nstall 1, recovered:") !=
				std::string_view::npos;
			slowed_ = slowed_ || slow;
		}
		/* A writer that is slow once: the watch neither looks nor
		 * sleeps for longer than some of its periods. */
		if (slow)
			std::this_thread::sleep_for(1200ms);
	}
	[[nodiscard]] unsigned count()
	{
		const std::lock_guard lock{mutex_};
		return count_;
	}
	[[nodiscard]] bool holds(std::string_view wanted)
	{
		const std::lock_guard lock{mutex_};
		return last_.find(wanted) != std::string::npos;
	}
	[[nodiscard]] std::size_t size()
	{
		const std::lock_guard lock{mutex_};
		return last_.size();
	}

private:
	std::mutex mutex_;
	std::string last_;
	unsigned count_{};
	bool slowed_{};
};

[[nodiscard]] bool within(std::chrono::milliseconds bound, auto &&done)
{
	const auto end = std::chrono::steady_clock::now() + bound;
	while (std::chrono::steady_clock::now() < end) {
		if (done())
			return true;
		std::this_thread::sleep_for(10ms);
	}
	return done();
}

/* A look that began after this call has ended. */
[[nodiscard]] bool looked()
{
	const auto from = clock_reads.load(std::memory_order_acquire);
	return within(10s, [from] {
		return clock_reads.load(std::memory_order_acquire) >= from + 2;
	});
}

/* The watch sleeps: it parked and stayed so. One that parks over activity it
 * had not seen is awake again at once. */
[[nodiscard]] bool asleep(const GraphicsWaitFigures &figures)
{
	return within(20s, [&figures] {
		if (!figures.parked())
			return false;
		std::this_thread::sleep_for(50ms);
		return figures.parked();
	});
}

void the_watch_records_a_stall_sleeps_and_wakes()
{
	std::uint16_t available = 1;
	std::uint16_t used = 0;
	GraphicsWaitFigures figures{&fake_clock};
	figures.publishRing(&available, &used);
	figures.noteKick();
	Written written;
	{
		const GraphicsWaitWatch watch{figures,
			[&written](std::string_view slot) { written.take(slot); }};
		/* Let it see the queue hold the request, then age it. */
		require(looked(), "the watch does not look");
		require(written.count() == 0, "a record before its time");
		fake_now += 4 * second;
		require(within(3s,
			[&] { return written.holds("\nstall 1, 3 s snapshot:"); }),
			"no record of a stall");
		require(written.size() ==
			uml::runtime::session_graphics_slot_bytes);
		set_ring(used, 1);
		figures.noteCompleted(1);
		require(within(3s,
			[&] { return written.holds("\nstall 1, recovered:"); }),
			"no record of its end");

		/* Asleep, the watch sees no queue and no time pass: an awake one
		 * would see the request, then its age. */
		require(asleep(figures), "an idle watch does not sleep");
		const unsigned count = written.count();
		const auto reads = clock_reads.load();
		set_ring(available, 2);
		fake_now += 10 * second;
		std::this_thread::sleep_for(700ms);
		require(written.count() == count && clock_reads.load() == reads,
			"a sleeping watch looked");
		/* The kick wakes it: the queue has held the request since. */
		figures.noteKick();
		require(looked(), "a kick did not wake the watch");
		fake_now += 4 * second;
		require(within(3s,
			[&] { return written.holds("\nstall 2, 3 s "); }),
			"a kick did not wake the watch");
		set_ring(used, 2);
		figures.noteCompleted(2);
		require(within(3s,
			[&] { return written.holds("\nstall 2, recovered:"); }));

		/* A kick the service never reads is written to its descriptor
		 * only, and wakes the watch too. */
		int ends[2] = {-1, -1};
		require(pipe(ends) == 0);
		figures.setKickDescriptor(ends[0]);
		require(asleep(figures), "an idle watch does not sleep");
		set_ring(available, 3);
		require(write(ends[1], "k", 1) == 1);
		require(looked(), "an unread kick did not wake the watch");
		fake_now += 4 * second;
		require(within(3s,
			[&] { return written.holds("\nstall 3, 3 s "); }),
			"an unread kick did not wake the watch");
		require(written.holds("; a kick or message from the guest unread now: yes\n"));
		figures.setKickDescriptor(-1);
		(void)close(ends[0]);
		(void)close(ends[1]);
	}
	/* The end of the watch records the open stall. */
	require(written.holds("\nstall 3, still waiting when the session ended:"),
		"the end recorded nothing");
}

/* A thread held in one blocking read until it is released: its stack is the
 * same whenever it is sampled. */
class Held final {
public:
	Held()
	{
		require(pipe(ends_) == 0);
	}
	~Held()
	{
		(void)close(ends_[0]);
		(void)close(ends_[1]);
	}
	Held(const Held &) = delete;
	Held &operator=(const Held &) = delete;

	[[gnu::noinline]] void wait()
	{
		char byte = 0;
		entered_.store(true, std::memory_order_release);
		const ssize_t got = read(ends_[0], &byte, 1);
		/* Keeps the call out of the tail, and this frame on the stack. */
		require(got == 1);
	}
	[[nodiscard]] bool entered() const
	{
		return entered_.load(std::memory_order_acquire);
	}
	void release()
	{
		require(write(ends_[1], "r", 1) == 1);
	}

private:
	int ends_[2]{-1, -1};
	std::atomic<bool> entered_{};
};

void the_host_probe_takes_a_stack_and_leaves_the_thread_running()
{
	Held held;
	std::atomic<std::uint32_t> port{};
	std::thread waiter{[&] {
		port.store(pthread_mach_thread_np(pthread_self()));
		held.wait();
	}};
	require(within(3s, [&] { return held.entered(); }));
	auto &probe = uml::runtime::host_graphics_probe();
	Stack stack{};
	/* Entered is just before the read; wait until the kernel has it. */
	require(within(3s, [&] {
		stack = probe.sample(port.load());
		return stack.taken && stack.waiting;
	}),
		"no stack of a waiting thread");
	held.release();
	waiter.join();
	require(stack.count >= 3, "a stack of one frame");
	bool own = false;
	bool system = false;
	for (std::size_t index = 0; index < stack.count; ++index) {
		require(stack.frames[index].image != nullptr &&
			std::strchr(stack.frames[index].image, '/') == nullptr,
			"a frame names a path");
		const bool ours = std::strstr(stack.frames[index].image,
				      "graphics_wait_watch_tests") != nullptr;
		const bool systems = std::strstr(stack.frames[index].image,
					 "libsystem") != nullptr;
		require(!(ours && stack.frames[index].system) &&
				(!systems || stack.frames[index].system),
			"a frame is not told apart from the system's");
		own = own || ours;
		system = system || systems;
	}
	require(own && system, "the stack misses the thread's own frames");

	const Stack self = probe.sample(pthread_mach_thread_np(pthread_self()));
	require(!self.taken, "the probe sampled itself");

	int ends[2] = {-1, -1};
	require(pipe(ends) == 0);
	require(!probe.kick_pending(ends[0]));
	require(write(ends[1], "k", 1) == 1);
	require(probe.kick_pending(ends[0]));
	(void)close(ends[0]);
	(void)close(ends[1]);
}

/* With a session open, the product's watch writes the record's own slot. */
void the_session_record_gets_the_graphics_slot()
{
	require(uml::runtime::start_graphics_wait_watch() == nullptr,
		"a watch with no session");
	uml::runtime::reset_session_record();
	std::string path =
		uml::testing::scratch_template("uml-graphics-watch-XXXXXX");
	const int made = mkstemp(path.data());
	require(made >= 0);
	(void)close(made);
	const std::vector<std::string> arguments;
	require(uml::runtime::begin_session_record(path, arguments));

	auto &figures = uml::platform::graphicsWaitFigures();
	std::uint16_t available = 1;
	std::uint16_t used = 0;
	Held held;
	/* The service thread, stuck in a call that the guest waits for. */
	std::thread service{[&] {
		figures.publishRing(&available, &used);
		figures.noteKick();
		figures.beginCall(GraphicsActivity::command, 0x207, 3);
		held.wait();
		figures.endCall();
	}};
	/* A failed check leaves the scope with the thread still in its call. */
	const struct Joined final {
		Held &held;
		std::thread &thread;
		~Joined()
		{
			if (thread.joinable()) {
				held.release();
				thread.join();
			}
		}
	} joined{held, service};
	const auto record = [&path] {
		std::ifstream file{path};
		const std::string text{std::istreambuf_iterator<char>{file},
			std::istreambuf_iterator<char>{}};
		return text.substr(uml::runtime::session_graphics_offset,
			uml::runtime::session_graphics_slot_bytes);
	};
	{
		const auto watch = uml::runtime::start_graphics_wait_watch();
		require(watch != nullptr);
		require(within(8s, [&] {
			return record().find("\nstall 1, 3 s snapshot:") !=
				std::string::npos;
		}),
			record());
		held.release();
		service.join();
		set_ring(used, 1);
		figures.noteCompleted(1);
		require(within(3s, [&] {
			return record().find("\nstall 1, recovered:") !=
				std::string::npos;
		}));
	}
	const std::string slot = record();
	require(slot.find(" service thread: command SUBMIT_3D (0x207) of "
			  "context 3, for ") != std::string::npos &&
			slot.find(" where the service thread was (waiting)") !=
				std::string::npos &&
			slot.find("\nslow call: ") != std::string::npos &&
			slot.back() == '\n',
		slot);
	/* The product's own probe names this test's functions. */
	require(slot.find("graphics_wait_watch_tests ") != std::string::npos,
		slot);
	figures.withdrawRing();
	uml::runtime::reset_session_record();
	(void)unlink(path.c_str());
}

} // namespace

int main()
{
	try {
		the_watch_records_a_stall_sleeps_and_wakes();
		the_host_probe_takes_a_stack_and_leaves_the_thread_running();
		the_session_record_gets_the_graphics_slot();
	} catch (const std::exception &error) {
		std::fprintf(stderr, "graphics wait watch test failed: %s\n",
			error.what());
		return EXIT_FAILURE;
	}
	std::puts("graphics wait watch tests passed");
	return EXIT_SUCCESS;
}
