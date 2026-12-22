// SPDX-License-Identifier: GPL-2.0-or-later
/* The string instructions that write through ES under the address-size prefix
 * in compatibility mode, which the corpus cannot run: its oracle is a native
 * process, which maps nothing below 64 KiB. SI, DI and CX are used, they wrap
 * at 64 KiB in both directions with the upper halves kept, an element runs on
 * past the top, a zero CX changes nothing, and a fault between two elements
 * leaves the registers at the element that faulted. A bit string's unit, which
 * FS's limit applies to, is covered too. */
#include "cpu/execution_types.hpp"
#include "cpu/x86_64/cpu_state.hpp"
#include "cpu/x86_64/jit/fex_engine.hpp"
#include "cpu/x86_64/segments.hpp"
#include "platform/apple/host_features.hpp"

#include "jit_flat_memory.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <string>
#include <vector>

namespace {

namespace x86_64 = uml::cpu::x86_64;
using Register = x86_64::Register;
using uml::cpu::ExitReason;

constexpr std::uint64_t code_base = 0x20000;
constexpr std::uint64_t flag_mask = 0x8d5;
constexpr unsigned long generation = 1;

int failures;
int cases;

void expect(bool condition, const std::string &label, const char *what,
	std::uint64_t got = 0, std::uint64_t wanted = 0)
{
	++cases;
	if (condition)
		return;
	std::printf("FAIL %s: %s (got 0x%llx, wanted 0x%llx)\n", label.c_str(), what,
		static_cast<unsigned long long>(got),
		static_cast<unsigned long long>(wanted));
	++failures;
}

/* A compatibility-mode program, ending in `int 0x80`, over data from address 0
 * up to `data_size`. */
struct Machine {
	uml::testing::FlatMemory memory;
	std::byte *data{};
	x86_64::jit::FexEngine engine;
	uml::cpu::InterruptToken interrupt{};

	Machine(std::initializer_list<std::uint8_t> program, std::size_t data_size)
		: engine{uml::platform::apple::probed_host_capabilities(), {}}
	{
		auto *code = memory.add_region(code_base, 0x1000, true);
		data = memory.add_region(0, data_size, false);
		std::vector<std::uint8_t> bytes{program};
		bytes.insert(bytes.end(), {0xcd, 0x80});
		std::memcpy(code, bytes.data(), bytes.size());
		std::uint64_t seen_mapping = 0;
		std::uint64_t seen_code = 0;
		if (!engine.consumed_sequences(generation,
			x86_64::ExecutionMode::compat32, seen_mapping, seen_code))
			engine.apply_changes(generation, x86_64::ExecutionMode::compat32,
				{.mapping_sequence = 1, .code_sequence = 1}, false);
	}

