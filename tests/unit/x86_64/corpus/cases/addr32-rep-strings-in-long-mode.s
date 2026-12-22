/* SPDX-License-Identifier: GPL-2.0-or-later */
/* The address-size prefix on the repeated string instructions in long mode:
 * ESI, EDI and ECX address and count, the upper halves of RSI, RDI and RCX
 * are ignored on entry and cleared by the writes (SDM vol. 1 3.4.1.1 and
 * 3.6; vol. 2 REP, MOVS, STOS, LODS, CMPS, SCAS). Each case starts with
 * ones in the upper halves, so a form that used 64 bits would fault or show
 * them.
 *
 * Results in register order: REP MOVSB's RSI, RDI, RCX and the bytes it
 * wrote; REP STOSD's RDI, RCX and the last bytes; REP LODSB downwards RSI
 * and RAX; REPE CMPSB's RSI, RDI, RCX and flags; REPNE SCASB's RDI, RCX and
 * flags.
 */
/* CONFIG
{
  "MemoryRegions": {"0x20000000": "0x3000"},
  "RegData": {
    "R8": "0x2000000b",
    "R9": "0x2000100b",
    "R10": "0x0",
    "R11": "0xb0a0908070605",
    "R12": "0x2000110c",
    "R13": "0x0",
    "R14": "0x5a5a5a5a",
    "R15": "0x20000003",
    "RAX": "0x4444444444444405",
    "RBX": "0x2000000c",
    "RCX": "0x2000100c",
    "RDX": "0x4",
    "RSI": "0x4",
    "RDI": "0x20000005",
    "RBP": "0xb",
    "RSP": "0x44"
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

	/* REP MOVSB, eleven bytes. */
	movabsq $0xaaaaaaaa20000000, %rsi
	movabsq $0xbbbbbbbb20001000, %rdi
	movabsq $0xcccccccc0000000b, %rcx
	.byte 0x67, 0xf3, 0xa4
	movq %rsi, 0x20002900
	movq %rdi, 0x20002908
	movq %rcx, 0x20002910
	movq 0x20001004, %rax
	movq %rax, 0x20002918

	/* REP STOSD, three elements. */
	movabsq $0x1111111120001100, %rdi
	movabsq $0xdddddddd00000003, %rcx
	movl $0x5a5a5a5a, %eax
	.byte 0x67, 0xf3, 0xab
	movq %rdi, 0x20002920
	movq %rcx, 0x20002928
	movq 0x20001108, %rax
	movq %rax, 0x20002930

	/* REP LODSB downwards, four bytes; AL takes the last. */
	movabsq $0x2222222220000007, %rsi
	movabsq $0x3333333300000004, %rcx
	movabsq $0x4444444444444400, %rax
	std
	.byte 0x67, 0xf3, 0xac
	cld
	movq %rsi, 0x20002938
	movq %rax, 0x20002940

	/* REPE CMPSB stops at byte 11, which the copy did not write. */
	movabsq $0x5555555520000000, %rsi
	movabsq $0x6666666620001000, %rdi
	movabsq $0x7777777700000010, %rcx
	.byte 0x67, 0xf3, 0xa6
	pushfq
	popq %rbx
	andl $0x8d5, %ebx
	movq %rsi, 0x20002948
	movq %rdi, 0x20002950
	movq %rcx, 0x20002958
	movq %rbx, 0x20002960

	/* REPNE SCASB finds 5 at byte 4. */
	movl $5, %eax
	movabsq $0x8888888820000000, %rdi
	movabsq $0x9999999900000010, %rcx
	.byte 0x67, 0xf2, 0xae
	pushfq
	popq %rbx
	andl $0x8d5, %ebx
	movq %rdi, 0x20002968
	movq %rcx, 0x20002970
	movq %rbx, 0x20002978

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
