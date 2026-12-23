/* SPDX-License-Identifier: GPL-2.0-or-later */
/* The two-operand IMUL between every pair of registers, at 32 and 64 bits,
 * with products that fit and products that overflow. Each multiply runs
 * twice: before an instruction that replaces all the flags, so that nothing
 * may read the multiply's own, and before SETC and SETO, which read CF and
 * OF, the two flags IMUL defines. Both keep the product.
 *
 * Each check writes the destination and the flags to 16 bytes of the log. R8
 * folds the 64-bit checks before a replacing instruction, R9 the 64-bit
 * checks read, R10 and R11 the 32-bit ones. */
/* CONFIG
{
  "MemoryRegions": {"0x20000000": "0x4000"},
  "RegData": {
    "R8": "0xb9b61f060aa7c80c",
    "R9": "0xa9c126e27d3a042d",
    "R10": "0x18fbb96600ae9f88",
    "R11": "0x86c45b52cd40f228"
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

	/* Operands whose product fits, when the pair's indexes have the same
	 * parity, and operands whose product overflows otherwise, at both
	 * sizes. */
	.macro load dest, di, source, si
	.if (((\di) + (\si)) & 1) == 0
	movabsq $(1234 + \di), \dest
	movabsq $(-89 - \si), \source
	.else
	movabsq $(0x7fffffff23456789 + \di), \dest
	movabsq $(0x0000000100010007 + \si), \source
	.endif
	.endm

	.macro replaced w, dest, full, source, sfull, di, si
	load \full, \di, \sfull, \si
	imul\w \source, \dest
	cmp\w $0x1234, \dest
	setc LOG + slot + 8
	setz LOG + slot + 9
	sets LOG + slot + 10
	seto LOG + slot + 11
	setp LOG + slot + 12
	movq \full, LOG + slot
	next_slot
	.endm

	.macro read w, dest, full, source, sfull, di, si
	load \full, \di, \sfull, \si
	imul\w \source, \dest
	setc LOG + slot + 8
	seto LOG + slot + 9
	movq \full, LOG + slot
	next_slot
	.endm

	.macro sources shape, w, dest, full, di
	.ifc \w, q
	\shape \w, \full, \full, %rax, %rax, \di, 0
	\shape \w, \full, \full, %rcx, %rcx, \di, 1
	\shape \w, \full, \full, %rdx, %rdx, \di, 2
	\shape \w, \full, \full, %rbx, %rbx, \di, 3
	\shape \w, \full, \full, %rsp, %rsp, \di, 4
	\shape \w, \full, \full, %rbp, %rbp, \di, 5
	\shape \w, \full, \full, %rsi, %rsi, \di, 6
	\shape \w, \full, \full, %rdi, %rdi, \di, 7
	\shape \w, \full, \full, %r8, %r8, \di, 8
	\shape \w, \full, \full, %r9, %r9, \di, 9
	\shape \w, \full, \full, %r10, %r10, \di, 10
	\shape \w, \full, \full, %r11, %r11, \di, 11
	\shape \w, \full, \full, %r12, %r12, \di, 12
	\shape \w, \full, \full, %r13, %r13, \di, 13
	\shape \w, \full, \full, %r14, %r14, \di, 14
	\shape \w, \full, \full, %r15, %r15, \di, 15
	.else
	\shape \w, \dest, \full, %eax, %rax, \di, 0
	\shape \w, \dest, \full, %ecx, %rcx, \di, 1
	\shape \w, \dest, \full, %edx, %rdx, \di, 2
	\shape \w, \dest, \full, %ebx, %rbx, \di, 3
	\shape \w, \dest, \full, %esp, %rsp, \di, 4
	\shape \w, \dest, \full, %ebp, %rbp, \di, 5
	\shape \w, \dest, \full, %esi, %rsi, \di, 6
	\shape \w, \dest, \full, %edi, %rdi, \di, 7
	\shape \w, \dest, \full, %r8d, %r8, \di, 8
	\shape \w, \dest, \full, %r9d, %r9, \di, 9
	\shape \w, \dest, \full, %r10d, %r10, \di, 10
	\shape \w, \dest, \full, %r11d, %r11, \di, 11
	\shape \w, \dest, \full, %r12d, %r12, \di, 12
	\shape \w, \dest, \full, %r13d, %r13, \di, 13
	\shape \w, \dest, \full, %r14d, %r14, \di, 14
	\shape \w, \dest, \full, %r15d, %r15, \di, 15
	.endif
	.endm

	.macro destinations shape, w
	sources \shape, \w, %eax, %rax, 0
	sources \shape, \w, %ecx, %rcx, 1
	sources \shape, \w, %edx, %rdx, 2
	sources \shape, \w, %ebx, %rbx, 3
	sources \shape, \w, %esp, %rsp, 4
	sources \shape, \w, %ebp, %rbp, 5
	sources \shape, \w, %esi, %rsi, 6
	sources \shape, \w, %edi, %rdi, 7
	sources \shape, \w, %r8d, %r8, 8
	sources \shape, \w, %r9d, %r9, 9
	sources \shape, \w, %r10d, %r10, 10
	sources \shape, \w, %r11d, %r11, 11
	sources \shape, \w, %r12d, %r12, 12
	sources \shape, \w, %r13d, %r13, 13
	sources \shape, \w, %r14d, %r14, 14
	sources \shape, \w, %r15d, %r15, 15
	.endm

	.macro fold register, first
	movl $(LOG + \first * 16), %esi
	movl $512, %ecx
	xorq \register, \register
9:	rolq $5, \register
	addq (%rsi), \register
	addq $8, %rsi
	decl %ecx
	jnz 9b
	.endm

_start:
	destinations replaced, q
	destinations read, q
	destinations replaced, l
	destinations read, l

	fold %r8, 0
	fold %r9, 256
	fold %r10, 512
	fold %r11, 768
	hlt
