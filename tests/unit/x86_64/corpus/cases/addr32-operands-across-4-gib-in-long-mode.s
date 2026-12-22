/* SPDX-License-Identifier: GPL-2.0-or-later */
/* What a memory operand does when it crosses 4 GiB under 32-bit addressing
 * in long mode: run on past it, or wrap to offset 0 before FS's base is
 * added. Both places are mapped (SDM vol. 1 3.6; vol. 2 MASKMOVDQU,
 * VMASKMOV, VPMASKMOV, FXSAVE, XSAVE, FXRSTOR, FSTENV, VPGATHERDD,
 * CMPXCHG8B).
 *
 * XMM0-XMM11 hold, in pairs, the 16 bytes at offset 0 and at offset 4 GiB
 * after MASKMOVDQU from 0xfffffff4, VMASKMOVDQU from 0xfffffff8, VMASKMOVPS
 * of 16 bytes from 0xfffffff8 and of 32 from 0xfffffff0, VPMASKMOVQ and
 * VMOVDQU of 32 from 0xfffffff0. XMM12 and XMM13 are what VMASKMOVPS and
 * MOVDQU load from 0xfffffff8; XMM14 and XMM15 are offsets 0x90 and 4 GiB +
 * 0x90 after FXSAVE at 0xfffffff0. RAX-RDX hold offsets 0x200 and 4 GiB +
 * 0x200 after XSAVE at 0xffffffc0; RSI and RDI are XMM3 after FXRSTOR from
 * 0xfffffff0; RBP and R8 are a VPGATHERDD whose elements lie on both sides;
 * R9 is FNSTENV's status word at offset 0 and at 4 GiB after it from
 * 0xfffffffc; R10-R12 are CMPXCHG8B at 0xfffffffc and both halves it left.
 *
 * VMASKMOV, VPMASKMOV, VMOVDQU, MOVDQU and CMPXCHG8B run on. The second
 * quadword of MASKMOVDQU and VMASKMOVDQU and the fields of a state image
 * have addresses of their own, which wrap, and so does each element of a
 * gather.
 */
/* CONFIG
{
  "MemoryRegions": {"0x20000000": "0x3000", "0x11ffff000": "0x2000"},
  "RegData": {
    "RAX": "0xd7d6d5d4d3d2d1d0",
    "RBX": "0xdfdedddcdbdad9d8",
    "RCX": "0x0",
    "RDX": "0x0",
    "RSI": "0x6666666666666666",
    "RDI": "0x6666666666666666",
    "RBP": "0xe7e6e5e4e3e2e1e0",
    "R8": "0xfffefdfcfbfaf9f8",
    "R9": "0x3000",
    "R10": "0x3333333344444444",
    "R11": "0x1111111155555555",
    "R12": "0x22222222",
    "XMM0": ["0x0", "0x0"],
    "XMM1": ["0xbf000000", "0x0"],
    "XMM2": ["0xbfbebdbcbbbab9b8", "0x0"],
    "XMM3": ["0x0", "0x0"],
    "XMM4": ["0x0", "0x0"],
    "XMM5": ["0xbfbebdbcbbbab9b8", "0x0"],
    "XMM6": ["0x0", "0x0"],
    "XMM7": ["0xd7d6d5d4d3d2d1d0", "0xdfdedddcdbdad9d8"],
    "XMM8": ["0x0", "0x0"],
    "XMM9": ["0xd7d6d5d4d3d2d1d0", "0xdfdedddcdbdad9d8"],
    "XMM10": ["0x0", "0x0"],
    "XMM11": ["0xd7d6d5d4d3d2d1d0", "0xdfdedddcdbdad9d8"],
    "XMM12": ["0xe7e6e5e4e3e2e1e0", "0xefeeedecebeae9e8"],
    "XMM13": ["0xe7e6e5e4e3e2e1e0", "0xefeeedecebeae9e8"],
    "XMM14": ["0xb7b6b5b4b3b2b1b0", "0xbfbebdbcbbbab9b8"],
    "XMM15": ["0x0", "0x0"]
  }
}
*/
	.text
	.globl _start

	.macro snapshot offset, slot
	movdqu 0x20000000 + \offset, %xmm7
	movdqu %xmm7, 0x20002000 + 16 * \slot
	movdqu \offset(%r15), %xmm7
	movdqu %xmm7, 0x20002010 + 16 * \slot
	pxor %xmm7, %xmm7
	movdqu %xmm7, 0x20000000 + \offset
	movdqu %xmm7, \offset(%r15)
	.endm

	.macro clear address, bytes
	movabsq $\address, %rdi
	movl $\bytes / 8, %ecx
	xorl %eax, %eax
	rep stosq
	.endm

	.code64
