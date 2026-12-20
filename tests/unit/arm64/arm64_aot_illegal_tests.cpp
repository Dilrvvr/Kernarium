// SPDX-License-Identifier: GPL-2.0-or-later
/* An illegal instruction in rewritten code, on any host. The binary links the
 * runtime built to take the all-zero word for an I8MM form, and a blob of the
 * test fixture library in which the host's six I8MM words are that word
 * (tests/support/aot/aot_native_sites.py), so a host with the extension takes
 * the fault a host without it takes.
 *
 * Entered at each of the six words through both engines, the guest sees its
 * own illegal instruction at the word's address with its state as it was; the
 * engine's own execution of the instruction (the I8MM host runs the guest's
 * word) never happens. Every other illegal instruction is answered as it was
 * before the runtime took the first: by the disposition the process had.
 * argv[1] is the fixture library, argv[2] the list of its sites. */
#include "arm64_aot_illegal_support.hpp"
#include "arm64_cross_generation_test_support.hpp"
#include "jit_test_support.hpp"
#include "require.hpp"
#include "runtime_test_route.hpp"

#include "cpu/aot_selection.hpp"
#include "cpu/arm64/aot/aot_runtime.hpp"
#include "cpu/engine.hpp"
#include "cpu/engine_factory.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <csetjmp>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <functional>
#include <iterator>
#include <mach/mach.h>
#include <optional>
#include <pthread.h>
#include <signal.h>
#include <string>
#include <sys/mman.h>
#include <sys/ucontext.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

extern "C" const std::uint8_t uml_aot_blob[];
extern "C" const std::uint8_t uml_aot_blob_end[];

