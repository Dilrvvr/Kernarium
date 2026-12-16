// SPDX-License-Identifier: GPL-2.0-or-later
#include "cpu/arm64/layout/assembly_offsets.h"
#include "cpu/arm64/layout/tlb_victim.h"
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
 * was reached by a failed check of SP's alignment), x28 = the stub's number
 * (the index of its site in the table: v2_runtime.hpp, refill) and everything
 * else live. A plain load that the TLB's displaced read translation serves
 * resumes from the entry itself. For every other miss the entry is the one
 * place that calls
 * C++ and returns into translated code (v2_runtime.hpp: refill): it saves the
 * guest's x0-x17, x30 and NZCV, and what else the unit has live. The whole of
 * q0-q31 is live when the dispatch's flags say the unit holds the vectors
 * (and then only: without them the guest's vectors are in CpuState). FPCR
 * and FPSR are the guest's when its FP environment is live in the host's
 * registers, which CpuState::gadget_fp_active says whatever the flags do (an
 * earlier entry may leave it live): the bridge then saves the pair and installs the host's before any
 * C++ runs, and the call is made on the host's own. The bridge calls the
 * context's refill function, restores what it saved, and resumes the unit at
 * the label it returns, with x26 still the address and x28 the delta from it
 * to the host address. When refill returns no label, the site's terminal exit
 * runs: the guest's environment is not reinstalled for it, since the helper
 * is C++ on CpuState: the guest's FPSR (its writable bits) is committed to
 * CpuState and the environment is no longer live, as the restore at the end
 * of a run leaves it. The exit stores the state like any exit, with the PC
 * and the refund of the site, runs the semantic helper of the site's
 * instruction on CpuState (the context's terminal function), and leaves with
 * the event and the retired count the helper returns added to those of the
 * instructions before it.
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
	tbnz	x9, #UML_V2_STREAMING_BIT, 0f
	tbz	x9, #0, 1f
0:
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
	tbnz	x6, #UML_V2_STREAMING_BIT, 0f
	tbz	x6, #0, 1f
0:
	stp	d8, d9, [sp, #UML_V2_SLOT_D8 + 0]
	stp	d10, d11, [sp, #UML_V2_SLOT_D8 + 16]
	stp	d12, d13, [sp, #UML_V2_SLOT_D8 + 32]
	stp	d14, d15, [sp, #UML_V2_SLOT_D8 + 48]
	tbnz	x6, #UML_V2_STREAMING_BIT, 1f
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
	tbz	x6, #UML_V2_STREAMING_BIT, 2f
	/* The transition keeps the host FPCR; also keep its original FPSR
	 * outside the streaming region, where kernel entries can reset it. */
	mrs	x10, fpsr
	str	x10, [x0, #UML_ARM64_CPU_HOST_FPSR]
	mov	x15, x0
	ubfx	w9, w6, #UML_V2_STREAMING_MODE_SHIFT, #8
	ldr	x16, [x5, #UML_V2_CTX_SME_ENTER]
	blr	x16
2:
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
	tbz	x9, #UML_V2_STREAMING_BIT, 1f
	mov	x15, x28
	ldr	x16, [sp, #UML_V2_SLOT_CTX]
	ldr	x16, [x16, #UML_V2_CTX_SME_LEAVE]
	blr	x16
	ldr	x10, [x15, #UML_ARM64_CPU_HOST_FPSR]
	msr	fpsr, x10
1:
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
	/* The displaced read translation (memory/tlb.hpp), without C++: for the
	 * plain read site of a numbered stub, when the access stays in its
	 * page.  x27 and x28 are scratch, x28 only once nothing can send the
	 * miss to the bridge, and the flags are not written. */
	add	x27, x25, #(UML_TLB_VICTIM_BASE >> 12), lsl #12
	ldr	x27, [x27, #UML_TLB_VICTIM_PAGE]
	eor	x27, x27, x26, lsr #DARWIN_UML_GUEST_PAGE_SHIFT
	cbnz	x27, Lv2_walk
	/* A MOPS site's number has bit 63, and the numbers of the
	 * one-instruction unit and of an unnumbered stub have bit 31. */
	lsr	x27, x28, #31
	cbnz	x27, Lv2_walk
	stp	x9, x10, [sp, #-16]!
	ldr	x9, [x29, #UML_V2_SLOT_CTX]
	ldr	x27, [x9, #UML_V2_CTX_SITE_BEGIN]
	add	x27, x27, x28, lsl #3	/* 24 bytes a record */
	add	x27, x27, x28, lsl #4
	ldr	x9, [x9, #UML_V2_CTX_SITE_NEXT]
	sub	x9, x27, x9
	tbz	x9, #63, Lv2_no_victim	/* no record has the number */
	ldrh	w9, [x27, #UML_V2_SITE_KIND]
	cbnz	w9, Lv2_no_victim
	/* The last byte is in the first one's page. */
	ldrh	w9, [x27, #UML_V2_SITE_SPAN]
	sub	x9, x9, #1
	add	x9, x26, x9
	eor	x9, x9, x26
	lsr	x9, x9, #DARWIN_UML_GUEST_PAGE_SHIFT
	cbnz	x9, Lv2_no_victim
	ldr	w27, [x27, #UML_V2_SITE_RESUME]
	cbz	w27, Lv2_no_victim
	/* One hit in 256 goes to C++, which puts the translation back in the
	 * table. */
	add	x9, x25, #(UML_TLB_VICTIM_BASE >> 12), lsl #12
	ldrb	w10, [x9, #UML_TLB_VICTIM_BUDGET]
	sub	w10, w10, #1
	strb	w10, [x9, #UML_TLB_VICTIM_BUDGET]
	cbz	w10, Lv2_no_victim
	ldr	x28, [x9, #(UML_TLB_VICTIM_PAGE + 8)]
	ldr	x9, [x29, #UML_V2_SLOT_CTX]
	ldr	x9, [x9, #UML_V2_CTX_SITE_BASE]
	add	x27, x9, x27
	ldp	x9, x10, [sp], #16
	br	x27
Lv2_no_victim:
	ldp	x9, x10, [sp], #16
Lv2_walk:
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
	ldr	x9, [x29, #UML_V2_SLOT_FLAGS]
	tbnz	x9, #UML_V2_STREAMING_BIT, Lv2_mem_slow_streaming
	/* C++ runs under the host's FP environment while the guest's is live. */
	ldr	x9, [x29, #UML_V2_SLOT_CPU]
	ldrb	w10, [x9, #UML_ARM64_CPU_FP_ACTIVE]
	str	x10, [sp, #UML_V2_BRIDGE_ACTIVE]
	cbz	w10, 1f
	mrs	x10, fpcr
	mrs	x11, fpsr
	stp	x10, x11, [sp, #UML_V2_BRIDGE_FPCR]
	ldr	x10, [x9, #UML_ARM64_CPU_HOST_FPCR]
	ldr	x11, [x9, #UML_ARM64_CPU_HOST_FPSR]
	msr	fpcr, x10
	msr	fpsr, x11
1:
	/* The guest's vectors are in q0-q31 only while the unit holds them. */
	ldr	x9, [x29, #UML_V2_SLOT_FLAGS]
	tbz	x9, #0, 2f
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
2:
	ldr	x0, [x29, #UML_V2_SLOT_CTX]
	mov	x1, x25
	mov	x2, x28
	mov	x3, x26
	mov	x4, x23
	mov	x5, x29
	mov	x6, sp
	mov	x7, x24
	ldr	x16, [x0, #UML_V2_CTX_REFILL]
	blr	x16
	/* x0 = the label to resume at, or zero; x1 = the delta, or the site. */
	tbz	x28, #UML_V2_MOPS_SITE_BIT, 6f
	cbz	x0, 6f
	orr	x0, x0, #1
6:
	mov	x27, x0
	mov	x28, x1
	ldr	x9, [x29, #UML_V2_SLOT_FLAGS]
	tbz	x9, #0, 3f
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
3:
	ldr	x9, [sp, #UML_V2_BRIDGE_ACTIVE]
	cbz	x9, 5f
	ldp	x10, x11, [sp, #UML_V2_BRIDGE_FPCR]
	cbz	x27, 4f
	msr	fpcr, x10
	msr	fpsr, x11
	b	5f
4:
	/* A terminal exit: the host's pair stays installed, and the guest's
	 * FPSR goes to CpuState before anything can sample the hardware. */
	ldr	x9, [x29, #UML_V2_SLOT_CPU]
	mov	w12, #(UML_ARM64_FPSR_WRITABLE & 0xffff)
	movk	w12, #(UML_ARM64_FPSR_WRITABLE >> 16), lsl #16
	and	w11, w11, w12
	str	w11, [x9, #UML_ARM64_CPU_FPSR]
	strb	wzr, [x9, #UML_ARM64_CPU_FP_ACTIVE]
5:
Lv2_mem_slow_restore_ints:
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
	tbnz	x27, #0, Lv2_mops_writeback
	br	x27

/* Leave streaming mode around the host refill. A terminal result is
 * still on the bridge frame and needs the same integer restore and unwind. */
Lv2_mem_slow_streaming:
	ldr	x15, [x29, #UML_V2_SLOT_CPU]
	ldr	x16, [x29, #UML_V2_SLOT_CTX]
	ldr	x16, [x16, #UML_V2_CTX_SME_LEAVE]
	blr	x16
	ldr	x10, [x15, #UML_ARM64_CPU_HOST_FPSR]
	msr	fpsr, x10
	ldr	x0, [x29, #UML_V2_SLOT_CTX]
	mov	x1, x25
	mov	x2, x28
	mov	x3, x26
	mov	x4, x23
	mov	x5, x29
	mov	x6, sp
	mov	x7, x24
	ldr	x16, [x0, #UML_V2_CTX_REFILL]
	blr	x16
	mov	x27, x0
	mov	x28, x1
	ldr	x15, [x29, #UML_V2_SLOT_CPU]
	cbz	x27, Lv2_streaming_restore_host
	ldr	w9, [x29, #UML_V2_SLOT_FLAGS]
	ubfx	w9, w9, #UML_V2_STREAMING_MODE_SHIFT, #8
	ldr	x16, [x29, #UML_V2_SLOT_CTX]
	ldr	x16, [x16, #UML_V2_CTX_SME_ENTER]
	blr	x16
	b	Lv2_mem_slow_restore_ints
Lv2_streaming_restore_host:
	ldr	x10, [x15, #UML_ARM64_CPU_HOST_FPSR]
	msr	fpsr, x10
	b	Lv2_mem_slow_restore_ints

/* x28 = the MemSite, the guest's integer state live. Streaming state has
 * already been spilled by the bridge, which left streaming mode. */
Lv2_mem_terminal:
	str	wzr, [sp, #UML_V2_SLOT_SPILL]
Lv2_mem_terminal_site:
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
	ldr	w4, [sp, #UML_V2_SLOT_SPILL]
	mov	x0, x28
	mov	x1, x25
	ldr	x16, [x3, #UML_V2_CTX_TERMINAL]
	blr	x16
	ldr	x9, [sp, #UML_V2_SLOT_FLAGS]
	tbz	x9, #UML_V2_STREAMING_BIT, 1f
	ldr	x15, [sp, #UML_V2_SLOT_CPU]
	ldr	x10, [x15, #UML_ARM64_CPU_HOST_FPSR]
	msr	fpsr, x10
1:
	/* retired = the instructions before the site's, and the helper's own. */
	ldr	x1, [sp, #UML_V2_SLOT_B0]
	sub	x1, x1, x24
	lsr	x2, x0, #32
	add	x1, x1, x2
	mov	w0, w0
	orr	x0, x0, x1, lsl #32
	V2_LEAVE
/* Each bank addresses the live register file without spilling it. The
 * instruction field selects a two-word entry and the entry rejoins its
 * caller without using the guest's link register. */
	.macro V2_MOPS_REGISTER reg, op, finish
	.if \reg == 31
	mov	x28, xzr
	.elseif \reg == 18
	.ifc \op,read
	ldr	x28, [sp, #UML_V2_SLOT_GUEST]
	.else
	str	x26, [sp, #UML_V2_SLOT_GUEST]
	.endif
	.elseif \reg >= 23 && \reg <= 29
	.ifc \op,read
	ldr	x28, [sp, #UML_V2_SLOT_GUEST + 8 * (\reg - 22)]
	.else
	str	x26, [sp, #UML_V2_SLOT_GUEST + 8 * (\reg - 22)]
	.endif
	.else
	.ifc \op,read
	mov	x28, x\reg
	.else
	mov	x\reg, x26
	.endif
	.endif
	b	\finish
	.endm

	.macro V2_MOPS_BANK label, op, finish
\label:
	.irp index,0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31
	V2_MOPS_REGISTER \index, \op, \finish
	.endr
	.endm

	.macro V2_MOPS_OPERAND bit, bank
	ldr	x28, [sp, #UML_V2_SLOT_SITE]
	ldr	w28, [x28, #UML_V2_SITE_INSTRUCTION]
	ubfx	w28, w28, #\bit, #5
	adr	x27, \bank
	add	x28, x27, x28, lsl #3
	br	x28
	.endm

	.macro V2_MOPS_SPAN address
	lsr	x27, \address, #56
	cbnz	x27, Lv2_mops_tagged
	and	x27, \address, #(DARWIN_UML_GUEST_PAGE_SIZE - 1)
	add	x27, x27, x26
	tbnz	x27, #DARWIN_UML_GUEST_PAGE_SHIFT, Lv2_mops_crossing
	.endm

	.macro V2_MOPS_PROBE address, half, miss
	ubfx	x27, \address, #DARWIN_UML_GUEST_PAGE_SHIFT, #UML_V2_TLB_INDEX_BITS
	add	x27, x25, x27, lsl #5
	ldr	x27, [x27, #\half]
	cmp	x27, \address, lsr #DARWIN_UML_GUEST_PAGE_SHIFT
	b.ne	\miss
	.endm

/* The index comes from the inline site. Until both page spans and both
 * permission keys are known, the guest operands stay in their homes. */
Lv2_mops_guard:
	ldr	x26, [sp, #UML_V2_SLOT_CTX]
	ldr	x27, [x26, #UML_V2_CTX_SITE_BEGIN]
	add	x27, x27, x28, lsl #3
	add	x27, x27, x28, lsl #4
	ldr	x26, [x26, #UML_V2_CTX_SITE_NEXT]
	cmp	x27, x26
	b.hs	Lv2_mem_slow
	str	x27, [sp, #UML_V2_SLOT_SITE]
	tbnz	x24, #63, Lv2_mops_mode
	V2_MOPS_OPERAND 5, Lv2_mops_read_count
Lv2_mops_count:
	sub	x26, x28, #1
	cbz	x28, 1f
	cmp	x26, #(DARWIN_UML_GUEST_PAGE_SIZE - 1)
	b.hi	Lv2_mops_oversize
1:
	str	x23, [sp, #UML_V2_SLOT_SPILL]
	V2_MOPS_OPERAND 0, Lv2_mops_read_dest
Lv2_mops_dest:
	mov	x23, x28
	tbnz	x26, #63, 1f
	V2_MOPS_SPAN x23
1:
	V2_MOPS_OPERAND 16, Lv2_mops_read_source
Lv2_mops_source:
	tbnz	x26, #63, Lv2_mops_marshal
	ldr	x27, [sp, #UML_V2_SLOT_SITE]
	ldr	w27, [x27, #UML_V2_SITE_INSTRUCTION]
	tbnz	w27, #22, 1f	// SET's source is a fill value.
	V2_MOPS_SPAN x28
	V2_MOPS_PROBE x28, 0, Lv2_mops_read_miss
1:
	V2_MOPS_PROBE x23, 16, Lv2_mops_write_miss
Lv2_mops_marshal:
	ldr	x27, [sp, #UML_V2_SLOT_SPILL]
	add	x26, x26, #1
	str	x26, [sp, #UML_V2_SLOT_SPILL]
	mov	x26, x28
	ldr	x28, [sp, #UML_V2_SLOT_SITE]
	str	x23, [sp, #UML_V2_SLOT_SITE]
	mov	x23, x27
	orr	x28, x28, #(1 << UML_V2_MOPS_SITE_BIT)
	b	Lv2_mem_slow

Lv2_mops_tagged:
	mov	w27, #UML_V2_MOPS_TAGGED
	b	Lv2_mops_restore_sp
Lv2_mops_crossing:
	mov	w27, #UML_V2_MOPS_CROSSING
	b	Lv2_mops_restore_sp
Lv2_mops_read_miss:
	mov	w27, #UML_V2_MOPS_READ_MISS
	b	Lv2_mops_restore_sp
Lv2_mops_write_miss:
	mov	w27, #UML_V2_MOPS_WRITE_MISS
Lv2_mops_restore_sp:
	ldr	x23, [sp, #UML_V2_SLOT_SPILL]
	b	Lv2_mops_terminal
Lv2_mops_oversize:
	mov	w27, #UML_V2_MOPS_OVERSIZE
	b	Lv2_mops_terminal
Lv2_mops_mode:
	mov	w27, #UML_V2_MOPS_MODE
Lv2_mops_terminal:
	str	w27, [sp, #UML_V2_SLOT_SPILL]
	/* Non-streaming terminal entry without a bridge save. Finish any
	 * inherited guest FP environment before calling the cold helper. */
	ldr	x28, [sp, #UML_V2_SLOT_CPU]
	ldrb	w26, [x28, #UML_ARM64_CPU_FP_ACTIVE]
	cbz	w26, 1f
	mrs	x26, fpsr
	mov	w27, #(UML_ARM64_FPSR_WRITABLE & 0xffff)
	movk	w27, #(UML_ARM64_FPSR_WRITABLE >> 16), lsl #16
	and	w26, w26, w27
	str	w26, [x28, #UML_ARM64_CPU_FPSR]
	strb	wzr, [x28, #UML_ARM64_CPU_FP_ACTIVE]
	ldr	x26, [x28, #UML_ARM64_CPU_HOST_FPCR]
	ldr	x27, [x28, #UML_ARM64_CPU_HOST_FPSR]
	msr	fpcr, x26
	msr	fpsr, x27
1:
	ldr	x28, [sp, #UML_V2_SLOT_SITE]
	b	Lv2_mem_terminal_site

/* The bridge restored the flags produced by the epilogue. Only non-flag
 * setting encodings can run from here to the patch word. */
Lv2_mops_writeback:
	/* The context's table is set only when preparing a dispatch, so
	 * SLOT_ITAB can hold guest SP until we reload the table from ctx. */
	str	x23, [sp, #UML_V2_SLOT_ITAB]
	and	x23, x27, #~1
	mov	x26, x28
	ldr	x28, [sp, #UML_V2_SLOT_SITE]
	ldr	w28, [x28, #UML_V2_SITE_INSTRUCTION]
	tbnz	w28, #22, Lv2_mops_write_destination
	V2_MOPS_OPERAND 16, Lv2_mops_write_source
Lv2_mops_write_destination:
	ldr	x26, [sp, #UML_V2_SLOT_SPILL]
	V2_MOPS_OPERAND 0, Lv2_mops_write_dest
Lv2_mops_write_remaining:
	mov	x26, xzr
	V2_MOPS_OPERAND 5, Lv2_mops_write_count
Lv2_mops_link:
	mov	x27, x23
	ldr	x23, [sp, #UML_V2_SLOT_ITAB]
	ldr	x28, [sp, #UML_V2_SLOT_CTX]
	ldr	x28, [x28, #UML_V2_CTX_ITAB]
	str	x28, [sp, #UML_V2_SLOT_ITAB]
	ldr	x28, [sp, #UML_V2_SLOT_SITE]
	ldr	x26, [x28, #UML_V2_SITE_PC]
	add	x26, x26, #12
	br	x27

	V2_MOPS_BANK Lv2_mops_read_count, read, Lv2_mops_count
	V2_MOPS_BANK Lv2_mops_read_dest, read, Lv2_mops_dest
	V2_MOPS_BANK Lv2_mops_read_source, read, Lv2_mops_source
	V2_MOPS_BANK Lv2_mops_write_source, write, Lv2_mops_write_destination
	V2_MOPS_BANK Lv2_mops_write_dest, write, Lv2_mops_write_remaining
	V2_MOPS_BANK Lv2_mops_write_count, write, Lv2_mops_link

/*
 * The shared probe of a run's straddle (lower_straddle in v2_memory.cpp). A
 * run whose span may cross a page end is followed, after its unit's last
 * word, by each of its accesses again, and each of those enters here by its
 * own `movz x28; movk x28; b` with x26 = its address (untagged) and
 * x28 = the number of its site. The entry names the access's direction and
 * its size in bytes, so that neither is read from the record: it probes the
 * TLB slot of the last byte for the page of the first (a crossing access
 * misses), then looks the site up, and a hit goes on at the site's resume
 * label with the delta in x28, as a refill resumes it. A page the TLB does
 * not hold, a number that no record has and a record with no label are
 * misses: Lv2_mem_slow gets them with x28 as it came in, and finds the
 * fault, the refill or the access that itself crosses.
 *
 * x9 and x10 are the guest's. They wait on the stack, which a pre-indexed
 * store moves in the same instruction, so that no signal, and no unwinder,
 * ever finds them below it; the frame record in x29 is never touched, and
 * no instruction here sets the flags. The entries are laid out in the order
 * of the layout table: reads, then writes, for sizes 1 to 32.
 */
	.macro V2_STRADDLE_ENTRY label, half, span
\label:
	.if \span == 1
	ubfx	x27, x26, #DARWIN_UML_GUEST_PAGE_SHIFT, #UML_V2_TLB_INDEX_BITS
	.else
	add	x27, x26, #(\span - 1)
	ubfx	x27, x27, #DARWIN_UML_GUEST_PAGE_SHIFT, #UML_V2_TLB_INDEX_BITS
	.endif
	add	x27, x25, x27, lsl #5
	stp	x9, x10, [sp, #-16]!
	ldp	x27, x9, [x27, #\half]
	b	Lv2_straddle_check
	.endm

	.p2align	2
	V2_STRADDLE_ENTRY Lv2_straddle_read_1, 0, 1
	V2_STRADDLE_ENTRY Lv2_straddle_read_2, 0, 2
	V2_STRADDLE_ENTRY Lv2_straddle_read_4, 0, 4
	V2_STRADDLE_ENTRY Lv2_straddle_read_8, 0, 8
	V2_STRADDLE_ENTRY Lv2_straddle_read_16, 0, 16
	V2_STRADDLE_ENTRY Lv2_straddle_read_32, 0, 32
	V2_STRADDLE_ENTRY Lv2_straddle_write_1, 16, 1
	V2_STRADDLE_ENTRY Lv2_straddle_write_2, 16, 2
	V2_STRADDLE_ENTRY Lv2_straddle_write_4, 16, 4
	V2_STRADDLE_ENTRY Lv2_straddle_write_8, 16, 8
	V2_STRADDLE_ENTRY Lv2_straddle_write_16, 16, 16
	V2_STRADDLE_ENTRY Lv2_straddle_write_32, 16, 32
Lv2_straddle_check:
	eor	x27, x27, x26, lsr #DARWIN_UML_GUEST_PAGE_SHIFT
	cbnz	x27, Lv2_straddle_miss
	ldr	x10, [x29, #UML_V2_SLOT_CTX]
	ldp	x10, x27, [x10, #UML_V2_CTX_SITE_BEGIN]
	add	x10, x10, x28, lsl #3	/* 24 bytes a record */
	add	x10, x10, x28, lsl #4
	sub	x27, x10, x27
	tbz	x27, #63, Lv2_straddle_miss	/* no record has the number */
	ldr	w27, [x10, #UML_V2_SITE_RESUME]
	cbz	w27, Lv2_straddle_miss
	ldr	x10, [x29, #UML_V2_SLOT_CTX]
	mov	x28, x9
	ldr	x10, [x10, #UML_V2_CTX_SITE_BASE]
	add	x27, x10, x27
	ldp	x9, x10, [sp], #16
	br	x27
Lv2_straddle_miss:
	ldp	x9, x10, [sp], #16
	b	Lv2_mem_slow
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
	.long	Lv2_mops_guard - _uml_arm64_jit_v2_thunk
	.long	Lv2_straddle_read_1 - _uml_arm64_jit_v2_thunk
	.long	Lv2_straddle_read_2 - _uml_arm64_jit_v2_thunk
	.long	Lv2_straddle_read_4 - _uml_arm64_jit_v2_thunk
	.long	Lv2_straddle_read_8 - _uml_arm64_jit_v2_thunk
	.long	Lv2_straddle_read_16 - _uml_arm64_jit_v2_thunk
	.long	Lv2_straddle_read_32 - _uml_arm64_jit_v2_thunk
	.long	Lv2_straddle_write_1 - _uml_arm64_jit_v2_thunk
	.long	Lv2_straddle_write_2 - _uml_arm64_jit_v2_thunk
	.long	Lv2_straddle_write_4 - _uml_arm64_jit_v2_thunk
	.long	Lv2_straddle_write_8 - _uml_arm64_jit_v2_thunk
	.long	Lv2_straddle_write_16 - _uml_arm64_jit_v2_thunk
	.long	Lv2_straddle_write_32 - _uml_arm64_jit_v2_thunk
