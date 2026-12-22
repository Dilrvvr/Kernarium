// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * The executor with the v2 backend, the default: which words it compiles and
 * which it hands to the legacy backend, and what a v2 block does in the cache
 * and in the arena. The executor with the legacy backend, a diagnostics
 * switch, is the same program run beside it: it compiles nothing with v2.
 */
#include "arm64_exclusive_retry.hpp"
#include "arm64_jit_gadget_reference.hpp"
#include "jit_exclusive_run_support.hpp"
#include "jit_test_support.hpp"
#include "runtime_test_route.hpp"
#include "cpu/arm64/jit/jit_cache.hpp"
#include "cpu/arm64/jit/jit_cache_geometry.hpp"
#include "cpu/arm64/jit/jit_executor.hpp"
#include "cpu/arm64/jit/jit_runtime_contract.hpp"
#include "cpu/arm64/jit/jit_test_api.hpp"
#include "cpu/engine.hpp"
#include "memory/static_guest_memory.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <optional>
#include <tuple>
#include <utility>
#include <vector>

using namespace uml::emulator::tests;

namespace {

namespace arm64 = uml::cpu::arm64;
using arm64::JitExecutor;
using arm64::JitExecutorDiagnosticsOptions;
using arm64::JitExecutorOptions;
using uml::memory::StaticGuestMemory;
using Event = uml::cpu::EngineEvent;

constexpr std::uint32_t add_x0_one = 0x9100'0400U;
constexpr std::uint32_t svc = 0xd400'0001U;
/* A word v2 does not lower: HLT, which the guest takes as an illegal
 * instruction at the word, and whose legacy block is the word alone. */
constexpr std::uint32_t unlowered = 0xd440'0000U;

[[nodiscard]] JitExecutor make_executor(std::size_t arena = 0)
{
	return JitExecutor{JitExecutorOptions{},
			   JitExecutorDiagnosticsOptions{.code_arena_size = arena}};
}

struct Run final {
	Event event{};
	std::size_t executed{};
};

[[nodiscard]] Run run_once(JitExecutor &executor, StaticGuestMemory &memory,
			   unsigned long generation, arm64::CpuState &cpu)
{
	require(executor.begin_execution(generation, cpu.pc));
	std::size_t executed = 0;
	const auto event = executor.run_block(cpu, memory, generation, executed);
	executor.end_execution();
	return {event, executed};
}

/* A program of guest words at the base of one mapped page. */
class Program final {
public:
	Program(unsigned long generation, std::uint64_t base,
		const std::vector<std::uint32_t> &words)
		: generation_{generation}, base_{base}, backing_{1},
		  mapping_{generation, base, backing_, 1}
	{
		for (std::size_t index = 0; index < words.size(); ++index)
			backing_.put32(index * 4, words[index]);
	}

