/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Exercise the hot dependent OR after RDTSCP. The AUX result must be
 * zero-extended and match RDPID on the same CPU. Retry on migration.
 */
/* CONFIG
{"PinCPU": true, "RegData": {"R8": "1", "R10": "1"}}
*/
	.text
	.globl _start
_start:
	mov $32, %r15d
.Lretry:
	rdpid %r12
	lfence
	rdtsc
	lfence
	shl $32, %rdx
	or %rdx, %rax
	mov %rax, %r13
	movabs $0xffffffff00000000, %rcx
	/* Complement the sampled AUX so the old OR input contributes bits. */
	mov %r12d, %r9d
	not %r9
	rdtscp
	or %ecx, %r9d
	lfence
	shl $32, %rdx
	or %rdx, %rax
	mov %rax, %r14
	rdpid %rbx
	cmp %r12, %rbx
	je .Lcompare
	dec %r15d
	jnz .Lretry
	hlt
.Lcompare:
	cmp %rbx, %rcx
	sete %r8b
	mov $-1, %r11d
	cmp %r11, %r9
	sete %r9b
	and %r9b, %r8b
	cmp %r13, %r14
	setae %r10b
	hlt
