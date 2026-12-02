// SPDX-License-Identifier: GPL-2.0-or-later
#include "cpu/arm64/jit/v2/v2_compiler.hpp"

#include "cpu/arm64/detail/instruction_primitives.hpp"
#include "cpu/arm64/jit/v2/v2_exclusive.hpp"
#include "cpu/arm64/jit/v2/v2_fp.hpp"
#include "cpu/arm64/jit/v2/v2_memory.hpp"
#include "cpu/arm64/jit/v2/v2_system.hpp"
#include "cpu/host_capabilities.hpp"

#include <algorithm>
#include <array>
#include <optional>

namespace uml::cpu::arm64::jit::v2 {

namespace {

namespace detail = ::uml::cpu::arm64::detail;

/* What register 31 means in a field: the zero register, the stack pointer,
 * or the field is not a register at all (an immediate, a condition). */
enum class Role : std::uint8_t { none, zero, stack };

struct Shape final {
	Role rd{Role::none};
	Role rn{Role::none};
	Role rm{Role::none};
	Role ra{Role::none};
	/* The word reads its destination too (BFM, MOVK). */
	bool rd_read{};
};

enum class Kind : std::uint8_t {
	data_processing,
	pc_relative,
	branch,
	branch_link,
	branch_conditional,
	compare_branch,
	test_branch,
	branch_register,
	branch_register_link,
	memory,
	fp_data,
	/* A system word, and one that ends its unit (MSR FPCR). */
	system,
	system_end,
	/* A HINT: a word that does nothing the guest can see. */
	hint,
};

struct Decoded final {
	Kind kind;
	Shape shape;
	/* The access, for Kind::memory. */
	MemoryForm memory{};
	/* The word, for Kind::fp_data. */
	FpForm fp{};
	/* The word, for Kind::system and Kind::system_end. */
	SystemForm system{};
};

[[nodiscard]] constexpr bool wide(std::uint32_t word) noexcept
{
	return (word & 0x8000'0000U) != 0;
}

[[nodiscard]] constexpr std::optional<Decoded> data_processing(Shape shape)
{
	return Decoded{Kind::data_processing, shape};
}

/* The decode of one word, or nothing when v2 does not lower it. */
[[nodiscard]] std::optional<Decoded> decode(std::uint32_t word) noexcept
{
	constexpr Role z = Role::zero;
	constexpr Role s = Role::stack;
	/* ADR, ADRP. */
	if ((word & 0x1f00'0000U) == 0x1000'0000U)
		return Decoded{Kind::pc_relative, {.rd = z}};
	/* MOVN, MOVZ, MOVK. */
	if ((word & 0x1f80'0000U) == 0x1280'0000U) {
		const unsigned opcode = (word >> 29) & 3U;
		const unsigned half = (word >> 21) & 3U;
		if (opcode == 1U || (!wide(word) && half >= 2U))
			return std::nullopt;
		return data_processing({.rd = z, .rd_read = opcode == 3U});
	}
	/* ADD, ADDS, SUB, SUBS (immediate). */
	if ((word & 0x1f80'0000U) == 0x1100'0000U)
		return data_processing(
			{.rd = (word & 0x2000'0000U) != 0 ? z : s, .rn = s});
	/* (shifted register); ROR is no shift of an add or a subtract. */
	if ((word & 0x1f20'0000U) == 0x0b00'0000U) {
		if (((word >> 22) & 3U) == 3U ||
		    (!wide(word) && ((word >> 10) & 32U) != 0))
			return std::nullopt;
		return data_processing({.rd = z, .rn = z, .rm = z});
	}
	/* (extended register); the extend's left shift is at most 4. */
	if ((word & 0x1fe0'0000U) == 0x0b20'0000U) {
		if (((word >> 10) & 7U) > 4U)
			return std::nullopt;
		return data_processing(
			{.rd = (word & 0x2000'0000U) != 0 ? z : s, .rn = s, .rm = z});
	}
	/* ADC, ADCS, SBC, SBCS. */
	if ((word & 0x1fe0'fc00U) == 0x1a00'0000U)
		return data_processing({.rd = z, .rn = z, .rm = z});
	/* AND, ORR, EOR, ANDS (immediate). */
	if ((word & 0x1f80'0000U) == 0x1200'0000U) {
		if (!detail::decode_logical_immediate(wide(word), (word >> 22) & 1U,
						      (word >> 16) & 63U,
						      (word >> 10) & 63U))
			return std::nullopt;
		return data_processing(
			{.rd = ((word >> 29) & 3U) == 3U ? z : s, .rn = z});
	}
	/* SBFM, BFM, UBFM. */
	if ((word & 0x1f80'0000U) == 0x1300'0000U) {
		const bool is_wide = wide(word);
		const unsigned opcode = (word >> 29) & 3U;
		const unsigned n = (word >> 22) & 1U;
		const unsigned rotate = (word >> 16) & 63U;
		const unsigned imms = (word >> 10) & 63U;
		if (opcode == 3U || n != static_cast<unsigned>(is_wide) ||
		    (!is_wide && ((rotate | imms) & 32U) != 0) ||
		    !detail::decode_bit_masks(is_wide, n, rotate, imms, false))
			return std::nullopt;
		return data_processing({.rd = z, .rn = z, .rd_read = opcode == 1U});
	}
	/* EXTR. */
	if ((word & 0x1f80'0000U) == 0x1380'0000U) {
		const bool is_wide = wide(word);
		if (((word >> 29) & 3U) != 0U || (word & 0x0020'0000U) != 0U ||
		    ((word >> 22) & 1U) != static_cast<unsigned>(is_wide) ||
		    (!is_wide && ((word >> 10) & 32U) != 0U))
			return std::nullopt;
		return data_processing({.rd = z, .rn = z, .rm = z});
	}
	/* AND, BIC, ORR, ORN, EOR, EON, ANDS, BICS (shifted register). */
	if ((word & 0x1f00'0000U) == 0x0a00'0000U) {
		if (!wide(word) && ((word >> 10) & 32U) != 0)
			return std::nullopt;
		return data_processing({.rd = z, .rn = z, .rm = z});
	}
	/* CSEL, CSINC, CSINV, CSNEG. */
	if ((word & 0x3fe0'0000U) == 0x1a80'0000U) {
		if ((word & 0x0000'0800U) != 0)
			return std::nullopt;
		return data_processing({.rd = z, .rn = z, .rm = z});
	}
	/* CCMN, CCMP: the second operand is an immediate in the form with bit
	 * 11, and the low nibble the flags to set, not a register. */
	if ((word & 0x3fe0'0000U) == 0x3a40'0000U) {
		if ((word & 0x0000'0410U) != 0)
			return std::nullopt;
		return data_processing(
			{.rn = z, .rm = (word & 0x0800U) != 0 ? Role::none : z});
	}
	/* MADD, MSUB, SMADDL, SMSUBL, UMADDL, UMSUBL, SMULH, UMULH. */
	if ((word & 0x1f00'0000U) == 0x1b00'0000U) {
		const unsigned operation = (word >> 21) & 7U;
		if (((word >> 29) & 3U) != 0U || (operation != 0U && !wide(word)) ||
		    (operation != 0U && operation != 1U && operation != 2U &&
		     operation != 5U && operation != 6U))
			return std::nullopt;
		if ((operation == 2U || operation == 6U) &&
		    (((word >> 10) & 31U) != 31U || (word & 0x8000U) != 0U))
			return std::nullopt;
		return data_processing({.rd = z, .rn = z, .rm = z, .ra = z});
	}
	/* UDIV, SDIV, LSLV, LSRV, ASRV, RORV. */
	switch (word & 0x7fe0'fc00U) {
	case 0x1ac0'0800U:
	case 0x1ac0'0c00U:
	case 0x1ac0'2000U:
	case 0x1ac0'2400U:
	case 0x1ac0'2800U:
	case 0x1ac0'2c00U:
		return data_processing({.rd = z, .rn = z, .rm = z});
	default:
		break;
	}
	/* RBIT, REV16, REV32, REV, CLZ, CLS. */
	if ((word & 0x7fff'8000U) == 0x5ac0'0000U) {
		const unsigned operation = (word >> 10) & 31U;
		if (operation > 5U || (operation == 3U && !wide(word)))
			return std::nullopt;
		return data_processing({.rd = z, .rn = z});
	}
	/* B, BL. */
	if ((word & 0x7c00'0000U) == 0x1400'0000U)
		return Decoded{(word & 0x8000'0000U) != 0 ? Kind::branch_link
							  : Kind::branch,
			       {}};
	/* B.cond; BC.cond (bit 4) is FEAT_HBC. */
	if ((word & 0xff00'0010U) == 0x5400'0000U)
		return Decoded{Kind::branch_conditional, {}};
	/* CBZ, CBNZ. */
	if ((word & 0x7e00'0000U) == 0x3400'0000U)
		return Decoded{Kind::compare_branch, {.rn = z}};
	/* TBZ, TBNZ. */
	if ((word & 0x7e00'0000U) == 0x3600'0000U)
		return Decoded{Kind::test_branch, {.rn = z}};
	/* BR, RET; BLR. The authenticated forms differ in bits 15:10. */
	if ((word & 0xffff'fc1fU) == 0xd61f'0000U ||
	    (word & 0xffff'fc1fU) == 0xd65f'0000U)
		return Decoded{Kind::branch_register, {.rn = z}};
	if ((word & 0xffff'fc1fU) == 0xd63f'0000U)
		return Decoded{Kind::branch_register_link, {.rn = z}};
	/* HINT #imm7: NOP, YIELD, WFE, WFI, SEV, SEVL, the pointer-authentication
	 * and branch-target hints (PACIASP, AUTIASP, BTI) and every other
	 * immediate. The guest profile has none of the extensions they belong
	 * to, so each does nothing, as the legacy backend lowers them
	 * (emit_primary_hint). */
	if ((word & 0xffff'f01fU) == 0xd503'201fU)
		return Decoded{Kind::hint, {}};
	/* PRFM (literal, unsigned offset, register offset with a valid extend)
	 * and PRFUM: prefetches never fault and write no register, so they do
	 * nothing here, in the forms the legacy backend lowers the same way
	 * (the pre- and post-index forms are not among them). The prefetch
	 * operation in Rt is any value. */
	if ((word & 0xff00'0000U) == 0xd800'0000U ||
	    (word & 0xffc0'0000U) == 0xf980'0000U ||
	    (word & 0xffe0'0c00U) == 0xf880'0000U ||
	    ((word & 0xffe0'0c00U) == 0xf8a0'0800U && (word & 0x4000U) != 0U))
		return Decoded{Kind::hint, {}};
	/* Barriers and the system registers v2 lowers. */
	if (const auto form = decode_system(word))
		return Decoded{form->ends_unit() ? Kind::system_end : Kind::system,
			       {}, {}, {}, *form};
	/* Integer loads and stores. */
	if (const auto form = decode_memory(word))
		return Decoded{Kind::memory, {}, *form};
	/* Floating-point and Advanced SIMD data processing. */
	if (const auto form = decode_fp(word, ::uml::cpu::host_capabilities()))
		return Decoded{Kind::fp_data, {}, {}, *form};
	return std::nullopt;
}

[[nodiscard]] constexpr bool is_branch(Kind kind) noexcept
{
	return kind != Kind::data_processing && kind != Kind::pc_relative &&
	       kind != Kind::memory && kind != Kind::fp_data &&
	       kind != Kind::system && kind != Kind::hint;
}

/* B.cond, CBZ, CBNZ, TBZ and TBNZ: a unit goes on past them. */
[[nodiscard]] constexpr bool is_conditional(Kind kind) noexcept
{
	return kind == Kind::branch_conditional || kind == Kind::compare_branch ||
	       kind == Kind::test_branch;
}

/* B.cond with the condition AL or NV: taken whatever the flags, so the unit
 * ends after it as it does after B. */
[[nodiscard]] constexpr bool always_taken(std::uint32_t word) noexcept
{
	return (word & 0xff00'0010U) == 0x5400'0000U && (word & 14U) == 14U;
}

/* The conditional branches a unit takes: the unit ends after the last, so
 * that it has at most this many exits that leave on a taken branch. */
inline constexpr std::size_t maximum_unit_conditionals = 6;

/* The guest registers that live in the frame (x18, x23-x29). */
[[nodiscard]] constexpr bool is_virtual(unsigned guest) noexcept
{
	return guest != 31U && !guest_in_host(guest);
}

/* The host registers of the words a lowering rewrites. */
class Substitution final {
public:
	explicit Substitution(UnitBuilder &unit) noexcept : unit_{unit} {}

	/* The host register a source field of the guest word names: the
	 * stack pointer or the zero register for 31 by the field's role, the
	 * pinned register, or a scratch that holds the frame's value. */
	[[nodiscard]] unsigned source(Role role, unsigned field) noexcept
	{
		if (role == Role::none)
			return field;
		if (field == 31U)
			return role == Role::stack ? host_guest_sp : host_zero;
		if (!is_virtual(field))
			return field;
		for (unsigned index = 0; index < loaded_; ++index)
			if (loaded_guest_[index] == field)
				return scratch0 + index;
		if (loaded_ == scratch_count) {
			overflow_ = true;
			return scratch0;
		}
		loaded_guest_[loaded_] = field;
		unit_.load_guest(scratch0 + loaded_, field);
		return scratch0 + loaded_++;
	}

	/* The host register a destination field is computed in: a virtual
	 * register is computed in the scratch that held its old value when the
	 * word reads it, else in the first scratch, and written back by
	 * store(). */
	[[nodiscard]] unsigned destination(Role role, unsigned field,
					   bool read) noexcept
	{
		if (read || role == Role::none)
			return source(role, field);
		if (field != 31U && is_virtual(field))
			return scratch0;
		return source(role, field);
	}

	void store(Role role, unsigned field, unsigned host) noexcept
	{
		if (role != Role::none && field != 31U && is_virtual(field))
			unit_.store_guest(host, field);
	}

	[[nodiscard]] bool overflowed() const noexcept { return overflow_; }

private:
	UnitBuilder &unit_;
	std::array<unsigned, scratch_count> loaded_guest_{};
	unsigned loaded_{};
	bool overflow_{};
};

[[nodiscard]] constexpr std::uint32_t with_field(std::uint32_t word,
						 unsigned shift,
						 unsigned host) noexcept
{
	return (word & ~(31U << shift)) | (host << shift);
}

void lower_data_processing(UnitBuilder &unit, std::uint32_t word,
			   const Shape &shape) noexcept
{
	Substitution registers{unit};
	const unsigned rd = word & 31U;
	const unsigned rn = (word >> 5) & 31U;
	const unsigned ra = (word >> 10) & 31U;
	const unsigned rm = (word >> 16) & 31U;
	const auto host_rd = registers.destination(shape.rd, rd, shape.rd_read);
	const auto host_rn = registers.source(shape.rn, rn);
	const auto host_rm = registers.source(shape.rm, rm);
	const auto host_ra = registers.source(shape.ra, ra);
	if (registers.overflowed()) {
		/* Four distinct virtual sources do not exist in any form. */
		unit.fail();
		return;
	}
	auto native = word;
	if (shape.rd != Role::none)
		native = with_field(native, 0, host_rd);
	if (shape.rn != Role::none)
		native = with_field(native, 5, host_rn);
	if (shape.ra != Role::none)
		native = with_field(native, 10, host_ra);
	if (shape.rm != Role::none)
		native = with_field(native, 16, host_rm);
	unit.emit(native);
	registers.store(shape.rd, rd, host_rd);
}

/* A hint is a NOP, but for the four the legacy backend leaves to the host as
 * they are (YIELD, DGH, CSDB and CLRBHB), so the two backends run the same
 * host words for it. A prefetch (decode) is a NOP, whatever bits 11:5 of its
 * word are: only a word of the HINT space has an immediate. */
void lower_hint(UnitBuilder &unit, std::uint32_t word) noexcept
{
	const unsigned immediate = (word >> 5) & 0x7fU;
	const bool native = (word & 0xffff'f01fU) == 0xd503'201fU &&
			    (immediate == 1U || immediate == 6U ||
			     immediate == 20U || immediate == 22U);
	unit.emit(native ? word : encode::nop);
}

void lower_pc_relative(UnitBuilder &unit, std::uint32_t word,
		       std::uint64_t pc) noexcept
{
	const unsigned rd = word & 31U;
	/* The unit's PC is its key, so the address is a constant. */
	const auto immediate = detail::sign_extend(
		((word >> 5) & 0x7ffffU) << 2 | ((word >> 29) & 3U), 21);
	const std::uint64_t value =
		(word & 0x8000'0000U) != 0
			? (pc & ~std::uint64_t{0xfff}) +
				  static_cast<std::uint64_t>(immediate * 4096)
			: pc + static_cast<std::uint64_t>(immediate);
	if (rd == 31U)
		return;
	if (is_virtual(rd)) {
		unit.load_constant(scratch0, value);
		unit.store_guest(scratch0, rd);
		return;
	}
	unit.load_constant(rd, value);
}

/* A conditional branch whose host word takes the displacement from a fixup,
 * to the exit of its taken side after the exit of its other. */
void lower_conditional_exits(UnitBuilder &unit, std::uint32_t native,
			     FixupKind kind, std::uint32_t index,
			     std::uint64_t pc, std::uint64_t target) noexcept
{
	const auto taken = unit.emit_forward(native, kind);
	unit.link_exit(ExitKind::end, index, pc + 4U);
	unit.bind_forward(taken);
	unit.link_exit(ExitKind::conditional, index, target);
}

void lower_branch(UnitBuilder &unit, std::uint32_t word, const Decoded &decoded,
		  std::uint32_t index) noexcept
{
	const std::uint64_t pc = unit.pc() + 4U * std::uint64_t{index};
	switch (decoded.kind) {
	case Kind::branch:
	case Kind::branch_link: {
		const auto target =
			pc + static_cast<std::uint64_t>(
				     detail::sign_extend(word & 0x03ff'ffffU, 26) * 4);
		if (decoded.kind == Kind::branch_link)
			unit.load_constant(30, pc + 4U);
		unit.link_exit(ExitKind::end, index, target);
		return;
	}
	case Kind::branch_conditional:
	case Kind::compare_branch:
	case Kind::test_branch:
		/* lower_conditional, which knows what comes after. */
		break;
	case Kind::branch_register:
	case Kind::branch_register_link: {
		const unsigned rn = (word >> 5) & 31U;
		const bool links = decoded.kind == Kind::branch_register_link;
		/* A target in a host register that BLR leaves alone is probed in
		 * the table of indirect targets, in place; any other is moved to
		 * scratch0 first (it is read before BLR writes the link register)
		 * and left to the dispatcher. */
		if (guest_in_host(rn) && !(links && rn == 30U)) {
			if (links)
				unit.load_constant(30, pc + 4U);
			unit.exit_indirect(ExitKind::end, index, rn);
			return;
		}
		if (rn == 31U)
			unit.emit(encode::move_x(scratch0, 31));
		else if (is_virtual(rn))
			unit.load_guest(scratch0, rn);
		else
			unit.emit(encode::move_x(scratch0, rn));
		if (decoded.kind == Kind::branch_register_link)
			unit.load_constant(30, pc + 4U);
		unit.exit_register(ExitKind::end, index);
		return;
	}
	case Kind::data_processing:
	case Kind::pc_relative:
	case Kind::memory:
	case Kind::fp_data:
	case Kind::system:
	case Kind::hint:
	case Kind::system_end:
		break;
	}
	unit.fail();
}

/* The guest instruction a conditional branch at `index` goes to, if it is one
 * of the unit's own at or before it, which makes the branch a back-edge. */
[[nodiscard]] std::optional<std::uint32_t> back_target(
	std::uint32_t word, std::uint32_t index) noexcept
{
	std::int64_t displacement;
	if ((word & 0xff00'0010U) == 0x5400'0000U ||
	    (word & 0x7e00'0000U) == 0x3400'0000U)
		displacement = detail::sign_extend((word >> 5) & 0x7ffffU, 19);
	else if ((word & 0x7e00'0000U) == 0x3600'0000U)
		displacement = detail::sign_extend((word >> 5) & 0x3fffU, 14);
	else
		return std::nullopt;
	if (always_taken(word) || displacement > 0 ||
	    static_cast<std::int64_t>(index) + displacement < 0)
		return std::nullopt;
	return static_cast<std::uint32_t>(static_cast<std::int64_t>(index) +
					  displacement);
}

/* A conditional branch of a unit: the taken side leaves the unit, or goes
 * back to an instruction of it, and the unit goes on when it is not taken. At
 * the unit's end both sides leave. */
void lower_conditional(UnitBuilder &unit, std::uint32_t word,
		       const Decoded &decoded, std::uint32_t index,
		       bool last) noexcept
{
	const std::uint64_t pc = unit.pc() + 4U * std::uint64_t{index};
	std::uint32_t native;
	FixupKind kind;
	std::uint64_t target;
	if (decoded.kind == Kind::branch_conditional) {
		target = pc + static_cast<std::uint64_t>(
				      detail::sign_extend((word >> 5) & 0x7ffffU, 19) * 4);
		native = 0x5400'0000U | (word & 15U);
		kind = FixupKind::condition19;
	} else {
		Substitution registers{unit};
		const auto host = registers.source(Role::zero, word & 31U);
		if (decoded.kind == Kind::compare_branch) {
			target = pc + static_cast<std::uint64_t>(
					      detail::sign_extend((word >> 5) & 0x7ffffU, 19) * 4);
			native = (word & 0xff00'0000U) | host;
			kind = FixupKind::condition19;
		} else {
			target = pc + static_cast<std::uint64_t>(
					      detail::sign_extend((word >> 5) & 0x3fffU, 14) * 4);
			native = (word & 0xfff8'0000U) | host;
			kind = FixupKind::test14;
		}
	}
	if (const auto back = back_target(word, index)) {
		/* The branch that takes the other side: B.cond with the opposite
		 * condition, CBZ and CBNZ, TBZ and TBNZ differ in one bit. */
		const auto inverse = decoded.kind == Kind::branch_conditional
					     ? (native ^ 1U)
					     : (native ^ 0x0100'0000U);
		if (!last)
			unit.note_superblock();
		unit.back_edge(inverse, kind, index, *back);
		return;
	}
	if (last || always_taken(word)) {
		lower_conditional_exits(unit, native, kind, index, pc, target);
		return;
	}
	unit.note_superblock();
	unit.conditional_exit(native, kind, index, target);
}

/* Whether the instruction writes the guest's SP, which ends what an earlier
 * test of its alignment proved. */
[[nodiscard]] bool writes_sp(std::uint32_t word, const Decoded &decoded) noexcept
{
	switch (decoded.kind) {
	case Kind::data_processing:
		return decoded.shape.rd == Role::stack && (word & 31U) == 31U;
	case Kind::memory: {
		using Mode = MemoryForm::Mode;
		return decoded.memory.rn == 31U &&
		       (decoded.memory.mode == Mode::pre_index ||
			decoded.memory.mode == Mode::post_index);
	}
	default:
		return false;
	}
}

/* The instructions that a back-edge of the unit branches to, by index. */
[[nodiscard]] std::uint64_t back_edge_targets(
	std::span<const std::uint32_t> words) noexcept
{
	std::uint64_t targets = 0;
	for (std::uint32_t index = 0; index < words.size(); ++index)
		if (const auto target = back_target(words[index], index))
			targets |= std::uint64_t{1} << *target;
	return targets;
}

/* Whether `word` may be one whose lowering holds the guest's vectors or its
 * FP environment (UnitBuilder::note_vectors, note_fp_environment): Advanced
 * SIMD and floating-point data processing, SIMD&FP loads and stores, and the
 * moves of FPCR and FPSR. A unit with such a word keeps the words of the
 * entry's test; a unit whose lowering finds one that this missed is not
 * placed (UnitBuilder::finish). */
[[nodiscard]] constexpr bool may_need_fp(std::uint32_t word) noexcept
{
	return ((word >> 25) & 7U) == 7U ||
	       (((word >> 25) & 5U) == 4U && (word & (1U << 26)) != 0U) ||
	       (word & 0xffdf'ffc0U) == 0xd51b'4400U;
}

} // namespace

bool lowers(std::uint32_t word) noexcept
{
	return decode(word).has_value();
}

bool ends_unit(std::uint32_t word) noexcept
{
	const auto decoded = decode(word);
	return decoded && is_branch(decoded->kind) &&
	       (!is_conditional(decoded->kind) || always_taken(word));
}

bool is_conditional_branch(std::uint32_t word) noexcept
{
	const auto decoded = decode(word);
	return decoded && is_conditional(decoded->kind);
}

std::size_t unit_length(std::span<const std::uint32_t> words) noexcept
{
	/* A load-exclusive that begins an exclusive run is the unit of the run. */
	if (const auto run = decode_exclusive_run(words))
		return run->length;
	std::size_t length = 0;
	std::size_t conditionals = 0;
	while (length < words.size() && length < maximum_unit_instructions) {
		const auto decoded = decode(words[length]);
		if (!decoded)
			break;
		++length;
		if (!is_branch(decoded->kind))
			continue;
		/* A unit goes on past a conditional branch, up to the sixth. */
		if (!is_conditional(decoded->kind) || always_taken(words[length - 1]) ||
		    ++conditionals == maximum_unit_conditionals)
			break;
	}
	return length;
}

void lower_unit(UnitBuilder &unit,
		std::span<const std::uint32_t> words) noexcept
{
	if (words.size() != unit.length()) {
		unit.fail();
		return;
	}
	/* The test of the dispatch's FP setup follows the charge, in a unit
	 * that may need it. */
	if (std::any_of(words.begin(), words.end(), may_need_fp))
		unit.reserve_entry_test();
	if (const auto run = decode_exclusive_run(words);
	    run && run->length == words.size()) {
		lower_exclusive_run(unit, words, *run);
		unit.finish();
		return;
	}
	const auto targets = back_edge_targets(words);
	bool ended = false;
	for (std::uint32_t index = 0; index < words.size();) {
		unit.begin_instruction(index);
		if ((targets & (std::uint64_t{1} << index)) != 0)
			unit.forget_sp();
		const auto decoded = decode(words[index]);
		if (!decoded || ended) {
			unit.fail();
			return;
		}
		const auto last = index + 1 == words.size();
		switch (decoded->kind) {
		case Kind::data_processing:
			lower_data_processing(unit, words[index], decoded->shape);
			break;
		case Kind::pc_relative:
			lower_pc_relative(unit, words[index],
					  unit.pc() + 4U * std::uint64_t{index});
			break;
		case Kind::memory: {
			/* The accesses of the next instructions that one probe
			 * serves: a branch target begins a run, never joins one. */
			std::array<RunMember, maximum_run> run;
			std::size_t available = 0;
			run[available++] = {words[index], decoded->memory, index};
			while (available < maximum_run &&
			       index + available < words.size() &&
			       (targets & (std::uint64_t{1} << (index + available))) == 0) {
				const auto next = decode(words[index + available]);
				if (!next || next->kind != Kind::memory)
					break;
				run[available] = {words[index + available], next->memory,
						  static_cast<std::uint32_t>(index + available)};
				++available;
			}
			const auto shared =
				run_length(std::span<const RunMember>{run.data(), available});
			if (shared >= 2) {
				lower_run(unit, std::span<const RunMember>{run.data(), shared});
				for (std::size_t member = 1; member < shared; ++member)
					unit.begin_instruction(
						static_cast<std::uint32_t>(index + member));
				index += static_cast<std::uint32_t>(shared);
				continue;
			}
			lower_memory(unit, words[index], decoded->memory, index);
			break;
		}
		case Kind::fp_data:
			lower_fp(unit, words[index], decoded->fp);
			break;
		case Kind::system:
			lower_system(unit, words[index], decoded->system, index);
			break;
		case Kind::system_end:
			lower_system(unit, words[index], decoded->system, index);
			ended = true;
			break;
		case Kind::hint:
			lower_hint(unit, words[index]);
			break;
		case Kind::branch_conditional:
		case Kind::compare_branch:
		case Kind::test_branch:
			lower_conditional(unit, words[index], *decoded, index, last);
			/* The last conditional of a unit that is no back-edge has
			 * left on both sides already. */
			ended = last && !back_target(words[index], index);
			break;
		default:
			lower_branch(unit, words[index], *decoded, index);
			ended = true;
			break;
		}
		if (writes_sp(words[index], *decoded))
			unit.forget_sp();
		++index;
	}
	if (!ended)
		unit.link_exit(ExitKind::end,
			       static_cast<std::uint32_t>(words.size() - 1),
			       unit.pc() + 4U * words.size());
	unit.finish();
}

} // namespace uml::cpu::arm64::jit::v2
