/* SPDX-License-Identifier: GPL-2.0-or-later */
/* A program that picks its AES-128 path from CPUID, the way crypto libraries
 * do: it encrypts eight blocks at a time with 256-bit VAES (two blocks per
 * instruction) when CPUID leaf 7 subleaf 0 reports VAES and AVX2, and with
 * 128-bit AES-NI otherwise. Both forms run on both x86 engines whatever
 * CPUID says, so the probe compares them directly. Four forms of the ECB
 * kernel exist:
 *
 *   aesni      eight xmm states, the round key loaded into a register,
 *   vaes       four ymm states, the round key broadcast into a register,
 *   vaes-mem   the same with the key as a 32-byte aligned memory operand,
 *   vaes-mem-unaligned
 *              the same with the key operand at an address that is not
 *              32-byte aligned and crosses a cache line.
 *
 *   vaes-probe check [vaes|aesni]  report CPUID, run every form on one
 *                                  buffer, compare the ciphertexts with each
 *                                  other and with the FIPS-197 example,
 *                                  decrypt them with VAESDEC and AESDEC,
 *                                  and require the dispatcher's path when
 *                                  one is named
 *   vaes-probe bench ORDER ROUNDS REPS
 *                                  time the forms in the order ORDER (A for
 *                                  aesni, W for the VEX.128 encoding of it, V
 *                                  for vaes, R for vaes with the round
 *                                  keys in registers, M for vaes-mem, U for
 *                                  vaes-mem-unaligned, such as AVVA),
 *                                  repeated ROUNDS times, REPS calls of 16
 *                                  KiB per batch, with a scalar kernel timed
 *                                  before and after as a same-run control
 *
 * Built freestanding for x86-64 (probe_runner.py). */
#include "probe_support.hpp"

#include <immintrin.h>

using namespace probe;

namespace {

constexpr int buffer_bytes = 16384;
constexpr int iteration_bytes = 128;

alignas(64) u8 plain[buffer_bytes];
alignas(64) u8 cipher[6][buffer_bytes];
alignas(64) u8 recovered[2][buffer_bytes];
alignas(64) u8 bench_out[buffer_bytes];
alignas(64) u8 encryption_keys[11][16];
alignas(64) u8 decryption_keys[11][16];
alignas(64) u8 wide_aligned[11][32];
alignas(64) u8 wide_unaligned_storage[11 * 32 + 64];
u8* const wide_unaligned = wide_unaligned_storage + 8;

/* FIPS-197 appendix C.1: the key 000102...0f encrypts 00112233...ff to
 * 69c4e0d86a7b0430d8cdb78070b4c55a. */
constexpr u8 fips_plain[16] = {
    0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88, 0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff};
constexpr u8 fips_cipher[16] = {
    0x69, 0xc4, 0xe0, 0xd8, 0x6a, 0x7b, 0x04, 0x30, 0xd8, 0xcd, 0xb7, 0x80, 0x70, 0xb4, 0xc5, 0x5a};

template <int Rcon> __attribute__((target("aes"))) __m128i expand(__m128i key) {
    __m128i generated = _mm_aeskeygenassist_si128(key, Rcon);
    generated = _mm_shuffle_epi32(generated, 0xff);
    key = _mm_xor_si128(key, _mm_slli_si128(key, 4));
    key = _mm_xor_si128(key, _mm_slli_si128(key, 4));
    key = _mm_xor_si128(key, _mm_slli_si128(key, 4));
    return _mm_xor_si128(key, generated);
}

__attribute__((target("aes"))) void make_keys() {
    __m128i keys[11];
    u8 seed[16];
    for (int i = 0; i < 16; ++i)
        seed[i] = static_cast<u8>(i);
    keys[0] = _mm_loadu_si128(reinterpret_cast<const __m128i*>(seed));
    keys[1] = expand<0x01>(keys[0]);
    keys[2] = expand<0x02>(keys[1]);
    keys[3] = expand<0x04>(keys[2]);
    keys[4] = expand<0x08>(keys[3]);
    keys[5] = expand<0x10>(keys[4]);
    keys[6] = expand<0x20>(keys[5]);
    keys[7] = expand<0x40>(keys[6]);
    keys[8] = expand<0x80>(keys[7]);
    keys[9] = expand<0x1b>(keys[8]);
    keys[10] = expand<0x36>(keys[9]);
    for (int round = 0; round < 11; ++round) {
        _mm_storeu_si128(reinterpret_cast<__m128i*>(encryption_keys[round]), keys[round]);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(wide_aligned[round]), keys[round]);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(wide_aligned[round] + 16), keys[round]);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(wide_unaligned + 32 * round), keys[round]);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(wide_unaligned + 32 * round + 16), keys[round]);
    }
    /* The equivalent inverse cipher: the first and last keys swap ends,
	 * the nine between them go through InvMixColumns. */
    _mm_storeu_si128(reinterpret_cast<__m128i*>(decryption_keys[0]), keys[10]);
    for (int round = 1; round < 10; ++round)
        _mm_storeu_si128(
            reinterpret_cast<__m128i*>(decryption_keys[round]), _mm_aesimc_si128(keys[10 - round]));
    _mm_storeu_si128(reinterpret_cast<__m128i*>(decryption_keys[10]), keys[0]);
}

