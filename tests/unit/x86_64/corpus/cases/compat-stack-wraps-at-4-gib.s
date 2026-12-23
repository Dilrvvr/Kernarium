/* SPDX-License-Identifier: GPL-2.0-or-later */
/* A 32-bit program's stack pointer is ESP, so it wraps at 4 GiB at either
 * operand size, and what 64-bit code left above bit 31 of RSP and RBP is not
 * part of an address (SDM vol. 1 3.3.5, vol. 2 PUSH, ENTER, LEAVE, IRET).
 * The first turns enter the 32-bit code with bits above 31 set, one
 * instruction each, after 64-bit code has read and written the pages 4 GiB
 * above the stack, which hold other contents: PUSHW, POPW, PUSHFW, POPFW,
 * PUSHAW, POPAW, 16-bit LEAVE and ENTER, a segment's PUSHW and POPW and
 * IRETL. The last puts ESP and EBP where a step crosses zero.
 *
 * R8 folds the low stack, R9 the pages above it, R10 the page below 4 GiB,
 * R11 what the 32-bit code logged and R12 what it stored elsewhere. */
/* CONFIG
{
  "MemoryRegions": {
    "0x100000": "0x2000",
    "0x100100000": "0x2000",
    "0xfffff000": "0x1000",
    "0x20108000": "0x1000"
  },
  "RegData": {
    "R8": "0xb9e3e2e62e9dc2b5",
    "R9": "0x777823d7c83b2f03",
    "R10": "0x6c7b45da9e211b48",
    "R11": "0x803fc6e73f5805c5",
    "R12": "0x2759cab7f860f755"
  }
}
*/
	.text
	.globl _start

	.macro fill address, words, seed
	movabsq $\address, %rdi
	movl $\seed, %eax
	movl $\words, %ecx
1:	movl %eax, (%rdi)
	addl $0x9e3779b1, %eax
	rorl $11, %eax
	addq $4, %rdi
	decl %ecx
	jnz 1b
	.endm

	.macro above address
	movabsq $\address + 0x10, %rax
	movq (%rax), %rbx
	movq %rbx, (%rax)
	.endm

	.macro fold address, qwords, register
	movabsq $\address, %rsi
	movl $\qwords, %ecx
	xorq \register, \register
1:	rolq $5, \register
	addq (%rsi), \register
	addq $8, %rsi
	decl %ecx
	jnz 1b
	.endm

	.macro word address, value
	movabsq $\address, %rax
	movw $\value, (%rax)
	.endm

	.macro long address, value
	movabsq $\address, %rax
	movl $\value, (%rax)
	.endm

	/* An IRETL frame: EIP, CS and EFLAGS. */
	.macro frame address, target, flags
	long \address, \target
	long \address + 4, 0x23
	long \address + 8, \flags
	.endm

	/* Run what follows in compatibility mode with these RSP and RBP, the
	 * pages above the stack the last ones 64-bit code reached. */
	.macro compat rsp, rbp
	above 0x100100000
	movabsq $\rsp, %rsp
	movabsq $\rbp, %rbp
	movl $1f, 0x20108f00
	movw $0x23, 0x20108f04
	ljmp *0x20108f00
	.code32
1:
	.endm

	.macro back
	ljmp $0x33, $2f
	.code64
2:
	.endm

	/* Log ESP, and keep its place out of the stack. */
	.macro note_esp
	movl %esp, %ecx
	movl %ecx, (%edi)
	addl $4, %edi
	.endm

	.macro note register
	movl \register, (%edi)
	addl $4, %edi
	.endm

	.code64
