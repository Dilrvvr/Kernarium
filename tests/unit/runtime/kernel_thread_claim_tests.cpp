// SPDX-License-Identifier: GPL-2.0-or-later
#include "kernel_threads.hpp"
#include "require.hpp"
#include "thread_fence.hpp"
#include "wait_until.hpp"

#include <atomic>
#include <chrono>
#include <dlfcn.h>
#include <mach/mach_time.h>
#include <string_view>
#include <thread>
#include <vector>

/*
 * A creator that finds the registry full waits while a fence inhibits
 * reclaim, so the fence can hold it, and tries again when other creators or
 * scans took or hold the slots it found. It gives up only when a second scan
 * finds the table unchanged and full. Each window lies inside
 * kernel_pthread_create, so the binary stops the creator or the scan at the
 * system call that opens it: it defines that call for itself alone and
 * forwards to the system's. A row leaves ended threads in the registry, so
 * each runs in its own process.
 */
namespace {

using namespace std::chrono_literals;
using uml::runtime::kernel_pthread_create;
using uml::runtime::kernel_thread_capacity;
using uml::runtime::KernelThreadSnapshot;
using uml::testing::require;
using uml::testing::waitUntil;

struct ParkedWait {
	semaphore_t resume;
	std::atomic<bool> entered{false};
};

struct CountedWaits {
	std::atomic<unsigned> polls{0};
};

/* A marked scan stops at one point until the test lets it go. */
struct PausedScan {
	mach_port_t port;
	std::atomic<bool> entered{false};
	std::atomic<bool> resume{false};
};

/* The system's calls this binary defines for itself, looked up before any
 * thread starts: a lookup takes the loader's locks, which a thread that a
 * fence has stopped could hold. */
const auto real_mach_wait_until = reinterpret_cast<decltype(&mach_wait_until)>(
	dlsym(RTLD_NEXT, "mach_wait_until"));
const auto real_thread_info = reinterpret_cast<decltype(&thread_info)>(
	dlsym(RTLD_NEXT, "thread_info"));
const auto real_mach_port_deallocate =
	reinterpret_cast<decltype(&mach_port_deallocate)>(
		dlsym(RTLD_NEXT, "mach_port_deallocate"));

thread_local ParkedWait *parked_wait = nullptr;
thread_local CountedWaits *counted_waits = nullptr;
thread_local PausedScan *paused_scan = nullptr;
thread_local PausedScan *paused_free = nullptr;

void pause_here(PausedScan &probe)
{
	probe.entered.store(true);
	require(waitUntil([&] { return probe.resume.load(); }, 3s),
		"the paused scan was not let go");
}

} // namespace

/* Only the marked creators use the semaphore. Their first claim poll stays
 * in libsystem_kernel until the test has tried to hold and release them. */
extern "C" kern_return_t mach_wait_until(std::uint64_t deadline)
{
	if (ParkedWait *const probe = parked_wait) {
		parked_wait = nullptr;
		probe->entered.store(true);
		return semaphore_timedwait(probe->resume, mach_timespec_t{5, 0});
	}
	if (CountedWaits *const counter = counted_waits)
		counter->polls.fetch_add(1);
	return real_mach_wait_until(deadline);
}

/* Pause the marked scan at the one live port it is asked about. The slot of
 * a departed thread in front of it has already been reclaimed. */
extern "C" kern_return_t thread_info(thread_act_t thread,
	thread_flavor_t flavor, thread_info_t info, mach_msg_type_number_t *count)
{
	if (PausedScan *const probe = paused_scan;
	    probe != nullptr && thread == probe->port &&
	    flavor == THREAD_BASIC_INFO) {
		paused_scan = nullptr;
		pause_here(*probe);
	}
	return real_thread_info(thread, flavor, info, count);
}

/* Pause the marked scan after it has claimed the slot of a departed thread
 * for reclaiming and before it marks the slot free. */
extern "C" kern_return_t mach_port_deallocate(ipc_space_t task,
	mach_port_name_t name)
{
	if (PausedScan *const probe = paused_free;
	    probe != nullptr && name == probe->port) {
		paused_free = nullptr;
		pause_here(*probe);
	}
	return real_mach_port_deallocate(task, name);
}

