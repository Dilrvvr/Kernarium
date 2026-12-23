/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SHL, SHR and SAR by an immediate, on every register, at 32 and 64 bits,
 * with a count of one and a larger count. Each shift runs twice: before an
 * instruction that replaces all the flags, so that nothing may read the
 * shift's own, and before instructions that read them. Both keep the shifted
 * value. The replacing instruction is, in turn, CMP, ADD, SUB, AND, OR, XOR,
 * TEST and another shift by a nonzero count, and the flags read after it are
 * its own. AF is undefined after a shift and is never read.
 *
 * Each check writes the register and the flags its instruction defines to 16
 * bytes of the log. R8 to R13 fold the checks of SHL, SHR and SAR: the ones
 * before a replacing instruction in R8, R10 and R12, the ones read in R9,
 * R11 and R13. */
/* CONFIG
{
  "MemoryRegions": {"0x20000000": "0x4000"},
  "RegData": {
    "R8": "0xd46e27b5ed854926",
    "R9": "0x522e8e1416d608f1",
    "R10": "0xdb30f42f2c0454ed",
    "R11": "0x6e11a353267188e5",
    "R12": "0x42c784fc5528889",
    "R13": "0x3515813bda914e2"
  }
}
*/
	.text
	.globl _start

	.set LOG, 0x20000000
	.set slot, 0
	/* The replacing instructions, and the variant of each register that
	 * picks one. */
	.set kind, 0

	.macro next_slot
	.set slot, slot + 16
	/* Every check is its own block, so its instructions are never split. */
	jmp 9f