_start:
	cld
	movl $0x20000000, %eax
	wrfsbase %rax
	movabsq $0x120000000, %r15
	/* XMM0 0xb0-0xbf, XMM3 0xd0-0xdf, XMM1 all ones, XMM2 bytes 0 and 15. */
	movabsq $0xb7b6b5b4b3b2b1b0, %rax
	movq %rax, 0x20002800
	movabsq $0xbfbebdbcbbbab9b8, %rax
	movq %rax, 0x20002808
	movabsq $0xd7d6d5d4d3d2d1d0, %rax
	movq %rax, 0x20002810
	movabsq $0xdfdedddcdbdad9d8, %rax
	movq %rax, 0x20002818
	movq $0x80, 0x20002820
	movabsq $0x8000000000000000, %rax
	movq %rax, 0x20002828
	movdqu 0x20002800, %xmm0
	movdqu 0x20002810, %xmm3
	movdqu 0x20002820, %xmm2
	vpcmpeqd %ymm1, %ymm1, %ymm1
	vinsertf128 $1, %xmm3, %ymm0, %ymm4

	movabsq $0xeeeeeeeefffffff4, %rdi
	.byte 0x64, 0x67, 0x66, 0x0f, 0xf7, 0xc2	/* maskmovdqu */
	snapshot 0, 0
	movabsq $0xeeeeeeeefffffff8, %rdi
	.byte 0x64, 0x67, 0xc5, 0xf9, 0xf7, 0xc1	/* vmaskmovdqu */
	snapshot 0, 2
	movl $0xfffffff8, %edi
	vmaskmovps %xmm0, %xmm1, %fs:(%edi)
	snapshot 0, 4
	movl $0xfffffff0, %edi
	vmaskmovps %ymm4, %ymm1, %fs:(%edi)
	snapshot 0, 6
	movl $0xfffffff0, %edi
	vpmaskmovq %ymm4, %ymm1, %fs:(%edi)
	snapshot 0, 8
	movl $0xfffffff0, %edi
	vmovdqu %ymm4, %fs:(%edi)
	snapshot 0, 10

	/* The loads: 0xfffffff8 holds 0xe0-0xe7, 4 GiB holds 0xe8-0xef and
	 * offset 0 holds 0xf8-0xff. */
	movabsq $0xe7e6e5e4e3e2e1e0, %rax
	movq %rax, -8(%r15)
	movabsq $0xefeeedecebeae9e8, %rax
	movq %rax, (%r15)
	movabsq $0xfffefdfcfbfaf9f8, %rax
	movq %rax, 0x20000000
	movl $0xfffffff8, %edi
	vmaskmovps %fs:(%edi), %xmm1, %xmm5
	movdqu %xmm5, 0x200020c0
	movdqu %fs:(%edi), %xmm5
	movdqu %xmm5, 0x200020d0
	/* The gather's elements are at 0xfffffff8, 0xfffffffc, 4 GiB and 4 GiB
	 * + 4, each address formed by itself. */
	movl $0xfffffff0, %ebx
	movabsq $0x0000000c00000008, %rax
	movq %rax, 0x20002830
	movabsq $0x0000001400000010, %rax
	movq %rax, 0x20002838
	movdqu 0x20002830, %xmm6
	vpcmpeqd %xmm7, %xmm7, %xmm7
	pxor %xmm5, %xmm5
	vpgatherdd %xmm7, %fs:(%ebx,%xmm6,1), %xmm5
	movdqu %xmm5, 0x20002110
	clear 0x20000000, 0x40
	clear 0x11fffffc0, 0x80

	movl $0xfffffff0, %edi
	fxsave %fs:(%edi)
	snapshot 0x90, 14
	clear 0x20000000, 0x300
	clear 0x11fffffc0, 0x340

	movl $0xffffffc0, %edi
	movl $7, %eax
	xorl %edx, %edx
	vinsertf128 $1, %xmm3, %ymm0, %ymm0
	xsave %fs:(%edi)
	movdqu 0x20000200, %xmm5
	movdqu %xmm5, 0x20002100
	movdqu 0x200(%r15), %xmm5
	movdqu %xmm5, 0x20002170
	clear 0x20000000, 0x300
	clear 0x11fffffc0, 0x340

	/* FXRSTOR's XMM3 is at offset 208 of its area: 0x55 past 4 GiB, 0x66
	 * at offset 0xc0. */
	fxsave 0x20002200
	movl $0x20002200, %esi
	leaq -16(%r15), %rdi
	movl $2, %ecx
	rep movsq
	movl $0x20002210, %esi
	movq %r15, %rdi
	movl $62, %ecx
	rep movsq
	movl $0x20002210, %esi
	movl $0x20000000, %edi
	movl $62, %ecx
	rep movsq
	movabsq $0x5555555555555555, %rax
	movq %rax, 0xc0(%r15)
	movq %rax, 0xc8(%r15)
	movabsq $0x6666666666666666, %rax
	movq %rax, 0x200000c0
	movq %rax, 0x200000c8
	movl $0xfffffff0, %edi
	fxrstor %fs:(%edi)
	movdqu %xmm3, 0x20002130
	clear 0x20000000, 0x300
	clear 0x11fffffc0, 0x340

	fninit
	fld1
	fld1
	movl $0xfffffffc, %edi
	fnstenv %fs:(%edi)
	movzwl 0x20000000, %eax
	movl %eax, 0x20002140
	movzwl (%r15), %eax
	movl %eax, 0x20002144
	fninit
	clear 0x20000000, 0x40
	clear 0x11fffffc0, 0x80

	movl $0x11111111, -4(%r15)
	movl $0x22222222, (%r15)
	movl $0x33333333, 0x20000000
	movl $0x11111111, %eax
	movl $0x22222222, %edx
	movl $0x44444444, %ebx
	movl $0x55555555, %ecx
	movl $0xfffffffc, %edi
	cmpxchg8b %fs:(%edi)
	movl %eax, 0x2000215c
	movl %edx, 0x20002160
	movl -4(%r15), %eax
	movl %eax, 0x20002150
	movl 0x20000000, %eax
	movl %eax, 0x20002154
	movl (%r15), %eax
	movl %eax, 0x20002158

	xorl %eax, %eax
	wrfsbase %rax
	movdqu 0x20002000, %xmm0
	movdqu 0x20002010, %xmm1
	movdqu 0x20002020, %xmm2
	movdqu 0x20002030, %xmm3
	movdqu 0x20002040, %xmm4
	movdqu 0x20002050, %xmm5
	movdqu 0x20002060, %xmm6
	movdqu 0x20002070, %xmm7
	movdqu 0x20002080, %xmm8
	movdqu 0x20002090, %xmm9
	movdqu 0x200020a0, %xmm10
	movdqu 0x200020b0, %xmm11
	movdqu 0x200020c0, %xmm12
	movdqu 0x200020d0, %xmm13
	movdqu 0x200020e0, %xmm14
	movdqu 0x200020f0, %xmm15
	movq 0x20002100, %rax
	movq 0x20002108, %rbx
	movq 0x20002170, %rcx
	movq 0x20002178, %rdx
	movq 0x20002130, %rsi
	movq 0x20002138, %rdi
	movq 0x20002110, %rbp
	movq 0x20002118, %r8
	movq 0x20002140, %r9
	movq 0x20002150, %r10
	movq 0x20002158, %r11
	movq 0x20002160, %r12
	hlt
