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
#include <mach/mach.h>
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
using uml::runtime::graphics_wait::RingSample;
using uml::runtime::graphics_wait::RingThread;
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

/* The renderer's ring threads as it runs them: in the ring thread's function
 * each waits for more to do, or is in a command, here a pipeline compile it
 * waits for. The record reads that function's and the Metal bridge's names,
 * so these carry them. */
void staged_ring_loop(int more, int job, const std::atomic<bool> *stop)
	__asm__("_vkr_ring_thread");
char staged_pipeline(int job) __asm__("_mtl_new_render_pipeline");

[[gnu::noinline]] char staged_pipeline(int job)
{
	char byte = 0;
	require(read(job, &byte, 1) == 1);
	require(job >= 0);
	return byte;
}

/* A command that runs a little and waits a little. */
[[gnu::noinline]] void staged_short_command()
{
	const auto end = std::chrono::steady_clock::now() + 1ms;
	while (std::chrono::steady_clock::now() < end) {
	}
	(void)usleep(3000);
}

[[gnu::noinline]] void staged_ring_loop(
	int more, int job, const std::atomic<bool> *stop)
{
	/* Each byte ends the compile: after a short command, or a change of
	 * the thread's name, the thread is in another. */
	while (job >= 0) {
		const char what = staged_pipeline(job);
		if (what == 's')
			staged_short_command();
		else if (what == 'n')
			(void)pthread_setname_np("audio-worker");
		else if (what == 'o')
			(void)pthread_setname_np("vkr-ring-10");
		else
			break;
	}
	while (stop != nullptr && !stop->load(std::memory_order_acquire))
		staged_short_command();
	char byte = 0;
	require(read(more, &byte, 1) == 1);
	require(more >= 0);
}

/* A thread named as `name` that is such a ring thread until it goes. */
class StagedRing final {
public:
	enum class Role { idle, compiling, working };

	StagedRing(const char *name, Role role)
		: compiling_{role == Role::compiling}
	{
		require(pipe(more_) == 0 && pipe(job_) == 0);
		thread_ = std::thread{[this, name, role] {
			(void)pthread_setname_np(name);
			named_.store(true, std::memory_order_release);
			staged_ring_loop(more_[0],
				role == Role::compiling ? job_[0] : -1,
				role == Role::working ? &stop_ : nullptr);
		}};
		require(within(3s, [this] {
			return named_.load(std::memory_order_acquire);
		}));
	}
	~StagedRing()
	{
		finish_command();
		stop_.store(true, std::memory_order_release);
		require(write(more_[1], "r", 1) == 1);
		thread_.join();
		for (const int descriptor :
			{more_[0], more_[1], job_[0], job_[1]})
			(void)close(descriptor);
	}
	StagedRing(const StagedRing &) = delete;
	StagedRing &operator=(const StagedRing &) = delete;

	/* The compile returns, and the thread waits for more. */
	void finish_command()
	{
		if (compiling_)
			require(write(job_[1], "r", 1) == 1);
		compiling_ = false;
	}
	/* The thread runs a short command and is in the next compile. */
	void step()
	{
		require(write(job_[1], "s", 1) == 1);
	}
	/* The thread is another context's ring's, or no ring's any more, and
	 * is in a compile. */
	void move()
	{
		require(write(job_[1], "o", 1) == 1);
	}
	void rename()
	{
		require(write(job_[1], "n", 1) == 1);
	}

private:
	int more_[2]{-1, -1};
	int job_[2]{-1, -1};
	bool compiling_{};
	std::atomic<bool> named_{};
	std::atomic<bool> stop_{};
	std::thread thread_;
};

/* The ring threads a pass finds, whose ports it holds until it goes. */
class Rings final {
public:
	Rings()
		: count{uml::runtime::host_graphics_probe().find_ring_threads(
			  found)}
	{
		require(count <= found.size());
	}
	~Rings()
	{
		for (std::size_t index = 0; index < count; ++index)
			uml::runtime::host_graphics_probe().release_ring_thread(
				found[index].port);
	}
	Rings(const Rings &) = delete;
	Rings &operator=(const Rings &) = delete;

	[[nodiscard]] const RingThread &of(std::uint32_t context) const
	{
		for (std::size_t index = 0; index < count; ++index)
			if (found[index].context == context)
				return found[index];
		require(false, "no ring thread of the context");
		return found[0];
	}

	std::array<RingThread, 8> found{};
	std::size_t count{};
};

/* The holds this process has on a port. */
[[nodiscard]] mach_port_urefs_t holds_of(std::uint32_t port)
{
	mach_port_urefs_t holds = 0;
	require(mach_port_get_refs(mach_task_self(), port,
			MACH_PORT_RIGHT_SEND, &holds) == KERN_SUCCESS);
	return holds;
}

