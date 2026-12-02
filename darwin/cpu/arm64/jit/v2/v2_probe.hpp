// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "cpu/arm64/jit/v2/v2_unit.hpp"

#include <cstddef>
#include <cstdint>

namespace uml::cpu::arm64::jit::v2::probe {

/*
 * The pieces of a memory access's lowering (v2_memory.cpp) that the
 * exclusive runs (v2_exclusive.cpp) use as well: the host register that holds
 * a guest address operand, the address in scratch0 (untagged where the unit's
 * data addresses ignore their top byte), the probe of the TLB, and the check
 * of SP's alignment. See the definitions for what each leaves in the scratch
 * registers.
 */

/* Whether guest x`guest` lives in the frame, not in a host register. */
[[nodiscard]] bool is_virtual(unsigned guest) noexcept;

/* SP is x23, a pinned register is its own, and a frame-resident one is
 * loaded into `scratch`. */
[[nodiscard]] unsigned address_register(UnitBuilder &unit, unsigned guest,
					unsigned scratch) noexcept;

/* scratch0 = `base` plus `displacement`, untagged under TBI. */
void emit_address(UnitBuilder &unit, unsigned base,
		  std::int64_t displacement) noexcept;

/* The probe of the TLB for scratch0: scratch2 = the delta on a hit, and the
 * returned word is the branch that leaves for the stub on a miss. */
[[nodiscard]] std::size_t emit_probe(UnitBuilder &unit, bool write,
				     unsigned span, bool whole) noexcept;

/* Guest SP is 16-byte aligned, or the returned branch leaves for the stub. */
[[nodiscard]] std::size_t emit_sp_check(UnitBuilder &unit) noexcept;

} // namespace uml::cpu::arm64::jit::v2::probe
