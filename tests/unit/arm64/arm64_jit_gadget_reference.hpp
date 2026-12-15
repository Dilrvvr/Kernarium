// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "arm64_jit_v2_rows.hpp"
#include "cpu/engine_factory.hpp"

#include <optional>

namespace v2_rows {

/* The gadget engine's run of `cpu` to its first exit. `memory` is the one this
 * engine ran with before, as the runtime's ThreadExecutionState pairs one
 * engine with one StaticGuestMemory: the gadget executor prepares a memory
 * only when the address space or its mappings change, so a fresh one at a
 * later entry into the same address space fetches from none. */
template <typename MachineType>
[[nodiscard]] uml::cpu::ExecutionResult run_gadget_reference(
	uml::cpu::CpuEngine &engine, StaticGuestMemory &memory,
	const MachineType &machine, arm64::CpuState &cpu, bool single_step = false)
{
	uml::cpu::ExecutionRequest request{
		.cpu = cpu,
		.memory = memory,
		.translated_memory = &memory,
		.generation = machine.generation(),
		.instruction_budget = std::size_t{1} << 24,
		.single_step = single_step,
	};
	return engine.run(request);
}

[[nodiscard]] inline Event reference_event(uml::cpu::ExitReason reason)
{
	using enum uml::cpu::ExitReason;
	switch (reason) {
	case system_call: return Event::system_call;
	case memory_fault: return Event::memory_fault;
	case illegal_instruction: return Event::illegal_instruction;
	case breakpoint: return Event::breakpoint;
	case floating_point_trap: return Event::floating_point_trap;
	case pc_alignment: return Event::pc_alignment;
	case sme_access: return Event::sme_access;
	case single_step: return Event::continued;
	default:
		std::fprintf(stderr, "unexpected gadget exit reason %u\n", unsigned(reason));
		require(false, "unexpected exit from the gadget reference");
		return Event::fatal;
	}
}

[[nodiscard]] inline Result gadget_result(uml::cpu::CpuEngine &engine,
	StaticGuestMemory &memory, const Machine &machine, arm64::CpuState cpu)
{
	const auto exit = run_gadget_reference(engine, memory, machine, cpu);
	return {
		.event = reference_event(exit.reason),
		.executed = exit.retired_instructions,
		.fault_address = exit.fault.address,
		.fault_access = uml::memory::translated_access(exit.fault.access),
		.fault_alignment = exit.fault.alignment,
		.cpu = cpu,
		.syndrome = exit.syndrome,
		.data = machine.data(),
		.code = machine.code(),
	};
}

template <typename Prepare>
[[nodiscard]] Result compare_with_gadgets(const std::vector<std::uint32_t> &words,
	arm64::CpuState cpu, Prepare prepare, std::size_t blocks = 64)
{
	Machine reference{next_generation++, words};
	Machine candidate{next_generation++, words};
	prepare(reference);
	prepare(candidate);
	auto gadgets = uml::cpu::make_cpu_engine(uml::cpu::EngineKind::gadgets);
	StaticGuestMemory memory;
	const auto expected = gadget_result(*gadgets, memory, reference, cpu);
	auto executor = make_executor();
	const auto actual = run(executor, candidate, cpu, blocks);
	require_same(expected, actual);
	return actual;
}

[[nodiscard]] inline Result compare_with_gadgets(
	const std::vector<std::uint32_t> &words, arm64::CpuState cpu)
{
	return compare_with_gadgets(words, cpu, [](Machine &) {});
}

struct GadgetComparedRuns final {
	Result v2_cold;
	Result v2_warm;
};

[[nodiscard]] inline GadgetComparedRuns compare_cold_and_warm_with_gadgets(
	const std::vector<std::uint32_t> &words, const arm64::CpuState &initial)
{
	Machine reference{next_generation++, words};
	Machine candidate{next_generation++, words};
	auto gadgets = uml::cpu::make_cpu_engine(uml::cpu::EngineKind::gadgets);
	auto executor = make_executor();
	StaticGuestMemory memory;
	GadgetComparedRuns runs;
	for (auto *actual : {&runs.v2_cold, &runs.v2_warm}) {
		const auto expected = gadget_result(*gadgets, memory, reference, initial);
		auto cpu = initial;
		*actual = run(executor, candidate, cpu);
		require_same(expected, *actual);
	}
	return runs;
}

/* A caller testing a dispatch prefix supplies its expected retirement. */
template <typename Prepare>
[[nodiscard]] Both compare_case(const std::vector<std::uint32_t> &words,
    arm64::CpuState initial, Prepare prepare, std::size_t pages = data_pages,
    std::size_t arena = 0, std::size_t blocks = 64, bool writable = true,
    JitExecutorDiagnosticsOptions diagnostics = {},
    std::optional<std::size_t> prefix_retired = std::nullopt)
{
    Machine candidate{next_generation++, words, pages, writable};
    prepare(candidate);
    auto executor = make_executor(arena, diagnostics);
    auto cpu = initial;
    auto actual = run(executor, candidate, cpu, blocks);

    Machine reference{next_generation++, words, pages, writable};
    prepare(reference);
    auto gadgets = uml::cpu::make_cpu_engine(uml::cpu::EngineKind::gadgets);
    StaticGuestMemory memory;
    auto expected = Result{};
    if (!prefix_retired) {
        expected = gadget_result(*gadgets, memory, reference, initial);
    } else {
        for (std::size_t i = 0; i < *prefix_retired; ++i) {
            const auto step = run_gadget_reference(
                *gadgets, memory, reference, initial, true);
            require(step.reason == uml::cpu::ExitReason::single_step);
            require(step.retired_instructions == 1);
        }
        expected.event = Event::continued;
        expected.executed = *prefix_retired;
        expected.cpu = initial;
        expected.data = reference.data();
        expected.code = reference.code();
    }
    require_same(expected, actual);
    return {std::move(expected), std::move(actual)};
}

[[nodiscard]] inline Both compare_case(
    const std::vector<std::uint32_t> &words, arm64::CpuState initial)
{
    return compare_case(words, initial, [](Machine &) {});
}

[[nodiscard]] inline Both compare_prefix(
    const std::vector<std::uint32_t> &words, arm64::CpuState initial,
    std::size_t retired)
{
    return compare_case(words, initial, [](Machine &) {}, data_pages, 0, 1,
                        true, {}, retired);
}

[[nodiscard]] inline GadgetComparedRuns compare_twice(
    const std::vector<std::uint32_t> &words, const arm64::CpuState &initial,
    bool unchanged_memory = true)
{
    const auto runs = compare_cold_and_warm_with_gadgets(words, initial);
    if (unchanged_memory)
        require_same(runs.v2_cold, runs.v2_warm);
    return runs;
}

} // namespace v2_rows
