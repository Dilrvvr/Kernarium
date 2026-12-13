/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Where the software TLB (memory/tlb.hpp) keeps its displaced read, for the
 * cold paths of both engines; assembly_layout.hpp verifies each offset. It is
 * a header of its own because assembly_offsets.h is an input of the AOT
 * artifact, which reads nothing here.
 *
 * The fields follow the table, so a path reaches them in two words: an ADD of
 * UML_TLB_VICTIM_BASE to the TLB's address, then a load or store at the field's
 * offset from there. The key and the delta after it are loaded as a pair.
 */
/* The end of the table (16,384 entries of 32 bytes), a multiple of 4 KiB. */
#define UML_TLB_VICTIM_BASE 524288
/* From there: a byte, then the key and the delta. */
#define UML_TLB_VICTIM_BUDGET 34
#define UML_TLB_VICTIM_PAGE 40