/* ---- the forms ------------------------------------------------------- */

#define ROUNDS(X, op) \
    X(op, 16, 32) \
    X(op, 32, 64) \
    X(op, 48, 96) \
    X(op, 64, 128) X(op, 80, 160) X(op, 96, 192) X(op, 112, 224) X(op, 128, 256) X(op, 144, 288)

#define YMM_STATES(op, key) \
    op " " key ", %%ymm0, %%ymm0\n\t" op " " key ", %%ymm1, %%ymm1\n\t" op " " key \
       ", %%ymm2, %%ymm2\n\t" op " " key ", %%ymm3, %%ymm3\n\t"

#define XMM_STATES(op, key) \
    op " " key ", %%xmm0\n\t" op " " key ", %%xmm1\n\t" op " " key ", %%xmm2\n\t" op " " key \
       ", %%xmm3\n\t" op " " key ", %%xmm4\n\t" op " " key ", %%xmm5\n\t" op " " key \
       ", %%xmm6\n\t" op " " key ", %%xmm7\n\t"

#define YMM_LOAD_STORE_LOAD \
    "vmovdqu 0(%[in]), %%ymm0\n\t" \
    "vmovdqu 32(%[in]), %%ymm1\n\t" \
    "vmovdqu 64(%[in]), %%ymm2\n\t" \
    "vmovdqu 96(%[in]), %%ymm3\n\t"

#define YMM_STORE \
    "vmovdqu %%ymm0, 0(%[out])\n\t" \
    "vmovdqu %%ymm1, 32(%[out])\n\t" \
    "vmovdqu %%ymm2, 64(%[out])\n\t" \
    "vmovdqu %%ymm3, 96(%[out])\n\t"

#define LOOP_END \
    "add $128, %[in]\n\t" \
    "add $128, %[out]\n\t" \
    "dec %[count]\n\t" \
    "jnz 1b\n\t"

/* The clobber lists of the ymm blocks name the xmm registers: this file is
 * compiled without AVX, where clang drops a ymm clobber and keeps live values
 * in registers the block writes. */

/* Round keys loaded or broadcast into a register. */
#define V_ROUND(op, a, b) "vbroadcasti128 " #a "(%[key]), %%ymm8\n\t" YMM_STATES(op, "%%ymm8")

#define VAES_REGISTER_KEY(name, op, last, first, final_offset) \
    void name(const u8* in, u8* out, u64 count, const u8* key) { \
        __asm__ volatile("1:\n\t" YMM_LOAD_STORE_LOAD \
                         "vbroadcasti128 0(%[key]), %%ymm8\n\t" YMM_STATES("vpxor", "%%ymm8") \
                             ROUNDS(V_ROUND, op) "vbroadcasti128 " final_offset \
                                                 "(%[key]), %%ymm8\n\t" YMM_STATES(last, "%%ymm8") \
                                                     YMM_STORE LOOP_END "vzeroupper\n\t" \
            : [in] "+r"(in), [out] "+r"(out), [count] "+r"(count) \
            : [key] "r"(key) \
            : "xmm0", "xmm1", "xmm2", "xmm3", "xmm8", "memory", "cc"); \
    }

VAES_REGISTER_KEY(encrypt_vaes, "vaesenc", "vaesenclast", 0, "160")
VAES_REGISTER_KEY(decrypt_vaes, "vaesdec", "vaesdeclast", 0, "160")

/* The eleven round keys resident in registers, so a round is four
 * instructions that name only registers. */