_start:
	fill 0x100000, 2048, 0x2468ace0
	fill 0x100100000, 2048, 0x97531fdb
	fill 0xfffff000, 1024, 0x0f1e2d3c
	/* Words the 16-bit POPs and POPFW read, below and above, that leave the
	 * flags usable: the low word sets CF, the upper OF and SF. */
	word 0x100840, 0x0247
	word 0x100100840, 0x0893
	word 0x100860, 0x002b
	word 0x100100860, 0x0000
	word 0x100880, 0x002b
	word 0xfffffffe, 0x0246
	frame 0x100a00, ok_iret, 0x246
	frame 0x100100a00, wrong_iret, 0x202
	frame 0xfffffff4, ok_iret_top, 0x212
	long 0x20108500, 0x3333
	movl $0x20108000, %edi

	compat 0x100100800, 0
	movl $0x2b, %eax
	movl %eax, %ds
	movl %eax, %es
	movl %eax, %ss
	movl $0x1111, %eax
	pushw %ax
	note_esp
	back
	compat 0x100100800, 0
	pushw $0x2222
	note_esp
	back
	compat 0x100100800, 0
	pushw 0x20108500
	note_esp
	back
	compat 0x100100800, 0
	xorl %ecx, %ecx
	popw %cx
	note %ecx
	note_esp
	back
	compat 0x100100800, 0
	popw 0x20108510
	note_esp
	back
	compat 0x100100800, 0
	popw 4(%esp)
	note_esp
	back
	compat 0x100100800, 0
	movl $5, %eax
	cmpl $9, %eax
	pushfw
	note_esp
	back
	compat 0x100100840, 0
	popfw
	/* Before anything sets a flag. */
	pushfw
	popw %cx
	movzwl %cx, %ecx
	note %ecx
	note_esp
	back
	compat 0x100100900, 0x100100900
	data16 leave
	note %ebp
	note_esp
	back
	compat 0x100100900, 0x100100a80
	data16 enter $0x10, $0
	note %ebp
	note_esp
	back
	compat 0x100100900, 0x100100a80
	data16 enter $0x8, $2
	note %ebp
	note_esp
	back
	compat 0x100100900, 0
	movl $0x11112222, %eax
	movl $0x33334444, %ecx
	movl $0x55556666, %edx
	movl $0x77778888, %ebx
	movl $0x99990000, %ebp
	movl $0xaaaabbbb, %esi
	pushaw
	note_esp
	back
	compat 0x100100b00, 0
	/* POPAW replaces DI, the log's pointer. */
	movl %edi, 0x20108f10
	popaw
	movl %eax, 0x20108540
	movl %ecx, 0x20108544
	movl %edx, 0x20108548
	movl %ebx, 0x2010854c
	movl %ebp, 0x20108550
	movl %esi, 0x20108554
	movl %edi, 0x20108558
	movl 0x20108f10, %edi
	note_esp
	back
	compat 0x100100860, 0
	popw %es
	movl %es, %ecx
	note %ecx
	note_esp
	movl $0x2b, %eax
	movl %eax, %es
	back
	compat 0x100100880, 0
	pushw %es
	note_esp
	back
	compat 0x100100a00, 0
	iretl
ok_iret:
	note_esp
	jmp after_iret
wrong_iret:
	movl $0xbad, (%edi)
	addl $4, %edi
after_iret:
	/* ESP and EBP at the top of the 32-bit space. */
	movl $0, %esp
	movl $0x4444, %eax
	pushw %ax
	note_esp
	movl $0, %esp
	movl $5, %eax
	cmpl $9, %eax
	pushfw
	note_esp
	movl $0, %esp
	pushw $0x0853
	note_esp
	movl $0xfffffffe, %esp
	xorl %ecx, %ecx
	popw %cx
	note %ecx
	note_esp
	movl $0xfffffffe, %esp
	popw 0x20108520
	note_esp
	movl $0xfffffffe, %ebp
	data16 leave
	note %ebp
	note_esp
	movl $0, %esp
	movl $0x100a80, %ebp
	data16 enter $4, $0
	note %ebp
	note_esp
	movl $0xfffffff0, %esp
	movl $0, %ebp
	data16 enter $0, $2
	note %ebp
	note_esp
	movl $0xfffffffe, %esp
	popfw
	pushfw
	popw %cx
	movzwl %cx, %ecx
	note %ecx
	/* The pushes above ran into the frame's EFLAGS. */
	movl $0x212, 0xfffffffc
	movl $0xfffffff4, %esp
	iretl
ok_iret_top:
	note_esp
	movl $0x100c00, %esp
	back
	fold 0x100000, 1024, %r8
	fold 0x100100000, 1024, %r9
	fold 0xfffff000, 512, %r10
	fold 0x20108000, 32, %r11
	fold 0x20108500, 16, %r12
	hlt
