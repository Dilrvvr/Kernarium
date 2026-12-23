// SPDX-License-Identifier: GPL-2.0-or-later
/* What the corpus cannot run, its oracle being a native process that maps
 * nothing below 64 KiB and loads no segment of its own: the string
 * instructions that write through ES under the address-size prefix in
 * compatibility mode, where SI, DI and CX wrap at 64 KiB in both directions
 * with the upper halves kept, an element runs on past the top, a zero CX
 * changes nothing, and a fault between two elements leaves the registers at
 * the element that faulted; a bit string's unit, which FS's limit applies to;
 * the implicit and whole-vector stores through FS and SS; gathers through
 * SS; a gather's fault;
 * the stack forms; and the 16-bit near branches. */
#include "cpu/execution_types.hpp"
#include "cpu/x86_64/cpu_state.hpp"
#include "cpu/x86_64/jit/fex_engine.hpp"
#include "cpu/x86_64/segments.hpp"
#include "platform/apple/host_features.hpp"

#include "compat_stack_forms.hpp"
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

/* A program, ending in `int 0x80`, over data from address `data_base` up to
 * `data_size` past it. */
struct Machine {
	uml::testing::FlatMemory memory;
	std::byte *data{};
	x86_64::jit::FexEngine engine;
	uml::cpu::InterruptToken interrupt{};

	x86_64::ExecutionMode mode;

	Machine(std::initializer_list<std::uint8_t> program, std::size_t data_size,
		x86_64::ExecutionMode execution_mode =
			x86_64::ExecutionMode::compat32,
		std::uint64_t data_base = 0)
		: Machine{std::vector<std::uint8_t>{program}, data_size,
			execution_mode, data_base}
	{
	}

	Machine(std::vector<std::uint8_t> bytes, std::size_t data_size,
		x86_64::ExecutionMode execution_mode =
			x86_64::ExecutionMode::compat32,
		std::uint64_t data_base = 0)
		: engine{uml::platform::apple::probed_host_capabilities(), {}},
		  mode{execution_mode}
	{
		auto *code = memory.add_region(code_base, 0x1000, true);
		data = memory.add_region(data_base, data_size, false);
		bytes.insert(bytes.end(), {0xcd, 0x80});
		std::memcpy(code, bytes.data(), bytes.size());
		std::uint64_t seen_mapping = 0;
		std::uint64_t seen_code = 0;
		if (!engine.consumed_sequences(generation, mode, seen_mapping,
			seen_code))
			engine.apply_changes(generation, mode,
				{.mapping_sequence = 1, .code_sequence = 1}, false);
	}

