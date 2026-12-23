/* SPDX-License-Identifier: GPL-2.0-or-later */
/* 16-bit addressing in compatibility mode (address-size prefix): every
 * ModR/M form of mod 00, 01 and 10, the base, index and displacement summing
 * past 64 KiB and truncating, the disp16 form of mod 00, a 16-bit
 * destination, and LOOP, LOOPE, LOOPNE and JCXZ counting in CX alone. No
 * form reads memory, so a native run can check every value.
 *
 * R8-R15 and RAX-RDX hold the 24 r32 LEA results, two to a register in the
 * order of the code; RSI and RDI the four r16 ones; RBP and RSP the loops.
 */
/* CONFIG
{
  "MemoryRegions": {"0x20000000": "0x1000"},
  "RegData": {
    "R8": "0xeff000001345",
    "R9": "0x8ff00000b345",
    "R10": "0xfff000002345",
    "R11": "0xf0000000fedc",
    "R12": "0xef80000012d5",
    "R13": "0x8f800000b2d5",
    "R14": "0xff80000022d5",
    "R15": "0xef9000008f90",
    "RAX": "0x6ff100009346",
    "RBX": "0xff100003346",
    "RCX": "0x7ff10000a346",
    "RDX": "0x700100001001",
    "RSI": "0x55556ff1555512d5",
    "RDI": "0x55558ff05555fedc",
    "RBP": "0x2000103010000",
    "RSP": "0x303000205030000"
  }
}
*/
	.text
	.globl _start
	.code64
_start:
	movl $compat_entry, 0x20000100
	movw $0x23, 0x20000104
	ljmp *0x20000100

	.code32
compat_entry:
	movl $0x2b, %eax
	movl %eax, %ds
	movl $0xaaaaf000, %ebx
	movl $0xbbbb9000, %ebp
	movl $0xcccc2345, %esi
	movl $0xddddfff0, %edi
	.byte 0x67, 0x8d, 0x00	/* lea eax, [bx+si] */
	movl %eax, 0x20000400
	.byte 0x67, 0x8d, 0x01	/* lea eax, [bx+di] */
	movl %eax, 0x20000404
	.byte 0x67, 0x8d, 0x02	/* lea eax, [bp+si] */
	movl %eax, 0x20000408
	.byte 0x67, 0x8d, 0x03	/* lea eax, [bp+di] */
	movl %eax, 0x2000040c
	.byte 0x67, 0x8d, 0x04	/* lea eax, [si] */
	movl %eax, 0x20000410
	.byte 0x67, 0x8d, 0x05	/* lea eax, [di] */
	movl %eax, 0x20000414
	.byte 0x67, 0x8d, 0x06, 0xdc, 0xfe	/* lea eax, [0xfedc] */
	movl %eax, 0x20000418
	.byte 0x67, 0x8d, 0x07	/* lea eax, [bx] */
	movl %eax, 0x2000041c
	.byte 0x67, 0x8d, 0x40, 0x90	/* lea eax, [bx+si-0x70] */
	movl %eax, 0x20000420
	.byte 0x67, 0x8d, 0x41, 0x90	/* lea eax, [bx+di-0x70] */
	movl %eax, 0x20000424
	.byte 0x67, 0x8d, 0x42, 0x90	/* lea eax, [bp+si-0x70] */
	movl %eax, 0x20000428
	.byte 0x67, 0x8d, 0x43, 0x90	/* lea eax, [bp+di-0x70] */
	movl %eax, 0x2000042c
	.byte 0x67, 0x8d, 0x44, 0x90	/* lea eax, [si-0x70] */
	movl %eax, 0x20000430
	.byte 0x67, 0x8d, 0x45, 0x90	/* lea eax, [di-0x70] */
	movl %eax, 0x20000434
	.byte 0x67, 0x8d, 0x46, 0x90	/* lea eax, [bp-0x70] */
	movl %eax, 0x20000438
	.byte 0x67, 0x8d, 0x47, 0x90	/* lea eax, [bx-0x70] */
	movl %eax, 0x2000043c
	.byte 0x67, 0x8d, 0x80, 0x01, 0x80	/* lea eax, [bx+si+0x8001] */
	movl %eax, 0x20000440
	.byte 0x67, 0x8d, 0x81, 0x01, 0x80	/* lea eax, [bx+di+0x8001] */
	movl %eax, 0x20000444
	.byte 0x67, 0x8d, 0x82, 0x01, 0x80	/* lea eax, [bp+si+0x8001] */
	movl %eax, 0x20000448
	.byte 0x67, 0x8d, 0x83, 0x01, 0x80	/* lea eax, [bp+di+0x8001] */
	movl %eax, 0x2000044c
	.byte 0x67, 0x8d, 0x84, 0x01, 0x80	/* lea eax, [si+0x8001] */
	movl %eax, 0x20000450
	.byte 0x67, 0x8d, 0x85, 0x01, 0x80	/* lea eax, [di+0x8001] */
	movl %eax, 0x20000454
	.byte 0x67, 0x8d, 0x86, 0x01, 0x80	/* lea eax, [bp+0x8001] */
	movl %eax, 0x20000458
	.byte 0x67, 0x8d, 0x87, 0x01, 0x80	/* lea eax, [bx+0x8001] */
	movl %eax, 0x2000045c
	movl $0x55550000, %eax
	.byte 0x66, 0x67, 0x8d, 0x40, 0x90	/* lea ax, [bx+si-0x70] */
	movl %eax, 0x20000460
	movl $0x55550000, %eax
	.byte 0x66, 0x67, 0x8d, 0x81, 0x01, 0x80	/* lea ax, [bx+di+0x8001] */
	movl %eax, 0x20000464
	movl $0x55550000, %eax
	.byte 0x66, 0x67, 0x8d, 0x06, 0xdc, 0xfe	/* lea ax, [0xfedc] */
	movl %eax, 0x20000468
	movl $0x55550000, %eax
	.byte 0x66, 0x67, 0x8d, 0x03	/* lea ax, [bp+di] */
	movl %eax, 0x2000046c
	movl $0x00010003, %ecx
	xorl %eax, %eax
