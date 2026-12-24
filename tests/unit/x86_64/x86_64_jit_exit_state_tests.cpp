// SPDX-License-Identifier: GPL-2.0-or-later
/* The guest state the x86-64 JIT leaves when a dispatch ends inside a unit: a
 * memory fault at the first, a middle or the last access of a block, a locked
 * operand across a 16-byte granule, a budget that ends before a block, and
 * single steps. Each case checks the instruction pointer, the registers, the
 * memory, a fault's address and access and the arithmetic flags against what
 * the guest program implies, and prints them, so the output of two builds of
 * the translator compares line by line.
 *
 * The `far` cases run more blocks than a code pool holds, so units sit
 * all over it, up to its end, and its translations are dropped once. A budget,
 * a fault at a unit's last access and a locked operand are taken every thousand
 * blocks. This is for a translator whose units reach shared code with a branch
 * of limited range. */
#include "cpu/execution_types.hpp"
#include "cpu/x86_64/cpu_state.hpp"
#include "cpu/x86_64/jit/fex_engine.hpp"
#include "platform/apple/host_features.hpp"

#include "jit_flat_memory.hpp"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <iterator>
#include <optional>
#include <string>
#include <vector>

namespace {

namespace x86_64 = uml::cpu::x86_64;
using Register = x86_64::Register;
using uml::cpu::ExitReason;
using uml::memory::MemoryAccess;

constexpr std::uint64_t code_base = 0x10000;
/* Above the far cases' guest code. */
constexpr std::uint64_t data_base = 0x1000000;
constexpr std::size_t data_size = 0x8000;
/* The first byte after the data, which no region holds. */
constexpr std::uint64_t data_end = data_base + data_size;
constexpr std::uint64_t unmapped = 0x9000000;
constexpr std::uint64_t flag_mask = 0x8d5;
constexpr std::uint64_t trap_flag = 0x100;
constexpr unsigned long generation = 1;

int failures;
int cases;

void expect(bool condition, const std::string &label, const char *what)
{
	++cases;
	if (condition)
		return;
	std::printf("FAIL %s: %s\n", label.c_str(), what);
	++failures;
}

/* Guest code, with the address of each instruction. */
struct Program {
	std::vector<std::uint8_t> bytes;
	std::vector<std::uint64_t> at;

	Program &add(std::initializer_list<std::uint8_t> instruction)
	{
		at.push_back(code_base + bytes.size());
		bytes.insert(bytes.end(), instruction);
		return *this;
	}

	Program &add_bytes(const std::vector<std::uint8_t> &instruction)
	{
		at.push_back(code_base + bytes.size());
		bytes.insert(bytes.end(), instruction.begin(), instruction.end());
		return *this;
	}
};

struct Machine {
	uml::testing::FlatMemory memory;
	std::byte *code{};
	std::byte *data{};
	x86_64::jit::FexEngine engine;
	uml::cpu::InterruptToken interrupt{};

	explicit Machine(const Program &program,
		const x86_64::jit::FexEngineOptions &options = {})
		: engine{uml::platform::apple::probed_host_capabilities(), options}
	{
		code = memory.add_region(code_base,
			(program.bytes.size() + 0x1fff) & ~std::size_t{0xfff}, true);
		data = memory.add_region(data_base, data_size, false);
		std::memcpy(code, program.bytes.data(), program.bytes.size());
		std::uint64_t seen_mapping = 0;
		std::uint64_t seen_code = 0;
		if (!engine.consumed_sequences(generation,
			x86_64::ExecutionMode::long64, seen_mapping, seen_code))
			engine.apply_changes(generation, x86_64::ExecutionMode::long64,
				{.mapping_sequence = 1, .code_sequence = 1}, false);
	}

	uml::cpu::ExecutionResult run(x86_64::CpuState &cpu, std::size_t budget,
		bool single_instruction = false)
	{
		return engine.run(cpu, memory, {
			.generation = generation,
			.instruction_budget = budget,
			.execution_context = nullptr,
			.interrupt = &interrupt,
			.orders_stores = false,
			.single_instruction = single_instruction,
		}).execution;
	}

	void put(std::uint64_t address, std::uint64_t value)
	{
		std::memcpy(data + (address - data_base), &value, sizeof value);
	}

	[[nodiscard]] std::uint64_t get(std::uint64_t address) const
	{
		std::uint64_t value;
		std::memcpy(&value, data + (address - data_base), sizeof value);
		return value;
	}

