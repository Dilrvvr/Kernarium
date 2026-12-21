// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Both engine adapters enter the shared AOT loop with a synthetic block
 * in place of a release's blob. The block steps IC IVAU in the engine,
 * then changes a register and branches to an address outside the block.
 * An unmapped cache address must fault at IC IVAU, before the
 * tail can run. After the kernel fills the mapping, the engine retries
 * the instruction without entering rewritten code at the faulting PC.
 */
#include "arm64_cross_generation_test_support.hpp"

#include "cpu/arm64/aot/aot_runtime.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <span>
#include <string_view>
#include <sys/mman.h>

namespace {

using namespace uml::testing::cross;
using uml::cpu::EngineKind;
using uml::cpu::ExitReason;
using uml::memory::MemoryAccess;
using uml::testing::require;

constexpr std::uint64_t ic_pc = shared_base;
constexpr std::uint64_t tail_pc = ic_pc + 4;
constexpr std::uint64_t branch_target = writer_base + 0x40;
constexpr std::uint64_t cache_address = alias_base + 0x40;
constexpr std::uint32_t ic_ivau_x1 = 0xd50b'7521U;
constexpr std::uint32_t br_x2 = 0xd61f'0040U;
constexpr std::uint32_t marker = 7;

unsigned ic_entries;
unsigned tail_entries;

enum class Mapping { neither, running, active };

void check(EngineKind kind, Mapping mapping, unsigned long &next_generation)
{
	const auto running = next_generation++;
	const auto active = next_generation++;
	require(darwin_uml_static_vm_activate(running) == 0);
	require(darwin_uml_static_vm_activate(active) == 0);
	{
		uml::testing::ScratchBacking code{"aot-ic-code.XXXXXX", page};
		uml::testing::ScratchBacking running_data{"aot-ic-running.XXXXXX", page};
		uml::testing::ScratchBacking active_data{"aot-ic-active.XXXXXX", page};
		const std::uint32_t words[]{ic_ivau_x1, movz_x0(marker), br_x2};
		code.put(0, std::as_bytes(std::span{words}));
		const Map text{running, ic_pc, code.descriptor(), PROT_READ | PROT_EXEC, true};
		std::optional<Map> running_map;
		std::optional<Map> active_map;
		if (mapping == Mapping::running)
			running_map.emplace(running, alias_base, running_data.descriptor(),
				PROT_READ | PROT_WRITE, false);
		if (mapping == Mapping::active)
			active_map.emplace(active, alias_base, active_data.descriptor(),
				PROT_READ | PROT_WRITE, false);

		Vcpu vcpu{kind};
		arm64::CpuState cpu{};
		cpu.pc = ic_pc;
		cpu.tbi_enabled = true;
		cpu.registers[1] = cache_address;
		cpu.registers[2] = branch_target;
		const auto run = [&](std::size_t budget) {
			vcpu.memory->prepare(running,
				darwin_uml_static_vm_sequences(running).mapping_changes);
			uml::cpu::ExecutionRequest request{
				.cpu = cpu,
				.memory = *vcpu.memory,
				.translated_memory = vcpu.memory.get(),
				.generation = running,
				.instruction_budget = budget,
			};
			return vcpu.engine->run(request);
		};

		ic_entries = tail_entries = 0;
		const auto active_before = darwin_uml_static_vm_code_changes(active);
		auto running_before = darwin_uml_static_vm_code_changes(running);
		const auto first = run(1);
		require(ic_entries == 1, "the engine did not step IC IVAU from AOT");
		require(tail_entries == 0 && cpu.registers[0] == 0,
			"the instruction after IC IVAU ran");
		if (mapping != Mapping::running) {
			require(first.reason == ExitReason::memory_fault &&
				first.fault.address == cache_address &&
				first.fault.access == MemoryAccess::read,
				"unmapped IC IVAU did not report a read fault");
			require(cpu.pc == ic_pc && first.retired_instructions == 0,
				"the fault must leave PC at the unretired IC IVAU");

			running_map.emplace(running, alias_base, running_data.descriptor(),
				PROT_READ | PROT_WRITE, false);
			running_before = darwin_uml_static_vm_code_changes(running);
			const auto retry = run(1);
			require(retry.reason == ExitReason::instruction_budget &&
				retry.retired_instructions == 1 && cpu.pc == tail_pc,
				"the mapped IC IVAU did not retire on retry");
			require(ic_entries == 1, "the retry reentered rewritten code at IC IVAU");
		} else {
			require(first.reason == ExitReason::instruction_budget &&
				first.retired_instructions == 1 && cpu.pc == tail_pc,
				"IC IVAU with a mapping only in the running generation did not retire");
		}
		require(darwin_uml_static_vm_code_changes(running) > running_before,
			"IC IVAU did not publish in the running generation");
		require(darwin_uml_static_vm_code_changes(active) == active_before,
			"IC IVAU published in the active generation");

		// Leave budget for the engine to attempt the uncovered fetch.
		const auto branch = run(3);
		require(tail_entries == 1, "rewritten tail was not entered once");
		require(cpu.registers[0] == marker && branch.retired_instructions == 2,
			"the instruction and indirect branch after IC IVAU did not retire");
		require(branch.reason == ExitReason::memory_fault &&
			branch.fault.access == MemoryAccess::execute &&
			branch.fault.address == branch_target && cpu.pc == branch_target,
			"the uncovered branch target did not keep its exact PC");
	}
	require(darwin_uml_static_vm_destroy(active) == 0);
	require(darwin_uml_static_vm_destroy(running) == 0);
}

} // namespace

