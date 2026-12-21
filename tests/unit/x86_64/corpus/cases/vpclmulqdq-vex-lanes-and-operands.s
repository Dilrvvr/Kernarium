/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Compare VEX carryless products against one legacy PCLMULQDQ per lane.
 * Use both widths and operand kinds with each pair of selected quadwords.
 * Set ignored immediate bits and use distinct data in the two lanes.
 */
/* CONFIG
{"RegData": {"R8": "1", "R9": "1", "R10": "1", "R11": "1"}}
*/
	.macro check_product select, answer
	vmovdqu left(%rip), %ymm0
	vmovdqu right(%rip), %ymm1
	movdqu left(%rip), %xmm2
	movdqu left+16(%rip), %xmm3
	movdqu right(%rip), %xmm4
	pclmulqdq $\select, %xmm4, %xmm2
	movdqu right+16(%rip), %xmm4
	pclmulqdq $\select, %xmm4, %xmm3
	vinsertf128 $1, %xmm3, %ymm2, %ymm3

	vpclmulqdq $(\select | 0xee), %ymm1, %ymm0, %ymm4
	vpxor %ymm3, %ymm4, %ymm4
	vpclmulqdq $\select, right(%rip), %ymm0, %ymm5
	vpxor %ymm3, %ymm5, %ymm5
	vpor %ymm4, %ymm5, %ymm5

	vpclmulqdq $\select, %xmm1, %xmm0, %xmm1
	vpxor %ymm2, %ymm1, %ymm1
	vpclmulqdq $\select, right(%rip), %xmm0, %xmm4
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
	check_product 0, %r8b
	check_product 1, %r9b
	check_product 16, %r10b
	check_product 17, %r11b
	hlt
uml_corpus_text_end:
	.p2align 5
left:
	.quad 0x3141592653589793, 0x2384626433832795
	.quad 0x2718281828459045, 0x2353602874713526
	.byte 0
right:
	.quad 0x0123456789abcdef, 0xfedcba9876543210
	.quad 0x0f1e2d3c4b5a6978, 0x8796a5b4c3d2e1f0