	uml::cpu::ExecutionResult run(x86_64::CpuState &cpu)
	{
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

/* FS as a compatibility-mode program's TLS segment, based at 0x1000 with a
 * limit of 0xfff, and SS as another, based at 0x1000 with a limit of
 * 0xffff. */
void load_segments(x86_64::CpuState &cpu, bool stack,
	const std::string &label)
{
	cpu.execution_mode = x86_64::ExecutionMode::compat32;
	cpu.segment_selectors = {0x2b, 0x23,
		static_cast<std::uint16_t>(stack ? 0x6b : 0x2b), 0x2b, 0x63, 0};
	cpu.tls_descriptors[0] = 0x0040'f300'1000'0fffULL;
	cpu.tls_descriptors[1] = 0x0040'f300'1000'ffffULL;
	expect(!x86_64::enter_segments(cpu), label, "segment load");
	cpu.fs_base = 0x1000; // as the kernel loads it for the descriptor
}

/* A store or a load whose address the operand does not give away alone:
 * `offset` in FS, 16 bytes against `bytes` of XMM0, or of the image. */
void through_fs(std::initializer_list<std::uint8_t> program,
	std::uint32_t offset, std::size_t bytes, const std::string &label)
{
	Machine machine{program, whole};
	auto cpu = state_of({0, 0, 0, 0});
	load_segments(cpu, false, label);
	for (std::size_t index = 0; index < 16; ++index)
		cpu.vectors[0][index] = static_cast<std::byte>(index + 1);
	const auto result = machine.run(cpu);
	expect(result.reason == ExitReason::system_call, label, "reason");
	expect(std::memcmp(machine.data + 0x1000 + offset,
			cpu.vectors[0].data(), bytes) == 0,
		label, "stored through FS", machine.get32(0x1000 + offset));
	expect(machine.get32(offset) == 0, label, "nothing at the bare offset",
		machine.get32(offset), 0);
}

void stores_through_fs()
{
	through_fs({0x64, 0x66, 0x0f, 0x7e, 0x05, 0x00, 0x02, 0, 0}, 0x200, 4,
		"MOVD to fs:");
	through_fs({0x64, 0x66, 0x0f, 0xe7, 0x05, 0x20, 0x02, 0, 0}, 0x220, 16,
		"MOVNTDQ to fs:");
	through_fs({0x64, 0x0f, 0x2b, 0x05, 0x30, 0x02, 0, 0}, 0x230, 16,
		"MOVNTPS to fs:");
	through_fs({0x64, 0x66, 0x0f, 0x2b, 0x05, 0x40, 0x02, 0, 0}, 0x240, 16,
		"MOVNTPD to fs:");
	through_fs({0x64, 0xc5, 0xf9, 0x7e, 0x05, 0x50, 0x02, 0, 0}, 0x250, 4,
		"VMOVD to fs:");
	through_fs({0x64, 0xc5, 0xf9, 0xe7, 0x05, 0x60, 0x02, 0, 0}, 0x260, 16,
		"VMOVNTDQ to fs:");

	/* movntdqa xmm0, fs:[0x400] */
	Machine load{{0x64, 0x66, 0x0f, 0x38, 0x2a, 0x05, 0x00, 0x04, 0, 0}, whole};
	load.put(0x1400, {0x11, 0x22, 0x33, 0x44});
	auto cpu = state_of({0, 0, 0, 0});
	load_segments(cpu, false, "MOVNTDQA from fs:");
	const auto result = load.run(cpu);
	std::uint32_t got{};
	std::memcpy(&got, cpu.vectors[0].data(), sizeof got);
	expect(result.reason == ExitReason::system_call && got == 0x44332211,
		"MOVNTDQA from fs:", "loaded through FS", got, 0x44332211);

	/* sgdt fs:[0x500]; sidt fs:[0x510]: a limit and a base, both stored
	 * through FS. */
	Machine table{{0x64, 0x0f, 0x01, 0x05, 0x00, 0x05, 0, 0,
		0x64, 0x0f, 0x01, 0x0d, 0x10, 0x05, 0, 0}, whole};
	std::memset(table.data + 0x500, 0xaa, 0x20);
	std::memset(table.data + 0x1500, 0xaa, 0x20);
	auto other = state_of({0, 0, 0, 0});
	load_segments(other, false, "SGDT to fs:");
	const auto stored = table.run(other);
	expect(stored.reason == ExitReason::system_call, "SGDT to fs:", "reason");
	expect(table.get32(0x500) == 0xaaaaaaaaU && table.get32(0x510) == 0xaaaaaaaaU,
		"SGDT to fs:", "nothing at the bare offset", table.get32(0x500));
	expect(table.get32(0x1500) != 0xaaaaaaaaU &&
		table.get32(0x1510) != 0xaaaaaaaaU, "SGDT to fs:",
		"stored through FS", table.get32(0x1500));
}

/* 67h FNSTENV and FNSAVE at [bp] go through SS, every field of the image. */
void x87_images_through_ss()
{
	for (const std::uint8_t opcode : {0xd9, 0xdd}) {
		const std::string label = opcode == 0xd9 ? "addr16 fnstenv [bp]" :
			"addr16 fnsave [bp]";
		Machine machine{{0x67, opcode, 0x76, 0x00}, whole};
		auto cpu = state_of({0, 0, 0, 0});
		cpu.gpr(Register::rbp) = 0x200;
		load_segments(cpu, true, label);
		const auto result = machine.run(cpu);
		expect(result.reason == ExitReason::system_call, label, "reason");
		expect((machine.get32(0x1200) & 0xffff) == 0x037f, label,
			"control word through SS", machine.get32(0x1200), 0x037f);
		expect(machine.get32(0x200) == 0, label, "nothing through DS",
			machine.get32(0x200), 0);
	}
}

/* Through an FS with a limit of 0xffff, the limit applies to each field of
 * an x87 image under 67h, so FNSAVE and FNSTENV run across the top; FXSAVE
 * writes its reserved bytes as zeros. */
void images_through_a_64k_fs()
{
	constexpr std::uint64_t segment = 0x1000;
	const auto run = [](const std::string &label,
		std::initializer_list<std::uint8_t> program, bool allowed,
		auto &&check) {
		Machine machine{program, 0x14000};
		std::memset(machine.data + segment, 0xaa, 0x400);
		std::memset(machine.data + segment + 0xff00, 0xaa, 0x200);
		auto cpu = state_of({0, 0, 0, 0});
		cpu.execution_mode = x86_64::ExecutionMode::compat32;
		cpu.segment_selectors = {0x2b, 0x23, 0x2b, 0x2b, 0x63, 0};
		cpu.tls_descriptors[0] = 0x0040'f300'1000'ffffULL;
		expect(!x86_64::enter_segments(cpu), label, "segment load");
		cpu.fs_base = segment;
		cpu.x87_control = 0x0c7f;
		const auto result = machine.run(cpu);
		if (allowed)
			expect(result.reason == ExitReason::system_call, label,
				"reason");
		else
			expect(result.reason == ExitReason::breakpoint &&
				result.syndrome == 13, label, "#GP",
				result.syndrome, 13);
		check(machine);
	};
	const auto byte = [](const Machine &machine, std::uint64_t at) {
		return static_cast<std::uint8_t>(machine.data[segment + at]);
	};
	const auto across = [&](const std::string &label) {
		return [&, label](const Machine &machine) {
			const auto word = machine.get32(segment + 0xfff0);
			expect((word & 0xffff) == 0x0c7f, label, "control word",
				word, 0x0c7f);
			expect(byte(machine, 0x0c) == 0, label,
				"a field past the top", byte(machine, 0x0c), 0);
		};
	};
	run("fnsave fs: across the top", {0x64, 0x67, 0xdd, 0x36, 0xf0, 0xff},
		true, across("fnsave fs: across the top"));
	run("fnstenv fs: across the top", {0x64, 0x67, 0xd9, 0x36, 0xf0, 0xff},
		true, [&](const Machine &machine) {
			const auto word = machine.get32(segment + 0xfff0);
			expect((word & 0xffff) == 0x0c7f,
				"fnstenv fs: across the top", "control word",
				word, 0x0c7f);
		});
	run("mov fs: across the limit",
		{0x64, 0x67, 0x8b, 0x06, 0xfd, 0xff}, false,
		[](const Machine &) {});
	run("fnstenv fs: a field past the limit",
		{0x64, 0x67, 0xd9, 0x36, 0xfd, 0xff}, false,
		[&](const Machine &machine) {
			expect(byte(machine, 0xfffd) == 0xaa,
				"fnstenv fs: a field past the limit",
				"nothing stored", byte(machine, 0xfffd), 0xaa);
		});
	/* FXSAVE's image goes on byte by byte from 0. */
	run("fxsave fs: across the top",
		{0x64, 0x67, 0x0f, 0xae, 0x06, 0xf0, 0xff}, true,
		[&](const Machine &machine) {
			const std::string label = "fxsave fs: across the top";
			const auto word = machine.get32(segment + 0xfff0);
			expect((word & 0xffff) == 0x0c7f, label, "control word",
				word, 0x0c7f);
			expect(byte(machine, 0xfff5) == 0, label,
				"reserved byte 5", byte(machine, 0xfff5), 0);
			expect(machine.get32(segment + 8) == 0x1f80, label,
				"MXCSR", machine.get32(segment + 8), 0x1f80);
			expect(byte(machine, 0x10000) == 0xaa, label,
				"nothing past the top", byte(machine, 0x10000),
				0xaa);
		});
	run("fnsave fs: a field past the limit",
		{0x64, 0x67, 0xdd, 0x36, 0xfd, 0xff}, false,
		[&](const Machine &machine) {
			expect(byte(machine, 0xfffd) == 0xaa,
				"fnsave fs: a field past the limit",
				"nothing stored", byte(machine, 0xfffd), 0xaa);
		});
	run("fxsave through fs", {0x64, 0x0f, 0xae, 0x05, 0x00, 0x02, 0, 0},
		true, [&](const Machine &machine) {
			expect(byte(machine, 0x205) == 0, "fxsave through fs",
				"reserved byte 5", byte(machine, 0x205), 0);
			for (const std::uint64_t reg : {0U, 7U})
				for (std::uint64_t at = 10; at < 16; ++at)
					expect(byte(machine,
							0x220 + 16 * reg + at) == 0,
						"fxsave through fs",
						"a register's rest");
		});
}

/* Where the bytes of an x87 image from `offset` lie in a 64 KiB segment
 * under the address-size prefix: each field starts within it, and its bytes
 * run on past its end. FNSAVE's registers are an 8- and a 2-byte field. */
std::vector<std::uint32_t> x87_image_offsets(std::uint32_t offset, bool word,
	bool registers)
{
	std::vector<std::uint32_t> fields(7, word ? 2U : 4U);
	if (registers)
		for (unsigned i = 0; i < 8; ++i) {
			fields.push_back(8);
			fields.push_back(2);
		}
	std::vector<std::uint32_t> offsets;
	for (const auto size : fields) {
		for (std::uint32_t byte = 0; byte < size; ++byte)
			offsets.push_back((offset & 0xffffU) + byte);
		offset += size;
	}
	return offsets;
}

x86_64::CpuState x87_image_state()
{
	x86_64::CpuState cpu{};
	cpu.execution_mode = x86_64::ExecutionMode::compat32;
	cpu.segment_selectors = {0x2b, 0x23, 0x2b, 0x2b, 0x63, 0};
	/* FS based at 0x1000 with a limit of 0xfffff. */
	cpu.tls_descriptors[0] = 0x004f'f300'1000'ffffULL;
	cpu.fs_base = 0x1000;
	cpu.x87_control = 0x0c7f;
	cpu.x87_status = 0x4100;
	cpu.x87_top = 3;
	cpu.x87_tag = 0x1234;
	for (unsigned i = 0; i < 8; ++i) {
		cpu.x87[i].significand = 0x8877'6655'4433'2211ULL + i;
		cpu.x87[i].sign_exponent =
			static_cast<std::uint16_t>(0x3ffa + i);
	}
	return cpu;
}

/* FNSTENV, FNSAVE, FLDENV and FRSTOR under 67h, at offsets of FS where a
 * field straddles 64 KiB. With memory past it the field runs on; without, the
 * instruction faults there, as on an Intel processor. */
void x87_images_wrap_between_fields()
{
	constexpr std::uint64_t segment = 0x1000;
	constexpr std::uint16_t plain = 0x2000;
	struct Case {
		std::uint8_t opcode;
		bool word;
		std::uint16_t offset;
	};
	for (const auto &test : {Case{0xd9, false, 0xffff},
		Case{0xd9, false, 0xfffd}, Case{0xd9, false, 0xfff9},
		Case{0xd9, false, 0xffe7}, Case{0xd9, true, 0xffff},
		Case{0xdd, false, 0xfff9}, Case{0xdd, false, 0xffdd},
		Case{0xdd, false, 0xffe1}})
	for (const bool load : {false, true}) {
		const std::string label =
			std::string{load ? "load " : "store "} +
			(test.opcode == 0xdd ? "addr16 x87 state" :
				"addr16 x87 environment") +
			(test.word ? " (16-bit)" : "") + " at " +
			std::to_string(test.offset);
		const bool registers = test.opcode == 0xdd;
		const auto offsets = x87_image_offsets(test.offset, test.word,
			registers);
		const auto program = [&](bool loading, std::uint16_t offset) {
			std::vector<std::uint8_t> code{0x64};
			if (test.word)
				code.push_back(0x66);
			code.insert(code.end(), {0x67, test.opcode,
				static_cast<std::uint8_t>(
					loading ? 0x26 : 0x36),
				static_cast<std::uint8_t>(offset),
				static_cast<std::uint8_t>(offset >> 8)});
			return code;
		};
		const auto enter = [&](x86_64::CpuState &cpu) {
			expect(!x86_64::enter_segments(cpu), label,
				"segment load");
			cpu.fs_base = segment;
		};
		std::vector<std::uint8_t> image(offsets.size());
		if (load) {
			auto source = x87_image_state();
			source.x87_control = 0x027f;
			source.x87_status = 0x0200;
			source.x87_top = 5;
			for (auto &value : source.x87)
				value.significand ^= 0x0101'0101'0101'0101ULL;
			Machine saved{program(false, plain), 0x14000};
			enter(source);
			(void)saved.run(source);
			std::memcpy(image.data(), saved.data + segment + plain,
				image.size());
		}
		Machine unwrapped{program(load, plain), 0x14000};
		if (load)
			std::memcpy(unwrapped.data + segment + plain,
				image.data(), image.size());
		auto reference = x87_image_state();
		enter(reference);
		const auto plain_run = unwrapped.run(reference);
		expect(plain_run.reason == ExitReason::system_call, label,
			"unwrapped");
		if (!load)
			std::memcpy(image.data(),
				unwrapped.data + segment + plain, image.size());

		Machine machine{program(load, test.offset), 0x14000};
		std::vector<std::uint8_t> expected(0x10100, 0xaa);
		for (std::size_t k = 0; k < image.size(); ++k)
			expected[offsets[k]] = image[k];
		std::vector<std::uint8_t> before(expected.size(), 0xaa);
		if (load) {
			/* Where a byte-wise wrap would read, something else. */
			before = expected;
			for (std::size_t k = 0; k < image.size(); ++k) {
				const auto wrapped =
					(test.offset + k) & 0xffffU;
				if (wrapped != offsets[k])
					before[wrapped] =
						static_cast<std::uint8_t>(~image[k]);
			}
		}
		std::memcpy(machine.data + segment, before.data(),
			before.size());
		auto cpu = x87_image_state();
		enter(cpu);
		const auto ran = machine.run(cpu);
		expect(ran.reason == ExitReason::system_call, label, "reason");
		if (load) {
			expect(cpu.x87_control == reference.x87_control, label,
				"control word", cpu.x87_control,
				reference.x87_control);
			expect(cpu.x87_status == reference.x87_status &&
				cpu.x87_top == reference.x87_top &&
				cpu.x87_tag == reference.x87_tag, label,
				"environment",
				cpu.x87_status, reference.x87_status);
			for (unsigned i = 0; registers && i < 8; ++i)
				expect(cpu.x87[i].significand ==
						reference.x87[i].significand &&
					cpu.x87[i].sign_exponent ==
						reference.x87[i].sign_exponent,
					label,
					"register", cpu.x87[i].significand,
					reference.x87[i].significand);
		} else {
			std::size_t at = 0;
			while (at < expected.size() &&
				static_cast<std::uint8_t>(
					machine.data[segment + at]) ==
					expected[at])
				++at;
			expect(at == expected.size(), label,
				"first byte wrong", at, expected.size());
		}

		/* The data ends at 64 KiB of the segment. FEXCore reads
		 * FLDENV's control, status and tag words alone, none past it at
		 * 0xffe7. */
		if (load && test.opcode == 0xd9 && test.offset == 0xffe7)
			continue;
		Machine ends{program(load, test.offset), segment + 0x10000};
		auto faulting = x87_image_state();
		enter(faulting);
		const auto faulted = ends.run(faulting);
		expect(faulted.reason == ExitReason::memory_fault, label,
			"fault past 64 KiB");
	}
}

/* FNSTENV, FLDENV and XADD reach [ebp] and [esp] through SS without the
 * address-size prefix too. */
void stack_operands_through_ss()
{
	enum class Kind { store, load, add };
	const auto check = [](const std::string &name, Kind kind,
		std::initializer_list<std::uint8_t> code) {
		Machine machine{code, whole};
		machine.put(0x1200, {0x7f, 0x02});
		auto cpu = state_of({1, 0, 0, 0});
		load_segments(cpu, true, name);
		cpu.gpr(Register::rbp) = 0x200;
		cpu.gpr(Register::rsp) = 0x200;
		cpu.x87_control = 0x0c7f;
		const auto result = machine.run(cpu);
		expect(result.reason == ExitReason::system_call, name,
			"reason");
		expect(machine.get32(0x200) == 0, name, "nothing through DS",
			machine.get32(0x200), 0);
		if (kind == Kind::add)
			expect(machine.get32(0x1200) == 0x280 &&
				cpu.gpr(Register::rax) == 0x27f, name,
				"added through SS", machine.get32(0x1200),
				0x280);
		else if (kind == Kind::load)
			expect(cpu.x87_control == 0x027f, name,
				"read through SS",
				cpu.x87_control, 0x027f);
		else
			expect((machine.get32(0x1200) & 0xffff) == 0x0c7f, name,
				"stored through SS", machine.get32(0x1200),
				0x0c7f);
	};
	check("fnstenv [ebp]", Kind::store, {0xd9, 0x75, 0x00});
	check("fnstenv [esp]", Kind::store, {0xd9, 0x34, 0x24});
	check("fldenv [ebp]", Kind::load, {0xd9, 0x65, 0x00});
	check("xadd [ebp], eax", Kind::add, {0x0f, 0xc1, 0x45, 0x00});
	check("lock xadd [ebp], eax", Kind::add,
		{0xf0, 0x0f, 0xc1, 0x45, 0x00});
}

/* A gather's vector of offsets leaves [ebp] and [esp] in SS too. */
void gathers_through_ss()
{
	const auto check = [](const std::string &name,
		std::initializer_list<std::uint8_t> code) {
		Machine machine{code, whole};
		for (std::uint8_t index = 0; index < 16; ++index) {
			machine.put(0x200 + index, {0x55});
			machine.put(0x1200 + index,
				{static_cast<std::uint8_t>(0xa0 + index)});
		}
		auto cpu = state_of({0, 0, 0, 0});
		load_segments(cpu, true, name);
		cpu.gpr(Register::rbp) = 0x200;
		cpu.gpr(Register::rsp) = 0x200;
		/* XMM1 the offsets 0 and 8, or 0, 4, 8 and 12, and XMM2 the
		 * mask. */
		const bool qwords = *(code.begin() + 2) == 0xe9;
		for (unsigned lane = 0; lane < 4; ++lane)
			cpu.vectors[1][lane * 4] = static_cast<std::byte>(
				qwords ? (lane == 2 ? 8 : 0) : lane * 4);
		for (std::size_t index = 0; index < 16; ++index)
			cpu.vectors[2][index] = std::byte{0xff};
		const auto result = machine.run(cpu);
		expect(result.reason == ExitReason::system_call, name,
			"reason");
		expect(std::memcmp(cpu.vectors[0].data(),
				machine.data + 0x1200, 16) == 0,
			name, "gathered through SS",
			static_cast<std::uint64_t>(cpu.vectors[0][0]), 0xa0);
	};
	/* vpgatherdd and vpgatherqq xmm0, [ebp + xmm1], xmm2 */
	check("vpgatherdd [ebp]", {0xc4, 0xe2, 0x69, 0x90, 0x44, 0x0d, 0x00});
	check("vpgatherqq [ebp]", {0xc4, 0xe2, 0xe9, 0x91, 0x44, 0x0d, 0x00});
	check("vpgatherdd [esp]", {0xc4, 0xe2, 0x69, 0x90, 0x04, 0x0c});
}

/* vpgatherdd xmm0, [ebp + xmm1], xmm2 and vpgatherdd xmm0, fs:[eax + xmm1],
 * xmm2, of the offsets `index`, with the third element's mask bit `third`. */
x86_64::CpuState gather_state(std::uint16_t fs, std::uint64_t stack_descriptor,
	const std::array<std::uint32_t, 4> &index, bool third, const std::string &label)
{
	auto cpu = state_of({0, 0, 0, 0});
	cpu.execution_mode = x86_64::ExecutionMode::compat32;
	cpu.segment_selectors = {0x2b, 0x23,
		static_cast<std::uint16_t>(stack_descriptor != 0 ? 0x6b : 0x2b), 0x2b, fs, 0};
	cpu.tls_descriptors[0] = 0x0040'f300'1000'0fffULL; // base 0x1000, limit 0xfff
	cpu.tls_descriptors[1] = stack_descriptor;
	expect(!x86_64::enter_segments(cpu), label, "segment load");
	cpu.fs_base = 0x1000; // as the kernel loads it for the descriptor
	cpu.gpr(Register::rbp) = 0x200;
	std::memcpy(cpu.vectors[1].data(), index.data(), sizeof index);
	std::memset(cpu.vectors[2].data(), 0xff, 16);
	if (!third)
		std::memset(cpu.vectors[2].data() + 8, 0, 4);
	return cpu;
}

/* Every element a gather's mask enables is checked against its segment before
 * any is loaded: #SS(0) through SS, #GP(0) otherwise. */
void gathers_check_their_elements()
{
	constexpr std::uint64_t page_stack = 0x0040'f300'1000'0fffULL;
	const std::initializer_list<std::uint8_t> through_ebp = {0xc4, 0xe2, 0x69, 0x90, 0x44, 0x0d, 0x00};
	const std::initializer_list<std::uint8_t> through_fs_eax = {0x64, 0xc4, 0xe2, 0x69, 0x90, 0x04, 0x08};
	const std::array<std::uint32_t, 4> inside{0, 4, 8, 12};
	const std::array<std::uint32_t, 4> outside{0, 4, 0x1000, 8};
	const auto check = [](const std::string &label,
		std::initializer_list<std::uint8_t> code, std::uint16_t fs,
		std::uint64_t stack, const std::array<std::uint32_t, 4> &index,
		bool third, unsigned vector) {
		Machine machine{code, whole};
		machine.put(0x1200, {1, 0, 0, 0});
		auto cpu = gather_state(fs, stack, index, third, label);
		const auto result = machine.run(cpu);
		if (vector == 0) {
			expect(result.reason == ExitReason::system_call, label, "reason");
			return;
		}
		expect(result.reason == ExitReason::breakpoint && result.syndrome == vector,
			label, "vector", result.syndrome, vector);
		expect(cpu.rip == code_base, label, "RIP", cpu.rip, code_base);
		std::uint64_t loaded[2]{};
		std::memcpy(loaded, cpu.vectors[0].data(), sizeof loaded);
		expect(loaded[0] == 0 && loaded[1] == 0, label, "nothing loaded", loaded[0], 0);
		expect(static_cast<unsigned>(cpu.vectors[2][0]) == 0xff, label, "mask kept");
	};
	check("gather past SS's limit", through_ebp, 0x63, page_stack, outside, true, 12);
	check("gather inside SS's limit", through_ebp, 0x63, page_stack, inside, true, 0);
	check("gather past SS's limit, masked off", through_ebp, 0x63, page_stack, outside, false, 0);
	check("gather past FS's limit", through_fs_eax, 0x63, 0, outside, true, 13);
	check("gather past FS's limit, masked off", through_fs_eax, 0x63, 0, outside, false, 0);
	check("gather through a null FS", through_fs_eax, 0, 0, inside, true, 13);
}

/* A gather through a based SS that faults on an unmapped page replays its
 * earlier elements at SS's addresses. */
void gather_fault_through_a_based_ss()
{
	/* vpgatherdd xmm0, [ebp + xmm1], xmm2 */
	Machine machine{{0xc4, 0xe2, 0x69, 0x90, 0x44, 0x0d, 0x00}, 0x2000};
	machine.put(0x200, {0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55, 0x55});
	machine.put(0x1200, {0x78, 0x56, 0x34, 0x12, 0x21, 0x43, 0x65, 0x87});
	const std::string label = "gather fault through SS";
	auto cpu = gather_state(0, 0x0040'f300'1000'ffffULL, {0, 4, 0x8000, 8}, true, label);
	const auto result = machine.run(cpu);
	expect(result.reason == ExitReason::memory_fault, label, "reason");
	expect(result.fault.address == 0x9200, label, "fault address", result.fault.address, 0x9200);
	std::uint32_t loaded[2]{};
	std::memcpy(loaded, cpu.vectors[0].data(), sizeof loaded);
	expect(loaded[0] == 0x12345678U && loaded[1] == 0x87654321U, label, "elements", loaded[0], 0x12345678);
}

/* A 64-bit gather under the address-size prefix adds the segment's base after
 * cutting the address to 32 bits, also where it replays from a fault. */
void gather_fault_through_a_high_fs()
{
	constexpr std::uint64_t base = 0x1'0000'0000ULL;
	/* addr32 vpgatherdd xmm0, fs:[eax + xmm1], xmm2 */
	Machine machine{{0x64, 0x67, 0xc4, 0xe2, 0x69, 0x90, 0x04, 0x08}, 0x1000,
		x86_64::ExecutionMode::long64, base + 0x1000};
	machine.put(0, {0x78, 0x56, 0x34, 0x12});
	auto cpu = state_of({0x1000, 0, 0, 0});
	cpu.fs_base = base;
	const std::uint32_t index[4] = {0, 0x10000, 4, 8};
	std::memcpy(cpu.vectors[1].data(), index, sizeof index);
	std::memset(cpu.vectors[2].data(), 0xff, 16);
	const auto result = machine.run(cpu);
	const std::string label = "addr32 gather through FS above 4 GiB";
	expect(result.reason == ExitReason::memory_fault, label, "reason");
	expect(result.fault.address == base + 0x11000, label, "fault address",
		result.fault.address, base + 0x11000);
	std::uint32_t loaded{};
	std::uint64_t mask{};
	std::memcpy(&loaded, cpu.vectors[0].data(), sizeof loaded);
	std::memcpy(&mask, cpu.vectors[2].data(), sizeof mask);
	expect(loaded == 0x12345678, label, "first element", loaded, 0x12345678);
	expect(mask == 0xffffffff'00000000ULL, label, "mask", mask,
		0xffffffff'00000000ULL);
}

/* A near CALL, JMP, RET, Jcc, LOOP or JECXZ with the operand-size prefix in
 * compatibility mode takes IP. The branches sit above 64 KiB, so an
 * untruncated target is unmapped. */
struct Branches {
	static constexpr std::uint64_t high = 0x1234'0000;

	uml::testing::FlatMemory memory;
	std::byte *low{};
	std::byte *stack{};
	x86_64::jit::FexEngine engine;
	uml::cpu::InterruptToken interrupt{};

	Branches(std::initializer_list<std::uint8_t> program)
		: engine{uml::platform::apple::probed_host_capabilities(), {}}
	{
		auto *code = memory.add_region(high, 0x1000, true);
		std::memcpy(code, std::vector<std::uint8_t>{program}.data(),
			program.size());
		low = memory.add_region(0, 0x3000, true);
		stack = memory.add_region(0x3000, 0x1000, false);
		std::memset(stack, 0xaa, 0x1000);
		/* `int 0x80` wherever a branch can land, and a RET at 0x1100. */
		for (const std::size_t at : {std::size_t{0x04}, std::size_t{0x13},
			std::size_t{0x1000}})
			std::memcpy(low + at, "\xcd\x80", 2);
		std::memcpy(low + 0x1100, "\x66\xc3", 2);
		std::uint64_t seen_mapping = 0;
		std::uint64_t seen_code = 0;
		if (!engine.consumed_sequences(generation,
			x86_64::ExecutionMode::compat32, seen_mapping, seen_code))
			engine.apply_changes(generation, x86_64::ExecutionMode::compat32,
				{.mapping_sequence = 1, .code_sequence = 1}, false);
	}

	void put(std::uint64_t address, std::initializer_list<std::uint8_t> values)
	{
		std::size_t index = 0;
		for (const auto value : values)
			stack[address - 0x3000 + index++] =
				static_cast<std::byte>(value);
	}

	[[nodiscard]] std::uint32_t get32(std::uint64_t address) const
	{
		std::uint32_t value;
		std::memcpy(&value, stack + (address - 0x3000), sizeof value);
		return value;
	}

	uml::cpu::ExecutionResult run(x86_64::CpuState &cpu)
	{
		cpu.execution_mode = x86_64::ExecutionMode::compat32;
		cpu.rip = high;
		return engine.run(cpu, memory, {
			.generation = generation,
			.instruction_budget = 100,
			.execution_context = nullptr,
			.interrupt = &interrupt,
			.orders_stores = false,
			.single_instruction = false,
		}).execution;
	}
};

/* The program ends at an `int 0x80`, two bytes before `rip`, with ESP at
 * `esp`; `segmented` bases SS at 0x1000, so ESP is an offset in it. */
void near_branch(std::initializer_list<std::uint8_t> program,
	std::uint32_t rip, std::uint32_t esp, bool segmented,
	const std::string &label)
{
	Branches machine{program};
	auto cpu = state_of({0xabcd1000U, 0, 0, 0});
	cpu.gpr(Register::rbx) = 0x55551000U;
	const std::uint32_t start = segmented ? 0x2800 : 0x3800;
	const std::uint32_t base = segmented ? 0x1000 : 0;
	cpu.gpr(Register::rsp) = start;
	machine.put(0x3800, {0x00, 0x10, 0xff, 0xff});
	machine.put(0x3900, {0x00, 0x11, 0xff, 0xff, 0x00, 0x10, 0xff, 0xff});
	if (segmented)
		load_segments(cpu, true, label);
	const auto result = machine.run(cpu);
	expect(result.reason == ExitReason::system_call, label, "reason",
		static_cast<std::uint64_t>(result.reason));
	expect(cpu.rip == rip, label, "IP", cpu.rip, rip);
	expect(cpu.gpr(Register::rsp) == esp, label, "ESP",
		cpu.gpr(Register::rsp), esp);
	/* A push of IP, the instruction's length here, leaves the two bytes
	 * below it. */
	if (esp < start) {
		const auto pushed = static_cast<std::uint32_t>(
			program.size() << 16U | 0xaaaaU);
		expect(machine.get32(base + esp - 2) == pushed, label, "pushed",
			machine.get32(base + esp - 2), pushed);
	}
}

/* The address-size prefix is for addresses: an immediate keeps the operand
 * size's width, and the stack pointer SS's. */
void pushed_immediates_keep_their_width()
{
	/* push -1; push 0x12345678; push word 0x9abc, each with 67h */
	Machine machine{{0x67, 0x6a, 0xff,
		0x67, 0x68, 0x78, 0x56, 0x34, 0x12,
		0x66, 0x67, 0x68, 0xbc, 0x9a}, whole};
	auto cpu = state_of({0, 0, 0, 0});
	cpu.gpr(Register::rsp) = 0x10800;
	const auto result = machine.run(cpu);
	const std::string label = "push imm with 67h";
	expect(result.reason == ExitReason::system_call, label, "reason",
		static_cast<std::uint64_t>(result.reason));
	expect(cpu.gpr(Register::rsp) == 0x107f6, label, "ESP",
		cpu.gpr(Register::rsp), 0x107f6);
	expect(machine.get32(0x107fc) == 0xffffffffU, label, "imm8",
		machine.get32(0x107fc), 0xffffffffU);
	expect(machine.get32(0x107f8) == 0x12345678U, label, "imm32",
		machine.get32(0x107f8), 0x12345678U);
	expect((machine.get32(0x107f6) & 0xffffU) == 0x9abcU, label, "imm16",
		machine.get32(0x107f6) & 0xffffU, 0x9abcU);
}

/* The stack forms, against what an Intel processor stored. */
void stack_forms()
{
	namespace forms = uml::testing::compat_stack_forms;
	uml::testing::FlatMemory memory;
	auto *code = memory.add_region(forms::start & ~0xfffULL, 0x1000, true);
	auto *data = memory.add_region(forms::data, 0x3000, false);
	std::memcpy(code + (forms::start & 0xfff), forms::code.data(),
		forms::code.size());
	x86_64::jit::FexEngine engine{
		uml::platform::apple::probed_host_capabilities(), {}};
	std::uint64_t seen_mapping = 0;
	std::uint64_t seen_code = 0;
	if (!engine.consumed_sequences(generation,
		x86_64::ExecutionMode::compat32, seen_mapping, seen_code))
		engine.apply_changes(generation, x86_64::ExecutionMode::compat32,
			{.mapping_sequence = 1, .code_sequence = 1}, false);
	x86_64::CpuState cpu{};
	cpu.execution_mode = x86_64::ExecutionMode::compat32;
	/* As a Linux process has them: flat segments and IF set. */
	cpu.segment_selectors = {0x2b, 0x23, 0x2b, 0x2b, 0, 0};
	expect(!x86_64::enter_segments(cpu), "stack forms", "segment load");
	cpu.rflags |= x86_64::rflags_interrupt;
	cpu.rip = forms::start;
	const uml::cpu::InterruptToken interrupt{};
	/* A null DS at the end hands the run back, as any change of the
	 * segment model does. */
	uml::cpu::ExecutionResult result;
	for (unsigned run = 0; run < 8U; ++run) {
		result = engine.run(cpu, memory, {
			.generation = generation,
			.instruction_budget = 1000,
			.execution_context = nullptr,
			.interrupt = &interrupt,
			.orders_stores = false,
			.single_instruction = false,
		}).execution;
		if (result.reason != ExitReason::instruction_budget)
			break;
	}
	expect(result.reason == ExitReason::system_call, "stack forms",
		"reason", static_cast<std::uint64_t>(result.reason));
	for (std::size_t i = 0; i < forms::expected.size(); ++i) {
		std::uint64_t value;
		std::memcpy(&value, data + (forms::results - forms::data) +
			8 * i, sizeof value);
		expect(value == forms::expected[i],
			"stack forms, result " + std::to_string(i), "value",
			value, forms::expected[i]);
	}
}

void near_branches_take_ip()
{
	for (const bool segmented : {false, true}) {
		const std::string tail = segmented ? ", segmented SS" : "";
		const std::uint32_t start = segmented ? 0x2800 : 0x3800;
		near_branch({0x66, 0xeb, 0x10}, 0x15, start, segmented,
			"jmp rel8" + tail);
		near_branch({0x66, 0xe9, 0xfc, 0x0f}, 0x1002, start, segmented,
			"jmp rel16" + tail);
		near_branch({0x66, 0xff, 0xe3}, 0x1002, start, segmented,
			"jmp bx" + tail);
		/* jmp word [0x3900] */
		near_branch({0x66, 0xff, 0x25, 0x04, 0x39, 0, 0}, 0x1002, start,
			segmented, "jmp word" + tail);
		/* A call to the RET at 0x1100, which returns to 4. */
		near_branch({0x66, 0xe8, 0xfc, 0x10}, 0x06, start, segmented,
			"call rel16 and ret" + tail);
		/* call word [esp], to the `int 0x80` at 0x1000. */
		near_branch({0x66, 0xff, 0x14, 0x24}, 0x1002, start - 2,
			segmented, "call word [esp]" + tail);
		near_branch({0x66, 0xc3}, 0x1002, start + 2, segmented,
			"ret" + tail);
		near_branch({0x66, 0xc2, 0x04, 0x00}, 0x1002, start + 6, segmented,
			"ret imm" + tail);
	}
	/* XOR EDX,EDX sets ZF and OR EDX,1 clears it; ECX is zero. */
	for (const bool segmented : {false, true}) {
		const std::string tail = segmented ? ", segmented SS" : "";
		const std::uint32_t start = segmented ? 0x2800 : 0x3800;
		near_branch({0x31, 0xd2, 0x66, 0x74, 0x0e}, 0x15, start,
			segmented, "jz rel8" + tail);
		near_branch({0x31, 0xd2, 0x66, 0x0f, 0x84, 0xf9, 0x0f}, 0x1002,
			start, segmented, "jz rel16" + tail);
		near_branch({0x66, 0xe2, 0x10}, 0x15, start, segmented,
			"loop" + tail);
		near_branch({0x66, 0xe3, 0x10}, 0x15, start, segmented,
			"jecxz" + tail);
		/* Not taken, in all 32 bits to the `int 0x80` behind it. */
		near_branch({0x83, 0xca, 0x01, 0x66, 0x74, 0x10, 0xcd, 0x80},
			0x1234'0008, start, segmented, "jz rel8, not taken" + tail);
		near_branch({0x83, 0xca, 0x01, 0x66, 0x0f, 0x84, 0x00, 0x10, 0xcd,
			0x80}, 0x1234'000a, start, segmented,
			"jz rel16, not taken" + tail);
	}
	/* call ax and call word [0x3900], to `int 0x80`. */
	near_branch({0x66, 0xff, 0xd0}, 0x1002, 0x37fe, false, "call ax");
	near_branch({0x66, 0xff, 0x15, 0x04, 0x39, 0, 0}, 0x1002, 0x37fe, false,
		"call word");
}

} // namespace

/* A compatibility-mode access that runs past 4 GiB goes on at 0. Without
 * that page it faults there, and no part of a store has landed. */
void accesses_across_4_gib()
{
	constexpr std::uint64_t top = 0xfffff000;
	{
		/* mov dword [0xfffffffe], 0x11223344; lock add [0xfffffffe], ecx;
		 * mov eax, [0xfffffffe] */
		Machine machine{{0xc7, 0x05, 0xfe, 0xff, 0xff, 0xff, 0x44, 0x33, 0x22, 0x11,
			0xf0, 0x01, 0x0d, 0xfe, 0xff, 0xff, 0xff,
			0xa1, 0xfe, 0xff, 0xff, 0xff}, 0x1000,
			x86_64::ExecutionMode::compat32, top};
		const auto *low = machine.memory.add_region(0, 0x1000, false);
		auto cpu = state_of({0, 1, 0, 0});
		const auto result = machine.run(cpu);
		const std::string label = "store, lock add and load across 4 GiB";
		expect(result.reason == ExitReason::system_call, label, "reason");
		expect(cpu.gpr(Register::rax) == 0x11223345, label, "loaded",
			cpu.gpr(Register::rax), 0x11223345);
		expect(machine.get32(0xffc) == 0x33450000 && low[0] == std::byte{0x22} &&
				low[1] == std::byte{0x11},
			label, "both parts", machine.get32(0xffc), 0x33450000);
	}
	{
		/* rep stosd at 0xfffffffe, then rep movsd from there to 0x100 */
		Machine machine{{0xf3, 0xab, 0xbe, 0xfe, 0xff, 0xff, 0xff,
			0xbf, 0x00, 0x01, 0x00, 0x00, 0xb9, 0x01, 0, 0, 0, 0xf3, 0xa5}, 0x1000,
			x86_64::ExecutionMode::compat32, top};
		const auto *low = machine.memory.add_region(0, 0x1000, false);
		auto cpu = state_of({0xcafef00d, 1, 0, 0xfffffffe});
		const auto result = machine.run(cpu);
		const std::string label = "string elements across 4 GiB";
		expect(result.reason == ExitReason::system_call, label, "reason");
		std::uint32_t copied{};
		std::memcpy(&copied, low + 0x100, sizeof copied);
		expect(copied == 0xcafef00d, label, "copied", copied, 0xcafef00d);
		expect(machine.get32(0xffc) == 0xf00d0000 && low[0] == std::byte{0xfe} &&
				low[1] == std::byte{0xca},
			label, "both parts", machine.get32(0xffc), 0xf00d0000);
	}
	const auto refused = [&](std::initializer_list<std::uint8_t> program,
		uml::memory::MemoryAccess access, const std::string &label,
		bool read_only = false) {
		Machine machine{program, 0x1000, x86_64::ExecutionMode::compat32, top};
		machine.memory.records_faults = true;
		const std::byte *low = nullptr;
		if (read_only) {
			low = machine.memory.add_region(0, 0x1000, false);
			machine.memory.refuse_stores(0);
		}
		auto cpu = state_of({0x55555555, 1, 0xfffffffe, 0xfffffffe});
		const auto result = machine.run(cpu);
		expect(result.reason == ExitReason::memory_fault, label, "reason");
		expect(result.fault.address == 0, label, "fault address", result.fault.address, 0);
		expect(result.fault.access == access, label, "access type");
		expect(cpu.rip == code_base, label, "RIP", cpu.rip, code_base);
		expect_registers(cpu, {0x55555555, 1, 0xfffffffe, 0xfffffffe}, label);
		expect(machine.get32(0xffc) == 0, label, "nothing stored", machine.get32(0xffc), 0);
		expect(low == nullptr || (low[0] == std::byte{} && low[1] == std::byte{}), label,
			"page 0 kept");
	};
	using uml::memory::MemoryAccess;
	refused({0x89, 0x05, 0xfe, 0xff, 0xff, 0xff}, MemoryAccess::write, "store into nothing");
	refused({0xf0, 0x01, 0x05, 0xfe, 0xff, 0xff, 0xff}, MemoryAccess::write, "lock add into nothing");
	refused({0x01, 0x05, 0xfe, 0xff, 0xff, 0xff}, MemoryAccess::write, "add into nothing");
	refused({0xf3, 0xab}, MemoryAccess::write, "rep stosd into nothing");
	refused({0xa1, 0xfe, 0xff, 0xff, 0xff}, MemoryAccess::read, "load from nothing");
	refused({0x89, 0x05, 0xfe, 0xff, 0xff, 0xff}, MemoryAccess::write, "store into read-only", true);
	refused({0xf0, 0x01, 0x05, 0xfe, 0xff, 0xff, 0xff}, MemoryAccess::write,
		"lock add into read-only", true);
	refused({0x01, 0x05, 0xfe, 0xff, 0xff, 0xff}, MemoryAccess::write, "add into read-only", true);
	refused({0xf3, 0xab}, MemoryAccess::write, "rep stosd into read-only", true);

	/* vpgatherdd xmm0, [ebx + xmm1], xmm2 from 0xfffffff0: a gather that
	 * faults has its earlier elements read again, across 4 GiB too. */
	const auto gather = [&](const std::array<std::uint32_t, 4> &index, bool page_zero,
		std::uint64_t fault, const std::array<std::uint32_t, 2> &loaded, unsigned complete,
		const std::string &label) {
		Machine machine{{0xc4, 0xe2, 0x69, 0x90, 0x04, 0x0b}, 0x1000,
			x86_64::ExecutionMode::compat32, top};
		machine.memory.records_faults = true;
		machine.put(0xff0, {1, 2, 3, 4});
		machine.put(0xffe, {5, 6});
		if (page_zero) {
			auto *low = machine.memory.add_region(0, 0x1000, false);
			low[0] = std::byte{7};
			low[1] = std::byte{8};
		}
		auto cpu = state_of({0, 0, 0, 0});
		cpu.gpr(Register::rbx) = 0xfffffff0;
		std::memcpy(cpu.vectors[1].data(), index.data(), sizeof index);
		std::memset(cpu.vectors[2].data(), 0xff, 16);
		const auto result = machine.run(cpu);
		expect(result.reason == ExitReason::memory_fault, label, "reason");
		expect(result.fault.address == fault, label, "fault address", result.fault.address, fault);
		expect(cpu.rip == code_base, label, "RIP", cpu.rip, code_base);
		std::array<std::uint32_t, 2> read{};
		std::memcpy(read.data(), cpu.vectors[0].data(), sizeof read);
		for (unsigned element = 0; element < complete; ++element)
			expect(read[element] == loaded[element], label, "element", read[element],
				loaded[element]);
		for (unsigned element = 0; element < 4; ++element)
			expect(static_cast<unsigned>(cpu.vectors[2][4 * element]) ==
					(element < complete ? 0U : 0xffU),
				label, "mask");
	};
	gather({0x0e, 0x00, 0x100000, 0x00}, true, 0x000ffff0, {0x08070605, 0x04030201}, 2,
		"gather across 4 GiB, a later element faults");
	gather({0x00, 0x0e, 0x00, 0x00}, false, 0, {0x04030201, 0}, 1,
		"gather across 4 GiB into nothing");
}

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
	stores_through_fs();
	x87_images_through_ss();
	x87_images_wrap_between_fields();
	images_through_a_64k_fs();
	stack_operands_through_ss();
	pushed_immediates_keep_their_width();
	gathers_through_ss();
	gathers_check_their_elements();
	gather_fault_through_a_based_ss();
	gather_fault_through_a_high_fs();
	stack_forms();
	near_branches_take_ip();
	accesses_across_4_gib();
	std::printf("x86-64 JIT address size: %d checks, %d failed\n", cases, failures);
	return failures == 0 ? 0 : 1;
}
