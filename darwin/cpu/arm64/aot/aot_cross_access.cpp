// SPDX-License-Identifier: GPL-2.0-or-later
#include "cpu/arm64/aot/aot_cross_access.hpp"

#include "cpu/arm64/aot/aot_frame.h"
#include "memory/guest_copy.hpp"

#include <array>
#include <cstddef>
#include <cstring>

namespace uml::cpu::arm64::aot {
namespace {

constexpr std::uint64_t page_bytes = 4096;

/* One load or store of the forms rewritten code probes inline: a general or
 * vector register, or a pair of them, with an immediate, post-index,
 * pre-index or register offset (tools/aot/rewrite.py: _memory decides which
 * words reach a probe at all). Anything else is decoded as no form. */
struct Form final {
	bool load{};
	bool vector{};
	bool pair{};
	/* A loaded general register is sign-extended from its size, to 64 bits
	 * or to 32 (the upper half of the register is then zero). */
	bool sign{};
	bool wide{};
	unsigned size{};
	unsigned rt{}, rt2{}, rn{};
	/* 0: none, 1: pre-index, 2: post-index. */
	unsigned writeback{};
	std::int64_t imm{};
};

[[nodiscard]] constexpr std::int64_t sign_extend(std::uint64_t value,
	unsigned bits) noexcept
{
	const std::uint64_t sign_bit = std::uint64_t{1} << (bits - 1);
	return static_cast<std::int64_t>((value ^ sign_bit) - sign_bit);
}

[[nodiscard]] bool decode(std::uint32_t word, Form &form) noexcept
{
	form = Form{};
	const unsigned vector = (word >> 26) & 1U;
	form.vector = vector != 0U;
	form.rt = word & 31U;
	form.rn = (word >> 5) & 31U;
	if ((word & 0x3a00'0000U) == 0x2800'0000U) {
		/* Load/store pair: no-allocate, post-index, offset or pre-index. */
		const unsigned opc = word >> 30;
		const unsigned type = (word >> 23) & 3U;
		form.pair = true;
		form.load = ((word >> 22) & 1U) != 0U;
		form.rt2 = (word >> 10) & 31U;
		if (vector == 0U) {
			if (opc == 0U) {
				form.size = 4;
			} else if (opc == 2U) {
				form.size = 8;
			} else if (opc == 1U && form.load && type != 0U) {
				/* LDPSW. */
				form.size = 4;
				form.sign = true;
				form.wide = true;
			} else {
				return false;
			}
		} else {
			if (opc == 3U)
				return false;
			form.size = 4U << opc;
		}
		/* A pair load into one register is unpredictable. */
		if (form.load && form.rt == form.rt2)
			return false;
		form.imm = sign_extend((word >> 15) & 0x7fU, 7) *
			static_cast<std::int64_t>(form.size);
		form.writeback = type == 3U ? 1U : type == 1U ? 2U : 0U;
	} else if ((word & 0x3a00'0000U) == 0x3800'0000U) {
		const unsigned size = word >> 30;
		const unsigned opc = (word >> 22) & 3U;
		if (vector != 0U) {
			if (size == 0U && opc >= 2U)
				form.size = 16;
			else if (opc >= 2U)
				return false;
			else
				form.size = 1U << size;
			form.load = (opc & 1U) != 0U;
		} else {
			form.size = 1U << size;
			form.load = opc != 0U;
			if (opc == 2U) {
				/* LDRSB, LDRSH and LDRSW to a 64-bit register; size 3 is
				 * the prefetch. */
				if (size == 3U)
					return false;
				form.sign = true;
				form.wide = true;
			} else if (opc == 3U) {
				if (size >= 2U)
					return false;
				form.sign = true;
			}
		}
		if ((word & 0x0100'0000U) != 0U) {
			/* Unsigned immediate: no writeback. */
		} else if ((word & 0x0020'0000U) == 0U) {
			const unsigned mode = (word >> 10) & 3U;
			if (mode == 2U)
				return false;
			form.imm = sign_extend((word >> 12) & 0x1ffU, 9);
			form.writeback = mode == 3U ? 1U : mode == 1U ? 2U : 0U;
		} else {
			/* Register offset. */
			if (((word >> 10) & 3U) != 2U)
				return false;
			const unsigned option = (word >> 13) & 7U;
			if (option != 2U && option != 3U && option != 6U && option != 7U)
				return false;
		}
	} else {
		return false;
	}
	/* Unpredictable, and the rewriter steps it: a writeback into a register
	 * the access also writes or reads. */
	if (form.writeback != 0U && !form.vector && form.rn != 31U &&
	    (form.rn == form.rt || (form.pair && form.rn == form.rt2)))
		return false;
	return true;
}

/* The guest registers as the thunk's frames hold them (aot_frame.h). */
class GuestRegisters final {
public:
	explicit GuestRegisters(std::uint64_t *extra) noexcept
		: extra_{extra}, refill_{extra + UML_AOT_CROSS_EXTRA / 8},
		  main_{refill_ + UML_AOT_REFILL_FRAME / 8}
	{}

	/* x0-x30: the storage of the register's value. */
	[[nodiscard]] std::uint64_t &x(unsigned r) noexcept
	{
		if (r <= 17U)
			return refill_[r];
		if (r == 30U)
			return refill_[UML_AOT_REFILL_X30 / 8];
		if (r == 18U)
			return main_[UML_AOT_SLOT_X18 / 8];
		if (r >= 24U && r <= 28U)
			return main_[UML_AOT_SLOT_X24 / 8 + (r - 24U)];
		if (r == 29U)
			return extra_[5];
		return extra_[r - 19U];
	}

	[[nodiscard]] std::uint64_t &sp() noexcept
	{
		return main_[UML_AOT_SLOT_SP / 8];
	}

	[[nodiscard]] std::byte *q(unsigned r) noexcept
	{
		return reinterpret_cast<std::byte *>(refill_) + UML_AOT_REFILL_Q0 +
			16U * r;
	}

private:
	std::uint64_t *extra_;
	std::uint64_t *refill_;
	std::uint64_t *main_;
};

} // namespace

bool perform_crossing_access(::uml::memory::Tlb &tlb, std::uint64_t first,
	std::uint64_t bytes, bool write, std::uint64_t pc,
	std::uint64_t *extra) noexcept
{
	using ::uml::memory::Access;
	const std::uint64_t offset = first & (page_bytes - 1);
	if (bytes < 2 || bytes > 32 || offset + bytes <= page_bytes)
		return false;
	/* Rewritten code goes on at the next instruction through the entry table,
	 * past the page test that guards the fall-through from the last word of
	 * a page. After that word the next page's state (changed, unverified or
	 * unmapped text) is the engine's to see: it steps. */
	if ((pc & (page_bytes - 1)) == page_bytes - 4)
		return false;
	const std::byte *code = tlb.translate(pc, Access::execute);
	if (code == nullptr)
		return false;
	std::uint32_t word;
	::uml::memory::load_from_guest(&word, code, sizeof(word));
	Form form;
	if (!decode(word, form) || form.load == write ||
	    bytes != (form.pair ? 2U * form.size : form.size))
		return false;
	/* A writeback that would leave SP misaligned ends the entry after it
	 * commits (rewritten code keeps SP 16-byte aligned): the engine's. */
	if (form.writeback != 0U && form.rn == 31U && (form.imm & 15) != 0)
		return false;
	const Access kind = write ? Access::write : Access::read;
	std::byte *const head_host = tlb.translate(first, kind);
	if (head_host == nullptr)
		return false;
	std::byte *const tail_host =
		tlb.translate((first & ~(page_bytes - 1)) + page_bytes, kind);
	if (tail_host == nullptr)
		return false;
	const std::uint64_t head = page_bytes - offset;
	GuestRegisters regs{extra};
	std::array<std::byte, 32> buffer{};
	if (write) {
		/* Gather the registers, then store the two pages. */
		for (unsigned i = 0; i < (form.pair ? 2U : 1U); ++i) {
			const unsigned r = i == 0U ? form.rt : form.rt2;
			std::byte *const at = buffer.data() + i * form.size;
			if (form.vector) {
				std::memcpy(at, regs.q(r), form.size);
			} else if (r != 31U) {
				std::memcpy(at, &regs.x(r), form.size);
			}
		}
		::uml::memory::store_to_guest(head_host, buffer.data(), head);
		::uml::memory::store_to_guest(
			tail_host, buffer.data() + head, bytes - head);
	} else {
		::uml::memory::load_from_guest(buffer.data(), head_host, head);
		::uml::memory::load_from_guest(
			buffer.data() + head, tail_host, bytes - head);
		for (unsigned i = 0; i < (form.pair ? 2U : 1U); ++i) {
			const unsigned r = i == 0U ? form.rt : form.rt2;
			const std::byte *const at = buffer.data() + i * form.size;
			if (form.vector) {
				std::byte *const target = regs.q(r);
				std::memset(target, 0, 16);
				std::memcpy(target, at, form.size);
			} else if (r != 31U) {
				std::uint64_t value = 0;
				std::memcpy(&value, at, form.size);
				if (form.sign) {
					value = static_cast<std::uint64_t>(
						sign_extend(value, 8U * form.size));
					if (!form.wide)
						value &= 0xffff'ffffULL;
				}
				regs.x(r) = value;
			}
		}
	}
	if (form.writeback != 0U) {
		std::uint64_t &base = form.rn == 31U ? regs.sp() : regs.x(form.rn);
		base += static_cast<std::uint64_t>(form.imm);
	}
	return true;
}

} // namespace uml::cpu::arm64::aot
