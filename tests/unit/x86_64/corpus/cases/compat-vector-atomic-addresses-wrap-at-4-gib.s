/* SPDX-License-Identifier: GPL-2.0-or-later */
/* The forms the gadget engine has no baked entry for, under the addresses
 * of compat-addresses-wrap-at-4-gib.s: LOCK ADD, SUB, AND, OR, XOR, XADD,
 * XCHG, CMPXCHG, INC, DEC, BT, BTS, BTR and BTC, legacy SSE and VEX loads
 * and stores, MOVD, MOVQ, x87 loads and stores and the string
 * instructions, each with the pages 4 GiB above mapped and cached.
 *
 * R8-R11 fold the four quarters of the results, R12-R15 the data, the
 * pages above it, the stack page and the page above it, and RBX the data
 * in the upper half of the 32-bit space.
 */
/* CONFIG
{
  "MemoryRegions": {
    "0x20000000": "0x8000",
    "0x120000000": "0x8000",
    "0x20100000": "0x8000",
    "0x20200000": "0x1000",
    "0x120200000": "0x1000",
    "0xf0300000": "0x2000"
  },
  "RegData": {
    "RBX": "0x53ea8d986d1f47bf",
    "R8": "0x387ee66fa1ea745a",
    "R9": "0x99be4e127a8e04a0",
    "R10": "0xa001b1228d8cc513",
    "R11": "0x1cc449c60f6758b",
    "R12": "0x8e4522f38c0dd35",
    "R13": "0x82a47e3881a73551",
    "R14": "0xaa551a40418065eb",
    "R15": "0xc6556b8daf098431"
  }
}
*/
	.text
	.globl _start

	/* The pages 4 GiB above the data, read and written, so the
	 * engine caches their translations. */
	.macro above address
	movabsq $\address + 0x10, %r11
	movq (%r11), %r10
	movq %r10, (%r11)
	.endm

	.macro above_stack address
	movabsq $\address + 0x20, %rsp
	pushq %r10
	popq %r10
	.endm

	.code64
_start:
	movabsq $0x120200800, %rsp
	movabsq $0x20000000, %rdi
	movl $0x1234567, %eax
	movl $8192, %ecx
1:	movl %eax, (%rdi)
	addl $0x9e3779b1, %eax
	rorl $11, %eax
	addq $4, %rdi
	decl %ecx
	jnz 1b
	movabsq $0x120000000, %rdi
	movl $0x89abcdef, %eax
	movl $8192, %ecx
1:	movl %eax, (%rdi)
	addl $0x9e3779b1, %eax
	rorl $11, %eax
	addq $4, %rdi
	decl %ecx
	jnz 1b
	movabsq $0xf0300000, %rdi
	movl $0x55aa33cc, %eax
	movl $2048, %ecx
1:	movl %eax, (%rdi)
	addl $0x9e3779b1, %eax
	rorl $11, %eax
	addq $4, %rdi
	decl %ecx
	jnz 1b
	movabsq $0x20200000, %rdi
	movl $0xf1e2d3c, %eax
	movl $1024, %ecx
1:	movl %eax, (%rdi)
	addl $0x9e3779b1, %eax
	rorl $11, %eax
	addq $4, %rdi
	decl %ecx
	jnz 1b
	movabsq $0x120200000, %rdi
	movl $0xf0e1d2c3, %eax
	movl $1024, %ecx
1:	movl %eax, (%rdi)
	addl $0x9e3779b1, %eax
	rorl $11, %eax
	addq $4, %rdi
	decl %ecx
	jnz 1b
	above 0x120000000
	above 0x120001000
	above 0x120002000
	above 0x120003000
	above 0x120004000
	above 0x120005000
	above 0x120006000
	above 0x120007000
	above_stack 0x120200700
	movabsq $0x120000000, %rbx
	movabsq $0x20001000, %rsi
	movabsq $0x120002000, %rdi
	movabsq $0x20003000, %rbp
	movabsq $0x100000010, %rcx
	movabsq $0x20, %rdx
	movabsq $0x120200800, %rsp
	movl $compat_0, 0x20107000
	movw $0x23, 0x20107004
	ljmp *0x20107000
	.code32
