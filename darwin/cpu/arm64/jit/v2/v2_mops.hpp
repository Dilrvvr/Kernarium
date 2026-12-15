// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "cpu/arm64/jit/v2/v2_unit.hpp"

#include <cstddef>
#include <cstdint>
#include <span>

namespace uml::cpu::arm64::jit::v2 {

/*
 * FEAT_MOPS CPY, CPYF and SET use option B. The prologue formats the
 * registers, the main stage transfers nothing, and the epilogue transfers
 * what remains one page at a time with precise restart. A standalone
 * prologue or epilogue ends its unit at the terminal helper, and the main
 * stage emits no code. A prologue followed by the main stage and epilogue
 * of the same operation, three words that differ in their stage alone, is
 * one helper call that retires the three (or the two before the epilogue's
 * fault, which restarts alone), and a unit that would end inside such a
 * sequence by its length ends before the prologue instead. Reserved and
 * unallocated entry words exit as illegal instructions.
 */
enum class MopsStage : std::uint8_t {
	prologue,
	main,
	epilogue,
};

/* The stage of `word` when it is a valid FEAT_MOPS word v2 lowers. */
[[nodiscard]] bool decode_mops_stage(std::uint32_t word, MopsStage &stage) noexcept;

/* The words the sequence that begins at words[0] takes: 3 for a prologue
 * followed by the main stage and the epilogue of the same operation, and 1
 * for any other word. */
[[nodiscard]] std::size_t mops_sequence_length(
	std::span<const std::uint32_t> words) noexcept;

/* Lowers the sequence of `length` words (1 or 3) that begins at instruction
 * `index` of the unit with the word `first`, a prologue or an epilogue. */
void lower_mops(UnitBuilder &unit, std::uint32_t first, std::uint32_t index,
		std::size_t length, bool streaming) noexcept;

} // namespace uml::cpu::arm64::jit::v2
