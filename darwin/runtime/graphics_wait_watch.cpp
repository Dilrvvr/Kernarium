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
 * nothing allocated while the thread is held. */
[[nodiscard]] std::size_t frames_of(thread_act_t thread,
	std::array<std::uint64_t, graphics_wait::stack_walk_limit> &addresses)
	noexcept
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
	if (thread_get_state(thread, ARM_THREAD_STATE64,
		    reinterpret_cast<thread_state_t>(&state), &words) ==
	    KERN_SUCCESS) {
		const auto keep = [&](std::uint64_t address) noexcept {
			if (address != 0 && count < addresses.size() &&
			    (count == 0 || addresses[count - 1] != address))
				addresses[count++] = address;
		};
		keep(arm_thread_state64_get_pc(state));
		keep(strip_signature(arm_thread_state64_get_lr(state)));
		auto frame = static_cast<std::uintptr_t>(
			arm_thread_state64_get_fp(state));
		while (count < addresses.size() && frame != 0 &&
		       (frame & 0xf) == 0) {
			std::uint64_t record[2] = {};
			vm_size_t read = 0;
			if (vm_read_overwrite(mach_task_self(), frame,
				    sizeof record,
				    reinterpret_cast<vm_address_t>(record),
				    &read) != KERN_SUCCESS ||
			    read != sizeof record)
				break;
			keep(strip_signature(record[1]));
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
		thread_basic_info_data_t basic{};
		mach_msg_type_number_t words = THREAD_BASIC_INFO_COUNT;
		if (target == pthread_mach_thread_np(pthread_self()) ||
		    thread_info(target, THREAD_BASIC_INFO,
			    reinterpret_cast<thread_info_t>(&basic), &words) !=
			    KERN_SUCCESS)
			return stack;
		std::array<std::uint64_t, graphics_wait::stack_walk_limit>
			addresses{};
		const std::size_t count = frames_of(target, addresses);
		if (count == 0)
			return stack;
		stack.taken = true;
		stack.waiting = basic.run_state != TH_STATE_RUNNING;
		/* dladdr takes the loader's lock, so only after the thread runs
		 * again. */
		std::array<graphics_wait::Frame, graphics_wait::stack_walk_limit>
			walked{};
		for (std::size_t index = 0; index < count; ++index)
			walked[index] = describe(addresses[index]);
		graphics_wait::keep_frames(stack, std::span{walked}.first(count));
		return stack;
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
		if (log.close(figures.now(), figures, probe))
			write();
	}
};

GraphicsWaitWatch::GraphicsWaitWatch(GraphicsWaitFigures &figures,
	Writer writer, graphics_wait::Probe *probe)
	: state_{std::make_unique<State>(figures, std::move(writer),
		  probe != nullptr ? *probe : host_graphics_probe())}
{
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
