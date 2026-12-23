/* SPDX-License-Identifier: GPL-2.0-or-later */
/* The `_narrow` forms of the operands that are read or written in parts,
 * under an address size narrower than the mode's (16-bit addressing in
 * compatibility mode, the 67h prefix in long mode), where each part is
 * truncated at the address size on its own, and the 16-bit near branches.
 * They have a group of their own at the region's end, so that no other gadget
 * moves.
 */

/* The 67h prefix in long mode with an FS or GS base: each gathered element. */
.irp data, 4, 8
.irp index, 4, 8
vector_gather_gadget \data, \index, 16, 1, _narrow
vector_gather_gadget \data, \index, 32, 1, _narrow
.endr
.endr

.purgem vector_gather_gadget
.purgem vector_gather_zero_upper

/* MASKMOVDQU under a narrower address size than its mode's (16-bit addressing
 * in compatibility mode, the 67h prefix in long mode): each quadword's address
 * is truncated at the address size, so the second one of an operand at the end
 * of that space starts at its beginning, while either quadword runs on from
 * its own start. x24 holds the second quadword's linear address, x26 the byte
 * being stored; the rest is as above. */
gadget vector_mask_store_128_narrow
	effective_address offset=x26
	ldr x8, [_stream], #8
	mov x25, x7
	/* The second quadword starts eight bytes on, or that less the address
	 * space when the offset reaches its end; compatibility mode's linear
	 * addresses wrap at 4 GiB besides. */
	mov x9, #0x10000
	tbnz x23, #53, Lx86_vector_mask_store_boundary
	mov x9, #0x100000000
