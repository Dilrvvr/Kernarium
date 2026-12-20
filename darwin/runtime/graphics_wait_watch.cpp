// SPDX-License-Identifier: GPL-2.0-or-later
#include "graphics_wait_watch.hpp"

#include "platform/host_state_figures.hpp"
#include "session_record.hpp"
#include "thread_fence.hpp"

#include <array>
#include <atomic>
#include <cstring>
#include <ctime>
#include <dlfcn.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <optional>
#include <poll.h>
#include <pthread.h>
#include <pthread/qos.h>
#include <span>
#include <string_view>
#include <sys/event.h>
#include <thread>
#include <unistd.h>
#include <utility>

namespace uml::runtime {
namespace {

using ::uml::platform::GraphicsWaitFigures;

static_assert(graphics_wait::slot_bytes == session_graphics_slot_bytes);

constexpr int look_period_ms = 250;
/* This many looks in a row that find nothing to wait for put the watch to
 * sleep. */
constexpr unsigned quiet_looks_to_park = 8;

constexpr uintptr_t timer_event = 1;
constexpr uintptr_t wake_event = 2;
constexpr uintptr_t due_event = 3;

/* A return address may carry a pointer signature. */
[[nodiscard]] std::uint64_t strip_signature(std::uint64_t address) noexcept
{
#if defined(__arm64__)
	std::uint64_t stripped;
	__asm__("mov x30, %1\n\txpaclri\n\tmov %0, x30"
		: "=r"(stripped)
		: "r"(address)
		: "x30");
	return stripped;
#else
	return address;
#endif
}

/* The return addresses of the thread's frames, innermost first: what it is
 * stopped at, its link register and then each saved one. No lock is taken and
 * nothing allocated while the thread is held, and no more frames are read than
 * a walk has room for, whatever the chain holds. A recursion fills the walk
 * with one address, so that it still ends inside it. */
[[nodiscard]] std::size_t frames_of(thread_act_t thread,
	std::array<std::uint64_t, graphics_wait::stack_walk_limit> &addresses,
	auto &&still_wanted) noexcept
{
	thread_fence_sampling.store(pthread_mach_thread_np(pthread_self()),
		std::memory_order_seq_cst);
	if (thread_suspend(thread) != KERN_SUCCESS) {
		thread_fence_sampling.store(MACH_PORT_NULL, std::memory_order_seq_cst);
		return 0;
	}
	std::size_t count = 0;
#if defined(__arm64__)
	arm_thread_state64_t state{};
	mach_msg_type_number_t words = ARM_THREAD_STATE64_COUNT;
	if (still_wanted() &&
	    thread_get_state(thread, ARM_THREAD_STATE64,
		    reinterpret_cast<thread_state_t>(&state), &words) ==
		    KERN_SUCCESS) {
		const std::uint64_t pc = arm_thread_state64_get_pc(state);
		const std::uint64_t lr =
			strip_signature(arm_thread_state64_get_lr(state));
		if (pc != 0)
			addresses[count++] = pc;
		if (lr != 0 && lr != pc)
			addresses[count++] = lr;
		auto frame = static_cast<std::uintptr_t>(
			arm_thread_state64_get_fp(state));
		for (std::size_t steps = 0; steps < addresses.size() &&
		     count < addresses.size() && frame != 0 &&
		     (frame & 0xf) == 0;
		     ++steps) {
			std::uint64_t record[2] = {};
			vm_size_t read = 0;
			if (vm_read_overwrite(mach_task_self(), frame,
				    sizeof record,
				    reinterpret_cast<vm_address_t>(record),
				    &read) != KERN_SUCCESS ||
			    read != sizeof record)
				break;
			const std::uint64_t saved = strip_signature(record[1]);
			if (saved == 0)
				break;
			/* The first record can hold what the link register
			 * still does. */
			if (steps != 0 || saved != lr)
				addresses[count++] = saved;
			if (record[0] <= frame)
				break;
			frame = static_cast<std::uintptr_t>(record[0]);
		}
	}
#endif
	(void)thread_resume(thread);
	thread_fence_sampling.store(MACH_PORT_NULL, std::memory_order_seq_cst);
	return count;
}

/* How far past a symbol an address can be and still be its function's: a
 * stripped image names the exported symbol before it instead. */
constexpr std::uint64_t symbol_reach = 0x10000;

[[nodiscard]] graphics_wait::Frame describe(std::uint64_t address) noexcept
{
	Dl_info found{};
	if (dladdr(reinterpret_cast<const void *>(address), &found) == 0 ||
	    found.dli_fname == nullptr || found.dli_fbase == nullptr)
		/* The address itself would say where the process was loaded. */
		return {.image = "?", .system = true};
	const std::string_view path{found.dli_fname};
	const char *name = std::strrchr(found.dli_fname, '/');
	graphics_wait::Frame frame{
		.image = name != nullptr ? name + 1 : found.dli_fname,
		.offset = address -
			reinterpret_cast<std::uint64_t>(found.dli_fbase),
		.system = path.starts_with("/usr/lib/") ||
			path.starts_with("/System/") ||
			/* A Simulator keeps its system under its runtime. */
			path.find("/RuntimeRoot/") != std::string_view::npos};
	const auto symbol_start =
		reinterpret_cast<std::uint64_t>(found.dli_saddr);
	if (found.dli_sname != nullptr && symbol_start != 0 &&
	    address >= symbol_start && address - symbol_start < symbol_reach &&
	    std::strcmp(found.dli_sname, "<redacted>") != 0) {
		frame.symbol = found.dli_sname;
		frame.symbol_offset = address - symbol_start;
	}
	return frame;
}

/* The frames a sweep of the threads has described: the idle threads of the
 * driver's queues stop at the same addresses, and describing one searches its
 * image's symbols. */
class Described final {
public:
	[[nodiscard]] graphics_wait::Frame of(std::uint64_t address) noexcept
	{
		for (std::size_t index = 0; index < count_; ++index)
			if (addresses_[index] == address)
				return frames_[index];
		const graphics_wait::Frame frame = describe(address);
		if (count_ < addresses_.size()) {
			addresses_[count_] = address;
			frames_[count_++] = frame;
		}
		return frame;
	}

private:
	static constexpr std::size_t capacity = 96;
	std::array<std::uint64_t, capacity> addresses_{};
	std::array<graphics_wait::Frame, capacity> frames_{};
	std::size_t count_{};
};

using Walked = std::array<graphics_wait::Frame, graphics_wait::stack_walk_limit>;

/* A walk that is wanted whatever the thread does. */
constexpr auto any_walk = [] { return true; };

/* The walk of `target`, described, and whether it waited when it was sampled;
 * no frames where it cannot be read, or where `still_wanted`, asked while the
 * thread is held, says no. */
[[nodiscard]] std::size_t walk_of(thread_act_t target, Described &described,
	Walked &walked, bool &waiting, auto &&still_wanted) noexcept
{
	thread_basic_info_data_t basic{};
	mach_msg_type_number_t words = THREAD_BASIC_INFO_COUNT;
	if (thread_info(target, THREAD_BASIC_INFO,
		    reinterpret_cast<thread_info_t>(&basic), &words) !=
	    KERN_SUCCESS)
		return 0;
	waiting = basic.run_state != TH_STATE_RUNNING;
	std::array<std::uint64_t, graphics_wait::stack_walk_limit> addresses{};
	const std::size_t count = frames_of(target, addresses, still_wanted);
	/* dladdr takes the loader's lock, so only after the thread runs
	 * again. */
	for (std::size_t index = 0; index < count; ++index)
		walked[index] = described.of(addresses[index]);
	return count;
}

/* The thread's name, CPU time and run state. */
[[nodiscard]] bool extended_of(
	thread_act_t thread, thread_extended_info_data_t &extended) noexcept
{
	mach_msg_type_number_t words = THREAD_EXTENDED_INFO_COUNT;
	return thread_info(thread, THREAD_EXTENDED_INFO,
		       reinterpret_cast<thread_info_t>(&extended), &words) ==
		KERN_SUCCESS;
}

[[nodiscard]] std::string_view name_of(
	const thread_extended_info_data_t &extended) noexcept
{
	return {extended.pth_name,
		strnlen(extended.pth_name, sizeof(extended.pth_name))};
}

[[nodiscard]] std::optional<graphics_wait::Queue> queue_of_thread(
	thread_act_t thread) noexcept
{
	thread_extended_info_data_t extended{};
	if (!extended_of(thread, extended))
		return std::nullopt;
	return graphics_wait::queue_of(name_of(extended));
}

/* Calls `visit` with each of the process's threads. */
void for_each_thread(auto &&visit) noexcept
{
	thread_act_array_t threads{};
	mach_msg_type_number_t total = 0;
	if (task_threads(mach_task_self(), &threads, &total) != KERN_SUCCESS)
		return;
	for (mach_msg_type_number_t index = 0; index < total; ++index) {
		visit(threads[index]);
		(void)mach_port_deallocate(mach_task_self(), threads[index]);
	}
	(void)vm_deallocate(mach_task_self(),
		reinterpret_cast<vm_address_t>(threads),
		total * sizeof(thread_act_t));
}

/* The ring thread at this port as it is; false when it is none. */
[[nodiscard]] bool ring_thread_at(
	thread_act_t thread, graphics_wait::RingThread &ring) noexcept
{
	thread_extended_info_data_t extended{};
	if (!extended_of(thread, extended))
		return false;
	const auto context = graphics_wait::ring_of(name_of(extended));
	if (!context)
		return false;
	ring = {.port = thread,
		.context = *context,
		.cpu_ns = extended.pth_user_time + extended.pth_system_time,
		.waiting = extended.pth_run_state != TH_STATE_RUNNING};
	return true;
}

/* Keeps `peer` in the order of the queues, the threads of one queue in the
 * order they were found. */
void keep_peer(std::span<graphics_wait::Peer> found, std::size_t &kept,
	const graphics_wait::Peer &peer) noexcept
{
	std::size_t at = kept;
	while (at > 0 && peer.queue < found[at - 1].queue)
		--at;
	if (at >= found.size())
		return;
	for (std::size_t index = std::min(kept, found.size() - 1); index > at;
	     --index)
		found[index] = found[index - 1];
	found[at] = peer;
	kept = std::min(kept + 1, found.size());
}

/* Whether a queue thread of the driver, other than the calling one, is inside
 * a Metal compile, by one walk of each. Read by the GPU service thread
 * through the figures (GraphicsWaitFigures::metalCompileInProgress). */
[[nodiscard]] bool queue_thread_in_metal_compile() noexcept
{
	const auto self = pthread_mach_thread_np(pthread_self());
	Described described;
	Walked walked{};
	bool found = false;
	for_each_thread([&](thread_act_t thread) {
		if (found || thread == self || !queue_of_thread(thread))
			return;
		bool waiting = false;
		const std::size_t count =
			walk_of(thread, described, walked, waiting, any_walk);
		found = graphics_wait::in_metal_compile(
			std::span{walked}.first(count));
	});
	return found;
}

class HostProbe final : public graphics_wait::Probe {
public:
	bool kick_pending(int descriptor) noexcept override
	{
		pollfd kick{descriptor, POLLIN, 0};
		return ::poll(&kick, 1, 0) == 1 && (kick.revents & POLLIN) != 0;
	}

