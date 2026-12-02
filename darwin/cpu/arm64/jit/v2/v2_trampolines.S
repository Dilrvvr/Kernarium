// SPDX-License-Identifier: GPL-2.0-or-later
#include "cpu/arm64/layout/assembly_offsets.h"
#include "cpu/arm64/jit/v2/v2_layout.h"

/*
 * The entry and the exits of the v2 A64 backend.
 *
 * Guest x0-x17, x19-x22 and x30 live in the host registers of the same
 * number, guest SP in x23, and the guest's NZCV in the host's. Guest x18 and
 * x23-x29 live in the frame (v2_layout.h): x18 is Darwin's, x29 stays the
 * host frame pointer, and x23 is the guest's SP. Host x24 holds the signed
 * budget that is left, x25 the TLB, and x26-x28 are the unit's scratch.
 *
 * uml_arm64_jit_v2_enter(CpuState *x0, Tlb *x1, const void *entry x2,
 *                        int64 budget x3, int64 b0 x4,
 *                        RuntimeContext *x5) -> x0
 * runs the unit at `entry` and returns the event in the low half and the
 * guest instructions retired, b0 less the budget at the exit, in the high.
 *
 * A unit leaves by a branch to one of the exit entries of its slab's thunk
 * copy with the guest PC to resume at in x26 and its refund added to the
 * budget. Two exits also note how the unit left, for the executor that
 * enters the next unit: the link exit (x27 = the patch word of the exit
 * site, stored in the context) and the indirect exit (a miss in the table of
 * targets, stored in the context). The thunk is one run of position-independent code with no literal:
 * the C++ it calls is reached through the RuntimeContext in the frame.
 *
 * A memory access that misses the TLB leaves for the thunk's mem_slow entry
 * from its cold stub with x26 = the untagged address (nothing when the stub
 * was reached by a failed check of SP's alignment), x28 = the stub's own
 * address and everything else live. The entry is the one place that calls
 * C++ and returns into translated code (v2_runtime.hpp: refill): it saves the
 * guest's x0-x17, x30, NZCV, FPCR, FPSR and the whole of q0-q31, installs the
 * host's FP environment when the guest's is active, calls the context's
 * refill function, restores all of it, and resumes the unit at the label it
 * returns, with x26 still the address and x28 the delta from it to the host
 * address. When refill returns no label, the site's terminal exit runs: it
 * stores the state like any exit, with the PC and the refund of the site,
 * runs the semantic helper of the site's instruction on CpuState (the
 * context's terminal function), and leaves with the event and the retired
 * count the helper returns added to those of the instructions before it.
 */

