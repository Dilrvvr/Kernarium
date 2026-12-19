// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

/* The conditional AArch32 words the decoder leaves undefined, and what each
 * engine does with one when its condition fails and when it passes. The gadget
 * engine's control test, the JIT's and the semantic library's run this one
 * table, so the three records cannot drift apart.
 *
 * Each word runs twice: an A32 word after `cmp r0, #0` with r0 nonzero (EQ
 * fails) and zero (EQ passes), and a T32 word as the one slot of an IT EQ block
 * opened after the same compare. The decode reason is why the word is
 * undefined:
 *
 * - profile: an allocated instruction the profile refuses (a privileged or an
 *   absent register);
 * - unallocated: an encoding that no instruction has;
 * - feature: an instruction of an extension the engine's host lacks (`lacks`).
 *
 * Today the JIT and the semantic library take the undefined-instruction exit
 * for every row under both conditions. The gadget engine does the same except
 * for the rows marked `gadget_skips`, which it retires as a no-op under a
 * failing condition: an A32 word in coprocessor space (bits 27:25 = 110, or
 * bits 27:24 = 1110) with a condition other than AL, whose reason is any of the
 * three, unless the decoder with every extension finds it UNPREDICTABLE
 * (program_builder_a32.cpp; the VJCVT row, which is). A T32 word in an IT block
 * never takes that path: the decoder reports condition 14 for an undefined
 * word.
 *
 * The rows record the engines, not the architecture: which behaviour matches
 * hardware is not measured here, and a probe of hardware is to settle it. Until
 * then the difference on the `gadget_skips` rows is an expected one. */
#include <cstdint>

namespace uml::emulator::tests::a32_conditional {

enum class Reason { profile, unallocated, feature };

/* The optional extension a `feature` word needs, which the engine's host must
 * lack for the word to decode as undefined. */
enum class Lacks { none, bf16, crc32, jscvt };

struct Word final {
    const char* name;
    Reason reason;
    bool thumb;
    std::uint32_t word; /* an A32 word, or the T32 halfwords high first */
    Lacks lacks;
    bool gadget_skips; /* the gadget engine skips it under a failing condition */
};

inline constexpr Word words[] = {
    {"mrceq p15 c0 c0", Reason::profile, false, 0x0e10'0f10U, Lacks::none, true},
    {"vmsreq fpsid", Reason::profile, false, 0x0ee0'0a10U, Lacks::none, true},
    {"mrseq r0, spsr", Reason::profile, false, 0x014f'0000U, Lacks::none, false},
    {"mrc p15 c0 c0 in it eq", Reason::profile, true, 0xee10'0f10U, Lacks::none, false},
    {"vmsr fpsid in it eq", Reason::profile, true, 0xeee0'0a10U, Lacks::none, false},
    {"mrs r0, spsr in it eq", Reason::profile, true, 0xf3ff'8000U, Lacks::none, false},
    {"mrceq p7", Reason::unallocated, false, 0x0e10'0710U, Lacks::none, true},
    {"udfeq", Reason::unallocated, false, 0x07f0'00f0U, Lacks::none, false},
    {"mrc p7 in it eq", Reason::unallocated, true, 0xee10'0710U, Lacks::none, false},
    {"vcvtbeq.bf16.f32", Reason::feature, false, 0x0eb3'0940U, Lacks::bf16, true},
    {"crc32beq", Reason::feature, false, 0x010e'3044U, Lacks::crc32, false},
    {"vjcvteq.s32.f64", Reason::feature, false, 0x0eb9'0bc1U, Lacks::jscvt, false},
    {"vcvtb.bf16.f32 in it eq", Reason::feature, true, 0xeeb3'0940U, Lacks::bf16, false},
};

} // namespace uml::emulator::tests::a32_conditional