compat_0:
	movl $0x2b, %eax
	movl %eax, %ds
	movl %eax, %es
	movl $0x1, %eax
	lock addb %al, 0x35(%edi)
	movl %eax, 0x20100000
	setc 0x20100004
	setz 0x20100005
	sets 0x20100006
	seto 0x20100007
	lock addb $0x25, -0x16(%ebx,%edx,4)
	movl $0, 0x20100008
	setc 0x2010000c
	setz 0x2010000d
	sets 0x2010000e
	seto 0x2010000f
	movl $0x80808080, %eax
	lock subb %al, -0x61(%edi,%edx,8)
	movl %eax, 0x20100010
	setc 0x20100014
	setz 0x20100015
	sets 0x20100016
	seto 0x20100017
	lock subb $0x25, 0xc0(%esi,%ecx,1)
	movl $0, 0x20100018
	setc 0x2010001c
	setz 0x2010001d
	sets 0x2010001e
	seto 0x2010001f
	movl $0x12345678, %eax
	lock andb %al, 0xf5(%ebp,%ecx,1)
	movl %eax, 0x20100020
	setc 0x20100024
	setz 0x20100025
	sets 0x20100026
	seto 0x20100027
	lock andb $0x25, 0x40fa(%ebx,%edx,2)
	movl $0, 0x20100028
	setc 0x2010002c
	setz 0x2010002d
	sets 0x2010002e
	seto 0x2010002f
	movl $0xcafef00d, %eax
	lock orb %al, 0x2000515f(,%ecx,1)
	movl %eax, 0x20100030
	setc 0x20100034
	setz 0x20100035
	sets 0x20100036
	seto 0x20100037
	lock orb $0x25, 0x1a0(%ebx)
	movl $0, 0x20100038
	setc 0x2010003c
	setz 0x2010003d
	sets 0x2010003e
	seto 0x2010003f
	movl $0x1, %eax
	lock xorb %al, 0x1d5(%edi)
	movl %eax, 0x20100040
	setc 0x20100044
	setz 0x20100045
	sets 0x20100046
	seto 0x20100047
	lock xorb $0x25, 0x18a(%ebx,%edx,4)
	movl $0, 0x20100048
	setc 0x2010004c
	setz 0x2010004d
	sets 0x2010004e
	seto 0x2010004f
	movl $0x80808080, %eax
	lock xaddb %al, 0x13f(%edi,%edx,8)
	movl %eax, 0x20100050
	setc 0x20100054
	setz 0x20100055
	sets 0x20100056
	seto 0x20100057
	movl $0xffffffff, %eax
	xchgb %al, 0x260(%esi,%ecx,1)
	movl %eax, 0x20100058
	movb 0x295(%ebp,%ecx,1), %al
	lock cmpxchgb %dl, 0x295(%ebp,%ecx,1)
	movl %eax, 0x20100060
	setc 0x20100064
	setz 0x20100065
	sets 0x20100066
	seto 0x20100067
	movl $0x5a5a5a5a, %eax
	lock cmpxchgb %dl, 0x429a(%ebx,%edx,2)
	movl %eax, 0x20100068
	setc 0x2010006c
	setz 0x2010006d
	sets 0x2010006e
	seto 0x2010006f
	lock incb 0x200052ff(,%ecx,1)
	movl $0, 0x20100070
	setc 0x20100074
	setz 0x20100075
	sets 0x20100076
	seto 0x20100077
	lock decb 0x340(%ebx)
	movl $0, 0x20100078
	setc 0x2010007c
	setz 0x2010007d
	sets 0x2010007e
	seto 0x2010007f
	movl $0x1, %eax
	lock addw %ax, 0x376(%edi)
	movl %eax, 0x20100080
	setc 0x20100084
	setz 0x20100085
	sets 0x20100086
	seto 0x20100087
	lock addw $0x25, 0x328(%ebx,%edx,4)
	movl $0, 0x20100088
	setc 0x2010008c
	setz 0x2010008d
	sets 0x2010008e
	seto 0x2010008f
	movl $0x80808080, %eax
	lock subw %ax, 0x2de(%edi,%edx,8)
	movl %eax, 0x20100090
	setc 0x20100094
	setz 0x20100095
	sets 0x20100096
	seto 0x20100097
	lock subw $0x25, 0x400(%esi,%ecx,1)
	movl $0, 0x20100098
	setc 0x2010009c
	setz 0x2010009d
	sets 0x2010009e
	seto 0x2010009f
	movl $0x12345678, %eax
	lock andw %ax, 0x436(%ebp,%ecx,1)
	movl %eax, 0x201000a0
	setc 0x201000a4
	setz 0x201000a5
	sets 0x201000a6
	seto 0x201000a7
	lock andw $0x25, 0x4438(%ebx,%edx,2)
	movl $0, 0x201000a8
	setc 0x201000ac
	setz 0x201000ad
	sets 0x201000ae
	seto 0x201000af
	movl $0xcafef00d, %eax
	lock orw %ax, 0x2000549e(,%ecx,1)
	movl %eax, 0x201000b0
	setc 0x201000b4
	setz 0x201000b5
	sets 0x201000b6
	seto 0x201000b7
	lock orw $0x25, 0x4e0(%ebx)
	movl $0, 0x201000b8
	setc 0x201000bc
	setz 0x201000bd
	sets 0x201000be
	seto 0x201000bf
	movl $0x1, %eax
	lock xorw %ax, 0x516(%edi)
	movl %eax, 0x201000c0
	setc 0x201000c4
	setz 0x201000c5
	sets 0x201000c6
	seto 0x201000c7
	lock xorw $0x25, 0x4c8(%ebx,%edx,4)
	movl $0, 0x201000c8
	setc 0x201000cc
	setz 0x201000cd
	sets 0x201000ce
	seto 0x201000cf
	movl $0x80808080, %eax
	lock xaddw %ax, 0x47e(%edi,%edx,8)
	movl %eax, 0x201000d0
	setc 0x201000d4
	setz 0x201000d5
	sets 0x201000d6
	seto 0x201000d7
	movl $0xffffffff, %eax
	xchgw %ax, 0x5a0(%esi,%ecx,1)
	movl %eax, 0x201000d8
	movw 0x5d6(%ebp,%ecx,1), %ax
	lock cmpxchgw %dx, 0x5d6(%ebp,%ecx,1)
	movl %eax, 0x201000e0
	setc 0x201000e4
	setz 0x201000e5
	sets 0x201000e6
	seto 0x201000e7
	movl $0x5a5a5a5a, %eax
	lock cmpxchgw %dx, 0x45d8(%ebx,%edx,2)
	movl %eax, 0x201000e8
	setc 0x201000ec
	setz 0x201000ed
	sets 0x201000ee
	seto 0x201000ef
	lock incw 0x2000563e(,%ecx,1)
	movl $0, 0x201000f0
	setc 0x201000f4
	setz 0x201000f5
	sets 0x201000f6
	seto 0x201000f7
	lock decw 0x680(%ebx)
	movl $0, 0x201000f8
	setc 0x201000fc
	setz 0x201000fd
	sets 0x201000fe
	seto 0x201000ff
	movl $0x1, %eax
	lock addl %eax, 0x6b4(%edi)
	movl %eax, 0x20100100
	setc 0x20100104
	setz 0x20100105
	sets 0x20100106
	seto 0x20100107
	lock addl $0x25, 0x668(%ebx,%edx,4)
	movl $0, 0x20100108
	setc 0x2010010c
	setz 0x2010010d
	sets 0x2010010e
	seto 0x2010010f
	movl $0x80808080, %eax
	lock subl %eax, 0x61c(%edi,%edx,8)
	movl %eax, 0x20100110
	setc 0x20100114
	setz 0x20100115
	sets 0x20100116
	seto 0x20100117
	lock subl $0x25, 0x740(%esi,%ecx,1)
	movl $0, 0x20100118
	setc 0x2010011c
	setz 0x2010011d
	sets 0x2010011e
	seto 0x2010011f
	movl $0x12345678, %eax
	lock andl %eax, 0x774(%ebp,%ecx,1)
	movl %eax, 0x20100120
	setc 0x20100124
	setz 0x20100125
	sets 0x20100126
	seto 0x20100127
	lock andl $0x25, 0x4778(%ebx,%edx,2)
	movl $0, 0x20100128
	setc 0x2010012c
	setz 0x2010012d
	sets 0x2010012e
	seto 0x2010012f
	movl $0xcafef00d, %eax
	lock orl %eax, 0x200057dc(,%ecx,1)
	movl %eax, 0x20100130
	setc 0x20100134
	setz 0x20100135
	sets 0x20100136
	seto 0x20100137
	lock orl $0x25, 0x820(%ebx)
	movl $0, 0x20100138
	setc 0x2010013c
	setz 0x2010013d
	sets 0x2010013e
	seto 0x2010013f
	movl $0x1, %eax
	lock xorl %eax, 0x854(%edi)
	movl %eax, 0x20100140
	setc 0x20100144
	setz 0x20100145
	sets 0x20100146
	seto 0x20100147
	lock xorl $0x25, 0x808(%ebx,%edx,4)
	movl $0, 0x20100148
	setc 0x2010014c
	setz 0x2010014d
	sets 0x2010014e
	seto 0x2010014f
	movl $0x80808080, %eax
	lock xaddl %eax, 0x7bc(%edi,%edx,8)
	movl %eax, 0x20100150
	setc 0x20100154
	setz 0x20100155
	sets 0x20100156
	seto 0x20100157
	movl $0xffffffff, %eax
	xchgl %eax, 0x8e0(%esi,%ecx,1)
	movl %eax, 0x20100158
	movl 0x914(%ebp,%ecx,1), %eax
	lock cmpxchgl %edx, 0x914(%ebp,%ecx,1)
	movl %eax, 0x20100160
	setc 0x20100164
	setz 0x20100165
	sets 0x20100166
	seto 0x20100167
	movl $0x5a5a5a5a, %eax
	lock cmpxchgl %edx, 0x4918(%ebx,%edx,2)
	movl %eax, 0x20100168
	setc 0x2010016c
	setz 0x2010016d
	sets 0x2010016e
	seto 0x2010016f
	lock incl 0x2000597c(,%ecx,1)
	movl $0, 0x20100170
	setc 0x20100174
	setz 0x20100175
	sets 0x20100176
	seto 0x20100177
	lock decl 0x9c0(%ebx)
	movl $0, 0x20100178
	setc 0x2010017c
	setz 0x2010017d
	sets 0x2010017e
	seto 0x2010017f
	lock btsl $13, 0x9f4(%edi)
	setc 0x20100180
	lock btrl $13, 0x9a8(%ebx,%edx,4)
	setc 0x20100188
	lock btcl $13, 0x95c(%edi,%edx,8)
	setc 0x20100190
	btl $13, 0xa80(%esi,%ecx,1)
	setc 0x20100198
	movdqu 0xab4(%ebp,%ecx,1), %xmm0
	paddd 0x4ab0(%ebx,%edx,2), %xmm0
	movdqu %xmm0, 0x20005b1c(,%ecx,1)
	movaps 0xb60(%ebx), %xmm0
	movaps %xmm0, 0xb90(%edi)
	vmovdqu 0xb48(%ebx,%edx,4), %ymm3
	vpaddq 0xafc(%edi,%edx,8), %ymm3, %ymm3
	vmovdqu %ymm3, 0xc20(%esi,%ecx,1)
	movdqu 0xc54(%ebp,%ecx,1), %xmm1
	paddd 0x4c50(%ebx,%edx,2), %xmm1
	movdqu %xmm1, 0x20005cbc(,%ecx,1)
	movaps 0xd00(%ebx), %xmm1
	movaps %xmm1, 0xd30(%edi)
	vmovdqu 0xce8(%ebx,%edx,4), %ymm4
	vpaddq 0xc9c(%edi,%edx,8), %ymm4, %ymm4
	vmovdqu %ymm4, 0xdc0(%esi,%ecx,1)
	movdqu 0xdf4(%ebp,%ecx,1), %xmm2
	paddd 0x4df0(%ebx,%edx,2), %xmm2
	movdqu %xmm2, 0x20005e5c(,%ecx,1)
	movaps 0xea0(%ebx), %xmm2
	movaps %xmm2, 0xed0(%edi)
	vmovdqu -0x78(%ebx,%edx,4), %ymm5
	vpaddq -0xc4(%edi,%edx,8), %ymm5, %ymm5
	vmovdqu %ymm5, 0x60(%esi,%ecx,1)
	movd 0x94(%ebp,%ecx,1), %xmm6
	movd %xmm6, 0x4098(%ebx,%edx,2)
	movq 0x200050fc(,%ecx,1), %xmm6
	movq %xmm6, 0x140(%ebx)
	fldl 0x174(%edi)
	fstpl 0x128(%ebx,%edx,4)
	flds 0xdc(%edi,%edx,8)
	fstps 0x200(%esi,%ecx,1)
	ljmp $0x33, $long_0
	.code64
