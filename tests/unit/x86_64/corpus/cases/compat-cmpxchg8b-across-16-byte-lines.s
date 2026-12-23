/* SPDX-License-Identifier: GPL-2.0-or-later */
/* CMPXCHG8B in compatibility mode on operands that no single 8-byte store
 * covers: across a 16-byte line, across a 64-byte line, across a page (whose
 * effective address wraps at 4 GiB) and at an odd offset across a 16-byte
 * line, with an 8-aligned operand beside them.
 *
 * Each operand sees a swap, a failure of both halves, a failure of only the
 * low and only the high half, and a swap of the value the failures loaded;
 * the first also repeats two of them without LOCK. ZF starts at the other
 * value than the result and every other status flag starts set, so each must
 * be left as it was. Every attempt's EDX:EAX and status flags fold into a
 * hash per operand (R8-R12), the operands' final values are in R13-R15, RBX
 * and RCX, and the eight bytes on either side of each operand, which no
 * instruction may write, sum in RDX, RSI, RDI, RBP and RAX.
 */
/* CONFIG
{
  "MemoryRegions": {"0x20000000": "0x3000"},
  "RegData": {
    "R8": "0x51a34d2c80155553",
    "R9": "0xb6e30529ec73f704",
    "R10": "0xb6e585c1edd3ed04",
    "R11": "0xb6e405d9edb3eb04",
    "R12": "0xb6fa85b1ea139105",
    "R13": "0x8788898a13233343",
    "R14": "0x8587878812223342",
    "R15": "0x8588878812223442",
    "RBX": "0x8589878812223542",
    "RCX": "0x858a878812223642",
    "RDX": "0xb5d379982e4bf20f",
    "RSI": "0xb5d379982e4bf20f",
    "RDI": "0xb5d379982e4bf20f",
    "RBP": "0xb5d379982e4bf20f",
    "RAX": "0xb5d379982e4bf20f"
  }
}
*/
	/* One attempt: the status flags \preset, CMPXCHG8B, then EDX:EAX and the
	 * flags it leaves into the table's entry \slot. */
	.macro record slot
	pushfl
	popl %ebp
	movl %eax, 0x20002000+12*\slot
	movl %edx, 0x20002004+12*\slot
	andl $0x8d5, %ebp
	movl %ebp, 0x20002008+12*\slot
	.endm
	.macro attempt slot, preset, operand:vararg
	pushl $\preset
	popfl
	lock cmpxchg8b \operand
	record \slot
	.endm
	.macro attempt_unlocked slot, preset, operand:vararg
	pushl $\preset
	popfl
	cmpxchg8b \operand
	record \slot
	.endm

	.text
	.globl _start
	.code64
_start:
	cld
	movl $0x20000000, %edi
	movl $0x3000, %ecx
	movb $0x5a, %al
	rep stosb
	movq $0x20002800, %rsp
	movl $0x10203040, 0x2000010c
	movl $0x81828384, 0x20000110
	movl $0x10203140, 0x2000023c
	movl $0x81838384, 0x20000240
	movl $0x10203240, 0x20000ffc
	movl $0x81848384, 0x20001000
	movl $0x10203340, 0x20000320
	movl $0x81858384, 0x20000324
	movl $0x10203440, 0x20000409
	movl $0x81868384, 0x2000040d
	leaq compat_entry(%rip), %rax
	movl %eax, 0x20000040
	movw $0x23, 0x20000044
	ljmp *0x20000040

	.code32
