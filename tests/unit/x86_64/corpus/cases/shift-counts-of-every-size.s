/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SHL, SHR and SAR by an immediate count of 0, 1, one less than the operand
 * size, the size, 63, 64 and 255, at every size. The processor masks the
 * count to five bits, or six at 64 bits, and a masked count of zero changes
 * no flag: the flags of the ADD before it must still be read after it, whether
 * another shift or a replacing instruction follows. Only the flags a count
 * defines are read: OF with a count of one; CF, ZF, PF and SF below the size;
 * ZF, PF and SF, and for SAR CF, at or above it.
 *
 * Each check writes the register and the flags to 16 bytes of the log. R8
 * folds the checks of the byte size, R9 of the word, R10 of the dword and R11
 * of the qword. */
/* CONFIG
{
  "MemoryRegions": {"0x20000000": "0x4000"},
  "RegData": {
    "R8": "0xe8bca6971cad3ca2",
    "R9": "0xdd4dc1882b2a4fcd",
    "R10": "0xfaab261ff6f96ebf",
    "R11": "0x4cdadf1bf33139ff"
  }
}
*/
	.text
	.globl _start

	.set LOG, 0x20000000
	.set slot, 0

	.macro next_slot
	.set slot, slot + 16
	jmp 9f
9:
	.endm

	.macro read_flags carry, others, overflow
	.if \carry
	setc LOG + slot + 8
	.endif
	.if \others
	setz LOG + slot + 9
	sets LOG + slot + 10
	setp LOG + slot + 11
	.endif
	.if \overflow
	seto LOG + slot + 12
	.endif
	.endm

	/* An ADD that sets CF, ZF, PF and OF and clears SF, itself before a
	 * shift that may or may not replace its flags. */
	.macro producer
	movl $0x80000000, %edx
	addl %edx, %edx
	.endm

	/* The shift's flags, or the ADD's when the masked count is zero. */
	.macro read op, w, full, reg, count, size, value
	movabsq $\value, \full
	producer
	\op\()\w $\count, \reg
	.ifc \size, 64
	.set masked, (\count) & 63
	.else
	.set masked, (\count) & 31
	.endif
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
	movq \full, LOG + slot
	next_slot
	.endm

	/* The shift, then CMP: its flags are the ones read. */
	.macro replaced op, w, full, reg, count, value
	movabsq $\value, \full
	producer
	\op\()\w $\count, \reg
	cmp\w $0x21, \reg
	read_flags 1, 1, 1
	movq \full, LOG + slot
	next_slot
	.endm

	.macro at_count op, w, full, reg, count, size
	read \op, \w, \full, \reg, \count, \size, 0xf1e2d3c4b5a69788
	read \op, \w, \full, \reg, \count, \size, 0x0000000000000001
	replaced \op, \w, \full, \reg, \count, 0xf1e2d3c4b5a69788
	replaced \op, \w, \full, \reg, \count, 0x0000000000000001
	.endm

	.macro at_size w, size, last, a, areg, b, breg, c, creg
	.irp op, shl, shr, sar
	at_count \op, \w, \a, \areg, 0, \size
	at_count \op, \w, \b, \breg, 1, \size
	at_count \op, \w, \c, \creg, \last, \size
	at_count \op, \w, \a, \areg, \size, \size
	at_count \op, \w, \b, \breg, 63, \size
	at_count \op, \w, \c, \creg, 64, \size
	at_count \op, \w, \a, \areg, 255, \size
	.endr
	.endm

	.macro fold register, first
	movl $(LOG + \first * 16), %esi
	movl $168, %ecx
	xorq \register, \register
9:	rolq $5, \register
	addq (%rsi), \register
	addq $8, %rsi
	decl %ecx
	jnz 9b
	.endm

_start:
	at_size b, 8, 7, %rax, %al, %rbx, %bl, %r9, %r9b
	at_size w, 16, 15, %rbx, %bx, %rsi, %si, %r12, %r12w
	at_size l, 32, 31, %r8, %r8d, %rbp, %ebp, %r13, %r13d
	at_size q, 64, 63, %r10, %r10, %rdi, %rdi, %rsp, %rsp

	fold %r8, 0
	fold %r9, 84
	fold %r10, 168
	fold %r11, 252
	hlt
