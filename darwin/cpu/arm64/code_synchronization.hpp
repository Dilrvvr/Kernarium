// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstdint>

namespace uml::memory {
class StaticGuestMemory;
}

/* A guest's instruction-cache invalidation by address (IC IVAU), called from
 * both engines at the instruction, which then returns to the entry loop at
 * the next one. It publishes the code change to every address space that
 * translated the frame the address names. */
extern "C" void
uml_arm64_guest_code_synchronize(std::uint64_t address) noexcept;

namespace uml::cpu::arm64 {

/* IC IVAU is handled as a load is for translation: an address the address
 * space maps nothing at faults, and the kernel maps the page. The helper
 * cannot report a fault from inside translated code, so it notes the address
 * and the entry loop that regains control takes the note. */
struct UnmappedCodeNote final {
	bool pending{};
	std::uint64_t address{};

	/* Takes the note: whether one was waiting, and the address it named. */
	[[nodiscard]] bool take(std::uint64_t &named) noexcept
	{
		if (!pending)
			return false;
		pending = false;
		named = address;
		return true;
	}

	/* Forgets a note nothing took (a caller that runs an executor outside
	 * the entry loop), so a later run does not report an old instruction's
	 * fault. */
	void clear() noexcept { pending = false; }
};

/* No IC IVAU is waiting to be looked at: an address no guest register is
 * compared with, as one with a top byte set is never fused. */
inline constexpr std::uint64_t no_published_code = ~std::uint64_t{0};

/* This thread's address of the last IC IVAU that published and that the entry
 * loop has not looked at, or no_published_code. */
[[nodiscard]] std::uint64_t &published_code_address() noexcept;

struct CpuState;

/* A guest flushes a range with a loop that loads and stores nothing:
 *
 *	1:	ic ivau, xN
 *		add xN, xN, #step (or xS, unshifted)
 *		cmp xN, xM
 *		b.lo 1b
 *
 * and a publication names a whole page, so the IC IVAUs of the other lines of
 * a page repeat it. After the one at `cpu.pc - 4` published `published`, this
 * publishes further pages of the range and moves xN to the last address the
 * loop would name in the last page published, leaving the guest at its add
 * with the registers and flags its own loop has there: the add, compare,
 * branch and exit that follow are the guest's own. A page the address space
 * maps nothing at is left to the guest's IC IVAU, which faults at it. Does
 * nothing for any other words, for a step that could pass over a page, or for
 * a range with a top byte. Not for a stepping guest. */
void fuse_code_synchronization(CpuState &cpu,
	::uml::memory::StaticGuestMemory &memory, std::uint64_t published);

/* This thread's note. The entry loop tests it after every block it runs, so
 * it resolves the note once, as a thread-local lookup is a call on Apple
 * hosts; the note outlives the loop and stays this thread's. */
[[nodiscard]] UnmappedCodeNote &unmapped_code_note() noexcept;

/* Whether a note is waiting. An executor that runs more than one instruction
 * between two returns to the entry loop tests it after each instruction it
 * takes the engine's way, as the entry loop would at the end of a block: the
 * instruction that made the note is the last that may run before the loop
 * takes it, because the loop reports the fault at the instruction before the
 * PC it finds. */
[[nodiscard]] bool has_unmapped_code_synchronization() noexcept;

} // namespace uml::cpu::arm64
