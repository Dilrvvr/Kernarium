// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * A guest flushes a range of a code buffer with a loop of IC IVAU, add,
 * compare and branch. After the IC IVAU the engine publishes further pages of
 * the range at once and moves the address register on, and the loop's own
 * instructions finish it. Every row runs the loop on each engine and holds its
 * registers, flags, PC and exit against the same loop run one instruction at a
 * time, which is never fused, and counts the publications of both.
 *
 * The rows: both forms of the add; one line before the limit; steps that
 * cross page edges; a range longer than one call publishes; a page nothing
 * maps in the middle; a run that ends right after the fused turns; loops that
 * differ from it in one word; steps and addresses it leaves alone; and the
 * stepping guest itself.
 */
#include "arm64_cross_generation_test_support.hpp"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string_view>
#include <vector>

namespace {

using namespace uml::testing::cross;
using uml::testing::require;

constexpr std::uint64_t data_base = 0x5200'0000U;
constexpr std::uint64_t data_pages = 16;

constexpr std::uint32_t ic_ivau_x0 = 0xd50b'7520U;
constexpr std::uint32_t ic_ivau_x3 = 0xd50b'7523U;
constexpr std::uint32_t add_x0_64 = 0x9101'0000U;
constexpr std::uint32_t add_x0_x2 = 0x8b02'0000U;
constexpr std::uint32_t cmp_x0_x1 = 0xeb01'001fU;
constexpr std::uint32_t branch_lower = 0x54ff'ffa3U;	 // b.lo .-12
constexpr std::uint32_t branch_lower_4 = 0x54ff'ff83U; // b.lo .-16
constexpr std::uint32_t nop = 0xd503'201fU;

int failures;

struct Loop final {
	std::vector<std::uint32_t> words;
	std::uint64_t start{};
	std::uint64_t limit{};
	std::uint64_t x2{};
	std::uint64_t x3{};
	bool top_byte_ignored{};
};

Loop loop_of(std::uint32_t add, std::uint64_t start, std::uint64_t limit,
	std::uint64_t step = 0)
{
	return {.words = {ic_ivau_x0, add, cmp_x0_x1, branch_lower, svc0},
		.start = start, .limit = limit, .x2 = step};
}

/* A generation with the program and a data range, one page of which may be
 * missing. */
class Guest final {
public:
	Guest(unsigned long generation, const Loop &loop,
		std::uint64_t hole = data_pages)
		: generation_{generation}, hole_{hole}
	{
		require(darwin_uml_static_vm_activate(generation_) == 0);
		code_.put(0, std::as_bytes(std::span{loop.words}));
		code_map_ = std::make_unique<Map>(generation_, shared_base,
			code_.descriptor(), PROT_READ | PROT_EXEC, true);
		for (std::uint64_t index = 0; index < data_pages; ++index)
			if (index != hole_)
				map_data(index);
	}
	~Guest()
	{
		code_map_.reset();
		require(darwin_uml_static_vm_destroy(generation_) == 0);
	}
	Guest(const Guest &) = delete;
	Guest &operator=(const Guest &) = delete;

	void map_hole() { map_data(hole_); }
	[[nodiscard]] unsigned long generation() const { return generation_; }
	[[nodiscard]] std::uint64_t publications() const
	{
		return darwin_uml_static_vm_sequences(generation_).code_changes;
	}

private:
	void map_data(std::uint64_t index)
	{
		require(darwin_uml_static_vm_map_generation(generation_,
			reinterpret_cast<void *>(data_base + index * page),
			data_.descriptor(), index * page, page,
			PROT_READ | PROT_WRITE, 0, 1) == 0);
	}