long_0:
	above 0x120000000
	above 0x120001000
	above 0x120002000
	above 0x120003000
	above 0x120004000
	above 0x120005000
	above 0x120006000
	above 0x120007000
	above_stack 0x120200700
	movabsq $0x120004000, %rax
	movabsq $0x20005000, %rcx
	movabsq $0x120006000, %rdx
	movabsq $0x100000040, %rbp
	movabsq $0x8, %rsi
	movabsq $0x100000004, %rdi
	movabsq $0x120200800, %rsp
	movl $compat_1, 0x20107000
	movw $0x23, 0x20107004
	ljmp *0x20107000
	.code32
compat_1:
	movl $0x2b, %ebx
	movl %ebx, %ds
	movl %ebx, %es
	movl $0x80808080, %ebx
	lock addb %bl, 0x225(%eax,%esi,4)
	movl %ebx, 0x201001a0
	setc 0x201001a4
	setz 0x201001a5
	sets 0x201001a6
	seto 0x201001a7
	lock addb $0x25, 0x23a(%edx,%esi,8)
	movl $0, 0x201001a8
	setc 0x201001ac
	setz 0x201001ad
	sets 0x201001ae
	seto 0x201001af
	movl $0x12345678, %ebx
	lock subb %bl, 0x12a7(%edx,%esi,1)
	movl %ebx, 0x201001b0
	setc 0x201001b4
	setz 0x201001b5
	sets 0x201001b6
	seto 0x201001b7
	lock subb $0x25, 0x200012a0(,%ebp,1)
	movl $0, 0x201001b8
	setc 0x201001bc
	setz 0x201001bd
	sets 0x201001be
	seto 0x201001bf
	movl $0xcafef00d, %ebx
	lock andb %bl, 0x20002311(,%edi,1)
	movl %ebx, 0x201001c0
	setc 0x201001c4
	setz 0x201001c5
	sets 0x201001c6
	seto 0x201001c7
	lock andb $0x25, 0x34a(%eax)
	movl $0, 0x201001c8
	setc 0x201001cc
	setz 0x201001cd
	sets 0x201001ce
	seto 0x201001cf
	movl $0x1, %ebx
	lock orb %bl, 0x37f(%edx)
	movl %ebx, 0x201001d0
	setc 0x201001d4
	setz 0x201001d5
	sets 0x201001d6
	seto 0x201001d7
	lock orb $0x25, 0x370(%ecx,%ebp,1)
	movl $0, 0x201001d8
	setc 0x201001dc
	setz 0x201001dd
	sets 0x201001de
	seto 0x201001df
	movl $0x80808080, %ebx
	lock xorb %bl, 0x3e1(%ecx,%edi,1)
	movl %ebx, 0x201001e0
	setc 0x201001e4
	setz 0x201001e5
	sets 0x201001e6
	seto 0x201001e7
	lock xorb $0x25, 0x3fa(%eax,%esi,4)
	movl $0, 0x201001e8
	setc 0x201001ec
	setz 0x201001ed
	sets 0x201001ee
	seto 0x201001ef
	movl $0x12345678, %ebx
	lock xaddb %bl, 0x40f(%edx,%esi,8)
	movl %ebx, 0x201001f0
	setc 0x201001f4
	setz 0x201001f5
	sets 0x201001f6
	seto 0x201001f7
	movl $0x7fffffff, %ebx
	xchgb %bl, 0x1478(%edx,%esi,1)
	movl %ebx, 0x201001f8
	lock incb 0x20001475(,%ebp,1)
	movl $0, 0x20100200
	setc 0x20100204
	setz 0x20100205
	sets 0x20100206
	seto 0x20100207
	lock decb 0x200024e6(,%edi,1)
	movl $0, 0x20100208
	setc 0x2010020c
	setz 0x2010020d
	sets 0x2010020e
	seto 0x2010020f
	movl $0x1, %ebx
	lock addw %bx, 0x51e(%eax)
	movl %ebx, 0x20100210
	setc 0x20100214
	setz 0x20100215
	sets 0x20100216
	seto 0x20100217
	lock addw $0x25, 0x550(%edx)
	movl $0, 0x20100218
	setc 0x2010021c
	setz 0x2010021d
	sets 0x2010021e
	seto 0x2010021f
	movl $0x80808080, %ebx
	lock subw %bx, 0x546(%ecx,%ebp,1)
	movl %ebx, 0x20100220
	setc 0x20100224
	setz 0x20100225
	sets 0x20100226
	seto 0x20100227
	lock subw $0x25, 0x5b4(%ecx,%edi,1)
	movl $0, 0x20100228
	setc 0x2010022c
	setz 0x2010022d
	sets 0x2010022e
	seto 0x2010022f
	movl $0x12345678, %ebx
	lock andw %bx, 0x5ce(%eax,%esi,4)
	movl %ebx, 0x20100230
	setc 0x20100234
	setz 0x20100235
	sets 0x20100236
	seto 0x20100237
	lock andw $0x25, 0x5e0(%edx,%esi,8)
	movl $0, 0x20100238
	setc 0x2010023c
	setz 0x2010023d
	sets 0x2010023e
	seto 0x2010023f
	movl $0xcafef00d, %ebx
	lock orw %bx, 0x164e(%edx,%esi,1)
	movl %ebx, 0x20100240
	setc 0x20100244
	setz 0x20100245
	sets 0x20100246
	seto 0x20100247
	lock orw $0x25, 0x20001648(,%ebp,1)
	movl $0, 0x20100248
	setc 0x2010024c
	setz 0x2010024d
	sets 0x2010024e
	seto 0x2010024f
	movl $0x1, %ebx
	lock xorw %bx, 0x200026ba(,%edi,1)
	movl %ebx, 0x20100250
	setc 0x20100254
	setz 0x20100255
	sets 0x20100256
	seto 0x20100257
	lock xorw $0x25, 0x6f0(%eax)
	movl $0, 0x20100258
	setc 0x2010025c
	setz 0x2010025d
	sets 0x2010025e
	seto 0x2010025f
	movl $0x80808080, %ebx
	lock xaddw %bx, 0x726(%edx)
	movl %ebx, 0x20100260
	setc 0x20100264
	setz 0x20100265
	sets 0x20100266
	seto 0x20100267
	movl $0xffffffff, %ebx
	xchgw %bx, 0x718(%ecx,%ebp,1)
	movl %ebx, 0x20100268
	lock incw 0x78a(%ecx,%edi,1)
	movl $0, 0x20100270
	setc 0x20100274
	setz 0x20100275
	sets 0x20100276
	seto 0x20100277
	lock decw 0x7a0(%eax,%esi,4)
	movl $0, 0x20100278
	setc 0x2010027c
	setz 0x2010027d
	sets 0x2010027e
	seto 0x2010027f
	movl $0xcafef00d, %ebx
	lock addl %ebx, 0x7b4(%edx,%esi,8)
	movl %ebx, 0x20100280
	setc 0x20100284
	setz 0x20100285
	sets 0x20100286
	seto 0x20100287
	lock addl $0x25, 0x1820(%edx,%esi,1)
	movl $0, 0x20100288
	setc 0x2010028c
	setz 0x2010028d
	sets 0x2010028e
	seto 0x2010028f
	movl $0x1, %ebx
	lock subl %ebx, 0x2000181c(,%ebp,1)
	movl %ebx, 0x20100290
	setc 0x20100294
	setz 0x20100295
	sets 0x20100296
	seto 0x20100297
	lock subl $0x25, 0x2000288c(,%edi,1)
	movl $0, 0x20100298
	setc 0x2010029c
	setz 0x2010029d
	sets 0x2010029e
	seto 0x2010029f
	movl $0x80808080, %ebx
	lock andl %ebx, 0x8c4(%eax)
	movl %ebx, 0x201002a0
	setc 0x201002a4
	setz 0x201002a5
	sets 0x201002a6
	seto 0x201002a7
	lock andl $0x25, 0x8f8(%edx)
	movl $0, 0x201002a8
	setc 0x201002ac
	setz 0x201002ad
	sets 0x201002ae
	seto 0x201002af
	movl $0x12345678, %ebx
	lock orl %ebx, 0x8ec(%ecx,%ebp,1)
	movl %ebx, 0x201002b0
	setc 0x201002b4
	setz 0x201002b5
	sets 0x201002b6
	seto 0x201002b7
	lock orl $0x25, 0x95c(%ecx,%edi,1)
	movl $0, 0x201002b8
	setc 0x201002bc
	setz 0x201002bd
	sets 0x201002be
	seto 0x201002bf
	movl $0xcafef00d, %ebx
	lock xorl %ebx, 0x974(%eax,%esi,4)
	movl %ebx, 0x201002c0
	setc 0x201002c4
	setz 0x201002c5
	sets 0x201002c6
	seto 0x201002c7
	lock xorl $0x25, 0x988(%edx,%esi,8)
	movl $0, 0x201002c8
	setc 0x201002cc
	setz 0x201002cd
	sets 0x201002ce
	seto 0x201002cf
	movl $0x1, %ebx
	lock xaddl %ebx, 0x19f4(%edx,%esi,1)
	movl %ebx, 0x201002d0
	setc 0x201002d4
	setz 0x201002d5
	sets 0x201002d6
	seto 0x201002d7
	movl $0x7f7f7f7f, %ebx
	xchgl %ebx, 0x200019f0(,%ebp,1)
	movl %ebx, 0x201002d8
	lock incl 0x20002a60(,%edi,1)
	movl $0, 0x201002e0
	setc 0x201002e4
	setz 0x201002e5
	sets 0x201002e6
	seto 0x201002e7
	lock decl 0xa98(%eax)
	movl $0, 0x201002e8
	setc 0x201002ec
	setz 0x201002ed
	sets 0x201002ee
	seto 0x201002ef
	lock btsl $13, 0xacc(%edx)
	setc 0x201002f0
	lock btrl $13, 0xac0(%ecx,%ebp,1)
	setc 0x201002f8
	lock btcl $13, 0xb30(%ecx,%edi,1)
	setc 0x20100300
	btl $13, 0xb48(%eax,%esi,4)
	setc 0x20100308
	movdqu 0xb5c(%edx,%esi,8), %xmm0
	paddd 0x1bc8(%edx,%esi,1), %xmm0
	movdqu %xmm0, 0x20001bc4(,%ebp,1)
	movaps 0x20002c2c(,%edi,1), %xmm0
	movaps %xmm0, 0xc60(%eax)
	vmovdqu 0xca0(%edx), %ymm3
	vpaddq 0xc94(%ecx,%ebp,1), %ymm3, %ymm3
	vmovdqu %ymm3, 0xd04(%ecx,%edi,1)
	movdqu 0xd1c(%eax,%esi,4), %xmm1
	paddd 0xd30(%edx,%esi,8), %xmm1
	movdqu %xmm1, 0x1d9c(%edx,%esi,1)
	movaps 0x20001d90(,%ebp,1), %xmm1
	movaps %xmm1, 0x20002dfc(,%edi,1)
	vmovdqu 0xe40(%eax), %ymm4
	vpaddq 0xe74(%edx), %ymm4, %ymm4
	vmovdqu %ymm4, 0xe68(%ecx,%ebp,1)
	movdqu 0xed8(%ecx,%edi,1), %xmm2
	paddd -0x10(%eax,%esi,4), %xmm2
	movdqu %xmm2, 0x4(%edx,%esi,8)
	movaps 0x1068(%edx,%esi,1), %xmm2
	movaps %xmm2, 0x20001060(,%ebp,1)
	vmovdqu 0x200020dc(,%edi,1), %ymm5
	vpaddq 0x114(%eax), %ymm5, %ymm5
	vmovdqu %ymm5, 0x148(%edx)
	movd 0x13c(%ecx,%ebp,1), %xmm6
	movd %xmm6, 0x1ac(%ecx,%edi,1)
	movq 0x1c4(%eax,%esi,4), %xmm6
	movq %xmm6, 0x1d8(%edx,%esi,8)
	fldl 0x1244(%edx,%esi,1)
	fstpl 0x20001240(,%ebp,1)
	flds 0x200022b0(,%edi,1)
	fstps 0x2e8(%eax)
	ljmp $0x33, $long_1
	.code64