namespace {

namespace aot = uml::cpu::arm64::aot;
namespace cross = uml::testing::cross;
using uml::cpu::EngineKind;
using uml::cpu::ExitReason;
using uml::emulator::tests::JitBacking;
using uml::emulator::tests::JitMapping;
using uml::testing::require;

using namespace uml::testing::aot_illegal;

/* ---- The dispositions a fault outside the guest's code must reach. ---- */

struct Seen final {
	std::atomic<unsigned> calls{0};
	std::atomic<std::uintptr_t> pc{0};
	std::atomic<bool> blocked{false};
};
Seen seen;
sigjmp_buf jump;

[[nodiscard]] bool in_blob(std::uintptr_t address)
{
	return address >= reinterpret_cast<std::uintptr_t>(uml_aot_blob) &&
		address < reinterpret_cast<std::uintptr_t>(uml_aot_blob_end);
}

void note_fault(std::uintptr_t pc)
{
	sigset_t mask;
	pthread_sigmask(SIG_BLOCK, nullptr, &mask);
	seen.blocked.store(sigismember(&mask, SIGILL) == 1);
	seen.pc.store(pc);
	seen.calls.fetch_add(1);
}

/* A handler that was SIGILL's before the runtime's first entry: it steps over
 * a word of the test, or returns from a call into the blob. */
/* Set where the fault is a sent signal that the handler must only note: it
 * leaves the context as it found it. */
std::atomic<bool> only_note{false};
/* Set while a jump target of a plain handler is there. */
std::atomic<bool> jump_set{false};

void displaced_with_information(int, siginfo_t *, void *context)
{
	auto &state = static_cast<ucontext_t *>(context)->uc_mcontext->__ss;
	const auto pc = static_cast<std::uintptr_t>(arm_thread_state64_get_pc(state));
	note_fault(pc);
	if (only_note.load())
		return;
	const auto resume = in_blob(pc)
		? static_cast<std::uintptr_t>(arm_thread_state64_get_lr(state))
		: pc + 4;
	arm_thread_state64_set_pc_fptr(
		state, reinterpret_cast<void (*)()>(resume));
}

void displaced_plain(int)
{
	note_fault(0);
	if (jump_set.load())
		siglongjmp(jump, 1);
}

enum class Kind { with_information, with_information_nodefer, plain };

void install_displaced(Kind kind)
{
	struct sigaction action {};
	sigemptyset(&action.sa_mask);
	switch (kind) {
	case Kind::with_information:
		action.sa_sigaction = displaced_with_information;
		action.sa_flags = SA_SIGINFO;
		break;
	case Kind::with_information_nodefer:
		action.sa_sigaction = displaced_with_information;
		action.sa_flags = SA_SIGINFO | SA_NODEFER;
		break;
	case Kind::plain:
		action.sa_handler = displaced_plain;
		break;
	}
	require(sigaction(SIGILL, &action, nullptr) == 0);
}

[[gnu::noinline]] void udf_in_the_test()
{
	asm volatile(".inst 0x00000000" ::: "memory");
}

[[gnu::noinline]] void call_into_the_blob(std::size_t host)
{
	reinterpret_cast<void (*)()>(const_cast<std::uint8_t *>(uml_aot_blob) +
		host)();
}

void unblock_sigill()
{
	sigset_t mask;
	sigemptyset(&mask);
	sigaddset(&mask, SIGILL);
	require(pthread_sigmask(SIG_UNBLOCK, &mask, nullptr) == 0);
}

/* Runs `fault`. A plain displaced handler leaves it by a jump that does not
 * restore the signal mask (the handler's own SIGILL block stays), so the
 * mask is put right by the caller. */
template <typename Fault> void faulted(bool plain, const Fault &fault)
{
	if (plain) {
		if (sigsetjmp(jump, 0) == 0) {
			jump_set.store(true);
			fault();
		}
		jump_set.store(false);
		unblock_sigill();
	} else {
		fault();
	}
}

/* Runs `fault` and says whether the displaced handler answered it once, at
 * `in_the_blob` or not, with SIGILL blocked or not as the handler asked. */
template<typename Fault>
bool answered(Kind kind, bool in_the_blob, const Fault &fault)
{
	seen.calls.store(0);
	faulted(kind == Kind::plain, fault);
	/* A handler that is not given the context cannot say where it was. */
	const bool where = kind == Kind::plain ||
		in_blob(seen.pc.load()) == in_the_blob;
	return seen.calls.load() == 1 && where &&
		seen.blocked.load() == (kind != Kind::with_information_nodefer);
}

/* What the fault outside rewritten code, or in it with no entry made, does
 * with the disposition `kind` that was there before the runtime's. */
void chained(Kind kind, const Image &image, const std::vector<Word> &sites,
	const uml::cpu::AotRelease &release)
{
	install_displaced(kind);
	/* The next entry puts the runtime's handler over it. */
	require(uml::cpu::arm64::aot::select(uml::cpu::AotSelection::on, &release));
	Guest guest{EngineKind::gadgets, image};
	require(guest.illegal_at(0));
	require(answered(kind, false, [] { udf_in_the_test(); }));
	require(answered(kind, true, [&] { call_into_the_blob(sites[1].host); }));
	/* On a thread that never entered. */
	bool foreign = false;
	std::thread other{[&] {
		foreign = answered(kind, false, [] { udf_in_the_test(); }) &&
			answered(kind, true, [&] { call_into_the_blob(sites[2].host); });
	}};
	other.join();
	require(foreign);
	/* And the guest's own illegal instruction is still the guest's. */
	seen.calls.store(0);
	require(guest.illegal_at(3));
	require(seen.calls.load() == 0);
}

/* ---- Six words through two engines. ---- */

void words_on(EngineKind kind, const Image &image, unsigned threads,
	std::atomic<unsigned> &done)
{
	std::atomic<bool> failed{false};
	std::vector<std::thread> carriers;
	for (unsigned thread = 1; thread < threads; ++thread)
		carriers.emplace_back([&] {
			Guest guest{kind, image};
			for (unsigned round = 0; round < 3; ++round)
				for (unsigned index = 0; index < words; ++index)
					if (!guest.illegal_at(index))
						failed.store(true);
		});
	/* This thread is carrier zero, and the one that counts the words. */
	{
		Guest guest{kind, image};
		for (unsigned round = 0; round < 3; ++round)
			for (unsigned index = 0; index < words; ++index) {
				require(guest.illegal_at(index));
				if (round == 0)
					done.fetch_add(1);
			}
	}
	for (auto &carrier : carriers)
		carrier.join();
	require(!failed.load(), "a carrier did not see its illegal instruction");
}

/* ---- Processes: what each disposition before the runtime's does. ---- */

/* How a child process ended. */
struct Ended final {
	bool timed_out;
	bool ready; /* it reached the fault */
	bool signaled;
	int value; /* the signal, or the exit status */
};

int ready_pipe = -1; /* the child's end */

/* In a child only: the fault comes next. */
void reached_the_fault()
{
	require(write(ready_pipe, "r", 1) == 1);
}

/* In a child only: the test failed, and says what. */
[[noreturn]] void failed_in_the_child(const char *what)
{
	std::fprintf(stderr, "%s\n", what);
	_exit(10);
}

/* Runs `body` in a child process, which ends with status 0 if it returns. */
[[nodiscard]] Ended in_a_child(const std::function<void()> &body)
{
	int pipes[2];
	require(pipe(pipes) == 0);
	const pid_t pid = fork();
	require(pid >= 0, "fork failed");
	if (pid == 0) {
		close(pipes[0]);
		ready_pipe = pipes[1];
		body();
		_exit(0);
	}
	close(pipes[1]);
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{40};
	int status = 0;
	bool timed_out = false;
	for (;;) {
		const pid_t ended = waitpid(pid, &status, WNOHANG);
		if (ended == pid)
			break;
		require(ended >= 0, "waitpid failed");
		if (std::chrono::steady_clock::now() >= deadline) {
			(void)kill(pid, SIGKILL);
			(void)waitpid(pid, &status, 0);
			timed_out = true;
			break;
		}
		std::this_thread::sleep_for(std::chrono::milliseconds{10});
	}
	char ready = 0;
	const bool went_through = read(pipes[0], &ready, 1) == 1 && ready == 'r';
	close(pipes[0]);
	return {timed_out, went_through, WIFSIGNALED(status),
		WIFSIGNALED(status) ? WTERMSIG(status) : WEXITSTATUS(status)};
}

/* The default disposition: where the fault happens, with the runtime's
 * handler in place. */
enum class Death { in_the_test, in_the_blob_without_an_entry };

[[nodiscard]] bool dies_of_sigill(Death how, const Image &image,
	const std::vector<Word> &sites, const uml::cpu::AotRelease &release)
{
	const auto ended = in_a_child([&] {
		const uml::testing::RuntimeTestRoute route;
		(void)signal(SIGILL, SIG_DFL);
		require(aot::select(uml::cpu::AotSelection::on, &release));
		{
			Guest guest{EngineKind::gadgets, image};
			require(guest.illegal_at(0));
			require(guest.illegal_at(5));
		}
		reached_the_fault();
		if (how == Death::in_the_test)
			udf_in_the_test();
		else
			call_into_the_blob(sites[4].host);
	});
	if (!ended.ready || ended.timed_out)
		std::fprintf(stderr, "the child %s\n",
			ended.timed_out ? "did not end"
					: "did not reach its fault");
	return ended.ready && ended.signaled && ended.value == SIGILL;
}

/* What SIGILL had before the runtime put its handler over it. */
enum class Previous {
	default_action,
	ignored,
	plain_handler,
	information_handler,
	information_with_ignore, /* SA_SIGINFO, SIG_IGN in the union */
	information_with_default, /* SA_SIGINFO, SIG_DFL in the union */
	information_resethand,
};
constexpr Previous all_previous[] = {Previous::default_action,
	Previous::ignored, Previous::plain_handler,
	Previous::information_handler, Previous::information_with_ignore,
	Previous::information_with_default, Previous::information_resethand};

/* How the signal comes. */
enum class Fault {
	trap, /* an undefined instruction outside rewritten code */
	sent, /* pthread_kill() of the thread's own SIGILL */
	sent_on_word, /* a sent signal that finds the thread on a native word */
};
constexpr Fault all_faults[] = {Fault::trap, Fault::sent, Fault::sent_on_word};

[[nodiscard]] const char *name_of(Previous previous)
{
	switch (previous) {
	case Previous::default_action:
		return "default";
	case Previous::ignored:
		return "ignored";
	case Previous::plain_handler:
		return "plain handler";
	case Previous::information_handler:
		return "information handler";
	case Previous::information_with_ignore:
		return "information, SIG_IGN";
	case Previous::information_with_default:
		return "information, SIG_DFL";
	case Previous::information_resethand:
		return "information, RESETHAND";
	}
	return "?";
}

[[nodiscard]] const char *name_of(Fault fault)
{
	switch (fault) {
	case Fault::trap:
		return "trap";
	case Fault::sent:
		return "sent";
	case Fault::sent_on_word:
		return "sent on a native word";
	}
	return "?";
}

void install_previous(Previous previous)
{
	struct sigaction action{};
	sigemptyset(&action.sa_mask);
	switch (previous) {
	case Previous::default_action:
		action.sa_handler = SIG_DFL;
		break;
	case Previous::ignored:
		action.sa_handler = SIG_IGN;
		break;
	case Previous::plain_handler:
		action.sa_handler = displaced_plain;
		break;
	case Previous::information_handler:
		action.sa_sigaction = displaced_with_information;
		action.sa_flags = SA_SIGINFO;
		break;
	case Previous::information_with_ignore:
		action.sa_handler = SIG_IGN;
		action.sa_flags = SA_SIGINFO;
		break;
	case Previous::information_with_default:
		action.sa_handler = SIG_DFL;
		action.sa_flags = SA_SIGINFO;
		break;
	case Previous::information_resethand:
		action.sa_sigaction = displaced_with_information;
		action.sa_flags = SA_SIGINFO | SA_RESETHAND;
		break;
	}
	require(sigaction(SIGILL, &action, nullptr) == 0);
}

[[nodiscard]] bool has_a_handler(Previous previous)
{
	return previous == Previous::plain_handler ||
		previous == Previous::information_handler ||
		previous == Previous::information_resethand;
}

/* Whether the process ends of the signal: the default action does, and an
 * ignored SIGILL of a trap does too once the runtime's handler has put the
 * default back (without the handler it runs the instruction again for ever,
 * which is why that cell has no child without the runtime). */
[[nodiscard]] bool ends_the_process(Previous previous, Fault fault)
{
	if (previous == Previous::default_action ||
		previous == Previous::information_with_default)
		return true;
	return fault == Fault::trap &&
		(previous == Previous::ignored ||
			previous == Previous::information_with_ignore);
}

/* Whether the cell has a child that never selected the runtime: not a fault
 * that needs the engine, and not an ignored trap, which spins for ever. */
[[nodiscard]] bool has_a_control(Previous previous, Fault fault)
{
	if (fault == Fault::sent_on_word)
		return false;
	return !(fault == Fault::trap &&
		(previous == Previous::ignored ||
			previous == Previous::information_with_ignore));
}

/* The signal that arms a sent signal on a native word: it moves the thread's
 * context to the word and sends SIGILL to the thread, which stays pending
 * (SIGILL is in this handler's mask) until the handler returns. The signal is
 * then delivered with the context at the word, as a signal is that arrives
 * while a thread is on it, and the kernel says no more of it than for any
 * sent signal. */
std::atomic<bool> armed{false};
std::atomic<std::uintptr_t> native_word{0};

void arm_on_a_word(int, siginfo_t *, void *context)
{
	auto &state = static_cast<ucontext_t *>(context)->uc_mcontext->__ss;
	if (armed.load() ||
		!in_blob(static_cast<std::uintptr_t>(
			arm_thread_state64_get_pc(state))))
		return;
	arm_thread_state64_set_pc_fptr(
		state, reinterpret_cast<void (*)()>(native_word.load()));
	armed.store(true);
	(void)pthread_kill(pthread_self(), SIGILL);
}

/* Runs a guest that stays in rewritten code (tools/aot/fixture.py LATE_AT:
 * x0 laps of `sub; cbz; b`) on a thread, and arms a sent SIGILL on it at the
 * word at `host`. Returns what the engine ended with (the guest never ends
 * of itself). */
[[nodiscard]] ExitReason sent_on_a_word(const Image &image, std::size_t host)
{
	constexpr std::uint64_t late_loop = 0x3800;
	struct sigaction arm{};
	arm.sa_sigaction = arm_on_a_word;
	arm.sa_flags = SA_SIGINFO;
	sigemptyset(&arm.sa_mask);
	sigaddset(&arm.sa_mask, SIGILL);
	require(sigaction(SIGUSR1, &arm, nullptr) == 0);
	native_word.store(
		reinterpret_cast<std::uintptr_t>(uml_aot_blob) + host);
	only_note.store(true);
	std::atomic<int> reason{-1};
	std::thread worker{[&] {
		Guest guest{EngineKind::gadgets, image};
		uml::cpu::arm64::CpuState cpu{};
		fill(cpu, guest.generation);
		cpu.registers[0] = std::uint64_t{1} << 44;
		cpu.pc = bias + late_loop;
		/* cross::run() gives up after a number of budgets: go on. */
		ExitReason ended;
		do
			ended = cross::run(*guest.vcpu.engine,
				*guest.vcpu.memory, guest.generation, cpu)
					.reason;
		while (ended == ExitReason::instruction_budget);
		reason.store(static_cast<int>(ended));
	}};
	const auto deadline =
		std::chrono::steady_clock::now() + std::chrono::seconds{20};
	while (reason.load() < 0) {
		if (std::chrono::steady_clock::now() >= deadline)
			failed_in_the_child("the guest did not end");
		if (!armed.load())
			(void)pthread_kill(worker.native_handle(), SIGUSR1);
		std::this_thread::sleep_for(std::chrono::milliseconds{2});
	}
	worker.join();
	if (!armed.load()) {
		std::fprintf(stderr, "the guest ended with reason %d\n",
			reason.load());
		failed_in_the_child("no signal was sent on a native word");
	}
	return static_cast<ExitReason>(reason.load());
}

/* The body of a child of the table: SIGILL had `previous` before, the
 * runtime's handler is over it (unless `runtime` is false: the control), and
 * `fault` happens. A child that outlives the fault has seen what the table
 * says, and that the runtime's handler is still the one that takes the guest's
 * own illegal instruction. */
void table_cell(Previous previous, Fault fault, bool runtime,
	const Image &image, const std::vector<Word> &sites,
	const uml::cpu::AotRelease &release)
{
	const uml::testing::RuntimeTestRoute route;
	static std::uint8_t stack[1 << 16];
	stack_t alternate{};
	alternate.ss_sp = stack;
	alternate.ss_size = sizeof(stack);
	require(sigaltstack(&alternate, nullptr) == 0);
	install_previous(previous);
	std::optional<Guest> guest;
	if (runtime) {
		require(aot::select(uml::cpu::AotSelection::on, &release));
		guest.emplace(EngineKind::gadgets, image);
		if (!guest->illegal_at(0))
			failed_in_the_child(
				"the guest's own illegal instruction was lost");
	}
	seen.calls.store(0);
	reached_the_fault();
	const bool plain = previous == Previous::plain_handler;
	/* The disposition must answer a second signal as it did the first; a
	 * process that the first ends has no second. */
	const unsigned rounds = ends_the_process(previous, fault) ? 1 : 2;
	switch (fault) {
	case Fault::trap:
		for (unsigned round = 0; round < rounds; ++round)
			faulted(plain, [] { udf_in_the_test(); });
		break;
	case Fault::sent:
		for (unsigned round = 0; round < rounds; ++round)
			faulted(plain, [] {
				(void)pthread_kill(pthread_self(), SIGILL);
			});
		break;
	case Fault::sent_on_word:
		/* The word is then run, and is the guest's own illegal instruction. */
		if (sent_on_a_word(image, sites[2].host) !=
			ExitReason::illegal_instruction)
			failed_in_the_child(
				"the word after the sent signal was not "
				"the guest's illegal instruction");
		break;
	}
	if (ends_the_process(previous, fault))
		failed_in_the_child(
			"the process outlived a signal that ends it");
	const unsigned expected = !has_a_handler(previous) ? 0
		: fault == Fault::sent_on_word		   ? 1
							   : 2;
	if (seen.calls.load() != expected) {
		std::fprintf(stderr,
			"the handler before the runtime's was called %u "
			"times, not %u\n",
			seen.calls.load(), expected);
		_exit(11);
	}
	if (guest && !guest->illegal_at(1))
		failed_in_the_child(
			"the runtime's handler was not there after");
}

/* Every cell of the table, in a child process each, with the runtime and, where
 * the signal is not one that runs for ever without it, without. Returns the
 * number of cells. */
unsigned pass_on_table(const Image &image, const std::vector<Word> &sites,
	const uml::cpu::AotRelease &release)
{
	unsigned cells = 0;
	for (const auto previous : all_previous)
		for (const auto fault : all_faults)
			for (const bool runtime : {false, true}) {
				if (!runtime && !has_a_control(previous, fault))
					continue;
				const auto ended = in_a_child([&] {
					table_cell(previous, fault, runtime,
						image, sites, release);
				});
				const bool dies =
					ends_the_process(previous, fault);
				const bool ok = ended.ready &&
					!ended.timed_out &&
					(dies ? ended.signaled &&
								ended.value ==
									SIGILL
					      : !ended.signaled &&
								ended.value ==
									0);
				if (!ok)
					std::fprintf(stderr,
						"previous %s, %s, %s: %s %d%s%s\n",
						name_of(previous),
						name_of(fault),
						runtime ? "with the runtime"
							: "without the runtime",
						ended.signaled ? "signal"
							       : "status",
						ended.value,
						ended.ready
							? ""
							: " (not at its fault)",
						ended.timed_out ? " (timed out)"
								: "");
				require(ok,
					"a cell of the pass-on table failed");
				++cells;
			}
	return cells;
}

} // namespace

