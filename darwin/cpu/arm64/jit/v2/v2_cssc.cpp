// SPDX-License-Identifier: GPL-2.0-or-later
#include "cpu/arm64/jit/v2/v2_cssc.hpp"

#include "cpu/arm64/detail/instruction_primitives.hpp"

namespace uml::cpu::arm64::jit::v2 {

namespace {

using Operation = CsscForm::Operation;

constexpr unsigned t0 = scratch0;
constexpr unsigned t1 = scratch1;
constexpr unsigned t2 = scratch2;

/* The host register that holds guest register `guest` as a source: the zero
 * register for 31, the pinned register, or `scratch` loaded from the frame. */
[[nodiscard]] unsigned source_of(UnitBuilder &unit, unsigned guest,
				 unsigned scratch) noexcept
{
	if (guest == 31U)
		return host_zero;
	if (!guest_in_host(guest)) {
		unit.load_guest(scratch, guest);
		return scratch;
	}
	return guest;
}

[[nodiscard]] constexpr std::uint32_t sf_bit(bool wide) noexcept
{
	return wide ? 0x8000'0000U : 0U;
}

/* AND and ORR (immediate) with N:immr:imms = 0:000000:imms, the bit patterns
 * the population count needs. */
[[nodiscard]] constexpr std::uint32_t logical_pattern(bool orr, bool wide,
						      unsigned imms, unsigned source,
						      unsigned destination) noexcept
{
	return (orr ? 0x3200'0000U : 0x1200'0000U) | sf_bit(wide) | (imms << 10U) |
	       (source << 5U) | destination;
}

constexpr unsigned pattern_01 = 0x3cU;       // 0x5555...
constexpr unsigned pattern_0011 = 0x39U;     // 0x3333...
constexpr unsigned pattern_00001111 = 0x33U; // 0x0f0f...
constexpr unsigned pattern_00000001 = 0x30U; // 0x0101...

static_assert(detail::decode_logical_immediate(true, 0, 0, pattern_01) ==
	      0x5555'5555'5555'5555ULL);
static_assert(detail::decode_logical_immediate(true, 0, 0, pattern_0011) ==
	      0x3333'3333'3333'3333ULL);
static_assert(detail::decode_logical_immediate(true, 0, 0, pattern_00001111) ==
	      0x0f0f'0f0f'0f0f'0f0fULL);
static_assert(detail::decode_logical_immediate(true, 0, 0, pattern_00000001) ==
	      0x0101'0101'0101'0101ULL);

/* The population count of `source` into `result`, in scratch0 and scratch1
 * and without NZCV or Advanced SIMD. A W form's 32-bit operations ignore the
 * source's upper half. */
void population_count(UnitBuilder &unit, bool wide, unsigned source,
		      unsigned result) noexcept
{
	const std::uint32_t sf = sf_bit(wide);
	const unsigned width = wide ? 64U : 32U;
	const auto shift_right = [&](unsigned to, unsigned from, unsigned shift) {
		unit.emit((wide ? 0xd340'0000U : 0x5300'0000U) | (shift << 16U) |
			  ((width - 1U) << 10U) | (from << 5U) | to); // lsr
	};
	shift_right(t0, source, 1);
	unit.emit(logical_pattern(false, wide, pattern_01, t0, t0));
	unit.emit(0x4b00'0000U | sf | (t0 << 16U) | (source << 5U) | t0); // sub
	shift_right(t1, t0, 2);
	unit.emit(logical_pattern(false, wide, pattern_0011, t1, t1));
	unit.emit(logical_pattern(false, wide, pattern_0011, t0, t0));
	unit.emit(0x0b00'0000U | sf | (t1 << 16U) | (t0 << 5U) | t0); // add
	unit.emit(0x0b40'0000U | sf | (t0 << 16U) | (4U << 10U) | (t0 << 5U) |
		  t0); // add x0, x0, x0, lsr #4
	unit.emit(logical_pattern(false, wide, pattern_00001111, t0, t0));
	unit.emit(logical_pattern(true, wide, pattern_00000001, 31, t1)); // mov
	unit.emit(0x1b00'7c00U | sf | (t1 << 16U) | (t0 << 5U) | t0);     // mul
	shift_right(result, t0, width - 8U);
}

constexpr std::uint32_t mrs_nzcv = 0xd53b'4200U;
constexpr std::uint32_t msr_nzcv = 0xd51b'4200U;

/* The condition under which the first operand is kept: GT, HI, LT, LO. */
[[nodiscard]] constexpr unsigned keep_first(Operation operation) noexcept
{
	switch (operation) {
	case Operation::signed_maximum:
		return 0xcU;
	case Operation::unsigned_maximum:
		return 0x8U;
	case Operation::signed_minimum:
		return 0xbU;
	default:
		return 0x3U;
	}
}

[[nodiscard]] constexpr bool is_signed(Operation operation) noexcept
{
	return operation == Operation::signed_maximum ||
	       operation == Operation::signed_minimum;
}

} // namespace

std::optional<CsscForm> decode_cssc(std::uint32_t word) noexcept
{
	CsscForm form;
	form.wide = (word & 0x8000'0000U) != 0;
	/* CTZ, CNT, ABS: operations 6 to 8 of the one-source class. */
	if ((word & 0x7fff'8000U) == 0x5ac0'0000U) {
		switch ((word >> 10) & 31U) {
		case 6U:
			form.operation = Operation::count_trailing_zeros;
			return form;
		case 7U:
			form.operation = Operation::population_count;
			return form;
		case 8U:
			form.operation = Operation::absolute_value;
			return form;
		default:
			return std::nullopt;
		}
	}
	/* SMAX, UMAX, SMIN, UMIN (register): bits 11:10; (immediate): bits
	 * 19:18. */
	static constexpr Operation extrema[4]{Operation::signed_maximum,
					      Operation::unsigned_maximum,
					      Operation::signed_minimum,
					      Operation::unsigned_minimum};
	if ((word & 0x7fe0'f000U) == 0x1ac0'6000U) {
		form.operation = extrema[(word >> 10) & 3U];
		return form;
	}
	if ((word & 0x7ff0'0000U) == 0x11c0'0000U) {
		form.operation = extrema[(word >> 18) & 3U];
		form.immediate = true;
		return form;
	}
	return std::nullopt;
}

void lower_cssc_emulated(UnitBuilder &unit, std::uint32_t word,
			 const CsscForm &form) noexcept
{
	const unsigned rd = word & 31U;
	/* A write to the zero register has no effect, whatever the word reads. */
	if (rd == 31U)
		return;
	const unsigned rn = (word >> 5) & 31U;
	const bool wide = form.wide;
	const std::uint32_t sf = sf_bit(wide);
	/* The destination is the pinned register, or scratch1 stored to the
	 * frame after; the operands of the words that read two registers live
	 * in scratch0 and scratch1 and the flags in scratch2. */
	const bool virtual_rd = !guest_in_host(rd);
	switch (form.operation) {
	case Operation::count_trailing_zeros: {
		const auto source = source_of(unit, rn, t0);
		const unsigned result = virtual_rd ? t1 : rd;
		unit.emit(0x5ac0'0000U | sf | (source << 5U) | result);  // rbit
		unit.emit(0x5ac0'1000U | sf | (result << 5U) | result); // clz
		if (virtual_rd)
			unit.store_guest(t1, rd);
		return;
	}
	case Operation::absolute_value: {
		/* (x ^ s) - s with s the sign replicated. */
		const auto source = source_of(unit, rn, t0);
		const unsigned result = virtual_rd ? t1 : rd;
		unit.emit((wide ? 0x937f'fc00U : 0x131f'7c00U) | (source << 5U) |
			  t2);                                              // asr
		unit.emit(0x4a00'0000U | sf | (t2 << 16U) | (source << 5U) | result); // eor
		unit.emit(0x4b00'0000U | sf | (t2 << 16U) | (result << 5U) | result); // sub
		if (virtual_rd)
			unit.store_guest(t1, rd);
		return;
	}
	case Operation::population_count: {
		/* The source is read before the destination is written, in
		 * scratch2 when it lives in the frame (scratch0 and scratch1 are
		 * the count's). */
		const auto source = source_of(unit, rn, t2);
		const unsigned result = virtual_rd ? t2 : rd;
		population_count(unit, wide, source, result);
		if (virtual_rd)
			unit.store_guest(t2, rd);
		return;
	}
	default:
		break;
	}
	/* The extrema: compare, select, and give the flags back. */
	const unsigned condition = keep_first(form.operation);
	const unsigned result = virtual_rd ? t0 : rd;
	unit.emit(mrs_nzcv | t2);
	if (!form.immediate) {
		const unsigned rm = (word >> 16) & 31U;
		const auto left = source_of(unit, rn, t0);
		const auto right = source_of(unit, rm, t1);
		unit.emit(0x6b00'001fU | sf | (right << 16U) | (left << 5U)); // cmp
		unit.emit(0x1a80'0000U | sf | (right << 16U) | (condition << 12U) |
			  (left << 5U) | result);                            // csel
	} else {
		const unsigned encoded = (word >> 10) & 0xffU;
		const std::int64_t value = is_signed(form.operation)
						   ? detail::sign_extend(encoded, 8)
						   : static_cast<std::int64_t>(encoded);
		/* The zero register is no operand of an immediate compare (its
		 * register 31 is SP there): zero is loaded. */
		unsigned left = t0;
		if (rn == 31U)
			unit.load_constant(t0, 0);
		else
			left = source_of(unit, rn, t0);
		/* CMP #imm, or CMN #-imm for a negative immediate. */
		unit.emit((value < 0 ? 0x3100'001fU : 0x7100'001fU) | sf |
			  (static_cast<std::uint32_t>(value < 0 ? -value : value)
			   << 10U) |
			  (left << 5U));
		unit.load_constant(t1, wide ? static_cast<std::uint64_t>(value)
					    : static_cast<std::uint32_t>(value));
		unit.emit(0x1a80'0000U | sf | (t1 << 16U) | (condition << 12U) |
			  (left << 5U) | result);                            // csel
	}
	unit.emit(msr_nzcv | t2);
	if (virtual_rd)
		unit.store_guest(t0, rd);
}

} // namespace uml::cpu::arm64::jit::v2
