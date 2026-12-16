// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "cpu/arm64/jit/v2/v2_unit.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

namespace uml::cpu::arm64::jit::v2 {

/*
 * One guest memory access as v2 lowers it: a load or store of a general or a
 * SIMD&FP register or of a pair, by an immediate offset (unsigned, unscaled
 * and unprivileged), a pre- or post-indexed one, a register offset or a
 * literal, and the SIMD structure loads and stores (LD1-LD4, ST1-ST4, to a
 * lane and replicating), the ordered loads and stores (LDAR, STLR, LDAPR,
 * LDAPUR, STLUR) and the single-copy atomic read-modify-writes and
 * compare-and-swaps of FEAT_LSE, each behind an alignment
 * guard (an access that is not naturally aligned, or through a misaligned
 * SP, is the helper's whatever the TLB holds), and DC ZVA, the store of a
 * 64-byte block of zeros. The compiler handles prefetch and exclusive
 * forms separately.
 *
 * The access is a probe of the TLB with the address in scratch0 and, on a
 * hit, the access itself through the delta the entry holds (v2_memory.cpp).
 */
struct MemoryForm final {
    enum class Mode : std::uint8_t {
        offset,
        pre_index,
        post_index,
        register_offset,
        literal,
    };

    Mode mode{Mode::offset};
    /* DC ZVA of the block `rn` addresses: a store of 64 zero bytes. */
    bool zero_block{};
    bool pair{};
    bool load{};
    /* The transfer is of SIMD&FP registers, which are the host's own
	 * q0-q31 while the unit runs. */
    bool vector{};
    /* A SIMD structure transfer of `span` bytes: `access` is the host's
	 * word with its base and post-index fields cleared, and a post-index
	 * form adds `displacement` after the access, or the guest register `rm`
	 * when `post_register`. */
    bool structure{};
    bool post_register{};
    std::uint8_t span{};
    /* An ordered or atomic access: `access` is the guest's word, `rm` its
	 * Rs and `displacement` LDAPUR's and STLUR's offset. */
    enum class Ordering : std::uint8_t {
        none,
        load,
        store,
        atomic,
        compare_swap,
    };
    Ordering ordering{Ordering::none};
    /* The helper for an ordered access or a transfer of SME state. */
    Helper slow{Helper::memory};
    /* The bytes of each register the access transfers. */
    std::uint8_t bytes{};
    std::uint8_t rt{};
    std::uint8_t rt2{};
    /* The base register of every mode but the literal; 31 is SP. */
    std::uint8_t rn{};
    std::uint8_t rm{};
    /* The extend and the shift of a register offset. */
    std::uint8_t option{};
    std::uint8_t amount{};
    /* In bytes: added to the base for the address (offset, pre-index) or
	 * after the access (post-index), or from the PC (literal). */
    std::int32_t displacement{};
    /* The size and opcode bits of the host's own access. */
    std::uint32_t access{};
};

/* The form of `word` when v2 lowers it. The predicates reject reserved
 * and unpredictable allocations. */
[[nodiscard]] std::optional<MemoryForm> decode_memory(std::uint32_t word) noexcept;

/* Lowers the access `word` of instruction `index` of `unit` (v2_unit.hpp):
 * the check of SP's alignment where SP is the base, the address, the probe
 * and the access, and the writeback; the cold stub is recorded as a site. */
void lower_memory(
    UnitBuilder& unit, std::uint32_t word, const MemoryForm& form, std::uint32_t index) noexcept;

/* An access of a run: its word, its form and the index of its instruction. */
struct RunMember final {
    std::uint32_t word{};
    MemoryForm form;
    std::uint32_t index{};
};

/* The most accesses one probe serves. */
inline constexpr std::size_t maximum_run = 8;

/* How many of the leading `members`, the accesses of consecutive instructions
 * of a unit, share one probe: all through the same base register in the same
 * direction by an offset (no writeback, no register offset, no literal, no
 * ordered or atomic form), none a load into that base, within 4 KiB of each
 * other and each encodable as the host's offset from the lowest address. One
 * or zero when the first stands alone. */
[[nodiscard]] std::size_t run_length(std::span<const RunMember> members) noexcept;

/* The least span of a run that gets a straddle. Runs of up to 32 bytes
 * cross a page end rarely (the crossings of a workload are those of its long
 * copies), and their cold path costs words in every unit that holds one. A run
 * through SP is the exception and has none: SP is 16-byte aligned and a frame
 * is a few pairs, so a frame that sits on a page end crosses on every call
 * that makes it, which was most of a hot loop's crossings. Any run through SP
 * that does not lie in one of its 16-byte blocks (lower_run's `whole`) can
 * cross, and gets one. */
inline constexpr unsigned run_straddle_minimum_span = 33;

[[nodiscard]] constexpr bool run_straddle_wanted(bool sp_base, bool whole, unsigned span) noexcept {
    return !whole && (sp_base || span >= run_straddle_minimum_span);
}

/* A run whose span may cross a page end, which one probe cannot serve: the
 * unit's last word is followed by the run's accesses again, each behind a
 * probe of its own (lower_straddle). */
struct RunStraddle final {
    /* The word of the run's probe that leaves on a miss. */
    std::uint16_t miss_branch{};
    /* The index of the run's cold stub among the unit's. */
    std::uint16_t site{};
    /* The word after the run's accesses, where the unit goes on. */
    std::uint16_t done{};
    std::uint16_t span{};
    /* The instruction of the first access, and how many instructions the
	 * run holds. */
    std::uint32_t first_index{};
    std::uint8_t count{};
    bool sp_base{};
};

/* Lowers `members` (run_length of them, two or more) behind one probe: the
 * address of the lowest, the probe of the span of them all, and each access
 * at its offset from the host address. The cold stub is the first access's:
 * what it runs, it runs alone, and the unit leaves after it. Returns the
 * straddle that a span which may cross a page end calls for, to be lowered
 * once the unit's words are all emitted. */
[[nodiscard]] std::optional<RunStraddle> lower_run(
    UnitBuilder& unit, std::span<const RunMember> members) noexcept;

class UnitPlan;

/* Lowers `straddle` after the last word of the unit: a miss of the run's
 * probe first asks whether its span leaves its page; one that does not is the
 * ordinary miss, and one that does runs each access behind a call of its slab's
 * shared probe (UnitBuilder::straddle_probe) and goes on after the run. So an
 * access that refills resumes in place, the accesses before one that faults
 * have run, and the fault is the access's. `words` are the unit's guest
 * instructions and `plan` the decode of them that the unit was lowered from,
 * whose forms the members use: a plan or a run that is not the unit's own (an
 * exclusive run's, another mode's, a member that is no plain access of the
 * run's base, or a tracked unit's store) is left out, like a straddle the unit
 * has no room for: the run's miss then leaves for its stub as it did. */
void lower_straddle(UnitBuilder& unit, const RunStraddle& straddle,
    std::span<const std::uint32_t> words, const UnitPlan& plan) noexcept;

} // namespace uml::cpu::arm64::jit::v2
