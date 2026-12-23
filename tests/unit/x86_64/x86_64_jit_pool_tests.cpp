// SPDX-License-Identifier: GPL-2.0-or-later
/* The x86-64 JIT with one pool of translated code that all the address spaces
 * of an engine share and that is given up a segment at a time
 * (jit_cache_geometry.hpp), in pools small enough to turn over often:
 *
 * - spaces that rest give their lookup tables back and run their own code
 *   again when they wake, also after the code changed while they rested;
 * - every branch into a unit that goes is undone: a unit that more branches
 *   reach than the pool records one by one, and one that jumps to itself;
 * - a program longer than the pool gives the results a whole one gives, also
 *   when its units are tiny and fill the unit table first, and when the
 *   segment of a call's return went before the call came back;
 * - a return into a unit that the callee rewrote runs the new code;
 * - a unit at the top of the compat32 address space goes with its page;
 * - a unit that the pool gave up is placed from the translated code files
 *   again, not translated again;
 * - the two store orders of several processes, a space each, are all kept;
 * - nothing of a space that goes, or of code that changes, is found again,
 *   also with a second vCPU at work in the same address space;
 * - the pool takes more only while it fills within a second of the thread's
 *   CPU time. */
#include "cpu/execution_types.hpp"
#include "cpu/x86_64/cpu_state.hpp"
#include "cpu/x86_64/jit/fex_engine.hpp"
#include "cpu/x86_64/jit/jit_cache_geometry.hpp"
#include "cpu/x86_64/jit/translated_code_files.hpp"
#include "cpu/x86_64/jit/translated_code_files_config.hpp"
#include "cpu/x86_64/jit/translated_code_store.hpp"
#include "cpu/x86_64/segments.hpp"
#include "platform/apple/host_features.hpp"
#include "platform/x86_jit_figures.hpp"

#include "jit_flat_memory.hpp"

#include <stdlib.h>
#include <time.h>
#include <unistd.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <initializer_list>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace {

namespace x86_64 = uml::cpu::x86_64;
namespace jit = uml::cpu::x86_64::jit;

constexpr std::uint64_t code_base = 0x100000;
constexpr std::uint64_t far_base = 0x200000;
constexpr std::uint64_t data_base = 0x300000;
constexpr std::uint64_t stack_base = 0x400000;
constexpr std::size_t stack_size = 0x40000;
constexpr std::uint64_t stack_top = stack_base + stack_size - 64;

int failures;

void expect(bool condition, const std::string &what)
{
	if (condition)
		return;
	std::printf("FAIL %s\n", what.c_str());
	++failures;
}

/* Guest code written at its address. */
class Code final {
public:
	Code(std::byte *bytes, std::uint64_t address) : bytes_{bytes}, base_{address} {}

	[[nodiscard]] std::uint64_t here() const { return base_ + used_; }

	Code &bytes(std::initializer_list<std::uint8_t> values)
	{
		for (const auto value : values)
			bytes_[used_++] = std::byte{value};
		return *this;
	}

	Code &word(std::uint32_t value)
	{
		std::memcpy(bytes_ + used_, &value, sizeof value);
		used_ += sizeof value;
		return *this;
	}

	Code &relative(std::initializer_list<std::uint8_t> opcode, std::uint64_t target)
	{
		bytes(opcode);
		return word(static_cast<std::uint32_t>(target - (here() + 4)));
	}

	Code &mov_eax(std::uint32_t value) { return bytes({0xb8}).word(value); }
	Code &mov_ecx(std::uint32_t value) { return bytes({0xb9}).word(value); }
	Code &add_eax(std::uint32_t value) { return bytes({0x05}).word(value); }
	Code &inc_eax() { return bytes({0xff, 0xc0}); }
	Code &inc_ebx() { return bytes({0xff, 0xc3}); }
	Code &dec_ecx() { return bytes({0xff, 0xc9}); }
	Code &call(std::uint64_t target) { return relative({0xe8}, target); }
	Code &jmp(std::uint64_t target) { return relative({0xe9}, target); }
	Code &jnz(std::uint64_t target) { return relative({0x0f, 0x85}, target); }
	Code &jz(std::uint64_t target) { return relative({0x0f, 0x84}, target); }
	Code &ret() { return bytes({0xc3}); }
	Code &system_call() { return bytes({0x0f, 0x05}); }

private:
	std::byte *bytes_;
	std::uint64_t base_;
	std::size_t used_{};
};

/* Flat memory whose executable pages keep one stamp, as the translated store
 * asks of memory; while `moving`, a new one each time it is asked, as of a page
 * that is written while a unit of it is placed. */
