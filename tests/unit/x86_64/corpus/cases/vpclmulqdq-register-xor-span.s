/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Compare register-only VPCLMULQDQ/XOR spans with two legacy lanes.
 * The XOR may overwrite the input, just reuse it, or read it twice.
 */
/* CONFIG
{"RegData": {"R8": "1", "R9": "1", "R10": "1", "R11": "1"}}
*/
	.macro check_span sel, answer
	movdqu .Lleft(%rip), %xmm5
	movdqu .Lright(%rip), %xmm7
	pclmulqdq $\sel, %xmm7, %xmm5
	movdqu .Lleft+16(%rip), %xmm6
	movdqu .Lright+16(%rip), %xmm7
	pclmulqdq $\sel, %xmm7, %xmm6
	vinsertf128 $1, %xmm6, %ymm5, %ymm4
	pxor .Lright(%rip), %xmm5
	pxor %xmm7, %xmm6
	vinsertf128 $1, %xmm6, %ymm5, %ymm5

	vmovdqu .Lleft(%rip), %ymm0
	vmovdqu .Lright(%rip), %ymm1
	vpclmulqdq $(\sel | 0xee), %ymm1, %ymm0, %ymm0
	vpxor %ymm1, %ymm0, %ymm0
	vpxor %ymm5, %ymm0, %ymm15

	vmovdqu .Lleft(%rip), %ymm0
	vpclmulqdq $\sel, %ymm1, %ymm0, %ymm2
	vxorps %ymm2, %ymm1, %ymm3
	vpxor %ymm5, %ymm3, %ymm3
	vpor %ymm3, %ymm15, %ymm15
	vpxor %ymm4, %ymm2, %ymm3
	vpor %ymm3, %ymm15, %ymm15

	/* Both XOR inputs are original multiply inputs. */
	vpxor %ymm1, %ymm0, %ymm8
	vpclmulqdq $\sel, %ymm1, %ymm0, %ymm2
	vxorpd %ymm1, %ymm0, %ymm3
	vpxor %ymm8, %ymm3, %ymm3
	vpor %ymm3, %ymm15, %ymm15

	vmovdqu .Lleft(%rip), %ymm0
	vpclmulqdq $\sel, %ymm1, %ymm0, %ymm1
	vpxor .Lright(%rip), %ymm1, %ymm2
	vpxor %ymm5, %ymm2, %ymm2
	vpor %ymm2, %ymm15, %ymm15

	vmovdqu .Lright(%rip), %ymm1
	vpclmulqdq $\sel, %ymm1, %ymm0, %ymm2
	vpxor %ymm2, %ymm2, %ymm2
	vpor %ymm2, %ymm15, %ymm15

	vptest %ymm15, %ymm15
	setz \answer
	.endm

	.text
	.globl _start
_start:
	check_span 0, %r8b
	check_span 1, %r9b
	check_span 16, %r10b
	check_span 17, %r11b
	hlt
uml_corpus_text_end:
	.p2align 5
.Lleft:
	.quad 0x3141592653589793, 0x2384626433832795
	.quad 0x2718281828459045, 0x2353602874713526
.Lright:
	.quad 0x0123456789abcdef, 0xfedcba9876543210
	.quad 0x0f1e2d3c4b5a6978, 0x8796a5b4c3d2e1f0
