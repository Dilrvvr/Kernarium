// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * The v2 backend's memory access: the same guest programs run by an executor
 * with the v2 backend and by one with the legacy backend, which must leave the
 * same registers, memory, event, retired count and fault report. Each row
 * then states what the program must have done, so that a program that did
 * nothing in both would not pass.
 */
#include "arm64_jit_gadget_reference.hpp"

#include "cpu/arm64/jit/v2/v2_compiler.hpp"
#include "cpu/arm64/jit/v2/v2_memory.hpp"

#include <cstring>

using namespace uml::emulator::tests;

namespace {

using namespace v2_rows;
namespace v2 = uml::cpu::arm64::jit::v2;

void comparison_flags_survive_both_paths_to_a_conditional_select() {
    constexpr std::uint64_t load_value = 0x2299'4433'6677'88aaULL;
    for (const bool equal : {false, true}) {
        Machine machine{next_generation++,
            {0xeb02'003fU,  // cmp x1, x2
                0xf940'0003U,  // ldr x3, [x0]
                0x9a86'00a4U,  // csel x4, x5, x6, eq
                svc}};
        machine.put_data64(0x100, load_value);
        auto executor = make_executor();
        for (const bool warm : {false, true}) {
            auto cpu = initial_state();
            cpu.registers[0] = data_base + 0x100;
            cpu.registers[1] = 7;
            cpu.registers[2] = equal ? 7 : 8;
            cpu.registers[5] = 29;
            cpu.registers[6] = 31;
            const auto result = run(executor, machine, cpu);
            require(result.event == Event::system_call && result.executed == 4);
            require(result.cpu.registers[3] == load_value);
            require(result.cpu.registers[4] == (equal ? 29U : 31U) &&
                    result.cpu.nzcv == (equal ? 0x6000'0000U : 0x8000'0000U),
                "memory access changed the flags feeding the conditional select");
            require(
                result.v2_counts.dispatches == 1 && result.v2_counts.refills == (warm ? 0U : 1U));
        }
    }
}

void grouped_memory_writes_advertise_each_store_index() {
    for (const bool vectors : {false, true}) {
        const auto store = vectors ? 0x3d80'0000U : 0xf900'0000U;
        const auto load = store | 0x0040'0000U;
        for (const unsigned base : {1U, 31U}) {
            const auto operand = base << 5U;
            const std::array guest{add_x0_one, store | operand | 3U, store | operand | 0x404U,
                load | operand | 0x805U, svc};
            for (const auto mode : {v2::UnitMode::linked, v2::UnitMode::tracked}) {
                v2::UnitBuilder unit{code_base, guest.size(), false, mode};
                v2::lower_unit(unit, guest);
                require(unit.ok() && unit.uses_vectors() == vectors);
                require(unit.store_mask() == 0b00110U,
                    "grouped memory mask lost a store or included a non-store");
            }
        }
    }
}

/* Every integer load and store form, with every base and every register in
 * the guest map (the pinned ones, SP, x18 and x23-x29 that live in the
 * frame, and the zero register). */
void every_addressing_mode_matches_the_legacy_backend() {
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
    const auto result = compare_case(words, cpu);
    require(result.v2.event == Event::system_call);
    require(result.v2.executed == words.size());
    require_v2_ran(result.v2, words.size());
    /* The program did write. */
    Machine fresh{next_generation++, words};
    require(result.v2.data != fresh.data());
}

/* Cross-page scalar and pair accesses use both pages on the terminal path. */
void cross_page_accesses_match_the_gadget_reference() {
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
    const auto result = compare_with_gadgets(words, cpu);
    require(result.event == Event::system_call);
    require(result.executed == words.size());
    /* Every access crosses: each leaves its unit through the helper, and the
	 * run goes on in a unit of its own that begins after it, so that the
	 * units overlap (7, 6, 5, 4, 3, 2 and 1 instructions, the SVC in each).
	 * The load of the
	 * third and the pair after it share one probe, whose span crosses: the
	 * helper runs the first of them alone, and the pair is the first access
	 * of the next unit. */
    require(result.v2_counts.units == 7 && result.v2_counts.guest_instructions == 28);
    /* The pair stored x3 at the page end less 12 and x4 across the page end,
	 * after the crossing store of x3 there: the bytes are the pair's. */
    std::uint64_t at_pair = 0;
    std::uint64_t at_end = 0;
    std::memcpy(&at_pair, result.data.data() + page - 12, sizeof(at_pair));
    std::memcpy(&at_end, result.data.data() + page - 4, sizeof(at_end));
    require(at_pair == cpu.registers[3] && at_end == cpu.registers[4]);
    /* The loads before them saw the pattern across the end: x5 is the
	 * pattern's eight bytes there. */
    Machine fresh{next_generation++, words};
    std::uint64_t pattern = 0;
    std::memcpy(&pattern, fresh.data().data() + page - 4, sizeof(pattern));
    require(result.cpu.registers[5] == pattern);
}

void a_store_to_an_unmapped_page_faults_with_the_instruction_not_retired() {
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
            const auto result = compare_case(words, cpu);
            require(result.v2.event == Event::memory_fault);
            /* The three words before it retired, the access did not. */
            require(result.v2.executed == 3);
            require(result.v2.cpu.pc == code_base + 12);
            require(result.v2.cpu.registers[0] == 6);
            require(result.v2.fault_access == (load ? Access::read : Access::write));
            require(!result.v2.fault_alignment);
            require(result.v2.fault_address == (crossing ? unmapped : unmapped + 16));
            /* A fault does not run the instruction after it, which is
			 * compiled with it. */
            require(result.v2.v2_counts.guest_instructions == 5);
            require(load ? result.v2.cpu.registers[4] == cpu.registers[4]
                         : result.v2.data == result.reference.data);
            /* The last four bytes of the last page are the pattern's. */
            Machine fresh{next_generation++, words};
            require(std::memcmp(result.v2.data.data() + data_pages * page - 4,
                        fresh.data().data() + data_pages * page - 4, 4) == 0);
        }
    }
}

/* A full arena is recycled with its units' stubs: the units after the reset
 * take their misses through the records of their own stubs. Each unit touches
 * a page that no earlier one did, so each one misses. */
void a_full_arena_drops_its_stubs_and_the_next_units_refill() {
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
    const auto result = compare_case(words, cpu, [](Machine&) {}, units, 16 * 1024, 4 * units);
    require(result.v2.event == Event::system_call);
    require(result.v2.cpu.registers[1] == data_base + (units - 1) * page);
    /* The last unit's load read its page's first bytes. */
    std::uint64_t expected = 0;
    std::memcpy(&expected, result.v2.data.data() + (units - 1) * page, sizeof(expected));
    require(result.v2.cpu.registers[2] == expected);
    require(result.v2.v2_counts.units >= units);
    require(result.v2.v2_counts.arena_resets >= 1);
}

/* The records of a unit's stubs are bounded by the arena's size: units dense
 * in accesses (24 loads each here, on two alternating bases so that none
 * shares a probe with its neighbour, an arena of 16 KiB) fill the table, and
 * the unit that would take it past its capacity recycles the cache, as a full
 * arena does, and is placed: none is refused and none runs as a legacy block. */
void a_full_site_table_recycles_the_cache_as_a_full_arena_does() {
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
    const auto result = compare_case(words, cpu, [](Machine&) {}, data_pages, 16 * 1024, 4 * units);
    require(result.v2.event == Event::system_call);
    require(result.v2.executed == words.size());
    require(result.v2.v2_counts.site_table_resets >= 1);
    require(result.v2.v2_counts.units >= units);
    /* The last load of every unit reads through x7. */
    std::uint64_t last = 0;
    std::memcpy(&last, result.v2.data.data() + 0x180, sizeof(last));
    require(result.v2.cpu.registers[2] == last);
}

/* No cached memory unit fits a site table of zero. The single arena has
 * its own site, so the loads recover without ever cycling the cache. */
void a_unit_that_an_empty_table_cannot_hold_recovers_without_recycling() {
    constexpr std::size_t units = 6;
    constexpr std::size_t loads = 24;
    std::vector<std::uint32_t> words;
    for (std::size_t unit = 0; unit < units; ++unit) {
        for (std::size_t load = 0; load < loads; ++load)
            words.push_back(load % 2 == 0 ? 0xf9400022   // ldr x2, [x1]
                                          : 0xf94000e2); // ldr x2, [x7]
        words.push_back(0x14000001);                        // b .+4
    }
    words.push_back(svc);
    JitExecutorDiagnosticsOptions options;
    options.v2_site_capacity = 0;
    auto executor = JitExecutor{JitExecutorOptions{}, options};
    Machine machine{next_generation++, words, data_pages};
    auto cpu = initial_state();
    cpu.registers[7] = data_base + 0x180;
    const auto result = run(executor, machine, cpu, words.size());
    require(result.event == Event::system_call);
    require(result.executed == words.size());
    require(result.v2_counts.single_units == units * loads && result.v2_counts.units == units + 1,
        "an oversized site request did not recover its loads in v2");
    std::uint64_t last = 0;
    std::memcpy(&last, result.data.data() + 0x180, sizeof(last));
    require(result.cpu.registers[2] == last);
    require(executor.cache_validation_diagnostics().v2_placement_failures == units * loads);
    require(result.v2_counts.site_table_resets == 0 && result.v2_counts.arena_resets == 0);
}

