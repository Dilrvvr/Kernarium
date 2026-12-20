/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Compare each VAES round with independent legacy AES rounds per lane.
 * Exercise destination aliases, distinct destinations and a memory key.
 * The VEX.128 result includes the cleared upper lane in the comparison.
 */
/* CONFIG
{"RegData": {"R8": "1", "R9": "1", "R10": "1", "R11": "1"}}
*/
	.macro expected legacy, key
	movdqu .Lstate(%rip), %xmm5
	movdqu .Lstate+16(%rip), %xmm6
	movdqu \key(%rip), %xmm7
	\legacy %xmm7, %xmm5
	movdqu \key+16(%rip), %xmm7
	\legacy %xmm7, %xmm6
	vinsertf128 $1, %xmm6, %ymm5, %ymm6
	.endm

	.macro mismatch dst
	vpxor %ymm6, \dst, %ymm7
	vpor %ymm7, %ymm15, %ymm15
	.endm

	.macro check_round vex, legacy, answer
	vpxor %ymm15, %ymm15, %ymm15
	expected \legacy, .Lkey

	vmovdqu .Lstate(%rip), %ymm0
	vmovdqu .Lkey(%rip), %ymm1
	\vex %ymm1, %ymm0, %ymm0
	mismatch %ymm0

	vmovdqu .Lstate(%rip), %ymm0
	\vex %ymm1, %ymm0, %ymm1
	mismatch %ymm1

	\vex .Lkey(%rip), %ymm0, %ymm2
	mismatch %ymm2

	vmovdqu .Lkey(%rip), %ymm1
	\vex %xmm1, %xmm0, %xmm1
	vmovdqa %xmm6, %xmm6
	mismatch %ymm1

	expected \legacy, .Lstate
	\vex %ymm0, %ymm0, %ymm0
	mismatch %ymm0

	vptest %ymm15, %ymm15
	setz \answer
	.endm

	.text
	.globl _start
_start:
	check_round vaesenc, aesenc, %r8b
	check_round vaesenclast, aesenclast, %r9b
	check_round vaesdec, aesdec, %r10b
	check_round vaesdeclast, aesdeclast, %r11b
	hlt
uml_corpus_text_end:
	.p2align 5
.Lstate:
	.quad 0xbd547a65bf703aed, 0xc5c71756cb26fb7d
	.quad 0x44e4913d2655d981, 0xf4607db57978bdd3
.Lkey:
	.quad 0xf21337878b221e55, 0x3b6eb136f57caacb
	.quad 0x2313bea428592356, 0x1fb1c8978cb463c5
