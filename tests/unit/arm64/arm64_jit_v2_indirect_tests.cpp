// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * The probe of the v2 backend's table of indirect targets
 * (v2_indirect.hpp) as a run sees it: which entry a target maps to, and that
 * the unit's probe and the dispatcher's trainer agree on it. Each row runs
 * the same script on the legacy backend and on v2, and states what v2's own
 * counters say about the run.
 */
#include "arm64_jit_v2_rows.hpp"

#include "cpu/arm64/engine_execution.hpp"
#include "cpu/arm64/jit/v2/v2_indirect.hpp"

#include <algorithm>
#include <csignal>
#include <initializer_list>
#include <memory>
#include <unistd.h>

namespace {

using namespace v2_rows;
namespace v2 = uml::cpu::arm64::jit::v2;

[[nodiscard]] constexpr std::uint32_t add_x0(unsigned immediate) noexcept
{
	return 0x9100'0000U | (immediate << 10U) | 0U;
}

[[nodiscard]] constexpr std::uint32_t branch_register(unsigned rn) noexcept
{
	return 0xd61f'0000U | (rn << 5U);
}

/* A guest address of the code pages. */
[[nodiscard]] constexpr std::uint64_t at(std::uint64_t offset) noexcept
{
	return code_base + offset;
}

/* The words of a program at byte offsets of the code pages. */
struct Image final {
	std::vector<std::uint32_t> words;

