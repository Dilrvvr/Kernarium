// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * The v2 backend's floating-point and Advanced SIMD words: the same guest
 * programs run by an executor with the v2 backend and by one with the legacy
 * backend, which must leave the same registers, vectors, FPCR, FPSR, event
 * and retired count, cold and again from the cache. Each row also states
 * that v2 lowered and ran the words, so that a program the legacy backend ran
 * for both would not pass.
 */
#include "arm64_jit_sme_test_support.hpp"
#include "arm64_jit_v2_exit_test_support.hpp"
#include "arm64_jit_gadget_reference.hpp"

#include "cpu/arm64/floating_controls.hpp"
#include "cpu/arm64/jit/jit_semantic_memory.hpp"
#include "cpu/arm64/jit/v2/v2_compiler.hpp"
#include "cpu/arm64/jit/v2/v2_fp.hpp"
#include "cpu/engine_factory.hpp"

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstring>
#include <functional>
#include <optional>
#include <span>

using namespace uml::emulator::tests;

namespace {

using namespace v2_rows;
namespace v2 = uml::cpu::arm64::jit::v2;

void cross_domain_producers_feed_their_successors() {
    const std::vector<std::uint32_t> words{
        0xd280'00a5U, // movz x5, #5
        0x9e67'00a5U, // fmov d5, x5
        0x9e66'00a6U, // fmov x6, d5
        0x9e62'00c6U, // scvtf d6, x6
        0x9e78'00c7U, // fcvtzs x7, d6
        svc,
    };
    const bool afp = arm64::implements_afp(uml::cpu::host_capabilities());
    for (const std::uint32_t fpcr : {0U, afp ? 4U : 0U}) {
        auto cpu = fp_state(fpcr);
        cpu.vectors[6].bytes.fill(std::byte{0x5a});
        auto expected = cpu.vectors[6].bytes;
        if (fpcr == 0U)
            expected.fill(std::byte{0});
        const auto converted = std::bit_cast<std::uint64_t>(5.0);
        std::memcpy(expected.data(), &converted, sizeof(converted));
        Machine machine{next_generation++, words};
        auto executor = make_executor();
        const auto result = run(executor, machine, cpu);
        require_v2_ran(result, words.size());
        require(result.event == Event::system_call && result.executed == words.size());
        require(result.cpu.registers[6] == 5 && result.cpu.registers[7] == 5 &&
                result.cpu.vectors[6].bytes == expected,
            "cross-domain chain lost a producer result or the NEP merge");
        if (!afp)
            break;
    }
}

void streaming_bitmask_immediates_reject_every_reserved_field() {
    const auto host = jit_sme::injected_sme_host();
    const uml::cpu::HostCapabilitiesScope scope{host};
    for (const auto form : {0x0500'0000U, 0x0540'0000U, 0x0580'0000U, 0x05c0'0000U}) {
        for (unsigned field = 0; field < 0x2000U; ++field) {
            const unsigned imms = field & 63U;
            const bool reserved = (field & 0x1000U) != 0U ? imms == 63U : std::popcount(imms) >= 5;
            const auto word = form | (field << 5U) | (field % 31U);
            for (const auto mode : {arm64::svcr_sm, arm64::svcr_mask}) {
                const std::array guest{word};
                v2::UnitBuilder unit{code_base, guest.size()};
                v2::lower_unit(unit, guest, mode);
                require(unit.ok());
                const bool illegal = v2_exit_test::exits_illegal(unit);
                const auto native = std::ranges::count(unit.words(), word);
                if (illegal != reserved || native != (reserved ? 0 : 1)) {
                    std::fprintf(stderr, "%08x SVCR=%u: %s\n", word, static_cast<unsigned>(mode),
                        reserved ? "lowered a reserved bitmask" : "failed to emit a valid bitmask");
                    require(false);
                }
            }
        }
    }
}

void wrapped_vector_tables_read_aliased_inputs_before_committing() {
    constexpr unsigned table = 31;
    constexpr unsigned indices = 0;
    for (const bool extend : {false, true}) {
        for (unsigned count = 1; count <= 4; ++count) {
            for (const unsigned destination : {0U, 31U}) {
                auto cpu = fp_state(0);
                for (unsigned reg = 0; reg < cpu.vectors.size(); ++reg)
                    for (unsigned lane = 0; lane < 16; ++lane)
                        cpu.vectors[reg].bytes[lane] =
                            static_cast<std::byte>((reg * 7U + lane * 3U) & 255U);
                for (unsigned lane = 0; lane < 16; ++lane)
                    cpu.vectors[indices].bytes[lane] =
                        static_cast<std::byte>((lane * 29U) % (16U * count + 13U));
                auto expected = cpu.vectors;
                for (unsigned lane = 0; lane < 16; ++lane) {
                    const auto offset = std::to_integer<unsigned>(cpu.vectors[indices].bytes[lane]);
                    if (offset < 16U * count)
                        expected[destination].bytes[lane] =
                            cpu.vectors[(table + offset / 16U) & 31U].bytes[offset % 16U];
                    else if (!extend)
                        expected[destination].bytes[lane] = std::byte{0};
                }
                const auto instruction = 0x4e00'0000U | (indices << 16U) | ((count - 1U) << 13U) |
                    (extend ? 0x1000U : 0U) | (table << 5U) | destination;
                Machine machine{next_generation++, {instruction, svc}};
                auto executor = make_executor();
                const auto result = run(executor, machine, cpu);
                require_v2_ran(result, 2);
                require(result.event == Event::system_call && result.executed == 2);
                for (unsigned reg = 0; reg < expected.size(); ++reg)
                    require(result.cpu.vectors[reg].bytes == expected[reg].bytes);
            }
        }
    }
}

void narrowing_an_aliased_vector_preserves_only_the_defined_half() {
    for (const unsigned reg : {0U, 31U}) {
        for (const bool upper : {false, true}) {
            auto cpu = fp_state(0);
            for (unsigned lane = 0; lane < 16; ++lane)
                cpu.vectors[reg].bytes[lane] = static_cast<std::byte>(lane * 11U + 17U);
            auto expected = cpu.vectors;
            if (!upper)
                expected[reg].bytes.fill(std::byte{0});
            for (unsigned lane = 0; lane < 8; ++lane)
                expected[reg].bytes[(upper ? 8U : 0U) + lane] = cpu.vectors[reg].bytes[2U * lane];
            const auto instruction = 0x0e21'2800U | (upper ? 0x4000'0000U : 0U) | (reg << 5U) | reg;
            Machine machine{next_generation++, {instruction, svc}};
            auto executor = make_executor();
            const auto result = run(executor, machine, cpu);
            require_v2_ran(result, 2);
            require(result.event == Event::system_call && result.executed == 2);
            for (unsigned other = 0; other < expected.size(); ++other)
                require(result.cpu.vectors[other].bytes == expected[other].bytes);
        }
    }
}

