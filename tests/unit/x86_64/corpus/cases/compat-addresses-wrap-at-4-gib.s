/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Compatibility-mode addresses are 32 bits wide: a base, scaled index and
 * displacement wrap at 4 GiB, and what 64-bit code left above bit 31 of a
 * register is not part of them (SDM vol. 1 3.3.5, 3.6). The pages 4 GiB
 * above the data are mapped with other contents and read and written by
 * 64-bit code before each turn of 32-bit code, so a form that looked up
 * a longer address would find them. Each turn keeps other registers above
 * 4 GiB, or sums that carry out of bit 31, or a displacement with bit 31
 * set, and runs MOV, MOVZX, MOVSX, ADD, SUB, AND, OR, XOR, CMP, TEST,
 * LEA, PUSH and POP at each width in every memory and immediate form.
 * A last turn gives FS and GS bases, so the base plus the offset wraps
 * too, and runs 16-bit addressing (67h), after 64-bit code has used 67h
 * itself.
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
    "RBX": "0xa4304e24b996d282",
    "R8": "0x34ece6fc8776f8ef",
    "R9": "0x4067c115f48fb283",
    "R10": "0x3e100e797cb90a3e",
    "R11": "0x4e5ba9e80471c9e4",
    "R12": "0xfce5dddb61dec216",
    "R13": "0x82a47e3881a73551",
    "R14": "0xf0cde0737cb40ec1",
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
	movb 0x35(%edi), %al
	movl %eax, 0x20100000
	movl $0x7f7f7f7f, %eax
	movb %al, -0x16(%ebx,%edx,4)
	movl %eax, 0x20100008
	movl $0x80808080, %eax
	movb -0x61(%edi,%edx,8), %al
	movl %eax, 0x20100010
	movl $0xffffffff, %eax
	movb %al, 0xc0(%esi,%ecx,1)
	movl %eax, 0x20100018
	movb $0x78, 0xf5(%ebp,%ecx,1)
	movl $0x7fffffff, %eax
	movb -0x38(%esp), %al
	movl %eax, 0x20100020
	movl $0xcafef00d, %eax
	movb %al, -0xac(%esp,%edx,4)
	movl %eax, 0x20100028
	movl $0x0, %eax
	movb 0x1a0(%ebx), %ah
	movl %eax, 0x20100030
	movl $0x1, %eax
	movb %ah, 0x1d5(%edi)
	movl %eax, 0x20100038
	movl $0x7f7f7f7f, %eax
	movb 0x18a(%ebx,%edx,4), %ah
	movl %eax, 0x20100040
	movl $0x80808080, %eax
	movb %ah, 0x13f(%edi,%edx,8)
	movl %eax, 0x20100048
	movb $0xff, 0x260(%esi,%ecx,1)
	movl $0x12345678, %eax
	movb -0x64(%esp,%edx,4), %ah
	movl %eax, 0x20100050
	movl $0x7fffffff, %eax
	movb %ah, 0x28(%esp)
	movl %eax, 0x20100058
	movl $0xcafef00d, %eax
	movw 0x200052fe(,%ecx,1), %ax
	movl %eax, 0x20100060
	movl $0x0, %eax
	movw %ax, 0x340(%ebx)
	movl %eax, 0x20100068
	movl $0x1, %eax
	movw 0x376(%edi), %ax
	movl %eax, 0x20100070
	movl $0x7f7f7f7f, %eax
	movw %ax, 0x328(%ebx,%edx,4)
	movl %eax, 0x20100078
	movw $0x8080, 0x2de(%edi,%edx,8)
	movl $0xffffffff, %eax
	movw 0x70(%esp), %ax
	movl %eax, 0x20100080
	movl $0x12345678, %eax
	movw %ax, -0x4(%esp,%edx,4)
	movl %eax, 0x20100088
	movl $0x7fffffff, %eax
	movl 0x4438(%ebx,%edx,2), %eax
	movl %eax, 0x20100090
	movl $0xcafef00d, %eax
	movl %eax, 0x2000549c(,%ecx,1)
	movl %eax, 0x20100098
	movl $0x0, %eax
	movl 0x4e0(%ebx), %eax
	movl %eax, 0x201000a0
	movl $0x1, %eax
	movl %eax, 0x514(%edi)
	movl %eax, 0x201000a8
	movl $0x7f7f7f7f, 0x4c8(%ebx,%edx,4)
	movl $0x80808080, %eax
	movl -0xbc(%esp,%edx,4), %eax
	movl %eax, 0x201000b0
	movl $0xffffffff, %eax
	movl %eax, -0x30(%esp)
	movl %eax, 0x201000b8
	movzbl 0x5d5(%ebp,%ecx,1), %eax
	movl %eax, 0x201000c0
	movzbl 0x45da(%ebx,%edx,2), %eax
	movl %eax, 0x201000c8
	movzbl -0x8c(%esp,%edx,4), %eax
	movl %eax, 0x201000d0
	movsbl 0x680(%ebx), %eax
	movl %eax, 0x201000d8
	movsbl 0x6b5(%edi), %eax
	movl %eax, 0x201000e0
	movsbl 0x18(%esp), %eax
	movl %eax, 0x201000e8
	movzwl 0x61e(%edi,%edx,8), %eax
	movl %eax, 0x201000f0
	movzwl 0x740(%esi,%ecx,1), %eax
	movl %eax, 0x201000f8
	movzwl -0x44(%esp,%edx,4), %eax
	movl %eax, 0x20100100
	movswl 0x4778(%ebx,%edx,2), %eax
	movl %eax, 0x20100108
	movswl 0x200057de(,%ecx,1), %eax
	movl %eax, 0x20100110
	movswl 0x60(%esp), %eax
	movl %eax, 0x20100118
	movl $0x1, %eax
	addb 0x855(%edi), %ah
	movl %eax, 0x20100120
	setc 0x20100124
	setz 0x20100125
	sets 0x20100126
	seto 0x20100127
	movl $0x7f7f7f7f, %eax
	addb %ah, 0x80a(%ebx,%edx,4)
	movl %eax, 0x20100128
	setc 0x2010012c
	setz 0x2010012d
	sets 0x2010012e
	seto 0x2010012f
	addb $0x25, 0x7bf(%edi,%edx,8)
	movl $0, 0x20100130
	setc 0x20100134
	setz 0x20100135
	sets 0x20100136
	seto 0x20100137
	addb $0x81, 0x8e0(%esi,%ecx,1)
	movl $0, 0x20100138
	setc 0x2010013c
	setz 0x2010013d
	sets 0x2010013e
	seto 0x2010013f
	movl $0x12345678, %eax
	addb -0xe4(%esp,%edx,4), %ah
	movl %eax, 0x20100140
	setc 0x20100144
	setz 0x20100145
	sets 0x20100146
	seto 0x20100147
	movl $0x7fffffff, %eax
	addb %ah, -0x58(%esp)
	movl %eax, 0x20100148
	setc 0x2010014c
	setz 0x2010014d
	sets 0x2010014e
	seto 0x2010014f
	movl $0xcafef00d, %eax
	addw 0x2000597e(,%ecx,1), %ax
	movl %eax, 0x20100150
	setc 0x20100154
	setz 0x20100155
	sets 0x20100156
	seto 0x20100157
	movl $0x0, %eax
	addw %ax, 0x9c0(%ebx)
	movl %eax, 0x20100158
	setc 0x2010015c
	setz 0x2010015d
	sets 0x2010015e
	seto 0x2010015f
	addw $0x25, 0x9f6(%edi)
	movl $0, 0x20100160
	setc 0x20100164
	setz 0x20100165
	sets 0x20100166
	seto 0x20100167
	addw $0x81, 0x9a8(%ebx,%edx,4)
	movl $0, 0x20100168
	setc 0x2010016c
	setz 0x2010016d
	sets 0x2010016e
	seto 0x2010016f
	movl $0x80808080, %eax
	addw -0x9c(%esp,%edx,4), %ax
	movl %eax, 0x20100170
	setc 0x20100174
	setz 0x20100175
	sets 0x20100176
	seto 0x20100177
	movl $0xffffffff, %eax
	addw %ax, -0x10(%esp)
	movl %eax, 0x20100178
	setc 0x2010017c
	setz 0x2010017d
	sets 0x2010017e
	seto 0x2010017f
	movl $0x12345678, %eax
	addl 0xab4(%ebp,%ecx,1), %eax
	movl %eax, 0x20100180
	setc 0x20100184
	setz 0x20100185
	sets 0x20100186
	seto 0x20100187
	movl $0x7fffffff, %eax
	addl %eax, 0x4ab8(%ebx,%edx,2)
	movl %eax, 0x20100188
	setc 0x2010018c
	setz 0x2010018d
	sets 0x2010018e
	seto 0x2010018f
	addl $0x25, 0x20005b1c(,%ecx,1)
	movl $0, 0x20100190
	setc 0x20100194
	setz 0x20100195
	sets 0x20100196
	seto 0x20100197
	addl $0x12345678, 0xb60(%ebx)
	movl $0, 0x20100198
	setc 0x2010019c
	setz 0x2010019d
	sets 0x2010019e
	seto 0x2010019f
	movl $0x1, %eax
	addl -0x54(%esp,%edx,4), %eax
	movl %eax, 0x201001a0
	setc 0x201001a4
	setz 0x201001a5
	sets 0x201001a6
	seto 0x201001a7
	movl $0x7f7f7f7f, %eax
	addl %eax, 0x38(%esp)
	movl %eax, 0x201001a8
	setc 0x201001ac
	setz 0x201001ad
	sets 0x201001ae
	seto 0x201001af
	movl $0x80808080, %eax
	subb 0xaff(%edi,%edx,8), %ah
	movl %eax, 0x201001b0
	setc 0x201001b4
	setz 0x201001b5
	sets 0x201001b6
	seto 0x201001b7
	movl $0xffffffff, %eax
	subb %ah, 0xc20(%esi,%ecx,1)
	movl %eax, 0x201001b8
	setc 0x201001bc
	setz 0x201001bd
	sets 0x201001be
	seto 0x201001bf
	subb $0x25, 0xc55(%ebp,%ecx,1)
	movl $0, 0x201001c0
	setc 0x201001c4
	setz 0x201001c5
	sets 0x201001c6
	seto 0x201001c7
	subb $0x81, 0x4c5a(%ebx,%edx,2)
	movl $0, 0x201001c8
	setc 0x201001cc
	setz 0x201001cd
	sets 0x201001ce
	seto 0x201001cf
	movl $0xcafef00d, %eax
	subb -0xc(%esp,%edx,4), %ah
	movl %eax, 0x201001d0
	setc 0x201001d4
	setz 0x201001d5
	sets 0x201001d6
	seto 0x201001d7
	movl $0x0, %eax
	subb %ah, -0x80(%esp)
	movl %eax, 0x201001d8
	setc 0x201001dc
	setz 0x201001dd
	sets 0x201001de
	seto 0x201001df
	movl $0x1, %eax
	subw 0xd36(%edi), %ax
	movl %eax, 0x201001e0
	setc 0x201001e4
	setz 0x201001e5
	sets 0x201001e6
	seto 0x201001e7
	movl $0x7f7f7f7f, %eax
	subw %ax, 0xce8(%ebx,%edx,4)
	movl %eax, 0x201001e8
	setc 0x201001ec
	setz 0x201001ed
	sets 0x201001ee
	seto 0x201001ef
	subw $0x25, 0xc9e(%edi,%edx,8)
	movl $0, 0x201001f0
	setc 0x201001f4
	setz 0x201001f5
	sets 0x201001f6
	seto 0x201001f7
	subw $0x81, 0xdc0(%esi,%ecx,1)
	movl $0, 0x201001f8
	setc 0x201001fc
	setz 0x201001fd
	sets 0x201001fe
	seto 0x201001ff
	movl $0x12345678, %eax
	subw -0xc4(%esp,%edx,4), %ax
	movl %eax, 0x20100200
	setc 0x20100204
	setz 0x20100205
	sets 0x20100206
	seto 0x20100207
	movl $0x7fffffff, %eax
	subw %ax, -0x38(%esp)
	movl %eax, 0x20100208
	setc 0x2010020c
	setz 0x2010020d
	sets 0x2010020e
	seto 0x2010020f
	movl $0xcafef00d, %eax
	subl 0x20005e5c(,%ecx,1), %eax
	movl %eax, 0x20100210
	setc 0x20100214
	setz 0x20100215
	sets 0x20100216
	seto 0x20100217
	movl $0x0, %eax
	subl %eax, 0xea0(%ebx)
	movl %eax, 0x20100218
	setc 0x2010021c
	setz 0x2010021d
	sets 0x2010021e
	seto 0x2010021f
	subl $0x25, 0xed4(%edi)
	movl $0, 0x20100220
	setc 0x20100224
	setz 0x20100225
	sets 0x20100226
	seto 0x20100227
	subl $0x12345678, -0x78(%ebx,%edx,4)
	movl $0, 0x20100228
	setc 0x2010022c
	setz 0x2010022d
	sets 0x2010022e
	seto 0x2010022f
	movl $0x80808080, %eax
	subl -0x7c(%esp,%edx,4), %eax
	movl %eax, 0x20100230
	setc 0x20100234
	setz 0x20100235
	sets 0x20100236
	seto 0x20100237
	movl $0xffffffff, %eax
	subl %eax, 0x10(%esp)
	movl %eax, 0x20100238
	setc 0x2010023c
	setz 0x2010023d
	sets 0x2010023e
	seto 0x2010023f
	movl $0x12345678, %eax
	andb 0x95(%ebp,%ecx,1), %ah
	movl %eax, 0x20100240
	setc 0x20100244
	setz 0x20100245
	sets 0x20100246
	seto 0x20100247
	movl $0x7fffffff, %eax
	andb %ah, 0x409a(%ebx,%edx,2)
	movl %eax, 0x20100248
	setc 0x2010024c
	setz 0x2010024d
	sets 0x2010024e
	seto 0x2010024f
	andb $0x25, 0x200050ff(,%ecx,1)
	movl $0, 0x20100250
	setc 0x20100254
	setz 0x20100255
	sets 0x20100256
	seto 0x20100257
	andb $0x81, 0x140(%ebx)
	movl $0, 0x20100258
	setc 0x2010025c
	setz 0x2010025d
	sets 0x2010025e
	seto 0x2010025f
	movl $0x1, %eax
	andb -0x34(%esp,%edx,4), %ah
	movl %eax, 0x20100260
	setc 0x20100264
	setz 0x20100265
	sets 0x20100266
	seto 0x20100267
	movl $0x7f7f7f7f, %eax
	andb %ah, 0x58(%esp)
	movl %eax, 0x20100268
	setc 0x2010026c
	setz 0x2010026d
	sets 0x2010026e
	seto 0x2010026f
	movl $0x80808080, %eax
	andw 0xde(%edi,%edx,8), %ax
	movl %eax, 0x20100270
	setc 0x20100274
	setz 0x20100275
	sets 0x20100276
	seto 0x20100277
	movl $0xffffffff, %eax
	andw %ax, 0x200(%esi,%ecx,1)
	movl %eax, 0x20100278
	setc 0x2010027c
	setz 0x2010027d
	sets 0x2010027e
	seto 0x2010027f
	andw $0x25, 0x236(%ebp,%ecx,1)
	movl $0, 0x20100280
	setc 0x20100284
	setz 0x20100285
	sets 0x20100286
	seto 0x20100287
	andw $0x81, 0x4238(%ebx,%edx,2)
	movl $0, 0x20100288
	setc 0x2010028c
	setz 0x2010028d
	sets 0x2010028e
	seto 0x2010028f
	movl $0xcafef00d, %eax
	andw -0xec(%esp,%edx,4), %ax
	movl %eax, 0x20100290
	setc 0x20100294
	setz 0x20100295
	sets 0x20100296
	seto 0x20100297
	movl $0x0, %eax
	andw %ax, -0x60(%esp)
	movl %eax, 0x20100298
	setc 0x2010029c
	setz 0x2010029d
	sets 0x2010029e
	seto 0x2010029f
	movl $0x1, %eax
	andl 0x314(%edi), %eax
	movl %eax, 0x201002a0
	setc 0x201002a4
	setz 0x201002a5
	sets 0x201002a6
	seto 0x201002a7
	movl $0x7f7f7f7f, %eax
	andl %eax, 0x2c8(%ebx,%edx,4)
	movl %eax, 0x201002a8
	setc 0x201002ac
	setz 0x201002ad
	sets 0x201002ae
	seto 0x201002af
	andl $0x25, 0x27c(%edi,%edx,8)
	movl $0, 0x201002b0
	setc 0x201002b4
	setz 0x201002b5
	sets 0x201002b6
	seto 0x201002b7
	andl $0x12345678, 0x3a0(%esi,%ecx,1)
	movl $0, 0x201002b8
	setc 0x201002bc
	setz 0x201002bd
	sets 0x201002be
	seto 0x201002bf
	movl $0x12345678, %eax
	andl -0xa4(%esp,%edx,4), %eax
	movl %eax, 0x201002c0
	setc 0x201002c4
	setz 0x201002c5
	sets 0x201002c6
	seto 0x201002c7
	movl $0x7fffffff, %eax
	andl %eax, -0x18(%esp)
	movl %eax, 0x201002c8
	setc 0x201002cc
	setz 0x201002cd
	sets 0x201002ce
	seto 0x201002cf
	movl $0xcafef00d, %eax
	orb 0x2000543f(,%ecx,1), %ah
	movl %eax, 0x201002d0
	setc 0x201002d4
	setz 0x201002d5
	sets 0x201002d6
	seto 0x201002d7
	movl $0x0, %eax
	orb %ah, 0x480(%ebx)
	movl %eax, 0x201002d8
	setc 0x201002dc
	setz 0x201002dd
	sets 0x201002de
	seto 0x201002df
	orb $0x25, 0x4b5(%edi)
	movl $0, 0x201002e0
	setc 0x201002e4
	setz 0x201002e5
	sets 0x201002e6
	seto 0x201002e7
	orb $0x81, 0x46a(%ebx,%edx,4)
	movl $0, 0x201002e8
	setc 0x201002ec
	setz 0x201002ed
	sets 0x201002ee
	seto 0x201002ef
	movl $0x80808080, %eax
	orb -0x5c(%esp,%edx,4), %ah
	movl %eax, 0x201002f0
	setc 0x201002f4
	setz 0x201002f5
	sets 0x201002f6
	seto 0x201002f7
	movl $0xffffffff, %eax
	orb %ah, 0x30(%esp)
	movl %eax, 0x201002f8
	setc 0x201002fc
	setz 0x201002fd
	sets 0x201002fe
	seto 0x201002ff
	movl $0x12345678, %eax
	orw 0x576(%ebp,%ecx,1), %ax
	movl %eax, 0x20100300
	setc 0x20100304
	setz 0x20100305
	sets 0x20100306
	seto 0x20100307
	movl $0x7fffffff, %eax
	orw %ax, 0x4578(%ebx,%edx,2)
	movl %eax, 0x20100308
	setc 0x2010030c
	setz 0x2010030d
	sets 0x2010030e
	seto 0x2010030f
	orw $0x25, 0x200055de(,%ecx,1)
	movl $0, 0x20100310
	setc 0x20100314
	setz 0x20100315
	sets 0x20100316
	seto 0x20100317
	orw $0x81, 0x620(%ebx)
	movl $0, 0x20100318
	setc 0x2010031c
	setz 0x2010031d
	sets 0x2010031e
	seto 0x2010031f
	movl $0x1, %eax
	orw -0x14(%esp,%edx,4), %ax
	movl %eax, 0x20100320
	setc 0x20100324
	setz 0x20100325
	sets 0x20100326
	seto 0x20100327
	movl $0x7f7f7f7f, %eax
	orw %ax, 0x78(%esp)
	movl %eax, 0x20100328
	setc 0x2010032c
	setz 0x2010032d
	sets 0x2010032e
	seto 0x2010032f
	movl $0x80808080, %eax
	orl 0x5bc(%edi,%edx,8), %eax
	movl %eax, 0x20100330
	setc 0x20100334
	setz 0x20100335
	sets 0x20100336
	seto 0x20100337
	movl $0xffffffff, %eax
	orl %eax, 0x6e0(%esi,%ecx,1)
	movl %eax, 0x20100338
	setc 0x2010033c
	setz 0x2010033d
	sets 0x2010033e
	seto 0x2010033f
	orl $0x25, 0x714(%ebp,%ecx,1)
	movl $0, 0x20100340
	setc 0x20100344
	setz 0x20100345
	sets 0x20100346
	seto 0x20100347
	orl $0x12345678, 0x4718(%ebx,%edx,2)
	movl $0, 0x20100348
	setc 0x2010034c
	setz 0x2010034d
	sets 0x2010034e
	seto 0x2010034f
	movl $0xcafef00d, %eax
	orl -0xcc(%esp,%edx,4), %eax
	movl %eax, 0x20100350
	setc 0x20100354
	setz 0x20100355
	sets 0x20100356
	seto 0x20100357
	movl $0x0, %eax
	orl %eax, -0x40(%esp)
	movl %eax, 0x20100358
	setc 0x2010035c
	setz 0x2010035d
	sets 0x2010035e
	seto 0x2010035f
	movl $0x1, %eax
	xorb 0x7f5(%edi), %ah
	movl %eax, 0x20100360
	setc 0x20100364
	setz 0x20100365
	sets 0x20100366
	seto 0x20100367
	movl $0x7f7f7f7f, %eax
	xorb %ah, 0x7aa(%ebx,%edx,4)
	movl %eax, 0x20100368
	setc 0x2010036c
	setz 0x2010036d
	sets 0x2010036e
	seto 0x2010036f
	xorb $0x25, 0x75f(%edi,%edx,8)
	movl $0, 0x20100370
	setc 0x20100374
	setz 0x20100375
	sets 0x20100376
	seto 0x20100377
	xorb $0x81, 0x880(%esi,%ecx,1)
	movl $0, 0x20100378
	setc 0x2010037c
	setz 0x2010037d
	sets 0x2010037e
	seto 0x2010037f
	movl $0x12345678, %eax
	xorb -0x84(%esp,%edx,4), %ah
	movl %eax, 0x20100380
	setc 0x20100384
	setz 0x20100385
	sets 0x20100386
	seto 0x20100387
	movl $0x7fffffff, %eax
	xorb %ah, 0x8(%esp)
	movl %eax, 0x20100388
	setc 0x2010038c
	setz 0x2010038d
	sets 0x2010038e
	seto 0x2010038f
	movl $0xcafef00d, %eax
	xorw 0x2000591e(,%ecx,1), %ax
	movl %eax, 0x20100390
	setc 0x20100394
	setz 0x20100395
	sets 0x20100396
	seto 0x20100397
	movl $0x0, %eax
	xorw %ax, 0x960(%ebx)
	movl %eax, 0x20100398
	setc 0x2010039c
	setz 0x2010039d
	sets 0x2010039e
	seto 0x2010039f
	xorw $0x25, 0x996(%edi)
	movl $0, 0x201003a0
	setc 0x201003a4
	setz 0x201003a5
	sets 0x201003a6
	seto 0x201003a7
	xorw $0x81, 0x948(%ebx,%edx,4)
	movl $0, 0x201003a8
	setc 0x201003ac
	setz 0x201003ad
	sets 0x201003ae
	seto 0x201003af
	movl $0x80808080, %eax
	xorw -0x3c(%esp,%edx,4), %ax
	movl %eax, 0x201003b0
	setc 0x201003b4
	setz 0x201003b5
	sets 0x201003b6
	seto 0x201003b7
	movl $0xffffffff, %eax
	xorw %ax, 0x50(%esp)
	movl %eax, 0x201003b8
	setc 0x201003bc
	setz 0x201003bd
	sets 0x201003be
	seto 0x201003bf
	movl $0x12345678, %eax
	xorl 0xa54(%ebp,%ecx,1), %eax
	movl %eax, 0x201003c0
	setc 0x201003c4
	setz 0x201003c5
	sets 0x201003c6
	seto 0x201003c7
	movl $0x7fffffff, %eax
	xorl %eax, 0x4a58(%ebx,%edx,2)
	movl %eax, 0x201003c8
	setc 0x201003cc
	setz 0x201003cd
	sets 0x201003ce
	seto 0x201003cf
	xorl $0x25, 0x20005abc(,%ecx,1)
	movl $0, 0x201003d0
	setc 0x201003d4
	setz 0x201003d5
	sets 0x201003d6
	seto 0x201003d7
	xorl $0x12345678, 0xb00(%ebx)
	movl $0, 0x201003d8
	setc 0x201003dc
	setz 0x201003dd
	sets 0x201003de
	seto 0x201003df
	movl $0x1, %eax
	xorl -0xf4(%esp,%edx,4), %eax
	movl %eax, 0x201003e0
	setc 0x201003e4
	setz 0x201003e5
	sets 0x201003e6
	seto 0x201003e7
	movl $0x7f7f7f7f, %eax
	xorl %eax, -0x68(%esp)
	movl %eax, 0x201003e8
	setc 0x201003ec
	setz 0x201003ed
	sets 0x201003ee
	seto 0x201003ef
	movl $0x80808080, %eax
	cmpb 0xa9f(%edi,%edx,8), %ah
	movl %eax, 0x201003f0
	setc 0x201003f4
	setz 0x201003f5
	sets 0x201003f6
	seto 0x201003f7
	movl $0xffffffff, %eax
	cmpb %ah, 0xbc0(%esi,%ecx,1)
	movl %eax, 0x201003f8
	setc 0x201003fc
	setz 0x201003fd
	sets 0x201003fe
	seto 0x201003ff
	cmpb $0x25, 0xbf5(%ebp,%ecx,1)
	movl $0, 0x20100400
	setc 0x20100404
	setz 0x20100405
	sets 0x20100406
	seto 0x20100407
	cmpb $0x81, 0x4bfa(%ebx,%edx,2)
	movl $0, 0x20100408
	setc 0x2010040c
	setz 0x2010040d
	sets 0x2010040e
	seto 0x2010040f
	movl $0xcafef00d, %eax
	cmpb -0xac(%esp,%edx,4), %ah
	movl %eax, 0x20100410
	setc 0x20100414
	setz 0x20100415
	sets 0x20100416
	seto 0x20100417
	movl $0x0, %eax
	cmpb %ah, -0x20(%esp)
	movl %eax, 0x20100418
	setc 0x2010041c
	setz 0x2010041d
	sets 0x2010041e
	seto 0x2010041f
	movl $0x1, %eax
	cmpw 0xcd6(%edi), %ax
	movl %eax, 0x20100420
	setc 0x20100424
	setz 0x20100425
	sets 0x20100426
	seto 0x20100427
	movl $0x7f7f7f7f, %eax
	cmpw %ax, 0xc88(%ebx,%edx,4)
	movl %eax, 0x20100428
	setc 0x2010042c
	setz 0x2010042d
	sets 0x2010042e
	seto 0x2010042f
	cmpw $0x25, 0xc3e(%edi,%edx,8)
	movl $0, 0x20100430
	setc 0x20100434
	setz 0x20100435
	sets 0x20100436
	seto 0x20100437
	cmpw $0x81, 0xd60(%esi,%ecx,1)
	movl $0, 0x20100438
	setc 0x2010043c
	setz 0x2010043d
	sets 0x2010043e
	seto 0x2010043f
	movl $0x12345678, %eax
	cmpw -0x64(%esp,%edx,4), %ax
	movl %eax, 0x20100440
	setc 0x20100444
	setz 0x20100445
	sets 0x20100446
	seto 0x20100447
	movl $0x7fffffff, %eax
	cmpw %ax, 0x28(%esp)
	movl %eax, 0x20100448
	setc 0x2010044c
	setz 0x2010044d
	sets 0x2010044e
	seto 0x2010044f
	movl $0xcafef00d, %eax
	cmpl 0x20005dfc(,%ecx,1), %eax
	movl %eax, 0x20100450
	setc 0x20100454
	setz 0x20100455
	sets 0x20100456
	seto 0x20100457
	movl $0x0, %eax
	cmpl %eax, 0xe40(%ebx)
	movl %eax, 0x20100458
	setc 0x2010045c
	setz 0x2010045d
	sets 0x2010045e
	seto 0x2010045f
	cmpl $0x25, 0xe74(%edi)
	movl $0, 0x20100460
	setc 0x20100464
	setz 0x20100465
	sets 0x20100466
	seto 0x20100467
	cmpl $0x12345678, 0xe28(%ebx,%edx,4)
	movl $0, 0x20100468
	setc 0x2010046c
	setz 0x2010046d
	sets 0x2010046e
	seto 0x2010046f
	movl $0x80808080, %eax
	cmpl -0x1c(%esp,%edx,4), %eax
	movl %eax, 0x20100470
	setc 0x20100474
	setz 0x20100475
	sets 0x20100476
	seto 0x20100477
	movl $0xffffffff, %eax
	cmpl %eax, 0x70(%esp)
	movl %eax, 0x20100478
	setc 0x2010047c
	setz 0x2010047d
	sets 0x2010047e
	seto 0x2010047f
	movl $0x12345678, %eax
	testb %ah, 0x35(%ebp,%ecx,1)
	movl %eax, 0x20100480
	setc 0x20100484
	setz 0x20100485
	sets 0x20100486
	seto 0x20100487
	movl $0x7fffffff, %eax
	testb %ah, 0x403a(%ebx,%edx,2)
	movl %eax, 0x20100488
	setc 0x2010048c
	setz 0x2010048d
	sets 0x2010048e
	seto 0x2010048f
	testb $0x25, 0x2000509f(,%ecx,1)
	movl $0, 0x20100490
	setc 0x20100494
	setz 0x20100495
	sets 0x20100496
	seto 0x20100497
	testb $0x81, 0xe0(%ebx)
	movl $0, 0x20100498
	setc 0x2010049c
	setz 0x2010049d
	sets 0x2010049e
	seto 0x2010049f
	movl $0x1, %eax
	testb %ah, -0xd4(%esp,%edx,4)
	movl %eax, 0x201004a0
	setc 0x201004a4
	setz 0x201004a5
	sets 0x201004a6
	seto 0x201004a7
	movl $0x7f7f7f7f, %eax
	testb %ah, -0x48(%esp)
	movl %eax, 0x201004a8
	setc 0x201004ac
	setz 0x201004ad
	sets 0x201004ae
	seto 0x201004af
	movl $0x80808080, %eax
	testw %ax, 0x7e(%edi,%edx,8)
	movl %eax, 0x201004b0
	setc 0x201004b4
	setz 0x201004b5
	sets 0x201004b6
	seto 0x201004b7
	movl $0xffffffff, %eax
	testw %ax, 0x1a0(%esi,%ecx,1)
	movl %eax, 0x201004b8
	setc 0x201004bc
	setz 0x201004bd
	sets 0x201004be
	seto 0x201004bf
	testw $0x25, 0x1d6(%ebp,%ecx,1)
	movl $0, 0x201004c0
	setc 0x201004c4
	setz 0x201004c5
	sets 0x201004c6
	seto 0x201004c7
	testw $0x81, 0x41d8(%ebx,%edx,2)
	movl $0, 0x201004c8
	setc 0x201004cc
	setz 0x201004cd
	sets 0x201004ce
	seto 0x201004cf
	movl $0xcafef00d, %eax
	testw %ax, -0x8c(%esp,%edx,4)
	movl %eax, 0x201004d0
	setc 0x201004d4
	setz 0x201004d5
	sets 0x201004d6
	seto 0x201004d7
	movl $0x0, %eax
	testw %ax, 0x0(%esp)
	movl %eax, 0x201004d8
	setc 0x201004dc
	setz 0x201004dd
	sets 0x201004de
	seto 0x201004df
	movl $0x1, %eax
	testl %eax, 0x2b4(%edi)
	movl %eax, 0x201004e0
	setc 0x201004e4
	setz 0x201004e5
	sets 0x201004e6
	seto 0x201004e7
	movl $0x7f7f7f7f, %eax
	testl %eax, 0x268(%ebx,%edx,4)
	movl %eax, 0x201004e8
	setc 0x201004ec
	setz 0x201004ed
	sets 0x201004ee
	seto 0x201004ef
	testl $0x25, 0x21c(%edi,%edx,8)
	movl $0, 0x201004f0
	setc 0x201004f4
	setz 0x201004f5
	sets 0x201004f6
	seto 0x201004f7
	testl $0x12345678, 0x340(%esi,%ecx,1)
	movl $0, 0x201004f8
	setc 0x201004fc
	setz 0x201004fd
	sets 0x201004fe
	seto 0x201004ff
	movl $0x12345678, %eax
	testl %eax, -0x44(%esp,%edx,4)
	movl %eax, 0x20100500
	setc 0x20100504
	setz 0x20100505
	sets 0x20100506
	seto 0x20100507
	movl $0x7fffffff, %eax
	testl %eax, 0x48(%esp)
	movl %eax, 0x20100508
	setc 0x2010050c
	setz 0x2010050d
	sets 0x2010050e
	seto 0x2010050f
	leal 0x200053dc(,%ecx,1), %eax
	movl %eax, 0x20100510
	leal 0x420(%ebx), %eax
	movl %eax, 0x20100518
	leal 0x454(%edi), %eax
	movl %eax, 0x20100520
	leal 0x408(%ebx,%edx,4), %eax
	movl %eax, 0x20100528
	leal 0x3bc(%edi,%edx,8), %eax
	movl %eax, 0x20100530
	leal 0x4e0(%esi,%ecx,1), %eax
	movl %eax, 0x20100538
	leal 0x514(%ebp,%ecx,1), %eax
	movl %eax, 0x20100540
	leal 0x4518(%ebx,%edx,2), %eax
	movl %eax, 0x20100548
	movl $0xcafef00d, %eax
	pushl %eax
	addl $0x11, %eax
	pushl %eax
	popl %eax
	movl %eax, 0x20100550
	popl %eax
	movl %eax, 0x20100558
	pushl %esp
	popl %eax
	movl %eax, 0x20100560
	movl $0x0, %eax
	pushl %eax
	addl $0x11, %eax
	pushl %eax
	popl %eax
	movl %eax, 0x20100568
	popl %eax
	movl %eax, 0x20100570
	pushl %esp
	popl %eax
	movl %eax, 0x20100578
	movl %ebx, %eax
	cmpl %ebx, %eax
	je 1f
	movl $0xbad, %eax
