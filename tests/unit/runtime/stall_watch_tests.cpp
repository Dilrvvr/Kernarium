// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * The stall watch against real threads (runtime/stall_watch): carriers the
 * kernel thread registry lists, named as the kernel names them, spend their
 * time in marked waits; the watch writes what it sees into the stall slot of
 * a session record file. A stall here is a carrier that stays in one marked
 * wait, which needs no load on the host.
 */
#include "carrier_activity.hpp"
#include "kernel_threads.hpp"
#include "kernel_waits.hpp"
#include "platform/host_state_figures.hpp"
#include "platform/host_thermal.hpp"
#include "platform/host_wait.hpp"
#include "require.hpp"
#include "scratch_directory.hpp"
#include "session_record.hpp"
#include "stall_record.hpp"
#include "stall_watch.hpp"
#include "stall_watch_testing.hpp"
#include "thread_fence.hpp"
#include "thread_nap.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dispatch/dispatch.h>
#include <fstream>
#include <functional>
#include <iterator>
#include <memory>
#include <random>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <string>
#include <sys/event.h>
#include <sys/resource.h>
#include <sys/select.h>
#include <thread>
#include <time.h>
#include <unistd.h>

/* The main queue's ping is a call of dispatch_async_f. This binary defines
 * the function, so the watch's call binds here and not to libdispatch: it
 * counts the callers by thread, answers the ping at once, and the test
 * requires that no thread of the process's own (uml-*), which the thread fence
 * can hold, ever sends one. The watch's notices to its observer queue (a
 * change of the thermal state) bind here too, run at once on the caller's
 * thread, and are not counted as pings. */
namespace {
std::atomic<int> pings_from_held_threads{0};
std::atomic<int> pings_from_other_threads{0};
} // namespace

extern "C" void dispatch_async_f(dispatch_queue_t queue, void *context,
	dispatch_function_t work)
{
	char name[64]{};
	(void)pthread_getname_np(pthread_self(), name, sizeof(name));
	if (std::strncmp(name, "uml-", 4) == 0)
		++pings_from_held_threads;
	else if (queue == dispatch_get_main_queue())
		++pings_from_other_threads;
	work(context);
}

namespace {

using uml::platform::HostThermalLevel;
using uml::platform::HostThermalState;
using uml::runtime::session_memory_slot_bytes;
using uml::runtime::session_stall_slot_bytes;
using uml::testing::nap;
using uml::testing::require;

/* A thermal source the test moves. It counts the readings made from a thread
 * of the process's own (uml-*), which the thread fence can hold: the watch
 * thread must never read it. */
struct Thermal final : uml::platform::HostThermalProvider {
	static inline std::atomic<int> level{0};
	static inline std::atomic<int> processors{6};
	static inline std::atomic<int> from_held_threads{0};
	static inline std::atomic<int> readings{0};
	/* The watch's notice of a change, as the system would call it. */
	static inline std::atomic<void (*)(void *)> notice{nullptr};
	static inline std::atomic<void *> notice_context{nullptr};

	void observe(void (*changed)(void *), void *context) noexcept override
	{
		notice_context = context;
		notice = changed;
	}

	/* Moves the thermal state and says so, from the calling thread. */
	static void change_to(int new_level)
	{
		level = new_level;
		if (void (*const changed)(void *) = notice.load())
			changed(notice_context.load());
	}