	uml::cpu::ExecutionResult run(x86_64::CpuState &cpu)
	{
		cpu.execution_mode = x86_64::ExecutionMode::compat32;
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

	void put(std::uint64_t address, std::initializer_list<std::uint8_t> values)
	{
		std::size_t index = 0;
		for (const auto value : values)
			data[address + index++] = static_cast<std::byte>(value);
	}

	[[nodiscard]] std::uint32_t get32(std::uint64_t address) const
	{
		std::uint32_t value;
		std::memcpy(&value, data + address, sizeof value);
		return value;
	}
};

struct Registers {
	std::uint32_t eax, ecx, esi, edi;
};

x86_64::CpuState state_of(const Registers &registers)
{
	x86_64::CpuState cpu{};
	cpu.gpr(Register::rax) = registers.eax;
	cpu.gpr(Register::rcx) = registers.ecx;
	cpu.gpr(Register::rsi) = registers.esi;
	cpu.gpr(Register::rdi) = registers.edi;
	return cpu;
}

void expect_registers(const x86_64::CpuState &cpu, const Registers &wanted,
	const std::string &label)
{
	expect(cpu.gpr(Register::rcx) == wanted.ecx, label, "ECX",
		cpu.gpr(Register::rcx), wanted.ecx);
	expect(cpu.gpr(Register::rsi) == wanted.esi, label, "ESI",
		cpu.gpr(Register::rsi), wanted.esi);
	expect(cpu.gpr(Register::rdi) == wanted.edi, label, "EDI",
		cpu.gpr(Register::rdi), wanted.edi);
}

/* The data the copying and comparing cases start from: "abcd" across the top
 * of the first 64 KiB. */
void seed_top(Machine &machine)
{
	machine.put(0xfffc, {'a', 'b', 'c', 'd'});
	machine.put(0x0000, {'e', 'f', 'g', 'h'});
}

/* Enough past 64 KiB for an element that starts below it. */
constexpr std::size_t whole = 0x11000;

void repeated_move()
{
	Machine machine{{0x67, 0xf3, 0xa4}, whole};
	seed_top(machine);
	auto cpu = state_of({0, 0x33330004, 0x1111fffe, 0x22220100});
	const auto result = machine.run(cpu);
	const std::string label = "rep movsb, SI wraps";
	expect(result.reason == ExitReason::system_call, label, "reason");
	expect_registers(cpu, {0, 0x33330000, 0x11110002, 0x22220104}, label);
	expect(machine.get32(0x100) == 0x66656463, label, "copy", machine.get32(0x100),
		0x66656463);
}

void repeated_move_down()
{
	/* std; rep movsd; cld */
	Machine machine{{0xfd, 0x67, 0xf3, 0xa5, 0xfc}, whole};
	seed_top(machine);
	auto cpu = state_of({0, 0x33330002, 0x11110000, 0x22220204});
	const auto result = machine.run(cpu);
	const std::string label = "rep movsd downwards";
	expect(result.reason == ExitReason::system_call, label, "reason");
	expect_registers(cpu, {0, 0x33330000, 0x1111fff8, 0x222201fc}, label);
	expect(machine.get32(0x204) == 0x68676665, label, "first element",
		machine.get32(0x204), 0x68676665);
	expect(machine.get32(0x200) == 0x64636261, label, "second element",
		machine.get32(0x200), 0x64636261);
}

void repeated_store()
{
	Machine machine{{0x67, 0xf3, 0xab}, whole};
	auto cpu = state_of({0x44332211, 0x33330002, 0, 0x2222fffc});
	const auto result = machine.run(cpu);
	const std::string label = "rep stosd, DI wraps";
	expect(result.reason == ExitReason::system_call, label, "reason");
	expect_registers(cpu, {0, 0x33330000, 0, 0x22220004}, label);
	expect(machine.get32(0xfffc) == 0x44332211, label, "below the top",
		machine.get32(0xfffc), 0x44332211);
	expect(machine.get32(0) == 0x44332211, label, "after the wrap",
		machine.get32(0), 0x44332211);
}

void single_forms()
{
	/* stosb; movsw */
	Machine machine{{0x67, 0xaa, 0x67, 0x66, 0xa5}, whole};
	machine.put(0xffff, {'x', 'y'});
	auto cpu = state_of({'z', 0x12340000, 0x1111ffff, 0x5555ffff});
	const auto result = machine.run(cpu);
	const std::string label = "stosb and movsw";
	expect(result.reason == ExitReason::system_call, label, "reason");
	/* STOSB wraps DI to 0; MOVSW reads the two bytes at 0xffff, which run
	 * on past 64 KiB, and writes them at 0. */
	expect_registers(cpu, {0, 0x12340000, 0x11110001, 0x55550002}, label);
	expect((machine.get32(0) & 0xffff) == ('y' << 8 | 'z'), label, "word",
		machine.get32(0) & 0xffff, 'y' << 8 | 'z');
}

void zero_count()
{
	/* rep movsb; rep stosd; rep cmpsb; repne scasb */
	Machine machine{{0x67, 0xf3, 0xa4, 0x67, 0xf3, 0xab, 0x67, 0xf3, 0xa6,
		0x67, 0xf2, 0xae}, whole};
	auto cpu = state_of({1, 0x12340000, 0x56780010, 0x9abc0020});
	const auto result = machine.run(cpu);
	const std::string label = "zero CX";
	expect(result.reason == ExitReason::system_call, label, "reason");
	expect_registers(cpu, {1, 0x12340000, 0x56780010, 0x9abc0020}, label);
}

void repeated_compare()
{
	Machine machine{{0x67, 0xf3, 0xa6}, whole};
	seed_top(machine);
	machine.put(0x100, {'a', 'b', 'c', 'd', 'e', 'f', 'X', 'h'});
	auto cpu = state_of({0, 0x33330008, 0x1111fffc, 0x22220100});
	const auto result = machine.run(cpu);
	const std::string label = "repe cmpsb, SI wraps";
	expect(result.reason == ExitReason::system_call, label, "reason");
	/* 'g' at 2 against 'X' ends it after seven elements. */
	expect_registers(cpu, {0, 0x33330001, 0x11110003, 0x22220107}, label);
	/* 0x0f: parity and auxiliary carry. */
	expect((cpu.rflags & flag_mask) == 0x14, label, "flags of 'g' - 'X'",
		cpu.rflags & flag_mask, 0x14);
}

void repeated_scan()
{
	Machine machine{{0x67, 0xf2, 0xae}, whole};
	seed_top(machine);
	auto cpu = state_of({'f', 0x33330008, 0, 0x2222fffe});
	const auto result = machine.run(cpu);
	const std::string label = "repne scasb, DI wraps";
	expect(result.reason == ExitReason::system_call, label, "reason");
	expect_registers(cpu, {0, 0x33330004, 0, 0x22220002}, label);
	expect((cpu.rflags & 0x40) != 0, label, "ZF");
}

void fault_between_elements()
{
	/* rep stosb whose third element lies past the last mapped page. */
	Machine machine{{0x67, 0xf3, 0xaa}, 0x8000};
	auto cpu = state_of({0x5a, 0x33330004, 0, 0x22227ffe});
	const auto result = machine.run(cpu);
	const std::string label = "rep stosb, fault at the third element";
	expect(result.reason == ExitReason::memory_fault, label, "reason");
	expect(result.fault.address == 0x8000, label, "fault address",
		result.fault.address, 0x8000);
	expect(result.fault.access == uml::memory::MemoryAccess::write, label,
		"access type");
	expect(cpu.rip == code_base, label, "RIP", cpu.rip, code_base);
	expect_registers(cpu, {0x5a, 0x33330002, 0, 0x22228000}, label);
	expect((machine.get32(0x7ffc) >> 16) == 0x5a5a, label, "stored",
		machine.get32(0x7ffc) >> 16, 0x5a5a);
}

/* A register bit offset moves a bit string's access, and FS's limit applies to
 * the unit accessed (SDM vol. 2, BT, BTS), not to the operand named. `written`
 * is the address of the unit whose bit 0 is set, or 0 for #GP(0). */
void bit_string_through_a_limited_fs(std::initializer_list<std::uint8_t> program,
	std::uint32_t offset, std::uint32_t written, const std::string &label)
{
	Machine machine{program, whole};
	auto cpu = state_of({offset, 0, 0, 0});
	cpu.execution_mode = x86_64::ExecutionMode::compat32;
	cpu.segment_selectors = {0x2b, 0x23, 0x2b, 0x2b, 0x63, 0};
	cpu.tls_descriptors[0] = 0x0040'f300'1000'0fffULL; // base 0x1000, limit 0xfff
	expect(!x86_64::enter_segments(cpu), label, "FS load");
	cpu.fs_base = 0x1000; // as the kernel loads it for the descriptor
	const auto result = machine.run(cpu);
	if (written == 0) {
		expect(result.reason == ExitReason::breakpoint && result.syndrome == 13,
			label, "#GP", result.syndrome, 13);
		expect(cpu.rip == code_base, label, "RIP", cpu.rip, code_base);
		expect(machine.get32(0x2000) == 0, label, "nothing stored",
			machine.get32(0x2000), 0);
	} else {
		expect(result.reason == ExitReason::system_call, label, "reason");
		expect(machine.get32(written) == 1, label, "bit", machine.get32(written), 1);
	}
}

void bit_strings_through_a_limited_fs()
{
	/* bts fs:[0], eax */
	bit_string_through_a_limited_fs({0x64, 0x0f, 0xab, 0x05, 0, 0, 0, 0}, 0x8000, 0,
		"BTS past the limit");
	/* bts fs:[0x1200], eax, the unit below the limit */
	bit_string_through_a_limited_fs({0x64, 0x0f, 0xab, 0x05, 0, 0x12, 0, 0},
		0xffffe000, 0x1e00, "BTS back inside the limit");
	/* addr16 bts fs:[0xfff0], eax, the unit past the top */
	bit_string_through_a_limited_fs({0x64, 0x67, 0x0f, 0xab, 0x06, 0xf0, 0xff}, 0x100,
		0x1010, "BTS wrapping at 16 bits");
	/* bts fs:[0x100], eax, on the inline path */
	bit_string_through_a_limited_fs({0x64, 0x0f, 0xab, 0x05, 0, 1, 0, 0}, 0, 0x1100,
		"BTS inside the limit");
}

} // namespace

int main()
{
	repeated_move();
	repeated_move_down();
	repeated_store();
	single_forms();
	zero_count();
	repeated_compare();
	repeated_scan();
	fault_between_elements();
	bit_strings_through_a_limited_fs();
	std::printf("x86-64 JIT address size: %d checks, %d failed\n", cases, failures);
	return failures == 0 ? 0 : 1;
}
