// SPDX-License-Identifier: GPL-2.0-or-later
#include "cpu/arm64/aarch32/decode.hpp"
#if defined(UML_A32_DECODER_TREE_REFERENCE)
#include "cpu/arm64/aarch32/decode_reference.hpp"
#endif

#include <bit>
#include <string_view>

namespace uml::cpu::arm64::aarch32 {

namespace {

constexpr std::uint8_t kAlways = 14;

bool constraint_holds(const Constraint &constraint, std::uint32_t word) noexcept
{
	std::uint32_t value = 0;
	for (unsigned index = 0; index < 3 && constraint.width[index] != 0; ++index) {
		const unsigned width = constraint.width[index];
		value = value << width | (word >> constraint.low[index] & ((1U << width) - 1));
	}
	const bool equal = (value & constraint.keep) == constraint.want;
	return equal != constraint.negate;
}

bool row_matches(const Row &row, std::uint32_t word) noexcept
{
	if ((word & row.mask) != row.value)
		return false;
	for (unsigned index = 0; index < row.constraint_count; ++index)
		if (!constraint_holds(kConstraints[row.constraint_first + index], word))
			return false;
	return true;
}

/* The row that matches the word in the tree at and below `node`, or null. */
const Row *walk_tree(const Node *node, std::uint32_t word) noexcept
{
	while (node->bit >= 0)
		node = &kNodes[word >> node->bit & 1U ? node->second : node->first];
	for (unsigned index = 0; index < node->second; ++index) {
		const Row &row = kRows[kLeafRows[node->first + index]];
		if (row_matches(row, word))
			return &row;
	}
	return nullptr;
}

/* The row of the isa's tree that matches the word, or null. */
const Row *find_row(Isa isa, std::uint32_t word) noexcept
{
	return walk_tree(
		&kNodes[kTreeRoots[static_cast<std::size_t>(isa)]], word);
}

#if defined(UML_A32_DECODER_TREE_REFERENCE)
std::uint64_t looked_up_by_prefix;
#endif

/* find_row() for a Thumb word of decode_thumb(), with the prefix tables in
 * front of the tree: kT16Rows answers for most 16-bit words (a halfword below
 * 0xE800 in the upper half), and a 32-bit word starts below the tests of its
 * upper bits. */
const Row *lookup_row(Isa isa, std::uint32_t word) noexcept
{
	if (isa == Isa::t16) {
		const std::uint16_t row = kT16Rows[word >> kT16PrefixShift];
		if (row != kNoT16Row) {
#if defined(UML_A32_DECODER_TREE_REFERENCE)
			++looked_up_by_prefix;
#endif
			return &kRows[row];
		}
	} else if (isa == Isa::t32) {
		const std::uint16_t start =
			kT32Starts[(word >> kT32PrefixShift) - kT32FirstPrefix];
#if defined(UML_A32_DECODER_TREE_REFERENCE)
		++looked_up_by_prefix;
#endif
		return walk_tree(&kNodes[start], word);
	}
	return find_row(isa, word);
}

constexpr std::uint32_t field(std::uint32_t word, unsigned low, unsigned width) noexcept
{
	return word >> low & ((1U << width) - 1);
}

/* Resolve a coprocessor access to a register the profile has. The fields sit
 * at the same word positions in A32 and T32. */
SysReg coprocessor_register(Form form, std::uint32_t word) noexcept
{
	const bool read = field(word, 20, 1) != 0;
	const unsigned opc1 = field(word, 21, 3);
	const unsigned crn = field(word, 16, 4);
	const unsigned crm = field(word, 0, 4);
	const unsigned opc2 = field(word, 5, 3);
	if (!(field(word, 8, 1) == 1)) {
		/* Coprocessor 14: only the Jazelle ID register, which a Cortex-A72
		 * reads as zero at EL0 (MRC p14, 7, <Rt>, c0, c0, 0). */
		const bool mrc = form == Form::MRC_A1 || form == Form::MRC_T1;
		return mrc && read && opc1 == 7 && crn == 0 && crm == 0 && opc2 == 0 ? SysReg::read_zero
										       : SysReg::none;
	}
	switch (form) {
	case Form::MRC_A1:
	case Form::MRC_T1:
		if (!read || opc1 != 0)
			return SysReg::none;
		/* PMUSERENR, which reads zero while the guest has no user access
		 * to a performance monitor. */
		if (crn == 9 && crm == 14 && opc2 == 0)
			return SysReg::read_zero;
		if (crn == 13 && crm == 0 && opc2 == 3)
			return SysReg::tpidruro;
		if (crn == 13 && crm == 0 && opc2 == 2)
			return SysReg::tpidrurw_read;
		if (crn == 14 && crm == 0 && opc2 == 0)
			return SysReg::cntfrq;
		return SysReg::none;
	case Form::MCR_A1:
	case Form::MCR_T1:
		if (read || opc1 != 0)
			return SysReg::none;
		if (crn == 13 && crm == 0 && opc2 == 2)
			return SysReg::tpidrurw_write;
		if (crn == 7 && crm == 10 && opc2 == 5)
			return SysReg::cp15_dmb;
		if (crn == 7 && crm == 10 && opc2 == 4)
			return SysReg::cp15_dsb;
		if (crn == 7 && crm == 5 && opc2 == 4)
			return SysReg::cp15_isb;
		return SysReg::none;
	case Form::MRRC_A1:
	case Form::MRRC_T1:
		/* MRRC p15, 1, <Rt>, <Rt2>, c14 is CNTVCT. */
		if (read && field(word, 4, 4) == 1 && crm == 14)
			return SysReg::cntvct;
		return SysReg::none;
	default:
		return SysReg::none;
	}
}

void undefine(Instruction &result, Reason reason) noexcept
{
	result.status = Status::undefined;
	result.reason = reason;
}

/* The should-be bits of the hint spaces that the decode index leaves out: a
 * reserved hint whose SBO or SBZ bits differ is UNPREDICTABLE. */
bool reserved_hint_violated(Isa isa, std::uint32_t word) noexcept
{
	if (isa == Isa::a32)
		return (word >> 28) != 0xF && (word >> 20 & 0xFF) == 0x32 && (word >> 12 & 0xF) != 0xF;
	if (isa == Isa::t32)
		return (word >> 20) == 0xF3A
			&& ((word >> 16 & 0xF) != 0xF || (word >> 13 & 1) != 0 || (word >> 8 & 0xF) != 0);
	return false;
}

/* An A32 or T32 CPSIE or CPSID with an empty mask (A, I and F clear) and the
 * mode field zero: a Cortex-A72 treats it as a NOP, as it does the valid
 * forms at EL0. Any other mode, with or without the M bit, and an IT block
 * stay refused. */
bool empty_cps_mask(std::uint32_t word, bool thumb, ItState it) noexcept
{
	const unsigned imod = thumb ? word >> 9 & 3U : word >> 18 & 3U;
	const unsigned flags = thumb ? word >> 5 & 7U : word >> 6 & 7U;
	return !it.active() && (imod >> 1) == 1 && flags == 0 && (word & 0x1FU) == 0;
}

/* The encodings the XML calls UNPREDICTABLE that execute, because Arm cores
 * run them and code in use holds them. Each form's program sets the operands
 * before that check, except where noted.
 *
 * CMP (register) T2 of two low registers (0x4500..0x453f) is the compare,
 * which unoptimized Clang emits. T32 STM, STMDB, LDM and LDMDB of one
 * register move that one word; Bionic's Cortex-A9 string routines store with
 * one. The XML's other conditions on those four still hold: not the PC as the
 * base, no writeback of a base in the list, neither the SP nor the PC stored,
 * the SP not loaded, and the PC loaded in an IT block only by its last
 * instruction.
 *
 * A Cortex-A72 measurement decides the rest: T16 MOV (register) T2 of
 * 0x0000..0x003f in an IT block is the flagless MOV<c> of its registers; a
 * conditional A32 CSDB and a T32 CSDB in an IT block are NOPs, and SSBB and
 * PSSBB in an IT block are the barrier, as DSB is; a CPS with an empty mask
 * is a NOP in A32 and T32 but not in T16 (the program stops before it sets
 * the CPS operands, so the word decides). */
bool executes_although_unpredictable(Form form, std::uint32_t word, const Operands &operands,
	ItState it) noexcept
{
	const unsigned list = operands.registers;
	const auto listed = [list](int index) { return (list >> index & 1U) != 0; };
	const bool one_word = std::popcount(list) == 1 && operands.n != 15
		&& !(operands.wback && listed(operands.n)) && !listed(13);
	switch (form) {
	case Form::CMP_r_T2:
		return operands.n < 8 && operands.m < 8;
	case Form::STM_T2:
	case Form::STMDB_T1:
		return one_word && !listed(15);
	case Form::LDM_T2:
	case Form::LDMDB_T1:
		return one_word && !(listed(15) && it.active() && !it.last());
	case Form::MOV_r_T2:
	case Form::CSDB_A1:
	case Form::CSDB_T1:
	case Form::SSBB_T1:
	case Form::PSSBB_T1:
		return true;
	case Form::CPSID_A1_AS:
	case Form::CPSID_A1_ASM:
	case Form::CPSIE_A1_AS:
	case Form::CPSIE_A1_ASM:
		return empty_cps_mask(word, false, it);
	case Form::CPSID_T2_AS:
	case Form::CPSID_T2_ASM:
	case Form::CPSIE_T2_AS:
	case Form::CPSIE_T2_ASM:
		return empty_cps_mask(word, true, it);
	default:
		return false;
	}
}

/* SETEND LE, the one SETEND the profile runs: A32 0xF1010000 and T16 0xB650,
 * in an IT block too, with every should-be-zero bit clear. A Cortex-A72 runs
 * it as a NOP (the endianness is already little) and switches to big-endian
 * for SETEND BE, which stays refused with the PSTATE.E state it would set. A
 * SETEND with a should-be-zero bit set is refused too, as the profile reason
 * of the form (the should-be-zero check comes after). */
bool setend_little(Form form, std::uint32_t word) noexcept
{
	if (form == Form::SETEND_A1)
		return word == 0xF1010000U;
	return form == Form::SETEND_T1 && word == 0xB6500000U;
}

/* An LDM or STM of user registers (the S bit set, the register list without
 * the PC): the form at EL0 is the plain transfer, whatever W says. */
bool user_transfer(Form form) noexcept
{
	return form == Form::LDM_u_A1_AS || form == Form::STM_u_A1_AS;
}

/* The same with an empty register list, whatever the base register and W: a
 * Cortex-A72 runs it as a NOP, with no access to memory and no writeback. */
bool empty_user_transfer(Form form, std::uint32_t word) noexcept
{
	return user_transfer(form) && (word & 0xFFFFU) == 0;
}

/* The coprocessor 15 registers a Cortex-A72 leaves the flags alone for when
 * an MRC names the PC as its destination. */
bool reads_into_pc_ignored(SysReg sysreg, std::uint32_t word) noexcept
{
	switch (sysreg) {
	case SysReg::tpidruro:
	case SysReg::tpidrurw_read:
	case SysReg::cntfrq:
		return true;
	case SysReg::read_zero:
		return field(word, 8, 1) == 1; /* PMUSERENR, not the Jazelle ID register */
	default:
		return false;
	}
}

/* The reason an operand program's UNPREDICTABLE outcome gives. VMULL (integer)
 * T1 calls a missing FEAT_PMULL UNPREDICTABLE where its A1 twin calls it
 * UNDEFINED, and tests the IT block first. For the polynomial multiply of
 * 64-bit elements (op 1 in bit 9, size 2 in bits 21:20), both outcomes belong
 * to a profile without the feature, so it is refused for the feature in and
 * out of an IT block alike; any other UNPREDICTABLE outcome of the form keeps
 * its reason. */
Reason unpredictable_reason(Form form, std::uint32_t word, const Profile &profile) noexcept
{
	if (form == Form::VMULL_i_T1 && (word >> 9 & 1U) == 1 && (word >> 20 & 3U) == 2
		&& !profile.features.has(Feature::pmull))
		return Reason::feature;
	return Reason::unpredictable;
}

/* Everything past the row: the profile, the operand program and the checks
 * the table cannot make. */
void decode_form(Instruction &result, const Row &row, std::uint32_t word, ItState it,
	const Profile &profile) noexcept
{
	const FormInfo &info = kForms[row.form];
	result.form = static_cast<Form>(row.form);
	if (row.kind == RowKind::unpredictable) {
		undefine(result, Reason::unpredictable);
		return;
	}
	if (info.availability == Availability::undefined_at_el0) {
		/* SETEND LE leaves the endianness the profile has: a NOP. An LDM or
		 * STM of user registers with an empty list transfers nothing and
		 * writes nothing back. */
		if (setend_little(result.form, word) || empty_user_transfer(result.form, word)) {
			result.status = Status::nop;
			result.reason = Reason::none;
			return;
		}
		undefine(result, Reason::profile);
		return;
	}
	if (info.feature != kNoFeature
		&& !profile.features.has(static_cast<Feature>(info.feature))) {
		undefine(result, Reason::feature);
		return;
	}
	if ((word & info.should_mask) != info.should_value) {
		undefine(result, Reason::unpredictable);
		return;
	}
	const Context ctx{it, result.isa != Isa::a32, profile.features};
	switch (run_program(info.program, word, ctx, result.operands)) {
	case Outcome::ok:
		break;
	case Outcome::nop:
		result.status = Status::nop;
		result.reason = Reason::none;
		return;
	case Outcome::unpredictable:
		if (!executes_although_unpredictable(result.form, word, result.operands, it)) {
			undefine(result, unpredictable_reason(result.form, word, profile));
			return;
		}
		break;
	case Outcome::feature:
		undefine(result, Reason::feature);
		return;
	case Outcome::undefined:
	case Outcome::see:
		undefine(result, Reason::unallocated);
		return;
	}
	switch (info.check) {
	case Check::none:
		break;
	case Check::coprocessor:
		result.sysreg = coprocessor_register(result.form, word);
		if (result.sysreg == SysReg::none) {
			undefine(result, Reason::profile);
			return;
		}
		/* A Cortex-A72 changes nothing for a read of a coprocessor 15 register
		 * (TPIDRURO, TPIDRURW, CNTFRQ, PMUSERENR) into the PC (APSR_nzcv),
		 * where the Jazelle ID register of coprocessor 14 clears the flags. */
		if (reads_into_pc_ignored(result.sysreg, word) && result.operands.t == 15) {
			result.sysreg = SysReg::none;
			result.status = Status::nop;
			result.reason = Reason::none;
			return;
		}
		break;
	case Check::apsr:
		/* Only the APSR is reachable at EL0, never an SPSR. */
		if (result.operands.read_spsr || result.operands.write_spsr) {
			undefine(result, Reason::profile);
			return;
		}
		/* An MSR whose x field is set writes PSTATE.E from bit 9 of its value,
		 * the endianness the profile does not implement, and no other bit at
		 * EL0 (the c field is ignored too). An immediate with that bit set is
		 * refused here; a register's bit is not known until it runs, where
		 * the engines raise the undefined instruction for a set bit. */
		if (result.form == Form::MSR_i_A1_AS && (field(word, 16, 4) & 2U) != 0
			&& (result.operands.imm32 >> 9 & 1) != 0) {
			undefine(result, Reason::profile);
			return;
		}
		break;
	case Check::fpscr:
		/* VMRS and VMSR reach FPSCR only; FPSID, MVFRn and FPEXC are
		 * privileged. */
		if (field(word, 16, 4) != 1) {
			undefine(result, Reason::profile);
			return;
		}
		break;
	}
	if (info.alu_exception_return && result.operands.d == 15 && result.operands.setflags) {
		undefine(result, Reason::unpredictable);
		return;
	}
	result.status = info.nop ? Status::nop : Status::ok;
	result.reason = Reason::none;
}

/* The word a Cortex-A72 executes in place of one that the profile or the
 * decode index leaves out, or the word itself. Each is measured to be the
 * neighbouring encoding, and the XML calls it UNPREDICTABLE or privileged at
 * EL0 (the LDRD and STRD case lists it, with the neighbour among the allowed
 * outcomes):
 *
 * - An A32 LDM or STM of user registers (the S bit set; an LDM with the PC in
 *   its list is an exception return and stays refused) is the LDM or STM
 *   without the S bit: at EL0 the user registers are the registers. With W set
 *   the A72 does the same and does not write back, so the neighbour has W
 *   clear too. With an empty list it is a NOP (empty_user_transfer()).
 * - An A32 LDRD or STRD with P clear and W set, which no row owns, is the
 *   post-indexed one.
 * - A T32 STRD (immediate) with the PC as the base, which the index leaves out,
 *   stores at the word-aligned PC value, plus or minus the offset unless P is
 *   clear, and does not write back: decode as the neighbour with another base
 *   register (one that neither transfer register is), then name the PC.
 *
 * A word whose neighbour is itself refused is refused for that reason. */
std::uint32_t measured_neighbour(Isa isa, std::uint32_t word, const Row *row) noexcept
{
	if (isa == Isa::a32) {
		if ((word >> 28) == 0xF)
			return word;
		if (row != nullptr) {
			const Form form = static_cast<Form>(row->form);
			if (user_transfer(form) && (word & 0xFFFFU) != 0)
				return word & ~((1U << 22) | (1U << 21));
			return word;
		}
		return (word & 0x0F3000D0U) == 0x002000D0U ? word & ~(1U << 21) : word;
	}
	if (isa == Isa::t32 && row == nullptr) {
		const std::uint32_t half = word >> 16;
		const bool strd_pc = (half & 0xFE50U) == 0xE840U && (half & 0xFU) == 0xFU
			&& ((half >> 8 & 1U) | (half >> 5 & 1U)) != 0;
		if (strd_pc) {
			unsigned base = 0;
			while (base == field(word, 12, 4) || base == field(word, 8, 4))
				++base;
			return (word & ~0x000F0000U) | base << 16;
		}
	}
	return word;
}

/* Decodes a word whose row is `row` (null: no encoding owns it). */
Instruction decode_row(Isa isa, std::uint32_t word, const Row *row, ItState it,
	const Profile &profile) noexcept
{
	if (isa != Isa::t16) {
		const std::uint32_t neighbour = measured_neighbour(isa, word, row);
		if (neighbour != word) {
			Instruction result = decode_row(isa, neighbour, find_row(isa, neighbour), it, profile);
			result.word = word;
			if (isa == Isa::t32 && result.status == Status::ok) {
				result.operands.n = 15;
				result.operands.wback = false;
				if (!result.operands.index) {
					result.operands.index = true;
					result.operands.imm32 = 0;
				}
			}
			return result;
		}
	}
	/* Start with the complete operand image so the compiler can clear it
	 * in wide stores, including the gaps between members. */
	static constexpr Operands empty{};
	Instruction result{.operands = empty};
	result.isa = isa;
	result.length = isa == Isa::t16 ? 2 : 4;
	result.word = word;
	const bool thumb = isa != Isa::a32;
	result.in_it = thumb && it.active();
	result.last_in_it = thumb && it.last();
	result.next_it = result.in_it ? it.advance() : ItState{};
	if (row == nullptr)
		return result; /* undefined, unallocated */
	if (row->kind == RowKind::reserved_hint) {
		result.form = Form::ReservedHint;
		if (reserved_hint_violated(isa, word)) {
			undefine(result, Reason::unpredictable);
		} else {
			result.status = Status::nop;
			result.reason = Reason::none;
		}
	} else {
		decode_form(result, *row, word, it, profile);
	}
	const FormInfo &info = result.info();
	/* UDF in an IT block is undefined whatever the block's condition. */
	const bool permanently_undefined = result.form == Form::UDF_T1 || result.form == Form::UDF_T2;
	if (info.conditional && result.status != Status::undefined && !permanently_undefined) {
		if (info.cond_low != kNoCond)
			result.cond = static_cast<std::uint8_t>(field(word, info.cond_low, 4));
		else if (result.in_it)
			result.cond = static_cast<std::uint8_t>(it.cond());
		else
			result.cond = kAlways;
	}
	if (result.form == Form::IT_T1 && result.status == Status::ok) {
		const unsigned firstcond = field(word, 20, 4);
		const unsigned mask = field(word, 16, 4);
		result.next_it = ItState::from_it(firstcond, mask);
		result.it_length = static_cast<std::uint8_t>(4 - std::countr_zero(mask));
	}
	return result;
}

} // namespace

Instruction decode_a32(std::uint32_t word, const Profile &profile) noexcept
{
	return decode_row(Isa::a32, word, lookup_row(Isa::a32, word), ItState{}, profile);
}

Instruction decode_thumb(std::uint32_t word, ItState it, const Profile &profile) noexcept
{
	const bool wide = thumb_length(static_cast<std::uint16_t>(word >> 16)) == 4;
	const Isa isa = wide ? Isa::t32 : Isa::t16;
	if (!wide)
		word &= 0xFFFF0000U;
	return decode_row(isa, word, lookup_row(isa, word), it, profile);
}

#if defined(UML_A32_DECODER_TREE_REFERENCE)
Instruction decode_thumb_by_tree(
	std::uint32_t word, ItState it, const Profile &profile) noexcept
{
	const bool wide = thumb_length(static_cast<std::uint16_t>(word >> 16)) == 4;
	const Isa isa = wide ? Isa::t32 : Isa::t16;
	if (!wide)
		word &= 0xFFFF0000U;
	return decode_row(isa, word, find_row(isa, word), it, profile);
}

std::uint64_t prefix_table_uses() noexcept
{
	return looked_up_by_prefix;
}
#endif

Form classify(Isa isa, std::uint32_t word) noexcept
{
	const Row *row = find_row(isa, word);
	if (row == nullptr)
		return Form::Undefined;
	return row->kind == RowKind::reserved_hint ? Form::ReservedHint
						   : static_cast<Form>(row->form);
}

} // namespace uml::cpu::arm64::aarch32