Lx86_vector_mask_store_boundary:
	add x24, x25, #8
	add x10, x26, #8
	cmp x10, x9
	b.lo Lx86_vector_mask_store_high
	sub x24, x24, x9
	ldrb w11, [_vcpu, #UML_X86_64_CPU_EXECUTION_MODE]
	cmp w11, #1
	b.ne Lx86_vector_mask_store_high
	mov w24, w24
Lx86_vector_mask_store_high:
	mov x10, #0x4081
	movk x10, #0x1020, lsl #16
	movk x10, #0x0408, lsl #32
	movk x10, #0x0002, lsl #48
	ldr x9, [_vcpu, x8]
	and x9, x9, #0x8080808080808080
	mul x9, x9, x10
	lsr x19, x9, #56
	add x8, x8, #8
	ldr x9, [_vcpu, x8]
	and x9, x9, #0x8080808080808080
	mul x9, x9, x10
	lsr x9, x9, #56
	orr x19, x19, x9, lsl #8
	/* The high quadword is checked first, then the low one, as above. */
	mov x7, x24
	translate_plain 1, UML_X86_64_TLB_WRITE_PAGE, 1, Lx86_memory_fault
	add x7, x24, #7
	eor x9, x7, x24
	tst x9, #0xfffffffffffff000
	b.eq Lx86_vector_mask_store_narrow_low
	and x7, x7, #0xfffffffffffff000
	translate_plain 1, UML_X86_64_TLB_WRITE_PAGE, 1, Lx86_memory_fault
Lx86_vector_mask_store_narrow_low:
	mov x7, x25
	translate_plain 1, UML_X86_64_TLB_WRITE_PAGE, 1, Lx86_memory_fault
	add x7, x25, #7
	eor x9, x7, x25
	tst x9, #0xfffffffffffff000
	b.eq Lx86_vector_mask_store_narrow_checked
	and x7, x7, #0xfffffffffffff000
	translate_plain 1, UML_X86_64_TLB_WRITE_PAGE, 1, Lx86_memory_fault
Lx86_vector_mask_store_narrow_checked:
	cbz x19, Lx86_vector_mask_store_narrow_done
	and x27, x23, #0xffff
	add x27, _vcpu, x27
Lx86_vector_mask_store_narrow_loop:
	rbit x9, x19
	clz x26, x9
	mov x10, #1
	lsl x10, x10, x26
	bic x19, x19, x10
	add x7, x25, x26
	cmp x26, #8
	b.lo Lx86_vector_mask_store_narrow_byte
	add x7, x24, x26
	sub x7, x7, #8
Lx86_vector_mask_store_narrow_byte:
	translate_plain 1, UML_X86_64_TLB_WRITE_PAGE, 1, Lx86_memory_fault
	ldrb w14, [x27, x26]
	strb w14, [x7]
	cbnz x19, Lx86_vector_mask_store_narrow_loop
Lx86_vector_mask_store_narrow_done:
	add x9, x25, #8
	cmp x9, x24
	b.ne Lx86_vector_mask_store_narrow_split
	finish_store 16
Lx86_vector_mask_store_narrow_split:
	/* The two quadwords lie apart: each owes its page the record, and the
	 * block is left after the instruction rather than tested against both. */
	publish_pending_code x25, 8, flag=x19
	publish_pending_code x24, 8, flag=x19
	ldrb w8, [_context, #UML_X86_64_CONTEXT_WRITE_CODE]
	cbnz w8, Lx86_store_code_exit
	mov x0, _context
	mov x1, x25
	helper_call uml_x86_64_gadget_invalidate_code
	mov x0, _context
	mov x1, x24
	helper_call uml_x86_64_gadget_invalidate_code
	b Lx86_store_code_exit

/* A state image's fields, in FXRSTOR, XRSTOR, FLDENV, FRSTOR, FNSTENV and
 * FNSAVE. */
extended_state_restore_gadgets 1, _narrow

x87_environment_restore env14, 14, 0, 1, _narrow
x87_environment_restore env28, 28, 0, 1, _narrow
x87_environment_restore state94, 14, 1, 1, _narrow
x87_environment_restore state108, 28, 1, 1, _narrow
x87_environment_save env14, 14, 0, 1, _narrow
x87_environment_save env28, 28, 0, 1, _narrow
x87_environment_save state94, 14, 1, 1, _narrow
x87_environment_save state108, 28, 1, 1, _narrow

.purgem x87_environment_save
.purgem x87_environment_restore
.purgem x87_initialize_state
.purgem extended_state_restore_gadgets
.purgem extended_state_aligned
.purgem extended_state_restore_avx
.purgem extended_state_restore_sse
.purgem extended_state_restore_mxcsr
.purgem extended_state_check_mxcsr
.purgem extended_state_restore_x87
.purgem extended_state_requested
.purgem extended_state_load
.purgem extended_state_load_extent
.purgem extended_state_extent
.purgem narrow_image_bounds

/* BT, BTS, BTR and BTC with a register bit offset, whose operand unit joins
 * the address before the address size truncates it and the inline segment
 * check sees it (bits.inc). */
.irp operation, bt, bts, btr, btc
bit_memory \operation, 16, ldrh, strh, w, r, 0, _unit
bit_memory \operation, 32, ldr, str, w, r, 0, _unit
bit_memory \operation, 64, ldr, str, x, r, 0, _unit
.ifnc \operation,bt
bit_memory \operation, 16, ldrh, strh, w, r, 1, _unit
bit_memory \operation, 32, ldr, str, w, r, 1, _unit
bit_memory \operation, 64, ldr, str, x, r, 1, _unit
.endif
.endr

.purgem bit_memory
.purgem bit_compute
.purgem bit_update_carry

/* The 16-bit near CALL, JMP and RET of compatibility mode. IP is what they
 * push, pop and branch to; the builder truncates a direct target. */
gadget call_16_positioned
	call_direct 16, strh, w, 0, 1

gadget call_16_positioned_linked
	call_direct 16, strh, w, 1, 1

call_indirect_register call_indirect_16_r, 16, ldrh, w, strh, w
call_indirect_register call_indirect_16_r_cached, 16, ldrh, w, strh, w, 1
call_indirect_memory call_indirect_16_m, 16, ldrh, w, strh, w
call_indirect_memory call_indirect_16_m_cached, 16, ldrh, w, strh, w, 1
return_gadget return_16, 16, ldrh, w
return_gadget return_16_cached, 16, ldrh, w, 1
jump_indirect_register jump_indirect_16_r, ldrh, w
jump_indirect_register jump_indirect_16_r_cached, ldrh, w, 1
jump_indirect_memory jump_indirect_16_m, 16, ldrh, w
jump_indirect_memory jump_indirect_16_m_cached, 16, ldrh, w, 1

/* A 32-bit program's stack pointer wraps at 4 GiB at a 16-bit operand size
 * too, which the forms that long mode shares do not: these are theirs
 * (load_store.inc and legacy_control.inc instantiate the 64-bit ones). */
push_register 16, ldrh, w, strh, 1, _compat
push_immediate 16, w, strh, 1, _compat
pop_register 16, ldrh, w, strh, w, 1, _compat
push_flags 16, strh, w, 1, _compat
pop_flags 16, ldrh, w, 1, _compat
leave 16, ldrh, w, strh, w, 1, _compat
push_memory 16, ldrh, w, strh, w, 1, _compat
pop_memory 16, ldrh, w, strh, w, 1, _compat
enter_gadget 16, ldrh, w, strh, w, 1, _compat

.purgem enter_gadget
.purgem enter_load
.purgem enter_push
.purgem pop_memory
.purgem push_memory
.purgem leave
.purgem pop_flags
.purgem push_flags
.purgem pop_register
.purgem push_immediate
.purgem push_register
.purgem push_value
.purgem call_indirect_memory
.purgem call_indirect_register
.purgem call_direct
.purgem call_push_and_exit
.purgem invalidate_stack_write
.purgem jump_indirect_memory
.purgem jump_indirect_register
.purgem return_gadget
.purgem follow_indirect_link
.purgem follow_target_link
.purgem follow_block_link
