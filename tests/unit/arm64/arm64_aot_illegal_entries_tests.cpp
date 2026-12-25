// SPDX-License-Identifier: GPL-2.0-or-later
/* What the illegal-instruction handler of rewritten code decides, and the
 * table of the entries it answers for. The binary links the runtime built to
 * take the all-zero word for an I8MM form and to hold four entries at once
 * (darwin/cpu/arm64/aot/CMakeLists.txt), and a blob of the fixture library in
 * which the host's six I8MM words are that word, so a host with the extension
 * takes the fault a host without it takes.
 *
 * The decisions: a thread that stands on a native word in an entry is given the
 * guest's illegal instruction only when the syndrome the CPU saved is that of
 * an undefined instruction, and only when its stack is that of an active entry
 * (a stack elsewhere is never read). Any other context goes on to the handler
 * that was SIGILL's before the runtime's. The context is that of a signal
 * handler of the test, which the test edits (the syndrome, the PC and the SP)
 * before it calls the runtime's handler itself.
 *
 * The table: an executor leases a slot at its first entry and gives it back
 * with its binder, so that any number of executors follow one another, and
 * any number of CpuStates enter through one; an entry that finds no slot is
 * not made: the engine runs the code, and the guest is not given an illegal
 * instruction that the handler could not have caught. A frame a jump out of
 * an entry left is freed with the binder.
 *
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

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <mach/mach.h>
#include <setjmp.h>
#include <memory>
#include <pthread.h>
#include <signal.h>
#include <string>
#include <sys/ucontext.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {

namespace aot = uml::cpu::arm64::aot;
namespace cross = uml::testing::cross;
using uml::cpu::EngineKind;
using uml::cpu::ExitReason;
using uml::testing::require;
using uml::cpu::arm64::CpuState;

using namespace uml::testing::aot_illegal;

/* The slots the runtime of this binary has (aot_runtime.cpp's
 * UML_AOT_ENTRANT_BITS, set by the target). */
constexpr unsigned slots = 4;
/* tools/aot/fixture.py LATE_AT: x0 laps of `sub; cbz; b`, in rewritten code. */
constexpr std::uint64_t late_loop = 0x3800;

/* The handler that was SIGILL's before the runtime's: it notes the call and
 * returns, leaving the context as it was. */
std::atomic<unsigned> noted{0};

void note_only(int, siginfo_t *, void *)
{
	noted.fetch_add(1);
}

void install_noting_handler()
{
	struct sigaction action {};
	action.sa_sigaction = note_only;
	action.sa_flags = SA_SIGINFO;
	sigemptyset(&action.sa_mask);
	require(sigaction(SIGILL, &action, nullptr) == 0);
}

/* A carrier: a thread with an alternate signal stack, a CpuState of its own on
 * the heap, and a guest that runs the loop in rewritten code until it is
 * stopped (or is ended, as the guest's illegal instruction, by a native word
 * the test makes the thread stand on). */
class Worker final {
public:
	explicit Worker(const Image &image)
	    : thread_{[this, &image] { run(image); }}
	{
		const auto deadline = std::chrono::steady_clock::now() +
			std::chrono::seconds{20};
		while (!running_.load()) {
			if (std::chrono::steady_clock::now() >= deadline)
				failed_in_the_child("the worker did not start");
			std::this_thread::sleep_for(std::chrono::milliseconds{1});
		}
		/* In the entry by now. */
		std::this_thread::sleep_for(std::chrono::milliseconds{30});
	}

	Worker(const Worker &) = delete;
	Worker &operator=(const Worker &) = delete;

	~Worker() { stop(); }

	void stop()
	{
		stop_.store(true);
		if (thread_.joinable())
			thread_.join();
	}

	/* How the guest ended, or -1 while it runs. */
	[[nodiscard]] int reason() const { return reason_.load(); }

	/* Waits for the guest to end of itself. */
	[[nodiscard]] bool ended_within(unsigned seconds) const
	{
		const auto deadline = std::chrono::steady_clock::now() +
			std::chrono::seconds{seconds};
		while (reason_.load() < 0) {
			if (std::chrono::steady_clock::now() >= deadline)
				return false;
			std::this_thread::sleep_for(std::chrono::milliseconds{2});
		}
		return true;
	}