#define KEY_LOADS \
    "vmovdqu 0(%[wide]), %%ymm4\n\t" \
    "vmovdqu 32(%[wide]), %%ymm5\n\t" \
    "vmovdqu 64(%[wide]), %%ymm6\n\t" \
    "vmovdqu 96(%[wide]), %%ymm7\n\t" \
    "vmovdqu 128(%[wide]), %%ymm8\n\t" \
    "vmovdqu 160(%[wide]), %%ymm9\n\t" \
    "vmovdqu 192(%[wide]), %%ymm10\n\t" \
    "vmovdqu 224(%[wide]), %%ymm11\n\t" \
    "vmovdqu 256(%[wide]), %%ymm12\n\t" \
    "vmovdqu 288(%[wide]), %%ymm13\n\t" \
    "vmovdqu 320(%[wide]), %%ymm14\n\t"

void encrypt_vaes_registers(const u8* in, u8* out, u64 count, const u8* wide) {
    __asm__ volatile(KEY_LOADS "1:\n\t" YMM_LOAD_STORE_LOAD YMM_STATES("vpxor", "%%ymm4")
            YMM_STATES("vaesenc", "%%ymm5") YMM_STATES("vaesenc", "%%ymm6") YMM_STATES(
                "vaesenc", "%%ymm7") YMM_STATES("vaesenc", "%%ymm8") YMM_STATES("vaesenc", "%%ymm9")
                YMM_STATES("vaesenc", "%%ymm10") YMM_STATES("vaesenc", "%%ymm11")
                    YMM_STATES("vaesenc", "%%ymm12") YMM_STATES("vaesenc", "%%ymm13")
                        YMM_STATES("vaesenclast", "%%ymm14") YMM_STORE LOOP_END "vzeroupper\n\t"
        : [in] "+r"(in), [out] "+r"(out), [count] "+r"(count)
        : [wide] "r"(wide)
        : "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7", "xmm8", "xmm9", "xmm10",
        "xmm11", "xmm12", "xmm13", "xmm14", "memory", "cc");
}

#define M_ROUND(op, a, b) YMM_STATES(op, #b "(%[wide])")

#define VAES_MEMORY_KEY(name) \
    void name(const u8* in, u8* out, u64 count, const u8* wide) { \
        __asm__ volatile("1:\n\t" YMM_LOAD_STORE_LOAD YMM_STATES("vpxor", "0(%[wide])") \
                ROUNDS(M_ROUND, "vaesenc") YMM_STATES("vaesenclast", "320(%[wide])") \
                    YMM_STORE LOOP_END "vzeroupper\n\t" \
            : [in] "+r"(in), [out] "+r"(out), [count] "+r"(count) \
            : [wide] "r"(wide) \
            : "xmm0", "xmm1", "xmm2", "xmm3", "memory", "cc"); \
    }

VAES_MEMORY_KEY(encrypt_vaes_memory)
VAES_MEMORY_KEY(encrypt_vaes_unaligned)

#define A_ROUND(op, a, b) "movdqu " #a "(%[key]), %%xmm8\n\t" XMM_STATES(op, "%%xmm8")

#define AESNI(name, op, last) \
    void name(const u8* in, u8* out, u64 count, const u8* key) { \
        __asm__ volatile("1:\n\t" \
                         "movdqu 0(%[in]), %%xmm0\n\t" \
                         "movdqu 16(%[in]), %%xmm1\n\t" \
                         "movdqu 32(%[in]), %%xmm2\n\t" \
                         "movdqu 48(%[in]), %%xmm3\n\t" \
                         "movdqu 64(%[in]), %%xmm4\n\t" \
                         "movdqu 80(%[in]), %%xmm5\n\t" \
                         "movdqu 96(%[in]), %%xmm6\n\t" \
                         "movdqu 112(%[in]), %%xmm7\n\t" \
                         "movdqu 0(%[key]), %%xmm8\n\t" XMM_STATES("pxor", "%%xmm8") \
                             ROUNDS(A_ROUND, op) "movdqu 160(%[key]), %%xmm8\n\t" XMM_STATES( \
                                 last, "%%xmm8") "movdqu %%xmm0, 0(%[out])\n\t" \
                                                 "movdqu %%xmm1, 16(%[out])\n\t" \
                                                 "movdqu %%xmm2, 32(%[out])\n\t" \
                                                 "movdqu %%xmm3, 48(%[out])\n\t" \
                                                 "movdqu %%xmm4, 64(%[out])\n\t" \
                                                 "movdqu %%xmm5, 80(%[out])\n\t" \
                                                 "movdqu %%xmm6, 96(%[out])\n\t" \
                                                 "movdqu %%xmm7, 112(%[out])\n\t" LOOP_END \
            : [in] "+r"(in), [out] "+r"(out), [count] "+r"(count) \
            : [key] "r"(key) \
            : "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7", "xmm8", "memory", \
            "cc"); \
    }

