// SPDX-License-Identifier: GPL-2.0-or-later
#include "code_synchronization.hpp"

#include "cpu/arm64/cpu_state.hpp"
#include "memory/static_guest_memory.hpp"
#include "uml_darwin_static_mmu.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <span>

namespace {

/* One thread runs the helper and the loop that takes the notes. */
thread_local uml::cpu::arm64::UnmappedCodeNote unmapped_note;
thread_local std::uint64_t published_address =
	uml::cpu::arm64::no_published_code;

/* The further pages one call publishes at most: it bounds the time in the
 * host, and keeps what a reader takes of the code-change history at once
 * short of its bound. A longer flush calls again at its next IC IVAU. */
constexpr unsigned fused_pages = 8;
constexpr std::uint64_t page_bytes = DARWIN_UML_GUEST_PAGE_SIZE;

constexpr std::uint32_t ic_ivau_x0 = 0xd50b'7520U;
/* b.lo back to the instruction three words before. */
constexpr std::uint32_t branch_lower_back = 0x54ff'ffa3U;
/* NZCV of the loop's compare while the address is below the limit and neither
 * has a top byte: N alone. */
constexpr std::uint32_t below_limit_flags = 0x8000'0000U;

} // namespace

extern "C" [[gnu::noinline]] void
uml_arm64_guest_code_synchronize(std::uint64_t address) noexcept
{
	/* Guest data and instruction views share one physical backing, but
	 * translated programs still need an explicit sequence change at the
	 * architectural synchronization point. The fence orders the guest's
	 * stores before the holders of the frame are read. */
	std::atomic_thread_fence(std::memory_order_seq_cst);
	if (darwin_uml_static_vm_synchronize_code(
		    static_cast<unsigned long>(address)) != 0) {
		unmapped_note.address = address;
		unmapped_note.pending = true;
	} else {
		published_address = address;
	}
}

namespace uml::cpu::arm64 {

UnmappedCodeNote &unmapped_code_note() noexcept
{
	return unmapped_note;
}

bool has_unmapped_code_synchronization() noexcept
{
	return unmapped_note.pending;
}

std::uint64_t &published_code_address() noexcept
{
	return published_address;
}

void fuse_code_synchronization(CpuState &cpu,
	::uml::memory::StaticGuestMemory &memory, std::uint64_t published)
{
	const auto word_at = [&](std::uint64_t address, std::uint32_t &word) {
		return memory.fetch(address,
			std::as_writable_bytes(std::span{&word, std::size_t{1}}));
	};
	std::uint32_t invalidate = 0;
	if (!word_at(cpu.pc - sizeof(std::uint32_t), invalidate) ||
	    (invalidate & ~31U) != ic_ivau_x0)
		return;
	const unsigned address_register = invalidate & 31U;
	/* The register still names what was published: the IC IVAU before the
	 * PC is the one, or one whose line is published all the same. */
	if (address_register == 31U ||
	    cpu.registers[address_register] != published)
		return;

	std::uint32_t add = 0;
	if (!word_at(cpu.pc, add) || (add & 31U) != address_register ||
	    (add >> 5 & 31U) != address_register)
		return;
	std::uint64_t step = 0;
	unsigned step_register = 31U;
	if ((add & 0xffc0'0000U) == 0x9100'0000U) {
		/* ADD Xn, Xn, #imm, not shifted. */
		step = add >> 10 & 0xfffU;
	} else if ((add & 0xffe0'fc00U) == 0x8b00'0000U) {
		/* ADD Xn, Xn, Xs, not shifted. */
		step_register = add >> 16 & 31U;
		if (step_register == 31U || step_register == address_register)
			return;
		step = cpu.registers[step_register];
	} else {
		return;
	}
	/* A longer step would pass over pages the loop never names. */
	if (step == 0 || step > page_bytes)
		return;

	/* CMP Xn, Xm, not shifted. */
	std::uint32_t compare = 0;
	if (!word_at(cpu.pc + sizeof(std::uint32_t), compare) ||
	    (compare & 0xffe0'fc1fU) != 0xeb00'001fU ||
	    (compare >> 5 & 31U) != address_register)
		return;
	const unsigned limit_register = compare >> 16 & 31U;
	if (limit_register == 31U || limit_register == address_register ||
	    limit_register == step_register)
		return;
	std::uint32_t branch = 0;
	if (!word_at(cpu.pc + 2U * sizeof(std::uint32_t), branch) ||
	    branch != branch_lower_back)
		return;

	const auto limit = cpu.registers[limit_register];
	std::uint64_t last = published;
	if (last >= limit || last >> 56 != 0 || limit >> 56 != 0)
		return;
	/* `last` is an address whose page is published. Each turn moves it to
	 * the last address the loop names in that page, then publishes the page
	 * of the next one. */
	for (unsigned pages = 0;; ++pages) {
		const auto end =
			std::min((last | (page_bytes - 1U)) + 1U, limit);
		last += (end - 1U - last) / step * step;
		const auto next = last + step;
		if (next >= limit || pages == fused_pages)
			break;
		uml_arm64_guest_code_synchronize(next);
		if (unmapped_note.pending) {
			/* The guest's own IC IVAU names this page and faults. */
			unmapped_note.pending = false;
			break;
		}
		last = next;
	}
	published_address = no_published_code;
	cpu.registers[address_register] = last;
	/* A turn was taken, so the guest's last compare was of this address;
	 * before the first one the flags are whatever came before the loop. */
	if (last != published)
		cpu.nzcv = below_limit_flags;
}

} // namespace uml::cpu::arm64
