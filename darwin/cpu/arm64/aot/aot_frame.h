/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * The stack frames generated AOT code leaves for a host routine, as the
 * runtime reads them (tools/aot/rewrite.py names the same offsets: SLOT_SP,
 * VSLOT, REFILL_FRAME and emit_save_state; a tooling test holds the two
 * together). Offsets are in bytes from the start of the frame.
 *
 * The refill thunk's frame holds the host registers a C++ call may change:
 * x0-x17 in order, x30, NZCV and q0-q31 (16 bytes each). Above it lies the
 * entry's frame, which holds the guest registers that have no host register
 * of their own (x18, x24-x28 and SP). The guest registers x19-x23 and x29
 * live in host registers a callee keeps; the thunk of a page-crossing access
 * pushes them below the refill frame for the routine that performs the
 * access.
 */
#define UML_AOT_REFILL_FRAME 0x2a0
#define UML_AOT_REFILL_X30 0x90
#define UML_AOT_REFILL_Q0 0xa0
#define UML_AOT_SLOT_SP 0xb8
#define UML_AOT_SLOT_X18 0xc0
#define UML_AOT_SLOT_X24 0xc8
/* x19, x20, x21, x22, x23 and x29, in that order. */
#define UML_AOT_CROSS_EXTRA 48