	int memory_pressure() noexcept override
	{
		return ::uml::platform::publishedMemoryPressure();
	}

	std::int64_t wall_ms() noexcept override
	{
		return ::uml::platform::graphicsWaitWallMs();
	}

	graphics_wait::Stack sample(std::uint32_t thread) noexcept override
	{
		graphics_wait::Stack stack{};
		const auto target = static_cast<thread_act_t>(thread);
		if (target == pthread_mach_thread_np(pthread_self()))
			return stack;
		Described described;
		Walked walked{};
		bool waiting = false;
		const std::size_t count =
			walk_of(target, described, walked, waiting, any_walk);
		if (count == 0)
			return stack;
		stack.taken = true;
		stack.waiting = waiting;
		graphics_wait::keep_frames(stack, std::span{walked}.first(count));
		return stack;
	}

	std::size_t sample_busy_queue_threads(std::uint32_t waiter,
		std::span<graphics_wait::Peer> found) noexcept override
	{
		const auto self = pthread_mach_thread_np(pthread_self());
		Described described;
		Walked walked{};
		std::size_t busy = 0;
		std::size_t kept = 0;
		for_each_thread([&](thread_act_t thread) {
			const auto queue = thread != self && thread != waiter ?
				queue_of_thread(thread) : std::nullopt;
			if (!queue)
				return;
			bool waiting = false;
			const std::size_t count = walk_of(
				thread, described, walked, waiting, any_walk);
			const auto frames = std::span{walked}.first(count);
			if (graphics_wait::at_a_job(frames)) {
				keep_peer(found, kept,
					{*queue,
						graphics_wait::peer_stack(
							frames, waiting)});
				++busy;
			}
		});
		return busy;
	}

