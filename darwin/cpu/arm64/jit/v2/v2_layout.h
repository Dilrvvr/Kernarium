/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * The host frame of the v2 A64 backend (v2_trampolines.S builds it, the exit
 * thunks read it, and v2_abi.hpp checks it against the C++ declarations).
 * The frame is entered with a Darwin frame record at its base, so that a host
 * unwinder walks through translated code by x29.
 *
 *   +0    x29, x30 (the frame record)
 *   +16   CpuState *
 *   +24   B0, the budget the dispatch was entered with
 *   +32   the guest registers that no host register holds, in the order
 *         x18, x23, x24, x25, x26, x27, x28, x29
 *   +96   the host's x19-x28
 *   +176  the RuntimeContext * of the executor (v2_runtime.hpp)
 *   +184  the MemSite * a terminal exit of a memory site is running
 *   +192  the context's flags the unit was entered with
 *   +200  a word a unit may spill (an exclusive run keeps the write
 *         translation's delta there)
 *   +208  the base of the indirect-target table and the dispatch's tag in
 *         its keys (a pair, which an indirect branch's probe loads at once)
 *   +224  the caller's d8-d15, while the unit holds the guest's vectors
 */
#define UML_V2_FRAME_BYTES 288
#define UML_V2_SLOT_CPU 16
#define UML_V2_SLOT_B0 24
#define UML_V2_SLOT_GUEST 32
#define UML_V2_SLOT_HOST 96
#define UML_V2_GUEST_SLOTS 8
#define UML_V2_SLOT_CTX 176
#define UML_V2_SLOT_SITE 184
#define UML_V2_SLOT_FLAGS 192
#define UML_V2_SLOT_SPILL 200
#define UML_V2_SLOT_ITAB 208
#define UML_V2_SLOT_TAG 216
#define UML_V2_SLOT_D8 224

/* The two entries of the RuntimeContext the thunk calls (v2_runtime.hpp
 * checks them), and the fields of a MemSite its terminal exit reads. */
#define UML_V2_CTX_REFILL 0
#define UML_V2_CTX_TERMINAL 8
#define UML_V2_CTX_FLAGS 16
/* The table of indirect targets and the tag of the dispatch (copied into the
 * frame at entry), the patch word of the link site a unit left through, and
 * whether it left through an indirect branch's miss (the exits write them). */
#define UML_V2_CTX_ITAB 24
#define UML_V2_CTX_TAG 32
#define UML_V2_CTX_SITE 40
#define UML_V2_CTX_INDIRECT 48
/* A word, in what would be padding, that the units of a measurement build
 * count the hits of their indirect probes in (the low half through a host
 * register, the high half through a frame register or BLR x30; the budget
 * of a dispatch is 4096 instructions, so a half cannot overflow); the
 * executor reads and clears it at each dispatch. Unused by any other build. */
#define UML_V2_CTX_PROBE_HITS 60
/* The array of JitStoreRange (jit_runtime_contract.hpp) that a unit compiled
 * to record its stores writes the host range of each one to, at its
 * instruction's index; the executor zeroes it before such a unit runs. */
#define UML_V2_CTX_STORES 64
/* The streaming transitions are called from the copied, PIC thunk. */
#define UML_V2_CTX_SME_ENTER 72
#define UML_V2_CTX_SME_LEAVE 80
/* The context's flags: the unit holds the guest's vector file in q0-q31, and
 * (only with the vectors) the guest's FP environment is live in the host's
 * FPCR. A unit that holds SIMD&FP words tests them at its entry. */
#define UML_V2_FLAG_VECTORS 1
#define UML_V2_FLAG_NATIVE_FP 2
#define UML_V2_FLAG_STREAMING 4
#define UML_V2_STREAMING_BIT 2
#define UML_V2_STREAMING_MODE_SHIFT 8
#define UML_V2_SITE_PC 0
#define UML_V2_SITE_REFUND 8
#define UML_V2_SITE_INSTRUCTION 12
#define UML_V2_SITE_RESUME 16
/* The span, then the halfword of the helper and the flags: all zero for a
 * plain read through a register other than SP (v2_runtime.hpp). */
#define UML_V2_SITE_SPAN 20
#define UML_V2_SITE_KIND 22
/* The arena's table of sites: the base that resume offsets are from, then the
 * first record and the end of the records. */
#define UML_V2_CTX_SITE_BASE 88
#define UML_V2_CTX_SITE_BEGIN 104
#define UML_V2_CTX_SITE_NEXT 112

/* The shared MOPS guard tells the terminal diagnostics why it declined. */
#define UML_V2_MOPS_MODE 1
#define UML_V2_MOPS_TAGGED 2
#define UML_V2_MOPS_CROSSING 3
#define UML_V2_MOPS_READ_MISS 4
#define UML_V2_MOPS_WRITE_MISS 5
#define UML_V2_MOPS_OVERSIZE 6
#define UML_V2_MOPS_SITE_BIT 63
/* The bit of the number that a straddle member's probe passes to the slow path
 * (v2_trampolines.S: Lv2_straddle_miss) in place of one: the rest is the offset
 * of the word its call returns to, from the arena's base. */
#define UML_V2_CALL_SITE_BIT 62
/* The bits of a TLB slot's index in a page number (memory::tlb_index_bits),
 * which the thunk's probes take with one `ubfx`. */
#define UML_V2_TLB_INDEX_BITS 14

/* The register-save area of the refill bridge: x0-x17, then x30 and NZCV,
 * the guest's FPCR and FPSR and whether they were live in the host's
 * registers (CpuState::gadget_fp_active), and q0-q31 (the whole 128 bits of
 * each) when the unit holds the vectors. */
#define UML_V2_BRIDGE_X30 144
#define UML_V2_BRIDGE_FPCR 160
#define UML_V2_BRIDGE_ACTIVE 176
#define UML_V2_BRIDGE_Q 192
#define UML_V2_BRIDGE_BYTES 704
