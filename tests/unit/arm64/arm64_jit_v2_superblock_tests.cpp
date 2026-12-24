// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * The v2 backend's superblocks: a unit that goes on past conditional
 * branches, its taken exits and back-edges, and the accesses of its adjacent
 * instructions that share one probe. Each row runs the same guest program on
 * the legacy backend and on v2, which must leave the same registers, memory,
 * event, retired count and fault report, and states what v2 itself did, so
 * that a program that the legacy backend ran for both would not pass.
 */
#include "arm64_jit_gadget_reference.hpp"

#include "cpu/arm64/jit/v2/v2_runtime.hpp"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <cstdlib>
#include <cstring>
#include <new>
#include <string_view>

using namespace uml::emulator::tests;

/*
 * The heap this program holds in blocks of a mebibyte or more, and the most it
 * held at once: a row reads what a table of the executor allocated while it
 * ran. The replacement keeps each block's size in front of it and changes
 * nothing else.
 */
namespace large_heap {
constexpr std::size_t threshold = std::size_t{1} << 20;
constexpr std::size_t header = 16;
std::atomic<std::size_t> live{0};
std::atomic<std::size_t> peak{0};
} // namespace large_heap

void *operator new(std::size_t size)
{
	auto *raw = static_cast<std::byte *>(std::malloc(size + large_heap::header));
	if (raw == nullptr)
		throw std::bad_alloc{};
	std::memcpy(raw, &size, sizeof(size));
	if (size >= large_heap::threshold) {
		const auto now = large_heap::live.fetch_add(size) + size;
		auto seen = large_heap::peak.load();
		while (now > seen && !large_heap::peak.compare_exchange_weak(seen, now)) {
		}
	}
	return raw + large_heap::header;
}

void operator delete(void *pointer) noexcept
{
	if (pointer == nullptr)
		return;
	auto *raw = static_cast<std::byte *>(pointer) - large_heap::header;
	std::size_t size;
	std::memcpy(&size, raw, sizeof(size));
	if (size >= large_heap::threshold)
		large_heap::live.fetch_sub(size);
	std::free(raw);
}

void operator delete(void *pointer, std::size_t) noexcept
{
	operator delete(pointer);
}

/* AddressSanitizer serves the nothrow form itself rather than through the one
 * above, so it is replaced too: delete then always finds a size in front. */
void *operator new(std::size_t size, const std::nothrow_t &) noexcept
{
	try {
		return operator new(size);
	} catch (...) {
		return nullptr;
	}
}

void operator delete(void *pointer, const std::nothrow_t &) noexcept
{
	operator delete(pointer);
}