[[nodiscard]] thread_extended_info_data_t extended_info(std::uint32_t port)
{
	thread_extended_info_data_t extended{};
	mach_msg_type_number_t words = THREAD_EXTENDED_INFO_COUNT;
	require(thread_info(port, THREAD_EXTENDED_INFO,
			reinterpret_cast<thread_info_t>(&extended), &words) ==
		KERN_SUCCESS);
	return extended;
}

/* The `count` ring threads there are have reached their waits: none runs. */
[[nodiscard]] bool still(std::size_t count)
{
	auto &probe = uml::runtime::host_graphics_probe();
	return within(5s, [&] {
		const Rings rings;
		if (rings.count != count)
			return false;
		std::this_thread::sleep_for(50ms);
		for (std::size_t index = 0; index < count; ++index) {
			RingThread then = rings.found[index];
			if (!probe.read_ring_thread(then) || !then.waiting ||
			    then.cpu_ns != rings.found[index].cpu_ns)
				return false;
		}
		return true;
	});
}

void the_host_probe_takes_the_ring_threads()
{
	auto &probe = uml::runtime::host_graphics_probe();
	require(Rings{}.count == 0);
	const StagedRing idle{"vkr-ring-5", StagedRing::Role::idle};
	const StagedRing compiling{"vkr-ring-6", StagedRing::Role::compiling};
	/* Neither a ring's monitor nor a driver's thread is a ring thread. */
	const Staged monitor{"vkr-ringmon-5", Staged::Role::idle};
	require(still(2), "the ring threads do not come to rest");
	const Rings rings;
	require(rings.count == 2);
	const RingThread &first = rings.of(5);
	const RingThread &second_one = rings.of(6);
	require(first.port != 0 && second_one.port != 0 &&
		first.port != second_one.port && first.waiting &&
		second_one.waiting);
	/* The CPU time is the thread's in the system as well as its own. */
	const auto times = extended_info(first.port);
	require(times.pth_system_time != 0 &&
		first.cpu_ns ==
			times.pth_user_time + times.pth_system_time);

	/* Each pass holds the ports it gave out, and no other, once. */
	const auto held = holds_of(first.port);
	const auto held_second = holds_of(second_one.port);
	{
		const Rings again;
		require(holds_of(first.port) == held + 1 &&
			holds_of(second_one.port) == held_second + 1);
	}
	require(holds_of(first.port) == held &&
		holds_of(second_one.port) == held_second);
	std::array<RingThread, 1> one{};
	require(probe.find_ring_threads(one) == 2 && one[0].port != 0);
	require(holds_of(first.port) + holds_of(second_one.port) ==
		held + held_second + 1);
	probe.release_ring_thread(one[0].port);

	const RingSample compile = probe.sample_ring(second_one);
	require(compile.stack.taken && compile.stack.waiting &&
		compile.in_command && compile.compile &&
		names(compile.stack, "mtl_new_render_pipeline") &&
		!names(compile.stack, "vkr_ring_thread"));
	const RingSample wait = probe.sample_ring(first);
	require(wait.stack.taken && wait.stack.waiting && !wait.in_command &&
		!wait.compile);

	/* One that has gone is read no more. */
	std::array<RingThread, 8> found{};
	std::size_t count = 0;
	{
		const StagedRing leaving{"vkr-ring-8", StagedRing::Role::idle};
		require(still(3));
		count = probe.find_ring_threads(found);
	}
	require(count == 3);
	for (std::size_t index = 0; index < count; ++index) {
		RingThread gone = found[index];
		if (gone.context == 8)
			require(!probe.read_ring_thread(gone) &&
				!probe.sample_ring(gone).stack.taken);
		probe.release_ring_thread(found[index].port);
	}

	/* The thread that looks is neither found nor held. */
	require(pthread_setname_np("vkr-ring-99") == 0);
	require(Rings{}.count == 2);
	require(!probe.sample_ring({.port = pthread_mach_thread_np(
					    pthread_self()),
				    .context = 99,
				    .waiting = true})
			.stack.taken);
	require(pthread_setname_np("") == 0);

	/* One that runs short commands is seen running, and uses CPU time all
	 * the while. */
	const StagedRing working{"vkr-ring-7", StagedRing::Role::working};
	const Rings with_working;
	RingThread now = with_working.of(7);
	const std::uint64_t before = now.cpu_ns;
	require(within(5s,
			[&] {
				require(probe.read_ring_thread(now));
				return !now.waiting;
			}),
		"a working ring thread is never seen running");
	require(within(5s,
			[&] {
				require(probe.read_ring_thread(now));
				return now.cpu_ns > before;
			}),
		"no CPU time of a working ring thread");
}

/* A thread that has run since it was read is in another command than the one
 * it was read in, or in none, so it is not sampled; nor is one that is no
 * ring's any more. */