/* A load into its own base keeps the loaded value and moves nothing; a store
 * of its base writes the old value and moves it (the legacy decoder's rule
 * for these encodings, which the architecture leaves unpredictable). */
void a_load_into_its_own_base_keeps_the_loaded_value() {
    const std::vector<std::uint32_t> words{
        0xaa0103e6,  // mov x6, x1
        0xf8408421,  // ldr x1, [x1], #8   (rt == rn)
        0xf9000023,  // str x3, [x1]       (x1 is the loaded value: unused)
        svc,
    };
    /* The store uses the loaded x1 as an address: keep it mapped by making
	 * the data at x1 an address of the data page. */
    auto cpu = initial_state();
    const auto prepare = [&](Machine& machine) { machine.put_data64(0x100, data_base + 0x200); };
    const auto first = compare_case(words, cpu, prepare);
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
    for (const auto& overlap : overlaps) {
        const auto alone = compare_case({overlap.word, svc}, initial_state());
        require(alone.v2.event == Event::system_call);
        require(alone.v2.executed == 2);
        /* The access and the SVC were compiled, and none left for the
		 * helper. */
        require_v2_ran(alone.v2, 2);
        require(alone.v2.v2_counts.terminals == 0);
        std::uint64_t expected = overlap.writeback;
        if (overlap.value_at != 0)
            std::memcpy(
                &expected, pattern.data() + (overlap.value_at - data_base), sizeof(expected));
        require(alone.v2.cpu.registers[1] == expected);
    }
}

/* The one access of a pair that crosses into an unmapped page faults before
 * the other register is stored: neither page is written. */