	[[nodiscard]] std::uint64_t digest() const
	{
		std::uint64_t hash = 0xcbf29ce484222325ULL;
		for (std::size_t index = 0; index < data_size; ++index)
			hash = (hash ^ static_cast<std::uint8_t>(data[index])) *
				0x100000001b3ULL;
		return hash;
	}
};

void dump(const std::string &label, const uml::cpu::ExecutionResult &result,
	const x86_64::CpuState &cpu, std::uint64_t digest)
{
	const bool faulted = result.reason == ExitReason::memory_fault;
	std::printf("%s: reason=%d retired=%zu rip=%llx fault=%llx/%d "
		"rax=%llx rbx=%llx rcx=%llx rdx=%llx rsi=%llx rdi=%llx rbp=%llx "
		"rsp=%llx flags=%llx data=%llx\n",
		label.c_str(), static_cast<int>(result.reason),
		result.retired_instructions,
		static_cast<unsigned long long>(cpu.rip),
		static_cast<unsigned long long>(faulted ? result.fault.address : 0),
		faulted ? static_cast<int>(result.fault.access) : 0,
		static_cast<unsigned long long>(cpu.gpr(Register::rax)),
		static_cast<unsigned long long>(cpu.gpr(Register::rbx)),
		static_cast<unsigned long long>(cpu.gpr(Register::rcx)),
		static_cast<unsigned long long>(cpu.gpr(Register::rdx)),
		static_cast<unsigned long long>(cpu.gpr(Register::rsi)),
		static_cast<unsigned long long>(cpu.gpr(Register::rdi)),
		static_cast<unsigned long long>(cpu.gpr(Register::rbp)),
		static_cast<unsigned long long>(cpu.gpr(Register::rsp)),
		static_cast<unsigned long long>(cpu.rflags & flag_mask),
		static_cast<unsigned long long>(digest));
}

void expect_fault(const uml::cpu::ExecutionResult &result, std::uint64_t address,
	MemoryAccess access, const std::string &label)
{
	expect(result.fault.address == address, label, "fault address");
	expect(result.fault.access == access, label, "access type");
}

/* Three accesses among register work: a load, a store and a load. */
Program three_accesses()
{
	Program program;
	program.add({0x48, 0xb8, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x11}) /* mov rax, imm64 */
		.add({0x48, 0x8b, 0x1e})        /* mov rbx, [rsi] */
		.add({0x48, 0x01, 0xd8})        /* add rax, rbx */
		.add({0x48, 0x89, 0x07})        /* mov [rdi], rax */
		.add({0x48, 0xff, 0xc1})        /* inc rcx */
		.add({0x48, 0x8b, 0x55, 0x00})  /* mov rdx, [rbp] */
		.add({0x48, 0x01, 0xc2})        /* add rdx, rax */
		.add({0x0f, 0x05});             /* syscall */
	return program;
}

constexpr std::uint64_t immediate = 0x1111111111111111ULL;
constexpr std::uint64_t first_load = data_base + 0x100;
constexpr std::uint64_t middle_store = data_base + 0x1100;
constexpr std::uint64_t last_load = data_base + 0x2100;

x86_64::CpuState entry_state()
{
	x86_64::CpuState cpu{};
	cpu.rip = code_base;
	cpu.rflags = 0x202;
	cpu.gpr(Register::rbx) = 0xbbbb;
	cpu.gpr(Register::rcx) = 5;
	cpu.gpr(Register::rdx) = 0xdddd;
	cpu.gpr(Register::rsi) = first_load;
	cpu.gpr(Register::rdi) = middle_store;
	cpu.gpr(Register::rbp) = last_load;
	cpu.gpr(Register::rsp) = data_end - 0x100;
	return cpu;
}

void fill(Machine &machine)
{
	for (std::size_t offset = 0; offset < data_size; offset += 8)
		machine.put(data_base + offset, offset * 3 + 1);
	machine.put(first_load, 2);
	machine.put(last_load, 9);
}

/* `bad` is the access that fails, -1 for none; `warm` runs the unit once with
 * every access in place first, so its own lookups have been filled. */
void faults(const char *name, int bad, std::uint64_t bad_address, bool warm)
{
	const std::string label = std::string{name} + (warm ? " warm" : " cold");
	const auto program = three_accesses();
	Machine machine{program};
	fill(machine);
	if (warm) {
		auto cpu = entry_state();
		const auto result = machine.run(cpu, 100);
		expect(result.reason == ExitReason::system_call, label, "the warming run");
		fill(machine);
	}
	auto cpu = entry_state();
	if (bad == 0)
		cpu.gpr(Register::rsi) = bad_address;
	if (bad == 1)
		cpu.gpr(Register::rdi) = bad_address;
	if (bad == 2)
		cpu.gpr(Register::rbp) = bad_address;
	const auto result = machine.run(cpu, 100);
	dump(label, result, cpu, machine.digest());
	const auto sum = immediate + 2;
	if (bad < 0) {
		expect(result.reason == ExitReason::system_call, label, "reason");
		expect(result.retired_instructions == 8, label, "retired");
		expect(cpu.gpr(Register::rax) == machine.get(middle_store), label, "stored");
		return;
	}
	static constexpr int instruction[] = {1, 3, 5};
	expect(result.reason == ExitReason::memory_fault, label, "reason");
	expect_fault(result, bad_address,
		bad == 1 ? MemoryAccess::write : MemoryAccess::read, label);
	expect(cpu.rip == program.at[instruction[bad]], label, "rip");
	expect(result.retired_instructions ==
		static_cast<std::size_t>(instruction[bad]), label, "retired");
	expect(cpu.gpr(Register::rax) == (bad == 0 ? immediate : sum), label, "rax");
	expect(cpu.gpr(Register::rbx) == (bad == 0 ? 0xbbbbULL : 2), label, "rbx");
	expect(cpu.gpr(Register::rcx) == (bad == 2 ? 6U : 5U), label, "rcx");
	expect(cpu.gpr(Register::rdx) == 0xdddd, label, "rdx");
	if (bad == 2)
		expect(machine.get(middle_store) == sum, label, "the earlier store");
	if (bad == 1)
		expect(machine.get(middle_store) != sum, label, "no store");
}

/* The same unit with each access across a page, which takes the cold path. */
void crossing_pages()
{
	const auto program = three_accesses();
	Machine machine{program};
	fill(machine);
	machine.put(data_base + 0xffc, 2);
	auto cpu = entry_state();
	cpu.gpr(Register::rsi) = data_base + 0xffc;
	cpu.gpr(Register::rdi) = data_base + 0x2ffc;
	cpu.gpr(Register::rbp) = data_base + 0x4ffc;
	const auto expected_rdx = machine.get(data_base + 0x4ffc) + immediate + 2;
	for (int round = 0; round < 3; ++round) {
		auto again = cpu;
		const auto result = machine.run(again, 100);
		dump("crossing pages", result, again, machine.digest());
		expect(result.reason == ExitReason::system_call, "crossing", "reason");
		expect(machine.get(data_base + 0x2ffc) == immediate + 2, "crossing", "store");
		expect(again.gpr(Register::rdx) == expected_rdx, "crossing", "load");
	}
}

/* A locked add between plain work; the fifth instruction reads it back. */
Program locked_add()
{
	Program program;
	program.add({0x48, 0xc7, 0xc0, 0x05, 0x00, 0x00, 0x00}) /* mov rax, 5 */
		.add({0xf0, 0x48, 0x01, 0x06})  /* lock add [rsi], rax */
		.add({0x48, 0xff, 0xc1})        /* inc rcx */
		.add({0x48, 0x8b, 0x16})        /* mov rdx, [rsi] */
		.add({0x0f, 0x05});             /* syscall */
	return program;
}

/* A string instruction, which the host runs, meeting a page nothing holds: at
 * its destination, or for a copy at its source. The fault names the
 * instruction, RCX, RSI and RDI say how far it got, and it goes on from there
 * once the page is there. */
void string_faults()
{
	struct Case {
		const char *name;
		std::vector<std::uint8_t> bytes;
		std::uint64_t width;
		bool copy;
		bool at_source;
	};
	const Case tests[] = {{"rep stosb", {0xf3, 0xaa}, 1, false, false},
		{"rep stosq", {0xf3, 0x48, 0xab}, 8, false, false},
		{"rep movsb", {0xf3, 0xa4}, 1, true, false},
		{"rep movsq", {0xf3, 0x48, 0xa5}, 8, true, false},
		{"rep movsb from", {0xf3, 0xa4}, 1, true, true},
		{"rep movsq from", {0xf3, 0x48, 0xa5}, 8, true, true}};
	constexpr std::uint64_t before = 0x40, after = 0x20;
	constexpr std::uint64_t pattern = 0x5a5a5a5a5a5a5a5aULL;
	for (const auto &test : tests) {
		const std::string label = std::string{"fault inside "} + test.name;
		Program program;
		program.add({0xfc}) /* cld */
			.add_bytes(test.bytes)
			.add({0x0f, 0x05}); /* syscall */
		Machine machine{program};
		fill(machine);
		auto cpu = entry_state();
		const auto held = data_base + 0x200;
		const auto source = test.at_source ? data_end - before : held;
		const auto destination = test.at_source ? held : data_end - before;
		cpu.gpr(Register::rax) = pattern;
		cpu.gpr(Register::rsi) = source;
		cpu.gpr(Register::rdi) = destination;
		cpu.gpr(Register::rcx) = (before + after) / test.width;
		auto result = machine.run(cpu, 4096);
		dump(label, result, cpu, machine.digest());
		expect(result.reason == ExitReason::memory_fault, label, "reason");
		expect(cpu.rip == program.at[1], label, "rip");
		expect_fault(result, data_end,
			test.at_source ? MemoryAccess::read : MemoryAccess::write, label);
		expect(cpu.gpr(Register::rcx) == after / test.width, label, "count left");
		expect(cpu.gpr(Register::rdi) == destination + before, label, "destination");
		expect(cpu.gpr(Register::rsi) == source + (test.copy ? before : 0),
			label, "source");
		auto *added = machine.memory.add_region(data_end, 0x1000, false);
		std::memset(added, 0x33, 0x1000);
		result = machine.run(cpu, 4096);
		expect(result.reason == ExitReason::system_call, label, "resumed");
		expect(cpu.gpr(Register::rdi) == destination + before + after, label,
			"the rest");
		/* The last element lies past the old end of the data for a store,
		 * and was read from there for a copy from it. */
		std::uint64_t last = 0;
		if (test.at_source)
			last = machine.get(held + before + after - 8);
		else
			std::memcpy(&last, added + after - 8, sizeof last);
		expect(last == (test.at_source ? 0x3333333333333333ULL :
			test.copy ? machine.get(held + before + after - 8) : pattern),
			label, "bytes");
	}
}

/* `fault` is the access a failing operand is reported as, none for one that
 * succeeds. */
void locked(const char *name, std::uint64_t operand,
	std::optional<MemoryAccess> fault = {})
{
	const bool succeeds = !fault;
	const auto program = locked_add();
	Machine machine{program};
	fill(machine);
	const auto before = succeeds ? machine.get(operand) : 0;
	const auto untouched = machine.digest();
	for (int round = 0; round < 3; ++round) {
		auto cpu = entry_state();
		cpu.gpr(Register::rsi) = operand;
		const auto result = machine.run(cpu, 100);
		dump(name, result, cpu, machine.digest());
		if (succeeds) {
			expect(result.reason == ExitReason::system_call, name, "reason");
			expect(machine.get(operand) == before + 5U * (round + 1), name, "operand");
			expect(cpu.gpr(Register::rdx) == machine.get(operand), name, "read back");
			/* SYSCALL leaves the address after it in RCX. */
			expect(cpu.gpr(Register::rcx) == code_base + program.bytes.size(),
				name, "rcx");
		} else {
			expect(result.reason == ExitReason::memory_fault, name, "reason");
			expect_fault(result, operand, *fault, name);
			expect(cpu.rip == program.at[1], name, "rip");
			expect(result.retired_instructions == 1, name, "retired");
			expect(cpu.gpr(Register::rax) == 5, name, "rax");
			expect(cpu.gpr(Register::rcx) == 5, name, "rcx");
			expect(machine.digest() == untouched, name, "memory");
		}
	}
}

/* A block of three instructions, then one of six with several accesses. */
Program two_blocks()
{
	Program program;
	program.add({0x48, 0xff, 0xc0})          /* inc rax */
		.add({0x48, 0xff, 0xc3})         /* inc rbx */
		.add({0xeb, 0x00})               /* jmp to the next instruction */
		.add({0x48, 0x8b, 0x1e})         /* mov rbx, [rsi] */
		.add({0x48, 0x89, 0x1f})         /* mov [rdi], rbx */
		.add({0x48, 0xff, 0xc1})         /* inc rcx */
		.add({0x48, 0x8b, 0x55, 0x00})   /* mov rdx, [rbp] */
		.add({0x48, 0x01, 0xda})         /* add rdx, rbx */
		.add({0x0f, 0x05});              /* syscall */
	return program;
}

void budgets()
{
	const auto program = two_blocks();
	Machine machine{program};
	fill(machine);
	/* Compiles and links both blocks. */
	{
		auto cpu = entry_state();
		const auto result = machine.run(cpu, 100);
		dump("budget whole", result, cpu, machine.digest());
		expect(result.reason == ExitReason::system_call, "budget whole", "reason");
		expect(result.retired_instructions == 9, "budget whole", "retired");
	}
	for (const std::size_t budget : {1, 3, 4, 5, 8, 9}) {
		const std::string label = "budget " + std::to_string(budget);
		auto cpu = entry_state();
		cpu.gpr(Register::rax) = 100;
		auto result = machine.run(cpu, budget);
		dump(label, result, cpu, machine.digest());
		if (budget == 9) {
			expect(result.reason == ExitReason::system_call, label, "reason");
			continue;
		}
		expect(result.reason == ExitReason::instruction_budget, label, "reason");
		const bool first = budget < 3;
		expect(cpu.rip == program.at[first ? 0 : 3], label, "rip");
		expect(result.retired_instructions == (first ? 0U : 3U), label, "retired");
		expect(cpu.gpr(Register::rax) == (first ? 100U : 101U), label, "rax");
		expect(cpu.gpr(Register::rdx) == 0xdddd, label, "rdx");
		result = machine.run(cpu, 100);
		dump(label + " resumed", result, cpu, machine.digest());
		expect(result.reason == ExitReason::system_call, label, "resumed");
		expect(cpu.gpr(Register::rax) == 101, label, "resumed rax");
		expect(cpu.gpr(Register::rdx) == 11, label, "resumed rdx");
	}
}

/* The first block's sum leaves arithmetic flags that the second block reads,
 * and a budget ends at either block's entry. */
void flags_across_a_budget()
{
	Program program;
	program.add({0x48, 0x01, 0xd8})  /* add rax, rbx */
		.add({0xeb, 0x00})       /* jmp to the next instruction */
		.add({0x9c})             /* pushfq */
		.add({0x5a})             /* pop rdx */
		.add({0x0f, 0x05});      /* syscall */
	struct Sum {
		std::uint64_t rax;
		std::uint64_t rbx;
		/* CF, PF, AF, ZF, SF and OF of the sum. */
		std::uint64_t flags;
	};
	static constexpr Sum sums[] = {
		{0x7fffffffffffffffULL, 1, 0x894},
		{0x8000000000000000ULL, 0x8000000000000000ULL, 0x845},
		{5, 0xfffffffffffffffdULL, 0x011},
		{1, 1, 0},
	};
	Machine machine{program};
	fill(machine);
	/* Compiles and links both blocks. */
	auto warming = entry_state();
	expect(machine.run(warming, 100).reason == ExitReason::system_call,
		"flags", "the warming run");
	for (const auto &sum : sums) {
		const std::string label = "flags " + std::to_string(sum.flags);
		/* The sum has to set or clear every flag it starts without. */
		const auto seeded = flag_mask & ~sum.flags;
		auto cpu = entry_state();
		cpu.gpr(Register::rax) = sum.rax;
		cpu.gpr(Register::rbx) = sum.rbx;
		cpu.rflags |= seeded;
		auto result = machine.run(cpu, 1);
		dump(label + " before", result, cpu, machine.digest());
		expect(result.reason == ExitReason::instruction_budget &&
			cpu.rip == program.at[0], label, "stops before the sum");
		expect((cpu.rflags & flag_mask) == seeded, label, "flags kept");
		result = machine.run(cpu, 2);
		dump(label, result, cpu, machine.digest());
		expect(result.reason == ExitReason::instruction_budget &&
			cpu.rip == program.at[2], label, "stops after the sum");
		expect((cpu.rflags & flag_mask) == sum.flags, label, "flags at the exit");
		result = machine.run(cpu, 100);
		dump(label + " resumed", result, cpu, machine.digest());
		expect(result.reason == ExitReason::system_call, label, "resumed");
		expect((cpu.gpr(Register::rdx) & flag_mask) == sum.flags, label,
			"flags after the resume");
	}
}

/* A block that branches back to itself until RCX is zero. */
void loop_budget()
{
	Program program;
	program.add({0x48, 0x03, 0x06})   /* add rax, [rsi] */
		.add({0x48, 0xff, 0xc9})  /* dec rcx */
		.add({0x75, 0xf8})        /* jnz to the start */
		.add({0x0f, 0x05});       /* syscall */
	Machine machine{program};
	fill(machine);
	auto cpu = entry_state();
	cpu.gpr(Register::rcx) = 100;
	for (const std::size_t budget : {10, 1, 7, 1000}) {
		const std::string label = "loop budget " + std::to_string(budget);
		const auto result = machine.run(cpu, budget);
		dump(label, result, cpu, machine.digest());
		if (budget == 1000)
			expect(result.reason == ExitReason::system_call &&
				cpu.gpr(Register::rax) == 200, label, "finishes");
		else
			expect(result.reason == ExitReason::instruction_budget &&
				cpu.rip == program.at[0], label, "stops at the loop");
	}
}

/* One instruction at a time, by RFLAGS.TF and by the request. */
void steps(bool by_flag, int bad)
{
	const std::string name = std::string{by_flag ? "step TF" : "step single"} +
		(bad < 0 ? "" : " onto a fault");
	const auto program = three_accesses();
	Machine machine{program};
	fill(machine);
	auto cpu = entry_state();
	if (by_flag)
		cpu.rflags |= trap_flag;
	if (bad == 1)
		cpu.gpr(Register::rdi) = unmapped + 16;
	if (bad == 2)
		cpu.gpr(Register::rbp) = unmapped + 24;
	const int faulting = bad == 1 ? 3 : bad == 2 ? 5 : -1;
	for (int index = 0; index < 8; ++index) {
		const std::string label = name + " " + std::to_string(index);
		const auto result = machine.run(cpu, by_flag ? 100 : 1, !by_flag);
		dump(label, result, cpu, machine.digest());
		if (index == faulting) {
			expect(result.reason == ExitReason::memory_fault, label, "reason");
			expect_fault(result, bad == 1 ? unmapped + 16 : unmapped + 24,
				bad == 1 ? MemoryAccess::write : MemoryAccess::read, label);
			expect(cpu.rip == program.at[index], label, "rip");
			return;
		}
		if (index < 7) {
			expect(cpu.rip == program.at[index + 1], label, "rip");
			expect(result.retired_instructions == 1, label, "retired");
		} else {
			expect(result.reason == ExitReason::system_call, label, "syscall");
		}
	}
}

void stepped_locked_add()
{
	const auto program = locked_add();
	Machine machine{program};
	fill(machine);
	auto cpu = entry_state();
	cpu.rflags |= trap_flag;
	cpu.gpr(Register::rsi) = data_base + 0x10c;
	const auto before = machine.get(data_base + 0x10c);
	for (int index = 0; index < 4; ++index) {
		const std::string label = "step locked " + std::to_string(index);
		const auto result = machine.run(cpu, 100);
		dump(label, result, cpu, machine.digest());
		expect(result.reason == ExitReason::single_step, label, "reason");
		expect(cpu.rip == program.at[index + 1], label, "rip");
	}
	expect(machine.get(data_base + 0x10c) == before + 5, "step locked", "operand");
}

/* RDTSC, RDTSCP, the 256-bit AES round and the 256-bit carry-less product
 * write no flag. A load or a store after one faults before a CMP that writes
 * every flag, so the state saved at the fault carries the flags the guest set
 * on entry, never the ones of an operation the translation used inside. The
 * control is the same shape around a plain move. */
void timestamp_flags()
{
	using Bytes = std::vector<std::uint8_t>;
	struct Read {
		const char *name;
		std::vector<Bytes> instructions;
		bool counter;
	};
	static const Read reads[] = {
		{"rdtsc", {{0x0f, 0x31}}, true},
		{"rdtscp", {{0x0f, 0x01, 0xf9}}, true},
		{"control", {{0x4d, 0x89, 0xda}}, false},  /* mov r10, r11 */
		{"vaesenc", {{0xc4, 0xe2, 0x75, 0xdc, 0xc2}}, false},  /* ymm0, ymm1, ymm2 */
		{"vpclmulqdq", {{0xc4, 0xe3, 0x75, 0x44, 0xc2, 0x00}}, false},
		/* vaesenc ymm12, ymm13, ymm14; vpclmulqdq ymm12, ymm13, ymm14, 0x11 */
		{"vaesenc, vpclmulqdq high",
			{{0xc4, 0x42, 0x15, 0xdc, 0xe6}, {0xc4, 0x43, 0x15, 0x44, 0xe6, 0x11}}, false},
	};
	/* Subsets of CF, PF, AF, ZF, SF and OF. */
	static constexpr std::uint64_t seeds[] = {0, 0x40, 0x880, 0x1, 0x8d5, 0x8c4};
	for (const auto &read : reads) {
		for (const bool store : {false, true}) {
			Program program;
			for (const auto &instruction : read.instructions)
				program.add_bytes(instruction);
			const std::size_t faulting = read.instructions.size();
			if (store)
				program.add({0x48, 0x89, 0x1f});  /* mov [rdi], rbx */
			else
				program.add({0x48, 0x8b, 0x1f});  /* mov rbx, [rdi] */
			program.add({0x45, 0x39, 0xc8})           /* cmp r8d, r9d */
				.add({0x0f, 0x05});               /* syscall */
			for (const std::uint64_t seed : seeds) {
				const std::string label = std::string{"timestamp flags "} +
					read.name + (store ? " store " : " load ") +
					std::to_string(seed);
				for (const bool stepped : {false, true}) {
					const std::string how = label + (stepped ? " stepped" : "");
					/* Each run starts a thread whose last value is zero. */
					Machine machine{program};
					fill(machine);
					auto cpu = entry_state();
					cpu.rflags |= seed;
					cpu.gpr(Register::rdi) = unmapped + 16;
					cpu.gpr(Register::rax) = 0;
					cpu.gpr(Register::rdx) = 0;
					uml::cpu::ExecutionResult result;
					if (stepped) {
						for (std::size_t index = 0; index < faulting; ++index) {
							result = machine.run(cpu, 1, true);
							dump(how + " step " + std::to_string(index), result, cpu,
								machine.digest());
							expect(result.reason == ExitReason::instruction_budget &&
								cpu.rip == program.at[index + 1], how,
								"stops after the instruction");
							expect((cpu.rflags & flag_mask) == seed, how,
								"flags after the instruction");
						}
						result = machine.run(cpu, 1, true);
					} else {
						result = machine.run(cpu, 100);
					}
					dump(how, result, cpu, machine.digest());
					expect(result.reason == ExitReason::memory_fault, how, "reason");
					expect_fault(result, unmapped + 16,
						store ? MemoryAccess::write : MemoryAccess::read, how);
					expect(cpu.rip == program.at[faulting], how, "rip");
					expect(result.retired_instructions == (stepped ? 0U : faulting), how,
						"retired");
					expect((cpu.rflags & flag_mask) == seed, how,
						"flags at the fault");
					expect(((cpu.gpr(Register::rax) | cpu.gpr(Register::rdx)) != 0) ==
						read.counter, how, "the counter");
				}
			}
		}
	}
	/* Nothing after the read but a system call: the flags go out unchanged. */
	for (const std::uint64_t seed : seeds) {
		Program program;
		program.add({0x0f, 0x31}).add({0x0f, 0x05});  /* rdtsc; syscall */
		const std::string label = "timestamp flags to a system call " +
			std::to_string(seed);
		Machine machine{program};
		fill(machine);
		auto cpu = entry_state();
		cpu.rflags |= seed;
		const auto result = machine.run(cpu, 100);
		dump(label, result, cpu, machine.digest());
		expect(result.reason == ExitReason::system_call, label, "reason");
		expect((cpu.rflags & flag_mask) == seed, label, "flags at the exit");
	}
}

/* Three reads of the counter, the last two in one block behind an instruction
 * that may leave it, each above the one before it however the guest leaves the
 * block between the first and the second: a fault the guest resolves, a
 * cooperative yield inside a string instruction, a trap flag, and a request to
 * retire one instruction. The reads are compared and not printed; the second
 * and third read follow each other closely enough to take the same value if
 * the third did not follow the second. */
void timestamp_between_exits()
{
	using Bytes = std::vector<std::uint8_t>;
	struct Read {
		const char *name;
		Bytes bytes;
	};
	const Read reads[] = {{"rdtsc", {0x0f, 0x31}}, {"rdtscp", {0x0f, 0x01, 0xf9}}};
	enum class Exit { fault, yield, trap_flag, single };
	struct Way {
		const char *name;
		Exit exit;
	};
	const Way ways[] = {{"fault", Exit::fault}, {"yield", Exit::yield},
		{"trap flag", Exit::trap_flag}, {"single", Exit::single}};
	constexpr std::size_t yield_bytes = 64 * 1024;
	constexpr unsigned repeats = 300;
	for (const auto &read : reads) {
		for (const auto &way : ways) {
			const std::string label = std::string{"timestamp reads around "} + way.name +
				" " + read.name;
			Program program;
			const auto take = [&](std::initializer_list<std::uint8_t> into) {
				program.add_bytes(read.bytes)
					.add({0x48, 0xc1, 0xe2, 0x20}) /* shl rdx, 32 */
					.add({0x48, 0x09, 0xd0}) /* or rax, rdx */
					.add(into);
			};
			take({0x49, 0x89, 0xc0}); /* mov r8, rax */
			std::size_t leaving = 0;
			if (way.exit == Exit::yield) {
				program.add({0x4c, 0x89, 0xd9}); /* mov rcx, r11 */
				leaving = program.at.size();
				program.add({0xf3, 0xaa}); /* rep stosb */
			} else {
				leaving = program.at.size();
				program.add(way.exit == Exit::fault ?
					std::initializer_list<std::uint8_t>{0x48, 0x8b, 0x1f} /* mov rbx, [rdi] */ :
					std::initializer_list<std::uint8_t>{0x48, 0x8b, 0x1e}); /* mov rbx, [rsi] */
			}
			take({0x49, 0x89, 0xc1}); /* mov r9, rax */
			take({0x49, 0x89, 0xc2}); /* mov r10, rax */
			program.add({0x0f, 0x05}); /* syscall */
			const std::uint64_t end = program.at.back();
			Machine machine{program};
			fill(machine);
			machine.memory.add_region(data_end, yield_bytes + 0x1000, false);
			bool pass = true;
			bool left = way.exit != Exit::fault && way.exit != Exit::yield;
			unsigned exits = 0;
			for (unsigned round = 0; round < repeats && pass; ++round) {
				auto cpu = entry_state();
				cpu.gpr(Register::rdi) = way.exit == Exit::fault ? unmapped + 16 : data_end;
				cpu.gpr(Register::r11) = yield_bytes + 1;
				std::atomic_bool interrupted{way.exit == Exit::yield};
				machine.interrupt.stop = way.exit == Exit::yield ? &interrupted : nullptr;
				if (way.exit == Exit::trap_flag)
					cpu.rflags |= trap_flag;
				bool done = false;
				for (unsigned run = 0; run < 64 && !done && pass; ++run) {
					const auto result = way.exit == Exit::single ? machine.run(cpu, 1, true) :
						machine.run(cpu, 4096);
					switch (result.reason) {
					case ExitReason::system_call:
						done = true;
						break;
					case ExitReason::memory_fault:
						pass = way.exit == Exit::fault && cpu.rip == program.at[leaving];
						left = true;
						cpu.gpr(Register::rdi) = data_end;
						break;
					case ExitReason::instruction_budget:
					case ExitReason::single_step:
						left = left || (way.exit == Exit::yield && cpu.rip == program.at[leaving]);
						interrupted = false;
						done = cpu.rip == end && way.exit == Exit::trap_flag;
						break;
					default:
						pass = false;
					}
					exits += result.reason != ExitReason::system_call;
				}
				pass = pass && done;
				pass = pass && cpu.gpr(Register::r9) > cpu.gpr(Register::r8) &&
					cpu.gpr(Register::r10) > cpu.gpr(Register::r9);
			}
			expect(pass, label, "each read above the one before it");
			expect(left && exits >= repeats, label, "the guest left the block between the reads");
		}
	}
}

/* These exits observe the state between guest instructions, before a corpus
 * program could reach its final HLT. MMX and x87 alias the same registers,
 * so exercise each in a separate dispatch. */
void vector_exits()
{
	struct Case {
		const char *name;
		std::initializer_list<std::uint8_t> instruction;
		ExitReason reason;
	};
	const Case exits[] = {
		{"page fault", {0xc5, 0xfe, 0x6f, 0x06}, ExitReason::memory_fault}, // vmovdqu ymm0, [rsi]
		{"alignment fault", {0x48, 0x8b, 0x06}, ExitReason::memory_fault}, // mov rax, [rsi]
		{"SIMD exception", {0xf3, 0x0f, 0x5e, 0xd3}, ExitReason::floating_point_trap}, // divss xmm2, xmm3
		{"FP mode change", {0x0f, 0xae, 0x16}, ExitReason::instruction_budget}, // ldmxcsr [rsi]
		{"cooperative yield", {0xf3, 0xaa}, ExitReason::instruction_budget}, // rep stosb
		{"block budget", {0xeb, 0x00}, ExitReason::instruction_budget}, // jmp next
		{"debugger step", {0x0f, 0x05}, ExitReason::single_step},
		{"breakpoint", {0xcc}, ExitReason::breakpoint},
		{"syscall", {0x0f, 0x05}, ExitReason::system_call},
	};
	constexpr std::uint64_t mmx_value = 0x0123456789abcdefULL;
	constexpr std::size_t yield_bytes = 64 * 1024;
	for (const auto &test : exits) {
		const std::string name = test.name;
		const bool step = test.reason == ExitReason::single_step;
		const bool yield = name == "cooperative yield";
		const bool fault = test.reason == ExitReason::memory_fault ||
			test.reason == ExitReason::floating_point_trap;
		for (const bool mmx : {false, true}) {
			const auto label = "vector " + name + (mmx ? " MMX" : " x87");
			Program program;
			program.add({0xc5, 0xfd, 0x76, 0xc0}) // vpcmpeqd ymm0, ymm0, ymm0
				.add({0x66, 0x0f, 0xef, 0xc0}); // pxor xmm0, xmm0, preserving the upper half
			if (mmx)
				program.add({0x48, 0x0f, 0x6e, 0xc3}); // movq mm0, rbx
			else
				program.add({0xd9, 0xe8}); // fld1
			program.add(test.instruction).add({0x0f, 0x05});
			Machine machine{program};
			auto cpu = entry_state();
			cpu.gpr(Register::rbx) = mmx_value;
			cpu.vectors[0].fill(std::byte{0x5a});
			const std::atomic_bool interrupted{true};
			if (name == "page fault") {
				cpu.gpr(Register::rsi) = unmapped;
			} else if (name == "alignment fault") {
				cpu.gpr(Register::rsi) = first_load + 1;
				cpu.rflags |= 1ULL << 18; // AC
			} else if (name == "SIMD exception") {
				cpu.mxcsr &= ~(1U << 9); // unmask divide-by-zero
				constexpr std::uint32_t one = 0x3f800000;
				std::memcpy(cpu.vectors[2].data(), &one, sizeof one);
			} else if (name == "FP mode change") {
				machine.put(first_load, cpu.mxcsr | (1U << 15)); // set FTZ
			} else if (yield) {
				machine.memory.add_region(data_end, yield_bytes + 0x1000, false);
				cpu.gpr(Register::rdi) = data_end;
				cpu.gpr(Register::rcx) = yield_bytes + 1;
				machine.interrupt.stop = &interrupted;
			}
			if (step) {
				cpu.rflags |= trap_flag;
				for (std::size_t i = 0; i < 2; ++i) {
					const auto result = machine.run(cpu, 100);
					expect(result.reason == ExitReason::single_step &&
						result.retired_instructions == 1 &&
						cpu.rip == program.at[i + 1], label, "step through setup");
				}
			}
			const auto budget = name == "block budget" ? 4U : 4096U;
			const auto result = machine.run(cpu, budget);
			expect(result.reason == test.reason, label, "reason");
			expect(result.retired_instructions == (step ? 1U : fault || yield ? 3U : 4U),
				label, "retired");
			expect(cpu.rip == program.at[fault || yield || step ? 3 : 4], label, "rip");
			if (name == "page fault")
				expect_fault(result, unmapped, MemoryAccess::read, label);
			if (name == "alignment fault")
				expect(result.fault.alignment, label, "#AC");
			if (name == "SIMD exception")
				expect(result.syndrome == 19, label, "#XM");
			if (name == "FP mode change")
				expect(cpu.mxcsr == 0x9f80, label, "FTZ set");
			if (yield)
				expect(cpu.gpr(Register::rcx) == 1 &&
					(cpu.rflags & x86_64::rflags_resume) != 0, label, "yield after 64 KiB");
			const auto &ymm = cpu.vectors[0];
			expect(std::all_of(ymm.begin(), ymm.begin() + 16,
				[](std::byte byte) { return byte == std::byte{0}; }), label, "XMM0");
			expect(std::all_of(ymm.begin() + 16, ymm.end(),
				[](std::byte byte) { return byte == std::byte{0xff}; }), label, "YMM0 upper half");
			if (mmx) {
				expect(cpu.mmx[0] == mmx_value && cpu.x87[0].sign_exponent == 0xffff,
					label, "MM0");
			} else {
				expect(cpu.x87_top == 7 && cpu.x87_tag == 0x3fff &&
					cpu.x87[7].significand == (1ULL << 63) &&
					cpu.x87[7].sign_exponent == 0x3fff, label, "ST(0), TOP and tag");
			}
		}
	}
}

bool vector_bytes_are(const x86_64::CpuState &cpu, unsigned reg, std::size_t first,
	std::size_t last, std::byte value)
{
	const auto &ymm = cpu.vectors[reg];
	return std::all_of(ymm.begin() + first, ymm.begin() + last,
		[value](std::byte byte) { return byte == value; });
}

/* A register defined twice in one block. The first value has been published at
 * an instruction boundary and may be kept for reuse; the second replaces it and
 * must be published before the next instruction can fault or exit. A register
 * that is written only once, as in vector_exits, cannot tell a translator that
 * keeps a replaced value's "already published" mark from one that drops it.
 * The registers are the upper halves of YMM0 to YMM3, which only a 256-bit
 * instruction writes in full; MM0; and the direction flag. Each case exits by a
 * page fault on a load that touches none of them, and by SYSCALL. */
void redefinitions()
{
	using Bytes = std::vector<std::uint8_t>;
	struct Case {
		const char *name;
		std::vector<Bytes> instructions;
		void (*prepare)(Machine &, x86_64::CpuState &);
		void (*check)(const x86_64::CpuState &, const std::string &);
	};
	static constexpr std::uint64_t first_mmx = 0x0123456789abcdefULL;
	static constexpr std::uint64_t second_mmx = 0xfedcba9876543210ULL;
	const Bytes ones0{0xc5, 0xfd, 0x76, 0xc0};   // vpcmpeqd ymm0, ymm0, ymm0
	const Bytes ones2{0xc5, 0xed, 0x76, 0xd2};   // vpcmpeqd ymm2, ymm2, ymm2
	const Bytes ones3{0xc5, 0xe5, 0x76, 0xdb};   // vpcmpeqd ymm3, ymm3, ymm3
	const Bytes zero0{0xc5, 0xf9, 0xef, 0xc0};   // vpxor xmm0, xmm0, xmm0
	const Bytes zero2{0xc5, 0xe9, 0xef, 0xd2};   // vpxor xmm2, xmm2, xmm2
	const Bytes zero3{0xc5, 0xe1, 0xef, 0xdb};   // vpxor xmm3, xmm3, xmm3
	const Bytes copy0{0xc5, 0xf9, 0x6f, 0xc1};   // vmovdqa xmm0, xmm1
	const Bytes load0{0xc5, 0xfe, 0x6f, 0x07};   // vmovdqu ymm0, [rdi]
	const Bytes inc_rax{0x48, 0xff, 0xc0};       // inc rax
	const Bytes inc_rcx{0x48, 0xff, 0xc1};       // inc rcx
	const Bytes std_{0xfd};                      // std
	const Bytes cld{0xfc};                       // cld
	const Bytes movq_rbx{0x48, 0x0f, 0x6e, 0xc3}; // movq mm0, rbx
	const Bytes movq_rcx{0x48, 0x0f, 0x6e, 0xc1}; // movq mm0, rcx
	const auto none = [](Machine &, x86_64::CpuState &) {};
	const std::vector<Case> cases_to_run = {
		{"YMM0 zeroed by a VEX.128 idiom", {ones0, zero0}, none,
			[](const x86_64::CpuState &cpu, const std::string &label) {
				expect(vector_bytes_are(cpu, 0, 0, 32, std::byte{0}), label,
					"YMM0 is zero");
			}},
		{"YMM0 low half copied, upper half zeroed", {ones0, copy0},
			[](Machine &, x86_64::CpuState &cpu) {
				cpu.vectors[1].fill(std::byte{0x5a});
			},
			[](const x86_64::CpuState &cpu, const std::string &label) {
				expect(vector_bytes_are(cpu, 0, 0, 16, std::byte{0x5a}), label,
					"XMM0 is the copy");
				expect(vector_bytes_are(cpu, 0, 16, 32, std::byte{0}), label,
					"YMM0 upper half is zero");
			}},
		{"YMM0 zeroed after other instructions",
			{ones0, inc_rax, inc_rcx, inc_rax, copy0, inc_rcx, inc_rax},
			[](Machine &, x86_64::CpuState &cpu) {
				cpu.vectors[1].fill(std::byte{0x5a});
			},
			[](const x86_64::CpuState &cpu, const std::string &label) {
				expect(vector_bytes_are(cpu, 0, 0, 16, std::byte{0x5a}), label,
					"XMM0 is the copy");
				expect(vector_bytes_are(cpu, 0, 16, 32, std::byte{0}), label,
					"YMM0 upper half is zero");
			}},
		{"YMM0 replaced by a 256-bit load", {ones0, load0},
			[](Machine &machine, x86_64::CpuState &cpu) {
				cpu.gpr(Register::rdi) = first_load;
				for (std::uint8_t index = 0; index < 32; ++index)
					machine.data[first_load - data_base + index] =
						static_cast<std::byte>(index + 1);
			},
			[](const x86_64::CpuState &cpu, const std::string &label) {
				bool same = true;
				for (std::size_t index = 0; index < 32; ++index)
					same = same && cpu.vectors[0][index] ==
						static_cast<std::byte>(index + 1);
				expect(same, label, "YMM0 is the load");
			}},
		{"YMM3 zeroed beside YMM2", {ones2, ones3, zero3}, none,
			[](const x86_64::CpuState &cpu, const std::string &label) {
				expect(vector_bytes_are(cpu, 2, 0, 32, std::byte{0xff}), label,
					"YMM2 is kept");
				expect(vector_bytes_are(cpu, 3, 0, 32, std::byte{0}), label,
					"YMM3 is zero");
			}},
		{"YMM2 zeroed beside YMM3", {ones2, ones3, zero2}, none,
			[](const x86_64::CpuState &cpu, const std::string &label) {
				expect(vector_bytes_are(cpu, 2, 0, 32, std::byte{0}), label,
					"YMM2 is zero");
				expect(vector_bytes_are(cpu, 3, 0, 32, std::byte{0xff}), label,
					"YMM3 is kept");
			}},
		{"MM0 written twice", {movq_rbx, movq_rcx},
			[](Machine &, x86_64::CpuState &cpu) {
				cpu.gpr(Register::rbx) = first_mmx;
				cpu.gpr(Register::rcx) = second_mmx;
			},
			[](const x86_64::CpuState &cpu, const std::string &label) {
				expect(cpu.mmx[0] == second_mmx && cpu.x87[0].sign_exponent == 0xffff,
					label, "MM0 is the second value");
			}},
		{"direction flag set, then cleared", {std_, cld}, none,
			[](const x86_64::CpuState &cpu, const std::string &label) {
				expect((cpu.rflags & x86_64::rflags_direction) == 0, label,
					"DF is clear");
			}},
		{"direction flag cleared, then set", {cld, std_}, none,
			[](const x86_64::CpuState &cpu, const std::string &label) {
				expect((cpu.rflags & x86_64::rflags_direction) != 0, label,
					"DF is set");
			}},
	};
	for (const auto &test : cases_to_run) {
		for (const bool by_fault : {true, false}) {
			const std::string label = std::string{"redefinition "} + test.name +
				(by_fault ? " fault" : " syscall");
			Program program;
			for (const auto &instruction : test.instructions)
				program.add_bytes(instruction);
			const auto exits_at = program.at.size();
			if (by_fault)
				program.add({0x48, 0x8b, 0x06}); // mov rax, [rsi]
			else
				program.add({0x0f, 0x05});       // syscall
			program.add({0x0f, 0x05});
			Machine machine{program};
			auto cpu = entry_state();
			cpu.gpr(Register::rsi) = unmapped;
			test.prepare(machine, cpu);
			const auto result = machine.run(cpu, 4096);
			dump(label, result, cpu, machine.digest());
			if (by_fault) {
				expect(result.reason == ExitReason::memory_fault, label, "reason");
				expect_fault(result, unmapped, MemoryAccess::read, label);
				expect(result.retired_instructions == exits_at, label, "retired");
				expect(cpu.rip == program.at[exits_at], label, "rip");
			} else {
				expect(result.reason == ExitReason::system_call, label, "reason");
				expect(result.retired_instructions == exits_at + 1, label, "retired");
				expect(cpu.rip == program.at[exits_at + 1], label, "rip");
			}
			test.check(cpu, label);
		}
	}
}

/* The far cases. Each block counts itself with a locked add across a granule,
 * pushes and pops fourteen times in the same page, and loads once from another
 * page that shares its lookup slot, so every block misses, and branches to the
 * next. */
constexpr unsigned far_blocks = 64'000;
constexpr unsigned far_block_bytes = 46;
constexpr unsigned far_block_instructions = 32;
constexpr unsigned far_last_load_offset = 38;
constexpr unsigned far_last_load_retired = 30;
constexpr unsigned far_step = 1000;
/* 2^14 pages of 4 KiB: the lookup's reach. */
constexpr std::uint64_t far_alias = data_base + (std::uint64_t{1} << 26);

Program far_program()
{
	Program program;
	program.bytes.reserve(std::size_t{far_blocks} * far_block_bytes + 2);
	for (unsigned block = 0; block < far_blocks; ++block) {
		program.bytes.insert(program.bytes.end(),
			{0xb8, 1, 0, 0, 0,                      /* mov eax, 1 */
			 0xf0, 0x48, 0x01, 0x46, 0x7c});         /* lock add [rsi+0x7c], rax */
		for (unsigned index = 0; index < 14; ++index)
			program.bytes.insert(program.bytes.end(),
				{0x50, 0x5b});                  /* push rax; pop rbx */
		program.bytes.insert(program.bytes.end(),
			{0x48, 0x8b, 0x0f,                      /* mov rcx, [rdi] */
			 0xe9, 0, 0, 0, 0});                    /* jmp to the next block */
	}
	program.bytes.insert(program.bytes.end(), {0x0f, 0x05});
	return program;
}

void far(std::uint32_t buffer_bytes)
{
	const std::string name = "far " + std::to_string(buffer_bytes);
	const auto program = far_program();
	expect(program.bytes.size() == std::size_t{far_blocks} * far_block_bytes + 2,
		name, "block size");
	Machine machine{program, {.code_pool_bytes = buffer_bytes,
		.code_pool_start_bytes = buffer_bytes}};
	auto *alias = machine.memory.add_region(far_alias, 0x1000, false);
	std::memset(alias, 0, 0x1000);
	x86_64::CpuState cpu{};
	cpu.rip = code_base;
	cpu.rflags = 0x202;
	cpu.gpr(Register::rsi) = data_base;
	cpu.gpr(Register::rdi) = far_alias;
	cpu.gpr(Register::rsp) = data_base + 0x800;
	std::uint64_t counted = 0;
	const auto block_at = [](unsigned block) {
		return code_base + std::uint64_t{block} * far_block_bytes;
	};
	unsigned block = 0;
	while (block + far_step < far_blocks && failures == 0) {
		const std::string label = name + " block " + std::to_string(block);
		auto result = machine.run(cpu,
			std::size_t{far_step} * far_block_instructions);
		block += far_step;
		counted += far_step;
		expect(result.reason == ExitReason::instruction_budget, label, "budget");
		expect(cpu.rip == block_at(block), label, "budget rip");
		expect(machine.get(data_base + 0x7c) == counted, label, "count");
		/* A fault at the block's last access, after its locked add. */
		auto probe = cpu;
		probe.gpr(Register::rdi) = unmapped;
		result = machine.run(probe, far_block_instructions);
		++counted;
		expect(result.reason == ExitReason::memory_fault, label, "last fault");
		expect_fault(result, unmapped, MemoryAccess::read, label);
		expect(probe.rip == block_at(block) + far_last_load_offset, label,
			"last fault rip");
		expect(result.retired_instructions == far_last_load_retired, label,
			"last fault retired");
		expect(probe.gpr(Register::rbx) == 1 &&
			probe.gpr(Register::rsp) == data_base + 0x800, label,
			"last fault registers");
		/* A fault of the locked operand, which resumes in cold code. */
		probe = cpu;
		probe.gpr(Register::rsi) = unmapped;
		result = machine.run(probe, far_block_instructions);
		expect(result.reason == ExitReason::memory_fault, label, "locked fault");
		expect_fault(result, unmapped + 0x7c, MemoryAccess::write, label);
		expect(probe.rip == block_at(block) + 5, label, "locked fault rip");
		expect(result.retired_instructions == 1, label, "locked fault retired");
		if (block % (20 * far_step) == 0)
			dump(label, result, probe, machine.digest());
	}
	const auto result = machine.run(cpu,
		std::size_t{far_blocks} * far_block_instructions);
	counted += far_blocks - block;
	dump(name + " end", result, cpu, machine.digest());
	expect(result.reason == ExitReason::system_call, name, "the end");
	expect(machine.get(data_base + 0x7c) == counted, name, "final count");
	expect(machine.engine.code_buffer_wraps() >= 1, name,
		"the buffer filled and started over");
	std::printf("%s: wraps %llu\n", name.c_str(),
		static_cast<unsigned long long>(machine.engine.code_buffer_wraps()));
}

/* Register-only vector instructions run on the translator without publishing
 * the registers that have no host register between them: the next instruction
 * that can fault or leave the block publishes them. A block of such
 * instructions followed by each kind of exit must leave the state that the
 * same instructions leave one dispatch at a time, where every instruction
 * boundary is an exit. The sequences write the same registers more than once,
 * with a destination that is also the key or the state of an AES round. The
 * exits include the memory forms of the same instructions, which are never
 * deferred: a fault in one must find every register of the instructions
 * before it. */
void deferred_publication()
{
	using Bytes = std::vector<std::uint8_t>;
	struct Step {
		Bytes bytes;
		const char *text;
	};
	const Step aes_chain[] = {
		{{0xc4, 0xe2, 0x7d, 0xdc, 0xc1}, "vaesenc ymm0, ymm0, ymm1"},
		{{0xc4, 0xe2, 0x7d, 0xdc, 0xc2}, "vaesenc ymm0, ymm0, ymm2"},
		{{0xc4, 0xe2, 0x7d, 0xdd, 0xc3}, "vaesenclast ymm0, ymm0, ymm3"},
		{{0xc4, 0xe2, 0x5d, 0xde, 0xe1}, "vaesdec ymm4, ymm4, ymm1"},
		{{0xc4, 0xe2, 0x5d, 0xdf, 0xe3}, "vaesdeclast ymm4, ymm4, ymm3"},
		{{0xc4, 0xe2, 0x7d, 0xdc, 0xc9}, "vaesenc ymm1, ymm0, ymm1"},
		{{0xc4, 0xe2, 0x55, 0xde, 0xed}, "vaesdec ymm5, ymm5, ymm5"},
	};
	const Step product_chain[] = {
		{{0xc4, 0xe3, 0x75, 0x44, 0xf2, 0x00}, "vpclmulqdq ymm6, ymm1, ymm2, 0x00"},
		{{0xc5, 0xdd, 0xef, 0xe6}, "vpxor ymm4, ymm4, ymm6"},
		{{0xc4, 0xe3, 0x75, 0x44, 0xf2, 0x11}, "vpclmulqdq ymm6, ymm1, ymm2, 0x11"},
		{{0xc5, 0xd5, 0xef, 0xee}, "vpxor ymm5, ymm5, ymm6"},
		{{0xc4, 0xe3, 0x75, 0x44, 0xfa, 0x01}, "vpclmulqdq ymm7, ymm1, ymm2, 0x01"},
		{{0xc4, 0xe3, 0x75, 0x44, 0xfa, 0x10}, "vpclmulqdq ymm7, ymm1, ymm2, 0x10"},
		{{0xc5, 0xd5, 0xef, 0xef}, "vpxor ymm5, ymm5, ymm7"},
	};
	const Step mixed_chain[] = {
		{{0xc5, 0xf5, 0xdb, 0xce}, "vpand ymm1, ymm1, ymm6"},
		{{0xc5, 0xed, 0xeb, 0xd7}, "vpor ymm2, ymm2, ymm7"},
		{{0xc4, 0xe2, 0x65, 0x00, 0xdd}, "vpshufb ymm3, ymm3, ymm5"},
		{{0xc5, 0xfd, 0x6f, 0xf4}, "vmovdqa ymm6, ymm4"},
		{{0xc4, 0xe3, 0x7d, 0x39, 0xf7, 0x01}, "vextracti128 xmm7, ymm6, 1"},
		{{0xc4, 0xe3, 0x75, 0x38, 0xcf, 0x01}, "vinserti128 ymm1, ymm1, xmm7, 1"},
		{{0xc4, 0xe2, 0x7d, 0xdc, 0xc1}, "vaesenc ymm0, ymm0, ymm1"},
		{{0xc5, 0xe9, 0xef, 0xd2}, "vpxor xmm2, xmm2, xmm2"},
		{{0xc5, 0xf8, 0x77}, "vzeroupper"},
		{{0xc4, 0xe3, 0x75, 0x44, 0xf2, 0x00}, "vpclmulqdq ymm6, ymm1, ymm2, 0x00"},
	};
	/* What each exit does, alone and at the end of a run: the reason that ends
	 * the dispatch, and whether the instruction retires and RIP moves past it,
	 * or it stops at its own address with a fault. */
	struct Exit {
		Bytes bytes;
		const char *text;
		ExitReason reason;
		bool retires;
	};
	const Exit exits[] = {
		{{0x0f, 0x05}, "syscall", ExitReason::system_call, true},
		{{0x48, 0x8b, 0x06}, "mov rax, [rsi]", ExitReason::memory_fault, false},
		{{0xc5, 0xfe, 0x6f, 0x16}, "vmovdqu ymm2, [rsi]", ExitReason::memory_fault, false},
		{{0xc5, 0xe5, 0xef, 0x1e}, "vpxor ymm3, ymm3, [rsi]", ExitReason::memory_fault, false},
		{{0xc4, 0xe2, 0x75, 0xdc, 0x0e}, "vaesenc ymm1, ymm1, [rsi]",
			ExitReason::memory_fault, false},
		{{0xc4, 0xe3, 0x75, 0x44, 0x0e, 0x00}, "vpclmulqdq ymm1, ymm1, [rsi], 0x00",
			ExitReason::memory_fault, false},
		{{0x0f, 0xae, 0x17}, "ldmxcsr [rdi]", ExitReason::instruction_budget, true},
		{{0xcc}, "int3", ExitReason::breakpoint, true},
		{{0x48, 0xf7, 0xf1}, "div rcx", ExitReason::floating_point_trap, false},
	};
	struct Chain {
		const char *name;
		const Step *steps;
		std::size_t count;
	};
	const Chain chains[] = {
		{"AES rounds", aes_chain, std::size(aes_chain)},
		{"carry-less products", product_chain, std::size(product_chain)},
		{"mixed", mixed_chain, std::size(mixed_chain)},
	};
	std::uint64_t seed = 0x243f6a8885a308d3ULL;
	const auto next = [&seed] {
		seed = seed * 6364136223846793005ULL + 1442695040888963407ULL;
		return static_cast<std::byte>(seed >> 56);
	};
	for (const auto &chain : chains) {
		for (const auto &exit : exits) {
			/* No instruction before the exit, the first alone, then all. */
			for (const std::size_t length : {std::size_t{0}, std::size_t{1}, chain.count}) {
				const std::string label = std::string{"deferred "} + chain.name + " (" +
					std::to_string(length) + ") then " + exit.text;
				Program program;
				for (std::size_t index = 0; index < length; ++index)
					program.add_bytes(chain.steps[index].bytes);
				program.add_bytes(exit.bytes).add({0x0f, 0x05});
				x86_64::CpuState start = entry_state();
				for (auto &vector : start.vectors)
					for (auto &byte : vector)
						byte = next();
				start.gpr(Register::rsi) = unmapped;
				start.gpr(Register::rdi) = first_load;
				start.gpr(Register::rcx) = 0;
				Machine whole{program};
				Machine steps{program};
				for (auto *machine : {&whole, &steps}) {
					fill(*machine);
					/* Flush-to-zero, which ends the dispatch for LDMXCSR. */
					machine->put(first_load, 0x9f80);
				}
				/* Where the exit leaves RIP, and what has retired by then. */
				const auto exit_rip = program.at[length + (exit.retires ? 1 : 0)];
				const std::size_t exit_retired = length + (exit.retires ? 1 : 0);
				const auto expect_exit = [&](const uml::cpu::ExecutionResult &result,
					const x86_64::CpuState &cpu, ExitReason reason, std::size_t retired,
					const char *which) {
					const std::string where = label + " " + which;
					expect(result.reason == reason, where, "reason");
					expect(result.retired_instructions == retired, where, "retired");
					expect(cpu.rip == exit_rip, where, "rip");
					if (reason == ExitReason::memory_fault)
						expect_fault(result, unmapped, MemoryAccess::read, where);
					/* The one exit that ends the dispatch with a retired instruction
					 * and no event is the flush-to-zero change, which has taken effect. */
					if (reason == ExitReason::instruction_budget)
						expect(cpu.mxcsr == 0x9f80, where, "mxcsr");
				};

				/* One instruction at a time, a budget of one: each setup step
				 * retires and advances, so the exit is the instruction the
				 * run stops at. */
				auto one_by_one = start;
				bool reached = true;
				for (std::size_t index = 0; index < length && reached; ++index) {
					const auto step = steps.run(one_by_one, 1, true);
					reached = step.reason == ExitReason::instruction_budget &&
						step.retired_instructions == 1 &&
						one_by_one.rip == program.at[index + 1];
					expect(reached, label, "a setup step retires one instruction and advances");
					if (!reached)
						std::printf("  step %zu: reason=%d retired=%zu rip=%llx, expected rip=%llx\n",
							index, static_cast<int>(step.reason), step.retired_instructions,
							static_cast<unsigned long long>(one_by_one.rip),
							static_cast<unsigned long long>(program.at[index + 1]));
				}
				if (!reached)
					continue;
				const auto last = steps.run(one_by_one, 1, true);
				expect_exit(last, one_by_one, exit.reason, exit.retires ? 1 : 0, "on its own");

				/* The whole run reaches the same exit with the same state. */
				auto together = start;
				const auto after = whole.run(together, 4096);
				dump(label, after, together, whole.digest());
				expect_exit(after, together, exit.reason, exit_retired, "in the run");
				expect(together.registers == one_by_one.registers, label, "registers");
				expect(together.mxcsr == one_by_one.mxcsr, label, "mxcsr");
				bool same = true;
				bool changed = length == 0;
				for (std::size_t reg = 0; reg < together.vectors.size(); ++reg) {
					same = same && together.vectors[reg] == one_by_one.vectors[reg];
					changed = changed || together.vectors[reg] != start.vectors[reg];
				}
				expect(same, label, "vector registers");
				expect(changed, label, "the instructions before the exit changed a register");
			}
		}
	}
}

/* Instructions that take many of the translator's registers, among them the
 * ones beside the register that holds the budget: the budget still counts
 * every instruction, in one dispatch and across budgets that end inside the
 * loop. */
void register_pressure(bool compat)
{
	const std::string label = compat ? "register pressure, 32-bit" :
					   "register pressure, 64-bit";
	Program program;
	constexpr std::uint32_t rounds = 40;
	/* mov edi, rounds */
	program.add({0xbf, rounds, 0x00, 0x00, 0x00});
	const std::size_t loop = program.bytes.size();
	const std::size_t first = program.at.size();
	if (compat) {
		program.add({0x0f, 0xc7, 0x0e})         /* cmpxchg8b [esi] */
			.add({0xf0, 0x0f, 0xc7, 0x4e, 0x08}) /* lock cmpxchg8b [esi+8] */
			.add({0x0f, 0xa5, 0xd0})        /* shld eax, edx, cl */
			.add({0x0f, 0xad, 0xeb})        /* shrd ebx, ebp, cl */
			.add({0xd3, 0xd0})              /* rcl eax, cl */
			.add({0xd3, 0xda})              /* rcr edx, cl */
			.add({0x27})                    /* daa */
			.add({0x2f})                    /* das */
			.add({0x37})                    /* aaa */
			.add({0x3f})                    /* aas */
			.add({0xd4, 0x0a})              /* aam */
			.add({0xd5, 0x0a})              /* aad */
			.add({0xf7, 0x66, 0x10})        /* mul dword [esi+16] */
			.add({0x6b, 0x46, 0x14, 0x07})  /* imul eax, [esi+20], 7 */
			.add({0x0f, 0xc1, 0x5e, 0x18})  /* xadd [esi+24], ebx */
			.add({0x60})                    /* pushad */
			.add({0x61})                    /* popad */
			.add({0x31, 0xd2})              /* xor edx, edx */
			.add({0xf7, 0x76, 0x20});       /* div dword [esi+32] */
		/* The most: a block keeps a constant it uses again in a
		 * register, so these sixteen, each stored twice, take every
		 * one the translator has. */
		for (const std::uint8_t copy : {std::uint8_t{2}, std::uint8_t{3}}) {
			for (std::uint8_t n = 0; n < 16; ++n) {
				/* mov dword [esi+copy*256+4*n], imm32 */
				program.add({0xc7, 0x86,
					static_cast<std::uint8_t>(4 * n), copy, 0x00, 0x00,
					static_cast<std::uint8_t>(0x11 + n), 0x5a, 0xc3, 0x96});
			}
		}
		program.add({0x4f});                    /* dec edi */
	} else {
		program.add({0x0f, 0xc7, 0x0e})         /* cmpxchg8b [rsi] */
			.add({0x4b, 0x0f, 0xc7, 0x4c, 0xc8, 0x10}) /* cmpxchg16b [r8+r9*8+16] */
			.add({0x48, 0x0f, 0xa5, 0xd8})  /* shld rax, rbx, cl */
			.add({0x48, 0x0f, 0xad, 0xea})  /* shrd rdx, rbp, cl */
			.add({0x48, 0xd3, 0xd0})        /* rcl rax, cl */
			.add({0x48, 0xd3, 0xdb})        /* rcr rbx, cl */
			.add({0x48, 0xf7, 0x66, 0x48})  /* mul qword [rsi+72] */
			.add({0x48, 0x0f, 0xc1, 0x5e, 0x50}) /* xadd [rsi+80], rbx */
			.add({0xf0, 0x48, 0x0f, 0xb1, 0x5e, 0x58}) /* lock cmpxchg [rsi+88], rbx */
			.add({0xc4, 0xe2, 0xf0, 0xf7, 0xc3}) /* bextr rax, rbx, rcx */
			.add({0xf3, 0x48, 0x0f, 0xb8, 0x46, 0x60}) /* popcnt rax, [rsi+96] */
			.add({0x48, 0x0f, 0xba, 0x6e, 0x68, 0x05}) /* bts qword [rsi+104], 5 */
			.add({0xb8, 0xe8, 0x03, 0x00, 0x00}) /* mov eax, 1000 */
			.add({0x31, 0xd2})              /* xor edx, edx */
			.add({0x48, 0xf7, 0x7e, 0x40})  /* idiv qword [rsi+64] */
			.add({0xff, 0xcf});             /* dec edi */
	}
	const auto back = static_cast<std::uint32_t>(loop -
		(program.bytes.size() + 6));
	program.add({0x0f, 0x85, static_cast<std::uint8_t>(back),
		static_cast<std::uint8_t>(back >> 8U),
		static_cast<std::uint8_t>(back >> 16U),
		static_cast<std::uint8_t>(back >> 24U)}); /* jnz loop */
	const std::size_t body = program.at.size() - first;
	if (compat)
		program.add({0xcd, 0x80}); /* int 0x80 */
	else
		program.add({0x0f, 0x05}); /* syscall */
	const std::size_t total = 1 + rounds * body + 1;

	Machine machine{program};
	const auto mode = compat ? x86_64::ExecutionMode::compat32 :
				   x86_64::ExecutionMode::long64;
	if (compat)
		machine.engine.apply_changes(generation, mode,
			{.mapping_sequence = 1, .code_sequence = 1}, false);
	const auto start = [&] {
		fill(machine);
		machine.put(data_base + 0x2020, 0x7fff0001);
		machine.put(data_base + 0x2040, 7);
		auto cpu = entry_state();
		cpu.execution_mode = mode;
		cpu.gpr(Register::rax) = 0x12345678;
		cpu.gpr(Register::rcx) = 5;
		cpu.gpr(Register::rsi) = data_base + 0x2000;
		cpu.gpr(Register::r8) = data_base + 0x3000;
		cpu.gpr(Register::r9) = 2;
		cpu.gpr(Register::rsp) = data_end - 0x100;
		return cpu;
	};
	auto whole = start();
	const auto once = machine.run(whole, 100000);
	const auto data_once = machine.digest();
	dump(label, once, whole, data_once);
	expect(once.reason == ExitReason::system_call, label, "reason");
	expect(once.retired_instructions == total, label, "retired");

	for (const std::size_t slice : {body + 3, 3 * body + 1, std::size_t{97}}) {
		auto cpu = start();
		std::size_t retired = 0;
		bool finished = false;
		for (unsigned turn = 0; turn < 10000 && !finished; ++turn) {
			const auto result = machine.run(cpu, slice);
			retired += result.retired_instructions;
			expect(result.retired_instructions <= slice, label,
				"a budget is not overrun");
			finished = result.reason != ExitReason::instruction_budget;
			if (finished)
				expect(result.reason == ExitReason::system_call, label,
					"reason in slices");
		}
		expect(finished && retired == total, label, "retired in slices");
		expect(cpu.registers == whole.registers, label,
			"registers in slices");
		expect(machine.digest() == data_once, label, "memory in slices");
	}
}

} // namespace