	std::size_t find_ring_threads(
		std::span<graphics_wait::RingThread> found) noexcept override
	{
		const auto self = pthread_mach_thread_np(pthread_self());
		std::size_t rings = 0;
		for_each_thread([&](thread_act_t thread) {
			graphics_wait::RingThread now{};
			if (thread == self || !ring_thread_at(thread, now))
				return;
			if (rings < found.size()) {
				/* The caller's hold on the port, past the
				 * list's own. */
				if (mach_port_mod_refs(mach_task_self(), thread,
					    MACH_PORT_RIGHT_SEND, 1) != KERN_SUCCESS)
					return;
				found[rings] = now;
			}
			++rings;
		});
		return rings;
	}

	bool read_ring_thread(
		graphics_wait::RingThread &thread) noexcept override
	{
		graphics_wait::RingThread now{};
		if (!ring_thread_at(thread.port, now) ||
		    now.context != thread.context)
			return false;
		thread = now;
		return true;
	}

	void release_ring_thread(std::uint32_t port) noexcept override
	{
		(void)mach_port_deallocate(mach_task_self(), port);
	}

	graphics_wait::RingSample sample_ring(
		const graphics_wait::RingThread &thread) noexcept override
	{
		graphics_wait::RingSample sample{};
		/* The same context's ring, waiting, with no CPU time used since
		 * it was read: it has not run, so it is where it was then. */
		const auto unmoved = [&] {
			graphics_wait::RingThread now{thread};
			return read_ring_thread(now) && now.waiting &&
				now.cpu_ns == thread.cpu_ns;
		};
		if (thread.port == pthread_mach_thread_np(pthread_self()) ||
		    !unmoved())
			return sample;
		Described described;
		Walked walked{};
		bool waiting = false;
		/* Asked again while the thread is held: it may have woken in
		 * between. */
		const std::size_t count = walk_of(
			thread.port, described, walked, waiting, unmoved);
		if (count == 0)
			return sample;
		const auto frames = std::span{walked}.first(count);
		sample.stack = graphics_wait::ring_stack(frames, waiting);
		sample.in_command = graphics_wait::ring_in_command(frames);
		sample.compile = graphics_wait::in_metal_compile(frames);
		return sample;
	}
};

[[nodiscard]] std::int64_t wall_seconds() noexcept
{
	return static_cast<std::int64_t>(std::time(nullptr));
}

} // namespace

struct GraphicsWaitWatch::State final {
	State(GraphicsWaitFigures &figures_, Writer writer_,
		graphics_wait::Probe &probe_)
		: figures{figures_}, writer{std::move(writer_)}, probe{probe_},
		  log{figures_.now(), figures_.snapshot()},
		  base_unix{wall_seconds()}
	{
	}

