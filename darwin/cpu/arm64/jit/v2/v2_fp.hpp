// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "cpu/arm64/jit/v2/v2_unit.hpp"
#include "cpu/host_capabilities.hpp"

#include <cstdint>
#include <optional>

namespace uml::cpu::arm64::jit::v2 {

/*
 * A floating-point or Advanced SIMD data-processing word as v2 lowers it. The
 * guest's vector file is q0-q31 while a unit runs, so the word is the host's
 * own with nothing renamed, but for a general register it names: those go
 * through the guest map (the pinned registers, SP's slot and the frame). The
 * guest's NZCV is the host's and its FP environment is live in the host's
 * registers (the dispatcher activates it), so a compare, a conditional
 * select and a status that saturates need nothing of their own. FJCVTZS and
 * FCADD, FCMLA are the host's own words where it has FEAT_JSCVT and FEAT_FCMA;
 * FJCVTZS is followed by the correction of its flags for a subnormal operand
 * where the host's word needs one (the host characterization says).
 */
struct FpForm final {
	/* Which field of the word names a general register: the source (Rn) or
	 * the destination (Rd); register 31 is the zero register in both. */
	enum class General : std::uint8_t { none, source, destination };
	General general{General::none};
	/* Whether the word reads FPCR or writes FPSR (the rounding and flush
	 * modes, the default NaN, FPCR.AH and NEP, the cumulative exception
	 * flags and QC), and so needs the guest's FP environment live in the
	 * host's registers. The word that does not (a bitwise, move, permute or
	 * integer arithmetic word that does not saturate, and the crypto words)
	 * needs only the guest's vectors. Only the words decode_fp() proves
	 * environment-free say false; one it cannot classify is a user. */
	bool real_fp_env{true};
	/* FJCVTZS on a host whose own word sets the flags wrongly for a
	 * subnormal operand: the unit corrects them after it. */
	bool correct_subnormal_flags{};
};

/* The native form of `word`, when the encoding and its features are
 * available to the virtual CPU. Decode also records the register fields
 * and any fixups the lowering uses. */
[[nodiscard]] std::optional<FpForm> decode_fp(
	std::uint32_t word, const ::uml::cpu::HostCapabilities &host) noexcept;

/* Whether `word` is one of the classes decode_fp() proves environment-free
 * (the allow-list that real_fp_env is the complement of). Any other word,
 * accepted or not, is a user of the environment. */
[[nodiscard]] bool environment_free(std::uint32_t word) noexcept;

/* Lowers `word`, a word decode_fp() accepted. */
void lower_fp(UnitBuilder &unit, std::uint32_t word,
	      const FpForm &form) noexcept;

} // namespace uml::cpu::arm64::jit::v2
