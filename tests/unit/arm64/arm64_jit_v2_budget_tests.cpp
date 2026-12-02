// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * What an executor of the v2 backend does at a budget that does not fund the
 * v2 tables (jit_cache_geometry.hpp): it runs the legacy backend, and gives
 * the same results; and at the smallest budget that does fund them it runs
 * v2 with the code arena at its floor. The budget is process-wide and set
 * once, so each case is a process: "window" (the default) and "floor" name the
 * budget.
 */
#include "arm64_jit_v2_rows.hpp"

namespace {

using namespace v2_rows;

/* One executor's budget in bytes: inside the window where the legacy
 * geometry's cache leaves no arena for the v2 tables, and the smallest budget
 * that funds them (the pins of arm64_jit_cache_geometry_tests.cpp). */
constexpr std::size_t window_budget = 3'700'000U;
constexpr std::size_t floor_budget = 1'041'880U;

struct Outcome final {
	std::uint64_t x0{};
	Event event{};
	std::uint64_t v2_dispatches{};
};

[[nodiscard]] Outcome run_program(JitBackend backend)
{
	std::vector<std::uint32_t> words{0x9100'0400U, 0x9100'0400U, svc};
	Machine machine{next_generation++, words, data_pages, true, 1};
	auto executor = make_executor(backend);
	auto cpu = initial_state();
	cpu.registers[0] = 0;
	const auto result = run(executor, machine, cpu);
	return {result.cpu.registers[0], result.event,
		result.v2_counts.dispatches};
}

void a_budget_that_does_not_fund_v2_runs_the_legacy_backend()
{
	const auto legacy = run_program(JitBackend::legacy);
	const auto asked_for_v2 = run_program(JitBackend::v2);
	require(legacy.x0 == 2 && asked_for_v2.x0 == legacy.x0 &&
		asked_for_v2.event == legacy.event);
	require(asked_for_v2.v2_dispatches == 0);
}

void the_smallest_budget_that_funds_v2_runs_it_with_the_arena_at_its_floor()
{
	const auto legacy = run_program(JitBackend::legacy);
	const auto v2 = run_program(JitBackend::v2);
	require(legacy.x0 == 2 && v2.x0 == legacy.x0 && v2.event == legacy.event);
	require(v2.v2_dispatches != 0);
}

} // namespace

int main(int argc, char **argv)
{
	const uml::testing::RuntimeTestRoute runtime_route;
	const bool floor = argc > 1 && std::strcmp(argv[1], "floor") == 0;
	const bool window = !floor && (argc == 1 || std::strcmp(argv[1], "window") == 0);
	require(window || floor);
	require(arm64::set_jit_cache_budget(window ? window_budget : floor_budget, 1));
	require(jit_available() == 1);
	std::signal(SIGABRT, &report_row);
	if (window)
		ROW(a_budget_that_does_not_fund_v2_runs_the_legacy_backend);
	else
		ROW(the_smallest_budget_that_funds_v2_runs_it_with_the_arena_at_its_floor);
	return 0;
}
