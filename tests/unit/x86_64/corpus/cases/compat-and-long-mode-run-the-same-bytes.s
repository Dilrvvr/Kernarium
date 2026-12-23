/* SPDX-License-Identifier: GPL-2.0-or-later */
/* The same bytes at the same addresses, run by 64-bit code and by
 * compatibility-mode code in turn, as a 32-bit program inside a 64-bit
 * process runs shared stubs: a translation made for one mode must never
 * serve the other. Each stub means something else in each mode, and is
 * called directly and through a register, repeatedly, from both.
 *
 * shared_add   REX.W ADD RAX in 64-bit code (2), DEC EAX and ADD EAX in
 *              32-bit code (1).
 * shared_load  a RIP-relative load in 64-bit code, the same disp32 as an
 *              absolute address in 32-bit code.
 * shared_swap  XCHG R8D, EAX in 64-bit code, INC ECX in 32-bit code.
 */
/* CONFIG
{
  "MemoryRegions": {"0x20000000": "0x12000"},
  "RegData": {
    "RAX": "0x0",
    "RBX": "0x0",
    "RCX": "0xc8",
    "RBP": "0x0",
    "RDI": "0x190",
    "RSI": "0xd48",
    "R8": "0x1",
    "R9": "0x11f3",
    "R12": "0x320",
    "R13": "0x57800",
    "R15": "0x0"
  }
}
*/
	.text
	.globl _start
	.code64
_start:
	movq $0x20001000, %rsp
	movl $0x11, 0x20000800
	movl $0x700, load_done+0x20000800
	movl $shared_add, %ebx
	movl $shared_load, %ebp
	movl $0x1000, %r8d
	xorl %r9d, %r9d
	xorl %r12d, %r12d
	xorl %r13d, %r13d
	movl $50, %r15d
	xorl %edi, %edi
	xorl %esi, %esi
	xorl %ecx, %ecx

round:
	movl $4, %r10d
1:	call shared_add
	addl %eax, %r12d
	call *%rbx
	addl %eax, %r12d
	call *%rbp
	addl %eax, %r13d
	movl %r10d, %eax
	call shared_swap
	addl %eax, %r9d
	decl %r10d
	jnz 1b

	movl $compat_round, 0x20000100
	movw $0x23, 0x20000104
	ljmp *0x20000100

	.code32
compat_round:
	movl $0x2b, %eax
	movl %eax, %ds
	movl $4, %edx
2:	call shared_add
	addl %eax, %edi
	call *%ebx
	addl %eax, %edi
	call *%ebp
	addl %eax, %esi
	call shared_swap
	decl %edx
	jnz 2b
	xorl %eax, %eax
	movl %eax, %ds
	ljmp $0x33, $long_resume

	.code64
long_resume:
	decl %r15d
	jnz round
	xorl %eax, %eax
	xorl %ebx, %ebx
	xorl %ebp, %ebp
	hlt

	.balign 64
shared_add:
	.byte 0x31, 0xc0			/* xor eax, eax */
	.byte 0x48, 0x05, 0x02, 0x00, 0x00, 0x00
	ret

	.balign 64
shared_load:
	.byte 0x8b, 0x05			/* mov eax, [disp32] */
	.long 0x20000800
load_done:
	ret

	.balign 64
shared_swap:
	.byte 0x41, 0x90
	ret
