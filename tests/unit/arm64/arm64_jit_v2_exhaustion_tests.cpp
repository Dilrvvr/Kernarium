// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * What a compile does when a unit does not fit. The builder the compiles
 * lower into holds a bounded number of words, fixups and records of stubs: a
 * unit that overflows it is lowered again from the first half of its words,
 * and from the first half of those, down to one word, at most six times, and
 * a builder that cannot hold one word reaches a fatal boundary. A table
 * of units, the table of stubs' records or the arena without room for a placed
 * unit recycles the cache once and places the unit again. A unit still not
 * placed executes one word in the single-instruction arena. The limits
 * are the diagnostics executor's: the production builder is
 * the one whose bounds these rows cut.
 */
#include "arm64_jit_gadget_reference.hpp"

#include "cpu/arm64/engine_execution.hpp"
#include "cpu/arm64/jit/jit_publication.hpp"
#include "cpu/arm64/jit/jit_semantic_reservation.hpp"
#include "cpu/arm64/jit/v2/v2_runtime.hpp"
#include "cpu/arm64/jit/v2/v2_unit.hpp"

#include <vector>

using namespace uml::emulator::tests;

namespace {

using namespace v2_rows;
namespace v2 = uml::cpu::arm64::jit::v2;

/* `count` adds to x0 and the system call that ends the program. */
[[nodiscard]] std::vector<std::uint32_t> adds(std::size_t count)
{
	std::vector<std::uint32_t> words(count, add_x0_one);
	words.push_back(svc);
	return words;
}

/* The words the units v2 placed for a program hold in all, at no limit. */
[[nodiscard]] std::uint64_t words_of_a_whole_unit(
	const std::vector<std::uint32_t> &program)
{
	Machine machine{next_generation++, program};
	auto executor = make_executor();
	auto cpu = initial_state();
	const auto result = run(executor, machine, cpu);
	require(result.event == Event::system_call);
	require(result.v2_counts.units == 1 && result.v2_counts.prefix_relowers == 0);
	return executor.cache_validation_diagnostics().v2_words;
}

/* A unit one word more than the builder holds is lowered again from half of
 * its words, and a unit of exactly the words it holds is not. */
void a_unit_the_builder_cannot_hold_is_lowered_again_from_a_prefix()
{
	const auto program = adds(40);
	const auto whole = words_of_a_whole_unit(program);
	require(whole > 40);
	const auto cpu = initial_state();
	/* Exactly the words of the unit: it fits. */
	{
		const auto result = compare_case(program, cpu, [](Machine &) {}, data_pages, 0, 64,
					 true, {.v2_builder_words = whole});
		require(result.v2.event == Event::system_call);
		require(result.v2.v2_counts.prefix_relowers == 0 &&
			result.v2.v2_counts.units == 1);
		require_v2_ran(result.v2, program.size());
	}
	/* One word fewer: the unit of 41 is cut to 20, and the rest is lowered
	 * as the units after it. */
	{
		const auto result = compare_case(program, cpu, [](Machine &) {}, data_pages, 0, 64,
					 true, {.v2_builder_words = whole - 1U});
		require(result.v2.event == Event::system_call);
		require(result.v2.cpu.registers[0] == cpu.registers[0] + 40U);
		/* One halving: 20 of its words fit, and the 21 after them (20
		 * adds and the system call) are the unit after it. */
		require(result.v2.v2_counts.prefix_relowers == 1 &&
			result.v2.v2_counts.units == 2);
		require_v2_ran(result.v2, program.size());
	}
}

/* An artificial cap below one instruction exhausts both attempts. The
 * default never runs a legacy translation for it, even when stepped. */
void a_builder_that_holds_less_than_one_instruction_refuses_after_six_halvings()
{
	const std::vector<std::uint32_t> program(64, add_x0_one);
	for (const bool step : {false, true}) {
		Machine machine{next_generation++, program};
		JitExecutor executor{JitExecutorOptions{}, {.v2_builder_words = 1}};
		executor.set_single_step(step);
		auto cpu = initial_state();
		const auto first = run(executor, machine, cpu, 1);
		require(first.event == Event::fatal && first.executed == 0 &&
			cpu.pc == code_base && cpu.registers == initial_state().registers,
			"the exhausted builder ran guest code");
		require(first.v2_counts.prefix_relowers == (step ? 0U : 6U),
			"the initial prefix search was not bounded");
		const auto counts = executor.cache_validation_diagnostics();
		require(counts.v2_builder_failures == (step ? 1U : 2U));
		require(counts.v2_lowering_failures == 0 && counts.v2_decoder_misses == 0);
		require(counts.v2_dispatches == 0 && counts.translations == 0);
	}
	/* The same program succeeds with an uncapped builder. */
	Machine control{next_generation++, adds(64)};
	auto executor = make_executor();
	auto cpu = initial_state();
	const auto result = run(executor, control, cpu);
	require(result.event == Event::system_call && result.executed == 65U &&
		cpu.registers[0] == initial_state().registers[0] + 64U);
}

/* Loads on two alternating bases each want a record of a stub of their own
 * (no two share a probe): a builder that holds a few records holds a few loads
 * of a unit, and the unit goes on as the units after it. */
void a_unit_with_more_stub_records_than_the_builder_holds_is_lowered_again()
{
	constexpr std::size_t loads = 12;
	std::vector<std::uint32_t> program;
	for (std::size_t load = 0; load < loads; ++load)
		program.push_back(load % 2 == 0 ? 0xf9400022U   // ldr x2, [x1]
						: 0xf94000e2U); // ldr x2, [x7]
	program.push_back(svc);
	auto cpu = initial_state();
	cpu.registers[7] = data_base + 0x180;
	{
		const auto whole = compare_case(program, cpu, [](Machine &) {});
		require(whole.v2.v2_counts.prefix_relowers == 0 &&
			whole.v2.v2_counts.units == 1);
	}
	for (const std::size_t sites : {std::size_t{1}, std::size_t{2}, std::size_t{5}}) {
		const auto result = compare_case(program, cpu, [](Machine &) {}, data_pages, 0, 64, true,
					 {.v2_builder_sites = sites});
		require(result.v2.event == Event::system_call);
		require(result.v2.v2_counts.prefix_relowers >= 1);
		require(result.v2.v2_counts.units >= loads / sites,
			"the units hold more loads than the builder has records");
		require_v2_ran(result.v2, program.size());
	}
}

/* A table of units, the table of records and the arena each recycle the cache
 * once, and the unit that found it full is placed: none is refused, and the
 * program is the legacy backend's. */
void a_full_table_or_arena_recycles_once_and_the_unit_is_placed()
{
	constexpr std::size_t units = 200;
	std::vector<std::uint32_t> program;
	for (std::size_t index = 0; index < units; ++index) {
		program.push_back(0x91400421);  // add x1, x1, #1, lsl #12
		program.push_back(0xf9400022);  // ldr x2, [x1]
		program.push_back(0x8b020063);  // add x3, x3, x2
		program.push_back(0x14000001);  // b .+4
	}
	program.push_back(svc);
	enum class Cut { units, records, arena };
	for (const auto cut : {Cut::units, Cut::records, Cut::arena}) {
		JitExecutorDiagnosticsOptions options;
		if (cut == Cut::units)
			options.v2_unit_capacity = 48;
		else if (cut == Cut::records)
			options.v2_site_capacity = 8;
		else
			options.code_arena_size = 16 * 1024;
		auto executor = make_executor(0, options);
		Machine machine{next_generation++, program, units};
		auto cpu = initial_state();
		cpu.registers[1] = data_base - page;
		cpu.registers[3] = 0;
		const auto result = run(executor, machine, cpu, 4 * units);
		require(result.event == Event::system_call);
		require(result.cpu.registers[1] == data_base + (units - 1) * page);
		std::uint64_t sum = 0;
		for (std::size_t unit = 0; unit < units; ++unit) {
			std::uint64_t word = 0;
			std::memcpy(&word, result.data.data() + unit * page, sizeof(word));
			sum += word;
		}
		require(result.cpu.registers[3] == sum);
		const auto &counts = result.v2_counts;
		require( counts.units >= units);
		/* Every recycle of this kind placed the unit that asked for it. */
		const auto recycles = cut == Cut::units    ? counts.unit_pool_resets
				      : cut == Cut::records ? counts.site_table_resets
							     : counts.arena_resets;
		require(recycles >= 1 && counts.placed_after_recycle == recycles,
			"a unit that recycled the cache was not placed after it");
	}
}

/* Two ways an empty cache can refuse placement: there is no unit slot or
 * the arena can hold the thunks but cannot take the unit. */
void recover_first_word(JitExecutorDiagnosticsOptions options,
			std::uint64_t V2Counts::*resets)
{
	const auto program = adds(63);
	auto cpu = initial_state();
	{
		Machine machine{next_generation++, program};
		auto executor = make_executor(0, options);
		const auto first = run(executor, machine, cpu, 1);
		require(first.event == Event::continued && first.executed == 1);
		require(cpu.pc == code_base + 4U);
		require(cpu.registers[0] == initial_state().registers[0] + 1U);
		require( first.v2_counts.units == 0);
		require(first.v2_counts.single_units == 1);
		require(first.v2_counts.*resets == 1);
		require(first.v2_counts.placed_after_recycle == 0);
	}
	const auto whole = compare_case(program, initial_state(), [](Machine &) {},
				data_pages, 0, 64, true, options);
	require(whole.v2.event == Event::system_call);
	require(whole.v2.cpu.registers[0] == initial_state().registers[0] + 63U);
	require(whole.v2.executed == program.size());
	require(whole.v2.v2_counts.guest_instructions +
		whole.v2.v2_counts.single_units == program.size());
}

void an_empty_unit_table_recovers_one_word()
{
	JitExecutorDiagnosticsOptions options;
	options.v2_unit_capacity = 0;
	recover_first_word(options, &V2Counts::unit_pool_resets);
}

void an_empty_short_arena_recovers_one_word()
{
	const auto unit_bytes = 4U * words_of_a_whole_unit(adds(63));
	JitExecutorDiagnosticsOptions options;
	options.code_arena_size =
		unit_bytes + 4U * v2::thunk_words().size() - 256U;
	recover_first_word(options, &V2Counts::arena_resets);
}

void tracked_placement_recovers_one_store()
{
	auto program = adds(63);
	for (std::size_t i = 0; i < 16; ++i)
		program[i] = 0xf900'0023U; // str x3, [x1]
	const auto bytes = 4U * words_of_a_whole_unit(program);
	JitExecutorDiagnosticsOptions options{
		.code_arena_size = bytes + v2::thunk_words().size_bytes() + 32U,
	};
	Machine machine{next_generation++, program};
	auto executor = make_executor(0, options);
	auto cpu = initial_state();
	cpu.registers[3] = 0x1234'5678U;
	void *host = nullptr;
	require(darwin_uml_static_vm_translate(machine.generation(), cpu.registers[1],
		DARWIN_UML_STATIC_WRITE, &host) == DARWIN_UML_STATIC_TRANSLATED);
	require(host != nullptr);
	const auto key = reinterpret_cast<std::uintptr_t>(host) & ~std::uintptr_t{15};
	namespace reservation = arm64::jit::semantic;
	const auto version = reservation::reservation_version(key);
	arm64::CpuState holder{};
	require(arm64::begin_jit_reservation(holder));
	const auto first = run(executor, machine, cpu, 1);
	arm64::end_jit_reservation(holder);
	require(first.event == Event::continued && first.executed == 1);
	require(cpu.pc == code_base + 4U);
	std::uint64_t stored{};
	std::memcpy(&stored, host, sizeof(stored));
	require(stored == cpu.registers[3]);
	require(reservation::reservation_version(key) == version + 1U);
	require(first.v2_counts.units == 1 && first.v2_counts.arena_resets == 1);
	require(first.v2_counts.placed_after_recycle == 0);
	require(first.v2_counts.single_units == 1);
}

void tracked_recovery_refetches_after_releasing_publication()
{
	auto program = adds(63);
	for (std::size_t i = 0; i < 16; ++i)
		program[i] = 0xf900'0023U; // str x3, [x1]
	const auto bytes = 4U * words_of_a_whole_unit(program);
	Machine machine{next_generation++, program};
	arm64::CpuState holder{}, fresh_holder{};
	struct Rewrite {
		Machine &machine;
		arm64::CpuState &holder;
		arm64::CpuState &fresh_holder;
		unsigned visits{};
	} rewrite{machine, holder, fresh_holder};
	const JitExecutorDiagnosticsOptions options{
		.code_arena_size = bytes + v2::thunk_words().size_bytes() + 32U,
		.before_v2_recovery = [](void *context) {
			auto &probe = *static_cast<Rewrite *>(context);
			require(arm64::current_jit_store_participant == nullptr,
				"tracked recovery kept its old publication");
			++probe.visits;
			arm64::end_jit_reservation(probe.holder);
			require(arm64::begin_jit_reservation(probe.fresh_holder));
			probe.machine.change_code32(0, 0xf900'0024U); // str x4, [x1]
		},
		.before_v2_recovery_context = &rewrite,
	};
	auto executor = make_executor(0, options);
	auto cpu = initial_state();
	cpu.registers[3] = 0x1234U;
	cpu.registers[4] = 0xabcdU;
	void *host = nullptr;
	require(darwin_uml_static_vm_translate(machine.generation(), cpu.registers[1],
		DARWIN_UML_STATIC_WRITE, &host) == DARWIN_UML_STATIC_TRANSLATED);
	require(host != nullptr);
	const auto key = reinterpret_cast<std::uintptr_t>(host) & ~std::uintptr_t{15};
	namespace reservation = arm64::jit::semantic;
	const auto version = reservation::reservation_version(key);
	require(arm64::begin_jit_reservation(holder));
	const auto first = run(executor, machine, cpu, 1);
	arm64::end_jit_reservation(fresh_holder);
	require(rewrite.visits == 1 && first.v2_counts.single_units == 1);
	require(first.event == Event::continued && first.executed == 1 &&
		cpu.pc == code_base + 4);
	std::uint64_t stored{};
	std::memcpy(&stored, host, sizeof(stored));
	require(stored == 0xabcdU, "recovery ran the store from before republication");
	require(reservation::reservation_version(key) == version + 1U,
		"the recovered store was not published as tracked");
}

void recovery_rechecks_sequences(bool change_mapping)
{
	Machine machine{next_generation++, {0xf900'0023U, svc}}; // str x3, [x1]
	JitBacking spare{1};
	struct Change {
		Machine &machine;
		JitBacking &spare;
		bool mapping;
		unsigned visits{};
	} change{machine, spare, change_mapping};
	const JitExecutorDiagnosticsOptions options{
		.v2_unit_capacity = 0,
		.after_v2_recovery_placement = [](void *context, void *reader,
						 std::uint64_t pc, bool) {
			auto &probe = *static_cast<Change *>(context);
			if (probe.visits++ != 0)
				return;
			const auto generation = probe.machine.generation();
			const auto before = darwin_uml_static_vm_execution_context_sequences(reader);
			constexpr std::uint32_t replacement = 0xf900'0024U; // str x4, [x1]
			if (probe.mapping) {
				/* A mapping writer must quiesce the active reader. Park
				 * it and reenter so the mapping sequence alone changes. */
				require(darwin_uml_static_vm_execution_context_end(reader) == 0);
				require(darwin_uml_static_vm_map_generation(generation,
					reinterpret_cast<void *>(unmapped), probe.spare.descriptor(),
					0, page, PROT_READ, 0, 0) == 0);
				probe.machine.put_code32(0, replacement);
				require(darwin_uml_static_vm_execution_context_begin(reader, pc) == 0);
			} else {
				probe.machine.change_code32(0, replacement);
			}
			const auto after = darwin_uml_static_vm_execution_context_sequences(reader);
			require(after.execution_interrupt == 0);
			require((after.mapping_changes != before.mapping_changes) == probe.mapping);
			require((after.code_changes != before.code_changes) == !probe.mapping);
		},
		.after_v2_recovery_placement_context = &change,
	};
	auto executor = make_executor(0, options);
	auto cpu = initial_state();
	const auto original = machine.data();
	const auto first = run(executor, machine, cpu, 1);
	require(change.visits == 1 && first.event == Event::interrupt &&
		first.executed == 0 && cpu.pc == code_base &&
		first.v2_counts.single_units == 0 && first.data == original,
		"recovery entered code placed before the sequence changed");
	const auto second = run(executor, machine, cpu, 1);
	auto expected = original;
	std::memcpy(expected.data() + 0x100, &cpu.registers[4], sizeof(std::uint64_t));
	require(change.visits == 2 && second.event == Event::continued &&
		second.executed == 1 && cpu.pc == code_base + 4 &&
		second.v2_counts.single_units == 1 && second.data == expected,
		"recovery did not execute the replacement store");
}

void recovery_rechecks_a_code_change_after_placement()
{
	recovery_rechecks_sequences(false);
}

void recovery_rechecks_a_mapping_change_after_placement()
{
	recovery_rechecks_sequences(true);
}

void a_reservation_opened_before_recovery_tracks_the_recovered_store()
{
	Machine machine{next_generation++, {0xf900'0023U, svc}};
	auto cpu = initial_state();
	arm64::CpuState holder{};
	void *host = nullptr;
	require(darwin_uml_static_vm_translate(machine.generation(), cpu.registers[1],
		DARWIN_UML_STATIC_WRITE, &host) == DARWIN_UML_STATIC_TRANSLATED);
	const auto key = reinterpret_cast<std::uintptr_t>(host) & ~std::uintptr_t{15};
	namespace reservation = arm64::jit::semantic;
	const auto version = reservation::reservation_version(key);
	const JitExecutorDiagnosticsOptions options{
		.v2_unit_capacity = 0,
		.before_v2_recovery = [](void *context) {
			require(arm64::current_jit_store_participant == nullptr);
			require(arm64::begin_jit_reservation(*static_cast<arm64::CpuState *>(context)));
		},
		.before_v2_recovery_context = &holder,
	};
	auto executor = make_executor(0, options);
	const auto result = run(executor, machine, cpu, 1);
	arm64::end_jit_reservation(holder);
	std::uint64_t stored{};
	std::memcpy(&stored, host, sizeof(stored));
	require(result.event == Event::continued && result.executed == 1 &&
		cpu.pc == code_base + 4 && stored == cpu.registers[3]);
	require(reservation::reservation_version(key) == version + 1U,
		"recovery missed the reservation opened before republication");
}

void a_cold_fp_transaction_restores_the_host_environment_before_return()
{
	Machine machine{next_generation++, {0x1e22'1820U, svc}}; // fdiv s0, s1, s2
	auto executor = make_executor();
	StaticGuestMemory memory;
	auto cpu = initial_state();
	cpu.fp_loaded = true;
	cpu.fpcr = (1U << 9U) | (1U << 22U); // Divide trap, round toward +infinity.
	cpu.fpsr = 1U << 27U;
	constexpr std::uint32_t one = 0x3f80'0000U;
	std::memcpy(cpu.vectors[1].bytes.data(), &one, sizeof(one));
	require(executor.begin_execution(machine.generation(), cpu.pc));
	std::uint64_t saved_fpcr{}, saved_fpsr{}, returned_fpcr{}, returned_fpsr{};
	asm volatile("mrs %0, fpcr\n\tmrs %1, fpsr" : "=r"(saved_fpcr), "=r"(saved_fpsr));
	/* Saturate the caller's sticky bits so host work during lowering
	 * cannot change the snapshot by setting an additional bit. */
	constexpr std::uint64_t host_fpcr = 1U << 23U;
	constexpr std::uint64_t host_fpsr = 0x0800'009fU;
	asm volatile("msr fpcr, %0\n\tmsr fpsr, %1" :: "r"(host_fpcr), "r"(host_fpsr) : "memory");
	std::size_t retired{};
	const auto event = executor.run_block(cpu, memory, machine.generation(), retired);
	asm volatile("mrs %0, fpcr\n\tmrs %1, fpsr" : "=r"(returned_fpcr), "=r"(returned_fpsr));
	asm volatile("msr fpcr, %0\n\tmsr fpsr, %1" :: "r"(saved_fpcr), "r"(saved_fpsr) : "memory");
	executor.end_execution();
	require(event == Event::floating_point_trap && retired == 0 && cpu.pc == code_base);
	require(executor.cache_validation_diagnostics().v2_single_units == 1);
	if (returned_fpcr != host_fpcr || returned_fpsr != host_fpsr)
		std::fprintf(stderr, "host FP environment: FPCR=%llx FPSR=%llx\n",
			static_cast<unsigned long long>(returned_fpcr),
			static_cast<unsigned long long>(returned_fpsr));
	require(returned_fpcr == host_fpcr && returned_fpsr == host_fpsr,
		"the cold FP transaction leaked its environment into the host");
}

void a_recovered_exclusive_runs_after_publication()
{
	Machine machine{next_generation++, {0xc85f'7c23U, svc}}; // ldxr x3, [x1]
	constexpr std::uint64_t value = 0x0123'4567'89ab'cdefULL;
	machine.put_data64(0x100, value);
	auto executor = make_executor(0, {.v2_unit_capacity = 0});
	auto cpu = initial_state();
	const auto first = run(executor, machine, cpu, 1);
	require(first.event == Event::continued && first.executed == 1 &&
		cpu.pc == code_base + 4 && cpu.registers[3] == value,
		"the recovered load-exclusive did not retire exactly once");
	require(first.v2_counts.single_units == 1 && first.v2_counts.terminals == 1);
	require(executor.cache_validation_diagnostics().v2_deferred_under_publication == 0,
		"the recovered exclusive ran inside its store publication");
}

void a_known_word_with_bad_lowering_or_metadata_is_never_undefined()
{
	using Failure = JitExecutorDiagnosticsOptions::V2CompileFailure;
	for (const auto failure : {Failure::lowering, Failure::metadata}) {
		Machine machine{next_generation++, adds(1)};
		auto executor = make_executor(0,
					      {.v2_compile_failure = failure});
		auto cpu = initial_state();
		cpu.pc += page;
		const auto fault = run(executor, machine, cpu, 1);
		require(fault.event == Event::memory_fault && fault.executed == 0 &&
			fault.fault_address == cpu.pc && fault.fault_access == Access::execute,
			"an instruction fetch fault lost priority over compilation");

		cpu = initial_state();
		const auto result = run(executor, machine, cpu, 1);
		require(result.event == Event::fatal && result.executed == 0 &&
			cpu.pc == code_base && cpu.registers == initial_state().registers,
			"a known word with internal failure ran or raised guest undefined");
		const auto counts = executor.cache_validation_diagnostics();
		require(counts.v2_lowering_failures == (failure == Failure::lowering) &&
			counts.v2_metadata_failures == (failure == Failure::metadata),
			"lowering and metadata failures were not distinguished");
		require(counts.v2_decoder_misses == 0 && counts.v2_units == 0 &&
			counts.v2_single_units == 0);
	}
}

void a_refused_insertion_is_counted_before_retry()
{
	const auto words = adds(1);
	Machine machine{next_generation++, words};
	auto executor = make_executor(0, {.v2_refuse_first_insert = true});
	auto cpu = initial_state();
	const auto result = run(executor, machine, cpu);
	require(result.event == Event::system_call);
	require(result.executed == 2 && cpu.registers[0] == initial_state().registers[0] + 1);
	require_v2_ran(result, 2);
	require(result.v2_counts.unit_pool_resets == 1);
	require(result.v2_counts.placed_after_recycle == 1);
	require(executor.cache_validation_diagnostics().v2_unit_insert_refusals == 1);
}

/* The compile arena of an executor is the one its backend is charged for: the
 * v2 executor's is smaller than the legacy executor's by what the v2 context
 * has grown beyond the bytes its budgets were derived with. */
void an_executor_compiles_in_the_arena_its_backend_is_charged_for()
{
	const auto v2_executor = make_executor();
	require(v2_executor.cache_validation_diagnostics().compile_arena_capacity ==
		arm64::jit_v2_compile_arena_bytes());
}

void an_unavailable_arena_fails_before_the_guest_runs()
{
	Machine machine{next_generation++, adds(1)};
	auto cpu = initial_state();
	StaticGuestMemory memory;
	using Arena = JitExecutorDiagnosticsOptions::UnavailableArena;
	for (const auto unavailable : {Arena::code, Arena::single_instruction}) {
		for (const bool stepped : {false, true}) {
			auto executor = make_executor(0,
						      {.unavailable_arena = unavailable});
			uml::cpu::ExecutionRequest request{
				.cpu = cpu,
				.memory = memory,
				.translated_memory = &memory,
				.generation = machine.generation(),
				.instruction_budget = 2,
				.single_step = stepped,
			};
			const auto result = arm64::detail::run_translated(executor, request);
			require(result.reason == uml::cpu::ExitReason::fatal);
			require(result.retired_instructions == 0 && cpu.pc == code_base);
			require(cpu.registers == initial_state().registers);
			require(executor.cache_validation_diagnostics().v2_dispatches == 0);
		}
	}
}

} // namespace

int main(int argc, char **argv)
{
	if (argc > 1)
		only_row = argv[1];
	const uml::testing::RuntimeTestRoute runtime_route;
	require(arm64::set_jit_cache_budget(256U * 1024U * 1024U, 2));
	require(jit_available() == 1);
	std::signal(SIGABRT, &report_row);
	ROW(a_unit_the_builder_cannot_hold_is_lowered_again_from_a_prefix);
	ROW(a_builder_that_holds_less_than_one_instruction_refuses_after_six_halvings);
	ROW(a_unit_with_more_stub_records_than_the_builder_holds_is_lowered_again);
	ROW(a_full_table_or_arena_recycles_once_and_the_unit_is_placed);
	ROW(an_empty_unit_table_recovers_one_word);
	ROW(an_empty_short_arena_recovers_one_word);
	ROW(tracked_placement_recovers_one_store);
	ROW(tracked_recovery_refetches_after_releasing_publication);
	ROW(recovery_rechecks_a_code_change_after_placement);
	ROW(recovery_rechecks_a_mapping_change_after_placement);
	ROW(a_reservation_opened_before_recovery_tracks_the_recovered_store);
	ROW(a_cold_fp_transaction_restores_the_host_environment_before_return);
	ROW(a_recovered_exclusive_runs_after_publication);
	ROW(a_known_word_with_bad_lowering_or_metadata_is_never_undefined);
	ROW(a_refused_insertion_is_counted_before_retry);
	ROW(an_executor_compiles_in_the_arena_its_backend_is_charged_for);
	ROW(an_unavailable_arena_fails_before_the_guest_runs);
	if (rows_run == 0) {
		std::fprintf(stderr, "no row matches \"%s\"\n", only_row);
		return 1;
	}
	return 0;
}
