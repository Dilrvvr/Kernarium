// SPDX-License-Identifier: GPL-2.0-or-later
/* The x86-64 JIT's lookup cache. Its first level starts small and grows while
 * indirect branches keep missing it: two blocks whose addresses share an
 * entry, branched to in turn, take every lookup to the second level, and a
 * second of that grows the table. The growth empties the table, and the first
 * entry of an empty table must not name guest address 0, or a branch there
 * would take the entry's null host code for a translation. The guest's
 * branch to address 0 must end as the guest's own fault, a fetch there. */
#include "cpu/execution_types.hpp"
#include "cpu/x86_64/cpu_state.hpp"
#include "cpu/x86_64/jit/fex_engine.hpp"
#include "platform/apple/host_features.hpp"

#include "jit_flat_memory.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace {

namespace x86_64 = uml::cpu::x86_64;

constexpr std::uint64_t code_base = 0x10000;
constexpr std::uint64_t ping = 0x10100;
/* The same first-level entry as `ping` while the table is at its smallest
 * (8 Ki entries), and for every size up to it. */
constexpr std::uint64_t pong = ping + 0x2000;
constexpr std::uint64_t to_zero = 0x10500;

int failures;

void expect(bool condition, const char *what)
{
	if (condition)
		return;
	std::printf("FAIL %s\n", what);
	++failures;
}

void put(std::byte *code, std::uint64_t address,
	std::initializer_list<std::uint8_t> bytes)
{
	std::size_t offset = address - code_base;
	for (const auto byte : bytes)
		code[offset++] = static_cast<std::byte>(byte);
}

void test_a_branch_to_address_zero_after_the_table_grew()
{
	uml::testing::FlatMemory memory;
	auto *code = memory.add_region(code_base, 0x4000, true);
	/* ping: mov ecx, pong; jmp rcx */
	put(code, ping, {0xb9, static_cast<std::uint8_t>(pong), static_cast<std::uint8_t>(pong >> 8),
		static_cast<std::uint8_t>(pong >> 16), 0, 0xff, 0xe1});
	/* pong: mov ecx, ping; jmp rcx */
	put(code, pong, {0xb9, static_cast<std::uint8_t>(ping), static_cast<std::uint8_t>(ping >> 8),
		static_cast<std::uint8_t>(ping >> 16), 0, 0xff, 0xe1});
	/* xor ecx, ecx; jmp rcx */
	put(code, to_zero, {0x31, 0xc9, 0xff, 0xe1});

	x86_64::jit::FexEngine engine{uml::platform::apple::probed_host_capabilities()};
	constexpr unsigned long generation = 1;
	std::uint64_t seen_mapping = 0;
	std::uint64_t seen_code = 0;
	if (!engine.consumed_sequences(generation, x86_64::ExecutionMode::long64,
		seen_mapping, seen_code))
		engine.apply_changes(generation, x86_64::ExecutionMode::long64,
			{.mapping_sequence = 1, .code_sequence = 1}, false);
	uml::cpu::InterruptToken interrupt{};
	const auto run = [&](x86_64::CpuState &cpu, std::size_t budget) {
		return engine.run(cpu, memory, {
			.generation = generation,
			.instruction_budget = budget,
			.execution_context = nullptr,
			.interrupt = &interrupt,
			.orders_stores = false,
		});
	};

	x86_64::CpuState cpu{};
	cpu.rip = ping;
	cpu.rflags = 0x202;
	/* The table samples its second-level hits once a second. */
	const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(1600);
	std::uint64_t dispatches = 0;
	while (std::chrono::steady_clock::now() < until) {
		const auto result = run(cpu, 20000);
		expect(result.execution.reason == uml::cpu::ExitReason::instruction_budget,
			"the branches run until their budget ends");
		++dispatches;
	}
	expect(dispatches > 10, "the two blocks branch to each other for a while");

	cpu.rip = to_zero;
	const auto result = run(cpu, 100);
	expect(result.execution.reason == uml::cpu::ExitReason::memory_fault,
		"a branch to guest address 0 is the guest's fault");
	expect(result.execution.fault.address == 0 &&
		result.execution.fault.access == uml::memory::MemoryAccess::execute,
		"the fault is a fetch at address 0");
}

} // namespace

int main()
{
	test_a_branch_to_address_zero_after_the_table_grew();
	if (failures != 0)
		return 1;
	std::puts("x86-64 JIT lookup tests passed");
	return 0;
}
