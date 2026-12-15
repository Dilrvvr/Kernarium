/* SPDX-License-Identifier: GPL-2.0-or-later */
/* In long mode SAHF updates only SF, ZF, AF, PF and CF. LAHF changes
 * only AH, forces bit 1 and clears bits 3 and 5. SAHF leaves OF alone.
 */
/* CONFIG
{
  "RegData": {
    "RAX": "0x0123456789ab02ef",
    "R8": "0x0123456789abd7ef",
    "R9": "1"
  }
}
*/
	.text
	.globl _start
_start:
	movb $0x7f, %al
	addb $1, %al
	movabsq $0x0123456789abffef, %rax
	sahf
	lahf
	movq %rax, %r8
	seto %r9b
	movb $0x2a, %ah
	sahf
	lahf
	hlt