	GraphicsWaitFigures &figures;
	Writer writer;
	graphics_wait::Probe &probe;
	graphics_wait::Log log;
	std::int64_t base_unix;
	char slot[graphics_wait::slot_bytes]{};
	int queue{-1};
	bool compile_look_set{false};
	std::atomic<bool> stopping{false};
	std::thread thread;

	void change(struct kevent event) const noexcept
	{
		(void)::kevent(queue, &event, 1, nullptr, 0, nullptr);
	}

	void arm_timer(bool armed) const noexcept
	{
		struct kevent event {};
		EV_SET(&event, timer_event, EVFILT_TIMER,
			armed ? EV_ADD : EV_DELETE, 0, look_period_ms, nullptr);
		change(event);
	}

	/* A look of its own at `due_ns`, on the figures' clock, for a call that
	 * turns slow then. */
	void arm_due(std::uint64_t due_ns) const noexcept
	{
		const std::uint64_t now = figures.now();
		const std::uint64_t wait = due_ns > now ? due_ns - now : 0;
		struct kevent event {};
		EV_SET(&event, due_event, EVFILT_TIMER, EV_ADD | EV_ONESHOT,
			NOTE_USECONDS | NOTE_CRITICAL,
			static_cast<intptr_t>(wait / 1000 + 1), nullptr);
		change(event);
	}