	HostThermalState state() noexcept override
	{
		char name[64]{};
		(void)pthread_getname_np(pthread_self(), name, sizeof(name));
		if (std::strncmp(name, "uml-", 4) == 0)
			++from_held_threads;
		++readings;
		HostThermalState result;
		result.level = static_cast<HostThermalLevel>(level.load());
		result.activeProcessors = static_cast<std::uint8_t>(processors.load());
		return result;
	}
};

/* A carrier as the kernel makes one: a registered thread that names itself. */
struct Carrier final {
	pthread_t thread{};
	unsigned cpu{};
	std::function<void()> body;
	std::atomic<bool> stop{false};
	/* Named through the loader's wrapper, as the kernel's carriers are, so
	 * that the activity record knows it; a carrier named directly reports
	 * nothing there and keeps the watch awake. */
	bool reports{};
	/* Not a carrier at all: this name. */
	const char *other_name{};
	/* The waits a periodic carrier has ended. */
	mutable std::atomic<std::size_t> waits{0};
};

void *carrier_main(void *argument)
{
	auto *carrier = static_cast<Carrier *>(argument);
	char name[32];
	std::snprintf(name, sizeof(name), "uml-vcpu-%u-carrier", carrier->cpu);
	using SetName = int (*)(const char *);
	if (carrier->reports) {
		const auto set_name = reinterpret_cast<SetName>(
			uml::runtime::kernel_wait_import("pthread_setname_np"));
		require(set_name != nullptr);
		(void)set_name(carrier->other_name != nullptr ? carrier->other_name : name);
	} else {
		(void)pthread_setname_np(carrier->other_name != nullptr ?
			carrier->other_name : name);
	}
	carrier->body();
	return nullptr;
}

void start(Carrier &carrier, unsigned cpu, std::function<void()> body,
	bool reports = false)
{
	carrier.cpu = cpu;
	carrier.body = std::move(body);
	carrier.reports = reports;
	require(uml::runtime::kernel_pthread_create(&carrier.thread, nullptr,
		carrier_main, &carrier) == 0);
}

/* A thread of the kernel's that is no carrier. */
void start_other(Carrier &thread, const char *name, std::function<void()> body)
{
	thread.other_name = name;
	start(thread, 0, std::move(body), true);
}

/* The idle wait of a vCPU, through the loader's wrapper: 20 ms at a time. */
void idle_until_stopped(const Carrier &carrier)
{
	using Pselect = int (*)(int, fd_set *, fd_set *, fd_set *, const timespec *,
		const sigset_t *);
	const auto wait = reinterpret_cast<Pselect>(
		uml::runtime::kernel_wait_import("_pselect$DARWIN_EXTSN"));
	require(wait != nullptr);
	while (!carrier.stop.load(std::memory_order_acquire)) {
		const timespec period{0, 20L * 1000L * 1000L};
		(void)wait(0, nullptr, nullptr, nullptr, &period, nullptr);
	}
}

/* A watch that sleeps wakes for a carrier that stays out of its idle wait, or
 * asleep past its time, for carrier_arm_ms, as a loaded host can make one.
 * The periodic carriers count each time they were held up for half of that,
 * so that what two of them add up to is counted too. */
constexpr std::uint64_t held_up_ns = uml::runtime::carrier_arm_ms * 1'000'000ULL / 2;
std::atomic<std::size_t> carriers_held_up{0};

/* One wait of `period_ms` of a periodic carrier. `woke_ns`: when its last one
 * ended, 0 before its first. */
template <class Wait>
void periodic_wait(const Carrier &carrier, long period_ms, std::uint64_t &woke_ns,
	Wait wait)
{
	const std::uint64_t entered_ns = uml::runtime::stall_clock_ns();
	if (woke_ns != 0 && entered_ns - woke_ns >= held_up_ns)
		carriers_held_up.fetch_add(1);
	wait();
	woke_ns = uml::runtime::stall_clock_ns();
	if (woke_ns - entered_ns >=
	    static_cast<std::uint64_t>(period_ms) * 1'000'000ULL + held_up_ns)
		carriers_held_up.fetch_add(1);
	carrier.waits.fetch_add(1);
}

/* The idle wait of a vCPU that wakes now and then: `period_ms` at a time. */
void blink_until_stopped(const Carrier &carrier, long period_ms)
{
	using Pselect = int (*)(int, fd_set *, fd_set *, fd_set *, const timespec *,
		const sigset_t *);
	const auto wait = reinterpret_cast<Pselect>(
		uml::runtime::kernel_wait_import("_pselect$DARWIN_EXTSN"));
	require(wait != nullptr);
	std::uint64_t woke_ns = 0;
	while (!carrier.stop.load(std::memory_order_acquire)) {
		const timespec period{period_ms / 1000, (period_ms % 1000) * 1000L * 1000L};
		periodic_wait(carrier, period_ms, woke_ns, [&] {
			(void)wait(0, nullptr, nullptr, nullptr, &period, nullptr);
		});
	}
}

/* An idle wait as the kernel makes it: a kevent() on the vCPU's own queue,
 * whose one-shot timer is in the change list and which has no timeout. With
 * `kernel_shape` false the timer is in microseconds, a shape no caller makes,
 * which the wrapper does not count as idle. */
void kevent_idle_until_stopped(const Carrier &carrier, long period_ms,
	bool kernel_shape)
{
	using Kevent = int (*)(int, const struct kevent *, int, struct kevent *, int,
		const timespec *);
	const auto wait = reinterpret_cast<Kevent>(
		uml::runtime::kernel_wait_import("kevent"));
	require(wait != nullptr);
	const int queue = kqueue();
	require(queue >= 0);
	std::uint64_t woke_ns = 0;
	while (!carrier.stop.load(std::memory_order_acquire)) {
		struct kevent timer;
		if (kernel_shape)
			EV_SET(&timer, 0, EVFILT_TIMER, EV_ADD | EV_ONESHOT,
				NOTE_NSECONDS | NOTE_CRITICAL, period_ms * 1'000'000, nullptr);
		else
			EV_SET(&timer, 0, EVFILT_TIMER, EV_ADD | EV_ONESHOT, NOTE_USECONDS,
				period_ms * 1000, nullptr);
		struct kevent result[2];
		periodic_wait(carrier, period_ms, woke_ns, [&] {
			(void)wait(queue, &timer, 1, result, 2, nullptr);
		});
	}
	close(queue);
}

/* An idle wait that ends when the descriptor is readable. */
void idle_until_readable(int descriptor)
{
	using Pselect = int (*)(int, fd_set *, fd_set *, fd_set *, const timespec *,
		const sigset_t *);
	const auto wait = reinterpret_cast<Pselect>(
		uml::runtime::kernel_wait_import("_pselect$DARWIN_EXTSN"));
	require(wait != nullptr);
	fd_set readable;
	FD_ZERO(&readable);
	FD_SET(descriptor, &readable);
	(void)wait(descriptor + 1, &readable, nullptr, nullptr, nullptr, nullptr);
}

/* One wait for a device service's answer, as long as the test says. */
void wait_for_a_device_service(int descriptor)
{
	using Poll = int (*)(pollfd *, nfds_t, int);
	const auto wait = reinterpret_cast<Poll>(
		uml::runtime::kernel_wait_import("poll"));
	require(wait != nullptr);
	pollfd entry{descriptor, POLLIN, 0};
	(void)wait(&entry, 1, 10'000);
}

std::string stall_slot(const std::string &path)
{
	std::ifstream file{path, std::ios::binary};
	const std::string content{std::istreambuf_iterator<char>{file},
		std::istreambuf_iterator<char>{}};
	require(content.size() >= session_memory_slot_bytes + session_stall_slot_bytes,
		"the record is shorter than its slots");
	return content.substr(session_memory_slot_bytes, session_stall_slot_bytes);
}

/* The events that name a vCPU. A host so loaded that the watch's own tick runs
 * 150 ms late records an event of the whole process as well, which names none
 * and says nothing of the carriers. */
std::size_t vcpu_events(const std::string &slot)
{
	std::size_t found = 0;
	std::size_t at = 0;
	while ((at = slot.find("\nstall ", at)) != std::string::npos) {
		++at;
		const std::size_t end = slot.find('\n', at);
		const std::string line = slot.substr(at, end - at);
		/* stall SEQ START DUR[+] CAUSES ... */
		std::size_t field = 0;
		std::size_t from = 0;
		for (; field < 4; ++field)
			from = line.find(' ', from) + 1;
		const std::string causes = line.substr(from, line.find(' ', from) - from);
		if (causes.find_first_not_of('.') != std::string::npos)
			++found;
	}
	return found;
}

/* The events whose watch lateness, the eighth field, is at least `late_ms`. */
std::size_t late_events(const std::string &slot, unsigned late_ms)
{
	std::size_t found = 0;
	std::size_t at = 0;
	while ((at = slot.find("\nstall ", at)) != std::string::npos) {
		++at;
		const std::size_t end = slot.find('\n', at);
		const std::string line = slot.substr(at, end - at);
		std::size_t from = 0;
		for (unsigned field = 0; field < 7; ++field)
			from = line.find(' ', from) + 1;
		if (std::strtoul(line.c_str() + from, nullptr, 10) >= late_ms)
			++found;
	}
	return found;
}

/* The first event line of the slot that names `cause` for vCPU `vcpu`, empty
 * for none. The line is "stall SEQ START DUR[+] CAUSES ...", and the causes
 * hold one letter per vCPU, a dot for one not stalled. */
std::string event_of_carrier(const std::string &slot, std::size_t vcpu, char cause)
{
	std::size_t at = 0;
	while ((at = slot.find("\nstall ", at)) != std::string::npos) {
		++at;
		const std::size_t end = slot.find('\n', at);
		const std::string line = slot.substr(at, end - at);
		std::size_t from = 0;
		for (unsigned field = 0; field < 4; ++field)
			from = line.find(' ', from) + 1;
		const std::string causes = line.substr(from, line.find(' ', from) - from);
		if (causes.size() > vcpu && causes[vcpu] == cause)
			return line;
	}
	return {};
}

/* The cores the process used in the seconds before the event of this line, in
 * hundredths (the field after the active core counts); -1 for no line. */
long cores_before_of(const std::string &line)
{
	std::size_t from = 0;
	for (unsigned field = 0; field < 11; ++field) {
		from = line.find(' ', from);
		if (from == std::string::npos)
			return -1;
		++from;
	}
	return std::strtol(line.c_str() + from, nullptr, 10);
}

/* The CPU the whole process has used, in nanoseconds. */
std::uint64_t process_cpu_ns()
{
	rusage usage{};
	require(getrusage(RUSAGE_SELF, &usage) == 0);
	return (static_cast<std::uint64_t>(usage.ru_utime.tv_sec) +
		static_cast<std::uint64_t>(usage.ru_stime.tv_sec)) * 1'000'000'000ULL +
		(static_cast<std::uint64_t>(usage.ru_utime.tv_usec) +
		 static_cast<std::uint64_t>(usage.ru_stime.tv_usec)) * 1000ULL;
}

/* The longest of the events that name a vCPU, in milliseconds. On a host
 * loaded enough to starve a busy thread for 100 ms the watch records that
 * truthfully; a sleep wrongly counted as starvation is seconds long. */
unsigned long longest_vcpu_event_ms(const std::string &slot)
{
	unsigned long longest = 0;
	std::size_t at = 0;
	while ((at = slot.find("\nstall ", at)) != std::string::npos) {
		++at;
		const std::size_t end = slot.find('\n', at);
		const std::string line = slot.substr(at, end - at);
		/* stall SEQ START DUR[+] CAUSES ... */
		std::size_t from = 0;
		for (unsigned field = 0; field < 3; ++field)
			from = line.find(' ', from) + 1;
		const unsigned long duration = std::strtoul(line.c_str() + from, nullptr, 10);
		from = line.find(' ', from) + 1;
		const std::string causes = line.substr(from, line.find(' ', from) - from);
		if (causes.find_first_not_of('.') != std::string::npos)
			longest = std::max(longest, duration);
	}
	return longest;
}

/* The count after `word` in the slot's header. */
unsigned long header_count(const std::string &slot, const std::string &word)
{
	const std::size_t at = slot.find(" " + word + " ");
	return at == std::string::npos ? 0 :
		std::strtoul(slot.c_str() + at + word.size() + 2, nullptr, 10);
}

/* A host made slow on purpose, which the tests that must not depend on the
 * host's speed run under as well: the test's own polling naps are longer by
 * `test_ms`, and the watch takes `watch_ms` longer after every look. */
struct Load final {
	static inline std::atomic<unsigned> test_ms{0};
	static inline std::atomic<unsigned> watch_ms{0};
};

void sleep_ms(unsigned milliseconds)
{
	nap(milliseconds * 1000U);
}

/* A nap between two polls, which the artificial load stretches. */
void poll_nap_ms(unsigned milliseconds)
{
	sleep_ms(milliseconds + Load::test_ms.load());
}

/* What the watch says of its looks: the hook of the watch's test variant
 * records, for each, when it began on the watch's own clock and the process's
 * CPU time as it ended. The tests read the watch's timeline from this and not
 * from their own clock, which a loaded host delays. Only the watch's thread
 * writes. */
struct LookRecord final {
	uml::runtime::testing::StallWatchLook look;
	std::uint64_t cpu_ns;
};

struct Looks final {
	static constexpr std::size_t capacity = 1U << 15;
	static inline LookRecord records[capacity];
	static inline std::atomic<std::size_t> count{0};

	static void record(const uml::runtime::testing::StallWatchLook &look, void *)
	{
		const std::size_t at = count.load(std::memory_order_relaxed);
		if (at < capacity) {
			records[at] = {look, process_cpu_ns()};
			count.store(at + 1, std::memory_order_release);
		}
		if (const unsigned delay = Load::watch_ms.load())
			sleep_ms(delay);
	}

	static void begin()
	{
		count.store(0, std::memory_order_release);
		uml::runtime::testing::set_stall_watch_look_hook(&record, nullptr);
	}

	static void end()
	{
		uml::runtime::testing::set_stall_watch_look_hook(nullptr, nullptr);
	}

	/* The looks made so far. */
	[[nodiscard]] static std::size_t made()
	{
		return count.load(std::memory_order_acquire);
	}
};

void a_stalled_carrier_is_recorded_and_idle_ones_are_not()
{
	const uml::testing::ScratchSubdirectory directory{"uml-stall-watch.XXXXXX"};
	const std::string path = (directory.path() / "session").string();
	uml::runtime::reset_session_record();
	require(uml::runtime::begin_session_record(path, {}), "begin the record");
	require(uml::runtime::session_record_open());

	int pipe_fds[2];
	require(pipe(pipe_fds) == 0);
	Carrier idle0;
	Carrier idle1;
	Carrier stalled;
	start(idle0, 0, [&] { idle_until_stopped(idle0); });
	start(idle1, 1, [&] { idle_until_stopped(idle1); });
	Thermal::level = 0;
	auto watch = uml::runtime::start_stall_watch(std::make_unique<Thermal>());
	require(watch != nullptr, "a watch without a record");

	/* Only idle carriers: no event, and the watch has seen them in the idle
	 * wait the loader's wrapper marks, which no load on the host changes. */
	sleep_ms(400);
	require(vcpu_events(stall_slot(path)) == 0, "idle carriers stalled:\n" + stall_slot(path));
	require(header_count(stall_slot(path), "idle") >= 1,
		"no carrier was seen in a marked idle wait:\n" + stall_slot(path));

	/* A carrier starts a wait that lasts, and the thermal state and the core
	 * count move. */
	start(stalled, 2, [&] {
		wait_for_a_device_service(pipe_fds[0]);
		idle_until_stopped(stalled);
	});
	sleep_ms(200);
	Thermal::level = 2;
	Thermal::processors = 4;
	sleep_ms(1000);
	const std::string during = stall_slot(path);
	require(vcpu_events(during) == 1, "one event is open:\n" + during);
	require(during.find("+ ..a ") != std::string::npos,
		"the third carrier is stalled on a device service's answer:\n" + during);
	require(during.find("\nthermal ") != std::string::npos &&
		during.find("\npower ") != std::string::npos, "transitions:\n" + during);
	/* What the watch observed is what the session record's checkpoint reads
	 * (platform/host_state_figures.hpp): the same observation, not a second
	 * one. */
	const auto published = uml::platform::publishedHostState();
	require(published && published->thermal.level == HostThermalLevel::serious &&
		published->thermal.activeProcessors == 4,
		"the watch's observation was not published");

	/* The service answers: the event closes. */
	require(write(pipe_fds[1], "x", 1) == 1);
	sleep_ms(500);
	const std::string after = stall_slot(path);
	require(vcpu_events(after) == 1 && after.find("+ ..a ") == std::string::npos &&
		after.find(" ..a ") != std::string::npos,
		"the event is closed:\n" + after);

	/* Ending the watch leaves a valid slot of exactly its size, and no state
	 * that is observed no more. */
	watch.reset();
	require(!uml::platform::publishedHostState(),
		"a host state was published after the watch ended");
	const std::string last = stall_slot(path);
	require(last.size() == session_stall_slot_bytes && last.back() == '\n');
	/* The thermal source was read, and never from a thread the fence holds. */
	require(Thermal::readings.load() > 0, "the thermal source was never read");
	require(Thermal::from_held_threads.load() == 0,
		"the thermal source was read from a thread of the process's own");
	/* The main queue was asked while the stall was open, and never from a
	 * thread the fence holds. */
	require(pings_from_other_threads.load() > 0,
		"the main queue was never asked during the stall");
	require(pings_from_held_threads.load() == 0,
		"the main queue was asked from a thread of the process's own");

	for (Carrier *carrier : {&idle0, &idle1, &stalled})
		carrier->stop.store(true, std::memory_order_release);
	for (Carrier *carrier : {&idle0, &idle1, &stalled})
		require(pthread_join(carrier->thread, nullptr) == 0);
	close(pipe_fds[0]);
	close(pipe_fds[1]);
	uml::runtime::reset_session_record();
}

/* `reports`: the carrier reports its idle waits, so the watch sleeps while the
 * fence holds it. */
void a_hold_of_the_threads_is_no_stall(bool reports)
{
	const uml::testing::ScratchSubdirectory directory{"uml-stall-fence.XXXXXX"};
	const std::string path = (directory.path() / "session").string();
	uml::runtime::reset_session_record();
	require(uml::runtime::begin_session_record(path, {}), "begin the record");

	Carrier idle0;
	start(idle0, 0, [&] { idle_until_stopped(idle0); }, reports);
	auto watch = uml::runtime::start_stall_watch(std::make_unique<Thermal>());
	require(watch != nullptr);
	sleep_ms(300);

	/* The fence holds every thread named uml-*, the watch's included, and the
	 * registered carrier; it wakes late. */
	uml::runtime::ThreadFence fence;
	require(fence.hold(2000), "the watch thread could not be held");
	sleep_ms(600);
	fence.release();
	sleep_ms(400);

	/* No event names a vCPU, and none is as late as the hold was; a loaded
	 * host may still make a short lateness of its own. */
	const std::string slot = stall_slot(path);
	require(vcpu_events(slot) == 0 && late_events(slot, 400) == 0,
		"a hold of the threads was recorded as a stall:\n" + slot);

	watch.reset();
	idle0.stop.store(true, std::memory_order_release);
	require(pthread_join(idle0.thread, nullptr) == 0);
	uml::runtime::reset_session_record();
}

/* ---- A watch that sleeps while every carrier is idle. ---- */

/* A session record in a scratch directory, and a thermal source at rest. */
struct Session final {
	explicit Session(const char *pattern)
		: directory{pattern}, path{(directory.path() / "session").string()}
	{
		uml::runtime::reset_session_record();
		require(uml::runtime::begin_session_record(path, {}), "begin the record");
		Thermal::level = 0;
		Thermal::processors = 6;
		Thermal::notice = nullptr;
		Looks::begin();
	}

	~Session()
	{
		Looks::end();
		uml::runtime::reset_session_record();
	}

	uml::testing::ScratchSubdirectory directory;
	std::string path;
};

/* The level the newest thermal transition of the slot went to, -1 for none. */
int newest_thermal_level(const std::string &slot)
{
	const std::size_t at = slot.rfind("\nthermal ");
	if (at == std::string::npos)
		return -1;
	const std::size_t end = slot.find('\n', at + 1);
	const std::string line = slot.substr(at + 1, end - at - 1);
	return std::atoi(line.c_str() + line.rfind(' ') + 1);
}

double milliseconds_since(std::chrono::steady_clock::time_point start)
{
	return std::chrono::duration<double, std::milli>(
		std::chrono::steady_clock::now() - start).count();
}

/* Moves the thermal state, as the system's notice does, which wakes a watch
 * that sleeps to record it, and returns how many looks at the carriers the
 * slot says the watch has made: the carriers' idle and unmarked waits it has
 * counted, one for each carrier at each look. The watch makes none while it
 * sleeps, so the count does not move between two calls then. */
unsigned long looks_after(const std::string &path, int thermal_level)
{
	Thermal::change_to(thermal_level);
	const auto began = std::chrono::steady_clock::now();
	for (;;) {
		const std::string slot = stall_slot(path);
		if (newest_thermal_level(slot) == thermal_level)
			return header_count(slot, "idle") + header_count(slot, "unmarked");
		require(milliseconds_since(began) < 5000,
			"a change of the thermal state was not recorded:\n" + slot);
		poll_nap_ms(5);
	}
}

/* Whether the watch's thread has named itself asleep: it has made its last
 * look and makes no more until a timer of the carriers wakes it. */
bool the_watch_is_asleep()
{
	thread_act_array_t threads;
	mach_msg_type_number_t count = 0;
	if (task_threads(mach_task_self(), &threads, &count) != KERN_SUCCESS)
		return false;
	bool asleep = false;
	for (mach_msg_type_number_t index = 0; index < count; ++index) {
		char name[64]{};
		const pthread_t thread = pthread_from_mach_thread_np(threads[index]);
		if (thread != nullptr)
			(void)pthread_getname_np(thread, name, sizeof(name));
		asleep = asleep ||
			std::strcmp(name, uml::runtime::stall_watch_asleep_name) == 0;
		(void)mach_port_deallocate(mach_task_self(), threads[index]);
	}
	(void)vm_deallocate(mach_task_self(),
		reinterpret_cast<vm_address_t>(threads),
		count * sizeof(thread_act_t));
	return asleep;
}

/* Returns once the watch has gone to sleep, however long a loaded host takes
 * to give it the two quiet looks it needs; the bound only ends a watch that
 * never sleeps. */
void wait_until_the_watch_sleeps()
{
	const auto began = std::chrono::steady_clock::now();
	while (!the_watch_is_asleep()) {
		require(milliseconds_since(began) < 60000, "the watch did not go to sleep");
		poll_nap_ms(5);
	}
}

/* Returns once the watch has made `count` looks, however long a loaded host
 * takes; a watch that went to sleep short of them never will, and fails the
 * test at once. */
void wait_for_looks(std::size_t count, const char *what)
{
	const auto began = std::chrono::steady_clock::now();
	while (Looks::made() < count) {
		require(!the_watch_is_asleep(), std::string{what} + ": the watch went to sleep after " +
			std::to_string(Looks::made()) + " looks");
		require(milliseconds_since(began) < 60000, std::string{what} +
			": the watch made " + std::to_string(Looks::made()) + " looks");
		poll_nap_ms(5);
	}
}

/* A watch asleep: where its looks and the carriers' hold-ups stood then. */
struct Asleep final {
	std::size_t looks;
	std::size_t held_up;
};

Asleep wait_for_a_sleeping_watch()
{
	const auto began = std::chrono::steady_clock::now();
	for (;;) {
		wait_until_the_watch_sleeps();
		const Asleep asleep{Looks::made(), carriers_held_up.load()};
		/* A wake that was due for a hold-up counted by now shows in this
		 * time, and the reading is made again. */
		sleep_ms(2 * uml::runtime::carrier_arm_ms);
		if (the_watch_is_asleep() && Looks::made() == asleep.looks)
			return asleep;
		require(milliseconds_since(began) < 60000, "the watch did not stay asleep");
	}
}

/* Since `asleep` the watch has looked only if a periodic carrier was held up,
 * and has woken no more often than one was: a look although each came back in
 * time is the watch's fault, one for a late carrier is its work. Each carrier
 * ends one more wait first, so that one held up just now has counted it. */
void require_no_look_without_cause(const Asleep &asleep,
	std::initializer_list<const Carrier *> carriers, const char *what)
{
	const std::size_t made = Looks::made();
	for (const Carrier *carrier : carriers) {
		const std::size_t waits = carrier->waits.load();
		const auto began = std::chrono::steady_clock::now();
		while (carrier->waits.load() == waits) {
			require(milliseconds_since(began) < 60000, "a carrier stopped waking");
			poll_nap_ms(5);
		}
	}
	std::size_t wakes = 0;
	for (std::size_t index = asleep.looks; index < made; ++index)
		wakes += Looks::records[index].look.after_sleep ? 1 : 0;
	const std::size_t held_up = carriers_held_up.load() - asleep.held_up;
	require(made == asleep.looks || (wakes != 0 && wakes <= held_up),
		std::string{what} + ": " + std::to_string(made - asleep.looks) +
		" looks after " + std::to_string(wakes) + " wakes, the carriers held up " +
		std::to_string(held_up) + " times");
}

void the_watch_sleeps_while_every_carrier_is_idle()
{
	Session session{"uml-stall-sleep.XXXXXX"};
	int quiet[2];
	require(pipe(quiet) == 0);
	Carrier idle0;
	Carrier idle1;
	Carrier notifier;
	/* Two carriers that wake now and then, as a guest's timers wake them for
	 * a moment, and the kernel's notification thread: it has a wait cell
	 * like every thread the kernel starts, waits in a call that is not marked,
	 * and is no carrier. */
	start(idle0, 0, [&] { blink_until_stopped(idle0, 30); }, true);
	start(idle1, 1, [&] { blink_until_stopped(idle1, 45); }, true);
	start_other(notifier, "uml-irq-notify", [&] {
		char byte;
		(void)!read(quiet[0], &byte, 1);
	});
	auto watch = uml::runtime::start_stall_watch(std::make_unique<Thermal>());
	require(watch != nullptr, "a watch without a record");
	/* Two quiet looks, and it sleeps. */
	const Asleep asleep = wait_for_a_sleeping_watch();
	require(asleep.looks >= 2, "the watch made no look at the idle carriers");
	(void)looks_after(session.path, 1);
	/* A second of carriers waking every 30 and 45 ms: no look at all, unless
	 * the host holds one of them up. */
	sleep_ms(1000);
	Thermal::processors = 4;
	(void)looks_after(session.path, 2);
	require_no_look_without_cause(asleep, {&idle0, &idle1},
		"the watch looked at carriers that were idle");
	const std::string slot = stall_slot(session.path);
	require(slot.find("\npower ") != std::string::npos,
		"a change that woke the watch was not recorded:\n" + slot);
	require(vcpu_events(slot) == 0, "idle carriers stalled:\n" + slot);

	const auto stopping = std::chrono::steady_clock::now();
	watch.reset();
	require(milliseconds_since(stopping) < 2000, "a sleeping watch did not stop");
	require(Thermal::from_held_threads.load() == 0,
		"the thermal source was read from a thread of the process's own");
	require(pings_from_held_threads.load() == 0);

	for (Carrier *carrier : {&idle0, &idle1})
		carrier->stop.store(true, std::memory_order_release);
	(void)!write(quiet[1], "x", 1);
	for (Carrier *carrier : {&idle0, &idle1, &notifier})
		require(pthread_join(carrier->thread, nullptr) == 0);
	close(quiet[0]);
	close(quiet[1]);
}

/* The kernel's own idle wait, a kevent whose deadline is in its change list,
 * is an idle wait to the watch as pselect is: it sleeps through carriers
 * that wake now and then. */

void the_watch_sleeps_while_carriers_wait_in_the_kernels_kevent()
{
	Session session{"uml-stall-kevent.XXXXXX"};
	Carrier idle0;
	Carrier idle1;
	start(idle0, 0, [&] { kevent_idle_until_stopped(idle0, 30, true); }, true);
	start(idle1, 1, [&] { kevent_idle_until_stopped(idle1, 45, true); }, true);
	auto watch = uml::runtime::start_stall_watch(std::make_unique<Thermal>());
	require(watch != nullptr, "a watch without a record");
	/* However long a loaded host takes to give it its two quiet looks. */
	const Asleep asleep = wait_for_a_sleeping_watch();
	require(asleep.looks >= 2, "the watch made no look at the idle carriers");
	/* A notice of the host is recorded by a watch that sleeps, with no look. */
	(void)looks_after(session.path, 1);
	sleep_ms(1000);
	(void)looks_after(session.path, 2);
	require_no_look_without_cause(asleep, {&idle0, &idle1},
		"the watch looked at carriers in the kernel's kevent wait");
	require(vcpu_events(stall_slot(session.path)) == 0, "idle carriers stalled");
	watch.reset();
	for (Carrier *carrier : {&idle0, &idle1})
		carrier->stop.store(true, std::memory_order_release);
	for (Carrier *carrier : {&idle0, &idle1})
		require(pthread_join(carrier->thread, nullptr) == 0);
}

/* A timer of any other shape is not read: the carrier stays counted outside
 * its wait and the watch keeps sampling it. */

void a_timer_of_another_shape_keeps_the_watch_looking()
{
	Session session{"uml-stall-shape.XXXXXX"};
	Carrier idle0;
	start(idle0, 0, [&] { kevent_idle_until_stopped(idle0, 30, false); }, true);
	auto watch = uml::runtime::start_stall_watch(std::make_unique<Thermal>());
	require(watch != nullptr);
	/* The watch sleeps after two quiet looks; one that keeps looking makes
	 * many more, however long a loaded host takes. */
	wait_for_looks(14, "the watch slept for a timer it cannot read");
	watch.reset();
	idle0.stop.store(true, std::memory_order_release);
	require(pthread_join(idle0.thread, nullptr) == 0);
}

void a_carrier_that_reports_nothing_keeps_the_watch_looking()
{
	Session session{"uml-stall-awake.XXXXXX"};
	Carrier idle0;
	start(idle0, 0, [&] { blink_until_stopped(idle0, 30); }, false);
	auto watch = uml::runtime::start_stall_watch(std::make_unique<Thermal>());
	require(watch != nullptr);
	wait_for_looks(14, "the watch slept for a carrier it cannot hear");
	watch.reset();
	idle0.stop.store(true, std::memory_order_release);
	require(pthread_join(idle0.thread, nullptr) == 0);
}


/* One go at the scenario: false when the host let the spinner have too little
 * of a core for the figure to tell the span since the wake from the sleep
 * before it. */
bool a_wedge_after_a_wake_in_one_attempt()
{
	Session session{"uml-stall-wedge.XXXXXX"};
	int wake[2];
	int answer[2];
	require(pipe(wake) == 0 && pipe(answer) == 0);
	Carrier idle0;
	Carrier wedger;
	Carrier spinner;
	start(idle0, 0, [&] { blink_until_stopped(idle0, 40); }, true);
	/* A thread of the process's that is no carrier. It naps while the watch
	 * sleeps and keeps a core busy from the host's wake to the event: the
	 * event looks back over the time since the wake, in which the spinner
	 * used a core, and not over the sleep, in which it used none. */
	std::atomic<bool> spinning{false};
	start_other(spinner, "uml-test-spinner", [&] {
		while (!spinner.stop.load(std::memory_order_acquire)) {
			if (!spinning.load(std::memory_order_acquire))
				sleep_ms(1);
		}
	});
	/* Idle until the host wakes it, then waits on a device service that does not
	 * answer, and says when it began to, by the watch's clock. */
	std::atomic<std::uint64_t> wedged_ns{0};
	start(wedger, 2, [&] {
		while (!wedger.stop.load(std::memory_order_acquire)) {
			idle_until_readable(wake[0]);
			char byte;
			(void)!read(wake[0], &byte, 1);
			if (wedger.stop.load(std::memory_order_acquire))
				break;
			wedged_ns.store(uml::runtime::stall_clock_ns(), std::memory_order_release);
			wait_for_a_device_service(answer[0]);
			(void)!read(answer[0], &byte, 1);
		}
	}, true);
	auto watch = uml::runtime::start_stall_watch(std::make_unique<Thermal>());
	require(watch != nullptr);
	/* The watch sleeps for longer than the five seconds an event looks back
	 * over, by its own clock. */
	wait_until_the_watch_sleeps();
	for (;;) {
		const std::uint64_t last_look = Looks::records[Looks::made() - 1].look.at_ns;
		if (uml::runtime::stall_clock_ns() - last_look >= 5'500'000'000ULL)
			break;
		poll_nap_ms(20);
	}
	const std::size_t looks_before = Looks::made();
	const std::uint64_t woke_ns = uml::runtime::stall_clock_ns();
	spinning.store(true, std::memory_order_release);
	require(write(wake[1], "w", 1) == 1);
	/* The bound only ends a watch that never finds it. */
	std::string slot;
	std::string line;
	const auto began = std::chrono::steady_clock::now();
	for (;;) {
		slot = stall_slot(session.path);
		line = event_of_carrier(slot, 2, 'a');
		if (!line.empty())
			break;
		require(milliseconds_since(began) < 60000,
			"a wedge after a wake was never found:\n" + slot);
		poll_nap_ms(5);
	}
	spinning.store(false, std::memory_order_release);
	/* What the watch did, on its own clock: the look that began after the
	 * sleep, and the look that opened this event ("stall SEQ ..."). */
	const std::size_t total = Looks::made();
	std::size_t woken = total;
	for (std::size_t index = looks_before; index < total && woken == total; ++index)
		if (Looks::records[index].look.after_sleep)
			woken = index;
	require(woken < total, "the watch made no look after its sleep");
	const unsigned long sequence = std::strtoul(line.c_str() + line.find(' ') + 1, nullptr, 10);
	std::size_t opened = total;
	for (std::size_t index = woken; index < total && opened == total; ++index)
		if (Looks::records[index].look.events >= sequence)
			opened = index;
	require(opened < total, "no look of the watch opened the wedger's event:\n" + line);
	const LookRecord &first = Looks::records[woken];
	const LookRecord &found = Looks::records[opened];
	const std::int64_t wedged = static_cast<std::int64_t>(wedged_ns.load(std::memory_order_acquire));
	require(wedged >= static_cast<std::int64_t>(woke_ns), "the wedger waited before it was woken");
	const double found_ms = static_cast<double>(found.look.at_ns - woke_ns) / 1e6;
	const double lasted_ms = static_cast<double>(static_cast<std::int64_t>(found.look.at_ns) - wedged) / 1e6;
	std::printf("a wedge after a wake was recorded %.0f ms after the wake, %.0f ms after "
		"it began\n", found_ms, lasted_ms);
	/* A stall must last 100 ms, by the watch's looks. */
	require(lasted_ms >= 100, "a wedge was recorded before it had lasted 100 ms: " +
		std::to_string(lasted_ms) + " ms");
	/* The timer 50 ms after the wake, then the 100 ms a stall must last, and
	 * the looks that see them every 50 ms: the bound grows with the gaps the
	 * watch itself made between its looks, which a loaded host stretches. */
	double longest_gap_ms = 50;
	for (std::size_t index = woken + 1; index <= opened; ++index)
		longest_gap_ms = std::max(longest_gap_ms,
			static_cast<double>(Looks::records[index].look.at_ns -
				Looks::records[index - 1].look.at_ns) / 1e6);
	const double bound_ms = 250 + 3 * std::max(0.0, longest_gap_ms - 55);
	require(lasted_ms <= bound_ms, "a wedge after a wake was found late: " +
		std::to_string(lasted_ms) + " ms after it began, not within " +
		std::to_string(bound_ms) + " (the watch's longest gap between looks was " +
		std::to_string(longest_gap_ms) + " ms)");
	require(first.look.sampled, "the watch did not sample the process at its first look after the sleep");
	require(line.find("+ ") != std::string::npos,
		"the wedger's event has ended:\n" + line);
	/* The watch slept, yet the event says what the process was doing in the
	 * seconds before it: since the wake, when the watch first looked, and not
	 * over the sleep. The spinner used a core from the wake and none during
	 * the sleep, so the figure is the process's use over the span from the
	 * look after the sleep to the look that opened the event, which the hook
	 * read at the watch's own looks, within a factor of two (and a couple of
	 * hundredths of a core for the rounding of two small figures). A figure
	 * of nothing, and the sleep's average, which is the spinner's use over
	 * five seconds of a nap, both fail it. */
	const long before = cores_before_of(line);
	const double span_ms = static_cast<double>(found.look.at_ns - first.look.at_ns) / 1e6;
	const double measured = static_cast<double>(found.cpu_ns - first.cpu_ns) / 1e6 / span_ms * 100.0;
	const std::string figures = "the process's use before the event is " +
		std::to_string(before) + " hundredths of a core; measured from the look after the "
		"sleep to the look that opened it: " + std::to_string(measured) + "\n" + line;
	std::printf("the process's use before that event: %ld hundredths of a "
		"core, measured from the first look after the wake: %.0f\n", before, measured);
	/* A host too loaded to let the spinner run says nothing: the caller runs
	 * the scenario again. */
	const bool conclusive = measured >= 20;
	if (conclusive)
		require(before >= 0 && before * 2.0 + 2.0 >= measured &&
			before <= measured * 2.0 + 2.0, figures);

	spinner.stop.store(true, std::memory_order_release);
	wedger.stop.store(true, std::memory_order_release);
	idle0.stop.store(true, std::memory_order_release);
	require(write(answer[1], "a", 1) == 1);
	require(write(wake[1], "w", 1) == 1);
	watch.reset();
	for (Carrier *carrier : {&idle0, &wedger, &spinner})
		require(pthread_join(carrier->thread, nullptr) == 0);
	for (const int descriptor : {wake[0], wake[1], answer[0], answer[1]})
		close(descriptor);
	return conclusive;
}

void a_wedge_after_a_wake_is_found_within_a_quarter_of_a_second()
{
	for (unsigned attempt = 0; attempt < 4; ++attempt)
		if (a_wedge_after_a_wake_in_one_attempt())
			return;
	require(false, "the host gave the spinner less than a fifth of a core in four attempts");
}

/* A carrier that wakes after a sleep of seconds has used a sliver of them,
 * and the watch must not take that for starvation. */
void a_two_second_idle_is_no_starvation()
{
	Session session{"uml-stall-nap.XXXXXX"};
	Carrier sleeper;
	Carrier other;
	start(other, 1, [&] { blink_until_stopped(other, 40); }, true);
	start(sleeper, 0, [&] {
		using Pselect = int (*)(int, fd_set *, fd_set *, fd_set *, const timespec *,
			const sigset_t *);
		const auto wait = reinterpret_cast<Pselect>(
			uml::runtime::kernel_wait_import("_pselect$DARWIN_EXTSN"));
		const timespec long_idle{2, 200L * 1000L * 1000L};
		(void)wait(0, nullptr, nullptr, nullptr, &long_idle, nullptr);
		/* Awake and busy for a moment, as the guest is when it wakes. */
		const auto busy_until = std::chrono::steady_clock::now() +
			std::chrono::milliseconds{120};
		while (std::chrono::steady_clock::now() < busy_until) {
		}
		blink_until_stopped(sleeper, 40);
	}, true);
	auto watch = uml::runtime::start_stall_watch(std::make_unique<Thermal>());
	require(watch != nullptr);
	sleep_ms(3500);
	watch.reset();
	const std::string slot = stall_slot(session.path);
	require(longest_vcpu_event_ms(slot) < 1500,
		"a sleep was counted as starvation:\n" + slot);
	for (Carrier *carrier : {&sleeper, &other})
		carrier->stop.store(true, std::memory_order_release);
	for (Carrier *carrier : {&sleeper, &other})
		require(pthread_join(carrier->thread, nullptr) == 0);
}

/* A carrier is due to wake, and the system does not run it: it never clears
 * its idle mark, and the watch hears of it 50 ms after its deadline. */

void a_carrier_that_is_due_and_does_not_run_wakes_the_watch()
{
	Session session{"uml-stall-due.XXXXXX"};
	constexpr std::uint64_t limit_ns = 3'000'000'000ULL;
	constexpr std::uint64_t timer_ns = 50'000'000ULL;
	Carrier due;
	int release[2];
	require(pipe(release) == 0);
	std::atomic<bool> waiting{false};
	std::atomic<std::uint64_t> entered_ns{0};
	start(due, 0, [&] {
		const uml::platform::ScopedHostWait mark{uml::platform::HostWait::idle};
		const timespec limit{3, 0};
		const uml::runtime::CarrierIdle idle{&limit,
			uml::runtime::CarrierIdle::Limit::relative};
		entered_ns.store(uml::runtime::stall_clock_ns(), std::memory_order_release);
		waiting = true;
		/* Held until the test lets it go, well past the deadline: the carrier
		 * is blocked, not due and running. */
		pollfd entry{release[0], POLLIN, 0};
		(void)poll(&entry, 1, -1);
	}, true);
	/* The carrier is in its wait before the watch exists: the watch sets the
	 * timer for it as it goes to sleep. */
	while (!waiting.load())
		sleep_ms(1);
	const std::uint64_t deadline_ns = entered_ns.load(std::memory_order_acquire) + limit_ns;
	auto watch = uml::runtime::start_stall_watch(std::make_unique<Thermal>());
	require(watch != nullptr);
	/* However long a loaded host takes to give the watch its two quiet looks,
	 * short of the carrier's deadline. */
	wait_until_the_watch_sleeps();
	require(uml::runtime::stall_clock_ns() + 100'000'000ULL < deadline_ns,
		"the watch went to sleep too late for the carrier's deadline");
	(void)looks_after(session.path, 1);
	const std::size_t before = Looks::made();
	sleep_ms(400);
	(void)looks_after(session.path, 2);
	const std::size_t still = Looks::made();
	require(uml::runtime::stall_clock_ns() < deadline_ns,
		"the test was held past the carrier's deadline");
	require(still == before, "the watch looked before the carrier was due");

	/* How late the host wakes a sleeper at the time the watch's timer is due:
	 * a thread that sleeps to the timer's time and says when it woke. */
	std::atomic<std::uint64_t> reference_ns{0};
	std::thread reference{[&] {
		const std::uint64_t target = deadline_ns + timer_ns;
		const std::uint64_t now = uml::runtime::stall_clock_ns();
		if (target > now)
			nap(static_cast<unsigned>((target - now) / 1000U));
		reference_ns.store(uml::runtime::stall_clock_ns(), std::memory_order_release);
	}};
	/* The first look past the deadline comes with the timer, 50 ms on. */
	const auto began = std::chrono::steady_clock::now();
	while (Looks::made() <= still) {
		require(milliseconds_since(began) < 60000,
			"the watch did not look for a carrier past its deadline");
		poll_nap_ms(2);
	}
	reference.join();
	const LookRecord &first = Looks::records[still];
	const double first_look_ms = static_cast<double>(
		static_cast<std::int64_t>(first.look.at_ns) -
		static_cast<std::int64_t>(deadline_ns)) / 1e6;
	const double host_late_ms = static_cast<double>(
		static_cast<std::int64_t>(reference_ns.load(std::memory_order_acquire)) -
		static_cast<std::int64_t>(deadline_ns + timer_ns)) / 1e6;
	std::printf("the first look past the deadline was %.0f ms after it, a sleeper woke "
		"%.0f ms late\n", first_look_ms, host_late_ms);
	require(first.look.after_sleep, "the first look past the deadline is not the first "
		"after the sleep");
	/* The watch's own clock, and the lateness of the host's timers at the time. */
	require(first_look_ms >= 40 && first_look_ms <= 300 + std::max(0.0, host_late_ms),
		"the first look past the deadline came " + std::to_string(first_look_ms) +
		" ms after it, not within 40 to " + std::to_string(300 + std::max(0.0, host_late_ms)) +
		" ms (a sleeper woke " + std::to_string(host_late_ms) + " ms late)");

	/* And then it sleeps again after two looks, the first of which measures
	 * nothing, counted afresh and not carried over from before the sleep: the
	 * carrier is still blocked in its wait, and a deadline the watch has looked
	 * past must not wake it again. */
	wait_until_the_watch_sleeps();
	const std::size_t counted = Looks::made();
	require(counted - still == 2, "the watch made " + std::to_string(counted - still) +
		" looks after its wake, not two");
	sleep_ms(400);
	require(Looks::made() == counted, "the watch looked " +
		std::to_string(Looks::made() - counted) + " more times in 400 ms while the carrier "
		"stayed blocked");
	require(write(release[1], "r", 1) == 1);
	watch.reset();
	require(pthread_join(due.thread, nullptr) == 0);
	close(release[0]);
	close(release[1]);
}

/* A change of the host's state that no notice announced (the process was
 * suspended when it happened) is recorded when the host asks for a reading. */
void a_requested_reading_records_a_change_no_notice_announced()
{
	Session session{"uml-stall-reading.XXXXXX"};
	Carrier idle0;
	start(idle0, 0, [&] { blink_until_stopped(idle0, 40); }, true);
	auto watch = uml::runtime::start_stall_watch(std::make_unique<Thermal>());
	require(watch != nullptr);
	/* The watch sleeps, and the state moves with no notice. */
	sleep_ms(600);
	Thermal::level = 2;
	sleep_ms(400);
	require(newest_thermal_level(stall_slot(session.path)) == -1,
		"a change nobody announced was recorded by itself");
	uml::runtime::request_host_state_reading();
	const auto asked = std::chrono::steady_clock::now();
	std::string slot;
	while (milliseconds_since(asked) < 5000) {
		slot = stall_slot(session.path);
		if (newest_thermal_level(slot) == 2)
			break;
		sleep_ms(5);
	}
	require(newest_thermal_level(slot) == 2,
		"a requested reading did not record the change:\n" + slot);
	idle0.stop.store(true, std::memory_order_release);
	watch.reset();
	require(pthread_join(idle0.thread, nullptr) == 0);
	/* With no watch the request does nothing. */
	uml::runtime::request_host_state_reading();
}

/* Wedges found among carriers that come and go. */
void every_wedge_among_waking_carriers_is_found()
{
	Session session{"uml-stall-race.XXXXXX"};
	int wake[2];
	int answer[2];
	require(pipe(wake) == 0 && pipe(answer) == 0);
	Carrier churn1;
	Carrier churn2;
	Carrier wedger;
	const auto churn = [](Carrier &carrier, unsigned seed) {
		using Pselect = int (*)(int, fd_set *, fd_set *, fd_set *, const timespec *,
			const sigset_t *);
		const auto wait = reinterpret_cast<Pselect>(
			uml::runtime::kernel_wait_import("_pselect$DARWIN_EXTSN"));
		std::mt19937 random{seed};
		while (!carrier.stop.load(std::memory_order_acquire)) {
			const timespec period{0, (1L + random() % 30) * 1000L * 1000L};
			(void)wait(0, nullptr, nullptr, nullptr, &period, nullptr);
			nap(random() % 200);
		}
	};
	start(churn1, 0, [&] { churn(churn1, 1); }, true);
	start(churn2, 1, [&] { churn(churn2, 2); }, true);
	start(wedger, 2, [&] {
		while (!wedger.stop.load(std::memory_order_acquire)) {
			idle_until_readable(wake[0]);
			char byte;
			(void)!read(wake[0], &byte, 1);
			if (wedger.stop.load(std::memory_order_acquire))
				break;
			wait_for_a_device_service(answer[0]);
			(void)!read(answer[0], &byte, 1);
		}
	}, true);
	auto watch = uml::runtime::start_stall_watch(std::make_unique<Thermal>());
	require(watch != nullptr);
	std::mt19937 random{0xd0ce};
	for (std::size_t wedge = 1; wedge <= 8; ++wedge) {
		sleep_ms(400 + random() % 500);
		const auto woken = std::chrono::steady_clock::now();
		require(write(wake[1], "w", 1) == 1);
		while (vcpu_events(stall_slot(session.path)) < wedge) {
			require(milliseconds_since(woken) < 3000,
				"wedge " + std::to_string(wedge) + " was not found:\n" +
				stall_slot(session.path));
			sleep_ms(5);
		}
		/* Past the 100 ms a wedge must last, then let it go. */
		sleep_ms(50);
		require(write(answer[1], "a", 1) == 1);
	}
	for (Carrier *carrier : {&churn1, &churn2, &wedger})
		carrier->stop.store(true, std::memory_order_release);
	require(write(answer[1], "a", 1) == 1);
	require(write(wake[1], "w", 1) == 1);
	watch.reset();
	for (Carrier *carrier : {&churn1, &churn2, &wedger})
		require(pthread_join(carrier->thread, nullptr) == 0);
	for (const int descriptor : {wake[0], wake[1], answer[0], answer[1]})
		close(descriptor);
}

/* The record's times are on the clock that counts the system's sleep. */
void the_record_is_on_the_continuous_clock()
{
	const auto continuous = static_cast<long long>(
		clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW));
	const auto ours = static_cast<long long>(uml::runtime::stall_clock_ns());
	const auto uptime = static_cast<long long>(
		clock_gettime_nsec_np(CLOCK_UPTIME_RAW));
	require(ours - continuous < 50'000'000 && continuous - ours < 50'000'000,
		"the record's clock is not the continuous one");
	/* The continuous clock is the uptime and the time spent asleep. */
	require(ours + 50'000'000 >= uptime);
}

void no_session_means_no_watch()
{
	uml::runtime::reset_session_record();
	require(uml::runtime::start_stall_watch() == nullptr);
}

} // namespace

/* A test again on a host made slow on purpose: the test's own polling naps
 * longer by `test_ms` and the watch by `watch_ms` after every look. A test that
 * reads the watch's own timeline passes as it did; one that reads its own clock
 * for what the watch did fails. */
void under_load(void (*test)(), unsigned test_ms, unsigned watch_ms)
{
	Load::test_ms = test_ms;
	Load::watch_ms = watch_ms;
	test();
	Load::test_ms = 0;
	Load::watch_ms = 0;
}

int main()
{
	no_session_means_no_watch();
	the_record_is_on_the_continuous_clock();
	a_stalled_carrier_is_recorded_and_idle_ones_are_not();
	a_hold_of_the_threads_is_no_stall(false);
	a_hold_of_the_threads_is_no_stall(true);
	the_watch_sleeps_while_every_carrier_is_idle();
	the_watch_sleeps_while_carriers_wait_in_the_kernels_kevent();
	under_load(the_watch_sleeps_while_carriers_wait_in_the_kernels_kevent, 400, 1500);
	a_timer_of_another_shape_keeps_the_watch_looking();
	a_carrier_that_reports_nothing_keeps_the_watch_looking();
	a_wedge_after_a_wake_is_found_within_a_quarter_of_a_second();
	under_load(a_wedge_after_a_wake_is_found_within_a_quarter_of_a_second, 400, 100);
	a_two_second_idle_is_no_starvation();
	a_carrier_that_is_due_and_does_not_run_wakes_the_watch();
	under_load(a_carrier_that_is_due_and_does_not_run_wakes_the_watch, 400, 0);
	a_requested_reading_records_a_change_no_notice_announced();
	every_wedge_among_waking_carriers_is_found();
	std::puts("stall watch tests passed");
	return 0;
}
