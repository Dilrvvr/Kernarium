/* SPDX-License-Identifier: GPL-2.0-or-later */

#include "cpu/arm64/detail/pauth.hpp"

/* PACGA, with packed Xn, Xm/SP and Xd byte offsets. The software mixer
 * is also emitted by the JIT's lower_pacga. */
gadget pacga
	ldr x8, [_stream], #8
	uxth w9, w8
	ubfx x10, x8, #16, #16
	ldr x9, [_vcpu, x9]
	ldr x10, [_vcpu, x10]
	mov x11, xzr
	mov x12, xzr
	ldr x13, [_vcpu, #UML_GADGET_CPU_DEFERRED_VECTORS]
	cbz x13, 1f
	ldp x11, x12, [x13, #-UML_ARM64_PACGA_KEY_BEFORE_VECTORS]
1:
	eor x9, x9, x11
	eor x10, x10, x12
	ror x10, x10, #17
	add x9, x9, x10
	eor x9, x9, x9, lsr #29
	movz x11, #(UML_ARM64_PACGA_MULTIPLIER & 0xffff)
	movk x11, #((UML_ARM64_PACGA_MULTIPLIER >> 16) & 0xffff), lsl #16
	movk x11, #((UML_ARM64_PACGA_MULTIPLIER >> 32) & 0xffff), lsl #32
	movk x11, #((UML_ARM64_PACGA_MULTIPLIER >> 48) & 0xffff), lsl #48
	mul x9, x9, x11
	eor x9, x9, x9, lsr #27
	and x9, x9, #0xffffffff00000000
	lsr x8, x8, #32
	str x9, [_vcpu, x8]
	next_gadget

/* Bit 55 selects the range of the guest's 47-bit address format.
 * Only data accesses can ignore the top byte. */
gadget xpac_instruction
	ldr x8, [_stream], #8
	ldr x9, [_vcpu, x8]
	sbfx x10, x9, #UML_ARM64_PAC_RANGE_BIT, #1
	bfi x9, x10, #UML_ARM64_PAC_ADDRESS_BITS, #(64 - UML_ARM64_PAC_ADDRESS_BITS)
	str x9, [_vcpu, x8]
	next_gadget

gadget xpac_data
	ldr x8, [_stream], #8
	ldr x9, [_vcpu, x8]
	sbfx x10, x9, #UML_ARM64_PAC_RANGE_BIT, #1
	ldrb w11, [_vcpu, #UML_GADGET_CPU_TBI_ENABLED]
	cbz w11, Lxpac_data_no_tbi
	bfi x9, x10, #UML_ARM64_PAC_ADDRESS_BITS, #(56 - UML_ARM64_PAC_ADDRESS_BITS)
	str x9, [_vcpu, x8]
	next_gadget
Lxpac_data_no_tbi:
	bfi x9, x10, #UML_ARM64_PAC_ADDRESS_BITS, #(64 - UML_ARM64_PAC_ADDRESS_BITS)
	str x9, [_vcpu, x8]
	next_gadget