1:	incl %eax
	.byte 0x67, 0xe2	/* loop, CX */
	.byte 1b - . - 1
	shll $24, %eax
	orl %ecx, %eax
	movl %eax, 0x20000470
	movl $0x00020000, %ecx
	movl $1, %eax
	.byte 0x67, 0xe3	/* jcxz, CX 0 */
	.byte 1f - . - 1
	movl $2, %eax
1:	movl %eax, %ebx
	movl $0x00010001, %ecx
	movl $1, %eax
	.byte 0x67, 0xe3	/* jcxz, CX 1 */
	.byte 1f - . - 1
	movl $2, %eax
1:	shll $16, %eax
	orl %ebx, %eax
	movl %eax, 0x20000474
	movl $0x00030005, %ecx
	xorl %eax, %eax
	xorl %edx, %edx
1:	incl %eax
	testl %edx, %edx	/* ZF set */
	.byte 0x67, 0xe1	/* loope, CX */
	.byte 1b - . - 1
	shll $24, %eax
	orl %ecx, %eax
	movl %eax, 0x20000478
	movl $0x00030005, %ecx
	xorl %eax, %eax
1:	incl %eax
	cmpl $3, %eax	/* LOOPNE stops when ZF sets */
	.byte 0x67, 0xe0	/* loopne, CX */
	.byte 1b - . - 1
	shll $24, %eax
	orl %ecx, %eax
	movl %eax, 0x2000047c
	xorl %eax, %eax
	movl %eax, %ds
	ljmp $0x33, $finish

	.code64
finish:
	movq 0x20000400, %r8
	movq 0x20000408, %r9
	movq 0x20000410, %r10
	movq 0x20000418, %r11
	movq 0x20000420, %r12
	movq 0x20000428, %r13
	movq 0x20000430, %r14
	movq 0x20000438, %r15
	movq 0x20000440, %rax
	movq 0x20000448, %rbx
	movq 0x20000450, %rcx
	movq 0x20000458, %rdx
	movq 0x20000460, %rsi
	movq 0x20000468, %rdi
	movq 0x20000470, %rbp
	movq 0x20000478, %rsp
	hlt
