// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "cpu/arm64/jit/v2/v2_unit.hpp"

#include <cstddef>
#include <cstdint>
#include <span>

namespace uml::cpu::arm64::jit::v2 {

/*
 * What v2 lowers (the README of cpu/arm64/jit states what v2 is): the
 * integer data-processing classes (add/subtract, logical, move wide,
 * bitfield, extract, shifts, multiply, divide, conditional select and
 * compare, bit counts), ADR and ADRP, and the branches B, BL, B.cond, CBZ,
 * CBNZ, TBZ, TBNZ, BR, BLR and RET, each of which ends its unit and leaves
 * through the dispatcher. Every other word, and every word whose encoding is
 * reserved or unimplemented, is not lowered: a unit ends before it and the
 * dispatcher gives the PC of that word to the legacy backend. A predicate
 * here is strict, so that a word v2 accepts is one the host runs as the
 * guest's own instruction, with its registers substituted.
 */
[[nodiscard]] bool lowers(std::uint32_t word) noexcept;

/* Whether `word`, a word `lowers` accepts, is a branch: it ends a unit. */
[[nodiscard]] bool ends_unit(std::uint32_t word) noexcept;

/* Whether `word` is B.cond, CBZ, CBNZ, TBZ or TBNZ. */
[[nodiscard]] bool is_conditional_branch(std::uint32_t word) noexcept;

/* How many of the leading `words` one unit covers: up to
 * maximum_unit_instructions, ending after the first branch and before the
 * first word that is not lowered. Zero when the first word is not lowered. */
[[nodiscard]] std::size_t unit_length(
	std::span<const std::uint32_t> words) noexcept;

/* Lowers `words`, whose length is the unit's, into `unit`, and finishes it:
 * the unit's last word is a branch, or the unit falls through to the word
 * after it. Check unit.ok() before installing. */
void lower_unit(UnitBuilder &unit,
		std::span<const std::uint32_t> words) noexcept;

} // namespace uml::cpu::arm64::jit::v2