AESNI(encrypt_aesni, "aesenc", "aesenclast")
AESNI(decrypt_aesni, "aesdec", "aesdeclast")

#define XMM_STATES_VEX(op, key) \
    op " " key ", %%xmm0, %%xmm0\n\t" op " " key ", %%xmm1, %%xmm1\n\t" op " " key \
       ", %%xmm2, %%xmm2\n\t" op " " key ", %%xmm3, %%xmm3\n\t" op " " key \
       ", %%xmm4, %%xmm4\n\t" op " " key ", %%xmm5, %%xmm5\n\t" op " " key \
       ", %%xmm6, %%xmm6\n\t" op " " key ", %%xmm7, %%xmm7\n\t"

#define W_ROUND(op, a, b) "vmovdqu " #a "(%[key]), %%xmm8\n\t" XMM_STATES_VEX(op, "%%xmm8")

/* The 128-bit round instructions in their VEX encoding, which a guest that
 * has AES and AVX runs without VAES. */
void encrypt_vex128(const u8* in, u8* out, u64 count, const u8* key) {
    __asm__ volatile(
        "1:\n\t"
        "vmovdqu 0(%[in]), %%xmm0\n\t"
        "vmovdqu 16(%[in]), %%xmm1\n\t"
        "vmovdqu 32(%[in]), %%xmm2\n\t"
        "vmovdqu 48(%[in]), %%xmm3\n\t"
        "vmovdqu 64(%[in]), %%xmm4\n\t"
        "vmovdqu 80(%[in]), %%xmm5\n\t"
        "vmovdqu 96(%[in]), %%xmm6\n\t"
        "vmovdqu 112(%[in]), %%xmm7\n\t"
        "vmovdqu 0(%[key]), %%xmm8\n\t" XMM_STATES_VEX("vpxor", "%%xmm8")
            ROUNDS(W_ROUND, "vaesenc") "vmovdqu 160(%[key]), %%xmm8\n\t" XMM_STATES_VEX(
                "vaesenclast", "%%xmm8") "vmovdqu %%xmm0, 0(%[out])\n\t"
                                         "vmovdqu %%xmm1, 16(%[out])\n\t"
                                         "vmovdqu %%xmm2, 32(%[out])\n\t"
                                         "vmovdqu %%xmm3, 48(%[out])\n\t"
                                         "vmovdqu %%xmm4, 64(%[out])\n\t"
                                         "vmovdqu %%xmm5, 80(%[out])\n\t"
                                         "vmovdqu %%xmm6, 96(%[out])\n\t"
                                         "vmovdqu %%xmm7, 112(%[out])\n\t" LOOP_END
        : [in] "+r"(in), [out] "+r"(out), [count] "+r"(count)
        : [key] "r"(key)
        : "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7", "xmm8", "memory", "cc");
}

enum class Form { aesni, vex128, vaes, registers, memory, unaligned };

constexpr Form forms[] = {
    Form::aesni, Form::vex128, Form::vaes, Form::registers, Form::memory, Form::unaligned};

const char* form_name(Form form) {
    switch (form) {
    case Form::aesni:
        return "aesni";
    case Form::vex128:
        return "aesni-vex128";
    case Form::vaes:
        return "vaes";
    case Form::registers:
        return "vaes-regkeys";
    case Form::memory:
        return "vaes-mem";
    case Form::unaligned:
        return "vaes-mem-unaligned";
    }
    return "";
}

void encrypt(Form form, const u8* in, u8* out) {
    constexpr u64 count = buffer_bytes / iteration_bytes;
    switch (form) {
    case Form::aesni:
        encrypt_aesni(in, out, count, encryption_keys[0]);
        break;
    case Form::vex128:
        encrypt_vex128(in, out, count, encryption_keys[0]);
        break;
    case Form::vaes:
        encrypt_vaes(in, out, count, encryption_keys[0]);
        break;
    case Form::registers:
        encrypt_vaes_registers(in, out, count, wide_aligned[0]);
        break;
    case Form::memory:
        encrypt_vaes_memory(in, out, count, wide_aligned[0]);
        break;
    case Form::unaligned:
        encrypt_vaes_unaligned(in, out, count, wide_unaligned);
        break;
    }
}

bool same(const u8* left, const u8* right, int length) {
    for (int i = 0; i < length; ++i)
        if (left[i] != right[i])
            return false;
    return true;
}

