/* SPDX-License-Identifier: GPL-2.0-or-later */
/* A program that picks its carry-less multiplication path from CPUID, the way
 * CRC and GHASH code does: it folds four 128-bit accumulators per step with
 * 256-bit VPCLMULQDQ (two independent folds per instruction) when CPUID leaf
 * 7 subleaf 0 reports VPCLMULQDQ and AVX2, and with 128-bit PCLMULQDQ
 * otherwise. Both forms run on both x86 engines whatever CPUID says, so the
 * probe compares them directly. Two kernels have four forms each:
 *
 *   fold    the CRC folding step: two products of an accumulator with a
 *           constant (selectors 0x00 and 0x11), XORed with the next data,
 *   ghash   the four-product schoolbook step of GHASH (selectors 0x00, 0x11,
 *           0x01 and 0x10), XORed with the next data,
 *
 * and the forms are
 *
 *   pclmul     legacy 128-bit PCLMULQDQ, four accumulators in xmm registers,
 *   pclmul-vex128
 *              the same four xmm accumulators in the VEX.128 encoding
 *              (VPCLMULQDQ on xmm registers, which a guest with PCLMULQDQ and
 *              AVX runs without the 256-bit form),
 *   vpclmul    VPCLMULQDQ on four ymm accumulators, the constant broadcast
 *              into a register,
 *   vpclmul-regdata
 *              the same with each step's data loaded into registers first,
 *   vpclmul-mem
 *              the same with the constant as a 32-byte aligned memory
 *              operand,
 *   vpclmul-mem-unaligned
 *              the same with the constant operand at an address that is not
 *              32-byte aligned and crosses a cache line.
 *
 *   vpclmulqdq-probe check [vpclmulqdq|pclmul]
 *                                  report CPUID, check every selector of
 *                                  PCLMULQDQ and VPCLMULQDQ against a bitwise
 *                                  reference, run the kernels on one buffer
 *                                  and require each lane of a ymm accumulator
 *                                  to equal the 128-bit form's accumulator
 *                                  over that lane's blocks, and require the
 *                                  dispatcher's path when one is named
 *   vpclmulqdq-probe bench ORDER ROUNDS REPS
 *                                  time the forms in the order ORDER (X for
 *                                  pclmul, Z for pclmul-vex128, Y for vpclmul, R for
 *                                  vpclmul-regdata, M for vpclmul-mem,
 *                                  U for vpclmul-mem-unaligned, such as
 *                                  XYYX), repeated ROUNDS times, REPS calls
 *                                  of 16 KiB per batch, with a scalar kernel
 *                                  timed before and after as a same-run
 *                                  control
 *
 * Built freestanding for x86-64 (probe_runner.py). */
#include "probe_support.hpp"

using namespace probe;

