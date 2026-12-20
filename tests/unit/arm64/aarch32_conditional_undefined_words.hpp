// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

/* The conditional AArch32 words the decoder leaves undefined, and the one
 * thing every engine does with each of them. The gadget engine's control test,
 * the JIT's and the semantic library's run this one table, so the three cannot
 * drift apart.
 *
 * Each word runs twice: an A32 word after `cmp r0, #0` with r0 nonzero (EQ
 * fails) and zero (EQ passes), and a Thumb word as the one slot of an IT EQ
 * block opened after the same compare. Under both conditions every engine takes
 * the undefined-instruction exit at the word, with the instructions before it
 * retired and the IT block not advanced. A Cortex-A72 does the same: it takes
 * the exception whatever the condition, for each reason below (measured on a
 * Raspberry Pi 4; other cores were not; the `crc32` row follows the other
 * feature rows, as that core has CRC32 and runs the word). The decode reason is
 * why the word is undefined:
 *
 * - profile: an allocated instruction the profile refuses (a privileged or an
 *   absent register);
 * - unallocated: an encoding that no instruction has;
 * - feature: an instruction of an extension the engine's host lacks (`lacks`);
 * - permanent: UDF, which the decoder accepts and every engine raises as the
 *   undefined event, in an IT block as anywhere. */
#include <cstdint>

namespace uml::emulator::tests::a32_conditional {

enum class Reason { profile, unallocated, feature, permanent };

/* The optional extension a `feature` word needs, which the engine's host must
 * lack for the word to decode as undefined. */
enum class Lacks { none, bf16, crc32, jscvt };

enum class Isa { a32, t16, t32 };

struct Word final {
    const char* name;
    Reason reason;
    Isa isa;
    std::uint32_t word; /* an A32 word, a T16 halfword, or the T32 halfwords high first */
    Lacks lacks;
};

/* Thumb words run in an IT EQ block; the A32 ones carry their own EQ. */
[[nodiscard]] constexpr bool thumb(const Word& entry) { return entry.isa != Isa::a32; }

inline constexpr Word words[] = {
    {"mrceq p15 c0 c0", Reason::profile, Isa::a32, 0x0e10'0f10U, Lacks::none},
    {"vmsreq fpsid", Reason::profile, Isa::a32, 0x0ee0'0a10U, Lacks::none},
    {"mrseq r0, spsr", Reason::profile, Isa::a32, 0x014f'0000U, Lacks::none},
    {"hveq #0", Reason::profile, Isa::a32, 0x0140'0070U, Lacks::none},
    {"ldceq p14, c5, [r8]", Reason::profile, Isa::a32, 0x0d18'5e00U, Lacks::none},
    {"mrrceq p14, #0, r6, r12, c0", Reason::profile, Isa::a32, 0x0c5c'6e00U, Lacks::none},
    {"msreq r8_usr, r5", Reason::profile, Isa::a32, 0x0120'f205U, Lacks::none},
    {"mrc p15 c0 c0 in it eq", Reason::profile, Isa::t32, 0xee10'0f10U, Lacks::none},
    {"vmsr fpsid in it eq", Reason::profile, Isa::t32, 0xeee0'0a10U, Lacks::none},
    {"mrs r0, spsr in it eq", Reason::profile, Isa::t32, 0xf3ff'8000U, Lacks::none},
    {"hvc.w #0 in it eq", Reason::profile, Isa::t32, 0xf7e0'8000U, Lacks::none},
    {"mrrc p14 in it eq", Reason::profile, Isa::t32, 0xec5e'1e00U, Lacks::none},
    {"hlt #0x13 in it eq", Reason::profile, Isa::t16, 0xba93U, Lacks::none},
    {"mrceq p7", Reason::unallocated, Isa::a32, 0x0e10'0710U, Lacks::none},
    {"udfeq", Reason::unallocated, Isa::a32, 0x07f0'00f0U, Lacks::none},
    {"media space hole eq", Reason::unallocated, Isa::a32, 0x0601'a6d3U, Lacks::none},
    {"coprocessor space hole eq", Reason::unallocated, Isa::a32, 0x0c00'01fdU, Lacks::none},
    {"floating-point space hole eq", Reason::unallocated, Isa::a32, 0x0e01'82e3U, Lacks::none},
    {"mrc p7 in it eq", Reason::unallocated, Isa::t32, 0xee10'0710U, Lacks::none},
    {"data processing hole in it eq", Reason::unallocated, Isa::t32, 0xeb32'5c18U, Lacks::none},
    {"branch space hole in it eq", Reason::unallocated, Isa::t32, 0xf438'eba1U, Lacks::none},
    {"load/store hole in it eq", Reason::unallocated, Isa::t32, 0xfa4c'f826U, Lacks::none},
    {"miscellaneous 16-bit hole in it eq", Reason::unallocated, Isa::t16, 0xb6faU, Lacks::none},
    {"vcvtbeq.bf16.f32", Reason::feature, Isa::a32, 0x0eb3'0940U, Lacks::bf16},
    {"vcvtteq.bf16.f32", Reason::feature, Isa::a32, 0x0eb3'09c9U, Lacks::bf16},
    {"crc32beq", Reason::feature, Isa::a32, 0x010e'3044U, Lacks::crc32},
    {"vjcvteq.s32.f64", Reason::feature, Isa::a32, 0x0eb9'0bc1U, Lacks::jscvt},
    {"vcvtb.bf16.f32 in it eq", Reason::feature, Isa::t32, 0xeeb3'0940U, Lacks::bf16},
    {"vjcvt.s32.f64 in it eq", Reason::feature, Isa::t32, 0xeeb9'0bc1U, Lacks::jscvt},
    {"udf #0 in it eq", Reason::permanent, Isa::t16, 0xde00U, Lacks::none},
    {"udf.w #0x1001 in it eq", Reason::permanent, Isa::t32, 0xf7f1'a001U, Lacks::none},
};

} // namespace uml::emulator::tests::a32_conditional
