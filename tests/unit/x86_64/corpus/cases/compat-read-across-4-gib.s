/* SPDX-License-Identifier: GPL-2.0-or-later */
/* A 32-bit program's read that runs past 4 GiB goes on at address zero,
 * which nothing maps, so it faults there with the registers as they were
 * (SDM vol. 1 3.3.5). */
/* CONFIG
{
  "MemoryRegions": {
    "0x20100000": "0x1000",
    "0xfffff000": "0x1000"
  },
  "ReadFault": "0x0",
  "RegData": {
    "RAX": "0x5a5a5a5a",
    "RIP": "0x10028"
  }
}
*/
	.text
	.globl _start
	.code64
_start:
	movl $compat, 0x20100f00
	movw $0x23, 0x20100f04
	ljmp *0x20100f00
	.code32
compat:
	movl $0x2b, %eax
	movl %eax, %ds
	movl $0x5a5a5a5a, %eax
	movl 0xfffffffe, %eax
	hlt