compat_entry:
	movl $0x2b, %eax
	movl %eax, %ds
	movl %eax, %es
	/* A: 0x2000010c. */
	movl $0x2000010c, %esi
	movl $0x10203040, %eax
	movl $0x81828384, %edx
	movl $0x11213141, %ebx
	movl $0x83848586, %ecx
	attempt 0, 0x897, (%esi)
	movl $0xbbbbbbbb, %eax
	movl $0xaaaaaaaa, %edx
	movl $0xdead0000, %ebx
	movl $0xbeef0000, %ecx
	attempt 1, 0x8d7, (%esi)
	movl $0x83848587, %edx
	attempt 2, 0x8d7, (%esi)
	movl $0x11213140, %eax
	attempt 3, 0x8d7, (%esi)
	movl $0x12223242, %ebx
	movl $0x85868788, %ecx
	attempt 4, 0x897, (%esi)
	movl $0x00000000, %eax
	movl $0x00000000, %edx
	attempt_unlocked 5, 0x8d7, (%esi)
	movl $0x13233343, %ebx
	movl $0x8788898a, %ecx
	attempt_unlocked 6, 0x897, (%esi)
	/* B: 0x2000023c. */
	movl $0x10203140, %eax
	movl $0x81838384, %edx
	movl $0x11213241, %ebx
	movl $0x83858586, %ecx
	attempt 7, 0x897, 0x2000023c
	movl $0xbbbbbbbb, %eax
	movl $0xaaaaaaaa, %edx
	movl $0xdead0000, %ebx
	movl $0xbeef0000, %ecx
	attempt 8, 0x8d7, 0x2000023c
	movl $0x83858587, %edx
	attempt 9, 0x8d7, 0x2000023c
	movl $0x11213240, %eax
	attempt 10, 0x8d7, 0x2000023c
	movl $0x12223342, %ebx
	movl $0x85878788, %ecx
	attempt 11, 0x897, 0x2000023c
	/* C: 0x20000ffc. */
	movl $0xf0000000, %esi
	movl $0x30000ffc, %edi
	movl $0x10203240, %eax
	movl $0x81848384, %edx
	movl $0x11213341, %ebx
	movl $0x83868586, %ecx
	attempt 12, 0x897, (%esi,%edi)
	movl $0xbbbbbbbb, %eax
	movl $0xaaaaaaaa, %edx
	movl $0xdead0000, %ebx
	movl $0xbeef0000, %ecx
	attempt 13, 0x8d7, (%esi,%edi)
	movl $0x83868587, %edx
	attempt 14, 0x8d7, (%esi,%edi)
	movl $0x11213340, %eax
	attempt 15, 0x8d7, (%esi,%edi)
	movl $0x12223442, %ebx
	movl $0x85888788, %ecx
	attempt 16, 0x897, (%esi,%edi)
	/* D: 0x20000320. */
	movl $0x20000300, %esi
	movl $0x10203340, %eax
	movl $0x81858384, %edx
	movl $0x11213441, %ebx
	movl $0x83878586, %ecx
	attempt 17, 0x897, 0x20(%esi)
	movl $0xbbbbbbbb, %eax
	movl $0xaaaaaaaa, %edx
	movl $0xdead0000, %ebx
	movl $0xbeef0000, %ecx
	attempt 18, 0x8d7, 0x20(%esi)
	movl $0x83878587, %edx
	attempt 19, 0x8d7, 0x20(%esi)
	movl $0x11213440, %eax
	attempt 20, 0x8d7, 0x20(%esi)
	movl $0x12223542, %ebx
	movl $0x85898788, %ecx
	attempt 21, 0x897, 0x20(%esi)
	/* E: 0x20000409. */
	movl $0x20000400, %esi
	movl $0x10203440, %eax
	movl $0x81868384, %edx
	movl $0x11213541, %ebx
	movl $0x83888586, %ecx
	attempt 22, 0x897, 9(%esi)
	movl $0xbbbbbbbb, %eax
	movl $0xaaaaaaaa, %edx
	movl $0xdead0000, %ebx
	movl $0xbeef0000, %ecx
	attempt 23, 0x8d7, 9(%esi)
	movl $0x83888587, %edx
	attempt 24, 0x8d7, 9(%esi)
	movl $0x11213540, %eax
	attempt 25, 0x8d7, 9(%esi)
	movl $0x12223642, %ebx
	movl $0x858a8788, %ecx
	attempt 26, 0x897, 9(%esi)
	ljmp $0x33, $results

	.code64
