/* SPDX-License-Identifier: GPL-2.0-or-later */
.syntax unified
.arm
.text
.global _start
_start:
	mov r7, #172                @ prctl
	mov r0, #54                 @ PR_PAC_RESET_KEYS
	mov r1, #16                 @ PR_PAC_APGAKEY
	mov r2, #0
	mov r3, #0
	mov r4, #0
	svc #0
	cmn r0, #22
	bne 1f
	mov r0, #60                 @ PR_PAC_SET_ENABLED_KEYS
	mov r1, #15
	svc #0
	cmn r0, #22
	bne 1f
	mov r0, #61                 @ PR_PAC_GET_ENABLED_KEYS
	mov r1, #0
	svc #0
	cmn r0, #22
	bne 1f
	mov r0, #0
	b 2f
1:
	mov r0, #1
2:
	mov r7, #1                  @ exit
	svc #0
