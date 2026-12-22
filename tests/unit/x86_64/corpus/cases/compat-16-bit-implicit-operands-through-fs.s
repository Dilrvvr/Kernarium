/* SPDX-License-Identifier: GPL-2.0-or-later */
/* 16-bit addressing on the implicit operands in compatibility mode: LODS,
 * XLAT, the moffs forms and MASKMOVDQU through FS, whose base WRFSBASE put
 * at the data, with SI, BX + AL and the addresses wrapping at 64 KiB in both
 * directions, an element running on past it while MASKMOVDQU's second
 * quadword takes an address of its own, which wraps, CX as the count, and the
 * repeated forms doing nothing with CX zero (SDM vol. 1 3.6; vol. 2 LODS, XLAT, MOV, MASKMOVDQU,
 * MASKMOVQ, REP). The forms that write through ES reach the first 64 KiB
 * alone, which a native user process cannot map: the engines' own tests
 * cover those.
 *
 * Each result is one dword, two to a register, in the order of the code:
 * R8-R15, then RAX-RDX and RSI. XMM4-XMM6 hold the first 16 bytes of the
 * segment, its last 16 and the 16 past 64 KiB after the last stores.
 */
/* CONFIG
{
  "MemoryRegions": {"0x20000000": "0x13000"},
  "RegData": {
    "R8": "0x12340000777777e0",
    "R9": "0xabcd00007777e0ff",
    "R10": "0x222200025555e0ff",
    "R11": "0x888888e088888801",
    "R12": "0x999999021111fffe",
    "R13": "0x2222000033330002",
    "R14": "0x555555f85555555c",
    "R15": "0x605040306050403",
    "RAX": "0x1aaaae0ff",
    "RBX": "0x1000000000000600",
    "RCX": "0xe0ff06fdfcfbfa01",
    "RDX": "0x7777000055555555",
    "RSI": "0x5678ffff1234ffff",
    "XMM4": ["0x1007060504030201", "0x100f0e0d100b0a09"],
    "XMM5": ["0xf8f7f6f5f4f3f2f1", "0xe0ff0601a0fbfa01"],
    "XMM6": ["0x5555555555a70655", "0x0"]
  }
}
*/
	.text
	.globl _start
	.code64