1:
	movl %eax, 0x20100580
	testl %ebx, %eax
	je 2f
	addl $0x55, %eax
2:
	movl %eax, 0x20100588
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
	movl $0x1, %ebx
	movb 0x56f(%eax,%esi,4), %bl
	movl %ebx, 0x20100590
	movl $0x7f7f7f7f, %ebx
	movb %bl, 0x580(%edx,%esi,8)
	movl %ebx, 0x20100598
	movl $0x80808080, %ebx
	movb 0x15ed(%edx,%esi,1), %bl
	movl %ebx, 0x201005a0
	movl $0xffffffff, %ebx
	movb %bl, 0x200015ea(,%ebp,1)
	movl %ebx, 0x201005a8
	movb $0x80, 0x2000265b(,%edi,1)
	movl $0x7fffffff, %ebx
	movb -0x10(%esp), %bl
	movl %ebx, 0x201005b0
	movl $0xcafef00d, %ebx
	movb %bl, -0x24(%esp,%esi,4)
	movl %ebx, 0x201005b8
	movl $0x0, %ebx
	movb 0x6ba(%ecx,%ebp,1), %bh
	movl %ebx, 0x201005c0
	movl $0x1, %ebx
	movb %bh, 0x72b(%ecx,%edi,1)
	movl %ebx, 0x201005c8
	movl $0x7f7f7f7f, %ebx
	movb 0x740(%eax,%esi,4), %bh
	movl %ebx, 0x201005d0
	movl $0x80808080, %ebx
	movb %bh, 0x755(%edx,%esi,8)
	movl %ebx, 0x201005d8
	movb $0x7f, 0x17c2(%edx,%esi,1)
	movl $0x12345678, %ebx
	movb 0x24(%esp,%esi,4), %bh
	movl %ebx, 0x201005e0
	movl $0x7fffffff, %ebx
	movb %bh, 0x50(%esp)
	movl %ebx, 0x201005e8
	movl $0xcafef00d, %ebx
	movw 0x866(%eax), %bx
	movl %ebx, 0x201005f0
	movl $0x0, %ebx
	movw %bx, 0x898(%edx)
	movl %ebx, 0x201005f8
	movl $0x1, %ebx
	movw 0x88e(%ecx,%ebp,1), %bx
	movl %ebx, 0x20100600
	movl $0x7f7f7f7f, %ebx
	movw %bx, 0x8fc(%ecx,%edi,1)
	movl %ebx, 0x20100608
	movw $0x1, 0x916(%eax,%esi,4)
	movl $0xffffffff, %ebx
	movw -0x68(%esp), %bx
	movl %ebx, 0x20100610
	movl $0x12345678, %ebx
	movw %bx, -0x7c(%esp,%esi,4)
	movl %ebx, 0x20100618
	movl $0x7fffffff, %ebx
	movl 0x20001990(,%ebp,1), %ebx
	movl %ebx, 0x20100620
	movl $0xcafef00d, %ebx
	movl %ebx, 0x20002a00(,%edi,1)
	movl %ebx, 0x20100628
	movl $0x0, %ebx
	movl 0xa38(%eax), %ebx
	movl %ebx, 0x20100630
	movl $0x1, %ebx
	movl %ebx, 0xa6c(%edx)
	movl %ebx, 0x20100638
	movl $0x0, 0xa60(%ecx,%ebp,1)
	movl $0x80808080, %ebx
	movl -0x34(%esp,%esi,4), %ebx
	movl %ebx, 0x20100640
	movl $0xffffffff, %ebx
	movl %ebx, -0x8(%esp)
	movl %ebx, 0x20100648
	movzbl 0xaff(%edx,%esi,8), %ebx
	movl %ebx, 0x20100650
	movzbl 0x1b68(%edx,%esi,1), %ebx
	movl %ebx, 0x20100658
	movzbl -0x4(%esp,%esi,4), %ebx
	movl %ebx, 0x20100660
	movsbl 0x20002bd6(,%edi,1), %ebx
	movl %ebx, 0x20100668
	movsbl 0xc0f(%eax), %ebx
	movl %ebx, 0x20100670
	movsbl 0x40(%esp), %ebx
	movl %ebx, 0x20100678
	movzwl 0xc36(%ecx,%ebp,1), %ebx
	movl %ebx, 0x20100680
	movzwl 0xca4(%ecx,%edi,1), %ebx
	movl %ebx, 0x20100688
	movzwl 0x44(%esp,%esi,4), %ebx
	movl %ebx, 0x20100690
	movswl 0xcd0(%edx,%esi,8), %ebx
	movl %ebx, 0x20100698
	movswl 0x1d3e(%edx,%esi,1), %ebx
	movl %ebx, 0x201006a0
	movswl -0x78(%esp), %ebx
	movl %ebx, 0x201006a8
	movl $0x1, %ebx
	addb 0x20002dab(,%edi,1), %bh
	movl %ebx, 0x201006b0
	setc 0x201006b4
	setz 0x201006b5
	sets 0x201006b6
	seto 0x201006b7
	movl $0x7f7f7f7f, %ebx
	addb %bh, 0xde0(%eax)
	movl %ebx, 0x201006b8
	setc 0x201006bc
	setz 0x201006bd
	sets 0x201006be
	seto 0x201006bf
	addb $0x25, 0xe15(%edx)
	movl $0, 0x201006c0
	setc 0x201006c4
	setz 0x201006c5
	sets 0x201006c6
	seto 0x201006c7
	addb $0x81, 0xe0a(%ecx,%ebp,1)
	movl $0, 0x201006c8
	setc 0x201006cc
	setz 0x201006cd
	sets 0x201006ce
	seto 0x201006cf
	movl $0x12345678, %ebx
	addb -0x5c(%esp,%esi,4), %bh
	movl %ebx, 0x201006d0
	setc 0x201006d4
	setz 0x201006d5
	sets 0x201006d6
	seto 0x201006d7
	movl $0x7fffffff, %ebx
	addb %bh, -0x30(%esp)
	movl %ebx, 0x201006d8
	setc 0x201006dc
	setz 0x201006dd
	sets 0x201006de
	seto 0x201006df
	movl $0xcafef00d, %ebx
	addw 0xea6(%edx,%esi,8), %bx
	movl %ebx, 0x201006e0
	setc 0x201006e4
	setz 0x201006e5
	sets 0x201006e6
	seto 0x201006e7
	movl $0x0, %ebx
	addw %bx, 0x1010(%edx,%esi,1)
	movl %ebx, 0x201006e8
	setc 0x201006ec
	setz 0x201006ed
	sets 0x201006ee
	seto 0x201006ef
	addw $0x25, 0x2000100e(,%ebp,1)
	movl $0, 0x201006f0
	setc 0x201006f4
	setz 0x201006f5
	sets 0x201006f6
	seto 0x201006f7
	addw $0x81, 0x2000207c(,%edi,1)
	movl $0, 0x201006f8
	setc 0x201006fc
	setz 0x201006fd
	sets 0x201006fe
	seto 0x201006ff
	movl $0x80808080, %ebx
	addw -0x14(%esp,%esi,4), %bx
	movl %ebx, 0x20100700
	setc 0x20100704
	setz 0x20100705
	sets 0x20100706
	seto 0x20100707
	movl $0xffffffff, %ebx
	addw %bx, 0x18(%esp)
	movl %ebx, 0x20100708
	setc 0x2010070c
	setz 0x2010070d
	sets 0x2010070e
	seto 0x2010070f
	movl $0x12345678, %ebx
	addl 0xdc(%ecx,%ebp,1), %ebx
	movl %ebx, 0x20100710
	setc 0x20100714
	setz 0x20100715
	sets 0x20100716
	seto 0x20100717
	movl $0x7fffffff, %ebx
	addl %ebx, 0x14c(%ecx,%edi,1)
	movl %ebx, 0x20100718
	setc 0x2010071c
	setz 0x2010071d
	sets 0x2010071e
	seto 0x2010071f
	addl $0x25, 0x164(%eax,%esi,4)
	movl $0, 0x20100720
	setc 0x20100724
	setz 0x20100725
	sets 0x20100726
	seto 0x20100727
	addl $0x12345678, 0x178(%edx,%esi,8)
	movl $0, 0x20100728
	setc 0x2010072c
	setz 0x2010072d
	sets 0x2010072e
	seto 0x2010072f
	movl $0x1, %ebx
	addl 0x34(%esp,%esi,4), %ebx
	movl %ebx, 0x20100730
	setc 0x20100734
	setz 0x20100735
	sets 0x20100736
	seto 0x20100737
	movl $0x7f7f7f7f, %ebx
	addl %ebx, 0x60(%esp)
	movl %ebx, 0x20100738
	setc 0x2010073c
	setz 0x2010073d
	sets 0x2010073e
	seto 0x2010073f
	movl $0x80808080, %ebx
	subb 0x20002251(,%edi,1), %bh
	movl %ebx, 0x20100740
	setc 0x20100744
	setz 0x20100745
	sets 0x20100746
	seto 0x20100747
	movl $0xffffffff, %ebx
	subb %bh, 0x28a(%eax)
	movl %ebx, 0x20100748
	setc 0x2010074c
	setz 0x2010074d
	sets 0x2010074e
	seto 0x2010074f
	subb $0x25, 0x2bf(%edx)
	movl $0, 0x20100750
	setc 0x20100754
	setz 0x20100755
	sets 0x20100756
	seto 0x20100757
	subb $0x81, 0x2b0(%ecx,%ebp,1)
	movl $0, 0x20100758
	setc 0x2010075c
	setz 0x2010075d
	sets 0x2010075e
	seto 0x2010075f
	movl $0xcafef00d, %ebx
	subb -0x84(%esp,%esi,4), %bh
	movl %ebx, 0x20100760
	setc 0x20100764
	setz 0x20100765
	sets 0x20100766
	seto 0x20100767
	movl $0x0, %ebx
	subb %bh, -0x58(%esp)
	movl %ebx, 0x20100768
	setc 0x2010076c
	setz 0x2010076d
	sets 0x2010076e
	seto 0x2010076f
	movl $0x1, %ebx
	subw 0x34e(%edx,%esi,8), %bx
	movl %ebx, 0x20100770
	setc 0x20100774
	setz 0x20100775
	sets 0x20100776
	seto 0x20100777
	movl $0x7f7f7f7f, %ebx
	subw %bx, 0x13b8(%edx,%esi,1)
	movl %ebx, 0x20100778
	setc 0x2010077c
	setz 0x2010077d
	sets 0x2010077e
	seto 0x2010077f
	subw $0x25, 0x200013b6(,%ebp,1)
	movl $0, 0x20100780
	setc 0x20100784
	setz 0x20100785
	sets 0x20100786
	seto 0x20100787
	subw $0x81, 0x20002424(,%edi,1)
	movl $0, 0x20100788
	setc 0x2010078c
	setz 0x2010078d
	sets 0x2010078e
	seto 0x2010078f
	movl $0x12345678, %ebx
	subw -0x3c(%esp,%esi,4), %bx
	movl %ebx, 0x20100790
	setc 0x20100794
	setz 0x20100795
	sets 0x20100796
	seto 0x20100797
	movl $0x7fffffff, %ebx
	subw %bx, -0x10(%esp)
	movl %ebx, 0x20100798
	setc 0x2010079c
	setz 0x2010079d
	sets 0x2010079e
	seto 0x2010079f
	movl $0xcafef00d, %ebx
	subl 0x484(%ecx,%ebp,1), %ebx
	movl %ebx, 0x201007a0
	setc 0x201007a4
	setz 0x201007a5
	sets 0x201007a6
	seto 0x201007a7
	movl $0x0, %ebx
	subl %ebx, 0x4f4(%ecx,%edi,1)
	movl %ebx, 0x201007a8
	setc 0x201007ac
	setz 0x201007ad
	sets 0x201007ae
	seto 0x201007af
	subl $0x25, 0x50c(%eax,%esi,4)
	movl $0, 0x201007b0
	setc 0x201007b4
	setz 0x201007b5
	sets 0x201007b6
	seto 0x201007b7
	subl $0x12345678, 0x520(%edx,%esi,8)
	movl $0, 0x201007b8
	setc 0x201007bc
	setz 0x201007bd
	sets 0x201007be
	seto 0x201007bf
	movl $0x80808080, %ebx
	subl 0xc(%esp,%esi,4), %ebx
	movl %ebx, 0x201007c0
	setc 0x201007c4
	setz 0x201007c5
	sets 0x201007c6
	seto 0x201007c7
	movl $0xffffffff, %ebx
	subl %ebx, 0x38(%esp)
	movl %ebx, 0x201007c8
	setc 0x201007cc
	setz 0x201007cd
	sets 0x201007ce
	seto 0x201007cf
	movl $0x12345678, %ebx
	andb 0x200025fb(,%edi,1), %bh
	movl %ebx, 0x201007d0
	setc 0x201007d4
	setz 0x201007d5
	sets 0x201007d6
	seto 0x201007d7
	movl $0x7fffffff, %ebx
	andb %bh, 0x630(%eax)
	movl %ebx, 0x201007d8
	setc 0x201007dc
	setz 0x201007dd
	sets 0x201007de
	seto 0x201007df
	andb $0x25, 0x665(%edx)
	movl $0, 0x201007e0
	setc 0x201007e4
	setz 0x201007e5
	sets 0x201007e6
	seto 0x201007e7
	andb $0x81, 0x65a(%ecx,%ebp,1)
	movl $0, 0x201007e8
	setc 0x201007ec
	setz 0x201007ed
	sets 0x201007ee
	seto 0x201007ef
	movl $0x1, %ebx
	andb 0x54(%esp,%esi,4), %bh
	movl %ebx, 0x201007f0
	setc 0x201007f4
	setz 0x201007f5
	sets 0x201007f6
	seto 0x201007f7
	movl $0x7f7f7f7f, %ebx
	andb %bh, -0x80(%esp)
	movl %ebx, 0x201007f8
	setc 0x201007fc
	setz 0x201007fd
	sets 0x201007fe
	seto 0x201007ff
	movl $0x80808080, %ebx
	andw 0x6f6(%edx,%esi,8), %bx
	movl %ebx, 0x20100800
	setc 0x20100804
	setz 0x20100805
	sets 0x20100806
	seto 0x20100807
	movl $0xffffffff, %ebx
	andw %bx, 0x1760(%edx,%esi,1)
	movl %ebx, 0x20100808
	setc 0x2010080c
	setz 0x2010080d
	sets 0x2010080e
	seto 0x2010080f
	andw $0x25, 0x2000175e(,%ebp,1)
	movl $0, 0x20100810
	setc 0x20100814
	setz 0x20100815
	sets 0x20100816
	seto 0x20100817
	andw $0x81, 0x200027cc(,%edi,1)
	movl $0, 0x20100818
	setc 0x2010081c
	setz 0x2010081d
	sets 0x2010081e
	seto 0x2010081f
	movl $0xcafef00d, %ebx
	andw -0x64(%esp,%esi,4), %bx
	movl %ebx, 0x20100820
	setc 0x20100824
	setz 0x20100825
	sets 0x20100826
	seto 0x20100827
	movl $0x0, %ebx
	andw %bx, -0x38(%esp)
	movl %ebx, 0x20100828
	setc 0x2010082c
	setz 0x2010082d
	sets 0x2010082e
	seto 0x2010082f
	movl $0x1, %ebx
	andl 0x82c(%ecx,%ebp,1), %ebx
	movl %ebx, 0x20100830
	setc 0x20100834
	setz 0x20100835
	sets 0x20100836
	seto 0x20100837
	movl $0x7f7f7f7f, %ebx
	andl %ebx, 0x89c(%ecx,%edi,1)
	movl %ebx, 0x20100838
	setc 0x2010083c
	setz 0x2010083d
	sets 0x2010083e
	seto 0x2010083f
	andl $0x25, 0x8b4(%eax,%esi,4)
	movl $0, 0x20100840
	setc 0x20100844
	setz 0x20100845
	sets 0x20100846
	seto 0x20100847
	andl $0x12345678, 0x8c8(%edx,%esi,8)
	movl $0, 0x20100848
	setc 0x2010084c
	setz 0x2010084d
	sets 0x2010084e
	seto 0x2010084f
	movl $0x12345678, %ebx
	andl -0x1c(%esp,%esi,4), %ebx
	movl %ebx, 0x20100850
	setc 0x20100854
	setz 0x20100855
	sets 0x20100856
	seto 0x20100857
	movl $0x7fffffff, %ebx
	andl %ebx, 0x10(%esp)
	movl %ebx, 0x20100858
	setc 0x2010085c
	setz 0x2010085d
	sets 0x2010085e
	seto 0x2010085f
	movl $0xcafef00d, %ebx
	orb 0x200029a1(,%edi,1), %bh
	movl %ebx, 0x20100860
	setc 0x20100864
	setz 0x20100865
	sets 0x20100866
	seto 0x20100867
	movl $0x0, %ebx
	orb %bh, 0x9da(%eax)
	movl %ebx, 0x20100868
	setc 0x2010086c
	setz 0x2010086d
	sets 0x2010086e
	seto 0x2010086f
	orb $0x25, 0xa0f(%edx)
	movl $0, 0x20100870
	setc 0x20100874
	setz 0x20100875
	sets 0x20100876
	seto 0x20100877
	orb $0x81, 0xa00(%ecx,%ebp,1)
	movl $0, 0x20100878
	setc 0x2010087c
	setz 0x2010087d
	sets 0x2010087e
	seto 0x2010087f
	movl $0x80808080, %ebx
	orb 0x2c(%esp,%esi,4), %bh
	movl %ebx, 0x20100880
	setc 0x20100884
	setz 0x20100885
	sets 0x20100886
	seto 0x20100887
	movl $0xffffffff, %ebx
	orb %bh, 0x58(%esp)
	movl %ebx, 0x20100888
	setc 0x2010088c
	setz 0x2010088d
	sets 0x2010088e
	seto 0x2010088f
	movl $0x12345678, %ebx
	orw 0xa9e(%edx,%esi,8), %bx
	movl %ebx, 0x20100890
	setc 0x20100894
	setz 0x20100895
	sets 0x20100896
	seto 0x20100897
	movl $0x7fffffff, %ebx
	orw %bx, 0x1b08(%edx,%esi,1)
	movl %ebx, 0x20100898
	setc 0x2010089c
	setz 0x2010089d
	sets 0x2010089e
	seto 0x2010089f
	orw $0x25, 0x20001b06(,%ebp,1)
	movl $0, 0x201008a0
	setc 0x201008a4
	setz 0x201008a5
	sets 0x201008a6
	seto 0x201008a7
	orw $0x81, 0x20002b74(,%edi,1)
	movl $0, 0x201008a8
	setc 0x201008ac
	setz 0x201008ad
	sets 0x201008ae
	seto 0x201008af
	movl $0x1, %ebx
	orw -0x8c(%esp,%esi,4), %bx
	movl %ebx, 0x201008b0
	setc 0x201008b4
	setz 0x201008b5
	sets 0x201008b6
	seto 0x201008b7
	movl $0x7f7f7f7f, %ebx
	orw %bx, -0x60(%esp)
	movl %ebx, 0x201008b8
	setc 0x201008bc
	setz 0x201008bd
	sets 0x201008be
	seto 0x201008bf
	movl $0x80808080, %ebx
	orl 0xbd4(%ecx,%ebp,1), %ebx
	movl %ebx, 0x201008c0
	setc 0x201008c4
	setz 0x201008c5
	sets 0x201008c6
	seto 0x201008c7
	movl $0xffffffff, %ebx
	orl %ebx, 0xc44(%ecx,%edi,1)
	movl %ebx, 0x201008c8
	setc 0x201008cc
	setz 0x201008cd
	sets 0x201008ce
	seto 0x201008cf
	orl $0x25, 0xc5c(%eax,%esi,4)
	movl $0, 0x201008d0
	setc 0x201008d4
	setz 0x201008d5
	sets 0x201008d6
	seto 0x201008d7
	orl $0x12345678, 0xc70(%edx,%esi,8)
	movl $0, 0x201008d8
	setc 0x201008dc
	setz 0x201008dd
	sets 0x201008de
	seto 0x201008df
	movl $0xcafef00d, %ebx
	orl -0x44(%esp,%esi,4), %ebx
	movl %ebx, 0x201008e0
	setc 0x201008e4
	setz 0x201008e5
	sets 0x201008e6
	seto 0x201008e7
	movl $0x0, %ebx
	orl %ebx, -0x18(%esp)
	movl %ebx, 0x201008e8
	setc 0x201008ec
	setz 0x201008ed
	sets 0x201008ee
	seto 0x201008ef
	movl $0x1, %ebx
	xorb 0x20002d4b(,%edi,1), %bh
	movl %ebx, 0x201008f0
	setc 0x201008f4
	setz 0x201008f5
	sets 0x201008f6
	seto 0x201008f7
	movl $0x7f7f7f7f, %ebx
	xorb %bh, 0xd80(%eax)
	movl %ebx, 0x201008f8
	setc 0x201008fc
	setz 0x201008fd
	sets 0x201008fe
	seto 0x201008ff
	xorb $0x25, 0xdb5(%edx)
	movl $0, 0x20100900
	setc 0x20100904
	setz 0x20100905
	sets 0x20100906
	seto 0x20100907
	xorb $0x81, 0xdaa(%ecx,%ebp,1)
	movl $0, 0x20100908
	setc 0x2010090c
	setz 0x2010090d
	sets 0x2010090e
	seto 0x2010090f
	movl $0x12345678, %ebx
	xorb 0x4(%esp,%esi,4), %bh
	movl %ebx, 0x20100910
	setc 0x20100914
	setz 0x20100915
	sets 0x20100916
	seto 0x20100917
	movl $0x7fffffff, %ebx
	xorb %bh, 0x30(%esp)
	movl %ebx, 0x20100918
	setc 0x2010091c
	setz 0x2010091d
	sets 0x2010091e
	seto 0x2010091f
	movl $0xcafef00d, %ebx
	xorw 0xe46(%edx,%esi,8), %bx
	movl %ebx, 0x20100920
	setc 0x20100924
	setz 0x20100925
	sets 0x20100926
	seto 0x20100927
	movl $0x0, %ebx
	xorw %bx, 0x1eb0(%edx,%esi,1)
	movl %ebx, 0x20100928
	setc 0x2010092c
	setz 0x2010092d
	sets 0x2010092e
	seto 0x2010092f
	xorw $0x25, 0x20001eae(,%ebp,1)
	movl $0, 0x20100930
	setc 0x20100934
	setz 0x20100935
	sets 0x20100936
	seto 0x20100937
	xorw $0x81, 0x2000201c(,%edi,1)
	movl $0, 0x20100938
	setc 0x2010093c
	setz 0x2010093d
	sets 0x2010093e
	seto 0x2010093f
	movl $0x80808080, %ebx
	xorw 0x4c(%esp,%esi,4), %bx
	movl %ebx, 0x20100940
	setc 0x20100944
	setz 0x20100945
	sets 0x20100946
	seto 0x20100947
	movl $0xffffffff, %ebx
	xorw %bx, 0x78(%esp)
	movl %ebx, 0x20100948
	setc 0x2010094c
	setz 0x2010094d
	sets 0x2010094e
	seto 0x2010094f
	movl $0x12345678, %ebx
	xorl 0x7c(%ecx,%ebp,1), %ebx
	movl %ebx, 0x20100950
	setc 0x20100954
	setz 0x20100955
	sets 0x20100956
	seto 0x20100957
	movl $0x7fffffff, %ebx
	xorl %ebx, 0xec(%ecx,%edi,1)
	movl %ebx, 0x20100958
	setc 0x2010095c
	setz 0x2010095d
	sets 0x2010095e
	seto 0x2010095f
	xorl $0x25, 0x104(%eax,%esi,4)
	movl $0, 0x20100960
	setc 0x20100964
	setz 0x20100965
	sets 0x20100966
	seto 0x20100967
	xorl $0x12345678, 0x118(%edx,%esi,8)
	movl $0, 0x20100968
	setc 0x2010096c
	setz 0x2010096d
	sets 0x2010096e
	seto 0x2010096f
	movl $0x1, %ebx
	xorl -0x6c(%esp,%esi,4), %ebx
	movl %ebx, 0x20100970
	setc 0x20100974
	setz 0x20100975
	sets 0x20100976
	seto 0x20100977
	movl $0x7f7f7f7f, %ebx
	xorl %ebx, -0x40(%esp)
	movl %ebx, 0x20100978
	setc 0x2010097c
	setz 0x2010097d
	sets 0x2010097e
	seto 0x2010097f
	movl $0x80808080, %ebx
	cmpb 0x200021f1(,%edi,1), %bh
	movl %ebx, 0x20100980
	setc 0x20100984
	setz 0x20100985
	sets 0x20100986
	seto 0x20100987
	movl $0xffffffff, %ebx
	cmpb %bh, 0x22a(%eax)
	movl %ebx, 0x20100988
	setc 0x2010098c
	setz 0x2010098d
	sets 0x2010098e
	seto 0x2010098f
	cmpb $0x25, 0x25f(%edx)
	movl $0, 0x20100990
	setc 0x20100994
	setz 0x20100995
	sets 0x20100996
	seto 0x20100997
	cmpb $0x81, 0x250(%ecx,%ebp,1)
	movl $0, 0x20100998
	setc 0x2010099c
	setz 0x2010099d
	sets 0x2010099e
	seto 0x2010099f
	movl $0xcafef00d, %ebx
	cmpb -0x24(%esp,%esi,4), %bh
	movl %ebx, 0x201009a0
	setc 0x201009a4
	setz 0x201009a5
	sets 0x201009a6
	seto 0x201009a7
	movl $0x0, %ebx
	cmpb %bh, 0x8(%esp)
	movl %ebx, 0x201009a8
	setc 0x201009ac
	setz 0x201009ad
	sets 0x201009ae
	seto 0x201009af
	movl $0x1, %ebx
	cmpw 0x2ee(%edx,%esi,8), %bx
	movl %ebx, 0x201009b0
	setc 0x201009b4
	setz 0x201009b5
	sets 0x201009b6
	seto 0x201009b7
	movl $0x7f7f7f7f, %ebx
	cmpw %bx, 0x1358(%edx,%esi,1)
	movl %ebx, 0x201009b8
	setc 0x201009bc
	setz 0x201009bd
	sets 0x201009be
	seto 0x201009bf
	cmpw $0x25, 0x20001356(,%ebp,1)
	movl $0, 0x201009c0
	setc 0x201009c4
	setz 0x201009c5
	sets 0x201009c6
	seto 0x201009c7
	cmpw $0x81, 0x200023c4(,%edi,1)
	movl $0, 0x201009c8
	setc 0x201009cc
	setz 0x201009cd
	sets 0x201009ce
	seto 0x201009cf
	movl $0x12345678, %ebx
	cmpw 0x24(%esp,%esi,4), %bx
	movl %ebx, 0x201009d0
	setc 0x201009d4
	setz 0x201009d5
	sets 0x201009d6
	seto 0x201009d7
	movl $0x7fffffff, %ebx
	cmpw %bx, 0x50(%esp)
	movl %ebx, 0x201009d8
	setc 0x201009dc
	setz 0x201009dd
	sets 0x201009de
	seto 0x201009df
	movl $0xcafef00d, %ebx
	cmpl 0x424(%ecx,%ebp,1), %ebx
	movl %ebx, 0x201009e0
	setc 0x201009e4
	setz 0x201009e5
	sets 0x201009e6
	seto 0x201009e7
	movl $0x0, %ebx
	cmpl %ebx, 0x494(%ecx,%edi,1)
	movl %ebx, 0x201009e8
	setc 0x201009ec
	setz 0x201009ed
	sets 0x201009ee
	seto 0x201009ef
	cmpl $0x25, 0x4ac(%eax,%esi,4)
	movl $0, 0x201009f0
	setc 0x201009f4
	setz 0x201009f5
	sets 0x201009f6
	seto 0x201009f7
	cmpl $0x12345678, 0x4c0(%edx,%esi,8)
	movl $0, 0x201009f8
	setc 0x201009fc
	setz 0x201009fd
	sets 0x201009fe
	seto 0x201009ff
	movl $0x80808080, %ebx
	cmpl -0x94(%esp,%esi,4), %ebx
	movl %ebx, 0x20100a00
	setc 0x20100a04
	setz 0x20100a05
	sets 0x20100a06
	seto 0x20100a07
	movl $0xffffffff, %ebx
	cmpl %ebx, -0x68(%esp)
	movl %ebx, 0x20100a08
	setc 0x20100a0c
	setz 0x20100a0d
	sets 0x20100a0e
	seto 0x20100a0f
	movl $0x12345678, %ebx
	testb %bh, 0x2000259b(,%edi,1)
	movl %ebx, 0x20100a10
	setc 0x20100a14
	setz 0x20100a15
	sets 0x20100a16
	seto 0x20100a17
	movl $0x7fffffff, %ebx
	testb %bh, 0x5d0(%eax)
	movl %ebx, 0x20100a18
	setc 0x20100a1c
	setz 0x20100a1d
	sets 0x20100a1e
	seto 0x20100a1f
	testb $0x25, 0x605(%edx)
	movl $0, 0x20100a20
	setc 0x20100a24
	setz 0x20100a25
	sets 0x20100a26
	seto 0x20100a27
	testb $0x81, 0x5fa(%ecx,%ebp,1)
	movl $0, 0x20100a28
	setc 0x20100a2c
	setz 0x20100a2d
	sets 0x20100a2e
	seto 0x20100a2f
	movl $0x1, %ebx
	testb %bh, -0x4c(%esp,%esi,4)
	movl %ebx, 0x20100a30
	setc 0x20100a34
	setz 0x20100a35
	sets 0x20100a36
	seto 0x20100a37
	movl $0x7f7f7f7f, %ebx
	testb %bh, -0x20(%esp)
	movl %ebx, 0x20100a38
	setc 0x20100a3c
	setz 0x20100a3d
	sets 0x20100a3e
	seto 0x20100a3f
	movl $0x80808080, %ebx
	testw %bx, 0x696(%edx,%esi,8)
	movl %ebx, 0x20100a40
	setc 0x20100a44
	setz 0x20100a45
	sets 0x20100a46
	seto 0x20100a47
	movl $0xffffffff, %ebx
	testw %bx, 0x1700(%edx,%esi,1)
	movl %ebx, 0x20100a48
	setc 0x20100a4c
	setz 0x20100a4d
	sets 0x20100a4e
	seto 0x20100a4f
	testw $0x25, 0x200016fe(,%ebp,1)
	movl $0, 0x20100a50
	setc 0x20100a54
	setz 0x20100a55
	sets 0x20100a56
	seto 0x20100a57
	testw $0x81, 0x2000276c(,%edi,1)
	movl $0, 0x20100a58
	setc 0x20100a5c
	setz 0x20100a5d
	sets 0x20100a5e
	seto 0x20100a5f
	movl $0xcafef00d, %ebx
	testw %bx, -0x4(%esp,%esi,4)
	movl %ebx, 0x20100a60
	setc 0x20100a64
	setz 0x20100a65
	sets 0x20100a66
	seto 0x20100a67
	movl $0x0, %ebx
	testw %bx, 0x28(%esp)
	movl %ebx, 0x20100a68
	setc 0x20100a6c
	setz 0x20100a6d
	sets 0x20100a6e
	seto 0x20100a6f
	movl $0x1, %ebx
	testl %ebx, 0x7cc(%ecx,%ebp,1)
	movl %ebx, 0x20100a70
	setc 0x20100a74
	setz 0x20100a75
	sets 0x20100a76
	seto 0x20100a77
	movl $0x7f7f7f7f, %ebx
	testl %ebx, 0x83c(%ecx,%edi,1)
	movl %ebx, 0x20100a78
	setc 0x20100a7c
	setz 0x20100a7d
	sets 0x20100a7e
	seto 0x20100a7f
	testl $0x25, 0x854(%eax,%esi,4)
	movl $0, 0x20100a80
	setc 0x20100a84
	setz 0x20100a85
	sets 0x20100a86
	seto 0x20100a87
	testl $0x12345678, 0x868(%edx,%esi,8)
	movl $0, 0x20100a88
	setc 0x20100a8c
	setz 0x20100a8d
	sets 0x20100a8e
	seto 0x20100a8f
	movl $0x12345678, %ebx
	testl %ebx, 0x44(%esp,%esi,4)
	movl %ebx, 0x20100a90
	setc 0x20100a94
	setz 0x20100a95
	sets 0x20100a96
	seto 0x20100a97
	movl $0x7fffffff, %ebx
	testl %ebx, 0x70(%esp)
	movl %ebx, 0x20100a98
	setc 0x20100a9c
	setz 0x20100a9d
	sets 0x20100a9e
	seto 0x20100a9f
	leal 0x20002940(,%edi,1), %ebx
	movl %ebx, 0x20100aa0
	leal 0x978(%eax), %ebx
	movl %ebx, 0x20100aa8
	leal 0x9ac(%edx), %ebx
	movl %ebx, 0x20100ab0
	leal 0x9a0(%ecx,%ebp,1), %ebx
	movl %ebx, 0x20100ab8
	leal 0xa10(%ecx,%edi,1), %ebx
	movl %ebx, 0x20100ac0
	leal 0xa28(%eax,%esi,4), %ebx
	movl %ebx, 0x20100ac8
	leal 0xa3c(%edx,%esi,8), %ebx
	movl %ebx, 0x20100ad0
	leal 0x1aa8(%edx,%esi,1), %ebx
	movl %ebx, 0x20100ad8
	movl $0xcafef00d, %ebx
	pushl %ebx
	addl $0x11, %ebx
	pushl %ebx
	popl %ebx
	movl %ebx, 0x20100ae0
	popl %ebx
	movl %ebx, 0x20100ae8
	pushl %esp
	popl %ebx
	movl %ebx, 0x20100af0
	movl $0x0, %ebx
	pushl %ebx
	addl $0x11, %ebx
	pushl %ebx
	popl %ebx
	movl %ebx, 0x20100af8
	popl %ebx
	movl %ebx, 0x20100b00
	pushl %esp
	popl %ebx
	movl %ebx, 0x20100b08
	movl %eax, %ebx
	cmpl %eax, %ebx
	je 1f
	movl $0xbad, %ebx