namespace {

KernelThreadSnapshot snapshot()
{
	KernelThreadSnapshot result{};
	uml::runtime::snapshot_kernel_threads(result);
	return result;
}

kern_return_t basic_info(mach_port_t port, thread_basic_info_data_t &info)
{
	mach_msg_type_number_t words = THREAD_BASIC_INFO_COUNT;
	return thread_info(port, THREAD_BASIC_INFO,
		reinterpret_cast<thread_info_t>(&info), &words);
}

void wait_for_exit(mach_port_t port)
{
	require(waitUntil([&] {
		thread_basic_info_data_t info{};
		return basic_info(port, info) != KERN_SUCCESS;
	}, 2s), "a joined kernel thread still has a live port");
}

void *park(void *argument)
{
	static_cast<std::atomic<bool> *>(argument)->wait(false);
	return nullptr;
}

/* Threads that keep their slots until released. */
struct LiveThreads {
	std::atomic<bool> release{false};
	std::vector<pthread_t> threads;

	explicit LiveThreads(std::size_t count) : threads(count)
	{
		const auto expected = snapshot().thread_count + count;
		for (auto &thread : threads) {
			require(kernel_pthread_create(&thread, nullptr, park, &release) == 0,
				"fill the registry with live threads");
		}
		require(waitUntil([&] { return snapshot().thread_count == expected; }, 2s),
			"all live threads must publish their slots");
	}

