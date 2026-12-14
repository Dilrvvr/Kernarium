// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * The graphics wait watch (runtime/graphics_wait_watch) on a real thread: what
 * it writes into the session record, that it sleeps when there is nothing to
 * wait for and wakes for work and for a kick nobody reads, that it looks when
 * a call turns slow, and the stacks the host's probe takes, the driver's queue
 * threads' among them.
 */
#include "graphics_wait_watch.hpp"
#include "require.hpp"
#include "scratch_directory.hpp"
#include "session_record.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <mutex>
#include <pthread.h>
#include <span>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

/* A frame record as a chain of frame pointers links them. */
struct alignas(16) Link final {
	const Link *next{};
	std::uint64_t saved{};
};

/* Runs with its frame pointer at `chain`, so that a walk of the thread reads
 * the chain's records: sets `entered`, then returns once `stop` is set. */
void staged_spin_on_chain(const Link *chain, std::uint32_t *entered,
	const std::uint32_t *stop) __asm__("_staged_spin_on_chain");
__asm__(".text\n"
	".globl _staged_spin_on_chain\n"
	".p2align 2\n"
	"_staged_spin_on_chain:\n"
	"	stp x29, x30, [sp, #-16]!\n"
	"	mov x29, x0\n"
	"	mov w3, #1\n"
	"	stlr w3, [x1]\n"
	"1:	ldar w3, [x2]\n"
	"	cbz w3, 1b\n"
	"	ldp x29, x30, [sp], #16\n"
	"	ret\n");