1:
	movl %ebx, 0x20100b10
	testl %eax, %ebx
	je 2f
	addl $0x55, %ebx
2:
	movl %ebx, 0x20100b18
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
	movl $0x1, %eax
	movb 0x20005ae5(%ebp,%ecx,4), %al
	movl %eax, 0x20100b20
	movl $0x7f7f7f7f, %eax
	movb %al, 0x20006b1a(,%edx,4)
	movl %eax, 0x20100b28
	movl $0x80808080, %eax
	movb -0x5fff64b1(%edi,%edx,2), %al
	movl %eax, 0x20100b30
	movl $0xffffffff, %eax
	movb %al, 0x20001b80(%ebx)
	movl %eax, 0x20100b38
	movb $0x1, 0x40001bb5(%esi)
	movl $0x7fffffff, %eax
	movb 0x18(%esp), %al
	movl %eax, 0x20100b40
	movl $0xcafef00d, %eax
	movb %al, 0x24(%esp)
	movl %eax, 0x20100b48
	movl $0x0, %eax
	movb 0x4c50(%esi,%ecx,4), %ah
	movl %eax, 0x20100b50
	movl $0x1, %eax
	movb %ah, 0x20005c85(%ebp,%ecx,4)
	movl %eax, 0x20100b58
	movl $0x7f7f7f7f, %eax
	movb 0x20006cba(,%edx,4), %ah
	movl %eax, 0x20100b60
	movl $0x80808080, %eax
	movb %ah, -0x5fff6311(%edi,%edx,2)
	movl %eax, 0x20100b68
	movb $0x0, 0x20001d20(%ebx)
	movl $0x12345678, %eax
	movb 0x6c(%esp), %ah
	movl %eax, 0x20100b70
	movl $0x7fffffff, %eax
	movb %ah, 0x78(%esp)
	movl %eax, 0x20100b78
	movl $0xcafef00d, %eax
	movw 0x20005dbe(%edi), %ax
	movl %eax, 0x20100b80
	movl $0x0, %eax
	movw %ax, 0x4df0(%esi,%ecx,4)
	movl %eax, 0x20100b88
	movl $0x1, %eax
	movw 0x20005e26(%ebp,%ecx,4), %ax
	movl %eax, 0x20100b90
	movl $0x7f7f7f7f, %eax
	movw %ax, 0x20006e58(,%edx,4)
	movl %eax, 0x20100b98
	movw $0xf00d, -0x5fff6172(%edi,%edx,2)
	movl $0xffffffff, %eax
	movw -0x40(%esp), %ax
	movl %eax, 0x20100ba0
	movl $0x12345678, %eax
	movw %ax, -0x34(%esp)
	movl %eax, 0x20100ba8
	movl $0x7fffffff, %eax
	movl 0x60002028(%ebp), %eax
	movl %eax, 0x20100bb0
	movl $0xcafef00d, %eax
	movl %eax, 0x2000505c(%edi)
	movl %eax, 0x20100bb8
	movl $0x0, %eax
	movl 0x4090(%esi,%ecx,4), %eax
	movl %eax, 0x20100bc0
	movl $0x1, %eax
	movl %eax, 0x200050c4(%ebp,%ecx,4)
	movl %eax, 0x20100bc8
	movl $0x7fffffff, 0x200060f8(,%edx,4)
	movl $0x80808080, %eax
	movl 0x14(%esp), %eax
	movl %eax, 0x20100bd0
	movl $0xffffffff, %eax
	movl %eax, 0x20(%esp)
	movl %eax, 0x20100bd8
	movzbl 0x40001195(%esi), %eax
	movl %eax, 0x20100be0
	movzbl 0x600021ca(%ebp), %eax
	movl %eax, 0x20100be8
	movzbl 0x44(%esp), %eax
	movl %eax, 0x20100bf0
	movsbl 0x4230(%esi,%ecx,4), %eax
	movl %eax, 0x20100bf8
	movsbl 0x20005265(%ebp,%ecx,4), %eax
	movl %eax, 0x20100c00
	movsbl 0x68(%esp), %eax
	movl %eax, 0x20100c08
	movzwl -0x5fff6d32(%edi,%edx,2), %eax
	movl %eax, 0x20100c10
	movzwl 0x20001300(%ebx), %eax
	movl %eax, 0x20100c18
	movzwl -0x74(%esp), %eax
	movl %eax, 0x20100c20
	movswl 0x60002368(%ebp), %eax
	movl %eax, 0x20100c28
	movswl 0x2000539e(%edi), %eax
	movl %eax, 0x20100c30
	movswl -0x50(%esp), %eax
	movl %eax, 0x20100c38
	movl $0x1, %eax
	addb 0x20005405(%ebp,%ecx,4), %ah
	movl %eax, 0x20100c40
	setc 0x20100c44
	setz 0x20100c45
	sets 0x20100c46
	seto 0x20100c47
	movl $0x7f7f7f7f, %eax
	addb %ah, 0x2000643a(,%edx,4)
	movl %eax, 0x20100c48
	setc 0x20100c4c
	setz 0x20100c4d
	sets 0x20100c4e
	seto 0x20100c4f
	addb $0x25, -0x5fff6b91(%edi,%edx,2)
	movl $0, 0x20100c50
	setc 0x20100c54
	setz 0x20100c55
	sets 0x20100c56
	seto 0x20100c57
	addb $0x81, 0x200014a0(%ebx)
	movl $0, 0x20100c58
	setc 0x20100c5c
	setz 0x20100c5d
	sets 0x20100c5e
	seto 0x20100c5f
	movl $0x12345678, %eax
	addb -0x14(%esp), %ah
	movl %eax, 0x20100c60
	setc 0x20100c64
	setz 0x20100c65
	sets 0x20100c66
	seto 0x20100c67
	movl $0x7fffffff, %eax
	addb %ah, -0x8(%esp)
	movl %eax, 0x20100c68
	setc 0x20100c6c
	setz 0x20100c6d
	sets 0x20100c6e
	seto 0x20100c6f
	movl $0xcafef00d, %eax
	addw 0x2000553e(%edi), %ax
	movl %eax, 0x20100c70
	setc 0x20100c74
	setz 0x20100c75
	sets 0x20100c76
	seto 0x20100c77
	movl $0x0, %eax
	addw %ax, 0x4570(%esi,%ecx,4)
	movl %eax, 0x20100c78
	setc 0x20100c7c
	setz 0x20100c7d
	sets 0x20100c7e
	seto 0x20100c7f
	addw $0x25, 0x200055a6(%ebp,%ecx,4)
	movl $0, 0x20100c80
	setc 0x20100c84
	setz 0x20100c85
	sets 0x20100c86
	seto 0x20100c87
	addw $0x81, 0x200065d8(,%edx,4)
	movl $0, 0x20100c88
	setc 0x20100c8c
	setz 0x20100c8d
	sets 0x20100c8e
	seto 0x20100c8f
	movl $0x80808080, %eax
	addw 0x34(%esp), %ax
	movl %eax, 0x20100c90
	setc 0x20100c94
	setz 0x20100c95
	sets 0x20100c96
	seto 0x20100c97
	movl $0xffffffff, %eax
	addw %ax, 0x40(%esp)
	movl %eax, 0x20100c98
	setc 0x20100c9c
	setz 0x20100c9d
	sets 0x20100c9e
	seto 0x20100c9f
	movl $0x12345678, %eax
	addl 0x40001674(%esi), %eax
	movl %eax, 0x20100ca0
	setc 0x20100ca4
	setz 0x20100ca5
	sets 0x20100ca6
	seto 0x20100ca7
	movl $0x7fffffff, %eax
	addl %eax, 0x600026a8(%ebp)
	movl %eax, 0x20100ca8
	setc 0x20100cac
	setz 0x20100cad
	sets 0x20100cae
	seto 0x20100caf
	addl $0x25, 0x200056dc(%edi)
	movl $0, 0x20100cb0
	setc 0x20100cb4
	setz 0x20100cb5
	sets 0x20100cb6
	seto 0x20100cb7
	addl $0x12345678, 0x4710(%esi,%ecx,4)
	movl $0, 0x20100cb8
	setc 0x20100cbc
	setz 0x20100cbd
	sets 0x20100cbe
	seto 0x20100cbf
	movl $0x1, %eax
	addl 0x7c(%esp), %eax
	movl %eax, 0x20100cc0
	setc 0x20100cc4
	setz 0x20100cc5
	sets 0x20100cc6
	seto 0x20100cc7
	movl $0x7f7f7f7f, %eax
	addl %eax, -0x78(%esp)
	movl %eax, 0x20100cc8
	setc 0x20100ccc
	setz 0x20100ccd
	sets 0x20100cce
	seto 0x20100ccf
	movl $0x80808080, %eax
	subb -0x5fff6851(%edi,%edx,2), %ah
	movl %eax, 0x20100cd0
	setc 0x20100cd4
	setz 0x20100cd5
	sets 0x20100cd6
	seto 0x20100cd7
	movl $0xffffffff, %eax
	subb %ah, 0x200017e0(%ebx)
	movl %eax, 0x20100cd8
	setc 0x20100cdc
	setz 0x20100cdd
	sets 0x20100cde
	seto 0x20100cdf
	subb $0x25, 0x40001815(%esi)
	movl $0, 0x20100ce0
	setc 0x20100ce4
	setz 0x20100ce5
	sets 0x20100ce6
	seto 0x20100ce7
	subb $0x81, 0x6000284a(%ebp)
	movl $0, 0x20100ce8
	setc 0x20100cec
	setz 0x20100ced
	sets 0x20100cee
	seto 0x20100cef
	movl $0xcafef00d, %eax
	subb -0x3c(%esp), %ah
	movl %eax, 0x20100cf0
	setc 0x20100cf4
	setz 0x20100cf5
	sets 0x20100cf6
	seto 0x20100cf7
	movl $0x0, %eax
	subb %ah, -0x30(%esp)
	movl %eax, 0x20100cf8
	setc 0x20100cfc
	setz 0x20100cfd
	sets 0x20100cfe
	seto 0x20100cff
	movl $0x1, %eax
	subw 0x200058e6(%ebp,%ecx,4), %ax
	movl %eax, 0x20100d00
	setc 0x20100d04
	setz 0x20100d05
	sets 0x20100d06
	seto 0x20100d07
	movl $0x7f7f7f7f, %eax
	subw %ax, 0x20006918(,%edx,4)
	movl %eax, 0x20100d08
	setc 0x20100d0c
	setz 0x20100d0d
	sets 0x20100d0e
	seto 0x20100d0f
	subw $0x25, -0x5fff66b2(%edi,%edx,2)
	movl $0, 0x20100d10
	setc 0x20100d14
	setz 0x20100d15
	sets 0x20100d16
	seto 0x20100d17
	subw $0x81, 0x20001980(%ebx)
	movl $0, 0x20100d18
	setc 0x20100d1c
	setz 0x20100d1d
	sets 0x20100d1e
	seto 0x20100d1f
	movl $0x12345678, %eax
	subw 0xc(%esp), %ax
	movl %eax, 0x20100d20
	setc 0x20100d24
	setz 0x20100d25
	sets 0x20100d26
	seto 0x20100d27
	movl $0x7fffffff, %eax
	subw %ax, 0x18(%esp)
	movl %eax, 0x20100d28
	setc 0x20100d2c
	setz 0x20100d2d
	sets 0x20100d2e
	seto 0x20100d2f
	movl $0xcafef00d, %eax
	subl 0x20005a1c(%edi), %eax
	movl %eax, 0x20100d30
	setc 0x20100d34
	setz 0x20100d35
	sets 0x20100d36
	seto 0x20100d37
	movl $0x0, %eax
	subl %eax, 0x4a50(%esi,%ecx,4)
	movl %eax, 0x20100d38
	setc 0x20100d3c
	setz 0x20100d3d
	sets 0x20100d3e
	seto 0x20100d3f
	subl $0x25, 0x20005a84(%ebp,%ecx,4)
	movl $0, 0x20100d40
	setc 0x20100d44
	setz 0x20100d45
	sets 0x20100d46
	seto 0x20100d47
	subl $0x12345678, 0x20006ab8(,%edx,4)
	movl $0, 0x20100d48
	setc 0x20100d4c
	setz 0x20100d4d
	sets 0x20100d4e
	seto 0x20100d4f
	movl $0x80808080, %eax
	subl 0x54(%esp), %eax
	movl %eax, 0x20100d50
	setc 0x20100d54
	setz 0x20100d55
	sets 0x20100d56
	seto 0x20100d57
	movl $0xffffffff, %eax
	subl %eax, 0x60(%esp)
	movl %eax, 0x20100d58
	setc 0x20100d5c
	setz 0x20100d5d
	sets 0x20100d5e
	seto 0x20100d5f
	movl $0x12345678, %eax
	andb 0x40001b55(%esi), %ah
	movl %eax, 0x20100d60
	setc 0x20100d64
	setz 0x20100d65
	sets 0x20100d66
	seto 0x20100d67
	movl $0x7fffffff, %eax
	andb %ah, 0x60002b8a(%ebp)
	movl %eax, 0x20100d68
	setc 0x20100d6c
	setz 0x20100d6d
	sets 0x20100d6e
	seto 0x20100d6f
	andb $0x25, 0x20005bbf(%edi)
	movl $0, 0x20100d70
	setc 0x20100d74
	setz 0x20100d75
	sets 0x20100d76
	seto 0x20100d77
	andb $0x81, 0x4bf0(%esi,%ecx,4)
	movl $0, 0x20100d78
	setc 0x20100d7c
	setz 0x20100d7d
	sets 0x20100d7e
	seto 0x20100d7f
	movl $0x1, %eax
	andb -0x64(%esp), %ah
	movl %eax, 0x20100d80
	setc 0x20100d84
	setz 0x20100d85
	sets 0x20100d86
	seto 0x20100d87
	movl $0x7f7f7f7f, %eax
	andb %ah, -0x58(%esp)
	movl %eax, 0x20100d88
	setc 0x20100d8c
	setz 0x20100d8d
	sets 0x20100d8e
	seto 0x20100d8f
	movl $0x80808080, %eax
	andw -0x5fff6372(%edi,%edx,2), %ax
	movl %eax, 0x20100d90
	setc 0x20100d94
	setz 0x20100d95
	sets 0x20100d96
	seto 0x20100d97
	movl $0xffffffff, %eax
	andw %ax, 0x20001cc0(%ebx)
	movl %eax, 0x20100d98
	setc 0x20100d9c
	setz 0x20100d9d
	sets 0x20100d9e
	seto 0x20100d9f
	andw $0x25, 0x40001cf6(%esi)
	movl $0, 0x20100da0
	setc 0x20100da4
	setz 0x20100da5
	sets 0x20100da6
	seto 0x20100da7
	andw $0x81, 0x60002d28(%ebp)
	movl $0, 0x20100da8
	setc 0x20100dac
	setz 0x20100dad
	sets 0x20100dae
	seto 0x20100daf
	movl $0xcafef00d, %eax
	andw -0x1c(%esp), %ax
	movl %eax, 0x20100db0
	setc 0x20100db4
	setz 0x20100db5
	sets 0x20100db6
	seto 0x20100db7
	movl $0x0, %eax
	andw %ax, -0x10(%esp)
	movl %eax, 0x20100db8
	setc 0x20100dbc
	setz 0x20100dbd
	sets 0x20100dbe
	seto 0x20100dbf
	movl $0x1, %eax
	andl 0x20005dc4(%ebp,%ecx,4), %eax
	movl %eax, 0x20100dc0
	setc 0x20100dc4
	setz 0x20100dc5
	sets 0x20100dc6
	seto 0x20100dc7
	movl $0x7f7f7f7f, %eax
	andl %eax, 0x20006df8(,%edx,4)
	movl %eax, 0x20100dc8
	setc 0x20100dcc
	setz 0x20100dcd
	sets 0x20100dce
	seto 0x20100dcf
	andl $0x25, -0x5fff61d4(%edi,%edx,2)
	movl $0, 0x20100dd0
	setc 0x20100dd4
	setz 0x20100dd5
	sets 0x20100dd6
	seto 0x20100dd7
	andl $0x12345678, 0x20001e60(%ebx)
	movl $0, 0x20100dd8
	setc 0x20100ddc
	setz 0x20100ddd
	sets 0x20100dde
	seto 0x20100ddf
	movl $0x12345678, %eax
	andl 0x2c(%esp), %eax
	movl %eax, 0x20100de0
	setc 0x20100de4
	setz 0x20100de5
	sets 0x20100de6
	seto 0x20100de7
	movl $0x7fffffff, %eax
	andl %eax, 0x38(%esp)
	movl %eax, 0x20100de8
	setc 0x20100dec
	setz 0x20100ded
	sets 0x20100dee
	seto 0x20100def
	movl $0xcafef00d, %eax
	orb 0x20005eff(%edi), %ah
	movl %eax, 0x20100df0
	setc 0x20100df4
	setz 0x20100df5
	sets 0x20100df6
	seto 0x20100df7
	movl $0x0, %eax
	orb %ah, 0x4030(%esi,%ecx,4)
	movl %eax, 0x20100df8
	setc 0x20100dfc
	setz 0x20100dfd
	sets 0x20100dfe
	seto 0x20100dff
	orb $0x25, 0x20005065(%ebp,%ecx,4)
	movl $0, 0x20100e00
	setc 0x20100e04
	setz 0x20100e05
	sets 0x20100e06
	seto 0x20100e07
	orb $0x81, 0x2000609a(,%edx,4)
	movl $0, 0x20100e08
	setc 0x20100e0c
	setz 0x20100e0d
	sets 0x20100e0e
	seto 0x20100e0f
	movl $0x80808080, %eax
	orb 0x74(%esp), %ah
	movl %eax, 0x20100e10
	setc 0x20100e14
	setz 0x20100e15
	sets 0x20100e16
	seto 0x20100e17
	movl $0xffffffff, %eax
	orb %ah, -0x80(%esp)
	movl %eax, 0x20100e18
	setc 0x20100e1c
	setz 0x20100e1d
	sets 0x20100e1e
	seto 0x20100e1f
	movl $0x12345678, %eax
	orw 0x40001136(%esi), %ax
	movl %eax, 0x20100e20
	setc 0x20100e24
	setz 0x20100e25
	sets 0x20100e26
	seto 0x20100e27
	movl $0x7fffffff, %eax
	orw %ax, 0x60002168(%ebp)
	movl %eax, 0x20100e28
	setc 0x20100e2c
	setz 0x20100e2d
	sets 0x20100e2e
	seto 0x20100e2f
	orw $0x25, 0x2000519e(%edi)
	movl $0, 0x20100e30
	setc 0x20100e34
	setz 0x20100e35
	sets 0x20100e36
	seto 0x20100e37
	orw $0x81, 0x41d0(%esi,%ecx,4)
	movl $0, 0x20100e38
	setc 0x20100e3c
	setz 0x20100e3d
	sets 0x20100e3e
	seto 0x20100e3f
	movl $0x1, %eax
	orw -0x44(%esp), %ax
	movl %eax, 0x20100e40
	setc 0x20100e44
	setz 0x20100e45
	sets 0x20100e46
	seto 0x20100e47
	movl $0x7f7f7f7f, %eax
	orw %ax, -0x38(%esp)
	movl %eax, 0x20100e48
	setc 0x20100e4c
	setz 0x20100e4d
	sets 0x20100e4e
	seto 0x20100e4f
	movl $0x80808080, %eax
	orl -0x5fff6d94(%edi,%edx,2), %eax
	movl %eax, 0x20100e50
	setc 0x20100e54
	setz 0x20100e55
	sets 0x20100e56
	seto 0x20100e57
	movl $0xffffffff, %eax
	orl %eax, 0x200012a0(%ebx)
	movl %eax, 0x20100e58
	setc 0x20100e5c
	setz 0x20100e5d
	sets 0x20100e5e
	seto 0x20100e5f
	orl $0x25, 0x400012d4(%esi)
	movl $0, 0x20100e60
	setc 0x20100e64
	setz 0x20100e65
	sets 0x20100e66
	seto 0x20100e67
	orl $0x12345678, 0x60002308(%ebp)
	movl $0, 0x20100e68
	setc 0x20100e6c
	setz 0x20100e6d
	sets 0x20100e6e
	seto 0x20100e6f
	movl $0xcafef00d, %eax
	orl 0x4(%esp), %eax
	movl %eax, 0x20100e70
	setc 0x20100e74
	setz 0x20100e75
	sets 0x20100e76
	seto 0x20100e77
	movl $0x0, %eax
	orl %eax, 0x10(%esp)
	movl %eax, 0x20100e78
	setc 0x20100e7c
	setz 0x20100e7d
	sets 0x20100e7e
	seto 0x20100e7f
	movl $0x1, %eax
	xorb 0x200053a5(%ebp,%ecx,4), %ah
	movl %eax, 0x20100e80
	setc 0x20100e84
	setz 0x20100e85
	sets 0x20100e86
	seto 0x20100e87
	movl $0x7f7f7f7f, %eax
	xorb %ah, 0x200063da(,%edx,4)
	movl %eax, 0x20100e88
	setc 0x20100e8c
	setz 0x20100e8d
	sets 0x20100e8e
	seto 0x20100e8f
	xorb $0x25, -0x5fff6bf1(%edi,%edx,2)
	movl $0, 0x20100e90
	setc 0x20100e94
	setz 0x20100e95
	sets 0x20100e96
	seto 0x20100e97
	xorb $0x81, 0x20001440(%ebx)
	movl $0, 0x20100e98
	setc 0x20100e9c
	setz 0x20100e9d
	sets 0x20100e9e
	seto 0x20100e9f
	movl $0x12345678, %eax
	xorb 0x4c(%esp), %ah
	movl %eax, 0x20100ea0
	setc 0x20100ea4
	setz 0x20100ea5
	sets 0x20100ea6
	seto 0x20100ea7
	movl $0x7fffffff, %eax
	xorb %ah, 0x58(%esp)
	movl %eax, 0x20100ea8
	setc 0x20100eac
	setz 0x20100ead
	sets 0x20100eae
	seto 0x20100eaf
	movl $0xcafef00d, %eax
	xorw 0x200054de(%edi), %ax
	movl %eax, 0x20100eb0
	setc 0x20100eb4
	setz 0x20100eb5
	sets 0x20100eb6
	seto 0x20100eb7
	movl $0x0, %eax
	xorw %ax, 0x4510(%esi,%ecx,4)
	movl %eax, 0x20100eb8
	setc 0x20100ebc
	setz 0x20100ebd
	sets 0x20100ebe
	seto 0x20100ebf
	xorw $0x25, 0x20005546(%ebp,%ecx,4)
	movl $0, 0x20100ec0
	setc 0x20100ec4
	setz 0x20100ec5
	sets 0x20100ec6
	seto 0x20100ec7
	xorw $0x81, 0x20006578(,%edx,4)
	movl $0, 0x20100ec8
	setc 0x20100ecc
	setz 0x20100ecd
	sets 0x20100ece
	seto 0x20100ecf
	movl $0x80808080, %eax
	xorw -0x6c(%esp), %ax
	movl %eax, 0x20100ed0
	setc 0x20100ed4
	setz 0x20100ed5
	sets 0x20100ed6
	seto 0x20100ed7
	movl $0xffffffff, %eax
	xorw %ax, -0x60(%esp)
	movl %eax, 0x20100ed8
	setc 0x20100edc
	setz 0x20100edd
	sets 0x20100ede
	seto 0x20100edf
	movl $0x12345678, %eax
	xorl 0x40001614(%esi), %eax
	movl %eax, 0x20100ee0
	setc 0x20100ee4
	setz 0x20100ee5
	sets 0x20100ee6
	seto 0x20100ee7
	movl $0x7fffffff, %eax
	xorl %eax, 0x60002648(%ebp)
	movl %eax, 0x20100ee8
	setc 0x20100eec
	setz 0x20100eed
	sets 0x20100eee
	seto 0x20100eef
	xorl $0x25, 0x2000567c(%edi)
	movl $0, 0x20100ef0
	setc 0x20100ef4
	setz 0x20100ef5
	sets 0x20100ef6
	seto 0x20100ef7
	xorl $0x12345678, 0x46b0(%esi,%ecx,4)
	movl $0, 0x20100ef8
	setc 0x20100efc
	setz 0x20100efd
	sets 0x20100efe
	seto 0x20100eff
	movl $0x1, %eax
	xorl -0x24(%esp), %eax
	movl %eax, 0x20100f00
	setc 0x20100f04
	setz 0x20100f05
	sets 0x20100f06
	seto 0x20100f07
	movl $0x7f7f7f7f, %eax
	xorl %eax, -0x18(%esp)
	movl %eax, 0x20100f08
	setc 0x20100f0c
	setz 0x20100f0d
	sets 0x20100f0e
	seto 0x20100f0f
	movl $0x80808080, %eax
	cmpb -0x5fff68b1(%edi,%edx,2), %ah
	movl %eax, 0x20100f10
	setc 0x20100f14
	setz 0x20100f15
	sets 0x20100f16
	seto 0x20100f17
	movl $0xffffffff, %eax
	cmpb %ah, 0x20001780(%ebx)
	movl %eax, 0x20100f18
	setc 0x20100f1c
	setz 0x20100f1d
	sets 0x20100f1e
	seto 0x20100f1f
	cmpb $0x25, 0x400017b5(%esi)
	movl $0, 0x20100f20
	setc 0x20100f24
	setz 0x20100f25
	sets 0x20100f26
	seto 0x20100f27
	cmpb $0x81, 0x600027ea(%ebp)
	movl $0, 0x20100f28
	setc 0x20100f2c
	setz 0x20100f2d
	sets 0x20100f2e
	seto 0x20100f2f
	movl $0xcafef00d, %eax
	cmpb 0x24(%esp), %ah
	movl %eax, 0x20100f30
	setc 0x20100f34
	setz 0x20100f35
	sets 0x20100f36
	seto 0x20100f37
	movl $0x0, %eax
	cmpb %ah, 0x30(%esp)
	movl %eax, 0x20100f38
	setc 0x20100f3c
	setz 0x20100f3d
	sets 0x20100f3e
	seto 0x20100f3f
	movl $0x1, %eax
	cmpw 0x20005886(%ebp,%ecx,4), %ax
	movl %eax, 0x20100f40
	setc 0x20100f44
	setz 0x20100f45
	sets 0x20100f46
	seto 0x20100f47
	movl $0x7f7f7f7f, %eax
	cmpw %ax, 0x200068b8(,%edx,4)
	movl %eax, 0x20100f48
	setc 0x20100f4c
	setz 0x20100f4d
	sets 0x20100f4e
	seto 0x20100f4f
	cmpw $0x25, -0x5fff6712(%edi,%edx,2)
	movl $0, 0x20100f50
	setc 0x20100f54
	setz 0x20100f55
	sets 0x20100f56
	seto 0x20100f57
	cmpw $0x81, 0x20001920(%ebx)
	movl $0, 0x20100f58
	setc 0x20100f5c
	setz 0x20100f5d
	sets 0x20100f5e
	seto 0x20100f5f
	movl $0x12345678, %eax
	cmpw 0x6c(%esp), %ax
	movl %eax, 0x20100f60
	setc 0x20100f64
	setz 0x20100f65
	sets 0x20100f66
	seto 0x20100f67
	movl $0x7fffffff, %eax
	cmpw %ax, 0x78(%esp)
	movl %eax, 0x20100f68
	setc 0x20100f6c
	setz 0x20100f6d
	sets 0x20100f6e
	seto 0x20100f6f
	movl $0xcafef00d, %eax
	cmpl 0x200059bc(%edi), %eax
	movl %eax, 0x20100f70
	setc 0x20100f74
	setz 0x20100f75
	sets 0x20100f76
	seto 0x20100f77
	movl $0x0, %eax
	cmpl %eax, 0x49f0(%esi,%ecx,4)
	movl %eax, 0x20100f78
	setc 0x20100f7c
	setz 0x20100f7d
	sets 0x20100f7e
	seto 0x20100f7f
	cmpl $0x25, 0x20005a24(%ebp,%ecx,4)
	movl $0, 0x20100f80
	setc 0x20100f84
	setz 0x20100f85
	sets 0x20100f86
	seto 0x20100f87
	cmpl $0x12345678, 0x20006a58(,%edx,4)
	movl $0, 0x20100f88
	setc 0x20100f8c
	setz 0x20100f8d
	sets 0x20100f8e
	seto 0x20100f8f
	movl $0x80808080, %eax
	cmpl -0x4c(%esp), %eax
	movl %eax, 0x20100f90
	setc 0x20100f94
	setz 0x20100f95
	sets 0x20100f96
	seto 0x20100f97
	movl $0xffffffff, %eax
	cmpl %eax, -0x40(%esp)
	movl %eax, 0x20100f98
	setc 0x20100f9c
	setz 0x20100f9d
	sets 0x20100f9e
	seto 0x20100f9f
	movl $0x12345678, %eax
	testb %ah, 0x40001af5(%esi)
	movl %eax, 0x20100fa0
	setc 0x20100fa4
	setz 0x20100fa5
	sets 0x20100fa6
	seto 0x20100fa7
	movl $0x7fffffff, %eax
	testb %ah, 0x60002b2a(%ebp)
	movl %eax, 0x20100fa8
	setc 0x20100fac
	setz 0x20100fad
	sets 0x20100fae
	seto 0x20100faf
	testb $0x25, 0x20005b5f(%edi)
	movl $0, 0x20100fb0
	setc 0x20100fb4
	setz 0x20100fb5
	sets 0x20100fb6
	seto 0x20100fb7
	testb $0x81, 0x4b90(%esi,%ecx,4)
	movl $0, 0x20100fb8
	setc 0x20100fbc
	setz 0x20100fbd
	sets 0x20100fbe
	seto 0x20100fbf
	movl $0x1, %eax
	testb %ah, -0x4(%esp)
	movl %eax, 0x20100fc0
	setc 0x20100fc4
	setz 0x20100fc5
	sets 0x20100fc6
	seto 0x20100fc7
	movl $0x7f7f7f7f, %eax
	testb %ah, 0x8(%esp)
	movl %eax, 0x20100fc8
	setc 0x20100fcc
	setz 0x20100fcd
	sets 0x20100fce
	seto 0x20100fcf
	movl $0x80808080, %eax
	testw %ax, -0x5fff63d2(%edi,%edx,2)
	movl %eax, 0x20100fd0
	setc 0x20100fd4
	setz 0x20100fd5
	sets 0x20100fd6
	seto 0x20100fd7
	movl $0xffffffff, %eax
	testw %ax, 0x20001c60(%ebx)
	movl %eax, 0x20100fd8
	setc 0x20100fdc
	setz 0x20100fdd
	sets 0x20100fde
	seto 0x20100fdf
	testw $0x25, 0x40001c96(%esi)
	movl $0, 0x20100fe0
	setc 0x20100fe4
	setz 0x20100fe5
	sets 0x20100fe6
	seto 0x20100fe7
	testw $0x81, 0x60002cc8(%ebp)
	movl $0, 0x20100fe8
	setc 0x20100fec
	setz 0x20100fed
	sets 0x20100fee
	seto 0x20100fef
	movl $0xcafef00d, %eax
	testw %ax, 0x44(%esp)
	movl %eax, 0x20100ff0
	setc 0x20100ff4
	setz 0x20100ff5
	sets 0x20100ff6
	seto 0x20100ff7
	movl $0x0, %eax
	testw %ax, 0x50(%esp)
	movl %eax, 0x20100ff8
	setc 0x20100ffc
	setz 0x20100ffd
	sets 0x20100ffe
	seto 0x20100fff
	movl $0x1, %eax
	testl %eax, 0x20005d64(%ebp,%ecx,4)
	movl %eax, 0x20101000
	setc 0x20101004
	setz 0x20101005
	sets 0x20101006
	seto 0x20101007
	movl $0x7f7f7f7f, %eax
	testl %eax, 0x20006d98(,%edx,4)
	movl %eax, 0x20101008
	setc 0x2010100c
	setz 0x2010100d
	sets 0x2010100e
	seto 0x2010100f
	testl $0x25, -0x5fff6234(%edi,%edx,2)
	movl $0, 0x20101010
	setc 0x20101014
	setz 0x20101015
	sets 0x20101016
	seto 0x20101017
	testl $0x12345678, 0x20001e00(%ebx)
	movl $0, 0x20101018
	setc 0x2010101c
	setz 0x2010101d
	sets 0x2010101e
	seto 0x2010101f
	movl $0x12345678, %eax
	testl %eax, -0x74(%esp)
	movl %eax, 0x20101020
	setc 0x20101024
	setz 0x20101025
	sets 0x20101026
	seto 0x20101027
	movl $0x7fffffff, %eax
	testl %eax, -0x68(%esp)
	movl %eax, 0x20101028
	setc 0x2010102c
	setz 0x2010102d
	sets 0x2010102e
	seto 0x2010102f
	leal 0x20005e9c(%edi), %eax
	movl %eax, 0x20101030
	leal 0x4ed0(%esi,%ecx,4), %eax
	movl %eax, 0x20101038
	leal 0x20005004(%ebp,%ecx,4), %eax
	movl %eax, 0x20101040
	leal 0x20006038(,%edx,4), %eax
	movl %eax, 0x20101048
	leal -0x5fff6f94(%edi,%edx,2), %eax
	movl %eax, 0x20101050
	leal 0x200010a0(%ebx), %eax
	movl %eax, 0x20101058
	leal 0x400010d4(%esi), %eax
	movl %eax, 0x20101060
	leal 0x60002108(%ebp), %eax
	movl %eax, 0x20101068
	movl $0xcafef00d, %eax
	pushl %eax
	addl $0x11, %eax
	pushl %eax
	popl %eax
	movl %eax, 0x20101070
	popl %eax
	movl %eax, 0x20101078
	pushl %esp
	popl %eax
	movl %eax, 0x20101080
	movl $0x0, %eax
	pushl %eax
	addl $0x11, %eax
	pushl %eax
	popl %eax
	movl %eax, 0x20101088
	popl %eax
	movl %eax, 0x20101090
	pushl %esp
	popl %eax
	movl %eax, 0x20101098
	movl %ebx, %eax
	cmpl %ebx, %eax
	je 1f
	movl $0xbad, %eax