class StampedMemory final : public uml::testing::FlatMemory {
public:
	bool moving{};

	bool extended_code_page_stamp(std::uint64_t address, void *,
		uml::memory::ExtendedCodePageStamp &stamp) noexcept override
	{
		stamp = {};
		if (moving)
			stamp.stamp.version = ++moves_;
		return is_executable(address);
	}

private:
	std::uint64_t moves_{};
};

/* One address space: code in two regions, both writable, a page of data and
 * a stack. */
struct Guest final {
	StampedMemory memory;
	std::byte *code{};
	std::byte *far{};

	explicit Guest(std::size_t code_size = 0x10000, std::size_t far_size = 0x10000)
	{
		code = memory.add_region(code_base, code_size, true, true);
		far = memory.add_region(far_base, far_size, true, true);
		memory.add_region(data_base, 0x1000, false);
		memory.add_region(stack_base, stack_size, false);
	}
};

/* An engine that runs guest programs of the spaces above from their first
 * byte to their system call. */
class Machine final {
public:
	explicit Machine(const jit::FexEngineOptions &options)
		: engine{uml::platform::apple::probed_host_capabilities(), options}
	{
	}

	jit::FexEngine engine;
	std::uint64_t code_sequence{1};

	struct Result {
		bool finished{};
		std::uint32_t eax{};
		std::uint32_t ebx{};
	};

	Result run(uml::memory::GuestAddressSpace &memory, unsigned long generation,
		std::uint64_t entry = code_base, bool single = false,
		std::size_t budget = 200000, bool ordered = false)
	{
		std::uint64_t seen_mapping = 0;
		std::uint64_t seen_code = 0;
		if (!engine.consumed_sequences(generation, x86_64::ExecutionMode::long64,
			seen_mapping, seen_code))
			engine.apply_changes(generation, x86_64::ExecutionMode::long64,
				{.mapping_sequence = 1, .code_sequence = 1}, ordered);
		x86_64::CpuState cpu{};
		cpu.rip = entry;
		cpu.rflags = 0x202;
		cpu.gpr(x86_64::Register::rsp) = stack_top;
		Result result;
		uml::cpu::InterruptToken interrupt{};
		for (unsigned dispatches = 0; dispatches != 2000000; ++dispatches) {
			const auto run = engine.run(cpu, memory, {
				.generation = generation,
				.instruction_budget = budget,
				.execution_context = nullptr,
				.interrupt = &interrupt,
				.orders_stores = ordered,
				.single_instruction = single,
			});
			const auto reason = run.execution.reason;
			if (reason == uml::cpu::ExitReason::system_call) {
				result.finished = true;
				break;
			}
			if (reason != uml::cpu::ExitReason::instruction_budget &&
				!(single && reason == uml::cpu::ExitReason::single_step))
				break;
		}
		result.eax = static_cast<std::uint32_t>(cpu.gpr(x86_64::Register::rax));
		result.ebx = static_cast<std::uint32_t>(cpu.gpr(x86_64::Register::rbx));
		return result;
	}

	/* Hands the engine a change of the code in `range`. */
	void changed(unsigned long generation, std::uint64_t address, std::uint64_t length)
	{
		const jit::GuestRange ranges[] = {{address, length}};
		engine.apply_changes(generation, x86_64::ExecutionMode::long64,
			{.mapping_sequence = 1, .code_sequence = ++code_sequence,
				.code_ranges = ranges}, false);
	}
};

jit::FexEngineOptions pool(std::uint32_t bytes)
{
	return {.code_pool_bytes = bytes, .code_pool_start_bytes = bytes,
		.lookup_l1_entries = 8192};
}

/* `mov ecx, 100; l: call f; dec ecx; jnz l; mov [data], eax; mov eax, [data];
 * syscall` with `f: add eax, step; ret` in the other region, both `at` bytes
 * into their regions. */
void write_loop(Guest &guest, std::uint32_t step, std::uint64_t at = 0)
{
	Code code{guest.code + at, code_base + at};
	code.mov_eax(0).mov_ecx(100);
	const auto loop = code.here();
	code.call(far_base + at).dec_ecx().jnz(loop);
	/* mov [data_base], eax; mov eax, [data_base] */
	code.bytes({0x89, 0x04, 0x25}).word(data_base);
	code.bytes({0x8b, 0x04, 0x25}).word(data_base);
	code.system_call();
	Code{guest.far + at, far_base + at}.add_eax(step).ret();
}