namespace {

constexpr int buffer_bytes = 16384;

alignas(64) u8 data[buffer_bytes];
alignas(64) u8 stream[2][buffer_bytes / 2];
alignas(64) u8 constant[16];
alignas(64) u8 constant_aligned[32];
alignas(64) u8 constant_unaligned_storage[96];
u8* const constant_unaligned = constant_unaligned_storage + 40;
/* [kernel][form][accumulator][byte]: a ymm form fills 32 bytes of each
 * accumulator, the xmm form 16. */
alignas(64) u8 results[2][6][4][32];
alignas(64) u8 lane_results[2][2][2][4][16];
alignas(64) u8 bench_out[4][32];

/* ---- the kernels ----------------------------------------------------- */

#define LOOP_END(step) \
    "add $" #step ", %[in]\n\t" \
    "dec %[count]\n\t" \
    "jnz 1b\n\t"

#define FOLD_XMM(a, t, off) \
    "movdqa %%xmm" #a ", %%xmm" #t "\n\t" \
    "pclmulqdq $0x00, %%xmm8, %%xmm" #a "\n\t" \
    "pclmulqdq $0x11, %%xmm8, %%xmm" #t "\n\t" \
    "pxor %%xmm" #t ", %%xmm" #a "\n\t" \
    "movdqu " #off "(%[in]), %%xmm" #t "\n\t" \
    "pxor %%xmm" #t ", %%xmm" #a "\n\t"

#define FOLD_YMM(a, t, off, key) \
    "vpclmulqdq $0x00, " key ", %%ymm" #a ", %%ymm" #t "\n\t" \
    "vpclmulqdq $0x11, " key ", %%ymm" #a ", %%ymm" #a "\n\t" \
    "vpxor %%ymm" #t ", %%ymm" #a ", %%ymm" #a "\n\t" \
    "vpxor " #off "(%[in]), %%ymm" #a ", %%ymm" #a "\n\t"

#define GHASH_XMM(a, off) \
    "movdqa %%xmm" #a ", %%xmm4\n\t" \
    "movdqa %%xmm" #a ", %%xmm5\n\t" \
    "movdqa %%xmm" #a ", %%xmm6\n\t" \
    "pclmulqdq $0x00, %%xmm8, %%xmm4\n\t" \
    "pclmulqdq $0x11, %%xmm8, %%xmm5\n\t" \
    "pclmulqdq $0x01, %%xmm8, %%xmm6\n\t" \
    "pclmulqdq $0x10, %%xmm8, %%xmm" #a "\n\t" \
    "pxor %%xmm5, %%xmm4\n\t" \
    "pxor %%xmm6, %%xmm" #a "\n\t" \
    "pxor %%xmm4, %%xmm" #a "\n\t" \
    "movdqu " #off "(%[in]), %%xmm7\n\t" \
    "pxor %%xmm7, %%xmm" #a "\n\t"

#define GHASH_YMM(a, off, key) \
    "vpclmulqdq $0x00, " key ", %%ymm" #a ", %%ymm4\n\t" \
    "vpclmulqdq $0x11, " key ", %%ymm" #a ", %%ymm5\n\t" \
    "vpclmulqdq $0x01, " key ", %%ymm" #a ", %%ymm6\n\t" \
    "vpclmulqdq $0x10, " key ", %%ymm" #a ", %%ymm" #a "\n\t" \
    "vpxor %%ymm4, %%ymm5, %%ymm4\n\t" \
    "vpxor %%ymm6, %%ymm" #a ", %%ymm" #a "\n\t" \
    "vpxor %%ymm4, %%ymm" #a ", %%ymm" #a "\n\t" \
    "vpxor " #off "(%[in]), %%ymm" #a ", %%ymm" #a "\n\t"

#define XMM_ZERO \
    "movdqu 0(%[constant]), %%xmm8\n\t" \
    "pxor %%xmm0, %%xmm0\n\tpxor %%xmm1, %%xmm1\n\t" \
    "pxor %%xmm2, %%xmm2\n\tpxor %%xmm3, %%xmm3\n\t"

#define XMM_STORE \
    "movdqu %%xmm0, 0(%[out])\n\tmovdqu %%xmm1, 32(%[out])\n\t" \
    "movdqu %%xmm2, 64(%[out])\n\tmovdqu %%xmm3, 96(%[out])\n\t"

#define YMM_ZERO \
    "vpxor %%ymm0, %%ymm0, %%ymm0\n\tvpxor %%ymm1, %%ymm1, %%ymm1\n\t" \
    "vpxor %%ymm2, %%ymm2, %%ymm2\n\tvpxor %%ymm3, %%ymm3, %%ymm3\n\t"

#define YMM_STORE \
    "vmovdqu %%ymm0, 0(%[out])\n\tvmovdqu %%ymm1, 32(%[out])\n\t" \
    "vmovdqu %%ymm2, 64(%[out])\n\tvmovdqu %%ymm3, 96(%[out])\n\t" \
    "vzeroupper\n\t"

#define XMM_CLOBBERS \
    "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7", "xmm8", "memory", "cc"
/* Named as xmm: this file is compiled without AVX, where clang drops a ymm
 * clobber and keeps live values in registers the block writes. */
#define YMM_CLOBBERS "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm8", "memory", "cc"

/* out has room for 128 bytes: a ymm form's four accumulators, or, for the
 * xmm form, 16 bytes at every 32. */
void fold_pclmul(const u8* in, u8* out, u64 count, const u8* key) {
    __asm__ volatile(XMM_ZERO "1:\n\t" FOLD_XMM(0, 4, 0) FOLD_XMM(1, 5, 16) FOLD_XMM(2, 6, 32)
            FOLD_XMM(3, 7, 48) LOOP_END(64) XMM_STORE
        : [in] "+r"(in), [count] "+r"(count)
        : [out] "r"(out), [constant] "r"(key)
        : XMM_CLOBBERS);
}

void ghash_pclmul(const u8* in, u8* out, u64 count, const u8* key) {
    __asm__ volatile(XMM_ZERO "1:\n\t" GHASH_XMM(0, 0) GHASH_XMM(1, 16) GHASH_XMM(2, 32)
            GHASH_XMM(3, 48) LOOP_END(64) XMM_STORE
        : [in] "+r"(in), [count] "+r"(count)
        : [out] "r"(out), [constant] "r"(key)
        : XMM_CLOBBERS);
}

#define FOLD_VEX(a, t, off) \
    "vpclmulqdq $0x00, %%xmm8, %%xmm" #a ", %%xmm" #t "\n\t" \
    "vpclmulqdq $0x11, %%xmm8, %%xmm" #a ", %%xmm" #a "\n\t" \
    "vpxor %%xmm" #t ", %%xmm" #a ", %%xmm" #a "\n\t" \
    "vpxor " #off "(%[in]), %%xmm" #a ", %%xmm" #a "\n\t"

#define GHASH_VEX(a, off) \
    "vpclmulqdq $0x00, %%xmm8, %%xmm" #a ", %%xmm4\n\t" \
    "vpclmulqdq $0x11, %%xmm8, %%xmm" #a ", %%xmm5\n\t" \
    "vpclmulqdq $0x01, %%xmm8, %%xmm" #a ", %%xmm6\n\t" \
    "vpclmulqdq $0x10, %%xmm8, %%xmm" #a ", %%xmm" #a "\n\t" \
    "vpxor %%xmm4, %%xmm5, %%xmm4\n\t" \
    "vpxor %%xmm6, %%xmm" #a ", %%xmm" #a "\n\t" \
    "vpxor %%xmm4, %%xmm" #a ", %%xmm" #a "\n\t" \
    "vpxor " #off "(%[in]), %%xmm" #a ", %%xmm" #a "\n\t"

#define XMM_ZERO_VEX \
    "vmovdqu 0(%[constant]), %%xmm8\n\t" \
    "vpxor %%xmm0, %%xmm0, %%xmm0\n\tvpxor %%xmm1, %%xmm1, %%xmm1\n\t" \
    "vpxor %%xmm2, %%xmm2, %%xmm2\n\tvpxor %%xmm3, %%xmm3, %%xmm3\n\t"

#define XMM_STORE_VEX \
    "vmovdqu %%xmm0, 0(%[out])\n\tvmovdqu %%xmm1, 32(%[out])\n\t" \
    "vmovdqu %%xmm2, 64(%[out])\n\tvmovdqu %%xmm3, 96(%[out])\n\t"

void fold_pclmul_vex(const u8* in, u8* out, u64 count, const u8* key) {
    __asm__ volatile(XMM_ZERO_VEX "1:\n\t" FOLD_VEX(0, 4, 0) FOLD_VEX(1, 5, 16) FOLD_VEX(2, 6, 32)
            FOLD_VEX(3, 7, 48) LOOP_END(64) XMM_STORE_VEX
        : [in] "+r"(in), [count] "+r"(count)
        : [out] "r"(out), [constant] "r"(key)
        : XMM_CLOBBERS);
}

void ghash_pclmul_vex(const u8* in, u8* out, u64 count, const u8* key) {
    __asm__ volatile(XMM_ZERO_VEX "1:\n\t" GHASH_VEX(0, 0) GHASH_VEX(1, 16) GHASH_VEX(2, 32)
            GHASH_VEX(3, 48) LOOP_END(64) XMM_STORE_VEX
        : [in] "+r"(in), [count] "+r"(count)
        : [out] "r"(out), [constant] "r"(key)
        : XMM_CLOBBERS);
}

void fold_vpclmul(const u8* in, u8* out, u64 count, const u8* key) {
    __asm__ volatile("vbroadcasti128 0(%[constant]), %%ymm8\n\t" YMM_ZERO "1:\n\t" FOLD_YMM(
        0, 4, 0, "%%ymm8") FOLD_YMM(1, 5, 32, "%%ymm8") FOLD_YMM(2, 6, 64, "%%ymm8")
            FOLD_YMM(3, 4, 96, "%%ymm8") LOOP_END(128) YMM_STORE
        : [in] "+r"(in), [count] "+r"(count)
        : [out] "r"(out), [constant] "r"(key)
        : YMM_CLOBBERS);
}

void ghash_vpclmul(const u8* in, u8* out, u64 count, const u8* key) {
    __asm__ volatile("vbroadcasti128 0(%[constant]), %%ymm8\n\t" YMM_ZERO "1:\n\t" GHASH_YMM(
        0, 0, "%%ymm8") GHASH_YMM(1, 32, "%%ymm8") GHASH_YMM(2, 64, "%%ymm8")
            GHASH_YMM(3, 96, "%%ymm8") LOOP_END(128) YMM_STORE
        : [in] "+r"(in), [count] "+r"(count)
        : [out] "r"(out), [constant] "r"(key)
        : YMM_CLOBBERS);
}

#define DATA_LOADS \
    "vmovdqu 0(%[in]), %%ymm10\n\t" \
    "vmovdqu 32(%[in]), %%ymm11\n\t" \
    "vmovdqu 64(%[in]), %%ymm12\n\t" \
    "vmovdqu 96(%[in]), %%ymm13\n\t"

#define FOLD_YMM_REGISTER(a, t, data) \
    "vpclmulqdq $0x00, %%ymm8, %%ymm" #a ", %%ymm" #t "\n\t" \
    "vpclmulqdq $0x11, %%ymm8, %%ymm" #a ", %%ymm" #a "\n\t" \
    "vpxor %%ymm" #t ", %%ymm" #a ", %%ymm" #a "\n\t" \
    "vpxor %%ymm" #data ", %%ymm" #a ", %%ymm" #a "\n\t"

#define GHASH_YMM_REGISTER(a, data) \
    "vpclmulqdq $0x00, %%ymm8, %%ymm" #a ", %%ymm4\n\t" \
    "vpclmulqdq $0x11, %%ymm8, %%ymm" #a ", %%ymm5\n\t" \
    "vpclmulqdq $0x01, %%ymm8, %%ymm" #a ", %%ymm6\n\t" \
    "vpclmulqdq $0x10, %%ymm8, %%ymm" #a ", %%ymm" #a "\n\t" \
    "vpxor %%ymm4, %%ymm5, %%ymm4\n\t" \
    "vpxor %%ymm6, %%ymm" #a ", %%ymm" #a "\n\t" \
    "vpxor %%ymm4, %%ymm" #a ", %%ymm" #a "\n\t" \
    "vpxor %%ymm" #data ", %%ymm" #a ", %%ymm" #a "\n\t"

#define YMM_REGISTER_CLOBBERS \
    "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm8", "xmm10", "xmm11", "xmm12", \
        "xmm13", "memory", "cc"

/* The data of a step loaded into registers first, so the products and the
 * XORs name only registers. */
void fold_vpclmul_registers(const u8* in, u8* out, u64 count, const u8* key) {
    __asm__ volatile("vbroadcasti128 0(%[constant]), %%ymm8\n\t" YMM_ZERO
                     "1:\n\t" DATA_LOADS FOLD_YMM_REGISTER(0, 4, 10) FOLD_YMM_REGISTER(1, 5, 11)
                         FOLD_YMM_REGISTER(2, 6, 12) FOLD_YMM_REGISTER(3, 4, 13) LOOP_END(128)
                             YMM_STORE
        : [in] "+r"(in), [count] "+r"(count)
        : [out] "r"(out), [constant] "r"(key)
        : YMM_REGISTER_CLOBBERS);
}

void ghash_vpclmul_registers(const u8* in, u8* out, u64 count, const u8* key) {
    __asm__ volatile("vbroadcasti128 0(%[constant]), %%ymm8\n\t" YMM_ZERO
                     "1:\n\t" DATA_LOADS GHASH_YMM_REGISTER(0, 10) GHASH_YMM_REGISTER(1, 11)
                         GHASH_YMM_REGISTER(2, 12) GHASH_YMM_REGISTER(3, 13) LOOP_END(128) YMM_STORE
        : [in] "+r"(in), [count] "+r"(count)
        : [out] "r"(out), [constant] "r"(key)
        : YMM_REGISTER_CLOBBERS);
}

/* The constant as a memory operand: `key` points at 32 bytes holding it
 * twice. */
void fold_vpclmul_memory(const u8* in, u8* out, u64 count, const u8* key) {
    __asm__ volatile(YMM_ZERO "1:\n\t" FOLD_YMM(0, 4, 0, "0(%[constant])")
            FOLD_YMM(1, 5, 32, "0(%[constant])") FOLD_YMM(2, 6, 64, "0(%[constant])")
                FOLD_YMM(3, 4, 96, "0(%[constant])") LOOP_END(128) YMM_STORE
        : [in] "+r"(in), [count] "+r"(count)
        : [out] "r"(out), [constant] "r"(key)
        : YMM_CLOBBERS);
}

void ghash_vpclmul_memory(const u8* in, u8* out, u64 count, const u8* key) {
    __asm__ volatile(YMM_ZERO "1:\n\t" GHASH_YMM(0, 0, "0(%[constant])")
            GHASH_YMM(1, 32, "0(%[constant])") GHASH_YMM(2, 64, "0(%[constant])")
                GHASH_YMM(3, 96, "0(%[constant])") LOOP_END(128) YMM_STORE
        : [in] "+r"(in), [count] "+r"(count)
        : [out] "r"(out), [constant] "r"(key)
        : YMM_CLOBBERS);
}

enum class Form { pclmul, vex128, vpclmul, registers, memory, unaligned };
enum class Kernel { fold, ghash };

constexpr Kernel kernels[] = {Kernel::fold, Kernel::ghash};

constexpr Form forms[] = {
    Form::pclmul, Form::vex128, Form::vpclmul, Form::registers, Form::memory, Form::unaligned};

const char* form_name(Form form) {
    switch (form) {
    case Form::pclmul:
        return "pclmul";
    case Form::vex128:
        return "pclmul-vex128";
    case Form::vpclmul:
        return "vpclmul";
    case Form::registers:
        return "vpclmul-regdata";
    case Form::memory:
        return "vpclmul-mem";
    case Form::unaligned:
        return "vpclmul-mem-unaligned";
    }
    return "";
}

const char* kernel_name(Kernel kernel) {
    return kernel == Kernel::fold ? "fold-16k" : "ghash-16k";
}

/* Runs `kernel` in `form` over `length` bytes of `in`. */
void run(Kernel kernel, Form form, const u8* in, u64 length, u8* out) {
    const bool fold = kernel == Kernel::fold;
    switch (form) {
    case Form::pclmul:
        (fold ? fold_pclmul : ghash_pclmul)(in, out, length / 64, constant);
        break;
    case Form::vex128:
        (fold ? fold_pclmul_vex : ghash_pclmul_vex)(in, out, length / 64, constant);
        break;
    case Form::vpclmul:
        (fold ? fold_vpclmul : ghash_vpclmul)(in, out, length / 128, constant);
        break;
    case Form::registers:
        (fold ? fold_vpclmul_registers : ghash_vpclmul_registers)(in, out, length / 128, constant);
        break;
    case Form::memory:
        (fold ? fold_vpclmul_memory : ghash_vpclmul_memory)(
            in, out, length / 128, constant_aligned);
        break;
    case Form::unaligned:
        (fold ? fold_vpclmul_memory : ghash_vpclmul_memory)(
            in, out, length / 128, constant_unaligned);
        break;
    }
}

/* ---- the reference --------------------------------------------------- */

struct Product {
    u64 low, high;
};

/* The carry-less product of two 64-bit values, bit by bit. */
Product clmul64(u64 x, u64 y) {
    Product product{0, 0};
    for (int bit = 0; bit < 64; ++bit)
        if (y >> bit & 1) {
            product.low ^= x << bit;
            if (bit != 0)
                product.high ^= x >> (64 - bit);
        }
    return product;
}

u64 qword(const u8* at, int index) {
    u64 value;
    __builtin_memcpy(&value, at + 8 * index, 8);
    return value;
}

template <int Selector> void single_ymm(const u8* a, const u8* b, u8* out) {
    __asm__ volatile("vmovdqu 0(%[a]), %%ymm0\n\t"
                     "vmovdqu 0(%[b]), %%ymm1\n\t"
                     "vpclmulqdq %[imm], %%ymm1, %%ymm0, %%ymm2\n\t"
                     "vmovdqu %%ymm2, 0(%[out])\n\t"
                     "vzeroupper\n\t"
        :
        : [a] "r"(a), [b] "r"(b), [out] "r"(out), [imm] "i"(Selector)
        : "xmm0", "xmm1", "xmm2", "memory");
}

template <int Selector> void single_xmm(const u8* a, const u8* b, u8* out) {
    __asm__ volatile("movdqu 0(%[a]), %%xmm0\n\t"
                     "movdqu 0(%[b]), %%xmm1\n\t"
                     "pclmulqdq %[imm], %%xmm1, %%xmm0\n\t"
                     "movdqu %%xmm0, 0(%[out])\n\t"
        :
        : [a] "r"(a), [b] "r"(b), [out] "r"(out), [imm] "i"(Selector)
        : "xmm0", "xmm1", "memory");
}

template <int Selector> void single_ymm_memory(const u8* a, const u8* b, u8* out) {
    __asm__ volatile("vmovdqu 0(%[a]), %%ymm0\n\t"
                     "vpclmulqdq %[imm], 0(%[b]), %%ymm0, %%ymm2\n\t"
                     "vmovdqu %%ymm2, 0(%[out])\n\t"
                     "vzeroupper\n\t"
        :
        : [a] "r"(a), [b] "r"(b), [out] "r"(out), [imm] "i"(Selector)
        : "xmm0", "xmm2", "memory");
}

bool matches(const u8* a, const u8* b, const u8* got, int lanes, int selector) {
    for (int lane = 0; lane < lanes; ++lane) {
        const Product want =
            clmul64(qword(a + 16 * lane, selector & 1), qword(b + 16 * lane, selector >> 4 & 1));
        if (qword(got + 16 * lane, 0) != want.low || qword(got + 16 * lane, 1) != want.high)
            return false;
    }
    return true;
}

template <int Selector> int check_selector() {
    alignas(32) u8 a[32], b[32], out[32];
    alignas(32) u8 shifted_storage[64];
    u8* shifted = shifted_storage + 8;
    int failures = 0;
    for (int round = 0; round < 8; ++round) {
        for (int i = 0; i < 32; ++i) {
            a[i] = static_cast<u8>(random_word() >> 9);
            b[i] = static_cast<u8>(random_word() >> 9);
        }
        for (int i = 0; i < 32; ++i)
            shifted[i] = b[i];
        single_xmm<Selector>(a, b, out);
        failures += !matches(a, b, out, 1, Selector);
        single_ymm<Selector>(a, b, out);
        failures += !matches(a, b, out, 2, Selector);
        single_ymm_memory<Selector>(a, b, out);
        failures += !matches(a, b, out, 2, Selector);
        single_ymm_memory<Selector>(a, shifted, out);
        failures += !matches(a, b, out, 2, Selector);
    }
    put("vpclmulqdq-probe selector ");
    put_hex(static_cast<u64>(Selector));
    put(failures == 0 ? " ok\n" : " FAIL\n");
    return failures;
}

bool same(const u8* left, const u8* right, int length) {
    for (int i = 0; i < length; ++i)
        if (left[i] != right[i])
            return false;
    return true;
}

void fill() {
    for (int i = 0; i < buffer_bytes; ++i)
        data[i] = static_cast<u8>(random_word() >> 11);
    for (int i = 0; i < 16; ++i)
        constant[i] = static_cast<u8>(random_word() >> 13);
    for (int i = 0; i < 32; ++i) {
        constant_aligned[i] = constant[i & 15];
        constant_unaligned[i] = constant[i & 15];
    }
}

int check(const char* expected) {
    int failures = 0;
    const bool pclmul = (cpuid(1, 0).ecx >> 1 & 1) != 0;
    const bool avx2 = has_avx2();
    const bool vpclmulqdq = avx2 && (cpuid(7, 0).ecx >> 10 & 1) != 0;
    put("vpclmulqdq-probe cpuid pclmulqdq=");
    put_number(pclmul);
    put(" vpclmulqdq=");
    put_number(vpclmulqdq);
    put(" avx2=");
    put_number(avx2);
    put("\n");
    const char* path = vpclmulqdq ? "vpclmulqdq" : "pclmul";
    put("vpclmulqdq-probe dispatch path=");
    put(path);
    put("\n");
    if (expected != nullptr && !equal(expected, path)) {
        put("vpclmulqdq-probe FAIL the dispatcher chose ");
        put(path);
        put(", expected ");
        put(expected);
        put("\n");
        ++failures;
    }

    failures += check_selector<0x00>();
    failures += check_selector<0x01>();
    failures += check_selector<0x10>();
    failures += check_selector<0x11>();

    fill();
    /* Stream `lane` is the 16-byte blocks a ymm accumulator's lane sees:
	 * block 8t + 2j + lane of the buffer is block 4t + j of the stream. */
    for (int lane = 0; lane < 2; ++lane)
        for (int t = 0; t < buffer_bytes / 128; ++t)
            for (int j = 0; j < 4; ++j)
                __builtin_memcpy(
                    stream[lane] + 16 * (4 * t + j), data + 16 * (8 * t + 2 * j + lane), 16);
    for (Kernel kernel : kernels) {
        const int k = kernel == Kernel::ghash;
        for (int lane = 0; lane < 2; ++lane) {
            alignas(32) u8 out[128];
            run(kernel, Form::pclmul, stream[lane], buffer_bytes / 2, out);
            for (int j = 0; j < 4; ++j)
                __builtin_memcpy(lane_results[k][lane][0][j], out + 32 * j, 16);
        }
        for (int f = 1; f < 6; ++f)
            run(kernel, forms[f], data, buffer_bytes, results[k][f][0]);
        /* The legacy form over the whole buffer is what the VEX.128 form
         * must equal. */
        run(kernel, Form::pclmul, data, buffer_bytes, results[k][0][0]);
        for (int f = 1; f < 6; ++f) {
            bool agree = true;
            for (int j = 0; j < 4; ++j) {
                if (forms[f] == Form::vex128)
                    agree = agree && same(results[k][f][j], results[k][0][j], 16);
                else
                    for (int lane = 0; lane < 2; ++lane)
                        agree = agree &&
                            same(results[k][f][j] + 16 * lane, lane_results[k][lane][0][j], 16);
            }
            put("vpclmulqdq-probe ");
            put(kernel_name(kernel));
            put(" form ");
            put(form_name(forms[f]));
            put(agree ? " ok\n" : " FAIL\n");
            failures += !agree;
        }
    }
    put(failures == 0 ? "vpclmulqdq-probe ok\n" : "vpclmulqdq-probe FAILED\n");
    return failures;
}

int bench(const char* order, u64 rounds, u64 reps) {
    if (!has_avx2()) {
        put("vpclmulqdq-probe FAIL the probe needs AVX2\n");
        return 1;
    }
    fill();
    /* Warm every form once, so translation is not in a batch. */
    for (Kernel kernel : kernels)
        for (Form form : forms)
            run(kernel, form, data, buffer_bytes, bench_out[0]);
    volatile u64 control_iterations = 2000000;
    u64 batch = 0;
    sink = control_kernel(1000);
    u64 start = now_ns();
    sink = control_kernel(control_iterations);
    row("control", "scalar", batch++, now_ns() - start, 1);
    for (u64 round = 0; round < rounds; ++round)
        for (const char* letter = order; *letter != '\0'; ++letter) {
            const Form form = *letter == 'X' ? Form::pclmul
                : *letter == 'Z'             ? Form::vex128
                : *letter == 'Y'             ? Form::vpclmul
                : *letter == 'R'             ? Form::registers
                : *letter == 'M'             ? Form::memory
                                             : Form::unaligned;
            for (Kernel kernel : kernels) {
                start = now_ns();
                for (u64 rep = 0; rep < reps; ++rep)
                    run(kernel, form, data, buffer_bytes, bench_out[0]);
                row(kernel_name(kernel), form_name(form), batch, now_ns() - start, reps);
            }
            ++batch;
        }
    start = now_ns();
    sink = control_kernel(control_iterations);
    row("control", "scalar", batch++, now_ns() - start, 1);
    sink = bench_out[0][0];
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
    put("usage: vpclmulqdq-probe check [vpclmulqdq|pclmul] | bench ORDER ROUNDS REPS (positive counts)\n");
    return 2;
}
