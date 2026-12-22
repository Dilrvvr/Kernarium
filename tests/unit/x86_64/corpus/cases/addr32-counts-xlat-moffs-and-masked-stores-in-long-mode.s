/* SPDX-License-Identifier: GPL-2.0-or-later */
/* The address-size prefix in long mode on the other implicit counter and
 * addresses: LOOP, LOOPE, LOOPNE and JECXZ count in ECX, XLAT forms
 * (EBX + AL) at 32 bits before the segment's base, the moffs forms take a
 * 32-bit offset, and MASKMOVQ, MASKMOVDQU and VMASKMOVDQU store through
 * DS:EDI. Each starts with ones in the upper halves (SDM vol. 1 3.4.1.1 and
 * 3.6; vol. 2 LOOP, Jcc, XLAT, MOV, MASKMOVDQU, MASKMOVQ). MASKMOVDQU's
 * second quadword takes an address of its own, which wraps before FS's base;
 * MASKMOVQ's bytes run on past 4 GiB.
 *
 * Results in register order: XLAT's RAX, then through FS with the sum past
 * 4 GiB; LOOP's iterations and RCX; RCX after LOOPNE and LOOPE, which leave
 * with a count; JECXZ taken and RCX; the moffs loads of 32 and 64 bits and
 * the store; MASKMOVDQU's two quadwords, MASKMOVQ's, VMASKMOVDQU's high one
 * and RDI after it. XMM4-XMM6 hold 16 bytes at FS's base, below 4 GiB past
 * it and past that.
 */
/* CONFIG
{
  "MemoryRegions": {"0x20000000": "0x3000", "0x11ffff000": "0x2000"},
  "RegData": {
    "R8": "0x5555555555555508",
    "R9": "0x660000000000000c",
    "R10": "0x3",
    "R11": "0x0",
    "R12": "0x4",
    "R13": "0x4",
    "R14": "0x1",
    "R15": "0x1111111100000000",
    "RAX": "0x8070605",
    "RBX": "0x100f0e0d0c0b0a09",
    "RCX": "0xc0b0a09",
    "RDX": "0x60000000001",
    "RSI": "0x1000000000000000",
    "RDI": "0x30200",
    "RBP": "0xa09",
    "RSP": "0xeeeeeeee20002020",
    "XMM4": ["0x1007060504030201", "0x100f0e0d0c0b0a09"],
    "XMM5": ["0x0", "0x0000060900000001"],
    "XMM6": ["0x10000000", "0x0"]
  }
}
*/
	.text
	.globl _start
	.code64
_start:
	movq $0x20002800, %rsp
	movabsq $0x0807060504030201, %rax
	movq %rax, 0x20000000
	movabsq $0x100f0e0d0c0b0a09, %rax
	movq %rax, 0x20000008

	movabsq $0xaaaaaaaa20000000, %rbx
	movabsq $0x5555555555555507, %rax
	.byte 0x67, 0xd7
	movq %rax, 0x20002900

	movl $0x20000000, %eax
	wrfsbase %rax
	movabsq $0xbbbbbbbbfffffff0, %rbx
	movabsq $0x660000000000001b, %rax
	.byte 0x64, 0x67, 0xd7
	movq %rax, 0x20002908
	xorl %eax, %eax
	wrfsbase %rax

	movabsq $0xcccccccc00000003, %rcx
	xorl %r8d, %r8d
loop_top:
	addl $1, %r8d
	.byte 0x67, 0xe2
	.byte loop_top - (. + 1)
	movq %r8, 0x20002910
	movq %rcx, 0x20002918

	movabsq $0xdddddddd00000005, %rcx
	cmpl %eax, %eax
	.byte 0x67, 0xe0, 0x00
	movq %rcx, 0x20002920
	movabsq $0xeeeeeeee00000005, %rcx
	orl $1, %eax
	.byte 0x67, 0xe1, 0x00
	movq %rcx, 0x20002928

	movabsq $0x1111111100000000, %rcx
	movl $1, %r9d
	.byte 0x67, 0xe3
	.byte jecxz_taken - (. + 1)
	xorl %r9d, %r9d
jecxz_taken:
	movq %r9, 0x20002930
	movq %rcx, 0x20002938

	movq $-1, %rax
	.byte 0x67, 0xa1
	.long 0x20000004
	movq %rax, 0x20002940
	.byte 0x67, 0x48, 0xa1
	.long 0x20000008
	movq %rax, 0x20002948
	.byte 0x67, 0xa3
	.long 0x20000020
	movl 0x20000020, %eax
	movq %rax, 0x20002950

	/* Data 1-16; the mask selects bytes 0, 5 and 15, then 1 and 2, then 8
	 * and 9. */
	movdqu 0x20000000, %xmm0
	movabsq $0x0000800000000080, %rax
	movq %rax, 0x20000030
	movabsq $0x8000000000000000, %rax
	movq %rax, 0x20000038
	movdqu 0x20000030, %xmm1
	movabsq $0xeeeeeeee20002000, %rdi
	.byte 0x67, 0x66, 0x0f, 0xf7, 0xc1
	movq 0x20000000, %mm0
	movq $0x808000, %rax
	movq %rax, %mm1
	movabsq $0xeeeeeeee20002010, %rdi
	.byte 0x67, 0x0f, 0xf7, 0xc1
	emms
	movq $0, 0x20000030
	movq $0x8080, 0x20000038
	movdqu 0x20000030, %xmm3
	movabsq $0xeeeeeeee20002020, %rdi
	.byte 0x67, 0xc5, 0xf9, 0xf7, 0xc3
	movq %rdi, %rsp

	/* From 0xfffffff8, byte 15 lands at offset 7; MASKMOVQ's byte 7 from
	 * 0xfffffffc runs on to 4 GiB + 3. */
	movl $0x20000000, %eax
	wrfsbase %rax
	movabsq $0xeeeeeeeefffffff8, %rdi
	.byte 0x64, 0x67, 0x66, 0x0f, 0xf7, 0xc1
	movq 0x20000008, %mm0
	movabsq $0x8000000000000080, %rax
	movq %rax, %mm1
	movabsq $0xeeeeeeeefffffffc, %rdi
	.byte 0x64, 0x67, 0x0f, 0xf7, 0xc1
	emms
	xorl %eax, %eax
	wrfsbase %rax
	movdqu 0x20000000, %xmm4
	movabsq $0x11ffffff0, %rax
	movdqu (%rax), %xmm5
	movabsq $0x120000000, %rax
	movdqu (%rax), %xmm6

	movq 0x20002900, %r8
	movq 0x20002908, %r9
	movq 0x20002910, %r10
	movq 0x20002918, %r11
	movq 0x20002920, %r12
	movq 0x20002928, %r13
	movq 0x20002930, %r14
	movq 0x20002938, %r15
	movq 0x20002940, %rax
	movq 0x20002948, %rbx
	movq 0x20002950, %rcx
	movq 0x20002000, %rdx
	movq 0x20002008, %rsi
	movq 0x20002028, %rbp
	movq 0x20002010, %rdi
	hlt
