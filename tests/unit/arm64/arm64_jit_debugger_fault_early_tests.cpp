// SPDX-License-Identifier: GPL-2.0-or-later
#include "cpu/jit_memory/executable_memory.hpp"
#include "cpu/jit_memory/executable_memory_testing.hpp"
#include "require.hpp"

#include <pthread.h>
#include <sys/mman.h>
#include <unistd.h>

#include <atomic>
#include <csignal>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <exception>

/* The check of a prepared region answers a fault on its own thread only while
 * its stub runs. A fault on that thread before then, with the check's fault
 * handlers already installed, is not the check's: the jump target does not
 * exist yet or belongs to an earlier run, and a jump would swallow the fault.
 * The action the signal had comes back whole and the faulting instruction runs
 * again, so the kernel delivers the fault under that action. This runs in its
 * own process: the check puts its handlers back only at its end. */
namespace {

namespace jit_memory = ::uml::cpu::jit_memory;
namespace hooks = ::uml::cpu::jit_memory::testing;
using uml::testing::require;

constexpr std::size_t kib = 1024U;

void *guarded_page = MAP_FAILED;
std::size_t page_bytes = 0;

/* The action in place before the check: see the thread test. */
std::atomic<int> earlier_faults{0};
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
	earlier_thread.store(pthread_self());
	earlier_faults.fetch_add(1);
	(void)mprotect(guarded_page, page_bytes, PROT_READ);
}

std::atomic<bool> probed{false};

/* The checking thread faults once, before the check arms itself. */
void fault_early(hooks::CheckPoint point) noexcept
{
	if (point != hooks::CheckPoint::guard_down || probed.exchange(true))
		return;
	const volatile char *page = static_cast<const volatile char *>(guarded_page);
	(void)*page;
}

void a_fault_before_the_stub_is_not_the_checks()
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

	hooks::set_check_probe(fault_early);
	/* A fault nothing repairs would run again for ever: SIGALRM ends it. */
	(void)alarm(10);
	const auto status = jit_memory::prepare_debugger_region(100 * kib);
	(void)alarm(0);

	require(probed.load(), "the check never reached its probe");
	require(earlier_faults.load() == 1,
		"the check's own thread's early fault did not reach the earlier action once");
	require(pthread_equal(earlier_thread.load(), pthread_self()) != 0,
		"the earlier action did not run on the checking thread");
	require(earlier_blocked_usr1.load(),
		"the earlier action's own mask was not in force inside it");
	require(earlier_blocked_signal.load(),
		"the earlier action's own flags were not in force inside it");
	require(status == jit_memory::RegionStatus::ready,
		"a fault before the stub failed the preparation");
	require(jit_memory::available(), "the prepared region is not available");

	for (const int number : {SIGBUS, SIGSEGV}) {
		struct sigaction now {};
		require(sigaction(number, nullptr, &now) == 0 &&
				(now.sa_flags & SA_SIGINFO) != 0 &&
				now.sa_sigaction == earlier_handler,
			"the earlier action was not restored");
	}
}

} // namespace

int main()
{
	try {
		a_fault_before_the_stub_is_not_the_checks();
		std::puts("JIT debugger fault early tests passed");
		return EXIT_SUCCESS;
	} catch (const std::exception &error) {
		return std::fprintf(stderr, "JIT debugger fault early test failed: %s\n",
			error.what()), EXIT_FAILURE;
	}
}
