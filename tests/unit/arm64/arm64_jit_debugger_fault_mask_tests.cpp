// SPDX-License-Identifier: GPL-2.0-or-later
#include "cpu/jit_memory/executable_memory.hpp"
#include "cpu/jit_memory/executable_memory_testing.hpp"
#include "require.hpp"

#include <sys/mman.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <mutex>
#include <thread>

/* A preparation whose check finds the pages unrunnable must leave every
 * thread's signal mask as it was. The check leaves the stub through
 * siglongjmp; Darwin's siglongjmp restores a saved mask with sigprocmask(),
 * which sets the mask of every thread of the process, so the mask of the
 * thread that ran the check (a work-queue thread blocks TERM, INT, USR1 and
 * more) became every thread's, and the process stopped answering SIGTERM.
 * This runs in its own process: a preparation that fails spends the region. */
namespace {

namespace jit_memory = ::uml::cpu::jit_memory;
namespace hooks = ::uml::cpu::jit_memory::testing;
using uml::testing::require;

constexpr std::size_t kib = 1024U;

/* The signals a work-queue thread blocks. The faults the check answers are not
 * among them: a thread that blocks one re-executes the faulting instruction
 * for ever. */
constexpr std::array<int, 20> work_queue_blocked{
	SIGHUP, SIGINT, SIGQUIT, SIGABRT, SIGALRM, SIGTERM, SIGURG,
	SIGTSTP, SIGCONT, SIGCHLD, SIGTTIN, SIGTTOU, SIGIO, SIGXCPU,
	SIGXFSZ, SIGVTALRM, SIGWINCH, SIGINFO, SIGUSR1, SIGUSR2};

[[nodiscard]] sigset_t work_queue_mask()
{
	sigset_t mask;
	sigemptyset(&mask);
	for (const int number : work_queue_blocked)
		sigaddset(&mask, number);
	return mask;
}

/* A mask as one word: bit n - 1 is signal n. */
[[nodiscard]] std::uint64_t word_of(const sigset_t &mask)
{
	std::uint64_t word = 0;
	for (int number = 1; number < 32; ++number)
		if (sigismember(&mask, number) == 1)
			word |= std::uint64_t{1} << (number - 1);
	return word;
}

[[nodiscard]] std::uint64_t own_mask()
{
	sigset_t mask;
	sigemptyset(&mask);
	require(pthread_sigmask(SIG_SETMASK, nullptr, &mask) == 0,
		"the mask could not be read");
	return word_of(mask);
}

/* What the debugger would have blessed, undone: the executable mapping can be
 * read (the cache invalidation before the check reads it) but not fetched
 * from, so the check's code faults. */
void unrunnable(void *executable, std::size_t bytes) noexcept
{
	(void)mprotect(executable, bytes, PROT_READ);
}

std::atomic<int> terminations{0};

void on_terminate(int)
{
	terminations.fetch_add(1);
}

std::mutex gate;
std::condition_variable gate_changed;
bool bystander_released = false;
std::atomic<std::uint64_t> bystander_mask{~std::uint64_t{0}};

/* A thread that already lives when the preparation fails, as the main
 * thread and the rest of an app's threads do. */
void bystander()
{
	std::unique_lock lock{gate};
	gate_changed.wait(lock, [] { return bystander_released; });
	lock.unlock();
	bystander_mask.store(own_mask());
}

std::atomic<int> status{-1};
std::atomic<std::uint64_t> checker_mask_after{~std::uint64_t{0}};

void checker()
{
	const auto blocked = work_queue_mask();
	require(pthread_sigmask(SIG_SETMASK, &blocked, nullptr) == 0,
		"the checker's mask could not be set");
	hooks::set_blessing(unrunnable);
	status.store(static_cast<int>(
		jit_memory::prepare_debugger_region(100 * kib)));
	checker_mask_after.store(own_mask());
}

void a_failed_check_changes_no_threads_mask()
{
	struct sigaction terminate {};
	terminate.sa_handler = on_terminate;
	sigemptyset(&terminate.sa_mask);
	require(sigaction(SIGTERM, &terminate, nullptr) == 0,
		"no SIGTERM handler");
	const sigset_t none = [] {
		sigset_t empty;
		sigemptyset(&empty);
		return empty;
	}();
	require(pthread_sigmask(SIG_SETMASK, &none, nullptr) == 0,
		"the main thread's mask could not be cleared");

	std::thread watcher{bystander};
	std::thread checking{checker};
	checking.join();
	require(status.load() == static_cast<int>(jit_memory::RegionStatus::failed),
		"a region whose pages cannot run code was prepared");
	require(!jit_memory::available(), "a failed region is available");
	hooks::set_blessing(nullptr);
	require(jit_memory::prepare_debugger_region(100 * kib) ==
			jit_memory::RegionStatus::failed,
		"a debugger that answered both requests left a retryable failure");

	require(checker_mask_after.load() == word_of(work_queue_mask()),
		"the checking thread's own mask changed");
	require(own_mask() == 0, "the failed check changed the main thread's mask");
	{
		std::lock_guard lock{gate};
		bystander_released = true;
	}
	gate_changed.notify_all();
	watcher.join();
	require(bystander_mask.load() == 0,
		"the failed check changed another thread's mask");

	/* What the person sees: the process still ends on SIGTERM. */
	require(kill(getpid(), SIGTERM) == 0, "SIGTERM was not sent");
	const auto deadline =
		std::chrono::steady_clock::now() + std::chrono::seconds{5};
	while (terminations.load() == 0 &&
	       std::chrono::steady_clock::now() < deadline)
		std::this_thread::sleep_for(std::chrono::milliseconds{5});
	require(terminations.load() == 1, "SIGTERM was not delivered");
}

} // namespace

int main()
{
	try {
		a_failed_check_changes_no_threads_mask();
		std::puts("JIT debugger fault mask tests passed");
		return EXIT_SUCCESS;
	} catch (const std::exception &error) {
		return std::fprintf(stderr, "JIT debugger fault mask test failed: %s\n",
			error.what()), EXIT_FAILURE;
	}
}
