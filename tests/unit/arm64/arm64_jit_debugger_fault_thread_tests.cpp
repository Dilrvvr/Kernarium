// SPDX-License-Identifier: GPL-2.0-or-later
#include "cpu/jit_memory/executable_memory.hpp"
#include "cpu/jit_memory/executable_memory_testing.hpp"
#include "require.hpp"

#include <pthread.h>
#include <sys/mman.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <mutex>
#include <thread>

/* While the check of a prepared region has its fault handlers installed, a
 * fault on another thread is not the check's: a jump from it would land on the
 * checker's stack. The action the signal had comes back whole and the faulting
 * instruction runs again, so the kernel delivers the fault under that action,
 * with its own flags and mask, as it would have without the check. This runs
 * in its own process: the check puts its handlers back only at its end. */
namespace {

namespace jit_memory = ::uml::cpu::jit_memory;
namespace hooks = ::uml::cpu::jit_memory::testing;
using uml::testing::require;

constexpr std::size_t kib = 1024U;
constexpr auto bound = std::chrono::seconds{5};

void *guarded_page = MAP_FAILED;
std::size_t page_bytes = 0;

/* The action in place before the check. It blocks SIGUSR1 while it runs, and
 * the kernel blocks the signal it handles (no SA_NODEFER): both are the action's
 * own, and visible in it only if the kernel delivers the fault under it. It
 * makes the page readable, so the faulting load runs again and ends. */
std::atomic<int> earlier_faults{0};
std::atomic<int> earlier_signal{0};
std::atomic<pthread_t> earlier_thread{};
std::atomic<bool> earlier_blocked_usr1{false};
std::atomic<bool> earlier_blocked_signal{false};

void earlier_handler(int number, siginfo_t *, void *)
{
	sigset_t now;
	sigemptyset(&now);
	(void)pthread_sigmask(SIG_SETMASK, nullptr, &now);
	earlier_blocked_usr1.store(sigismember(&now, SIGUSR1) == 1);
	earlier_blocked_signal.store(sigismember(&now, number) == 1);
	earlier_signal.store(number);
	earlier_thread.store(pthread_self());
	earlier_faults.fetch_add(1);
	(void)mprotect(guarded_page, page_bytes, PROT_READ);
}

std::mutex gate;
std::condition_variable gate_changed;
bool faulter_released = false;
bool faulter_done = false;
std::atomic<pthread_t> faulter_thread{};
std::atomic<bool> window_answered{false};
std::atomic<bool> probed{false};

/* Another thread of the process, faulting while the check runs. */
void faulter()
{
	faulter_thread.store(pthread_self());
	{
		std::unique_lock lock{gate};
		gate_changed.wait(lock, [] { return faulter_released; });
	}
	const volatile char *page = static_cast<const volatile char *>(guarded_page);
	(void)*page;
	{
		std::lock_guard lock{gate};
		faulter_done = true;
	}
	gate_changed.notify_all();
}

/* Runs on the checking thread inside the check's window, once: lets the other
 * thread fault and waits until it has been answered. A fault nothing answers
 * would repeat for ever, so the page is made readable when the wait runs out. */
void fault_elsewhere(hooks::CheckPoint point) noexcept
{
	if (point != hooks::CheckPoint::guard_up || probed.exchange(true))
		return;
	std::unique_lock lock{gate};
	faulter_released = true;
	gate_changed.notify_all();
	const bool answered =
		gate_changed.wait_for(lock, bound, [] { return faulter_done; });
	window_answered.store(answered);
	if (!answered)
		(void)mprotect(guarded_page, page_bytes, PROT_READ);
}

void a_fault_on_another_thread_reaches_the_earlier_action_through_the_kernel()
{
	page_bytes = static_cast<std::size_t>(getpagesize());
	guarded_page = mmap(nullptr, page_bytes, PROT_NONE,
		MAP_ANON | MAP_PRIVATE, -1, 0);
	require(guarded_page != MAP_FAILED, "no guarded page");

	struct sigaction earlier {};
	earlier.sa_sigaction = earlier_handler;
	earlier.sa_flags = SA_SIGINFO;
	sigemptyset(&earlier.sa_mask);
	sigaddset(&earlier.sa_mask, SIGUSR1);
	require(sigaction(SIGBUS, &earlier, nullptr) == 0 &&
			sigaction(SIGSEGV, &earlier, nullptr) == 0,
		"no earlier actions");

	hooks::set_check_probe(fault_elsewhere);
	std::thread other{faulter};
	const auto status = jit_memory::prepare_debugger_region(100 * kib);
	other.join();

	require(window_answered.load(),
		"the fault on the other thread was not answered");
	require(earlier_faults.load() == 1,
		"the other thread's fault did not reach the earlier action once");
	require(earlier_signal.load() == SIGBUS || earlier_signal.load() == SIGSEGV,
		"the earlier action took a signal that is no fault");
	require(pthread_equal(earlier_thread.load(), faulter_thread.load()) != 0 &&
			pthread_equal(earlier_thread.load(), pthread_self()) == 0,
		"the earlier action did not run on the faulting thread");
	require(earlier_blocked_usr1.load(),
		"the earlier action's own mask was not in force inside it");
	require(earlier_blocked_signal.load(),
		"the earlier action's own flags were not in force inside it");
	require(status == jit_memory::RegionStatus::ready,
		"a fault on another thread failed the preparation");
	require(jit_memory::available(), "the prepared region is not available");

	/* The actions are the earlier ones again. */
	for (const int number : {SIGBUS, SIGSEGV}) {
		struct sigaction now {};
		require(sigaction(number, nullptr, &now) == 0 &&
				(now.sa_flags & SA_SIGINFO) != 0 &&
				now.sa_sigaction == earlier_handler &&
				sigismember(&now.sa_mask, SIGUSR1) == 1,
			"the earlier action was not restored");
	}
}

} // namespace

int main()
{
	try {
		a_fault_on_another_thread_reaches_the_earlier_action_through_the_kernel();
		std::puts("JIT debugger fault thread tests passed");
		return EXIT_SUCCESS;
	} catch (const std::exception &error) {
		return std::fprintf(stderr, "JIT debugger fault thread test failed: %s\n",
			error.what()), EXIT_FAILURE;
	}
}
