// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "cpu/arm64/jit/v2/v2_unit.hpp"

#include <cstdint>
#include <optional>

namespace uml::cpu::arm64::jit::v2 {

/*
 * The system words v2 handles include the
 * barriers (DMB, DSB, SB and ISB, whose check of the address space's code
 * changes leaves at the next instruction when another vCPU changed code),
 * reads and writes of TPIDR_EL0, FPCR and FPSR, the system registers that
 * are constants (TPIDRRO_EL0, DCZID_EL0, CTR_EL0 and the identification
 * registers Linux emulates), NZCV (the flags are the host's inside a unit, so
 * the read and the write are one host word each), DC CVAU, CVAC and CIVAC
 * (nothing: the guest's writes are already in the memory the code is read
 * from, and the instruction names an address without faulting), SVC and BRK,
 * IC IVAU, the reads
 * of the counter registers (CNTFRQ_EL0, CNTVCT_EL0 and, where the host has
 * FEAT_ECV, CNTVCTSS_EL0: the host's own read), DIT and its immediate form
 * (where the host has FEAT_DIT; CpuState keeps PSTATE.DIT in a byte, the
 * register reads and writes it as bit 24), and MSR DAIFSet and DAIFClr (which
 * the guest may use only while CpuState says EL0 may: otherwise the word is
 * the guest's illegal instruction, reported at the word with nothing retired
 * for it), CLREX and UDF. An undecoded system word ends a preceding unit
 * before it and exits as illegal when entered. DC ZVA is
 * a store of its block and is lowered with the memory accesses
 * (v2_memory.hpp).
 *
 * A write of FPCR leaves its unit through the unlinked exit of a semantic
 * operation, so that an exception trap it enables reaches the dispatcher's
 * check before the next word runs. SVC and BRK end their unit in the exit
 * that names their event: the system call resumes after the SVC, the
 * breakpoint at the BRK, and both count as retired. IC IVAU ends its unit in
 * the terminal exit of a helper that publishes the code change of its
 * address, leaving the PC after the word and counting it as retired; the
 * executor reports an address nothing is mapped at as a read fault at the
 * word. CLREX ends the software monitor (every field of CpuState an exclusive
 * load filled) and leaves through the
 * unlinked exit of a semantic operation, so that the dispatcher ends the
 * vCPU's reservation before the words after it run; UDF is the guest's
 * illegal instruction at the word, with nothing retired for it.
 */
struct SystemForm final {
	enum class Kind : std::uint8_t {
		/* DMB, DSB, SB: the host's own word (SB as the host has it). */
		barrier,
		/* ISB: the barrier and the check of the code-change sequence. */
		code_barrier,
		tpidr_read,
		tpidr_write,
		tpidr2_read,
		tpidr2_write,
		svcr_write,
		svl_read,
		svl_add,
		/* A register that reads `value`. */
		constant_read,
		fpcr_read,
		fpcr_write,
		fpsr_read,
		fpsr_write,
		/* SVC and BRK: the unit's last word. */
		supervisor_call,
		breakpoint,
		/* IC IVAU: the unit's last word. */
		code_synchronize,
		/* MRS and MSR of NZCV. */
		nzcv_read,
		nzcv_write,
		/* DC CVAU, CVAC and CIVAC: no code. */
		cache_clean,
		/* MRS of CNTFRQ_EL0, CNTVCT_EL0 and CNTVCTSS_EL0: `value` is the
		 * host's word with Rt cleared. */
		counter_read,
		/* MRS and MSR of DIT, and MSR DIT, #imm (`value` is the bit). */
		dit_read,
		dit_write,
		dit_immediate,
		/* MSR DAIFSet and DAIFClr, #imm (`value` is the immediate). */
		daif_set,
		daif_clear,
		/* CLREX: the unit's last word. */
		clear_exclusive,
		/* UDF: the unit's last word. */
		undefined,
	};
	Kind kind{Kind::barrier};
	/* The transfer register Rt (31 is the zero register). */
	std::uint8_t rt{};
	std::uint64_t value{};
	/* Whether the word ends its unit: a write of the guest's FPCR, SVC, BRK,
	 * IC IVAU, CLREX and UDF. */
	[[nodiscard]] bool ends_unit() const noexcept
	{
		return kind == Kind::fpcr_write || kind == Kind::supervisor_call ||
		       kind == Kind::breakpoint || kind == Kind::code_synchronize ||
		       kind == Kind::clear_exclusive || kind == Kind::undefined ||
		       kind == Kind::svcr_write;
	}
};

/* The form of `word` when v2 lowers it. */
[[nodiscard]] std::optional<SystemForm> decode_system(
	std::uint32_t word, std::uint8_t sme_mode = 0) noexcept;

/* Lowers `word`, a word decode_system() accepted, as instruction `index`. */
void lower_system(UnitBuilder &unit, std::uint32_t word, const SystemForm &form,
		  std::uint32_t index, bool streaming = false) noexcept;

} // namespace uml::cpu::arm64::jit::v2