	void put(std::uint64_t offset, std::initializer_list<std::uint32_t> list)
	{
		const auto first = static_cast<std::size_t>(offset / 4U);
		if (words.size() < first + list.size())
			words.resize(first + list.size());
		std::copy(list.begin(), list.end(),
			  words.begin() + static_cast<std::ptrdiff_t>(first));
	}
};

[[nodiscard]] JitExecutor make_with()
{
	return JitExecutor{JitExecutorOptions{}, {}};
}

/* What a script step returned. */
struct Step final {
	Event event{};
	std::size_t executed{};
	std::uint64_t x0{};
	std::uint64_t pc{};
	std::uint64_t dispatches{};
	V2Counts counts;
	arm64::CpuState cpu{};
};

/* One run of a program from the state `cpu`, as the engine's loop runs it. */
[[nodiscard]] Step step(JitExecutor &executor, const Machine &machine,
			arm64::CpuState &cpu, std::size_t blocks = 64)
{
	const auto result = run(executor, machine, cpu, blocks);
	Step out;
	out.event = result.event;
	out.executed = result.executed;
	out.x0 = cpu.registers[0];
	out.pc = cpu.pc;
	out.dispatches = result.v2_counts.dispatches;
	out.counts = result.v2_counts;
	out.cpu = cpu;
	return out;
}

void write_mapped32(unsigned long generation, std::uint64_t address,
		    std::uint32_t value)
{
	void *destination = nullptr;
	require(darwin_uml_static_vm_translate(generation, address,
					       DARWIN_UML_STATIC_WRITE,
					       &destination) ==
		DARWIN_UML_STATIC_TRANSLATED);
	std::memcpy(destination, &value, sizeof(value));
}

/* A word of the program rewritten, and the change published. */
void change_code(unsigned long generation, std::uint64_t address,
		 std::uint32_t value)
{
	write_mapped32(generation, address, value);
	darwin_uml_static_vm_invalidate_code(address);
}

/* The entry of a target as the rows' model computes it, written out here
 * rather than taken from the table, so that a change of the function is a
 * change of this row too. */
[[nodiscard]] constexpr std::size_t model_index(std::uint64_t target) noexcept
{
	return ((target ^ (target >> 12U)) >> 2U) & 0xfffU;
}

/* The index folds bits 25:14 of a target into bits 13:2: two targets a
 * multiple of 16 KiB apart, which shared an entry when only bits 13:2 chose
 * it, do not, and a target 4 KiB apart never did. The oracle is the formula
 * itself, spelled out, so that a change to the constants is seen here. */
void the_index_folds_the_bits_above_the_span_of_the_entry()
{
	for (std::uint64_t target = at(0x1000); target < at(0x10'0000);
	     target += 0x1004) {
		require(v2::IndirectTable::index_of(target) == model_index(target));
		require(v2::indirect_index_of(target) == model_index(target));
		require(model_index(target) < v2::indirect_entry_count);
		/* One page and 16 KiB apart: distinct entries. */
		require(model_index(target) != model_index(target + 0x1000));
		require(model_index(target) != model_index(target ^ 0x4000));
		/* The partner that shares the entry: bit 14 and bit 2 both flipped
		 * leave the xor of the two fields as it was. */
		require(model_index(target) == model_index(target ^ 0x4004));
		/* Bits 63:48 never move the index: they are not part of any entry's
		 * target. */
		require(v2::IndirectTable::index_of(target | (0xffffULL << 48U)) ==
			v2::IndirectTable::index_of(target));
	}
	/* Targets that reach every bit of the fold, up to bit 47 (the rows' own
	 * run only to bit 23), and each of them with all of bits 63:48 set. */
	std::uint64_t state = 0x9e37'79b9'7f4a'7c15ULL;
	for (int step = 0; step < 4096; ++step) {
		state = state * 6364136223846793005ULL + 1442695040888963407ULL;
		const auto target = (state >> 16U) & 0x0000'ffff'ffff'fffcULL;
		require(v2::indirect_index_of(target) == model_index(target));
		require(v2::indirect_index_of(target | (0xffffULL << 48U)) ==
			model_index(target));
	}
	for (unsigned bit = 2; bit < 48; ++bit) {
		const auto target = std::uint64_t{1} << bit;
		require(v2::indirect_index_of(target) == model_index(target));
		/* The bits of the fold (25:14) and of the entry's own span (13:2)
		 * move the index; the bits above 25 do not. */
		require((bit <= 25U) == (v2::indirect_index_of(target) != 0));
	}
}

/* A function at `target` that adds `immediate` to x0 and enters the system
 * call that ends the run. */
void put_function(Image &image, std::uint64_t target, unsigned immediate)
{
	image.put(target - code_base, {add_x0(immediate), svc});
}

void require_indirect_function_result(const Step &result, std::uint64_t target,
				      std::uint64_t x0, std::size_t retired = 3)
{
	require(result.event == Event::system_call && result.pc == target + 8U &&
		result.executed == retired && result.x0 == x0,
		"indirect branch did not retire its selected function");
}

/* The program: `br x1`, the target set by the script's step. */
[[nodiscard]] arm64::CpuState jump_to(std::uint64_t target)
{
	arm64::CpuState cpu{};
	cpu.pc = code_base;
	cpu.registers[1] = target;
	return cpu;
}

struct Pair final {
	std::uint64_t first;
	std::uint64_t second;
};

/* Both targets are trained by their first run and entered from the table by
 * the second, whichever order they are run in. The legacy backend's results
 * are the reference. */
void run_pair_twice(Pair pair, unsigned first_add, unsigned second_add,
		    bool both_stay_trained)
{
	Image image;
	image.put(0, {branch_register(1)});
	put_function(image, pair.first, first_add);
	put_function(image, pair.second, second_add);
	const std::uint64_t order[4] = {pair.first, pair.second, pair.first,
					pair.second};
	Step script[4];
	Machine machine{next_generation++, image.words, data_pages, true, 8};
	auto executor = make_with();
	for (int run_index = 0; run_index < 4; ++run_index) {
		auto cpu = jump_to(order[run_index]);
		script[run_index] = step(executor, machine, cpu);
	}
	for (int index = 0; index < 4; ++index) {
		require_indirect_function_result(script[index], order[index],
						 index % 2 == 0 ? first_add : second_add);
	}
	/* The first two runs missed, and each trained its target. */
	require(script[0].counts.indirect_misses == 1 &&
		script[0].counts.indirect_trains == 1);
	require(script[1].counts.indirect_misses == 1 &&
		script[1].counts.indirect_trains == 1);
	for (int run_index = 2; run_index < 4; ++run_index) {
		const auto &again = script[run_index];
		if (both_stay_trained) {
			require(again.counts.indirect_misses == 0 &&
				again.counts.indirect_trains == 0);
			require(again.dispatches == 1);
		} else {
			/* The partner's training displaced the entry: a miss, which
			 * the dispatcher answers with the right unit. */
			require(again.counts.indirect_misses == 1 &&
				again.counts.indirect_trains == 1);
		}
	}
}

/* Targets a page apart, and 16 KiB apart (which the index of bits 13:2
 * alone made one entry), stay trained together. */
void two_targets_a_page_and_sixteen_kib_apart_stay_trained()
{
	const auto first = at(0x1000);
	run_pair_twice({first, first + 0x1000}, 1, 2, true);
	run_pair_twice({first, first + 0x4000}, 1, 2, true);
	run_pair_twice({first + 8, first + 0x4000 + 8}, 4, 8, true);
	require(model_index(first) != model_index(first + 0x4000));
}

/* Two targets that the fold still maps to one entry are a miss each time the
 * other has been trained, never a wrong jump: each run enters its own
 * function. */
void a_fold_collision_is_a_miss_and_never_a_wrong_jump()
{
	const auto first = at(0x1000);
	const auto partner = first ^ 0x4004;
	require(model_index(first) == model_index(partner) && first != partner);
	run_pair_twice({first, partner}, 1, 2, false);
}

void a_valid_indirect_target_trains_separately_when_tbi_changes()
{
	const auto target = at(0x1000);
	Image image;
	image.put(0, {branch_register(1)});
	put_function(image, target, 7);
	Machine machine{next_generation++, image.words, data_pages, true, 2};
	auto executor = make_with();
	for (const bool tbi : {false, true}) {
		for (const bool warm : {false, true}) {
			auto cpu = jump_to(target);
			cpu.tbi_enabled = tbi;
			const auto result = step(executor, machine, cpu);
			require_indirect_function_result(result, target, 7);
			const unsigned expected = warm ? 0 : 1;
			require(result.counts.indirect_misses == expected &&
				result.counts.indirect_trains == expected,
				"indirect entry reused a target from the other TBI mode");
		}
	}
}

void a_trained_target_losing_execute_permission_faults_at_its_pc()
{
	const auto target = at(page);
	Image image;
	image.put(0, {branch_register(1)});
	put_function(image, target, 7);
	Machine machine{next_generation++, image.words, data_pages, true, 2};
	auto executor = make_with();
	for (const bool warm : {false, true}) {
		auto cpu = jump_to(target);
		const auto result = step(executor, machine, cpu);
		require_indirect_function_result(result, target, 7);
		require(result.counts.indirect_misses == (warm ? 0 : 1));
	}
	require(darwin_uml_static_vm_activate(machine.generation()) == 0);
	require(darwin_uml_static_vm_protect(reinterpret_cast<void *>(target),
					     page, PROT_READ | PROT_WRITE) == 0);
	auto cpu = jump_to(target);
	const auto fault = run(executor, machine, cpu);
	require(fault.event == Event::memory_fault && fault.executed == 1 &&
		fault.cpu.pc == target && fault.cpu.registers[0] == 0 &&
		fault.fault_address == target &&
		fault.fault_access == Access::execute,
		"indirect hit ran code after execute permission was removed");
	require(fault.v2_counts.indirect_clears == 1 &&
		fault.v2_counts.indirect_trains == 0);
	require(darwin_uml_static_vm_protect(reinterpret_cast<void *>(target),
					     page, PROT_READ | PROT_WRITE | PROT_EXEC) == 0);
	cpu = jump_to(target);
	const auto restored = step(executor, machine, cpu);
	require_indirect_function_result(restored, target, 7);
	require(restored.counts.indirect_misses == 1 &&
		restored.counts.indirect_trains == 1);
}

/* The unit's probe and the dispatcher's trainer use one index: over many
 * targets, each of which maps wherever the fold sends it (to an entry of its
 * own, or to one of another that was trained after it), the second pass hits
 * exactly the targets whose entry still holds them, as a model of a direct
 * mapped table with the same index says. A probe that indexed another way
 * would miss the entry its target was trained in. The targets are 16 KiB
 * apart in groups (which the index of bits 13:2 alone made one entry) and six
 * of them have a partner the fold still maps to their entry. */
void the_probe_and_the_trainer_agree_on_every_entry()
{
	std::vector<std::uint64_t> target;
	for (unsigned group = 0; group < 12; ++group) {
		const auto base = at(0x1000 + 0x88U * group);
		for (const unsigned step_16k : group < 6 ? std::array{0U, 2U, 3U}
							 : std::array{0U, 1U, 2U})
			target.push_back(base + 0x4000U * step_16k);
		if (group < 6)
			target.push_back(base ^ 0x4004U);
	}
	Image image;
	image.put(0, {branch_register(1)});
	for (const auto each : target)
		put_function(image, each, 1);
	/* The model: the target each entry holds, which a miss trains. */
	std::array<std::size_t, v2::indirect_entry_count> holder{};
	holder.fill(target.size());
	for (std::size_t item = 0; item < target.size(); ++item)
		holder[model_index(target[item])] = item;
	std::vector<bool> expect_hit(target.size());
	std::size_t expected_misses = 0;
	for (std::size_t item = 0; item < target.size(); ++item) {
		auto &entry = holder[model_index(target[item])];
		expect_hit[item] = entry == item;
		expected_misses += expect_hit[item] ? 0U : 1U;
		entry = item;
	}
	/* The twelve targets of the six pairs that the fold does not separate
	 * miss at the second pass, each displacing its partner; the other thirty
	 * hit. */
	require(expected_misses == 12);
	Machine machine{next_generation++, image.words, data_pages, true, 16};
	auto executor = make_with();
	for (const auto each : target) {
		auto cpu = jump_to(each);
		const auto result = step(executor, machine, cpu);
		require_indirect_function_result(result, each, 1);
		require(result.counts.indirect_trains == 1);
	}
	std::size_t misses = 0;
	for (std::size_t item = 0; item < target.size(); ++item) {
		auto cpu = jump_to(target[item]);
		const auto result = step(executor, machine, cpu);
		require_indirect_function_result(result, target[item], 1);
		misses += result.counts.indirect_misses;
		require(result.counts.indirect_misses == (expect_hit[item] ? 0U : 1U));
		require(result.counts.indirect_trains == (expect_hit[item] ? 0U : 1U));
	}
	require(misses == expected_misses);
}

/* ---- branches through a register that no host register holds ------------ */

/* BR, BLR and RET through x<rn>. */
enum class Branch : unsigned { br, blr, ret };

[[nodiscard]] constexpr std::uint32_t branch_word(Branch kind,
						  unsigned rn) noexcept
{
	switch (kind) {
	case Branch::br:
		return 0xd61f'0000U | (rn << 5U);
	case Branch::blr:
		return 0xd63f'0000U | (rn << 5U);
	case Branch::ret:
		return 0xd65f'0000U | (rn << 5U);
	}
	return 0;
}

constexpr std::array<unsigned, 9> frame_registers{18, 23, 24, 25, 26,
						  27, 28, 29, 30};
/* The registers the branch reads from the frame (the virtual ones) and x30,
 * which BLR writes. */
constexpr std::uint32_t mov_x0_x30 = 0xaa1e'03e0U;
constexpr std::uint64_t function_at = 0x1000;

/* The function the branches go to: x0 = x30 (the link register the branch left),
 * then a system call, so that a run shows the link register's value at the
 * target's first instruction. */
void put_probe_function(Image &image, std::uint64_t target)
{
	image.put(target - code_base, {mov_x0_x30, svc});
}

/* N and C set: a probe, hit or miss, leaves the flags the branch found. */
constexpr std::uint32_t seeded_flags = 0xa000'0000U;

[[nodiscard]] arm64::CpuState through(unsigned rn, std::uint64_t target)
{
	arm64::CpuState cpu{};
	cpu.pc = code_base;
	cpu.nzcv = seeded_flags;
	cpu.registers[rn] = target;
	cpu.registers[30] = rn == 30 ? target : 0x7777'0000ULL;
	return cpu;
}

void check_state(const Step &result, arm64::CpuState initial,
		 std::uint64_t x0, std::uint64_t link)
{
	initial.registers[0] = x0;
	initial.registers[30] = link;
	require(result.cpu.registers == initial.registers);
	require(result.cpu.sp == initial.sp && result.cpu.nzcv == initial.nzcv);
}

/* One run of the engine's own loop (`run_translated`), which checks the PC's
 * alignment where the blocks do not. */
[[nodiscard]] uml::cpu::ExecutionResult run_engine(JitExecutor &executor,
						   const Machine &machine,
						   arm64::CpuState &cpu)
{
	StaticGuestMemory memory;
	uml::cpu::ExecutionRequest request{
		.cpu = cpu,
		.memory = memory,
		.translated_memory = &memory,
		.generation = machine.generation(),
		.instruction_budget = 64,
	};
	return arm64::detail::run_translated(executor, request);
}

/* A branch through each register the frame holds, and BLR x30, trains the
 * table when it misses and enters the target from the table when it hits,
 * the same way as one through a host register; the link register BLR writes is
 * the return address on both, and BLR x30 reads x30 before it. */
void a_branch_through_a_frame_register_probes_the_table()
{
	for (const auto kind : {Branch::br, Branch::blr, Branch::ret}) {
		for (const auto rn : frame_registers) {
			/* RET x30 and BR x30 already probed: the row still runs them as
			 * the control that the harness is right. */
			const auto target = at(function_at);
			Image image;
			image.put(0, {branch_word(kind, rn)});
			put_probe_function(image, target);
			Step script[3];
			Machine machine{next_generation++, image.words, data_pages,
					true, 4};
			auto executor = make_with();
			for (int run_index = 0; run_index < 3; ++run_index) {
				auto cpu = through(rn, target);
				script[run_index] = step(executor, machine, cpu);
			}
			/* x0 is the link register the target saw: the old x30 for BR and RET,
			 * the return address for BLR. */
			const auto link = kind == Branch::blr ? at(4)
							      : (rn == 30 ? target : 0x7777'0000ULL);
			for (int run_index = 0; run_index < 3; ++run_index) {
				const auto &result = script[run_index];
				require_indirect_function_result(result, target, link);
				require(result.cpu.registers[30] == link &&
					result.cpu.nzcv == seeded_flags);
				check_state(result, through(rn, target), link, link);
			}
			/* The first run missed and trained, the others hit: the chain is one
			 * dispatch, the table is not asked again. */
			require(script[0].counts.indirect_misses == 1 &&
				script[0].counts.indirect_trains == 1);
			for (int run_index = 1; run_index < 3; ++run_index) {
				require(script[run_index].counts.indirect_misses == 0 &&
					script[run_index].counts.indirect_trains == 0);
				require(script[run_index].dispatches == 1);
			}
		}
	}
}

/* A target no entry may name, through each frame register, BLR x30 included,
 * with the guest's top-byte ignore on and off: a tag in the top byte, a bit of the
 * tag field of the key (the bits that the dispatch's own tag and mode occupy in
 * a key, 48 to 63, each of them), and bits above 47 together. After the
 * table was trained for the clean target in the same mode, the run is the
 * dispatcher's ordinary fetch, the same as the legacy backend's, and runs none
 * of the trained code. */
void a_target_no_entry_may_name_is_the_dispatchers_through_a_frame_register()
{
	std::vector<std::uint64_t> bad;
	bad.push_back(tag);
	for (unsigned bit = 48; bit < 64; ++bit)
		bad.push_back(std::uint64_t{1} << bit);
	bad.push_back(std::uint64_t{0x1ff} << 51U);
	bad.push_back(std::uint64_t{0xffff} << 48U);
	const auto clean = at(function_at);
	for (const bool tbi : {false, true}) {
		for (const auto rn : frame_registers) {
			for (const auto kind : {Branch::br, Branch::blr}) {
				Image image;
				image.put(0, {branch_word(kind, rn)});
				put_probe_function(image, clean);
				for (const auto extra : bad) {
					Step result;
					Machine machine{next_generation++, image.words,
							data_pages, true, 4};
					auto executor = make_with();
					/* The table holds the clean target in this mode. */
					for (int run_index = 0; run_index < 2; ++run_index) {
						auto cpu = through(rn, clean);
						cpu.tbi_enabled = tbi;
						(void)step(executor, machine, cpu);
					}
					auto cpu = through(rn, clean | extra);
					cpu.tbi_enabled = tbi;
					result =
						step(executor, machine, cpu);
					require(result.event == Event::memory_fault);
					require(result.x0 == 0 && result.executed == 1 &&
						result.pc == (clean | extra),
						"a rejected indirect target lost its full PC or branch retirement");
					/* None of it trained the table, and no hit ran. */
					require(result.counts.indirect_trains == 0);
					check_state(result, through(rn, clean | extra), 0,
						    kind == Branch::blr ? at(4) : through(rn, clean | extra).registers[30]);
				}
			}
		}
	}
}

/* A misaligned target never matches the aligned target a unit trained, through
 * each frame register. The branch retires and leaves for the dispatcher with
 * the whole target as the PC (the first return of the block), and the engine's
 * own loop, which checks the PC where the blocks do not, ends the run with the
 * PC alignment fault at that address, as it does for the legacy backend. */
void a_misaligned_target_through_a_frame_register_is_the_dispatchers()
{
	const auto clean = at(function_at);
	for (const auto rn : frame_registers) {
		for (const std::uint64_t offset : {1U, 2U, 3U}) {
			Image image;
			image.put(0, {branch_word(Branch::br, rn)});
			put_probe_function(image, clean);
			Step first;
			uml::cpu::ExecutionResult engine;
			arm64::CpuState after;
			Machine machine{next_generation++, image.words, data_pages,
					true, 4};
			auto executor = make_with();
			for (int run_index = 0; run_index < 2; ++run_index) {
				auto cpu = through(rn, clean);
				(void)step(executor, machine, cpu);
			}
			auto cpu = through(rn, clean + offset);
			first = step(executor, machine, cpu, 1);
			after = through(rn, clean + offset);
			engine = run_engine(executor, machine, after);
			check_state(first, through(rn, clean + offset), 0,
				    through(rn, clean + offset).registers[30]);
			require(first.event == Event::continued &&
				first.executed == 1 && first.pc == clean + offset &&
				first.x0 == 0 && first.counts.indirect_trains == 0);
			{
				require(engine.reason ==
					uml::cpu::ExitReason::pc_alignment);
				require(engine.retired_instructions == 1);
				require(engine.fault.address == clean + offset);
				require(engine.fault.access ==
					uml::memory::MemoryAccess::execute);
				require(after.pc == clean + offset &&
					after.registers[0] == 0 &&
					after.nzcv == seeded_flags);
			}
			require(after.registers == through(rn, clean + offset).registers);
		}
	}
}

/* BLR x30 keeps the old x30 as the target on a hit and on a miss: the branch
 * goes to what x30 held, and x30 holds the return address when the target
 * runs. */
void blr_x30_goes_to_the_old_x30_and_leaves_the_return_address()
{
	const auto target = at(function_at);
	Image image;
	image.put(0, {add_x0(4), branch_word(Branch::blr, 30)});
	put_probe_function(image, target);
	Step script[2];
	Machine machine{next_generation++, image.words, data_pages, true, 4};
	auto executor = make_with();
	for (int run_index = 0; run_index < 2; ++run_index) {
		auto cpu = through(30, target);
		script[run_index] =
			step(executor, machine, cpu);
	}
	for (int run_index = 0; run_index < 2; ++run_index) {
		check_state(script[run_index], through(30, target), at(8), at(8));
		/* x0 was 4 before the branch, then the target moved x30 into it. */
		require_indirect_function_result(script[run_index], target, at(8), 4);
		require(script[run_index].cpu.registers[30] == at(8));
	}
	require(script[0].counts.indirect_misses == 1);
	require(script[1].counts.indirect_misses == 0 &&
		script[1].dispatches == 1);
}

/* The unit a frame register's branch trained for is retired by a change to its
 * code: the next branch to it misses, and runs the new code, not the old unit. */
void a_retired_target_is_not_entered_from_a_frame_register_branch()
{
	const auto target = at(function_at);
	for (const auto rn : {unsigned{18}, unsigned{24}, unsigned{29}, unsigned{30}}) {
		Image image;
		image.put(0, {rn == 30 ? branch_word(Branch::blr, rn)
				       : branch_word(Branch::br, rn)});
		image.put(function_at, {add_x0(1), svc});
		Step script[4];
		Machine machine{next_generation++, image.words, data_pages, true,
				4};
		auto executor = make_with();
		for (int run_index = 0; run_index < 2; ++run_index) {
			auto cpu = through(rn, target);
			script[run_index] = step(executor, machine, cpu);
		}
		change_code(machine.generation(), target, add_x0(8));
		for (int run_index = 2; run_index < 4; ++run_index) {
			auto cpu = through(rn, target);
			script[run_index] = step(executor, machine, cpu);
		}
		for (int run_index = 0; run_index < 4; ++run_index) {
			require_indirect_function_result(script[run_index], target,
							 run_index < 2 ? 1 : 8);
		}
		/* The hit before the change, and after it a miss that trained the
		 * rewritten unit, which the next run hit. */
		require(script[1].counts.indirect_misses == 0);
		require(script[2].counts.units_retired == 1 &&
			script[2].counts.indirect_clears == 1 &&
			script[2].counts.indirect_misses == 1 &&
			script[2].counts.indirect_trains == 1);
		require(script[3].counts.indirect_misses == 0);
	}
}

/* An entry that one address space trained is not one in another, whichever
 * register the branch reads: the second space's code runs. */
void a_frame_register_branch_does_not_hit_an_entry_of_another_address_space()
{
	const auto target = at(function_at);
	for (const auto rn : {unsigned{23}, unsigned{26}, unsigned{30}}) {
		Image first;
		first.put(0, {rn == 30 ? branch_word(Branch::blr, rn)
				       : branch_word(Branch::br, rn)});
		first.put(function_at, {add_x0(2), svc});
		Image second = first;
		second.put(function_at, {add_x0(6), svc});
		Step script[3];
		Machine one{next_generation++, first.words, data_pages, true, 4};
		Machine other{next_generation++, second.words, data_pages, true,
			      4};
		auto executor = make_with();
		for (int run_index = 0; run_index < 2; ++run_index) {
			auto cpu = through(rn, target);
			script[run_index] = step(executor, one, cpu);
		}
		auto cpu = through(rn, target);
		script[2] = step(executor, other, cpu);
		for (int run_index = 0; run_index < 3; ++run_index) {
			require_indirect_function_result(script[run_index], target,
							 run_index < 2 ? 2 : 6);
		}
		require(script[1].counts.indirect_misses == 0);
		require(script[2].counts.indirect_misses == 1 &&
			script[2].counts.indirect_trains == 1);
	}
}

} // namespace

int main(int argc, char **argv)
{
	const uml::testing::RuntimeTestRoute runtime_route;
	require(arm64::set_jit_cache_budget(256U * 1024U * 1024U, 2));
	require(jit_available() == 1);
	if (argc > 1)
		only_row = argv[1];
	std::signal(SIGABRT, &report_row);
	ROW(the_index_folds_the_bits_above_the_span_of_the_entry);
	ROW(two_targets_a_page_and_sixteen_kib_apart_stay_trained);
	ROW(a_fold_collision_is_a_miss_and_never_a_wrong_jump);
	ROW(a_valid_indirect_target_trains_separately_when_tbi_changes);
	ROW(a_trained_target_losing_execute_permission_faults_at_its_pc);
	ROW(the_probe_and_the_trainer_agree_on_every_entry);
	ROW(a_branch_through_a_frame_register_probes_the_table);
	ROW(a_target_no_entry_may_name_is_the_dispatchers_through_a_frame_register);
	ROW(a_misaligned_target_through_a_frame_register_is_the_dispatchers);
	ROW(blr_x30_goes_to_the_old_x30_and_leaves_the_return_address);
	ROW(a_retired_target_is_not_entered_from_a_frame_register_branch);
	ROW(a_frame_register_branch_does_not_hit_an_entry_of_another_address_space);
	if (rows_run == 0) {
		std::fprintf(stderr, "no row matches \"%s\"\n", only_row);
		return 1;
	}
	return 0;
}
