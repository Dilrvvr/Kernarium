// SPDX-License-Identifier: GPL-2.0-or-later
/* A gather names its vector index in a SIB byte, which 16-bit addressing never
 * has, and its destination, index and mask are three different registers.
 * Every other encoding raises #UD in the guest: none may reach the
 * translator's index, which nothing decoded. */
#include "cpu/execution_types.hpp"
#include "cpu/x86_64/cpu_state.hpp"
#include "cpu/x86_64/jit/fex_engine.hpp"
#include "platform/apple/host_features.hpp"

#include "jit_flat_memory.hpp"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <vector>

namespace {

namespace x86_64 = uml::cpu::x86_64;
using uml::cpu::ExitReason;

constexpr std::uint64_t code_base = 0x20000;
constexpr unsigned long generation = 1;

int failures;
int cases;

void expect(bool condition, const char *name, x86_64::ExecutionMode mode,
	const char *what)
{
	++cases;
	if (condition)
		return;
	std::printf("FAIL %s, %s: %s\n", name,
		mode == x86_64::ExecutionMode::long64 ? "64-bit" : "32-bit",
		what);
	++failures;
}

/* Runs one instruction and the `int 0x80` after it, over 64 KiB of data at
 * address zero whose doublewords at 0x100 are 1, 2, 3, 4. */
uml::cpu::ExecutionResult run(std::initializer_list<std::uint8_t> instruction,
	x86_64::ExecutionMode mode, x86_64::CpuState &cpu)
{
	uml::testing::FlatMemory memory;
	auto *code = memory.add_region(code_base, 0x1000, true);
	auto *data = memory.add_region(0, 0x10000, false);
	std::vector<std::uint8_t> bytes{instruction};
	bytes.insert(bytes.end(), {0xcd, 0x80});
	std::memcpy(code, bytes.data(), bytes.size());
	const std::uint32_t elements[4] = {1, 2, 3, 4};
	std::memcpy(data + 0x100, elements, sizeof elements);

	x86_64::jit::FexEngine engine{
		uml::platform::apple::probed_host_capabilities(), {}};
	uml::cpu::InterruptToken interrupt{};
	std::uint64_t seen_mapping = 0;
	std::uint64_t seen_code = 0;
	if (!engine.consumed_sequences(generation, mode, seen_mapping,
		seen_code))
		engine.apply_changes(generation, mode,
			{.mapping_sequence = 1, .code_sequence = 1}, false);
	cpu.execution_mode = mode;
	cpu.rip = code_base;
	return engine.run(cpu, memory, {
		.generation = generation,
		.instruction_budget = 100,
		.execution_context = nullptr,
		.interrupt = &interrupt,
		.orders_stores = false,
		.single_instruction = false,
	}).execution;
}

void invalid_forms_are_undefined()
{
	struct Form {
		const char *name;
		std::initializer_list<std::uint8_t> bytes;
		bool long_mode_too;
	};
	/* 67h is 16-bit addressing in a 32-bit process alone. */
	const Form forms[] = {
		{"16-bit addressing", {0x67, 0xc4, 0xe2, 0x69, 0x90, 0x04, 0x08},
			false},
		{"no SIB", {0xc4, 0xe2, 0x69, 0x90, 0x00}, true},
		{"no SIB, 256-bit", {0xc4, 0xe2, 0x6d, 0x90, 0x08}, true},
		{"register operand", {0xc4, 0xe2, 0x69, 0x90, 0xc1}, true},
		{"destination is the index", {0xc4, 0xe2, 0x69, 0x90, 0x0c, 0x08},
			true},
		{"destination is the mask", {0xc4, 0xe2, 0x69, 0x90, 0x14, 0x08},
			true},
		{"index is the mask", {0xc4, 0xe2, 0x69, 0x90, 0x04, 0x10}, true},
	};
	for (const auto &form : forms) {
		for (const auto mode : {x86_64::ExecutionMode::compat32,
			x86_64::ExecutionMode::long64}) {
			if (mode == x86_64::ExecutionMode::long64 && !form.long_mode_too)
				continue;
			x86_64::CpuState cpu{};
			const auto result = run(form.bytes, mode, cpu);
			expect(result.reason == ExitReason::illegal_instruction,
				form.name, mode, "did not raise #UD");
			expect(cpu.rip == code_base, form.name, mode, "moved RIP");
		}
	}
}

/* The control: vpgatherdd xmm0, [eax + xmm1], xmm2 loads its elements. */
void a_gather_loads()
{
	for (const auto mode : {x86_64::ExecutionMode::compat32,
		x86_64::ExecutionMode::long64}) {
		x86_64::CpuState cpu{};
		cpu.gpr(x86_64::Register::rax) = 0x100;
		const std::uint32_t index[4] = {0, 4, 8, 12};
		std::memcpy(cpu.vectors[1].data(), index, sizeof index);
		std::memset(cpu.vectors[2].data(), 0xff, 16);
		const auto result = run({0xc4, 0xe2, 0x69, 0x90, 0x04, 0x08}, mode,
			cpu);
		std::uint32_t loaded[4]{};
		std::memcpy(loaded, cpu.vectors[0].data(), sizeof loaded);
		expect(result.reason == ExitReason::system_call, "valid gather", mode,
			"did not run to the system call");
		expect(loaded[0] == 1 && loaded[1] == 2 && loaded[2] == 3 &&
			loaded[3] == 4, "valid gather", mode, "loaded other elements");
	}
}

} // namespace

int main()
{
	a_gather_loads();
	invalid_forms_are_undefined();
	std::printf("x86-64 JIT gather encodings: %d checks, %d failed\n", cases,
		failures);
	return failures == 0 ? 0 : 1;
}