long_1:
	above 0x120000000
	above 0x120001000
	above 0x120002000
	above 0x120003000
	above 0x120004000
	above 0x120005000
	above 0x120006000
	above 0x120007000
	above_stack 0x120200700
	movabsq $0xfffff000, %rbx
	movabsq $0xe0000000, %rsi
	movabsq $0xffffe000, %rdi
	movabsq $0xc0000000, %rbp
	movabsq $0x10000000, %rcx
	movabsq $0x40000000, %rdx
	movabsq $0x120200800, %rsp
	movl $compat_2, 0x20107000
	movw $0x23, 0x20107004
	ljmp *0x20107000
	.code32
compat_2:
	movl $0x2b, %eax
	movl %eax, %ds
	movl %eax, %es
	movl $0xcafef00d, %eax
	lock addb %al, 0x2000531f(%edi)
	movl %eax, 0x20100310
	setc 0x20100314
	setz 0x20100315
	sets 0x20100316
	seto 0x20100317
	lock addb $0x25, 0x4350(%esi,%ecx,4)
	movl $0, 0x20100318
	setc 0x2010031c
	setz 0x2010031d
	sets 0x2010031e
	seto 0x2010031f
	movl $0x1, %eax
	lock subb %al, 0x20005385(%ebp,%ecx,4)
	movl %eax, 0x20100320
	setc 0x20100324
	setz 0x20100325
	sets 0x20100326
	seto 0x20100327
	lock subb $0x25, 0x200063ba(,%edx,4)
	movl $0, 0x20100328
	setc 0x2010032c
	setz 0x2010032d
	sets 0x2010032e
	seto 0x2010032f
	movl $0x80808080, %eax
	lock andb %al, -0x5fff6c11(%edi,%edx,2)
	movl %eax, 0x20100330
	setc 0x20100334
	setz 0x20100335
	sets 0x20100336
	seto 0x20100337
	lock andb $0x25, 0x20001420(%ebx)
	movl $0, 0x20100338
	setc 0x2010033c
	setz 0x2010033d
	sets 0x2010033e
	seto 0x2010033f
	movl $0x12345678, %eax
	lock orb %al, 0x40001455(%esi)
	movl %eax, 0x20100340
	setc 0x20100344
	setz 0x20100345
	sets 0x20100346
	seto 0x20100347
	lock orb $0x25, 0x6000248a(%ebp)
	movl $0, 0x20100348
	setc 0x2010034c
	setz 0x2010034d
	sets 0x2010034e
	seto 0x2010034f
	movl $0xcafef00d, %eax
	lock xorb %al, 0x200054bf(%edi)
	movl %eax, 0x20100350
	setc 0x20100354
	setz 0x20100355
	sets 0x20100356
	seto 0x20100357
	lock xorb $0x25, 0x44f0(%esi,%ecx,4)
	movl $0, 0x20100358
	setc 0x2010035c
	setz 0x2010035d
	sets 0x2010035e
	seto 0x2010035f
	movl $0x1, %eax
	lock xaddb %al, 0x20005525(%ebp,%ecx,4)
	movl %eax, 0x20100360
	setc 0x20100364
	setz 0x20100365
	sets 0x20100366
	seto 0x20100367
	movl $0x7f7f7f7f, %eax
	xchgb %al, 0x2000655a(,%edx,4)
	movl %eax, 0x20100368
	movb -0x5fff6a71(%edi,%edx,2), %al
	lock cmpxchgb %dl, -0x5fff6a71(%edi,%edx,2)
	movl %eax, 0x20100370
	setc 0x20100374
	setz 0x20100375
	sets 0x20100376
	seto 0x20100377
	movl $0x5a5a5a5a, %eax
	lock cmpxchgb %dl, 0x200015c0(%ebx)
	movl %eax, 0x20100378
	setc 0x2010037c
	setz 0x2010037d
	sets 0x2010037e
	seto 0x2010037f
	lock incb 0x400015f5(%esi)
	movl $0, 0x20100380
	setc 0x20100384
	setz 0x20100385
	sets 0x20100386
	seto 0x20100387
	lock decb 0x6000262a(%ebp)
	movl $0, 0x20100388
	setc 0x2010038c
	setz 0x2010038d
	sets 0x2010038e
	seto 0x2010038f
	movl $0xcafef00d, %eax
	lock addw %ax, 0x2000565e(%edi)
	movl %eax, 0x20100390
	setc 0x20100394
	setz 0x20100395
	sets 0x20100396
	seto 0x20100397
	lock addw $0x25, 0x4690(%esi,%ecx,4)
	movl $0, 0x20100398
	setc 0x2010039c
	setz 0x2010039d
	sets 0x2010039e
	seto 0x2010039f
	movl $0x1, %eax
	lock subw %ax, 0x200056c6(%ebp,%ecx,4)
	movl %eax, 0x201003a0
	setc 0x201003a4
	setz 0x201003a5
	sets 0x201003a6
	seto 0x201003a7
	lock subw $0x25, 0x200066f8(,%edx,4)
	movl $0, 0x201003a8
	setc 0x201003ac
	setz 0x201003ad
	sets 0x201003ae
	seto 0x201003af
	movl $0x80808080, %eax
	lock andw %ax, -0x5fff68d2(%edi,%edx,2)
	movl %eax, 0x201003b0
	setc 0x201003b4
	setz 0x201003b5
	sets 0x201003b6
	seto 0x201003b7
	lock andw $0x25, 0x20001760(%ebx)
	movl $0, 0x201003b8
	setc 0x201003bc
	setz 0x201003bd
	sets 0x201003be
	seto 0x201003bf
	movl $0x12345678, %eax
	lock orw %ax, 0x40001796(%esi)
	movl %eax, 0x201003c0
	setc 0x201003c4
	setz 0x201003c5
	sets 0x201003c6
	seto 0x201003c7
	lock orw $0x25, 0x600027c8(%ebp)
	movl $0, 0x201003c8
	setc 0x201003cc
	setz 0x201003cd
	sets 0x201003ce
	seto 0x201003cf
	movl $0xcafef00d, %eax
	lock xorw %ax, 0x200057fe(%edi)
	movl %eax, 0x201003d0
	setc 0x201003d4
	setz 0x201003d5
	sets 0x201003d6
	seto 0x201003d7
	lock xorw $0x25, 0x4830(%esi,%ecx,4)
	movl $0, 0x201003d8
	setc 0x201003dc
	setz 0x201003dd
	sets 0x201003de
	seto 0x201003df
	movl $0x1, %eax
	lock xaddw %ax, 0x20005866(%ebp,%ecx,4)
	movl %eax, 0x201003e0
	setc 0x201003e4
	setz 0x201003e5
	sets 0x201003e6
	seto 0x201003e7
	movl $0x7f7f7f7f, %eax
	xchgw %ax, 0x20006898(,%edx,4)
	movl %eax, 0x201003e8
	movw -0x5fff6732(%edi,%edx,2), %ax
	lock cmpxchgw %dx, -0x5fff6732(%edi,%edx,2)
	movl %eax, 0x201003f0
	setc 0x201003f4
	setz 0x201003f5
	sets 0x201003f6
	seto 0x201003f7
	movl $0x5a5a5a5a, %eax
	lock cmpxchgw %dx, 0x20001900(%ebx)
	movl %eax, 0x201003f8
	setc 0x201003fc
	setz 0x201003fd
	sets 0x201003fe
	seto 0x201003ff
	lock incw 0x40001936(%esi)
	movl $0, 0x20100400
	setc 0x20100404
	setz 0x20100405
	sets 0x20100406
	seto 0x20100407
	lock decw 0x60002968(%ebp)
	movl $0, 0x20100408
	setc 0x2010040c
	setz 0x2010040d
	sets 0x2010040e
	seto 0x2010040f
	movl $0xcafef00d, %eax
	lock addl %eax, 0x2000599c(%edi)
	movl %eax, 0x20100410
	setc 0x20100414
	setz 0x20100415
	sets 0x20100416
	seto 0x20100417
	lock addl $0x25, 0x49d0(%esi,%ecx,4)
	movl $0, 0x20100418
	setc 0x2010041c
	setz 0x2010041d
	sets 0x2010041e
	seto 0x2010041f
	movl $0x1, %eax
	lock subl %eax, 0x20005a04(%ebp,%ecx,4)
	movl %eax, 0x20100420
	setc 0x20100424
	setz 0x20100425
	sets 0x20100426
	seto 0x20100427
	lock subl $0x25, 0x20006a38(,%edx,4)
	movl $0, 0x20100428
	setc 0x2010042c
	setz 0x2010042d
	sets 0x2010042e
	seto 0x2010042f
	movl $0x80808080, %eax
	lock andl %eax, -0x5fff6594(%edi,%edx,2)
	movl %eax, 0x20100430
	setc 0x20100434
	setz 0x20100435
	sets 0x20100436
	seto 0x20100437
	lock andl $0x25, 0x20001aa0(%ebx)
	movl $0, 0x20100438
	setc 0x2010043c
	setz 0x2010043d
	sets 0x2010043e
	seto 0x2010043f
	movl $0x12345678, %eax
	lock orl %eax, 0x40001ad4(%esi)
	movl %eax, 0x20100440
	setc 0x20100444
	setz 0x20100445
	sets 0x20100446
	seto 0x20100447
	lock orl $0x25, 0x60002b08(%ebp)
	movl $0, 0x20100448
	setc 0x2010044c
	setz 0x2010044d
	sets 0x2010044e
	seto 0x2010044f
	movl $0xcafef00d, %eax
	lock xorl %eax, 0x20005b3c(%edi)
	movl %eax, 0x20100450
	setc 0x20100454
	setz 0x20100455
	sets 0x20100456
	seto 0x20100457
	lock xorl $0x25, 0x4b70(%esi,%ecx,4)
	movl $0, 0x20100458
	setc 0x2010045c
	setz 0x2010045d
	sets 0x2010045e
	seto 0x2010045f
	movl $0x1, %eax
	lock xaddl %eax, 0x20005ba4(%ebp,%ecx,4)
	movl %eax, 0x20100460
	setc 0x20100464
	setz 0x20100465
	sets 0x20100466
	seto 0x20100467
	movl $0x7f7f7f7f, %eax
	xchgl %eax, 0x20006bd8(,%edx,4)
	movl %eax, 0x20100468
	movl -0x5fff63f4(%edi,%edx,2), %eax
	lock cmpxchgl %edx, -0x5fff63f4(%edi,%edx,2)
	movl %eax, 0x20100470
	setc 0x20100474
	setz 0x20100475
	sets 0x20100476
	seto 0x20100477
	movl $0x5a5a5a5a, %eax
	lock cmpxchgl %edx, 0x20001c40(%ebx)
	movl %eax, 0x20100478
	setc 0x2010047c
	setz 0x2010047d
	sets 0x2010047e
	seto 0x2010047f
	lock incl 0x40001c74(%esi)
	movl $0, 0x20100480
	setc 0x20100484
	setz 0x20100485
	sets 0x20100486
	seto 0x20100487
	lock decl 0x60002ca8(%ebp)
	movl $0, 0x20100488
	setc 0x2010048c
	setz 0x2010048d
	sets 0x2010048e
	seto 0x2010048f
	lock btsl $13, 0x20005cdc(%edi)
	setc 0x20100490
	lock btrl $13, 0x4d10(%esi,%ecx,4)
	setc 0x20100498
	lock btcl $13, 0x20005d44(%ebp,%ecx,4)
	setc 0x201004a0
	btl $13, 0x20006d78(,%edx,4)
	setc 0x201004a8
	movdqu -0x5fff6254(%edi,%edx,2), %xmm0
	paddd 0x20001de0(%ebx), %xmm0
	movdqu %xmm0, 0x40001e14(%esi)
	movaps 0x60002e40(%ebp), %xmm0
	movaps %xmm0, 0x20005e70(%edi)
	vmovdqu 0x4eb0(%esi,%ecx,4), %ymm3
	vpaddq 0x20005ee4(%ebp,%ecx,4), %ymm3, %ymm3
	vmovdqu %ymm3, 0x20006018(,%edx,4)
	movdqu -0x5fff6fb4(%edi,%edx,2), %xmm1
	paddd 0x20001080(%ebx), %xmm1
	movdqu %xmm1, 0x400010b4(%esi)
	movaps 0x600020e0(%ebp), %xmm1
	movaps %xmm1, 0x20005110(%edi)
	vmovdqu 0x4150(%esi,%ecx,4), %ymm4
	vpaddq 0x20005184(%ebp,%ecx,4), %ymm4, %ymm4
	vmovdqu %ymm4, 0x200061b8(,%edx,4)
	movdqu -0x5fff6e14(%edi,%edx,2), %xmm2
	paddd 0x20001220(%ebx), %xmm2
	movdqu %xmm2, 0x40001254(%esi)
	movaps 0x60002280(%ebp), %xmm2
	movaps %xmm2, 0x200052b0(%edi)
	vmovdqu 0x42f0(%esi,%ecx,4), %ymm5
	vpaddq 0x20005324(%ebp,%ecx,4), %ymm5, %ymm5
	vmovdqu %ymm5, 0x20006358(,%edx,4)
	movd -0x5fff6c74(%edi,%edx,2), %xmm6
	movd %xmm6, 0x200013c0(%ebx)
	movq 0x400013f4(%esi), %xmm6
	movq %xmm6, 0x60002428(%ebp)
	fldl 0x2000545c(%edi)
	fstpl 0x4490(%esi,%ecx,4)
	flds 0x200054c4(%ebp,%ecx,4)
	fstps 0x200064f8(,%edx,4)
	ljmp $0x33, $long_2
	.code64
