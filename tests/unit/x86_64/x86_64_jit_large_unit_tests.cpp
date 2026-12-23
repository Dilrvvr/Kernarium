// SPDX-License-Identifier: GPL-2.0-or-later
/* The x86-64 JIT with a translated unit larger than a megabyte. A run of 300
 * `ENTER 0, 31` is one guest block, and each of its 62 accesses has its own
 * lookup in line and its own cold path, so the host code is a few megabytes.
 * In FEXCore's own buffers the unit's cold paths lie further from the code
 * that uses them than a short address reaches, and the unit lands after
 * another block, at an offset that is not a page: the addresses its cold paths
 * return to must still be the ones in the unit. A code pool gives a unit no
 * more room than one segment, so there the guest block runs as shorter units
 * with the same result. The cases that finish end in the stack and registers
 * that a model of ENTER leaves.
 *
 * Further cases run the stack out: early in the unit, and late in it, at an
 * access whose cold path names the unit from further than a short address
 * reaches. They check which instruction the fault names, how many ran before
 * it and what they stored. The last ones end a unit in ordered loads, whose
 * cold paths return through a branch of their own, one of them faulting. */
#include "cpu/execution_types.hpp"
#include "cpu/jit_memory/executable_memory.hpp"
#include "cpu/x86_64/cpu_state.hpp"
#include "cpu/x86_64/jit/fex_engine.hpp"
#include "platform/apple/host_features.hpp"

#include "jit_flat_memory.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace {

namespace x86_64 = uml::cpu::x86_64;

constexpr std::uint64_t code_base = 0x10000;
constexpr std::uint64_t preamble = 0x10000;
constexpr std::uint64_t unit = 0x11000;
constexpr std::uint64_t stack_base = 0x200000;
constexpr std::size_t stack_size = 0x40000;
constexpr std::uint64_t stack_top = stack_base + 0x3f000;
constexpr unsigned enters = 300;
/* The faulting cases' unit is longer, so that its early accesses' cold paths
 * stay well out of a short address's reach of them. */
constexpr unsigned fault_enters = 900;

int failures;

void expect(bool condition, const char *what)
{
	if (condition)
		return;
	std::printf("FAIL %s\n", what);
	++failures;
}

/* What `enters` of ENTER 0, 31 leave in a stack that starts as `bytes`. */
struct Model {
	std::vector<std::uint8_t> bytes;
	std::uint64_t rsp{stack_top};
	std::uint64_t rbp{stack_top};

	void push(std::uint64_t value)
	{
		rsp -= 8;
		std::memcpy(&bytes[rsp - stack_base], &value, 8);
	}

	[[nodiscard]] std::uint64_t load(std::uint64_t address) const
	{
		std::uint64_t value;
		std::memcpy(&value, &bytes[address - stack_base], 8);
		return value;
	}

	void enter_31()
	{
		push(rbp);
		const auto frame = rsp;
		for (int level = 1; level < 31; ++level) {
			rbp -= 8;
			push(load(rbp));
		}
		push(frame);
		rbp = frame;
	}
};

struct Outcome {
	bool ended_in_the_system_call{};
	std::uint64_t rax{};
	std::uint64_t rsp{};
	std::uint64_t rbp{};
	bool stack_matches{};
	std::uint64_t splits{};
};

/* The preamble block and the unit of `length` ENTERs. */
void write_code(std::byte *code, unsigned length)
{
	/* The preamble is a small block: mov eax, 1; jmp unit. */
	const std::uint8_t first[] = {0xb8, 1, 0, 0, 0, 0xe9};
	std::memcpy(code + (preamble - code_base), first, sizeof first);
	const std::int32_t displacement = static_cast<std::int32_t>(
		unit - (preamble + sizeof first + 4));
	std::memcpy(code + (preamble - code_base) + sizeof first, &displacement, 4);
	std::size_t offset = unit - code_base;
	for (unsigned count = 0; count < length; ++count) {
		code[offset++] = std::byte{0xc8};
		code[offset++] = std::byte{0x00};
		code[offset++] = std::byte{0x00};
		code[offset++] = std::byte{0x1f};
	}
	code[offset++] = std::byte{0x0f};
	code[offset++] = std::byte{0x05};
}

/* A stack of known bytes, and the model that starts from them. */
Model fill_stack(std::byte *stack, std::uint64_t rsp)
{
	Model model;
	model.rsp = rsp;
	model.bytes.resize(stack_size);
	for (std::size_t index = 0; index < stack_size; ++index)
		model.bytes[index] = static_cast<std::uint8_t>(index * 7 + (index >> 8) + 3);
	std::memcpy(stack, model.bytes.data(), stack_size);
	return model;
}

uml::cpu::ExecutionResult run_guest(x86_64::jit::FexEngine &engine,
	uml::testing::FlatMemory &memory, x86_64::CpuState &cpu,
	bool orders_stores = false)
{
	constexpr unsigned long generation = 1;
	std::uint64_t seen_mapping = 0;
	std::uint64_t seen_code = 0;
	if (!engine.consumed_sequences(generation, x86_64::ExecutionMode::long64,
		seen_mapping, seen_code))
		engine.apply_changes(generation, x86_64::ExecutionMode::long64,
			{.mapping_sequence = 1, .code_sequence = 1}, orders_stores);
	uml::cpu::InterruptToken interrupt{};
	return engine.run(cpu, memory, {
		.generation = generation,
		.instruction_budget = 1000,
		.execution_context = nullptr,
		.interrupt = &interrupt,
		.orders_stores = orders_stores,
	}).execution;
}