	[[nodiscard]] pthread_t handle() { return thread_.native_handle(); }
	[[nodiscard]] std::uintptr_t cpu_address() const
	{
		return cpu_address_.load();
	}

private:
	void run(const Image &image)
	{
		std::vector<std::uint8_t> alternate(1 << 16);
		stack_t stack{};
		stack.ss_sp = alternate.data();
		stack.ss_size = alternate.size();
		stack_t previous{};
		require(sigaltstack(&stack, &previous) == 0);
		{
			Guest guest{EngineKind::gadgets, image};
			auto cpu = std::make_unique<CpuState>();
			fill(*cpu, guest.generation);
			cpu->registers[0] = std::uint64_t{1} << 44;
			cpu->pc = bias + late_loop;
			cpu_address_.store(reinterpret_cast<std::uintptr_t>(cpu.get()));
			running_.store(true);
			ExitReason ended;
			do
				ended = cross::run(*guest.vcpu.engine,
					*guest.vcpu.memory, guest.generation, *cpu)
						.reason;
			while (ended == ExitReason::instruction_budget &&
				!stop_.load());
			reason_.store(static_cast<int>(ended));
		}
		/* What the thread had before goes back: a sanitizer's own signal
		 * stack is unmapped by address when the thread ends. */
		(void)sigaltstack(&previous, nullptr);
	}

	std::atomic<bool> running_{false};
	std::atomic<bool> stop_{false};
	std::atomic<int> reason_{-1};
	std::atomic<std::uintptr_t> cpu_address_{0};
	std::thread thread_;
};

/* ---- The decisions. ---- */

/* The stack the thread is given where the test edits the context. */
enum class Stack {
	as_it_is, /* the entry's own */
	zero,
	overflow, /* the last aligned address: sp + 0xa0 wraps */
	elsewhere, /* a mapped page that is not the entry's stack */
	above, /* above the frame of the entry */
	misaligned, /* the entry's, eight bytes up */
	just_below, /* within reach of the frame: the entry's, a little lower */
	beyond_reach, /* too far below the frame, with the CpuState where it
		       * would be read */
};

struct Plan final {
	std::uint32_t syndrome;
	Stack stack;
	/* Whether the thread goes on as it was when the handler did not take the
	 * context (its PC and SP restored), or stays on the native word. */
	bool go_on;
	/* Where in the blob the context is moved to: the offset of a word, or 0
	 * for the third of the six native sites. */
	std::size_t host;
	std::uintptr_t word;
	std::uintptr_t cpu_address;
};

Plan plan{};
std::atomic<int> injected{0};
std::atomic<bool> taken{false};
alignas(16) std::uint8_t elsewhere_page[0x2000];

[[nodiscard]] std::uintptr_t pc_of(const ucontext_t &context)
{
	return static_cast<std::uintptr_t>(
		arm_thread_state64_get_pc(context.uc_mcontext->__ss));
}

/* A signal handler of the test that runs in the entry: moves the context to a
 * native word with the syndrome and the stack of the plan, and calls the
 * handler the runtime put over SIGILL with it, as the kernel would have. */