/* More spaces than are awake, with the same addresses and different code:
 * each runs its own, also after it rested, and after its code changed while
 * it did. */
void spaces_rest_and_wake_with_their_own_code()
{
	constexpr unsigned spaces = 6;
	auto options = pool(512 * 1024);
	options.awake_spaces = 2;
	options.maximum_spaces = 8;
	Machine machine{options};
	std::vector<std::unique_ptr<Guest>> guests;
	std::vector<std::uint32_t> steps;
	for (unsigned index = 0; index != spaces; ++index) {
		guests.push_back(std::make_unique<Guest>());
		steps.push_back(index + 1);
		write_loop(*guests.back(), steps.back());
	}
	for (unsigned round = 0; round != 20; ++round) {
		for (unsigned index = 0; index != spaces; ++index) {
			const auto result = machine.run(guests[index]->memory, index + 1);
			expect(result.finished && result.eax == 100 * steps[index],
				"space " + std::to_string(index) + " in round " +
					std::to_string(round) + ": " + std::to_string(result.eax));
			expect(machine.engine.awake_space_count() <= 2,
				"more spaces are awake than the engine allows");
		}
		if (round % 5 == 1) {
			/* The space that rests longest changes its code. */
			const unsigned index = round % spaces;
			steps[index] += 100;
			Code{guests[index]->far, far_base}.add_eax(steps[index]).ret();
			machine.changed(index + 1, far_base, 0x1000);
		}
	}
	expect(machine.engine.space_count() == spaces, "a space was released");
}

/* Six processes that each run alone and then share their memory, so that each
 * has one space that orders its stores and one that does not: the engine keeps
 * them all, and none of them translates again. */
void both_store_orders_of_several_processes_are_kept()
{
	constexpr unsigned processes = 6;
	auto options = pool(1024 * 1024);
	options.awake_spaces = jit::maximum_awake_spaces_per_executor;
	options.maximum_spaces =
		jit::maximum_awake_spaces_per_executor * jit::kept_spaces_per_awake_space;
	Machine machine{options};
	std::vector<std::unique_ptr<Guest>> guests;
	for (unsigned index = 0; index != processes; ++index) {
		guests.push_back(std::make_unique<Guest>());
		write_loop(*guests.back(), index + 1);
	}
	const auto run = [&](unsigned index, bool ordered) {
		const auto result = machine.run(guests[index]->memory, index + 1,
			code_base, false, 200000, ordered);
		expect(result.finished && result.eax == 100 * (index + 1),
			"process " + std::to_string(index) + ": " +
				std::to_string(result.eax));
	};
	for (unsigned index = 0; index != processes; ++index) {
		run(index, false);
		run(index, true);
	}
	expect(machine.engine.space_count() == 2 * processes,
		"a process does not have a space for each order");
	const auto made = uml::platform::x86JitReading().figures.made;
	for (unsigned round = 0; round != 3; ++round)
		for (unsigned index = 0; index != processes; ++index)
			run(index, true);
	expect(uml::platform::x86JitReading().figures.made == made,
		"a process translated again");
	expect(machine.engine.evicted_spaces() == 0, "a space was released");
}

/* Two hundred call sites into one function, more than the pool records one by
 * one, and a unit that jumps to itself, in a whole pool and in one whose
 * segments turn under them. Every call reaches the new function after it
 * changes. */
void branches_into_a_unit_that_goes_are_undone(std::uint32_t bytes, unsigned sites)
{
	Guest guest;
	Code code{guest.code, code_base};
	code.mov_eax(0);
	for (unsigned site = 0; site != sites; ++site)
		code.call(far_base);
	/* mov ebx, eax; mov ecx, 1000; self: dec ecx; jnz self */
	code.bytes({0x89, 0xc3}).mov_ecx(1000);
	const auto self = code.here();
	code.dec_ecx().jnz(self);
	code.system_call();
	Code{guest.far, far_base}.add_eax(1).ret();
	Machine machine{pool(bytes)};
	const auto label = "with a pool of " + std::to_string(bytes) + " bytes: ";
	for (unsigned step = 1; step != 5; ++step) {
		for (unsigned pass = 0; pass != 3; ++pass) {
			const auto result = machine.run(guest.memory, 1);
			expect(result.finished && result.eax == sites * step &&
					result.ebx == sites * step,
				label + "step " + std::to_string(step) + " pass " +
					std::to_string(pass) + ": " + std::to_string(result.eax));
		}
		Code{guest.far, far_base}.add_eax(step + 1).ret();
		machine.changed(1, far_base, 0x1000);
	}
	if (bytes < 1024 * 1024)
		expect(machine.engine.code_buffer_wraps() != 0,
			label + "no segment was given up");
}

