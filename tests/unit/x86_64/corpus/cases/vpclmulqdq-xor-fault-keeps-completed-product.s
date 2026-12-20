/* SPDX-License-Identifier: GPL-2.0-or-later */
/* A memory XOR immediately following a register multiply faults with the
 * multiply retired, so the already-written product must be visible.
 */
/* CONFIG
{"ReadFault": "0x31000", "MemoryRegions": {"0x30000": "0x1000"},
 "RegData": {"RIP": "0x10080", "XMM0": ["0x6", "0x0", "0xf", "0x0"]}}
*/
	.text
	.globl _start
_start:
	vmovdqu .Lleft(%rip), %ymm0
	vmovdqu .Lright(%rip), %ymm1
	.org 0x7a, 0x90
	vpclmulqdq $0, %ymm1, %ymm0, %ymm0
	vpxor 0x30ff0, %ymm0, %ymm0
	hlt
uml_corpus_text_end:
	.p2align 5
.Lleft:
	.quad 2, 0x81, 3, 0x82
.Lright:
	.quad 3, 0x91, 5, 0x92