9:
	.endm

	.macro read_czsp
	setc LOG + slot + 8
	setz LOG + slot + 9
	sets LOG + slot + 10
	setp LOG + slot + 11
	.endm

	.macro read_overflow
	seto LOG + slot + 12
	.endm

	.macro replace w, reg, scratch
	.if kind == 0
	cmp\w $0x1234, \reg
	.elseif kind == 1
	add\w \scratch, \reg
	.elseif kind == 2
	sub\w $-77, \reg
	.elseif kind == 3
	and\w \scratch, \reg
	.elseif kind == 4
	or\w $0x40, \reg
	.elseif kind == 5
	xor\w \scratch, \reg
	.elseif kind == 6
	test\w $0x7f, \reg
	.else
	shl\w $3, \reg
	.endif
	read_czsp
	/* A shift by three leaves OF undefined. */
	.if kind != 7
	read_overflow
	.endif
	.set kind, (kind + 1) % 8
	.endm

	/* The shift's flags are replaced before anything reads them. */
	.macro replaced op, w, full, reg, scratch64, scratch, count, value
	movabsq $\value, \full
	movabsq $0x9e3779b97f4a7c15, \scratch64
	\op\()\w $\count, \reg
	replace \w, \reg, \scratch
	movq \full, LOG + slot
	next_slot
	.endm

	/* The shift's flags are read: an ADD before it, itself replaced by the
	 * shift, leaves CF, ZF, PF and OF set and SF clear. */
	.macro read op, w, full, reg, scratch, count, value
	movabsq $\value, \full
	movl $0x80000000, \scratch
	addl \scratch, \scratch
	\op\()\w $\count, \reg
	read_czsp
	.if \count == 1
	read_overflow
	.endif
	movq \full, LOG + slot
	next_slot
	.endm

	/* The value of register `index`, different in every register. */
	.macro checks_replaced op, full, short, scratch64, scratch32, index, count32, count64
	replaced \op, q, \full, \full, \scratch64, \scratch64, 1, (0xc3a55a3c0ff0963c + \index * 0x1111111111111111)
	replaced \op, q, \full, \full, \scratch64, \scratch64, \count64, (0x8001000200030004 + \index * 0x0123456789abcdef)
	replaced \op, l, \full, \short, \scratch64, \scratch32, 1, (0xf0e1d2c3b4a59687 + \index * 0x1111111111111111)
	replaced \op, l, \full, \short, \scratch64, \scratch32, \count32, (0x7fffffff80000001 + \index * 0x0123456789abcdef)
	.endm

	.macro checks_read op, full, short, scratch32, index, count32, count64
	read \op, q, \full, \full, \scratch32, 1, (0xc3a55a3c0ff0963c + \index * 0x1111111111111111)
	read \op, q, \full, \full, \scratch32, \count64, (0x8001000200030004 + \index * 0x0123456789abcdef)
	read \op, l, \full, \short, \scratch32, 1, (0xf0e1d2c3b4a59687 + \index * 0x1111111111111111)
	read \op, l, \full, \short, \scratch32, \count32, (0x7fffffff80000001 + \index * 0x0123456789abcdef)
	.endm

	.macro each_register_replaced op
	checks_replaced \op, %rax, %eax, %rcx, %ecx, 0, 2, 2
	checks_replaced \op, %rcx, %ecx, %rdx, %edx, 1, 3, 5
	checks_replaced \op, %rdx, %edx, %rbx, %ebx, 2, 5, 13
	checks_replaced \op, %rbx, %ebx, %rsp, %esp, 3, 8, 31
	checks_replaced \op, %rsp, %esp, %rbp, %ebp, 4, 13, 32
	checks_replaced \op, %rbp, %ebp, %rsi, %esi, 5, 16, 33
	checks_replaced \op, %rsi, %esi, %rdi, %edi, 6, 24, 47
	checks_replaced \op, %rdi, %edi, %r8, %r8d, 7, 31, 63
	checks_replaced \op, %r8, %r8d, %r9, %r9d, 8, 2, 2
	checks_replaced \op, %r9, %r9d, %r10, %r10d, 9, 3, 5
	checks_replaced \op, %r10, %r10d, %r11, %r11d, 10, 5, 13
	checks_replaced \op, %r11, %r11d, %r12, %r12d, 11, 8, 31
	checks_replaced \op, %r12, %r12d, %r13, %r13d, 12, 13, 32
	checks_replaced \op, %r13, %r13d, %r14, %r14d, 13, 16, 33
	checks_replaced \op, %r14, %r14d, %r15, %r15d, 14, 24, 47
	checks_replaced \op, %r15, %r15d, %rax, %eax, 15, 31, 63
	.endm

	.macro each_register_read op
	checks_read \op, %rax, %eax, %ecx, 0, 2, 2
	checks_read \op, %rcx, %ecx, %edx, 1, 3, 5
	checks_read \op, %rdx, %edx, %ebx, 2, 5, 13
	checks_read \op, %rbx, %ebx, %esp, 3, 8, 31
	checks_read \op, %rsp, %esp, %ebp, 4, 13, 32
	checks_read \op, %rbp, %ebp, %esi, 5, 16, 33
	checks_read \op, %rsi, %esi, %edi, 6, 24, 47
	checks_read \op, %rdi, %edi, %r8d, 7, 31, 63
	checks_read \op, %r8, %r8d, %r9d, 8, 2, 2
	checks_read \op, %r9, %r9d, %r10d, 9, 3, 5
	checks_read \op, %r10, %r10d, %r11d, 10, 5, 13
	checks_read \op, %r11, %r11d, %r12d, 11, 8, 31
	checks_read \op, %r12, %r12d, %r13d, 12, 13, 32
	checks_read \op, %r13, %r13d, %r14d, 13, 16, 33
	checks_read \op, %r14, %r14d, %r15d, 14, 24, 47
	checks_read \op, %r15, %r15d, %eax, 15, 31, 63
	.endm

	.macro fold register, first
	movl $(LOG + \first * 16), %esi
	movl $128, %ecx
	xorq \register, \register
9:	rolq $5, \register
	addq (%rsi), \register
	addq $8, %rsi
	decl %ecx
	jnz 9b
	.endm

_start:
	each_register_replaced shl
	each_register_read shl
	each_register_replaced shr
	each_register_read shr
	each_register_replaced sar
	each_register_read sar

	fold %r8, 0
	fold %r9, 64
	fold %r10, 128
	fold %r11, 192
	fold %r12, 256
	fold %r13, 320
	hlt