long_2:
	above 0x120000000
	above 0x120001000
	above 0x120002000
	above 0x120003000
	above 0x120004000
	above 0x120005000
	above 0x120006000
	above 0x120007000
	above_stack 0x120200700
	movabsq $0x10, %rbx
	movabsq $0xf0301000, %rsi
	movabsq $0x10, %rax
	movabsq $0x20, %rdx
	movabsq $0x120200800, %rsp
	movl $compat_3, 0x20107000
	movw $0x23, 0x20107004
	ljmp *0x20107000
	.code32
compat_3:
	movl $0x2b, %ecx
	movl %ecx, %ds
	movl %ecx, %es
	movl $0x1, %ecx
	lock addb %cl, 0x52f(%esi)
	movl %ecx, 0x201004b0
	setc 0x201004b4
	setz 0x201004b5
	sets 0x201004b6
	seto 0x201004b7
	lock addb $0x25, -0xfcff930(%ebx,%edx,4)
	movl $0, 0x201004b8
	setc 0x201004bc
	setz 0x201004bd
	sets 0x201004be
	seto 0x201004bf
	movl $0x80808080, %ecx
	lock subb %cl, -0xfcff86b(,%edx,8)
	movl %ecx, 0x201004c0
	setc 0x201004c4
	setz 0x201004c5
	sets 0x201004c6
	seto 0x201004c7
	lock subb $0x25, -0xfcffa46(%ebx)
	movl $0, 0x201004c8
	setc 0x201004cc
	setz 0x201004cd
	sets 0x201004ce
	seto 0x201004cf
	movl $0x12345678, %ecx
	lock andb %cl, 0xf03006ff
	movl %ecx, 0x201004d0
	setc 0x201004d4
	setz 0x201004d5
	sets 0x201004d6
	seto 0x201004d7
	lock andb $0x25, 0x630(%esi)
	movl $0, 0x201004d8
	setc 0x201004dc
	setz 0x201004dd
	sets 0x201004de
	seto 0x201004df
	movl $0xcafef00d, %ecx
	lock orb %cl, -0xfcff82b(%ebx,%edx,4)
	movl %ecx, 0x201004e0
	setc 0x201004e4
	setz 0x201004e5
	sets 0x201004e6
	seto 0x201004e7
	lock orb $0x25, -0xfcff766(,%edx,8)
	movl $0, 0x201004e8
	setc 0x201004ec
	setz 0x201004ed
	sets 0x201004ee
	seto 0x201004ef
	movl $0x1, %ecx
	lock xorb %cl, -0xfcff941(%ebx)
	movl %ecx, 0x201004f0
	setc 0x201004f4
	setz 0x201004f5
	sets 0x201004f6
	seto 0x201004f7
	lock xorb $0x25, 0xf0300800
	movl $0, 0x201004f8
	setc 0x201004fc
	setz 0x201004fd
	sets 0x201004fe
	seto 0x201004ff
	movl $0x80808080, %ecx
	lock xaddb %cl, 0x735(%esi)
	movl %ecx, 0x20100500
	setc 0x20100504
	setz 0x20100505
	sets 0x20100506
	seto 0x20100507
	movl $0xffffffff, %ecx
	xchgb %cl, -0xfcff726(%ebx,%edx,4)
	movl %ecx, 0x20100508
	lock incb -0xfcff661(,%edx,8)
	movl $0, 0x20100510
	setc 0x20100514
	setz 0x20100515
	sets 0x20100516
	seto 0x20100517
	lock decb -0xfcff840(%ebx)
	movl $0, 0x20100518
	setc 0x2010051c
	setz 0x2010051d
	sets 0x2010051e
	seto 0x2010051f
	movl $0xcafef00d, %ecx
	lock addw %cx, 0xf0300906
	movl %ecx, 0x20100520
	setc 0x20100524
	setz 0x20100525
	sets 0x20100526
	seto 0x20100527
	lock addw $0x25, 0x838(%esi)
	movl $0, 0x20100528
	setc 0x2010052c
	setz 0x2010052d
	sets 0x2010052e
	seto 0x2010052f
	movl $0x1, %ecx
	lock subw %cx, -0xfcff622(%ebx,%edx,4)
	movl %ecx, 0x20100530
	setc 0x20100534
	setz 0x20100535
	sets 0x20100536
	seto 0x20100537
	lock subw $0x25, -0xfcff560(,%edx,8)
	movl $0, 0x20100538
	setc 0x2010053c
	setz 0x2010053d
	sets 0x2010053e
	seto 0x2010053f
	movl $0x80808080, %ecx
	lock andw %cx, -0xfcff73a(%ebx)
	movl %ecx, 0x20100540
	setc 0x20100544
	setz 0x20100545
	sets 0x20100546
	seto 0x20100547
	lock andw $0x25, 0xf0300a08
	movl $0, 0x20100548
	setc 0x2010054c
	setz 0x2010054d
	sets 0x2010054e
	seto 0x2010054f
	movl $0x12345678, %ecx
	lock orw %cx, 0x93e(%esi)
	movl %ecx, 0x20100550
	setc 0x20100554
	setz 0x20100555
	sets 0x20100556
	seto 0x20100557
	lock orw $0x25, -0xfcff520(%ebx,%edx,4)
	movl $0, 0x20100558
	setc 0x2010055c
	setz 0x2010055d
	sets 0x2010055e
	seto 0x2010055f
	movl $0xcafef00d, %ecx
	lock xorw %cx, -0xfcff45a(,%edx,8)
	movl %ecx, 0x20100560
	setc 0x20100564
	setz 0x20100565
	sets 0x20100566
	seto 0x20100567
	lock xorw $0x25, -0xfcff638(%ebx)
	movl $0, 0x20100568
	setc 0x2010056c
	setz 0x2010056d
	sets 0x2010056e
	seto 0x2010056f
	movl $0x1, %ecx
	lock xaddw %cx, 0xf0300b0e
	movl %ecx, 0x20100570
	setc 0x20100574
	setz 0x20100575
	sets 0x20100576
	seto 0x20100577
	movl $0x7f7f7f7f, %ecx
	xchgw %cx, 0xa40(%esi)
	movl %ecx, 0x20100578
	lock incw -0xfcff41a(%ebx,%edx,4)
	movl $0, 0x20100580
	setc 0x20100584
	setz 0x20100585
	sets 0x20100586
	seto 0x20100587
	lock decw -0xfcff358(,%edx,8)
	movl $0, 0x20100588
	setc 0x2010058c
	setz 0x2010058d
	sets 0x2010058e
	seto 0x2010058f
	movl $0x12345678, %ecx
	lock addl %ecx, -0xfcff534(%ebx)
	movl %ecx, 0x20100590
	setc 0x20100594
	setz 0x20100595
	sets 0x20100596
	seto 0x20100597
	lock addl $0x25, 0xf0300c10
	movl $0, 0x20100598
	setc 0x2010059c
	setz 0x2010059d
	sets 0x2010059e
	seto 0x2010059f
	movl $0xcafef00d, %ecx
	lock subl %ecx, 0xb44(%esi)
	movl %ecx, 0x201005a0
	setc 0x201005a4
	setz 0x201005a5
	sets 0x201005a6
	seto 0x201005a7
	lock subl $0x25, -0xfcff318(%ebx,%edx,4)
	movl $0, 0x201005a8
	setc 0x201005ac
	setz 0x201005ad
	sets 0x201005ae
	seto 0x201005af
	movl $0x1, %ecx
	lock andl %ecx, -0xfcff254(,%edx,8)
	movl %ecx, 0x201005b0
	setc 0x201005b4
	setz 0x201005b5
	sets 0x201005b6
	seto 0x201005b7
	lock andl $0x25, -0xfcff430(%ebx)
	movl $0, 0x201005b8
	setc 0x201005bc
	setz 0x201005bd
	sets 0x201005be
	seto 0x201005bf
	movl $0x80808080, %ecx
	lock orl %ecx, 0xf0300d14
	movl %ecx, 0x201005c0
	setc 0x201005c4
	setz 0x201005c5
	sets 0x201005c6
	seto 0x201005c7
	lock orl $0x25, 0xc48(%esi)
	movl $0, 0x201005c8
	setc 0x201005cc
	setz 0x201005cd
	sets 0x201005ce
	seto 0x201005cf
	movl $0x12345678, %ecx
	lock xorl %ecx, -0xfcff214(%ebx,%edx,4)
	movl %ecx, 0x201005d0
	setc 0x201005d4
	setz 0x201005d5
	sets 0x201005d6
	seto 0x201005d7
	lock xorl $0x25, -0xfcff150(,%edx,8)
	movl $0, 0x201005d8
	setc 0x201005dc
	setz 0x201005dd
	sets 0x201005de
	seto 0x201005df
	movl $0xcafef00d, %ecx
	lock xaddl %ecx, -0xfcff32c(%ebx)
	movl %ecx, 0x201005e0
	setc 0x201005e4
	setz 0x201005e5
	sets 0x201005e6
	seto 0x201005e7
	movl $0x0, %ecx
	xchgl %ecx, 0xf0300e18
	movl %ecx, 0x201005e8
	lock incl 0xd4c(%esi)
	movl $0, 0x201005f0
	setc 0x201005f4
	setz 0x201005f5
	sets 0x201005f6
	seto 0x201005f7
	lock decl -0xfcff110(%ebx,%edx,4)
	movl $0, 0x201005f8
	setc 0x201005fc
	setz 0x201005fd
	sets 0x201005fe
	seto 0x201005ff
	lock btsl $13, -0xfcff04c(,%edx,8)
	setc 0x20100600
	lock btrl $13, -0xfcff228(%ebx)
	setc 0x20100608
	lock btcl $13, 0xf0300f1c
	setc 0x20100610
	btl $13, 0xe50(%esi)
	setc 0x20100618
	movdqu -0xfcff00c(%ebx,%edx,4), %xmm0
	paddd -0xfcfef50(,%edx,8), %xmm0
	movdqu %xmm0, -0xfcff124(%ebx)
	movaps 0xf0300120, %xmm0
	movaps %xmm0, 0x50(%esi)
	vmovdqu -0xfcffe08(%ebx,%edx,4), %ymm3
	vpaddq -0xfcffd44(,%edx,8), %ymm3, %ymm3
	vmovdqu %ymm3, -0xfcfff20(%ebx)
	movdqu 0xf0300224, %xmm1
	paddd 0x150(%esi), %xmm1
	movdqu %xmm1, -0xfcffd04(%ebx,%edx,4)
	movaps -0xfcffc40(,%edx,8), %xmm1
	movaps %xmm1, -0xfcffe20(%ebx)
	vmovdqu 0xf0300328, %ymm4
	vpaddq 0x25c(%esi), %ymm4, %ymm4
	vmovdqu %ymm4, -0xfcffc00(%ebx,%edx,4)
	movdqu -0xfcffb3c(,%edx,8), %xmm2
	paddd -0xfcffd20(%ebx), %xmm2
	movdqu %xmm2, 0xf030042c
	movaps 0x360(%esi), %xmm2
	movaps %xmm2, -0xfcffb00(%ebx,%edx,4)
	vmovdqu -0xfcffa38(,%edx,8), %ymm5
	vpaddq -0xfcffc14(%ebx), %ymm5, %ymm5
	vmovdqu %ymm5, 0xf0300530
	movd 0x464(%esi), %xmm6
	movd %xmm6, -0xfcff9f8(%ebx,%edx,4)
	movq -0xfcff934(,%edx,8), %xmm6
	movq %xmm6, -0xfcffb10(%ebx)
	fldl 0xf0300634
	fstpl 0x568(%esi)
	flds -0xfcff8f4(%ebx,%edx,4)
	fstps -0xfcff830(,%edx,8)
	ljmp $0x33, $long_3
	.code64
