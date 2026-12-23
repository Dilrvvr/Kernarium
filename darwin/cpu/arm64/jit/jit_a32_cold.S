/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "cpu/arm64/jit/a32/a32_cold_record.h"
#include "cpu/arm64/layout/assembly_offsets.h"
#include "cpu/arm64/layout/tlb_victim.h"

/*
 * The cold paths that every AArch32 translation with kept registers has: the
 * refill of the TLB, the call of the slow helper and the return to the
 * executor from an exit whose link is not there. A site calls the routine
 * with BL and a record behind the call (a32_cold_record.h), so none of a
 * site's words is a copy of what the others do.
 *
 * The routine here is a template that never runs where it lies. Each slab of
 * a code arena holds a copy of it (ExecutableArena::enable_slabs), which is
 * what the BLs of the slab's translations reach: a served access that went
 * through a shared veneer to an image address would pay one indirect branch
 * more, on the path a loop with conflicting loads takes every turn. So the
 * template is position-independent, and what it calls outside itself it
 * loads from the three literals at its end, which a32_cold_routine() fills
 * in the copy.
 *
 * On entry x30 is the record, x15 the CpuState, x14 the TLB, x19 the chain
 * state, and the fifteen core registers are in the hosts of
 * uml_arm64_jit_a32_enter_kept. A memory access has its guest address in x8
 * and x2 is zero where the access must not be tried (a misaligned one). An
 * indirect exit has its key in x8 and its site in x11.
 * An access that is served returns behind the call with the host pointer in
 * place; it changes no flag and only x0-x2, x8-x11 and x16, and V0-V3 where
 * a vector load is staged across two pages. The other paths leave through the
 * chain frame, which sp is at.
 */

	.macro	UML_A32_STORE_KEPT
	stp	x3, x4, [x15, #0]
	stp	x5, x6, [x15, #16]
	stp	x7, x12, [x15, #32]
	stp	x13, x17, [x15, #48]
	stp	x22, x23, [x15, #64]
	stp	x24, x25, [x15, #80]
	stp	x26, x27, [x15, #96]
	str	x28, [x15, #112]
	.endm

	/* The translation key of the PC in \pc, by the record's instruction set. */
	.macro	UML_A32_KEY key, pc, flags
	orr	\key, \pc, #0x8000000000000000
	tbz	\flags, #UML_A32_COLD_THUMB, 7f
	lsl	\key, \pc, #1
	orr	\key, \key, #0xc000000000000000
7:
	.endm

	/* A call of code outside the template. */
	.macro	UML_A32_CALL literal
	ldr	x16, \literal
	blr	x16
	.endm

	/* The leave routine takes no return. */
	.macro	UML_A32_LEAVE
	ldr	x16, Lcold_leave
	br	x16
	.endm

	.text
	.p2align	4
	.private_extern _uml_arm64_jit_a32_cold
	.globl	_uml_arm64_jit_a32_cold
_uml_arm64_jit_a32_cold:
	ldr	w10, [x30]
	tbnz	w10, #UML_A32_COLD_NO_SITE, Lno_site
	ldr	w11, [x30, #4]
	cbz	x2, Lsite_slow
	/* A span of zero crosses no page. */
	ubfx	w9, w11, #UML_A32_COLD_SPAN, #UML_A32_COLD_SPAN_BITS
	and	w10, w8, #((1 << UML_GADGET_GUEST_PAGE_SHIFT) - 1)
	add	w10, w10, w9
	tbnz	w10, #UML_GADGET_GUEST_PAGE_SHIFT, Lcrossing
	/* The displaced read translation, as in
	 * uml_arm64_jit_tlb_translate_preserving. */
	tbnz	w11, #UML_A32_COLD_WRITE, Lwalk
	add	x9, x14, #(UML_TLB_VICTIM_BASE >> 12), lsl #12
	ldp	x10, x16, [x9, #UML_TLB_VICTIM_PAGE]
	eor	x10, x10, x8, lsr #UML_GADGET_GUEST_PAGE_SHIFT
	cbnz	x10, Lwalk
	ldrb	w10, [x9, #UML_TLB_VICTIM_BUDGET]
	sub	w10, w10, #1
	strb	w10, [x9, #UML_TLB_VICTIM_BUDGET]
	cbz	w10, Lwalk
	add	x8, x16, x8
Lresolved:
	/* The folded form, which single loads and stores take, falls through to
	 * the return: one taken branch more on this path is a cycle of running
	 * code on a loop whose loads miss. */
	tbz	w11, #UML_A32_COLD_FOLD, 2f
	mov	x9, x8
	mov	x8, xzr
2:	ret

Lwalk:
	stp	x30, x11, [sp, #-16]!
	mov	x0, x14
	mov	x1, x8
	ubfx	w2, w11, #UML_A32_COLD_WRITE, #1
	UML_A32_CALL Lcold_walk
	ldp	x30, x11, [sp], #16
	cbz	x0, Lsite_slow
	mov	x8, x0
	b	Lresolved
Lsite_slow:
	add	x9, x30, #4
	/* x9 is the record's flags and w11 their value. The return address on the
	 * processor's stack is this call's: a return takes it off, so that those
	 * of the executor's frames stay paired. */
Lslow:
	adr	x16, 3f
	ret	x16
3:	tbz	w11, #UML_A32_COLD_NZCV, 4f
	mrs	x16, nzcv
	str	w16, [x15, #UML_GADGET_CPU_NZCV]
4:	tbnz	w11, #UML_A32_COLD_VECTORS, Lvectors
Lvectors_done:
	ldp	w10, w2, [x9, #4]
	UML_A32_STORE_KEPT
	UML_A32_KEY x3, x10, w11
	/* The helper sets the PC from the key in x3. */
	and	w4, w11, #((1 << UML_A32_COLD_PACKED_BITS) - 1)
	mov	x0, x15
	mov	x1, x14
	UML_A32_CALL Lcold_execute
	UML_A32_LEAVE

	/* The changed vector registers that the record lists (from x9 + 12)
	 * are written back to
	 * CpuState. The store for the register that host index n of
	 * resident_vector_hosts holds is the n-th pair of Lstore_vector. */
Lvectors:
	add	x10, x9, #12
5:	ldr	w8, [x10], #4
	and	w0, w8, #0x7fffffff
6:	ubfx	w1, w0, #0, #UML_A32_COLD_VECTOR_SLOT_BITS
	cbz	w1, 7f
	ubfx	w2, w0, #UML_A32_COLD_VECTOR_SLOT_BITS, #(UML_A32_COLD_VECTOR_ENTRY_BITS - UML_A32_COLD_VECTOR_SLOT_BITS)
	add	x2, x15, x2, lsl #4
	adr	x16, Lstore_vector
	add	x16, x16, x1, lsl #3
	sub	x16, x16, #8
	blr	x16
	lsr	w0, w0, #UML_A32_COLD_VECTOR_ENTRY_BITS
	b	6b
7:	tbnz	w8, #31, 5b
	b	Lvectors_done
Lstore_vector:
	.irp	host, 6, 7, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31
	str	q\host, [x2, #UML_GADGET_CPU_V0]
	ret
	.endr

	/*
	 * An access that crosses into the next page, with its guest address in x8
	 * and the offset of its last byte in w9. A load is served here when both
	 * pages have a read translation; anything else is the slow helper's. When
	 * the two mappings are adjacent in the host the access serves itself, as
	 * within one page. Otherwise the end of the first page and the start of
	 * the second are copied side by side into CpuState::a32_cross, which the
	 * access then reads at the guest's offset: eight bytes of each through
	 * general registers, or, where the site lets V0-V3 be used, 32.
	 */
Lcrossing:
	tbnz	w11, #UML_A32_COLD_WRITE, Lsite_slow
	lsr	w10, w9, #3
	cbz	w10, 1f
	tbz	w11, #UML_A32_COLD_STAGED, Lsite_slow
	/* x16 and x2 get the two pages' deltas. */
1:	ubfx	x10, x8, #UML_GADGET_GUEST_PAGE_SHIFT, #UML_GADGET_TLB_INDEX_BITS
	add	x10, x14, x10, lsl #UML_GADGET_TLB_SET_SHIFT
	ldp	x10, x16, [x10, #UML_GADGET_TLB_ENTRY_READ_PAGE]
	eor	x10, x10, x8, lsr #UML_GADGET_GUEST_PAGE_SHIFT
	cbnz	x10, Lsite_slow
	add	x1, x8, x9
	ubfx	x10, x1, #UML_GADGET_GUEST_PAGE_SHIFT, #UML_GADGET_TLB_INDEX_BITS
	add	x10, x14, x10, lsl #UML_GADGET_TLB_SET_SHIFT
	ldp	x10, x2, [x10, #UML_GADGET_TLB_ENTRY_READ_PAGE]
	eor	x10, x10, x1, lsr #UML_GADGET_GUEST_PAGE_SHIFT
	cbnz	x10, Lsite_slow
	eor	x10, x16, x2
	cbnz	x10, 2f
	add	x8, x8, x16
	b	Lresolved
	/* x1: the second page's first byte; x1 - x8 is the first page's share. */
2:	orr	x1, x8, #((1 << UML_GADGET_GUEST_PAGE_SHIFT) - 1)
	add	x1, x1, #1
	add	x10, x15, #UML_A32_COLD_STAGING
	add	x16, x1, x16
	lsr	w0, w9, #3
	cbnz	w0, 3f
	ldur	x0, [x16, #-8]
	ldr	x9, [x1, x2]
	stp	x0, x9, [x10]
	sub	x1, x1, x8
	add	x8, x10, #8
	sub	x8, x8, x1
	b	Lresolved
3:	ldp	q0, q1, [x16, #-32]
	add	x9, x1, x2
	ldp	q2, q3, [x9]
	stp	q0, q1, [x10]
	stp	q2, q3, [x10, #32]
	sub	x1, x1, x8
	add	x8, x10, #32
	sub	x8, x8, x1
	b	Lresolved

Lno_site:
	tbnz	w10, #UML_A32_COLD_LINK, 5f
	mov	x9, x30
	mov	w11, w10
	b	Lslow
	/* The exit had taken its instructions off the chain's budget for the
	 * successor. Event::continued is zero in the result. */
5:	and	w0, w10, #((1 << UML_A32_COLD_PACKED_BITS) - 1)
	add	x20, x20, x0
	lsl	x0, x0, #32
	UML_A32_STORE_KEPT
	tbnz	w10, #UML_A32_COLD_INDIRECT, 6f
	ldr	w9, [x30, #4]
	UML_A32_KEY x8, x9, w10
	b	8f
6:	tbz	w10, #UML_A32_COLD_MISS, 8f
	ldr	w9, [x30, #4]
	UML_A32_KEY x16, x9, w10
	str	x11, [x19, #16]		// JitChainState::indirect_miss
	str	x16, [x19, #32]		// JitChainState::indirect_source_pc
8:	str	x8, [x15, #UML_GADGET_CPU_PC]
	adr	x16, 9f
	ret	x16
9:	UML_A32_LEAVE

	.p2align	3
Lcold_literals:
Lcold_walk:
	.quad	0
Lcold_execute:
	.quad	0
Lcold_leave:
	.quad	0
Lcold_end:

	/* The template's bytes and the offset of its literals, for the copy. */
	.p2align	2
	.private_extern _uml_arm64_jit_a32_cold_layout
	.globl	_uml_arm64_jit_a32_cold_layout
_uml_arm64_jit_a32_cold_layout:
	.long	Lcold_end - _uml_arm64_jit_a32_cold
	.long	Lcold_literals - _uml_arm64_jit_a32_cold
