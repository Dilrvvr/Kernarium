/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Put the standard 832-byte x87/SSE/AVX save area up against an unmapped
 * page. Request bits 0-2, make all three components non-initial, and check
 * the xstate bitmap, untouched XCOMP_BV and the last YMM high lane. Read
 * the x87 payload separately from its metadata (which includes FIP).
 */
/* CONFIG
{
  "MemoryRegions": {"0x20000000": "0x1000"},
  "RegData": {
    "R8": "7", "R9": "0", "R10": "0x8000000000000000",
    "R11": "0x0123456789abcdef", "R12": "0x8796a5b4c3d2e1f0",
    "R13": "0x12345678"
  }
}
*/
	.text
	.globl _start
_start:
	movl $0x20000cc0, %r14d
	movl $0x20000cb8, %r15d
	movq $0x12345678, (%r15)
	fld1
	vmovdqu vector(%rip), %ymm15
	movl $7, %eax
	xorl %edx, %edx
	xsaveopt (%r14)
	movq 512(%r14), %r8
	movq 520(%r14), %r9
	movq 32(%r14), %r10
	movq 400(%r14), %r11
	movq 824(%r14), %r12
	movq (%r15), %r13
	hlt
uml_corpus_text_end:
	.p2align 5
vector:
	.quad 0x0123456789abcdef, 0xfedcba9876543210
	.quad 0x0f1e2d3c4b5a6978, 0x8796a5b4c3d2e1f0