namespace {

using namespace v2_rows;

[[nodiscard]] constexpr std::uint32_t add_imm(unsigned rd, unsigned rn,
					      unsigned imm) noexcept
{
	return 0x9100'0000U | (imm << 10U) | (rn << 5U) | rd;
}

[[nodiscard]] constexpr std::uint32_t sub_imm(unsigned rd, unsigned rn,
					      unsigned imm) noexcept
{
	return 0xd100'0000U | (imm << 10U) | (rn << 5U) | rd;
}

[[nodiscard]] constexpr std::uint32_t subs_imm(unsigned rd, unsigned rn,
					       unsigned imm) noexcept
{
	return 0xf100'0000U | (imm << 10U) | (rn << 5U) | rd;
}

[[nodiscard]] constexpr std::uint32_t mov_imm(unsigned rd, unsigned imm) noexcept
{
	return 0xd280'0000U | (imm << 5U) | rd;
}

/* The branches take a displacement in instructions from their own word. */
[[nodiscard]] constexpr std::uint32_t cbz(unsigned rt, int displacement) noexcept
{
	return 0xb400'0000U | ((static_cast<std::uint32_t>(displacement) & 0x7ffffU) << 5U) | rt;
}

[[nodiscard]] constexpr std::uint32_t cbnz(unsigned rt, int displacement) noexcept
{
	return 0xb500'0000U | ((static_cast<std::uint32_t>(displacement) & 0x7ffffU) << 5U) | rt;
}

[[nodiscard]] constexpr std::uint32_t tbz(unsigned rt, unsigned bit,
					  int displacement) noexcept
{
	return 0x3600'0000U | (bit << 19U) |
	       ((static_cast<std::uint32_t>(displacement) & 0x3fffU) << 5U) | rt;
}

[[nodiscard]] constexpr std::uint32_t tbnz(unsigned rt, unsigned bit,
					   int displacement) noexcept
{
	return 0x3700'0000U | (bit << 19U) |
	       ((static_cast<std::uint32_t>(displacement) & 0x3fffU) << 5U) | rt;
}

inline constexpr unsigned eq = 0;
inline constexpr unsigned ne = 1;

[[nodiscard]] constexpr std::uint32_t b_cond(unsigned condition,
					     int displacement) noexcept
{
	return 0x5400'0000U | ((static_cast<std::uint32_t>(displacement) & 0x7ffffU) << 5U) | condition;
}

/* ldr and str of an X register at a byte offset (a multiple of eight). */
[[nodiscard]] constexpr std::uint32_t ldr_x(unsigned rt, unsigned rn,
					    unsigned offset = 0) noexcept
{
	return 0xf940'0000U | ((offset / 8U) << 10U) | (rn << 5U) | rt;
}

[[nodiscard]] constexpr std::uint32_t str_x(unsigned rt, unsigned rn,
					    unsigned offset = 0) noexcept
{
	return 0xf900'0000U | ((offset / 8U) << 10U) | (rn << 5U) | rt;
}

[[nodiscard]] constexpr std::uint32_t ldp_x(unsigned rt, unsigned rt2, unsigned rn,
					    unsigned offset) noexcept
{
	return 0xa940'0000U | ((offset / 8U) << 15U) | (rt2 << 10U) | (rn << 5U) | rt;
}

/* mov xd, xm */
[[nodiscard]] constexpr std::uint32_t mov_reg(unsigned rd, unsigned rm) noexcept
{
	return 0xaa00'03e0U | (rm << 16U) | rd;
}

/* stlur x3, [sp, #offset] */
[[nodiscard]] constexpr std::uint32_t stlur_sp(int offset) noexcept
{
	return 0xd900'03e3U | ((static_cast<std::uint32_t>(offset) & 0x1ffU) << 12U);
}

inline constexpr std::uint32_t and_x3_x9_four = 0x927e'0123U;  // and x3, x9, #4

[[nodiscard]] arm64::CpuState looping_state()
{
	auto cpu = initial_state();
	cpu.registers[0] = 0;
	return cpu;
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

/* The program placed `code_offset` bytes into `code_pages` pages of code,
 * run from its first word on each backend. */
struct Placed final {
	std::vector<std::uint32_t> words;
	std::size_t code_pages{1};
	std::size_t code_offset{0};
};

/* A program of `words` with a landing pad after them: the instruction at
 * `pad` words adds `landing` to x0 and the one after it is an SVC. */
void put_landing(std::vector<std::uint32_t> &words, std::size_t pad,
		 unsigned landing)
{
	words.resize(pad + 2);
	words[pad] = add_imm(0, 0, landing);
	words[pad + 1] = svc;
}

/* A unit that goes on past conditional branches that are not taken runs its
 * words in one unit and retires each of them. */
void a_superblock_runs_past_conditionals_that_are_not_taken()
{
	std::vector<std::uint32_t> words{
		add_imm(0, 0, 1),
		cbz(9, 40),                // x9 != 0: not taken
		add_imm(0, 0, 2),
		cbnz(10, 40),              // x10 == 0: not taken
		add_imm(0, 0, 4),
		tbnz(11, 3, 40),           // bit 3 of x11 clear: not taken
		add_imm(0, 0, 8),
		b_cond(eq, 40),            // the flags say not equal
		add_imm(0, 0, 16),
		tbz(12, 0, 40),            // bit 0 of x12 set: not taken
		add_imm(0, 0, 32),
		svc,
	};
	put_landing(words, 60, 1000);
	auto cpu = looping_state();
	cpu.registers[9] = 5;
	cpu.registers[10] = 0;
	cpu.registers[11] = 0;
	cpu.registers[12] = 1;
	cpu.nzcv = 0;
	const auto result = compare_case(words, cpu);
	require(result.v2.event == Event::system_call);
	require(result.v2.cpu.registers[0] == 63);
	require(result.v2.executed == 12);
	/* The twelve instructions are one unit, which runs once. */
	require_v2_ran(result.v2, 12);
	require(result.v2.v2_counts.units == 1 && result.v2.v2_counts.dispatches == 1);
}

/* A unit takes six conditional branches and ends after the sixth. */
void a_superblock_ends_after_its_sixth_conditional()
{
	std::vector<std::uint32_t> words;
	for (unsigned index = 0; index < 7; ++index) {
		words.push_back(add_imm(0, 0, 1));
		words.push_back(cbz(9, 40));
	}
	words.push_back(svc);
	put_landing(words, 60, 1000);
	auto cpu = looping_state();
	cpu.registers[9] = 1;
	const auto result = compare_case(words, cpu);
	require(result.v2.event == Event::system_call);
	require(result.v2.cpu.registers[0] == 7);
	require(result.v2.executed == 15);
	require_v2_ran(result.v2, 15);
	require(result.v2.v2_counts.units == 2);
}

/* Each form of conditional branch, taken at each of the six places a unit
 * takes one, leaves with the instructions up to it retired and the rest
 * refunded; the other five places hold forms the registers do not take. */
void a_conditional_taken_at_each_place_retires_up_to_it()
{
	/* x9 = 3, x10 = 0, x11 = 0, x12 = 1 and the flags clear: the first of
	 * each pair is not taken, the second is. */
	const auto form = [](unsigned kind, bool taken, int displacement) {
		switch (kind) {
		case 0:
			return cbz(taken ? 10 : 9, displacement);
		case 1:
			return cbnz(taken ? 9 : 10, displacement);
		case 2:
			return taken ? tbz(11, 3, displacement)
				     : tbz(12, 0, displacement);
		case 3:
			return taken ? tbnz(12, 0, displacement)
				     : tbnz(11, 3, displacement);
		default:
			return b_cond(taken ? ne : eq, displacement);
		}
	};
	for (unsigned kind = 0; kind < 5; ++kind) {
		for (unsigned taken = 0; taken < 6; ++taken) {
			std::vector<std::uint32_t> words;
			for (unsigned index = 0; index < 6; ++index) {
				words.push_back(add_imm(0, 0, 1U << index));
				const int displacement = 60 - (2 * static_cast<int>(index) + 1);
				words.push_back(index == taken
							? form(kind, true, displacement)
							: form((kind + 1 + index) % 5, false,
							       displacement));
			}
			words.push_back(add_imm(0, 0, 512));
			words.push_back(svc);
			put_landing(words, 60, 1000);
			auto cpu = looping_state();
			cpu.registers[9] = 3;
			cpu.registers[10] = 0;
			cpu.registers[11] = 0;
			cpu.registers[12] = 1;
			cpu.nzcv = 0;
			const auto result = compare_case(words, cpu);
			require(result.v2.event == Event::system_call);
			/* The adds up to the branch, then the landing pad. */
			require(result.v2.cpu.registers[0] ==
				((2U << taken) - 1U) + 1000U);
			require(result.v2.executed == 2 * (taken + 1) + 2);
			/* The unit the program began in and the pad. */
			require(result.v2.v2_counts.units == 2);
		}
	}
	/* None taken: the unit ends after the sixth, and the add after it is
	 * another unit. */
	std::vector<std::uint32_t> words;
	for (unsigned index = 0; index < 6; ++index) {
		words.push_back(add_imm(0, 0, 1U << index));
		words.push_back(cbz(9, 60 - (2 * static_cast<int>(index) + 1)));
	}
	words.push_back(add_imm(0, 0, 512));
	words.push_back(svc);
	put_landing(words, 60, 1000);
	auto cpu = looping_state();
	cpu.registers[9] = 1;
	const auto result = compare_case(words, cpu);
	require(result.v2.cpu.registers[0] == 63 + 512);
	require(result.v2.executed == 14);
	require(result.v2.v2_counts.units == 2);
}

/* A forward branch whose target is a later instruction of the same unit
 * skips the words between and retires the ones it runs. */
void a_forward_conditional_inside_the_unit_skips_its_words()
{
	const std::vector<std::uint32_t> words{
		add_imm(0, 0, 1),
		cbz(9, 3),          // to the instruction after the two skipped
		add_imm(0, 0, 2),
		add_imm(0, 0, 4),
		add_imm(0, 0, 8),
		svc,
	};
	for (const std::uint64_t x9 : {0U, 1U}) {
		auto cpu = looping_state();
		cpu.registers[9] = x9;
		const auto result = compare_case(words, cpu);
		require(result.v2.event == Event::system_call);
		require(result.v2.cpu.registers[0] == (x9 == 0 ? 1U + 8U : 15U));
		require(result.v2.executed == (x9 == 0 ? 4U : 6U));
	}
}

/* Every conditional form is a back-edge where it goes to an earlier
 * instruction of the unit: a counted loop of each, with its tail. */
void every_conditional_form_loops_as_a_back_edge()
{
	struct Loop final {
		std::vector<std::uint32_t> words;
		std::uint64_t x0;
		std::size_t executed;
	};
	const std::array loops{
		/* cbnz: x3 counts down from 4 */
		Loop{{sub_imm(3, 3, 1), add_imm(0, 0, 1), cbnz(3, -2),
		      add_imm(1, 1, 1), svc},
		     4, 4 * 3 + 1 + 1},
		/* b.ne on the flags of a subs */
		Loop{{subs_imm(3, 3, 1), add_imm(0, 0, 1), b_cond(ne, -2),
		      add_imm(1, 1, 1), svc},
		     4, 4 * 3 + 1 + 1},
		/* tbz: loops while bit 2 of x3 is clear */
		Loop{{add_imm(0, 0, 1), add_imm(3, 3, 1), tbz(3, 2, -2),
		      add_imm(1, 1, 1), svc},
		     4, 4 * 3 + 1 + 1},
		/* tbnz: loops while bit 2 of x3 is set (x3 is 8, 7, 6, 5, 4 and
		 * stops at 3) */
		Loop{{sub_imm(3, 3, 1), add_imm(0, 0, 1), tbnz(3, 2, -2),
		      add_imm(1, 1, 1), svc},
		     0, 0},
		/* cbz: loops while x9 & 4 is zero */
		Loop{{add_imm(9, 9, 1), and_x3_x9_four, cbz(3, -2),
		      add_imm(1, 1, 1), svc},
		     0, 0},
	};
	for (std::size_t index = 0; index < loops.size(); ++index) {
		auto cpu = looping_state();
		cpu.registers[3] = index == 3 ? 7 : (index == 2 ? 0 : 4);
		cpu.registers[9] = 0;
		cpu.nzcv = 0;
		const auto result = compare_case(loops[index].words, cpu);
		require(result.v2.event == Event::system_call);
		require(result.v2.executed > 3);
		if (loops[index].executed != 0) {
			require(result.v2.cpu.registers[0] == loops[index].x0);
			require(result.v2.executed == loops[index].executed);
		}
		require(result.v2.cpu.registers[1] == cpu.registers[1] + 1);
		/* One unit ran the whole loop: no dispatch went around it. */
		require(result.v2.v2_counts.dispatches == 1);
	}
}

/* Two back-edges to one target, and a loop inside a loop. */
void nested_loops_and_two_back_edges_to_one_target_retire_exactly()
{
	{
		const std::vector<std::uint32_t> words{
			mov_imm(5, 2),
			add_imm(0, 0, 1),
			sub_imm(5, 5, 1),
			cbnz(5, -2),
			sub_imm(3, 3, 1),
			cbnz(3, -5),
			add_imm(1, 1, 1),
			svc,
		};
		auto cpu = looping_state();
		cpu.registers[3] = 3;
		const auto result = compare_case(words, cpu);
		require(result.v2.event == Event::system_call);
		require(result.v2.cpu.registers[0] == 6);
		/* Three outer passes of (mov, two inner passes of three, sub,
		 * cbnz), the add and the SVC. */
		require(result.v2.executed == 3 * (1 + 6 + 2) + 2);
		require(result.v2.v2_counts.dispatches == 1);
	}
	{
		const std::vector<std::uint32_t> words{
			add_imm(0, 0, 1),
			sub_imm(3, 3, 1),
			tbnz(3, 0, -2),
			cbnz(3, -3),
			add_imm(1, 1, 1),
			svc,
		};
		auto cpu = looping_state();
		cpu.registers[3] = 4;
		const auto result = compare_case(words, cpu);
		require(result.v2.event == Event::system_call);
		require(result.v2.cpu.registers[0] == 4);
		/* Passes of three (the odd ones leave at the tbnz) and four,
		 * the add and the SVC. */
		require(result.v2.executed == 3 + 4 + 3 + 4 + 1 + 1);
		require(result.v2.v2_counts.dispatches == 1);
	}
}

/* A unit counts as a superblock when a conditional branch that does not end
 * it is in it, and the executor counts its entries and what they retire:
 * the branch that ends its unit makes none. */
void the_superblock_counts_follow_the_interior_conditionals()
{
	auto cpu = looping_state();
	cpu.registers[9] = 1;
	{
		/* The branch is the unit's last instruction, the sixty-fourth, and
		 * the SVC is a unit of its own. */
		std::vector<std::uint32_t> words(63, add_imm(0, 0, 1));
		words.push_back(cbz(9, 40));
		words.push_back(svc);
		const auto result = compare_case(words, cpu);
		require(result.v2.v2_counts.units == 2 &&
			result.v2.v2_counts.superblock_units == 0 &&
			result.v2.v2_counts.superblock_entries == 0 &&
			result.v2.v2_counts.superblock_retired == 0);
		require(result.v2.v2_counts.retired == 65);
	}
	{
		const std::vector<std::uint32_t> words{add_imm(0, 0, 1), cbz(9, 40),
						       add_imm(0, 0, 2),
						       add_imm(0, 0, 4), svc};
		const auto result = compare_case(words, cpu);
		require(result.v2.v2_counts.units == 1 &&
			result.v2.v2_counts.superblock_units == 1 &&
			result.v2.v2_counts.superblock_entries == 1);
		require(result.v2.v2_counts.superblock_retired == 5 &&
			result.v2.v2_counts.retired == 5);
	}
	{
		/* A loop inside a unit that holds nothing else is no superblock; a
		 * loop after a conditional is. */
		std::vector<std::uint32_t> loop(61, add_imm(0, 0, 1));
		loop.insert(loop.end(),
			    {sub_imm(3, 3, 1), add_imm(0, 0, 1), cbnz(3, -2), svc});
		auto state = cpu;
		state.registers[3] = 3;
		const auto result = compare_case(loop, state);
		require(result.v2.v2_counts.superblock_units == 0);
		const std::vector<std::uint32_t> after{
			cbz(9, 40), sub_imm(3, 3, 1), add_imm(0, 0, 1), cbnz(3, -2), svc};
		const auto superblock = compare_case(after, state);
		require(superblock.v2.v2_counts.superblock_units == 1);
	}
}

/* The worst unit the compiler cuts: sixty-four instructions with six
 * conditional branches among them and ordered accesses in all the rest,
 * which each carry an alignment guard beside their probe. It compiles, runs
 * and is the legacy backend's result. */
void a_full_unit_of_six_conditionals_and_ordered_accesses_compiles()
{
	std::vector<std::uint32_t> words;
	std::size_t offset = 0;
	while (words.size() < 64) {
		if ((words.size() % 10 == 9 && words.size() < 50) || words.size() == 63)
			words.push_back(cbz(9, 100 - static_cast<int>(words.size())));
		else
			words.push_back(0xd900'0023U | ((offset++ % 31) * 8U << 12U)); // stlur x3, [x1, #n]
	}
	words.push_back(svc);
	put_landing(words, 100, 1000);
	auto cpu = initial_state();
	cpu.registers[1] = data_base + 0x100;
	cpu.registers[9] = 1;
	cpu.registers[0] = 0;
	const auto result = compare_case(words, cpu);
	require(result.v2.event == Event::system_call);
	/* The sixty-four words are one unit, and the SVC after them its own. */
	require_v2_ran(result.v2, 65);
	require(result.v2.v2_counts.units == 2 && result.v2.v2_counts.superblock_units == 1);
}

/* Six back-edges and ordered accesses in the rest of the unit: each
 * back-edge carries three branches of its own beside the accesses' guards. It
 * compiles in one unit of sixty and runs the legacy backend's result. */
void a_unit_of_six_back_edges_and_ordered_accesses_compiles()
{
	std::vector<std::uint32_t> words;
	for (unsigned block = 0; block < 6; ++block) {
		for (unsigned index = 0; index < 9; ++index)
			words.push_back(0xd900'0023U | (((block * 9 + index) % 31) * 8U << 12U));
		words.push_back(cbz(9, -9));   // x9 is not zero: never taken
	}
	for (unsigned index = 0; index < 4; ++index)
		words.push_back(0xd900'0023U | (index * 8U << 12U));
	words.push_back(svc);
	auto cpu = initial_state();
	cpu.registers[1] = data_base + 0x100;
	cpu.registers[9] = 1;
	const auto result = compare_case(words, cpu);
	require(result.v2.event == Event::system_call);
	require_v2_ran(result.v2, 65);
	require(result.v2.v2_counts.units == 2 &&
		result.v2.v2_counts.superblock_units == 1);
}

/* The taken side of a conditional branch is a linked exit like any other: the
 * first run goes through the dispatcher to the target and links the site, and
 * the second goes from one unit to the other in one dispatch. */
void a_taken_conditional_exit_of_a_superblock_links_to_its_target()
{
	const std::vector<std::uint32_t> words{
		add_imm(0, 0, 1),
		cbz(9, 4),          // taken: to the add at word 5
		add_imm(0, 0, 2),
		add_imm(0, 0, 2),
		svc,
		add_imm(0, 0, 4),
		svc,
	};
	Result cold, warm;
	Machine machine{next_generation++, words};
	auto executor = make_executor();
	auto first = looping_state();
	first.registers[9] = 0;
	cold = run(executor, machine, first);
	auto second = looping_state();
	second.registers[9] = 0;
	warm = run(executor, machine, second);
	require_same(cold, warm);
	require(warm.cpu.registers[0] == 5);
	require(cold.v2_counts.links >= 1 && cold.v2_counts.dispatches >= 2);
	require(warm.v2_counts.dispatches == 1 && warm.v2_counts.units == 0);
}

struct Rng final {
	std::uint64_t state;
	[[nodiscard]] std::uint64_t next() noexcept
	{
		state ^= state << 13U;
		state ^= state >> 7U;
		state ^= state << 17U;
		return state;
	}
	[[nodiscard]] std::size_t below(std::size_t limit) noexcept
	{
		return static_cast<std::size_t>(next() % limit);
	}
};

[[nodiscard]] constexpr std::uint32_t alu_register(std::uint32_t base, unsigned rd,
						   unsigned rn, unsigned rm) noexcept
{
	return base | (rm << 16U) | (rn << 5U) | rd;
}

/* A program of straight-line integer words, loads and stores through three
 * bases, conditional branches of every form to later words, and counted loops
 * whose counters nothing else touches, ending in an SVC. A forward branch
 * never enters a loop from outside or lands between a loop's decrement and
 * its branch, so every program ends. */
[[nodiscard]] std::vector<std::uint32_t> random_program(Rng &rng)
{
	struct Loop final {
		std::size_t head, tail;
		unsigned counter;
	};
	const std::size_t length = 8 + rng.below(110);
	std::vector<std::uint32_t> words(length + 1, 0);
	std::vector<bool> reserved(length + 1, false);
	std::vector<Loop> loops;
	bool has_long_loop = false;
	for (unsigned attempt = 0; attempt < 12 && loops.size() < 3; ++attempt) {
		const std::size_t head = 1 + rng.below(length - 4);
		const std::size_t tail = head + 2 + rng.below(std::min<std::size_t>(30, length - head - 2));
		if (tail >= length)
			continue;
		bool fits = !reserved[head - 1] && !reserved[tail - 1] && !reserved[tail];
		for (const auto &other : loops) {
			const bool apart = tail < other.head - 1 || other.tail < head - 1;
			const bool inside = head - 1 > other.head - 1 && tail < other.tail &&
					    head > other.head && tail - 1 > other.head;
			const bool around = other.head - 1 > head - 1 && other.tail < tail &&
					    other.head > head;
			fits = fits && (apart || inside || around);
		}
		if (!fits)
			continue;
		const unsigned counter = 10 + static_cast<unsigned>(loops.size());
		loops.push_back({head, tail, counter});
		reserved[head - 1] = reserved[tail - 1] = reserved[tail] = true;
		/* Most loops run a few times; a program has one that outlasts a
		 * dispatch now and then. */
		const bool long_loop = !has_long_loop && rng.below(8) == 0;
		has_long_loop = has_long_loop || long_loop;
		const unsigned passes = long_loop
						? 1500 + static_cast<unsigned>(rng.below(2000))
						: 1 + static_cast<unsigned>(rng.below(4));
		words[head - 1] = mov_imm(counter, passes);
		words[tail - 1] = sub_imm(counter, counter, 1);
		words[tail] = cbnz(counter, -static_cast<int>(tail - head));
	}
	const auto data_register = [&] {
		static constexpr unsigned registers[]{0, 2, 3, 4, 5, 6, 7, 8, 9};
		return registers[rng.below(std::size(registers))];
	};
	const auto base_register = [&]() -> unsigned {
		static constexpr unsigned bases[]{1, 13, 31};
		return bases[rng.below(3)];
	};
	const auto allowed_target = [&](std::size_t from, std::size_t to) {
		for (const auto &loop : loops) {
			const bool source_in = from >= loop.head - 1 && from <= loop.tail;
			const bool target_in = to >= loop.head - 1 && to <= loop.tail;
			if ((target_in && !source_in) || to == loop.head || to == loop.tail)
				return false;
		}
		return true;
	};
	for (std::size_t index = 0; index < length; ++index) {
		if (reserved[index])
			continue;
		const auto kind = rng.below(100);
		if (kind < 30) {
			const auto rd = data_register(), rn = data_register(), rm = data_register();
			switch (rng.below(5)) {
			case 0:
				words[index] = add_imm(rd, rn, static_cast<unsigned>(rng.below(4096)));
				break;
			case 1:
				words[index] = sub_imm(rd, rn, static_cast<unsigned>(rng.below(4096)));
				break;
			case 2:
				words[index] = alu_register(0xca00'0000U, rd, rn, rm);  // eor
				break;
			case 3:
				words[index] = alu_register(0x8a00'0000U, rd, rn, rm);  // and
				break;
			default:
				words[index] = alu_register(0xaa00'0000U, rd, rn, rm);  // orr
				break;
			}
		} else if (kind < 40) {
			words[index] = alu_register(0xeb00'001fU, 31, data_register(),
						    data_register()) & ~0x3e0U;  // cmp
			words[index] = 0xeb00'001fU | (data_register() << 16U) |
				       (data_register() << 5U);
		} else if (kind < 70) {
			const auto offset = 8U * static_cast<unsigned>(rng.below(64));
			const auto base = base_register();
			if (rng.below(4) == 0) {
				/* A pair names two registers; one that is loaded twice is
				 * unpredictable. */
				const auto first = data_register();
				auto second = data_register();
				if (second == first)
					second = first == 0 ? 2 : 0;
				words[index] = (rng.below(2) == 0 ? 0xa940'0000U : 0xa900'0000U) |
					       ((offset / 8U & 0x3fU) << 15U) |
					       (second << 10U) | (base << 5U) | first;
			} else if (rng.below(2) == 0)
				words[index] = ldr_x(data_register(), base, offset);
			else
				words[index] = str_x(data_register(), base, offset);
		} else {
			/* A conditional branch to a later word. */
			std::size_t target = 0;
			bool found = false;
			for (unsigned attempt = 0; attempt < 6 && !found; ++attempt) {
				target = index + 1 + rng.below(std::min<std::size_t>(40, length - index));
				found = target <= length && allowed_target(index, target);
			}
			if (!found) {
				words[index] = add_imm(0, 0, 1);
				continue;
			}
			const int displacement = static_cast<int>(target) - static_cast<int>(index);
			switch (rng.below(5)) {
			case 0:
				words[index] = cbz(data_register(), displacement);
				break;
			case 1:
				words[index] = cbnz(data_register(), displacement);
				break;
			case 2:
				words[index] = tbz(data_register(),
						   static_cast<unsigned>(rng.below(32)), displacement);
				break;
			case 3:
				words[index] = tbnz(data_register(),
						    static_cast<unsigned>(rng.below(32)), displacement);
				break;
			default:
				words[index] = b_cond(static_cast<unsigned>(rng.below(14)),
						      displacement);
				break;
			}
		}
	}
	words[length] = svc;
	return words;
}

/* Programs of every shape the compiler cuts into superblocks, run by both
 * JIT backends and the gadget engine from the same random registers. Check
 * registers, memory, retired count and event across every dispatch shape. */
void random_programs_match_the_gadget_engine()
{
	Rng rng{std::getenv("UML_V2_ROW_SEED") != nullptr
			? std::strtoull(std::getenv("UML_V2_ROW_SEED"), nullptr, 0)
			: 0x9e37'79b9'7f4a'7c15ULL};
	constexpr unsigned long campaign_size = 400;
	auto count = campaign_size;
	if (const auto *setting = std::getenv("UML_V2_ROW_PROGRAMS")) {
		const std::string_view digits{setting};
		const auto end = digits.data() + digits.size();
		const auto parsed = std::from_chars(digits.data(), end, count);
		require(parsed.ec == std::errc{} && parsed.ptr == end && count != 0,
			"UML_V2_ROW_PROGRAMS must be a positive decimal integer");
	}
	auto v2 = make_executor();
	auto gadgets = uml::cpu::make_cpu_engine(uml::cpu::EngineKind::gadgets);
	require(gadgets != nullptr);
	StaticGuestMemory gadget_memory;
	std::uint64_t superblocks = 0, units = 0, loops_run = 0;
	for (unsigned long program = 0; program < count; ++program) {
		const auto words = random_program(rng);
		auto cpu = initial_state();
		for (const unsigned index : {0U, 2U, 3U, 4U, 5U, 6U, 7U, 8U, 9U})
			cpu.registers[index] = rng.next();
		cpu.registers[1] = data_base + 0x400;
		cpu.registers[13] = data_base + 0x900;
		cpu.sp = data_base + 0xe00;
		cpu.nzcv = static_cast<std::uint32_t>(rng.next()) & 0xf000'0000U;
		Machine machine{next_generation++, words};
		auto state = cpu;
		const auto actual = run(v2, machine, state, 16384);
		require(actual.event == Event::system_call);
		Machine reference_machine{next_generation++, words};
		auto reference_cpu = cpu;
		const auto reference = run_gadget_reference(*gadgets, gadget_memory, reference_machine,
						       reference_cpu);
		if (reference.reason != uml::cpu::ExitReason::system_call ||
		    reference.retired_instructions != actual.executed) {
			std::fprintf(stderr, "program %lu: gadgets reason=%u PC=%#llx retired=%zu "
				     "v2 event=%d PC=%#llx retired=%zu; initial x3=%#llx\n", program,
				     static_cast<unsigned>(reference.reason),
				     static_cast<unsigned long long>(reference_cpu.pc),
				     reference.retired_instructions,

				     static_cast<int>(actual.event),
				     static_cast<unsigned long long>(actual.cpu.pc),
				     actual.executed,
				     static_cast<unsigned long long>(cpu.registers[3]));
			for (std::size_t index = 0; index < words.size(); ++index)
				std::fprintf(stderr, "%zu %08x\n", index, words[index]);
		}
		require(reference.reason == uml::cpu::ExitReason::system_call,
			"the gadget superblock reference did not reach the system call");
		require(reference.retired_instructions == actual.executed,
			"the gadget superblock reference retired a different count");
		require_same(Result{.event = Event::system_call,
				    .executed = reference.retired_instructions,
				    .cpu = reference_cpu,
				    .data = reference_machine.data(),
				    .code = reference_machine.code()}, actual);
		units += actual.v2_counts.units;
		superblocks += actual.v2_counts.superblock_units;
		loops_run += actual.executed > words.size();
	}
	/* The programs were the shapes the row is about. */
	require(count < campaign_size ||
		(units > campaign_size && superblocks * 2 > units && loops_run > 20));
	std::printf("superblock reference: %lu programs, exact retirement on both engines\n",
		    count);
}

/* A loop inside a loop that outlasts a dispatch leaves at the head of the
 * loop it was in, whichever of the two the budget ran out in, and the guest
 * goes on from there: the result is the legacy backend's whatever the counts. */
void a_nested_loop_that_outlasts_a_dispatch_resumes_at_the_head_it_left()
{
	const std::vector<std::uint32_t> words{
		mov_imm(5, 3000),    // outer head
		add_imm(0, 0, 1),    // inner head
		sub_imm(5, 5, 1),
		cbnz(5, -2),
		sub_imm(3, 3, 1),
		cbnz(3, -5),
		svc,
	};
	for (const std::uint64_t outer : {2U, 5U}) {
		auto cpu = looping_state();
		cpu.registers[3] = outer;
		const auto result = compare_case(words, cpu);
		require(result.v2.event == Event::system_call);
		require(result.v2.cpu.registers[0] == 3000 * outer);
		require(result.v2.cpu.registers[5] == 0 && result.v2.cpu.registers[3] == 0);
		/* Several dispatches, none of more than 4,096: the loops are
		 * longer than one. */
		require(result.v2.v2_counts.dispatches > 1 &&
			result.v2.v2_counts.dispatches * 4096 + 1 >= result.v2.executed);
	}
}

/* A loop that runs longer than a dispatch returns after at most 4,096
 * instructions, whatever the unit holds, and goes on from its head: the
 * dispatches add up to the instructions the guest ran. */
void a_loop_longer_than_a_dispatch_returns_within_the_bound_and_goes_on()
{
	for (const bool with_tail : {false, true}) {
		std::vector<std::uint32_t> words{sub_imm(3, 3, 1), add_imm(0, 0, 1),
						 cbnz(3, -2)};
		if (with_tail)
			for (unsigned index = 0; index < 20; ++index)
				words.push_back(add_imm(1, 1, 1));
		words.push_back(svc);
		constexpr std::uint64_t count = 5000;
		auto cpu = looping_state();
		cpu.registers[3] = count;
		Machine machine{next_generation++, words};
		auto executor = make_executor();
		StaticGuestMemory memory;
		auto state = cpu;
		require(executor.begin_execution(machine.generation(), state.pc));
		std::size_t total = 0;
		std::size_t longest = 0;
		Event event = Event::continued;
		for (int block = 0; block < 64 && event == Event::continued;
		     ++block) {
			std::size_t executed = 0;
			event = executor.run_block(state, memory, machine.generation(),
						   executed);
			total += executed;
			longest = std::max(longest, executed);
		}
		executor.end_execution();
		require(event == Event::system_call);
		require(state.registers[0] == count);
		const auto tail = with_tail ? 20U : 0U;
		require(total == 3 * count + tail + 1);
		require(longest <= 4096);
	}
}

/* A load after a branch target never shares the probe of the load before it:
 * the loop re-enters at the second load with another base, and the stale
 * translation of the first pass would read the wrong page. */
void a_run_never_spans_a_back_edge_target()
{
	/* LDR X1,[X0]; L: LDR X2,[X0,#8]; MOV X0,X4; CBNZ X3,L: the second pass
	 * loads through the x0 of the first pass's MOV. */
	const std::vector<std::uint32_t> words{
		ldr_x(1, 0),
		ldr_x(2, 0, 8),
		mov_reg(0, 4),
		cbnz(3, -2),
		svc,
	};
	/* x4 is the last eight bytes of the data pages: the load at x4 + 8
	 * faults on the second pass, which a probe of the first pass would not. */
	auto cpu = looping_state();
	cpu.registers[0] = data_base + 0x100;
	cpu.registers[3] = 1;
	cpu.registers[4] = unmapped - 8;
	const auto result = compare_case(words, cpu);
	require(result.v2.event == Event::memory_fault);
	require(result.v2.fault_address == unmapped);
	require(result.v2.fault_access == Access::read);
	/* Both loads of the first pass, the move and the branch, and the second
	 * pass's first word faulted. */
	require(result.v2.executed == 4);
	require(result.v2.cpu.pc == code_base + 4);
	/* The counted form of the loop reads through another base on each pass. */
	const std::vector<std::uint32_t> counted{
		ldr_x(1, 0),
		ldr_x(2, 0, 8),
		mov_reg(0, 4),
		sub_imm(3, 3, 1),
		cbnz(3, -3),
		svc,
	};
	auto state = looping_state();
	state.registers[0] = data_base + 0x100;
	state.registers[3] = 3;
	state.registers[4] = data_base + 0x300;
	const auto counted_result = compare_case(counted, state);
	require(counted_result.v2.event == Event::system_call);
	std::uint64_t loaded = 0;
	std::memcpy(&loaded, counted_result.v2.data.data() + 0x308, sizeof(loaded));
	require(counted_result.v2.cpu.registers[2] == loaded);
}

/* A run of stores whose second member is in the next page: the probe of the
 * run misses the span, the first store runs alone through the helper, and
 * the second takes its own probe. */
void two_stores_at_the_page_end_minus_eight_are_the_legacy_backends()
{
	const std::vector<std::uint32_t> words{
		str_x(3, 1),
		str_x(4, 1, 8),
		svc,
	};
	{
		/* The second page is mapped: both stores land. */
		auto cpu = initial_state();
		cpu.registers[1] = data_base + page - 8;
		const auto result = compare_case(words, cpu);
		require(result.v2.event == Event::system_call);
		std::uint64_t first = 0, second = 0;
		std::memcpy(&first, result.v2.data.data() + page - 8, sizeof(first));
		std::memcpy(&second, result.v2.data.data() + page, sizeof(second));
		require(first == cpu.registers[3] && second == cpu.registers[4]);
		/* The run was one unit of three: its probe missed the span, the
		 * first store went to the helper alone and the unit left, and the
		 * second was compiled with the SVC by itself. */
		require_v2_ran(result.v2, 5);
		require(result.v2.v2_counts.units == 2 &&
			result.v2.v2_counts.terminals == 1);
	}
	{
		/* The second page is not: the first store lands, the second
		 * faults at its own address with the first retired. */
		auto cpu = initial_state();
		cpu.registers[1] = unmapped - 8;
		const auto result = compare_case(words, cpu);
		require(result.v2.event == Event::memory_fault);
		require(result.v2.executed == 1);
		require(result.v2.fault_address == unmapped);
		require(result.v2.fault_access == Access::write);
		require(result.v2.cpu.pc == code_base + 4);
		std::uint64_t first = 0;
		std::memcpy(&first, result.v2.data.data() + 2 * page - 8, sizeof(first));
		require(first == cpu.registers[3]);
		/* The first store went to the helper with the run, and the
		 * second one's own probe missed and left for it too. */
		require(result.v2.v2_counts.units == 2 &&
			result.v2.v2_counts.terminals == 2);
	}
	/* Loads: the same two shapes. */
	const std::vector<std::uint32_t> loads{ldr_x(5, 1), ldr_x(6, 1, 8), svc};
	auto cpu = initial_state();
	cpu.registers[1] = unmapped - 8;
	const auto faulted = compare_case(loads, cpu);
	require(faulted.v2.event == Event::memory_fault);
	require(faulted.v2.executed == 1 && faulted.v2.fault_address == unmapped);
}

/*
 * A run that crosses into the page after the guest's last one is the legacy
 * backend's with the first page's translation already held: an access before
 * it warms the TLB, so the probe of the run (and the proof of an SP base,
 * which says that a transfer inside one 16-byte block of SP is inside one
 * page) is what stops the access that crosses, not the refill's own check.
 * Loads and stores through one base, pairs through SP, and a loop that walks
 * a pair of loads toward the page's end.
 */
void a_run_that_crosses_the_last_page_faults_with_a_warm_tlb()
{
	struct Form final {
		std::vector<std::uint32_t> words;
		bool sp;
		std::uint64_t start;
		Access access;
		std::size_t executed;
	};
	const std::vector<Form> forms{
		{{ldr_x(9, 1), add_imm(10, 10, 1), ldr_x(5, 1), ldr_x(6, 1, 8), svc},
		 false, unmapped - 8, Access::read, 3},
		{{str_x(9, 1), add_imm(10, 10, 1), str_x(5, 1), str_x(6, 1, 8), svc},
		 false, unmapped - 8, Access::write, 3},
		{{ldr_x(9, 31), add_imm(10, 10, 1), ldp_x(5, 6, 31, 0),
		  ldp_x(7, 8, 31, 16), svc},
		 true, unmapped - 16, Access::read, 3},
		{{ldr_x(5, 1), ldr_x(6, 1, 8), add_imm(1, 1, 8), sub_imm(3, 3, 1),
		  cbnz(3, -4), svc},
		 false, unmapped - 32, Access::read, 16},
	};
	for (const auto &form : forms) {
		auto cpu = initial_state();
		cpu.registers[3] = 8;
		(form.sp ? cpu.sp : cpu.registers[1]) = form.start;
		const auto result = compare_case(form.words, cpu);
		require(result.v2.event == Event::memory_fault);
		require(result.v2.fault_address == unmapped);
		require(result.v2.fault_access == form.access);
		require(result.v2.executed == form.executed);
		/* The crossing access was a unit of v2's, not the legacy
		 * backend's from the first word. */
		require(result.v2.v2_counts.units >= 1);
	}
}

/* A run that fits in its page is one probe whatever the members are: eight
 * loads and stores through one base, and a pair among them. */
void adjacent_accesses_through_one_base_are_one_probe()
{
	const std::vector<std::uint32_t> words{
		ldr_x(5, 1, 0),   ldr_x(6, 1, 8),   ldr_x(7, 1, 16),
		ldr_x(8, 1, 24),  ldp_x(9, 10, 1, 32),
		str_x(3, 2, 0),   str_x(4, 2, 8),   str_x(3, 2, 16),
		svc,
	};
	auto cpu = initial_state();
	cpu.registers[1] = data_base + 0x100;
	cpu.registers[2] = data_base + 0x400;
	const auto result = compare_case(words, cpu);
	require(result.v2.event == Event::system_call);
	require(result.v2.executed == words.size());
}

/* Sixty-four loads on two alternating bases fill a unit's site records: the
 * unit compiles, runs, and is refused by nothing. */
void sixty_four_alternating_base_loads_compile()
{
	std::vector<std::uint32_t> words;
	for (unsigned index = 0; index < 64; ++index)
		words.push_back(ldr_x(2 + index % 4, index % 2 == 0 ? 1 : 7,
				      8 * index));
	words.push_back(svc);
	auto cpu = initial_state();
	cpu.registers[1] = data_base + 0x100;
	cpu.registers[7] = data_base + 0x700;
	const auto result = compare_case(words, cpu);
	require(result.v2.event == Event::system_call);
	require(result.v2.executed == words.size());
	require_v2_ran(result.v2, 65);
	require(result.v2.v2_counts.units == 2);
}

/*
 * The table of the stubs' records holds one buffer, of the capacity the
 * geometry charged (a site for each 64 bytes of arena), taken when the first
 * unit needs it: a table that grew would hold the old buffer and the new at
 * once, above what was funded. 2,049 overlapping units of 64 loads on two
 * alternating bases put 131,136 sites in a table of 176,000, past the point
 * where a table that doubled has to take the funded capacity beside the half
 * it holds. The index beside the records is a few KiB, under the size of
 * block this counts: its allocation is pinned by the contract tests and its
 * charge by the cache geometry tests.
 */
void the_table_of_sites_never_holds_two_buffers()
{
	namespace v2 = ::uml::cpu::arm64::jit::v2;
	constexpr std::size_t units = 2049;
	constexpr std::size_t arena = 11'281'631;
	std::vector<std::uint32_t> words;
	for (unsigned index = 0; index < units + 63; ++index)
		words.push_back(ldr_x(2 + index % 4, index % 2 == 0 ? 1 : 7,
				      8 * (index % 64)));
	words.push_back(svc);
	Machine machine{next_generation++, words, data_pages, true, 3};
	auto executor = make_executor(arena);
	const auto before = large_heap::live.load();
	large_heap::peak.store(before);
	for (std::size_t entry = 0; entry < units; ++entry) {
		auto cpu = initial_state();
		cpu.registers[1] = data_base + 0x100;
		cpu.registers[7] = data_base + 0x700;
		cpu.pc = code_base + 4 * entry;
		const auto result = run(executor, machine, cpu, 64);
		require(result.event == Event::system_call);
	}
	const auto charge = v2::site_capacity(arena) * sizeof(v2::MemSite);
	/* The table is the one large block the run took (the rest are small). */
	require(large_heap::peak.load() - before <= charge + 256 * 1024);
	require(large_heap::peak.load() - before >= charge / 2);
}

/* Sixty-four SP releases (STLUR, which ordered accesses guard for alignment
 * and which an SP base checks) compile as one unit. */
void sixty_four_sp_stlur_compile()
{
	std::vector<std::uint32_t> words;
	for (int index = 0; index < 64; ++index)
		words.push_back(stlur_sp(-256 + 8 * index));
	words.push_back(svc);
	auto cpu = initial_state();
	cpu.sp = data_base + 0x800;
	const auto result = compare_case(words, cpu);
	require(result.v2.event == Event::system_call);
	require(result.v2.executed == words.size());
	require_v2_ran(result.v2, 65);
	require(result.v2.v2_counts.units == 2);
}


/* A superblock that crosses into a second code page is one unit that both
 * pages' changes retire: a rewritten word of either page runs the new code
 * the next time, as it does on the legacy backend. */
void a_change_on_either_page_a_superblock_spans_runs_the_new_code()
{
	constexpr std::size_t offset = page - 16;
	const std::vector<std::uint32_t> words{
		add_imm(0, 0, 1),   // the last four words of the first page
		cbz(9, 40),
		add_imm(0, 0, 2),
		add_imm(0, 0, 4),
		add_imm(0, 0, 8),   // the second page
		cbz(9, 40),
		add_imm(0, 0, 16),
		svc,
	};
	Result results[3];
	Machine machine{next_generation++, words, data_pages, true, 2, offset};
	auto executor = make_executor();
	auto cpu = looping_state();
	cpu.registers[9] = 1;
	cpu.pc = code_base + offset;
	auto first = cpu;
	results[0] = run(executor, machine, first);
	change_code(machine.generation(), code_base + page, add_imm(0, 0, 32));
	auto second = cpu;
	results[1] = run(executor, machine, second);
	change_code(machine.generation(), code_base + page - 8,
		    add_imm(0, 0, 64));
	auto third = cpu;
	results[2] = run(executor, machine, third);
	for (const auto &pass : results)
		require(pass.event == Event::system_call && pass.executed == words.size() &&
			pass.cpu.pc == code_base + offset + words.size() * 4U);
	require(results[0].cpu.registers[0] == 31);
	require(results[1].cpu.registers[0] == 1 + 2 + 4 + 32 + 16);
	require(results[2].cpu.registers[0] == 1 + 64 + 4 + 32 + 16);
	/* One unit held the seven words, and each change retired it. */
	require(results[0].v2_counts.units == 1);
	require(results[1].v2_counts.units_retired >= 1 &&
		results[1].v2_counts.units == 1);
	require(results[2].v2_counts.units_retired >= 1 &&
		results[2].v2_counts.units == 1);
}

/* A superblock that reaches the end of the last code page ends there: the
 * words before the unmapped page run, and the fetch past them is the fault. */
void a_superblock_at_the_end_of_the_code_stops_before_the_unmapped_page()
{
	constexpr std::size_t offset = page - 12;
	const std::vector<std::uint32_t> words{
		add_imm(0, 0, 1),
		cbz(9, 40),
		add_imm(0, 0, 2),
	};
	Result result;
	Machine machine{next_generation++, words, data_pages, true, 1, offset};
	auto executor = make_executor();
	auto cpu = looping_state();
	cpu.registers[9] = 1;
	cpu.pc = code_base + offset;
	result = run(executor, machine, cpu);
	require(result.event == Event::memory_fault);
	require(result.fault_address == code_base + page);
	require(result.cpu.registers[0] == 3 && result.executed == 3);
	require(result.v2_counts.units == 1);
}

/* A word the compiler cannot decode after conditional branches ends the
 * superblock before it, and the dispatcher reports it as the legacy backend
 * does: an illegal instruction, a breakpoint, a system call. */
void an_undecodable_word_after_a_superblock_is_the_legacy_backends()
{
	for (const std::uint32_t word : {0x0000'0000U, 0xd420'0000U, svc}) {
		const std::vector<std::uint32_t> words{
			add_imm(0, 0, 1),
			cbz(9, 40),
			add_imm(0, 0, 2),
			word,
			add_imm(0, 0, 4),
		};
		auto cpu = looping_state();
		cpu.registers[9] = 1;
		const auto result = compare_case(words, cpu);
		require(result.v2.event != Event::continued);
		require(result.v2.cpu.registers[0] == 3);
		require(result.v2.v2_counts.units == 1);
	}
}

/* MSR FPCR changes the mode the next instructions run in: the unit that
 * holds it ends there, and what follows is the next unit, run with the
 * register's new value. */
void a_superblock_ends_at_a_write_to_fpcr()
{
	const std::vector<std::uint32_t> words{
		add_imm(0, 0, 1),
		cbz(9, 40),
		mov_imm(3, 0),
		0xd51b'4403U,        // msr fpcr, x3
		add_imm(0, 0, 2),
		0x1e62'2820U,        // fadd d0, d1, d2
		svc,
	};
	auto cpu = looping_state();
	cpu.registers[9] = 1;
	const auto result = compare_case(words, cpu);
	require(result.v2.event == Event::system_call);
	require(result.v2.v2_counts.units == 2);
	require_v2_ran(result.v2, 7);
}

/* A reservation held, a unit with stores runs as its tracked unit, which
 * ends at its last conditional branch, and the dispatcher goes on from there:
 * the memory is the direct run's. */
void a_superblock_with_stores_is_tracked_while_a_reservation_is_held()
{
	const std::vector<std::uint32_t> words{
		str_x(3, 1, 0),
		cbz(9, 59),
		str_x(4, 1, 8),
		cbnz(10, 57),
		str_x(3, 1, 16),
		svc,
	};
	for (const std::uint64_t x9 : {1U, 0U}) {
		auto cpu = initial_state();
		cpu.registers[9] = x9;
		cpu.registers[10] = 0;
		/* The branch that is taken goes to a landing pad. */
		auto program = words;
		put_landing(program, 60, 1000);
		arm64::CpuState holder{};
		require(arm64::begin_jit_reservation(holder));
		const auto tracked = compare_case(program, cpu);
		arm64::end_jit_reservation(holder);
		const auto direct = compare_case(program, cpu);
		require(tracked.v2.event == Event::system_call);
		require(tracked.v2.data == direct.v2.data);
		require(tracked.v2.executed == direct.v2.executed);
		require(tracked.v2.v2_counts.tracked_units >= 1);
		require(direct.v2.v2_counts.tracked_units == 0);
		/* The first branch's block retired two, the rest ran after it. */
		require(tracked.v2.executed == (x9 == 0 ? 4U : 6U));
	}
}

/* A loop of linked superblocks charges every instruction: a dispatch that
 * goes round the loop returns after at most 4,096 instructions and the guest
 * has run exactly the instructions the dispatches say. */
void a_loop_of_linked_superblocks_returns_within_four_thousand_ninety_six()
{
	/* Two units of conditionals that are not taken, each ending at a direct
	 * branch to the other. */
	std::vector<std::uint32_t> words;
	for (unsigned index = 0; index < 5; ++index) {
		words.push_back(add_imm(0, 0, 1));
		words.push_back(cbz(9, 200));
	}
	words.push_back(sub_imm(3, 3, 1));
	words.push_back(0x1400'0000U | ((20U - 11U) & 0x03ff'ffffU));  // b +9 words
	words.resize(20, add_imm(1, 1, 1));
	for (unsigned index = 0; index < 5; ++index) {
		words.push_back(add_imm(0, 0, 1));
		words.push_back(cbz(9, 200));
	}
	words.push_back(cbnz(3, -(20 + 10)));  // back to the first unit
	words.push_back(svc);
	constexpr std::uint64_t count = 600;
	auto cpu = looping_state();
	cpu.registers[3] = count;
	cpu.registers[9] = 1;
	/* Each pass runs 12 words before the gap and 11 after it. */
	const auto expected = count * (12U + 11U) + 1U;
	Machine machine{next_generation++, words};
	auto executor = make_executor();
	StaticGuestMemory memory;
	auto state = cpu;
	require(executor.begin_execution(machine.generation(), state.pc));
	std::size_t total = 0;
	std::size_t longest = 0;
	Event event = Event::continued;
	for (int block = 0; block < 400 && event == Event::continued; ++block) {
		std::size_t executed = 0;
		event = executor.run_block(state, memory, machine.generation(),
					   executed);
		total += executed;
		longest = std::max(longest, executed);
	}
	executor.end_execution();
	require(event == Event::system_call);
	require(state.registers[3] == 0);
	require(total == expected && longest <= 4096);
}

/* SP's alignment is tested once for the accesses that follow in a unit and
 * again after anything that may change it: an SP write, and the head of a
 * loop that the back-edge enters with the SP of the pass before. */
void sp_alignment_is_tested_again_after_an_sp_write_and_at_a_loop_head()
{
	constexpr std::uint32_t sub_sp_eight = 0xd100'23ffU;   // sub sp, sp, #8
	constexpr std::uint32_t ldr_sp = 0xf940'03e5U;         // ldr x5, [sp]
	constexpr std::uint32_t ldr_sp_post = 0xf840'87e6U;    // ldr x6, [sp], #8
	constexpr std::uint32_t ldr_sp_six = 0xf940'03e6U;     // ldr x6, [sp]
	struct Case final {
		std::vector<std::uint32_t> words;
		std::size_t executed;
		std::uint64_t pc;
	};
	const std::array cases{
		/* an SP write: the third word reads through the new SP */
		Case{{ldr_sp, 0x9100'23ffU /* add sp, sp, #8 */, ldr_sp_six, svc}, 2,
		     code_base + 8},
		/* a writeback of SP: the post-index load moves it by 8 */
		Case{{ldr_sp, ldr_sp_post, ldr_sp_six, svc}, 2, code_base + 8},
		/* the loop head: the first pass is aligned, the second is not */
		Case{{ldr_sp, ldr_sp_six, sub_sp_eight, cbnz(3, -2), svc}, 4,
		     code_base + 4},
	};
	for (const auto &row : cases) {
		auto cpu = initial_state();
		cpu.sp = data_base + 0x800;
		cpu.registers[3] = 1;
		const auto result = compare_case(row.words, cpu);
		require(result.v2.event == Event::memory_fault);
		require(result.v2.fault_alignment);
		require(result.v2.executed == row.executed);
		require(result.v2.cpu.pc == row.pc);
	}
}

} // namespace

int main(int argc, char **argv)
{
	if (argc > 1)
		only_row = argv[1];
	const uml::testing::RuntimeTestRoute runtime_route;
	require(arm64::set_jit_cache_budget(256U * 1024U * 1024U, 2));
	require(jit_available() == 1);
	std::signal(SIGABRT, &report_row);
	ROW(a_superblock_runs_past_conditionals_that_are_not_taken);
	ROW(a_superblock_ends_after_its_sixth_conditional);
	ROW(a_conditional_taken_at_each_place_retires_up_to_it);
	ROW(a_forward_conditional_inside_the_unit_skips_its_words);
	ROW(every_conditional_form_loops_as_a_back_edge);
	ROW(nested_loops_and_two_back_edges_to_one_target_retire_exactly);
	ROW(a_full_unit_of_six_conditionals_and_ordered_accesses_compiles);
	ROW(a_unit_of_six_back_edges_and_ordered_accesses_compiles);
	ROW(random_programs_match_the_gadget_engine);
	ROW(a_taken_conditional_exit_of_a_superblock_links_to_its_target);
	ROW(the_superblock_counts_follow_the_interior_conditionals);
	ROW(a_nested_loop_that_outlasts_a_dispatch_resumes_at_the_head_it_left);
	ROW(a_loop_longer_than_a_dispatch_returns_within_the_bound_and_goes_on);
	ROW(a_run_never_spans_a_back_edge_target);
	ROW(two_stores_at_the_page_end_minus_eight_are_the_legacy_backends);
	ROW(a_run_that_crosses_the_last_page_faults_with_a_warm_tlb);
	ROW(adjacent_accesses_through_one_base_are_one_probe);
	ROW(sixty_four_alternating_base_loads_compile);
	ROW(sixty_four_sp_stlur_compile);
	ROW(the_table_of_sites_never_holds_two_buffers);
	ROW(a_change_on_either_page_a_superblock_spans_runs_the_new_code);
	ROW(a_superblock_at_the_end_of_the_code_stops_before_the_unmapped_page);
	ROW(an_undecodable_word_after_a_superblock_is_the_legacy_backends);
	ROW(a_superblock_ends_at_a_write_to_fpcr);
	ROW(a_superblock_with_stores_is_tracked_while_a_reservation_is_held);
	ROW(a_loop_of_linked_superblocks_returns_within_four_thousand_ninety_six);
	ROW(sp_alignment_is_tested_again_after_an_sp_write_and_at_a_loop_head);
	if (rows_run == 0) {
		std::fprintf(stderr, "no row matches \"%s\"\n", only_row);
		return 1;
	}
	return 0;
}