/* A chain of `blocks` blocks `call leaf; jmp next`, each leaf adding one, then
 * a system call. */
void write_chain(Guest &guest, unsigned blocks, bool calls)
{
	Code code{guest.code, code_base};
	code.mov_eax(0);
	for (unsigned block = 0; block != blocks; ++block) {
		const std::uint64_t leaf = far_base + 16 * (block % 64);
		if (calls)
			code.call(leaf);
		else
			code.inc_eax();
		const auto next = code.here() + 5;
		code.jmp(next);
	}
	code.system_call();
	for (unsigned leaf = 0; leaf != 64; ++leaf) {
		Code function{guest.far + 16 * leaf, far_base + 16 * leaf};
		function.inc_eax().ret();
	}
}

/* A program that never fits the pool: the units that a segment takes with it
 * come back translated anew, whether the code or the table of the units ran
 * out. */
void a_program_longer_than_the_pool_runs_as_a_whole_one(std::uint32_t bytes, bool calls)
{
	constexpr unsigned blocks = 4000;
	Guest guest{0x20000};
	write_chain(guest, blocks, calls);
	Machine machine{pool(bytes)};
	for (unsigned pass = 0; pass != 3; ++pass) {
		const auto result = machine.run(guest.memory, 1);
		expect(result.finished && result.eax == blocks,
			"pool " + std::to_string(bytes) + (calls ? " calls" : " jumps") +
				" pass " + std::to_string(pass) + ": " +
				std::to_string(result.eax));
	}
	expect(machine.engine.code_buffer_wraps() != 0,
		"the chain did not fill the pool");
}

/* A loop of more units than the pool holds, run again and again: the oldest
 * segment would always hold what it runs next, so while the units given up come
 * straight back other segments go, and part of the loop stays. */
void a_loop_longer_than_the_pool_keeps_part_of_itself()
{
	/* Sixteen segments, whose unit table holds two thirds of the loop. */
	constexpr unsigned blocks = 12000;
	Guest guest{0x20000};
	write_chain(guest, blocks, false);
	Machine machine{pool(2 * 1024 * 1024)};
	const auto translations = [] {
		const auto figures = uml::platform::x86JitReading().figures;
		return figures.made + figures.placed;
	};
	std::uint64_t whole = 0;
	std::uint64_t settled = 0;
	constexpr unsigned passes = 12;
	constexpr unsigned first_counted = 4;
	for (unsigned pass = 0; pass != passes; ++pass) {
		const auto before = translations();
		const auto result = machine.run(guest.memory, 1);
		expect(result.finished && result.eax == blocks,
			"the loop, pass " + std::to_string(pass) + ": " +
				std::to_string(result.eax));
		const auto again = translations() - before;
		if (pass == 0)
			whole = again;
		else if (pass >= first_counted)
			settled += again;
	}
	expect(machine.engine.code_buffer_wraps() != 0,
		"the loop did not fill the pool");
	/* Four fifths of the whole loop a pass, at the most. */
	expect(settled * 5 < whole * 4 * (passes - first_counted),
		std::to_string(passes - first_counted) + " passes translated " +
			std::to_string(settled) + " units, one " +
			std::to_string(whole));
}

/* Two thousand functions, each calling the next: the pool gives up the
 * segments of the callers before their calls return. */
void a_return_to_a_unit_that_went_translates_it_again()
{
	constexpr unsigned depth = 2000;
	Guest guest{0x20000};
	Code code{guest.code, code_base};
	code.mov_eax(0).bytes({0x31, 0xdb}).call(far_base).system_call();
	for (unsigned function = 0; function != depth; ++function) {
		Code body{guest.far + 32 * function, far_base + 32 * function};
		body.inc_eax();
		if (function + 1 != depth)
			body.call(far_base + 32 * (function + 1));
		body.inc_ebx().ret();
	}
	Machine machine{pool(64 * 1024)};
	for (unsigned pass = 0; pass != 3; ++pass) {
		const auto result = machine.run(guest.memory, 1);
		expect(result.finished && result.eax == depth && result.ebx == depth,
			"recursion pass " + std::to_string(pass) + ": " +
				std::to_string(result.eax) + "/" + std::to_string(result.ebx));
	}
	expect(machine.engine.code_buffer_wraps() != 0,
		"the recursion did not fill the pool");
}

/* f increments the immediate of the instruction after its call, so each
 * return runs a unit its callee just made stale. */
