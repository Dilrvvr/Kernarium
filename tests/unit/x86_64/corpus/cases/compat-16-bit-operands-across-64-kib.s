/* SPDX-License-Identifier: GPL-2.0-or-later */
/* What a memory operand does when it crosses 64 KiB under 16-bit addressing
 * in compatibility mode: run on past it, or wrap to offset 0. Every operand
 * is FS-relative, FS's base at the data, so both places are memory (SDM
 * vol. 1 3.6; vol. 2 MASKMOVDQU, VMASKMOV, VPMASKMOV, FXSAVE, XSAVE,
 * FXRSTOR, FSTENV, LES, CMPXCHG8B).
 *
 * XMM0-XMM11 hold, in pairs, the 16 bytes at offset 0 and at offset 64 KiB
 * after MASKMOVDQU from 0xfff4, VMASKMOVDQU from 0xfff8, VMASKMOVPS of 16
 * bytes from 0xfff8 and of 32 from 0xfff0, VPMASKMOVQ and VMOVDQU of 32 from
 * 0xfff0. XMM12 and XMM13 are what VMASKMOVPS and MOVDQU load from 0xfff8;
 * XMM14 and XMM15 are offsets 0x90 and 64 KiB + 0x90 after FXSAVE at 0xfff0.
 * RAX-RDX hold offsets 0x200 and 64 KiB + 0x200 after XSAVE at 0xffc0; RSI
 * and RDI are XMM3 after FXRSTOR from 0xfff0; RBP is FNSTENV's status word at
 * offset 0 and at 64 KiB after it from 0xfffc; R8 is LES from 0xfffc and the
 * selector it loaded; R9-R11 are CMPXCHG8B at 0xfffc and both halves it left.
 *
 * VMASKMOV, VPMASKMOV, VMOVDQU, MOVDQU and CMPXCHG8B run on. The second
 * quadword of MASKMOVDQU and VMASKMOVDQU, the fields of a state image and,
 * in 16-bit code, a far pointer's selector have addresses of their own,
 * which wrap.
 */