	unsigned long generation_;
	std::uint64_t hole_;
	uml::testing::ScratchBacking code_{"uml-icloop-code.XXXXXX", page};
	uml::testing::ScratchBacking data_{
		"uml-icloop-data.XXXXXX", data_pages * page};
	std::unique_ptr<Map> code_map_;
};

arm64::CpuState state_of(const Loop &loop)
{
	arm64::CpuState cpu{};
	cpu.pc = shared_base;
	cpu.registers[0] = loop.start;
	cpu.registers[1] = loop.limit;
	cpu.registers[2] = loop.x2;
	cpu.registers[3] = loop.x3;
	cpu.tbi_enabled = loop.top_byte_ignored;
	return cpu;
}

/* One instruction of the guest, which publishes at an IC IVAU and moves
 * nothing. */
uml::cpu::ExecutionResult step(uml::cpu::CpuEngine &engine,
	uml::memory::StaticGuestMemory &memory, unsigned long generation,
	arm64::CpuState &cpu)
{
	memory.prepare(generation,
		darwin_uml_static_vm_sequences(generation).mapping_changes);
	uml::cpu::ExecutionRequest request{
		.cpu = cpu,
		.memory = memory,
		.translated_memory = &memory,
		.generation = generation,
		.instruction_budget = 1,
	};
	request.single_step = true;
	return engine.run(request);
}

/* The same guest one instruction at a time, which is never fused. */
uml::cpu::ExecutionResult step_to_the_exit(uml::cpu::CpuEngine &engine,
	uml::memory::StaticGuestMemory &memory, unsigned long generation,
	arm64::CpuState &cpu)
{
	uml::cpu::ExecutionResult result{};
	for (int steps = 0; steps < 20000; ++steps) {
		result = step(engine, memory, generation, cpu);
		if (result.reason != uml::cpu::ExitReason::single_step &&
		    result.reason != uml::cpu::ExitReason::interrupt)
			break;
	}
	return result;
}

void expect(bool condition, const char *engine, const char *row,
	const char *what)
{
	if (condition)
		return;
	++failures;
	std::printf("%s %s: %s\n", engine, row, what);
}

bool same_outcome(const uml::cpu::ExecutionResult &first,
	const arm64::CpuState &first_cpu,
	const uml::cpu::ExecutionResult &second,
	const arm64::CpuState &second_cpu)
{
	return first.reason == second.reason && first_cpu.pc == second_cpu.pc &&
		first_cpu.nzcv == second_cpu.nzcv &&
		first_cpu.registers == second_cpu.registers &&
		(first.reason != uml::cpu::ExitReason::memory_fault ||
		 (first.fault.address == second.fault.address &&
		  first.fault.access == second.fault.access));
}

/* Runs `loop` stepped and then at speed, each in a generation of its own, and
 * expects `published` publications of the fused run, or as many as the
 * stepped run made when `published` is zero: a loop that is left alone. */
void row(uml::cpu::EngineKind kind, unsigned long &next, const char *name,
	const Loop &loop, std::uint64_t published, std::uint64_t stepped = 0)
{
	const char *engine_label = engine_name(kind);
	auto engine = uml::cpu::make_cpu_engine(kind);
	require(engine != nullptr);

	auto reference_cpu = state_of(loop);
	uml::cpu::ExecutionResult reference{};
	std::uint64_t reference_published = 0;
	{
		const Guest guest{next++, loop};
		auto memory = std::make_unique<uml::memory::StaticGuestMemory>();
		const auto before = guest.publications();
		reference = step_to_the_exit(
			*engine, *memory, guest.generation(), reference_cpu);
		reference_published = guest.publications() - before;
	}
	expect(reference.reason == uml::cpu::ExitReason::system_call,
		engine_label, name, "the stepped loop did not finish");
	expect(stepped == 0 || reference_published == stepped, engine_label,
		name, "a stepped loop did not publish at every IC IVAU");

	auto cpu = state_of(loop);
	const Guest guest{next++, loop};
	const auto before = guest.publications();
	const auto result = run(*engine, guest.generation(), cpu);
	const auto count = guest.publications() - before;
	expect(same_outcome(result, cpu, reference, reference_cpu),
		engine_label, name,
		"the registers, flags or exit differ from the stepped loop's");
	const auto wanted = published == 0 ? reference_published : published;
	if (count != wanted)
		std::printf("  %llu publications, expected %llu\n",
			static_cast<unsigned long long>(count),
			static_cast<unsigned long long>(wanted));
	expect(count == wanted, engine_label, name,
		"the publications are not the expected ones");
}

/* A page nothing maps in the middle of the range: the loop faults at its own
 * IC IVAU at the first line of that page, and goes on once it is mapped. */
void unmapped_page(uml::cpu::EngineKind kind, unsigned long &next)
{
	const char *engine_label = engine_name(kind);
	const auto loop = loop_of(
		add_x0_64, data_base + 32, data_base + 7 * page);
	auto engine = uml::cpu::make_cpu_engine(kind);
	require(engine != nullptr);

	auto reference_cpu = state_of(loop);
	auto cpu = state_of(loop);
	Guest reference_guest{next++, loop, 4};
	Guest guest{next++, loop, 4};
	auto reference_memory =
		std::make_unique<uml::memory::StaticGuestMemory>();
	auto reference = step_to_the_exit(*engine, *reference_memory,
		reference_guest.generation(), reference_cpu);
	const auto before = guest.publications();
	auto result = run(*engine, guest.generation(), cpu);
	expect(result.reason == uml::cpu::ExitReason::memory_fault &&
		result.fault.address == data_base + 4 * page + 32 &&
		result.fault.access == uml::memory::MemoryAccess::read &&
		cpu.pc == shared_base &&
		cpu.registers[0] == result.fault.address,
		engine_label, "hole", "the fault is not the loop's IC IVAU's");
	expect(same_outcome(result, cpu, reference, reference_cpu),
		engine_label, "hole",
		"the fault differs from the stepped loop's");
	/* A synchronization publishes its page whether or not anything is
	 * mapped there, so the page of the hole is published twice: by the call
	 * that found it unmapped and by the guest's own IC IVAU. */
	expect(guest.publications() - before == 4 + 2, engine_label, "hole",
		"the pages before the hole were not published once each");

	reference_guest.map_hole();
	guest.map_hole();
	reference = step_to_the_exit(*engine, *reference_memory,
		reference_guest.generation(), reference_cpu);
	result = run(*engine, guest.generation(), cpu);
	expect(result.reason == uml::cpu::ExitReason::system_call &&
		same_outcome(result, cpu, reference, reference_cpu),
		engine_label, "hole", "the loop did not go on once mapped");
	expect(guest.publications() - before == 4 + 2 + 3, engine_label, "hole",
		"the pages after the hole were not published once each");
}

/* A run that ends right after the fused turns leaves the guest at the add,
 * with the registers and flags the stepped loop has there, whatever the flags
 * were before the loop. */
void stopped_after_the_fused_turns(
	uml::cpu::EngineKind kind, unsigned long &next)
{
	const char *engine_label = engine_name(kind);
	const auto loop =
		loop_of(add_x0_64, data_base + 16, data_base + 3 * page);
	auto engine = uml::cpu::make_cpu_engine(kind);
	require(engine != nullptr);
	auto cpu = state_of(loop);
	cpu.nzcv = 0x6000'0000U;
	auto reference_cpu = cpu;

	const Guest guest{next++, loop};
	auto memory = std::make_unique<uml::memory::StaticGuestMemory>();
	memory->prepare(guest.generation(),
		darwin_uml_static_vm_sequences(guest.generation())
			.mapping_changes);
	uml::cpu::ExecutionRequest request{
		.cpu = cpu,
		.memory = *memory,
		.translated_memory = memory.get(),
		.generation = guest.generation(),
		.instruction_budget = 1,
	};
	const auto result = engine->run(request);
	expect(result.reason == uml::cpu::ExitReason::instruction_budget &&
		cpu.pc == shared_base + 4 && cpu.registers[0] > loop.start,
		engine_label, "a stop", "the run did not end after the turns");

	const Guest reference_guest{next++, loop};
	auto reference_memory =
		std::make_unique<uml::memory::StaticGuestMemory>();
	for (int steps = 0; steps < 20000; ++steps) {
		if (reference_cpu.pc == cpu.pc &&
		    reference_cpu.registers[0] == cpu.registers[0])
			break;
		(void)step(*engine, *reference_memory,
			reference_guest.generation(), reference_cpu);
	}
	expect(reference_cpu.pc == cpu.pc &&
		reference_cpu.registers == cpu.registers &&
		reference_cpu.nzcv == cpu.nzcv,
		engine_label, "a stop",
		"the registers or flags are not the stepped loop's there");
}

void rows(uml::cpu::EngineKind kind, unsigned long &next)
{
	const auto start = data_base + 16;
	const auto ten = data_base + 10 * page + 100;
	/* The loop: one publication a page. */
	row(kind, next, "immediate", loop_of(add_x0_64, start, ten), 11,
		(ten - start + 63) / 64);
	row(kind, next, "register", loop_of(add_x0_x2, start, ten, 64), 11);
	row(kind, next, "last line",
		loop_of(add_x0_64, data_base + page + 7, data_base + page + 8),
		1);
	row(kind, next, "a page a line",
		loop_of(add_x0_x2, data_base + 8, data_base + 5 * page + 9,
			page),
		6);
	row(kind, next, "lines across edges",
		loop_of(add_x0_x2, data_base + 8, data_base + 30000, 3000), 7);
	row(kind, next, "a long range",
		loop_of(add_x0_64, data_base, data_base + 14 * page), 14);
	row(kind, next, "a limit on a page",
		loop_of(add_x0_64, data_base + 64, data_base + 3 * page), 3);
	unmapped_page(kind, next);
	stopped_after_the_fused_turns(kind, next);

	/* Words that are not the loop's: the stepped count. */
	const auto two = start + 2 * page + 200;
	const auto short_loop = loop_of(add_x0_64, start, two);
	auto near = short_loop;
	near.words[1] = 0x9141'0000U; // add x0, x0, #64, lsl #12
	row(kind, next, "shifted immediate", near, 0);
	near = loop_of(add_x0_x2, start, two, 32);
	near.words[1] = 0x8b02'0400U; // add x0, x0, x2, lsl #1
	row(kind, next, "shifted register", near, 0);
	near = short_loop;
	near.words[1] = 0x1101'0000U; // add w0, w0, #64
	row(kind, next, "32-bit add", near, 0);
	near = short_loop;
	near.words[2] = 0x6b01'001fU; // cmp w0, w1
	row(kind, next, "32-bit compare", near, 0);
	near = short_loop;
	near.words[2] = 0xeb00'003fU; // cmp x1, x0
	row(kind, next, "compare the other way", near, 0);
	near = short_loop;
	near.words[2] = 0xeb01'0004U; // subs x4, x0, x1
	row(kind, next, "compare that keeps its result", near, 0);
	near = short_loop;
	near.words[3] = 0x54ff'ffa9U; // b.ls .-12
	row(kind, next, "another condition", near, 0);
	near = short_loop;
	near.words = {nop, ic_ivau_x0, add_x0_64, cmp_x0_x1, branch_lower_4,
		svc0};
	row(kind, next, "another target", near, 0);
	near = short_loop;
	near.words[0] = ic_ivau_x3;
	near.x3 = data_base + 15 * page;
	row(kind, next, "another register", near, 0);
	near = loop_of(add_x0_x2, start, data_base + 12 * page, 2 * page);
	row(kind, next, "a step past a page", near, 0);
	near = short_loop;
	near.start |= std::uint64_t{0x5a} << 56;
	near.limit |= std::uint64_t{0x5a} << 56;
	near.top_byte_ignored = true;
	row(kind, next, "a top byte", near, 0);
}

} // namespace

int main(int argc, char **argv)
{
	const uml::testing::RuntimeTestRoute runtime_route;
	unsigned long generation = 0x6d00;
	for_each_engine(argc > 1 ? argv[1] : "",
		[&](uml::cpu::EngineKind kind) { rows(kind, generation); });
	std::printf("arm64-code-synchronize-loop: %d failure(s)\n", failures);
	return failures == 0 ? 0 : 1;
}