namespace {

using namespace std::chrono_literals;
using uml::platform::GraphicsActivity;
using uml::platform::GraphicsWaitFigures;
using uml::runtime::GraphicsWaitWatch;
using uml::runtime::graphics_wait::Peer;
using uml::runtime::graphics_wait::Queue;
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

/* The driver's threads as Mesa runs them: a queue's thread in the queue's
 * loop, waiting for a job or running one, and a thread in the queue's fence
 * wait. The record reads the loop's and the fence wait's names, so these carry
 * Mesa's. Each blocks in the system call itself, as Mesa's waits do. */
void staged_queue_loop(int next_job, int job, int depth)
	__asm__("_util_queue_thread_func");
void staged_fence_wait(int fence) __asm__("__util_queue_fence_wait");
void staged_marker_first() __asm__("_staged_marker_first");
void staged_marker_second() __asm__("_staged_marker_second");

[[gnu::noinline]] void staged_marker_first()
{
	__asm__ volatile("nop\n\tnop");
}

[[gnu::noinline]] void staged_marker_second()
{
	__asm__ volatile("nop\n\tnop\n\tnop");
}

void staged_block(int descriptor) noexcept
{
	char byte = 0;
	require(read(descriptor, &byte, 1) == 1);
}

[[gnu::noinline]] void staged_compile(int job)
{
	staged_block(job);
	/* Keeps the call out of the tail, and this frame on the stack. */
	require(job >= 0);
}

[[gnu::noinline]] void staged_recurse(int job, int depth)
{
	/* Read after the call, so that each level keeps its frame. */
	const volatile int level = depth;
	if (depth > 0)
		staged_recurse(job, depth - 1);
	else
		staged_block(job);
	require(level == depth);
}

[[gnu::noinline]] void staged_queue_loop(int next_job, int job, int depth)
{
	if (job >= 0 && depth > 0) {
		staged_recurse(job, depth);
	} else if (job >= 0) {
		staged_compile(job);
	} else {
		char byte = 0;
		require(read(next_job, &byte, 1) == 1);
	}
	require(next_job >= 0);
}

[[gnu::noinline]] void staged_fence_wait(int fence)
{
	char byte = 0;
	require(read(fence, &byte, 1) == 1);
	require(fence >= 0);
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

/* A thread named as `name`, in a queue loop or a fence wait until it is let go
 * through its pipe; the loop runs a job when `job` is set. */
class Staged final {
public:
	enum class Role { idle, working, recursing, waiting };

	Staged(const char *name, Role role)
	{
		require(pipe(ends_) == 0);
		thread_ = std::thread{[this, name, role] {
			(void)pthread_setname_np(name);
			port_.store(pthread_mach_thread_np(pthread_self()),
				std::memory_order_release);
			if (role == Role::waiting)
				staged_fence_wait(ends_[0]);
			else
				staged_queue_loop(ends_[0],
					role == Role::idle ? -1 : ends_[0],
					role == Role::recursing ? 100 : 0);
		}};
		require(within(3s, [this] { return port() != 0; }));
	}
	~Staged()
	{
		require(write(ends_[1], "r", 1) == 1);
		thread_.join();
		(void)close(ends_[0]);
		(void)close(ends_[1]);
	}
	Staged(const Staged &) = delete;
	Staged &operator=(const Staged &) = delete;

	[[nodiscard]] std::uint32_t port() const
	{
		return port_.load(std::memory_order_acquire);
	}

private:
	int ends_[2]{-1, -1};
	std::atomic<std::uint32_t> port_{};
	std::thread thread_;
};

/* A thread that spins on a chain of frame records until it goes. */
class Spinning final {
public:
	explicit Spinning(const Link *chain)
	{
		thread_ = std::thread{[this, chain] {
			port_.store(pthread_mach_thread_np(pthread_self()),
				std::memory_order_release);
			staged_spin_on_chain(chain, &entered_, &stop_);
		}};
		require(within(3s, [this] {
			return __atomic_load_n(&entered_, __ATOMIC_ACQUIRE) != 0;
		}));
	}
	~Spinning()
	{
		__atomic_store_n(&stop_, 1U, __ATOMIC_RELEASE);
		thread_.join();
	}
	Spinning(const Spinning &) = delete;
	Spinning &operator=(const Spinning &) = delete;

	[[nodiscard]] std::uint32_t port() const
	{
		return port_.load(std::memory_order_acquire);
	}

private:
	std::uint32_t entered_{};
	std::uint32_t stop_{};
	std::atomic<std::uint32_t> port_{};
	std::thread thread_;
};

[[nodiscard]] bool names(const Stack &stack, const char *part)
{
	for (std::size_t index = 0; index < stack.count; ++index)
		if (stack.frames[index].symbol != nullptr &&
		    std::strstr(stack.frames[index].symbol, part) != nullptr)
			return true;
	return false;
}

/* The wait is in the queue's fence; of the driver's threads only the one at a
 * job is taken, and no thread that serves no queue. */
void the_host_probe_takes_the_queue_threads_at_a_job()
{
	auto &probe = uml::runtime::host_graphics_probe();
	const Staged idle{"graphics-test:gdrv0", Staged::Role::idle};
	const Staged other{"graphics-test:other0", Staged::Role::working};
	const Staged service{"graphics-test-service", Staged::Role::waiting};
	Stack wait{};
	require(within(3s, [&] {
		wait = probe.sample(service.port());
		return wait.taken && wait.waiting &&
			uml::runtime::graphics_wait::waits_for_queue(wait);
	}),
		"the fence wait is not told");
	std::array<Peer, uml::runtime::graphics_wait::peer_limit> found{};
	std::size_t busy = 99;
	/* The idle thread is at no job once it has reached its loop's read. */
	require(within(3s, [&] {
		busy = probe.sample_busy_queue_threads(service.port(), found);
		return busy == 0;
	}),
		"a thread at no job was taken");

	const Staged worker{"graphics-test:gdrv1", Staged::Role::working};
	require(within(3s, [&] {
		busy = probe.sample_busy_queue_threads(service.port(), found);
		return busy == 1 && names(found[0].stack, "staged_compile");
	}),
		"the thread at a job was not taken");
	require(found[0].queue == Queue::threaded_context &&
		found[0].stack.waiting &&
		!names(found[0].stack, "util_queue_thread_func") &&
		found[0].stack.count <=
			uml::runtime::graphics_wait::peer_frame_limit);
	/* The waiter is left out even when it is a queue's thread. */
	require(probe.sample_busy_queue_threads(worker.port(), found) == 0);
}

/* A walk reads no more frames than it has room for, whatever the chain holds:
 * a record that saves no return address ends it, and one address saved again
 * and again, as a recursion saves it, counts every time. */
void the_host_probe_reads_a_bounded_number_of_frames()
{
	const auto inside = [](void (*function)()) {
		return reinterpret_cast<std::uint64_t>(function) + 4;
	};
	std::array<Link, 200> chain{};
	for (std::size_t index = 0; index < chain.size(); ++index)
		chain[index] = {index + 1 < chain.size() ? &chain[index + 1] :
							   nullptr,
			inside(&staged_marker_first)};
	const Spinning spinning{chain.data()};
	auto &probe = uml::runtime::host_graphics_probe();
	const Stack recursion = probe.sample(spinning.port());
	require(recursion.taken &&
			recursion.count ==
				uml::runtime::graphics_wait::stack_frame_limit &&
			names(recursion, "staged_marker_first"),
		"a repeated return address is not counted each time");

	chain[1].saved = 0;
	for (std::size_t index = 2; index < chain.size(); ++index)
		chain[index].saved = inside(&staged_marker_second);
	const Stack ended = probe.sample(spinning.port());
	/* Where it spins, what called it, and the first record. */
	require(ended.taken && ended.count == 3 &&
			names(ended, "staged_marker_first") &&
			!names(ended, "staged_marker_second"),
		"the walk goes on past a record without a return address");
}

/* A job deep in a recursion, past what a walk reaches, is still a job. */
void the_host_probe_takes_a_queue_thread_deep_in_a_recursion()
{
	auto &probe = uml::runtime::host_graphics_probe();
	const Staged service{"graphics-test-service", Staged::Role::waiting};
	const Staged worker{"graphics-test:gdrv0", Staged::Role::recursing};
	std::array<Peer, uml::runtime::graphics_wait::peer_limit> found{};
	require(within(3s,
		[&] {
			return probe.sample_busy_queue_threads(
				       service.port(), found) == 1 &&
				names(found[0].stack, "staged_recurse");
		}),
		"the recursing thread was not taken");
	require(found[0].stack.count ==
			uml::runtime::graphics_wait::peer_frame_limit,
		"the recursion was folded away");
}

/* With more threads at a job than a record keeps, the threaded context's comes
 * first and the submit thread next, whatever order they are found in, and
 * nothing is written past what was asked for. The threads are found in the
 * order they start: lowest queue first, so that each later one moves a full
 * set up, then one more that has no place in it. */
void the_host_probe_keeps_the_first_queues_of_the_busy_threads()
{
	auto &probe = uml::runtime::host_graphics_probe();
	const Staged service{"graphics-test-service", Staged::Role::waiting};
	const Staged cache{"graphics-test:zcfq0", Staged::Role::working};
	const Staged submit{"graphics-test:zfq0", Staged::Role::working};
	const Staged context{"graphics-test:gdrv0", Staged::Role::working};
	const Staged late{"graphics-test:zcfq1", Staged::Role::working};
	std::array<Peer, uml::runtime::graphics_wait::peer_limit + 1> found{};
	const auto kept = std::span{found}.first(
		uml::runtime::graphics_wait::peer_limit);
	require(within(3s,
		[&] {
			return probe.sample_busy_queue_threads(
				       service.port(), kept) == 4;
		}),
		"not every thread at a job was counted");
	require(found[0].queue == Queue::threaded_context &&
			found[1].queue == Queue::submit &&
			found[0].stack.taken && found[1].stack.taken,
		"the kept threads are not the first queues'");
	require(!found.back().stack.taken, "a thread past the room was kept");
}

/* A call that turns slow is looked at then, whatever the periodic looks: with
 * the clock held just short of it, the watch asks again and again. */
void the_watch_looks_when_a_call_turns_slow()
{
	GraphicsWaitFigures figures{&fake_clock};
	std::uint16_t available = 0;
	std::uint16_t used = 0;
	figures.publishRing(&available, &used);
	const GraphicsWaitWatch watch{figures, [](std::string_view) {}};
	figures.beginCall(GraphicsActivity::command, 0x207, 3);
	fake_now += second - 1'000'000;
	const auto from = clock_reads.load(std::memory_order_acquire);
	require(within(10s,
		[&] {
			return clock_reads.load(std::memory_order_acquire) >=
				from + 100;
		}),
		"no look of its own for a call about to turn slow");
	figures.endCall();
}

/* The look of its own comes when the call turns slow and no sooner: with the
 * clock held 400 ms short of it, the watch looks at its periodic rate, at most
 * nine looks of two clock reads in two seconds. */
void the_watch_waits_until_a_call_turns_slow()
{
	GraphicsWaitFigures figures{&fake_clock};
	std::uint16_t available = 0;
	std::uint16_t used = 0;
	figures.publishRing(&available, &used);
	const GraphicsWaitWatch watch{figures, [](std::string_view) {}};
	figures.beginCall(GraphicsActivity::command, 0x207, 3);
	fake_now += second / 10 * 6;
	const auto from = clock_reads.load(std::memory_order_acquire);
	require(within(10s, [&] {
		return clock_reads.load(std::memory_order_acquire) >= from + 4;
	}),
		"the watch did not look at the call");
	const auto settled = clock_reads.load(std::memory_order_acquire);
	std::this_thread::sleep_for(2s);
	const auto reads =
		clock_reads.load(std::memory_order_acquire) - settled;
	if (reads > 30)
		(void)std::fprintf(stderr, "%llu clock reads in 2 s\n",
			static_cast<unsigned long long>(reads));
	require(reads <= 30, "the watch looks before the call turns slow");
	figures.endCall();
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
	int fence[2] = {-1, -1};
	require(pipe(fence) == 0);
	const Staged worker{"graphics-test:gdrv0", Staged::Role::working};
	/* The service thread, stuck in a call that the guest waits for, in the
	 * fence of a driver's queue. */
	std::thread service{[&] {
		figures.publishRing(&available, &used);
		figures.noteKick();
		figures.beginCall(GraphicsActivity::command, 0x207, 3);
		staged_fence_wait(fence[0]);
		figures.endCall();
	}};
	/* A failed check leaves the scope with the thread still in its call. */
	const struct Joined final {
		int *fence;
		std::thread &thread;
		~Joined()
		{
			if (thread.joinable()) {
				require(write(fence[1], "r", 1) == 1);
				thread.join();
			}
			(void)close(fence[0]);
			(void)close(fence[1]);
		}
	} joined{fence, service};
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
		require(write(fence[1], "r", 1) == 1);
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
			slot.find(" where the service thread was (waiting, "
				  "stack 1), innermost first:\n") !=
				std::string::npos &&
			slot.find(" a driver thread at a job then, the threaded "
				  "context's worker (waiting, stack 2)") !=
				std::string::npos &&
			slot.find("staged_compile") != std::string::npos &&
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
		the_host_probe_takes_the_queue_threads_at_a_job();
		the_host_probe_reads_a_bounded_number_of_frames();
		the_host_probe_takes_a_queue_thread_deep_in_a_recursion();
		the_host_probe_keeps_the_first_queues_of_the_busy_threads();
		the_watch_looks_when_a_call_turns_slow();
		the_watch_waits_until_a_call_turns_slow();
		the_session_record_gets_the_graphics_slot();
	} catch (const std::exception &error) {
		std::fprintf(stderr, "graphics wait watch test failed: %s\n",
			error.what());
		return EXIT_FAILURE;
	}
	std::puts("graphics wait watch tests passed");
	return EXIT_SUCCESS;
}
