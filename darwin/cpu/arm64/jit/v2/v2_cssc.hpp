// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "cpu/arm64/jit/v2/v2_unit.hpp"

#include <cstdint>
#include <optional>

namespace uml::cpu::arm64::jit::v2 {

/*
 * FEAT_CSSC's integer words: CTZ, CNT and ABS, and SMAX, UMAX, SMIN and UMIN
 * in their register and immediate forms. Where the host implements the
 * extension the word is the host's own, with its registers substituted (the
 * data-processing lowering). Otherwise use base A64 instructions: CTZ as a bit reversal
 * and a count of leading zeros, ABS as the sign-mask exclusive-or and
 * subtract, CNT as the byte-wise sum of the bit counts in integer registers
 * (no vector register is touched, and a unit holds none), and the four
 * extrema as a compare and a conditional select between the operands with
 * the guest's NZCV, which the host holds, saved and restored around them.
 * No word here has an effect beyond its destination register and (for the
 * extrema) a flag state that is as it was.
 */
struct CsscForm final {
	enum class Operation : std::uint8_t {
		count_trailing_zeros,
		population_count,
		absolute_value,
		signed_maximum,
		unsigned_maximum,
		signed_minimum,
		unsigned_minimum,
	};
	Operation operation{};
	bool immediate{};
	bool wide{};
};

/* The form of `word` when it is a valid FEAT_CSSC word (the register of the
 * extension is not consulted: both the host's own and the emulation lower
 * it). */
[[nodiscard]] std::optional<CsscForm> decode_cssc(std::uint32_t word) noexcept;

/* Lowers `word`, a word decode_cssc() accepted, for a host without FEAT_CSSC. */
void lower_cssc_emulated(UnitBuilder &unit, std::uint32_t word,
			 const CsscForm &form) noexcept;

} // namespace uml::cpu::arm64::jit::v2