results:
	xorl %r8d, %r8d
	rolq $13, %r8
	xorq 0x20002000, %r8
	rolq $13, %r8
	movl 0x20002008, %eax
	xorq %rax, %r8
	rolq $13, %r8
	xorq 0x2000200c, %r8
	rolq $13, %r8
	movl 0x20002014, %eax
	xorq %rax, %r8
	rolq $13, %r8
	xorq 0x20002018, %r8
	rolq $13, %r8
	movl 0x20002020, %eax
	xorq %rax, %r8
	rolq $13, %r8
	xorq 0x20002024, %r8
	rolq $13, %r8
	movl 0x2000202c, %eax
	xorq %rax, %r8
	rolq $13, %r8
	xorq 0x20002030, %r8
	rolq $13, %r8
	movl 0x20002038, %eax
	xorq %rax, %r8
	rolq $13, %r8
	xorq 0x2000203c, %r8
	rolq $13, %r8
	movl 0x20002044, %eax
	xorq %rax, %r8
	rolq $13, %r8
	xorq 0x20002048, %r8
	rolq $13, %r8
	movl 0x20002050, %eax
	xorq %rax, %r8
	xorl %r9d, %r9d
	rolq $13, %r9
	xorq 0x20002054, %r9
	rolq $13, %r9
	movl 0x2000205c, %eax
	xorq %rax, %r9
	rolq $13, %r9
	xorq 0x20002060, %r9
	rolq $13, %r9
	movl 0x20002068, %eax
	xorq %rax, %r9
	rolq $13, %r9
	xorq 0x2000206c, %r9
	rolq $13, %r9
	movl 0x20002074, %eax
	xorq %rax, %r9
	rolq $13, %r9
	xorq 0x20002078, %r9
	rolq $13, %r9
	movl 0x20002080, %eax
	xorq %rax, %r9
	rolq $13, %r9
	xorq 0x20002084, %r9
	rolq $13, %r9
	movl 0x2000208c, %eax
	xorq %rax, %r9
	xorl %r10d, %r10d
	rolq $13, %r10
	xorq 0x20002090, %r10
	rolq $13, %r10
	movl 0x20002098, %eax
	xorq %rax, %r10
	rolq $13, %r10
	xorq 0x2000209c, %r10
	rolq $13, %r10
	movl 0x200020a4, %eax
	xorq %rax, %r10
	rolq $13, %r10
	xorq 0x200020a8, %r10
	rolq $13, %r10
	movl 0x200020b0, %eax
	xorq %rax, %r10
	rolq $13, %r10
	xorq 0x200020b4, %r10
	rolq $13, %r10
	movl 0x200020bc, %eax
	xorq %rax, %r10
	rolq $13, %r10
	xorq 0x200020c0, %r10
	rolq $13, %r10
	movl 0x200020c8, %eax
	xorq %rax, %r10
	xorl %r11d, %r11d
	rolq $13, %r11
	xorq 0x200020cc, %r11
	rolq $13, %r11
	movl 0x200020d4, %eax
	xorq %rax, %r11
	rolq $13, %r11
	xorq 0x200020d8, %r11
	rolq $13, %r11
	movl 0x200020e0, %eax
	xorq %rax, %r11
	rolq $13, %r11
	xorq 0x200020e4, %r11
	rolq $13, %r11
	movl 0x200020ec, %eax
	xorq %rax, %r11
	rolq $13, %r11
	xorq 0x200020f0, %r11
	rolq $13, %r11
	movl 0x200020f8, %eax
	xorq %rax, %r11
	rolq $13, %r11
	xorq 0x200020fc, %r11
	rolq $13, %r11
	movl 0x20002104, %eax
	xorq %rax, %r11
	xorl %r12d, %r12d
	rolq $13, %r12
	xorq 0x20002108, %r12
	rolq $13, %r12
	movl 0x20002110, %eax
	xorq %rax, %r12
	rolq $13, %r12
	xorq 0x20002114, %r12
	rolq $13, %r12
	movl 0x2000211c, %eax
	xorq %rax, %r12
	rolq $13, %r12
	xorq 0x20002120, %r12
	rolq $13, %r12
	movl 0x20002128, %eax
	xorq %rax, %r12
	rolq $13, %r12
	xorq 0x2000212c, %r12
	rolq $13, %r12
	movl 0x20002134, %eax
	xorq %rax, %r12
	rolq $13, %r12
	xorq 0x20002138, %r12
	rolq $13, %r12
	movl 0x20002140, %eax
	xorq %rax, %r12
	movq 0x2000010c, %r13
	movq 0x2000023c, %r14
	movq 0x20000ffc, %r15
	movq 0x20000320, %rbx
	movq 0x20000409, %rcx
	movabsq $0x123456789abcdef, %rdx
	xorq 0x20000104, %rdx
	addq 0x20000114, %rdx
	movabsq $0x123456789abcdef, %rsi
	xorq 0x20000234, %rsi
	addq 0x20000244, %rsi
	movabsq $0x123456789abcdef, %rdi
	xorq 0x20000ff4, %rdi
	addq 0x20001004, %rdi
	movabsq $0x123456789abcdef, %rbp
	xorq 0x20000318, %rbp
	addq 0x20000328, %rbp
	movabsq $0x123456789abcdef, %rax
	xorq 0x20000401, %rax
	addq 0x20000411, %rax
	movq %rax, 0x20002400
	xorl %eax, %eax
	movl %eax, %ds
	movl %eax, %es
	movq 0x20002400, %rax
	hlt