void inject(int, siginfo_t *information, void *context)
{
	auto &interrupted = *static_cast<ucontext_t *>(context);
	auto &state = interrupted.uc_mcontext->__ss;
	const auto pc = pc_of(interrupted);
	if (injected.load() != 0 || !in_blob(pc))
		return;
	struct sigaction runtime {};
	if (sigaction(SIGILL, nullptr, &runtime) != 0 ||
		(runtime.sa_flags & SA_SIGINFO) == 0 ||
		runtime.sa_sigaction == note_only)
		return; /* the runtime's handler is not SIGILL's yet */
	const auto sp =
		static_cast<std::uintptr_t>(arm_thread_state64_get_sp(state));
	std::uintptr_t chosen = sp;
	switch (plan.stack) {
	case Stack::as_it_is:
		break;
	case Stack::zero:
		chosen = 0;
		break;
	case Stack::overflow:
		chosen = ~std::uintptr_t{15};
		break;
	case Stack::elsewhere:
		chosen = reinterpret_cast<std::uintptr_t>(elsewhere_page) + 0x1000;
		break;
	case Stack::above:
		chosen = sp + 0x4000;
		break;
	case Stack::misaligned:
		chosen = sp + 8;
		break;
	case Stack::just_below:
		chosen = sp - 16;
		break;
	case Stack::beyond_reach:
		/* Where the handler would find the CpuState of the entry, if it
		 * took this stack for the entry's. */
		chosen = sp - 0x1000;
		*reinterpret_cast<std::uint64_t *>(chosen + 0xa0) =
			plan.cpu_address;
		break;
	}
	arm_thread_state64_set_sp(state, chosen);
	arm_thread_state64_set_pc_fptr(state, signed_code(plan.word));
	interrupted.uc_mcontext->__es.__esr = plan.syndrome;
	runtime.sa_sigaction(SIGILL, information, context);
	const bool moved = pc_of(interrupted) != plan.word;
	taken.store(moved);
	if (moved || plan.go_on) {
		arm_thread_state64_set_sp(state, sp);
		if (!moved)
			arm_thread_state64_set_pc_fptr(state, signed_code(pc));
	}
	injected.store(1);
}

struct Injection final {
	unsigned noted;
	bool taken;
	int reason; /* -1: the guest did not end */
};

/* A guest in an entry, a context moved to the native word `site` with the
 * syndrome and stack of `wanted`, and the handler the runtime put over SIGILL
 * called with it. A handler that was SIGILL's before is the noting one. */
[[nodiscard]] Injection inject_once(const Image &image,
	const std::vector<Word> &sites, const uml::cpu::AotRelease &release,
	Plan wanted)
{
	const uml::testing::RuntimeTestRoute route;
	install_noting_handler();
	noted.store(0);
	require(aot::select(uml::cpu::AotSelection::on, &release));
	struct sigaction arm {};
	arm.sa_sigaction = inject;
	arm.sa_flags = SA_SIGINFO | SA_ONSTACK;
	sigemptyset(&arm.sa_mask);
	require(sigaction(SIGUSR1, &arm, nullptr) == 0);
	Worker worker{image};
	wanted.word = reinterpret_cast<std::uintptr_t>(uml_aot_blob) +
		(wanted.host != 0 ? wanted.host : sites[2].host);
	wanted.cpu_address = worker.cpu_address();
	plan = wanted;
	injected.store(0);
	taken.store(false);
	const auto deadline =
		std::chrono::steady_clock::now() + std::chrono::seconds{20};
	while (injected.load() == 0) {
		if (std::chrono::steady_clock::now() >= deadline)
			failed_in_the_child("the context was never moved");
		(void)pthread_kill(worker.handle(), SIGUSR1);
		std::this_thread::sleep_for(std::chrono::milliseconds{2});
	}
	/* A guest that was given its illegal instruction ends of itself; one that
	 * was not is still in its loop. */
	(void)worker.ended_within(wanted.go_on ? 1 : 20);
	const int reason = worker.reason();
	worker.stop();
	return {noted.load(), taken.load(), reason};
}

/* Runs `body` in a child, which has to end well. */
unsigned in_child_each(const char *what, unsigned count,
	const std::function<void(unsigned)> &body)
{
	for (unsigned index = 0; index < count; ++index) {
		const auto ended = in_a_child([&] { body(index); }, 60);
		if (!ended_well(ended))
			std::fprintf(stderr, "%s %u: %s %d%s\n", what, index,
				ended.signaled ? "signal" : "status", ended.value,
				ended.timed_out ? " (timed out)" : "");
		require(ended_well(ended), what);
	}
	return count;
}

/* An undefined instruction is the only syndrome the handler answers; the same
 * context with any other goes on to the handler before the runtime's, and the
 * thread, which still stands on the native word, then takes the real fault. */