void a_return_into_rewritten_code_runs_the_new_code()
{
	constexpr unsigned calls = 100;
	Guest guest;
	Code code{guest.code, code_base};
	code.mov_eax(0).bytes({0x31, 0xdb}).mov_ecx(calls);
	const auto loop = code.here();
	code.call(far_base);
	const auto returned = code.here();
	/* mov eax, 0; add ebx, eax */
	code.mov_eax(0).bytes({0x01, 0xc3}).dec_ecx().jnz(loop);
	code.system_call();
	Code body{guest.far, far_base};
	/* inc byte [rip + displacement to the immediate]; ret */
	body.bytes({0xfe, 0x05}).word(static_cast<std::uint32_t>(
		returned + 1 - (far_base + 6)));
	body.ret();
	Machine machine{pool(512 * 1024)};
	const auto result = machine.run(guest.memory, 1);
	expect(result.finished && result.ebx == calls * (calls + 1) / 2,
		"a return ran stale code: " + std::to_string(result.ebx));
}

/* `call far_base` `calls` times, then `end`: a system call, or a jump to the
 * next page. */
void write_calls(std::byte *bytes, std::uint64_t address, unsigned calls,
	std::uint64_t next)
{
	Code code{bytes, address};
	for (unsigned call = 0; call != calls; ++call)
		code.call(far_base);
	if (next != 0)
		code.jmp(next);
	else
		code.system_call();
}

/* What a change of code and a space that goes take out of the pool leaves no
 * trace: no lookup finds it and no branch goes into it, also while units that
 * stay branch into the same function. The long programs that follow move the
 * pool to its next segments, where a checked build looks at all of it. */
void what_goes_from_the_pool_leaves_no_trace()
{
	constexpr unsigned blocks = 1000;
	auto options = pool(128 * 1024);
	options.awake_spaces = 2;
	options.maximum_spaces = 2;
	Guest callers{0x20000};
	Guest second{0x20000};
	Guest third{0x20000};
	write_calls(callers.code, code_base, 50, code_base + 0x1000);
	write_calls(callers.code + 0x1000, code_base + 0x1000, 50, 0);
	Code{callers.far, far_base}.add_eax(1).ret();
	write_chain(second, blocks, true);
	write_chain(third, blocks, true);
	Machine machine{options};
	/* The programs add to what eax holds, which starts at zero. */
	auto result = machine.run(callers.memory, 1);
	expect(result.finished && result.eax == 100,
		"the calls of both pages: " + std::to_string(result.eax));
	write_calls(callers.code + 0x1000, code_base + 0x1000, 40, 0);
	machine.changed(1, code_base + 0x1000, 0x1000);
	result = machine.run(second.memory, 2);
	expect(result.finished && result.eax == blocks, "the second program");
	result = machine.run(callers.memory, 1);
	expect(result.finished && result.eax == 90,
		"the calls after a change: " + std::to_string(result.eax));
	/* The third space takes the place of the second, whose units are still
	 * in the pool. */
	result = machine.run(third.memory, 3);
	expect(result.finished && result.eax == blocks, "the third program");
	expect(machine.engine.space_count() == 2, "a space was not released");
}

/* Another vCPU registers code pages of an address space, and so retires the
 * write translations of every engine's copy of it, while this engine clears
 * the software TLB of its copy, rests it and wakes it. The other vCPU's
 * program is on pages this engine holds none of, so that each of its
 * translations gains a page. The thread sanitizer of this build does not see
 * a clear by memset, so there this only runs the two at once. */
void spaces_rest_while_another_vcpu_registers_code()
{
	constexpr unsigned rounds = 100;
	constexpr std::uint64_t apart = 0x2000;
	auto options = pool(512 * 1024);
	options.awake_spaces = 1;
	Guest mine;
	Guest other;
	Guest theirs;
	write_loop(mine, 1);
	write_loop(other, 2);
	write_loop(theirs, 1, apart);
	std::atomic<bool> stop{};
	std::atomic<unsigned> theirs_failed{};
	std::thread vcpu([&] {
		Machine machine{pool(512 * 1024)};
		for (unsigned round = 0; round < rounds || !stop.load(); ++round) {
			machine.changed(1, code_base + apart, 0x1000);
			machine.changed(1, far_base + apart, 0x1000);
			const auto result = machine.run(theirs.memory, 1, code_base + apart);
			if (!result.finished || result.eax != 100)
				++theirs_failed;
		}
	});
	{
		Machine machine{options};
		std::uint64_t mapping = 1;
		for (unsigned round = 0; round != rounds; ++round) {
			const auto one = machine.run(mine.memory, 1);
			for (unsigned clears = 0; clears != 64; ++clears)
				machine.engine.apply_changes(1, x86_64::ExecutionMode::long64,
					{.mapping_sequence = ++mapping, .code_sequence = 1,
						.all_mappings = true}, false);
			const auto two = machine.run(other.memory, 2);
			expect(one.finished && one.eax == 100 && two.finished && two.eax == 200,
				"round " + std::to_string(round) + " beside another vCPU: " +
					std::to_string(one.eax) + " " + std::to_string(two.eax));
			expect(machine.engine.awake_space_count() == 1,
				"a space did not rest");
		}
	}
	stop.store(true);
	vcpu.join();
	expect(theirs_failed.load() == 0, "the other vCPU's runs failed");
}