Outcome run_case(const x86_64::jit::FexEngineOptions &options,
	bool after_the_preamble = true)
{
	uml::testing::FlatMemory memory;
	auto *code = memory.add_region(code_base, 0x4000, true);
	auto *stack = memory.add_region(stack_base, stack_size, false);
	auto model = fill_stack(stack, stack_top);
	for (unsigned count = 0; count < enters; ++count)
		model.enter_31();
	write_code(code, enters);

	x86_64::jit::FexEngine engine{
		uml::platform::apple::probed_host_capabilities(), options};
	x86_64::CpuState cpu{};
	cpu.rip = after_the_preamble ? preamble : unit;
	cpu.rflags = 0x202;
	cpu.gpr(x86_64::Register::rsp) = stack_top;
	cpu.gpr(x86_64::Register::rbp) = stack_top;
	const auto result = run_guest(engine, memory, cpu);
	Outcome outcome;
	outcome.ended_in_the_system_call =
		result.reason == uml::cpu::ExitReason::system_call;
	outcome.rax = cpu.gpr(x86_64::Register::rax);
	if (!after_the_preamble)
		outcome.rax = 1;
	outcome.rsp = cpu.gpr(x86_64::Register::rsp);
	outcome.rbp = cpu.gpr(x86_64::Register::rbp);
	outcome.splits = engine.code_buffer_splits();
	outcome.stack_matches =
		std::memcmp(stack, model.bytes.data(), stack_size) == 0 &&
		outcome.rsp == model.rsp && outcome.rbp == model.rbp;
	return outcome;
}

/* A pool far larger than the unit, and one whose segments are a fraction of
 * it. */
constexpr x86_64::jit::FexEngineOptions large_pool{
	.code_pool_bytes = 8U * 1024U * 1024U,
	.code_pool_start_bytes = 8U * 1024U * 1024U};
constexpr x86_64::jit::FexEngineOptions small_pool{
	.code_pool_bytes = 256U * 1024U};

/* With no pool named, the direct route gives a unit FEXCore's own buffers and
 * the region route the engine's pool. */
bool splits_by_default()
{
	return uml::cpu::jit_memory::debugger_route();
}

/* `splits` says whether the unit had to be compiled from fewer instructions,
 * 1 for yes, 0 for no, and -1 when the route decides. */
void check(const char *label, const x86_64::jit::FexEngineOptions &options,
	bool after_the_preamble, int splits)
{
	const auto outcome = run_case(options, after_the_preamble);
	expect(outcome.ended_in_the_system_call, label);
	expect(outcome.rax == 1, label);
	expect(outcome.stack_matches, label);
	expect(splits < 0 || (outcome.splits != 0) == (splits != 0), label);
}

/* ENTER number `faulting`, counted from none, runs out of stack on its sixth
 * push; every one before it has run. */
void check_fault(const char *label, unsigned faulting,
	const x86_64::jit::FexEngineOptions &options, bool splits)
{
	uml::testing::FlatMemory memory;
	auto *code = memory.add_region(code_base, 0x4000, true);
	auto *stack = memory.add_region(stack_base, stack_size, false);
	/* An ENTER 0, 31 pushes 32 quadwords. */
	const std::uint64_t rsp = stack_base + faulting * 32U * 8U + 5U * 8U;
	auto model = fill_stack(stack, rsp);
	for (unsigned count = 0; count < faulting; ++count)
		model.enter_31();
	write_code(code, fault_enters);

	x86_64::jit::FexEngine engine{
		uml::platform::apple::probed_host_capabilities(), options};
	x86_64::CpuState cpu{};
	cpu.rip = preamble;
	cpu.rflags = 0x202;
	cpu.gpr(x86_64::Register::rsp) = rsp;
	cpu.gpr(x86_64::Register::rbp) = stack_top;
	const auto result = run_guest(engine, memory, cpu);
	std::printf("%s: reason=%d rip=%llx retired=%zu fault=%llx/%d\n", label,
		static_cast<int>(result.reason),
		static_cast<unsigned long long>(cpu.rip), result.retired_instructions,
		static_cast<unsigned long long>(result.fault.address),
		static_cast<int>(result.fault.access));
	expect(result.reason == uml::cpu::ExitReason::memory_fault, label);
	expect(result.fault.address == stack_base - 8, label);
	expect(result.fault.access == uml::memory::MemoryAccess::write, label);
	expect(cpu.rip == unit + 4U * faulting, label);
	/* The preamble's two instructions, then the ENTERs. */
	expect(result.retired_instructions == 2U + faulting, label);
	const auto kept = model.rsp - stack_base;
	expect(std::memcmp(stack + kept, model.bytes.data() + kept,
		stack_size - kept) == 0, label);
	expect((engine.code_buffer_splits() != 0) == splits, label);
}

