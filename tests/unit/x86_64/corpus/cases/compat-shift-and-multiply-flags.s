/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Compatibility-mode SHL, SHR and SAR by an immediate and the two-operand
 * IMUL, on every 32-bit register and register pair, before an instruction that
 * replaces their flags and before instructions that read them. Counts of 0, 1,
 * the operand size less one, the size, 63, 64 and 255 run at the byte, word
 * and dword sizes; a masked count of zero keeps the flags of the ADD before
 * it.
 *
 * Each check writes the register and the flags to 16 bytes of the log. 64-bit
 * code folds them: R8 the shifts before a replacing instruction, R9 the shifts
 * read, R10 and R11 the multiplies, R12 the counts. */
/* CONFIG
{
  "MemoryRegions": {"0x20000000": "0x4000", "0x20004000": "0x1000"},
  "RegData": {
    "R8": "0x8ea6ff21d30dd940",
    "R9": "0x63178c95866b1214",
    "R10": "0x69daf282aeb58520",
    "R11": "0xc9c2421d267cb81c",
    "R12": "0x7901edcee597e1c8"
  }
}
*/
	.text
	.globl _start

	.set LOG, 0x20000000
	.set FAR, 0x20004000
	.set slot, 0
	.set kind, 0

	.macro next_slot
	.set slot, slot + 16
	jmp 9f
