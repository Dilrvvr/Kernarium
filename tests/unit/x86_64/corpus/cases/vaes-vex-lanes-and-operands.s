/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Compare both VEX widths to the corresponding legacy AES round on each
 * distinct lane. Check register and unaligned memory operands, including a
 * destination that aliases the second source. VEX.128 clears its upper lane.
 * R8-R11 are 1 for ENC, ENCLAST, DEC and DECLAST respectively.
 */
/* CONFIG
{"RegData": {"R8": "1", "R9": "1", "R10": "1", "R11": "1"}}
*/
	.macro check_round op, answer
	vmovdqu state(%rip), %ymm0
	vmovdqu key(%rip), %ymm1
	movdqu state(%rip), %xmm2
	movdqu state+16(%rip), %xmm3
	movdqu key(%rip), %xmm4
	\op %xmm4, %xmm2
	movdqu key+16(%rip), %xmm4
	\op %xmm4, %xmm3
	vinsertf128 $1, %xmm3, %ymm2, %ymm3

	v\op %ymm1, %ymm0, %ymm1
	vpxor %ymm3, %ymm1, %ymm1
	v\op key(%rip), %ymm0, %ymm4
	vpxor %ymm3, %ymm4, %ymm4
	vpor %ymm1, %ymm4, %ymm5

	vmovdqu key(%rip), %ymm1
	v\op %xmm1, %xmm0, %xmm1
	vpxor %ymm2, %ymm1, %ymm1
	v\op key(%rip), %xmm0, %xmm4
	vpxor %ymm2, %ymm4, %ymm4
	vpor %ymm1, %ymm4, %ymm4
	vpor %ymm4, %ymm5, %ymm5
	vptest %ymm5, %ymm5
	setz \answer
	.endm

	.text
	.globl _start
_start:
	vpxor %ymm2, %ymm2, %ymm2
	check_round aesenc, %r8b
	check_round aesenclast, %r9b
	check_round aesdec, %r10b
	check_round aesdeclast, %r11b
	hlt
uml_corpus_text_end:
	.p2align 5
state:
	.quad 0x3141592653589793, 0x2384626433832795
	.quad 0x2718281828459045, 0x2353602874713526
	.byte 0
key:
	.quad 0x0123456789abcdef, 0xfedcba9876543210
	.quad 0x0f1e2d3c4b5a6978, 0x8796a5b4c3d2e1f0