int check(const char* expected) {
    int failures = 0;
    const bool aes = (cpuid(1, 0).ecx >> 25 & 1) != 0;
    const bool avx2 = has_avx2();
    const bool vaes = avx2 && (cpuid(7, 0).ecx >> 9 & 1) != 0;
    put("vaes-probe cpuid aes=");
    put_number(aes);
    put(" vaes=");
    put_number(vaes);
    put(" avx2=");
    put_number(avx2);
    put("\n");
    const char* path = vaes ? "vaes" : "aesni";
    put("vaes-probe dispatch path=");
    put(path);
    put("\n");
    if (expected != nullptr && !equal(expected, path)) {
        put("vaes-probe FAIL the dispatcher chose ");
        put(path);
        put(", expected ");
        put(expected);
        put("\n");
        ++failures;
    }

    make_keys();
    for (int i = 0; i < buffer_bytes; ++i)
        plain[i] = static_cast<u8>(random_word() >> 11);
    for (int i = 0; i < 16; ++i)
        plain[i] = fips_plain[i];
    for (int f = 0; f < 6; ++f)
        encrypt(forms[f], plain, cipher[f]);
    for (int f = 0; f < 6; ++f) {
        const bool known = same(cipher[f], fips_cipher, 16);
        const bool agree = same(cipher[f], cipher[0], buffer_bytes);
        put("vaes-probe form ");
        put(form_name(forms[f]));
        put(" fips=");
        put(known ? "ok" : "FAIL");
        put(" agree=");
        put(agree ? "ok" : "FAIL");
        put("\n");
        failures += !known + !agree;
    }
    decrypt_aesni(cipher[0], recovered[0], buffer_bytes / iteration_bytes, decryption_keys[0]);
    decrypt_vaes(cipher[0], recovered[1], buffer_bytes / iteration_bytes, decryption_keys[0]);
    for (int f = 0; f < 2; ++f) {
        const bool back = same(recovered[f], plain, buffer_bytes);
        put("vaes-probe decrypt ");
        put(f == 0 ? "aesni" : "vaes");
        put(back ? " ok\n" : " FAIL\n");
        failures += !back;
    }
    put(failures == 0 ? "vaes-probe ok\n" : "vaes-probe FAILED\n");
    return failures;
}

int bench(const char* order, u64 rounds, u64 reps) {
    if (!has_avx2()) {
        put("vaes-probe FAIL the probe needs AVX2\n");
        return 1;
    }
    make_keys();
    for (int i = 0; i < buffer_bytes; ++i)
        plain[i] = static_cast<u8>(random_word() >> 11);
    /* Warm every form once, so translation is not in a batch. */
    for (Form form : forms)
        encrypt(form, plain, bench_out);
    volatile u64 control_iterations = 2000000;
    u64 batch = 0;
    sink = control_kernel(1000);
    u64 start = now_ns();
    sink = control_kernel(control_iterations);
    row("control", "scalar", batch++, now_ns() - start, 1);
    for (u64 round = 0; round < rounds; ++round)
        for (const char* letter = order; *letter != '\0'; ++letter) {
            const Form form = *letter == 'A' ? Form::aesni
                : *letter == 'W'             ? Form::vex128
                : *letter == 'V'             ? Form::vaes
                : *letter == 'R'             ? Form::registers
                : *letter == 'M'             ? Form::memory
                                             : Form::unaligned;
            start = now_ns();
            for (u64 rep = 0; rep < reps; ++rep)
                encrypt(form, plain, bench_out);
            row("aes128-ecb-16k", form_name(form), batch++, now_ns() - start, reps);
        }
    start = now_ns();
    sink = control_kernel(control_iterations);
    row("control", "scalar", batch++, now_ns() - start, 1);
    sink = bench_out[0];
    return 0;
}

} // namespace

int probe_main(long* stack) {
    const long argc = stack[0];
    const char** argv = reinterpret_cast<const char**>(stack + 1);
    const char* mode = argc > 1 ? argv[1] : "check";
    if (equal(mode, "check"))
        return check(argc > 2 ? argv[2] : nullptr);
    u64 rounds = 0;
    u64 reps = 0;
    if (equal(mode, "bench") && argc == 5 && parse_count(argv[3], rounds) &&
        parse_count(argv[4], reps))
        return bench(argv[2], rounds, reps);
    put("usage: vaes-probe check [vaes|aesni] | bench ORDER ROUNDS REPS (positive counts)\n");
    return 2;
}