void a_cross_page_stp_that_faults_writes_neither_page() {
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
    const auto result = compare_case(words, cpu);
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
        const auto stored = compare_case(words, cpu);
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
void an_sp_access_that_leaves_its_block_at_a_page_end_faults() {
    struct Row final {
        std::uint32_t word;
        Access access;
    };
    const std::array rows{
        Row{0xa9409fe6, Access::read},   // ldp x6, x7, [sp, #8]
        Row{0xf840c3e8, Access::read},   // ldur x8, [sp, #12]
        Row{0xa90093e3, Access::write},  // stp x3, x4, [sp, #8]
    };
    for (const auto& row : rows) {
        /* The first two words cache the page for reads and writes; the
		 * add between them and the row keeps the row from sharing the
		 * load's probe as a run. */
        const std::vector<std::uint32_t> words{0xf90003e3,  // str x3, [sp]
            0xf94003e5,  // ldr x5, [sp]
            0x91000529,  // add x9, x9, #1
            row.word, svc};
        auto cpu = initial_state();
        cpu.sp = unmapped - 16;
        const auto result = compare_case(words, cpu);
        require(result.v2.event == Event::memory_fault);
        require(result.v2.executed == 3);
        require(result.v2.fault_address == unmapped);
        require(result.v2.fault_access == row.access);
        /* The five words were compiled, and the access that leaves its
		 * page is the one that went to the helper. */
        require_v2_ran(result.v2, 5);
        require(result.v2.v2_counts.terminals == 1);
    }
}

/* A page cached for reads is not writable by that: the store after the load
 * probes the write half, misses, and faults at its own PC with the load
 * retired. With the write grant the same store goes through. */
void a_store_to_a_page_cached_for_reads_only_faults() {
    const std::vector<std::uint32_t> words{
        0xf9400025,  // ldr x5, [x1]
        0xf9000023,  // str x3, [x1]
        svc,
    };
    const auto cpu = initial_state();
    const auto read_only = compare_case(words, cpu, [](Machine&) {}, data_pages, 0, 64, false);
    require(read_only.v2.event == Event::memory_fault);
    require(read_only.v2.executed == 1 && read_only.v2.cpu.pc == code_base + 4);
    require(read_only.v2.fault_access == Access::write);
    require(read_only.v2.fault_address == cpu.registers[1]);
    /* The load, the store and the SVC were compiled; the store went to the
	 * helper. */
    require_v2_ran(read_only.v2, 3);
    require(read_only.v2.v2_counts.terminals == 1);
    Machine fresh{next_generation++, words};
    require(read_only.v2.data == fresh.data());
    const auto writable = compare_case(words, cpu);
    require(writable.v2.event == Event::system_call);
    require(writable.v2.executed == words.size());
    require_v2_ran(writable.v2, 3);
    require(writable.v2.v2_counts.terminals == 0);
    std::uint64_t stored = 0;
    std::memcpy(&stored, writable.v2.data.data() + 0x100, sizeof(stored));
    require(stored == cpu.registers[3]);
}

/* At SP = page + 4080, the earlier LDR caches the page. The 64-byte LD1
 * reaches the next page and faults there without retiring. */
void a_simd_structure_load_across_the_page_end_faults_on_the_second_page() {
    const std::vector<std::uint32_t> words{
        0xf94003e5,  // ldr x5, [sp]
        0x4c4023e0,  // ld1 {v0.16b-v3.16b}, [sp]
        svc,
    };
    auto cpu = initial_state();
    cpu.sp = unmapped - 16;
    const auto result = compare_with_gadgets(words, cpu);
    require(result.event == Event::memory_fault);
    /* The ldr retired in the unit; the ld1 retired nothing. */
    require(result.executed == 1);
    require(result.cpu.pc == code_base + 4);
    require(result.fault_access == Access::read);
    require(result.fault_address == unmapped);
    /* The three words are v2's, and the ld1 left through its terminal
	 * exit. */
    require_v2_ran(result, 3);
    require(result.v2_counts.units == 1 && result.v2_counts.terminals == 1);
    /* The unit's ldr read the page: x5 is the data there. */
    require(result.cpu.registers[5] != cpu.registers[5]);
    for (const auto& lane : result.cpu.vectors)
        for (const auto byte : lane.bytes)
            require(byte == std::byte{0});
}

/* With top-byte-ignore on, an access through a tagged address of any base
 * reaches the untagged address; with it off, the tagged address is a fault. A
 * misaligned SP is still the alignment fault, and the fault reports the SP as
 * the guest holds it, tag included. */
void top_byte_ignore_applies_to_every_base() {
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
    const auto tagged = compare_case(words, cpu);
    require(tagged.v2.event == Event::system_call);
    require(tagged.v2.executed == words.size());
    /* The registers keep their tags. */
    require(tagged.v2.cpu.registers[1] == cpu.registers[1]);
    require(tagged.v2.cpu.sp == cpu.sp);
    /* The same program without top-byte-ignore faults at the first access. */
    cpu.tbi_enabled = false;
    const auto plain = compare_case(words, cpu);
    require(plain.v2.event == Event::memory_fault);
    require(plain.v2.executed == 0 && plain.v2.cpu.pc == code_base);
    require(plain.v2.fault_access == Access::read);
}

void a_misaligned_sp_is_the_alignment_fault_before_any_access() {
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
        for (const auto& row : rows) {
            /* The page is cached for reads and writes first (x1 is in it),
			 * so that the access finds its entry: the alignment check is
			 * the unit's own, not the refill's. */
            const std::vector<std::uint32_t> words{0xf9000023,  // str x3, [x1]
                0xf9400025,  // ldr x5, [x1]
                row.word, svc};
            auto cpu = initial_state();
            cpu.sp = (tbi ? tag : 0) | (data_base + 0x808);
            cpu.tbi_enabled = tbi;
            const auto result = compare_case(words, cpu);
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
    const auto result = compare_case(words, cpu);
    require(result.v2.event == Event::system_call);
}

/* With top-byte-ignore on and a tagged, misaligned SP, STP X0, X1, [SP] is the
 * alignment fault, as the first instruction of the run: it reports the SP as
 * the guest holds it, tag included, and retires nothing. */
void a_tagged_misaligned_sp_reports_itself_with_nothing_retired() {
    const std::vector<std::uint32_t> words{
        0xa90007e0,  // stp x0, x1, [sp]
        svc,
    };
    auto cpu = initial_state();
    cpu.tbi_enabled = true;
    cpu.sp = tag | (data_base + 0x808);
    const auto result = compare_case(words, cpu);
    require(result.v2.event == Event::memory_fault);
    require(result.v2.executed == 0 && result.v2.cpu.pc == code_base);
    require(result.v2.fault_alignment && result.v2.fault_access == Access::write);
    require(result.v2.fault_address == cpu.sp);
    require(result.v2.cpu.sp == cpu.sp);
    require(result.v2.v2_counts.units == 1);
}

/* A guest with FPCR.FZ and a flag in FPSR keeps both across a refill, and the
 * floating-point words around it run as they do on the legacy backend. */
void the_fp_environment_survives_a_refill() {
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
    const auto result = compare_case(words, cpu);
    require(result.v2.event == Event::system_call);
    require(result.v2.executed == words.size());
    /* FZ flushed the denormal input: IDC is set, the product is zero. */
    require((result.v2.cpu.registers[4] & 0x80U) != 0);
    std::uint64_t product = 1;
    std::memcpy(&product, result.v2.cpu.vectors[3].bytes.data(), sizeof(product));
    require(product == 0);
    /* The write of FPCR ends its unit, the branch the next, and the unit with
	 * the load ran through a refill. */
    require_v2_ran(result.v2, words.size());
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
void a_store_into_code_reaches_a_cached_unit_after_the_guest_cleans_it() {
    Both pair;
    Machine machine{next_generation++, code_store_program};
    auto executor = make_executor();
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
    pair.v2 = second;
    Machine control{next_generation++, code_store_program};
    auto initial = initial_state();
    initial.registers[0] = 0;
    auto gadgets = uml::cpu::make_cpu_engine(uml::cpu::EngineKind::gadgets);
    StaticGuestMemory reference_memory;
    require_same(gadget_result(*gadgets, reference_memory, control, initial), pair.v2);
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
 * store then runs as its tracked unit, the same words lowered with the range
 * of each store recorded. */
void a_unit_with_stores_is_tracked_while_a_reservation_is_held() {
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
    const auto tracked = compare_case(words, cpu);
    arm64::end_jit_reservation(holder);
    require(tracked.v2.event == Event::system_call);
    require(tracked.v2.executed == words.size());
    /* The unit and its tracked unit were made, the tracked one ran, and the
	 * legacy backend had no part. */
    require(tracked.v2.v2_counts.units == 2);
    require(tracked.v2.v2_counts.tracked_units == 1);
    require(tracked.v2.v2_counts.dispatches == 1);
    /* Without a reservation the unit itself runs. */
    const auto direct = compare_case(words, cpu);
    require(direct.v2.v2_counts.units == 1);
    require(direct.v2.v2_counts.tracked_units == 0);
    require(direct.v2.v2_counts.dispatches == 1);
    require(direct.v2.data == tracked.v2.data);
}

/* The tracked unit is made from the words now in memory. Code rewritten with
 * no published change leaves the cached unit valid for an untracked run, but
 * the unit made for a held reservation reads the code as it is, and runs
 * what the guest now holds, as the legacy backend does with the single
 * translation of the unit's first instruction and then the block after it. */
void a_tracked_unit_is_made_from_the_code_now_in_memory() {
    const std::vector<std::uint32_t> words{
        add_x0_one,
        0xf9000023,  // str x3, [x1]
        add_x0_one,
        svc,
    };
    const auto cpu = initial_state();
    Both pair;
    Machine machine{next_generation++, words};
    auto executor = make_executor();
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
    pair.v2 = std::move(result);
    auto updated = words;
    updated[2] = svc;
    Machine control{next_generation++, updated};
    const auto initial = cpu;
    auto gadgets = uml::cpu::make_cpu_engine(uml::cpu::EngineKind::gadgets);
    StaticGuestMemory reference_memory;
    require_same(gadget_result(*gadgets, reference_memory, control, initial), pair.v2);
    require(pair.v2.event == Event::system_call);
    /* The first add ran, then the store and the system call: the add that
	 * was rewritten did not. */
    require(pair.v2.cpu.registers[0] == cpu.registers[0] + 1);
    /* One tracked unit of the code now in memory ran it all. */
    require(pair.v2.v2_counts.tracked_units == 1);
}

/* A change to guest code that the guest publishes retires the tracked unit of
 * the words it rewrote together with the unit: both are cached under keys
 * that name the same code, which the range of the change names too. A
 * reservation held again then runs the new word, where a unit that stayed
 * would run the old one. */
void a_code_change_retires_the_tracked_unit_of_the_words_it_rewrote() {
    const std::vector<std::uint32_t> words{
        0xf9000023,  // str x3, [x1]
        add_x0_one,
        add_x0_one,
        svc,
    };
    constexpr std::uint32_t add_x0_two = 0x9100'0800U;
    const auto cpu = initial_state();
    Both pair;
    Machine machine{next_generation++, words};
    auto executor = make_executor();
    arm64::CpuState holder{};
    require(arm64::begin_jit_reservation(holder));
    {
        auto first = cpu;
        const auto before = run(executor, machine, first);
        require(before.event == Event::system_call && before.executed == 4);
        require(first.registers[0] == cpu.registers[0] + 2);
        require(before.v2_counts.tracked_units == 1);
    }
    machine.change_code32(2 * 4, add_x0_two);
    auto again = cpu;
    auto result = run(executor, machine, again);
    arm64::end_jit_reservation(holder);
    pair.v2 = std::move(result);
    auto updated = words;
    updated[2] = add_x0_two;
    Machine control{next_generation++, updated};
    const auto initial = cpu;
    auto gadgets = uml::cpu::make_cpu_engine(uml::cpu::EngineKind::gadgets);
    StaticGuestMemory reference_memory;
    require_same(gadget_result(*gadgets, reference_memory, control, initial), pair.v2);
    require(pair.v2.event == Event::system_call);
    /* The first add and the one that replaced the second. */
    require(pair.v2.cpu.registers[0] == cpu.registers[0] + 3);
    /* The unit and its tracked unit were retired, and the tracked unit made
	 * again from the new word. */
    require(pair.v2.v2_counts.units_retired == 2);
    require(pair.v2.v2_counts.tracked_units == 1);
}

/* Exercise caps below one store and caps that admit a tracked prefix.
 * A store that cannot fit even by itself fails before it retires. */
void a_tracked_unit_the_builder_cannot_hold_recovers_or_fails_at_its_pc() {
    const std::vector<std::uint32_t> words{
        add_x0_one,
        0xf9000023,  // str x3, [x1]
        0xa9001043,  // stp x3, x4, [x2]
        add_x0_one,
        svc,
    };
    auto cpu = initial_state();
    cpu.registers[2] = data_base + 0x80;
    arm64::CpuState holder{};
    require(arm64::begin_jit_reservation(holder));
    bool shortened = false;
    bool exhausted = false;
    for (std::size_t cap = 4; cap <= 80; cap += 2) {
        JitExecutorDiagnosticsOptions options;
        options.v2_builder_words = cap;
        Machine machine{next_generation++, words};
        auto executor = JitExecutor{JitExecutorOptions{}, options};
        auto state = cpu;
        const auto result = run(executor, machine, state);
        Machine control{next_generation++, words};
        auto gadgets = uml::cpu::make_cpu_engine(uml::cpu::EngineKind::gadgets);
        StaticGuestMemory reference_memory;
        const auto expected = gadget_result(*gadgets, reference_memory, control, cpu);
        const auto diagnostics = executor.cache_validation_diagnostics();
        auto writes = Machine{next_generation++, words}.data();
        if (result.executed >= 2U)
            std::memcpy(writes.data() + 0x100, &cpu.registers[3], 8U);
        if (result.executed >= 3U)
            std::memcpy(writes.data() + 0x80, &cpu.registers[3], 16U);
        require(result.data == writes, "tracked capacity recovery lost the store prefix");
        if (result.event == Event::fatal) {
            exhausted = true;
            require(diagnostics.v2_builder_failures != 0 && result.executed < 3U &&
                result.cpu.pc == code_base + 4U * result.executed);
            require(
                result.cpu.registers[0] == cpu.registers[0] + (result.executed != 0U ? 1U : 0U));
        } else {
            require_same(expected, result);
            require(result.event == Event::system_call && result.executed == words.size() &&
                result.cpu.registers[0] == cpu.registers[0] + 2U);
            shortened = shortened ||
                (result.v2_counts.tracked_units != 0 && result.v2_counts.prefix_relowers != 0);
        }
    }
    arm64::end_jit_reservation(holder);
    require(shortened && exhausted);
}

/* A unit of loads that follows one with a store is no unit with stores: with
 * a reservation held it runs as itself, and only the first is tracked. */
void a_unit_after_one_with_stores_is_not_tracked() {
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
    const auto result = compare_case(words, cpu);
    arm64::end_jit_reservation(holder);
    require(result.v2.event == Event::system_call);
    require(result.v2.executed == words.size());
    /* The first unit and its tracked unit, and the unit of loads. */
    require(result.v2.v2_counts.units == 3);
    require(result.v2.v2_counts.tracked_units == 1);
    /* The tracked unit and the unit of loads. */
    require(result.v2.v2_counts.dispatches == 2);
}

/* A miss in the executor's TLB is filled through the execution context the
 * executor holds, which resolves the page in the generation's own state and
 * not through the calling thread's address space and active generation. The
 * TLB takes the context the executor makes at the first begin_execution of a
 * generation, and takes the one that replaces it, for both backends. */
void a_tlb_miss_is_filled_through_the_executors_execution_context() {
    const std::vector<std::uint32_t> words{
        0xf9400025,  // ldr x5, [x1]
        svc,
    };
    auto executor = make_executor();
    /* No run has made a context yet. */
    require(!executor.tlb_fills_through_execution_context());
    /* Two address spaces' generations, one after the other: the second
	 * replaces the context the first made. */
    for (std::size_t round = 0; round < 3; ++round) {
        Machine machine{next_generation++, words};
        auto cpu = initial_state();
        const auto result = run(executor, machine, cpu);
        require(result.event == Event::system_call);
        std::uint64_t pattern = 0;
        std::memcpy(&pattern, machine.data().data() + 0x100, sizeof(pattern));
        require(result.cpu.registers[5] == pattern);
        require(executor.tlb_fills_through_execution_context());
    }
}

/* LDR and STR of x[rt] at [x[rn], #offset] (a multiple of 8), LDR and STR of
 * q[rt] (a multiple of 16), and the pairs of either at [x[rn], #offset]. */
constexpr std::uint32_t access_x(bool load, unsigned rt, unsigned rn, unsigned offset) {
    return (load ? 0xf940'0000U : 0xf900'0000U) | ((offset / 8U) << 10U) | (rn << 5U) | rt;
}

constexpr std::uint32_t access_q(bool load, unsigned rt, unsigned rn, unsigned offset) {
    return (load ? 0x3dc0'0000U : 0x3d80'0000U) | ((offset / 16U) << 10U) | (rn << 5U) | rt;
}

constexpr std::uint32_t pair_x(bool load, unsigned rt, unsigned rt2, unsigned rn, unsigned offset) {
    return (load ? 0xa940'0000U : 0xa900'0000U) | (((offset / 8U) & 0x7fU) << 15U) | (rt2 << 10U) |
        (rn << 5U) | rt;
}

constexpr std::uint32_t pair_q(bool load, unsigned rt, unsigned rt2, unsigned rn, unsigned offset) {
    return (load ? 0xad40'0000U : 0xad00'0000U) | (((offset / 16U) & 0x7fU) << 15U) | (rt2 << 10U) |
        (rn << 5U) | rt;
}

/* One shape of run: `count` accesses, one `step` bytes after the other. */
struct RunShape final {
    const char* name;
    bool load;
    bool pair;
    bool vector;
    bool virtual_registers;
    bool sp_base;
    unsigned step;
};

[[nodiscard]] std::vector<std::uint32_t> run_words(const RunShape& shape, unsigned count) {
    /* The registers that live in the frame, and the pinned ones. */
    constexpr std::array<unsigned, 8> frame{18, 23, 24, 25, 26, 27, 29, 19};
    const unsigned base = shape.sp_base ? 31U : shape.virtual_registers ? 28U : 1U;
    std::vector<std::uint32_t> words;
    for (unsigned index = 0; index < count; ++index) {
        const unsigned offset = index * shape.step;
        const unsigned first = shape.virtual_registers ? frame[index]
            : shape.pair                               ? 5U + 2U * index
                                                       : 5U + index;
        if (shape.vector && shape.pair)
            words.push_back(pair_q(shape.load, 2U * index, 2U * index + 1U, base, offset));
        else if (shape.vector)
            words.push_back(access_q(shape.load, index, base, offset));
        else if (shape.pair)
            words.push_back(pair_x(shape.load, first, first + 1U, base, offset));
        else
            words.push_back(access_x(shape.load, first, base, offset));
    }
    words.push_back(svc);
    return words;
}

[[nodiscard]] arm64::CpuState run_state(const RunShape& shape, std::uint64_t address) {
    auto cpu = initial_state();
    if (shape.sp_base)
        cpu.sp = address;
    else
        cpu.registers[shape.virtual_registers ? 28 : 1] = address;
    for (unsigned index = 0; index < 32; ++index)
        for (unsigned byte = 0; byte < 16; ++byte)
            cpu.vectors[index].bytes[byte] = static_cast<std::byte>(0x10U * index + byte + 1U);
    return cpu;
}

const std::array<RunShape, 9> run_shapes{{
    {"loads", true, false, false, false, false, 8},
    {"stores", false, false, false, false, false, 8},
    {"load pairs", true, true, false, false, false, 16},
    {"store pairs", false, true, false, false, false, 16},
    {"vector loads", true, false, true, false, false, 16},
    {"vector store pairs", false, true, true, false, false, 32},
    {"loads through frame registers", true, false, false, true, false, 8},
    {"stores through frame registers", false, false, false, true, false, 8},
    {"store pairs through SP", false, true, false, false, true, 16},
}};

/* A run of two to eight accesses whose span reaches the next page, wherever
 * the page end falls among them: the result is the legacy backend's, and a
 * run long enough for a straddle runs each access behind a probe of its own,
 * so that no access leaves through the helper. */
void a_run_across_a_page_end_runs_each_access_behind_its_own_probe() {
    for (const auto& shape : run_shapes) {
        for (unsigned count = 2; count <= 8; ++count) {
            const auto words = run_words(shape, count);
            const bool straddled =
                shape.sp_base || count * shape.step >= v2::run_straddle_minimum_span;
            for (unsigned before = 0; before <= count; ++before) {
                /* `before` accesses end at the page end. SP is 16-aligned. */
                const auto distance = std::uint64_t{before} * shape.step;
                if (shape.sp_base && distance % 16U != 0U)
                    continue;
                const auto address = data_base + page - distance;
                const auto result = compare_case(words, run_state(shape, address));
                require(result.v2.event == Event::system_call);
                if (!straddled)
                    continue;
                if (result.v2.v2_counts.units != 1 || result.v2.v2_counts.terminals != 0)
                    std::fprintf(stderr,
                        "%s: %u accesses, %u before the page end: "
                        "units %llu terminals %llu ran %llu\n",
                        shape.name, count, before, (unsigned long long)result.v2.v2_counts.units,
                        (unsigned long long)result.v2.v2_counts.terminals,
                        (unsigned long long)result.v2.v2_counts.guest_instructions);
                require(result.v2.v2_counts.units == 1 && result.v2.v2_counts.terminals == 0);
                /* The accesses and the SVC that ends the program. */
                require_v2_ran(result.v2, count + 1);
            }
        }
    }
}

/* The same runs with the page after the page end unmapped: the accesses
 * before the one that reaches it have run, and the fault is that access's, at
 * its own address, with exactly the accesses before it retired. */
void a_run_that_reaches_an_unmapped_page_faults_at_the_access_that_does() {
    for (const auto& shape : run_shapes) {
        for (unsigned count = 2; count <= 8; ++count) {
            const auto words = run_words(shape, count);
            for (unsigned before = 1; before < count; ++before) {
                const auto distance = std::uint64_t{before} * shape.step;
                if (shape.sp_base && distance % 16U != 0U)
                    continue;
                const auto result = compare_case(words, run_state(shape, unmapped - distance));
                require(result.v2.event == Event::memory_fault);
                require(result.v2.executed == before);
                require(result.v2.cpu.pc == code_base + 4U * before);
                require(result.v2.fault_address == unmapped);
                require(result.v2.fault_access == (shape.load ? Access::read : Access::write));
                /* The access that faulted went to the helper, once, and
				 * the accesses before it stayed in the unit (a run too
				 * short for a straddle leaves after each access). */
                if (shape.sp_base || count * shape.step >= v2::run_straddle_minimum_span)
                    require(result.v2.v2_counts.units == 1 && result.v2.v2_counts.terminals == 1);
            }
        }
    }
}

/* Three stores of eight bytes that begin sixteen bytes before an unmapped
 * page: the first two are visible, the third faults at the page with the
 * program counter at the third, and two instructions retired. */
void three_stores_before_an_unmapped_page_leave_the_first_two_visible() {
    const std::vector<std::uint32_t> words{
        access_x(false, 3, 1, 0),
        access_x(false, 4, 1, 8),
        access_x(false, 5, 1, 16),
        svc,
    };
    auto cpu = initial_state();
    cpu.registers[1] = unmapped - 16;
    const auto result = compare_case(words, cpu);
    require(result.v2.event == Event::memory_fault);
    require(result.v2.executed == 2);
    require(result.v2.cpu.pc == code_base + 8);
    require(result.v2.fault_address == unmapped);
    require(result.v2.fault_access == Access::write);
    std::uint64_t first = 0;
    std::uint64_t second = 0;
    std::memcpy(&first, result.v2.data.data() + data_pages * page - 16, 8);
    std::memcpy(&second, result.v2.data.data() + data_pages * page - 8, 8);
    require(first == cpu.registers[3] && second == cpu.registers[4]);
}

/* The same with three stores of sixteen bytes, a run long enough for its
 * accesses to run in the unit: the two before the page are visible, the fault
 * is the third's, and the helper ran only that one. */
void three_vector_stores_before_an_unmapped_page_leave_the_first_two_visible() {
    const std::vector<std::uint32_t> words{
        access_q(false, 0, 1, 0),
        access_q(false, 1, 1, 16),
        access_q(false, 2, 1, 32),
        svc,
    };
    auto cpu = run_state(run_shapes[4], unmapped - 32);
    const auto result = compare_case(words, cpu);
    require(result.v2.event == Event::memory_fault);
    require(result.v2.executed == 2);
    require(result.v2.cpu.pc == code_base + 8);
    require(result.v2.fault_address == unmapped);
    require(result.v2.fault_access == Access::write);
    for (unsigned register_index = 0; register_index < 2; ++register_index) {
        const auto at = data_pages * page - 32 + 16 * register_index;
        require(std::memcmp(
                    result.v2.data.data() + at, cpu.vectors[register_index].bytes.data(), 16) == 0);
    }
    require(result.v2.v2_counts.units == 1 && result.v2.v2_counts.terminals == 1);
}

/* An access of a run that itself crosses a page end is the helper's whatever
 * the probe of the run says, in mapped pages and at an unmapped one. */
void a_member_that_crosses_a_page_end_leaves_through_the_helper() {
    const std::vector<std::uint32_t> words{
        access_q(true, 0, 1, 0),
        0x3cc0'8021U,  // ldur q1, [x1, #8]
        access_q(true, 2, 1, 32),
        svc,
    };
    {
        auto cpu = initial_state();
        cpu.registers[1] = data_base + page - 16;
        const auto result = compare_case(words, cpu);
        require(result.v2.event == Event::system_call);
        require(result.v2.executed == words.size());
        require(result.v2.v2_counts.terminals == 1);
        /* The middle access took the bytes of both pages. */
        std::array<std::byte, 16> crossing{};
        std::memcpy(crossing.data(), result.v2.data.data() + page - 8, 16);
        require(std::memcmp(crossing.data(), result.v2.cpu.vectors[1].bytes.data(), 16) == 0);
    }
    {
        auto cpu = initial_state();
        cpu.registers[1] = unmapped - 16;
        const auto result = compare_case(words, cpu);
        require(result.v2.event == Event::memory_fault);
        require(result.v2.executed == 1 && result.v2.cpu.pc == code_base + 4);
        require(result.v2.fault_address == unmapped);
        require(result.v2.fault_access == Access::read);
        require(result.v2.v2_counts.terminals == 1);
    }
}

/* The run's own check of SP stays in front of everything: a misaligned SP
 * whose run reaches the next page is the alignment fault, with nothing
 * stored. */
void a_misaligned_sp_before_a_page_end_is_the_alignment_fault() {
    const std::vector<std::uint32_t> words{
        pair_x(false, 3, 4, 31, 0),
        pair_x(false, 5, 6, 31, 16),
        pair_x(false, 7, 8, 31, 32),
        svc,
    };
    auto cpu = initial_state();
    cpu.sp = data_base + page - 24;
    const auto result = compare_case(words, cpu);
    require(result.v2.event == Event::memory_fault);
    require(result.v2.fault_alignment);
    require(result.v2.executed == 0 && result.v2.cpu.pc == code_base);
    require(result.v2.fault_address == cpu.sp);
    Machine fresh{next_generation++, words};
    require(result.v2.data == fresh.data());
}

/* A unit that has no room for the straddle of every run is placed with the
 * ones that fit: the runs after them leave through the helper when they
 * cross, as they did, and the result is the legacy backend's. The builder
 * holds a record for every straddle of a unit of 64 instructions, so the row
 * cuts its records to the number of instructions. */
void a_unit_with_more_runs_than_straddles_still_runs_across_a_page_end() {
    std::vector<std::uint32_t> words;
    for (unsigned run = 0; run < 21; ++run) {
        const unsigned base = run % 2U == 0U ? 1U : 2U;
        for (unsigned member = 0; member < 3; ++member)
            words.push_back(access_q(true, member, base, 16 * member));
    }
    words.push_back(svc);
    auto cpu = initial_state();
    cpu.registers[1] = data_base + page - 16;
    cpu.registers[2] = data_base + page - 16;
    const auto result = compare_case(
        words, cpu, [](Machine&) {}, data_pages, 0, 64, true,
        JitExecutorDiagnosticsOptions{.v2_builder_sites = v2::maximum_unit_instructions});
    require(result.v2.event == Event::system_call);
    /* The straddles that fit spare their runs the helper; the others do not. */
    require(result.v2.v2_counts.terminals > 0 && result.v2.v2_counts.terminals < 21);
}

/* Runs of eight single bytes five apart, a span of 36: the page end falls
 * between any two of them, and a run whose last byte is the first of the next
 * page crosses while one that ends at the page end does not. */
void a_run_of_bytes_crosses_exactly_when_its_last_byte_does() {
    std::vector<std::uint32_t> words;
    for (unsigned index = 0; index < 8; ++index)
        words.push_back(0x3940'0000U | ((5U * index) << 10U) | (1U << 5U) |
            (5U + index));  // ldrb w[5+index], [x1, #5*index]
    words.push_back(svc);
    for (unsigned before = 30; before <= 40; ++before) {
        auto cpu = initial_state();
        cpu.registers[1] = data_base + page - before;
        const auto result = compare_case(words, cpu);
        require(result.v2.event == Event::system_call);
        require(result.v2.v2_counts.units == 1 && result.v2.v2_counts.terminals == 0);
        /* The eight loads and the SVC. */
        require_v2_ran(result.v2, 9);
    }
}

/* The selector's last byte is the run's: two byte loads 31 apart (a span of
 * 32, which has no straddle) and 32 apart (33, which has one). A run that ends
 * on the last byte of the page is served by its own stub's refill, one unit
 * and no terminal, whichever the span; a run one byte past it has the helper
 * run its first load when the span is 32, and each load behind its own probe,
 * with no refill of the run's stub, when it is 33. */
void the_selector_pins_the_last_byte_of_spans_32_and_33() {
    for (const unsigned last : {31U, 32U}) {
        const unsigned span = last + 1U;
        const std::vector<std::uint32_t> words{
            0x3940'0000U | (1U << 5U) | 5U,                   // ldrb w5, [x1]
            0x3940'0000U | (last << 10U) | (1U << 5U) | 6U,   // ldrb w6, [x1, #last]
            svc,
        };
        for (const bool fits : {true, false}) {
            auto cpu = initial_state();
            cpu.registers[1] = data_base + page - (fits ? span : span - 1U);
            const auto result = compare_case(words, cpu);
            require(result.v2.event == Event::system_call);
            const auto& counts = result.v2.v2_counts;
            if (fits) {
                require(counts.units == 1 && counts.terminals == 0 && counts.refills == 1 &&
                    counts.run_refills == 1);
            } else if (span == 32U) {
                require(counts.terminals == 1 && counts.run_refills == 1);
            } else {
                require(counts.units == 1 && counts.terminals == 0 && counts.run_refills == 0 &&
                    counts.refills >= 1);
            }
        }
    }
}

/* The stubs of the units placed after the cache is recycled are numbered from
 * the table the recycling emptied: a full table of units, and a full arena
 * (whose unit is placed again from an empty table), each in the middle of a run
 * of units that load, and every load of every unit is the guest's. */
void recycling_the_cache_numbers_the_next_units_sites_from_zero() {
    /* Fewer instructions than one slice of the guest's run. */
    constexpr std::size_t units = 200;
    std::vector<std::uint32_t> words;
    for (std::size_t index = 0; index < units; ++index) {
        words.push_back(0x91400421);  // add x1, x1, #1, lsl #12
        words.push_back(0xf9400022);  // ldr x2, [x1]
        words.push_back(0x8b020063);  // add x3, x3, x2
        words.push_back(0x14000001);  // b .+4
    }
    words.push_back(svc);
    for (const bool pool : {true, false}) {
        JitExecutorDiagnosticsOptions options;
        if (pool)
            options.v2_unit_capacity = 48;
        else
            options.code_arena_size = 16 * 1024;
        auto executor = JitExecutor{JitExecutorOptions{}, options};
        Machine machine{next_generation++, words, units};
        auto cpu = initial_state();
        cpu.registers[1] = data_base - page;
        cpu.registers[3] = 0;
        const auto result = run(executor, machine, cpu, 4 * units);
        require(result.event == Event::system_call);
        require(result.cpu.registers[1] == data_base + (units - 1) * page);
        /* The first word of each page, which each unit's load read. */
        std::uint64_t sum = 0;
        for (std::size_t unit = 0; unit < units; ++unit) {
            std::uint64_t word = 0;
            std::memcpy(&word, result.data.data() + unit * page, sizeof(word));
            sum += word;
        }
        require(result.cpu.registers[3] == sum);
        require(pool ? result.v2_counts.unit_pool_resets >= 1 : result.v2_counts.arena_resets >= 1);
    }
}

/* At the least arena a v2 geometry has (16 KiB) units of 64 loads in runs of
 * two are placed one after another across the resets of the arena and of the
 * table of records. Each is lowered with the straddles that fit and none is
 * refused: a run without one leaves through the helper when it crosses a page
 * end, and the result is the legacy backend's. */
void units_that_want_more_sites_than_fit_are_placed_at_the_least_arena() {
    constexpr std::size_t units = 12;
    std::vector<std::uint32_t> words;
    for (std::size_t unit = 0; unit < units; ++unit) {
        for (unsigned run = 0; run < 32; ++run) {
            const unsigned base = run % 2U == 0U ? 1U : 2U;
            words.push_back(0xf940'0000U | (base << 5U) | 5U);  // ldr x5, [xb]
            words.push_back(0xf940'0000U | (5U << 10U) | (base << 5U) | 6U); // ldr x6, [xb, #40]
        }
    }
    words.push_back(svc);
    auto cpu = initial_state();
    cpu.registers[1] = data_base + page - 20;
    cpu.registers[2] = data_base + page - 12;
    const auto result =
        compare_case(words, cpu, [](Machine&) {}, data_pages, 16 * 1024, 4 * units + 2000);
    require(result.v2.event == Event::system_call);
    require(result.v2.executed == words.size());
    /* The table of the stubs' records (256 of them at the least arena) held
	 * about two units: the cache was recycled, and each unit was placed
	 * again. */
    require(result.v2.v2_counts.arena_resets + result.v2.v2_counts.site_table_resets >= 1 &&
        result.v2.v2_counts.units >= units);
    /* A run with a straddle crosses the page end behind its own probes; the
	 * others (fewer than half of the 32 of a unit) leave through the helper. */
    require(result.v2.v2_counts.terminals < units * 32 / 2);
}

/* A table that holds a few units' records recycles the cache between them,
 * every time it fills, and each of the units that load is the guest's. */
void a_full_site_table_recycles_between_small_units() {
    constexpr std::size_t units = 200;
    std::vector<std::uint32_t> words;
    for (std::size_t index = 0; index < units; ++index) {
        words.push_back(0x91400421); // add x1, x1, #1, lsl #12
        words.push_back(0xf9400022); // ldr x2, [x1]
        words.push_back(0x8b020063); // add x3, x3, x2
        words.push_back(0x14000001); // b .+4
    }
    words.push_back(svc);
    JitExecutorDiagnosticsOptions options;
    options.v2_site_capacity = 8;
    auto executor = JitExecutor{JitExecutorOptions{}, options};
    Machine machine{next_generation++, words, units};
    auto cpu = initial_state();
    cpu.registers[1] = data_base - page;
    cpu.registers[3] = 0;
    const auto result = run(executor, machine, cpu, 4 * units);
    require(result.event == Event::system_call);
    require(result.cpu.registers[1] == data_base + (units - 1) * page);
    std::uint64_t sum = 0;
    for (std::size_t unit = 0; unit < units; ++unit) {
        std::uint64_t word = 0;
        std::memcpy(&word, result.data.data() + unit * page, sizeof(word));
        sum += word;
    }
    require(result.cpu.registers[3] == sum);
    /* Eight records, a unit of one each: a recycle for every eight units. */
    require(result.v2_counts.site_table_resets >= units / 8 - 1);
}

/* A frame on a page end: two stores through SP, 8 bytes each and 16 apart
 * from the lowest, a run of 16 bytes that is not in one 16-byte block, so its
 * span reaches the next page. Whether or not the run is long, a run through
 * SP gets a straddle: each store runs behind its own probe, and no store
 * leaves through the helper. */
void a_frame_on_a_page_end_is_crossed_without_the_helper() {
    const std::vector<std::uint32_t> words{
        0xf90007e1, // str x1, [sp, #8]
        0xf9000be2, // str x2, [sp, #16]
        svc,
    };
    for (const std::uint64_t below : {16U, 32U, 48U}) {
        auto cpu = initial_state();
        cpu.sp = data_base + page - below;
        cpu.registers[1] = 0x1111'1111'1111'1111ULL;
        cpu.registers[2] = 0x2222'2222'2222'2222ULL;
        const auto result = compare_case(words, cpu);
        require(result.v2.event == Event::system_call);
        require(result.v2.v2_counts.units == 1 && result.v2.v2_counts.terminals == 0);
        /* The two stores and the SVC. */
        require_v2_ran(result.v2, 3);
    }
}

/* The members of a straddle probe the half of the TLB entry their direction
 * names. The second page is read-only and its read half is warm, so that a
 * store that probed the read half would find the page and write it: a run of
 * loads takes the page through the read half, with no further refill, and a
 * run of stores faults at its second member, with the first stored. */
void a_straddle_probes_the_half_of_the_tlb_entry_of_its_direction() {
    constexpr std::uint64_t boundary = data_base + page;
    std::vector<std::unique_ptr<JitBacking>> backings;
    std::vector<std::unique_ptr<GenerationMapping>> mappings;
    /* The page above the data page, mapped read-only in each machine. */
    const auto read_only_page = [&](Machine& machine) {
        auto& backing = backings.emplace_back(std::make_unique<JitBacking>(1));
        std::vector<std::byte> pattern(page);
        for (std::size_t index = 0; index < pattern.size(); ++index)
            pattern[index] = static_cast<std::byte>(index * 5U + 9U);
        backing->put(0, pattern);
        mappings.push_back(std::make_unique<GenerationMapping>(
            machine.generation(), boundary, *backing, 1, PROT_READ, 0, false));
    };
    const auto state = [&] {
        auto cpu = initial_state();
        cpu.registers[1] = data_base + 0x100;
        cpu.registers[2] = boundary + 0x100;
        cpu.registers[3] = boundary - 8;
        cpu.registers[5] = 0x5555'5555'5555'5555ULL;
        cpu.registers[7] = 0x7777'7777'7777'7777ULL;
        return cpu;
    };
    /* The loads: both pages are cached for reading by the first two. */
    {
        const std::vector<std::uint32_t> words{
            access_x(true, 5, 1, 0),   // ldr x5, [x1]
            access_x(true, 6, 2, 0),   // ldr x6, [x2]
            add_x0_one,
            access_x(true, 7, 3, 0),   // ldr x7, [x3]
            access_x(true, 8, 3, 32),  // ldr x8, [x3, #32]
            svc,
        };
        const auto result = compare_case(words, state(), read_only_page, 1);
        require(result.v2.event == Event::system_call && result.v2.executed == words.size());
        require(result.v2.v2_counts.units == 1 && result.v2.v2_counts.terminals == 0);
        /* The two loads that cached the pages are the only refills. */
        require(result.v2.v2_counts.refills == 2 && result.v2.v2_counts.run_refills == 0);
        std::uint64_t first = 0;
        std::memcpy(&first, result.v2.data.data() + page - 8, sizeof(first));
        require(result.v2.cpu.registers[7] == first);
        require(result.v2.cpu.registers[8] != 0 && result.v2.cpu.registers[8] != first);
    }
    /* The stores: the first page is cached for writing by the store, the
     * second for reading by the load. */
    {
        backings.clear();
        mappings.clear();
        const std::vector<std::uint32_t> words{
            access_x(true, 6, 2, 0),    // ldr x6, [x2]
            access_x(false, 4, 1, 0),   // str x4, [x1]
            add_x0_one,
            access_x(false, 5, 3, 0),   // str x5, [x3]
            access_x(false, 7, 3, 32),  // str x7, [x3, #32]
            svc,
        };
        const auto result = compare_case(words, state(), read_only_page, 1);
        require(result.v2.event == Event::memory_fault);
        /* The load, the store, the add and the first of the run retired. */
        require(result.v2.executed == 4 && result.v2.cpu.pc == code_base + 16);
        require(result.v2.fault_access == Access::write);
        require(result.v2.fault_address == boundary + 24);
        std::uint64_t stored = 0;
        std::memcpy(&stored, result.v2.data.data() + page - 8, sizeof(stored));
        require(stored == 0x5555'5555'5555'5555ULL);
        /* Neither machine's read-only page was written. */
        require(backings.size() == 2);
        for (const auto& backing : backings) {
            std::vector<std::byte> bytes(page);
            backing->get(0, bytes);
            for (std::size_t index = 0; index < bytes.size(); ++index)
                require(bytes[index] == static_cast<std::byte>(index * 5U + 9U));
        }
    }
}

/* An access of a pair that crosses a page end is the helper's whatever the
 * entry of its page holds: a pair of a run whose first byte is in a page the
 * TLB holds and whose second half is in a page it does not is stored whole or
 * not at all, and the entry's key is that of the first byte while its index is
 * that of the last. The page above is the unmapped one for the store, a page
 * that nothing cached for the load, and the next mapped page for both. */
void a_pair_that_crosses_a_page_end_is_stored_or_loaded_whole_or_not_at_all() {
    for (const bool load : {false, true}) {
        const std::vector<std::uint32_t> words{
            access_x(true, 10, 1, 0),   // ldr x10, [x1]
            access_x(false, 11, 1, 0),  // str x11, [x1]
            add_x0_one,
            access_x(load, 3, 2, 0),         // x3, [x2]
            pair_x(load, 4, 5, 2, 24),       // x4, x5, [x2, #24]
            svc,
        };
        /* The page the first member is in is cached by the first two words. */
        for (const std::uint64_t end : {unmapped, data_base + page}) {
            auto cpu = initial_state();
            cpu.registers[1] = end - 0x100;
            cpu.registers[2] = end - 32;
            cpu.registers[4] = 0x4444'4444'4444'4444ULL;
            cpu.registers[5] = 0x5555'5555'5555'5555ULL;
            const auto result = compare_case(words, cpu);
            Machine fresh{next_generation++, words};
            const auto fresh_data = fresh.data();
            if (end == unmapped) {
                require(result.v2.event == Event::memory_fault);
                require(result.v2.executed == 4 && result.v2.cpu.pc == code_base + 16);
                require(result.v2.fault_address == unmapped);
                require(result.v2.fault_access == (load ? Access::read : Access::write));
                /* The pair wrote neither of its halves, or read neither. */
                require(std::memcmp(result.v2.data.data() + data_pages * page - 8,
                            fresh_data.data() + data_pages * page - 8, 8) == 0);
                if (load)
                    require(result.v2.cpu.registers[4] == cpu.registers[4] &&
                        result.v2.cpu.registers[5] == cpu.registers[5]);
            } else {
                require(result.v2.event == Event::system_call);
                require(result.v2.executed == words.size());
                std::uint64_t first = 0;
                std::uint64_t second = 0;
                std::memcpy(&first, result.v2.data.data() + page - 8, 8);
                std::memcpy(&second, result.v2.data.data() + page, 8);
                if (load) {
                    std::uint64_t first_before = 0;
                    std::uint64_t second_before = 0;
                    std::memcpy(&first_before, fresh_data.data() + page - 8, 8);
                    std::memcpy(&second_before, fresh_data.data() + page, 8);
                    require(result.v2.cpu.registers[4] == first_before &&
                        result.v2.cpu.registers[5] == second_before);
                } else {
                    require(first == cpu.registers[4] && second == cpu.registers[5]);
                }
            }
        }
    }
}

/* A member calls the shared probe with the guest's x30 waiting in the frame,
 * and the probe borrows two scratch registers and sets no flag. Runs whose base
 * is x9 or x30, whose data is x10, x28 (which lives in the frame) or x30, and
 * whose pairs hold x9 itself, leave every register and every flag as the gadget
 * reference does, whether both pages are cached, neither is, or the second
 * member faults. The guest's x30 may be what the first member loads, so the
 * second member's call spills the loaded value, not the one it entered with. */
void a_straddle_returns_the_guests_x9_x10_x30_and_flags() {
    struct Program final {
        const char* name;
        std::array<std::uint32_t, 2> run;
        unsigned base;
    };
    const std::array programs{
        Program{"stores", {access_x(false, 10, 9, 0), access_x(false, 28, 9, 32)}, 9},
        Program{"loads", {access_x(true, 10, 9, 0), access_x(true, 30, 9, 32)}, 9},
        Program{"store pairs", {pair_x(false, 30, 28, 9, 0), pair_x(false, 10, 9, 9, 32)}, 9},
        Program{"load pairs", {pair_x(true, 10, 28, 9, 0), pair_x(true, 30, 11, 9, 32)}, 9},
        /* x30 is the first member's: loaded before the second member's call
         * takes the link register, or stored by the first. */
        Program{"loads, x30 first", {access_x(true, 30, 9, 0), access_x(true, 10, 9, 32)}, 9},
        Program{"stores, x30 first", {access_x(false, 30, 9, 0), access_x(false, 10, 9, 32)}, 9},
        Program{
            "load pairs, x30 first", {pair_x(true, 30, 28, 9, 0), pair_x(true, 10, 11, 9, 32)}, 9},
        Program{"stores through x30", {access_x(false, 10, 30, 0), access_x(false, 9, 30, 32)}, 30},
        Program{"loads through x30", {access_x(true, 10, 30, 0), access_x(true, 28, 30, 32)}, 30},
        Program{"store pairs through x30",
            {pair_x(false, 9, 28, 30, 0), pair_x(false, 10, 11, 30, 32)}, 30},
    };
    enum class Meets { cached, refilled, faulted };
    for (const auto& program : programs) {
        for (const std::uint32_t flags : {0xf000'0000U, 0x5000'0000U}) {
            for (const auto meets : {Meets::cached, Meets::refilled, Meets::faulted}) {
                std::vector<std::uint32_t> words;
                if (meets != Meets::refilled) {
                    /* The two pages cached for reads and writes. */
                    words.push_back(access_x(true, 20, 12, 0));
                    words.push_back(access_x(false, 21, 12, 0));
                    words.push_back(access_x(true, 22, 13, 0));
                    words.push_back(access_x(false, 23, 13, 0));
                }
                const auto warm = words.size();
                words.push_back(program.run[0]);
                words.push_back(program.run[1]);
                words.push_back(svc);
                auto cpu = initial_state();
                cpu.registers[9] = 0x0909'0909'0909'0909ULL;
                cpu.registers[program.base] =
                    (meets == Meets::faulted ? unmapped : data_base + page) - 32;
                cpu.registers[10] = 0x1010'1010'1010'1010ULL;
                cpu.registers[28] = 0x2828'2828'2828'2828ULL;
                if (program.base != 30)
                    cpu.registers[30] = 0x3030'3030'3030'3030ULL;
                cpu.registers[12] = data_base + 0x100;
                cpu.registers[13] = data_base + page + 0x100;
                cpu.nzcv = flags;
                const auto result = compare_case(words, cpu);
                if (meets == Meets::faulted) {
                    require(result.v2.event == Event::memory_fault);
                    require(result.v2.executed == warm + 1);
                    require(result.v2.fault_address == unmapped);
                } else {
                    require(result.v2.event == Event::system_call);
                    require(result.v2.executed == words.size());
                }
                require(result.v2.cpu.nzcv == flags);
                /* The warm accesses alone make as many refills as the run
                 * that has them and the straddle. */
                if (meets == Meets::cached) {
                    std::vector<std::uint32_t> control{words.begin(), words.begin() + warm};
                    control.push_back(svc);
                    const auto warmed = compare_case(control, cpu);
                    require(result.v2.v2_counts.terminals == 0 &&
                        result.v2.v2_counts.refills == warmed.v2.v2_counts.refills);
                }
            }
        }
    }
}

/* A member that itself crosses a page end is the helper's whole, whatever the
 * halves of the entries of its two pages hold: the second page mapped, the
 * second page unmapped, and the second page read-only with its read half
 * warm. A store into the unwritable page stores nothing of its own bytes and
 * is the first access that does not retire; a load of the read-only page takes
 * both pages' bytes. */
void a_member_that_crosses_a_page_end_is_taken_whole_by_the_helper() {
    constexpr std::uint64_t boundary = data_base + page;
    std::vector<std::unique_ptr<JitBacking>> backings;
    std::vector<std::unique_ptr<GenerationMapping>> mappings;
    const auto read_only_page = [&](Machine& machine) {
        auto& backing = backings.emplace_back(std::make_unique<JitBacking>(1));
        std::vector<std::byte> pattern(page);
        for (std::size_t index = 0; index < pattern.size(); ++index)
            pattern[index] = static_cast<std::byte>(index * 5U + 9U);
        backing->put(0, pattern);
        mappings.push_back(std::make_unique<GenerationMapping>(
            machine.generation(), boundary, *backing, 1, PROT_READ, 0, false));
    };
    enum class Above { mapped, unmapped, read_only };
    for (const bool load : {false, true}) {
        for (const auto above : {Above::mapped, Above::unmapped, Above::read_only}) {
            backings.clear();
            mappings.clear();
            std::vector<std::uint32_t> words;
            /* The second page is cached for reads by a load, when there is
             * one: the read half of its entry is warm, the write half is not. */
            if (above != Above::unmapped)
                words.push_back(access_x(true, 6, 2, 0));  // ldr x6, [x2]
            words.push_back(access_x(false, 4, 1, 0));     // str x4, [x1]: the first page
            words.push_back(access_x(true, 8, 1, 0));      // ldr x8, [x1]
            words.push_back(add_x0_one);
            const auto warm = words.size();
            words.push_back(access_x(load, 5, 3, 0));   // x5, [x3]: crosses the end of the page
            words.push_back(access_x(load, 7, 3, 32));  // x7, [x3, #32]
            words.push_back(svc);
            auto cpu = initial_state();
            cpu.registers[1] = data_base + 0x100;
            cpu.registers[2] = boundary + 0x100;
            cpu.registers[3] = boundary - 4;
            cpu.registers[5] = 0x5555'5555'5555'5555ULL;
            cpu.registers[7] = 0x7777'7777'7777'7777ULL;
            const auto result = above == Above::mapped ? compare_case(words, cpu)
                : above == Above::unmapped             ? compare_case(
                                                             words, cpu, [](Machine&) {}, 1)
                                           : compare_case(words, cpu, read_only_page, 1);
            if (above == Above::mapped || (above == Above::read_only && load)) {
                require(result.v2.event == Event::system_call);
                require(result.v2.executed == words.size());
                continue;
            }
            /* The crossing access is the one that stops the unit, and none of
             * its bytes below the page end was stored. */
            require(result.v2.event == Event::memory_fault);
            require(result.v2.executed == warm && result.v2.cpu.pc == code_base + 4 * warm);
            require(result.v2.fault_access == (load ? Access::read : Access::write));
            require(result.v2.fault_address == boundary);
            Machine fresh{next_generation++, words, 1};
            require(std::memcmp(
                        result.v2.data.data() + page - 4, fresh.data().data() + page - 4, 4) == 0);
            require(result.v2.cpu.registers[5] == cpu.registers[5] || !load);
        }
    }
}

/* A run whose first access is in the second page and whose second is in the
 * first: the accesses are made in the order of the program, so a page that
 * cannot be written or read stops the run at the first access, with nothing
 * of the second done, and the unit ends there with the instructions before it
 * retired. */
void a_run_that_goes_from_the_second_page_to_the_first_keeps_the_order_of_its_accesses() {
    constexpr std::uint64_t boundary = data_base + page;
    enum class Above { cached, refilled, unmapped };
    for (const bool load : {false, true}) {
        for (const auto above : {Above::cached, Above::refilled, Above::unmapped}) {
            std::vector<std::uint32_t> words;
            if (above == Above::cached) {
                /* Both pages cached for reads and writes. */
                words.push_back(access_x(true, 20, 12, 0));
                words.push_back(access_x(false, 21, 12, 0));
                words.push_back(access_x(true, 22, 13, 0));
                words.push_back(access_x(false, 23, 13, 0));
            }
            const auto warm = words.size();
            words.push_back(access_x(load, 5, 3, 32));  // x5, [x3, #32]: the second page
            words.push_back(access_x(load, 7, 3, 0));   // x7, [x3]: the first
            words.push_back(svc);
            auto cpu = initial_state();
            cpu.registers[3] = boundary - 8;
            cpu.registers[5] = 0x5555'5555'5555'5555ULL;
            cpu.registers[7] = 0x7777'7777'7777'7777ULL;
            cpu.registers[12] = data_base + 0x100;
            cpu.registers[13] = boundary + 0x100;
            const auto result = above == Above::unmapped ? compare_case(
                                                               words, cpu, [](Machine&) {}, 1)
                                                         : compare_case(words, cpu);
            if (above == Above::unmapped) {
                require(result.v2.event == Event::memory_fault);
                require(result.v2.executed == warm && result.v2.fault_address == boundary + 24);
                Machine fresh{next_generation++, words, 1};
                /* Not even the second access, which is in the page that is there. */
                require(result.v2.data == fresh.data());
                require(result.v2.cpu.registers[7] == cpu.registers[7]);
            } else {
                require(result.v2.event == Event::system_call);
                require(result.v2.executed == words.size());
            }
        }
    }
}

/* A straddling run and a fused FEAT_MOPS triple in one unit, in either order:
 * the call of the run's member keeps the guest's x30 in the frame's spill slot
 * for its own span, and the resumable MOPS path leaves the transfer's
 * destination in the same slot for the unit to take as it resumes, so the one
 * must not meet the other's value. The result is the reference's whether the
 * run's pages are cached, are refilled, or the run's second member faults. */
void a_straddling_run_and_a_mops_triple_share_the_unit_and_the_spill_slot() {
    constexpr std::uint64_t boundary = data_base + page;
    constexpr auto set = [](unsigned stage) {
        /* SETP, SETM and SETE [x5]!, x6!, x7. */
        return 0x19c0'0400U | (stage << 14) | (7U << 16) | (6U << 5) | 5U;
    };
    enum class Meets { cached, refilled, faulted };
    for (const bool run_first : {true, false}) {
        for (const auto meets : {Meets::cached, Meets::refilled, Meets::faulted}) {
            std::vector<std::uint32_t> words;
            if (meets == Meets::cached) {
                words.push_back(access_x(true, 20, 12, 0));
                words.push_back(access_x(false, 21, 12, 0));
                words.push_back(access_x(true, 22, 13, 0));
                words.push_back(access_x(false, 23, 13, 0));
            }
            const auto run = [&] {
                words.push_back(access_x(true, 10, 9, 0));
                words.push_back(access_x(true, 11, 9, 32));
            };
            const auto triple = [&] {
                for (unsigned stage = 0; stage < 3; ++stage)
                    words.push_back(set(stage));
            };
            if (run_first) {
                run();
                triple();
            } else {
                triple();
                run();
            }
            words.push_back(add_x0_one);
            words.push_back(svc);
            auto cpu = initial_state();
            cpu.registers[5] = data_base + 0x300;
            cpu.registers[6] = 0x40;
            cpu.registers[7] = 0xa5;
            cpu.registers[9] = (meets == Meets::faulted ? unmapped : boundary) - 8;
            cpu.registers[10] = 0x1010'1010'1010'1010ULL;
            cpu.registers[11] = 0x1111'1111'1111'1111ULL;
            cpu.registers[12] = data_base + 0x100;
            cpu.registers[13] = boundary + 0x100;
            cpu.registers[30] = 0x3030'3030'3030'3030ULL;
            const auto result = compare_case(words, cpu);
            if (meets == Meets::faulted) {
                require(result.v2.event == Event::memory_fault);
                require(result.v2.fault_address == unmapped + 24);
            } else {
                require(result.v2.event == Event::system_call);
                require(result.v2.executed == words.size());
                /* The triple wrote the bytes it was asked to. */
                require(result.v2.data[0x300] == static_cast<std::byte>(0xa5) &&
                    result.v2.data[0x300 + 0x3f] == static_cast<std::byte>(0xa5));
            }
            require(result.v2.cpu.registers[30] == 0x3030'3030'3030'3030ULL);
        }
    }
}

/* A straddle address is the one of the unit's own mode: with the top byte
 * ignored, a tagged base is the untagged address; without it, the tag is
 * part of the address and the access has none to reach. A base at the top of
 * the address space, whose second member wraps to the bottom, finds no page. */
void a_straddle_takes_the_address_of_the_units_own_mode() {
    constexpr std::uint64_t boundary = data_base + page;
    for (const bool load : {false, true}) {
        const std::vector<std::uint32_t> words{
            access_x(true, 10, 12, 0), // ldr x10, [x12]
            access_x(false, 11, 12, 0), // str x11, [x12]
            access_x(true, 20, 13, 0), // ldr x20, [x13]
            access_x(false, 21, 13, 0), // str x21, [x13]
            access_x(load, 3, 1, 0),
            access_x(load, 4, 1, 32),
            svc,
        };
        for (const bool tbi : {true, false}) {
            for (const std::uint64_t address : {boundary - 8, unmapped - 32, ~std::uint64_t{7}}) {
                for (const bool tagged : {false, true}) {
                    auto cpu = initial_state();
                    cpu.tbi_enabled = tbi;
                    cpu.registers[1] = (tagged ? tag : 0) | address;
                    cpu.registers[12] = data_base + 0x100;
                    cpu.registers[13] = boundary + 0x100;
                    const auto result = compare_case(words, cpu);
                    const bool reaches = address == boundary - 8 && (tbi || !tagged);
                    if (reaches) {
                        require(result.v2.event == Event::system_call);
                        require(result.v2.executed == words.size());
                        require(result.v2.v2_counts.terminals == 0);
                        continue;
                    }
                    require(result.v2.event == Event::memory_fault);
                    /* The warm accesses retired; so did the first member of
                     * the run that reaches its page. */
                    const bool first_reaches = address == unmapped - 32 && (tbi || !tagged);
                    require(result.v2.executed == (first_reaches ? 5U : 4U));
                }
            }
        }
    }
}

} // namespace

int main(int argc, char** argv) {
    if (argc > 1)
        only_row = argv[1];
    const uml::testing::RuntimeTestRoute runtime_route;
    require(arm64::set_jit_cache_budget(256U * 1024U * 1024U, 2));
    require(jit_available() == 1);
    std::signal(SIGABRT, &report_row);
    ROW(every_addressing_mode_matches_the_legacy_backend);
    ROW(comparison_flags_survive_both_paths_to_a_conditional_select);
    ROW(grouped_memory_writes_advertise_each_store_index);
    ROW(cross_page_accesses_match_the_gadget_reference);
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
    ROW(a_tracked_unit_is_made_from_the_code_now_in_memory);
    ROW(a_code_change_retires_the_tracked_unit_of_the_words_it_rewrote);
    ROW(a_tracked_unit_the_builder_cannot_hold_recovers_or_fails_at_its_pc);
    ROW(a_unit_after_one_with_stores_is_not_tracked);
    ROW(an_sp_access_that_leaves_its_block_at_a_page_end_faults);
    ROW(a_store_to_a_page_cached_for_reads_only_faults);
    ROW(a_full_site_table_recycles_the_cache_as_a_full_arena_does);
    ROW(a_unit_that_an_empty_table_cannot_hold_recovers_without_recycling);
    ROW(a_tlb_miss_is_filled_through_the_executors_execution_context);
    ROW(recycling_the_cache_numbers_the_next_units_sites_from_zero);
    ROW(a_run_across_a_page_end_runs_each_access_behind_its_own_probe);
    ROW(a_run_of_bytes_crosses_exactly_when_its_last_byte_does);
    ROW(the_selector_pins_the_last_byte_of_spans_32_and_33);
    ROW(a_run_that_reaches_an_unmapped_page_faults_at_the_access_that_does);
    ROW(three_stores_before_an_unmapped_page_leave_the_first_two_visible);
    ROW(three_vector_stores_before_an_unmapped_page_leave_the_first_two_visible);
    ROW(a_member_that_crosses_a_page_end_leaves_through_the_helper);
    ROW(a_misaligned_sp_before_a_page_end_is_the_alignment_fault);
    ROW(a_unit_with_more_runs_than_straddles_still_runs_across_a_page_end);
    ROW(units_that_want_more_sites_than_fit_are_placed_at_the_least_arena);
    ROW(a_full_site_table_recycles_between_small_units);
    ROW(a_frame_on_a_page_end_is_crossed_without_the_helper);
    ROW(a_straddle_probes_the_half_of_the_tlb_entry_of_its_direction);
    ROW(a_pair_that_crosses_a_page_end_is_stored_or_loaded_whole_or_not_at_all);
    ROW(a_straddle_returns_the_guests_x9_x10_x30_and_flags);
    ROW(a_member_that_crosses_a_page_end_is_taken_whole_by_the_helper);
    ROW(a_run_that_goes_from_the_second_page_to_the_first_keeps_the_order_of_its_accesses);
    ROW(a_straddling_run_and_a_mops_triple_share_the_unit_and_the_spill_slot);
    ROW(a_straddle_takes_the_address_of_the_units_own_mode);
    if (rows_run == 0) {
        std::fprintf(stderr, "no row matches \"%s\"\n", only_row);
        return 1;
    }
    return 0;
}