long_3:
	above 0x120000000
	above 0x120001000
	above 0x120002000
	above 0x120003000
	above 0x120004000
	above 0x120005000
	above 0x120006000
	above 0x120007000
	above_stack 0x120200700
	movabsq $0x100000040, %rcx
	movabsq $0x120001400, %rsi
	movabsq $0x120003800, %rdi
	movabsq $0x120002100, %rbx
	movabsq $0x120200800, %rsp
	movl $compat_4, 0x20107000
	movw $0x23, 0x20107004
	ljmp *0x20107000
	.code32
compat_4:
	movl $0x2b, %eax
	movl %eax, %ds
	movl %eax, %es
	cld
	rep movsl
	movl %esi, 0x20100620
	movl %edi, 0x20100628
	movl %ecx, 0x20100630
	movl %eax, 0x20100638
	movl $0x21, %ecx
	rep movsw
	movl %esi, 0x20100640
	movl %edi, 0x20100648
	movl %ecx, 0x20100650
	movl %eax, 0x20100658
	movl $0x13, %ecx
	rep movsb
	movl %esi, 0x20100660
	movl %edi, 0x20100668
	movl %ecx, 0x20100670
	movl %eax, 0x20100678
	movl $0x11, %ecx
	movl $0x0badf00d, %eax
	rep stosl
	movl %esi, 0x20100680
	movl %edi, 0x20100688
	movl %ecx, 0x20100690
	movl %eax, 0x20100698
	lodsl
	movl %esi, 0x201006a0
	movl %edi, 0x201006a8
	movl %ecx, 0x201006b0
	movl %eax, 0x201006b8
	movl %ebx, %esi
	movl %ebx, %edi
	addl $0x40, %edi
	movl $0x20, %ecx
	repe cmpsb
	movl $0, 0x201006c0
	setc 0x201006c4
	setz 0x201006c5
	sets 0x201006c6
	seto 0x201006c7
	movl %esi, 0x201006c8
	movl %edi, 0x201006d0
	movl %ecx, 0x201006d8
	movl %eax, 0x201006e0
	movl $0x80, %ecx
	repne scasb
	movl $0, 0x201006e8
	setc 0x201006ec
	setz 0x201006ed
	sets 0x201006ee
	seto 0x201006ef
	movl %esi, 0x201006f0
	movl %edi, 0x201006f8
	movl %ecx, 0x20100700
	movl %eax, 0x20100708
	ljmp $0x33, $long_4
	.code64