1:
	movl %eax, 0x201010a0
	testl %ebx, %eax
	je 2f
	addl $0x55, %eax
2:
	movl %eax, 0x201010a8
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
	movb -0xfcffd51(%ebx,%edx,4), %cl
	movl %ecx, 0x201010b0
	movl $0x7f7f7f7f, %ecx
	movb %cl, -0xfcffc90(,%edx,8)
	movl %ecx, 0x201010b8
	movl $0x80808080, %ecx
	movb -0xfcffe6b(%ebx), %cl
	movl %ecx, 0x201010c0
	movl $0xffffffff, %ecx
	movb %cl, 0xf03002da
	movl %ecx, 0x201010c8
	movb $0xd, 0x20f(%esi)
	movl $0x7fffffff, %ecx
	movb 0x40(%esp), %cl
	movl %ecx, 0x201010d0
	movl $0xcafef00d, %ecx
	movb %cl, 0x4c(%esp)
	movl %ecx, 0x201010d8
	movl $0x0, %ecx
	movb -0xfcffd66(%ebx), %ch
	movl %ecx, 0x201010e0
	movl $0x1, %ecx
	movb %ch, 0xf03003df
	movl %ecx, 0x201010e8
	movl $0x7f7f7f7f, %ecx
	movb 0x310(%esi), %ch
	movl %ecx, 0x201010f0
	movl $0x80808080, %ecx
	movb %ch, -0xfcffb4b(%ebx,%edx,4)
	movl %ecx, 0x201010f8
	movb $0xff, -0xfcffa86(,%edx,8)
	movl $0x12345678, %ecx
	movb -0x6c(%esp), %ch
	movl %ecx, 0x20101100
	movl $0x7fffffff, %ecx
	movb %ch, -0x60(%esp)
	movl %ecx, 0x20101108
	movl $0xcafef00d, %ecx
	movw 0x416(%esi), %cx
	movl %ecx, 0x20101110
	movl $0x0, %ecx
	movw %cx, -0xfcffa48(%ebx,%edx,4)
	movl %ecx, 0x20101118
	movl $0x1, %ecx
	movw -0xfcff982(,%edx,8), %cx
	movl %ecx, 0x20101120
	movl $0x7f7f7f7f, %ecx
	movw %cx, -0xfcffb60(%ebx)
	movl %ecx, 0x20101128
	movw $0x5678, 0xf03005e6
	movl $0xffffffff, %ecx
	movw -0x18(%esp), %cx
	movl %ecx, 0x20101130
	movl $0x12345678, %ecx
	movw %cx, -0xc(%esp)
	movl %ecx, 0x20101138
	movl $0x7fffffff, %ecx
	movl -0xfcff880(,%edx,8), %ecx
	movl %ecx, 0x20101140
	movl $0xcafef00d, %ecx
	movl %ecx, -0xfcffa5c(%ebx)
	movl %ecx, 0x20101148
	movl $0x0, %ecx
	movl 0xf03006e8, %ecx
	movl %ecx, 0x20101150
	movl $0x1, %ecx
	movl %ecx, 0x61c(%esi)
	movl %ecx, 0x20101158
	movl $0xffffffff, -0xfcff840(%ebx,%edx,4)
	movl $0x80808080, %ecx
	movl 0x3c(%esp), %ecx
	movl %ecx, 0x20101160
	movl $0xffffffff, %ecx
	movl %ecx, 0x48(%esp)
	movl %ecx, 0x20101168
	movzbl 0xf03007ef, %ecx
	movl %ecx, 0x20101170
	movzbl 0x720(%esi), %ecx
	movl %ecx, 0x20101178
	movzbl 0x6c(%esp), %ecx
	movl %ecx, 0x20101180
	movsbl -0xfcff676(,%edx,8), %ecx
	movl %ecx, 0x20101188
	movsbl -0xfcff851(%ebx), %ecx
	movl %ecx, 0x20101190
	movsbl -0x70(%esp), %ecx
	movl %ecx, 0x20101198
	movzwl 0x826(%esi), %ecx
	movl %ecx, 0x201011a0
	movzwl -0xfcff638(%ebx,%edx,4), %ecx
	movl %ecx, 0x201011a8
	movzwl -0x4c(%esp), %ecx
	movl %ecx, 0x201011b0
	movswl -0xfcff750(%ebx), %ecx
	movl %ecx, 0x201011b8
	movswl 0xf03009f6, %ecx
	movl %ecx, 0x201011c0
	movswl -0x28(%esp), %ecx
	movl %ecx, 0x201011c8
	movl $0x1, %ecx
	addb -0xfcff531(%ebx,%edx,4), %ch
	movl %ecx, 0x201011d0
	setc 0x201011d4
	setz 0x201011d5
	sets 0x201011d6
	seto 0x201011d7
	movl $0x7f7f7f7f, %ecx
	addb %ch, -0xfcff470(,%edx,8)
	movl %ecx, 0x201011d8
	setc 0x201011dc
	setz 0x201011dd
	sets 0x201011de
	seto 0x201011df
	addb $0x25, -0xfcff64b(%ebx)
	movl $0, 0x201011e0
	setc 0x201011e4
	setz 0x201011e5
	sets 0x201011e6
	seto 0x201011e7
	addb $0x81, 0xf0300afa
	movl $0, 0x201011e8
	setc 0x201011ec
	setz 0x201011ed
	sets 0x201011ee
	seto 0x201011ef
	movl $0x12345678, %ecx
	addb 0x14(%esp), %ch
	movl %ecx, 0x201011f0
	setc 0x201011f4
	setz 0x201011f5
	sets 0x201011f6
	seto 0x201011f7
	movl $0x7fffffff, %ecx
	addb %ch, 0x20(%esp)
	movl %ecx, 0x201011f8
	setc 0x201011fc
	setz 0x201011fd
	sets 0x201011fe
	seto 0x201011ff
	movl $0xcafef00d, %ecx
	addw -0xfcff36a(,%edx,8), %cx
	movl %ecx, 0x20101200
	setc 0x20101204
	setz 0x20101205
	sets 0x20101206
	seto 0x20101207
	movl $0x0, %ecx
	addw %cx, -0xfcff548(%ebx)
	movl %ecx, 0x20101208
	setc 0x2010120c
	setz 0x2010120d
	sets 0x2010120e
	seto 0x2010120f
	addw $0x25, 0xf0300bfe
	movl $0, 0x20101210
	setc 0x20101214
	setz 0x20101215
	sets 0x20101216
	seto 0x20101217
	addw $0x81, 0xb30(%esi)
	movl $0, 0x20101218
	setc 0x2010121c
	setz 0x2010121d
	sets 0x2010121e
	seto 0x2010121f
	movl $0x80808080, %ecx
	addw 0x5c(%esp), %cx
	movl %ecx, 0x20101220
	setc 0x20101224
	setz 0x20101225
	sets 0x20101226
	seto 0x20101227
	movl $0xffffffff, %ecx
	addw %cx, 0x68(%esp)
	movl %ecx, 0x20101228
	setc 0x2010122c
	setz 0x2010122d
	sets 0x2010122e
	seto 0x2010122f
	movl $0x12345678, %ecx
	addl -0xfcff444(%ebx), %ecx
	movl %ecx, 0x20101230
	setc 0x20101234
	setz 0x20101235
	sets 0x20101236
	seto 0x20101237
	movl $0x7fffffff, %ecx
	addl %ecx, 0xf0300d00
	movl %ecx, 0x20101238
	setc 0x2010123c
	setz 0x2010123d
	sets 0x2010123e
	seto 0x2010123f
	addl $0x25, 0xc34(%esi)
	movl $0, 0x20101240
	setc 0x20101244
	setz 0x20101245
	sets 0x20101246
	seto 0x20101247
	addl $0x12345678, -0xfcff228(%ebx,%edx,4)
	movl $0, 0x20101248
	setc 0x2010124c
	setz 0x2010124d
	sets 0x2010124e
	seto 0x2010124f
	movl $0x1, %ecx
	addl -0x5c(%esp), %ecx
	movl %ecx, 0x20101250
	setc 0x20101254
	setz 0x20101255
	sets 0x20101256
	seto 0x20101257
	movl $0x7f7f7f7f, %ecx
	addl %ecx, -0x50(%esp)
	movl %ecx, 0x20101258
	setc 0x2010125c
	setz 0x2010125d
	sets 0x2010125e
	seto 0x2010125f
	movl $0x80808080, %ecx
	subb 0xf0300e05, %ch
	movl %ecx, 0x20101260
	setc 0x20101264
	setz 0x20101265
	sets 0x20101266
	seto 0x20101267
	movl $0xffffffff, %ecx
	subb %ch, 0xd3a(%esi)
	movl %ecx, 0x20101268
	setc 0x2010126c
	setz 0x2010126d
	sets 0x2010126e
	seto 0x2010126f
	subb $0x25, -0xfcff121(%ebx,%edx,4)
	movl $0, 0x20101270
	setc 0x20101274
	setz 0x20101275
	sets 0x20101276
	seto 0x20101277
	subb $0x81, -0xfcff060(,%edx,8)
	movl $0, 0x20101278
	setc 0x2010127c
	setz 0x2010127d
	sets 0x2010127e
	seto 0x2010127f
	movl $0xcafef00d, %ecx
	subb -0x14(%esp), %ch
	movl %ecx, 0x20101280
	setc 0x20101284
	setz 0x20101285
	sets 0x20101286
	seto 0x20101287
	movl $0x0, %ecx
	subb %ch, -0x8(%esp)
	movl %ecx, 0x20101288
	setc 0x2010128c
	setz 0x2010128d
	sets 0x2010128e
	seto 0x2010128f
	movl $0x1, %ecx
	subw 0xe3e(%esi), %cx
	movl %ecx, 0x20101290
	setc 0x20101294
	setz 0x20101295
	sets 0x20101296
	seto 0x20101297
	movl $0x7f7f7f7f, %ecx
	subw %cx, -0xfcff020(%ebx,%edx,4)
	movl %ecx, 0x20101298
	setc 0x2010129c
	setz 0x2010129d
	sets 0x2010129e
	seto 0x2010129f
	subw $0x25, -0xfcfef5a(,%edx,8)
	movl $0, 0x201012a0
	setc 0x201012a4
	setz 0x201012a5
	sets 0x201012a6
	seto 0x201012a7
	subw $0x81, -0xfcff138(%ebx)
	movl $0, 0x201012a8
	setc 0x201012ac
	setz 0x201012ad
	sets 0x201012ae
	seto 0x201012af
	movl $0x12345678, %ecx
	subw 0x34(%esp), %cx
	movl %ecx, 0x201012b0
	setc 0x201012b4
	setz 0x201012b5
	sets 0x201012b6
	seto 0x201012b7
	movl $0x7fffffff, %ecx
	subw %cx, 0x40(%esp)
	movl %ecx, 0x201012b8
	setc 0x201012bc
	setz 0x201012bd
	sets 0x201012be
	seto 0x201012bf
	movl $0xcafef00d, %ecx
	subl -0xfcffe1c(%ebx,%edx,4), %ecx
	movl %ecx, 0x201012c0
	setc 0x201012c4
	setz 0x201012c5
	sets 0x201012c6
	seto 0x201012c7
	movl $0x0, %ecx
	subl %ecx, -0xfcffd58(,%edx,8)
	movl %ecx, 0x201012c8
	setc 0x201012cc
	setz 0x201012cd
	sets 0x201012ce
	seto 0x201012cf
	subl $0x25, -0xfcfff34(%ebx)
	movl $0, 0x201012d0
	setc 0x201012d4
	setz 0x201012d5
	sets 0x201012d6
	seto 0x201012d7
	subl $0x12345678, 0xf0300210
	movl $0, 0x201012d8
	setc 0x201012dc
	setz 0x201012dd
	sets 0x201012de
	seto 0x201012df
	movl $0x80808080, %ecx
	subl 0x7c(%esp), %ecx
	movl %ecx, 0x201012e0
	setc 0x201012e4
	setz 0x201012e5
	sets 0x201012e6
	seto 0x201012e7
	movl $0xffffffff, %ecx
	subl %ecx, -0x78(%esp)
	movl %ecx, 0x201012e8
	setc 0x201012ec
	setz 0x201012ed
	sets 0x201012ee
	seto 0x201012ef
	movl $0x12345678, %ecx
	andb -0xfcffc51(,%edx,8), %ch
	movl %ecx, 0x201012f0
	setc 0x201012f4
	setz 0x201012f5
	sets 0x201012f6
	seto 0x201012f7
	movl $0x7fffffff, %ecx
	andb %ch, -0xfcffe30(%ebx)
	movl %ecx, 0x201012f8
	setc 0x201012fc
	setz 0x201012fd
	sets 0x201012fe
	seto 0x201012ff
	andb $0x25, 0xf0300315
	movl $0, 0x20101300
	setc 0x20101304
	setz 0x20101305
	sets 0x20101306
	seto 0x20101307
	andb $0x81, 0x24a(%esi)
	movl $0, 0x20101308
	setc 0x2010130c
	setz 0x2010130d
	sets 0x2010130e
	seto 0x2010130f
	movl $0x1, %ecx
	andb -0x3c(%esp), %ch
	movl %ecx, 0x20101310
	setc 0x20101314
	setz 0x20101315
	sets 0x20101316
	seto 0x20101317
	movl $0x7f7f7f7f, %ecx
	andb %ch, -0x30(%esp)
	movl %ecx, 0x20101318
	setc 0x2010131c
	setz 0x2010131d
	sets 0x2010131e
	seto 0x2010131f
	movl $0x80808080, %ecx
	andw -0xfcffd2a(%ebx), %cx
	movl %ecx, 0x20101320
	setc 0x20101324
	setz 0x20101325
	sets 0x20101326
	seto 0x20101327
	movl $0xffffffff, %ecx
	andw %cx, 0xf0300418
	movl %ecx, 0x20101328
	setc 0x2010132c
	setz 0x2010132d
	sets 0x2010132e
	seto 0x2010132f
	andw $0x25, 0x34e(%esi)
	movl $0, 0x20101330
	setc 0x20101334
	setz 0x20101335
	sets 0x20101336
	seto 0x20101337
	andw $0x81, -0xfcffb10(%ebx,%edx,4)
	movl $0, 0x20101338
	setc 0x2010133c
	setz 0x2010133d
	sets 0x2010133e
	seto 0x2010133f
	movl $0xcafef00d, %ecx
	andw 0xc(%esp), %cx
	movl %ecx, 0x20101340
	setc 0x20101344
	setz 0x20101345
	sets 0x20101346
	seto 0x20101347
	movl $0x0, %ecx
	andw %cx, 0x18(%esp)
	movl %ecx, 0x20101348
	setc 0x2010134c
	setz 0x2010134d
	sets 0x2010134e
	seto 0x2010134f
	movl $0x1, %ecx
	andl 0xf030051c, %ecx
	movl %ecx, 0x20101350
	setc 0x20101354
	setz 0x20101355
	sets 0x20101356
	seto 0x20101357
	movl $0x7f7f7f7f, %ecx
	andl %ecx, 0x450(%esi)
	movl %ecx, 0x20101358
	setc 0x2010135c
	setz 0x2010135d
	sets 0x2010135e
	seto 0x2010135f
	andl $0x25, -0xfcffa0c(%ebx,%edx,4)
	movl $0, 0x20101360
	setc 0x20101364
	setz 0x20101365
	sets 0x20101366
	seto 0x20101367
	andl $0x12345678, -0xfcff948(,%edx,8)
	movl $0, 0x20101368
	setc 0x2010136c
	setz 0x2010136d
	sets 0x2010136e
	seto 0x2010136f
	movl $0x12345678, %ecx
	andl 0x54(%esp), %ecx
	movl %ecx, 0x20101370
	setc 0x20101374
	setz 0x20101375
	sets 0x20101376
	seto 0x20101377
	movl $0x7fffffff, %ecx
	andl %ecx, 0x60(%esp)
	movl %ecx, 0x20101378
	setc 0x2010137c
	setz 0x2010137d
	sets 0x2010137e
	seto 0x2010137f
	movl $0xcafef00d, %ecx
	orb 0x555(%esi), %ch
	movl %ecx, 0x20101380
	setc 0x20101384
	setz 0x20101385
	sets 0x20101386
	seto 0x20101387
	movl $0x0, %ecx
	orb %ch, -0xfcff906(%ebx,%edx,4)
	movl %ecx, 0x20101388
	setc 0x2010138c
	setz 0x2010138d
	sets 0x2010138e
	seto 0x2010138f
	orb $0x25, -0xfcff841(,%edx,8)
	movl $0, 0x20101390
	setc 0x20101394
	setz 0x20101395
	sets 0x20101396
	seto 0x20101397
	orb $0x81, -0xfcffa20(%ebx)
	movl $0, 0x20101398
	setc 0x2010139c
	setz 0x2010139d
	sets 0x2010139e
	seto 0x2010139f
	movl $0x80808080, %ecx
	orb -0x64(%esp), %ch
	movl %ecx, 0x201013a0
	setc 0x201013a4
	setz 0x201013a5
	sets 0x201013a6
	seto 0x201013a7
	movl $0xffffffff, %ecx
	orb %ch, -0x58(%esp)
	movl %ecx, 0x201013a8
	setc 0x201013ac
	setz 0x201013ad
	sets 0x201013ae
	seto 0x201013af
	movl $0x12345678, %ecx
	orw -0xfcff802(%ebx,%edx,4), %cx
	movl %ecx, 0x201013b0
	setc 0x201013b4
	setz 0x201013b5
	sets 0x201013b6
	seto 0x201013b7
	movl $0x7fffffff, %ecx
	orw %cx, -0xfcff740(,%edx,8)
	movl %ecx, 0x201013b8
	setc 0x201013bc
	setz 0x201013bd
	sets 0x201013be
	seto 0x201013bf
	orw $0x25, -0xfcff91a(%ebx)
	movl $0, 0x201013c0
	setc 0x201013c4
	setz 0x201013c5
	sets 0x201013c6
	seto 0x201013c7
	orw $0x81, 0xf0300828
	movl $0, 0x201013c8
	setc 0x201013cc
	setz 0x201013cd
	sets 0x201013ce
	seto 0x201013cf
	movl $0x1, %ecx
	orw -0x1c(%esp), %cx
	movl %ecx, 0x201013d0
	setc 0x201013d4
	setz 0x201013d5
	sets 0x201013d6
	seto 0x201013d7
	movl $0x7f7f7f7f, %ecx
	orw %cx, -0x10(%esp)
	movl %ecx, 0x201013d8
	setc 0x201013dc
	setz 0x201013dd
	sets 0x201013de
	seto 0x201013df
	movl $0x80808080, %ecx
	orl -0xfcff63c(,%edx,8), %ecx
	movl %ecx, 0x201013e0
	setc 0x201013e4
	setz 0x201013e5
	sets 0x201013e6
	seto 0x201013e7
	movl $0xffffffff, %ecx
	orl %ecx, -0xfcff818(%ebx)
	movl %ecx, 0x201013e8
	setc 0x201013ec
	setz 0x201013ed
	sets 0x201013ee
	seto 0x201013ef
	orl $0x25, 0xf030092c
	movl $0, 0x201013f0
	setc 0x201013f4
	setz 0x201013f5
	sets 0x201013f6
	seto 0x201013f7
	orl $0x12345678, 0x860(%esi)
	movl $0, 0x201013f8
	setc 0x201013fc
	setz 0x201013fd
	sets 0x201013fe
	seto 0x201013ff
	movl $0xcafef00d, %ecx
	orl 0x2c(%esp), %ecx
	movl %ecx, 0x20101400
	setc 0x20101404
	setz 0x20101405
	sets 0x20101406
	seto 0x20101407
	movl $0x0, %ecx
	orl %ecx, 0x38(%esp)
	movl %ecx, 0x20101408
	setc 0x2010140c
	setz 0x2010140d
	sets 0x2010140e
	seto 0x2010140f
	movl $0x1, %ecx
	xorb -0xfcff711(%ebx), %ch
	movl %ecx, 0x20101410
	setc 0x20101414
	setz 0x20101415
	sets 0x20101416
	seto 0x20101417
	movl $0x7f7f7f7f, %ecx
	xorb %ch, 0xf0300a30
	movl %ecx, 0x20101418
	setc 0x2010141c
	setz 0x2010141d
	sets 0x2010141e
	seto 0x2010141f
	xorb $0x25, 0x965(%esi)
	movl $0, 0x20101420
	setc 0x20101424
	setz 0x20101425
	sets 0x20101426
	seto 0x20101427
	xorb $0x81, -0xfcff4f6(%ebx,%edx,4)
	movl $0, 0x20101428
	setc 0x2010142c
	setz 0x2010142d
	sets 0x2010142e
	seto 0x2010142f
	movl $0x12345678, %ecx
	xorb 0x74(%esp), %ch
	movl %ecx, 0x20101430
	setc 0x20101434
	setz 0x20101435
	sets 0x20101436
	seto 0x20101437
	movl $0x7fffffff, %ecx
	xorb %ch, -0x80(%esp)
	movl %ecx, 0x20101438
	setc 0x2010143c
	setz 0x2010143d
	sets 0x2010143e
	seto 0x2010143f
	movl $0xcafef00d, %ecx
	xorw 0xf0300b36, %cx
	movl %ecx, 0x20101440
	setc 0x20101444
	setz 0x20101445
	sets 0x20101446
	seto 0x20101447
	movl $0x0, %ecx
	xorw %cx, 0xa68(%esi)
	movl %ecx, 0x20101448
	setc 0x2010144c
	setz 0x2010144d
	sets 0x2010144e
	seto 0x2010144f
	xorw $0x25, -0xfcff3f2(%ebx,%edx,4)
	movl $0, 0x20101450
	setc 0x20101454
	setz 0x20101455
	sets 0x20101456
	seto 0x20101457
	xorw $0x81, -0xfcff330(,%edx,8)
	movl $0, 0x20101458
	setc 0x2010145c
	setz 0x2010145d
	sets 0x2010145e
	seto 0x2010145f
	movl $0x80808080, %ecx
	xorw -0x44(%esp), %cx
	movl %ecx, 0x20101460
	setc 0x20101464
	setz 0x20101465
	sets 0x20101466
	seto 0x20101467
	movl $0xffffffff, %ecx
	xorw %cx, -0x38(%esp)
	movl %ecx, 0x20101468
	setc 0x2010146c
	setz 0x2010146d
	sets 0x2010146e
	seto 0x2010146f
	movl $0x12345678, %ecx
	xorl 0xb6c(%esi), %ecx
	movl %ecx, 0x20101470
	setc 0x20101474
	setz 0x20101475
	sets 0x20101476
	seto 0x20101477
	movl $0x7fffffff, %ecx
	xorl %ecx, -0xfcff2f0(%ebx,%edx,4)
	movl %ecx, 0x20101478
	setc 0x2010147c
	setz 0x2010147d
	sets 0x2010147e
	seto 0x2010147f
	xorl $0x25, -0xfcff22c(,%edx,8)
	movl $0, 0x20101480
	setc 0x20101484
	setz 0x20101485
	sets 0x20101486
	seto 0x20101487
	xorl $0x12345678, -0xfcff408(%ebx)
	movl $0, 0x20101488
	setc 0x2010148c
	setz 0x2010148d
	sets 0x2010148e
	seto 0x2010148f
	movl $0x1, %ecx
	xorl 0x4(%esp), %ecx
	movl %ecx, 0x20101490
	setc 0x20101494
	setz 0x20101495
	sets 0x20101496
	seto 0x20101497
	movl $0x7f7f7f7f, %ecx
	xorl %ecx, 0x10(%esp)
	movl %ecx, 0x20101498
	setc 0x2010149c
	setz 0x2010149d
	sets 0x2010149e
	seto 0x2010149f
	movl $0x80808080, %ecx
	cmpb -0xfcff1eb(%ebx,%edx,4), %ch
	movl %ecx, 0x201014a0
	setc 0x201014a4
	setz 0x201014a5
	sets 0x201014a6
	seto 0x201014a7
	movl $0xffffffff, %ecx
	cmpb %ch, -0xfcff126(,%edx,8)
	movl %ecx, 0x201014a8
	setc 0x201014ac
	setz 0x201014ad
	sets 0x201014ae
	seto 0x201014af
	cmpb $0x25, -0xfcff301(%ebx)
	movl $0, 0x201014b0
	setc 0x201014b4
	setz 0x201014b5
	sets 0x201014b6
	seto 0x201014b7
	cmpb $0x81, 0xf0300e40
	movl $0, 0x201014b8
	setc 0x201014bc
	setz 0x201014bd
	sets 0x201014be
	seto 0x201014bf
	movl $0xcafef00d, %ecx
	cmpb 0x4c(%esp), %ch
	movl %ecx, 0x201014c0
	setc 0x201014c4
	setz 0x201014c5
	sets 0x201014c6
	seto 0x201014c7
	movl $0x0, %ecx
	cmpb %ch, 0x58(%esp)
	movl %ecx, 0x201014c8
	setc 0x201014cc
	setz 0x201014cd
	sets 0x201014ce
	seto 0x201014cf
	movl $0x1, %ecx
	cmpw -0xfcff022(,%edx,8), %cx
	movl %ecx, 0x201014d0
	setc 0x201014d4
	setz 0x201014d5
	sets 0x201014d6
	seto 0x201014d7
	movl $0x7f7f7f7f, %ecx
	cmpw %cx, -0xfcff200(%ebx)
	movl %ecx, 0x201014d8
	setc 0x201014dc
	setz 0x201014dd
	sets 0x201014de
	seto 0x201014df
	cmpw $0x25, 0xf0300f46
	movl $0, 0x201014e0
	setc 0x201014e4
	setz 0x201014e5
	sets 0x201014e6
	seto 0x201014e7
	cmpw $0x81, 0xe78(%esi)
	movl $0, 0x201014e8
	setc 0x201014ec
	setz 0x201014ed
	sets 0x201014ee
	seto 0x201014ef
	movl $0x12345678, %ecx
	cmpw -0x6c(%esp), %cx
	movl %ecx, 0x201014f0
	setc 0x201014f4
	setz 0x201014f5
	sets 0x201014f6
	seto 0x201014f7
	movl $0x7fffffff, %ecx
	cmpw %cx, -0x60(%esp)
	movl %ecx, 0x201014f8
	setc 0x201014fc
	setz 0x201014fd
	sets 0x201014fe
	seto 0x201014ff
	movl $0xcafef00d, %ecx
	cmpl -0xfcffffc(%ebx), %ecx
	movl %ecx, 0x20101500
	setc 0x20101504
	setz 0x20101505
	sets 0x20101506
	seto 0x20101507
	movl $0x0, %ecx
	cmpl %ecx, 0xf0300148
	movl %ecx, 0x20101508
	setc 0x2010150c
	setz 0x2010150d
	sets 0x2010150e
	seto 0x2010150f
	cmpl $0x25, 0x7c(%esi)
	movl $0, 0x20101510
	setc 0x20101514
	setz 0x20101515
	sets 0x20101516
	seto 0x20101517
	cmpl $0x12345678, -0xfcffde0(%ebx,%edx,4)
	movl $0, 0x20101518
	setc 0x2010151c
	setz 0x2010151d
	sets 0x2010151e
	seto 0x2010151f
	movl $0x80808080, %ecx
	cmpl -0x24(%esp), %ecx
	movl %ecx, 0x20101520
	setc 0x20101524
	setz 0x20101525
	sets 0x20101526
	seto 0x20101527
	movl $0xffffffff, %ecx
	cmpl %ecx, -0x18(%esp)
	movl %ecx, 0x20101528
	setc 0x2010152c
	setz 0x2010152d
	sets 0x2010152e
	seto 0x2010152f
	movl $0x12345678, %ecx
	testb %ch, 0xf030024f
	movl %ecx, 0x20101530
	setc 0x20101534
	setz 0x20101535
	sets 0x20101536
	seto 0x20101537
	movl $0x7fffffff, %ecx
	testb %ch, 0x180(%esi)
	movl %ecx, 0x20101538
	setc 0x2010153c
	setz 0x2010153d
	sets 0x2010153e
	seto 0x2010153f
	testb $0x25, -0xfcffcdb(%ebx,%edx,4)
	movl $0, 0x20101540
	setc 0x20101544
	setz 0x20101545
	sets 0x20101546
	seto 0x20101547
	testb $0x81, -0xfcffc16(,%edx,8)
	movl $0, 0x20101548
	setc 0x2010154c
	setz 0x2010154d
	sets 0x2010154e
	seto 0x2010154f
	movl $0x1, %ecx
	testb %ch, 0x24(%esp)
	movl %ecx, 0x20101550
	setc 0x20101554
	setz 0x20101555
	sets 0x20101556
	seto 0x20101557
	movl $0x7f7f7f7f, %ecx
	testb %ch, 0x30(%esp)
	movl %ecx, 0x20101558
	setc 0x2010155c
	setz 0x2010155d
	sets 0x2010155e
	seto 0x2010155f
	movl $0x80808080, %ecx
	testw %cx, 0x286(%esi)
	movl %ecx, 0x20101560
	setc 0x20101564
	setz 0x20101565
	sets 0x20101566
	seto 0x20101567
	movl $0xffffffff, %ecx
	testw %cx, -0xfcffbd8(%ebx,%edx,4)
	movl %ecx, 0x20101568
	setc 0x2010156c
	setz 0x2010156d
	sets 0x2010156e
	seto 0x2010156f
	testw $0x25, -0xfcffb12(,%edx,8)
	movl $0, 0x20101570
	setc 0x20101574
	setz 0x20101575
	sets 0x20101576
	seto 0x20101577
	testw $0x81, -0xfcffcf0(%ebx)
	movl $0, 0x20101578
	setc 0x2010157c
	setz 0x2010157d
	sets 0x2010157e
	seto 0x2010157f
	movl $0xcafef00d, %ecx
	testw %cx, 0x6c(%esp)
	movl %ecx, 0x20101580
	setc 0x20101584
	setz 0x20101585
	sets 0x20101586
	seto 0x20101587
	movl $0x0, %ecx
	testw %cx, 0x78(%esp)
	movl %ecx, 0x20101588
	setc 0x2010158c
	setz 0x2010158d
	sets 0x2010158e
	seto 0x2010158f
	movl $0x1, %ecx
	testl %ecx, -0xfcffad4(%ebx,%edx,4)
	movl %ecx, 0x20101590
	setc 0x20101594
	setz 0x20101595
	sets 0x20101596
	seto 0x20101597
	movl $0x7f7f7f7f, %ecx
	testl %ecx, -0xfcffa10(,%edx,8)
	movl %ecx, 0x20101598
	setc 0x2010159c
	setz 0x2010159d
	sets 0x2010159e
	seto 0x2010159f
	testl $0x25, -0xfcffbec(%ebx)
	movl $0, 0x201015a0
	setc 0x201015a4
	setz 0x201015a5
	sets 0x201015a6
	seto 0x201015a7
	testl $0x12345678, 0xf0300558
	movl $0, 0x201015a8
	setc 0x201015ac
	setz 0x201015ad
	sets 0x201015ae
	seto 0x201015af
	movl $0x12345678, %ecx
	testl %ecx, -0x4c(%esp)
	movl %ecx, 0x201015b0
	setc 0x201015b4
	setz 0x201015b5
	sets 0x201015b6
	seto 0x201015b7
	movl $0x7fffffff, %ecx
	testl %ecx, -0x40(%esp)
	movl %ecx, 0x201015b8
	setc 0x201015bc
	setz 0x201015bd
	sets 0x201015be
	seto 0x201015bf
	leal -0xfcff90c(,%edx,8), %ecx
	movl %ecx, 0x201015c0
	leal -0xfcffae8(%ebx), %ecx
	movl %ecx, 0x201015c8
	leal 0xf030065c, %ecx
	movl %ecx, 0x201015d0
	leal 0x590(%esi), %ecx
	movl %ecx, 0x201015d8
	leal -0xfcff8cc(%ebx,%edx,4), %ecx
	movl %ecx, 0x201015e0
	leal -0xfcff808(,%edx,8), %ecx
	movl %ecx, 0x201015e8
	leal -0xfcff9e4(%ebx), %ecx
	movl %ecx, 0x201015f0
	leal 0xf0300760, %ecx
	movl %ecx, 0x201015f8
	movl $0xcafef00d, %ecx
	pushl %ecx
	addl $0x11, %ecx
	pushl %ecx
	popl %ecx
	movl %ecx, 0x20101600
	popl %ecx
	movl %ecx, 0x20101608
	pushl %esp
	popl %ecx
	movl %ecx, 0x20101610
	movl $0x0, %ecx
	pushl %ecx
	addl $0x11, %ecx
	pushl %ecx
	popl %ecx
	movl %ecx, 0x20101618
	popl %ecx
	movl %ecx, 0x20101620
	pushl %esp
	popl %ecx
	movl %ecx, 0x20101628
	movl %ebx, %ecx
	cmpl %ebx, %ecx
	je 1f
	movl $0xbad, %ecx
