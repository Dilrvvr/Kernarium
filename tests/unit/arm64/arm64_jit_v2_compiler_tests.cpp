// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * What the v2 compiler lowers and how: the words it accepts and refuses (a
 * reserved or unimplemented encoding is left to the legacy backend, which
 * reports it), where a unit ends, and the units of the register rules (the
 * zero register and the stack pointer in register 31, the guest registers
 * that live in the frame, the link register of BL and BLR) run through the
 * trampoline against results worked out by hand.
 */
#include "jit_exclusive_run_support.hpp"
#include "jit_test_support.hpp"
#include "cpu/arm64/jit/jit_runtime_contract.hpp"
#include "cpu/arm64/jit/v2/v2_compiler.hpp"
#include "cpu/arm64/jit/v2/v2_memory.hpp"
#include "cpu/arm64/jit/v2/v2_patch_table.hpp"
#include "cpu/arm64/jit/v2/v2_runtime.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <span>
#include <vector>

using namespace uml::emulator::tests;

namespace {

namespace arm64 = uml::cpu::arm64;
namespace v2 = uml::cpu::arm64::jit::v2;
using arm64::CpuState;
using uml::cpu::arm64::jit::detail::ExecutableArena;
using Event = uml::cpu::EngineEvent;

constexpr std::uint64_t unit_pc = 0x4f00'0000;

struct Word final {
    std::uint32_t word;
    const char* what;
};

void these_words_are_lowered() {
    const std::array words{
        Word{0x9100'0400U, "add x0, x0, #1"},
        Word{0xb100'0400U, "adds x0, x0, #1"},
        Word{0xf100'041fU, "cmp x0, #1"},
        Word{0x9140'041fU, "add sp, x0, #1, lsl #12"},
        Word{0x0b02'0020U, "add w0, w1, w2"},
        Word{0x8b02'0020U, "add x0, x1, x2"},
        Word{0xeb1f'03ffU, "cmp xzr, xzr"},
        Word{0x8b22'c020U, "add x0, x1, w2, sxtw"},
        Word{0x9a02'0020U, "adc x0, x1, x2"},
        Word{0xfa02'0020U, "sbcs x0, x1, x2"},
        Word{0x9240'0c00U, "and x0, x0, #0xf"},
        Word{0xf240'0c1fU, "tst x0, #0xf"},
        Word{0xd280'0000U, "movz x0, #0"},
        Word{0x9280'0000U, "movn x0, #0"},
        Word{0xf280'0000U, "movk x0, #0"},
        Word{0xd340'0c00U, "ubfx x0, x0, #0, #4"},
        Word{0x9340'0c00U, "sbfx x0, x0, #0, #4"},
        Word{0xb340'0c00U, "bfxil x0, x0, #0, #4"},
        Word{0x93c1'0020U, "extr x0, x1, x1, #0"},
        Word{0x8a02'0020U, "and x0, x1, x2"},
        Word{0xaa22'0020U, "orn x0, x1, x2"},
        Word{0x9a82'0020U, "csel x0, x1, x2, eq"},
        Word{0xda82'0420U, "csneg x0, x1, x2, eq"},
        Word{0x7a40'0800U, "ccmp w0, #0, #0, eq"},
        Word{0xfa42'0000U, "ccmp x0, x2, #0, eq"},
        Word{0x9b01'7c00U, "mul x0, x0, x1"},
        Word{0x9b41'7c00U, "smulh x0, x0, x1"},
        Word{0x9bc1'7c00U, "umulh x0, x0, x1"},
        Word{0x9b21'0000U, "smaddl x0, w0, w1, x0"},
        Word{0x9ac1'0800U, "udiv x0, x0, x1"},
        Word{0x9ac1'0c00U, "sdiv x0, x0, x1"},
        Word{0x9ac1'2000U, "lsl x0, x0, x1"},
        Word{0x9ac1'2c00U, "ror x0, x0, x1"},
        Word{0xdac0'0000U, "rbit x0, x0"},
        Word{0xdac0'0c00U, "rev x0, x0"},
        Word{0x5ac0'0800U, "rev w0, w0"},
        Word{0xdac0'1000U, "clz x0, x0"},
        Word{0xdac0'1400U, "cls x0, x0"},
        Word{0x1000'0000U, "adr x0, ."},
        Word{0x9000'0000U, "adrp x0, ."},
        Word{0x1400'0000U, "b ."},
        Word{0x9400'0000U, "bl ."},
        Word{0x5400'0000U, "b.eq ."},
        Word{0xb400'0000U, "cbz x0, ."},
        Word{0x3500'0000U, "cbnz w0, ."},
        Word{0x3600'0000U, "tbz w0, #0, ."},
        Word{0xb738'0000U, "tbnz x0, #39, ."},
        Word{0xd61f'0000U, "br x0"},
        Word{0xd63f'0000U, "blr x0"},
        Word{0xd65f'03c0U, "ret"},
        /* Integer loads and stores, in every addressing mode. */
        Word{0xf940'0000U, "ldr x0, [x0]"},
        Word{0xf900'0000U, "str x0, [x0]"},
        Word{0xf900'07e0U, "str x0, [sp, #8]"},
        Word{0xa9c1'07e0U, "ldp x0, x1, [sp, #16]!"},
        Word{0xb863'7841U, "ldr w1, [x2, x3, lsl #2]"},
        Word{0xb880'4420U, "ldrsw x0, [x1], #4"},
        Word{0x5800'0040U, "ldr x0, .+8"},
        Word{0xb85f'd020U, "ldur w0, [x1, #-3]"},
        Word{0xf840'0820U, "ldtr x0, [x1]"},
        Word{0xa9bf'7bfdU, "stp x29, x30, [sp, #-16]!"},
        Word{0x6940'0440U, "ldpsw x0, x1, [x2]"},
        Word{0xa840'0440U, "ldnp x0, x1, [x2]"},
        Word{0x3862'4820U, "ldrb w0, [x1, w2, uxtw]"},
        Word{0x7822'f820U, "strh w0, [x1, x2, sxtx #1]"},
        Word{0x3980'0020U, "ldrsb x0, [x1]"},
        Word{0x79c0'0420U, "ldrsh w0, [x1, #2]"},
        Word{0xf862'd820U, "ldr x0, [x1, w2, sxtw #3]"},
        /* Ordered and atomic accesses. */
        Word{0xc8df'fc00U, "ldar x0, [x0]"},
        Word{0x889f'fc41U, "stlr w1, [x2]"},
        Word{0xf8bf'c020U, "ldapr x0, [x1]"},
        Word{0xd940'c020U, "ldapur x0, [x1, #12]"},
        Word{0x991f'c020U, "stlur w0, [x1, #-4]"},
        Word{0xf820'0041U, "ldadd x0, x1, [x2]"},
        Word{0xb8e0'8041U, "swpal w0, w1, [x2]"},
        Word{0xf820'003fU, "stadd x0, [x1]"},
        Word{0xc8a0'7c41U, "cas x0, x1, [x2]"},
        /* SIMD&FP loads and stores. */
        Word{0x3dc0'0000U, "ldr q0, [x0]"},
        Word{0x6d40'0400U, "ldp d0, d1, [x0]"},
        Word{0x4c40'7000U, "ld1 {v0.16b}, [x0]"},
        /* Floating point and Advanced SIMD, the host's own word. */
        Word{0x1e60'2800U, "fadd d0, d0, d0"},
        Word{0x4e20'8400U, "add v0.16b, v0.16b, v0.16b"},
        Word{0x4ea1'1c20U, "mov v0.16b, v1.16b"},
        Word{0x1e61'2000U, "fcmp d0, d1"},
        Word{0x1e62'0c20U, "fcsel d0, d1, d2, eq"},
        Word{0x9e66'0000U, "fmov x0, d0"},
        Word{0x9e67'0000U, "fmov d0, x0"},
        Word{0x9e78'0000U, "fcvtzs x0, d0"},
        Word{0x9e62'0000U, "scvtf d0, x0"},
        Word{0x0e04'3c00U, "umov w0, v0.s[0]"},
        Word{0x4e0c'1c20U, "ins v0.s[1], w1"},
        Word{0x4e04'0c20U, "dup v0.4s, w1"},
        Word{0x9eae'0000U, "fmov x0, v0.d[1]"},
        Word{0x9eaf'0000U, "fmov v0.d[1], x0"},
        /* Barriers, system registers and DC ZVA. */
        Word{0xd503'3fdfU, "isb"},
        Word{0xd503'3bbfU, "dmb ish"},
        Word{0xd503'3f9fU, "dsb sy"},
        Word{0xd503'30ffU, "sb"},
        /* Hints: no extension of the guest profile gives one a meaning. */
        Word{0xd503'201fU, "nop"},
        Word{0xd503'203fU, "yield"},
        Word{0xd503'205fU, "wfe"},
        Word{0xd503'207fU, "wfi"},
        Word{0xd503'209fU, "sev"},
        Word{0xd503'20bfU, "sevl"},
        Word{0xd503'229fU, "csdb"},
        Word{0xd503'233fU, "paciasp"},
        Word{0xd503'23bfU, "autiasp"},
        Word{0xd503'245fU, "bti c"},
        Word{0xd503'24dfU, "bti jc"},
        Word{0xd503'2fffU, "hint #127"},
        /* Prefetches: they fault on nothing and write no register. */
        Word{0xd800'0020U, "prfm pldl1keep, .+4"},
        Word{0xf980'0000U, "prfm pldl1keep, [x0]"},
        Word{0xf9bf'ffffU, "prfm #31, [sp, #32760]"},
        Word{0xf880'0020U, "prfum pldl1keep, [x1]"},
        Word{0xf8a2'5820U, "prfm pldl1keep, [x1, w2, uxtw #3]"},
        Word{0xf8a2'6820U, "prfm pldl1keep, [x1, x2]"},
        Word{0xf8a2'e820U, "prfm pldl1keep, [x1, x2, sxtx]"},
        Word{0xd53b'd040U, "mrs x0, tpidr_el0"},
        Word{0xd51b'd041U, "msr tpidr_el0, x1"},
        Word{0xd53b'd060U, "mrs x0, tpidrro_el0"},
        Word{0xd53b'00e0U, "mrs x0, dczid_el0"},
        Word{0xd53b'0020U, "mrs x0, ctr_el0"},
        Word{0xd538'0000U, "mrs x0, midr_el1"},
        Word{0xd538'0400U, "mrs x0, id_aa64pfr0_el1"},
        Word{0xd53b'4400U, "mrs x0, fpcr"},
        Word{0xd51b'4400U, "msr fpcr, x0"},
        Word{0xd53b'4420U, "mrs x0, fpsr"},
        Word{0xd51b'4420U, "msr fpsr, x0"},
        Word{0xd50b'7420U, "dc zva, x0"},
        Word{0xd400'0001U, "svc #0"},
        Word{0xd41f'ffe1U, "svc #0xffff"},
        Word{0xd420'0000U, "brk #0"},
        Word{0xd43f'ffe0U, "brk #0xffff"},
        Word{0xd50b'7520U, "ic ivau, x0"},
        Word{0xd50b'753fU, "ic ivau, xzr"},
        Word{0xd50b'753eU, "ic ivau, x30"},
        Word{0xd53b'4200U, "mrs x0, nzcv"},
        Word{0xd53b'421fU, "mrs xzr, nzcv"},
        Word{0xd51b'4200U, "msr nzcv, x0"},
        Word{0xd51b'421fU, "msr nzcv, xzr"},
        Word{0xd50b'7b20U, "dc cvau, x0"},
        Word{0xd50b'7a20U, "dc cvac, x0"},
        Word{0xd50b'7e20U, "dc civac, x0"},
        Word{0xd50b'7b3fU, "dc cvau, xzr"},
        /* The counters and the interrupt masks. */
        Word{0xd53b'e000U, "mrs x0, cntfrq_el0"},
        Word{0xd53b'e05fU, "mrs xzr, cntvct_el0"},
        Word{0xd503'40dfU, "msr daifset, #0"},
        Word{0xd503'4fffU, "msr daifclr, #15"},
        /* The exclusives no run fuses, CASP, CLREX and UDF. */
        Word{0xc85f'7c00U, "ldxr x0, [x0]"},
        Word{0x885f'fc20U, "ldaxr w0, [x1]"},
        Word{0x085f'7c20U, "ldxrb w0, [x1]"},
        Word{0xc802'7c23U, "stxr w2, x3, [x1]"},
        Word{0x8802'fc23U, "stlxr w2, w3, [x1]"},
        Word{0xc87f'0440U, "ldxp x0, x1, [x2]"},
        Word{0x887f'8440U, "ldaxp w0, w1, [x2]"},
        Word{0xc825'0440U, "stxp w5, x0, x1, [x2]"},
        Word{0x4820'7c82U, "casp x0, x1, x2, x3, [x4]"},
        Word{0x4860'fc82U, "caspal x0, x1, x2, x3, [x4]"},
        Word{0x0820'7c82U, "casp w0, w1, w2, w3, [x4]"},
        Word{0xd503'305fU, "clrex #0"},
        Word{0xd503'3f5fU, "clrex"},
        Word{0x0000'0000U, "udf #0"},
        Word{0x0000'ffffU, "udf #0xffff"},
        /* FEAT_CSSC: the host's own word or the emulation. */
        Word{0x1ac0'6000U, "smax w0, w0, w0"},
        Word{0x9ac0'6c00U, "umin x0, x0, x0"},
        Word{0x11c0'0000U, "smax w0, w0, #0"},
        Word{0x91cf'ffffU, "umin xzr, xzr, #255"},
        Word{0xdac0'2000U, "abs x0, x0"},
        Word{0x5ac0'1800U, "ctz w0, w0"},
        Word{0xdac0'1c00U, "cnt x0, x0"},
    };
    for (const auto& word : words) {
        if (!v2::lowers(word.word))
            std::fprintf(stderr, "not lowered: %s\n", word.what);
        require(v2::lowers(word.word));
    }
}

void these_words_are_left_to_the_legacy_backend() {
    const std::array words{
        /* The reserved forms of the exclusives, which the legacy backend reports. */
        Word{0xc840'7c00U, "ldxr with Rs not 31"},
        Word{0xc85f'0000U, "ldxr with Rt2 not 31"},
        Word{0xc802'0023U, "stxr with Rt2 not 31"},
        Word{0x887f'0000U, "ldxp w0, w0, [x0]"},
        Word{0x887e'8440U, "ldaxp with Rs not 31"},
        Word{0x4821'7c82U, "casp with an odd Rs"},
        Word{0x4820'7c83U, "casp with an odd Rt"},
        Word{0x4820'0c82U, "casp with Rt2 not 31"},
        /* The exception words that are not SVC and BRK. */
        Word{0xd400'0002U, "hvc #0"},
        Word{0xd400'0003U, "smc #0"},
        Word{0xd440'0000U, "hlt #0"},
        Word{0xd503'323fU, "dsb nxs"},
        Word{0xd503'31ffU, "sb with a nonzero option"},
        Word{0xd51b'4000U, "msr with an unnamed register"},
        Word{0xc8df'7c20U, "ldlar x0, [x1]"},
        /* The prefetches that are no prefetch: indexed, or an invalid extend. */
        Word{0xf880'0c00U, "prfm pldl1keep, [x0, #0]!"},
        Word{0xf880'0400U, "prfm pldl1keep, [x0], #0"},
        Word{0xf8a2'0800U, "prfm pldl1keep, [x0, w2, uxtb]"},
        Word{0xf8a2'2800U, "prfm pldl1keep, [x0, w2, uxth #1]"},
        /* Reserved and unpredictable load/store encodings. */
        Word{0xa940'0020U, "ldp x0, x0, [x1]"},
        Word{0xe940'0000U, "ldp with opc 3"},
        Word{0x6900'0000U, "stpsw"},
        Word{0x6900'0420U, "stpsw x0, x1, [x1]"},
        Word{0xf862'0820U, "ldr x0, [x1, x2, uxtb]"},
        Word{0xf9c0'0000U, "load/store size 3, opc 3"},
        Word{0xb9c0'0000U, "load/store size 2, opc 3"},
        /* Authenticated branches. */
        Word{0xd61f'0800U, "BRAAZ with reserved Rm"},
        Word{0xd69f'03e0U, "eret"},
        /* Reserved floating-point encodings. */
        Word{0x1ea0'2800U, "fadd with type 2"},
        Word{0x2e21'7800U, "fp8 conversion"},
        /* Reserved encodings of the classes v2 lowers. */
        Word{0x8bc2'0020U, "add x0, x1, x2, ror #0 (reserved shift)"},
        Word{0x0b02'8020U, "add w0, w1, w2, lsl #32"},
        Word{0x8b22'5420U, "add x0, x1, w2, uxtw #5"},
        Word{0x1240'0000U, "and w0, w0, #... with N = 1"},
        Word{0x9240'fc00U, "and x0, x0, #... with every bit set"},
        Word{0x52c0'0000U, "movz w0, #0, lsl #32"},
        Word{0xb280'0000U, "move wide with opc 1"},
        Word{0x3340'0000U, "bfm w0, w0 with N = 1"},
        Word{0x7300'0000U, "bitfield with opc 3"},
        Word{0x13c0'0000U, "extr w0, w0, w0, #0 with N = 1"},
        Word{0x9a82'0820U, "csel with op2 bit 1"},
        Word{0x7a40'0810U, "ccmp with bit 4 set"},
        Word{0x9b40'0000U, "smulh with Ra != 31"},
        Word{0x1b20'0000U, "smaddl, 32-bit form"},
        Word{0x9b60'0000U, "unallocated op31 = 3"},
        Word{0x5ac0'0c00U, "rev x0, 32-bit form of opcode 3"},
        Word{0xd61f'0400U, "br with bits 15:10 set"},
        Word{0xd63f'0010U, "blr with a bit set in 4:0"},
    };
    for (const auto& word : words) {
        if (v2::lowers(word.word))
            std::fprintf(stderr, "lowered: %s\n", word.what);
        require(!v2::lowers(word.word));
    }
}

void a_unit_ends_at_a_branch_and_before_a_word_that_is_not_lowered() {
    constexpr std::uint32_t add = 0x9100'0400U;
    constexpr std::uint32_t svc = 0xd400'0001U;
    constexpr std::uint32_t brk = 0xd420'0000U;
    constexpr std::uint32_t clrex = 0xd503'305fU;
    /* HLT: a catch-all illegal exit in its own unit. */
    constexpr std::uint32_t hlt = 0xd440'0000U;
    /* LDXR, STXR and CASP: the dispatcher's words, each a unit's last. */
    constexpr std::uint32_t load = 0xc85f'7c00U;
    constexpr std::uint32_t store = 0xc802'7c23U;
    constexpr std::uint32_t casp = 0x4820'7c82U;
    constexpr std::uint32_t udf = 0x0000'0000U;
    constexpr std::uint32_t branch = 0x1400'0004U;
    const auto length = [](std::initializer_list<std::uint32_t> list) {
        const std::vector<std::uint32_t> words{list};
        return v2::unit_length(words);
    };
    require(length({}) == 0);
    require(length({hlt, add}) == 1 && length({add, add, hlt, add}) == 2);
    /* CLREX, UDF and the exclusives end their unit. */
    require(length({clrex}) == 1 && length({add, add, clrex, add}) == 3);
    require(length({udf}) == 1 && length({add, udf, add}) == 2);
    require(v2::ends_unit(clrex) && v2::ends_unit(udf) && v2::ends_unit(load) &&
        v2::ends_unit(store) && v2::ends_unit(casp));
    require(length({load, add}) == 1 && length({store, add}) == 1 && length({casp, add}) == 1);
    require(length({add, store, add}) == 2 && length({add, casp, add}) == 2);
    /* A load-exclusive after other words begins the next unit, where a run of
	 * it is found; it is no run's middle. */
    require(length({add, load, add}) == 1);
    require(length({add, add, load, store}) == 2);
    /* A run is one unit: the load through the store. */
    constexpr std::uint32_t run_load = 0xc85f'7c23U;   // ldxr x3, [x1]
    constexpr std::uint32_t run_middle = 0x9100'0466U; // add x6, x3, #1
    constexpr std::uint32_t run_store = 0xc805'7c23U;  // stxr w5, x3, [x1]
    require(length({run_load, run_middle, run_store, add}) == 3);
    /* SVC and BRK end their unit, with the words before them in it. */
    require(length({svc}) == 1 && length({brk}) == 1);
    require(v2::ends_unit(svc) && v2::ends_unit(brk));
    require(length({add, add, svc, add}) == 3);
    require(length({add, brk, add}) == 2);
    require(length({add}) == 1);
    require(length({add, branch, add}) == 2);
    require(length({branch}) == 1);
    require(v2::ends_unit(branch) && v2::ends_unit(0xd65f'03c0U));
    require(!v2::ends_unit(add));
    /* MSR FPCR ends its unit, and the other system words do not. */
    constexpr std::uint32_t msr_fpcr = 0xd51b'4400U;
    require(v2::ends_unit(msr_fpcr) && !v2::ends_unit(0xd53b'4400U) &&
        !v2::ends_unit(0xd503'3fdfU) && !v2::ends_unit(0xd51b'4420U));
    require(length({add, msr_fpcr, add}) == 2);
    /* The unit takes at most 64 instructions, a longer run in more. */
    const std::vector<std::uint32_t> run(200, add);
    require(v2::unit_length(run) == 64);
    const std::vector<std::uint32_t> exact(64, add);
    require(v2::unit_length(exact) == 64);
}

/* A unit goes on past a conditional branch, up to the sixth, and ends at
 * the ones that are taken whatever the flags. */
void a_unit_goes_on_past_conditional_branches_up_to_the_sixth() {
    constexpr std::uint32_t add = 0x9100'0400U;
    constexpr std::uint32_t cbz = 0xb400'0100U;          // cbz x0, +0x20
    constexpr std::uint32_t tbnz = 0x3700'0100U;         // tbnz w0, #0, +0x20
    constexpr std::uint32_t b_eq = 0x5400'0100U;
    constexpr std::uint32_t b_al = 0x5400'010eU;
    constexpr std::uint32_t b_nv = 0x5400'010fU;
    constexpr std::uint32_t svc = 0xd400'0001U;
    constexpr std::uint32_t msr_fpcr = 0xd51b'4400U;
    const auto length = [](std::initializer_list<std::uint32_t> list) {
        const std::vector<std::uint32_t> words{list};
        return v2::unit_length(words);
    };
    /* Conditionals are no end; always-taken ones, and the words that end a
	 * unit, are. */
    require(!v2::ends_unit(cbz) && !v2::ends_unit(tbnz) && !v2::ends_unit(b_eq));
    require(v2::ends_unit(b_al) && v2::ends_unit(b_nv));
    require(v2::is_conditional_branch(cbz) && v2::is_conditional_branch(b_al) &&
        !v2::is_conditional_branch(add));
    require(length({cbz}) == 1);
    require(length({add, cbz, add, tbnz, add, b_eq, add}) == 7);
    require(length({add, b_al, add}) == 2);
    require(length({add, b_nv, add}) == 2);
    constexpr std::uint32_t hint = 0x10U;
    require(length({add, b_eq | hint, add}) == 3);
    require(length({add, b_al | hint, add}) == 2);
    require(length({add, b_nv | hint, add}) == 2);
    require(length({add, cbz, svc, add}) == 3);
    require(length({cbz, add, cbz, svc, add}) == 4);
    require(length({cbz, msr_fpcr, add}) == 2);
    /* The sixth conditional ends the unit and the seventh begins another. */
    require(length({cbz, add, cbz, add, cbz, add, cbz, add, cbz, add, cbz, add, cbz, add}) == 11);
    require(length({cbz, cbz, cbz, cbz, cbz, cbz, cbz}) == 6);
    /* The 64th instruction ends it as well. */
    std::vector<std::uint32_t> long_run(100, add);
    long_run[10] = cbz;
    long_run[20] = cbz;
    require(v2::unit_length(long_run) == 64);
}

/* The second access through SP of a unit does not test its alignment again,
 * and an access that follows an SP write does. */
void a_unit_pays_for_one_alignment_test_through_sp() {
    constexpr std::uint32_t add = 0x9100'0529U;            // add x9, x9, #1
    const auto words_of = [](std::initializer_list<std::uint32_t> list) {
        const std::vector<std::uint32_t> words{list};
        v2::UnitBuilder unit{unit_pc, words.size()};
        v2::lower_unit(unit, words);
        require(unit.ok());
        return std::pair{unit.here(), unit.sites().size()};
    };
    constexpr std::uint32_t load_sp_0 = 0xf940'03e5U;      // ldr x5, [sp]
    constexpr std::uint32_t load_sp_8 = 0xf940'07e6U;      // ldr x6, [sp, #8]
    constexpr std::uint32_t add_sp = 0x9100'23ffU;         // add sp, sp, #8
    const auto none = words_of({add, add});
    const auto one = words_of({load_sp_0, add});
    const auto two = words_of({load_sp_0, add, load_sp_8, add});
    const auto after_write = words_of({load_sp_0, add_sp, load_sp_8, add});
    /* The first access carries the alignment test, which the second of the
	 * unit (an add after it too) does not: the second costs less than the
	 * first. */
    require(two.first - one.first - 1 < one.first - none.first);
    /* After a write to SP the test is made again: the unit with an SP write
	 * between the accesses is longer than the one with an add there. */
    require(after_write.first > two.first);
    require(two.second == 2 && after_write.second == 2);
}

/* The accesses of adjacent instructions through one base in one direction
 * are one probe and one site on the hot path: three loads through x1 are
 * cheaper than the same three with other instructions between them (their
 * cold path, which probes them again one by one, is a stub each besides), and
 * a load into the base, another base, or a store, stands apart. */
void adjacent_accesses_through_one_base_share_a_probe() {
    constexpr std::uint32_t add = 0x9100'0529U;            // add x9, x9, #1
    const auto words_of = [](std::initializer_list<std::uint32_t> list) {
        const std::vector<std::uint32_t> words{list};
        v2::UnitBuilder unit{unit_pc, words.size()};
        v2::lower_unit(unit, words);
        require(unit.ok());
        return std::pair{unit.here(), unit.sites().size()};
    };
    constexpr std::uint32_t load_a = 0xf940'0025U;         // ldr x5, [x1]
    constexpr std::uint32_t load_b = 0xf940'0426U;         // ldr x6, [x1, #8]
    constexpr std::uint32_t load_c = 0xf940'0827U;         // ldr x7, [x1, #16]
    /* The hot path of the three: as one run, and one by one. */
    const auto hot = [&](bool together) {
        const std::array<std::uint32_t, 3> three{load_a, load_b, load_c};
        std::array<v2::RunMember, 3> members;
        for (std::uint32_t index = 0; index < 3; ++index)
            members[index] = {three[index], *v2::decode_memory(three[index]), index};
        v2::UnitBuilder unit{unit_pc, 3};
        if (together) {
            require(v2::run_length(members) == 3);
            (void)v2::lower_run(unit, members);
        } else {
            for (const auto& member : members)
                v2::lower_memory(unit, member.word, member.form, member.index);
        }
        require(unit.ok());
        return unit.here();
    };
    require(hot(true) + 2 < hot(false));
    /* The run's stub; a run of 24 bytes crosses a page end too rarely for a
	 * straddle, which a run of 48 has, one stub for each access. */
    const auto run = words_of({load_a, load_b, load_c});
    const auto apart = words_of({load_a, add, load_b, add, load_c});
    require(run.second == 1 && apart.second == 3);
    static_assert(24 < v2::run_straddle_minimum_span && 48 >= v2::run_straddle_minimum_span);
    constexpr std::uint32_t vector_a = 0x3dc0'0020U;       // ldr q0, [x1]
    constexpr std::uint32_t vector_b = 0x3dc0'0421U;       // ldr q1, [x1, #16]
    constexpr std::uint32_t vector_c = 0x3dc0'0822U;       // ldr q2, [x1, #32]
    require(words_of({vector_a, vector_b, vector_c}).second == 4);
    /* A unit of twenty-one runs of three vector loads has stubs for the
	 * straddles that fit beside its own twenty-one: a builder cut to sixty-four
	 * records holds at most that. */
    {
        std::vector<std::uint32_t> many;
        for (unsigned run = 0; run < 21; ++run) {
            const unsigned base = run % 2U == 0U ? 1U : 2U;
            many.push_back(0x3dc0'0000U | (base << 5U));
            many.push_back(0x3dc0'0400U | (base << 5U) | 1U);
            many.push_back(0x3dc0'0800U | (base << 5U) | 2U);
        }
        v2::UnitBuilder unit;
        unit.limit(v2::UnitBuilder::capacity_words, v2::maximum_unit_instructions);
        unit.reset(unit_pc, many.size());
        v2::lower_unit(unit, many);
        require(unit.ok() && unit.sites().size() > 21 &&
            unit.sites().size() <= v2::maximum_unit_instructions &&
            unit.sites().size() > v2::maximum_unit_instructions - 3);
    }
    /* A load into the base, or another base, is not in the run. */
    constexpr std::uint32_t load_into_base = 0xf940'0021U; // ldr x1, [x1]
    constexpr std::uint32_t load_other = 0xf940'0447U;     // ldr x7, [x2, #8]
    require(words_of({load_a, load_into_base}).second == 2);
    require(words_of({load_a, load_other}).second == 2);
    /* A load and a store are not one run. */
    require(words_of({load_a, 0xf900'0426U /* str x6, [x1, #8] */}).second == 2);
    /* Accesses 8,000 bytes apart are more than one probe covers. */
    constexpr std::uint32_t load_far = 0xf940'0000U | (1000U << 10U) | (1U << 5U) | 8U;
    require(words_of({load_a, load_far}).second == 2);
    /* An offset the pair's immediate cannot hold from the lowest address:
	 * ldp x5, x6, [x1, #8] and ldur x7, [x1, #1] (the lowest is the byte 1). */
    require(words_of({0xa940'9825U, 0xf840'1027U}).second == 2);
}

/* A run holds ordinary accesses of one base and direction, and no ordered,
 * atomic or block form. Between two ordinary accesses that would make a
 * straddling run of 33 bytes or more (the run is the shared probe's only
 * caller), such a word leaves no run and no member's call; beside them the
 * two are the one run, and the word is neither a member nor a call. The
 * access of the ordered or atomic form keeps its own check, which its
 * helper completes. */
void an_ordered_atomic_or_block_access_is_never_a_member_of_a_run() {
    constexpr std::uint32_t load_a = 0xf940'0025U;   // ldr x5, [x1]
    constexpr std::uint32_t load_b = 0xf940'1426U;   // ldr x6, [x1, #40]
    constexpr std::uint32_t store_a = 0xf900'0025U;  // str x5, [x1]
    constexpr std::uint32_t store_b = 0xf900'1426U;  // str x6, [x1, #40]
    struct Row final {
        const char* name;
        std::uint32_t word;
        bool store;
    };
    const std::array rows{
        Row{"ldar x5, [x1]", 0xc8df'fc25U, false},
        Row{"ldapr x5, [x1]", 0xf8bf'c025U, false},
        Row{"ldapur x5, [x1]", 0xd940'0025U, false},
        Row{"stlr x5, [x1]", 0xc89f'fc25U, true},
        Row{"stlur x5, [x1]", 0xd900'0025U, true},
        Row{"ldadd x2, x5, [x1]", 0xf822'0025U, false},
        Row{"swp x2, x5, [x1]", 0xf822'8025U, false},
        Row{"cas x2, x5, [x1]", 0xc8a2'7c25U, false},
        Row{"dc zva, x1", 0xd50b'7421U, true},
    };
    /* The two ordinary accesses with nothing between them make a run. */
    for (const bool store : {false, true}) {
        const std::vector<std::uint32_t> words{store ? store_a : load_a, store ? store_b : load_b};
        v2::UnitBuilder unit{unit_pc, words.size()};
        v2::lower_unit(unit, words);
        require(unit.ok() && unit.sites().size() == 3);
        require(unit.sites()[0].run && unit.sites()[1].call && unit.sites()[2].call);
    }
    for (const auto& row : rows) {
        const auto first = row.store ? store_a : load_a;
        const auto last = row.store ? store_b : load_b;
        for (const auto placement : {0U, 1U, 2U}) {
            /* Between the two accesses, before them, or after them. */
            std::vector<std::uint32_t> words;
            if (placement == 1U)
                words.push_back(row.word);
            words.push_back(first);
            if (placement == 0U)
                words.push_back(row.word);
            words.push_back(last);
            if (placement == 2U)
                words.push_back(row.word);
            const auto length = v2::unit_length(words, false, 0);
            require(length >= 2);
            v2::UnitBuilder unit{unit_pc, length};
            v2::lower_unit(unit, std::span<const std::uint32_t>{words.data(), length});
            if (!unit.ok()) {
                std::fprintf(stderr, "%s (%u) did not lower\n", row.name, placement);
                require(false);
            }
            /* Between them the two accesses are no longer adjacent, and
	     * there is no run; beside them they are one run, and the word of
	     * the other form is neither its member nor a call of its own. */
            std::size_t runs = 0;
            std::size_t calls = 0;
            for (const auto& site : unit.sites()) {
                runs += site.run ? 1U : 0U;
                calls += site.call ? 1U : 0U;
            }
            if (runs != (placement == 0U ? 0U : 1U) || calls != (placement == 0U ? 0U : 2U)) {
                std::fprintf(
                    stderr, "%s (%u): %zu runs and %zu calls\n", row.name, placement, runs, calls);
                require(false);
            }
        }
        /* The words that are a form of a memory access are not run members. */
        if (const auto form = v2::decode_memory(row.word)) {
            const std::array<v2::RunMember, 2> before{v2::RunMember{row.word, *form, 0},
                v2::RunMember{row.store ? store_b : load_b,
                    *v2::decode_memory(row.store ? store_b : load_b), 1}};
            const std::array<v2::RunMember, 2> after{before[1], before[0]};
            require(v2::run_length(before) == 1 && v2::run_length(after) == 1);
        }
    }
}

/* The room a cold lowering after a unit's last word leaves for what
 * finish() emits: its words, its fixups and the stub of every access. */
/* A builder that runs out of words, fixups or records of stubs says so, and a
 * lowering that refuses a form does not: only the first is a unit that a
 * prefix of its words may fit (the executor lowers it again from one). The
 * limit a test sets is the bound; a reset or a rollback gives the room back. */
void a_builder_out_of_room_is_exhausted_and_a_refusal_is_not() {
    {
        /* Words: exactly the limit fit, the next does not. */
        v2::UnitBuilder unit;
        unit.limit(8, v2::UnitBuilder::maximum_sites);
        unit.reset(unit_pc, 1);
        const auto start = unit.here();
        require(start < 8);
        while (unit.here() < 8)
            unit.emit(v2::encode::nop);
        require(unit.ok() && !unit.exhausted() && unit.here() == 8);
        unit.emit(v2::encode::nop);
        require(!unit.ok() && unit.exhausted());
        /* A reset keeps the limit and gives the room back. */
        unit.reset(unit_pc, 1);
        require(unit.ok() && !unit.exhausted() && unit.here() == start);
        for (unsigned index = 0; index < 9; ++index)
            unit.emit(v2::encode::nop);
        require(!unit.ok() && unit.exhausted());
    }
    {
        /* Records of stubs: the limit's worth, then not one more. */
        v2::UnitBuilder unit;
        unit.limit(v2::UnitBuilder::capacity_words, 3);
        unit.reset(unit_pc, 1);
        v2::SiteRecord site;
        for (unsigned index = 0; index < 3; ++index)
            unit.add_site(v2::no_word, v2::no_word, site);
        require(unit.ok() && !unit.exhausted());
        unit.add_site(v2::no_word, v2::no_word, site);
        require(!unit.ok() && unit.exhausted());
    }
    {
        /* Fixups: the table's capacity, whatever the words. */
        v2::UnitBuilder unit{unit_pc, 1};
        while (unit.ok() && unit.fixups().size() < v2::fixup_capacity + 1U)
            (void)unit.emit_forward(v2::encode::compare_nonzero(0), v2::FixupKind::condition19);
        require(!unit.ok() && unit.exhausted());
    }
    {
        /* A refusal is no shortage of room. */
        v2::UnitBuilder unit{unit_pc, 1};
        unit.fail();
        require(!unit.ok() && !unit.exhausted());
    }
    {
        /* A rollback to a checkpoint before the overflow undoes it. */
        v2::UnitBuilder unit;
        unit.limit(4, v2::UnitBuilder::maximum_sites);
        unit.reset(unit_pc, 1);
        const auto mark = unit.checkpoint();
        for (unsigned index = 0; index < 5; ++index)
            unit.emit(v2::encode::nop);
        require(!unit.ok() && unit.exhausted());
        unit.rollback(mark);
        require(unit.ok() && !unit.exhausted());
    }
    {
        /* A lowering of more words than the builder holds is exhausted,
		 * and one of a prefix of them fits. */
        const std::vector<std::uint32_t> adds(16, 0x9100'0400U);
        v2::UnitBuilder unit;
        unit.limit(20, v2::UnitBuilder::maximum_sites);
        unit.reset(unit_pc, adds.size());
        v2::lower_unit(unit, adds);
        require(!unit.ok() && unit.exhausted());
        unit.reset(unit_pc, 2);
        v2::lower_unit(unit, std::span{adds}.first(2));
        require(unit.ok() && !unit.exhausted());
    }
}

void a_unit_reports_the_room_that_finish_needs() {
    constexpr std::size_t exit_words = 6;
    {
        v2::UnitBuilder unit{unit_pc, 1};
        require(unit.room_for_finish());
        while (unit.here() + exit_words < v2::UnitBuilder::capacity_words)
            unit.emit(v2::encode::nop);
        require(unit.ok() && unit.room_for_finish());
        unit.emit(v2::encode::nop);
        require(unit.ok() && !unit.room_for_finish());
    }
    {
        /* A stub is three words, and a fixup of its own. */
        v2::UnitBuilder unit{unit_pc, 1};
        v2::SiteRecord site;
        unit.add_site(v2::no_word, v2::no_word, site);
        while (unit.here() + exit_words + 3 < v2::UnitBuilder::capacity_words)
            unit.emit(v2::encode::nop);
        require(unit.room_for_finish());
        unit.emit(v2::encode::nop);
        require(!unit.room_for_finish());
    }
    {
        v2::UnitBuilder unit{unit_pc, 1};
        while (unit.fixups().size() + 3 < v2::fixup_capacity)
            (void)unit.emit_forward(v2::encode::compare_nonzero(0), v2::FixupKind::condition19);
        require(unit.ok() && unit.room_for_finish());
        (void)unit.emit_forward(v2::encode::compare_nonzero(0), v2::FixupKind::condition19);
        require(unit.ok() && !unit.room_for_finish());
    }
    /* A checkpoint gives back the words, the fixups and the stubs after it. */
    v2::UnitBuilder unit{unit_pc, 1};
    const auto words = unit.here();
    const auto fixups = unit.fixups().size();
    const auto mark = unit.checkpoint();
    unit.emit(v2::encode::nop);
    (void)unit.emit_forward(v2::encode::compare_nonzero(0), v2::FixupKind::condition19);
    v2::SiteRecord site;
    unit.add_site(v2::no_word, v2::no_word, site);
    unit.fail();
    unit.rollback(mark);
    require(unit.ok() && unit.here() == words && unit.fixups().size() == fixups);
    /* The site went with it: the unit, finished, has none. */
    unit.finish();
    require(unit.ok() && unit.sites().empty());
}

/* A member of a straddling run holds its call of the slab's shared probe in
 * the unit, where the stub of any other site is three words and a fixup that
 * finish() adds: the room that finish needs does not count a member as a stub,
 * to the word and to the fixup. */
void a_straddle_member_is_no_stub_for_the_room_finish_needs() {
    constexpr std::size_t exit_words = 6;
    const auto member = [](v2::UnitBuilder& unit) {
        v2::SiteRecord site;
        site.span = 8;
        unit.straddle_probe(site);
        require(unit.ok());
    };
    {
        v2::UnitBuilder unit{unit_pc, 1};
        member(unit);
        while (unit.here() + exit_words < v2::UnitBuilder::capacity_words)
            unit.emit(v2::encode::nop);
        require(unit.ok() && unit.room_for_finish());
        unit.emit(v2::encode::nop);
        require(unit.ok() && !unit.room_for_finish());
    }
    {
        v2::UnitBuilder unit{unit_pc, 1};
        member(unit);
        while (unit.fixups().size() + 3 < v2::fixup_capacity)
            (void)unit.emit_forward(v2::encode::compare_nonzero(0), v2::FixupKind::condition19);
        require(unit.ok() && unit.room_for_finish());
        (void)unit.emit_forward(v2::encode::compare_nonzero(0), v2::FixupKind::condition19);
        require(unit.ok() && !unit.room_for_finish());
    }
    /* A unit that finishes holds the member where it was emitted, with the
	 * exit's words after it and no stub of its own. */
    v2::UnitBuilder control{unit_pc, 1};
    const auto control_start = control.here();
    control.finish();
    require(control.ok());
    const auto control_exit = control.here() - control_start;
    v2::UnitBuilder unit{unit_pc, 1};
    const auto at = unit.here();
    member(unit);
    const auto before = unit.here();
    unit.finish();
    require(unit.ok() && unit.here() == before + control_exit);
    require(unit.sites().size() == 1 && unit.sites()[0].stub_word == at &&
        unit.sites()[0].resume_word == at + 3);
    /* The member is the save of the guest's link register, the call and the
	 * restore, and no number is written into them. */
    require(unit.sites()[0].call);
    require(unit.number_sites(7));
    require(unit.words()[at] == v2::encode::store_x(v2::host_link, 31, UML_V2_SLOT_SPILL) &&
        unit.words()[at + 1] == v2::encode::branch_link &&
        unit.words()[at + 2] == v2::encode::load_x(v2::host_link, 31, UML_V2_SLOT_SPILL));
    /* The site after a member still has the number its index in the table
	 * gives it: the member's index is not skipped. */
    v2::UnitBuilder numbered{unit_pc, 1};
    const auto first = numbered.here();
    member(numbered);
    const auto stub_branch =
        numbered.emit_forward(v2::encode::compare_nonzero(0), v2::FixupKind::condition19);
    v2::SiteRecord plain;
    numbered.add_site(static_cast<std::uint16_t>(stub_branch), v2::no_word, plain);
    numbered.finish();
    require(numbered.ok() && numbered.sites().size() == 2 && numbered.sites()[0].call &&
        !numbered.sites()[1].call);
    require(numbered.number_sites(7));
    const auto stub = numbered.sites()[1].stub_word;
    require(numbered.words()[first] == unit.words()[at] &&
        numbered.words()[stub] == v2::encode::movz(v2::scratch2, 8, 0) &&
        numbered.words()[stub + 1] == v2::encode::movk(v2::scratch2, 0, 1));
    /* A site that has its stub in the unit has no branch for one to take. */
    v2::UnitBuilder branched{unit_pc, 1};
    const auto branch =
        branched.emit_forward(v2::encode::compare_nonzero(0), v2::FixupKind::condition19);
    v2::SiteRecord site;
    site.stub_word = 1;
    branched.add_site(static_cast<std::uint16_t>(branch), v2::no_word, site);
    branched.finish();
    require(!branched.ok());
}

/* Every access a run holds has an entry of the thunk by its direction and
 * size, and the call of a member goes to the one of its own: the thunk's
 * shared probe reads neither from the site's record. A size that is no
 * entry's is a unit that fails, with nothing emitted. */
void each_straddle_span_has_an_entry_of_the_thunk_of_its_own() {
    const auto thunk_bytes = 4U * v2::thunk_words().size();
    std::vector<std::uint32_t> offsets;
    for (const bool write : {false, true})
        for (const unsigned span : {1U, 2U, 4U, 8U, 16U, 32U}) {
            require(v2::straddle_span_supported(span));
            const auto offset = v2::thunk_straddle_offset(write, span);
            require(offset != 0 && offset % 4U == 0 && offset < thunk_bytes);
            offsets.push_back(offset);
            v2::UnitBuilder unit{unit_pc, 1};
            v2::SiteRecord site;
            site.write = write;
            site.span = static_cast<std::uint16_t>(span);
            unit.straddle_probe(site);
            const auto fixups = unit.fixups().fixups();
            require(unit.ok() && fixups.size() == 1 && fixups[0].target == offset &&
                fixups[0].external);
        }
    std::ranges::sort(offsets);
    require(std::ranges::adjacent_find(offsets) == offsets.end());
    for (const bool write : {false, true})
        for (const unsigned span : {0U, 3U, 5U, 12U, 24U, 33U, 48U, 64U, 4096U}) {
            require(!v2::straddle_span_supported(span));
            require(v2::thunk_straddle_offset(write, span) == 0);
            v2::UnitBuilder unit{unit_pc, 1};
            const auto words = unit.here();
            v2::SiteRecord site;
            site.write = write;
            site.span = static_cast<std::uint16_t>(span);
            unit.straddle_probe(site);
            require(!unit.ok() && unit.here() == words);
        }
}

/* A straddle is lowered for the plan of the unit's own words, in its mode, and
 * for a run of accesses the plan decoded as plain ones of the run's base: a
 * caller that passes another plan, another unit's words, another count or
 * base, or a store of a tracked unit leaves the unit as it was, with the miss
 * of the run's probe for its stub. */
void a_straddle_is_lowered_only_for_the_plan_of_its_own_unit() {
    constexpr std::uint32_t load_a = 0xf940'0025U;         // ldr x5, [x1]
    constexpr std::uint32_t load_b = 0xf940'1026U;         // ldr x6, [x1, #32]
    constexpr std::uint32_t store_a = 0xf900'0025U;        // str x5, [x1]
    constexpr std::uint32_t store_b = 0xf900'1026U;        // str x6, [x1, #32]
    constexpr std::uint32_t add = 0x9100'0529U;            // add x9, x9, #1
    enum class Fault {
        none,
        plan_of_more_words,
        words_of_another_length,
        exclusive_plan,
        plan_of_another_mode,
        unit_of_another_mode,
        stores_of_a_tracked_unit,
        the_base_of_another_run,
        more_members_than_words,
    };
    struct Outcome final {
        bool ok;
        std::size_t grown;
        std::size_t sites;
    };
    const auto attempt = [&](Fault fault) {
        const bool store = fault == Fault::stores_of_a_tracked_unit;
        const bool tracked_plan = store || fault == Fault::plan_of_another_mode;
        const bool tracked_unit = store || fault == Fault::unit_of_another_mode;
        std::vector<std::uint32_t> words{store ? store_a : load_a, store ? store_b : load_b};
        const auto length = words.size();
        if (fault == Fault::plan_of_more_words || fault == Fault::words_of_another_length)
            words.push_back(add);
        v2::UnitPlan plan;
        (void)v2::scan_unit(words, tracked_plan, 0, plan);
        if (fault == Fault::exclusive_plan)
            plan.set_exclusive(v2::ExclusiveRun{.length = length});
        v2::UnitBuilder unit{
            unit_pc, length, false, tracked_unit ? v2::UnitMode::tracked : v2::UnitMode::linked};
        std::array<v2::RunMember, 2> members;
        for (std::uint32_t index = 0; index < 2; ++index)
            members[index] = {words[index], *v2::decode_memory(words[index]), index};
        require(v2::run_length(members) == 2);
        auto straddle = v2::lower_run(unit, members);
        require(unit.ok() && straddle);
        if (fault == Fault::the_base_of_another_run)
            straddle->sp_base = true;
        if (fault == Fault::more_members_than_words)
            straddle->count = 3;
        const auto before = unit.here();
        std::span<const std::uint32_t> passed{words};
        if (fault == Fault::plan_of_more_words)
            passed = passed.first(length);
        v2::lower_straddle(unit, *straddle, passed, plan);
        const auto grown = unit.here() - before;
        unit.finish();
        return Outcome{unit.ok(), grown, unit.sites().size()};
    };
    const auto lowered = attempt(Fault::none);
    require(lowered.ok && lowered.grown > 0 && lowered.sites == 3);
    for (const auto fault : {Fault::plan_of_more_words, Fault::words_of_another_length,
             Fault::exclusive_plan, Fault::plan_of_another_mode, Fault::unit_of_another_mode,
             Fault::stores_of_a_tracked_unit, Fault::the_base_of_another_run,
             Fault::more_members_than_words}) {
        const auto left = attempt(fault);
        require(left.ok && left.grown == 0 && left.sites == 1);
    }
}

/* The units that ask the straddle for the most: runs of a few accesses on two
 * alternating bases, each run wanting a record for itself and one for each of
 * its members. Runs of two accesses (a gap puts their span past the minimum)
 * want 96 records for 64 instructions, where a builder holds 64. The
 * straddles that fit are lowered, the others are not, and the unit is whole:
 * every record the builder stores is within its bound (a unit that is ok()
 * has its words and fixups within theirs). */
void the_densest_units_fit_every_bound_the_straddle_stores_them_in() {
    struct Shape final {
        unsigned runs;
        unsigned members;
        bool vector;
    };
    for (const auto shape : {Shape{32, 2, false}, Shape{21, 3, true}, Shape{8, 8, false}}) {
        std::vector<std::uint32_t> words;
        for (unsigned run = 0; run < shape.runs; ++run) {
            const unsigned base = run % 2U == 0U ? 1U : 2U;
            for (unsigned member = 0; member < shape.members; ++member) {
                /* Two loads 40 bytes apart, three of 16 bytes
				 * each, or eight of 8: all span 33 or more. */
                const unsigned offset = shape.members == 2U && member == 1U ? 5U : member;
                words.push_back((shape.vector ? 0x3dc0'0000U : 0xf940'0000U) | (offset << 10U) |
                    (base << 5U) | (shape.vector ? member : 5U + member));
            }
        }
        const auto wanted = shape.runs * (1U + shape.members);
        /* A builder holds a record for the stub of every instruction and
		 * for every member of a straddle: more of the straddles are
		 * lowered than a record for each instruction held (what the
		 * fixups of the unit leave room for is the bound that is left). */
        constexpr std::size_t bound = v2::maximum_unit_instructions;
        {
            require(wanted <= v2::UnitBuilder::maximum_sites);
            v2::UnitBuilder unit{unit_pc, words.size()};
            v2::lower_unit(unit, words);
            require(unit.ok() && unit.sites().size() > bound && unit.sites().size() <= wanted);
            /* Runs of two accesses, whose records the builder has room for. */
            if (shape.members == 2U)
                require(unit.sites().size() == wanted);
        }
        /* A builder cut to a record for each instruction, as the first
		 * builder was, holds the straddles that fit. */
        require(wanted > bound);
        v2::UnitBuilder unit;
        unit.limit(v2::UnitBuilder::capacity_words, bound);
        unit.reset(unit_pc, words.size());
        v2::lower_unit(unit, words);
        require(unit.ok());
        /* The ones that fit: all the unit's own, and as many straddles as
		 * the records left hold. */
        require(unit.sites().size() > shape.runs && unit.sites().size() <= bound &&
            unit.sites().size() + shape.members > bound);
    }
}

/* A load-exclusive that begins a run the judge accepts is a unit of its own,
 * from the load through the store-exclusive: the words before it end in the
 * word before the load, and the words after it begin the next unit. */
void an_exclusive_run_is_a_unit_of_its_own() {
    using namespace uml::emulator::tests::a64;
    constexpr std::uint32_t add = 0x9100'0400U;
    const auto length = [](std::initializer_list<std::uint32_t> list) {
        const std::vector<std::uint32_t> words{list};
        return v2::unit_length(words);
    };
    const auto load = load_exclusive(3, false, 0, 1);
    const auto store = store_exclusive(3, false, 5, 0, 1);
    require(length({load, store, add}) == 2);
    require(length({load, add, store, add}) == 3);
    require(length({add, load, store}) == 1);
    require(length({load, store}) == 2);
    /* A run with a side exit and one that stores to the zero register. */
    require(length({load, compare_branch(false, true, 0, 4), store, add}) == 3);
    require(length({load, store_exclusive(3, false, 31, 0, 1), add}) == 2);
    /* The load alone, a load followed by a word no run holds, and a run of
	 * five middles are no run: the load is a unit of its own, the
	 * dispatcher's word. */
    require(length({load}) == 1);
    require(length({load, 0xd400'0001U, store}) == 1);
    require(length({load, add, add, add, add, add, store}) == 1);
    require(length({load, add, load, store}) == 1);
    /* The pair. */
    const auto pair_load = load_pair_exclusive(true, false, 0, 2, 1);
    const auto pair_store = store_pair_exclusive(true, false, 5, 0, 2, 1);
    require(length({pair_load, pair_store, add}) == 2);
    require(length({pair_load, add, pair_store}) == 3);
    require(length({pair_load, store}) == 1);
    /* The words that make an access of one size and base. */
    require(length({load, store_exclusive(2, false, 5, 0, 1)}) == 1);
    require(length({load, store_exclusive(3, false, 5, 0, 2)}) == 1);
    /* Rt = Xn, Ws = Rt and Ws = Xn stay with the semantic path. */
    require(length({load_exclusive(3, false, 1, 1), store}) == 1);
    require(length({load, store_exclusive(3, false, 0, 0, 1)}) == 1);
    require(length({load, store_exclusive(3, false, 1, 0, 1)}) == 1);
    /* More registers of the frame than the run has scratch registers. */
    require(
        length({load_exclusive(3, false, 24, 1), add_sub_register(true, false, false, 25, 24, 26),
            store_exclusive(3, false, 5, 25, 1)}) == 1);
    require(
        length({load_exclusive(3, false, 24, 1), add_sub_register(true, false, false, 25, 24, 24),
            store_exclusive(3, false, 5, 25, 1)}) == 3);
    /* The exclusives are lowered as words too, each the dispatcher's. */
    require(
        v2::lowers(load) && v2::lowers(store) && v2::lowers(pair_load) && v2::lowers(pair_store));
}

void exclusive_integer_words_stay_inside_the_native_interval() {
    constexpr std::uint32_t load = 0xc85f'7c23U;  // ldxr x3, [x1]
    constexpr std::uint32_t store = 0xc805'7c23U; // stxr w5, x3, [x1]
    for (const auto middle : {0U, 0x8b04'0063U, 0xaa04'0063U, 0xab04'0063U, 0x9100'0442U}) {
        std::vector<std::uint32_t> guest{load};
        if (middle != 0U)
            guest.push_back(middle);
        guest.push_back(store);
        for (const auto mode : {v2::UnitMode::linked, v2::UnitMode::tracked}) {
            require(v2::unit_length(guest, mode == v2::UnitMode::tracked) == guest.size());
            v2::UnitBuilder unit{unit_pc, guest.size(), false, mode};
            v2::lower_unit(unit, guest);
            require(unit.ok());
            const auto native_load = std::ranges::find_if(
                unit.words(), [](auto word) { return (word & ~0x3ffU) == (load & ~0x3ffU); });
            const auto native_store = std::ranges::find_if(unit.words(),
                [](auto word) { return (word & ~0x1f03ffU) == (store & ~0x1f03ffU); });
            require(native_load != unit.words().end() && native_store != unit.words().end());
            require(((*native_load ^ *native_store) & 0x3e0U) == 0);
            require(native_store - native_load == static_cast<std::ptrdiff_t>(guest.size() - 1U));
            if (middle != 0U)
                require(native_load[1] == middle, "exclusive interval changed the integer word");
        }
    }
}

void exclusive_compare_can_reuse_the_load_destination_for_status() {
    constexpr std::array guest{
        0x885f'fc9bU, // ldaxr w27, [x4]
        0x6b02'037fU, // cmp w27, w2
        0x5400'0061U, // b.ne out of the run
        0x881b'fc83U, // stlxr w27, w3, [x4]
    };
    for (const auto mode : {v2::UnitMode::linked, v2::UnitMode::tracked}) {
        require(v2::unit_length(guest, mode == v2::UnitMode::tracked) == guest.size(),
            "exclusive shared result and status must fuse");
        v2::UnitBuilder unit{unit_pc, guest.size(), false, mode};
        v2::lower_unit(unit, guest);
        require(unit.ok());
        const auto words = unit.words();
        const auto load =
            std::ranges::find_if(words, [](auto word) { return (word & ~0x3ffU) == 0x885f'fc00U; });
        const auto store = std::ranges::find_if(
            words, [](auto word) { return (word & ~0x1f03ffU) == 0x8800'fc00U; });
        require(load != words.end() && store != words.end() && store - load == 3);
        require(((*load ^ *store) & 0x3e0U) == 0);
        const auto shared = *load & 31U;
        require(shared != 31U && ((load[1] >> 5U) & 31U) == shared);
        require(((*store >> 16U) & 31U) == shared,
            "exclusive store status must replace the load result");
    }
}

void a_branch_into_the_exclusive_interval_declines_fusion() {
    constexpr std::uint32_t load = 0xc85f'7c23U;
    constexpr std::uint32_t store = 0xc805'7c23U;
    for (const auto middle : {0x5400'0041U, 0x5400'0051U}) {
        const std::array guest{load, middle, 0xd280'0027U, store};
        for (const bool tracked : {false, true})
            require(v2::unit_length(guest, tracked) == 1U,
                "exclusive fusion accepted a branch into the interval");
    }
}

void exclusive_units_decline_non_register_work_and_reserved_middles() {
    constexpr std::uint32_t load = 0xc85f'7c23U;
    constexpr std::uint32_t store = 0xc805'7c23U;
    for (const auto middle : {0x9100'0421U, // writes the base
             0x9100'03e3U, // reads SP
             0x5400'006eU, 0x5400'007eU, // B.AL and BC.AL
             0x9341'0063U, // bitfield
             0x1200'7c20U, // reserved logical immediate
             0x0bc4'0060U}) { // reserved ADD shift
        const std::array guest{load, middle, store};
        for (const bool tracked : {false, true})
            require(v2::unit_length(guest, tracked) == 1U,
                "exclusive fusion accepted an incompatible middle");
    }
}

/* A run with a side exit leaves through a rollback block whose first word is
 * CLREX, which ends the host's monitor before the dispatcher runs the load as
 * the semantic instruction. Nothing observable depends on it (every host
 * store-exclusive follows a load-exclusive of its own, so a stale monitor
 * never reaches one), so the word's place is pinned here: it is emitted once,
 * and the branch that leaves the run goes to it. */
void a_run_with_a_side_exit_rolls_back_through_a_clrex() {
    using namespace uml::emulator::tests::a64;
    constexpr std::uint32_t clrex = 0xd503'3f5fU;
    const std::vector<std::uint32_t> words{load_exclusive(3, false, 0, 1),
        compare_branch(false, true, 0, 4), store_exclusive(3, false, 5, 0, 1)};
    require(v2::unit_length(words) == 3);
    v2::UnitBuilder unit{unit_pc, 3};
    v2::lower_unit(unit, words);
    require(unit.ok());
    const auto code = unit.words();
    std::vector<std::size_t> clrexes;
    for (std::size_t index = 0; index < code.size(); ++index)
        if (code[index] == clrex)
            clrexes.push_back(index);
    require(clrexes.size() == 1);
    /* The branches of the unit that go to the rollback block, which the
	 * side exit's compare-and-branch is. */
    std::size_t leaving = 0;
    for (const auto& fixup : unit.fixups().fixups())
        if (!fixup.external && fixup.target == clrexes[0] &&
            fixup.kind == v2::FixupKind::condition19)
            ++leaving;
    require(leaving >= 1);
    /* A run with no side exit has no rollback block. */
    const std::vector<std::uint32_t> plain{
        load_exclusive(3, false, 0, 1), store_exclusive(3, false, 5, 0, 1)};
    v2::UnitBuilder plain_unit{unit_pc, 2};
    v2::lower_unit(plain_unit, plain);
    require(plain_unit.ok());
    for (const auto word : plain_unit.words())
        require(word != clrex);
}

/* A unit of `words` at unit_pc, installed and run from `cpu`. */
struct Outcome final {
    Event event{};
    std::size_t retired{};
    /* What the unit's words held: the words a link patches (a nop), and
	 * whether it left through an indirect branch's miss. */
    std::size_t patchable{};
    bool indirect_miss{};
};

class Runner final {
public:
    Runner() : arena{1024 * 1024}, tlb{std::make_unique<uml::memory::Tlb>()} {
        require(arena.valid());
        v2::use_slabs(arena);
    }

    Outcome run(const std::vector<std::uint32_t>& words, CpuState& cpu,
        v2::UnitMode mode = v2::UnitMode::linked) {
        const auto length = v2::unit_length(words);
        require(length != 0);
        v2::UnitBuilder unit{unit_pc, length, false, mode};
        v2::lower_unit(unit, std::span{words}.first(length));
        require(unit.ok());
        const auto patchable = static_cast<std::size_t>(
            std::count(unit.words().begin(), unit.words().end(), v2::site_nop));
        const auto installed = v2::install(arena, unit, 0);
        require(installed.status == v2::InstallStatus::installed);
        /* The flags a dispatch of the unit sets up: its entry test
		 * leaves for the budget exit without them. */
        context.flags = (unit.uses_vectors() ? UML_V2_FLAG_VECTORS : 0) |
            (unit.uses_fp_environment() ? UML_V2_FLAG_NATIVE_FP : 0);
        context.indirect_miss = 0;
        const auto result = uml_arm64_jit_v2_enter(
            &cpu, tlb.get(), installed.code, v2::dispatch_budget, v2::dispatch_budget, &context);
        const auto [event, retired] = arm64::unpack_jit_result(result);
        return {event, retired, patchable, context.indirect_miss != 0};
    }

    ExecutableArena arena;
    std::unique_ptr<uml::memory::Tlb> tlb;
    v2::RuntimeContext context;
};

[[nodiscard]] CpuState state() {
    CpuState cpu{};
    for (unsigned index = 0; index < 31; ++index)
        cpu.registers[index] = 0x1000U + index;
    cpu.sp = 0x7000'0000'1230ULL;
    cpu.pc = unit_pc;
    return cpu;
}

/* Register 31 is the zero register where the form says so and the stack
 * pointer where it says that, in a source and in a destination. */
void register_31_is_the_zero_register_or_the_stack_pointer_by_form() {
    Runner runner;
    /* add x0, sp, #16 reads the stack pointer. */
    auto cpu = state();
    require(runner.run({0x9100'43e0U}, cpu).retired == 1);
    require(cpu.registers[0] == cpu.sp + 16);
    /* add sp, x1, #16 writes it; x1 is untouched. */
    cpu = state();
    runner.run({0x9100'403fU}, cpu);
    require(cpu.sp == cpu.registers[1] + 16 && cpu.registers[1] == 0x1001);
    /* adds xzr, x1, #16 (cmn) writes no register, only flags. */
    cpu = state();
    const auto before = cpu.sp;
    runner.run({0xb100'403fU}, cpu);
    require(cpu.sp == before);
    /* add x0, xzr, x2 reads zero; add x0, x1, xzr too. */
    cpu = state();
    runner.run({0x8b02'03e0U}, cpu);
    require(cpu.registers[0] == cpu.registers[2]);
    /* add x0, sp, w2, uxtw: the extended form's Rn is the stack pointer. */
    cpu = state();
    runner.run({0x8b22'43e0U}, cpu);
    require(cpu.registers[0] == cpu.sp + (cpu.registers[2] & 0xffff'ffffU));
    /* add sp, sp, x2, lsl #1 (extended, Rd and Rn stack): and with the zero
	 * register as its Rm. */
    cpu = state();
    runner.run({0x8b22'67ffU}, cpu);
    require(cpu.sp == 0x7000'0000'1230ULL + (0x1002ULL << 1));
    /* and sp, x1, #0xfffffffffffffff0 aligns the stack pointer: a logical
	 * immediate's Rd is the stack pointer, its Rn the zero register. */
    cpu = state();
    runner.run({0x927c'ec3fU}, cpu);
    require(cpu.sp == (cpu.registers[1] & ~std::uint64_t{15}));
    /* ands xzr, x1, #1 (tst) leaves the stack pointer alone. */
    cpu = state();
    runner.run({0xf240'003fU}, cpu);
    require(cpu.sp == 0x7000'0000'1230ULL);
    /* movz xzr is a no-op, sub x0, xzr, x1 negates. */
    cpu = state();
    runner.run({0xd280'005fU, 0xcb01'03e0U}, cpu);
    require(cpu.registers[0] == (0 - cpu.registers[1]));
    /* csel x0, xzr, xzr, ne reads two zeros. */
    cpu = state();
    cpu.nzcv = 0;
    runner.run({0x9a9f'13e0U}, cpu);
    require(cpu.registers[0] == 0);
}

/* The registers that live in the frame (x18, x23-x29), as source, as
 * destination, and in one word several times. */
void the_guest_registers_of_the_frame_are_read_and_written_in_place() {
    Runner runner;
    for (const unsigned guest : {18U, 23U, 24U, 25U, 26U, 27U, 28U, 29U}) {
        /* add xG, xG, #1 */
        auto cpu = state();
        cpu.registers[guest] = 0xfff0;
        require(runner.run({0x9100'0400U | (guest << 5U) | guest}, cpu).retired == 1);
        require(cpu.registers[guest] == 0xfff1);
        for (unsigned other = 0; other < 31; ++other)
            if (other != guest)
                require(cpu.registers[other] == 0x1000U + other);
        /* mov x0, xG; mov xG, x1 */
        cpu = state();
        cpu.registers[guest] = 0xabcd;
        runner.run({0xaa00'03e0U | (guest << 16U), 0xaa01'03e0U | guest}, cpu);
        require(cpu.registers[0] == 0xabcd);
        require(cpu.registers[guest] == 0x1001);
    }
    /* Three sources from the frame in one word: madd x25, x26, x27, x28. */
    auto cpu = state();
    cpu.registers[25] = 1;
    cpu.registers[26] = 7;
    cpu.registers[27] = 6;
    cpu.registers[28] = 100;
    runner.run({0x9b1b7359U}, cpu);
    require(cpu.registers[25] == 142);
    /* The same register twice: add x24, x24, x24. */
    cpu = state();
    cpu.registers[24] = 21;
    runner.run({0x8b18'0318U}, cpu);
    require(cpu.registers[24] == 42);
    /* A bitfield insert reads and writes its destination: bfi x23, x1, #8, #8
	 * keeps the other bits of x23. */
    cpu = state();
    cpu.registers[23] = 0xffff'ffff'ffff'ffffULL;
    cpu.registers[1] = 0xab;
    runner.run({0xb3781c37U}, cpu);
    require(cpu.registers[23] == 0xffff'ffff'ffff'abffULL);
    /* movk x29, #0x1234, lsl #16 keeps the rest of x29. */
    cpu = state();
    cpu.registers[29] = 0xffff'ffff'ffff'ffffULL;
    runner.run({0xf2a2'469dU}, cpu);
    require(cpu.registers[29] == 0xffff'ffff'1234'ffffULL);
}

/* The second operand of a conditional compare with an immediate is the
 * immediate, even where its value names a register the frame holds, and the
 * flags it sets are the word's own. */
void a_conditional_compare_immediate_is_no_register() {
    Runner runner;
    for (const unsigned immediate : {0U, 18U, 23U, 25U, 29U, 31U}) {
        /* ccmp x0, #imm, #0, eq with the compare equal. */
        auto cpu = state();
        cpu.registers[0] = immediate;
        cpu.nzcv = 0x4000'0000U;
        runner.run({0xfa40'0800U | (immediate << 16U)}, cpu);
        require(cpu.nzcv == 0x6000'0000U);
        /* The condition false, the flags are the word's nzcv field. */
        cpu = state();
        cpu.registers[0] = immediate;
        cpu.nzcv = 0;
        runner.run({0xfa40'0800U | (immediate << 16U) | 5U}, cpu);
        require(cpu.nzcv == 0x5000'0000U);
    }
}

void register_conditional_compare_reads_both_produced_operands() {
    Runner runner;
    for (const unsigned cond : {0U, 14U, 15U}) {
        for (const bool equal : {false, true}) {
            auto cpu = state();
            cpu.registers[1] = 5;
            cpu.registers[2] = 8;
            cpu.registers[3] = 6;
            cpu.registers[4] = equal ? 7 : 8;
            cpu.nzcv = 0x4000'0000U;
            runner.run({0x8b02'0038U,  // add x24, x1, x2
                           0x8b04'0072U,  // add x18, x3, x4
                           0xfa52'0305U | (cond << 12U)},
                cpu);
            require(cpu.nzcv == (equal ? 0x6000'0000U : 0x8000'0000U),
                "CCMP did not read both produced register values");
        }
    }
}

/* The link register: BL writes it, BLR reads its target first, and RET
 * through x30 leaves for the value x30 held. */
void the_link_register_is_written_after_the_target_is_read() {
    Runner runner;
    auto cpu = state();
    auto outcome = runner.run({0x9400'0010U}, cpu);
    require(outcome.event == Event::continued && outcome.retired == 1);
    require(cpu.registers[30] == unit_pc + 4);
    require(cpu.pc == unit_pc + 0x40);
    /* blr x30 branches to the old x30. */
    cpu = state();
    cpu.registers[30] = 0x5000'1000;
    outcome = runner.run({0xd63f'03c0U}, cpu);
    require(outcome.retired == 1 && cpu.pc == 0x5000'1000);
    require(cpu.registers[30] == unit_pc + 4);
    /* blr x24 (in the frame) too, and br xzr leaves for 0. */
    cpu = state();
    cpu.registers[24] = 0x5000'2000;
    runner.run({0xd63f'0300U}, cpu);
    require(cpu.pc == 0x5000'2000 && cpu.registers[30] == unit_pc + 4);
    cpu = state();
    runner.run({0xd61f'03e0U}, cpu);
    require(cpu.pc == 0);
    /* ret leaves for x30. */
    cpu = state();
    cpu.registers[30] = 0x5000'3000;
    runner.run({0xd65f'03c0U}, cpu);
    require(cpu.pc == 0x5000'3000);
}

/* Each conditional branch has two exits, a taken and a not taken, each of
 * which counts the branch and the instructions before it. */
void conditional_branches_leave_by_the_exit_their_condition_picks() {
    Runner runner;
    constexpr std::uint32_t add = 0x9100'0400U;
    constexpr std::uint32_t b_eq = 0x5400'0100U;
    constexpr std::uint32_t bc_eq = 0x5400'0110U;
    for (const auto branch : {b_eq, bc_eq}) {
        for (const bool equal : {true, false}) {
            auto cpu = state();
            cpu.nzcv = equal ? 0x4000'0000U : 0U;
            const auto outcome = runner.run({add, add, branch}, cpu);
            require(outcome.event == Event::continued && outcome.retired == 3);
            require(cpu.registers[0] == 0x1002);
            require(cpu.pc == (equal ? unit_pc + 8 + 0x20 : unit_pc + 12));
            require(cpu.nzcv == (equal ? 0x4000'0000U : 0U));
        }
    }
    /* The host code is independent of FEAT_HBC. */
    const std::array plain_words{add, add, b_eq};
    const std::array hinted_words{add, add, bc_eq};
    v2::UnitBuilder plain{unit_pc, plain_words.size()};
    v2::UnitBuilder hinted{unit_pc, hinted_words.size()};
    v2::lower_unit(plain, plain_words);
    v2::lower_unit(hinted, hinted_words);
    require(plain.ok() && hinted.ok());
    const auto plain_code = plain.words();
    const auto hinted_code = hinted.words();
    require(
        std::equal(plain_code.begin(), plain_code.end(), hinted_code.begin(), hinted_code.end()));
    /* cbz / cbnz / tbz / tbnz on a frame register and on xzr. */
    struct Case {
        std::uint32_t word;
        unsigned reg;
        std::uint64_t value;
        bool taken;
    };
    const std::array cases{
        Case{0xb400'0100U | 25U, 25, 0, true}, // cbz x25, +0x20
        Case{0xb400'0100U | 25U, 25, 5, false},
        Case{0xb500'0100U | 25U, 25, 5, true}, // cbnz x25
        Case{0xb400'011fU, 31, 0, true}, // cbz xzr
        Case{0xb500'011fU, 31, 0, false}, // cbnz xzr
        Case{0x3500'0100U | 19U, 19, 0x1'0000'0000ULL, false}, // cbnz w19
        Case{0x3600'0100U | 26U, 26, 1, false}, // tbz w26, #0
        Case{0x3600'0100U | 26U, 26, 2, true},
        Case{0x3700'0100U | 26U, 26, 1, true}, // tbnz w26, #0
        Case{0xb738'0100U | 28U, 28, 1ULL << 39, true}, // tbnz x28, #39
        Case{0xb638'0100U | 28U, 28, 1ULL << 39, false}, // tbz x28, #39
        Case{0x3600'011fU, 31, 0, true}, // tbz wzr, #0
    };
    for (const auto& c : cases) {
        auto cpu = state();
        if (c.reg != 31)
            cpu.registers[c.reg] = c.value;
        const auto outcome = runner.run({add, c.word}, cpu);
        require(outcome.retired == 2);
        require(cpu.pc == (c.taken ? unit_pc + 4 + 0x20 : unit_pc + 8));
    }
}

/* An unlinked unit has no word a link patches, no probe of the indirect
 * table and no back-edge: every exit of it is the continued exit with the PC
 * in place, so what it leaves is what a linked unit leaves, and a branch
 * back into the unit leaves for its target once instead of looping. */
void an_unlinked_unit_leaves_as_a_linked_one_does_with_nothing_to_patch() {
    Runner runner;
    constexpr std::uint32_t add = 0x9100'0400U;
    struct Case {
        const char* what;
        std::vector<std::uint32_t> words;
        unsigned reg;
        std::uint64_t value;
        std::uint32_t nzcv;
        std::size_t retired;
        std::uint64_t pc;
        /* A linked unit loops on a taken branch to itself. */
        bool unlinked_only;
    };
    const std::array cases{
        Case{"fall through", {add, add}, 0, 0, 0, 2, unit_pc + 8, false},
        Case{"b", {0x1400'0010U}, 0, 0, 0, 1, unit_pc + 0x40, false},
        Case{"bl", {0x9400'0010U}, 0, 0, 0, 1, unit_pc + 0x40, false},
        Case{"b.eq taken", {add, 0x5400'0100U}, 0, 0, 0x4000'0000U, 2, unit_pc + 4 + 0x20, false},
        Case{"b.eq not taken", {add, 0x5400'0100U}, 0, 0, 0, 2, unit_pc + 8, false},
        Case{"cbz taken", {add, 0xb400'0100U | 25U}, 25, 0, 0, 2, unit_pc + 4 + 0x20, false},
        Case{"cbz not taken", {add, 0xb400'0100U | 25U}, 25, 3, 0, 2, unit_pc + 8, false},
        /* The first conditional leaves from the middle of the unit by its
		 * own exit; the other runs on to the unit's end. */
        Case{"superblock taken", {0x5400'0100U, add, 0x1400'0004U}, 0, 0, 0x4000'0000U, 1,
            unit_pc + 0x20, false},
        Case{"superblock not taken", {0x5400'0100U, add, 0x1400'0004U}, 0, 0, 0, 3,
            unit_pc + 8 + 16, false},
        /* A branch to the unit's own first word: taken it leaves for the
		 * unit's PC, as a branch to any other word does. */
        Case{"cbz to itself, taken", {0xb400'0000U}, 0, 0, 0, 1, unit_pc, true},
        Case{"cbz to itself, not taken", {0xb400'0000U}, 0, 7, 0, 1, unit_pc + 4, false},
        Case{"b.ne to itself, taken", {0x5400'0001U}, 0, 0, 0, 1, unit_pc, true},
        Case{
            "b.ne to itself, not taken", {0x5400'0001U}, 0, 0, 0x4000'0000U, 1, unit_pc + 4, false},
    };
    for (const auto& c : cases) {
        for (const auto mode : {v2::UnitMode::linked, v2::UnitMode::unlinked}) {
            auto cpu = state();
            cpu.nzcv = c.nzcv;
            cpu.registers[c.reg] = c.value;
            if (c.unlinked_only && mode == v2::UnitMode::linked)
                continue;
            const auto outcome = runner.run(c.words, cpu, mode);
            require(outcome.event == Event::continued);
            require(outcome.retired == c.retired && cpu.pc == c.pc);
            require((outcome.patchable == 0) == (mode == v2::UnitMode::unlinked));
            require(!outcome.indirect_miss);
        }
    }
    /* Branches through a register leave with the register's value as the PC
	 * and no miss of the table, in place of the probe: a pinned register, a
	 * frame register, the link register BLR is about to write, the zero
	 * register and RET. */
    struct Register {
        std::vector<std::uint32_t> words;
        unsigned reg;
        std::uint64_t pc;
        bool links;
    };
    const std::array registers{
        Register{{0xd61f'0020U}, 1, 0x5000'1000, false}, // br x1
        Register{{0xd63f'0020U}, 1, 0x5000'1000, true}, // blr x1
        Register{{0xd63f'03c0U}, 30, 0x5000'1000, true}, // blr x30
        Register{{0xd63f'0300U}, 24, 0x5000'2000, true}, // blr x24
        Register{{0xd65f'03c0U}, 30, 0x5000'3000, false}, // ret
        Register{{0xd61f'0340U}, 26, 0x5000'4000, false}, // br x26
    };
    for (const auto& r : registers) {
        for (const auto mode : {v2::UnitMode::linked, v2::UnitMode::unlinked}) {
            auto cpu = state();
            cpu.registers[r.reg] = r.pc;
            const auto outcome = runner.run(r.words, cpu, mode);
            require(outcome.event == Event::continued && outcome.retired == 1);
            require(cpu.pc == r.pc);
            require(!r.links || cpu.registers[30] == unit_pc + 4);
            /* No word of either is a site a link patches. */
            require(outcome.patchable == 0);
            /* A linked unit's probe misses an empty table. */
            require(outcome.indirect_miss == (mode == v2::UnitMode::linked));
        }
    }
    /* br xzr leaves for 0 in either. */
    for (const auto mode : {v2::UnitMode::linked, v2::UnitMode::unlinked}) {
        auto cpu = state();
        runner.run({0xd61f'03e0U}, cpu, mode);
        require(cpu.pc == 0);
    }
    /* A loop whose branch goes back to the unit's first word: a linked unit
	 * runs it to the end, an unlinked one leaves at the first taken branch. */
    const std::array loops{
        std::vector{0xd100'0400U, 0xb5ff'ffe0U}, // SUB; CBNZ
        std::vector{0xf100'0400U, 0x54ff'fff1U}, // SUBS; BC.NE
    };
    for (const auto& words : loops) {
        for (const auto mode : {v2::UnitMode::linked, v2::UnitMode::unlinked}) {
            auto cpu = state();
            cpu.registers[0] = 5;
            const auto outcome = runner.run(words, cpu, mode);
            const bool linked = mode == v2::UnitMode::linked;
            require(outcome.event == Event::continued);
            require(outcome.retired == (linked ? 10U : 2U));
            require(cpu.registers[0] == (linked ? 0U : 4U));
            require(cpu.pc == (linked ? unit_pc + 8 : unit_pc));
        }
    }
    /* The checks of an exit hold in an unlinked unit as in a linked one. */
    for (const auto mode : {v2::UnitMode::linked, v2::UnitMode::unlinked}) {
        v2::UnitBuilder past{unit_pc, 4, false, mode};
        past.link_exit(v2::ExitKind::end, 4, unit_pc + 0x100);
        require(!past.ok());
        v2::UnitBuilder scratch{unit_pc, 4, false, mode};
        scratch.exit_indirect(v2::ExitKind::end, 3, v2::scratch1);
        require(!scratch.ok());
        v2::UnitBuilder fault{unit_pc, 4, false, mode};
        fault.link_exit(v2::ExitKind::fault, 3, unit_pc + 0x100);
        require(!fault.ok());
    }
    /* A back-edge is a linked unit's alone: the builder of an unlinked one
	 * refuses it, whoever asks. */
    for (const auto mode : {v2::UnitMode::linked, v2::UnitMode::unlinked, v2::UnitMode::tracked}) {
        v2::UnitBuilder loop{unit_pc, 4, false, mode};
        loop.back_edge(0x5400'0001U, v2::FixupKind::condition19, 3, 0);
        require(loop.ok() == (mode == v2::UnitMode::linked));
    }
    /* A branch back into the unit is lowered as the same branch forward:
	 * it begins no run and ends no proof of SP, and it is not a back-edge
	 * that needs an exit of its own after it (a linked unit's differs). */
    const auto words_of = [](std::vector<std::uint32_t> words, v2::UnitMode mode) {
        v2::UnitBuilder unit{unit_pc, words.size(), false, mode};
        v2::lower_unit(unit, words);
        require(unit.ok());
        return unit.words().size();
    };
    const std::vector<std::uint32_t> sp_back{0xf940'03e1U, 0xf940'03e2U, 0xb4ff'ffe3U};
    const std::vector<std::uint32_t> sp_forward{0xf940'03e1U, 0xf940'03e2U, 0xb400'0043U};
    require(
        words_of(sp_back, v2::UnitMode::unlinked) == words_of(sp_forward, v2::UnitMode::unlinked));
    require(words_of(sp_back, v2::UnitMode::linked) != words_of(sp_forward, v2::UnitMode::linked));
    /* (A constant of the PC takes a word less for a zero low half, so the
	 * target is never the unit's first word.) */
    const std::vector<std::uint32_t> loop_back{0x9100'0400U, 0x9100'0400U, 0xb4ff'ffe0U};
    const std::vector<std::uint32_t> loop_forward{0x9100'0400U, 0x9100'0400U, 0xb400'0040U};
    require(words_of(loop_back, v2::UnitMode::unlinked) ==
        words_of(loop_forward, v2::UnitMode::unlinked));
    require(
        words_of(loop_back, v2::UnitMode::linked) != words_of(loop_forward, v2::UnitMode::linked));
}

/* ADR and ADRP are constants of the unit's own address, and a backward branch
 * target below the unit works as well as a forward one. */
void pc_relative_words_and_branch_targets_are_computed_at_the_unit() {
    Runner runner;
    auto cpu = state();
    /* adr x0, +0x123 at the unit's second word. */
    const std::uint32_t adr = 0x1000'0000U | ((0x123U & 3U) << 29U) | ((0x123U >> 2U) << 5U);
    runner.run({0x9100'0400U, adr}, cpu);
    require(cpu.registers[0] == unit_pc + 4 + 0x123);
    /* adrp x1, +3 pages, and adrp xzr is nothing. */
    cpu = state();
    const std::uint32_t adrp = 0x9000'0001U | ((3U & 3U) << 29U) | ((3U >> 2U) << 5U);
    runner.run({adrp, 0x9000'001fU}, cpu);
    require(cpu.registers[1] == (unit_pc & ~std::uint64_t{0xfff}) + 3 * 4096);
    /* adr into a frame register. */
    cpu = state();
    runner.run({0x1000'0000U | 26U}, cpu);
    require(cpu.registers[26] == unit_pc);
    /* b to an address below, at the extremes of the displacement. */
    cpu = state();
    runner.run({0x1600'0000U}, cpu); /* b -128 MiB */
    require(cpu.pc == unit_pc - 0x0800'0000ULL);
    cpu = state();
    runner.run({0x1400'0000U | 0x03ff'ffffU}, cpu); /* b .-4 */
    require(cpu.pc == unit_pc - 4);
    cpu = state();
    runner.run({0x15ff'ffffU}, cpu); /* b +128 MiB - 4 */
    require(cpu.pc == unit_pc + 0x07ff'fffcULL);
}

/* A direct branch to a target as far as the encoding reaches is no
 * displacement of the unit: its unit has the fixups of a branch to the next
 * word, and every one of them is to its own thunk, so a far target stays an
 * unlinked exit through the dispatcher. */
void a_far_direct_target_adds_no_displacement_of_its_own() {
    const auto fixups_of = [](std::uint32_t word) {
        const std::array words{word};
        v2::UnitBuilder unit{unit_pc, 1};
        v2::lower_unit(unit, words);
        require(unit.ok());
        std::vector<v2::Fixup> list;
        for (const auto& fixup : unit.fixups().fixups())
            list.push_back(fixup);
        return std::pair{list, unit.words().size()};
    };
    const auto near_unit = fixups_of(0x1400'0001U);
    const std::array targets{
        0x15ff'ffffU, 0x1600'0000U, 0x1400'0000U | 0x03ff'ffffU, 0x95ff'ffffU, 0x9600'0000U};
    for (const auto word : targets) {
        const auto far_unit = fixups_of(word);
        /* The same fixups, to the same places, as the near one; a BL adds
		 * only the link register's constant. */
        require(far_unit.first.size() == near_unit.first.size());
        for (std::size_t index = 0; index < near_unit.first.size(); ++index) {
            const auto& near_fixup = near_unit.first[index];
            const auto& far_fixup = far_unit.first[index];
            require(near_fixup.kind == far_fixup.kind && near_fixup.external == far_fixup.external);
            require(far_fixup.external ? far_fixup.target == near_fixup.target : true);
        }
        for (const auto& fixup : far_unit.first)
            require(fixup.kind == v2::FixupKind::test14 || fixup.kind == v2::FixupKind::branch26);
    }
}

/* The caller's d8-d15 are its own after a unit that holds the guest's vector
 * file in q0-q31, which the unit overwrites. */
[[gnu::noinline]] Outcome run_between_callee_saved_registers(Runner& runner,
    std::initializer_list<std::uint32_t> list, CpuState& cpu,
    const std::array<std::uint64_t, 8>& before, std::array<std::uint64_t, 8>& after) {
    asm volatile("ldp d8, d9, [%0]\n\t"
                 "ldp d10, d11, [%0, #16]\n\t"
                 "ldp d12, d13, [%0, #32]\n\t"
                 "ldp d14, d15, [%0, #48]\n\t"
        :
        : "r"(before.data())
        : "memory", "d8", "d9", "d10", "d11", "d12", "d13", "d14", "d15");
    const auto outcome = runner.run(list, cpu);
    asm volatile("stp d8, d9, [%0]\n\t"
                 "stp d10, d11, [%0, #16]\n\t"
                 "stp d12, d13, [%0, #32]\n\t"
                 "stp d14, d15, [%0, #48]\n\t"
        :
        : "r"(after.data())
        : "memory");
    return outcome;
}

void the_callers_callee_saved_vector_registers_survive_a_unit_with_vectors() {
    Runner runner;
    auto cpu = state();
    /* The guest's v9 and v10 are 1.0 and 2.0; the unit computes d8 = d9 +
	 * d10 and copies v1 over v15. */
    const std::uint64_t one = 0x3ff0'0000'0000'0000ULL;
    const std::uint64_t two = 0x4000'0000'0000'0000ULL;
    std::memcpy(cpu.vectors[9].bytes.data(), &one, sizeof(one));
    std::memcpy(cpu.vectors[10].bytes.data(), &two, sizeof(two));
    std::memset(cpu.vectors[1].bytes.data(), 0x5a, 16);
    const std::array<std::uint64_t, 8> before{0xd8d8'd8d8'0000'0001ULL, 0xd9d9'd9d9'0000'0002ULL,
        0xdada'dada'0000'0003ULL, 0xdbdb'dbdb'0000'0004ULL, 0xdcdc'dcdc'0000'0005ULL,
        0xdddd'dddd'0000'0006ULL, 0xdede'dede'0000'0007ULL, 0xdfdf'dfdf'0000'0008ULL};
    std::array<std::uint64_t, 8> after{};
    const auto outcome = run_between_callee_saved_registers(runner,
        {0x1e6a'2928U /* fadd d8, d9, d10 */, 0x4ea1'1c2fU /* mov v15.16b, v1.16b */}, cpu, before,
        after);
    require(outcome.event == Event::continued && outcome.retired == 2);
    /* The guest's registers are the unit's results. */
    const std::uint64_t three = 0x4008'0000'0000'0000ULL;
    std::uint64_t v8 = 0;
    std::memcpy(&v8, cpu.vectors[8].bytes.data(), sizeof(v8));
    require(v8 == three);
    for (const auto byte : cpu.vectors[15].bytes)
        require(byte == std::byte{0x5a});
    /* The caller's are the caller's. */
    require(after == before);
}

/* TPIDR_EL0 is CpuState's, read and written through every kind of guest
 * register, and the registers that are constants read the legacy backend's
 * values. The zero register is no destination and stores zero. */
void the_thread_register_and_the_constant_registers_are_read_in_place() {
    Runner runner;
    constexpr std::uint64_t tls = 0x1234'5678'9abc'def0ULL;
    for (const unsigned guest : {0U, 5U, 17U, 18U, 23U, 28U, 29U}) {
        auto cpu = state();
        cpu.tls = tls;
        require(runner.run({0xd53b'd040U | guest}, cpu).retired == 1);
        require(cpu.registers[guest] == tls && cpu.tls == tls);
        cpu = state();
        cpu.registers[guest] = 0x7777'0000'0000'0001ULL;
        require(runner.run({0xd51b'd040U | guest}, cpu).retired == 1);
        require(cpu.tls == 0x7777'0000'0000'0001ULL &&
            cpu.registers[guest] == 0x7777'0000'0000'0001ULL);
    }
    auto cpu = state();
    cpu.tls = 5;
    runner.run({0xd53b'd05fU /* mrs xzr, tpidr_el0 */}, cpu);
    require(cpu.tls == 5 && cpu.registers[0] == 0x1000);
    runner.run({0xd51b'd05fU /* msr tpidr_el0, xzr */}, cpu);
    require(cpu.tls == 0);
    struct Constant final {
        std::uint32_t word;
        std::uint64_t value;
    };
    for (const auto& constant : {Constant{0xd53b'd060U, 0},           /* tpidrro_el0 */
             Constant{0xd53b'00e0U, 4},           /* dczid_el0 */
             Constant{0xd53b'0020U, 0x8444'8004U},  /* ctr_el0 */
             Constant{0xd538'0000U, 0x000f'0000U}}) {  /* midr_el1 */
        for (const unsigned guest : {0U, 17U, 18U, 25U}) {
            cpu = state();
            require(runner.run({constant.word | guest}, cpu).retired == 1);
            require(cpu.registers[guest] == constant.value);
            for (unsigned other = 0; other < 31; ++other)
                if (other != guest)
                    require(cpu.registers[other] == 0x1000U + other);
        }
    }
}

/* An ISB leaves at the next instruction when the address space's code
 * changed since the run began (another vCPU changed and invalidated code),
 * retiring everything up to and including it and keeping the flags, and runs
 * on otherwise. */
void an_isb_leaves_at_the_next_instruction_when_the_code_changed() {
    Runner runner;
    constexpr std::uint32_t isb = 0xd503'3fdfU;
    constexpr std::uint32_t compare = 0xeb00'001fU;  /* cmp x0, x0 */
    constexpr std::uint32_t mov_x0_one = 0xd280'0020U;
    constexpr std::uint32_t mov_x0_two = 0xd280'0040U;
    constexpr std::uint32_t mov_x1_nine = 0xd280'0121U;
    std::uint64_t sequence = 7;
    for (const std::uint64_t seen : {7U, 6U, 8U}) {
        auto cpu = state();
        cpu.code_sequence = &sequence;
        cpu.code_sequence_seen = seen;
        cpu.nzcv = 0;
        const auto outcome = runner.run({compare, mov_x0_one, isb, mov_x0_two, mov_x1_nine}, cpu);
        require(outcome.event == Event::continued);
        if (seen == sequence) {
            require(outcome.retired == 5 && cpu.pc == unit_pc + 20);
            require(cpu.registers[0] == 2 && cpu.registers[1] == 9);
        } else {
            require(outcome.retired == 3 && cpu.pc == unit_pc + 12);
            require(cpu.registers[0] == 1 && cpu.registers[1] == 0x1001);
        }
        /* The flags of the compare, in the host's NZCV, are the guest's. */
        require(cpu.nzcv == 0x6000'0000U);
    }
    /* As the first word of the unit, and as its last. */
    auto cpu = state();
    cpu.code_sequence = &sequence;
    cpu.code_sequence_seen = 0;
    auto outcome = runner.run({isb, mov_x0_one}, cpu);
    require(outcome.retired == 1 && cpu.pc == unit_pc + 4 && cpu.registers[0] == 0x1000);
    cpu = state();
    cpu.code_sequence = &sequence;
    cpu.code_sequence_seen = 0;
    outcome = runner.run({mov_x0_one, isb}, cpu);
    require(outcome.retired == 2 && cpu.pc == unit_pc + 8 && cpu.registers[0] == 1);
}

} // namespace

/* The test of what the dispatch set up that follows a unit's charge: a unit
 * that holds SIMD&FP words keeps the two words after the charge for it, and
 * tests the vectors' flag, or the native FP flag where a word reads or sets the
 * guest FPCR or FPSR (floating point, and the saturating integer words that set
 * the saturation flag). Another unit has no such words. */
void a_unit_that_holds_simd_or_fp_words_tests_the_dispatch_flags_at_its_entry() {
    struct Case final {
        std::uint32_t word;
        /* The bit tested (the vectors 0, the native FP environment 1), or
		 * -1 for no test. */
        int bit;
        const char* what;
    };
    const std::array cases{
        Case{0x9100'0400U, -1, "add x0, x0, #1"},
        Case{0xf940'0020U, -1, "ldr x0, [x1]"},
        Case{0xf980'0000U, -1, "prfm pldl1keep, [x0]"},
        Case{0xd503'201fU, -1, "nop"},
        Case{0x1400'0004U, -1, "b .+16"},
        Case{0x1e61'2800U, 1, "fadd d0, d0, d1"},
        Case{0x4ea1'1c20U, 0, "mov v0.16b, v1.16b"},
        Case{0x4ea2'8420U, 0, "add v0.4s, v1.4s, v2.4s"},
        Case{0x4ea2'0c20U, 1, "sqadd v0.4s, v1.4s, v2.4s"},
        Case{0x4ea0'3820U, 1, "suqadd v0.4s, v1.4s"},
        Case{0x4e22'd420U, 1, "fadd v0.4s, v1.4s, v2.4s"},
        Case{0x9e62'0000U, 1, "scvtf d0, x0"},
        Case{0x9e66'0000U, 0, "fmov x0, d0"},
        Case{0x1e61'2000U, 1, "fcmp d0, d1"},
        Case{0x3dc0'0000U, 0, "ldr q0, [x0]"},
        Case{0x3d80'0000U, 0, "str q0, [x0]"},
        Case{0x6d40'0400U, 0, "ldp d0, d1, [x0]"},
        Case{0x4c40'7000U, 0, "ld1 {v0.16b}, [x0]"},
        Case{0x5c00'0000U, 0, "ldr s0, .+0"},
        Case{0xd53b'4400U, 0, "mrs x0, fpcr"},
        Case{0xd53b'4420U, 1, "mrs x0, fpsr"},
        Case{0xd51b'4420U, 1, "msr fpsr, x0"},
    };
    const auto test_word = v2::encode::load_w(v2::scratch1, 31, UML_V2_SLOT_FLAGS);
    for (const auto& item : cases) {
        const std::array<std::uint32_t, 1> words{item.word};
        v2::UnitBuilder unit{unit_pc, 1};
        v2::lower_unit(unit, words);
        if (!unit.ok())
            std::fprintf(stderr, "not placed: %s\n", item.what);
        require(unit.ok());
        if (unit.uses_vectors() != (item.bit >= 0) || unit.uses_fp_environment() != (item.bit == 1))
            std::fprintf(stderr, "needs of %s: vectors %d environment %d\n", item.what,
                unit.uses_vectors(), unit.uses_fp_environment());
        require(unit.uses_vectors() == (item.bit >= 0));
        require(unit.uses_fp_environment() == (item.bit == 1));
        const auto code = unit.words();
        if (item.bit < 0) {
            require(code[2] != test_word);
            continue;
        }
        if (code[2] != test_word ||
            code[3] != v2::encode::test_bit_zero_w(v2::scratch1, static_cast<unsigned>(item.bit)))
            std::fprintf(stderr, "no entry test: %s\n", item.what);
        require(code[2] == test_word);
        require(
            code[3] == v2::encode::test_bit_zero_w(v2::scratch1, static_cast<unsigned>(item.bit)));
    }
}

/* Every word v2 lowers is placed: the pre-scan that keeps the words of the
 * entry's test covers each SIMD&FP word whose lowering holds the vectors, so a
 * unit is never refused for lacking them. A sweep of the classes that hold
 * them (data processing, loads and stores, the FPCR and FPSR moves) over
 * random words, with the unit that holds the vectors carrying the test. */
void every_word_v2_lowers_is_placed_with_the_test_it_needs() {
    std::uint64_t seed = 0x2545'f491'4f6c'dd1dULL;
    const auto next = [&seed] {
        seed ^= seed << 13;
        seed ^= seed >> 7;
        seed ^= seed << 17;
        return static_cast<std::uint32_t>(seed >> 16);
    };
    const auto test_word = v2::encode::load_w(v2::scratch1, 31, UML_V2_SLOT_FLAGS);
    v2::UnitBuilder unit;
    std::size_t placed = 0;
    std::size_t with_test = 0;
    for (unsigned count = 0; count < 1'500'000; ++count) {
        const auto random = next();
        std::uint32_t word = random;
        switch (count % 3) {
        case 0:
            word |= 0x0e00'0000U;
            break;
        case 1:
            word = (word | 0x0c00'0000U) & ~0x0200'0000U;
            break;
        default:
            word = 0xd51b'4400U | ((random & 1U) << 21U) | (random & 0x3fU);
            break;
        }
        const std::array<std::uint32_t, 1> words{word};
        if (v2::unit_length(words) != 1)
            continue;
        unit.reset(unit_pc, 1);
        v2::lower_unit(unit, words);
        if (!unit.ok()) {
            std::fprintf(stderr, "lowered but not placed: %08x\n", word);
            require(unit.ok());
        }
        ++placed;
        if (unit.uses_vectors()) {
            require(unit.words()[2] == test_word);
            ++with_test;
        }
    }
    require(placed > 100'000 && with_test > 100'000);
}

/* The builder: a unit that holds the vectors without the words for their test
 * is not placed (nothing could test it), the words a unit that holds none keeps
 * stay NOPs, and the words are reserved once, right after the charge. */
void a_unit_that_holds_the_vectors_needs_the_words_for_the_test() {
    v2::UnitBuilder lacking{unit_pc, 1};
    lacking.note_vectors();
    lacking.emit(v2::encode::nop);
    lacking.finish();
    require(!lacking.ok());

    v2::UnitBuilder spare{unit_pc, 1};
    spare.reserve_entry_test();
    spare.emit(v2::encode::nop);
    spare.finish();
    require(
        spare.ok() && spare.words()[2] == v2::encode::nop && spare.words()[3] == v2::encode::nop);

    v2::UnitBuilder late{unit_pc, 1};
    late.emit(v2::encode::nop);
    late.reserve_entry_test();
    require(!late.ok());

    v2::UnitBuilder twice{unit_pc, 1};
    twice.reserve_entry_test();
    twice.reserve_entry_test();
    require(!twice.ok());
}

/* An exit names an instruction of its unit: the refund is the words after it
 * (and it too when it does not retire), so an exit past the unit's last word is
 * one the builder cannot make right. It fails the builder, whichever way the
 * exit leaves, rather than emit a refund of a negative count. */
void an_exit_past_the_end_of_its_unit_fails_the_builder() {
    using v2::ExitKind;
    constexpr std::uint32_t length = 4;
    constexpr std::uint64_t target = unit_pc + 0x100;
    /* The exits that retire their word: the last word is the last they can
	 * name. */
    for (const auto kind : {ExitKind::conditional, ExitKind::end, ExitKind::system_call,
             ExitKind::breakpoint, ExitKind::semantic, ExitKind::code_changed}) {
        for (const std::uint32_t index : {length - 1U, length, length + 1U, 1000U}) {
            const bool valid = index < length;
            v2::UnitBuilder direct{unit_pc, length};
            direct.exit(kind, index, target);
            require(direct.ok() == valid);
            v2::UnitBuilder through_register{unit_pc, length};
            through_register.exit_register(kind, index);
            require(through_register.ok() == valid);
            if (kind == ExitKind::conditional || kind == ExitKind::end) {
                v2::UnitBuilder linked{unit_pc, length};
                linked.link_exit(kind, index, target);
                require(linked.ok() == valid);
                v2::UnitBuilder indirect{unit_pc, length};
                indirect.exit_indirect(kind, index, 1);
                require(indirect.ok() == valid);
            }
        }
    }
    /* The exits that do not: one past the last word retires and refunds
	 * nothing, and the next is out of the unit. */
    for (const auto kind :
        {ExitKind::fault, ExitKind::illegal, ExitKind::deferred_exclusive, ExitKind::back_edge}) {
        for (const std::uint32_t index : {length - 1U, length, length + 1U, 1000U}) {
            const bool valid = index <= length;
            v2::UnitBuilder direct{unit_pc, length};
            direct.exit(kind, index, target);
            require(direct.ok() == valid);
        }
    }
}

int main() {
    require(jit_available() == 1);
    a_unit_that_holds_simd_or_fp_words_tests_the_dispatch_flags_at_its_entry();
    a_unit_that_holds_the_vectors_needs_the_words_for_the_test();
    an_exit_past_the_end_of_its_unit_fails_the_builder();
    every_word_v2_lowers_is_placed_with_the_test_it_needs();
    these_words_are_lowered();
    these_words_are_left_to_the_legacy_backend();
    a_unit_ends_at_a_branch_and_before_a_word_that_is_not_lowered();
    a_unit_goes_on_past_conditional_branches_up_to_the_sixth();
    a_unit_pays_for_one_alignment_test_through_sp();
    the_densest_units_fit_every_bound_the_straddle_stores_them_in();
    a_straddle_is_lowered_only_for_the_plan_of_its_own_unit();
    each_straddle_span_has_an_entry_of_the_thunk_of_its_own();
    a_straddle_member_is_no_stub_for_the_room_finish_needs();
    adjacent_accesses_through_one_base_share_a_probe();
    an_ordered_atomic_or_block_access_is_never_a_member_of_a_run();
    a_unit_reports_the_room_that_finish_needs();
    a_builder_out_of_room_is_exhausted_and_a_refusal_is_not();
    an_exclusive_run_is_a_unit_of_its_own();
    exclusive_integer_words_stay_inside_the_native_interval();
    exclusive_compare_can_reuse_the_load_destination_for_status();
    a_branch_into_the_exclusive_interval_declines_fusion();
    exclusive_units_decline_non_register_work_and_reserved_middles();
    a_run_with_a_side_exit_rolls_back_through_a_clrex();
    register_31_is_the_zero_register_or_the_stack_pointer_by_form();
    the_guest_registers_of_the_frame_are_read_and_written_in_place();
    a_conditional_compare_immediate_is_no_register();
    register_conditional_compare_reads_both_produced_operands();
    the_link_register_is_written_after_the_target_is_read();
    conditional_branches_leave_by_the_exit_their_condition_picks();
    an_unlinked_unit_leaves_as_a_linked_one_does_with_nothing_to_patch();
    pc_relative_words_and_branch_targets_are_computed_at_the_unit();
    a_far_direct_target_adds_no_displacement_of_its_own();
    the_callers_callee_saved_vector_registers_survive_a_unit_with_vectors();
    the_thread_register_and_the_constant_registers_are_read_in_place();
    an_isb_leaves_at_the_next_instruction_when_the_code_changed();
    return 0;
}
