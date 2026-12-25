/* SPDX-License-Identifier: GPL-2.0-or-later */
/* The low half is readable while the high half faults. The destination
 * must still hold both of its old lanes at the faulting instruction.
 */
/* CONFIG
{"ReadFault": "0x31000", "MemoryRegions": {"0x30000": "0x1000"},
 "RegData": {"RIP": "0x10080", "XMM0": ["0x11", "0x22", "0x33", "0x44"]}}
*/
	.text
	.globl _start
_start:
	vmovdqu .Lsentinel(%rip), %ymm0
	vmovdqu .Lsource(%rip), %ymm1
	.org 0x80, 0x90
	vpclmulqdq $0x11, 0x30ff0, %ymm1, %ymm0
	hlt
uml_corpus_text_end:
	.p2align 5
.Lsentinel:
	.quad 0x11, 0x22, 0x33, 0x44
.Lsource:
	.quad 0x51, 0x62, 0x73, 0x84
