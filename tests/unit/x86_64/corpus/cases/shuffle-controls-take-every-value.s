/* SPDX-License-Identifier: GPL-2.0-or-later */
/* PSHUFD, PSHUFHW, PSHUFLW and PSHUFW with every control byte, from registers
 * and memory, legacy and VEX, at 128 and 256 bits, in every XMM register, with
 * the source also the destination, across a page boundary, and with the result
 * read by the next instruction. VEX.128 clears the upper half of its
 * destination.
 *
 * Each result is written to the log. R8 folds the results of the controls, R9
 * those of the register and boundary checks. */
/* CONFIG
{
  "MemoryRegions": {"0x20000000": "0x20000", "0x20080000": "0x2000"},
  "RegData": {
    "R8": "0x4fcac6744e985285",
    "R9": "0x68d71a25d702bfd3"
  }
}
*/
	.text
	.globl _start

	.set LOG, 0x20000000
	.set EDGE, 0x20081000
	.set at, 0

	.macro store128 reg
	movdqu \reg, LOG + at
	.set at, at + 16
	.endm
	.macro store256 reg
	vmovdqu \reg, LOG + at
	.set at, at + 32
	.endm
	.macro store64 reg
	movq \reg, LOG + at
	.set at, at + 8
	.endm

	.macro one control
	pshufd $\control, %xmm0, %xmm1
	store128 %xmm1
	pshufhw $\control, %xmm0, %xmm2
	store128 %xmm2
	pshuflw $\control, %xmm0, %xmm3
	store128 %xmm3
	pshufd $\control, data(%rip), %xmm4
	store128 %xmm4
	pshufhw $\control, data(%rip), %xmm5
	store128 %xmm5
	pshuflw $\control, data(%rip), %xmm6
	store128 %xmm6
	pshufw $\control, %mm0, %mm1
	store64 %mm1
	pshufw $\control, data(%rip), %mm2
	store64 %mm2
	vpshufd $\control, %ymm0, %ymm7
	store256 %ymm7
	vpshufhw $\control, %ymm0, %ymm8
	store256 %ymm8
	vpshuflw $\control, %ymm0, %ymm9
	store256 %ymm9
	vpshufd $\control, data(%rip), %ymm10
	store256 %ymm10
	vpshufhw $\control, data + 3(%rip), %ymm11
	store256 %ymm11
	vpshuflw $\control, data + 5(%rip), %ymm12
	store256 %ymm12
	.endm

	/* Each register as source and as destination; the ones the loop does not
	 * write keep their preloaded value. */
	.macro pair source, destination
	pshufd $0x1b, %xmm\source, %xmm\destination
	store128 %xmm\destination
	pshufhw $0x4e, %xmm\destination, %xmm\destination
	store128 %xmm\destination
	vpshuflw $0x93, %ymm\destination, %ymm\source
	store256 %ymm\source
	.endm

	.macro preload index
	vmovdqu (data + \index)(%rip), %ymm\index
	.endm

_start:
	movq $EDGE - 0x1000, %rdi
	movl $0x1000, %ecx
	movl $0x55, %eax
1:	movb %al, (%rdi)
	addb $0x1d, %al
	incq %rdi
	decl %ecx
	jnz 1b
	movl $0x1000, %ecx
2:	movb %al, (%rdi)
	addb $0x35, %al
	incq %rdi
	decl %ecx
	jnz 2b

	vmovdqu data(%rip), %ymm0
	movq data(%rip), %mm0

	.set control, 0
	.rept 256
	one control
	.set control, control + 1
	.endr
	.set controls_end, at

	/* The boundary: the operand's first bytes on one page, the rest on the
	 * next. Legacy operands are aligned, so only VEX reaches across. */
	movq $EDGE, %rsi
	vpshufd $0x39, -8(%rsi), %xmm1
	store128 %xmm1
	vpshufd $0xc6, -8(%rsi), %ymm2
	store256 %ymm2
	vpshufhw $0x72, -24(%rsi), %ymm3
	store256 %ymm3
	vpshuflw $0x8d, -16(%rsi), %ymm4
	store256 %ymm4
	vpshufd $0x1e, -1(%rsi), %xmm5
	store128 %xmm5
	pshufd $0x87, -16(%rsi), %xmm6
	store128 %xmm6
	pshufw $0x2d, -4(%rsi), %mm3
	store64 %mm3

	/* VEX.128 clears the upper half. */
	vpcmpeqd %ymm5, %ymm5, %ymm5
	vpshufd $0x50, %xmm0, %xmm5
	store256 %ymm5
	vpcmpeqd %ymm6, %ymm6, %ymm6
	vpshufhw $0xfa, data(%rip), %xmm6
	store256 %ymm6

	/* The next instruction reads the shuffle's result, at both widths, from
	 * the same block. */
	vmovdqu data(%rip), %ymm13
	.set control, 0
	.rept 16
	jmp 9f
9:
	pshufd $(control * 17), %xmm0, %xmm1
	paddd %xmm13, %xmm1
	store128 %xmm1
	pshuflw $(control * 17), %xmm1, %xmm2
	pxor %xmm1, %xmm2
	store128 %xmm2
	vpshufd $(control * 17), %ymm0, %ymm3
	vpaddd %ymm13, %ymm3, %ymm4
	store256 %ymm4
	vpshufhw $(control * 17), %ymm3, %ymm5
	vpxor %ymm3, %ymm5, %ymm6
	store256 %ymm6
	.set control, control + 1
	.endr

	.irp index, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15
	preload \index
	.endr
	pair 0, 1
	pair 2, 3
	pair 4, 5
	pair 6, 7
	pair 8, 9
	pair 10, 11
	pair 12, 13
	pair 14, 15
	pair 1, 0
	pair 9, 2
	pair 15, 8

	/* Folding: R8 the controls, R9 the rest. */
	movl $LOG, %esi
	movl $(controls_end / 8), %ecx
	xorq %r8, %r8
9:	rolq $5, %r8
	addq (%rsi), %r8
	addq $8, %rsi
	decl %ecx
	jnz 9b
	movl $((at - controls_end) / 8), %ecx
	xorq %r9, %r9
8:	rolq $5, %r9
	addq (%rsi), %r9
	addq $8, %rsi
	decl %ecx
	jnz 8b
	hlt

uml_corpus_text_end:
	.balign 32
data:
	.byte 0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77
	.byte 0x88, 0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff
	.byte 0x10, 0x21, 0x32, 0x43, 0x54, 0x65, 0x76, 0x87
	.byte 0x98, 0xa9, 0xba, 0xcb, 0xdc, 0xed, 0xfe, 0x0f
	.byte 0x01, 0x23, 0x45, 0x67, 0x89, 0xab, 0xcd, 0xef
	.byte 0xf0, 0xe1, 0xd2, 0xc3, 0xb4, 0xa5, 0x96, 0x87
