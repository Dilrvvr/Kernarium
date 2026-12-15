// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * At each budget the v2 executor runs cached and stepped units and serves
 * late AArch32 entry. Forced legacy also executes cold indirect branches.
 * Each budget runs in a process of its own.
 */
#include "arm64_jit_budget_fixture.hpp"
#include "arm64_jit_v2_rows.hpp"
#include "cpu/arm64/aarch32/guest_key.hpp"

#include <string_view>

namespace {

using namespace v2_rows;

/* One executor's budget, including the previous gap with AOT, the floor,
 * and the tiny, compact and production tiers. */
constexpr std::size_t window_budget = 3'700'000U;
constexpr std::size_t floor_budget = 825'944U;
constexpr std::size_t mib = 1024U * 1024U;

struct Outcome final {
	std::uint64_t x0{};
	std::uint64_t pc{};
	Event event{};
	std::uint64_t v2_dispatches{};
	std::uint64_t single_units{};
	std::size_t executed{};
};

[[nodiscard]] Outcome run_program(bool stepped = false)
{
	std::vector<std::uint32_t> words{0x9100'0400U, 0x9100'0400U, svc};
	Machine machine{next_generation++, words, data_pages, true, 1};
	auto executor = make_executor();
	executor.set_single_step(stepped);
	auto cpu = initial_state();
	cpu.registers[0] = 0;
	const auto result = run(executor, machine, cpu);
	return {result.cpu.registers[0], result.cpu.pc, result.event,
		result.v2_counts.dispatches, result.v2_counts.single_units,
		result.executed};
}

void cached_and_stepped_units_run_at_this_budget()
{
	const auto v2 = run_program();
	require(v2.x0 == 2 && v2.event == Event::system_call &&
		v2.executed == 3 && v2.pc == code_base + 12,
		"budgeted v2 unit lost architectural progress");
	require(v2.v2_dispatches != 0);
	/* Stepped, each word of the program (the system call too) is a unit of
	 * its own. */
	const auto stepped = run_program(true);
	require(stepped.event == Event::system_call && stepped.executed == 3 &&
		stepped.pc == code_base + 12,
		"budgeted v2 stepping lost architectural progress");
	require(stepped.x0 == 2);
	require(stepped.single_units == 3);
}

void late_a32_and_indirect_branches_run_at_this_budget()
{
	using arm64::aarch32::a32_key;
	using arm64::aarch32::t32_key;
	const std::vector<std::uint32_t> words{
		0x9100'0400U, svc, 0xd65f'03c0U, // A64 ADD, SVC, RET
		0xe280'0001U, 0xe12f'ff1eU, 0xef00'0000U, // A32 ADD, BX LR, SVC
		0x4770'3001U, 0xbf00'df00U,             // T32 ADD, BX LR, SVC, NOP
	};
	Machine machine{next_generation++, words, data_pages, true, 1};
	auto executor = make_executor();
	auto cpu = initial_state();
	cpu.pc = code_base;
	cpu.registers[0] = 0;
	uml::memory::StaticGuestMemory memory;
	require(executor.begin_execution(machine.generation(), cpu.pc));
	std::size_t retired = 0;
	require(executor.run_block(cpu, memory, machine.generation(), retired) ==
		Event::system_call);
	require(retired == 2 && cpu.registers[0] == 1);
	cpu.pc = code_base + 8;
	cpu.registers[30] = code_base + 4;
	require(executor.run_block(cpu, memory, machine.generation(), retired) ==
		Event::continued);
	require(retired == 1 && cpu.pc == code_base + 4);

	cpu.pc = a32_key(code_base + 12);
	cpu.registers[14] = code_base + 20;
	require(executor.run_a32_block(cpu, memory, machine.generation(), retired) ==
		Event::continued);
	require(retired == 2 && cpu.registers[0] == 2 &&
		cpu.pc == a32_key(code_base + 20));
	require(executor.run_a32_block(cpu, memory, machine.generation(), retired) ==
		Event::system_call);
	require(retired == 1);

	cpu.pc = t32_key(code_base + 24);
	cpu.registers[14] = (code_base + 28) | 1U;
	require(executor.run_a32_block(cpu, memory, machine.generation(), retired) ==
		Event::continued);
	require(retired == 2 && cpu.registers[0] == 3 &&
		cpu.pc == t32_key(code_base + 28),
		"late Thumb entry did not retire through its indirect branch");
	require(executor.run_a32_block(cpu, memory, machine.generation(), retired) ==
		Event::system_call);
	require(retired == 1 && cpu.pc == t32_key(code_base + 30),
		"late Thumb SVC did not retire at the budgeted entry");
	const auto diag = executor.cache_validation_diagnostics();
	require(diag.v2_dispatches != 0);
	const auto legacy = arm64::jit_cache_geometry();
	const bool tiny = legacy.allowance < 4U * mib;
	require((diag.compile_arena_capacity == 0) == tiny);
	require((diag.direct_link_table_capacity == 0) == tiny);
	require((executor.indirect_link_diagnostics().table_capacity == 0) == tiny);
	executor.end_execution();
}

} // namespace

int main(int argc, char **argv)
{
	const uml::testing::RuntimeTestRoute runtime_route;
	const std::string_view tier_name = argc > 1 ? argv[1] : "window";
	std::size_t budget = 0;
	if (tier_name == "window")
		budget = uml::testing::jit_budget_for_aot_fixture(window_budget, 1);
	else if (tier_name == "floor")
		budget = floor_budget;
	else if (tier_name == "tiny")
		budget = 2U * mib;
	else if (tier_name == "compact")
		budget = 4U * mib + arm64::jit_cache_aot_charge(160U * mib, 1);
	else if (tier_name == "phone")
		budget = 160U * mib;
	require(budget != 0 && arm64::set_jit_cache_budget(budget, 1));
	require(jit_available() == 1);
	std::signal(SIGABRT, &report_row);
	ROW(cached_and_stepped_units_run_at_this_budget);
	ROW(late_a32_and_indirect_branches_run_at_this_budget);
	return 0;
}