/* x28 = CpuState *, x26 = the guest PC (already stored): stores the guest's
 * registers and flags. Clobbers x0-x7 and x26. */
	.macro	V2_STORE_REGISTERS
	mrs	x26, nzcv
	str	w26, [x28, #UML_GADGET_CPU_NZCV]
	stp	x0, x1, [x28, #(0 * 8)]
	stp	x2, x3, [x28, #(2 * 8)]
	stp	x4, x5, [x28, #(4 * 8)]
	stp	x6, x7, [x28, #(6 * 8)]
	stp	x8, x9, [x28, #(8 * 8)]
	stp	x10, x11, [x28, #(10 * 8)]
	stp	x12, x13, [x28, #(12 * 8)]
	stp	x14, x15, [x28, #(14 * 8)]
	stp	x16, x17, [x28, #(16 * 8)]
	stp	x19, x20, [x28, #(19 * 8)]
	stp	x21, x22, [x28, #(21 * 8)]
	str	x30, [x28, #(30 * 8)]
	str	x23, [x28, #UML_GADGET_CPU_SP]
	/* Guest x18, x23-x29 from the frame. */
	ldp	x0, x1, [sp, #UML_V2_SLOT_GUEST + 0]
	str	x0, [x28, #(18 * 8)]
	str	x1, [x28, #(23 * 8)]
	ldp	x2, x3, [sp, #UML_V2_SLOT_GUEST + 16]
	stp	x2, x3, [x28, #(24 * 8)]
	ldp	x4, x5, [sp, #UML_V2_SLOT_GUEST + 32]
	stp	x4, x5, [x28, #(26 * 8)]
	ldp	x6, x7, [sp, #UML_V2_SLOT_GUEST + 48]
	stp	x6, x7, [x28, #(28 * 8)]
	.endmacro

/* x28 = CpuState *: the guest's vector file back to it, when the unit holds
 * it in q0-q31. Clobbers x9. */
	.macro	V2_STORE_VECTORS
	ldr	x9, [sp, #UML_V2_SLOT_FLAGS]
	tbz	x9, #0, 1f
	stp	q0, q1, [x28, #(UML_GADGET_CPU_V0 + 0 * 16)]
	stp	q2, q3, [x28, #(UML_GADGET_CPU_V0 + 2 * 16)]
	stp	q4, q5, [x28, #(UML_GADGET_CPU_V0 + 4 * 16)]
	stp	q6, q7, [x28, #(UML_GADGET_CPU_V0 + 6 * 16)]
	stp	q8, q9, [x28, #(UML_GADGET_CPU_V0 + 8 * 16)]
	stp	q10, q11, [x28, #(UML_GADGET_CPU_V0 + 10 * 16)]
	stp	q12, q13, [x28, #(UML_GADGET_CPU_V0 + 12 * 16)]
	stp	q14, q15, [x28, #(UML_GADGET_CPU_V0 + 14 * 16)]
	stp	q16, q17, [x28, #(UML_GADGET_CPU_V0 + 16 * 16)]
	stp	q18, q19, [x28, #(UML_GADGET_CPU_V0 + 18 * 16)]
	stp	q20, q21, [x28, #(UML_GADGET_CPU_V0 + 20 * 16)]
	stp	q22, q23, [x28, #(UML_GADGET_CPU_V0 + 22 * 16)]
	stp	q24, q25, [x28, #(UML_GADGET_CPU_V0 + 24 * 16)]
	stp	q26, q27, [x28, #(UML_GADGET_CPU_V0 + 26 * 16)]
	stp	q28, q29, [x28, #(UML_GADGET_CPU_V0 + 28 * 16)]
	stp	q30, q31, [x28, #(UML_GADGET_CPU_V0 + 30 * 16)]
1:
	.endm

/* The host's registers and frame back, and the packed result (x0) returned.
 * The caller's d8-d15 first, when the unit held the guest's vectors. */
	.macro	V2_LEAVE
	ldr	x9, [sp, #UML_V2_SLOT_FLAGS]
	tbz	x9, #0, 1f
	ldp	d8, d9, [sp, #UML_V2_SLOT_D8 + 0]
	ldp	d10, d11, [sp, #UML_V2_SLOT_D8 + 16]
	ldp	d12, d13, [sp, #UML_V2_SLOT_D8 + 32]
	ldp	d14, d15, [sp, #UML_V2_SLOT_D8 + 48]
1:
	ldp	x19, x20, [sp, #UML_V2_SLOT_HOST + 0]
	ldp	x21, x22, [sp, #UML_V2_SLOT_HOST + 16]
	ldp	x23, x24, [sp, #UML_V2_SLOT_HOST + 32]
	ldp	x25, x26, [sp, #UML_V2_SLOT_HOST + 48]
	ldp	x27, x28, [sp, #UML_V2_SLOT_HOST + 64]
	ldp	x29, x30, [sp]
	add	sp, sp, #UML_V2_FRAME_BYTES
	ret
	.endmacro

	.text
	.p2align	4
	.private_extern _uml_arm64_jit_v2_enter
	.globl	_uml_arm64_jit_v2_enter
_uml_arm64_jit_v2_enter:
	sub	sp, sp, #UML_V2_FRAME_BYTES
	stp	x29, x30, [sp]
	mov	x29, sp
	stp	x19, x20, [sp, #UML_V2_SLOT_HOST + 0]
	stp	x21, x22, [sp, #UML_V2_SLOT_HOST + 16]
	stp	x23, x24, [sp, #UML_V2_SLOT_HOST + 32]
	stp	x25, x26, [sp, #UML_V2_SLOT_HOST + 48]
	stp	x27, x28, [sp, #UML_V2_SLOT_HOST + 64]
	stp	x0, x4, [sp, #UML_V2_SLOT_CPU]
	str	x5, [sp, #UML_V2_SLOT_CTX]
	/* The table an indirect branch probes, and the tag of its keys. */
	ldp	x6, x7, [x5, #UML_V2_CTX_ITAB]
	stp	x6, x7, [sp, #UML_V2_SLOT_ITAB]
	/* The unit holds the guest's vectors in q0-q31 when the context says
	 * so: the caller's d8-d15 are kept first, and every exit stores the
	 * file back. */
	ldr	x6, [x5, #UML_V2_CTX_FLAGS]
	str	x6, [sp, #UML_V2_SLOT_FLAGS]
	tbz	x6, #0, 1f
	stp	d8, d9, [sp, #UML_V2_SLOT_D8 + 0]
	stp	d10, d11, [sp, #UML_V2_SLOT_D8 + 16]
	stp	d12, d13, [sp, #UML_V2_SLOT_D8 + 32]
	stp	d14, d15, [sp, #UML_V2_SLOT_D8 + 48]
	ldp	q0, q1, [x0, #(UML_GADGET_CPU_V0 + 0 * 16)]
	ldp	q2, q3, [x0, #(UML_GADGET_CPU_V0 + 2 * 16)]
	ldp	q4, q5, [x0, #(UML_GADGET_CPU_V0 + 4 * 16)]
	ldp	q6, q7, [x0, #(UML_GADGET_CPU_V0 + 6 * 16)]
	ldp	q8, q9, [x0, #(UML_GADGET_CPU_V0 + 8 * 16)]
	ldp	q10, q11, [x0, #(UML_GADGET_CPU_V0 + 10 * 16)]
	ldp	q12, q13, [x0, #(UML_GADGET_CPU_V0 + 12 * 16)]
	ldp	q14, q15, [x0, #(UML_GADGET_CPU_V0 + 14 * 16)]
	ldp	q16, q17, [x0, #(UML_GADGET_CPU_V0 + 16 * 16)]
	ldp	q18, q19, [x0, #(UML_GADGET_CPU_V0 + 18 * 16)]
	ldp	q20, q21, [x0, #(UML_GADGET_CPU_V0 + 20 * 16)]
	ldp	q22, q23, [x0, #(UML_GADGET_CPU_V0 + 22 * 16)]
	ldp	q24, q25, [x0, #(UML_GADGET_CPU_V0 + 24 * 16)]
	ldp	q26, q27, [x0, #(UML_GADGET_CPU_V0 + 26 * 16)]
	ldp	q28, q29, [x0, #(UML_GADGET_CPU_V0 + 28 * 16)]
	ldp	q30, q31, [x0, #(UML_GADGET_CPU_V0 + 30 * 16)]
1:
	mov	x25, x1
	mov	x24, x3
	mov	x26, x2
	/* The guest registers that live in the frame. */
	ldr	x1, [x0, #(18 * 8)]
	str	x1, [sp, #UML_V2_SLOT_GUEST + 0]
	ldp	x1, x2, [x0, #(23 * 8)]
	stp	x1, x2, [sp, #UML_V2_SLOT_GUEST + 8]
	ldp	x1, x2, [x0, #(25 * 8)]
	stp	x1, x2, [sp, #UML_V2_SLOT_GUEST + 24]
	ldp	x1, x2, [x0, #(27 * 8)]
	stp	x1, x2, [sp, #UML_V2_SLOT_GUEST + 40]
	ldr	x1, [x0, #(29 * 8)]
	str	x1, [sp, #UML_V2_SLOT_GUEST + 56]
	ldr	w1, [x0, #UML_GADGET_CPU_NZCV]
	msr	nzcv, x1
	ldr	x23, [x0, #UML_GADGET_CPU_SP]
	ldr	x30, [x0, #(30 * 8)]
	ldp	x19, x20, [x0, #(19 * 8)]
	ldp	x21, x22, [x0, #(21 * 8)]
	ldp	x1, x2, [x0, #(1 * 8)]
	ldp	x3, x4, [x0, #(3 * 8)]
	ldp	x5, x6, [x0, #(5 * 8)]
	ldp	x7, x8, [x0, #(7 * 8)]
	ldp	x9, x10, [x0, #(9 * 8)]
	ldp	x11, x12, [x0, #(11 * 8)]
	ldp	x13, x14, [x0, #(13 * 8)]
	ldp	x15, x16, [x0, #(15 * 8)]
	ldr	x17, [x0, #(17 * 8)]
	ldr	x0, [x0]
	br	x26

/*
 * The thunk. Only the first symbol is global, so that the linker keeps the
 * run in one piece; the layout table after it gives the offsets of its
 * entries, which the assembler resolves.
 */
	.p2align	4
	.private_extern _uml_arm64_jit_v2_thunk
	.globl	_uml_arm64_jit_v2_thunk
_uml_arm64_jit_v2_thunk:
/* x26 = the guest PC, x27 = the patch word of the site the unit left by. */
Lv2_exit_link:
	ldr	x28, [sp, #UML_V2_SLOT_CTX]
	str	x27, [x28, #UML_V2_CTX_SITE]
	b	Lv2_exit_continued
/* x26 = the guest PC the indirect branch named. */
Lv2_exit_indirect:
	ldr	x28, [sp, #UML_V2_SLOT_CTX]
	mov	x27, #1
	str	x27, [x28, #UML_V2_CTX_INDIRECT]
	b	Lv2_exit_continued
Lv2_exit_system_call:
	mov	w27, #UML_GADGET_EVENT_SYSCALL
	b	Lv2_exit
Lv2_exit_memory_fault:
	mov	w27, #UML_GADGET_EVENT_MEMORY_FAULT
	b	Lv2_exit
Lv2_exit_illegal:
	mov	w27, #UML_GADGET_EVENT_ILLEGAL
	b	Lv2_exit
Lv2_exit_breakpoint:
	mov	w27, #UML_GADGET_EVENT_BREAKPOINT
	b	Lv2_exit
Lv2_exit_continued:
	mov	w27, #0
Lv2_exit:
	ldr	x28, [sp, #UML_V2_SLOT_CPU]
	str	x26, [x28, #UML_GADGET_CPU_PC]
	V2_STORE_REGISTERS
	V2_STORE_VECTORS
	/* retired = b0 - budget, with the event under it. */
	ldr	x0, [sp, #UML_V2_SLOT_B0]
	sub	x0, x0, x24
	lsl	x0, x0, #32
	orr	x0, x0, x27
	V2_LEAVE

/*
 * The memory slow path (see the top of this file). The bridge's save area is
 * UML_V2_BRIDGE_BYTES below the frame; x29 is the frame (a unit never writes
 * it), whatever the guest's x29 holds.
 */
Lv2_mem_slow:
	sub	sp, sp, #UML_V2_BRIDGE_BYTES
	stp	x0, x1, [sp, #0]
	stp	x2, x3, [sp, #16]
	stp	x4, x5, [sp, #32]
	stp	x6, x7, [sp, #48]
	stp	x8, x9, [sp, #64]
	stp	x10, x11, [sp, #80]
	stp	x12, x13, [sp, #96]
	stp	x14, x15, [sp, #112]
	stp	x16, x17, [sp, #128]
	mrs	x9, nzcv
	stp	x30, x9, [sp, #UML_V2_BRIDGE_X30]
	mrs	x10, fpcr
	mrs	x11, fpsr
	stp	x10, x11, [sp, #UML_V2_BRIDGE_FPCR]
	stp	q0, q1, [sp, #UML_V2_BRIDGE_Q + 0]
	stp	q2, q3, [sp, #UML_V2_BRIDGE_Q + 32]
	stp	q4, q5, [sp, #UML_V2_BRIDGE_Q + 64]
	stp	q6, q7, [sp, #UML_V2_BRIDGE_Q + 96]
	stp	q8, q9, [sp, #UML_V2_BRIDGE_Q + 128]
	stp	q10, q11, [sp, #UML_V2_BRIDGE_Q + 160]
	stp	q12, q13, [sp, #UML_V2_BRIDGE_Q + 192]
	stp	q14, q15, [sp, #UML_V2_BRIDGE_Q + 224]
	stp	q16, q17, [sp, #UML_V2_BRIDGE_Q + 256]
	stp	q18, q19, [sp, #UML_V2_BRIDGE_Q + 288]
	stp	q20, q21, [sp, #UML_V2_BRIDGE_Q + 320]
	stp	q22, q23, [sp, #UML_V2_BRIDGE_Q + 352]
	stp	q24, q25, [sp, #UML_V2_BRIDGE_Q + 384]
	stp	q26, q27, [sp, #UML_V2_BRIDGE_Q + 416]
	stp	q28, q29, [sp, #UML_V2_BRIDGE_Q + 448]
	stp	q30, q31, [sp, #UML_V2_BRIDGE_Q + 480]
	/* C++ runs under the host's FP environment while the guest's is live. */
	ldr	x9, [x29, #UML_V2_SLOT_CPU]
	ldrb	w10, [x9, #UML_ARM64_CPU_FP_ACTIVE]
	cbz	w10, 1f
	ldr	x10, [x9, #UML_ARM64_CPU_HOST_FPCR]
	ldr	x11, [x9, #UML_ARM64_CPU_HOST_FPSR]
	msr	fpcr, x10
	msr	fpsr, x11
1:
	ldr	x0, [x29, #UML_V2_SLOT_CTX]
	mov	x1, x25
	mov	x2, x28
	mov	x3, x26
	mov	x4, x23
	ldr	x16, [x0, #UML_V2_CTX_REFILL]
	blr	x16
	/* x0 = the label to resume at, or zero; x1 = the delta, or the site. */
	mov	x27, x0
	mov	x28, x1
	ldp	q30, q31, [sp, #UML_V2_BRIDGE_Q + 480]
	ldp	q28, q29, [sp, #UML_V2_BRIDGE_Q + 448]
	ldp	q26, q27, [sp, #UML_V2_BRIDGE_Q + 416]
	ldp	q24, q25, [sp, #UML_V2_BRIDGE_Q + 384]
	ldp	q22, q23, [sp, #UML_V2_BRIDGE_Q + 352]
	ldp	q20, q21, [sp, #UML_V2_BRIDGE_Q + 320]
	ldp	q18, q19, [sp, #UML_V2_BRIDGE_Q + 288]
	ldp	q16, q17, [sp, #UML_V2_BRIDGE_Q + 256]
	ldp	q14, q15, [sp, #UML_V2_BRIDGE_Q + 224]
	ldp	q12, q13, [sp, #UML_V2_BRIDGE_Q + 192]
	ldp	q10, q11, [sp, #UML_V2_BRIDGE_Q + 160]
	ldp	q8, q9, [sp, #UML_V2_BRIDGE_Q + 128]
	ldp	q6, q7, [sp, #UML_V2_BRIDGE_Q + 96]
	ldp	q4, q5, [sp, #UML_V2_BRIDGE_Q + 64]
	ldp	q2, q3, [sp, #UML_V2_BRIDGE_Q + 32]
	ldp	q0, q1, [sp, #UML_V2_BRIDGE_Q + 0]
	ldp	x10, x11, [sp, #UML_V2_BRIDGE_FPCR]
	msr	fpcr, x10
	msr	fpsr, x11
	ldp	x30, x9, [sp, #UML_V2_BRIDGE_X30]
	msr	nzcv, x9
	ldp	x16, x17, [sp, #128]
	ldp	x14, x15, [sp, #112]
	ldp	x12, x13, [sp, #96]
	ldp	x10, x11, [sp, #80]
	ldp	x8, x9, [sp, #64]
	ldp	x6, x7, [sp, #48]
	ldp	x4, x5, [sp, #32]
	ldp	x2, x3, [sp, #16]
	ldp	x0, x1, [sp, #0]
	add	sp, sp, #UML_V2_BRIDGE_BYTES
	cbz	x27, Lv2_mem_terminal
	br	x27

/* x28 = the MemSite, the guest's state live. */
Lv2_mem_terminal:
	str	x28, [sp, #UML_V2_SLOT_SITE]
	ldr	x26, [x28, #UML_V2_SITE_PC]
	ldr	w27, [x28, #UML_V2_SITE_REFUND]
	add	x24, x24, x27
	ldr	x28, [sp, #UML_V2_SLOT_CPU]
	str	x26, [x28, #UML_GADGET_CPU_PC]
	V2_STORE_REGISTERS
	V2_STORE_VECTORS
	ldr	x2, [sp, #UML_V2_SLOT_SITE]
	ldr	x3, [sp, #UML_V2_SLOT_CTX]
	mov	x0, x28
	mov	x1, x25
	ldr	x16, [x3, #UML_V2_CTX_TERMINAL]
	blr	x16
	/* retired = the instructions before the site's, and the helper's own. */
	ldr	x1, [sp, #UML_V2_SLOT_B0]
	sub	x1, x1, x24
	lsr	x2, x0, #32
	add	x1, x1, x2
	mov	w0, w0
	orr	x0, x0, x1, lsl #32
	V2_LEAVE
Lv2_thunk_end:

	.p2align	2
	.private_extern _uml_arm64_jit_v2_thunk_layout
	.globl	_uml_arm64_jit_v2_thunk_layout
_uml_arm64_jit_v2_thunk_layout:
	.long	Lv2_thunk_end - _uml_arm64_jit_v2_thunk
	.long	Lv2_exit_continued - _uml_arm64_jit_v2_thunk
	.long	Lv2_exit_system_call - _uml_arm64_jit_v2_thunk
	.long	Lv2_exit_memory_fault - _uml_arm64_jit_v2_thunk
	.long	Lv2_exit_illegal - _uml_arm64_jit_v2_thunk
	.long	Lv2_exit_breakpoint - _uml_arm64_jit_v2_thunk
	.long	Lv2_mem_slow - _uml_arm64_jit_v2_thunk
	.long	Lv2_exit_link - _uml_arm64_jit_v2_thunk
	.long	Lv2_exit_indirect - _uml_arm64_jit_v2_thunk
