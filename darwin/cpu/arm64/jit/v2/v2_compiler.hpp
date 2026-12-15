// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "cpu/arm64/jit/v2/v2_plan.hpp"
#include "cpu/arm64/jit/v2/v2_unit.hpp"

#include <cstddef>
#include <cstdint>
#include <span>

namespace uml::cpu::arm64::jit::v2 {

/*
 * What v2 lowers (the README of cpu/arm64/jit states what v2 is): the
 * integer data-processing classes (add/subtract, logical, move wide,
 * bitfield, extract, shifts, multiply, divide, conditional select and
 * compare, bit counts), ADR and ADRP, the branches B, BL, B.cond, CBZ, CBNZ,
 * TBZ, TBNZ, BR, BLR and RET, loads and stores (v2_memory.hpp, with the
 * ordered and single-copy atomic forms, exclusive runs and the exclusives no
 * run fuses, v2_exclusive.hpp),
 * floating-point and Advanced SIMD data processing (v2_fp.hpp; FJCVTZS, FCADD
 * and FCMLA among them, where the host has FEAT_JSCVT and FEAT_FCMA), and
 * barriers, hints and system-register moves (v2_system.hpp; the counters, DIT
 * and the interrupt masks among them). A unit is a
 * superblock: it goes on past a conditional branch, up to the sixth, and
 * ends after an unconditional branch, after MSR FPCR, or at
 * maximum_unit_instructions, and it leaves through the dispatcher. A unit
 * ends before a word whose encoding has no lowering. The next unit can
 * report an illegal instruction for that word. The lowering predicate
 * describes the decoder before applying this catch-all. SVC, BRK, CRC32,
 * IC IVAU, the NZCV moves, the
 * data-cache cleans, the flag-manipulation words of FEAT_FlagM and FlagM2
 * (where the host has them), FEAT_CSSC (the host's own, or v2_cssc.hpp's
 * sequences without it), FEAT_MOPS (v2_mops.hpp), CLREX and UDF are lowered
 * too, and SVC, BRK, IC IVAU, a FEAT_MOPS prologue or epilogue, an exclusive
 * no run fuses, CASP, CLREX and UDF end their unit.
 */
[[nodiscard]] bool lowers(std::uint32_t word, std::uint8_t sme_mode = 0) noexcept;

/* Whether `word`, a word `lowers` accepts, is a branch: it ends a unit. */
[[nodiscard]] bool ends_unit(std::uint32_t word) noexcept;

/* Whether `word` is B.cond, CBZ, CBNZ, TBZ or TBNZ. */
[[nodiscard]] bool is_conditional_branch(std::uint32_t word) noexcept;

struct UnitSpan final {
	std::size_t length{};
	bool decoder_miss{};
};

/* How many of the leading `words` one unit covers: up to
 * maximum_unit_instructions, ending after the sixth conditional branch or
 * the first other branch (or MSR FPCR) and before the first word that is not
 * lowered. A load-exclusive that follows other words begins the unit after
 * them, where a run of it is found; one that begins a unit is the unit of its
 * run, or a unit of its own. An undecodable first word has a one-word illegal
 * exit unit. A tracked unit (`tracked`)
 * fuses the runs that decode_exclusive_run() accepts for one. Leaves in
 * `plan` the plan of the unit's words, for lower_unit(). */
[[nodiscard]] UnitSpan scan_unit(std::span<const std::uint32_t> words,
				 bool tracked, std::uint8_t sme_mode,
				 UnitPlan &plan) noexcept;

/* The span of the unit alone. */
[[nodiscard]] UnitSpan scan_unit(std::span<const std::uint32_t> words,
				 bool tracked, std::uint8_t sme_mode) noexcept;

[[nodiscard]] inline std::size_t unit_length(
	std::span<const std::uint32_t> words, bool tracked = false,
	std::uint8_t sme_mode = 0) noexcept
{
	return scan_unit(words, tracked, sme_mode).length;
}

/* Lowers `words`, whose length is the unit's, into `unit`, and finishes it:
 * the unit's last word is a branch, or the unit falls through to the word
 * after it. Check unit.ok() before installing. `plan` is the plan of exactly
 * these words, which scan_unit() leaves for the unit it measured; a unit that
 * does not match the plan (its length, its tracking) is not lowered. */
void lower_unit(UnitBuilder &unit,
		std::span<const std::uint32_t> words,
		const UnitPlan &plan) noexcept;

/* The same for words that no scan has planned: each is decoded here, in the
 * guest mode `sme_mode`. */
void lower_unit(UnitBuilder &unit,
		std::span<const std::uint32_t> words,
		std::uint8_t sme_mode = 0) noexcept;

} // namespace uml::cpu::arm64::jit::v2
