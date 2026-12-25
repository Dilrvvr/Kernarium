// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstdint>

/* Entry tables of the register-baked scalar bank that
 * engine/generate_baked.py emits. Each table lists its family's entries in
 * the generator's enumeration order: destination-major register pairs,
 * registers in offset order with the four high-byte registers after the
 * sixteen low ones, and the sixteen bases followed by "none". The index
 * helpers in native_builder.cpp are the only readers; keep them and the
 * generator in step.
 *
 * A fused [base + displacement] entry a 32-bit program can name has a second
 * entry `compat32_entry_bytes` before it, which computes a 32-bit address;
 * the tables hold the ordinary one.
 */
namespace uml::cpu::x86_64::gadgets::baked {

inline constexpr unsigned gpr_slots = 16;
inline constexpr unsigned byte_slots = 20;
inline constexpr unsigned base_slots = 17;
inline constexpr unsigned no_base_slot = 16;
inline constexpr unsigned scale_slots = 4;

/* A 32-bit program's entries: the registers it names, the bases of its
 * `ea32` address entries followed by "none", and the distance of a fused
 * entry's second entry before it. */
inline constexpr unsigned compat32_gpr_slots = 8;
inline constexpr unsigned compat32_base_slots = 9;
inline constexpr unsigned compat32_no_base_slot = 8;
inline constexpr std::uintptr_t compat32_entry_bytes = 16;

extern "C" {

#define UML_X86_BAKED_ARITH_WIDTH(op, width) \
	extern const std::uintptr_t uml_x86_64_baked_##op##_##width##_rr[]; \
	extern const std::uintptr_t uml_x86_64_baked_##op##_##width##_ri[]; \
	extern const std::uintptr_t uml_x86_64_baked_##op##_##width##_rm[]; \
	extern const std::uintptr_t uml_x86_64_baked_##op##_##width##_xrm[]; \
	extern const std::uintptr_t uml_x86_64_baked_##op##_##width##_mr[]; \
	extern const std::uintptr_t uml_x86_64_baked_##op##_##width##_xmr[]; \
	extern const std::uintptr_t uml_x86_64_baked_##op##_##width##_mi[];
#define UML_X86_BAKED_ARITH(op) \
	UML_X86_BAKED_ARITH_WIDTH(op, 8) \
	UML_X86_BAKED_ARITH_WIDTH(op, 16) \
	UML_X86_BAKED_ARITH_WIDTH(op, 32) \
	UML_X86_BAKED_ARITH_WIDTH(op, 64) \
	extern const std::uintptr_t uml_x86_64_baked_##op##_xmi[];
UML_X86_BAKED_ARITH(add)
UML_X86_BAKED_ARITH(sub)
UML_X86_BAKED_ARITH(and)
UML_X86_BAKED_ARITH(or)
UML_X86_BAKED_ARITH(xor)
UML_X86_BAKED_ARITH(cmp)
UML_X86_BAKED_ARITH(test)
#undef UML_X86_BAKED_ARITH
#undef UML_X86_BAKED_ARITH_WIDTH

#define UML_X86_BAKED_MOVE(width) \
	extern const std::uintptr_t uml_x86_64_baked_move_##width##_rr[]; \
	extern const std::uintptr_t uml_x86_64_baked_move_##width##_ri[]; \
	extern const std::uintptr_t uml_x86_64_baked_move_##width##_rm[]; \
	extern const std::uintptr_t uml_x86_64_baked_move_##width##_xm[]; \
	extern const std::uintptr_t uml_x86_64_baked_move_##width##_mr[]; \
	extern const std::uintptr_t uml_x86_64_baked_move_##width##_xmr[]; \
	extern const std::uintptr_t uml_x86_64_baked_move_##width##_mi[]; \
	extern const std::uintptr_t uml_x86_64_baked_increment_##width##_r[]; \
	extern const std::uintptr_t uml_x86_64_baked_decrement_##width##_r[]; \
	extern const std::uintptr_t uml_x86_64_baked_negate_##width##_r[]; \
	extern const std::uintptr_t uml_x86_64_baked_not_##width##_r[]; \
	extern const std::uintptr_t \
		uml_x86_64_baked_increment_settled_##width##_r[]; \
	extern const std::uintptr_t \
		uml_x86_64_baked_increment_borrow_##width##_r[]; \
	extern const std::uintptr_t \
		uml_x86_64_baked_increment_carry_##width##_r[]; \
	extern const std::uintptr_t \
		uml_x86_64_baked_increment_clear_##width##_r[]; \
	extern const std::uintptr_t \
		uml_x86_64_baked_decrement_settled_##width##_r[]; \
	extern const std::uintptr_t \
		uml_x86_64_baked_decrement_borrow_##width##_r[]; \
	extern const std::uintptr_t \
		uml_x86_64_baked_decrement_carry_##width##_r[]; \
	extern const std::uintptr_t \
		uml_x86_64_baked_decrement_clear_##width##_r[];
UML_X86_BAKED_MOVE(8)
UML_X86_BAKED_MOVE(16)
UML_X86_BAKED_MOVE(32)
UML_X86_BAKED_MOVE(64)
#undef UML_X86_BAKED_MOVE
extern const std::uintptr_t uml_x86_64_baked_move_xmi[];

#define UML_X86_BAKED_EXTEND(name) \
	extern const std::uintptr_t uml_x86_64_baked_##name##_rr[]; \
	extern const std::uintptr_t uml_x86_64_baked_##name##_rm[]; \
	extern const std::uintptr_t uml_x86_64_baked_##name##_xm[];
UML_X86_BAKED_EXTEND(zext_8_32)
UML_X86_BAKED_EXTEND(zext_8_64)
UML_X86_BAKED_EXTEND(zext_16_32)
UML_X86_BAKED_EXTEND(zext_16_64)
UML_X86_BAKED_EXTEND(sext_8_32)
UML_X86_BAKED_EXTEND(sext_8_64)
UML_X86_BAKED_EXTEND(sext_16_32)
UML_X86_BAKED_EXTEND(sext_16_64)
UML_X86_BAKED_EXTEND(sext_32_64)
#undef UML_X86_BAKED_EXTEND
extern const std::uintptr_t uml_x86_64_baked_zext_8_16_rr[];
extern const std::uintptr_t uml_x86_64_baked_sext_8_16_rr[];

extern const std::uintptr_t uml_x86_64_baked_ea[];
extern const std::uintptr_t uml_x86_64_baked_lea_32[];
extern const std::uintptr_t uml_x86_64_baked_lea_32_x[];
extern const std::uintptr_t uml_x86_64_baked_lea_64[];
extern const std::uintptr_t uml_x86_64_baked_lea_64_x[];
extern const std::uintptr_t uml_x86_64_baked_push_64_r[];
extern const std::uintptr_t uml_x86_64_baked_pop_64_r[];
extern const std::uintptr_t uml_x86_64_baked_ea32[];
extern const std::uintptr_t uml_x86_64_baked_push_32_r[];
extern const std::uintptr_t uml_x86_64_baked_pop_32_r[];
/* CMP or TEST reg, imm or reg, reg with the conditional branch after it,
 * indexed by the branch's x86 condition code times gpr_slots plus the
 * destination register; a condition the pair cannot answer from the host
 * flags is a null entry. */
extern const std::uintptr_t uml_x86_64_baked_cmp_32_ri_jcc[];
extern const std::uintptr_t uml_x86_64_baked_cmp_64_ri_jcc[];
extern const std::uintptr_t uml_x86_64_baked_test_32_ri_jcc[];
extern const std::uintptr_t uml_x86_64_baked_test_64_ri_jcc[];
extern const std::uintptr_t uml_x86_64_baked_cmp_32_rr_jcc[];
extern const std::uintptr_t uml_x86_64_baked_cmp_64_rr_jcc[];
extern const std::uintptr_t uml_x86_64_baked_test_32_rr_jcc[];
extern const std::uintptr_t uml_x86_64_baked_test_64_rr_jcc[];
/* ADD, SUB, AND, OR and XOR without the flag record, laid out as the rr and
 * ri tables: for a producer whose flags the next instruction replaces. */
#define UML_X86_BAKED_UNRECORDED(op) \
	extern const std::uintptr_t uml_x86_64_baked_##op##_32_rr_unrecorded[]; \
	extern const std::uintptr_t uml_x86_64_baked_##op##_32_ri_unrecorded[]; \
	extern const std::uintptr_t uml_x86_64_baked_##op##_64_rr_unrecorded[]; \
	extern const std::uintptr_t uml_x86_64_baked_##op##_64_ri_unrecorded[];
UML_X86_BAKED_UNRECORDED(add)
UML_X86_BAKED_UNRECORDED(sub)
UML_X86_BAKED_UNRECORDED(and)
UML_X86_BAKED_UNRECORDED(or)
UML_X86_BAKED_UNRECORDED(xor)
#undef UML_X86_BAKED_UNRECORDED
/* SHL, SHR and SAR reg, imm, indexed by the destination, and IMUL reg, reg,
 * indexed by destination times gpr_slots plus source, each with a twin that
 * leaves the flags alone. A shift takes its masked, nonzero count. */
#define UML_X86_BAKED_SHIFT_MULTIPLY(width) \
	extern const std::uintptr_t uml_x86_64_baked_shl_##width##_ri[]; \
	extern const std::uintptr_t uml_x86_64_baked_shr_##width##_ri[]; \
	extern const std::uintptr_t uml_x86_64_baked_sar_##width##_ri[]; \
	extern const std::uintptr_t uml_x86_64_baked_imul_##width##_rr[]; \
	extern const std::uintptr_t \
		uml_x86_64_baked_shl_##width##_ri_unrecorded[]; \
	extern const std::uintptr_t \
		uml_x86_64_baked_shr_##width##_ri_unrecorded[]; \
	extern const std::uintptr_t \
		uml_x86_64_baked_sar_##width##_ri_unrecorded[]; \
	extern const std::uintptr_t \
		uml_x86_64_baked_imul_##width##_rr_unrecorded[];
UML_X86_BAKED_SHIFT_MULTIPLY(32)
UML_X86_BAKED_SHIFT_MULTIPLY(64)
#undef UML_X86_BAKED_SHIFT_MULTIPLY

} // extern "C"

} // namespace uml::cpu::x86_64::gadgets::baked