// Link-time stand-in for the AOT blob and binder, used only by this binary.
// The executors, dispatcher, IC IVAU helper and MMU are the real ones.
namespace uml::cpu::arm64::aot {

bool enabled() noexcept { return true; }

// Launch policy is outside the synthetic runtime; the adapters are direct.
bool select(AotSelection, const AotRelease *, std::string_view) noexcept
{
	uml::testing::fail("unexpected AOT launch selection");
}

void end_session() noexcept {}
int choice() noexcept { return 0; }
void restore_choice(int) noexcept {}

Footprint footprint() noexcept { return {}; }

void note_refusal(Refusal) noexcept {}
void note_run_start() noexcept {}
std::uint64_t learning_epoch() noexcept { return 0; }
std::uint64_t step_begin() noexcept { return 0; }
void step_end(std::uint64_t) noexcept {}

Binder::Binder() noexcept = default;
Binder::~Binder() = default;

Hit Binder::find(::uml::memory::StaticGuestMemory &, void *, unsigned long,
	std::uint64_t, std::uint64_t pc) noexcept
{
	static constexpr char covered{};
	return {.native = pc == ic_pc || pc == tail_pc ? &covered : nullptr};
}

const CrossTable &Binder::cross(unsigned long, std::uint64_t) noexcept
{
	return cross_;
}

std::optional<EnterResult> enter(CpuState &cpu, ::uml::memory::Tlb &,
	const Hit &, std::uint64_t, const CrossTable &) noexcept
{
	if (cpu.pc == ic_pc) {
		++ic_entries;
		return EnterResult{Reason::step, 0};
	}
	++tail_entries;
	cpu.registers[0] = marker;
	cpu.pc = cpu.registers[2];
	return EnterResult{Reason::branch, 2};
}

} // namespace uml::cpu::arm64::aot

int main()
{
	const uml::testing::RuntimeTestRoute runtime_route;
	require(uml::cpu::cpu_engine_available(EngineKind::jit), "JIT unavailable");
	unsigned long next_generation = 0x6d00;
	// Each case gets a fresh JIT session so short-entry history at the
	// fixture's PCs cannot cause the next case to fall back to the engine.
	for (const auto mapping : {Mapping::neither, Mapping::running, Mapping::active}) {
		for_each_engine("", [&](EngineKind kind) {
			std::fprintf(stderr, "%s: checking IC IVAU mapping case %d\n",
				engine_name(kind), static_cast<int>(mapping));
			check(kind, mapping, next_generation);
		});
	}
}