	void finish()
	{
		release.store(true);
		release.notify_all();
		for (const pthread_t thread : threads)
			require(pthread_join(thread, nullptr) == 0, "join live thread");
	}
};

void *check_registered(void *argument)
{
	const auto current = pthread_mach_thread_np(pthread_self());
	const auto registry = snapshot();
	require(!registry.overflowed, "the claim overflowed the registry");
	for (std::size_t index = 0; index < registry.thread_count; ++index) {
		if (registry.threads[index] == current) {
			*static_cast<mach_port_t *>(argument) = current;
			return nullptr;
		}
	}
	uml::testing::fail("the child started without a registry slot");
}

mach_port_t start_and_join_registered_child()
{
	mach_port_t port = MACH_PORT_NULL;
	pthread_t child;
	require(kernel_pthread_create(&child, nullptr, check_registered, &port) == 0,
		"create registered child");
	require(pthread_join(child, nullptr) == 0, "join registered child");
	return port;
}

void creators_waiting_for_reclaim_can_be_held()
{
	for (std::size_t index = 0; index < kernel_thread_capacity; ++index)
		(void)start_and_join_registered_child();
	const auto registry = snapshot();
	require(registry.thread_count == kernel_thread_capacity,
		"the registry must be full");
	for (std::size_t index = 0; index < registry.thread_count; ++index)
		wait_for_exit(registry.threads[index]);

	uml::runtime::ThreadFence fence;
	uml::runtime::set_kernel_thread_reclaim_inhibited(true);
	ParkedWait first{}, second{};
	const auto create = [&](ParkedWait &probe) {
		require(semaphore_create(mach_task_self(), &probe.resume,
			SYNC_POLICY_FIFO, 0) == KERN_SUCCESS, "create wait semaphore");
		return std::thread([&probe] {
			require(pthread_setname_np("uml-test-claim") == 0, "name creator");
			parked_wait = &probe;
			(void)start_and_join_registered_child();
		});
	};
	auto first_creator = create(first);
	auto second_creator = create(second);
	const auto waiting = [](std::thread &creator, ParkedWait &probe) {
		thread_basic_info_data_t info{};
		return probe.entered.load() &&
			basic_info(pthread_mach_thread_np(creator.native_handle()),
				info) == KERN_SUCCESS && info.run_state == TH_STATE_WAITING;
	};
	require(waitUntil([&] {
		return waiting(first_creator, first) && waiting(second_creator, second);
	}, 2s), "both inhibited creators must reach the Mach wait");

	require(fence.hold(2000), "the fence must hold the waiting creators");
	require(fence.report().held == 2 && fence.report().named == 2 &&
		fence.report().deferred == 0, "both creators must be held without deferral");
	fence.release();
	for (const auto *probe : {&first, &second})
		require(semaphore_signal(probe->resume) == KERN_SUCCESS, "wake creator");
	first_creator.join();
	second_creator.join();
	for (const auto *probe : {&first, &second})
		require(semaphore_destroy(mach_task_self(), probe->resume) == KERN_SUCCESS,
			"destroy wait semaphore");
	require(uml::runtime::reclaim_ended_kernel_threads() == 0,
		"all registered children have ended");
}

/* A creator's scan frees the slot of a departed thread, and another creator
 * takes it before the scan's creator can. */
void a_creator_retries_when_another_takes_the_reclaimed_slot()
{
	wait_for_exit(start_and_join_registered_child());
	LiveThreads live{kernel_thread_capacity - 1};

	PausedScan scan{pthread_mach_thread_np(live.threads.front())};
	std::thread scanning_creator{[&] {
		paused_scan = &scan;
		(void)start_and_join_registered_child();
	}};
	require(waitUntil([&] { return scan.entered.load(); }, 2s),
		"the scan did not reach the first live slot");
	require(snapshot().thread_count == kernel_thread_capacity - 1,
		"the scan must have freed exactly one slot");
	wait_for_exit(start_and_join_registered_child());
	require(snapshot().thread_count == kernel_thread_capacity,
		"the competing creator must have taken the only free slot");
	scan.resume.store(true);
	scanning_creator.join();

	live.finish();
	require(uml::runtime::reclaim_ended_kernel_threads() == 0,
		"all registered children have ended");
}

/* Another scan has the departed thread's slot, and has not freed it yet. */
void a_creator_waits_for_the_slot_another_scan_is_freeing()
{
	const mach_port_t departed = start_and_join_registered_child();
	wait_for_exit(departed);
	LiveThreads live{kernel_thread_capacity - 1};

	PausedScan freeing{departed};
	std::thread reclaiming{[&] {
		paused_free = &freeing;
		(void)uml::runtime::reclaim_ended_kernel_threads();
	}};
	require(waitUntil([&] { return freeing.entered.load(); }, 2s),
		"the scan did not reach the departed thread's slot");
	CountedWaits waits;
	std::thread creator{[&] {
		counted_waits = &waits;
		(void)start_and_join_registered_child();
	}};
	require(waitUntil([&] { return waits.polls.load() != 0; }, 2s),
		"the creator did not wait for the slot being freed");
	freeing.resume.store(true);
	creator.join();

	live.finish();
	reclaiming.join();
	require(uml::runtime::reclaim_ended_kernel_threads() == 0,
		"all registered children have ended");
}

/* Two creators scan past the first slot while its thread runs. That thread
 * ends, and one creator takes the last slot, which its scan found ended. The
 * other scan then reaches the last slot: everything it met was a running
 * thread or a reservation, yet the table was never full. */
void a_slot_ends_behind_a_scan()
{
	LiveThreads first{1};
	LiveThreads middle{kernel_thread_capacity - 2};
	wait_for_exit(start_and_join_registered_child());
	require(snapshot().thread_count == kernel_thread_capacity,
		"the registry must be full");

	const mach_port_t first_port = pthread_mach_thread_np(first.threads.front());
	const mach_port_t second_slot = pthread_mach_thread_np(middle.threads.front());
	PausedScan scan_a{second_slot}, scan_b{second_slot};
	std::atomic<bool> release_child{false}, child_created{false};
	pthread_t child_b{};
	std::thread creator_b{[&] {
		paused_scan = &scan_b;
		require(kernel_pthread_create(&child_b, nullptr, park, &release_child) == 0,
			"create the second creator's child");
		child_created.store(true);
	}};
	mach_port_t registered_a = MACH_PORT_NULL;
	std::thread creator_a{[&] {
		paused_scan = &scan_a;
		registered_a = start_and_join_registered_child();
	}};
	require(waitUntil([&] { return scan_a.entered.load() && scan_b.entered.load(); },
		2s), "both scans must pass the first slot");

	first.finish();
	wait_for_exit(first_port);
	scan_b.resume.store(true);
	require(waitUntil([&] { return child_created.load(); }, 2s),
		"the second creator must take the last slot");
	require(waitUntil([] { return snapshot().thread_count == kernel_thread_capacity; },
		2s), "the second creator's child must publish its slot");
	const auto last = snapshot();
	require(last.threads[last.thread_count - 1] == pthread_mach_thread_np(child_b),
		"the second creator's child must hold the last slot");

	scan_a.resume.store(true);
	creator_a.join();
	require(registered_a != MACH_PORT_NULL && !snapshot().overflowed,
		"the first creator must register with the overflow flag clear");

	release_child.store(true);
	release_child.notify_all();
	creator_b.join();
	require(pthread_join(child_b, nullptr) == 0, "join the second creator's child");
	middle.finish();
	require(uml::runtime::reclaim_ended_kernel_threads() == 0,
		"all registered children have ended");
}

/* A scan passes the first slot while its thread runs. That thread ends and
 * a new thread takes the slot. The scan meets only running threads again,
 * but not the same ones, so it looks again instead of giving up. The table
 * is full in the end, which fails the creator after that one look. This row
 * leaves the registry overflowed, so it runs last. */
void a_slot_taken_over_behind_a_scan()
{
	LiveThreads first{1};
	LiveThreads rest{kernel_thread_capacity - 1};
	const mach_port_t first_port = pthread_mach_thread_np(first.threads.front());
	PausedScan scan{pthread_mach_thread_np(rest.threads.front())};
	CountedWaits waits;
	std::atomic<bool> release_child{false};
	pthread_t child{};
	std::thread creator{[&] {
		paused_scan = &scan;
		counted_waits = &waits;
		require(kernel_pthread_create(&child, nullptr, park, &release_child) == 0,
			"create the creator's child");
	}};
	require(waitUntil([&] { return scan.entered.load(); }, 2s),
		"the scan must pass the first slot");

	first.finish();
	wait_for_exit(first_port);
	std::atomic<bool> release_taker{false};
	pthread_t taker;
	require(kernel_pthread_create(&taker, nullptr, park, &release_taker) == 0,
		"take the first slot");
	require(waitUntil([&] {
		return snapshot().threads[0] == pthread_mach_thread_np(taker);
	}, 2s), "the new thread must hold the first slot");

	scan.resume.store(true);
	creator.join();
	require(waits.polls.load() != 0,
		"the creator must look again when the first slot changed");
	require(snapshot().overflowed, "the table was full in the end");

	for (auto *flag : {&release_child, &release_taker}) {
		flag->store(true);
		flag->notify_all();
	}
	require(pthread_join(child, nullptr) == 0, "join the unregistered child");
	require(pthread_join(taker, nullptr) == 0, "join the new thread");
	rest.finish();
	require(uml::runtime::reclaim_ended_kernel_threads() == 0,
		"all registered threads have ended");
}

void a_creator_gives_up_only_on_a_confirmed_full_table()
{
	a_slot_ends_behind_a_scan();
	require(uml::runtime::reclaim_ended_kernel_threads() == 0,
		"the registry must be empty between the cases");
	a_slot_taken_over_behind_a_scan();
}

} // namespace

int main(int argc, char **argv)
{
	require(argc == 2, "select a claim test");
	require(real_mach_wait_until != nullptr && real_thread_info != nullptr &&
		real_mach_port_deallocate != nullptr, "find the system's calls");
	const std::string_view test = argv[1];
	if (test == "held-wait") {
		creators_waiting_for_reclaim_can_be_held();
		std::puts("ok: inhibited creators were held without deferral and registered");
	} else if (test == "reclaimed-slot") {
		a_creator_retries_when_another_takes_the_reclaimed_slot();
		std::puts("ok: the scanning creator registered after the only free slot was taken");
	} else if (test == "freeing-slot") {
		a_creator_waits_for_the_slot_another_scan_is_freeing();
		std::puts("ok: the creator registered once the other scan freed the slot");
	} else {
		require(test == "confirm-full", "unknown claim test");
		a_creator_gives_up_only_on_a_confirmed_full_table();
		std::puts("ok: the creator registered in the slot freed behind its scan "
			"and looked again at a slot that changed");
	}
}