long_4:
	movabsq $0x20100000, %rsi
	movl $57, %ecx
	xorl %r8d, %r8d
1:	imulq $0x1000193, %r8, %r8
	addq (%rsi), %r8
	addq $8, %rsi
	decl %ecx
	jnz 1b
	movabsq $0x201001c8, %rsi
	movl $57, %ecx
	xorl %r9d, %r9d
1:	imulq $0x1000193, %r9, %r9
	addq (%rsi), %r9
	addq $8, %rsi
	decl %ecx
	jnz 1b
	movabsq $0x20100390, %rsi
	movl $57, %ecx
	xorl %r10d, %r10d
1:	imulq $0x1000193, %r10, %r10
	addq (%rsi), %r10
	addq $8, %rsi
	decl %ecx
	jnz 1b
	movabsq $0x20100558, %rsi
	movl $57, %ecx
	xorl %r11d, %r11d
1:	imulq $0x1000193, %r11, %r11
	addq (%rsi), %r11
	addq $8, %rsi
	decl %ecx
	jnz 1b
	movabsq $0x20000000, %rsi
	movl $4096, %ecx
	xorl %r12d, %r12d
1:	imulq $0x1000193, %r12, %r12
	addq (%rsi), %r12
	addq $8, %rsi
	decl %ecx
	jnz 1b
	movabsq $0x120000000, %rsi
	movl $4096, %ecx
	xorl %r13d, %r13d
1:	imulq $0x1000193, %r13, %r13
	addq (%rsi), %r13
	addq $8, %rsi
	decl %ecx
	jnz 1b
	movabsq $0x20200000, %rsi
	movl $512, %ecx
	xorl %r14d, %r14d
1:	imulq $0x1000193, %r14, %r14
	addq (%rsi), %r14
	addq $8, %rsi
	decl %ecx
	jnz 1b
	movabsq $0x120200000, %rsi
	movl $512, %ecx
	xorl %r15d, %r15d
1:	imulq $0x1000193, %r15, %r15
	addq (%rsi), %r15
	addq $8, %rsi
	decl %ecx
	jnz 1b
	movabsq $0xf0300000, %rsi
	movl $1024, %ecx
	xorl %ebx, %ebx
1:	imulq $0x1000193, %rbx, %rbx
	addq (%rsi), %rbx
	addq $8, %rsi
	decl %ecx
	jnz 1b
	xorl %eax, %eax
	xorl %ecx, %ecx
	xorl %edx, %edx
	xorl %esi, %esi
	xorl %edi, %edi
	xorl %ebp, %ebp
	hlt