int main(int argc, char **argv)
{
	require(argc == 3, "usage: <fixture library> <list of sites>");
	const auto image = load_library(argv[1]);
	const auto sites = read_words(argv[2]);
	require(sites.size() == words);
	for (unsigned index = 0; index < words; ++index) {
		/* The test blob is the one the list describes: the zero word where
		 * the generator wrote the host's I8MM, at the guest word the
		 * rewriter recorded. */
		require(sites[index].guest == first_word + 4 * index);
		require(word_at(sites[index].host) == 0);
		aot::NativeSite site{};
		require(aot::native_site(uml_aot_blob, blob_size(), sites[index].host, site));
		require(site.guest_offset == sites[index].guest);
	}
	const auto release = aot::embedded_release();
	require(release.has_value(), "the blob carries no release");

	/* What the default disposition does, before this process has any other
	 * and before it has a thread. */
	require(dies_of_sigill(Death::in_the_test, image, sites, *release),
		"a fault outside the guest's code did not end the process");
	std::puts("a fault outside rewritten code ends the process as it did");
	require(dies_of_sigill(Death::in_the_blob_without_an_entry, image, sites,
		       *release),
		"a fault in the blob outside an entry did not end the process");
	std::puts(
		"a fault in the blob outside an entry ends the process as it did");
	std::printf(
		"pass-on table: %u cells as the process had it before the runtime\n",
		pass_on_table(image, sites, *release));

	const uml::testing::RuntimeTestRoute route;
	require(aot::select(uml::cpu::AotSelection::on, &*release));
	require(aot::enabled());
	std::atomic<unsigned> done{0};
	for (const auto kind : {EngineKind::gadgets, EngineKind::jit}) {
		if (!uml::cpu::cpu_engine_available(kind)) {
			std::printf("%s: unavailable on this host; skipped\n",
				cross::engine_name(kind));
			continue;
		}
		const bool session = kind == EngineKind::jit;
		if (session)
			require(uml::cpu::arm64::acquire_jit_cache_run_session());
		words_on(kind, image, 3, done);
		if (session)
			uml::cpu::arm64::release_jit_cache_run_session();
		std::printf("%s: six I8MM words are the guest's illegal instruction "
			"there, state untouched, on three carriers\n",
			cross::engine_name(kind));
	}
	std::printf("%u forms of rewritten code ended as the guest's illegal "
		"instruction\n", done.load());
	for (const auto kind : {Kind::with_information, Kind::with_information_nodefer, Kind::plain})
		chained(kind, image, sites, *release);
	std::puts("every other illegal instruction reached the disposition before the runtime's");
	std::puts("arm64 aot illegal tests passed");
}
