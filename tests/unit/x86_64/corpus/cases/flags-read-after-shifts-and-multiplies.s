/* SPDX-License-Identifier: GPL-2.0-or-later */
/* What can read the flags of ADD, SUB, AND, the shifts and IMUL, and what
 * reads them next. PUSHF, LAHF, Jcc and CMOV follow each producer directly and
 * after an instruction that replaces its flags. Then an instruction that
 * replaces only some of the flags, or none, or reads one, follows the
 * producer: shifts by CL or by a count masked to zero, rotates, INC, DEC, NOT,
 * NEG, MOV, LEA, BT, RCL, ADC and SBB. After each, the flags that the pair
 * defines are read, and the value that used a flag is kept.
 *
 * Each check writes the producer's register, the other instruction's register
 * and the flags to 32 bytes of the log. R8 folds the direct readers, R9 the
 * readers after a replacing instruction, R10 and R11 the pairs. */
/* CONFIG
{
  "MemoryRegions": {"0x20000000": "0x4000", "0x20004000": "0x4000"},
  "RegData": {
    "R8": "0x853ff57428016ea0",
    "R9": "0x54bc0775503d1455",
    "R10": "0x8a7a215096d22903",
    "R11": "0x90a0077db7ab582b"
  }
}
*/
	.text
	.globl _start

	.set LOG, 0x20000000
	.set STACK, 0x20008000
	.set slot, 0

	.set CF, 0x001
	.set PF, 0x004
	.set AF, 0x010
	.set ZF, 0x040
	.set SF, 0x080
	.set OF, 0x800
	.set ALL, CF | PF | AF | ZF | SF | OF

	.macro next_slot
	.set slot, slot + 32
	jmp 9f
9:
	.endm

	/* The registers the instructions use, set before any flag is made. */
	.macro setup
	movl $0, %edx
	movabsq $0xdeadbeef12345678, %rdi
	movl $0, %ecx
	.endm

	/* Each producer with flags of its own, and the flags it defines. */
	.macro produce kind
	.ifc \kind, add
	movabsq $0x8000000000000000, %rbx
	addq %rbx, %rbx
	.set defined, ALL
	.endif
	.ifc \kind, sub
	movl $0, %ebx
	subq $1, %rbx
	.set defined, ALL
	.endif
	.ifc \kind, and
	movabsq $0x80000000000000f0, %rbx
	andq %rbx, %rbx
	.set defined, ALL - AF
	.endif
	.ifc \kind, shl3
	movabsq $0x3000000000000001, %rbx
	shlq $3, %rbx
	.set defined, CF | PF | ZF | SF
	.endif
	.ifc \kind, shr1
	movl $3, %ebx
	shrq $1, %rbx
	.set defined, ALL - AF
	.endif
	.ifc \kind, sar5
	movabsq $0x8000000000000010, %rbx
	sarq $5, %rbx
	.set defined, CF | PF | ZF | SF
	.endif
	.ifc \kind, imul
	movabsq $0x7fffffff23456789, %rbx
	imulq %rbx, %rbx
	.set defined, CF | OF
	.endif
	.ifc \kind, shl3l
	movl $0x30000001, %ebx
	shll $3, %ebx
	.set defined, CF | PF | ZF | SF
	.endif
	.ifc \kind, shr1l
	movl $3, %ebx
	shrl $1, %ebx
	.set defined, ALL - AF
	.endif
	.ifc \kind, sar1l
	movl $0x80000011, %ebx
	sarl $1, %ebx
	.set defined, ALL - AF
	.endif
	.ifc \kind, imull
	movl $0x23456789, %ebx
	imull %ebx, %ebx
	.set defined, CF | OF
	.endif
	.endm

	/* The readers, of the flags in `mask`. */
	.macro via_pushf mask
	pushfq
	popq %rax
	andq $(\mask), %rax
	movq %rax, LOG + slot + 16
	.endm

	.macro via_lahf mask
	.if (\mask) & OF
	seto LOG + slot + 24
	.endif
	lahf
	shrl $8, %eax
	andl $((\mask) & 0xd5), %eax
	movq %rax, LOG + slot + 16
	.endm

	.macro branch condition, bit
	j\condition 8f
	leaq \bit(%rdx), %rdx
