/* SPDX-License-Identifier: GPL-2.0-or-later */
/* The address-size prefix on string instructions in long mode, outside the
 * ordinary repeat: each form once without REP, the REP forms with ECX zero
 * and the upper half of RCX set, which touch nothing, and REP LODSB through
 * FS wrapping ESI at 4 GiB, upwards and downwards (SDM vol. 1 3.4.1.1 and
 * 3.6; vol. 2 REP, MOVS, STOS, LODS, CMPS, SCAS). The zero-count results are
 * the low halves alone: what becomes of the upper halves then is not
 * architectural.
 *
 * Results in register order: MOVSB's RSI and RDI; STOSD's RDI; LODSD's RAX
 * and RSI; CMPSB's flags, RSI and RDI; SCASB's flags and RDI; after the
 * zero counts ECX with ESI, then EDI with the flags; the wrap upwards RSI
 * and RAX, downwards RSI and RAX.
 */
/* CONFIG
{
  "MemoryRegions": {"0x20000000": "0x3000", "0x11ffff000": "0x1000"},
  "RegData": {
    "R8": "0x20000002",
    "R9": "0x20001001",
    "R10": "0x20001014",
    "R11": "0x8070605",
    "R12": "0x20000008",
    "R13": "0x95",
    "R14": "0x20000001",
    "R15": "0x20001001",
    "RAX": "0x44",
    "RBX": "0x20000005",
    "RCX": "0x2000000000000000",
    "RDX": "0x4420001000",
    "RSI": "0x2",
    "RDI": "0x8070602",
    "RBP": "0xfffffffe",
    "RSP": "0x80706bb"
  }
}
*/
	.text
	.globl _start
	.code64
_start:
	movq $0x20002800, %rsp
	cld
	movabsq $0x0807060504030201, %rax
	movq %rax, 0x20000000
	movabsq $0x100f0e0d0c0b0a09, %rax
	movq %rax, 0x20000008

	/* MOVSB copies byte 1 to the destination. */
	movabsq $0xaaaaaaaa20000001, %rsi
	movabsq $0xbbbbbbbb20001000, %rdi
	.byte 0x67, 0xa4
	movq %rsi, 0x20002900
	movq %rdi, 0x20002908

	movabsq $0xcccccccc20001010, %rdi
	movl $0x11223344, %eax
	.byte 0x67, 0xab
	movq %rdi, 0x20002910

	movabsq $0xdddddddd20000004, %rsi
	movabsq $0xeeeeeeeeeeeeeeee, %rax
	.byte 0x67, 0xad
	movq %rax, 0x20002918
	movq %rsi, 0x20002920

	movabsq $0x1111111120000000, %rsi
	movabsq $0x2222222220001000, %rdi
	.byte 0x67, 0xa6
	pushfq
	popq %rbx
	andl $0x8d5, %ebx
	movq %rbx, 0x20002928
	movq %rsi, 0x20002930
	movq %rdi, 0x20002938

	movl $5, %eax
	movabsq $0x3333333320000004, %rdi
	.byte 0x67, 0xae
	pushfq
	popq %rbx
	andl $0x8d5, %ebx
	movq %rbx, 0x20002940
	movq %rdi, 0x20002948

	/* Zero counts: no access, no flag change, ECX, ESI and EDI stay. */
	movabsq $0x1234567800000000, %rcx
	movabsq $0xaaaaaaaa20000000, %rsi
	movabsq $0xbbbbbbbb20001000, %rdi
	cmpl %eax, %eax
	.byte 0x67, 0xf3, 0xa4
	.byte 0x67, 0xf3, 0xab
	.byte 0x67, 0xf3, 0xac
	.byte 0x67, 0xf3, 0xa6
	.byte 0x67, 0xf2, 0xae
	pushfq
	popq %rbx
	andl $0x8d5, %ebx
	movl %ecx, 0x20002950
	movl %esi, 0x20002954
	movl %edi, 0x20002958
	movl %ebx, 0x2000295c

	/* ESI wraps at 4 GiB under FS: 0xfffffffe, 0xffffffff, 0, 1. */
	movl $0x20000000, %eax
	wrfsbase %rax
	movabsq $0x11ffffffe, %rbx
	movw $0xbbaa, (%rbx)
	movabsq $0x77777777fffffffe, %rsi
	movabsq $0x8888888800000004, %rcx
	movl $0x08070600, %eax
	.byte 0x64, 0x67, 0xf3, 0xac
	movq %rsi, 0x20002960
	movq %rax, 0x20002968
	/* Downwards from 1: 1, 0, 0xffffffff. */
	movl $1, %esi
	movl $3, %ecx
	std
	.byte 0x64, 0x67, 0xf3, 0xac
	cld
	movq %rsi, 0x20002970
	movq %rax, 0x20002978
	xorl %eax, %eax
	wrfsbase %rax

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
	movq 0x20002958, %rdx
	movq 0x20002960, %rsi
	movq 0x20002968, %rdi
	movq 0x20002970, %rbp
	movq 0x20002978, %rsp
	hlt