void the_host_probe_leaves_a_ring_thread_that_ran()
{
	auto &probe = uml::runtime::host_graphics_probe();
	StagedRing ring{"vkr-ring-9", StagedRing::Role::compiling};
	require(still(1));
	const Rings rings;
	const RingThread listed = rings.of(9);
	require(probe.sample_ring(listed).in_command);

	/* Woken between the list and the sample: a short command, then a
	 * compile again, in which it waits as it did. */
	ring.step();
	require(within(5s,
			[&] {
				RingThread now = listed;
				require(probe.read_ring_thread(now));
				return now.cpu_ns != listed.cpu_ns;
			}) &&
		still(1));
	const RingSample later = probe.sample_ring(listed);
	require(!later.stack.taken && !later.in_command,
		"a thread that ran since it was read was sampled");
	RingThread now = listed;
	require(probe.read_ring_thread(now));
	require(probe.sample_ring(now).in_command);

	/* Renamed between them, to another context's ring and to no ring: it
	 * is not read as the thread it was, or sampled, even with the CPU time
	 * it has by then. */
	for (const bool another : {true, false}) {
		if (another)
			ring.move();
		else
			ring.rename();
		require(within(5s,
				[&] {
					RingThread then = now;
					return !probe.read_ring_thread(then);
				}),
			"a renamed thread is read as before");
		require(!probe.sample_ring(now).stack.taken);
		require(within(5s, [&] {
			const auto one = extended_info(now.port);
			std::this_thread::sleep_for(50ms);
			const auto other = extended_info(now.port);
			now.cpu_ns =
				other.pth_user_time + other.pth_system_time;
			return other.pth_run_state != TH_STATE_RUNNING &&
				one.pth_user_time + one.pth_system_time ==
					now.cpu_ns;
		}));
		require(!probe.sample_ring(now).stack.taken,
			"a renamed thread was sampled");
	}
}

/* One held in a compile is written with its stack, and its end; one that
 * waits for more is not, and lets the watch sleep; one that runs short
 * commands is not either. */
void the_watch_records_a_ring_thread_held_in_a_compile()
{
	GraphicsWaitFigures figures{&fake_clock};
	std::uint16_t available = 0;
	std::uint16_t used = 0;
	figures.publishRing(&available, &used);
	figures.noteVenusContexts(1);
	Written written;
	const StagedRing idle{"vkr-ring-5", StagedRing::Role::idle};
	StagedRing compiling{"vkr-ring-6", StagedRing::Role::compiling};
	require(still(2));
	std::uint32_t port = 0;
	mach_port_urefs_t held = 0;
	{
		const Rings rings;
		port = rings.of(5).port;
		held = holds_of(port) - 1;
	}
	{
		const GraphicsWaitWatch watch{figures,
			[&written](std::string_view slot) {
				written.take(slot);
			}};
		require(looked() && written.count() == 0,
			"a record before its time");
		/* A sweep holds the port more while it is in it. */
		require(within(3s, [&] { return holds_of(port) == held + 1; }),
			"the watch does not hold the port of a ring it follows");
		fake_now += 2 * second;
		require(within(3s,
				[&] {
					return written.holds(
						"\nring thread in one command: thread ");
				}),
			"no record of a ring thread held in a compile");
		require(written.holds(", of Vulkan context 6, ") &&
			written.holds(
				", still in it\n in a Metal compile: yes\n") &&
			written.holds(
				" where the ring thread was (waiting, ") &&
			written.holds("mtl_new_render_pipeline") &&
			written.holds("longer: 1\n") &&
			!written.holds("of Vulkan context 5"));

		compiling.finish_command();
		require(within(3s,
				[&] { return written.holds(", then went on\n"); }),
			"the end of the command is not written");
		require(still(2) && looked());
		fake_now += 2 * second;
		require(asleep(figures),
			"ring threads that wait keep the watch up");
		const unsigned count = written.count();
		const auto reads = clock_reads.load();
		fake_now += 10 * second;
		std::this_thread::sleep_for(700ms);
		require(written.count() == count && clock_reads.load() == reads,
			"a sleeping watch looked");

		/* The guest asks for a ring and notices the service thread,
		 * which wakes the watch; the commands that follow are short
		 * ones. */
		const StagedRing working{
			"vkr-ring-7", StagedRing::Role::working};
		figures.noteVenusRingRequest();
		figures.noteKick();
		set_ring(available, 1);
		set_ring(used, 1);
		for (int step = 0; step < 6; ++step) {
			require(looked(), "the watch does not look");
			fake_now += 2 * second;
		}
		require(looked() && !figures.parked() &&
				written.count() == count,
			"short commands were written");
	}
	require(holds_of(port) == held, "the watch kept a port");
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
		the_host_probe_takes_the_ring_threads();
		the_host_probe_leaves_a_ring_thread_that_ran();
		the_watch_records_a_ring_thread_held_in_a_compile();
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
