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
 * select and a status that saturates need nothing of their own.
 */
struct FpForm final {
	/* Which field of the word names a general register: the source (Rn) or
	 * the destination (Rd); register 31 is the zero register in both. */
	enum class General : std::uint8_t { none, source, destination };
	General general{General::none};
};

/* The form of `word` when v2 lowers it. The decision is the legacy backend's
 * (jit_compiler_decode.cpp, in its order, with the emitters' own checks of
 * the host's features), kept for every word the host runs as itself; a word
 * the legacy backend does not lower natively, or lowers with more than its
 * own registers renamed, is not lowered, and neither is a word whose
 * allocation the virtual CPU does not implement. */
[[nodiscard]] std::optional<FpForm> decode_fp(
	std::uint32_t word, const ::uml::cpu::HostCapabilities &host) noexcept;

/* Lowers `word`, a word decode_fp() accepted. */
void lower_fp(UnitBuilder &unit, std::uint32_t word,
	      const FpForm &form) noexcept;

} // namespace uml::cpu::arm64::jit::v2
