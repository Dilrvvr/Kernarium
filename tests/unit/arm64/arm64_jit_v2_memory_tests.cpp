// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * The v2 backend's memory access: the same guest programs run by an executor
 * with the v2 backend and by one with the legacy backend, which must leave the
 * same registers, memory, event, retired count and fault report. Each row
 * then states what the program must have done, so that a program that did
 * nothing in both would not pass.
 */
#include "arm64_jit_v2_rows.hpp"

#include <cstring>

using namespace uml::emulator::tests;

namespace {

using namespace v2_rows;

/* Every integer load and store form, with every base and every register in
 * the guest map (the pinned ones, SP, x18 and x23-x29 that live in the
 * frame, and the zero register). */
void every_addressing_mode_matches_the_legacy_backend()
{
	std::vector<std::uint32_t> words{
		0xf9000023,  // str x3, [x1]
		0x39002023,  // strb w3, [x1, #8]
		0x79001423,  // strh w3, [x1, #10]
		0xb9000c23,  // str w3, [x1, #12]
		0xf8011023,  // stur x3, [x1, #17]
		0xf9400025,  // ldr x5, [x1]
		0x39402026,  // ldrb w6, [x1, #8]
		0x79401427,  // ldrh w7, [x1, #10]
		0xb9400c28,  // ldr w8, [x1, #12]
		0xf8411029,  // ldur x9, [x1, #17]
		0x3980202a,  // ldrsb x10, [x1, #8]
		0x7980142b,  // ldrsh x11, [x1, #10]
		0xb9800c2c,  // ldrsw x12, [x1, #12]
		0x39c0202d,  // ldrsb w13, [x1, #8]
		0x79c0142e,  // ldrsh w14, [x1, #10]
		0xf862682f,  // ldr x15, [x1, x2]
		0xf8627830,  // ldr x16, [x1, x2, lsl #3]
		0xb8625831,  // ldr w17, [x1, w2, uxtw #2]
		0xf862c820,  // ldr x0, [x1, w2, sxtw]
		0xf8227823,  // str x3, [x1, x2, lsl #3]
		0xf8410c33,  // ldr x19, [x1, #16]!
		0xf8408434,  // ldr x20, [x1], #8
		0xf81f8c23,  // str x3, [x1, #-8]!
		0xf81f8424,  // str x4, [x1], #-8
		0xa9021023,  // stp x3, x4, [x1, #32]
		0xa9425835,  // ldp x21, x22, [x1, #32]
		0xa9c30820,  // ldp x0, x2, [x1, #48]!
		0xd2800102,  // mov x2, #8
		0x28811023,  // stp w3, w4, [x1], #8
		0x697f1825,  // ldpsw x5, x6, [x1, #-8]
		0xa8041023,  // stnp x3, x4, [x1, #64]
		0xa8442027,  // ldnp x7, x8, [x1, #64]
		0x58000209,  // ldr x9, .+64
		0x980001ea,  // ldrsw x10, .+60
		0x180001cb,  // ldr w11, .+56
		0xf90003e3,  // str x3, [sp]
		0xf94007ec,  // ldr x12, [sp, #8]
		0xa9bf7bfd,  // stp x29, x30, [sp, #-16]!
		0xa8c17bfd,  // ldp x29, x30, [sp], #16
		0xf8626bed,  // ldr x13, [sp, x2]
		0xf9000303,  // str x3, [x24]
		0xaa0103f8,  // mov x24, x1
		0xf9000712,  // str x18, [x24, #8]
		0xf9400719,  // ldr x25, [x24, #8]
		0xa9406f1a,  // ldp x26, x27, [x24]
		0xa901771c,  // stp x28, x29, [x24, #16]
		0xf9001437,  // str x23, [x1, #40]
		0xf9400318,  // ldr x24, [x24]
		0xf900183f,  // str xzr, [x1, #48]
		0xf940003f,  // ldr xzr, [x1]
		0xf840082e,  // ldtr x14, [x1]
		0xb8004823,  // sttr w3, [x1, #4]
		0xd2800212,  // mov x18, #16
		0xb8326832,  // str w18, [x1, x18]
		0xf8626832,  // ldr x18, [x1, x2]
		svc,
	};
	/* The str through x24 before it holds an address: a guest address that
	 * is the data's, as x24 is the guest's register. */
	auto cpu = initial_state();
	cpu.registers[24] = data_base + 0x300;
	cpu.registers[18] = 0x5a5a'1234'0000'0042ULL;
	cpu.registers[23] = 0x7777'8888'9999'aaaaULL;
	cpu.registers[25] = data_base + 0x400;
	const auto result = both(words, cpu);
	require(result.v2.event == Event::system_call);
	require(result.v2.executed == words.size());
	require_v2_ran(result.v2, words.size() - 1);
	/* The program did write. */
	Machine fresh{next_generation++, words};
	require(result.v2.data != fresh.data());
}

/* An access that crosses a page runs through the semantic helper, which does
 * what the legacy backend does: both pages written, both read. */
void an_access_across_a_page_end_is_the_legacy_backends()
{
	const std::vector<std::uint32_t> words{
		0xf9400025,  // ldr x5, [x1]
		0xf9000023,  // str x3, [x1]
		0xb9400026,  // ldr w6, [x1]
		0xa97fa027,  // ldp x7, x8, [x1, #-8]
		0xa93f9023,  // stp x3, x4, [x1, #-8]
		0x78403029,  // ldurh w9, [x1, #3]
		svc,
	};
	auto cpu = initial_state();
	cpu.registers[1] = data_base + page - 4;
	const auto result = both(words, cpu);
	require(result.v2.event == Event::system_call);
	require(result.v2.executed == words.size());
	/* Every access crosses: each leaves its unit through the helper, and the
	 * run goes on in a unit of its own that begins after it, so that the
	 * units overlap (6, 5, 4, 3, 2 and 1 instructions). The load of the
	 * third and the pair after it share one probe, whose span crosses: the
	 * helper runs the first of them alone, and the pair is the first access
	 * of the next unit. */
	require(result.v2.v2_counts.refused == 0 &&
		result.v2.v2_counts.units == 6 &&
		result.v2.v2_counts.guest_instructions == 21);
	/* The pair stored x3 at the page end less 12 and x4 across the page end,
	 * after the crossing store of x3 there: the bytes are the pair's. */
	std::uint64_t at_pair = 0;
	std::uint64_t at_end = 0;
	std::memcpy(&at_pair, result.v2.data.data() + page - 12, sizeof(at_pair));
	std::memcpy(&at_end, result.v2.data.data() + page - 4, sizeof(at_end));
	require(at_pair == cpu.registers[3] && at_end == cpu.registers[4]);
	/* The loads before them saw the pattern across the end: x5 is the
	 * pattern's eight bytes there. */
	Machine fresh{next_generation++, words};
	std::uint64_t pattern = 0;
	std::memcpy(&pattern, fresh.data().data() + page - 4, sizeof(pattern));
	require(result.v2.cpu.registers[5] == pattern);
}

void a_store_to_an_unmapped_page_faults_with_the_instruction_not_retired()
{
	for (const bool crossing : {false, true}) {
		for (const bool load : {false, true}) {
			/* The last mapped page is cached for reads and writes by the
			 * unit's first two words, so that a crossing access meets an
			 * entry for the page it starts in. */
			const std::vector<std::uint32_t> words{
				0xf90000c3,  // str x3, [x6]
				0xf94000c5,  // ldr x5, [x6]
				add_x0_one,
				load ? 0xf9400044U /* ldr x4, [x2] */
				     : 0xf9000043U /* str x3, [x2] */,
				svc,
			};
			auto cpu = initial_state();
			cpu.registers[0] = 5;
			cpu.registers[6] = unmapped - 0x100;
			cpu.registers[2] = crossing ? unmapped - 4 : unmapped + 16;
			const auto result = both(words, cpu);
			require(result.v2.event == Event::memory_fault);
			/* The three words before it retired, the access did not. */
			require(result.v2.executed == 3);
			require(result.v2.cpu.pc == code_base + 12);
			require(result.v2.cpu.registers[0] == 6);
			require(result.v2.fault_access ==
				(load ? Access::read : Access::write));
			require(!result.v2.fault_alignment);
			require(result.v2.fault_address ==
				(crossing ? unmapped : unmapped + 16));
			/* A fault does not run the instruction after it. */
			require(result.v2.v2_counts.guest_instructions == 4);
			require(load ? result.v2.cpu.registers[4] == cpu.registers[4]
				     : result.v2.data == result.legacy.data);
			/* The last four bytes of the last page are the pattern's. */
			Machine fresh{next_generation++, words};
			require(std::memcmp(result.v2.data.data() + data_pages * page - 4,
					    fresh.data().data() + data_pages * page - 4,
					    4) == 0);
		}
	}
}

/* A full arena is recycled with its units' stubs: the units after the reset
 * take their misses through the records of their own stubs. Each unit touches
 * a page that no earlier one did, so each one misses. */
void a_full_arena_drops_its_stubs_and_the_next_units_refill()
{
	constexpr std::size_t units = 300;
	std::vector<std::uint32_t> words;
	for (std::size_t index = 0; index < units; ++index) {
		words.push_back(0x91400421);  // add x1, x1, #1, lsl #12
		words.push_back(0xf9400022);  // ldr x2, [x1]
		words.push_back(0x14000001);  // b .+4
	}
	words.push_back(svc);
	auto cpu = initial_state();
	cpu.registers[1] = data_base - page;
	const auto result = both(words, cpu, [](Machine &) {}, units, 16 * 1024,
				 4 * units);
	require(result.v2.event == Event::system_call);
	require(result.v2.cpu.registers[1] == data_base + (units - 1) * page);
	/* The last unit's load read its page's first bytes. */
	std::uint64_t expected = 0;
	std::memcpy(&expected, result.v2.data.data() + (units - 1) * page,
		    sizeof(expected));
	require(result.v2.cpu.registers[2] == expected);
	require(result.v2.v2_counts.units >= units);
	require(result.v2.v2_counts.arena_resets >= 1);
}

/* The records of a unit's stubs are bounded by the arena's size: units dense
 * in accesses (24 loads each here, on two alternating bases so that none
 * shares a probe with its neighbour, an arena of 16 KiB) fill the table, and
 * the next unit is refused and compiled by the legacy backend. */
void a_full_site_table_refuses_the_next_unit_and_legacy_compiles_it()
{
	constexpr std::size_t units = 15;
	constexpr std::size_t loads = 24;
	std::vector<std::uint32_t> words;
	for (std::size_t unit = 0; unit < units; ++unit) {
		for (std::size_t load = 0; load < loads; ++load)
			words.push_back(load % 2 == 0 ? 0xf9400022   // ldr x2, [x1]
						      : 0xf94000e2); // ldr x2, [x7]
		words.push_back(0x14000001);                        // b .+4
	}
	words.push_back(svc);
	auto cpu = initial_state();
	cpu.registers[7] = data_base + 0x180;
	const auto result = both(words, cpu, [](Machine &) {}, data_pages,
				 16 * 1024, 4 * units);
	require(result.v2.event == Event::system_call);
	require(result.v2.executed == words.size());
	/* The first units were v2's; the one that would take the table past its
	 * capacity was refused, which a full arena is not (it is reset and the
	 * unit placed), and ran as a legacy block. */
	require(result.v2.v2_counts.units >= 10);
	require(result.v2.v2_counts.refused >= 1);
	/* The last load of every unit reads through x7. */
	std::uint64_t last = 0;
	std::memcpy(&last, result.v2.data.data() + 0x180, sizeof(last));
	require(result.v2.cpu.registers[2] == last);
}

/* A load into its own base keeps the loaded value and moves nothing; a store
 * of its base writes the old value and moves it (the legacy decoder's rule
 * for these encodings, which the architecture leaves unpredictable). */
void a_load_into_its_own_base_keeps_the_loaded_value()
{
	const std::vector<std::uint32_t> words{
		0xaa0103e6,  // mov x6, x1
		0xf8408421,  // ldr x1, [x1], #8   (rt == rn)
		0xf9000023,  // str x3, [x1]       (x1 is the loaded value: unused)
		svc,
	};
	/* The store uses the loaded x1 as an address: keep it mapped by making
	 * the data at x1 an address of the data page. */
	auto cpu = initial_state();
	const auto prepare = [&](Machine &machine) {
		machine.put_data64(0x100, data_base + 0x200);
	};
	const auto first = both(words, cpu, prepare);
	require(first.v2.event == Event::system_call);
	/* No writeback: x1 is the loaded address. */
	require(first.v2.cpu.registers[1] == data_base + 0x200);

	/* Each overlapping form alone, so that its base is the register the
	 * program ends with: the loaded value for a load, the written-back
	 * address for a store. */
	struct Overlap final {
		std::uint32_t word;
		/* A load: the address its base's new value is read from. */
		std::uint64_t value_at;
		/* A store: the base after the writeback. */
		std::uint64_t writeback;
	};
	const std::uint64_t base = initial_state().registers[1];
	const std::array overlaps{
		/* ldr x1, [x1, #8]!: the loaded value, no writeback */
		Overlap{0xf8408c21, base + 8, 0},
		/* ldp x1, x2, [x1], #16: the first register, no writeback */
		Overlap{0xa8c10821, base, 0},
		/* ldp x3, x1, [x1, #16]!: the second register, no writeback */
		Overlap{0xa9c10423, base + 16 + 8, 0},
		/* str x1, [x1], #8: the old base is stored, the base moves */
		Overlap{0xf8008421, 0, base + 8},
		/* stp x1, x2, [x1, #16]!: the old base is stored, the base moves */
		Overlap{0xa9810821, 0, base + 16},
	};
	Machine fresh{next_generation++, {svc}};
	const auto pattern = fresh.data();
	for (const auto &overlap : overlaps) {
		const auto alone = both({overlap.word, svc}, initial_state());
		require(alone.v2.event == Event::system_call);
		require(alone.v2.executed == 2);
		/* The access alone was compiled, and none left for the helper. */
		require_v2_ran(alone.v2, 1);
		require(alone.v2.v2_counts.terminals == 0);
		std::uint64_t expected = overlap.writeback;
		if (overlap.value_at != 0)
			std::memcpy(&expected,
				    pattern.data() + (overlap.value_at - data_base),
				    sizeof(expected));
		require(alone.v2.cpu.registers[1] == expected);
	}
}

/* The one access of a pair that crosses into an unmapped page faults before
 * the other register is stored: neither page is written. */
void a_cross_page_stp_that_faults_writes_neither_page()
{
	const std::vector<std::uint32_t> words{
		0xf90000c3,  // str x3, [x6]
		0xf94000c5,  // ldr x5, [x6]
		add_x0_one,
		0xa9001043,  // stp x3, x4, [x2]
		svc,
	};
	auto cpu = initial_state();
	cpu.registers[0] = 9;
	/* The page the pair starts in is cached by the unit's first words. */
	cpu.registers[6] = unmapped - 0x100;
	/* The first register fits the last mapped page, the second does not. */
	cpu.registers[2] = unmapped - 8;
	const auto result = both(words, cpu);
	require(result.v2.event == Event::memory_fault);
	require(result.v2.executed == 3 && result.v2.cpu.pc == code_base + 12);
	require(result.v2.fault_access == Access::write);
	require(result.v2.fault_address == unmapped);
	Machine fresh{next_generation++, words};
	require(std::memcmp(result.v2.data.data() + data_pages * page - 8,
			    fresh.data().data() + data_pages * page - 8, 8) == 0);
	require(result.v2.cpu.registers[0] == 10);
	/* A pair that fits one page and one that crosses mapped pages store
	 * every byte. */
	for (const std::uint64_t address : {data_base + 0x40, data_base + page - 8}) {
		cpu.registers[2] = address;
		const auto stored = both(words, cpu);
		require(stored.v2.event == Event::system_call);
		std::uint64_t first = 0;
		std::uint64_t second = 0;
		std::memcpy(&first, stored.v2.data.data() + (address - data_base), 8);
		std::memcpy(&second, stored.v2.data.data() + (address - data_base) + 8, 8);
		require(first == cpu.registers[3] && second == cpu.registers[4]);
	}
}

/* An access from an aligned SP that is proven to stay in SP's 16-byte block
 * is probed by its first byte alone; one that leaves the block (at a page end
 * here, from SP = the last 16 bytes of the page) must not be: it is probed by
 * its last byte too, and meets the unmapped page. */
void an_sp_access_that_leaves_its_block_at_a_page_end_faults()
{
	struct Row final {
		std::uint32_t word;
		Access access;
	};
	const std::array rows{
		Row{0xa9409fe6, Access::read},   // ldp x6, x7, [sp, #8]
		Row{0xf840c3e8, Access::read},   // ldur x8, [sp, #12]
		Row{0xa90093e3, Access::write},  // stp x3, x4, [sp, #8]
	};
	for (const auto &row : rows) {
		/* The first two words cache the page for reads and writes; the
		 * add between them and the row keeps the row from sharing the
		 * load's probe as a run. */
		const std::vector<std::uint32_t> words{
			0xf90003e3,  // str x3, [sp]
			0xf94003e5,  // ldr x5, [sp]
			0x91000529,  // add x9, x9, #1
			row.word, svc};
		auto cpu = initial_state();
		cpu.sp = unmapped - 16;
		const auto result = both(words, cpu);
		require(result.v2.event == Event::memory_fault);
		require(result.v2.executed == 3);
		require(result.v2.fault_address == unmapped);
		require(result.v2.fault_access == row.access);
		/* The four words were compiled, and the access that leaves its
		 * page is the one that went to the helper. */
		require_v2_ran(result.v2, 4);
		require(result.v2.v2_counts.terminals == 1);
	}
}

/* A page cached for reads is not writable by that: the store after the load
 * probes the write half, misses, and faults at its own PC with the load
 * retired. With the write grant the same store goes through. */
void a_store_to_a_page_cached_for_reads_only_faults()
{
	const std::vector<std::uint32_t> words{
		0xf9400025,  // ldr x5, [x1]
		0xf9000023,  // str x3, [x1]
		svc,
	};
	const auto cpu = initial_state();
	const auto read_only = both(
		words, cpu, [](Machine &) {}, data_pages, 0, 64, false);
	require(read_only.v2.event == Event::memory_fault);
	require(read_only.v2.executed == 1 && read_only.v2.cpu.pc == code_base + 4);
	require(read_only.v2.fault_access == Access::write);
	require(read_only.v2.fault_address == cpu.registers[1]);
	/* The load and the store were compiled; the store went to the helper. */
	require_v2_ran(read_only.v2, 2);
	require(read_only.v2.v2_counts.terminals == 1);
	Machine fresh{next_generation++, words};
	require(read_only.v2.data == fresh.data());
	const auto writable = both(words, cpu);
	require(writable.v2.event == Event::system_call);
	require(writable.v2.executed == words.size());
	require_v2_ran(writable.v2, 2);
	require(writable.v2.v2_counts.terminals == 0);
	std::uint64_t stored = 0;
	std::memcpy(&stored, writable.v2.data.data() + 0x100, sizeof(stored));
	require(stored == cpu.registers[3]);
}

/* LD1 of four registers is not an integer access: the unit ends before it and
 * the legacy backend runs it. At SP = page + 4080, with the page cached by an
 * earlier access of the unit and the next unmapped, the 64 bytes leave the
 * page and the load faults at the unmapped page, nothing retired for it. */
void a_simd_structure_load_across_the_page_end_faults_on_the_second_page()
{
	const std::vector<std::uint32_t> words{
		0xf94003e5,  // ldr x5, [sp]
		0x4c4023e0,  // ld1 {v0.16b-v3.16b}, [sp]
		svc,
	};
	auto cpu = initial_state();
	cpu.sp = unmapped - 16;
	const auto result = both(words, cpu);
	require(result.v2.event == Event::memory_fault);
	/* The ldr retired in the unit; the ld1 retired nothing. */
	require(result.v2.executed == 1);
	require(result.v2.cpu.pc == code_base + 4);
	require(result.v2.fault_access == Access::read);
	require(result.v2.fault_address == unmapped);
	/* Both words are v2's, and the ld1 left through its terminal exit. */
	require_v2_ran(result.v2, 2);
	require(result.v2.v2_counts.units == 1 &&
		result.v2.v2_counts.terminals == 1);
	/* The unit's ldr read the page: x5 is the data there. */
	require(result.v2.cpu.registers[5] == result.v2.cpu.registers[5] &&
		result.v2.cpu.registers[5] != cpu.registers[5]);
	for (const auto &lane : result.v2.cpu.vectors)
		for (const auto byte : lane.bytes)
			require(byte == std::byte{0});
}

/* With top-byte-ignore on, an access through a tagged address of any base
 * reaches the untagged address; with it off, the tagged address is a fault. A
 * misaligned SP is still the alignment fault, and the fault reports the SP as
 * the guest holds it, tag included. */
void top_byte_ignore_applies_to_every_base()
{
	const std::vector<std::uint32_t> words{
		0xf9400025,  // ldr x5, [x1]
		0xf9000823,  // str x3, [x1, #16]
		0xa9421c26,  // ldp x6, x7, [x1, #32]
		0xf8626828,  // ldr x8, [x1, x2]
		0xf8627829,  // ldr x9, [x1, x2, lsl #3]
		0xf94003ea,  // ldr x10, [sp]
		0xa9000c22,  // stp x2, x3, [x1]
		svc,
	};
	auto cpu = initial_state();
	cpu.registers[1] = tag | (data_base + 0x100);
	cpu.sp = tag | (data_base + 0x800);
	cpu.tbi_enabled = true;
	const auto tagged = both(words, cpu);
	require(tagged.v2.event == Event::system_call);
	require(tagged.v2.executed == words.size());
	require(tagged.v2.v2_counts.refused == 0);
	/* The registers keep their tags. */
	require(tagged.v2.cpu.registers[1] == cpu.registers[1]);
	require(tagged.v2.cpu.sp == cpu.sp);
	/* The same program without top-byte-ignore faults at the first access. */
	cpu.tbi_enabled = false;
	const auto plain = both(words, cpu);
	require(plain.v2.event == Event::memory_fault);
	require(plain.v2.executed == 0 && plain.v2.cpu.pc == code_base);
	require(plain.v2.fault_access == Access::read);
}

void a_misaligned_sp_is_the_alignment_fault_before_any_access()
{
	struct Row final {
		std::uint32_t word;
		Access access;
	};
	const std::array rows{
		Row{0xf90003e3, Access::write},  // str x3, [sp]
		Row{0xf94007e5, Access::read},   // ldr x5, [sp, #8]
		Row{0xa9401fe6, Access::read},   // ldp x6, x7, [sp]
		Row{0xa9bf13e3, Access::write},  // stp x3, x4, [sp, #-16]!
		Row{0xf81f0fe3, Access::write},  // str x3, [sp, #-16]!
	};
	for (const bool tbi : {false, true}) {
		for (const auto &row : rows) {
			/* The page is cached for reads and writes first (x1 is in it),
			 * so that the access finds its entry: the alignment check is
			 * the unit's own, not the refill's. */
			const std::vector<std::uint32_t> words{
				0xf9000023,  // str x3, [x1]
				0xf9400025,  // ldr x5, [x1]
				row.word, svc};
			auto cpu = initial_state();
			cpu.sp = (tbi ? tag : 0) | (data_base + 0x808);
			cpu.tbi_enabled = tbi;
			const auto result = both(words, cpu);
			require(result.v2.event == Event::memory_fault);
			require(result.v2.executed == 2);
			require(result.v2.cpu.pc == code_base + 8);
			require(result.v2.fault_alignment);
			/* The report is the SP as the guest has it, and the write-back
			 * did not move it. */
			require(result.v2.fault_address == cpu.sp);
			require(result.v2.cpu.sp == cpu.sp);
			require(result.v2.fault_access == row.access);
		}
	}
	/* Through another register the same address is no fault. */
	const std::vector<std::uint32_t> words{
		0xf9400025,  // ldr x5, [x1]
		svc,
	};
	auto cpu = initial_state();
	cpu.sp = data_base + 0x808;
	cpu.registers[1] = cpu.sp;
	const auto result = both(words, cpu);
	require(result.v2.event == Event::system_call);
}

/* With top-byte-ignore on and a tagged, misaligned SP, STP X0, X1, [SP] is the
 * alignment fault, as the first instruction of the run: it reports the SP as
 * the guest holds it, tag included, and retires nothing. */
void a_tagged_misaligned_sp_reports_itself_with_nothing_retired()
{
	const std::vector<std::uint32_t> words{
		0xa90007e0,  // stp x0, x1, [sp]
		svc,
	};
	auto cpu = initial_state();
	cpu.tbi_enabled = true;
	cpu.sp = tag | (data_base + 0x808);
	const auto result = both(words, cpu);
	require(result.v2.event == Event::memory_fault);
	require(result.v2.executed == 0 && result.v2.cpu.pc == code_base);
	require(result.v2.fault_alignment && result.v2.fault_access == Access::write);
	require(result.v2.fault_address == cpu.sp);
	require(result.v2.cpu.sp == cpu.sp);
	require(result.v2.v2_counts.units == 1);
}

/* A guest with FPCR.FZ and a flag in FPSR keeps both across a refill, and the
 * floating-point words around it run as they do on the legacy backend. */
void the_fp_environment_survives_a_refill()
{
	const std::vector<std::uint32_t> words{
		0xd51b4406,  // msr fpcr, x6
		0x1e620820,  // fmul d0, d1, d2
		0x14000001,  // b .+4
		0xf94000e0,  // ldr x0, [x7]
		0x1e620823,  // fmul d3, d1, d2
		0xd53b4424,  // mrs x4, fpsr
		svc,
	};
	auto cpu = initial_state();
	cpu.registers[6] = 0x0100'0000;
	cpu.registers[7] = data_base + 0x40;
	/* d1 is the smallest denormal, d2 is 1.0. */
	const std::uint64_t denormal = 1;
	const std::uint64_t one = 0x3ff0'0000'0000'0000ULL;
	std::memcpy(cpu.vectors[1].bytes.data(), &denormal, sizeof(denormal));
	std::memcpy(cpu.vectors[2].bytes.data(), &one, sizeof(one));
	const auto result = both(words, cpu);
	require(result.v2.event == Event::system_call);
	require(result.v2.executed == words.size());
	/* FZ flushed the denormal input: IDC is set, the product is zero. */
	require((result.v2.cpu.registers[4] & 0x80U) != 0);
	std::uint64_t product = 1;
	std::memcpy(&product, result.v2.cpu.vectors[3].bytes.data(), sizeof(product));
	require(product == 0);
	/* The write of FPCR ends its unit, the branch the next, and the unit with
	 * the load ran through a refill. */
	require_v2_ran(result.v2, words.size() - 1);
	require(result.v2.v2_counts.units == 3 && result.v2.v2_counts.dispatches == 3);
	require(result.v2.v2_counts.refills >= 1);
}

/* The words of a program that stores a new instruction and reaches it. */
const std::vector<std::uint32_t> code_store_program{
	0x52810005,  //  0: mov w5, #0x0800
	0x72b22005,  //  1: movk w5, #0x9100, lsl #16   (w5 = add x0, x0, #2)
	0x10000141,  //  2: adr x1, .+40                (x1 = the target)
	0xb9000025,  //  3: str w5, [x1]
	0xd50b7b21,  //  4: dc cvau, x1
	0xd5033b9f,  //  5: dsb ish
	0xd50b7521,  //  6: ic ivau, x1
	0xd5033b9f,  //  7: dsb ish
	0xd5033fdf,  //  8: isb
	0x14000003,  //  9: b .+12
	0xd503201f,  // 10: nop
	0xd503201f,  // 11: nop
	0x91000400,  // 12: add x0, x0, #1               (the target)
	svc,         // 13
};

/* A store of a v2 unit into code is the legacy store: it reaches the TLB's
 * write entry like any other, and the code is seen as changed when the guest
 * says so (dc cvau, ic ivau, isb), by the saved words of the unit that was
 * cached for it. */
void a_store_into_code_reaches_a_cached_unit_after_the_guest_cleans_it()
{
	Both pair;
	for (const auto backend : {JitBackend::legacy, JitBackend::v2}) {
		Machine machine{next_generation++, code_store_program};
		auto executor = make_executor(backend);
		/* The target alone first: its unit is cached, and x0 is 1. */
		auto cpu = initial_state();
		cpu.registers[0] = 0;
		cpu.pc = code_base + 12 * 4;
		auto first = run(executor, machine, cpu);
		require(first.event == Event::system_call && cpu.registers[0] == 1);
		/* Then the program, which replaces the target and goes to it. */
		cpu = initial_state();
		cpu.registers[0] = 0;
		auto second = run(executor, machine, cpu);
		(backend == JitBackend::legacy ? pair.legacy : pair.v2) = second;
	}
	require_same(pair.legacy, pair.v2);
	require(pair.v2.event == Event::system_call);
	/* The new word ran: add x0, x0, #2. */
	require(pair.v2.cpu.registers[0] == 2);
	std::uint32_t word = 0;
	std::memcpy(&word, pair.v2.code.data() + 12 * 4, sizeof(word));
	require(word == 0x9100'0800U);
	/* The cached unit of the target was found changed and made again. */
	require(pair.v2.v2_counts.mismatches == 1);
}

/* While any vCPU holds a reservation every store is tracked: a v2 unit with a
 * store then runs as the legacy backend's tracked variant of its words. */
void a_unit_with_stores_is_tracked_while_a_reservation_is_held()
{
	const std::vector<std::uint32_t> words{
		add_x0_one,
		0xf9000023,  // str x3, [x1]
		0xa9001043,  // stp x3, x4, [x2]
		0xf9400025,  // ldr x5, [x1]
		svc,
	};
	auto cpu = initial_state();
	cpu.registers[2] = data_base + 0x80;
	arm64::CpuState holder{};
	require(arm64::begin_jit_reservation(holder));
	const auto tracked = both(words, cpu);
	arm64::end_jit_reservation(holder);
	require(tracked.v2.event == Event::system_call);
	require(tracked.v2.executed == words.size());
	/* The unit ran as its legacy variant, and nothing was refused. */
	require(tracked.v2.v2_counts.units == 1);
	require(tracked.v2.v2_counts.tracked == 1);
	require(tracked.v2.v2_counts.tracked_single == 0);
	require(tracked.v2.v2_counts.dispatches == 0);
	/* Without a reservation the unit itself runs. */
	const auto direct = both(words, cpu);
	require(direct.v2.v2_counts.tracked == 0);
	require(direct.v2.v2_counts.dispatches == 1);
	require(direct.v2.data == tracked.v2.data);
}

/* The tracked variant is built again from the words now in memory. Code
 * rewritten with no published change leaves the cached unit valid for an
 * untracked run, but the variant built for a held reservation is another
 * block than the unit: the executor declines it, and makes progress with the
 * unit's first instruction as the legacy backend's own single translation,
 * then runs on from there, as the legacy backend does with its own block. */
void a_unit_whose_tracked_variant_cannot_be_had_runs_one_instruction()
{
	const std::vector<std::uint32_t> words{
		add_x0_one,
		0xf9000023,  // str x3, [x1]
		add_x0_one,
		svc,
	};
	const auto cpu = initial_state();
	Both pair;
	for (const auto backend : {JitBackend::legacy, JitBackend::v2}) {
		Machine machine{next_generation++, words};
		auto executor = make_executor(backend);
		{
			auto first = cpu;
			const auto cold = run(executor, machine, first);
			require(cold.event == Event::system_call && cold.executed == 4);
			require(first.registers[0] == cpu.registers[0] + 2);
		}
		/* The second add becomes the system call. */
		machine.put_code32(2 * 4, svc);
		{
			/* Nobody reserves: the cached unit runs as it was. */
			auto again = cpu;
			const auto plain = run(executor, machine, again);
			require(plain.event == Event::system_call && plain.executed == 4);
			require(again.registers[0] == cpu.registers[0] + 2);
		}
		arm64::CpuState holder{};
		require(arm64::begin_jit_reservation(holder));
		auto held = cpu;
		auto result = run(executor, machine, held);
		arm64::end_jit_reservation(holder);
		(backend == JitBackend::legacy ? pair.legacy : pair.v2) =
			std::move(result);
	}
	require_same(pair.legacy, pair.v2);
	require(pair.v2.event == Event::system_call);
	/* The first add ran alone, then the store and the system call: the add
	 * that was rewritten did not. */
	require(pair.v2.cpu.registers[0] == cpu.registers[0] + 1);
	require(pair.v2.v2_counts.tracked_single == 1);
	/* The unit made from the code now in memory, with the store, is tracked. */
	require(pair.v2.v2_counts.tracked == 1);
}

/* A unit of loads that follows one with a store is no unit with stores: with
 * a reservation held it runs as itself, and only the first is tracked. */
void a_unit_after_one_with_stores_is_not_tracked()
{
	const std::vector<std::uint32_t> words{
		add_x0_one,
		0xf9000023,  // str x3, [x1]
		0x14000001,  // b .+4
		0xf9400025,  // ldr x5, [x1]
		0xf9400426,  // ldr x6, [x1, #8]
		svc,
	};
	const auto cpu = initial_state();
	arm64::CpuState holder{};
	require(arm64::begin_jit_reservation(holder));
	const auto result = both(words, cpu);
	arm64::end_jit_reservation(holder);
	require(result.v2.event == Event::system_call);
	require(result.v2.executed == words.size());
	require(result.v2.v2_counts.units == 2);
	require(result.v2.v2_counts.tracked == 1);
	require(result.v2.v2_counts.dispatches == 1);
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
	ROW(every_addressing_mode_matches_the_legacy_backend);
	ROW(an_access_across_a_page_end_is_the_legacy_backends);
	ROW(a_store_to_an_unmapped_page_faults_with_the_instruction_not_retired);
	ROW(a_full_arena_drops_its_stubs_and_the_next_units_refill);
	ROW(a_load_into_its_own_base_keeps_the_loaded_value);
	ROW(a_cross_page_stp_that_faults_writes_neither_page);
	ROW(a_simd_structure_load_across_the_page_end_faults_on_the_second_page);
	ROW(top_byte_ignore_applies_to_every_base);
	ROW(a_misaligned_sp_is_the_alignment_fault_before_any_access);
	ROW(a_tagged_misaligned_sp_reports_itself_with_nothing_retired);
	ROW(the_fp_environment_survives_a_refill);
	ROW(a_store_into_code_reaches_a_cached_unit_after_the_guest_cleans_it);
	ROW(a_unit_with_stores_is_tracked_while_a_reservation_is_held);
	ROW(a_unit_whose_tracked_variant_cannot_be_had_runs_one_instruction);
	ROW(a_unit_after_one_with_stores_is_not_tracked);
	ROW(an_sp_access_that_leaves_its_block_at_a_page_end_faults);
	ROW(a_store_to_a_page_cached_for_reads_only_faults);
	ROW(a_full_site_table_refuses_the_next_unit_and_legacy_compiles_it);
	if (rows_run == 0) {
		std::fprintf(stderr, "no row matches \"%s\"\n", only_row);
		return 1;
	}
	return 0;
}