/* A space whose whole code changed while it rested keeps no lookup entry,
 * also when the pool turns before it wakes. */
void a_space_loses_its_code_while_it_rests()
{
	auto options = pool(64 * 1024);
	options.awake_spaces = 1;
	Guest resting;
	Guest running{0x20000};
	write_loop(resting, 1);
	write_chain(running, 1000, true);
	Machine machine{options};
	auto result = machine.run(resting.memory, 1);
	expect(result.finished && result.eax == 100, "before the space rests");
	result = machine.run(running.memory, 2);
	expect(result.finished && result.eax == 1000, "while it rests");
	Code{resting.far, far_base}.add_eax(2).ret();
	machine.engine.apply_changes(1, x86_64::ExecutionMode::long64,
		{.mapping_sequence = 1, .code_sequence = ++machine.code_sequence,
			.all_code = true}, false);
	result = machine.run(running.memory, 2);
	expect(result.finished && result.eax == 1000, "after all of its code went");
	result = machine.run(resting.memory, 1);
	expect(result.finished && result.eax == 200,
		"the space that lost its code: " + std::to_string(result.eax));
}

/* One instruction at a time: a unit of one instruction is run once and then
 * abandoned, and no branch is linked into it. */
void a_step_at_a_time_runs_the_same_program()
{
	Guest guest;
	write_loop(guest, 7);
	Machine machine{pool(512 * 1024)};
	const auto stepped = machine.run(guest.memory, 1, code_base, true, 1);
	expect(stepped.finished && stepped.eax == 700,
		"stepped: " + std::to_string(stepped.eax));
	const auto run = machine.run(guest.memory, 1);
	expect(run.finished && run.eax == 700, "after steps: " + std::to_string(run.eax));
}

/* A compat32 `mov eax, imm32; jmp 0` that ends at the top of the address
 * space goes with a change of the last page. A fetch does not run on past
 * 4 GiB, so no unit reads the first page and the last one. */
void a_unit_at_the_top_of_the_compat32_space_goes_with_its_page()
{
	uml::testing::FlatMemory memory;
	auto *top = memory.add_region(0xfffff000, 0x1000, true, true);
	auto *zero = memory.add_region(0, 0x1000, true, true);
	/* mov eax, 1; jmp 0 */
	const std::uint8_t last[] = {0xb8, 0x01, 0x00, 0x00, 0x00, 0xe9, 0x00, 0x00, 0x00, 0x00};
	std::memcpy(top + 0x1000 - sizeof last, last, sizeof last);
	/* int 0x80 */
	const std::uint8_t first[] = {0xcd, 0x80};
	std::memcpy(zero, first, sizeof first);
	Machine machine{pool(512 * 1024)};
	const auto run = [&] {
		x86_64::CpuState cpu{};
		cpu.execution_mode = x86_64::ExecutionMode::compat32;
		cpu.segment_selectors = {0x2b, 0x23, 0x2b, 0x2b, 0, 0};
		expect(!x86_64::enter_segments(cpu), "compat32 segments");
		cpu.rip = 0x100000000 - sizeof last;
		cpu.rflags = 0x202;
		uml::cpu::InterruptToken interrupt{};
		const auto result = machine.engine.run(cpu, memory, {
			.generation = 1,
			.instruction_budget = 100,
			.execution_context = nullptr,
			.interrupt = &interrupt,
			.orders_stores = false,
		});
		expect(result.execution.reason == uml::cpu::ExitReason::system_call,
			"the unit at the top did not reach its system call");
		return static_cast<std::uint32_t>(cpu.gpr(x86_64::Register::rax));
	};
	std::uint64_t code_sequence = 1;
	machine.engine.apply_changes(1, x86_64::ExecutionMode::compat32,
		{.mapping_sequence = 1, .code_sequence = code_sequence}, false);
	expect(run() == 1, "the unit at the top ran");
	top[0x1000 - sizeof last + 1] = std::byte{2};
	const jit::GuestRange ranges[] = {{0xfffff000, 0x1000}};
	machine.engine.apply_changes(1, x86_64::ExecutionMode::compat32,
		{.mapping_sequence = 1, .code_sequence = ++code_sequence,
			.code_ranges = ranges}, false);
	expect(run() == 2, "a change of the last page left the unit");
}