9:
	.endm

	.macro read_flags carry, others, overflow
	.if \carry
	setc LOG + slot + 4
	.endif
	.if \others
	setz LOG + slot + 5
	sets LOG + slot + 6
	setp LOG + slot + 7
	.endif
	.if \overflow
	seto LOG + slot + 8
	.endif
	.endm

	.macro store reg
	movl \reg, LOG + slot
	next_slot
	.endm

	.macro replace reg, scratch
	.if kind == 0
	cmpl $0x1234, \reg
	.elseif kind == 1
	addl \scratch, \reg
	.elseif kind == 2
	subl $-77, \reg
	.elseif kind == 3
	andl \scratch, \reg
	.elseif kind == 4
	orl $0x40, \reg
	.elseif kind == 5
	xorl \scratch, \reg
	.elseif kind == 6
	testl $0x7f, \reg
	.else
	shll $3, \reg
	.endif
	read_flags 1, 1, 0
	.if kind != 7
	read_flags 0, 0, 1
	.endif
	.set kind, (kind + 1) % 8
	.endm

	.macro replaced op, reg, scratch, count, value
	movl $\value, \reg
	movl $0x9e3779b9, \scratch
	\op\()l $\count, \reg
	replace \reg, \scratch
	store \reg
	.endm

	.macro read op, reg, scratch, count, value
	movl $\value, \reg
	movl $0x80000000, \scratch
	addl \scratch, \scratch
	\op\()l $\count, \reg
	read_flags 1, 1, 0
	.if \count == 1
	read_flags 0, 0, 1
	.endif
	store \reg
	.endm

	.macro shifts shape, op, reg, scratch, index, count
	\shape \op, \reg, \scratch, 1, (0xc3a55a3c + \index * 0x11111111)
	\shape \op, \reg, \scratch, \count, (0x80000001 + \index * 0x01234567)
	.endm

	.macro each_register shape, op
	shifts \shape, \op, %eax, %ecx, 0, 2
	shifts \shape, \op, %ecx, %edx, 1, 3
	shifts \shape, \op, %edx, %ebx, 2, 5
	shifts \shape, \op, %ebx, %esp, 3, 8
	shifts \shape, \op, %esp, %ebp, 4, 13
	shifts \shape, \op, %ebp, %esi, 5, 16
	shifts \shape, \op, %esi, %edi, 6, 24
	shifts \shape, \op, %edi, %eax, 7, 31
	.endm

	.macro load dest, di, source, si
	.if (((\di) + (\si)) & 1) == 0
	movl $(1234 + \di), \dest
	movl $(-89 - \si), \source
	.else
	movl $(0x23456789 + \di), \dest
	movl $(0x00010007 + \si), \source
	.endif
	.endm

	.macro multiply_replaced dest, source, di, si
	load \dest, \di, \source, \si
	imull \source, \dest
	cmpl $0x1234, \dest
	read_flags 1, 1, 1
	store \dest
	.endm

	.macro multiply_read dest, source, di, si
	load \dest, \di, \source, \si
	imull \source, \dest
	read_flags 1, 0, 1
	store \dest
	.endm

	.macro sources shape, dest, di
	\shape \dest, %eax, \di, 0
	\shape \dest, %ecx, \di, 1
	\shape \dest, %edx, \di, 2
	\shape \dest, %ebx, \di, 3
	\shape \dest, %esp, \di, 4
	\shape \dest, %ebp, \di, 5
	\shape \dest, %esi, \di, 6
	\shape \dest, %edi, \di, 7
	.endm

	.macro destinations shape
	sources \shape, %eax, 0
	sources \shape, %ecx, 1
	sources \shape, %edx, 2
	sources \shape, %ebx, 3
	sources \shape, %esp, 4
	sources \shape, %ebp, 5
	sources \shape, %esi, 6
	sources \shape, %edi, 7
	.endm

	/* The ADD's flags, or the shift's when the masked count is not zero. */
	.macro count_read op, w, reg, full, count, size, value
	movl $\value, \full
	movl $0x80000000, %edx
	addl %edx, %edx
	\op\()\w $\count, \reg
	.set masked, (\count) & 31
	.if masked == 0
	read_flags 1, 1, 1
	.elseif masked == 1
	read_flags 1, 1, 1
	.elseif masked < \size
	read_flags 1, 1, 0
	.else
	.ifc \op, sar
	read_flags 1, 1, 0
	.else
	read_flags 0, 1, 0
	.endif
	.endif
	store \full
	.endm

	.macro count_replaced op, w, reg, full, count, value
	movl $\value, \full
	movl $0x80000000, %edx
	addl %edx, %edx
	\op\()\w $\count, \reg
	cmp\w $0x21, \reg
	read_flags 1, 1, 1
	store \full
	.endm

	.macro at_count op, w, reg, full, count, size
	count_read \op, \w, \reg, \full, \count, \size, 0xf1e2d3c4
	count_read \op, \w, \reg, \full, \count, \size, 0x00000001
	count_replaced \op, \w, \reg, \full, \count, 0xf1e2d3c4
	count_replaced \op, \w, \reg, \full, \count, 0x00000001
	.endm

	.macro at_size w, size, last, a, afull, b, bfull
	.irp op, shl, shr, sar
	at_count \op, \w, \a, \afull, 0, \size
	at_count \op, \w, \b, \bfull, 1, \size
	at_count \op, \w, \a, \afull, \last, \size
	at_count \op, \w, \b, \bfull, \size, \size
	at_count \op, \w, \a, \afull, 63, \size
	at_count \op, \w, \b, \bfull, 64, \size
	at_count \op, \w, \a, \afull, 255, \size
	.endr
	.endm

_start:
	movl $compat_start, FAR
	movw $0x23, FAR + 4
	ljmp *FAR

	.code32
compat_start:
	/* A null ES would leave each instruction to run on its own. */
	movl $0x2b, %eax
	movl %eax, %ds
	movl %eax, %es

	.irp op, shl, shr, sar
	each_register replaced, \op
	.endr
	.irp op, shl, shr, sar
	each_register read, \op
	.endr
	destinations multiply_replaced
	destinations multiply_read

	/* Every count at every size, each ADD and shift in one block. */
	at_size b, 8, 7, %al, %eax, %bl, %ebx
	at_size w, 16, 15, %bx, %ebx, %si, %esi
	at_size l, 32, 31, %ebx, %ebx, %ebp, %ebp

	ljmp $0x33, $long_resume

	.code64
long_resume:
	.macro fold register, first, count
	movl $(LOG + \first * 16), %esi
	movl $(\count * 2), %ecx
	xorq \register, \register
9:	rolq $5, \register
	addq (%rsi), \register
	addq $8, %rsi
	decl %ecx
	jnz 9b
	.endm

	fold %r8, 0, 48
	fold %r9, 48, 48
	fold %r10, 96, 64
	fold %r11, 160, 64
	fold %r12, 224, 252
	hlt
