// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "memory/tlb.hpp"

#include <cstdint>

namespace uml::cpu::arm64::aot {

/* A load or store of general or vector registers that crosses a page: the
 * access the engine performs through its own translation, run from the
 * frames the refill thunk saved so that rewritten code goes on at the next
 * instruction instead of leaving to the engine. `first` is the address of the
 * first byte, `bytes` the size of the whole access (a pair's two registers
 * together), `write` whether it stores, and `pc` the guest address of the
 * instruction. `extra` is the block the thunk pushed (aot_frame.h): the
 * guest's x19-x23 and x29, then the refill thunk's frame. The routine reads
 * the instruction itself, so an access the rewritten code probed as a load
 * or store is the only kind it performs.
 *
 * It changes guest state only when it answers true, and then completely
 * (every page translated first, the registers and the base register written
 * back last). It answers false, with nothing changed, for any access the
 * engine must run: a form it does not decode, a page that does not
 * translate for the access, an instruction word that cannot be read, a
 * writeback that leaves SP misaligned, or an access that does not cross. */
[[nodiscard]] bool perform_crossing_access(::uml::memory::Tlb &tlb,
	std::uint64_t first, std::uint64_t bytes, bool write, std::uint64_t pc,
	std::uint64_t *extra) noexcept;

} // namespace uml::cpu::arm64::aot
