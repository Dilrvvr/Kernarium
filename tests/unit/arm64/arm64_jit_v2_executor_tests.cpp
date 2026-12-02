// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * The executor with the v2 backend, the default: which words it compiles and
 * which it hands to the legacy backend, and what a v2 block does in the cache
 * and in the arena. The executor with the legacy backend, a diagnostics
 * switch, is the same program run beside it: it compiles nothing with v2.
 */
#include "jit_test_support.hpp"
#include "runtime_test_route.hpp"
#include "cpu/arm64/jit/jit_cache.hpp"
#include "cpu/arm64/jit/jit_cache_geometry.hpp"
#include "cpu/arm64/jit/jit_executor.hpp"
#include "cpu/arm64/jit/jit_runtime_contract.hpp"
#include "cpu/arm64/jit/jit_test_api.hpp"
#include "cpu/engine.hpp"
#include "memory/static_guest_memory.hpp"

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <vector>

using namespace uml::emulator::tests;

namespace {

namespace arm64 = uml::cpu::arm64;
using arm64::JitExecutor;
using arm64::JitExecutorDiagnosticsOptions;
using arm64::JitExecutorOptions;
using uml::cpu::JitBackend;
using uml::memory::StaticGuestMemory;
using Event = uml::cpu::EngineEvent;

constexpr std::uint32_t add_x0_one = 0x9100'0400U;
constexpr std::uint32_t svc = 0xd400'0001U;

[[nodiscard]] JitExecutor make_executor(JitBackend backend,
					std::size_t arena = 0)
{
	return JitExecutor{JitExecutorOptions{.jit_backend = backend},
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

/* A unit runs the words it lowers and leaves at the first it does not, where
 * the legacy backend compiles the rest of the run. */
void a_word_v2_does_not_lower_is_handed_to_the_legacy_backend()
{
	Program program{7101, 0xa0'0000,
			{add_x0_one, 0x9100'0800U, svc, add_x0_one}};
	auto executor = make_executor(JitBackend::v2);
	StaticGuestMemory memory;
	arm64::CpuState cpu{};
	cpu.pc = program.base();

	/* The first dispatch is a v2 unit of the two adds. */
	auto run = run_once(executor, memory, program.generation(), cpu);
	require(run.event == Event::continued && run.executed == 2);
	require(cpu.pc == program.base() + 8 && cpu.registers[0] == 3);
	auto diagnostics = executor.cache_validation_diagnostics();
	require(diagnostics.v2_units == 1 && diagnostics.v2_dispatches == 1);
	require(diagnostics.v2_handoffs_zero_length == 0);
	require(diagnostics.v2_guest_instructions == 2);
	require(diagnostics.dispatches == 1);

	/* The SVC is no word of v2: its PC is the legacy backend's, whose block
	 * is the SVC alone (the instruction after it ends no unit of its own). */
	run = run_once(executor, memory, program.generation(), cpu);
	require(run.event == Event::system_call && run.executed == 1);
	require(cpu.pc == program.base() + 12);
	diagnostics = executor.cache_validation_diagnostics();
	require(diagnostics.v2_units == 1 && diagnostics.v2_dispatches == 1);
	require(diagnostics.v2_handoffs_zero_length == 1);
	require(diagnostics.dispatches == 2);
	/* One translation for each backend's block. */
	require(diagnostics.translations == 2);

	/* Both blocks are cached: the program again compiles nothing. */
	cpu = {};
	cpu.pc = program.base();
	run = run_once(executor, memory, program.generation(), cpu);
	run = run_once(executor, memory, program.generation(), cpu);
	require(run.event == Event::system_call && cpu.registers[0] == 3);
	diagnostics = executor.cache_validation_diagnostics();
	require(diagnostics.translations == 2 && diagnostics.v2_units == 1);
	/* The v2 unit entered again from the cache: a dispatch, no unit. */
	require(diagnostics.v2_dispatches == 2);
	/* The SVC's legacy block hit from the cache: counted again, as cached;
	 * the zero-length count is the miss that made the block. */
	require(diagnostics.v2_handoffs_zero_length == 1 &&
		diagnostics.v2_handoffs_cached == 1);
	require(diagnostics.dispatches == 4);
}

/* Which backend an executor translates with is what it runs: the legacy
 * block is the three words, whose SVC ends the run, and a v2 unit is the two
 * adds. The default is v2; the variable selects the legacy backend, which
 * compiles nothing with v2, for an executor made while it is set. */
[[nodiscard]] JitBackend backend_that_ran(JitExecutor &executor,
					  unsigned long generation,
					  std::uint64_t base)
{
	Program program{generation, base, {add_x0_one, add_x0_one, svc}};
	StaticGuestMemory memory;
	arm64::CpuState cpu{};
	cpu.pc = program.base();
	const auto run = run_once(executor, memory, program.generation(), cpu);
	const auto diagnostics = executor.cache_validation_diagnostics();
	if (run.event == Event::system_call) {
		require(run.executed == 3 && cpu.registers[0] == 2);
		require(diagnostics.v2_units == 0 && diagnostics.v2_dispatches == 0 &&
			diagnostics.v2_handoffs_zero_length == 0 &&
			diagnostics.v2_words == 0);
		require(diagnostics.translations == 1);
		return JitBackend::legacy;
	}
	require(run.event == Event::continued && run.executed == 2);
	require(cpu.registers[0] == 2 && diagnostics.v2_units == 1 &&
		diagnostics.v2_dispatches == 1);
	return JitBackend::v2;
}

void the_default_backend_is_v2()
{
	constexpr const char *variable = "DARWIN_UML_A64_JIT_BACKEND";
	require(::unsetenv(variable) == 0);
	{
		JitExecutor executor{JitExecutorOptions{},
				     JitExecutorDiagnosticsOptions{}};
		require(backend_that_ran(executor, 7102, 0xa1'0000) ==
			JitBackend::v2);
	}
	{
		JitExecutor executor{JitExecutorOptions{.jit_backend = JitBackend::v2},
				     JitExecutorDiagnosticsOptions{}};
		require(backend_that_ran(executor, 7107, 0xa6'0000) ==
			JitBackend::v2);
	}
	{
		JitExecutor executor{
			JitExecutorOptions{.jit_backend = JitBackend::legacy},
			JitExecutorDiagnosticsOptions{}};
		require(backend_that_ran(executor, 7108, 0xa7'0000) ==
			JitBackend::legacy);
	}
	/* A configuration made under the variable carries it into the executor:
	 * the diagnostics switch runs the legacy backend, and so does any word
	 * that is not `v2`. */
	for (const char *word : {"legacy", "bogus"}) {
		require(::setenv(variable, word, 1) == 0);
		JitExecutor executor{JitExecutorOptions{},
				     JitExecutorDiagnosticsOptions{}};
		require(backend_that_ran(executor, 7109, 0xa8'0000) ==
			JitBackend::legacy);
	}
	require(::setenv(variable, "v2", 1) == 0);
	{
		JitExecutor executor{JitExecutorOptions{},
				     JitExecutorDiagnosticsOptions{}};
		require(backend_that_ran(executor, 7110, 0xa9'0000) ==
			JitBackend::v2);
	}
	require(::unsetenv(variable) == 0);
}

/* A v2 unit is unlinked: a branch to itself returns to the dispatcher after
 * one instruction, where a legacy block chains to its dispatch's limit. */
void an_unlinked_unit_returns_to_the_dispatcher_at_each_branch()
{
	Program program{7103, 0xa2'0000, {0x1400'0000U}};
	for (const auto backend : {JitBackend::v2, JitBackend::legacy}) {
		auto executor = make_executor(backend);
		StaticGuestMemory memory;
		arm64::CpuState cpu{};
		cpu.pc = program.base();
		const auto run = run_once(executor, memory, program.generation(), cpu);
		require(run.event == Event::continued);
		require(cpu.pc == program.base());
		if (backend == JitBackend::v2)
			require(run.executed == 1);
		else
			require(run.executed ==
				::uml::cpu::arm64::jit::testing::link_chain_instruction_limit());
	}
}

/* A run of 64 instructions at a dispatch's start runs whole, and a longer one
 * in units of 64. */
void a_unit_of_64_instructions_runs_whole()
{
	std::vector<std::uint32_t> words(100, add_x0_one);
	words.push_back(svc);
	Program program{7104, 0xa3'0000, words};
	auto executor = make_executor(JitBackend::v2);
	StaticGuestMemory memory;
	arm64::CpuState cpu{};
	cpu.pc = program.base();
	auto run = run_once(executor, memory, program.generation(), cpu);
	require(run.event == Event::continued && run.executed == 64);
	require(cpu.registers[0] == 64 && cpu.pc == program.base() + 256);
	run = run_once(executor, memory, program.generation(), cpu);
	require(run.event == Event::continued && run.executed == 36);
	require(cpu.registers[0] == 100 && cpu.pc == program.base() + 400);
	run = run_once(executor, memory, program.generation(), cpu);
	require(run.event == Event::system_call && run.executed == 1);
	const auto diagnostics = executor.cache_validation_diagnostics();
	require(diagnostics.v2_units == 2 && diagnostics.v2_dispatches == 2);
	require(diagnostics.v2_handoffs_zero_length == 1);
	require(diagnostics.v2_guest_instructions == 100);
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
	auto executor = make_executor(JitBackend::v2);
	StaticGuestMemory memory;
	arm64::CpuState cpu{};
	cpu.pc = base;
	auto run = run_once(executor, memory, generation, cpu);
	require(run.executed == 1 && cpu.registers[0] == 1);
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
	require(run.executed == 1 && cpu.registers[0] == 2);
	const auto diagnostics = executor.cache_validation_diagnostics();
	require(diagnostics.v2_units == 2);
	require(diagnostics.validation_mismatches == 1);
}

/* A unit that is warm in the cache is not entered by a dispatch the legacy
 * backend owns: under a single step, or with a floating-point trap enabled,
 * the one instruction runs on the legacy path and the unit stays as it was;
 * once the state allows, the same unit is entered from the cache. */
void a_warm_unit_is_not_entered_under_a_step_or_a_trap()
{
	Program program{7110, 0xa9'0000, {add_x0_one, add_x0_one, svc}};
	auto executor = make_executor(JitBackend::v2);
	StaticGuestMemory memory;
	arm64::CpuState cpu{};
	cpu.pc = program.base();
	auto run = run_once(executor, memory, program.generation(), cpu);
	require(run.event == Event::continued && run.executed == 2);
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
	require(diagnostics.v2_units == 1 && diagnostics.v2_dispatches == 1);
	require(diagnostics.v2_handoffs_step == 1 &&
		diagnostics.v2_handoffs_trap == 0);

	/* So does an enabled invalid-operation trap (FPCR.IOE). */
	cpu = {};
	cpu.pc = program.base();
	cpu.fp_loaded = true;
	cpu.fpcr = 0x100U;
	run = run_once(executor, memory, program.generation(), cpu);
	require(run.event == Event::continued && run.executed == 1);
	require(cpu.registers[0] == 1 && cpu.pc == program.base() + 4);
	diagnostics = executor.cache_validation_diagnostics();
	require(diagnostics.v2_units == 1 && diagnostics.v2_dispatches == 1);
	require(diagnostics.v2_handoffs_step == 1 &&
		diagnostics.v2_handoffs_trap == 1);

	/* With neither, the warm unit is entered again from the cache. */
	cpu = {};
	cpu.pc = program.base();
	run = run_once(executor, memory, program.generation(), cpu);
	require(run.event == Event::continued && run.executed == 2);
	require(cpu.registers[0] == 2 && cpu.pc == program.base() + 8);
	diagnostics = executor.cache_validation_diagnostics();
	require(diagnostics.v2_units == 1 && diagnostics.v2_dispatches == 2);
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
	auto executor = make_executor(JitBackend::v2);
	StaticGuestMemory memory;
	const std::uint64_t start = base + page - 8;
	arm64::CpuState cpu{};
	cpu.pc = start;
	auto run = run_once(executor, memory, generation, cpu);
	require(run.event == Event::continued && run.executed == 4);
	require(cpu.registers[0] == 4 && cpu.pc == base + page + 8);
	auto diagnostics = executor.cache_validation_diagnostics();
	require(diagnostics.v2_units == 1 && diagnostics.v2_guest_instructions == 4);

	/* Unchanged, the unit is served from the cache. */
	cpu = {};
	cpu.pc = start;
	run = run_once(executor, memory, generation, cpu);
	require(run.executed == 4 && cpu.registers[0] == 4);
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
	require(run.event == Event::continued && run.executed == 4);
	require(cpu.registers[0] == 5 && cpu.pc == base + page + 8);
	diagnostics = executor.cache_validation_diagnostics();
	require(diagnostics.v2_units == 2 && diagnostics.v2_dispatches == 3);
	require(diagnostics.validation_mismatches == 1);
}

/* Every dispatch a v2 executor hands to the legacy backend is counted, a
 * warm one too: a PC whose first dispatch was a counted handoff is counted
 * again when its legacy block is hit from the cache. Which reason this row
 * stands for: a first word v2 does not lower (zero length) is the one
 * produced here, and a unit that is refused or not placed leaves the same
 * kind of legacy block, counted the same way (the miss under its own reason,
 * each hit as cached, as the block does not record which made it). A single
 * step and an enabled floating-point trap never look the PC up, so each
 * dispatch counts under its own reason, which is checked twice below. A
 * guest in an SME mode is counted before the lookup too, so a cached
 * translation of it counts as a miss does; that needs SME hardware, and the
 * corpus lane runs it on a host that has it. */
void a_warm_legacy_hit_is_counted_again()
{
	Program program{7112, 0xab'0000, {add_x0_one, svc}};
	auto executor = make_executor(JitBackend::v2);
	StaticGuestMemory memory;
	const auto at_svc = [&] {
		arm64::CpuState cpu{};
		cpu.pc = program.base() + 4;
		const auto run =
			run_once(executor, memory, program.generation(), cpu);
		require(run.event == Event::system_call && run.executed == 1);
		return executor.cache_validation_diagnostics();
	};
	/* The first dispatch at the SVC is a miss: zero length, once. */
	auto diagnostics = at_svc();
	require(diagnostics.v2_handoffs_zero_length == 1 &&
		diagnostics.v2_handoffs_cached == 0);
	require(diagnostics.translations == 1);
	/* The next two hit the legacy block, which is no new translation. */
	diagnostics = at_svc();
	require(diagnostics.v2_handoffs_zero_length == 1 &&
		diagnostics.v2_handoffs_cached == 1);
	diagnostics = at_svc();
	require(diagnostics.v2_handoffs_zero_length == 1 &&
		diagnostics.v2_handoffs_cached == 2);
	require(diagnostics.translations == 1 && diagnostics.v2_dispatches == 0);

	/* A single step and an enabled trap count at each dispatch. */
	const auto alone = [&](bool step) {
		arm64::CpuState cpu{};
		cpu.pc = program.base();
		if (!step) {
			cpu.fp_loaded = true;
			cpu.fpcr = 0x100U;
		}
		executor.set_single_step(step);
		const auto run =
			run_once(executor, memory, program.generation(), cpu);
		executor.set_single_step(false);
		require(run.event == Event::continued && run.executed == 1);
	};
	alone(true);
	alone(true);
	alone(false);
	alone(false);
	diagnostics = executor.cache_validation_diagnostics();
	require(diagnostics.v2_handoffs_step == 2 &&
		diagnostics.v2_handoffs_trap == 2);
	require(diagnostics.v2_handoffs_zero_length == 1 &&
		diagnostics.v2_handoffs_cached == 2);
	require(diagnostics.v2_dispatches == 0 && diagnostics.v2_units == 0);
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
	auto executor = make_executor(JitBackend::v2, 16 * 1024);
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
	a_word_v2_does_not_lower_is_handed_to_the_legacy_backend();
	the_default_backend_is_v2();
	an_unlinked_unit_returns_to_the_dispatcher_at_each_branch();
	a_unit_of_64_instructions_runs_whole();
	a_changed_word_compiles_the_unit_again();
	a_warm_unit_is_not_entered_under_a_step_or_a_trap();
	a_unit_across_two_pages_is_compiled_again_when_its_second_page_changes();
	a_warm_legacy_hit_is_counted_again();
	a_full_arena_resets_and_the_next_units_run();
	return 0;
}
