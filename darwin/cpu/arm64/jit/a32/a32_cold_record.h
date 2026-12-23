/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef UML_CPU_ARM64_JIT_A32_COLD_RECORD_H
#define UML_CPU_ARM64_JIT_A32_COLD_RECORD_H

/*
 * The record a cold path of an AArch32 translation leaves behind its call of
 * the shared cold routine (jit_a32_cold.S), read by assembly and written by
 * A32Compiler. The words after the BL are:
 *
 *   a memory access    B continuation; flags; PC; instruction[; crossing]
 *                      [; vectors]
 *   a slow helper      flags; PC; instruction[; vectors]
 *   a linked exit      flags; PC of the successor
 *   an indirect exit   flags[; PC of the exit, where no cell matched]
 *
 * The crossing word is the distance in words from itself to the path that
 * serves an access across two pages. The vector words list the changed vector
 * registers that are written back before the slow helper reads CpuState: up
 * to three entries from bit 0, each the index of the register's host in
 * resident_vector_hosts plus one (five bits) and the guest's Q register (four
 * bits). A zero entry ends a word's list, and bit 31 says that a word
 * follows. A branch has bit 31 clear, so the first word tells an access from
 * the other two.
 */
#define UML_A32_COLD_NO_SITE 31   /* a slow helper or a linked exit */
#define UML_A32_COLD_LINK 30      /* a linked exit */
#define UML_A32_COLD_THUMB 29     /* the PC is a T32 one */
#define UML_A32_COLD_NZCV 28      /* the host flags are the guest's */
#define UML_A32_COLD_WRITE 27
#define UML_A32_COLD_FOLD 26      /* the pointer goes to x9 and zero to x8 */
#define UML_A32_COLD_INDIRECT 27  /* a linked exit: the key is in x8 */
#define UML_A32_COLD_MISS 26      /* and its site, in x11, missed */
#define UML_A32_COLD_CROSSING 25  /* the crossing word is there */
#define UML_A32_COLD_VECTORS 24   /* the vector words are there */
#define UML_A32_COLD_VECTOR_ENTRIES 3
#define UML_A32_COLD_VECTOR_ENTRY_BITS 9
#define UML_A32_COLD_VECTOR_SLOT_BITS 5
/* The offset of the access's last byte where it can cross a page, or zero. */
#define UML_A32_COLD_SPAN 14
#define UML_A32_COLD_SPAN_BITS 8
/* ITSTATE and the instructions retired before this one, as
 * uml_arm64_jit_a32_execute_in_block takes them; a linked exit's count. */
#define UML_A32_COLD_PACKED_BITS 14

#endif
