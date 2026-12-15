// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * The links between v2 units as the executor makes them: a site that the
 * dispatcher has linked branches to the next unit, a change to guest code
 * takes the links that touch it back, and the indirect-target table never
 * names a unit that is not the one that runs at the address. Each row runs
 * the same script on the legacy backend and on v2, and states what v2's own
 * counters say about the run.
 */
#include "arm64_jit_gadget_reference.hpp"

#include <algorithm>
#include <csignal>
#include <initializer_list>
#include <memory>
#include <unistd.h>

namespace {

using namespace v2_rows;

constexpr std::uint32_t ret_x30 = 0xd65f'03c0U;

void a_linked_vector_load_fault_preserves_the_committed_prefix()
{
	constexpr auto load_pc = code_base + 16;
	Machine machine{next_generation++, {
		0x4f02'e741U, // movi v1.16b, #0x5a
		0x1400'0002U, // b +8
		0xd420'0000U, // brk (unreachable)
		0x4ea1'1c22U, // mov v2.16b, v1.16b (in the successor)
		0x3dc0'0000U, // ldr q0, [x0]
		svc,
	}};
	auto executor = make_executor();
	auto cpu = initial_state();
	cpu.registers[0] = data_base;
	const auto warmup = run(executor, machine, cpu);
	require(warmup.event == Event::system_call && warmup.executed == 5 &&
		warmup.v2_counts.links == 1, "the vector successor was not linked");

	cpu = initial_state();
	cpu.registers[0] = unmapped;
	cpu.vectors[0].bytes.fill(std::byte{0x93});
	const auto old_destination = cpu.vectors[0].bytes;
	auto prefix = old_destination;
	prefix.fill(std::byte{0x5a});
	const auto fault = run(executor, machine, cpu);
	require(fault.v2_counts.dispatches == 1 && fault.v2_counts.terminals == 1,
		"the vector fault did not occur in the linked dispatch");
	require(fault.event == Event::memory_fault && fault.executed == 3 &&
		fault.cpu.pc == load_pc && fault.fault_address == unmapped &&
		fault.fault_access == Access::read && !fault.fault_alignment,
		"the linked vector load lost its exact fault and retired prefix");
	require(fault.cpu.vectors[0].bytes == old_destination &&
		fault.cpu.vectors[1].bytes == prefix && fault.cpu.vectors[2].bytes == prefix,
		"the linked vector fault changed its destination or lost its prefix result");
}

void a_linked_cold_load_preserves_the_frame_and_fault_prefix()
{
	constexpr std::uint64_t first = 0x0123'4567'89ab'cdefULL;
	constexpr std::uint64_t second = 0xfedc'ba98'7654'3210ULL;
	Machine machine{next_generation++, {
		0x1400'0002U, // b +8
		0xd420'0000U, // brk (unreachable)
		0x9100'0463U, // add x3, x3, #1
		0xf940'0002U, // ldr x2, [x0]
		0x9100'0464U, // add x4, x3, #1
		svc,
	}};
	machine.put_data64(0, first);
	machine.put_data64(page, second);
	auto executor = make_executor();
	auto cpu = initial_state();
	cpu.registers[0] = data_base;
	cpu.registers[3] = 1;
	const auto warmup = run(executor, machine, cpu);
	require(warmup.event == Event::system_call && warmup.executed == 5 &&
		warmup.cpu.registers[2] == first && warmup.v2_counts.links == 1);

	cpu = initial_state();
	cpu.registers[0] = data_base + page;
	cpu.registers[3] = 10;
	const auto resumed = run(executor, machine, cpu);
	require(resumed.v2_counts.dispatches == 1 && resumed.v2_counts.refills == 1,
		"linked successor did not take its cold refill in the same dispatch");
	require(resumed.event == Event::system_call && resumed.executed == 5 &&
		resumed.cpu.pc == code_base + 24 && resumed.cpu.registers[2] == second &&
		resumed.cpu.registers[3] == 11 && resumed.cpu.registers[4] == 12,
		"linked refill lost a guest register or the resume PC");

	cpu = initial_state();
	cpu.registers[0] = unmapped;
	cpu.registers[3] = 20;
	cpu.registers[4] = 0x55;
	const auto fault = run(executor, machine, cpu);
	require(fault.v2_counts.dispatches == 1 && fault.v2_counts.terminals == 1);
	require(fault.event == Event::memory_fault && fault.executed == 2 &&
		fault.cpu.pc == code_base + 12 && fault.fault_address == unmapped &&
		fault.fault_access == Access::read && !fault.fault_alignment &&
		fault.cpu.registers[3] == 21 && fault.cpu.registers[4] == 0x55,
		"linked cold fault lost the committed prefix");
}

[[nodiscard]] constexpr std::uint32_t add_x0(unsigned immediate) noexcept
{
	return 0x9100'0000U | (immediate << 10U);
}

[[nodiscard]] constexpr std::uint32_t branch_to(std::uint64_t from,
						std::uint64_t to) noexcept
{
	return 0x1400'0000U |
	       static_cast<std::uint32_t>(((to - from) >> 2U) & 0x03ff'ffffU);
}

[[nodiscard]] constexpr std::uint32_t branch_link_to(std::uint64_t from,
						     std::uint64_t to) noexcept
{
	return 0x9400'0000U |
	       static_cast<std::uint32_t>(((to - from) >> 2U) & 0x03ff'ffffU);
}

[[nodiscard]] constexpr std::uint32_t branch_register(unsigned rn) noexcept
{
	return 0xd61f'0000U | (rn << 5U);
}

[[nodiscard]] constexpr std::uint32_t move_immediate(unsigned rd,
						     unsigned immediate) noexcept
{
	return 0xd280'0000U | (immediate << 5U) | rd;
}

/* A guest address of the code page(s). */
[[nodiscard]] constexpr std::uint64_t at(std::uint64_t offset) noexcept
{
	return code_base + offset;
}

/* The words of a program at byte offsets of the code pages. */
struct Image final {
	std::vector<std::uint32_t> words;

	void put(std::uint64_t offset, std::initializer_list<std::uint32_t> list)
	{
		const auto first = static_cast<std::size_t>(offset / 4U);
		if (words.size() < first + list.size())
			words.resize(first + list.size());
		std::copy(list.begin(), list.end(),
			  words.begin() + static_cast<std::ptrdiff_t>(first));
	}
};

void write_mapped32(unsigned long generation, std::uint64_t address,
		    std::uint32_t value)
{
	void *destination = nullptr;
	require(darwin_uml_static_vm_activate(generation) == 0);
	require(darwin_uml_static_vm_translate(generation, address,
					       DARWIN_UML_STATIC_WRITE,
					       &destination) ==
		DARWIN_UML_STATIC_TRANSLATED);
	std::memcpy(destination, &value, sizeof(value));
}

/* A word of the program rewritten, and the change published. */
void change_code(unsigned long generation, std::uint64_t address,
		 std::uint32_t value)
{
	write_mapped32(generation, address, value);
	darwin_uml_static_vm_invalidate_code(address);
}

[[nodiscard]] JitExecutor make_with(JitExecutorDiagnosticsOptions options)
{
	return JitExecutor{JitExecutorOptions{}, options};
}

/* What a script step returned. */
struct Step final {
	Event event{};
	std::size_t executed{};
	std::uint64_t x0{};
	std::uint64_t pc{};
	std::uint64_t dispatches{};
	V2Counts counts;
	/* The guest's state after the run. */
	arm64::CpuState cpu{};
};

[[nodiscard]] Step step_result(const Result &result)
{
	return {result.event, result.executed, result.cpu.registers[0],
		result.cpu.pc, result.v2_counts.dispatches,
		result.v2_counts, result.cpu};
}

/* One run of a program from `pc` in a fresh x0. */
[[nodiscard]] Step step(JitExecutor &executor, const Machine &machine,
			arm64::CpuState &cpu, std::size_t blocks = 64)
{
	return step_result(run(executor, machine, cpu, blocks));
}

template <std::size_t Count>
[[nodiscard]] std::array<Step, Count> linked_fp_script(
	const Image &image, std::size_t pages, const arm64::CpuState &initial)
{
	Machine reference{next_generation++, image.words, data_pages, true, pages};
	Machine candidate{next_generation++, image.words, data_pages, true, pages};
	auto gadgets = uml::cpu::make_cpu_engine(uml::cpu::EngineKind::gadgets);
	auto executor = make_executor();
	StaticGuestMemory memory;
	std::array<Step, Count> script;
	for (auto &entry : script) {
		const auto expected = gadget_result(*gadgets, memory, reference, initial);
		auto cpu = initial;
		const auto actual = run(executor, candidate, cpu);
		require_same(expected, actual);
		entry = step_result(actual);
	}
	return script;
}

/* Replay the checkpoint's code and data in a fresh interpreter. This checks
 * the architectural result independently of the candidate's warm links. */
[[nodiscard]] Result reference_result(const Machine &machine, arm64::CpuState cpu)
{
	auto code = machine.code();
	for (std::size_t offset = 0; offset < code.size(); offset += page) {
		void *mapped = nullptr;
		if (darwin_uml_static_vm_translate(machine.generation(), code_base + offset,
						  DARWIN_UML_STATIC_EXECUTE, &mapped) ==
		    DARWIN_UML_STATIC_TRANSLATED)
			std::memcpy(code.data() + offset, mapped, page);
	}
	const auto data = machine.data();
	std::vector<std::uint32_t> words(code.size() / sizeof(std::uint32_t));
	std::memcpy(words.data(), code.data(), code.size());
	Machine reference{next_generation++, words, data.size() / page, true,
		code.size() / page};
	reference.put_data(0, data);
	auto gadgets = uml::cpu::make_cpu_engine(uml::cpu::EngineKind::gadgets);
	StaticGuestMemory memory;
	auto result = gadget_result(*gadgets, memory, reference, cpu);
	result.code = machine.code();
	return result;
}

[[nodiscard]] Step checked_step(JitExecutor &executor, const Machine &machine,
				arm64::CpuState &cpu)
{
	const auto expected = reference_result(machine, cpu);
	const auto actual = run(executor, machine, cpu);
	require_same(expected, actual);
	return step_result(actual);
}

/* Three units on three pages, each ending at a direct branch: the words add
 * 1, 2 and 4, so a run's x0 names the units that ran. */
constexpr std::uint64_t page_two = 2 * page;
[[nodiscard]] Image three_units()
{
	Image image;
	image.put(0, {add_x0(1), branch_to(at(4), at(page))});
	image.put(page, {add_x0(2), branch_to(at(page + 4), at(page_two))});
	image.put(page_two, {add_x0(4), svc});
	return image;
}

[[nodiscard]] arm64::CpuState from(std::uint64_t pc)
{
	arm64::CpuState cpu{};
	cpu.pc = pc;
	return cpu;
}

[[nodiscard]] arm64::CpuState from_start()
{
	return from(code_base);
}

/* A site that a run has linked branches to its target at the next traversal:
 * the units run in one dispatch, with the retired count of the units' own
 * instructions. */
void a_linked_chain_is_entered_once_and_retires_exactly()
{
	const auto image = three_units();
	Step cold;
	Step warm;
	Machine machine{next_generation++, image.words, data_pages, true, 3};
	auto executor = make_executor();
	auto cpu = from_start();
	cold = checked_step(executor, machine, cpu);
	cpu = from_start();
	warm = checked_step(executor, machine, cpu);
	/* Two adds, two branches and an add, then the SVC that ends the last
	 * unit: the chain's own instructions. */
	require(warm.executed == 6 && warm.x0 == 7);
	require(warm.event == Event::system_call);
	/* The first traversal ran a dispatch for each unit and linked the two
	 * sites it passed; the second ran the chain in one dispatch from the
	 * cache, compiling nothing. */
	require(cold.dispatches == 3 && cold.counts.links == 2 &&
		cold.counts.units == 3);
	require(warm.dispatches == 1 && warm.counts.links == 0 &&
		warm.counts.units == 0);
}

/* A loop of linked units charges every instruction it runs to the dispatch:
 * a dispatch returns after exactly 4,096, whatever the length of the units. */
void a_loop_of_linked_units_returns_after_four_thousand_ninety_six()
{
	for (const auto &words : {std::vector<std::uint32_t>{
					 add_x0(1), branch_to(at(4), at(0))},
				 std::vector<std::uint32_t>{
					 add_x0(1), add_x0(1), add_x0(1),
					 branch_to(at(12), at(0))}}) {
		Machine machine{next_generation++, words};
		auto executor = make_executor();
		StaticGuestMemory memory;
		auto cpu = from_start();
		std::vector<std::size_t> retired;
		require(executor.begin_execution(machine.generation(), cpu.pc));
		for (int dispatch = 0; dispatch < 4; ++dispatch) {
			std::size_t executed = 0;
			require(executor.run_block(cpu, memory, machine.generation(),
						   executed) == Event::continued);
			retired.push_back(executed);
		}
		executor.end_execution();
		/* The first dispatch left through an unlinked site. The next linked
		 * it and ran the loop until its budget could not pay the next unit's
		 * charge, which is exact for units of two and four. */
		require(retired[0] == words.size());
		for (std::size_t index = 1; index < retired.size(); ++index)
			require(retired[index] == 4096);
		const auto total = retired[0] + 3 * 4096;
		require(cpu.registers[0] == total - total / words.size());
	}

	const std::vector<std::uint32_t> words{
		0xb100'0400U, // adds x0, x0, #1
		branch_to(at(4), at(0)),
	};
	Machine machine{next_generation++, words};
	auto executor = make_executor();
	StaticGuestMemory memory;
	auto cpu = from_start();
	std::size_t executed = 0;
	require(executor.begin_execution(machine.generation(), cpu.pc));
	require(executor.run_block(cpu, memory, machine.generation(), executed) ==
		Event::continued && executed == 2);
	cpu.registers[0] = static_cast<std::uint64_t>(-2048);
	executed = 0;
	require(executor.run_block(cpu, memory, machine.generation(), executed) ==
		Event::continued && executed == 4096);
	require(cpu.registers[0] == 0 && cpu.pc == code_base);
	require(cpu.nzcv == 0x6000'0000U);
	executor.end_execution();
}

/* A table of one link takes the first link and refuses the second: that
 * site stays as it was, the run goes on, and the cache is recycled by the
 * dispatch after it, before any unit is entered. */
void a_pool_of_one_edge_refuses_the_second_link_and_the_dispatcher_resets()
{
	const auto image = three_units();
	Step script[3];
	Machine machine{next_generation++, image.words, data_pages, true, 3};
	auto executor =
		make_with({.v2_unit_capacity = 64, .v2_edge_capacity = 1});
	for (auto &entry : script) {
		auto cpu = from_start();
		entry = checked_step(executor, machine, cpu);
	}

	/* Each run linked the first site and was refused at the second, which
	 * stayed as it was; the unit it led to ran and ended the program at its
	 * SVC. The dispatch that began the next run recycled the cache before
	 * entering anything, so that run compiled the units again. */
	for (int index = 0; index < 3; ++index) {
		const auto &entry = script[index];
		require(entry.counts.links == 1 && entry.counts.units == 3);
		require(entry.counts.edge_pool_resets == (index == 0 ? 0U : 1U));
		/* A run is what it was, linked or recycled. */
		require(entry.executed == 6 && entry.x0 == 7);
	}
}

/* A change to the code of a linked target takes the branch to it back: the
 * source runs the new code through the dispatcher and links to it again. */
void a_changed_target_is_recompiled_and_its_source_unlinked()
{
	const auto image = three_units();
	Step script[4];
	Machine machine{next_generation++, image.words, data_pages, true, 3};
	auto executor = make_executor();
	auto cpu = from_start();
	script[0] = checked_step(executor, machine, cpu);
	cpu = from_start();
	script[1] = checked_step(executor, machine, cpu);
	change_code(machine.generation(), at(page_two), add_x0(9));
	cpu = from_start();
	script[2] = checked_step(executor, machine, cpu);
	cpu = from_start();
	script[3] = checked_step(executor, machine, cpu);

	require(script[1].x0 == 7 && script[2].x0 == 12);
	/* Only the unit on the changed page was retired, and the unit before it,
	 * entered from the cache, links to the new one: its own words changed,
	 * so the lookup took it as a stale mismatch. */
	const auto &changed = script[2].counts;
	require(changed.ranged_passes == 1 && changed.units_retired == 1 &&
		changed.units == 1 && changed.links == 1 &&
		changed.link_wipes == 0);
	require(script[3].dispatches == 1 && script[3].x0 == 12);
}

/* A unit on a page that changed, whose own words did not, is retired as well:
 * the branches that went to it are restored, the ones it held are not written
 * to, and it is compiled again at the lookup that finds it dead, and linked
 * to and from as a new unit. */
void a_unit_on_a_changed_page_with_its_own_words_unchanged_is_recompiled()
{
	const auto image = three_units();
	Step script[4];
	Machine machine{next_generation++, image.words, data_pages, true, 3};
	auto executor = make_executor();
	auto cpu = from_start();
	script[0] = checked_step(executor, machine, cpu);
	cpu = from_start();
	script[1] = checked_step(executor, machine, cpu);
	/* A word of the middle page that no unit holds. */
	change_code(machine.generation(), at(page + 400), 0x1234'5678U);
	cpu = from_start();
	script[2] = checked_step(executor, machine, cpu);
	cpu = from_start();
	script[3] = checked_step(executor, machine, cpu);

	const auto &changed = script[2].counts;
	require(script[2].x0 == 7);
	require(changed.units_retired == 1 && changed.retired_lookups == 1 &&
		changed.units == 1 && changed.link_wipes == 0);
	/* The unit before it linked to the new unit, which linked to the unit
	 * after it. */
	require(changed.links == 2);
	require(script[3].dispatches == 1 && script[3].x0 == 7);
}

/* A unit that needs the guest's vector file and FP environment (here an FP
 * word) is linked to from a unit that sets up neither, as any other is: it
 * tests what its dispatch set up at its entry. Entered from the integer unit
 * it leaves before it ran anything, refunding its charge, and the dispatcher
 * enters it again with what it needs; the unit after it, entered from it, runs
 * in the same dispatch. The gadget reference checks the count, PC and
 * architectural state, including the vectors. */
void a_unit_that_needs_the_fp_state_is_linked_and_leaves_at_its_entry_without_it()
{
	constexpr std::uint32_t fadd_d0_d2_d1 = 0x1e61'2840U;
	Image image;
	image.put(0, {add_x0(1), branch_to(at(4), at(page))});
	image.put(page, {fadd_d0_d2_d1, branch_to(at(page + 4), at(page_two))});
	image.put(page_two, {add_x0(4), svc});
	auto cpu = fp_state(0x0040'0000U);  // Round the inexact sum upward.
	cpu.registers[0] = 0;
	const auto script = linked_fp_script<3>(image, 3, cpu);
	/* The three units' five instructions and the system call. */
	require(script[0].x0 == 5 && script[0].executed == 6);
	/* The first run passed both sites and made both links: the dispatcher
	 * entered each unit with what it needs. */
	require(script[0].counts.link_site_exits == 2 &&
		script[0].counts.links == 2 &&
		script[0].counts.link_refusals == 0 &&
		script[0].dispatches == 3);
	/* The next runs entered the first unit alone, went through the link to
	 * the FP unit, which left at its entry (nothing retired), and the
	 * dispatcher entered it: the two dispatches carry the three units. */
	for (int run = 1; run < 3; ++run)
		require(script[run].dispatches == 2 &&
			script[run].counts.links == 0 &&
			script[run].counts.link_refusals == 0);
}

/* A chain through an integer unit, entered by a dispatch that set up the
 * vectors, reaches the vector unit after it in the same dispatch: the units
 * are linked and the unit that needs the vectors finds them set up. */
void a_chain_with_the_vectors_links_through_an_integer_unit_into_a_vector_unit()
{
	constexpr std::uint32_t fadd_d0_d2_d1 = 0x1e61'2840U;
	constexpr std::uint32_t fadd_d4_d2_d1 = 0x1e61'2844U;
	Image image;
	image.put(0, {fadd_d0_d2_d1, branch_to(at(4), at(page))});
	image.put(page, {add_x0(1), branch_to(at(page + 4), at(page_two))});
	image.put(page_two, {fadd_d4_d2_d1, svc});
	auto cpu = fp_state(0x0040'0000U);
	cpu.registers[0] = 0;
	const auto [cold, warm] = linked_fp_script<2>(image, 3, cpu);
	require(cold.counts.links == 2 && cold.counts.link_refusals == 0);
	/* One dispatch for the three units, and nothing more to link. */
	require(warm.event == Event::system_call && warm.x0 == 1);
	require(warm.dispatches == 1 && warm.counts.links == 0 &&
		warm.counts.link_refusals == 0);
}

/* A unit that computes natively in floating point, entered through a link
 * from a unit that only holds the vectors (a vector load: the dispatch set up
 * the vectors alone), leaves at its entry: it runs only where the guest's FP
 * environment is live in the host, which the dispatcher then sets up. Run
 * under the vectors alone it would add in the host's rounding, not the
 * guest's. */
void a_native_fp_unit_entered_from_a_vectors_only_dispatch_leaves_at_its_entry()
{
	constexpr std::uint32_t ldr_q4_x1 = 0x3dc0'0024U;
	constexpr std::uint32_t fadd_d0_d2_d1 = 0x1e61'2840U;
	Image image;
	image.put(0, {ldr_q4_x1, branch_to(at(4), at(page))});
	image.put(page, {fadd_d0_d2_d1, svc});
	/* Round 1.0 plus the smallest denormal up to the next double. */
	const auto cpu = fp_state(0x0040'0000U);
	const auto script = linked_fp_script<3>(image, 2, cpu);
	std::uint64_t sum = 0;
	std::memcpy(&sum, script[2].cpu.vectors[0].bytes.data(), sizeof(sum));
	require(sum == 0x3ff0'0000'0000'0001ULL);
	require(script[0].counts.links == 1);
	/* Each later run was two dispatches: the vector load, and the FP unit the
	 * dispatcher entered after it left at its entry. */
	for (int run = 1; run < 3; ++run)
		require(script[run].dispatches == 2 &&
			script[run].counts.links == 0);
}

/* CBNZ Xrt, to. */
[[nodiscard]] constexpr std::uint32_t compare_branch_nonzero(
	unsigned rt, std::uint64_t from, std::uint64_t to) noexcept
{
	return 0xb500'0000U |
	       ((static_cast<std::uint32_t>((to - from) / 4U) & 0x7ffffU) << 5U) | rt;
}

/* A loop in two units, the second of which holds FP words after the loop's
 * exit (as a superblock takes on what follows a loop's exit): the units are
 * linked to each other, and a run of three thousand iterations, more than two
 * dispatches of 4,096 instructions, takes a handful of dispatches, where a
 * link refused for what the exit's words need sent every iteration through the
 * dispatcher. */
void a_loop_whose_unit_holds_fp_words_after_its_exit_is_linked()
{
	constexpr std::uint32_t sub_x2_one = 0xd100'0442U;
	constexpr std::uint32_t scvtf_d0_x2 = 0x9e62'0040U;
	Image image;
	/* P: add, b L.  L: sub, cbnz P, scvtf (the loop's exit), then the call. */
	image.put(0, {add_x0(1), branch_to(at(4), at(page))});
	image.put(page, {sub_x2_one,
			 compare_branch_nonzero(2, at(page + 4), at(0)),
			 scvtf_d0_x2, svc});
	auto cpu = fp_state(0);
	cpu.registers[0] = 0;
	cpu.registers[2] = 3000;
	const auto [cold, warm] = linked_fp_script<2>(image, 2, cpu);
	require(warm.event == Event::system_call && warm.x0 == 3000);
	/* 4 instructions a pass, then the exit's two: 12,002 in all, over three
	 * dispatches of 4,096, with a guard exit after each. */
	require(warm.executed == 12'002);
	require(cold.counts.link_refusals == 0 &&
		warm.counts.link_refusals == 0);
	require(warm.dispatches <= 8);
}

/* A unit with no store is linked to one that has them: the dispatch holds the
 * store publication for every unit it enters, so the links carry no store
 * need. A loop of a store-free unit and a unit that stores runs whole in the
 * dispatches that 4,096 instructions take, where the link between them used to
 * be refused and every pass went through the dispatcher. */
void a_store_free_unit_is_linked_to_a_unit_that_stores()
{
	constexpr std::uint32_t sub_x2_one = 0xd100'0442U;
	constexpr std::uint32_t str_x3_x1 = 0xf900'0023U;
	Image image;
	/* U: sub, add, b T.  T: str, cbnz U, then the system call. */
	image.put(0, {sub_x2_one, add_x0(1), branch_to(at(8), at(page))});
	image.put(page, {str_x3_x1, compare_branch_nonzero(2, at(page + 4), at(0)),
			 svc});
	Step cold;
	Step warm;
	Machine machine{next_generation++, image.words, data_pages, true, 2};
	auto executor = make_executor();
	for (auto *out : {&cold, &warm}) {
		auto cpu = initial_state();
		cpu.registers[0] = 0;
		cpu.registers[2] = 1200;
		cpu.pc = code_base;
		*out = checked_step(executor, machine, cpu);
	}

	require(warm.event == Event::system_call && warm.x0 == 1200);
	/* Five instructions a pass and the call: 6,000 in the units' own
	 * dispatches of 4,096 and what is left, whatever passes the cold run's
	 * dispatches made. */
	require(cold.counts.link_refusals == 0);
	require(warm.counts.link_refusals == 0 && warm.counts.links == 0);
	require(warm.dispatches <= 4);
}

/* The same for the indirect branch: a RET from a unit with no store to a
 * continuation that has one trains an entry of the table, and the second run
 * is a hit. */
void a_store_free_unit_trains_an_indirect_target_that_stores()
{
	constexpr std::uint32_t str_x3_x1 = 0xf900'0023U;
	Image image;
	/* A: bl F.  C (the return address): str, add, then the system call. */
	image.put(0, {branch_link_to(at(0), at(page)), str_x3_x1, add_x0(1), svc});
	image.put(page, {ret_x30});
	Step cold;
	Step warm;
	Machine machine{next_generation++, image.words, data_pages, true, 2};
	auto executor = make_executor();
	for (auto *out : {&cold, &warm}) {
		auto cpu = initial_state();
		cpu.registers[0] = 0;
		cpu.pc = code_base;
		*out = checked_step(executor, machine, cpu);
	}
	require(warm.x0 == 1 && warm.event == Event::system_call);
	require(cold.counts.indirect_misses == 1 &&
		cold.counts.indirect_trains == 1);
	require(warm.counts.indirect_misses == 0 && warm.dispatches == 1);
}

/* A site is linked only to a unit of its own mode: a guest whose top-byte
 * setting changed between the unit and the next dispatch gets a unit of the
 * other mode, which the site is not linked to. */
void a_site_is_not_linked_to_a_unit_of_another_mode()
{
	const auto image = three_units();
	std::uint64_t links{};
	std::uint64_t site_exits{};
	std::uint64_t refusals{};
	arm64::CpuState final_state;
	Machine machine{next_generation++, image.words, data_pages, true, 3};
	auto executor = make_executor();
	StaticGuestMemory memory;
	auto cpu = from_start();
	require(executor.begin_execution(machine.generation(), cpu.pc));
	const auto before = counts_of(executor);
	Event event = Event::continued;
	for (int block = 0; event == Event::continued && block < 8; ++block) {
		std::size_t executed = 0;
		/* The first unit ran with the setting off, the rest with it on. */
		cpu.tbi_enabled = block != 0;
		event = executor.run_block(cpu, memory, machine.generation(),
					   executed);
	}
	executor.end_execution();
	require(event == Event::system_call);
	const auto counts = counts_of(executor) - before;
	links = counts.links;
	site_exits = counts.link_site_exits;
	refusals = counts.link_refusals;
	final_state = cpu;
	auto expected = from_start();
	expected.registers[0] = 7;
	require(final_state.registers == expected.registers);
	require(final_state.pc == at(page_two + 8));
	/* The first site was never linked, and not even tried; the second was. */
	require(links == 1 && site_exits == 1 && refusals == 0);
}

/* The words of a call to a function and its return, which a RET leaves
 * through the table of indirect targets: a call on the last word of the
 * first page, the code after the return on the second page, and the
 * function (it adds one and returns) on the third. */
constexpr std::uint64_t call_at = page - 4;
constexpr std::uint64_t return_to = page;
[[nodiscard]] Image call_and_return(std::uint32_t after_return)
{
	Image image;
	image.put(call_at, {branch_link_to(at(call_at), at(page_two))});
	image.put(return_to, {after_return, svc});
	image.put(page_two, {add_x0(1), ret_x30});
	return image;
}

/* A RET that has trained the table runs the unit at its target without the
 * dispatcher; the target's code rewritten and published, it runs the new
 * code, not the unit that was trained. */
void a_return_to_a_rewritten_target_runs_the_new_code()
{
	Step script[4];
	const auto image = call_and_return(add_x0(2));
	Machine machine{next_generation++, image.words, data_pages, true, 3};
	auto executor = make_executor();
	for (int run_index = 0; run_index < 2; ++run_index) {
		auto cpu = from(at(call_at));
		script[run_index] = checked_step(executor, machine, cpu);
	}
	/* IC IVAU and ISB, for a program that rewrites its own code. */
	change_code(machine.generation(), at(return_to), add_x0(8));
	for (int run_index = 2; run_index < 4; ++run_index) {
		auto cpu = from(at(call_at));
		script[run_index] = checked_step(executor, machine, cpu);
	}

	require(script[1].x0 == 3 && script[2].x0 == 9 &&
		script[3].x0 == 9);
	/* The table was trained by the miss of the first run's return, and the
	 * second run's hit entered the unit at the return address in the same
	 * dispatch as the call and its function (the SVC after it is the legacy
	 * backend's). */
	require(script[0].counts.indirect_trains == 1);
	require(script[0].dispatches == 3 && script[1].dispatches == 1);
	/* The retirement of the unit at the return address cleared its entry,
	 * and no other unit was retired. */
	require(script[2].counts.indirect_clears == 1 &&
		script[2].counts.units_retired == 1);
	/* The run after the rewrite missed, and the miss trained the new unit. */
	require(script[2].counts.indirect_trains == 1);
	require(script[3].dispatches == 1);
}

[[nodiscard]] constexpr std::uint32_t adr(unsigned rd, std::uint64_t from,
					  std::uint64_t to) noexcept
{
	const auto offset = to - from;
	return 0x1000'0000U | (static_cast<std::uint32_t>(offset & 3U) << 29U) |
	       (static_cast<std::uint32_t>((offset >> 2U) & 0x7'ffffU) << 5U) | rd;
}

/* A program that rewrites a word of its own code and publishes it with the
 * instructions the architecture asks for (DC CVAU, IC IVAU, ISB) runs the
 * new code at the next RET to it, though an earlier RET had trained the
 * table for it: P is the RET's target twice, and a function of one add. */
void a_guest_that_rewrites_its_code_and_publishes_it_runs_the_new_code()
{
	constexpr std::uint32_t str_w2_x1 = 0xb900'0022U;
	constexpr std::uint32_t dc_cvau_x1 = 0xd50b'7b21U;
	constexpr std::uint32_t ic_ivau_x1 = 0xd50b'7521U;
	constexpr std::uint32_t dsb_ish = 0xd503'3b9fU;
	constexpr std::uint32_t isb = 0xd503'3fdfU;
	constexpr std::uint32_t movz_w2_low = 0x5280'0002U | (0x2000U << 5U);
	constexpr std::uint32_t movk_w2_high = 0x72a0'0002U | (0x9100U << 5U);
	static_assert(add_x0(8) == 0x9100'2000U);
	const auto target = at(page);
	Image image;
	image.put(0, {adr(9, at(0), at(12)), adr(30, at(4), target), ret_x30,
		      adr(1, at(12), target), movz_w2_low, movk_w2_high,
		      str_w2_x1, dc_cvau_x1, dsb_ish, ic_ivau_x1, dsb_ish, isb,
		      adr(9, at(48), at(60)), adr(30, at(52), target), ret_x30,
		      svc});
	image.put(page, {add_x0(1), branch_register(9)});
	Step script;
	Machine machine{next_generation++, image.words, data_pages, true, 3};
	auto executor = make_executor();
	auto cpu = from(at(0));
	script = step(executor, machine, cpu);
	/* The first run of the function added one, the second the new word's 8. */
	require(script.x0 == 9 && script.event == Event::system_call);
	require(script.executed == 20 && script.pc == at(64));
	/* The RET to P trained the table, and the publication retired the unit at
	 * P and cleared its entry. */
	require(script.counts.indirect_trains >= 1);
	require(script.counts.units_retired >= 1 &&
		script.counts.indirect_clears >= 1);
}

/* An entry trained in one address space is not an entry in another: the same
 * return address in a second space, with other code there, runs that code. */
void a_target_trained_in_one_address_space_misses_in_another()
{
	const auto first = call_and_return(add_x0(2));
	const auto second = call_and_return(add_x0(6));
	Step script[3];
	Machine one{next_generation++, first.words, data_pages, true, 3};
	Machine other{next_generation++, second.words, data_pages, true, 3};
	auto executor = make_executor();
	for (int run_index = 0; run_index < 2; ++run_index) {
		auto cpu = from(at(call_at));
		script[run_index] = checked_step(executor, one, cpu);
	}
	auto cpu = from(at(call_at));
	script[2] = checked_step(executor, other, cpu);

	require(script[1].x0 == 3 && script[2].x0 == 7);
	/* The first space had trained the table: its second run hit. */
	require(script[1].dispatches == 1);
	/* The second space's return missed and trained for itself. */
	require(script[2].counts.indirect_trains == 1);
}

/* A guest address that no entry may name is the dispatcher's: zero (a cleared
 * entry is zero, and a key of zero would run it), and an address with bits
 * above 47 set, which the probe's OR of the tag would otherwise merge into
 * the key of another target. */
void an_address_no_entry_may_name_is_the_dispatchers()
{
	const auto trained_target = at(return_to);
	for (const auto target : {std::uint64_t{0}, std::uint64_t{0x1000},
				  trained_target | (std::uint64_t{1} << 48U),
				  trained_target | (std::uint64_t{1} << 51U),
				  trained_target | (std::uint64_t{2} << 51U),
				  trained_target | (std::uint64_t{3} << 51U),
				  trained_target | (std::uint64_t{4} << 51U),
				  trained_target | (std::uint64_t{5} << 51U),
				  trained_target | (std::uint64_t{0x1ffU} << 51U)}) {
		Step result;
		const auto image = call_and_return(add_x0(2));
		Machine machine{next_generation++, image.words, data_pages,
				true, 3};
		auto executor = make_executor();
		/* The table holds the trained target. */
		for (int run_index = 0; run_index < 2; ++run_index) {
			auto cpu = from(at(call_at));
			(void)step(executor, machine, cpu);
		}
		/* The function's RET with x30 set to the address. */
		auto cpu = from(at(page_two));
		cpu.registers[30] = target;
		result =
			step(executor, machine, cpu);
		require(result.event == Event::memory_fault && result.pc == target &&
			result.executed == 2U && result.x0 == 1U);
	}
}

/* A unit across two pages is retired by a change to either: its entry in the
 * table goes with it. */
void a_change_on_a_units_second_page_clears_its_entries()
{
	/* The unit: the last two words of the first page and the first of the
	 * second, entered by a BR through x16. */
	const auto unit_at = page - 8;
	const auto target = at(unit_at);
	Image image;
	image.put(0, {move_immediate(16, static_cast<unsigned>(target & 0xffffU)),
		      0xf280'0000U |
			      static_cast<std::uint32_t>(((target >> 16U) & 0xffffU)
							 << 5U) |
			      16U | (1U << 21U),
		      branch_register(16)});
	image.put(unit_at, {add_x0(1), add_x0(2), add_x0(4), svc});
	Step script[4];
	Machine machine{next_generation++, image.words, data_pages, true, 2};
	auto executor = make_executor();
	for (int run_index = 0; run_index < 2; ++run_index) {
		auto cpu = from_start();
		script[run_index] = checked_step(executor, machine, cpu);
	}
	/* The unit's third word is on the second page. */
	change_code(machine.generation(), at(page), add_x0(16));
	for (int run_index = 2; run_index < 4; ++run_index) {
		auto cpu = from_start();
		script[run_index] = checked_step(executor, machine, cpu);
	}

	require(script[1].x0 == 7 && script[2].x0 == 19);
	/* The second run entered the unit from the table. */
	require(script[1].dispatches < script[0].dispatches);
	require(script[2].counts.units_retired == 1 &&
		script[2].counts.indirect_clears == 1);
	require(script[3].dispatches < script[2].dispatches);
}

/* The table keeps a list of 1,024 entries a pass has to look at; the 1,025th
 * trained is beyond it, and a pass then looks at every entry: the unit of that
 * last entry, retired by a change, is not entered from the table. */
void an_entry_beyond_the_list_is_cleared_when_its_unit_is_retired()
{
	constexpr std::uint64_t trained = 1025;
	constexpr std::uint64_t first = page;
	const auto target = [&](std::uint64_t index) {
		return at(first + 8U * index);
	};
	Image image;
	image.put(0, {branch_register(1)});
	for (std::uint64_t index = 0; index < trained; ++index)
		image.put(first + 8U * index, {add_x0(1), svc});
	Step last[2];
	Machine machine{next_generation++, image.words, data_pages, true, 4};
	auto executor = make_executor();
	const auto jump_to = [&](std::uint64_t to) {
		auto cpu = from(at(0));
		cpu.registers[1] = to;
		return step(executor, machine, cpu);
	};
	for (std::uint64_t entry = 0; entry < trained; ++entry) {
		const auto result = jump_to(target(entry));
		require(result.x0 == 1);
		require(result.counts.indirect_trains == 1);
	}
	/* The last unit is alone on its page: its entry is the 1,025th. */
	change_code(machine.generation(), target(trained - 1), add_x0(8));
	auto last_cpu = from(at(0));
	last_cpu.registers[1] = target(trained - 1);
	last[0] = checked_step(executor, machine, last_cpu);
	auto first_cpu = from(at(0));
	first_cpu.registers[1] = target(0);
	last[1] = checked_step(executor, machine, first_cpu);
	require(last[0].x0 == 8 && last[1].x0 == 1);
	/* One unit was retired, and its entry was the only one it owned. */
	require(last[0].counts.units_retired == 1 &&
		last[0].counts.indirect_clears == 1);
}

/* A flush of the whole address space names no range (a zero-length one): the
 * patches of the address space go, and the units run the code that is mapped
 * now, not the unit a patch still named. The rule is held twice, by the legacy
 * pass that re-epochs the context (which v2 then follows) and by v2's own
 * check of the ranges it is given. Over a history that no publication
 * extends between the two reads a mutant that removes either alone is
 * equivalent, and this row is red when both are missing; the next row is the
 * one a publication between the reads reaches, and it needs v2's own. */
void a_flush_of_the_whole_space_wipes_the_links_of_its_context()
{
	std::uint64_t final_x0{};
	Image image;
	image.put(0, {add_x0(1), branch_to(at(4), at(page))});
	image.put(page, {add_x0(2), svc});
	Machine machine{next_generation++, image.words, data_pages, true, 2};
	auto executor = make_executor();
	auto cold_cpu = from_start();
	(void)step(executor, machine, cold_cpu);
	auto warm_cpu = from_start();
	const auto warm = step(executor, machine, warm_cpu);
	require(warm.x0 == 3);
	/* The second unit's word differs where the space is mapped again. */
	machine.put_code32(page, add_x0(8));
	machine.flush_and_remap_code();
	auto cpu = from_start();
	final_x0 = step(executor, machine, cpu).x0;
	require(final_x0 == 9);
}

/* A publication of the whole address space: the kernel wrote a page through
 * an alias of a frame it does not name, which no range can name (one of no
 * length). */
void publish_the_whole_space(unsigned long generation)
{
	require(darwin_uml_static_vm_invalidate_code_frame(
			generation, at(2 * page), 4, -1, 0) == 0);
}

/* The hook of a diagnostics executor, which v2 calls between the dispatch's
 * read of the history for the legacy links and its own: it publishes the
 * whole space once, as another vCPU's publication may at that moment. */
struct PublishBetweenReads final {
	unsigned long generation{};
	bool armed{};

	static void fire(void *self)
	{
		auto &state = *static_cast<PublishBetweenReads *>(self);
		if (!state.armed)
			return;
		state.armed = false;
		publish_the_whole_space(state.generation);
	}
};

/* The history the dispatch read for the legacy links held a range no unit
 * touches; the whole space is published before v2 reads it for its own, so v2
 * is given a range of no length that no range-wise retirement can honour: it
 * wipes the context, and the callee, which a register branch reaches through
 * the table of indirect targets, is looked up again and made from the code
 * that is mapped now. A v2 that took that range for an empty one would enter
 * the callee it has, as it was (a lookup, which the dispatcher makes for
 * the unit it enters, finds a stale block; the table does not). */
void a_whole_space_publication_between_the_two_history_reads_wipes_the_links()
{
	std::uint64_t final_x0{};
	Image image;
	image.put(0, {add_x0(1), adr(16, at(4), at(page)),
		      branch_register(16)});
	image.put(page, {add_x0(2), svc});
	image.put(2 * page, {add_x0(16), svc});
	Machine machine{next_generation++, image.words, data_pages, true, 3};
	PublishBetweenReads between{machine.generation(), false};
	auto executor = make_with(
		{.before_v2_history_read = &PublishBetweenReads::fire,
		 .before_v2_history_read_context = &between});
	/* A unit on a third page, which a range can name. */
	auto third_cpu = from(at(2 * page));
	require(step(executor, machine, third_cpu).x0 == 16);
	auto cold_cpu = from_start();
	(void)step(executor, machine, cold_cpu);
	auto warm_cpu = from_start();
	require(step(executor, machine, warm_cpu).x0 == 3);
	/* The second unit's word differs where the space is mapped (not
	 * published), and the third page is changed and published. */
	machine.put_code32(page, add_x0(8));
	change_code(machine.generation(), at(2 * page), add_x0(32));
	/* The publication follows the dispatch's read of that range: at
	 * the hook for v2, and before the run for legacy, which reads
	 * the history once. */
	between.armed = true;
	auto cpu = from_start();
	final_x0 = step(executor, machine, cpu).x0;
	require(!between.armed);
	require(final_x0 == 9);
}

/* An indirect entry is trained for any target but one only a dispatch may
 * enter: a unit of vector words reached by a register branch from a unit that
 * loads no vectors misses the first time and is a hit after it, and the hit
 * leaves at the unit's entry (it tests what its dispatch set up, and the
 * dispatcher enters it again with the vectors loaded), so it never runs with
 * the host's vector registers as the last run left them, not the guest's. */
void an_indirect_target_that_needs_the_vectors_is_trained_and_leaves_at_its_entry_without_them()
{
	constexpr std::uint32_t add_v0_4s_v1_v2 = 0x4ea2'8420U;
	Image image;
	image.put(0, {adr(16, at(0), at(page)), branch_register(16)});
	image.put(page, {add_v0_4s_v1_v2, svc});
	Result runs[3];
	Machine machine{next_generation++, image.words, data_pages, true, 2};
	auto executor = make_executor();
	for (int pass = 0; pass < 3; ++pass) {
		auto cpu = fp_state(0);
		/* The guest's vector v1 differs from one run to the next. */
		cpu.vectors[1].bytes[0] = static_cast<std::byte>(37 * pass + 1);
		const auto expected = reference_result(machine, cpu);
		runs[pass] = run(executor, machine, cpu);
		require_same(expected, runs[pass]);
	}
	for (int pass = 0; pass < 3; ++pass) {
		require(runs[pass].event == Event::system_call &&
			runs[pass].executed == 4 && runs[pass].cpu.pc == at(page + 8));
		if (pass == 0) {
			/* The first run missed and trained the vector unit. */
			require(runs[pass].v2_counts.indirect_misses >= 1);
			require(runs[pass].v2_counts.indirect_trains >= 1);
		} else {
			/* The others were hits that left at the unit's entry: the
			 * integer unit, then the vector unit by a dispatch. */
			require(runs[pass].v2_counts.indirect_misses == 0);
			require(runs[pass].v2_counts.dispatches == 2);
		}
	}
}

/* An entry trained by a dispatch that set up nothing is a hit for one that set
 * up the vectors and the FP environment: the keys of an executor's context do
 * not carry what a dispatch sets up. */
void an_indirect_entry_trained_by_one_dispatch_is_a_hit_for_another_that_set_up_more()
{
	constexpr std::uint32_t fadd_d0_d2_d1 = 0x1e61'2840U;
	Image image;
	/* X: adr x16, T, br x16.  Y: fadd, adr x16, T, br x16.  T: add, svc. */
	image.put(0, {adr(16, at(0), at(2 * page)), branch_register(16)});
	image.put(page, {fadd_d0_d2_d1, adr(16, at(page + 4), at(2 * page)),
			 branch_register(16)});
	image.put(2 * page, {add_x0(4), svc});
	Step runs[3];
	Machine machine{next_generation++, image.words, data_pages, true, 3};
	auto executor = make_executor();
	unsigned pass = 0;
	for (const auto start : {code_base, code_base + page, code_base + page}) {
		auto cpu = fp_state(0);
		cpu.pc = start;
		runs[pass++] = checked_step(executor, machine, cpu);
	}

	/* X trained T. Y's dispatch set up more, and its indirect branch hit. */
	require(runs[0].counts.indirect_trains == 1);
	require(runs[1].counts.indirect_misses == 0);
	require(runs[2].counts.indirect_misses == 0 &&
		runs[2].dispatches == 1);
}

/* The address spaces of an executor beyond its link contexts (64) take
 * the contexts of earlier ones. */
constexpr int link_contexts = 64;

[[nodiscard]] Step run_with_fpcr(JitExecutor &executor, const Machine &machine,
				 std::uint32_t fpcr)
{
	auto cpu = from_start();
	cpu.fpcr = fpcr;
	return step(executor, machine, cpu);
}

/* The program of the next two rows: two units on two pages, the first
 * adding 1 and branching to the second, which adds 2 and ends at an SVC. */
[[nodiscard]] Image two_units()
{
	Image image;
	image.put(0, {add_x0(1), branch_to(at(4), at(page))});
	image.put(page, {add_x0(2), svc});
	return image;
}

/* How the run that takes the owner's context takes it with no v2 dispatch:
 * a trapping FP environment and a single step (both take the one-instruction
 * path), and a PC with a bit a translation key reserves (it faults before
 * any lookup). */
enum class Displacement { fp_trap, single_step, reserved_pc };
constexpr Displacement displacements[] = {
	Displacement::fp_trap, Displacement::single_step,
	Displacement::reserved_pc};

void displacing_run(JitExecutor &executor, const Machine &machine,
		    Displacement how)
{
	switch (how) {
	case Displacement::fp_trap:
		(void)run_with_fpcr(executor, machine, 1U << 8U);
		return;
	case Displacement::single_step:
		executor.set_single_step(true);
		(void)run_with_fpcr(executor, machine, 0);
		executor.set_single_step(false);
		return;
	case Displacement::reserved_pc: {
		auto cpu = from(code_base | (std::uint64_t{1} << 63));
		(void)step(executor, machine, cpu);
		return;
	}
	}
}

/* Runs an address space G warm, then 64 others through the same executor,
 * the last of them (H) in a run that reaches no v2 dispatch and so takes G's
 * link context. Returns the other spaces' machines, H last, to keep them
 * alive. */
[[nodiscard]] std::vector<std::unique_ptr<Machine>> displace_the_owner(
	JitExecutor &executor, Displacement how)
{
	std::vector<std::unique_ptr<Machine>> others;
	for (int index = 0; index < link_contexts - 1; ++index) {
		others.push_back(std::make_unique<Machine>(
			next_generation++, std::vector<std::uint32_t>{svc}));
		(void)run_with_fpcr(executor, *others.back(), 0);
	}
	others.push_back(std::make_unique<Machine>(
		next_generation++, std::vector<std::uint32_t>{svc}));
	displacing_run(executor, *others.back(), how);
	return others;
}

/* A link context given to another address space in a run that has no v2
 * dispatch loses its old owner's patches before any unit is entered again:
 * the owner, back in another context, runs the code it has now, not a unit
 * that a patch still names and nothing retired. */
void a_displaced_owners_patches_are_gone_before_it_runs_again()
{
	for (const auto how : displacements) {
		std::uint64_t final_x0{};
		const auto image = two_units();
		Machine g{next_generation++, image.words, data_pages,
			  true, 2};
		auto executor = make_executor();
		(void)run_with_fpcr(executor, g, 0);
		const auto warm = run_with_fpcr(executor, g, 0);
		require(warm.x0 == 3);
		const auto others = displace_the_owner(executor, how);
		/* G's second unit changes while G is away, and is
		 * published. */
		write_mapped32(g.generation(), at(page), add_x0(8));
		require(darwin_uml_static_vm_invalidate_code_generation(
				g.generation(), at(page), 4) == 0);
		final_x0 =
			run_with_fpcr(executor, g, 0).x0;
		require(final_x0 == 9);
	}
}

/* The same displacement, then the owner again, the displacing space in a v2
 * run, and a change to the owner's code: the retirement of the owner's
 * units ends (a unit listed in two contexts once pointed at itself). A
 * pass that does not end is cut off by an alarm, which fails the row. */
void a_displaced_owner_returning_does_not_make_a_unit_list_loop()
{
	struct Alarm final {
		static void fire(int)
		{
			constexpr char text[] = "a link pass did not end\n";
			(void)!::write(2, text, sizeof(text) - 1);
			std::abort();
		}
	};
	std::signal(SIGALRM, &Alarm::fire);
	for (const auto how : displacements) {
		std::uint64_t final_x0{};
		const auto image = two_units();
		Machine g{next_generation++, image.words, data_pages,
			  true, 2};
		auto executor = make_executor();
		(void)run_with_fpcr(executor, g, 0);
		(void)run_with_fpcr(executor, g, 0);
		const auto others = displace_the_owner(executor, how);
		/* G comes back in another context, the displacing
		 * space runs a v2 dispatch, and G runs again. */
		(void)run_with_fpcr(executor, g, 0);
		(void)run_with_fpcr(executor, *others.back(), 0);
		(void)run_with_fpcr(executor, g, 0);
		/* A change to the last word of G's first unit's page. */
		require(darwin_uml_static_vm_invalidate_code_generation(
				g.generation(), at(2 * page - 8), 4) == 0);
		::alarm(20);
		final_x0 =
			run_with_fpcr(executor, g, 0).x0;
		::alarm(0);
		require(final_x0 == 3);
	}
}

/* A fused exclusive run with a side exit puts the registers it wrote and
 * the flags it set back from CpuState when the exit is taken, and CpuState is
 * where a dispatch left them: so only a dispatch may enter the unit. The
 * caller stores (so that the run's store publication is one it sets up),
 * writes a register or the flags the run writes too, and transfers to the run
 * by a direct branch or a register one; the run's load is non-zero, so its
 * branch leaves it. Two passes: the second is the one a link or an indirect
 * entry would serve. */
void a_run_with_a_side_exit_enters_from_the_dispatcher_only(bool flags,
							    bool through_register)
{
	constexpr std::uint32_t str_x9_x1_16 = 0xf900'0829U;
	constexpr std::uint32_t add_x7_10 = 0x9100'28e7U;
	constexpr std::uint32_t add_x7_1 = 0x9100'04e7U;
	constexpr std::uint32_t cmp_x7_0 = 0xf100'00ffU;
	constexpr std::uint32_t cmp_x3_0 = 0xf100'007fU;
	constexpr std::uint32_t ldxr_x3_x1 = 0xc85f'7c23U;
	constexpr std::uint32_t stxr_w5_x7_x1 = 0xc805'7c27U;
	constexpr std::uint32_t cbnz_x3_3 = 0xb500'0063U;
	constexpr std::uint32_t cbnz_x3_4 = 0xb500'0083U;
	Image image;
	image.put(0, {str_x9_x1_16, flags ? cmp_x7_0 : add_x7_10,
		      through_register ? branch_register(2)
				       : branch_to(at(8), at(page))});
	if (flags)
		image.put(page, {ldxr_x3_x1, cbnz_x3_4, cmp_x3_0, stxr_w5_x7_x1,
				 svc, svc});
	else
		image.put(page, {ldxr_x3_x1, add_x7_1, cbnz_x3_3, stxr_w5_x7_x1,
				 svc, svc});
	std::uint64_t x7[2]{};
	std::uint32_t nzcv[2]{};
	std::size_t executed[2]{};
	Machine machine{next_generation++, image.words, data_pages, true, 2};
	auto executor = make_executor();
	for (int pass = 0; pass < 2; ++pass) {
		auto cpu = initial_state();
		cpu.registers[2] = at(page);
		cpu.registers[7] = flags ? 5U : 0x107U;
		/* Z is set at the entry. */
		cpu.nzcv = flags ? 0x4000'0000U : 0U;
		const auto result = run(executor, machine, cpu);
		x7[pass] = result.cpu.registers[7];
		nzcv[pass] = result.cpu.nzcv;
		executed[pass] = result.executed;
	}
	for (int pass = 0; pass < 2; ++pass) {
		require(flags ? nzcv[pass] == 0x2000'0000U : x7[pass] == 0x112U);
		require(executed[pass] == executed[0]);
	}
	/* The register is the caller's and the run's, and the flags the run left
	 * are the caller's (the run's own comparison is after its exit). */

}

void a_run_with_a_side_exit_is_not_entered_through_a_branch_with_a_register_the_caller_wrote()
{
	a_run_with_a_side_exit_enters_from_the_dispatcher_only(false, false);
}

void a_run_with_a_side_exit_is_not_entered_through_a_register_branch()
{
	a_run_with_a_side_exit_enters_from_the_dispatcher_only(false, true);
}

void a_run_with_a_side_exit_is_not_entered_with_the_flags_the_caller_set()
{
	a_run_with_a_side_exit_enters_from_the_dispatcher_only(true, false);
}

/* More changes than the history holds are the wipe: every patch of the
 * address space is restored, so a caller that was linked to a callee whose
 * code changed runs the callee's new code. */
void a_lost_history_wipe_restores_the_link_to_a_changed_callee()
{
	const auto image = three_units();
	Step script[4];
	Machine machine{next_generation++, image.words, data_pages, true, 4};
	auto executor = make_executor();
	auto cpu = from_start();
	script[0] = checked_step(executor, machine, cpu);
	cpu = from_start();
	script[1] = checked_step(executor, machine, cpu);
	/* The callee's code changes, and more changes follow than the
	 * history of ranges holds, on a page no unit is on. */
	write_mapped32(machine.generation(), at(page_two), add_x0(9));
	for (unsigned change = 0; change < 40; ++change)
		darwin_uml_static_vm_invalidate_code(at(3 * page));
	cpu = from_start();
	script[2] = checked_step(executor, machine, cpu);
	cpu = from_start();
	script[3] = checked_step(executor, machine, cpu);

	require(script[1].x0 == 7 && script[2].x0 == 12 &&
		script[3].x0 == 12);
	require(script[2].counts.link_wipes == 1 &&
		script[2].counts.ranged_passes == 0);
	/* The wiped links are made again by the run that revalidated the units. */
	require(script[3].dispatches == 1);
}

} // namespace

int main(int argc, char **argv)
{
	const uml::testing::RuntimeTestRoute runtime_route;
	require(arm64::set_jit_cache_budget(256U * 1024U * 1024U, 2));
	require(jit_available() == 1);
	if (argc > 1)
		only_row = argv[1];
	std::signal(SIGABRT, &report_row);
	ROW(a_linked_chain_is_entered_once_and_retires_exactly);
	ROW(a_linked_vector_load_fault_preserves_the_committed_prefix);
	ROW(a_linked_cold_load_preserves_the_frame_and_fault_prefix);
	ROW(a_loop_of_linked_units_returns_after_four_thousand_ninety_six);
	ROW(a_pool_of_one_edge_refuses_the_second_link_and_the_dispatcher_resets);
	ROW(a_changed_target_is_recompiled_and_its_source_unlinked);
	ROW(a_unit_on_a_changed_page_with_its_own_words_unchanged_is_recompiled);
	ROW(a_unit_that_needs_the_fp_state_is_linked_and_leaves_at_its_entry_without_it);
	ROW(a_chain_with_the_vectors_links_through_an_integer_unit_into_a_vector_unit);
	ROW(a_native_fp_unit_entered_from_a_vectors_only_dispatch_leaves_at_its_entry);
	ROW(a_loop_whose_unit_holds_fp_words_after_its_exit_is_linked);
	ROW(a_store_free_unit_is_linked_to_a_unit_that_stores);
	ROW(a_store_free_unit_trains_an_indirect_target_that_stores);
	ROW(a_site_is_not_linked_to_a_unit_of_another_mode);
	ROW(a_return_to_a_rewritten_target_runs_the_new_code);
	ROW(a_guest_that_rewrites_its_code_and_publishes_it_runs_the_new_code);
	ROW(a_target_trained_in_one_address_space_misses_in_another);
	ROW(an_address_no_entry_may_name_is_the_dispatchers);
	ROW(a_change_on_a_units_second_page_clears_its_entries);
	ROW(an_entry_beyond_the_list_is_cleared_when_its_unit_is_retired);
	ROW(a_lost_history_wipe_restores_the_link_to_a_changed_callee);
	ROW(a_run_with_a_side_exit_is_not_entered_through_a_branch_with_a_register_the_caller_wrote);
	ROW(a_run_with_a_side_exit_is_not_entered_through_a_register_branch);
	ROW(a_run_with_a_side_exit_is_not_entered_with_the_flags_the_caller_set);
	ROW(a_flush_of_the_whole_space_wipes_the_links_of_its_context);
	ROW(a_whole_space_publication_between_the_two_history_reads_wipes_the_links);
	ROW(an_indirect_target_that_needs_the_vectors_is_trained_and_leaves_at_its_entry_without_them);
	ROW(an_indirect_entry_trained_by_one_dispatch_is_a_hit_for_another_that_set_up_more);
	ROW(a_displaced_owners_patches_are_gone_before_it_runs_again);
	ROW(a_displaced_owner_returning_does_not_make_a_unit_list_loop);
	if (rows_run == 0) {
		std::fprintf(stderr, "no row matches \"%s\"\n", only_row);
		return 1;
	}
	return 0;
}