unsigned syndromes(const Image &image, const std::vector<Word> &sites,
	const uml::cpu::AotRelease &release)
{
	struct Case final {
		std::uint32_t syndrome;
		bool answered;
	};
	static const Case cases[] = {
		{0x0200'0000, true}, /* an undefined instruction */
		{0x0000'0000, false}, /* a core that has taken nothing */
		{0x0200'0001, false}, /* class 0 with syndrome bits */
		{0x5600'0080, false}, /* a system call */
		{0x9200'000b, false}, /* a data abort */
		{0x07e0'0000, false}, /* a trapped WFI */
		{0x6230'0001, false}, /* a trapped MRS */
	};
	return in_child_each("a syndrome was answered wrongly",
		sizeof(cases) / sizeof(cases[0]), [&](unsigned index) {
			const auto &wanted = cases[index];
			const auto done = inject_once(image, sites, release,
				{wanted.syndrome, Stack::as_it_is, false, 0, 0, 0});
			if (done.reason != static_cast<int>(
						   ExitReason::illegal_instruction))
				failed_in_the_child(
					"the guest was not given its illegal "
					"instruction");
			if (done.taken != wanted.answered)
				failed_in_the_child(wanted.answered
						? "an undefined instruction was not taken"
						: "a syndrome that is not one was taken");
			/* Taken: the handler before the runtime's is not called. Not
			 * taken: it is, for the context the test made, and the real
			 * fault of the word is then taken. */
			if (done.noted != (wanted.answered ? 0U : 1U))
				failed_in_the_child(
					"the handler before the runtime's was called "
					"wrongly");
		});
}

/* The stack the handler reads from is an active entry's and no other: a
 * context at a native word with the undefined-instruction syndrome and any
 * other stack goes on, with no crash and no read of an address it was not
 * given. */
unsigned stacks(const Image &image, const std::vector<Word> &sites,
	const uml::cpu::AotRelease &release)
{
	static const Stack cases[] = {Stack::zero, Stack::overflow,
		Stack::elsewhere, Stack::above, Stack::misaligned,
		Stack::just_below, Stack::beyond_reach};
	return in_child_each("a stack was taken for an entry's",
		sizeof(cases) / sizeof(cases[0]), [&](unsigned index) {
			const auto done = inject_once(image, sites, release,
				{0x0200'0000, cases[index], true, 0, 0, 0});
			if (done.taken)
				failed_in_the_child("a stack that is not an entry's was "
						    "taken for one");
			if (done.noted != 1)
				failed_in_the_child("the handler before the runtime's "
						    "was not called");
			/* The guest is still in its loop. */
			if (done.reason >= 0 &&
				done.reason == static_cast<int>(
						       ExitReason::illegal_instruction))
				failed_in_the_child(
					"the guest was given an illegal instruction");
		});
}

/* A word with the bits the runtime takes for an I8MM form (the zero word in
 * this blob) that is not the first of a guest instruction's own is not the
 * guest's illegal instruction, whatever the syndrome and the stack say: it
 * goes on. The blob's words past its code are such words. */
unsigned off_a_site(const Image &image, const std::vector<Word> &sites,
	const uml::cpu::AotRelease &release)
{
	std::vector<std::size_t> found;
	aot::NativeSite site{};
	for (std::size_t at = blob_size() - 4; found.size() < 3 && at > 0; at -= 4)
		if (word_at(at) == 0 &&
			!aot::native_site(uml_aot_blob, blob_size(), at, site))
			found.push_back(at);
	require(found.size() == 3, "the blob has no zero words off its sites");
	return in_child_each("a word off the sites was answered", 3,
		[&](unsigned index) {
			const auto done = inject_once(image, sites, release,
				{0x0200'0000, Stack::as_it_is, true, found[index], 0, 0});
			if (done.taken)
				failed_in_the_child(
					"a word that is not a site was taken");
			if (done.noted != 1)
				failed_in_the_child(
					"the handler before the runtime's was not called");
		});
}

/* ---- The table of active entries. ---- */

/* More CpuStates enter, one after the other, than the table has slots: each
 * gives its slot back. */
void many_cpu_states(const Image &image, const uml::cpu::AotRelease &release)
{
	const uml::testing::RuntimeTestRoute route;
	require(signal(SIGILL, SIG_DFL) != SIG_ERR);
	require(aot::select(uml::cpu::AotSelection::on, &release));
	Guest guest{EngineKind::gadgets, image};
	std::vector<std::unique_ptr<CpuState>> states;
	for (unsigned round = 0; round < 6 * slots; ++round) {
		states.push_back(std::make_unique<CpuState>());
		if (!guest.illegal_at(round % words, *states.back()))
			failed_in_the_child("an entry was not given its illegal "
					    "instruction");
	}
	/* One executor, one thread after another (the pool lends an executor in
	 * turn): its slot goes with it. */
	for (unsigned thread = 0; thread < 3; ++thread) {
		bool illegal = false;
		std::thread carrier{[&] {
			CpuState cpu{};
			illegal = guest.illegal_at(thread % words, cpu);
		}};
		carrier.join();
		if (!illegal)
			failed_in_the_child("an executor lent to another thread was "
					    "not entered");
	}
	/* And one executor after the other, each of a thread. */
	for (unsigned thread = 0; thread < 3 * slots; ++thread) {
		bool illegal = false;
		std::thread carrier{[&] {
			Guest own{EngineKind::gadgets, image};
			CpuState cpu{};
			illegal = own.illegal_at(thread % words, cpu);
		}};
		carrier.join();
		if (!illegal)
			failed_in_the_child("a carrier's entry was not given its "
					    "illegal instruction");
	}
}

/* A jump out of an entry past the runtime leaves its frame held: the executor
 * is not entered again, and the frame goes with its binder. */
sigjmp_buf escape_to;
std::atomic<bool> escaped{false};

void escape(int, siginfo_t *, void *context)
{
	if (escaped.load() || !in_blob(pc_of(*static_cast<ucontext_t *>(context))))
		return;
	escaped.store(true);
	siglongjmp(escape_to, 1);
}

void a_leaked_frame_goes_with_its_binder(const Image &image,
	const uml::cpu::AotRelease &release)
{
	const uml::testing::RuntimeTestRoute route;
	require(signal(SIGILL, SIG_DFL) != SIG_ERR);
	require(aot::select(uml::cpu::AotSelection::on, &release));
	struct sigaction arm {};
	arm.sa_sigaction = escape;
	arm.sa_flags = SA_SIGINFO | SA_NODEFER;
	sigemptyset(&arm.sa_mask);
	require(sigaction(SIGUSR2, &arm, nullptr) == 0);
	{
		/* Before the guest: the jump leaves the engine with a pointer to
		 * it, which it writes through when it is destroyed. */
		CpuState cpu{};
		Guest guest{EngineKind::gadgets, image};
		fill(cpu, guest.generation);
		cpu.registers[0] = std::uint64_t{1} << 44;
		cpu.pc = bias + late_loop;
		const pthread_t self = pthread_self();
		std::atomic<bool> done{false};
		std::thread sender{[&] {
			while (!done.load() && !escaped.load()) {
				(void)pthread_kill(self, SIGUSR2);
				std::this_thread::sleep_for(std::chrono::milliseconds{2});
			}
		}};
		if (sigsetjmp(escape_to, 1) == 0)
			while (!escaped.load())
				(void)cross::run(*guest.vcpu.engine, *guest.vcpu.memory,
					guest.generation, cpu);
		done.store(true);
		sender.join();
		require(escaped.load(), "the entry was never left by a jump");
		/* Its executor is not entered again. */
		CpuState again{};
		if (guest.illegal_at(0, again))
			failed_in_the_child("an executor whose entry was left by a "
					    "jump was entered");
	}
	/* Every slot of the table is leased, by one executor each, and the one
	 * the leaked frame was in gives no trouble. */
	std::vector<std::unique_ptr<Guest>> guests;
	std::vector<CpuState> states(slots);
	for (unsigned index = 0; index < slots; ++index) {
		guests.push_back(std::make_unique<Guest>(EngineKind::gadgets, image));
		if (!guests.back()->illegal_at(index % words, states[index]))
			failed_in_the_child("a slot that was left held was not "
					    "freed with its binder");
	}
}

std::atomic<unsigned> holding{0};
std::atomic<bool> let_go{false};

/* A signal handler of the test that stays in the entry: the thread holds its
 * slot until it is let go. */
void hold(int, siginfo_t *, void *context)
{
	const auto pc = pc_of(*static_cast<ucontext_t *>(context));
	if (!in_blob(pc) || let_go.load())
		return;
	holding.fetch_add(1);
	while (!let_go.load())
		usleep(500);
}

/* Every slot is held by an entry that is running: a further entry is not made
 * (the engine runs the words, and nothing faults), and entries are made again once the slots are free. */
void full_table(const Image &image, const uml::cpu::AotRelease &release)
{
	const uml::testing::RuntimeTestRoute route;
	/* No handler that returns: an entry that faulted with no slot would end
	 * the process. */
	require(signal(SIGILL, SIG_DFL) != SIG_ERR);
	require(aot::select(uml::cpu::AotSelection::on, &release));
	struct sigaction arm {};
	arm.sa_sigaction = hold;
	arm.sa_flags = SA_SIGINFO;
	sigemptyset(&arm.sa_mask);
	require(sigaction(SIGUSR2, &arm, nullptr) == 0);
	holding.store(0);
	let_go.store(false);
	std::vector<std::unique_ptr<Worker>> carriers;
	for (unsigned index = 0; index < slots; ++index) {
		carriers.push_back(std::make_unique<Worker>(image));
		const auto deadline = std::chrono::steady_clock::now() +
			std::chrono::seconds{20};
		while (holding.load() <= index) {
			if (std::chrono::steady_clock::now() >= deadline)
				failed_in_the_child("an entry was never held");
			(void)pthread_kill(carriers.back()->handle(), SIGUSR2);
			std::this_thread::sleep_for(std::chrono::milliseconds{2});
		}
	}
	{
		Guest guest{EngineKind::gadgets, image};
		CpuState cpu{};
		for (unsigned index = 0; index < words; ++index) {
			(void)guest.reason_at(index, cpu);
			/* An entry that was made stops at the word, as the guest's
			 * illegal instruction. The engine that runs the code itself
			 * runs the word and goes on (the fixture ends in an
			 * instruction that is illegal for every host, further on). */
			if (cpu.pc == bias + first_word + 4 * index)
				failed_in_the_child(
					"an entry that found no slot was made");
		}
	}
	let_go.store(true);
	for (auto &carrier : carriers)
		carrier->stop();
	for (auto &carrier : carriers)
		if (carrier->reason() ==
			static_cast<int>(ExitReason::illegal_instruction))
			failed_in_the_child("a held entry ended as illegal");
	Guest guest{EngineKind::gadgets, image};
	CpuState cpu{};
	for (unsigned index = 0; index < words; ++index)
		if (!guest.illegal_at(index, cpu))
			failed_in_the_child(
				"an entry was not made once the slots were free");
}

} // namespace

int main(int argc, char **argv)
{
	require(argc == 3, "usage: <fixture library> <list of sites>");
	const auto image = load_library(argv[1]);
	const auto sites = read_words(argv[2]);
	require(sites.size() == words);
	for (unsigned index = 0; index < words; ++index) {
		require(sites[index].guest == first_word + 4 * index);
		require(word_at(sites[index].host) == 0);
	}
	const auto release = aot::embedded_release();
	require(release.has_value(), "the blob carries no release");

	std::printf("syndromes: %u cases, only an undefined instruction is the "
		    "guest's\n",
		syndromes(image, sites, *release));
	std::printf("stacks: %u cases, only an active entry's stack is read\n",
		stacks(image, sites, *release));
	std::printf("%u words off the sites with the bits of a native form go on\n",
		off_a_site(image, sites, *release));
	require(in_child_each("many CpuStates", 1,
			[&](unsigned) { many_cpu_states(image, *release); }) == 1);
	std::printf("%u CpuStates entered through one executor's slot, and %u "
		    "executors one after the other through %u slots\n",
		6 * slots + 3, 3 * slots, slots);
	require(in_child_each("a leaked frame", 1,
			[&](unsigned) {
				a_leaked_frame_goes_with_its_binder(image, *release);
			}) == 1);
	std::puts("a frame left held by a jump goes with its binder");
	require(in_child_each("a full table", 1,
			[&](unsigned) { full_table(image, *release); }) == 1);
	std::puts("a full table is not entered, and is again once it is free");
	std::puts("arm64 aot illegal entries tests passed");
}