1:
	movl %ecx, 0x20101630
	testl %ebx, %ecx
	je 2f
	addl $0x55, %ecx
2:
	movl %ecx, 0x20101638
	ljmp $0x33, $long_3
	.code64
long_3:
	movabsq $0x120000000, %rax
	xorl %ecx, %ecx
	movl 0x40(%eax), %ecx
	movl %ecx, 0x20101640
	addl %ecx, 0x140(%eax)
	xorl %ecx, %ecx
	movw 0x1042(%eax), %cx
	movl %ecx, 0x20101648
	addw %cx, 0x1142(%eax)
	xorl %ecx, %ecx
	movb 0x2041(%eax), %cl
	movl %ecx, 0x20101650
	addb %cl, 0x2141(%eax)
	movl $0x2b, %eax
	movl %eax, %fs
	movl %eax, %gs
	movl $0xfffff000, %eax
	wrfsbase %rax
	movl $0x20000000, %eax
	wrgsbase %rax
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
	movl $compat_4, 0x20107000
	movw $0x23, 0x20107004
	ljmp *0x20107000
	.code32
compat_4:
	movl $0x2b, %eax
	movl %eax, %ds
	movl %eax, %es
	movl $0x80808080, %eax
	movb %fs:0x1694(%edi), %al
	movl %eax, 0x20101658
	movl $0x80808080, %eax
	movb %al, %fs:0x1648(%ebx,%edx,4)
	movb $0x5a, %fs:0x15fc(%edi,%edx,8)
	movl $0x80808080, %eax
	addb %fs:0x1720(%esi,%ecx,1), %al
	movl %eax, 0x20101660
	setc 0x20101664
	setz 0x20101665
	sets 0x20101666
	seto 0x20101667
	movl $0x80808080, %eax
	subb %al, %fs:0x1754(%ebp,%ecx,1)
	movl %eax, 0x20101668
	setc 0x2010166c
	setz 0x2010166d
	sets 0x2010166e
	seto 0x2010166f
	cmpb $0x35, %fs:0x5758(%ebx,%edx,2)
	movl $0, 0x20101670
	setc 0x20101674
	setz 0x20101675
	sets 0x20101676
	seto 0x20101677
	movl $0x1, %eax
	movw %fs:0x200067bc(,%ecx,1), %ax
	movl %eax, 0x20101678
	movl $0x1, %eax
	movw %ax, %fs:0x1800(%ebx)
	movw $0x5a, %fs:0x1834(%edi)
	movl $0x1, %eax
	addw %fs:0x17e8(%ebx,%edx,4), %ax
	movl %eax, 0x20101680
	setc 0x20101684
	setz 0x20101685
	sets 0x20101686
	seto 0x20101687
	movl $0x1, %eax
	subw %ax, %fs:0x179c(%edi,%edx,8)
	movl %eax, 0x20101688
	setc 0x2010168c
	setz 0x2010168d
	sets 0x2010168e
	seto 0x2010168f
	cmpw $0x35, %fs:0x18c0(%esi,%ecx,1)
	movl $0, 0x20101690
	setc 0x20101694
	setz 0x20101695
	sets 0x20101696
	seto 0x20101697
	movl $0xcafef00d, %eax
	movl %fs:0x18f4(%ebp,%ecx,1), %eax
	movl %eax, 0x20101698
	movl $0xcafef00d, %eax
	movl %eax, %fs:0x58f8(%ebx,%edx,2)
	movl $0x5a, %fs:0x2000695c(,%ecx,1)
	movl $0xcafef00d, %eax
	addl %fs:0x19a0(%ebx), %eax
	movl %eax, 0x201016a0
	setc 0x201016a4
	setz 0x201016a5
	sets 0x201016a6
	seto 0x201016a7
	movl $0xcafef00d, %eax
	subl %eax, %fs:0x19d4(%edi)
	movl %eax, 0x201016a8
	setc 0x201016ac
	setz 0x201016ad
	sets 0x201016ae
	seto 0x201016af
	cmpl $0x35, %fs:0x1988(%ebx,%edx,4)
	movl $0, 0x201016b0
	setc 0x201016b4
	setz 0x201016b5
	sets 0x201016b6
	seto 0x201016b7
	movzbl %fs:0x193c(%edi,%edx,8), %eax
	movl %eax, 0x201016b8
	movsbl %fs:0x1a60(%esi,%ecx,1), %eax
	movl %eax, 0x201016c0
	movzwl %fs:0x1a94(%ebp,%ecx,1), %eax
	movl %eax, 0x201016c8
	movswl %fs:0x5a98(%ebx,%edx,2), %eax
	movl %eax, 0x201016d0
	pushl %fs:0x20006afc(,%ecx,1)
	popl %fs:0x1b40(%ebx)
	pushl %fs:0x1b74(%edi)
	popl %eax
	movl %eax, 0x201016d8
	pushl %fs:0x1b28(%ebx,%edx,4)
	popl %fs:0x1adc(%edi,%edx,8)
	pushl %fs:0x1c00(%esi,%ecx,1)
	popl %eax
	movl %eax, 0x201016e0
	pushl %fs:0x1c34(%ebp,%ecx,1)
	popl %fs:0x5c38(%ebx,%edx,2)
	pushl %fs:0x20006c9c(,%ecx,1)
	popl %eax
	movl %eax, 0x201016e8
	leal %fs:0x1ce0(%ebx), %eax
	movl %eax, 0x201016f0
	movl $0x7fffffff, %eax
	movb %gs:-0x1ffff2ec(%edi), %al
	movl %eax, 0x201016f8
	movl $0x7fffffff, %eax
	movb %al, %gs:-0x1ffff338(%ebx,%edx,4)
	movb $0x5a, %gs:-0x1ffff384(%edi,%edx,8)
	movl $0x7fffffff, %eax
	addb %gs:-0x1ffff260(%esi,%ecx,1), %al
	movl %eax, 0x20101700
	setc 0x20101704
	setz 0x20101705
	sets 0x20101706
	seto 0x20101707
	movl $0x7fffffff, %eax
	subb %al, %gs:-0x1ffff22c(%ebp,%ecx,1)
	movl %eax, 0x20101708
	setc 0x2010170c
	setz 0x2010170d
	sets 0x2010170e
	seto 0x2010170f
	cmpb $0x35, %gs:-0x1fffb228(%ebx,%edx,2)
	movl $0, 0x20101710
	setc 0x20101714
	setz 0x20101715
	sets 0x20101716
	seto 0x20101717
	movl $0xffffffff, %eax
	movw %gs:0x5e3c(,%ecx,1), %ax
	movl %eax, 0x20101718
	movl $0xffffffff, %eax
	movw %ax, %gs:-0x1ffff180(%ebx)
	movw $0x5a, %gs:-0x1ffff14c(%edi)
	movl $0xffffffff, %eax
	addw %gs:-0x1ffff198(%ebx,%edx,4), %ax
	movl %eax, 0x20101720
	setc 0x20101724
	setz 0x20101725
	sets 0x20101726
	seto 0x20101727
	movl $0xffffffff, %eax
	subw %ax, %gs:-0x200000e4(%edi,%edx,8)
	movl %eax, 0x20101728
	setc 0x2010172c
	setz 0x2010172d
	sets 0x2010172e
	seto 0x2010172f
	cmpw $0x35, %gs:-0x1fffffc0(%esi,%ecx,1)
	movl $0, 0x20101730
	setc 0x20101734
	setz 0x20101735
	sets 0x20101736
	seto 0x20101737
	movl $0x7f7f7f7f, %eax
	movl %gs:-0x1fffff8c(%ebp,%ecx,1), %eax
	movl %eax, 0x20101738
	movl $0x7f7f7f7f, %eax
	movl %eax, %gs:-0x1fffbf88(%ebx,%edx,2)
	movl $0x5a, %gs:0x50dc(,%ecx,1)
	movl $0x7f7f7f7f, %eax
	addl %gs:-0x1ffffee0(%ebx), %eax
	movl %eax, 0x20101740
	setc 0x20101744
	setz 0x20101745
	sets 0x20101746
	seto 0x20101747
	movl $0x7f7f7f7f, %eax
	subl %eax, %gs:-0x1ffffeac(%edi)
	movl %eax, 0x20101748
	setc 0x2010174c
	setz 0x2010174d
	sets 0x2010174e
	seto 0x2010174f
	cmpl $0x35, %gs:-0x1ffffef8(%ebx,%edx,4)
	movl $0, 0x20101750
	setc 0x20101754
	setz 0x20101755
	sets 0x20101756
	seto 0x20101757
	movzbl %gs:-0x1fffff44(%edi,%edx,8), %eax
	movl %eax, 0x20101758
	movsbl %gs:-0x1ffffe20(%esi,%ecx,1), %eax
	movl %eax, 0x20101760
	movzwl %gs:-0x1ffffdec(%ebp,%ecx,1), %eax
	movl %eax, 0x20101768
	movswl %gs:-0x1fffbde8(%ebx,%edx,2), %eax
	movl %eax, 0x20101770
	pushl %gs:0x527c(,%ecx,1)
	popl %gs:-0x1ffffd40(%ebx)
	pushl %gs:-0x1ffffd0c(%edi)
	popl %eax
	movl %eax, 0x20101778
	pushl %gs:-0x1ffffd58(%ebx,%edx,4)
	popl %gs:-0x1ffffda4(%edi,%edx,8)
	pushl %gs:-0x1ffffc80(%esi,%ecx,1)
	popl %eax
	movl %eax, 0x20101780
	pushl %gs:-0x1ffffc4c(%ebp,%ecx,1)
	popl %gs:-0x1fffbc48(%ebx,%edx,2)
	pushl %gs:0x541c(,%ecx,1)
	popl %eax
	movl %eax, 0x20101788
	leal %gs:-0x1ffffba0(%ebx), %eax
	movl %eax, 0x20101790
	movl $0x12340100, %ebx
	movl $0x5678fff0, %esi
	movl $0x1, %eax
	movb %gs:0x200(%bx), %al
	movl %eax, 0x20101798
	movl $0x1, %eax
	addb %al, %gs:0x200(%bx)
	movl %eax, 0x201017a0
	setc 0x201017a4
	setz 0x201017a5
	sets 0x201017a6
	seto 0x201017a7
	movl $0x80808080, %eax
	movb %gs:0x140(%si), %al
	movl %eax, 0x201017a8
	movl $0x80808080, %eax
	addb %al, %gs:0x140(%si)
	movl %eax, 0x201017b0
	setc 0x201017b4
	setz 0x201017b5
	sets 0x201017b6
	seto 0x201017b7
	movl $0x12345678, %eax
	movb %gs:0x20(%bx,%si), %al
	movl %eax, 0x201017b8
	movl $0x12345678, %eax
	addb %al, %gs:0x20(%bx,%si)
	movl %eax, 0x201017c0
	setc 0x201017c4
	setz 0x201017c5
	sets 0x201017c6
	seto 0x201017c7
	movl $0xcafef00d, %eax
	movw %gs:0x200(%bx), %ax
	movl %eax, 0x201017c8
	movl $0xcafef00d, %eax
	addw %ax, %gs:0x200(%bx)
	movl %eax, 0x201017d0
	setc 0x201017d4
	setz 0x201017d5
	sets 0x201017d6
	seto 0x201017d7
	movl $0x1, %eax
	movw %gs:0x140(%si), %ax
	movl %eax, 0x201017d8
	movl $0x1, %eax
	addw %ax, %gs:0x140(%si)
	movl %eax, 0x201017e0
	setc 0x201017e4
	setz 0x201017e5
	sets 0x201017e6
	seto 0x201017e7
	movl $0x80808080, %eax
	movw %gs:0x20(%bx,%si), %ax
	movl %eax, 0x201017e8
	movl $0x80808080, %eax
	addw %ax, %gs:0x20(%bx,%si)
	movl %eax, 0x201017f0
	setc 0x201017f4
	setz 0x201017f5
	sets 0x201017f6
	seto 0x201017f7
	movl $0x12345678, %eax
	movl %gs:0x200(%bx), %eax
	movl %eax, 0x201017f8
	movl $0x12345678, %eax
	addl %eax, %gs:0x200(%bx)
	movl %eax, 0x20101800
	setc 0x20101804
	setz 0x20101805
	sets 0x20101806
	seto 0x20101807
	movl $0xcafef00d, %eax
	movl %gs:0x140(%si), %eax
	movl %eax, 0x20101808
	movl $0xcafef00d, %eax
	addl %eax, %gs:0x140(%si)
	movl %eax, 0x20101810
	setc 0x20101814
	setz 0x20101815
	sets 0x20101816
	seto 0x20101817
	movl $0x1, %eax
	movl %gs:0x20(%bx,%si), %eax
	movl %eax, 0x20101818
	movl $0x1, %eax
	addl %eax, %gs:0x20(%bx,%si)
	movl %eax, 0x20101820
	setc 0x20101824
	setz 0x20101825
	sets 0x20101826
	seto 0x20101827
	ljmp $0x33, $long_4
	.code64
long_4:
	movabsq $0x20100000, %rsi
	movl $194, %ecx
	xorl %r8d, %r8d
1:	imulq $0x1000193, %r8, %r8
	addq (%rsi), %r8
	addq $8, %rsi
	decl %ecx
	jnz 1b
	movabsq $0x20100610, %rsi
	movl $194, %ecx
	xorl %r9d, %r9d
1:	imulq $0x1000193, %r9, %r9
	addq (%rsi), %r9
	addq $8, %rsi
	decl %ecx
	jnz 1b
	movabsq $0x20100c20, %rsi
	movl $194, %ecx
	xorl %r10d, %r10d
1:	imulq $0x1000193, %r10, %r10
	addq (%rsi), %r10
	addq $8, %rsi
	decl %ecx
	jnz 1b
	movabsq $0x20101230, %rsi
	movl $194, %ecx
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