/* CONFIG
{
  "MemoryRegions": {"0x20000000": "0x13000"},
  "RegData": {
    "RAX": "0xd7d6d5d4d3d2d1d0",
    "RBX": "0xdfdedddcdbdad9d8",
    "RCX": "0x0",
    "RDX": "0x0",
    "RSI": "0x6666666666666666",
    "RDI": "0x6666666666666666",
    "RBP": "0x3000",
    "R8": "0x2311223344",
    "R9": "0x3333333344444444",
    "R10": "0x1111111155555555",
    "R11": "0x22222222",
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
	movdqu %xmm7, 0x20011000 + 16 * \slot
	movdqu 0x20010000 + \offset, %xmm7
	movdqu %xmm7, 0x20011010 + 16 * \slot
	pxor %xmm7, %xmm7
	movdqu %xmm7, 0x20000000 + \offset
	movdqu %xmm7, 0x20010000 + \offset
	.endm

	.macro clear address, bytes
	movl $\address, %edi
	movl $\bytes / 4, %ecx
	xorl %eax, %eax
	rep stosl
	.endm

	.code64
_start:
	movl $0x2b, %eax
	movl %eax, %fs
	movl $0x20000000, %eax
	wrfsbase %rax
	movl $compat_entry, 0x20012000
	movw $0x23, 0x20012004
	ljmp *0x20012000

	.code32
compat_entry:
	movl $0x2b, %eax
	movl %eax, %ds
	movl %eax, %es
	movl $0x20012800, %esp
	cld
	/* XMM0 0xb0-0xbf, XMM3 0xd0-0xdf, XMM1 all ones, XMM2 bytes 0 and 15. */
	movl $0xb3b2b1b0, 0x20012100
	movl $0xb7b6b5b4, 0x20012104
	movl $0xbbbab9b8, 0x20012108
	movl $0xbfbebdbc, 0x2001210c
	movl $0xd3d2d1d0, 0x20012110
	movl $0xd7d6d5d4, 0x20012114
	movl $0xdbdad9d8, 0x20012118
	movl $0xdfdedddc, 0x2001211c
	movl $0x80, 0x20012120
	movl $0x80000000, 0x2001212c
	movdqu 0x20012100, %xmm0
	movdqu 0x20012110, %xmm3
	movdqu 0x20012120, %xmm2
	vpcmpeqd %ymm1, %ymm1, %ymm1
	vinsertf128 $1, %xmm3, %ymm0, %ymm4

	movl $0x6666fff4, %edi
	.byte 0x64, 0x67, 0x66, 0x0f, 0xf7, 0xc2	/* maskmovdqu */
	snapshot 0, 0
	movl $0x6666fff8, %edi
	.byte 0x64, 0x67, 0xc5, 0xf9, 0xf7, 0xc1	/* vmaskmovdqu */
	snapshot 0, 2
	movl $0x6666fff8, %edi
	vmaskmovps %xmm0, %xmm1, %fs:(%di)
	snapshot 0, 4
	movl $0x6666fff0, %edi
	vmaskmovps %ymm4, %ymm1, %fs:(%di)
	snapshot 0, 6
	snapshot 16, 14
	movl $0x6666fff0, %edi
	vpmaskmovq %ymm4, %ymm1, %fs:(%di)
	snapshot 0, 8
	snapshot 16, 14
	movl $0x6666fff0, %edi
	vmovdqu %ymm4, %fs:(%di)
	snapshot 0, 10
	snapshot 16, 14

	/* The loads: 0xfff8 holds 0xe0-0xe7, 64 KiB holds 0xe8-0xef and
	 * offset 0 holds 0xf8-0xff. */
	movl $0xe3e2e1e0, 0x2000fff8
	movl $0xe7e6e5e4, 0x2000fffc
	movl $0xebeae9e8, 0x20010000
	movl $0xefeeedec, 0x20010004
	movl $0xfbfaf9f8, 0x20000000
	movl $0xfffefdfc, 0x20000004
	movl $0x6666fff8, %edi
	vmaskmovps %fs:(%di), %xmm1, %xmm5
	movdqu %xmm5, 0x200110c0
	movdqu %fs:(%di), %xmm5
	movdqu %xmm5, 0x200110d0
	clear 0x20000000, 0x40
	clear 0x20010000, 0x40

	movl $0x6666fff0, %edi
	fxsave %fs:(%di)
	snapshot 0x90, 14
	clear 0x20000000, 0x300
	clear 0x20010000, 0x300

	movl $0x6666ffc0, %edi
	movl $7, %eax
	xorl %edx, %edx
	vinsertf128 $1, %xmm3, %ymm0, %ymm0
	xsave %fs:(%di)
	movdqu 0x20000200, %xmm5
	movdqu %xmm5, 0x20011100
	movdqu 0x20010200, %xmm5
	movdqu %xmm5, 0x20011110
	clear 0x20000000, 0x300
	clear 0x20010000, 0x300

	/* FXRSTOR's XMM3 is at offset 208 of its area: 0x55 past 64 KiB, 0x66
	 * at offset 0xc0. */
	fxsave 0x20012200
	movl $0x20012200, %esi
	movl $0x2000fff0, %edi
	movl $4, %ecx
	rep movsl
	movl $0x20012210, %esi
	movl $0x20010000, %edi
	movl $124, %ecx
	rep movsl
	movl $0x20012210, %esi
	movl $0x20000000, %edi
	movl $124, %ecx
	rep movsl
	movl $0x55555555, 0x200100c0
	movl $0x55555555, 0x200100c4
	movl $0x55555555, 0x200100c8
	movl $0x55555555, 0x200100cc
	movl $0x66666666, 0x200000c0
	movl $0x66666666, 0x200000c4
	movl $0x66666666, 0x200000c8
	movl $0x66666666, 0x200000cc
	movl $0x6666fff0, %edi
	fxrstor %fs:(%di)
	movdqu %xmm3, 0x20011120
	clear 0x20000000, 0x300
	clear 0x20010000, 0x300

	fninit
	fld1
	fld1
	movl $0x6666fffc, %edi
	fnstenv %fs:(%di)
	movzwl 0x20000000, %eax
	movl %eax, 0x20011130
	movzwl 0x20010000, %eax
	movl %eax, 0x20011134
	fninit
	clear 0x20000000, 0x40
	clear 0x20010000, 0x40

	/* LES reads an offset and, past it, a selector. */
	movl $0x11223344, 0x2000fffc
	movl $0x2b, 0x20010000
	movl $0x23, 0x20000000
	movl $0x6666fffc, %edi
	les %fs:(%di), %ecx
	movl %es, %edx
	movl %ecx, 0x20011138
	movl %edx, 0x2001113c
	movl $0x2b, %eax
	movl %eax, %es

	movl $0x11111111, 0x2000fffc
	movl $0x22222222, 0x20010000
	movl $0x33333333, 0x20000000
	movl $0x11111111, %eax
	movl $0x22222222, %edx
	movl $0x44444444, %ebx
	movl $0x55555555, %ecx
	movl $0x6666fffc, %edi
	cmpxchg8b %fs:(%di)
	movl %eax, 0x2001114c
	movl %edx, 0x20011150
	movl 0x2000fffc, %eax
	movl %eax, 0x20011140
	movl 0x20000000, %eax
	movl %eax, 0x20011144
	movl 0x20010000, %eax
	movl %eax, 0x20011148

	xorl %eax, %eax
	movl %eax, %ds
	movl %eax, %es
	ljmp $0x33, $finish

	.code64
finish:
	xorl %eax, %eax
	movl %eax, %fs
	wrfsbase %rax
	movdqu 0x20011000, %xmm0
	movdqu 0x20011010, %xmm1
	movdqu 0x20011020, %xmm2
	movdqu 0x20011030, %xmm3
	movdqu 0x20011040, %xmm4
	movdqu 0x20011050, %xmm5
	movdqu 0x20011060, %xmm6
	movdqu 0x20011070, %xmm7
	movdqu 0x20011080, %xmm8
	movdqu 0x20011090, %xmm9
	movdqu 0x200110a0, %xmm10
	movdqu 0x200110b0, %xmm11
	movdqu 0x200110c0, %xmm12
	movdqu 0x200110d0, %xmm13
	movdqu 0x200110e0, %xmm14
	movdqu 0x200110f0, %xmm15
	movq 0x20011100, %rax
	movq 0x20011108, %rbx
	movq 0x20011110, %rcx
	movq 0x20011118, %rdx
	movq 0x20011120, %rsi
	movq 0x20011128, %rdi
	movq 0x20011130, %rbp
	movq 0x20011138, %r8
	movq 0x20011140, %r9
	movq 0x20011148, %r10
	movq 0x20011150, %r11
	hlt
