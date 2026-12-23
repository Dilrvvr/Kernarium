/* SPDX-License-Identifier: GPL-2.0-or-later */
/* A register bit offset moves the address of the BT, BTS, BTR or BTC operand,
 * and in compatibility mode that sum wraps at 4 GiB, both when it carries
 * past the top and when it borrows below zero (SDM vol. 1 3.3.5, vol. 2 BT).
 * The pages 4 GiB above the low data hold other contents, written from 64-bit
 * code before the 32-bit code runs, so a longer address finds or changes
 * them. Each operation runs at 16 and 32 bits, with and without LOCK.
 *
 * R8 folds the low data, R9 the pages above it, R10 the page below 4 GiB and
 * R11 the carry each instruction left. */
/* CONFIG
{
  "MemoryRegions": {
    "0x100000": "0x4000",
    "0x100100000": "0x4000",
    "0xfffff000": "0x1000",
    "0x20100000": "0x1000"
  },
  "RegData": {
    "R8": "0x1cc58054c1b031c5",
    "R9": "0xe1f9a3c5e8e31aa5",
    "R10": "0x14cbb5cc073ad9f",
    "R11": "0x480048085a400808"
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

	/* Read and written by 64-bit code, so the engine holds the pages'
	 * translations. */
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

	/* One 32-bit or 16-bit operation on a register bit offset, and its
	 * carry into the log. */
	.macro bit32 operation, base, offset
	movl $\base, %ebx
	movl $\offset, %eax
	\operation\()l %eax, (%ebx)
	setc (%edi)
	incl %edi
	.endm

	.macro bit16 operation, base, offset
	movl $\base, %ebx
	movl $\offset, %eax
	\operation\()w %ax, (%ebx)
	setc (%edi)
	incl %edi
	.endm

	.macro locked32 operation, base, offset
	movl $\base, %ebx
	movl $\offset, %eax
	lock \operation\()l %eax, (%ebx)
	setc (%edi)
	incl %edi
	.endm

	.macro locked16 operation, base, offset
	movl $\base, %ebx
	movl $\offset, %eax
	lock \operation\()w %ax, (%ebx)
	setc (%edi)
	incl %edi
	.endm

	.code64
_start:
	fill 0x100000, 4096, 0x89abcdef
	fill 0x100100000, 4096, 0x13579bdf
	fill 0xfffff000, 1024, 0x55aa33cc
	above 0x100100000
	above 0x100101000
	above 0x100102000
	above 0x100103000
	movl $compat, 0x20100f00
	movw $0x23, 0x20100f04
	ljmp *0x20100f00

	.code32
compat:
	movl $0x2b, %eax
	movl %eax, %ds
	movl %eax, %es
	movl %eax, %ss
	movl $0x20100000, %edi
	/* The offset selects the doubleword 4 * (offset >> 5) past the base:
	 * 0xf8000000 plus 0x08100000 carries to 0x100000. */
	bit32 bt, 0xf8000000, 0x40800023
	bit32 bts, 0xf8000000, 0x40800047
	bit32 btr, 0xf8000000, 0x4080006c
	bit32 btc, 0xf8000000, 0x4080009e
	locked32 bts, 0xf8000000, 0x408000a1
	locked32 btr, 0xf8000000, 0x408000c4
	locked32 btc, 0xf8000000, 0x408000e9
	/* An unaligned locked operand takes the split lock. */
	locked32 bts, 0xf8000001, 0x40800071
	locked32 btc, 0xf8000001, 0x408000b2
	/* A base of 4 and a negative offset borrow to the top page. */
	bit32 bt, 4, 0xffffffc5
	bit32 bts, 4, 0xffffffa9
	bit32 btr, 4, 0xffffff8f
	bit32 btc, 4, 0xffffff71
	locked32 bts, 4, 0xffffff52
	locked32 btr, 4, 0xffffff33
	locked32 btc, 4, 0xffffff15
	/* A 16-bit operand's offset is AX alone, sign-extended. */
	bit16 bt, 4, 0x7fffffd3
	bit16 bts, 4, 0x7fffffb7
	bit16 btr, 4, 0x7fffff9a
	bit16 btc, 4, 0x7fffff82
	locked16 bts, 4, 0x7fffff66
	locked16 btr, 4, 0x7fffff41
	locked16 btc, 4, 0x7fffff2c
	/* An index and a displacement besides, and the stack's segment. */
	movl $0xf8000000, %ebx
	movl $0x400, %esi
	movl $0x40800013, %eax
	btsl %eax, 0x1000(%ebx,%esi,4)
	setc (%edi)
	incl %edi
	movl $4, %esp
	movl $0xffffffc9, %eax
	btcl %eax, (%esp)
	setc (%edi)
	incl %edi
	movl $0xf7fffffc, %ebp
	movl $0x40800115, %eax
	btrl %eax, 4(%ebp)
	setc (%edi)
	incl %edi
	movl $0x20100800, %esp
	ljmp $0x33, $long

	.code64
long:
	fold 0x100000, 2048, %r8
	fold 0x100100000, 2048, %r9
	fold 0xfffff000, 512, %r10
	fold 0x20100000, 8, %r11
	hlt