	/* A kick the service thread has not read ends the sleep too. */
	void watch_kick(int descriptor, bool watched) const noexcept
	{
		if (descriptor < 0)
			return;
		struct kevent event {};
		EV_SET(&event, static_cast<uintptr_t>(descriptor), EVFILT_READ,
			watched ? (EV_ADD | EV_ONESHOT) : EV_DELETE, 0, 0, nullptr);
		change(event);
	}

	void write() noexcept
	{
		const std::size_t used = log.format(
			slot, sizeof(slot), base_unix, wall_seconds());
		std::memset(slot + used, ' ', sizeof(slot) - 1 - used);
		slot[sizeof(slot) - 1] = '\n';
		writer({slot, sizeof(slot)});
	}

	void run() noexcept
	{
		(void)pthread_setname_np(graphics_wait_thread_name);
		(void)pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0);
		arm_timer(true);
		bool parked = false;
		int watched_kick = -1;
		unsigned quiet_looks = 0;
		while (!stopping.load(std::memory_order_acquire)) {
			struct kevent woken {};
			if (::kevent(queue, nullptr, 0, &woken, 1, nullptr) < 0)
				continue;
			if (stopping.load(std::memory_order_acquire))
				break;
			if (parked) {
				figures.unpark();
				watch_kick(watched_kick, false);
				arm_timer(true);
				parked = false;
				quiet_looks = 0;
			} else if (woken.filter != EVFILT_TIMER) {
				/* A wake of a sleep that was over by then. */
				continue;
			}
			const std::uint64_t seen = figures.activityCount();
			if (log.look(figures.now(), figures, probe))
				write();
			if (log.due_ns() != 0)
				arm_due(log.due_ns());
			quiet_looks = log.quiet() ? quiet_looks + 1 : 0;
			if (quiet_looks < quiet_looks_to_park)
				continue;
			watched_kick = figures.kickDescriptor();
			watch_kick(watched_kick, true);
			if (figures.park(queue, wake_event, seen)) {
				arm_timer(false);
				parked = true;
			} else {
				watch_kick(watched_kick, false);
			}
			quiet_looks = 0;
		}
		figures.unpark();
		/* The last record is always written: a session that waited for
		 * nothing says so, with its counters. */
		(void)log.close(figures.now(), figures, probe);
		write();
	}
};

GraphicsWaitWatch::GraphicsWaitWatch(GraphicsWaitFigures &figures,
	Writer writer, graphics_wait::Probe *probe)
	: state_{std::make_unique<State>(figures, std::move(writer),
		  probe != nullptr ? *probe : host_graphics_probe())}
{
	/* The host's own probe also serves the GPU's parking of busy contexts. */
	if (probe == nullptr) {
		figures.setCompileLook(&queue_thread_in_metal_compile);
		state_->compile_look_set = true;
	}
	state_->queue = ::kqueue();
	if (state_->queue < 0)
		return;
	(void)::fcntl(state_->queue, F_SETFD, FD_CLOEXEC);
	struct kevent event {};
	EV_SET(&event, wake_event, EVFILT_USER, EV_ADD | EV_CLEAR, 0, 0, nullptr);
	state_->change(event);
	state_->thread = std::thread{[state = state_.get()] { state->run(); }};
}

GraphicsWaitWatch::~GraphicsWaitWatch()
{
	if (state_->compile_look_set)
		state_->figures.setCompileLook(nullptr);
	if (state_->thread.joinable()) {
		state_->stopping.store(true, std::memory_order_release);
		struct kevent event {};
		EV_SET(&event, wake_event, EVFILT_USER, 0, NOTE_TRIGGER, 0, nullptr);
		state_->change(event);
		state_->thread.join();
	}
	if (state_->queue >= 0)
		(void)::close(state_->queue);
}

graphics_wait::Probe &host_graphics_probe() noexcept
{
	static HostProbe probe;
	return probe;
}

std::unique_ptr<GraphicsWaitWatch> start_graphics_wait_watch() noexcept
{
	if (!session_record_open())
		return nullptr;
	try {
		return std::make_unique<GraphicsWaitWatch>(
			::uml::platform::graphicsWaitFigures(),
			[](std::string_view text) {
				write_session_graphics_slot(text);
			});
	} catch (...) {
		return nullptr;
	}
}

} // namespace uml::runtime