/* A folder for translated code files, removed with it. */
struct Folder final {
	Folder()
	{
		auto name = (std::filesystem::temp_directory_path() / "uml-pool.XXXXXX").string();
		if (mkdtemp(name.data()) != nullptr)
			path = name;
	}
	~Folder()
	{
		std::error_code ignored;
		if (!path.empty())
			std::filesystem::remove_all(path, ignored);
	}
	Folder(const Folder &) = delete;
	Folder &operator=(const Folder &) = delete;
	std::string path;
};

/* One engine writes a program's units to the files; a second one, whose store
 * holds nothing in memory and whose pool is shorter than the program, places
 * every unit from the files, and again each time the pool gave it up. */
void a_unit_the_pool_gave_up_comes_back_from_the_files()
{
	constexpr unsigned blocks = 512;
	const Folder folder;
	expect(!folder.path.empty(), "no folder for the files");
	jit::TranslatedFilesConfig files;
	files.directory = folder.path;
	arc4random_buf(files.key.data(), files.key.size());
	files.flush_interval = std::chrono::seconds{60};
	files.image = {1, 2, 3, 4};
	Guest guest;
	write_chain(guest, blocks, false);
	/* What the front end translated and the files were handed. */
	const auto translated = [](const jit::TranslatedCodeStore &store) {
		const auto counts = store.files()->counts();
		return counts.appended + counts.known + counts.refused + counts.dropped;
	};
	{
		jit::TranslatedCodeStore store{&files};
		expect(store.files() != nullptr, "the store took no folder");
		if (store.files() == nullptr)
			return;
		store.files()->wait_open();
		auto options = pool(1024 * 1024);
		options.translated_store = &store;
		Machine machine{options};
		const auto result = machine.run(guest.memory, 1);
		expect(result.finished && result.eax == blocks, "the first engine's run");
		expect(translated(store) >= blocks, "the files took too few units");
		store.files()->flush();
	}
	jit::TranslatedCodeStore store{&files};
	expect(store.files() != nullptr, "the next store took no folder");
	if (store.files() == nullptr)
		return;
	store.files()->wait_open();
	auto options = pool(64 * 1024);
	options.translated_store = &store;
	Machine machine{options};
	std::uint64_t placed = 0;
	for (unsigned pass = 0; pass != 3; ++pass) {
		const auto result = machine.run(guest.memory, 1);
		expect(result.finished && result.eax == blocks, "a run from the files");
		const auto placements = machine.engine.diagnostics().translated_code_placements;
		expect(placements >= placed + blocks / 2,
			"pass " + std::to_string(pass) + " placed " +
				std::to_string(placements - placed) + " units from the files");
		placed = placements;
	}
	expect(machine.engine.code_buffer_wraps() != 0, "no segment was given up");
	expect(store.files()->counts().hits >= placed, "a unit came from elsewhere");
	expect(translated(store) == 0, "a unit that the files hold was translated again");
}

/* A unit that the files hold, and that is refused after it has its place as
 * its page changes, leaves that room to the translation that follows: the pool
 * turns as often as when every unit is placed. */