int main(int argc, char **argv)
{
	if (argc == 3 && std::strcmp(argv[1], "far") == 0) {
		far(static_cast<std::uint32_t>(std::strtoul(argv[2], nullptr, 0)));
	} else {
		static constexpr const char *names[] = {"first", "middle", "last"};
		static constexpr std::uint64_t holes[] = {
			unmapped + 8, unmapped + 16, unmapped + 24};
		for (const bool warm : {false, true}) {
			faults("all in place", -1, 0, warm);
			for (int bad = 0; bad < 3; ++bad) {
				faults(names[bad], bad, holes[bad], warm);
				faults((std::string{names[bad]} + " across the end").c_str(),
					bad, data_end - 4, warm);
			}
		}
		crossing_pages();
		string_faults();
		locked("locked in a page", data_base + 0x10c);
		locked("locked across pages", data_base + 0xffc);
		/* A split operand is read into the host's copy first, but x86
		 * reports a locked operand as a write wherever it faults. */
		locked("locked across the end", data_end - 4, MemoryAccess::write);
		locked("locked split in a hole", unmapped + 12, MemoryAccess::write);
		locked("locked in a hole", unmapped, MemoryAccess::write);
		budgets();
		flags_across_a_budget();
		loop_budget();
		for (const bool by_flag : {true, false}) {
			steps(by_flag, -1);
			steps(by_flag, 1);
			steps(by_flag, 2);
		}
		stepped_locked_add();
		timestamp_flags();
		timestamp_between_exits();
		vector_exits();
		redefinitions();
		deferred_publication();
		register_pressure(false);
		register_pressure(true);
	}
	std::printf("exit state checks: %d, failed: %d\n", cases, failures);
	return failures != 0 ? 1 : 0;
}
