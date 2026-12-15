// SPDX-License-Identifier: GPL-2.0-or-later
#include "cpu/arm64/layout/assembly_offsets.h"

/*
 * The frame of an AArch32 translation, shared by all of them. A translation
 * of the AArch32 compiler begins with three words that point x3 at its body
 * and jump to one of the enter routines, and its exits jump to the leave
 * routine, so that none of them carries a copy of the frame's words. The
 * routines do exactly what the emitter's prologue and epilogue do for an
 * extended frame (Arm64Emitter::prologue, epilogue):
 *
 *   x0 vCPU state, x1 TLB, x2 chain state (JitChainState) on entry, as the
 *   C++ executor passes them; x3 the address of the body to run.
 *
 * The chain state's remaining_instructions is at offset 0 and its
 * link_selector at 24, and a chain begins with 4096 instructions
 * (jit_runtime_contract.hpp asserts them). The kept variant also loads the
 * fifteen core registers into the hosts that a translation with kept
 * registers binds them to (A32Compiler asserts the list).
 */
.if UML_GADGET_CPU_X0 != 0
    .error "CpuState register file layout changed"
.endif

	.text
	.p2align	2

	.macro	UML_A32_FRAME
	stp	x29, x30, [sp, #-128]!
	mov	x29, sp
	stp	x0, x1, [sp, #16]
	stp	x2, x21, [sp, #32]
	stp	x19, x20, [sp, #48]
	stp	x22, x23, [sp, #64]
	stp	x24, x25, [sp, #80]
	stp	x26, x27, [sp, #96]
	str	x28, [sp, #112]
	mov	x15, x0
	mov	x14, x1
	mov	x19, x2
	mov	x20, #4096
	ldrb	w21, [x19, #24]
	.endm

	.private_extern _uml_arm64_jit_a32_enter
	.globl	_uml_arm64_jit_a32_enter
_uml_arm64_jit_a32_enter:
	UML_A32_FRAME
	br	x3

	.private_extern _uml_arm64_jit_a32_enter_kept
	.globl	_uml_arm64_jit_a32_enter_kept
_uml_arm64_jit_a32_enter_kept:
	UML_A32_FRAME
	mov	x16, x3
	ldp	x3, x4, [x15, #0]
	ldp	x5, x6, [x15, #16]
	ldp	x7, x12, [x15, #32]
	ldp	x13, x17, [x15, #48]
	ldp	x22, x23, [x15, #64]
	ldp	x24, x25, [x15, #80]
	ldp	x26, x27, [x15, #96]
	ldr	x28, [x15, #112]
	br	x16

	.private_extern _uml_arm64_jit_a32_leave
	.globl	_uml_arm64_jit_a32_leave
_uml_arm64_jit_a32_leave:
	str	x20, [x19]
	ldp	x19, x20, [sp, #48]
	ldr	x21, [sp, #40]
	ldp	x22, x23, [sp, #64]
	ldp	x24, x25, [sp, #80]
	ldp	x26, x27, [sp, #96]
	ldr	x28, [sp, #112]
	ldp	x29, x30, [sp], #128
	ret