void vector_lane_operations_read_the_original_aliased_vector() {
    using Lanes = std::array<std::uint32_t, 4>;
    constexpr Lanes input{0x1020'3080U, 0x8070'6040U, 0x7654'3201U, 0xfedc'ba98U};
    struct Case {
        std::uint32_t word;
        Lanes expected;
    };
    constexpr std::array cases{
        Case{0x4e04'0400U, {input[0], input[0], input[0], input[0]}}, // DUP .4s
        Case{0x6e08'4400U, {input[2], input[3], input[2], input[3]}}, // INS d[0], d[1]
        Case{
            0x4f38'1400U, {0x1030'50b0U, 0x7ff0'd0a0U, 0x76ca'8633U, 0xfedb'9752U}}, // SSRA .4s, #8
        Case{0x4f18'8400U, {input[0], input[1], 0x7060'2030U, 0xdcba'5432U}}, // SHRN2 .8h, #8
        Case{0x4f0c'a400U,
            {0x0320'0010U, 0x0760'0540U, 0xfba0'f980U, 0xffe0'fdc0U}}, // SSHLL2 .8h, #4
    };
    for (const unsigned reg : {0U, 31U}) {
        for (const auto& entry : cases) {
            auto cpu = fp_state(0);
            cpu.vectors[reg].bytes = std::bit_cast<decltype(cpu.vectors[reg].bytes)>(input);
            auto expected = cpu.vectors;
            expected[reg].bytes = std::bit_cast<decltype(cpu.vectors[reg].bytes)>(entry.expected);
            const auto word = entry.word | (reg << 5U) | reg;
            Machine machine{next_generation++, {word, svc}};
            auto executor = make_executor();
            const auto result = run(executor, machine, cpu);
            require_v2_ran(result, 2);
            require(result.event == Event::system_call && result.executed == 2);
            for (unsigned other = 0; other < expected.size(); ++other) {
                if (result.cpu.vectors[other].bytes != expected[other].bytes)
                    std::fprintf(stderr, "%08x changed vector %u incorrectly\n", word, other);
                require(result.cpu.vectors[other].bytes == expected[other].bytes);
            }
        }
    }
}

void zero_compares_emit_the_canonical_rm() {
    auto host = jit_sme::injected_sme_host();
    host.fp16 = true;
    const uml::cpu::HostCapabilitiesScope scope{host};
    const auto check = [](std::span<const std::uint32_t> native, std::uint32_t canonical) {
        constexpr auto rn = 31U << 5;
        constexpr auto rm = 31U << 16;
        unsigned compares = 0;
        for (const auto word : native) {
            if ((word & ~(rn | rm)) != (canonical & ~rn))
                continue;
            require((word & rm) == 0U);
            ++compares;
        }
        require(compares == 1U);
    };
    for (const auto mode : {std::uint8_t{0}, arm64::svcr_sm}) {
        for (const auto type : {0U, 1U, 3U}) {
            for (const auto signal : {0U, 16U}) {
                const auto canonical = 0x1e20'23e8U | type << 22 | signal;
                const std::array words{canonical | (13U << 16)};

                v2::UnitBuilder unit{code_base, 1};
                v2::lower_unit(unit, words, mode);
                require(unit.ok());
                check(unit.words(), canonical);
            }
        }
    }
}

/* The program of every class v2 lowers: scalar and vector floating point,
 * conversions, compares, the integer SIMD arithmetic, shifts, permutes and
 * moves, and the cryptographic words, with registers of the whole file. */
const std::vector<std::uint32_t>& every_class() {
    static const std::vector<std::uint32_t> words = [] {
        std::vector<std::uint32_t> list{
            0x1e62'2820, // fadd d0, d1, d2
            0x1e25'3883, // fsub s3, s4, s5
            0x1e68'08e6, // fmul d6, d7, d8
            0x1e6b'1949, // fdiv d9, d10, d11
            0x1f4e'3dac, // fmadd d12, d13, d14, d15
            0x1f32'ce30, // fnmsub s16, s17, s18, s19
            0x1e61'c2b4, // fsqrt d20, d21
            0x1e60'c2f6, // fabs d22, d23
            0x1e21'4338, // fneg s24, s25
            0x1e7c'4b7a, // fmax d26, d27, d28
            0x1e3f'7bdd, // fminnm s29, s30, s31
            0x1e64'4020, // frintn d0, d1
            0x1e27'4062, // frintx s2, s3
            0x1e62'40a4, // fcvt s4, d5
            0x1e22'c0e6, // fcvt d6, s7
            0x1e23'c128, // fcvt h8, s9
            0x1e6e'100a, // fmov d10, #1.0
            0x1e20'418b, // fmov s11, s12
            0x1e61'2000, // fcmp d0, d1
            0x1e23'2050, // fcmpe s2, s3
            0x1e65'0484, // fccmp d4, d5, #4, eq
            0x1e68'bce6, // fcsel d6, d7, d8, lt
            0x1e38'0020, // fcvtzs w0, s1
            0x9e79'0041, // fcvtzu x1, d2
            0x9e60'0062, // fcvtns x2, d3
            0x1e22'0064, // scvtf s4, w3
            0x9e63'0085, // ucvtf d5, x4
            0x5ee1'b8e6, // fcvtzs d6, d7
            0x9e66'0105, // fmov x5, d8
            0x9e67'00c9, // fmov d9, x6
            0x1e26'0147, // fmov w7, s10
            0x1e27'010b, // fmov s11, w8
            0x9e58'e189, // fcvtzs x9, d12, #8
            0x9e42'c14d, // scvtf d13, x10, #16
            0x4e22'd420, // fadd v0.4s, v1.4s, v2.4s
            0x6e65'dc83, // fmul v3.2d, v4.2d, v5.2d
            0x4e28'cce6, // fmla v6.4s, v7.4s, v8.4s
            0x4f8b'1949, // fmla v9.4s, v10.4s, v11.s[2]
            0x6e2e'd5ac, // faddp v12.4s, v13.4s, v14.4s
            0x7e70'da0f, // faddp d15, v16.2d
            0x6e30'fa51, // fmaxv s17, v18.4s
            0x4e35'e693, // fcmeq v19.4s, v20.4s, v21.4s
            0x4ee0'caf6, // fcmgt v22.2d, v23.2d, #0.0
            0x4ea1'db38, // frecpe v24.4s, v25.4s
            0x6ea1'db7a, // frsqrte v26.4s, v27.4s
            0x4ea1'bb7a, // fcvtzs v26.4s, v27.4s
            0x4e61'dbbc, // scvtf v28.2d, v29.2d
            0x0e61'6bfe, // fcvtn v30.2s, v31.2d
            0x0e61'7820, // fcvtl v0.2d, v1.2s
            0x4e21'8862, // frintn v2.4s, v3.4s
            0x4ee0'f8a4, // fabs v4.2d, v5.2d
            0x4e22'8420, // add v0.16b, v1.16b, v2.16b
            0x6e65'8483, // sub v3.8h, v4.8h, v5.8h
            0x4ea6'9ca4, // mul v4.4s, v5.4s, v6.4s
            0x4e29'1d07, // and v7.16b, v8.16b, v9.16b
            0x4eac'1d6a, // orr v10.16b, v11.16b, v12.16b
            0x6e2f'1dcd, // eor v13.16b, v14.16b, v15.16b
            0x4e72'1e30, // bic v16.16b, v17.16b, v18.16b
            0x6e75'1e93, // bsl v19.16b, v20.16b, v21.16b
            0x6eb8'8ef6, // cmeq v22.4s, v23.4s, v24.4s
            0x4e60'8b59, // cmgt v25.8h, v26.8h, #0
            0x6e3d'379b, // cmhi v27.16b, v28.16b, v29.16b
            0x4f23'57fe, // shl v30.4s, v31.4s, #3
            0x6f79'0420, // ushr v0.2d, v1.2d, #7
            0x4f3b'0462, // sshr v2.4s, v3.4s, #5
            0x6f29'54a4, // sli v4.4s, v5.4s, #9
            0x6f1e'14e6, // usra v6.8h, v7.8h, #2
            0x0f0c'8528, // shrn v8.8b, v9.8h, #4
            0x4eac'0d6a, // sqadd v10.4s, v11.4s, v12.4s
            0x7e2f'0dcd, // uqadd b13, b14, b15
            0x6eb2'b630, // sqrdmulh v16.4s, v17.4s, v18.4s
            0x4e31'ba93, // addv b19, v20.16b
            0x6e30'3ad5, // uaddlv h21, v22.16b
            0x4ea0'bb17, // abs v23.4s, v24.4s
            0x6ee0'bb59, // neg v25.2d, v26.2d
            0x4e20'5b9b, // cnt v27.16b, v28.16b
            0x4ea0'0bdd, // rev64 v29.4s, v30.4s
            0x0e21'281f, // xtn v31.8b, v0.8h
            0x2f10'a441, // uxtl v1.4s, v2.4h
            0x0ea5'0083, // saddl v3.2d, v4.2s, v5.2s
            0x2ea8'c0e6, // umull v6.2d, v7.2s, v8.2s
            0x4eab'9549, // mla v9.4s, v10.4s, v11.4s
            0x4e8e'39ac, // zip1 v12.4s, v13.4s, v14.4s
            0x4e51'5a0f, // uzp2 v15.8h, v16.8h, v17.8h
            0x4e14'2a72, // trn1 v18.16b, v19.16b, v20.16b
            0x6e17'2ad5, // ext v21.16b, v22.16b, v23.16b, #5
            0x4e1b'2338, // tbl v24.16b, {v25.16b, v26.16b}, v27.16b
            0x4e04'0c3c, // dup v28.4s, w1
            0x4e0e'07dd, // dup v29.8h, v30.h[3]
            0x4e0c'1c5f, // ins v31.s[1], w2
            0x6e18'0420, // ins v0.d[1], v1.d[0]
            0x0e07'3c43, // umov w3, v2.b[3]
            0x4e0a'2c64, // smov x4, v3.h[2]
            0x4f07'07e4, // movi v4.4s, #0xff
            0x6f03'07e5, // mvni v5.4s, #0x7f
            0x6f03'f606, // fmov v6.2d, #1.0
            0x6e60'5907, // rbit v7.16b, v8.16b
            0x4ea0'4949, // cls v9.4s, v10.4s
            0x6ea0'498b, // clz v11.4s, v12.4s
            0x0f20'a5cd, // sxtl v13.2d, v14.2s
            0x0ef1'e20f, // pmull v15.1q, v16.1d, v17.1d
            0x4e28'4a72, // aese v18.16b, v19.16b
            0x5e16'42b4, // sha256h q20, q21, v22.4s
            0x5e19'0317, // sha1c q23, s24, v25.4s
        };
        list.push_back(svc);
        return list;
    }();
    return words;
}

void every_class_matches_the_legacy_backend_under_each_fp_environment() {
    const auto& words = every_class();
    constexpr std::uint32_t flush = 1U << 24;
    constexpr std::uint32_t default_nan = 1U << 25;
    const std::uint32_t environments[]{
        0,
        flush,
        1U << 22, /* round towards plus infinity */
        3U << 22, /* round towards zero */
        flush | default_nan,
        1U << 26, /* the alternative half precision */
    };
    for (const auto fpcr : environments) {
        const auto initial = fp_state(fpcr, 0x80U);
        const auto runs = compare_twice(words, initial);
        const auto& result = runs.v2_cold;
        require(result.event == Event::system_call);
        require(result.executed == words.size());
        require_v2_ran_warm(runs, words.size());
        /* The program computed: the vector file changed, and the
		 * cumulative status kept the bits it had and gained others. */
        require(std::memcmp(result.cpu.vectors.data(), initial.vectors.data(),
                    sizeof(initial.vectors)) != 0);
        require((result.cpu.fpsr & 0x80U) != 0);
        require((result.cpu.fpsr & 0x10U) != 0);
        require(result.cpu.fpcr == fpcr);
    }
}

/* The words that name a general register, in every guest-map class: pinned
 * registers, the frame's x18 and x23-x29, and the zero register (never SP). */
void general_registers_of_the_words_follow_the_guest_map() {
    const std::vector<std::uint32_t> words{
        0x9e66'0032, // fmov x18, d1
        0x9e67'02e2, // fmov d2, x23
        0x0e0c'3c3c, // umov w28, v1.s[1]
        0x4e04'0fa0, // dup v0.4s, w29
        0x9e62'0301, // scvtf d1, x24
        0x9e78'0079, // fcvtzs x25, d3
        0x9eae'0052, // fmov x18, v2.d[1]
        0x4e18'1f43, // ins v3.d[1], x26
        0x9e67'03e0, // fmov d0, xzr
        0x9e66'001f, // fmov xzr, d0
        0x9e62'03e0, // scvtf d0, xzr
        0x4e08'0fe0, // dup v0.2d, xzr
        0x9e78'001f, // fcvtzs xzr, d0
        0x0e0c'3c1f, // umov wzr, v0.s[1]
        svc,
    };
    auto cpu = fp_state(0);
    cpu.registers[18] = 0x1818'1818'1818'1818ULL;
    cpu.registers[23] = 0x2323'2323'2323'2323ULL;
    cpu.registers[24] = 12345;
    cpu.registers[25] = 0x2525'2525'2525'2525ULL;
    cpu.registers[26] = 0x2626'2626'2626'2626ULL;
    cpu.registers[28] = 0x2828'2828'2828'2828ULL;
    cpu.registers[29] = 0x2929'2929'2929'2929ULL;
    cpu.sp = data_base + 0x800;
    std::uint64_t v1_low = 0;
    std::memcpy(&v1_low, cpu.vectors[1].bytes.data(), sizeof(v1_low));
    std::uint64_t v1_word1 = 0;
    std::memcpy(&v1_word1, cpu.vectors[1].bytes.data() + 4, 4);
    const auto runs = compare_twice(words, cpu);
    const auto& result = runs.v2_cold;
    require(result.event == Event::system_call);
    require_v2_ran_warm(runs, words.size());
    /* The frame's registers were read and written as the words say. */
    std::uint64_t v2_low = 0;
    std::memcpy(&v2_low, result.cpu.vectors[2].bytes.data(), sizeof(v2_low));
    require(v2_low == cpu.registers[23]);
    require(result.cpu.registers[28] == v1_word1);
    /* fmov x18, v2.d[1] came after fmov d2, x23, which cleared it. */
    require(result.cpu.registers[18] == 0);
    std::uint64_t v3_high = 0;
    std::memcpy(&v3_high, result.cpu.vectors[3].bytes.data() + 8, sizeof(v3_high));
    require(v3_high == cpu.registers[26]);
    /* d3 is 3.75, converted towards zero. */
    require(result.cpu.registers[25] == 3);
    /* The zero register is no stack pointer. */
    for (const auto byte : result.cpu.vectors[0].bytes)
        require(byte == std::byte{0});
    require(result.cpu.sp == cpu.sp);
    require(result.cpu.registers[24] == cpu.registers[24]);
    (void)v1_low;
}

/* A guest that enables an exception trap runs one instruction per dispatch,
 * and v2 runs each as a unit of its own, with no cache entry (the system call
 * included). */
void an_enabled_floating_point_trap_runs_each_word_as_a_unit_of_its_own() {
    const std::vector<std::uint32_t> words{
        0x1e62'2820, // fadd d0, d1, d2
        0x1e62'0820, // fmul d0, d1, d2
        svc,
    };
    /* Invalid operation trapped (bit 8). */
    const auto cpu = fp_state(1U << 8);
    const auto runs = compare_twice(words, cpu);
    for (const auto* result : {&runs.v2_cold, &runs.v2_warm}) {
        require(result->event == Event::system_call);
        require(result->v2_counts.single_units == 3);
        require(result->v2_counts.dispatches == 3);
        /* Nothing was compiled into the cache or run from it. */
        require(result->v2_counts.units == 0);
        require(result->v2_counts.guest_instructions == 0);
    }
}

[[nodiscard]] std::uint64_t bits_of(double value) {
    return std::bit_cast<std::uint64_t>(value);
}

void put_low(arm64::CpuState& cpu, unsigned index, std::uint64_t value) {
    std::memset(cpu.vectors[index].bytes.data(), 0, cpu.vectors[index].bytes.size());
    std::memcpy(cpu.vectors[index].bytes.data(), &value, sizeof(value));
}

void put_words(arm64::CpuState& cpu, unsigned index, const std::array<std::uint32_t, 4>& value) {
    std::memcpy(cpu.vectors[index].bytes.data(), value.data(), sizeof(value));
}

/* A floating-point word with an exception enabled either traps or commits
 * its result and the flags it raised, as the legacy backend does: the event,
 * the syndrome, the registers, the vectors and the FPSR that results. A trap
 * commits nothing but the flags. */
void a_trapped_or_committed_word_leaves_what_the_legacy_backend_leaves() {
    struct Case final {
        const char* name;
        std::uint32_t word;
        std::uint32_t fpcr;
        bool traps;
        std::function<void(arm64::CpuState&)> setup;
    };
    constexpr std::uint32_t ioe = 1U << 8;
    constexpr std::uint32_t dze = 1U << 9;
    constexpr std::uint32_t ofe = 1U << 10;
    constexpr std::uint32_t ufe = 1U << 11;
    constexpr std::uint32_t ixe = 1U << 12;
    constexpr std::uint32_t ide = 1U << 15;
    constexpr std::uint32_t flush_to_zero = 1U << 24;
    const std::uint64_t signaling = 0x7ff0'0000'0000'0001ULL;
    const std::vector<Case> cases{
        {"fadd of a signaling NaN", 0x1e62'2820, ioe, true,
            [&](auto& cpu) {
                put_low(cpu, 1, signaling);
                put_low(cpu, 2, bits_of(1.0));
            }},
        {"fadd that is exact", 0x1e62'2820, ioe | dze | ofe, false,
            [&](auto& cpu) {
                put_low(cpu, 1, bits_of(1.5));
                put_low(cpu, 2, bits_of(2.5));
            }},
        {"fadd that is inexact, inexact trapped", 0x1e62'2820, ixe, true,
            [&](auto& cpu) {
                put_low(cpu, 1, bits_of(1.0));
                put_low(cpu, 2, bits_of(1e-30));
            }},
        {"fadd that is inexact, invalid trapped", 0x1e62'2820, ioe, false,
            [&](auto& cpu) {
                put_low(cpu, 1, bits_of(1.0));
                put_low(cpu, 2, bits_of(1e-30));
            }},
        {"fdiv by zero, divide trapped", 0x1e62'1820, dze, true,
            [&](auto& cpu) {
                put_low(cpu, 1, bits_of(1.0));
                put_low(cpu, 2, bits_of(0.0));
            }},
        {"fdiv by zero, invalid trapped", 0x1e62'1820, ioe, false,
            [&](auto& cpu) {
                put_low(cpu, 1, bits_of(1.0));
                put_low(cpu, 2, bits_of(0.0));
            }},
        {"fmul that overflows, overflow trapped", 0x1e62'0820, ofe, true,
            [&](auto& cpu) {
                put_low(cpu, 1, bits_of(1e300));
                put_low(cpu, 2, bits_of(1e300));
            }},
        {"fmul that underflows, underflow trapped", 0x1e62'0820, ufe, true,
            [&](auto& cpu) {
                put_low(cpu, 1, bits_of(1e-200));
                put_low(cpu, 2, bits_of(1e-200));
            }},
        {"fmul that underflows, underflow untrapped", 0x1e62'0820, ioe | dze | ofe, false,
            [&](auto& cpu) {
                put_low(cpu, 1, bits_of(1e-200));
                put_low(cpu, 2, bits_of(1e-200));
            }},
        {"fadd of a denormal input, input denormal trapped", 0x1e62'2820, ide | flush_to_zero, true,
            [&](auto& cpu) {
                put_low(cpu, 1, 1ULL);
                put_low(cpu, 2, bits_of(1.0));
            }},
        {"fadd of a denormal input, input denormal untrapped", 0x1e62'2820, ioe | flush_to_zero,
            false,
            [&](auto& cpu) {
                put_low(cpu, 1, 1ULL);
                put_low(cpu, 2, bits_of(1.0));
            }},
        {"fsqrt of a negative", 0x1e61'c020, ioe, true,
            [&](auto& cpu) { put_low(cpu, 1, bits_of(-1.0)); }},
        {"fcvtzs of a NaN", 0x1e38'0020, ioe, true,
            [&](auto& cpu) { put_low(cpu, 1, 0x7fc0'0000ULL); }},
        {"fadd of four lanes with a signaling NaN", 0x4e22'd420, ioe, true,
            [&](auto& cpu) {
                put_words(cpu, 1, {0x3f800000U, 0x7f800001U, 0x3f800000U, 0x3f800000U});
                put_words(cpu, 2, {0x3f800000U, 0x3f800000U, 0x3f800000U, 0x3f800000U});
            }},
        {"fadd of four lanes that are inexact", 0x4e22'd420, ioe, false,
            [&](auto& cpu) {
                put_words(cpu, 1, {0x3f800000U, 0x3f800000U, 0x3f800000U, 0x3f800000U});
                put_words(cpu, 2, {0x0d800000U, 0x0d800000U, 0x0d800000U, 0x0d800000U});
            }},
    };
    bool trapped = false;
    bool committed = false;
    for (const auto& item : cases) {
        std::fprintf(stderr, "  %s\n", item.name);
        auto cpu = fp_state(item.fpcr, 0x0800'0000U);
        item.setup(cpu);
        const std::vector<std::uint32_t> words{item.word, svc};
        const auto runs = compare_twice(words, cpu);
        for (const auto* result : {&runs.v2_cold, &runs.v2_warm}) {
            /* The word, and the system call behind it unless it trapped. */
            require(result->v2_counts.single_units == (item.traps ? 1U : 2U));
            require(result->v2_counts.units == 0);
            /* A trap retires nothing, though its unit ran; a commit
			 * retires the word and the system call behind it. */
            require(result->v2_counts.retired == (item.traps ? 0U : 2U));
            if (item.traps) {
                require(result->event == Event::floating_point_trap);
                require(result->cpu.pc == code_base);
                require(result->executed == 0);
                /* The trap committed no result. */
                require(std::memcmp(result->cpu.vectors[0].bytes.data(),
                            cpu.vectors[0].bytes.data(), 16) == 0);
                require(result->cpu.registers[0] == cpu.registers[0]);
            } else {
                require(result->event == Event::system_call);
            }
        }
        trapped = trapped || item.traps;
        committed = committed || !item.traps;
    }
    require(trapped && committed);
}

/* A word with a memory access runs alone too, with no transaction, as the
 * legacy backend runs it: the accesses fill the TLB and publish their stores
 * as a unit's do. */
void a_word_with_a_memory_access_under_a_trap_runs_as_a_unit_of_its_own() {
    const std::vector<std::uint32_t> words{
        0xf94000e5, // ldr x5, [x7]
        0xfd00'0100, // str d0, [x8]
        0x3dc0'00e1, // ldr q1, [x7]
        0x1e62'2820, // fadd d0, d1, d2
        svc,
    };
    auto cpu = fp_state(1U << 8);
    cpu.registers[7] = data_base + 0x40;
    cpu.registers[8] = data_base + 0x80;
    const auto runs = compare_twice(words, cpu);
    for (const auto* result : {&runs.v2_cold, &runs.v2_warm}) {
        require(result->event == Event::system_call);
        require(result->v2_counts.single_units == 5);
        require(result->v2_counts.units == 0);
    }
    require(runs.v2_cold.v2_counts.refills >= 1);
    /* The store of d0 reached the memory. */
    require(runs.v2_cold.data != Machine{next_generation++, words}.data());
}

/* A reservation a load-exclusive opened ages by the guest's dispatches: the
 * unit a trapped word runs as is one of them, and it ages the reservation
 * once, as the legacy backend's single instruction does. A store-exclusive
 * that follows more of them than the bound allows fails on both. */
void a_trapped_word_ages_a_held_reservation_once() {
    bool held = false;
    bool lost = false;
    for (unsigned count = 0; count <= 6; ++count) {
        std::vector<std::uint32_t> words{0xc85f'7c25}; // ldxr x5, [x1]
        for (unsigned index = 0; index < count; ++index)
            words.push_back(0x1e62'2820); // fadd d0, d1, d2
        words.push_back(0xc806'7c27); // stxr w6, x7, [x1]
        words.push_back(svc);
        auto cpu = fp_state(1U << 8);
        cpu.registers[6] = 0x55;
        Machine machine{next_generation++, words};
        auto executor = make_executor();
        const auto result = run(executor, machine, cpu);
        require(result.event == Event::system_call);
        /* Every word of the program ran alone. */
        require(result.v2_counts.single_units >= count);
        require(result.v2_counts.single_units == count + 3U);
        held = held || result.cpu.registers[6] == 0;
        lost = lost || result.cpu.registers[6] == 1;
    }
    /* The bound lies inside the range: some pairs held, some did not. */
    require(held && lost);
}

/* The vectors and the FP environment are the guest's across the helpers a
 * memory access takes: a refill, and the terminal exit of an access that
 * crosses a page. */
void vectors_and_the_fp_environment_survive_a_refill_and_a_terminal() {
    const std::vector<std::uint32_t> words{
        0x1e62'0820, // fmul d0, d1, d2        (d1 is a denormal: IDC with FZ)
        0xf94000e5, // ldr x5, [x7]           (a refill)
        0x4ea1'1c28U, // mov v8.16b, v1.16b
        0x4e22'8429U, // add v9.16b, v1.16b, v2.16b
        0xf9400106, // ldr x6, [x8]           (across the page end: the terminal)
        0x1e62'0823, // fmul d3, d1, d2
        0x4ea0'1c0aU, // mov v10.16b, v0.16b
        0x0e20'8400U, // add v0.8b, v0.8b, v0.8b
        svc,
    };
    auto cpu = fp_state(1U << 24);
    cpu.registers[7] = data_base + 0x40;
    cpu.registers[8] = data_base + page - 4;
    const auto runs = compare_cold_and_warm_with_gadgets(words, cpu);
    require_same(runs.v2_cold, runs.v2_warm);
    const auto& result = runs.v2_cold;
    require(result.event == Event::system_call);
    require(result.executed == words.size());
    /* The unit of nine (the SVC ends it), and after the terminal the unit
	 * of the four words behind the crossing access. */
    require_v2_ran(result, 13);
    require(result.v2_counts.units == 2);
    require(result.v2_counts.refills >= 1);
    require(result.v2_counts.terminals == 1);
    /* FZ flushed the denormal input: IDC. */
    require((result.cpu.fpsr & 0x80U) != 0);
    require(runs.v2_warm.v2_counts.terminals == 1);
}

/* The illegal unit follows the FP prefix. Its exit preserves the guest's
 * floating-point results and flags from that prefix. */
void a_unit_ends_before_a_word_it_does_not_lower() {
    const std::vector<std::uint32_t> words{
        0x1e62'2820, // fadd d0, d1, d2
        0xd440'0000, // hlt #0
        0x1e62'0820, // fmul d0, d1, d2
        svc,
    };
    const auto cpu = fp_state(1U << 24);
    const auto runs = compare_twice(words, cpu);
    const auto& result = runs.v2_cold;
    require(result.event == Event::illegal_instruction);
    require(result.cpu.pc == code_base + 4U);
    require(result.executed == 1U);
    require(result.v2_counts.guest_instructions == 2);
    require(result.v2_counts.units == 2);
}

/* The load and store words of the SIMD&FP registers and, beside them, a few
 * of the integer and prefetch forms. */
const std::vector<std::uint32_t>& every_access_form_list() {
    static const std::vector<std::uint32_t> words{
        0x3d40'0020, // ldr b0, [x1]
        0x7d40'0421, // ldr h1, [x1, #2]
        0xbd40'0422, // ldr s2, [x1, #4]
        0xfd40'0423, // ldr d3, [x1, #8]
        0x3dc0'0424, // ldr q4, [x1, #16]
        0x3d00'8025, // str b5, [x1, #32]
        0x7d00'4426, // str h6, [x1, #34]
        0xbd00'2427, // str s7, [x1, #36]
        0xfd00'1428, // str d8, [x1, #40]
        0x3d80'0c29, // str q9, [x1, #48]
        0x3cc1'1026, // ldur q6, [x1, #17]
        0xfc1f'7027, // stur d7, [x1, #-9]
        0x3cc1'0c28, // ldr q8, [x1, #16]!
        0xfc40'8429, // ldr d9, [x1], #8
        0x3c9f'0c2a, // str q10, [x1, #-16]!
        0xbc1f'c42b, // str s11, [x1], #-4
        0x3ce2'682c, // ldr q12, [x1, x2]
        0xfc62'782d, // ldr d13, [x1, x2, lsl #3]
        0x3ce2'582e, // ldr q14, [x1, w2, uxtw #4]
        0x7c22'782f, // str h15, [x1, x2, lsl #1]
        0x1c00'0210, // ldr s16, .+0x40
        0x5c00'0231, // ldr d17, .+0x44
        0x9c00'0292, // ldr q18, .+0x50
        0x2d41'5033, // ldp s19, s20, [x1, #8]
        0x6d41'5835, // ldp d21, d22, [x1, #16]
        0xad41'6037, // ldp q23, q24, [x1, #32]
        0xad02'6839, // stp q25, q26, [x1, #64]
        0xadc1'f03b, // ldp q27, q28, [x1, #48]!
        0x6c81'783d, // stp d29, d30, [x1], #16
        0x6c41'0420, // ldnp d0, d1, [x1, #16]
        0xac01'0c22, // stnp q2, q3, [x1, #32]
        0x3dc0'07e4, // ldr q4, [sp, #16]
        0x3d80'03e5, // str q5, [sp]
        0xad41'1fe6, // ldp q6, q7, [sp, #32]
        0xadbf'27e8, // stp q8, q9, [sp, #-32]!
        0x3dc0'030a, // ldr q10, [x24]
        0x3cc1'0f0b, // ldr q11, [x24, #16]!
        0x3c81'070c, // str q12, [x24], #16
        0x4c40'7020, // ld1 {v0.16b}, [x1]
        0x4c40'a421, // ld1 {v1.8h, v2.8h}, [x1]
        0x4c40'6823, // ld1 {v3.4s, v4.4s, v5.4s}, [x1]
        0x4c40'2c26, // ld1 {v6.2d, v7.2d, v8.2d, v9.2d}, [x1]
        0x4c00'a02a, // st1 {v10.16b, v11.16b}, [x1]
        0x4c40'882c, // ld2 {v12.4s, v13.4s}, [x1]
        0x0c40'402e, // ld3 {v14.8b, v15.8b, v16.8b}, [x1]
        0x4c40'0031, // ld4 {v17.16b, v18.16b, v19.16b, v20.16b}, [x1]
        0x0c00'4435, // st3 {v21.4h, v22.4h, v23.4h}, [x1]
        0x0c00'0838, // st4 {v24.2s, v25.2s, v26.2s, v27.2s}, [x1]
        0x0d40'0c3c, // ld1 {v28.b}[3], [x1]
        0x4d40'843d, // ld1 {v29.d}[1], [x1]
        0x4d60'803e, // ld2 {v30.s, v31.s}[2], [x1]
        0x4d00'4820, // st1 {v0.h}[5], [x1]
        0x0d00'b021, // st3 {v1.s, v2.s, v3.s}[1], [x1]
        0x4d40'c024, // ld1r {v4.16b}, [x1]
        0x4d60'c825, // ld2r {v5.4s, v6.4s}, [x1]
        0x4d40'ec27, // ld3r {v7.2d, v8.2d, v9.2d}, [x1]
        0x4d60'e42a, // ld4r {v10.8h, v11.8h, v12.8h, v13.8h}, [x1]
        0x4cdf'a02e, // ld1 {v14.16b, v15.16b}, [x1], #32
        0x4cc2'7830, // ld1 {v16.4s}, [x1], x2
        0x4cc3'7b11, // ld1 {v17.4s}, [x24], x3
        0x4c9f'23f2, // st1 {v18.16b, v19.16b, v20.16b, v21.16b}, [sp], #64
        0x4cc5'0bf6, // ld4 {v22.4s, v23.4s, v24.4s, v25.4s}, [sp], x5
        0x4cd2'7c3a, // ld1 {v26.2d}, [x1], x18
        0x4c9f'871b, // st2 {v27.8h, v28.8h}, [x24], #32
        0x0ddf'931d, // ld1 {v29.s}[1], [x24], #4
        0x4cd2'731e, // ld1 {v30.16b}, [x24], x18
        0xf9000023, // str x3, [x1]
        0xf9400025, // ldr x5, [x1]
        0xa9021023, // stp x3, x4, [x1, #32]
        0x697f1825, // ldpsw x5, x6, [x1, #-8]
        0x58000209, // ldr x9, .+64
        0xd8000020, // prfm pldl1keep, .+4
        0xf9800000, // prfm pldl1keep, [x0]
        0xf840082e, // ldtr x14, [x1]
    };
    return words;
}

/* Every load and store form of the SIMD&FP registers, with every kind of
 * base (a pinned register, SP, one of the frame's): scalar and quad, unsigned
 * and unscaled and indexed and register offsets, literals, pairs, and the
 * structure forms of one to four registers, to a lane and replicating, with
 * their post-index forms. */
void every_simd_and_fp_access_form_matches_the_legacy_backend() {
    auto words = every_access_form_list();
    /* The prefetches among them are v2's own: hints that do nothing. */
    for (const auto word : words)
        require(v2::lowers(word));
    words.push_back(svc);
    auto cpu = fp_state(0);
    cpu.registers[2] = 8;
    cpu.registers[3] = 16;
    cpu.registers[5] = 64;
    cpu.registers[18] = 16;
    cpu.registers[24] = data_base + 0x600;
    const auto runs = compare_twice(words, cpu, false);
    const auto& result = runs.v2_cold;
    require(result.event == Event::system_call);
    require(result.executed == words.size());
    require_v2_ran_warm(runs, words.size());
    /* The program loaded and stored: the vectors and the data changed. */
    require(std::memcmp(result.cpu.vectors.data(), cpu.vectors.data(), sizeof(cpu.vectors)) != 0);
    Machine fresh{next_generation++, words};
    require(result.data != fresh.data());
}

/* An access that crosses a page runs through the legacy helper, which writes
 * or reads both pages: each of these leaves its unit through the terminal
 * exit, and the words after it run in a unit of their own. */
void simd_accesses_across_a_page_end_are_the_legacy_backends() {
    const std::vector<std::uint32_t> words{
        0x3d80'00c0, // str q0, [x6]
        0xad00'08e1, // stp q1, q2, [x7]
        0x4c40'2103, // ld1 {v3.16b-v6.16b}, [x8]
        0x3dc0'0129, // ldr q9, [x9]
        svc,
    };
    auto cpu = fp_state(0);
    cpu.registers[6] = data_base + page - 8;
    cpu.registers[7] = data_base + page - 16;
    cpu.registers[8] = data_base + page - 32;
    cpu.registers[9] = data_base + page - 1;
    const auto runs = compare_twice(words, cpu, false);
    const auto& result = runs.v2_cold;
    require(result.event == Event::system_call);
    require(result.executed == words.size());
    /* The units of 5, 4, 3 and 2 words, each ended by its first access, and
	 * the SVC's own. */
    require_v2_ran(result, 15);
    require(result.v2_counts.units == 5 && result.v2_counts.terminals == 4);
    require(runs.v2_warm.v2_counts.terminals == 4);
    /* The pair store after the quad store wrote across the page end: the
	 * last eight bytes of the first page are v1's high half, and the first
	 * eight of the second are v2's low half. */
    std::uint64_t low = 0;
    std::uint64_t high = 0;
    std::memcpy(&low, result.data.data() + page - 8, sizeof(low));
    std::memcpy(&high, result.data.data() + page, sizeof(high));
    std::uint64_t v1_high = 0;
    std::uint64_t v2_low = 0;
    std::memcpy(&v1_high, cpu.vectors[1].bytes.data() + 8, sizeof(v1_high));
    std::memcpy(&v2_low, cpu.vectors[2].bytes.data(), sizeof(v2_low));
    require(low == v1_high && high == v2_low);
}

/* A misaligned SP is the alignment fault, before the access, for the scalar,
 * the pair and the structure forms alike. */
void a_misaligned_sp_is_the_alignment_fault_for_every_simd_form() {
    for (const std::uint32_t word :
        {0x3d80'03e0U /* str q0, [sp] */, 0xad40'07e0U /* ldp q0, q1, [sp] */,
            0x4c40'7be0U /* ld1 {v0.4s}, [sp] */, 0x0d40'93e1U /* ld1 {v1.s}[1], [sp] */}) {
        auto cpu = fp_state(0);
        cpu.sp = data_base + 0x808;
        const auto result = compare_case({word, svc}, cpu);
        require(result.v2.event == Event::memory_fault);
        require(result.v2.executed == 0);
        require(result.v2.fault_alignment);
        require(result.v2.fault_address == cpu.sp);
        require_v2_ran(result.v2, 2);
        require(result.v2.v2_counts.terminals == 1);
    }
}

/* An access to an unmapped page faults at its own word with nothing retired
 * of it, and a quad store across into one writes neither page. */
void a_simd_access_to_an_unmapped_page_faults_at_its_word() {
    struct Access final {
        std::uint32_t word;
        std::uint64_t address;
    };
    /* Each access begins in the last mapped page or in the unmapped one. */
    for (const Access access :
        {Access{0x3dc0'00c0U /* ldr q0, [x6] */, unmapped}, Access{0x3dc0'00c0U, unmapped - 8},
            Access{0x3d80'00c0U /* str q0, [x6] */, unmapped}, Access{0x3d80'00c0U, unmapped - 8},
            Access{0xad00'04c0U /* stp q0, q1, [x6] */, unmapped},
            Access{0xad00'04c0U, unmapped - 24}, Access{0xfd00'00c0U /* str d0, [x6] */, unmapped},
            Access{0xfd00'00c0U, unmapped - 4}}) {
        auto cpu = fp_state(0);
        cpu.registers[6] = access.address;
        const std::vector<std::uint32_t> words{
            0x1e62'2820, // fadd d0, d1, d2
            access.word,
            svc,
        };
        const auto result = compare_case(words, cpu);
        require(result.v2.event == Event::memory_fault);
        require(result.v2.executed == 1);
        require(result.v2.cpu.pc == code_base + 4);
        require_v2_ran(result.v2, 3);
        require(result.v2.v2_counts.terminals == 1);
        /* The unmapped page was written by none of it. */
        Machine fresh{next_generation++, words};
        require(result.v2.data == fresh.data());
    }
}

/* A unit with SIMD&FP stores runs as its tracked unit
 * while a reservation is held, and gives the same memory. */
void a_unit_with_simd_stores_is_tracked_while_a_reservation_is_held() {
    const std::vector<std::uint32_t> words{
        0x1e62'2820, // fadd d0, d1, d2
        0x3d80'00c0, // str q0, [x6]
        0xad00'08e1, // stp q1, q2, [x7]
        0x4c00'7860, // st1 {v0.4s}, [x3]
        svc,
    };
    auto cpu = fp_state(0);
    cpu.registers[3] = data_base + 0x200;
    cpu.registers[6] = data_base + 0x240;
    cpu.registers[7] = data_base + 0x280;
    arm64::CpuState holder{};
    require(arm64::begin_jit_reservation(holder));
    const auto tracked = compare_case(words, cpu);
    arm64::end_jit_reservation(holder);
    require(tracked.v2.event == Event::system_call);
    require(tracked.v2.v2_counts.units == 2 && tracked.v2.v2_counts.tracked_units == 1 &&
        tracked.v2.v2_counts.dispatches == 1);
    const auto direct = compare_case(words, cpu);
    require(direct.v2.v2_counts.tracked_units == 0 && direct.v2.v2_counts.dispatches == 1);
    require(direct.v2.data == tracked.v2.data);
    Machine fresh{next_generation++, words};
    require(direct.v2.data != fresh.data());
}

/* ---- Which words need the guest's FP environment ----
 *
 * A unit that holds only words that read neither FPCR nor FPSR is entered
 * with the guest's vectors and nothing more. A word that computes in
 * floating point, or saturates, and was taken for one of them would run under
 * the host's FPCR and leave its flags in the host's FPSR, which nothing
 * commits: the guest's rounding mode is ignored and its status loses what the
 * word raised. Silent, so the proof is a differential against the gadget
 * engine, which models the guest's FPCR and FPSR in CpuState. */

constexpr std::uint32_t branch_next = 0x1400'0001U; // b .+4
constexpr std::uint32_t mrs_fpsr_x9 = 0xd53b'4429U; // mrs x9, fpsr
constexpr std::uint32_t msr_fpsr_xzr = 0xd51b'443fU; // msr fpsr, xzr

/* The words of the stack that the programs use: v0 is loaded from its
 * start, and the status each word left is stored from its 1 KiB mark. */
constexpr unsigned stack_vector_offset = 0;
constexpr unsigned stack_status_offset = 0x400;

/* str x9, [sp, #0x400 + 8 * slot] */
[[nodiscard]] constexpr std::uint32_t store_x9_to_stack(unsigned slot) {
    return 0xf900'0000U | (((stack_status_offset / 8U) + slot) << 10U) | (31U << 5U) | 9U;
}

constexpr std::uint32_t load_q0_from_stack = 0x3dc0'03e0U; // ldr q0, [sp]

/* The program that tests `words`: an integer unit that begins it, then for
 * each word a unit of its own, and after it a unit that reads the guest's
 * FPSR into memory and clears it. The status that a word raised is therefore
 * read by a dispatch of its own, and what it left in the host's registers,
 * or in the guest's, shows in the memory and not only in the final state: a
 * read of FPSR in the unit of the word itself would make the unit one that
 * needs the environment and hide the very error. */
[[nodiscard]] std::vector<std::uint32_t> status_program(
    std::span<const std::uint32_t> words, bool reload) {
    std::vector<std::uint32_t> program{add_x0_one, branch_next};
    for (std::size_t index = 0; index < words.size(); ++index) {
        /* A word of a group finds v0 as the fill has it, whatever the
		 * words before it wrote (SUQADD adds to it). */
        if (reload)
            program.push_back(load_q0_from_stack);
        program.push_back(words[index]);
        program.push_back(branch_next);
        program.push_back(mrs_fpsr_x9);
        program.push_back(store_x9_to_stack(static_cast<unsigned>(index)));
        program.push_back(msr_fpsr_xzr);
        program.push_back(branch_next);
    }
    program.push_back(svc);
    return program;
}

/* The program on the gadget engine, which has no unit and no host
 * environment of the guest's: from the same memory and state as the JIT's. */
[[nodiscard]] Result run_gadgets(const Machine& machine, arm64::CpuState& cpu) {
    /* The engine outlives the rows: one that a static destructor ran at exit
	 * would find the static runtime's locks gone. */
    static uml::cpu::CpuEngine* const engine =
        uml::cpu::make_cpu_engine(uml::cpu::EngineKind::gadgets).release();
    require(engine != nullptr);
    StaticGuestMemory memory;
    uml::cpu::ExecutionRequest request{
        .cpu = cpu,
        .memory = memory,
        .translated_memory = &memory,
        .generation = machine.generation(),
        .instruction_budget = std::size_t{1} << 24,
    };
    const auto outcome = engine->run(request);
    Result result;
    result.event = outcome.reason == uml::cpu::ExitReason::system_call ? Event::system_call
                                                                       : Event::illegal_instruction;
    result.executed = outcome.retired_instructions;
    result.cpu = cpu;
    result.data = machine.data();
    result.code = machine.code();
    return result;
}

/* The first thing in which two runs differ, or nothing. */
[[nodiscard]] const char* difference(const Result& gadgets, const Result& v2) {
    if (v2.event != gadgets.event)
        return "event";
    if (v2.executed != gadgets.executed)
        return "retired";
    if (v2.cpu.registers != gadgets.cpu.registers)
        return "registers";
    if (v2.cpu.nzcv != gadgets.cpu.nzcv)
        return "nzcv";
    if (v2.cpu.pc != gadgets.cpu.pc)
        return "pc";
    if (v2.cpu.fpcr != gadgets.cpu.fpcr)
        return "fpcr";
    if (v2.cpu.fpsr != gadgets.cpu.fpsr)
        return "fpsr";
    if (std::memcmp(v2.cpu.vectors.data(), gadgets.cpu.vectors.data(), sizeof(v2.cpu.vectors)) != 0)
        return "vectors";
    if (v2.data != gadgets.data)
        return "the status each word left";
    return nullptr;
}

/* The vector files the words run on: the generator's with its corner
 * values, one of lanes that saturate every integer width (and make the
 * floating-point reading of them a huge or a NaN), and one of the floating
 * point cases that raise each cumulative flag and need each rounding mode:
 * signalling and quiet NaNs, infinities, denormals, the smallest normals,
 * values that overflow, underflow and are inexact under a multiply. */
void fill_vectors_for(arm64::CpuState& cpu, unsigned fill) {
    fill_vectors(cpu);
    if (fill == 0)
        return;
    const auto put = [&](unsigned index, std::uint64_t low, std::uint64_t high) {
        std::memcpy(cpu.vectors[index].bytes.data(), &low, 8);
        std::memcpy(cpu.vectors[index].bytes.data() + 8, &high, 8);
    };
    if (fill == 1) {
        for (unsigned index = 0; index < 32; ++index) {
            switch (index % 4U) {
            case 0:
                put(index, 0x7fff'ffff'7fff'ffffULL, 0x7fff'7fff'7fff'7fffULL);
                break;
            case 1:
                put(index, 0x8000'0000'8000'0000ULL, 0x8000'8000'8000'8000ULL);
                break;
            case 2:
                put(index, 0x7f7f'7f7f'ffff'ffffULL, 0x8080'8080'0000'0001ULL);
                break;
            default:
                put(index, 0xffff'ffff'ffff'ffffULL, 0x7fff'ffff'ffff'ffffULL);
                break;
            }
        }
        return;
    }
    static constexpr std::uint64_t corners[]{
        0x7ff0'0000'0000'0001ULL, /* a signalling NaN */
        0x7ff8'0000'0000'0000ULL, /* the quiet NaN */
        0x7ff0'0000'0000'0000ULL, /* +infinity */
        0xfff0'0000'0000'0000ULL, /* -infinity */
        0x0000'0000'0000'0001ULL, /* the smallest denormal */
        0x000f'ffff'ffff'ffffULL, /* the largest denormal */
        0x0010'0000'0000'0000ULL, /* the smallest normal */
        0x3ff0'0000'0000'0000ULL, /* 1.0 */
        0x400e'0000'0000'0000ULL, /* 3.75 */
        0xc00c'0000'0000'0000ULL, /* -3.5 */
        0x7fe0'0000'0000'0000ULL, /* huge: a square overflows */
        0x2000'0000'0000'0000ULL, /* tiny: a square underflows */
        0x3ff0'0000'0000'0001ULL, /* 1.0 + one ulp: a sum is inexact */
        0x8000'0000'0000'0000ULL, /* -0.0 */
        0x0000'0000'0000'0000ULL, /* +0.0: a quotient divides by zero */
        0x4340'0000'3f80'0000ULL, /* 2^53, then 1.0f */
    };
    constexpr std::size_t count = sizeof(corners) / sizeof(corners[0]);
    for (unsigned index = 0; index < 32; ++index)
        put(index, corners[(index * 5U + 1U) % count], corners[(index * 3U + 7U) % count]);
}

/* The guest FPCRs the words run under: each rounding mode, flush to zero of
 * single and double and of half precision, the default NaN, and the
 * alternative half precision, and where the virtual CPU implements FEAT_AFP,
 * FPCR.FIZ, AH and NEP (rows the host without it does not run). */
[[nodiscard]] std::vector<std::uint32_t> guest_fpcrs() {
    constexpr std::uint32_t flush = 1U << 24;
    constexpr std::uint32_t default_nan = 1U << 25;
    std::vector<std::uint32_t> list{
        0,
        flush,
        1U << 22,
        2U << 22,
        3U << 22,
        default_nan,
        flush | default_nan | (3U << 22),
        1U << 19,
        flush | (1U << 19),
        1U << 26,
    };
    if (arm64::implements_afp(uml::cpu::host_capabilities())) {
        for (const std::uint32_t controls : {1U, 2U, 4U, 6U, 7U, 2U | flush})
            list.push_back(controls);
    }
    return list;
}

/* Runs `words` under every FPCR and each fill, cold on a fresh JIT executor
 * and on the gadget engine, and names the words whose status or result
 * differs. A group that differs is run again a word at a time to name the
 * culprits. Returns the number of runs. */
std::size_t require_words_match_the_gadget_engine(
    std::span<const std::uint32_t> candidates, const char* what, bool group) {
    /* The words this host lowers: a word that needs a feature it lacks is
	 * the legacy backend's, and has no unit to test. */
    std::vector<std::uint32_t> lowered;
    for (const auto word : candidates)
        if (v2::decode_fp(word, uml::cpu::host_capabilities()))
            lowered.push_back(word);
    const std::span<const std::uint32_t> words{lowered};
    std::size_t runs = 0;
    for (const auto fpcr : guest_fpcrs()) {
        for (unsigned fill = 0; fill < 3U; ++fill) {
            const bool grouped = group;
            const auto run_one = [&](std::span<const std::uint32_t> members) {
                const auto program = status_program(members, grouped);
                auto initial = fp_state(fpcr);
                fill_vectors_for(initial, fill);
                Machine gadget_machine{next_generation++, program};
                Machine v2_machine{next_generation++, program};
                for (auto* machine : {&gadget_machine, &v2_machine}) {
                    std::uint64_t half = 0;
                    for (unsigned part = 0; part < 2; ++part) {
                        std::memcpy(&half, initial.vectors[0].bytes.data() + 8U * part, 8);
                        machine->put_data64(0x800U + stack_vector_offset + 8U * part, half);
                    }
                }
                auto gadget_cpu = initial;
                const auto gadgets = run_gadgets(gadget_machine, gadget_cpu);
                auto executor = make_executor();
                auto v2_cpu = initial;
                const auto v2 = run(executor, v2_machine, v2_cpu, 1U << 14);
                ++runs;
                return std::pair{difference(gadgets, v2), v2.v2_counts};
            };
            const auto [differs, counts] = run_one(words);
            if (differs == nullptr) {
                /* The words ran in units of v2's. */
                require(counts.guest_instructions >= words.size());
                continue;
            }
            std::fprintf(stderr, "%s: the groups differ in %s under FPCR %08x, fill %u\n", what,
                differs, fpcr, fill);
            for (const auto word : words) {
                const std::array<std::uint32_t, 1> single{word};
                const auto [word_differs, ignored] = run_one(single);
                (void)ignored;
                if (word_differs != nullptr)
                    std::fprintf(stderr, "  %08x differs in %s\n", word, word_differs);
            }
            require(differs == nullptr);
        }
    }
    return runs;
}

/* The words of a batch from a cold boundary of their own. Per word the
 * program has an integer unit that begins it, the word in a unit of its own
 * that also stores the destination (v0), the unit that reads the guest's FPSR
 * into memory and clears it, and a separator. On the JIT the separator is an
 * SVC and each word runs as a run of its own, which ends by giving the
 * guest's environment back: the guest's environment that the read of FPSR
 * installs does not stay installed for the next word, which a word taken for
 * one that needs nothing of it would otherwise find already there and compute
 * right. The gadget engine, which has no host environment to hold, runs the
 * whole program in one go with a NOP for each separator. */
constexpr std::size_t cold_segment_words = 10;
constexpr unsigned stack_destination_offset = 0x600;
constexpr std::uint32_t nop = 0xd503'201fU;

/* str q0, [sp, #0x600 + 16 * slot] */
[[nodiscard]] constexpr std::uint32_t store_q0_to_stack(unsigned slot) {
    return 0x3d80'0000U | (((stack_destination_offset / 16U) + slot) << 10U) | (31U << 5U);
}

[[nodiscard]] std::vector<std::uint32_t> cold_status_program(
    std::span<const std::uint32_t> words, bool jit) {
    std::vector<std::uint32_t> program;
    for (std::size_t index = 0; index < words.size(); ++index) {
        const auto slot = static_cast<unsigned>(index);
        program.insert(program.end(), {add_x0_one, branch_next});
        /* The JIT's run is given v0 as the fill has it; the gadget
		 * engine's single run loads it from the stack. */
        if (!jit)
            program.push_back(load_q0_from_stack);
        program.insert(program.end(),
            {words[index], store_q0_to_stack(slot), branch_next, mrs_fpsr_x9,
                store_x9_to_stack(slot), msr_fpsr_xzr, branch_next,
                jit || index + 1 == words.size() ? svc : nop});
    }
    return program;
}

/* The first word whose destination or status the two runs left differently. */
[[nodiscard]] std::optional<std::size_t> first_word_that_differs(
    const Result& gadgets, const Result& v2, std::size_t count) {
    for (std::size_t slot = 0; slot < count; ++slot) {
        const auto status = 0x800U + stack_status_offset + 8U * slot;
        const auto destination = 0x800U + stack_destination_offset + 16U * slot;
        if (std::memcmp(gadgets.data.data() + status, v2.data.data() + status, 8) != 0 ||
            std::memcmp(gadgets.data.data() + destination, v2.data.data() + destination, 16) != 0)
            return slot;
    }
    return std::nullopt;
}

/* Runs `candidates` each from a cold boundary of its own under every FPCR and
 * each fill, on a JIT executor and on the gadget engine, and compares the
 * destination and the status of each word, then the state, as the gadget
 * engine has them. Returns the number of runs. */
std::size_t require_words_match_the_gadget_engine_cold(
    std::span<const std::uint32_t> candidates, const char* what) {
    /* The words this host lowers: a word that needs a feature it lacks is
	 * the legacy backend's, and has no unit to test. */
    std::vector<std::uint32_t> lowered;
    for (const auto word : candidates)
        if (v2::decode_fp(word, uml::cpu::host_capabilities()))
            lowered.push_back(word);
    const std::span<const std::uint32_t> words{lowered};
    const auto gadget_program = cold_status_program(words, false);
    const auto jit_program = cold_status_program(words, true);
    std::size_t runs = 0;
    for (const auto fpcr : guest_fpcrs()) {
        for (unsigned fill = 0; fill < 3U; ++fill) {
            auto initial = fp_state(fpcr);
            fill_vectors_for(initial, fill);
            Machine gadget_machine{next_generation++, gadget_program};
            Machine v2_machine{next_generation++, jit_program};
            for (auto* machine : {&gadget_machine, &v2_machine}) {
                std::uint64_t half = 0;
                for (unsigned part = 0; part < 2; ++part) {
                    std::memcpy(&half, initial.vectors[0].bytes.data() + 8U * part, 8);
                    machine->put_data64(0x800U + stack_vector_offset + 8U * part, half);
                }
            }
            auto gadget_cpu = initial;
            const auto gadgets = run_gadgets(gadget_machine, gadget_cpu);
            auto executor = make_executor();
            auto v2_cpu = initial;
            Result v2;
            for (std::size_t index = 0; index < words.size(); ++index) {
                v2_cpu.pc = code_base + 4U * cold_segment_words * index;
                /* A word finds v0 as the fill has it, whatever the
				 * words before it wrote (SUQADD adds to it). */
                v2_cpu.vectors[0] = initial.vectors[0];
                v2 = run(executor, v2_machine, v2_cpu, 1U << 14);
                ++runs;
                require(v2.event == Event::system_call);
                require(v2.v2_counts.guest_instructions >= 1);
            }
            if (const auto slot = first_word_that_differs(gadgets, v2, words.size()))
                std::fprintf(stderr,
                    "%s: %08x differs in its destination or status "
                    "under FPCR %08x, fill %u\n",
                    what, words[*slot], fpcr, fill);
            /* The retired count is the segments' sum, and the PC the end of
			 * the JIT's program, which has no reloads: neither is the
			 * gadget engine's. */
            require(v2.cpu.pc == code_base + 4U * cold_segment_words * words.size());
            Result whole = v2;
            whole.executed = gadgets.executed;
            whole.cpu.pc = gadgets.cpu.pc;
            const auto differs = difference(gadgets, whole);
            if (differs != nullptr)
                std::fprintf(stderr, "%s: the runs differ in %s under FPCR %08x, fill %u\n", what,
                    differs, fpcr, fill);
            require(differs == nullptr);
        }
    }
    return runs;
}

/* The words of the classes that v2 lowers and that need the environment: each
 * of them is the only word of its unit, run under each FPCR from a cold
 * dispatch that an integer unit began. SUQADD and USQADD saturate: a
 * classification that took them for integer words loses QC. */
const std::vector<std::uint32_t>& environment_user_words() {
    static const std::vector<std::uint32_t> words = [] {
        auto list = every_class();
        list.pop_back();
        for (const std::uint32_t word : {
                 0x4e20'3820U, /* suqadd v0.16b, v1.16b */
                 0x6e20'3820U, /* usqadd v0.16b, v1.16b */
                 0x0e20'3820U, /* suqadd v0.8b, v1.8b */
                 0x5e20'3820U, /* suqadd b0, b1 */
                 0x7ee0'3820U, /* usqadd d0, d1 */
                 0x4e60'3820U, /* suqadd v0.8h, v1.8h */
                 0x6ea0'3820U, /* usqadd v0.4s, v1.4s */
                 0x4ee0'7820U, /* sqabs v0.2d, v1.2d */
                 0x6e20'7820U, /* sqneg v0.16b, v1.16b */
                 0x4e21'4820U, /* sqxtn2 v0.16b, v1.8h */
                 0x6e21'4820U, /* uqxtn2 v0.16b, v1.8h */
                 0x6e21'2820U, /* sqxtun2 v0.16b, v1.8h */
                 0x4e22'0c20U, /* sqadd v0.16b, v1.16b, v2.16b */
                 0x6e22'0c20U, /* uqadd v0.16b, v1.16b, v2.16b */
                 0x4e22'2c20U, /* sqsub v0.16b, v1.16b, v2.16b */
                 0x4e22'4c20U, /* sqshl v0.16b, v1.16b, v2.16b */
                 0x6e22'5c20U, /* uqrshl v0.16b, v1.16b, v2.16b */
                 0x4ea2'b420U, /* sqdmulh v0.4s, v1.4s, v2.4s */
                 0x6ea2'b420U, /* sqrdmulh v0.4s, v1.4s, v2.4s */
                 0x6e82'8420U, /* sqrdmlah v0.4s, v1.4s, v2.4s */
                 0x6e82'8c20U, /* sqrdmlsh v0.4s, v1.4s, v2.4s */
                 0x6f82'd020U, /* sqrdmlah v0.4s, v1.4s, v2.s[0] */
                 0x0ea2'9020U, /* sqdmlal v0.2d, v1.2s, v2.2s */
                 0x0ea2'b020U, /* sqdmlsl v0.2d, v1.2s, v2.2s */
                 0x0ea2'd020U, /* sqdmull v0.2d, v1.2s, v2.2s */
                 0x4f82'b020U, /* sqdmull2 v0.2d, v1.4s, v2.s[0] */
                 0x6f22'6420U, /* sqshlu v0.4s, v1.4s, #2 */
                 0x4f22'7420U, /* sqshl v0.4s, v1.4s, #2 */
                 0x2f1f'8420U, /* sqshrun v0.4h, v1.4s, #1 */
                 0x2f1f'8c20U, /* sqrshrun v0.4h, v1.4s, #1 */
                 0x0f1f'9420U, /* sqshrn v0.4h, v1.4s, #1 */
                 0x6f1f'9c20U, /* uqrshrn2 */
                 0x5f1f'9420U, /* sqshrn h0, s1, #1 */
                 0x1e60'c020U, /* fabs d0, d1 */
                 0x1e61'4020U, /* fneg d0, d1 */
                 0x1e63'4020U, /* bfcvt h0, s1 */
                 0x0ea1'6820U, /* bfcvtn v0.4h, v1.4s */
             })
            list.push_back(word);
        return list;
    }();
    return words;
}

/* Every word that needs the environment, in a unit of its own, matches the
 * gadget engine under each FPCR from a cold, integer-entered dispatch, and
 * the guest's FPSR as it reads in a dispatch after it. */
void each_word_that_needs_the_environment_matches_the_gadget_engine() {
    const auto& words = environment_user_words();
    std::size_t runs = 0;
    for (const auto& word : words)
        runs += require_words_match_the_gadget_engine(std::span{&word, 1}, "users", false);
    std::fprintf(stderr, "users: %zu words, %zu runs\n", words.size(), runs);
}

/* The decoder's own table of representatives: a word that reads FPCR or
 * writes FPSR is a user, and the words that are bits, moves, permutes and
 * integer arithmetic that does not saturate are not. */
void the_classification_names_the_users_of_the_environment() {
    struct Row final {
        std::uint32_t word;
        bool user;
    };
    const Row rows[]{
        /* Users: floating point, in every form that computes. */
        {0x1e62'2820, true}, // fadd d0, d1, d2
        {0x4e22'd420, true}, // fadd v0.4s, v1.4s, v2.4s
        {0x1e60'c2f6, true}, // fabs d22, d23 (FPCR.AH and NEP change it)
        {0x4ee0'f8a4, true}, // fabs v4.2d, v5.2d
        {0x1e21'4338, true}, // fneg s24, s25
        {0x1e63'4020, true}, // bfcvt h0, s1
        {0x1e68'bce6, true}, // fcsel d6, d7, d8, lt (not proven free)
        {0x1e20'418b, true}, // fmov s11, s12
        {0x1e6e'100a, true}, // fmov d10, #1.0
        {0x1e61'2000, true}, // fcmp d0, d1
        {0x1e38'0020, true}, // fcvtzs w0, s1
        {0x1e22'0064, true}, // scvtf s4, w3
        {0x4ea1'db38, true}, // frecpe v24.4s, v25.4s
        {0x6e30'fa51, true}, // fmaxv s17, v18.4s
        /* Users: the words that saturate set FPSR.QC. */
        {0x4e20'3820, true}, // suqadd v0.16b, v1.16b
        {0x6e20'3820, true}, // usqadd v0.16b, v1.16b
        {0x5e20'3820, true}, // suqadd b0, b1
        {0x4e20'7820, true}, // sqabs v0.16b, v1.16b
        {0x6e20'7820, true}, // sqneg v0.16b, v1.16b
        {0x0e21'4820, true}, // sqxtn v0.8b, v1.8h
        {0x2e21'4820, true}, // uqxtn v0.8b, v1.8h
        {0x2e21'2820, true}, // sqxtun v0.8b, v1.8h
        {0x4eac'0d6a, true}, // sqadd v10.4s, v11.4s, v12.4s
        {0x7e2f'0dcd, true}, // uqadd b13, b14, b15
        {0x4ea2'2c20, true}, // sqsub v0.4s, v1.4s, v2.4s
        {0x4ea2'4c20, true}, // sqshl v0.4s, v1.4s, v2.4s
        {0x4ea2'5c20, true}, // sqrshl v0.4s, v1.4s, v2.4s
        {0x6eb2'b630, true}, // sqrdmulh v16.4s, v17.4s, v18.4s
        {0x4ea2'b420, true}, // sqdmulh v0.4s, v1.4s, v2.4s
        {0x6e82'8420, true}, // sqrdmlah v0.4s, v1.4s, v2.4s
        {0x0ea2'9020, true}, // sqdmlal v0.2d, v1.2s, v2.2s
        {0x0ea2'd020, true}, // sqdmull v0.2d, v1.2s, v2.2s
        {0x4f82'b020, true}, // sqdmull2 v0.2d, v1.4s, v2.s[0]
        {0x1e65'0484, true}, // fccmp d4, d5, #4, eq
        {0x1e65'1484, true}, // fccmp d4, d5, #4, ne
        {0x0f1f'9420, true}, // sqshrn v0.4h, v1.4s, #1
        {0x4f22'7420, true}, // sqshl v0.4s, v1.4s, #2
        {0x6f22'6420, true}, // sqshlu v0.4s, v1.4s, #2
        /* Not users: bits, moves, permutes, integer arithmetic. */
        {0x4e22'8420, false}, // add v0.16b, v1.16b, v2.16b
        {0x4ea6'9ca4, false}, // mul v4.4s, v5.4s, v6.4s
        {0x4e29'1d07, false}, // and v7.16b, v8.16b, v9.16b
        {0x6e75'1e93, false}, // bsl v19.16b, v20.16b, v21.16b
        {0x6eb8'8ef6, false}, // cmeq v22.4s, v23.4s, v24.4s
        {0x4f23'57fe, false}, // shl v30.4s, v31.4s, #3
        {0x6f79'0420, false}, // ushr v0.2d, v1.2d, #7
        {0x0f0c'8528, false}, // shrn v8.8b, v9.8h, #4
        {0x4e31'ba93, false}, // addv b19, v20.16b
        {0x4ea0'bb17, false}, // abs v23.4s, v24.4s
        {0x4e20'5b9b, false}, // cnt v27.16b, v28.16b
        {0x0e21'281f, false}, // xtn v31.8b, v0.8h
        {0x0ea5'0083, false}, // saddl v3.2d, v4.2s, v5.2s
        {0x4e8e'39ac, false}, // zip1 v12.4s, v13.4s, v14.4s
        {0x6e17'2ad5, false}, // ext v21.16b, v22.16b, v23.16b, #5
        {0x4e1b'2338, false}, // tbl v24.16b, {v25.16b, v26.16b}, v27.16b
        {0x4e04'0c3c, false}, // dup v28.4s, w1
        {0x4e0c'1c5f, false}, // ins v31.s[1], w2
        {0x0e07'3c43, false}, // umov w3, v2.b[3]
        {0x6f03'f606, false}, // fmov v6.2d, #1.0 (it writes bits)
        {0x4f07'07e4, false}, // movi v4.4s, #0xff
        {0x9e66'0105, false}, // fmov x5, d8
        {0x9e67'00c9, false}, // fmov d9, x6
        {0x0ef1'e20f, false}, // pmull v15.1q, v16.1d, v17.1d
        {0x4e28'4a72, false}, // aese v18.16b, v19.16b
        {0x5e16'42b4, false}, // sha256h q20, q21, v22.4s
        {0x4ea1'c820, false}, // urecpe v0.4s, v1.4s
    };
    const auto host = uml::cpu::host_capabilities();
    for (const auto& row : rows) {
        const auto form = v2::decode_fp(row.word, host);
        if (!form) {
            std::fprintf(stderr, "%08x is not lowered on this host\n", row.word);
            continue;
        }
        if (form->real_fp_env != row.user)
            std::fprintf(
                stderr, "%08x: user %d, expected %d\n", row.word, form->real_fp_env, row.user);
        require(form->real_fp_env == row.user);
        /* The unit that lowers it asks its dispatch for the environment
		 * exactly when the word is a user, and for the vectors always. */
        v2::UnitBuilder unit{code_base, 1};
        unit.reserve_entry_test();
        unit.begin_instruction(0);
        v2::lower_fp(unit, row.word, *form);
        require(unit.ok());
        require(unit.uses_vectors());
        require(unit.uses_fp_environment() == row.user);
    }
}

/* The 0xce words that the predicate names are the ones the decoder lowers: the
 * SHA-512 and SHA-3 words. A family the decoder does not take (SM3, SM4) is a
 * user of the environment by default, so one that it adds later needs its own
 * proof to be anything else. */
void the_crypto_exemption_names_the_sha512_and_sha3_words_only() {
    for (const std::uint32_t word : {
             0xce00'0000U, /* eor3 v0.16b, v0.16b, v0.16b, v0.16b */
             0xce20'0000U, /* bcax v0.16b, v0.16b, v0.16b, v0.16b */
             0xce60'8c00U, /* rax1 v0.2d, v0.2d, v0.2d */
             0xce80'0000U, /* xar v0.2d, v0.2d, v0.2d, #0 */
             0xce60'8000U, /* sha512h q0, q0, v0.2d */
             0xce60'8400U, /* sha512h2 q0, q0, v0.2d */
             0xce60'8800U, /* sha512su1 v0.2d, v0.2d, v0.2d */
             0xcec0'8000U, /* sha512su0 v0.2d, v0.2d */
         })
        require(v2::environment_free(word));
    for (const std::uint32_t word : {
             0xcec0'8420U, /* sm4e v0.4s, v1.4s */
             0xcec0'8800U, /* a 0xce word that no family here names */
             0xce40'0000U, /* sm3ss1 v0.4s, v0.4s, v0.4s, v0.4s */
             0xce60'c000U, /* another: not a SHA-512 or SHA-3 word */
         }) {
        require(!v2::environment_free(word));
        /* Nor does the decoder lower them today. */
        require(!v2::decode_fp(word, uml::cpu::host_capabilities()));
    }
}

/* The words of the extensions that this host may lack (BFloat16, the 8-bit
 * integer matrix multiplies, the dot products, the half-precision fused
 * multiplies, the rounding doubling multiply-adds), classified on a host that
 * has them. The 8-bit integer dots and matrix multiplies need nothing of the
 * environment, and the BFloat16 words, which round, are users: the by-element
 * BFDOT shares its opcode with SUDOT and USDOT and differs in the size. */
void the_classification_of_the_extension_words_is_the_documented_one() {
    using Feature = uml::cpu::ArmFeature;
    auto host = uml::cpu::host_capabilities();
    host.floating_point = true;
    host.advanced_simd = true;
    host.fp16 = true;
    for (const auto feature :
        {Feature::bf16, Feature::i8mm, Feature::dotprod, Feature::rdm, Feature::fhm})
        host.supported.set(static_cast<std::size_t>(feature));
    struct Row final {
        std::uint32_t word;
        bool user;
    };
    const Row rows[]{
        {0x4f42'f020, true}, // bfdot v0.4s, v1.8h, v2.2h[0]
        {0x6e42'fc20, true}, // bfdot v0.4s, v1.8h, v2.8h
        {0x6e42'ec20, true}, // bfmmla v0.4s, v1.8h, v2.8h
        {0x2ec2'fc20, true}, // bfmlalb v0.4s, v1.8h, v2.8h
        {0x4fd2'f020, true}, // bfmlalt v0.4s, v1.8h, v2.h[1]
        {0x0e22'ec20, true}, // fmlal v0.2s, v1.2h, v2.2h
        {0x6ea2'cc20, true}, // fmlsl2 v0.4s, v1.4h, v2.4h
        {0x0f82'0020, true}, // fmlal v0.2s, v1.2h, v2.h[0]
        {0x6e82'8420, true}, // sqrdmlah v0.4s, v1.4s, v2.4s
        {0x4fa2'c020, true}, // sqdmulh v0.4s, v1.4s, v2.s[1]
        {0x4fa2'1020, true}, // fmla v0.4s, v1.4s, v2.s[1]
        {0x4e82'9420, false}, // sdot v0.4s, v1.16b, v2.16b
        {0x4f82'e020, false}, // sdot v0.4s, v1.16b, v2.4b[0]
        {0x4e82'9c20, false}, // usdot v0.4s, v1.16b, v2.16b
        {0x4f82'f020, false}, // usdot v0.4s, v1.16b, v2.4b[0]
        {0x4f02'f020, false}, // sudot v0.4s, v1.16b, v2.4b[0]
        {0x4e82'a420, false}, // smmla v0.4s, v1.16b, v2.16b
        {0x6e82'a420, false}, // ummla v0.4s, v1.16b, v2.16b
        {0x4e82'ac20, false}, // usmmla v0.4s, v1.16b, v2.16b
        {0x6fa2'0020, false}, // mla v0.4s, v1.4s, v2.s[1]
    };
    for (const auto& row : rows) {
        const auto form = v2::decode_fp(row.word, host);
        require(form.has_value());
        if (form->real_fp_env != row.user)
            std::fprintf(
                stderr, "%08x: user %d, expected %d\n", row.word, form->real_fp_env, row.user);
        require(form->real_fp_env == row.user);
    }
}

/* The words the decoder lowers, in the classes that need nothing of the
 * environment, over the whole encoding space of the classes: bits 31 to 10 in
 * every combination, with the destination v0 and the source v1. The low
 * three bits of the field that is Rm in most classes (and an immediate's
 * low bits in the others) take the values 0 and 1: v1 is the register the
 * fills give the saturating values, so the word that takes it for both its
 * operands saturates where it can. */
[[nodiscard]] std::vector<std::uint32_t> environment_free_words() {
    const auto host = uml::cpu::host_capabilities();
    std::vector<std::uint32_t> words;
    for (std::uint64_t fields = 0; fields < (std::uint64_t{1} << 22); ++fields) {
        const auto word = static_cast<std::uint32_t>(fields << 10U) | (1U << 5U);
        if (((word >> 16) & 7U) > 1U)
            continue;
        if ((word & 0x0e00'0000U) != 0x0e00'0000U && (word & 0xff00'0000U) != 0xce00'0000U)
            continue;
        const auto form = v2::decode_fp(word, host);
        if (form && !form->real_fp_env)
            words.push_back(word);
    }
    return words;
}

/* The proof of the table: every word of the environment-free classes, from
 * the whole encoding space, runs as the only word of its unit under every
 * FPCR with inputs that saturate and inputs that raise each flag, and the
 * guest's FPSR and the vectors it leaves are the gadget engine's. */
void each_environment_free_word_matches_the_gadget_engine() {
    const auto words = environment_free_words();
    require(words.size() > 500);
    std::size_t runs = 0;
    for (std::size_t first = 0; first < words.size(); first += 24) {
        const auto count = std::min<std::size_t>(24, words.size() - first);
        runs += require_words_match_the_gadget_engine_cold(
            std::span{words}.subspan(first, count), "free");
    }
    std::fprintf(stderr, "free: %zu words, %zu runs\n", words.size(), runs);
}

/* The flags a dispatch set up (the vectors, the guest's FP environment), as
 * the executor left them after each dispatch of a run that the row drives
 * block by block, so that it can change a vCPU's state, switch vCPUs, end the
 * run and begin it again between two dispatches. */
constexpr std::uint64_t vectors_flag = std::uint64_t{1} << v2::vectors_flag_bit;
constexpr std::uint64_t environment_flag = std::uint64_t{1} << v2::native_fp_flag_bit;
constexpr std::uint64_t no_unit = ~std::uint64_t{0};

class Driver final {
public:
    explicit Driver(std::size_t arena = 0) : executor_{make_executor(arena)} {}

    void begin(const Machine& machine, const arm64::CpuState& cpu) {
        generation_ = machine.generation();
        require(executor_.begin_execution(generation_, cpu.pc));
    }

    /* One dispatch: the flags it ran with, or `no_unit` where it entered no
	 * unit (a word v2 does not lower, as an SVC). */
    [[nodiscard]] std::uint64_t step(arm64::CpuState& cpu) {
        const auto before = executor_.cache_validation_diagnostics();
        std::size_t executed = 0;
        event = executor_.run_block(cpu, memory_, generation_, executed);
        const auto after = executor_.cache_validation_diagnostics();
        resets = after.arena_resets - before.arena_resets + after.v2_unit_pool_resets -
            before.v2_unit_pool_resets;
        return after.v2_dispatches == before.v2_dispatches ? no_unit : after.v2_dispatch_flags;
    }

    void end() {
        executor_.end_execution();
    }

    Event event{};
    /* The caches recycled by the last dispatch. */
    std::uint64_t resets{};

private:
    JitExecutor executor_;
    StaticGuestMemory memory_;
    unsigned long generation_{};
};

constexpr std::uint32_t mov_v0_v1 = 0x4ea1'1c20U; // mov v0.16b, v1.16b
constexpr std::uint32_t sqadd_v0 = 0x4ea2'0c20U; // sqadd v0.4s, v1.4s, v2.4s
constexpr std::uint32_t fadd_d0 = 0x1e62'2820U; // fadd d0, d1, d2
constexpr std::uint32_t add_v0 = 0x4ea1'8400U; // add v0.4s, v0.4s, v1.4s
constexpr std::uint64_t unit_bytes = 8;

/* The program of `first`, a word of a unit of its own, and `integer` units of
 * an add each (every unit ends at its branch, so a dispatch apiece the first
 * time through), then the SVC. */
[[nodiscard]] std::vector<std::uint32_t> unit_chain(std::uint32_t first, unsigned integer) {
    std::vector<std::uint32_t> words{first, branch_next};
    for (unsigned index = 0; index < integer; ++index) {
        words.push_back(add_x0_one);
        words.push_back(branch_next);
    }
    words.push_back(svc);
    return words;
}

/* Every dispatch of the run, until it ends with an event that is not a
 * continued run; `state` is left as the run left it, the environment given
 * back. */
[[nodiscard]] std::vector<std::uint64_t> run_dispatches(
    Driver& driver, const Machine& machine, arm64::CpuState& cpu, std::size_t limit = 128) {
    std::vector<std::uint64_t> flags;
    driver.begin(machine, cpu);
    for (std::size_t block = 0; block < limit; ++block) {
        const auto set_up = driver.step(cpu);
        if (set_up != no_unit)
            flags.push_back(set_up);
        if (driver.event != Event::continued)
            break;
    }
    driver.end();
    return flags;
}

constexpr unsigned vector_window = 16;

/* A unit that holds the guest's vectors leaves them loaded for the next
 * dispatches: an integer unit that follows it, from the dispatcher, is entered
 * with them, so that a unit it chains to that needs them does not leave at its
 * entry. The window ends after sixteen such dispatches, and the next one
 * sets up nothing again. The vectors in CpuState are what the guest's are after
 * each of them, which is what a helper, a fault, a signal frame and an
 * ahead-of-time step read. */
void the_vectors_stay_loaded_for_the_dispatches_after_a_unit_that_held_them() {
    const auto words = unit_chain(mov_v0_v1, vector_window + 3);
    Machine machine{next_generation++, words};
    auto cpu = fp_state(0);
    Driver driver;
    driver.begin(machine, cpu);
    std::vector<std::uint64_t> flags;
    for (unsigned dispatch = 0; dispatch < vector_window + 4; ++dispatch) {
        const auto set_up = driver.step(cpu);
        require(set_up != no_unit);
        flags.push_back(set_up);
        /* Committed at every dispatch's end: v0 is v1 from the first. */
        require(std::memcmp(cpu.vectors[0].bytes.data(), cpu.vectors[1].bytes.data(), 16) == 0);
        if (dispatch == 0)
            cpu.fp_dirty = false;
        else if (dispatch == 1)
            /* The vectors of the dispatch are the image's: it is dirty
			 * again. */
            require(cpu.fp_dirty);
    }
    driver.end();
    require(flags[0] == vectors_flag);
    for (unsigned dispatch = 1; dispatch <= vector_window; ++dispatch)
        require(flags[dispatch] == vectors_flag);
    require(flags[vector_window + 1] == 0);
    require(flags[vector_window + 2] == 0);
    require(!cpu.gadget_fp_active);
}

/* The guest's FP environment, once installed, is advertised with the vectors
 * to the dispatches of the window, and to nothing else: not after the window
 * (the flag implies loaded vectors), not in the AArch32 engine's Standard
 * mode, which the guest's FPCR does not describe, and a unit that needs the
 * environment and finds the Standard mode installed starts the guest's. */
void the_environment_that_is_installed_is_advertised_with_the_vectors() {
    /* A unit that needs it, then integer units. */
    {
        const auto words = unit_chain(fadd_d0, vector_window + 3);
        Machine machine{next_generation++, words};
        auto cpu = fp_state(0);
        Driver driver;
        driver.begin(machine, cpu);
        std::vector<std::uint64_t> flags;
        for (unsigned dispatch = 0; dispatch < vector_window + 4; ++dispatch) {
            flags.push_back(driver.step(cpu));
            /* The environment stays installed after the window. */
            require(cpu.gadget_fp_active);
        }
        driver.end();
        require(!cpu.gadget_fp_active);
        for (unsigned dispatch = 0; dispatch <= vector_window; ++dispatch)
            require(flags[dispatch] == (vectors_flag | environment_flag));
        require(flags[vector_window + 1] == 0);
        require(flags[vector_window + 2] == 0);
    }
    /* A unit that holds the vectors only leaves no environment to
	 * advertise (five units of the chain and the SVC that ends it, which v2
	 * lowers to a unit of its own, inside the window). */
    {
        const auto words = unit_chain(mov_v0_v1, 4);
        Machine machine{next_generation++, words};
        auto cpu = fp_state(0);
        Driver driver;
        const auto flags = run_dispatches(driver, machine, cpu);
        require(flags.size() == 6);
        for (const auto set_up : flags)
            require(set_up == vectors_flag);
    }
    /* An environment that a legacy block or an ahead-of-time step left
	 * installed is the guest's: it goes with the vectors. */
    {
        const auto words = unit_chain(mov_v0_v1, 4);
        Machine machine{next_generation++, words};
        auto cpu = fp_state(0x0040'0000);
        arm64::activate_native_fp_environment(cpu);
        Driver driver;
        const auto flags = run_dispatches(driver, machine, cpu);
        require(flags.size() == 6);
        for (const auto set_up : flags)
            require(set_up == (vectors_flag | environment_flag));
        require(!cpu.gadget_fp_active);
    }
    /* The Standard mode that a fast AArch32 block leaves installed is not
	 * handed to a unit. */
    {
        const auto words = unit_chain(mov_v0_v1, 4);
        Machine machine{next_generation++, words};
        auto cpu = fp_state(0x0040'0000);
        arm64::activate_native_fp_environment(cpu);
        cpu.a32_fp_standard = 1;
        Driver driver;
        const auto flags = run_dispatches(driver, machine, cpu);
        require(flags.size() == 6);
        for (const auto set_up : flags)
            require(set_up == vectors_flag);
    }
    /* A unit that needs the environment, entered with the Standard mode
	 * installed, rounds as the guest's FPCR says (toward zero: 1.0 plus
	 * three quarters of an ulp is 1.0), and says so in the guest's FPSR. */
    {
        const std::vector<std::uint32_t> words{fadd_d0, branch_next, svc};
        Machine machine{next_generation++, words};
        auto cpu = fp_state(0x00c0'0000);
        const std::uint64_t one = 0x3ff0'0000'0000'0000ULL;
        const std::uint64_t three_quarters_of_an_ulp = 0x3ca8'0000'0000'0000ULL;
        std::memcpy(cpu.vectors[1].bytes.data(), &one, sizeof(one));
        std::memcpy(cpu.vectors[2].bytes.data(), &three_quarters_of_an_ulp,
            sizeof(three_quarters_of_an_ulp));
        arm64::activate_native_fp_environment(cpu);
        /* What an AArch32 block does: the host's FPCR is the Standard
		 * value (nearest, no flush) and the environment says so. */
        const std::uint64_t standard = 0;
        __asm__ volatile("msr fpcr, %0" : : "r"(standard) : "memory");
        cpu.a32_fp_standard = 1;
        Driver driver;
        const auto flags = run_dispatches(driver, machine, cpu);
        require(!flags.empty() && flags[0] == (vectors_flag | environment_flag));
        std::uint64_t sum = 0;
        std::memcpy(&sum, cpu.vectors[0].bytes.data(), sizeof(sum));
        require(sum == one);
        require((cpu.fpsr & 0x10U) != 0);
    }
}

/* A window belongs to the run, the vCPU and the cache that opened it: a unit
 * with no SIMD&FP word never loads the deferred image of a thread that has
 * none, nor marks another vCPU's image dirty, and the next run begins with
 * nothing set up. */
void the_window_ends_with_the_run_the_vcpu_and_the_cache() {
    const auto words = unit_chain(mov_v0_v1, 12);
    /* The image of the thread is deferred after the window was opened (a
	 * context switch in the guest): the next integer unit does not load
	 * it. */
    {
        Machine machine{next_generation++, words};
        auto cpu = fp_state(0);
        Driver driver;
        driver.begin(machine, cpu);
        require(driver.step(cpu) == vectors_flag);
        std::array<std::byte, sizeof(cpu.vectors)> image{};
        cpu.defer_fp_load(image.data(), 0, 0, 0xffff'ffffU);
        const auto set_up = driver.step(cpu);
        driver.end();
        require(set_up == 0);
        require(!cpu.fp_loaded && !cpu.fp_dirty);
    }
    /* Another vCPU, with its image loaded, entered at an integer unit. */
    {
        Machine machine{next_generation++, words};
        auto first = fp_state(0);
        auto second = fp_state(0);
        second.pc = code_base + 2 * unit_bytes;
        second.fp_dirty = false;
        Driver driver;
        driver.begin(machine, first);
        require(driver.step(first) == vectors_flag);
        require(driver.step(first) == vectors_flag);
        const auto set_up = driver.step(second);
        driver.end();
        require(set_up == 0);
        require(!second.fp_dirty);
    }
    /* A live native FP owner must be committed before the next vCPU runs. */
    {
        constexpr std::uint32_t fdiv = 0x1e62'1820U; // fdiv d0, d1, d2
        constexpr std::uint32_t dzc = 1U << 1;
        const auto read_host_fp = [] {
            std::array<std::uint64_t, 2> value{};
            asm volatile("mrs %0, fpcr\n\tmrs %1, fpsr" : "=r"(value[0]), "=r"(value[1]));
            return value;
        };
        const auto host_fp = read_host_fp();
        Machine machine{next_generation++, unit_chain(fdiv, 2)};
        auto first = fp_state(1U << 22);
        put_low(first, 1, bits_of(1.0));
        put_low(first, 2, bits_of(0.0));
        auto second = fp_state(0, 0x10U);
        second.pc = code_base + unit_bytes;
        Driver driver;
        driver.begin(machine, first);
        require(driver.step(first) == (vectors_flag | environment_flag));
        require(first.gadget_fp_active);
        require((read_host_fp()[1] & dzc) != 0);
        require(driver.step(second) == 0);
        require(!first.gadget_fp_active && (first.fpsr & dzc) != 0);
        require(!second.gadget_fp_active && second.fpsr == 0x10U);
        require(read_host_fp() == host_fp);
        driver.end();
    }
    /* The run ends and another begins on the same vCPU. */
    {
        Machine machine{next_generation++, words};
        auto cpu = fp_state(0);
        Driver driver;
        driver.begin(machine, cpu);
        require(driver.step(cpu) == vectors_flag);
        driver.end();
        cpu.fp_dirty = false;
        driver.begin(machine, cpu);
        const auto set_up = driver.step(cpu);
        driver.end();
        require(set_up == 0);
        require(!cpu.fp_dirty);
    }
}

/* A cache that is recycled (a full arena here) ends the window with the
 * units it held: the next dispatch, of a unit compiled after the recycling,
 * sets up nothing until a unit that holds the vectors is entered. */
void a_recycled_cache_ends_the_window() {
    /* The arena recycles after a fixed number of units, which a period of
	 * seven leaves to fall on an integer unit. */
    constexpr unsigned repeats = 180;
    constexpr unsigned period = 7;
    std::vector<std::uint32_t> words;
    for (unsigned repeat = 0; repeat < repeats; ++repeat) {
        words.insert(words.end(), {mov_v0_v1, branch_next});
        for (unsigned index = 1; index < period; ++index)
            words.insert(words.end(), {add_x0_one, branch_next});
    }
    words.push_back(svc);
    Machine machine{next_generation++, words, data_pages, true, 3};
    auto cpu = fp_state(0);
    Driver driver{16 * 1024};
    driver.begin(machine, cpu);
    bool warm = false;
    std::size_t recycled_integer_units = 0;
    for (std::size_t block = 0; block < period * repeats + 8; ++block) {
        const auto unit = (cpu.pc - code_base) / unit_bytes;
        /* The SVC after the last repeat falls on the period's first place,
         * and is no unit that holds the vectors. */
        const bool vectors_unit = unit % period == 0 && unit < period * repeats;
        const auto set_up = driver.step(cpu);
        if (set_up == no_unit)
            break;
        if (driver.resets != 0) {
            warm = false;
            recycled_integer_units += !vectors_unit;
        }
        if (vectors_unit)
            warm = true;
        require(set_up == (warm ? vectors_flag : 0));
        if (driver.event != Event::continued)
            break;
    }
    driver.end();
    require(recycled_integer_units > 1);
}

/* Check committed vector and FP status across a helper, a fault, and SVC. */
void a_terminal_exit_in_the_window_preserves_architectural_state() {
    /* The vectors of the guest: lanes that saturate. */
    auto initial = fp_state(0);
    for (unsigned lane = 0; lane < 4; ++lane) {
        const std::uint32_t saturating = 0x7fff'ffffU;
        const std::uint32_t one = 1;
        std::memcpy(initial.vectors[1].bytes.data() + 4U * lane, &saturating, 4);
        std::memcpy(initial.vectors[2].bytes.data() + 4U * lane, &one, 4);
    }
    initial.registers[6] = unmapped;
    const std::uint32_t load = 0xf940'00c5U; // ldr x5, [x6]
    for (const auto saturating : {sqadd_v0, fadd_d0}) {
        for (const auto end : {load, svc}) {
            std::vector<std::uint32_t> words{saturating, branch_next};
            for (unsigned index = 0; index < 3; ++index)
                words.insert(words.end(), {add_x0_one, branch_next});
            words.push_back(end);
            words.push_back(svc);
            const auto result = compare_with_gadgets(words, initial);
            if (saturating == sqadd_v0)
                require((result.cpu.fpsr & 0x0800'0000U) != 0);
        }
    }
    /* A load across a page end goes to the helper and the run goes on. */
    {
        auto crossing = initial;
        crossing.registers[6] = data_base + page - 4;
        std::vector<std::uint32_t> words{sqadd_v0, branch_next};
        words.insert(words.end(), {add_x0_one, branch_next});
        words.insert(words.end(), {load, branch_next});
        words.insert(words.end(), {add_x0_one, branch_next, svc});
        const auto result = compare_with_gadgets(words, crossing);
        require((result.cpu.fpsr & 0x0800'0000U) != 0);
        require(result.v2_counts.terminals > 0);
    }
    /* The window's second pass: the loop chains its units, so that a fault
	 * leaves the vectors that the chain computed. */
    {
        auto loop = initial;
        loop.registers[7] = 4;
        const std::vector<std::uint32_t> words{
            add_v0, // add v0.4s, v0.4s, v1.4s
            branch_next,
            add_x0_one,
            0xd100'04e7U, // sub x7, x7, #1
            0xb5ff'ff87U, // cbnz x7, -16 (to the add of v0)
            load, // ldr x5, [x6]
            svc,
        };
        const auto result = compare_with_gadgets(words, loop);
        require(result.event == Event::memory_fault);
    }
}

} // namespace

int main(int argc, char** argv) {
    if (argc > 1)
        only_row = argv[1];
    const uml::testing::RuntimeTestRoute runtime_route;
    require(arm64::set_jit_cache_budget(256U * 1024U * 1024U, 2));
    require(jit_available() == 1);
    std::signal(SIGABRT, &report_row);
    ROW(every_class_matches_the_legacy_backend_under_each_fp_environment);
    ROW(general_registers_of_the_words_follow_the_guest_map);
    ROW(an_enabled_floating_point_trap_runs_each_word_as_a_unit_of_its_own);
    ROW(a_trapped_or_committed_word_leaves_what_the_legacy_backend_leaves);
    ROW(a_word_with_a_memory_access_under_a_trap_runs_as_a_unit_of_its_own);
    ROW(a_trapped_word_ages_a_held_reservation_once);
    ROW(vectors_and_the_fp_environment_survive_a_refill_and_a_terminal);
    ROW(a_unit_ends_before_a_word_it_does_not_lower);
    ROW(every_simd_and_fp_access_form_matches_the_legacy_backend);
    ROW(simd_accesses_across_a_page_end_are_the_legacy_backends);
    ROW(a_misaligned_sp_is_the_alignment_fault_for_every_simd_form);
    ROW(a_simd_access_to_an_unmapped_page_faults_at_its_word);
    ROW(a_unit_with_simd_stores_is_tracked_while_a_reservation_is_held);
    ROW(streaming_bitmask_immediates_reject_every_reserved_field);
    ROW(cross_domain_producers_feed_their_successors);
    ROW(wrapped_vector_tables_read_aliased_inputs_before_committing);
    ROW(narrowing_an_aliased_vector_preserves_only_the_defined_half);
    ROW(vector_lane_operations_read_the_original_aliased_vector);
    ROW(zero_compares_emit_the_canonical_rm);
    ROW(the_classification_names_the_users_of_the_environment);
    ROW(the_crypto_exemption_names_the_sha512_and_sha3_words_only);
    ROW(the_classification_of_the_extension_words_is_the_documented_one);
    ROW(each_word_that_needs_the_environment_matches_the_gadget_engine);
    ROW(each_environment_free_word_matches_the_gadget_engine);
    ROW(the_vectors_stay_loaded_for_the_dispatches_after_a_unit_that_held_them);
    ROW(the_environment_that_is_installed_is_advertised_with_the_vectors);
    ROW(the_window_ends_with_the_run_the_vcpu_and_the_cache);
    ROW(a_recycled_cache_ends_the_window);
    ROW(a_terminal_exit_in_the_window_preserves_architectural_state);
    if (rows_run == 0) {
        std::fprintf(stderr, "no row matches \"%s\"\n", only_row);
        return 1;
    }
    return 0;
}