void a_refused_unit_leaves_its_room_in_the_pool()
{
	constexpr unsigned blocks = 512;
	const Folder folder;
	expect(!folder.path.empty(), "no folder for the files");
	jit::TranslatedFilesConfig files;
	files.directory = folder.path;
	arc4random_buf(files.key.data(), files.key.size());
	files.flush_interval = std::chrono::seconds{60};
	files.image = {5, 6, 7, 8};
	Guest guest;
	write_chain(guest, blocks, false);
	struct Turned final {
		std::uint64_t wraps{};
		std::uint64_t placed{};
	};
	/* One run of an engine of its own with a store of its own. */
	const auto run = [&](std::uint32_t bytes, bool moving) {
		Turned turned;
		jit::TranslatedCodeStore store{&files};
		expect(store.files() != nullptr, "the store took no folder");
		if (store.files() == nullptr)
			return turned;
		store.files()->wait_open();
		guest.memory.moving = moving;
		auto options = pool(bytes);
		options.translated_store = &store;
		Machine machine{options};
		const auto result = machine.run(guest.memory, 1);
		expect(result.finished && result.eax == blocks, "a run beside the files");
		turned = {machine.engine.code_buffer_wraps(),
			machine.engine.diagnostics().translated_code_placements};
		store.files()->flush();
		return turned;
	};
	(void)run(1024 * 1024, false);
	const auto placed = run(64 * 1024, false);
	const auto refused = run(64 * 1024, true);
	expect(placed.placed >= blocks / 2 && placed.wraps > 1,
		"the units from the files: " + std::to_string(placed.placed) + " placed, " +
			std::to_string(placed.wraps) + " turns");
	expect(refused.placed == 0, "a unit of a page that changed was placed");
	expect(refused.wraps <= placed.wraps + 1,
		"refused units took room: " + std::to_string(refused.wraps) + " turns against " +
			std::to_string(placed.wraps));
}

void spin(std::uint64_t nanoseconds)
{
	const auto now = [] {
		timespec time{};
		clock_gettime(CLOCK_THREAD_CPUTIME_ID, &time);
		return std::uint64_t(time.tv_sec) * 1'000'000'000 + time.tv_nsec;
	};
	for (const auto end = now() + nanoseconds; now() < end;) {
	}
}

/* The pool takes twice as much each time it places what it takes within a
 * second of the thread's CPU time, and at most its size. */
void the_pool_grows_only_while_it_fills_quickly()
{
	constexpr std::uint32_t size = 4 * 1024 * 1024;
	constexpr std::uint32_t start = 512 * 1024;
	constexpr unsigned blocks = 500;
	Guest guest{0x20000};
	write_chain(guest, blocks, true);
	jit::FexEngineOptions options{.code_pool_bytes = size,
		.code_pool_start_bytes = start, .lookup_l1_entries = 8192};
	{
		/* Each new address space translates the chain again, so the
		 * pool fills once in three passes or more, each pass a part of
		 * a second of CPU time apart. */
		Machine machine{options};
		expect(machine.engine.code_pool_limit_bytes() == 0,
			"a pool before the first dispatch");
		for (unsigned long generation = 1; generation != 9; ++generation) {
			const auto result = machine.run(guest.memory, generation);
			expect(result.finished && result.eax == blocks, "a slow pass");
			spin(600'000'000);
		}
		expect(machine.engine.code_buffer_wraps() != 0,
			"the slow passes did not fill the pool");
		expect(machine.engine.code_pool_limit_bytes() == start,
			"the pool grew while it filled slowly: " +
				std::to_string(machine.engine.code_pool_limit_bytes()));
	}
	Machine machine{options};
	for (unsigned long generation = 1; generation != 40; ++generation) {
		const auto result = machine.run(guest.memory, generation);
		expect(result.finished && result.eax == blocks, "a fast pass");
	}
	const auto limit = machine.engine.code_pool_limit_bytes();
	expect(limit == size, "the pool did not grow to its size: " +
		std::to_string(limit));
}

} // namespace

int main()
{
	spaces_rest_and_wake_with_their_own_code();
	both_store_orders_of_several_processes_are_kept();
	branches_into_a_unit_that_goes_are_undone(8 * 1024 * 1024, 200);
	branches_into_a_unit_that_goes_are_undone(64 * 1024, 1200);
	a_program_longer_than_the_pool_runs_as_a_whole_one(1024 * 1024, true);
	/* Units of about a hundred bytes fill the table of a small pool before
	 * its code. */
	a_program_longer_than_the_pool_runs_as_a_whole_one(128 * 1024, false);
	a_loop_longer_than_the_pool_keeps_part_of_itself();
	a_return_to_a_unit_that_went_translates_it_again();
	a_return_into_rewritten_code_runs_the_new_code();
	what_goes_from_the_pool_leaves_no_trace();
	spaces_rest_while_another_vcpu_registers_code();
	a_space_loses_its_code_while_it_rests();
	a_step_at_a_time_runs_the_same_program();
	a_unit_at_the_top_of_the_compat32_space_goes_with_its_page();
	a_unit_the_pool_gave_up_comes_back_from_the_files();
	a_refused_unit_leaves_its_room_in_the_pool();
	the_pool_grows_only_while_it_fills_quickly();
	if (failures != 0) {
		std::printf("%d failures\n", failures);
		return 1;
	}
	std::puts("x86-64 JIT code pool tests passed");
	return 0;
}