	[[nodiscard]] std::uint64_t base() const noexcept { return base_; }
	[[nodiscard]] unsigned long generation() const noexcept
	{
		return generation_;
	}

private:
	unsigned long generation_;
	std::uint64_t base_;
	JitBacking backing_;
	JitMapping mapping_;
};

/* The catch-all reports the illegal PC after a successful prefix. */
void an_unlowered_word_exits_in_its_own_unit()
{
	Program program{7101, 0xa0'0000,
			{add_x0_one, 0x9100'0800U, unlowered, svc}};
	auto executor = make_executor();
	StaticGuestMemory memory;
	arm64::CpuState cpu{};
	cpu.pc = program.base();

	/* The first dispatch is a v2 unit of the two adds. */
	auto run = run_once(executor, memory, program.generation(), cpu);
	require(run.event == Event::continued && run.executed == 2);
	require(cpu.pc == program.base() + 8 && cpu.registers[0] == 3);
	auto diagnostics = executor.cache_validation_diagnostics();
	require(diagnostics.v2_units == 1 && diagnostics.v2_dispatches == 1);
	require(diagnostics.v2_guest_instructions == 2);
	require(diagnostics.dispatches == 1);

	/* HLT exits at its own PC. The guest resumes after it as a handler returns. */
	run = run_once(executor, memory, program.generation(), cpu);
	require(run.event == Event::illegal_instruction && run.executed == 0);
	require(cpu.pc == program.base() + 8);
	cpu.pc = program.base() + 12;
	diagnostics = executor.cache_validation_diagnostics();
	require(diagnostics.v2_units == 2 && diagnostics.v2_dispatches == 2);
	require(diagnostics.dispatches == 2);
	/* The SVC after it is v2's own unit. */
	run = run_once(executor, memory, program.generation(), cpu);
	require(run.event == Event::system_call && run.executed == 1);
	require(cpu.pc == program.base() + 16);
	diagnostics = executor.cache_validation_diagnostics();
	require(diagnostics.v2_units == 3 && diagnostics.v2_dispatches == 3);
	require(diagnostics.dispatches == 3);
	/* One translation for each unit. */
	require(diagnostics.translations == 3);

	/* All three are cached: the program again compiles nothing. */
	cpu = {};
	cpu.pc = program.base();
	run = run_once(executor, memory, program.generation(), cpu);
	run = run_once(executor, memory, program.generation(), cpu);
	require(run.event == Event::illegal_instruction);
	cpu.pc = program.base() + 12;
	run = run_once(executor, memory, program.generation(), cpu);
	require(run.event == Event::system_call && cpu.registers[0] == 3);
	diagnostics = executor.cache_validation_diagnostics();
	require(diagnostics.translations == 3 && diagnostics.v2_units == 3);
	/* The v2 units entered again from the cache: a dispatch, no unit. */
	require(diagnostics.v2_dispatches == 6);
	/* The cached illegal exit is also a v2 dispatch. */
	require(diagnostics.dispatches == 6);
}

/* An unlinked unit returns to the dispatcher at its branch. */
void an_unlinked_unit_returns_to_the_dispatcher_at_each_branch()
{
	Program program{7103, 0xa2'0000, {0x1400'0000U}};
	auto executor = make_executor();
	StaticGuestMemory memory;
	arm64::CpuState cpu{};
	cpu.pc = program.base();
	const auto run = run_once(executor, memory, program.generation(), cpu);
	require(run.event == Event::continued);
	require(cpu.pc == program.base());
	require(run.executed == 1);
}

/* A run of 64 instructions at a dispatch's start runs whole, and a longer one
 * in units of 64. */
void a_unit_of_64_instructions_runs_whole()
{
	std::vector<std::uint32_t> words(100, add_x0_one);
	words.push_back(svc);
	Program program{7104, 0xa3'0000, words};
	auto executor = make_executor();
	StaticGuestMemory memory;
	arm64::CpuState cpu{};
	cpu.pc = program.base();
	auto run = run_once(executor, memory, program.generation(), cpu);
	require(run.event == Event::continued && run.executed == 64);
	require(cpu.registers[0] == 64 && cpu.pc == program.base() + 256);
	/* The rest and the SVC that ends the program are the second unit, v2's
	 * own: nothing is handed over. */
	run = run_once(executor, memory, program.generation(), cpu);
	require(run.event == Event::system_call && run.executed == 37);
	require(cpu.registers[0] == 100 && cpu.pc == program.base() + 404);
	const auto diagnostics = executor.cache_validation_diagnostics();
	require(diagnostics.v2_units == 2 && diagnostics.v2_dispatches == 2);
	require(diagnostics.v2_guest_instructions == 101);
	/* The code each guest instruction took, a count and no claim: it stays
	 * a small multiple of one on a straight run of ALU words. */
	require(diagnostics.v2_words < 2 * diagnostics.v2_guest_instructions);
}

/* A code change reaches a v2 unit as it reaches a legacy block: its saved
 * words are compared, and the unit is compiled again. */
void a_changed_word_compiles_the_unit_again()
{
	constexpr unsigned long generation = 7105;
	constexpr std::uint64_t base = 0xa4'0000;
	JitBacking backing{1};
	backing.put32(0, add_x0_one);
	backing.put32(4, svc);
	JitMapping mapping{generation, base, backing, 1};
	auto executor = make_executor();
	StaticGuestMemory memory;
	arm64::CpuState cpu{};
	cpu.pc = base;
	auto run = run_once(executor, memory, generation, cpu);
	require(run.executed == 2 && cpu.registers[0] == 1);
	void *destination = nullptr;
	require(darwin_uml_static_vm_translate(
			generation, base, DARWIN_UML_STATIC_WRITE, &destination) ==
		DARWIN_UML_STATIC_TRANSLATED);
	const std::uint32_t changed = 0x9100'0800U; /* add x0, x0, #2 */
	std::memcpy(destination, &changed, sizeof(changed));
	darwin_uml_static_vm_invalidate_code(base);
	cpu = {};
	cpu.pc = base;
	run = run_once(executor, memory, generation, cpu);
	require(run.executed == 2 && cpu.registers[0] == 2);
	const auto diagnostics = executor.cache_validation_diagnostics();
	require(diagnostics.v2_units == 2);
	require(diagnostics.validation_mismatches == 1);
}

/* A unit that is warm in the cache is not entered by a dispatch that runs
 * one instruction: under a single step, or with a floating-point trap
 * enabled, the instruction is a unit of its own and the cached unit stays as
 * it was; once the state allows, the same unit is entered from the cache. */
void a_warm_unit_is_not_entered_under_a_step_or_a_trap()
{
	Program program{7110, 0xa9'0000, {add_x0_one, add_x0_one, svc}};
	auto executor = make_executor();
	StaticGuestMemory memory;
	arm64::CpuState cpu{};
	cpu.pc = program.base();
	auto run = run_once(executor, memory, program.generation(), cpu);
	require(run.event == Event::system_call && run.executed == 3);
	auto diagnostics = executor.cache_validation_diagnostics();
	require(diagnostics.v2_units == 1 && diagnostics.v2_dispatches == 1);

	/* A single step runs the first instruction alone. */
	executor.set_single_step(true);
	cpu = {};
	cpu.pc = program.base();
	run = run_once(executor, memory, program.generation(), cpu);
	require(run.event == Event::continued && run.executed == 1);
	require(cpu.registers[0] == 1 && cpu.pc == program.base() + 4);
	executor.set_single_step(false);
	diagnostics = executor.cache_validation_diagnostics();
	require(diagnostics.v2_units == 1 && diagnostics.v2_dispatches == 2);
	require(diagnostics.v2_single_units == 1);

	/* So does an enabled invalid-operation trap (FPCR.IOE). */
	cpu = {};
	cpu.pc = program.base();
	cpu.fp_loaded = true;
	cpu.fpcr = 0x100U;
	run = run_once(executor, memory, program.generation(), cpu);
	require(run.event == Event::continued && run.executed == 1);
	require(cpu.registers[0] == 1 && cpu.pc == program.base() + 4);
	diagnostics = executor.cache_validation_diagnostics();
	require(diagnostics.v2_units == 1 && diagnostics.v2_dispatches == 3);
	require(diagnostics.v2_single_units == 2);

	/* With neither, the warm unit is entered again from the cache. */
	cpu = {};
	cpu.pc = program.base();
	run = run_once(executor, memory, program.generation(), cpu);
	require(run.event == Event::system_call && run.executed == 3);
	require(cpu.registers[0] == 2 && cpu.pc == program.base() + 12);
	diagnostics = executor.cache_validation_diagnostics();
	require(diagnostics.v2_units == 1 && diagnostics.v2_dispatches == 4);
	require(diagnostics.v2_single_units == 2);
}

/* A unit that spans two guest pages is held to the words of both: a word on
 * its second page that changes compiles it again, and until then the unit is
 * entered from the cache. */
void a_unit_across_two_pages_is_compiled_again_when_its_second_page_changes()
{
	constexpr unsigned long generation = 7111;
	constexpr std::uint64_t base = 0xaa'0000;
	constexpr std::size_t page = DARWIN_UML_GUEST_PAGE_SIZE;
	JitBacking backing{2};
	/* The last two words of the first page, then two more and an SVC. */
	backing.put32(page - 8, add_x0_one);
	backing.put32(page - 4, add_x0_one);
	backing.put32(page, add_x0_one);
	backing.put32(page + 4, add_x0_one);
	backing.put32(page + 8, svc);
	JitMapping mapping{generation, base, backing, 2};
	auto executor = make_executor();
	StaticGuestMemory memory;
	const std::uint64_t start = base + page - 8;
	arm64::CpuState cpu{};
	cpu.pc = start;
	auto run = run_once(executor, memory, generation, cpu);
	require(run.event == Event::system_call && run.executed == 5);
	require(cpu.registers[0] == 4 && cpu.pc == base + page + 12);
	auto diagnostics = executor.cache_validation_diagnostics();
	require(diagnostics.v2_units == 1 && diagnostics.v2_guest_instructions == 5);

	/* Unchanged, the unit is served from the cache. */
	cpu = {};
	cpu.pc = start;
	run = run_once(executor, memory, generation, cpu);
	require(run.executed == 5 && cpu.registers[0] == 4);
	diagnostics = executor.cache_validation_diagnostics();
	require(diagnostics.v2_units == 1 && diagnostics.v2_dispatches == 2);

	/* A word of the second page changes: add x0, x0, #2. */
	void *destination = nullptr;
	require(darwin_uml_static_vm_translate(generation, base + page,
					       DARWIN_UML_STATIC_WRITE,
					       &destination) ==
		DARWIN_UML_STATIC_TRANSLATED);
	const std::uint32_t changed = 0x9100'0800U;
	std::memcpy(destination, &changed, sizeof(changed));
	darwin_uml_static_vm_invalidate_code(base + page);
	cpu = {};
	cpu.pc = start;
	run = run_once(executor, memory, generation, cpu);
	require(run.event == Event::system_call && run.executed == 5);
	require(cpu.registers[0] == 5 && cpu.pc == base + page + 12);
	diagnostics = executor.cache_validation_diagnostics();
	require(diagnostics.v2_units == 2 && diagnostics.v2_dispatches == 3);
	require(diagnostics.validation_mismatches == 1);
}

/* The illegal exit stays in v2 on cache hits, single steps and enabled FP traps. */
void illegal_exits_use_cached_and_single_v2_units()
{
	Program program{7112, 0xab'0000, {add_x0_one, unlowered, svc}};
	auto executor = make_executor();
	StaticGuestMemory memory;
	const auto at_illegal_word = [&] {
		arm64::CpuState cpu{};
		cpu.pc = program.base() + 4;
		const auto run =
			run_once(executor, memory, program.generation(), cpu);
		require(run.event == Event::illegal_instruction && run.executed == 0);
		return executor.cache_validation_diagnostics();
	};
	/* One translation serves the initial dispatch and both cache hits. */
	for (unsigned dispatch = 1; dispatch <= 3; ++dispatch) {
		const auto diagnostics = at_illegal_word();
		require(diagnostics.translations == 1 &&
			diagnostics.v2_dispatches == dispatch);
	}

	/* Stepped and transactional instruction entries use the single arena. */
	const auto alone = [&](bool step) {
		arm64::CpuState cpu{};
		cpu.pc = program.base() + 4;
		if (!step) {
			cpu.fp_loaded = true;
			cpu.fpcr = 0x100U;
		}
		executor.set_single_step(step);
		const auto run =
			run_once(executor, memory, program.generation(), cpu);
		executor.set_single_step(false);
		require(run.event == Event::illegal_instruction &&
			run.executed == 0);
	};
	alone(true);
	alone(true);
	alone(false);
	alone(false);
	const auto diagnostics = executor.cache_validation_diagnostics();
	require(diagnostics.v2_dispatches == 7 && diagnostics.v2_units == 1);
	require(diagnostics.v2_single_units == 4);
}

/* A reserved FP encoding exits without executing a floating-point
 * operation or retiring an instruction, including in a trap transaction. */
void an_illegal_fp_word_exits_in_a_v2_transaction()
{
	unsigned long generation = 7113;
	for (const auto word : {0x1ea0'2800U, 0x2e21'7800U}) {
		Program program{generation, 0xac'0000 + (generation - 7113) * 0x1'0000,
				{word, svc}};
		++generation;
		auto executor = make_executor();
		StaticGuestMemory memory;
		arm64::CpuState cpu{};
		cpu.pc = program.base();
		cpu.fp_loaded = true;
		cpu.fpcr = 0x100U;
		const auto run =
			run_once(executor, memory, program.generation(), cpu);
		require(run.event == Event::illegal_instruction &&
			run.executed == 0);
		const auto diagnostics = executor.cache_validation_diagnostics();
		require(diagnostics.v2_single_units == 1);
		require(diagnostics.v2_dispatches == 1 && diagnostics.v2_retired == 0);
	}
}

/* Code at the start of the first of three guest pages, and data on the two
 * after it: every 8 bytes of the data hold a value of their own. */
class World final {
public:
	static constexpr std::uint64_t page = DARWIN_UML_GUEST_PAGE_SIZE;
	static constexpr std::size_t data_bytes = 2 * page;

	World(unsigned long generation, std::uint64_t base,
	      const std::vector<std::uint32_t> &words)
		: generation_{generation}, base_{base}, backing_{3},
		  mapping_{generation, base, backing_, 3}
	{
		for (std::size_t index = 0; index < words.size(); ++index)
			backing_.put32(index * 4, words[index]);
		reset_data();
	}

	void reset_data()
	{
		for (std::size_t offset = page; offset < page + data_bytes;
		     offset += 8)
			backing_.put64(offset,
				       0x1111'0000'0000'0000ULL + offset);
	}
	[[nodiscard]] std::vector<std::uint64_t> data() const
	{
		std::vector<std::uint64_t> values;
		for (std::size_t offset = page; offset < page + data_bytes;
		     offset += 8)
			values.push_back(backing_.get64(offset));
		return values;
	}
	[[nodiscard]] unsigned long generation() const noexcept
	{
		return generation_;
	}
	[[nodiscard]] std::uint64_t base() const noexcept { return base_; }
	[[nodiscard]] JitBacking &backing() noexcept { return backing_; }

private:
	unsigned long generation_;
	std::uint64_t base_;
	JitBacking backing_;
	JitMapping mapping_;
};

constexpr std::uint64_t page_bytes = World::page;
/* The first 8 bytes of the data a word at `offset` holds. */
constexpr std::uint64_t data_value(std::uint64_t offset)
{
	return 0x1111'0000'0000'0000ULL + page_bytes + offset;
}

/* The state a program starts in, from the base it is mapped at. */
using Initial = std::function<arm64::CpuState(std::uint64_t)>;
using Pairs = std::vector<std::pair<unsigned, std::uint64_t>>;

/* Registers that hold a value, and registers that hold the base and an
 * offset (an address of the code or the data), and the flags. */
[[nodiscard]] Initial start(Pairs values = {}, Pairs addresses = {},
			    std::uint32_t nzcv = 0)
{
	return [=](std::uint64_t base) {
		arm64::CpuState cpu{};
		for (const auto &[index, value] : values)
			cpu.registers[index] = value;
		for (const auto &[index, offset] : addresses)
			cpu.registers[index] = base + offset;
		cpu.nzcv = nzcv;
		return cpu;
	};
}

/* What stepping a program left: each step's event, its retired count and the
 * state after it, then the guest's data and the executor's counts. */
struct Trace final {
	std::uint64_t base{};
	std::vector<Run> runs;
	std::vector<uml::cpu::FaultInfo> faults;
	std::vector<arm64::CpuState> states;
	std::vector<std::uint64_t> data;
	arm64::JitCacheValidationDiagnostics counts{};
};

[[nodiscard]] Trace step_program(World &world,
				 arm64::CpuState cpu, std::size_t steps)
{
	auto executor = make_executor();
	StaticGuestMemory memory;
	executor.set_single_step(true);
	cpu.pc = world.base();
	Trace trace;
	trace.base = world.base();
	require(executor.begin_execution(world.generation(), cpu.pc));
	for (std::size_t index = 0; index < steps; ++index) {
		std::size_t executed = 0;
		const auto event = executor.run_block(
			cpu, memory, world.generation(), executed);
		trace.runs.push_back({event, executed});
		trace.faults.push_back(event == Event::memory_fault ? uml::cpu::FaultInfo{
			.address = executor.fault_address(),
			.access = uml::memory::guest_access(executor.fault_access()),
			.alignment = executor.fault_alignment(),
		} : uml::cpu::FaultInfo{});
		auto state = cpu;
		state.access_fp_state();
		/* The JIT keeps guest FPSR live across internal dispatches. */
		if (cpu.gadget_fp_active) {
			std::uint64_t fpsr;
			asm volatile("mrs %0, fpsr" : "=r"(fpsr));
			state.fpsr = static_cast<std::uint32_t>(fpsr);
		}
		trace.states.push_back(state);
	}
	executor.end_execution();
	trace.data = world.data();
	trace.counts = executor.cache_validation_diagnostics();
	return trace;
}

[[nodiscard]] Trace stepped_against_gadgets(
	const std::vector<std::uint32_t> &words, const Initial &initial,
	std::size_t steps);

[[nodiscard]] Trace stepped_exclusives(
	const std::vector<std::uint32_t> &words, const Initial &initial,
	std::size_t steps)
{
	World world{v2_rows::next_generation++, 0xb0'0000U, words};
	const auto state = initial(world.base());
	const auto trace = step_program(world, state, steps);
	for (std::size_t index = 0; index < steps; ++index) {
		require(trace.runs[index].event == Event::continued);
		require(trace.runs[index].executed == 1U);
		require(trace.states[index].pc == world.base() + 4U * (index + 1U));
	}
	return trace;
}

/* A step of any word v2 lowers is a unit of its own, with the state and the
 * events of the legacy backend's single instruction. A branch to itself
 * stays at its PC, and a branch with link, an indirect branch, a return and
 * every test and compare branch go where the legacy backend's go, the
 * unlinked unit leaving by the dispatcher each time. */
void a_stepped_branch_matches_the_gadget_engine()
{
	using namespace a64;
	/* The PC after `steps` steps, as an offset from the base. */
	const auto expect = [](const std::vector<std::uint32_t> &words,
			       const Initial &initial, std::size_t steps,
			       std::uint64_t offset) {
		const auto trace =
			stepped_against_gadgets(words, initial, steps);
		require(trace.states.back().pc == trace.base + offset);
		require(trace.counts.v2_single_units == steps &&
			trace.counts.v2_dispatches == steps);
		require(trace.counts.v2_units == 0);
	};
	/* A branch to itself, and a branch with link to itself, stay put. */
	expect({branch(0)}, start(), 3, 0);
	expect({add_x0_one, branch(0)}, start(), 4, 4);
	expect({0x9400'0000U}, start(), 2, 0);
	/* The compare and test branches, to themselves: taken or not. */
	expect({compare_branch(true, false, 0, 0)}, start(), 3, 0);
	expect({compare_branch(true, false, 0, 0)}, start({{0, 7}}), 1, 4);
	expect({compare_branch(false, true, 0, 0)}, start({{0, 7}}), 3, 0);
	expect({compare_branch(false, true, 0, 0)}, start(), 1, 4);
	expect({test_branch(false, 0, 0, 0)}, start(), 3, 0);
	expect({test_branch(false, 0, 0, 0)}, start({{0, 1}}), 1, 4);
	expect({test_branch(true, 0, 3, 0)}, start({{0, 8}}), 2, 0);
	expect({branch_condition(eq, 0)}, start({}, {}, 0x4000'0000U), 3, 0);
	expect({branch_condition(eq, 0)}, start(), 1, 4);
	expect({branch_condition(ne, 0)}, start({}, {}, 0x4000'0000U), 1, 4);
	/* An indirect branch with link, a branch and a return. */
	expect({0xd63f'03c0U}, start({}, {{30, 16}}), 1, 16);
	expect({0xd63f'03c0U, 0xd63f'03c0U}, start({}, {{30, 4}}), 2, 4);
	expect({0xd61f'0020U}, start({}, {{1, 8}}), 1, 8);
	expect({ret}, start({}, {{30, 12}}), 1, 12);
	/* A branch with link forward. */
	expect({0x9400'0002U}, start(), 1, 8);
}

/* A stepped indirect branch is one unlinked unit that leaves for the
 * dispatcher: the dispatch at its target counts no miss and trains nothing.
 * The same branch run in a chain, which the control shows, misses once. */
void a_stepped_indirect_branch_leaves_no_miss_and_trains_nothing()
{
	const std::vector<std::uint32_t> words{0xd61f'0020U, add_x0_one,
					       add_x0_one,   add_x0_one,
					       add_x0_one,   svc};
	const auto run = [&](bool step) {
		World world{step ? 7130UL : 7131UL, 0xae'0000, words};
		auto executor = make_executor();
		StaticGuestMemory memory;
		arm64::CpuState cpu{};
		cpu.pc = world.base();
		cpu.registers[1] = world.base() + 16;
		require(executor.begin_execution(world.generation(), cpu.pc));
		std::size_t executed = 0;
		if (step) {
			executor.set_single_step(true);
			require(executor.run_block(cpu, memory, world.generation(),
						   executed) == Event::continued);
			require(executed == 1 && cpu.pc == world.base() + 16);
			executor.set_single_step(false);
			executed = 0;
		}
		/* The dispatches that follow, at the target of the branch. */
		std::size_t retired = 0;
		auto event = Event::continued;
		for (unsigned dispatch = 0;
		     event == Event::continued && dispatch < 4; ++dispatch) {
			event = executor.run_block(cpu, memory, world.generation(),
						   executed);
			retired += executed;
		}
		require(event == Event::system_call);
		require(retired == (step ? 2U : 3U));
		executor.end_execution();
		return executor.cache_validation_diagnostics();
	};
	const auto stepped = run(true);
	require(stepped.v2_single_units == 1 && stepped.v2_units == 1);
	require(stepped.v2_indirect_misses == 0 &&
		stepped.v2_indirect_trains == 0);
	const auto chained = run(false);
	require(chained.v2_single_units == 0 && chained.v2_units == 2);
	require(chained.v2_indirect_misses == 1);
}

[[nodiscard]] Trace stepped_against_gadgets(
	const std::vector<std::uint32_t> &words, const Initial &initial,
	std::size_t steps)
{
	World world{v2_rows::next_generation++, 0xb0'0000U, words};
	auto cpu = initial(world.base());
	const auto empty_monitor = cpu;
	const auto actual = step_program(world, cpu, steps);

	world.reset_data();
	cpu.pc = world.base();
	auto gadgets = uml::cpu::make_cpu_engine(uml::cpu::EngineKind::gadgets);
	StaticGuestMemory memory;
	for (std::size_t index = 0; index < steps; ++index) {
		const auto expected =
			v2_rows::run_gadget_reference(*gadgets, memory, world, cpu, true);
		const auto &state = actual.states[index];
		require(actual.runs[index].event == v2_rows::reference_event(expected.reason));
		require(actual.runs[index].executed == expected.retired_instructions);
		require(state.pc == cpu.pc && state.sp == cpu.sp && state.nzcv == cpu.nzcv);
		require(state.registers == cpu.registers);
		require(state.exclusive_address == empty_monitor.exclusive_address &&
			state.exclusive_size == empty_monitor.exclusive_size &&
			state.exclusive_key == empty_monitor.exclusive_key &&
			state.exclusive_value == empty_monitor.exclusive_value &&
			state.exclusive_value2 == empty_monitor.exclusive_value2 &&
			state.exclusive_version == empty_monitor.exclusive_version,
			"an ordinary stepped access changed the exclusive monitor");
		require(state.fpcr == cpu.fpcr && state.fpsr == cpu.fpsr);
		require(std::memcmp(&state.vectors, &cpu.vectors, sizeof(cpu.vectors)) == 0);
		if (expected.reason == uml::cpu::ExitReason::memory_fault) {
			const auto &fault = actual.faults[index];
			require(fault.address == expected.fault.address &&
				fault.access == expected.fault.access &&
				fault.alignment == expected.fault.alignment);
		}
	}
	require(actual.data == world.data());
	return actual;
}

/* A stepped refill resumes at its site. A crossing or a fault uses the
 * terminal path. The gadget engine supplies the state of each step. */
void stepped_accesses_match_gadget_data_and_faults()
{
	using namespace a64;
	const std::uint32_t str_x0_x1_8 = 0xf900'0420U;
	const std::uint32_t ldp_x2_x3_x1 = 0xa940'0c22U;
	const std::uint32_t stp_x2_x3_x1_16 = 0xa901'0c22U;
	/* A load that misses the TLB resumes at the stub. */
	auto trace = stepped_against_gadgets(
		{load_x(0, 1), load_x(4, 1)}, start({}, {{1, page_bytes + 64}}), 2);
	require(trace.states[0].registers[0] == data_value(64));
	require(trace.counts.v2_single_units == 2);
	require(trace.counts.v2_refills >= 1 && trace.counts.v2_terminals == 0);
	/* Stores and pairs. */
	trace = stepped_against_gadgets(
		{str_x0_x1_8, ldp_x2_x3_x1, stp_x2_x3_x1_16},
		start({{0, 0xfeed'beefU}}, {{1, page_bytes + 128}}), 3);
	require(trace.counts.v2_single_units == 3);
	/* A page crossing leaves through the terminal, and the helper finishes
	 * the access. */
	trace = stepped_against_gadgets(
		{load_x(0, 1)}, start({}, {{1, 2 * page_bytes - 4}}), 1);
	require(trace.counts.v2_terminals == 1 &&
		trace.states[0].registers[0] != 0);
	/* A fault is the guest's: the same event, nothing retired, the PC at the
	 * word. */
	trace = stepped_against_gadgets(
		{load_x(0, 1)}, start({}, {{1, 64 * page_bytes}}), 1);
	require(trace.runs[0].event == Event::memory_fault &&
		trace.runs[0].executed == 0);
	require(trace.states[0].pc == trace.base &&
		trace.counts.v2_single_units == 1);
}

void stepped_scalar_and_pair_accesses_have_fixed_results()
{
	World world{7240, 0xe8'0000U,
		    {0xf900'0420U,  // str x0, [x1, #8]
		     0xa940'0c22U,  // ldp x2, x3, [x1]
		     0xa901'0c22U}}; // stp x2, x3, [x1, #16]
	constexpr std::uint64_t written = 0xfeed'beefU;
	auto initial = start({{0, written}}, {{1, page_bytes + 128}})(world.base());
	const auto trace = step_program(world, initial, 3);
	for (std::size_t index = 0; index < trace.runs.size(); ++index) {
		require(trace.runs[index].event == Event::continued &&
			trace.runs[index].executed == 1 &&
			trace.states[index].pc == trace.base + 4U * (index + 1U));
	}
	require(trace.states[1].registers[2] == data_value(128) &&
		trace.states[1].registers[3] == written,
		"stepped load pair lost one of its values");
	require(trace.data[128 / 8] == data_value(128) &&
		trace.data[136 / 8] == written &&
		trace.data[144 / 8] == data_value(128) &&
		trace.data[152 / 8] == written &&
		trace.data[160 / 8] == data_value(160),
		"stepped stores wrote the wrong values or offsets");
	require(trace.counts.v2_single_units == 3);
}

/* An atomic that the unit leaves to the dispatcher runs through the helper
 * after the unit, as the legacy backend runs it, and the pair is the same as
 * the legacy backend's whether the store is the vCPU's own or not. */
void a_stepped_exclusive_pair_runs_through_the_dispatcher()
{
	using namespace a64;
	const std::uint32_t str_x5_x2 = 0xf900'0045U;
	/* ldxr x1,[x2]; stxr w3,x4,[x2]; ldaxr x6,[x2]; stlxr w7,x4,[x2] */
	auto trace = stepped_exclusives(
		{load_exclusive(3, false, 1, 2), store_exclusive(3, false, 3, 4, 2),
		 load_exclusive(3, true, 6, 2), store_exclusive(3, true, 7, 4, 2)},
		start({{4, 0xabcdU}}, {{2, page_bytes + 64}}), 4);
	require(trace.states[1].registers[3] == 0 &&
		trace.states[3].registers[7] == 0);
	require(trace.states[0].registers[1] == data_value(64));
	require(trace.counts.v2_single_units == 4);
	/* The vCPU's own plain store between the two. */
	trace = stepped_exclusives(
		{load_exclusive(3, false, 1, 2), str_x5_x2,
		 store_exclusive(3, false, 3, 4, 2)},
		start({{4, 0xabcdU}, {5, 0x77U}}, {{2, page_bytes + 64}}), 3);
	require(trace.counts.v2_single_units == 3);
	/* A store-exclusive with no load-exclusive fails. */
	trace = stepped_exclusives(
		{store_exclusive(3, false, 3, 4, 2)},
		start({{4, 0xabcdU}}, {{2, page_bytes + 64}}), 1);
	require(trace.states[0].registers[3] == 1);
}

/* FJCVTZS and the floating-point words run as units with the guest's
 * environment live, and leave the vectors and flags of the legacy backend's
 * single instruction. */
void a_stepped_floating_point_word_matches_the_gadget_engine()
{
	const std::uint32_t fjcvtzs_w0_d1 = 0x1e7e'0020U;
	const std::uint32_t fadd_d0_d0_d1 = 0x1e61'2800U;
	const std::uint32_t fmov_d2_d1 = 0x1e60'4022U;
	const auto trace = stepped_against_gadgets(
		{fjcvtzs_w0_d1, fadd_d0_d0_d1, fmov_d2_d1},
		[](std::uint64_t) {
			arm64::CpuState cpu{};
			cpu.fp_loaded = true;
			const double values[2] = {1.5, 2147483648.75};
			std::memcpy(cpu.vectors[0].bytes.data(), &values[0], 8);
			std::memcpy(cpu.vectors[1].bytes.data(), &values[1], 8);
			return cpu;
		},
		3);
	require(trace.counts.v2_single_units == 3);
	require(trace.states[0].registers[0] == 0x8000'0000U);
	require((trace.states[0].fpsr & 1U) != 0U);
}

/* A step of a store, while another vCPU holds a reservation, is a unit
 * tracked as the unit of a dispatch is: the store to the reserved granule
 * ends the reservation, and a store to another does not. */
void a_stepped_store_is_tracked_while_a_reservation_is_held()
{
	using namespace a64;
	constexpr std::uint64_t base = 0xb8'0000;
	constexpr std::uint64_t holder_code = 0x800;
	const std::uint64_t data = base + World::page;
	const std::uint32_t str_x0_x1 = 0xf900'0020U;
	const std::uint64_t granule = data + 0x200;
	for (const bool same_granule : {true, false}) {
		World world{7390U + (same_granule ? 0U : 1U), base,
			    {str_x0_x1}};
		/* The holder: another vCPU's reservation on the granule, and its
		 * store-exclusive for later. */
		auto &backing = world.backing();
		backing.put32(holder_code, load_exclusive(3, false, 3, 7));
		backing.put32(holder_code + 4, svc);
		backing.put32(holder_code + 8, store_exclusive(3, false, 5, 6, 7));
		backing.put32(holder_code + 12, svc);
		auto holder = make_executor();
		holder.set_single_step(true);
		StaticGuestMemory holder_memory;
		arm64::CpuState holder_cpu{};
		holder_cpu.pc = base + holder_code;
		holder_cpu.registers[6] = 0x5e5eU;
		holder_cpu.registers[7] = granule;
		require(holder.begin_execution(world.generation(), holder_cpu.pc));
		std::size_t executed = 0;
		require(holder.run_block(holder_cpu, holder_memory,
					 world.generation(),
					 executed) == Event::continued);
		require(executed == 1 && holder_cpu.exclusive_size == 8);

		/* The step of the store, from another vCPU. */
		auto executor = make_executor();
		executor.set_single_step(true);
		StaticGuestMemory memory;
		arm64::CpuState cpu{};
		cpu.pc = base;
		cpu.registers[0] = 0xdeadU;
		cpu.registers[1] = same_granule ? granule : granule + 256;
		require(executor.begin_execution(world.generation(), cpu.pc));
		require(executor.run_block(cpu, memory, world.generation(),
					   executed) == Event::continued);
		require(executed == 1 && cpu.pc == base + 4);
		executor.end_execution();
		const auto diagnostics = executor.cache_validation_diagnostics();
		require(diagnostics.v2_single_units == 1);
		require(diagnostics.v2_tracked_dispatches == 1);
		require(world.backing().get64(cpu.registers[1] - base) == 0xdeadU);

		/* The holder's store-exclusive fails after a store to its
		 * granule, and succeeds after a store elsewhere. */
		holder_cpu.pc = base + holder_code + 8;
		require(holder.run_block(holder_cpu, holder_memory,
					 world.generation(),
					 executed) == Event::continued);
		require(holder_cpu.registers[5] == (same_granule ? 1U : 0U));
		require(world.backing().get64(granule - base) ==
			(same_granule ? 0xdeadU : 0x5e5eU));
		holder.end_execution();
	}
	/* With no reservation held the store is no tracked unit. */
	World world{7392, base, {str_x0_x1}};
	auto executor = make_executor();
	executor.set_single_step(true);
	StaticGuestMemory memory;
	arm64::CpuState cpu{};
	cpu.pc = base;
	cpu.registers[1] = data + 64;
	require(executor.begin_execution(world.generation(), cpu.pc));
	std::size_t executed = 0;
	require(executor.run_block(cpu, memory, world.generation(), executed) ==
		Event::continued);
	executor.end_execution();
	const auto diagnostics = executor.cache_validation_diagnostics();
	require(diagnostics.v2_single_units == 1 &&
		diagnostics.v2_tracked_dispatches == 0);
}

/* Another vCPU that holds a reservation on a granule of a world's data and
 * has its store-exclusive ready: while it holds, every dispatch of the vCPU
 * under test is tracked. */
class Holder final {
public:
	static constexpr std::uint64_t code = 0x800;

	Holder(World &world, std::uint64_t base, std::uint64_t granule)
		: base_{base}, executor_{make_executor()}
	{
		auto &backing = world.backing();
		backing.put32(code, a64::load_exclusive(3, false, 3, 7));
		backing.put32(code + 4, svc);
		backing.put32(code + 8, a64::store_exclusive(3, false, 5, 6, 7));
		backing.put32(code + 12, svc);
		executor_.set_single_step(true);
		cpu_.registers[6] = 0x5e5eU;
		cpu_.registers[7] = granule;
		generation_ = world.generation();
		require(executor_.begin_execution(generation_, base + code));
	}
	Holder(const Holder &) = delete;
	Holder &operator=(const Holder &) = delete;
	~Holder() { executor_.end_execution(); }

	/* Takes the reservation. */
	void reserve()
	{
		cpu_.pc = base_ + code;
		step();
		require(cpu_.exclusive_size == 8);
	}
	/* Runs the store-exclusive: whether it stored. */
	[[nodiscard]] bool stores()
	{
		cpu_.pc = base_ + code + 8;
		step();
		return cpu_.registers[5] == 0;
	}

private:
	void step()
	{
		std::size_t executed = 0;
		require(executor_.run_block(cpu_, memory_, generation_, executed) ==
				Event::continued &&
			executed == 1);
	}

	std::uint64_t base_;
	unsigned long generation_{};
	JitExecutor executor_;
	StaticGuestMemory memory_;
	arm64::CpuState cpu_{};
};

void streaming_tracked_stores_publish_only_their_writes()
{
	const auto &host = uml::cpu::host_capabilities();
	if (!arm64::implements_sme(host) || host.sme_svl_bytes < 64U) {
		std::puts("streaming store publication skipped: requires SME and SVL >= 64");
		return;
	}
	constexpr std::uint64_t base = 0xba'0000U;
	constexpr std::uint64_t data = base + World::page;
	constexpr std::uint32_t st1b_z0_p0_x1 = 0xe400'e020U;
	constexpr std::uint32_t stp_q0_q1_x1 = 0xad00'0420U;
	for (unsigned test = 0; test < 3; ++test) {
		const bool sparse = test < 2;
		World world{7450U + test, base, {sparse ? st1b_z0_p0_x1 : stp_q0_q1_x1, svc}};
		auto executor = make_executor();
		StaticGuestMemory memory;
		arm64::CpuState cpu{};
		auto file = arm64::SmeRegisterFile::for_host(host);
		cpu.bind_sme_registers(file);
		const auto svl = file.svl();
		std::vector<std::byte> image(arm64::sme_storage_size(svl));
		auto *const values = image.data() + arm64::sme_z_offset(svl, 0);
		values[0] = values[32] = std::byte{0xaa};
		auto *const predicate = image.data() + arm64::sme_p_offset(svl, 0);
		predicate[0] = predicate[4] = std::byte{1};
		cpu.defer_sme_load(image.data(), arm64::svcr_sm, 0);
		cpu.pc = base;
		cpu.registers[1] = data;
		require(executor.begin_execution(world.generation(), cpu.pc));
		std::size_t executed = 0;
		/* Fill the write TLB before the peer takes its reservation. */
		require(executor.run_block(cpu, memory, world.generation(), executed) ==
			Event::system_call);
		require(executed == 2);
		Holder holder{world, base, data + (test == 1 ? 32U : 16U)};
		holder.reserve();
		cpu.pc = base;
		const auto before = executor.cache_validation_diagnostics();
		require(executor.run_block(cpu, memory, world.generation(), executed) ==
			(sparse ? Event::continued : Event::system_call));
		require(executed == (sparse ? 1U : 2U));
		const auto after = executor.cache_validation_diagnostics();
		require(after.v2_tracked_dispatches == before.v2_tracked_dispatches + 1U);
		require(after.v2_terminals == before.v2_terminals + (sparse ? 1U : 0U));
		require(holder.stores() == (test == 0));
		executor.end_execution();
	}
	std::puts("native streaming tracked stores: sparse hole preserved, active lanes and STP Q invalidate");
}

/* What the fused run of the row below, entered with no reservation held,
 * leaves for the row to look at: the instructions it retired, the vCPU it
 * ended in, every word of the guest's data, and how the executor entered it
 * and left it (the fused runs entered, the dispatches tracked and the
 * terminal exits taken, as they rose in this run). */
struct NoStatusRun final {
	std::size_t retired{};
	arm64::CpuState cpu;
	std::vector<std::uint64_t> data;
	std::uint64_t fused_entries{};
	std::uint64_t tracked_dispatches{};
	std::uint64_t terminals{};
};

/* What the run starts in and what it reads: the state, the data as the world
 * resets it, the word of the data at the address the pair uses, and where the
 * program is mapped. */
struct NoStatusModel final {
	arm64::CpuState start;
	std::vector<std::uint64_t> data;
	std::size_t word{};
	std::uint64_t base{};
};

/* The state the program ends in, whether or not its store was made: x0 raised,
 * the loaded word in x1, the pc after the system call, the monitor the run
 * ends, and everything else as it began. */
[[nodiscard]] arm64::CpuState no_status_end(const NoStatusModel &model)
{
	auto cpu = model.start;
	cpu.registers[0] = model.start.registers[0] + 1U;
	cpu.registers[1] = model.data[model.word];
	cpu.pc = model.base + 16U;
	cpu.exclusive_size = 0;
	cpu.exclusive_key = 0;
	return cpu;
}

[[nodiscard]] bool same_no_status_state(const arm64::CpuState &a, const arm64::CpuState &b)
{
	return a.registers == b.registers && a.sp == b.sp && a.pc == b.pc && a.nzcv == b.nzcv &&
	       a.fpcr == b.fpcr && a.fpsr == b.fpsr &&
	       std::memcmp(a.vectors.data(), b.vectors.data(), sizeof(a.vectors)) == 0 &&
	       a.exclusive_address == b.exclusive_address && a.exclusive_key == b.exclusive_key &&
	       a.exclusive_value == b.exclusive_value &&
	       a.exclusive_value2 == b.exclusive_value2 &&
	       a.exclusive_version == b.exclusive_version && a.exclusive_size == b.exclusive_size;
}

/* The store of a fused run may lose the host's monitor to an interrupt or a
 * preemption between the load and the store, as the architecture allows any
 * to; with no status to say so, the guest could not tell, and the run is the
 * one a store made is but for the memory, which is the data as it began. A
 * lost store is the run that retired the four instructions through the one
 * fused run, none tracked, in every register, flag, vector and field of the
 * monitor as a stored run leaves them, and with every word of the data as the
 * world reset it: any other result is not a loss, and is no run again. */
[[nodiscard]] bool a_lost_store_with_no_status(const NoStatusRun &run, const NoStatusModel &model)
{
	return run.retired == 4 && run.fused_entries == 1 && run.tracked_dispatches == 0 &&
	       run.terminals == 0 && same_no_status_state(run.cpu, no_status_end(model)) && run.data == model.data;
}

/* A store-exclusive whose status is the zero register cannot tell a store
 * made from one that failed, so a dispatch tracked for another vCPU's
 * reservation does not fuse it with its load: the store still lands, and
 * it ends that reservation if it is on the granule and not otherwise. With
 * no reservation held the same three words are one fused run, whose store
 * lands unless the host's monitor ended between its load and its store: the
 * run is run again for exactly that (a_lost_store_with_no_status), at most
 * exclusive_attempts times, and the run that is not must have stored. The
 * other two are the executor's own compare-and-swap, which only another
 * vCPU's store fails, and run once. */
void a_store_exclusive_with_no_status_is_not_fused_while_a_reservation_is_held()
{
	using namespace a64;
	constexpr std::uint64_t base = 0xba'0000;
	constexpr std::uint64_t warm_code = 0x100;
	const std::uint64_t granule = base + World::page + 0x200;
	/* ldxr x1,[x2]; add x0,x0,#1; stxr wzr,x4,[x2] */
	const std::vector<std::uint32_t> words{
		load_exclusive(3, false, 1, 2), add_x0_one,
		store_exclusive(3, false, 31, 4, 2), svc};
	const std::uint32_t str_x4_x2 = 0xf900'0044U;
	enum class Held { same_granule, other_granule, none };
	unsigned index = 0;
	for (const auto held : {Held::same_granule, Held::other_granule, Held::none}) {
		World world{7400U + index++, base, words};
		world.backing().put32(warm_code, str_x4_x2);
		world.backing().put32(warm_code + 4, svc);
		auto executor = make_executor();
		StaticGuestMemory memory;
		arm64::CpuState cpu{};
		for (unsigned reg = 0; reg < 31; ++reg)
			cpu.registers[reg] = 0x0101'0101'0000'0000ULL * (reg + 1U) + reg;
		cpu.registers[2] = held == Held::other_granule ? granule + 256 : granule;
		cpu.registers[4] = 0xfeedU;
		cpu.sp = 0x7fff'1234'5670ULL;
		cpu.nzcv = 0x6000'0000U;
		cpu.fpcr = 0x0100'0000U;
		cpu.fpsr = 0x10U;
		for (std::size_t vector = 0; vector < cpu.vectors.size(); ++vector)
			for (std::size_t byte = 0; byte < 16; ++byte)
				cpu.vectors[vector].bytes[byte] =
					static_cast<std::byte>(vector * 16U + byte + 1U);
		const auto start_state = cpu;
		const auto run = [&](std::uint64_t pc) {
			cpu.pc = pc;
			require(executor.begin_execution(world.generation(), pc));
			std::size_t retired = 0;
			auto event = Event::continued;
			for (unsigned dispatch = 0;
			     event == Event::continued && dispatch < 8; ++dispatch) {
				std::size_t executed = 0;
				event = executor.run_block(cpu, memory,
							   world.generation(), executed);
				retired += executed;
			}
			executor.end_execution();
			require(event == Event::system_call);
			return retired;
		};
		/* A store first, so that the TLB holds the page for writes and the
		 * run below is not cut by the refill of a first access. */
		require(run(base + warm_code) == 2);
		world.reset_data();
		if (held == Held::none) {
			const NoStatusModel model{start_state, world.data(),
						  (granule - base - World::page) / 8U, base};
			/* One run of the program from the state the row starts it in,
			 * with the data as the world resets it. */
			const auto attempt = [&] {
				world.reset_data();
				cpu = start_state;
				const auto before = executor.cache_validation_diagnostics();
				const auto retired = run(base);
				const auto after = executor.cache_validation_diagnostics();
				return NoStatusRun{retired, cpu, world.data(),
						   after.v2_exclusive_run_entries -
							   before.v2_exclusive_run_entries,
						   after.v2_tracked_dispatches -
							   before.v2_tracked_dispatches,
						   after.v2_terminals - before.v2_terminals};
			};
			const auto run_until_stored = run_exclusive(attempt, [&](const NoStatusRun &seen) {
				return a_lost_store_with_no_status(seen, model);
			});
			require(!run_until_stored.lost, "the store was lost in every attempt");
			const auto &seen = run_until_stored.result;
			require(seen.retired == 4);
			require(seen.data[model.word] == 0xfeedU);
			require(seen.fused_entries == 1 && seen.tracked_dispatches == 0 &&
				seen.terminals == 0);
			/* The state of a run that stored, and the data but for the one
			 * word as it began. */
			require(same_no_status_state(seen.cpu, no_status_end(model)));
			auto expected = model.data;
			expected[model.word] = 0xfeedU;
			require(seen.data == expected);
			continue;
		}
		const auto before = executor.cache_validation_diagnostics();
		std::optional<Holder> holder;
		holder.emplace(world, base, granule);
		holder->reserve();
		require(run(base) == 4);
		require(world.backing().get64(cpu.registers[2] - base) == 0xfeedU);
		require(holder->stores() == (held == Held::other_granule));
		const auto diagnostics = executor.cache_validation_diagnostics();
		require(diagnostics.v2_exclusive_run_entries - before.v2_exclusive_run_entries == 0U);
		require(diagnostics.v2_tracked_dispatches - before.v2_tracked_dispatches == 1U);
	}
}

/* What the row above runs again is a store that lost its monitor and nothing
 * else: for the run that stored, and every result that differs from a loss in
 * one observable (the retired count, how the run was entered and left, each of the
 * thirty-one registers, each vector, the pc, sp, flags, floating-point
 * control and status, each field of the monitor, and every word of the data),
 * are no loss and are run no more; a loss is run again at most
 * exclusive_attempts times. */
void the_run_with_no_status_is_run_again_for_a_lost_store_and_nothing_else()
{
	arm64::CpuState start{};
	for (unsigned reg = 0; reg < 31; ++reg)
		start.registers[reg] = 0x0101'0101'0000'0000ULL * (reg + 1U) + reg;
	start.sp = 0x7fff'1234'5670ULL;
	start.nzcv = 0x6000'0000U;
	start.fpcr = 0x0100'0000U;
	start.fpsr = 0x10U;
	for (std::size_t vector = 0; vector < start.vectors.size(); ++vector)
		for (std::size_t byte = 0; byte < 16; ++byte)
			start.vectors[vector].bytes[byte] =
				static_cast<std::byte>(vector * 16U + byte + 1U);
	constexpr std::uint64_t base = 0xba'0000;
	std::vector<std::uint64_t> data;
	for (std::size_t word = 0; word < 2 * World::page / 8; ++word)
		data.push_back(0x1111'0000'0000'0000ULL + World::page + 8U * word);
	const NoStatusModel model{start, data, 0x200U / 8U, base};
	const auto is_lost = [&](const NoStatusRun &seen) {
		return a_lost_store_with_no_status(seen, model);
	};
	const NoStatusRun lost{4, no_status_end(model), data, 1, 0, 0};
	require(is_lost(lost));
	/* The run that stored: the word written, the rest as it began. */
	auto stored = lost;
	stored.data[model.word] = 0xfeedU;
	require(!is_lost(stored));
	/* Each observable of a loss, taken alone to another value, is no loss and
	 * is the last run: it is not run again. */
	const auto other = [&](auto change) {
		auto seen = lost;
		change(seen);
		require(!is_lost(seen));
		unsigned runs = 0;
		const auto once = run_exclusive([&] { return ++runs == 1 ? seen : stored; }, is_lost);
		require(runs == 1 && once.attempts == 1 && !once.lost);
	};
	other([](NoStatusRun &seen) { seen.retired = 3; });
	other([](NoStatusRun &seen) { seen.retired = 5; });
	other([](NoStatusRun &seen) { seen.retired = 0; });
	other([](NoStatusRun &seen) { seen.fused_entries = 0; });
	other([](NoStatusRun &seen) { seen.fused_entries = 2; });
	other([](NoStatusRun &seen) { seen.tracked_dispatches = 1; });
	other([](NoStatusRun &seen) { seen.terminals = 1; });
	for (unsigned reg = 0; reg < 31; ++reg)
		other([&](NoStatusRun &seen) { seen.cpu.registers[reg] ^= 1U; });
	other([](NoStatusRun &seen) { seen.cpu.registers[0] = seen.cpu.registers[0] - 1U; });
	other([&](NoStatusRun &seen) { seen.cpu.registers[1] = start.registers[1]; });
	other([](NoStatusRun &seen) { seen.cpu.pc += 4U; });
	other([](NoStatusRun &seen) { seen.cpu.pc -= 4U; });
	other([&](NoStatusRun &seen) { seen.cpu.pc = base; });
	other([](NoStatusRun &seen) { ++seen.cpu.sp; });
	other([](NoStatusRun &seen) { seen.cpu.nzcv ^= 0x4000'0000U; });
	other([](NoStatusRun &seen) { seen.cpu.nzcv = 0; });
	other([](NoStatusRun &seen) { seen.cpu.fpcr ^= 1U; });
	other([](NoStatusRun &seen) { seen.cpu.fpsr ^= 1U; });
	for (std::size_t vector = 0; vector < lost.cpu.vectors.size(); ++vector) {
		other([&](NoStatusRun &seen) { seen.cpu.vectors[vector].bytes[0] ^= std::byte{1}; });
		other([&](NoStatusRun &seen) { seen.cpu.vectors[vector].bytes[15] ^= std::byte{1}; });
	}
	other([](NoStatusRun &seen) { ++seen.cpu.exclusive_address; });
	other([](NoStatusRun &seen) { seen.cpu.exclusive_address = 0; });
	other([](NoStatusRun &seen) { seen.cpu.exclusive_size = 8; });
	other([](NoStatusRun &seen) { seen.cpu.exclusive_key = 1; });
	other([](NoStatusRun &seen) { ++seen.cpu.exclusive_value; });
	other([](NoStatusRun &seen) { ++seen.cpu.exclusive_value2; });
	other([](NoStatusRun &seen) { ++seen.cpu.exclusive_version; });
	/* The data: the word at the address as a store leaves it (with the rest
	 * changed), written otherwise, and every other word changed. */
	other([&](NoStatusRun &seen) { seen.data[model.word] = 0; });
	other([&](NoStatusRun &seen) { ++seen.data[model.word]; });
	other([&](NoStatusRun &seen) { seen.data[model.word + 1U] = 0xfeedU; });
	other([](NoStatusRun &seen) { seen.data.pop_back(); });
	other([](NoStatusRun &seen) { seen.data.push_back(0); });
	auto word_changed = lost;
	for (std::size_t word = 0; word < word_changed.data.size(); ++word) {
		word_changed.data[word] ^= 1U;
		require(!is_lost(word_changed));
		word_changed.data[word] ^= 1U;
	}
	require(is_lost(word_changed));
	/* A loss is run again, and the run that stored ends it. */
	unsigned runs = 0;
	const auto retried = run_exclusive([&] { return ++runs < 3 ? lost : stored; }, is_lost);
	require(runs == 3 && retried.attempts == 3 && !retried.lost);
	/* A store that is lost in every run is run exclusive_attempts times and is
	 * still a loss. */
	runs = 0;
	const auto never = run_exclusive([&] { ++runs; return lost; }, is_lost);
	require(runs == exclusive_attempts && never.attempts == exclusive_attempts && never.lost);
}

/* A store that faults in the middle of a unit leaves the stores before it
 * made and drained, so that another vCPU's reservation on their granule
 * ends, and its own record is empty: a record left by an earlier run of the
 * unit is not its. */
void a_faulting_store_leaves_the_earlier_stores_drained_and_its_own_unrecorded()
{
	constexpr std::uint64_t base = 0xbc'0000;
	const std::uint64_t granule = base + World::page + 0x200;
	const std::uint64_t unmapped = base + 3 * World::page;
	const std::uint32_t str_x0_x1 = 0xf900'0020U;
	const std::uint32_t str_x0_x2 = 0xf900'0040U;
	World world{7410, base, {str_x0_x1, str_x0_x2, svc}};
	Holder holder{world, base, granule};
	auto executor = make_executor();
	StaticGuestMemory memory;
	const auto run = [&](std::uint64_t first, std::uint64_t second) {
		holder.reserve();
		arm64::CpuState cpu{};
		cpu.pc = base;
		cpu.registers[0] = 0xdeadU;
		cpu.registers[1] = first;
		cpu.registers[2] = second;
		require(executor.begin_execution(world.generation(), cpu.pc));
		std::size_t executed = 0;
		const auto event = executor.run_block(cpu, memory,
						      world.generation(), executed);
		executor.end_execution();
		return std::pair{event, executed};
	};
	/* The first store is to the granule and the second faults. */
	auto [event, executed] = run(granule, unmapped);
	require(event == Event::memory_fault && executed == 1);
	require(world.backing().get64(granule - base) == 0xdeadU);
	require(!holder.stores());
	/* A run that stores to the granule second leaves its record at the
	 * second index; the run after it, that faults at the second store,
	 * must not drain it. */
	std::tie(event, executed) = run(granule + 256, granule);
	require(event == Event::system_call && executed == 3);
	require(!holder.stores());
	std::tie(event, executed) = run(granule + 256, unmapped);
	require(event == Event::memory_fault && executed == 1);
	require(holder.stores());
}

/* A step of a branch to itself, between the exit of a unit at a link site
 * and the dispatch at its target, leaves nothing for that dispatch to link:
 * the same two dispatches with no step make the link. */
void a_step_between_an_exit_and_its_target_makes_no_link()
{
	constexpr std::uint64_t base = 0xaf'0000;
	/* b to the start of the next page, from the second word. */
	const std::uint32_t branch_next_page =
		0x1400'0000U | ((World::page - 4) / 4);
	const std::uint32_t branch_here = 0x1400'0000U;
	for (const bool step : {false, true}) {
		World world{step ? 7141UL : 7140UL, base,
			    {add_x0_one, branch_next_page}};
		world.backing().put32(World::page, branch_here);
		auto executor = make_executor();
		StaticGuestMemory memory;
		arm64::CpuState cpu{};
		cpu.pc = base;
		require(executor.begin_execution(world.generation(), cpu.pc));
		std::size_t executed = 0;
		/* The unit leaves at the link site of its branch. */
		require(executor.run_block(cpu, memory, world.generation(),
					   executed) == Event::continued);
		require(executed == 2 && cpu.pc == base + World::page);
		if (step) {
			executor.set_single_step(true);
			require(executor.run_block(cpu, memory, world.generation(),
						   executed) == Event::continued);
			require(executed == 1 && cpu.pc == base + World::page);
			executor.set_single_step(false);
		}
		/* The dispatch at the target. */
		require(executor.run_block(cpu, memory, world.generation(),
					   executed) == Event::continued);
		executor.end_execution();
		const auto diagnostics = executor.cache_validation_diagnostics();
		require(diagnostics.v2_single_units == (step ? 1U : 0U));
		require(diagnostics.v2_links_made == (step ? 0U : 1U));
	}
}

/* A full arena is recycled for a v2 unit as for a legacy block, and the units
 * after the reset leave through the thunk copy that the reset wrote again. */
void a_full_arena_resets_and_the_next_units_run()
{
	constexpr std::size_t units = 600;
	std::vector<std::uint32_t> words;
	/* Each unit: an add and a branch to the next, so a unit apiece. */
	for (std::size_t index = 0; index < units; ++index) {
		words.push_back(add_x0_one);
		words.push_back(0x1400'0001U);
	}
	words.push_back(svc);
	/* The words fill two pages. */
	constexpr std::size_t pages = 2;
	JitBacking backing{pages};
	for (std::size_t index = 0; index < words.size(); ++index)
		backing.put32(index * 4, words[index]);
	constexpr unsigned long generation = 7106;
	constexpr std::uint64_t base = 0xa5'0000;
	JitMapping mapping{generation, base, backing, pages};
	auto executor = make_executor(16 * 1024);
	StaticGuestMemory memory;
	arm64::CpuState cpu{};
	cpu.pc = base;
	std::size_t dispatches = 0;
	Event event = Event::continued;
	while (event == Event::continued && dispatches < 4 * units) {
		++dispatches;
		event = run_once(executor, memory, generation, cpu).event;
	}
	require(event == Event::system_call);
	require(cpu.registers[0] == units);
	const auto diagnostics = executor.cache_validation_diagnostics();
	require(diagnostics.v2_units >= units);
	require(diagnostics.arena_resets >= 1);
}

} // namespace

int main()
{
	const uml::testing::RuntimeTestRoute runtime_route;
	require(arm64::set_jit_cache_budget(256U * 1024U * 1024U, 2));
	require(jit_available() == 1);
	an_unlowered_word_exits_in_its_own_unit();
	an_unlinked_unit_returns_to_the_dispatcher_at_each_branch();
	a_unit_of_64_instructions_runs_whole();
	a_changed_word_compiles_the_unit_again();
	a_warm_unit_is_not_entered_under_a_step_or_a_trap();
	a_unit_across_two_pages_is_compiled_again_when_its_second_page_changes();
	illegal_exits_use_cached_and_single_v2_units();
	an_illegal_fp_word_exits_in_a_v2_transaction();
	a_stepped_branch_matches_the_gadget_engine();
	a_stepped_indirect_branch_leaves_no_miss_and_trains_nothing();
	stepped_scalar_and_pair_accesses_have_fixed_results();
	stepped_accesses_match_gadget_data_and_faults();
	a_stepped_exclusive_pair_runs_through_the_dispatcher();
	a_stepped_floating_point_word_matches_the_gadget_engine();
	a_stepped_store_is_tracked_while_a_reservation_is_held();
	streaming_tracked_stores_publish_only_their_writes();
	a_store_exclusive_with_no_status_is_not_fused_while_a_reservation_is_held();
	the_run_with_no_status_is_run_again_for_a_lost_store_and_nothing_else();
	a_faulting_store_leaves_the_earlier_stores_drained_and_its_own_unrecorded();
	a_step_between_an_exit_and_its_target_makes_no_link();
	a_full_arena_resets_and_the_next_units_run();
	return 0;
}
