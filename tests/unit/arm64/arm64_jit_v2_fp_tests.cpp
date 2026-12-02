// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * The v2 backend's floating-point and Advanced SIMD words: the same guest
 * programs run by an executor with the v2 backend and by one with the legacy
 * backend, which must leave the same registers, vectors, FPCR, FPSR, event
 * and retired count, cold and again from the cache. Each row also states
 * that v2 lowered and ran the words, so that a program the legacy backend ran
 * for both would not pass.
 */
#include "arm64_jit_v2_rows.hpp"

#include "cpu/arm64/detail/floating_complex.hpp"
#include "cpu/arm64/jit/v2/v2_compiler.hpp"
#include "cpu/arm64/jit/v2/v2_fp.hpp"

#include <cstring>

using namespace uml::emulator::tests;

namespace {

using namespace v2_rows;
namespace v2 = uml::cpu::arm64::jit::v2;

/* The program of every class v2 lowers: scalar and vector floating point,
 * conversions, compares, the integer SIMD arithmetic, shifts, permutes and
 * moves, and the cryptographic words, with registers of the whole file. */
const std::vector<std::uint32_t> &every_class()
{
	static const std::vector<std::uint32_t> words = [] {
		std::vector<std::uint32_t> list{
			0x1e62'2820,  // fadd d0, d1, d2
			0x1e25'3883,  // fsub s3, s4, s5
			0x1e68'08e6,  // fmul d6, d7, d8
			0x1e6b'1949,  // fdiv d9, d10, d11
			0x1f4e'3dac,  // fmadd d12, d13, d14, d15
			0x1f32'ce30,  // fnmsub s16, s17, s18, s19
			0x1e61'c2b4,  // fsqrt d20, d21
			0x1e60'c2f6,  // fabs d22, d23
			0x1e21'4338,  // fneg s24, s25
			0x1e7c'4b7a,  // fmax d26, d27, d28
			0x1e3f'7bdd,  // fminnm s29, s30, s31
			0x1e64'4020,  // frintn d0, d1
			0x1e27'4062,  // frintx s2, s3
			0x1e62'40a4,  // fcvt s4, d5
			0x1e22'c0e6,  // fcvt d6, s7
			0x1e23'c128,  // fcvt h8, s9
			0x1e6e'100a,  // fmov d10, #1.0
			0x1e20'418b,  // fmov s11, s12
			0x1e61'2000,  // fcmp d0, d1
			0x1e23'2050,  // fcmpe s2, s3
			0x1e65'0484,  // fccmp d4, d5, #4, eq
			0x1e68'bce6,  // fcsel d6, d7, d8, lt
			0x1e38'0020,  // fcvtzs w0, s1
			0x9e79'0041,  // fcvtzu x1, d2
			0x9e60'0062,  // fcvtns x2, d3
			0x1e22'0064,  // scvtf s4, w3
			0x9e63'0085,  // ucvtf d5, x4
			0x5ee1'b8e6,  // fcvtzs d6, d7
			0x9e66'0105,  // fmov x5, d8
			0x9e67'00c9,  // fmov d9, x6
			0x1e26'0147,  // fmov w7, s10
			0x1e27'010b,  // fmov s11, w8
			0x9e58'e189,  // fcvtzs x9, d12, #8
			0x9e42'c14d,  // scvtf d13, x10, #16
			0x4e22'd420,  // fadd v0.4s, v1.4s, v2.4s
			0x6e65'dc83,  // fmul v3.2d, v4.2d, v5.2d
			0x4e28'cce6,  // fmla v6.4s, v7.4s, v8.4s
			0x4f8b'1949,  // fmla v9.4s, v10.4s, v11.s[2]
			0x6e2e'd5ac,  // faddp v12.4s, v13.4s, v14.4s
			0x7e70'da0f,  // faddp d15, v16.2d
			0x6e30'fa51,  // fmaxv s17, v18.4s
			0x4e35'e693,  // fcmeq v19.4s, v20.4s, v21.4s
			0x4ee0'caf6,  // fcmgt v22.2d, v23.2d, #0.0
			0x4ea1'db38,  // frecpe v24.4s, v25.4s
			0x6ea1'db7a,  // frsqrte v26.4s, v27.4s
			0x4ea1'bb7a,  // fcvtzs v26.4s, v27.4s
			0x4e61'dbbc,  // scvtf v28.2d, v29.2d
			0x0e61'6bfe,  // fcvtn v30.2s, v31.2d
			0x0e61'7820,  // fcvtl v0.2d, v1.2s
			0x4e21'8862,  // frintn v2.4s, v3.4s
			0x4ee0'f8a4,  // fabs v4.2d, v5.2d
			0x4e22'8420,  // add v0.16b, v1.16b, v2.16b
			0x6e65'8483,  // sub v3.8h, v4.8h, v5.8h
			0x4ea6'9ca4,  // mul v4.4s, v5.4s, v6.4s
			0x4e29'1d07,  // and v7.16b, v8.16b, v9.16b
			0x4eac'1d6a,  // orr v10.16b, v11.16b, v12.16b
			0x6e2f'1dcd,  // eor v13.16b, v14.16b, v15.16b
			0x4e72'1e30,  // bic v16.16b, v17.16b, v18.16b
			0x6e75'1e93,  // bsl v19.16b, v20.16b, v21.16b
			0x6eb8'8ef6,  // cmeq v22.4s, v23.4s, v24.4s
			0x4e60'8b59,  // cmgt v25.8h, v26.8h, #0
			0x6e3d'379b,  // cmhi v27.16b, v28.16b, v29.16b
			0x4f23'57fe,  // shl v30.4s, v31.4s, #3
			0x6f79'0420,  // ushr v0.2d, v1.2d, #7
			0x4f3b'0462,  // sshr v2.4s, v3.4s, #5
			0x6f29'54a4,  // sli v4.4s, v5.4s, #9
			0x6f1e'14e6,  // usra v6.8h, v7.8h, #2
			0x0f0c'8528,  // shrn v8.8b, v9.8h, #4
			0x4eac'0d6a,  // sqadd v10.4s, v11.4s, v12.4s
			0x7e2f'0dcd,  // uqadd b13, b14, b15
			0x6eb2'b630,  // sqrdmulh v16.4s, v17.4s, v18.4s
			0x4e31'ba93,  // addv b19, v20.16b
			0x6e30'3ad5,  // uaddlv h21, v22.16b
			0x4ea0'bb17,  // abs v23.4s, v24.4s
			0x6ee0'bb59,  // neg v25.2d, v26.2d
			0x4e20'5b9b,  // cnt v27.16b, v28.16b
			0x4ea0'0bdd,  // rev64 v29.4s, v30.4s
			0x0e21'281f,  // xtn v31.8b, v0.8h
			0x2f10'a441,  // uxtl v1.4s, v2.4h
			0x0ea5'0083,  // saddl v3.2d, v4.2s, v5.2s
			0x2ea8'c0e6,  // umull v6.2d, v7.2s, v8.2s
			0x4eab'9549,  // mla v9.4s, v10.4s, v11.4s
			0x4e8e'39ac,  // zip1 v12.4s, v13.4s, v14.4s
			0x4e51'5a0f,  // uzp2 v15.8h, v16.8h, v17.8h
			0x4e14'2a72,  // trn1 v18.16b, v19.16b, v20.16b
			0x6e17'2ad5,  // ext v21.16b, v22.16b, v23.16b, #5
			0x4e1b'2338,  // tbl v24.16b, {v25.16b, v26.16b}, v27.16b
			0x4e04'0c3c,  // dup v28.4s, w1
			0x4e0e'07dd,  // dup v29.8h, v30.h[3]
			0x4e0c'1c5f,  // ins v31.s[1], w2
			0x6e18'0420,  // ins v0.d[1], v1.d[0]
			0x0e07'3c43,  // umov w3, v2.b[3]
			0x4e0a'2c64,  // smov x4, v3.h[2]
			0x4f07'07e4,  // movi v4.4s, #0xff
			0x6f03'07e5,  // mvni v5.4s, #0x7f
			0x6f03'f606,  // fmov v6.2d, #1.0
			0x6e60'5907,  // rbit v7.16b, v8.16b
			0x4ea0'4949,  // cls v9.4s, v10.4s
			0x6ea0'498b,  // clz v11.4s, v12.4s
			0x0f20'a5cd,  // sxtl v13.2d, v14.2s
			0x0ef1'e20f,  // pmull v15.1q, v16.1d, v17.1d
			0x4e28'4a72,  // aese v18.16b, v19.16b
			0x5e16'42b4,  // sha256h q20, q21, v22.4s
			0x5e19'0317,  // sha1c q23, s24, v25.4s
		};
		list.push_back(svc);
		return list;
	}();
	return words;
}

void every_class_matches_the_legacy_backend_under_each_fp_environment()
{
	const auto &words = every_class();
	constexpr std::uint32_t flush = 1U << 24;
	constexpr std::uint32_t default_nan = 1U << 25;
	const std::uint32_t environments[]{
		0,
		flush,
		1U << 22,                  /* round towards plus infinity */
		3U << 22,                  /* round towards zero */
		flush | default_nan,
		1U << 26,                  /* the alternative half precision */
	};
	for (const auto fpcr : environments) {
		const auto initial = fp_state(fpcr, 0x80U);
		const auto runs = twice(words, initial);
		const auto &result = runs.v2_cold;
		require(result.event == Event::system_call);
		require(result.executed == words.size());
		require_v2_ran_warm(runs, words.size() - 1);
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
void general_registers_of_the_words_follow_the_guest_map()
{
	const std::vector<std::uint32_t> words{
		0x9e66'0032,  // fmov x18, d1
		0x9e67'02e2,  // fmov d2, x23
		0x0e0c'3c3c,  // umov w28, v1.s[1]
		0x4e04'0fa0,  // dup v0.4s, w29
		0x9e62'0301,  // scvtf d1, x24
		0x9e78'0079,  // fcvtzs x25, d3
		0x9eae'0052,  // fmov x18, v2.d[1]
		0x4e18'1f43,  // ins v3.d[1], x26
		0x9e67'03e0,  // fmov d0, xzr
		0x9e66'001f,  // fmov xzr, d0
		0x9e62'03e0,  // scvtf d0, xzr
		0x4e08'0fe0,  // dup v0.2d, xzr
		0x9e78'001f,  // fcvtzs xzr, d0
		0x0e0c'3c1f,  // umov wzr, v0.s[1]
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
	const auto runs = twice(words, cpu);
	const auto &result = runs.v2_cold;
	require(result.event == Event::system_call);
	require_v2_ran_warm(runs, words.size() - 1);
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
 * on the legacy backend. */
void enabled_floating_point_traps_leave_the_words_to_the_legacy_backend()
{
	const std::vector<std::uint32_t> words{
		0x1e62'2820,  // fadd d0, d1, d2
		0x1e62'0820,  // fmul d0, d1, d2
		svc,
	};
	/* Invalid operation trapped (bit 8). */
	const auto cpu = fp_state(1U << 8);
	const auto result = both(words, cpu);
	require(result.v2.v2_counts.units == 0);
	require(result.v2.v2_counts.guest_instructions == 0);
}

/* The vectors and the FP environment are the guest's across the helpers a
 * memory access takes: a refill, and the terminal exit of an access that
 * crosses a page. */
void vectors_and_the_fp_environment_survive_a_refill_and_a_terminal()
{
	const std::vector<std::uint32_t> words{
		0x1e62'0820,  // fmul d0, d1, d2        (d1 is a denormal: IDC with FZ)
		0xf94000e5,   // ldr x5, [x7]           (a refill)
		0x4ea1'1c28U, // mov v8.16b, v1.16b
		0x4e22'8429U, // add v9.16b, v1.16b, v2.16b
		0xf9400106,   // ldr x6, [x8]           (across the page end: the terminal)
		0x1e62'0823,  // fmul d3, d1, d2
		0x4ea0'1c0aU, // mov v10.16b, v0.16b
		0x0e20'8400U, // add v0.8b, v0.8b, v0.8b
		svc,
	};
	auto cpu = fp_state(1U << 24);
	cpu.registers[7] = data_base + 0x40;
	cpu.registers[8] = data_base + page - 4;
	const auto runs = twice(words, cpu);
	const auto &result = runs.v2_cold;
	require(result.event == Event::system_call);
	require(result.executed == words.size());
	/* The unit of eight, and after the terminal the unit of the three words
	 * behind the crossing access. */
	require_v2_ran(result, 11);
	require(result.v2_counts.units == 2);
	require(result.v2_counts.refills >= 1);
	require(result.v2_counts.terminals == 1);
	/* FZ flushed the denormal input: IDC. */
	require((result.cpu.fpsr & 0x80U) != 0);
	require(runs.v2_warm.v2_counts.terminals == 1);
}

/* A word the legacy backend runs ends the unit before it, and the legacy
 * block that begins there runs to its end: the registers and the environment
 * pass between the two. */
void a_unit_ends_before_a_floating_point_word_it_does_not_lower()
{
	const std::vector<std::uint32_t> words{
		0x1e62'2820,  // fadd d0, d1, d2
		0x1e7e'0001,  // fjcvtzs w1, d0         (the legacy backend's)
		0x1e62'0820,  // fmul d0, d1, d2
		svc,
	};
	const auto cpu = fp_state(1U << 24);
	const auto runs = twice(words, cpu);
	const auto &result = runs.v2_cold;
	require(result.event == Event::system_call);
	require(result.v2_counts.guest_instructions == 1);
	require(result.v2_counts.units == 1);
	require(result.v2_counts.refused == 0);
}

/* FJCVTZS, FCADD and FCMLA: the legacy backend translates them with more
 * than their registers renamed, which v2 does not do yet. */
[[nodiscard]] bool left_to_the_legacy_backend_by_design(std::uint32_t word)
{
	return (word & 0xffff'fc00U) == 0x1e7e'0000U ||
	       uml::cpu::arm64::detail::decode_floating_complex(word).recognized;
}

/* The decision of v2 is the legacy backend's: over words made by changing a
 * few bits of the words of every class, and over words of the class at
 * random, on each profile, v2 lowers a word only when the legacy backend
 * translates it, and the legacy backend translates no word that v2 refuses
 * but for those it leaves to it by design. */
void the_lowering_decision_is_the_legacy_backends_over_the_class()
{
	std::uint64_t seed = 0x2545'f491'4f6c'dd1dULL;
	const auto next = [&seed] {
		seed ^= seed << 13;
		seed ^= seed >> 7;
		seed ^= seed << 17;
		return seed;
	};
	std::size_t lowered = 0;
	std::size_t refused = 0;
	std::size_t by_design = 0;
	const auto check = [&](std::uint32_t word) {
		const auto form = v2::decode_fp(word, uml::cpu::host_capabilities());
		require(v2::lowers(word) == form.has_value());
		const auto legacy = legacy_translation(word);
		if (form) {
			if (!legacy.translated)
				std::fprintf(stderr, "v2 lowers %08x, legacy does not\n", word);
			require(legacy.translated);
			++lowered;
		} else {
			const bool design = left_to_the_legacy_backend_by_design(word);
			if (legacy.translated && !design)
				std::fprintf(stderr, "legacy lowers %08x, v2 does not\n", word);
			require(!legacy.translated || design);
			by_design += legacy.translated;
			++refused;
		}
	};
	const auto &base = every_class();
	for (const auto &profile : capability_profiles()) {
		const uml::cpu::HostCapabilitiesScope scope{profile};
		for (std::size_t round = 0; round < 40; ++round) {
			for (const auto word : base) {
				if (word == svc)
					continue;
				auto changed = word;
				const unsigned flips = 1U + static_cast<unsigned>(next() % 5U);
				for (unsigned flip = 0; flip < flips; ++flip) {
					unsigned bit = 10U + static_cast<unsigned>(next() % 22U);
					if (bit >= 25U && bit <= 27U)
						bit = 28U;
					changed ^= 1U << bit;
				}
				check(changed);
			}
		}
		for (std::size_t count = 0; count < 10'000; ++count)
			check(static_cast<std::uint32_t>(next()) | 0x0e00'0000U);
	}
	/* The words themselves, on the host's own profile. */
	{
		const uml::cpu::HostCapabilitiesScope scope{
			uml::platform::apple::probed_host_capabilities()};
		for (const auto word : base)
			if (word != svc) {
				require(v2::lowers(word));
				require(legacy_translation(word).translated);
			}
	}
	require(lowered != 0 && refused != 0 && by_design != 0);
}


/* The load and store words of the SIMD&FP registers and, beside them, a few
 * of the integer and prefetch forms. */
const std::vector<std::uint32_t> &every_access_form_list()
{
	static const std::vector<std::uint32_t> words{
			0x3d40'0020,  // ldr b0, [x1]
			0x7d40'0421,  // ldr h1, [x1, #2]
			0xbd40'0422,  // ldr s2, [x1, #4]
			0xfd40'0423,  // ldr d3, [x1, #8]
			0x3dc0'0424,  // ldr q4, [x1, #16]
			0x3d00'8025,  // str b5, [x1, #32]
			0x7d00'4426,  // str h6, [x1, #34]
			0xbd00'2427,  // str s7, [x1, #36]
			0xfd00'1428,  // str d8, [x1, #40]
			0x3d80'0c29,  // str q9, [x1, #48]
			0x3cc1'1026,  // ldur q6, [x1, #17]
			0xfc1f'7027,  // stur d7, [x1, #-9]
			0x3cc1'0c28,  // ldr q8, [x1, #16]!
			0xfc40'8429,  // ldr d9, [x1], #8
			0x3c9f'0c2a,  // str q10, [x1, #-16]!
			0xbc1f'c42b,  // str s11, [x1], #-4
			0x3ce2'682c,  // ldr q12, [x1, x2]
			0xfc62'782d,  // ldr d13, [x1, x2, lsl #3]
			0x3ce2'582e,  // ldr q14, [x1, w2, uxtw #4]
			0x7c22'782f,  // str h15, [x1, x2, lsl #1]
			0x1c00'0210,  // ldr s16, .+0x40
			0x5c00'0231,  // ldr d17, .+0x44
			0x9c00'0292,  // ldr q18, .+0x50
			0x2d41'5033,  // ldp s19, s20, [x1, #8]
			0x6d41'5835,  // ldp d21, d22, [x1, #16]
			0xad41'6037,  // ldp q23, q24, [x1, #32]
			0xad02'6839,  // stp q25, q26, [x1, #64]
			0xadc1'f03b,  // ldp q27, q28, [x1, #48]!
			0x6c81'783d,  // stp d29, d30, [x1], #16
			0x6c41'0420,  // ldnp d0, d1, [x1, #16]
			0xac01'0c22,  // stnp q2, q3, [x1, #32]
			0x3dc0'07e4,  // ldr q4, [sp, #16]
			0x3d80'03e5,  // str q5, [sp]
			0xad41'1fe6,  // ldp q6, q7, [sp, #32]
			0xadbf'27e8,  // stp q8, q9, [sp, #-32]!
			0x3dc0'030a,  // ldr q10, [x24]
			0x3cc1'0f0b,  // ldr q11, [x24, #16]!
			0x3c81'070c,  // str q12, [x24], #16
			0x4c40'7020,  // ld1 {v0.16b}, [x1]
			0x4c40'a421,  // ld1 {v1.8h, v2.8h}, [x1]
			0x4c40'6823,  // ld1 {v3.4s, v4.4s, v5.4s}, [x1]
			0x4c40'2c26,  // ld1 {v6.2d, v7.2d, v8.2d, v9.2d}, [x1]
			0x4c00'a02a,  // st1 {v10.16b, v11.16b}, [x1]
			0x4c40'882c,  // ld2 {v12.4s, v13.4s}, [x1]
			0x0c40'402e,  // ld3 {v14.8b, v15.8b, v16.8b}, [x1]
			0x4c40'0031,  // ld4 {v17.16b, v18.16b, v19.16b, v20.16b}, [x1]
			0x0c00'4435,  // st3 {v21.4h, v22.4h, v23.4h}, [x1]
			0x0c00'0838,  // st4 {v24.2s, v25.2s, v26.2s, v27.2s}, [x1]
			0x0d40'0c3c,  // ld1 {v28.b}[3], [x1]
			0x4d40'843d,  // ld1 {v29.d}[1], [x1]
			0x4d60'803e,  // ld2 {v30.s, v31.s}[2], [x1]
			0x4d00'4820,  // st1 {v0.h}[5], [x1]
			0x0d00'b021,  // st3 {v1.s, v2.s, v3.s}[1], [x1]
			0x4d40'c024,  // ld1r {v4.16b}, [x1]
			0x4d60'c825,  // ld2r {v5.4s, v6.4s}, [x1]
			0x4d40'ec27,  // ld3r {v7.2d, v8.2d, v9.2d}, [x1]
			0x4d60'e42a,  // ld4r {v10.8h, v11.8h, v12.8h, v13.8h}, [x1]
			0x4cdf'a02e,  // ld1 {v14.16b, v15.16b}, [x1], #32
			0x4cc2'7830,  // ld1 {v16.4s}, [x1], x2
			0x4cc3'7b11,  // ld1 {v17.4s}, [x24], x3
			0x4c9f'23f2,  // st1 {v18.16b, v19.16b, v20.16b, v21.16b}, [sp], #64
			0x4cc5'0bf6,  // ld4 {v22.4s, v23.4s, v24.4s, v25.4s}, [sp], x5
			0x4cd2'7c3a,  // ld1 {v26.2d}, [x1], x18
			0x4c9f'871b,  // st2 {v27.8h, v28.8h}, [x24], #32
			0x0ddf'931d,  // ld1 {v29.s}[1], [x24], #4
			0x4cd2'731e,  // ld1 {v30.16b}, [x24], x18
		0xf9000023,  // str x3, [x1]
		0xf9400025,  // ldr x5, [x1]
		0xa9021023,  // stp x3, x4, [x1, #32]
		0x697f1825,  // ldpsw x5, x6, [x1, #-8]
		0x58000209,  // ldr x9, .+64
		0xd8000020,  // prfm pldl1keep, .+4
		0xf9800000,  // prfm pldl1keep, [x0]
		0xf840082e,  // ldtr x14, [x1]
	};
	return words;
}

/* Every load and store form of the SIMD&FP registers, with every kind of
 * base (a pinned register, SP, one of the frame's): scalar and quad, unsigned
 * and unscaled and indexed and register offsets, literals, pairs, and the
 * structure forms of one to four registers, to a lane and replicating, with
 * their post-index forms. */
void every_simd_and_fp_access_form_matches_the_legacy_backend()
{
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
	const auto runs = twice(words, cpu, false);
	const auto &result = runs.v2_cold;
	require(result.event == Event::system_call);
	require(result.executed == words.size());
	require_v2_ran_warm(runs, words.size() - 1);
	/* The program loaded and stored: the vectors and the data changed. */
	require(std::memcmp(result.cpu.vectors.data(), cpu.vectors.data(),
			    sizeof(cpu.vectors)) != 0);
	Machine fresh{next_generation++, words};
	require(result.data != fresh.data());
}

/* An access that crosses a page runs through the legacy helper, which writes
 * or reads both pages: each of these leaves its unit through the terminal
 * exit, and the words after it run in a unit of their own. */
void simd_accesses_across_a_page_end_are_the_legacy_backends()
{
	const std::vector<std::uint32_t> words{
		0x3d80'00c0,  // str q0, [x6]
		0xad00'08e1,  // stp q1, q2, [x7]
		0x4c40'2103,  // ld1 {v3.16b-v6.16b}, [x8]
		0x3dc0'0129,  // ldr q9, [x9]
		svc,
	};
	auto cpu = fp_state(0);
	cpu.registers[6] = data_base + page - 8;
	cpu.registers[7] = data_base + page - 16;
	cpu.registers[8] = data_base + page - 32;
	cpu.registers[9] = data_base + page - 1;
	const auto runs = twice(words, cpu, false);
	const auto &result = runs.v2_cold;
	require(result.event == Event::system_call);
	require(result.executed == words.size());
	/* The four units of 4, 3, 2 and 1 words, each ended by its first. */
	require_v2_ran(result, 10);
	require(result.v2_counts.units == 4 && result.v2_counts.terminals == 4);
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
void a_misaligned_sp_is_the_alignment_fault_for_every_simd_form()
{
	for (const std::uint32_t word :
	     {0x3d80'03e0U /* str q0, [sp] */, 0xad40'07e0U /* ldp q0, q1, [sp] */,
	      0x4c40'7be0U /* ld1 {v0.4s}, [sp] */,
	      0x0d40'93e1U /* ld1 {v1.s}[1], [sp] */}) {
		auto cpu = fp_state(0);
		cpu.sp = data_base + 0x808;
		const auto result = both({word, svc}, cpu);
		require(result.v2.event == Event::memory_fault);
		require(result.v2.executed == 0);
		require(result.v2.fault_alignment);
		require(result.v2.fault_address == cpu.sp);
		require_v2_ran(result.v2, 1);
		require(result.v2.v2_counts.terminals == 1);
	}
}

/* An access to an unmapped page faults at its own word with nothing retired
 * of it, and a quad store across into one writes neither page. */
void a_simd_access_to_an_unmapped_page_faults_at_its_word()
{
	struct Access final {
		std::uint32_t word;
		std::uint64_t address;
	};
	/* Each access begins in the last mapped page or in the unmapped one. */
	for (const Access access :
	     {Access{0x3dc0'00c0U /* ldr q0, [x6] */, unmapped},
	      Access{0x3dc0'00c0U, unmapped - 8},
	      Access{0x3d80'00c0U /* str q0, [x6] */, unmapped},
	      Access{0x3d80'00c0U, unmapped - 8},
	      Access{0xad00'04c0U /* stp q0, q1, [x6] */, unmapped},
	      Access{0xad00'04c0U, unmapped - 24},
	      Access{0xfd00'00c0U /* str d0, [x6] */, unmapped},
	      Access{0xfd00'00c0U, unmapped - 4}}) {
		auto cpu = fp_state(0);
		cpu.registers[6] = access.address;
		const std::vector<std::uint32_t> words{
			0x1e62'2820,  // fadd d0, d1, d2
			access.word,
			svc,
		};
		const auto result = both(words, cpu);
		require(result.v2.event == Event::memory_fault);
		require(result.v2.executed == 1);
		require(result.v2.cpu.pc == code_base + 4);
		require_v2_ran(result.v2, 2);
		require(result.v2.v2_counts.terminals == 1);
		/* The unmapped page was written by none of it. */
		Machine fresh{next_generation++, words};
		require(result.v2.data == fresh.data());
	}
}

/* A unit with SIMD&FP stores runs as the legacy backend's tracked variant
 * while a reservation is held, and gives the same memory. */
void a_unit_with_simd_stores_is_tracked_while_a_reservation_is_held()
{
	const std::vector<std::uint32_t> words{
		0x1e62'2820,  // fadd d0, d1, d2
		0x3d80'00c0,  // str q0, [x6]
		0xad00'08e1,  // stp q1, q2, [x7]
		0x4c00'7860,  // st1 {v0.4s}, [x3]
		svc,
	};
	auto cpu = fp_state(0);
	cpu.registers[3] = data_base + 0x200;
	cpu.registers[6] = data_base + 0x240;
	cpu.registers[7] = data_base + 0x280;
	arm64::CpuState holder{};
	require(arm64::begin_jit_reservation(holder));
	const auto tracked = both(words, cpu);
	arm64::end_jit_reservation(holder);
	require(tracked.v2.event == Event::system_call);
	require(tracked.v2.v2_counts.units == 1 && tracked.v2.v2_counts.tracked == 1 &&
		tracked.v2.v2_counts.tracked_single == 0 &&
		tracked.v2.v2_counts.dispatches == 0);
	const auto direct = both(words, cpu);
	require(direct.v2.v2_counts.tracked == 0 &&
		direct.v2.v2_counts.dispatches == 1);
	require(direct.v2.data == tracked.v2.data);
	Machine fresh{next_generation++, words};
	require(direct.v2.data != fresh.data());
}


/* The load and store words whose lowering is the ordinary scalar, pair,
 * literal and structure forms, prefetches excepted: they are hints, which v2
 * lowers as the legacy backend does (the hint rows). */
[[nodiscard]] bool ordinary_access_word(std::uint32_t word)
{
	const bool vector = (word & 0x0400'0000U) != 0U;
	if ((word & 0x3a00'0000U) == 0x2800'0000U)
		return true;
	if ((word & 0x3b00'0000U) == 0x1800'0000U)
		return vector || (word >> 30) != 3U;
	/* The cells of bit 21 other than the register offset hold the atomics
	 * and the ordered forms. */
	if ((word & 0x3b00'0000U) == 0x3800'0000U &&
	    (word & 0x0020'0000U) != 0U && ((word >> 10) & 3U) != 2U)
		return false;
	if ((word & 0x3b00'0000U) == 0x3800'0000U ||
	    (word & 0x3b00'0000U) == 0x3900'0000U)
		return vector || ((word >> 30) != 3U || ((word >> 22) & 3U) != 2U);
	return vector && ((word & 0xbf20'0000U) == 0x0c00'0000U ||
			  (word & 0xbf80'0000U) == 0x0d00'0000U ||
			  (word & 0xbf80'0000U) == 0x0d80'0000U);
}

/* v2 lowers an access only when the legacy backend translates it, and lowers
 * every ordinary one the legacy backend translates, over changed and random
 * words of the load and store classes on each profile. */
void the_access_lowering_decision_is_the_legacy_backends_over_the_class()
{
	std::uint64_t seed = 0x9e37'79b9'7f4a'7c15ULL;
	const auto next = [&seed] {
		seed ^= seed << 13;
		seed ^= seed >> 7;
		seed ^= seed << 17;
		return seed;
	};
	std::size_t lowered = 0;
	std::size_t ordinary = 0;
	const auto check = [&](std::uint32_t word) {
		const bool v2_lowers = v2::lowers(word);
		const auto legacy = legacy_translation(word);
		if (v2_lowers && !legacy.translated)
			std::fprintf(stderr, "v2 lowers %08x, legacy does not\n", word);
		require(!v2_lowers || legacy.translated);
		if (ordinary_access_word(word)) {
			if (v2_lowers != legacy.translated)
				std::fprintf(stderr, "decisions differ at %08x\n", word);
			require(v2_lowers == legacy.translated);
			++ordinary;
		}
		lowered += v2_lowers;
	};
	std::vector<std::uint32_t> base;
	for (const auto word : every_access_form_list())
		base.push_back(word);
	for (const auto &profile : capability_profiles()) {
		const uml::cpu::HostCapabilitiesScope scope{profile};
		for (std::size_t round = 0; round < 40; ++round) {
			for (const auto word : base) {
				auto changed = word;
				const unsigned flips = 1U + static_cast<unsigned>(next() % 4U);
				for (unsigned flip = 0; flip < flips; ++flip) {
					unsigned bit = 10U + static_cast<unsigned>(next() % 22U);
					if (bit == 27U || bit == 25U)
						bit = 28U;
					changed ^= 1U << bit;
				}
				check(changed);
			}
		}
		for (std::size_t count = 0; count < 10'000; ++count)
			check((static_cast<std::uint32_t>(next()) | 0x0800'0000U) &
			      ~0x0200'0000U);
	}
	require(lowered != 0 && ordinary != 0);
}

} // namespace

int main(int argc, char **argv)
{
	if (argc > 1)
		only_row = argv[1];
	const uml::testing::RuntimeTestRoute runtime_route;
	require(arm64::set_jit_cache_budget(256U * 1024U * 1024U, 2));
	require(jit_available() == 1);
	std::signal(SIGABRT, &report_row);
	ROW(every_class_matches_the_legacy_backend_under_each_fp_environment);
	ROW(general_registers_of_the_words_follow_the_guest_map);
	ROW(enabled_floating_point_traps_leave_the_words_to_the_legacy_backend);
	ROW(vectors_and_the_fp_environment_survive_a_refill_and_a_terminal);
	ROW(a_unit_ends_before_a_floating_point_word_it_does_not_lower);
	ROW(every_simd_and_fp_access_form_matches_the_legacy_backend);
	ROW(simd_accesses_across_a_page_end_are_the_legacy_backends);
	ROW(a_misaligned_sp_is_the_alignment_fault_for_every_simd_form);
	ROW(a_simd_access_to_an_unmapped_page_faults_at_its_word);
	ROW(a_unit_with_simd_stores_is_tracked_while_a_reservation_is_held);
	ROW(the_lowering_decision_is_the_legacy_backends_over_the_class);
	ROW(the_access_lowering_decision_is_the_legacy_backends_over_the_class);
	if (rows_run == 0) {
		std::fprintf(stderr, "no row matches \"%s\"\n", only_row);
		return 1;
	}
	return 0;
}
