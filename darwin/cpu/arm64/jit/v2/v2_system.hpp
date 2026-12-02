// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "cpu/arm64/jit/v2/v2_unit.hpp"

#include <cstdint>
#include <optional>

namespace uml::cpu::arm64::jit::v2 {

/*
 * The system words v2 lowers inline, as the legacy backend lowers them: the
 * barriers (DMB, DSB, SB and ISB, whose check of the address space's code
 * changes leaves at the next instruction when another vCPU changed code),
 * reads and writes of TPIDR_EL0, FPCR and FPSR, the system registers that
 * are constants (TPIDRRO_EL0, DCZID_EL0, CTR_EL0 and the identification
 * registers Linux emulates), and nothing else: every other system word ends
 * the unit before it and is the legacy backend's. DC ZVA is a store of its
 * block and is lowered with the memory accesses (v2_memory.hpp).
 *
 * A write of FPCR leaves its unit through the unlinked exit of a semantic
 * operation, so that an exception trap it enables reaches the dispatcher's
 * check before the next word runs.
 */
struct SystemForm final {
	enum class Kind : std::uint8_t {
		/* DMB, DSB, SB: the host's own word (SB as the host has it). */
		barrier,
		/* ISB: the barrier and the check of the code-change sequence. */
		code_barrier,
		tpidr_read,
		tpidr_write,
		/* A register that reads `value`. */
		constant_read,
		fpcr_read,
		fpcr_write,
		fpsr_read,
		fpsr_write,
	};
	Kind kind{Kind::barrier};
	/* The transfer register Rt (31 is the zero register). */
	std::uint8_t rt{};
	std::uint64_t value{};
	/* Whether the guest's FPCR or FPSR is written, so that the unit ends. */
	[[nodiscard]] bool ends_unit() const noexcept
	{
		return kind == Kind::fpcr_write;
	}
};

/* The form of `word` when v2 lowers it. */
[[nodiscard]] std::optional<SystemForm> decode_system(std::uint32_t word) noexcept;

/* Lowers `word`, a word decode_system() accepted, as instruction `index`. */
void lower_system(UnitBuilder &unit, std::uint32_t word, const SystemForm &form,
		  std::uint32_t index) noexcept;

} // namespace uml::cpu::arm64::jit::v2