_start:
	movl $0x2b, %eax
	movl %eax, %fs
	movl $0x20000000, %eax
	wrfsbase %rax
	movabsq $0x0807060504030201, %rax
	movq %rax, 0x20000000
	movabsq $0x100f0e0d0c0b0a09, %rax
	movq %rax, 0x20000008
	movb $0x5c, 0x20000010
	movabsq $0xf8f7f6f5f4f3f2f1, %rax
	movq %rax, 0x2000fff0
	movabsq $0xe0fffefdfcfbfaf9, %rax
	movq %rax, 0x2000fff8
	movabsq $0x5555555555555555, %rax
	movq %rax, 0x20010000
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
	/* LODSB at SI 0xffff: SI wraps, the upper half of ESI stays. */
	movl $0x77777700, %eax
	movl $0x1234ffff, %esi
	.byte 0x64, 0x67, 0xac
	movl %eax, 0x20011000
	movl %esi, 0x20011004
	/* LODSW ending at 0xffff. */
	movl $0x77777777, %eax
	movl $0xabcdfffe, %esi
	.byte 0x64, 0x67, 0x66, 0xad
	movl %eax, 0x20011008
	movl %esi, 0x2001100c
	/* LODSD from 0xfffe: the element runs on past 64 KiB, SI wraps. */
	movl $0x2222fffe, %esi
	.byte 0x64, 0x67, 0xad
	movl %eax, 0x20011010
	movl %esi, 0x20011014
	/* Downwards from 0: SI wraps to 0xffff. */
	std
	movl $0x88888888, %eax
	movl $0x11110000, %esi
	.byte 0x64, 0x67, 0xac
	movl %eax, 0x20011018
	.byte 0x64, 0x67, 0xac
	movl %eax, 0x2001101c
	movl %esi, 0x20011020
	cld
	/* REP LODSB across the top, counting in CX. */
	movl $0x99999999, %eax
	movl $0x3333fffe, %esi
	movl $0x22220004, %ecx
	.byte 0x64, 0x67, 0xf3, 0xac
	movl %eax, 0x20011024
	movl %esi, 0x20011028
	movl %ecx, 0x2001102c
	/* XLAT: BX + AL at 16 bits, past the top and below it. */
	movl $0x4444fff0, %ebx
	movl $0x55555520, %eax
	.byte 0x64, 0x67, 0xd7
	movl %eax, 0x20011030
	movl $0x55555507, %eax
	.byte 0x64, 0x67, 0xd7
	movl %eax, 0x20011034
	/* The moffs forms take a 16-bit offset. */
	.byte 0x64, 0x67, 0xa1, 0x02, 0x00
	movl %eax, 0x20011038
	.byte 0x64, 0x67, 0xa3, 0x20, 0x00
	movl 0x20000020, %eax
	movl %eax, 0x2001103c
	movl $0xaaaaaaaa, %eax
	.byte 0x64, 0x67, 0x66, 0xa1, 0xfe, 0xff
	movl %eax, 0x20011040
	/* MASKMOVDQU through FS:DI, the mask selecting bytes 0, 5 and 15,
	 * inside the segment and across 64 KiB: the second quadword, from
	 * offset 0, puts byte 15 at offset 7. */
	movdqu 0x20000000, %xmm0
	movl $0x80, 0x20011800
	movl $0x8000, 0x20011804
	movl $0x0, 0x20011808
	movl $0x80000000, 0x2001180c
	movdqu 0x20011800, %xmm1
	movl $0x66660040, %edi
	.byte 0x64, 0x67, 0x66, 0x0f, 0xf7, 0xc1
	movl $0x6666fff8, %edi
	.byte 0x64, 0x67, 0x66, 0x0f, 0xf7, 0xc1
	movl 0x20000040, %eax
	movl %eax, 0x20011044
	movl 0x20000044, %eax
	movl %eax, 0x20011048
	movl 0x2000004c, %eax
	movl %eax, 0x2001104c
	movl 0x2000fff8, %eax
	movl %eax, 0x20011050
	movl 0x2000fffc, %eax
	movl %eax, 0x20011054
	movl 0x20010004, %eax
	movl %eax, 0x20011058
	/* From 0xfffc, byte 5 runs on past 64 KiB and byte 15 lands at offset
	 * 0xb; MASKMOVQ's byte 7 from 0xfffb runs on. */
	movl $0x6666fffc, %edi
	.byte 0x64, 0x67, 0x66, 0x0f, 0xf7, 0xc1
	movl $0xa3a2a1a0, 0x20011810
	movl $0xa7a6a5a4, 0x20011814
	movl $0x80, 0x20011818
	movl $0x80000000, 0x2001181c
	movq 0x20011810, %mm0
	movq 0x20011818, %mm1
	movl $0x6666fffb, %edi
	.byte 0x64, 0x67, 0x0f, 0xf7, 0xc1
	emms
	movdqu 0x20000000, %xmm4
	movdqu 0x2000fff0, %xmm5
	movdqu 0x20010000, %xmm6
	/* With CX zero the repeated forms touch nothing and change nothing. */
	movl $0x77770000, %ecx
	movl $0x1234ffff, %esi
	movl $0x5678ffff, %edi
	.byte 0x67, 0xf3, 0xa4
	.byte 0x67, 0xf3, 0xab
	.byte 0x67, 0xf3, 0xa6
	.byte 0x67, 0xf2, 0xae
	.byte 0x64, 0x67, 0xf3, 0xac
	movl %ecx, 0x2001105c
	movl %esi, 0x20011060
	movl %edi, 0x20011064
	xorl %eax, %eax
	movl %eax, %ds
	movl %eax, %es
	ljmp $0x33, $finish

	.code64
finish:
	xorl %eax, %eax
	movl %eax, %fs
	wrfsbase %rax
	movq 0x20011000, %r8
	movq 0x20011008, %r9
	movq 0x20011010, %r10
	movq 0x20011018, %r11
	movq 0x20011020, %r12
	movq 0x20011028, %r13
	movq 0x20011030, %r14
	movq 0x20011038, %r15
	movq 0x20011040, %rax
	movq 0x20011048, %rbx
	movq 0x20011050, %rcx
	movq 0x20011058, %rdx
	movq 0x20011060, %rsi
	hlt