8:
	.endm

	.macro via_jcc mask
	.if (\mask) & CF
	branch nc, 1
	.endif
	.if (\mask) & ZF
	branch nz, 2
	.endif
	.if (\mask) & SF
	branch ns, 4
	.endif
	.if (\mask) & OF
	branch no, 8
	.endif
	.if (\mask) & PF
	branch np, 16
	.endif
	movq %rdx, LOG + slot + 16
	.endm

	/* The values the conditional moves pick, set before the producer. */
	.macro via_cmov mask
	.if (\mask) & CF
	cmovc %r12, %rdx
	.endif
	.if (\mask) & OF
	cmovo %r13, %rdx
	.endif
	.if (\mask) & ZF
	cmovz %r14, %rdx
	.endif
	.if (\mask) & SF
	cmovs %r15, %rdx
	.endif
	movq %rdx, LOG + slot + 16
	.endm

	.macro results
	movq %rbx, LOG + slot
	movq %rdi, LOG + slot + 8
	next_slot
	.endm

	.macro direct kind, reader
	setup
	produce \kind
	via_\reader defined
	results
	.endm

	/* The replacing instruction's flags are the ones read. */
	.macro after kind, instruction, mask, reader
	setup
	produce \kind
	\instruction
	via_\reader \mask
	results
	.endm

	/* The second instruction preserves the flags in `keeps` and sets those
	 * in `sets`; the producer's other flags and the ones neither names are
	 * undefined. */
	.macro pair kind, keeps, sets, instruction:vararg
	setup
	movl $0x25, %ecx
	.ifc "\instruction", "shlq %cl, %rdi"
	movl $0, %ecx
	.endif
	.ifc "\instruction", "shll %cl, %edi"
	movl $32, %ecx
	.endif
	.ifc "\instruction", "shrq %cl, %rbx"
	movl $0, %ecx
	.endif
	produce \kind
	\instruction
	via_pushf (((defined) & (\keeps)) | (\sets))
	results
	.endm

	.macro all_readers kind
	direct \kind, pushf
	direct \kind, lahf
	direct \kind, jcc
	direct \kind, cmov
	.endm

	.macro all_after kind
	after \kind, "addq %rdi, %rbx", ALL, pushf
	after \kind, "subl $7, %ebx", ALL, lahf
	after \kind, "andq %rdi, %rbx", (ALL - AF), jcc
	after \kind, "orl $0x40, %ebx", (ALL - AF), cmov
	after \kind, "xorq %rdi, %rbx", (ALL - AF), pushf
	after \kind, "cmpq $0x5, %rbx", ALL, lahf
	after \kind, "testl $0x88, %ebx", (ALL - AF), jcc
	after \kind, "shlq $5, %rbx", (CF | PF | ZF | SF), cmov
	after \kind, "shrl $1, %ebx", (ALL - AF), pushf
	after \kind, "sarq $63, %rbx", (CF | PF | ZF | SF), pushf
	.endm

	/* Instructions that leave at least one flag of the producer. */
	.macro all_pairs kind
	pair \kind, ALL, 0, shlq %cl, %rdi
	pair \kind, 0, (CF | PF | ZF | SF), shrq %cl, %rdi
	pair \kind, ALL, 0, shll %cl, %edi
	pair \kind, ALL, 0, shrq %cl, %rbx
	pair \kind, ALL, 0, sarq $0, %rdi
	pair \kind, ALL, 0, shll $32, %edi
	pair \kind, ALL, 0, shrq $64, %rdi
	pair \kind, ALL, 0, shlb $32, %dil
	pair \kind, (PF | AF | ZF | SF), (CF | OF), rolq $1, %rdi
	pair \kind, (PF | AF | ZF | SF), CF, rorq $3, %rdi
	pair \kind, CF, (PF | AF | ZF | SF | OF), incq %rdi
	pair \kind, CF, (PF | AF | ZF | SF | OF), decl %edi
	pair \kind, ALL, 0, notq %rdi
	pair \kind, 0, ALL, negq %rdi
	pair \kind, ALL, 0, movq %rdi, %rsi
	pair \kind, ALL, 0, leaq 1(%rdi), %rsi
	pair \kind, ZF, CF, btq $3, %rdi
	.endm

	/* Instructions that read CF, so the producer's must be kept. */
	.macro carry_consumers kind
	pair \kind, (PF | AF | ZF | SF), (CF | OF), rclq $1, %rdi
	pair \kind, (PF | AF | ZF | SF), CF, rcrq $5, %rdi
	pair \kind, 0, ALL, adcq %rcx, %rdi
	pair \kind, 0, ALL, sbbl %ecx, %edi
	.endm

	.macro fold register, first, count
	movl $(LOG + \first * 32), %esi
	movl $(\count * 4), %ecx
	xorq \register, \register
9:	rolq $5, \register
	addq (%rsi), \register
	addq $8, %rsi
	decl %ecx
	jnz 9b
	.endm

_start:
	movq $STACK, %rsp
	movl $0x1010, %r12d
	movl $0x2020, %r13d
	movl $0x3030, %r14d
	movl $0x4040, %r15d

	/* 11 producers, 4 readers. */
	.irp kind, add, sub, and, shl3, shr1, sar5, imul, shl3l, shr1l, sar1l, imull
	all_readers \kind
	.endr
	/* 7 producers, 10 replacing instructions. */
	.irp kind, shl3, shr1, sar5, imul, shl3l, shr1l, imull
	all_after \kind
	.endr
	/* 7 producers, 17 pairs. */
	.irp kind, add, sub, and, shl3, shr1, sar5, imul
	all_pairs \kind
	.endr
	/* 4 producers, 4 consumers of CF. */
	.irp kind, add, shl3, imul, shr1l
	carry_consumers \kind
	.endr

	fold %r8, 0, 44
	fold %r9, 44, 70
	fold %r10, 114, 119
	fold %r11, 233, 16
	hlt
