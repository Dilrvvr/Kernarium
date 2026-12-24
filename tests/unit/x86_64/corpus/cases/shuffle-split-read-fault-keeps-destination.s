/* SPDX-License-Identifier: GPL-2.0-or-later */
/* A 256-bit VPSHUFD whose memory operand runs from a mapped page onto an
 * unmapped one faults on the first unmapped byte and leaves its destination as
 * it was. */
/* CONFIG
{
  "MemoryRegions": {"0x20000000": "0x1000"},
  "ReadFault": "0x20001000",
  "RegData": {
    "RIP": "0x10044",
    "XMM5": ["0x1111111111111111", "0x2222222222222222",
             "0x3333333333333333", "0x4444444444444444"]
  }
}
*/
	.text
	.globl _start
_start:
	movq $0x20001000, %rsi
	movabsq $0x1111111111111111, %rax
	movq %rax, -32(%rsi)
	movabsq $0x2222222222222222, %rax
	movq %rax, -24(%rsi)
	movabsq $0x3333333333333333, %rax
	movq %rax, -16(%rsi)
	movabsq $0x4444444444444444, %rax
	movq %rax, -8(%rsi)
	vmovdqu -32(%rsi), %ymm5
	vpshufd $0x1b, -16(%rsi), %ymm5
	hlt
