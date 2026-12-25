/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Bit strings under the address-size prefix: BT, BTS, BTR and BTC on memory
 * with a register bit offset that moves the operand past the top of the
 * address space in both directions, at 16 bits in compatibility mode and at
 * 32 bits in long mode, through FS so that both are addresses a native user
 * process maps. The unit the offset selects joins the effective address,
 * which the address size truncates before the segment base adds (Linux
 * arch/x86/kvm/emulate.c, fetch_bit_operand); an immediate offset stays
 * within its operand, whose bytes run on past the top (SDM vol. 2 BT, BTS;
 * vol. 1 3.6).
 *
 * R8-R11: the dwords at 0x20000000/4, 0x20000010/0x2000fffc,
 * 0x20010000/0x20010010 and 0x11ffffff8/c; R12 and R13 the carries, one
 * byte each.
 */
/* CONFIG
{
  "MemoryRegions": {"0x20000000": "0x13000", "0x11ffff000": "0x1000"},
  "RegData": {
    "R8": "0x222222221111119f",
    "R9": "0x4445444433333333",
    "R10": "0x666666665555d555",
    "R11": "0x8888888977777776",
    "R12": "0x10000",
    "R13": "0x1"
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
	movabsq $0x20000000, %rax
	movl $0x11111111, (%rax)
	movabsq $0x20000004, %rax
	movl $0x22222222, (%rax)
	movabsq $0x20000010, %rax
	movl $0x33333333, (%rax)
	movabsq $0x2000fffc, %rax
	movl $0x44444444, (%rax)
	movabsq $0x20010000, %rax
	movl $0x55555555, (%rax)
	movabsq $0x20010010, %rax
	movl $0x66666666, (%rax)
	movabsq $0x11ffffff8, %rax
	movl $0x77777777, (%rax)
	movabsq $0x11ffffffc, %rax
	movl $0x88888888, (%rax)
	movl $compat_entry, 0x20012000
	movw $0x23, 0x20012004
	ljmp *0x20012000

	.code32
compat_entry:
	movl $0x2b, %eax
	movl %eax, %ds
	movl %eax, %es
	movl $0x20012800, %esp
	movl $0x1111fffe, %ebx
	movl $0x22220013, %ecx
	/* bts word fs:[bx], cx wraps upwards */
	.byte 0x64, 0x67, 0x66, 0x0f, 0xab, 0x0f
	setc 0x20011800
	movl $0x33330002, %ebx
	movl $0x4444ffe0, %ecx
	/* bts word fs:[bx], cx wraps downwards */
	.byte 0x64, 0x67, 0x66, 0x0f, 0xab, 0x0f
	setc 0x20011801
	movl $0x5555fff0, %esi
	movl $261, %eax
	/* bt dword fs:[si], eax wraps upwards */
	.byte 0x64, 0x67, 0x0f, 0xa3, 0x04
	setc 0x20011802
	movl $0x6666fff8, %edi
	movl $33, %eax
	/* btr dword fs:[di+4], eax */
	.byte 0x64, 0x67, 0x0f, 0xb3, 0x45, 0x04
	setc 0x20011803
	movl $0x7777fffe, %ebx
	/* btc dword fs:[bx], 31 does not wrap inside the operand */
	.byte 0x64, 0x67, 0x0f, 0xba, 0x3f, 0x1f
	setc 0x20011804
	movl $0x8888fffc, %ebx
	movl $34, %ecx
	/* lock bts dword fs:[bx], ecx wraps upwards */
	.byte 0xf0, 0x64, 0x67, 0x0f, 0xab, 0x0f
	setc 0x20011805
	movl $long_entry, 0x20012000
	movw $0x33, 0x20012004
	ljmp *0x20012000

	.code64
long_entry:
	movabsq $0x11111111fffffffc, %rax
	movabsq $0x2222222200000027, %rcx
	/* bts dword fs:[eax], ecx wraps upwards */
	.byte 0x64, 0x67, 0x0f, 0xab, 0x08
	setc 0x20011806
	movl $4, %eax
	movl $-64, %ecx
	/* btc dword fs:[eax], ecx wraps downwards */
	.byte 0x64, 0x67, 0x0f, 0xbb, 0x08
	setc 0x20011807
	xorl %eax, %eax
	movq $-64, %rcx
	/* btr qword fs:[eax], rcx wraps downwards */
	.byte 0x64, 0x67, 0x48, 0x0f, 0xb3, 0x08
	setc 0x20011808
	movl $0xfffffff8, %eax
	movl $65, %ecx
	/* lock bts dword fs:[eax], ecx wraps upwards */
	.byte 0xf0, 0x64, 0x67, 0x0f, 0xab, 0x08
	setc 0x20011809
	xorl %eax, %eax
	wrfsbase %rax
	movq 0x20000000, %r8
	movl 0x2000fffc, %eax
	shlq $32, %rax
	movl 0x20000010, %r9d
	orq %rax, %r9
	movl 0x20010010, %eax
	shlq $32, %rax
	movl 0x20010000, %r10d
	orq %rax, %r10
	movabsq $0x11ffffff8, %rax
	movq (%rax), %r11
	movq 0x20011800, %r12
	movq 0x20011808, %r13
	hlt