/* Two loads end a unit of as many ENTERs as it holds, in a space that orders
 * stores: each is an ordered access, whose cold path lies past the pushes'
 * and returns to it through a branch of its own, naming its instruction for
 * the host. The second one faults when `faults`. */
void check_late_loads(const char *label, bool faults,
	const x86_64::jit::FexEngineOptions &options, bool splits)
{
	constexpr unsigned length = 495;
	constexpr std::uint64_t data = 0x300000;
	constexpr std::uint64_t unmapped = 0x400000;
	uml::testing::FlatMemory memory;
	auto *code = memory.add_region(code_base, 0x4000, true);
	auto *stack = memory.add_region(stack_base, stack_size, false);
	auto *loaded = memory.add_region(data, 0x1000, false);
	auto model = fill_stack(stack, stack_top);
	for (unsigned count = 0; count < length; ++count)
		model.enter_31();
	write_code(code, length);
	const std::uint64_t first = unit + 4U * length;
	/* mov rax, [rbx]; mov r9, [rsi]; syscall */
	const std::uint8_t tail[] = {
		0x48, 0x8b, 0x03, 0x4c, 0x8b, 0x0e, 0x0f, 0x05};
	std::memcpy(code + (first - code_base), tail, sizeof tail);
	const std::uint64_t values[] = {0x1122334455667788ULL,
		0x99aabbccddeeff00ULL};
	std::memcpy(loaded, values, sizeof values);

	x86_64::jit::FexEngine engine{
		uml::platform::apple::probed_host_capabilities(), options};
	x86_64::CpuState cpu{};
	cpu.rip = preamble;
	cpu.rflags = 0x202;
	cpu.gpr(x86_64::Register::rsp) = stack_top;
	cpu.gpr(x86_64::Register::rbp) = stack_top;
	cpu.gpr(x86_64::Register::rbx) = data;
	cpu.gpr(x86_64::Register::rsi) = faults ? unmapped : data + 8;
	const auto result = run_guest(engine, memory, cpu, true);
	std::printf("%s: reason=%d rip=%llx retired=%zu\n", label,
		static_cast<int>(result.reason),
		static_cast<unsigned long long>(cpu.rip), result.retired_instructions);
	expect(cpu.gpr(x86_64::Register::rax) == values[0], label);
	if (faults) {
		expect(result.reason == uml::cpu::ExitReason::memory_fault, label);
		expect(result.fault.address == unmapped, label);
		expect(result.fault.access == uml::memory::MemoryAccess::read, label);
		expect(cpu.rip == first + 3, label);
		/* The preamble's two instructions, the ENTERs and one load. */
		expect(result.retired_instructions == 2U + length + 1U, label);
	} else {
		expect(result.reason == uml::cpu::ExitReason::system_call, label);
		expect(cpu.gpr(x86_64::Register::r9) == values[1], label);
		expect(result.retired_instructions == 2U + length + 3U, label);
	}
	const auto kept = model.rsp - stack_base;
	expect(std::memcmp(stack + kept, model.bytes.data() + kept,
		stack_size - kept) == 0, label);
	expect((engine.code_buffer_splits() != 0) == splits, label);
}

} // namespace

int main(int argc, char **argv)
{
	/* One case, by number, when the arguments name it; every case otherwise. */
	const int only = argc == 2 ? std::atoi(argv[1]) : 0;
	if (only == 0 || only == 1)
		/* What a caller that names no size gets. */
		check("the unit runs with the engine's default code memory", {}, true,
			splits_by_default() ? 1 : 0);
	if (only == 0 || only == 2)
		check("the unit runs as shorter ones in a pool far larger than it",
			large_pool, true, 1);
	if (only == 0 || only == 3)
		check("the unit runs as shorter ones in a pool of small segments",
			small_pool, true, 1);
	if (only == 4)
		/* The unit first in its buffer starts on a page. */
		check("the unit runs first in the code memory", {}, false,
			splits_by_default() ? 1 : 0);
	if (only == 0 || only == 5)
		check_fault("a fault early in the unit names its instruction", 2,
			{}, splits_by_default());
	if (only == 0 || only == 6)
		check_fault("a fault late in the unit names its instruction",
			fault_enters - 10, {}, splits_by_default());
	if (only == 0 || only == 7)
		check_late_loads("an ordered load late in the unit", false, {},
			splits_by_default());
	if (only == 0 || only == 8)
		check_late_loads("an ordered fault late in the unit", true, {},
			splits_by_default());
	if (only == 0 || only == 9)
		check_fault("a fault early in units of a pool", 2, large_pool, true);
	if (only == 0 || only == 10)
		check_fault("a fault late in units of a pool", fault_enters - 10,
			large_pool, true);
	if (only == 0 || only == 11)
		check_late_loads("an ordered load late in units of a pool", false,
			large_pool, true);
	if (only == 0 || only == 12)
		check_late_loads("an ordered fault late in units of a pool", true,
			large_pool, true);
	if (failures != 0)
		return 1;
	std::puts("x86-64 JIT large unit tests passed");
	return 0;
}
