// SPDX-License-Identifier: GPL-2.0-or-later
/* Freestanding x86-64 and i386 guest probe for the floating-point environment:
 * what a program reads of MXCSR, the x87 status and control words and the
 * saved state after the operations that set them, and what rounding, precision
 * control, FTZ and DAZ do to a result. Every exception is masked. It is the
 * side of the fenv check that needs no libc, so it also runs as a 32-bit
 * program, whose x87 and FSAVE, FNSTENV and FXSAVE use a game depends on.
 *
 * Every value is what the architecture defines, with one documented exception:
 * a denormal operand's flag (DE) with DAZ clear, which no host flag shows, is
 * counted as "residual".
 *
 * Prints "fp-env: abi=... checks=... failed=... residual=... verdict=..." */
#include "probe_linux.hpp"

namespace {

using namespace linux_abi;

using u16 = unsigned short;
using u32 = unsigned int;
using u64 = unsigned long long;

constexpr u64 one = 0x3ff0000000000000ULL, zero = 0, two = 0x4000000000000000ULL,
              three = 0x4008000000000000ULL, minus_one = 0xbff0000000000000ULL,
              max_double = 0x7fefffffffffffffULL, min_normal = 0x0010000000000000ULL,
              denormal = 0x0004000000000000ULL, quiet_nan = 0x7ff8000000000000ULL,
              half = 0x3fe0000000000000ULL, ten_to_22 = 0x4480f0cf064dd592ULL,
              two_and_a_half = 0x4004000000000000ULL, minus_two_and_a_half = 0xc004000000000000ULL,
              two_to_minus_30 = 0x3e10000000000000ULL, two_to_minus_60 = 0x3c30000000000000ULL,
              infinity = 0x7ff0000000000000ULL, third = 0x3fd5555555555555ULL;
constexpr u32 max_float = 0x7f7fffffU, three_float = 0x40400000U;

int checks, failures, residuals;

void print(const char* text) {
    long length = 0;
    while (text[length] != 0)
        ++length;
    raw_syscall(nr_write, 1, reinterpret_cast<long>(text), length);
}

void print_hex(u64 value) {
    char text[19] = "0x";
    int at = 2;
    for (int shift = 60; shift >= 0; shift -= 4)
        if (at > 2 || (value >> shift) != 0 || shift == 0)
            text[at++] = "0123456789abcdef"[(value >> shift) & 15];
    text[at] = 0;
    print(text);
}

void print_number(int value) {
    char digits[12];
    int position = sizeof(digits);
    digits[--position] = 0;
    do {
        digits[--position] = static_cast<char>('0' + value % 10);
        value /= 10;
    } while (value != 0);
    print(digits + position);
}

void report(const char* name, u64 expected, u64 got) {
    print("fp-env: FAIL ");
    print(name);
    print(" expected=");
    print_hex(expected);
    print(" got=");
    print_hex(got);
    print("\n");
}

void expect(const char* name, u64 expected, u64 got) {
    ++checks;
    if (expected == got)
        return;
    ++failures;
    report(name, expected, got);
}

/* The denormal-operand flag, which may be missing. */
void expect_denormal_flag(const char* name, u64 expected, u64 got, u64 flag) {
    ++checks;
    if (expected == got)
        return;
    if ((expected & ~flag) == got) {
        ++residuals;
        return;
    }
    ++failures;
    report(name, expected, got);
}

constexpr u32 default_mxcsr = 0x1f80;

void set_mxcsr(u32 value) {
    __asm__ volatile("ldmxcsr %0" : : "m"(value));
}

u32 mxcsr() {
    u32 value;
    __asm__ volatile("stmxcsr %0" : "=m"(value));
    return value;
}

#define SSE_BINARY(operation, result, left, right) \
    __asm__ volatile("movsd %1, %%xmm0\n\t" operation " %2, %%xmm0\n\tmovsd %%xmm0, %0" \
        : "=m"(result) \
        : "m"(left), "m"(right) \
        : "xmm0")

/* One SSE operation from a clear MXCSR: its result and the MXCSR it leaves. */
struct Sse final {
    u64 result;
    u32 csr;
};

template <int Operation> Sse sse(const u64& left, const u64& right, u32 control = default_mxcsr) {
    u64 result = 0;
    set_mxcsr(control);
    if constexpr (Operation == 0)
        SSE_BINARY("addsd", result, left, right);
    else if constexpr (Operation == 1)
        SSE_BINARY("mulsd", result, left, right);
    else
        SSE_BINARY("divsd", result, left, right);
    const u32 after = mxcsr();
    set_mxcsr(default_mxcsr);
    return Sse{result, after};
}

u32 cvt(const u64& value, bool truncate, u32 control, u32& csr) {
    u32 result;
    set_mxcsr(control);
    if (truncate)
        __asm__ volatile("cvttsd2si %1, %0" : "=r"(result) : "m"(value));
    else
        __asm__ volatile("cvtsd2si %1, %0" : "=r"(result) : "m"(value));
    csr = mxcsr();
    set_mxcsr(default_mxcsr);
    return result;
}

void sse_cases() {
    Sse got = sse<2>(one, zero);
    expect("sse-div0-flags", 0x1f84, got.csr);
    expect("sse-div0-result", infinity, got.result);
    got = sse<2>(zero, zero);
    expect("sse-invalid-flags", 0x1f81, got.csr);
    {
        u64 result = 0;
        set_mxcsr(default_mxcsr);
        __asm__ volatile("sqrtsd %1, %%xmm0\n\tmovsd %%xmm0, %0"
            : "=m"(result)
            : "m"(minus_one)
            : "xmm0");
        expect("sse-sqrt-negative-flags", 0x1f81, mxcsr());
    }
    got = sse<1>(max_double, two);
    expect("sse-overflow-flags", 0x1fa8, got.csr);
    expect("sse-overflow-result", infinity, got.result);
    got = sse<1>(min_normal, min_normal);
    expect("sse-underflow-flags", 0x1fb0, got.csr);
    expect("sse-underflow-result", zero, got.result);
    got = sse<2>(one, three);
    expect("sse-inexact-flags", 0x1fa0, got.csr);
    expect("sse-inexact-result", third, got.result);
    got = sse<0>(one, one);
    expect("sse-exact-flags", 0x1f80, got.csr);
    expect("sse-exact-result", two, got.result);
    got = sse<1>(denormal, one);
    expect_denormal_flag("sse-denormal-operand-flags", 0x1f82, got.csr, 0x02);

    u32 csr = 0;
    expect("sse-cvtt-nan-result", 0x80000000U, cvt(quiet_nan, true, default_mxcsr, csr));
    expect("sse-cvtt-nan-flags", 0x1f81, csr);
    expect("sse-cvtt-large-result", 0x80000000U, cvt(ten_to_22, true, default_mxcsr, csr));
    expect("sse-cvtt-large-flags", 0x1f81, csr);

    set_mxcsr(default_mxcsr);
    __asm__ volatile("movsd %0, %%xmm0\n\tcomisd %1, %%xmm0"
        :
        : "m"(quiet_nan), "m"(one)
        : "xmm0", "cc");
    expect("sse-comisd-nan-flags", 0x1f81, mxcsr());
    set_mxcsr(default_mxcsr);
    __asm__ volatile("movsd %0, %%xmm0\n\tucomisd %1, %%xmm0"
        :
        : "m"(quiet_nan), "m"(one)
        : "xmm0", "cc");
    expect("sse-ucomisd-nan-flags", 0x1f80, mxcsr());

    {
        u32 result = 0;
        set_mxcsr(default_mxcsr);
        __asm__ volatile("movss %1, %%xmm0\n\tmulss %2, %%xmm0\n\tmovss %%xmm0, %0"
            : "=m"(result)
            : "m"(max_float), "m"(three_float)
            : "xmm0");
        expect("sse-float-overflow-flags", 0x1fa8, mxcsr());
        set_mxcsr(default_mxcsr);
        __asm__ volatile("rcpss %1, %%xmm0\n\tmovss %%xmm0, %0"
            : "=m"(result)
            : "m"(three_float)
            : "xmm0");
        expect("sse-rcp-flags", 0x1f80, mxcsr());
    }

    /* The four rounding modes: to nearest, down, up, toward zero. */
    static const u32 positive[] = {2, 2, 3, 2};
    static const u32 negative[] = {0xfffffffeU, 0xfffffffdU, 0xfffffffeU, 0xfffffffeU};
    static const u64 quotient[] = {third, third, third + 1, third};
    static const u64 negative_quotient[] = {third, third + 1, third, third};
    for (u32 mode = 0; mode < 4; ++mode) {
        const u32 control = default_mxcsr | mode << 13;
        expect("sse-round-cvtsd2si", positive[mode], cvt(two_and_a_half, false, control, csr));
        expect("sse-round-cvtsd2si-flags", control | 0x20, csr);
        expect("sse-round-cvtsd2si-negative", negative[mode],
            cvt(minus_two_and_a_half, false, control, csr));
        expect("sse-round-divsd", quotient[mode], sse<2>(one, three, control).result);
        expect("sse-round-divsd-negative", negative_quotient[mode] | 1ULL << 63,
            sse<2>(minus_one, three, control).result);
    }

    /* FTZ flushes a tiny result, with underflow and precision. */
    got = sse<1>(min_normal, half, default_mxcsr | 0x8000);
    expect("sse-ftz-result", zero, got.result);
    expect("sse-ftz-flags", default_mxcsr | 0x8000 | 0x30, got.csr);
    /* DAZ reads a denormal as zero and raises no DE. */
    got = sse<1>(denormal, one, default_mxcsr | 0x40);
    expect("sse-daz-result", zero, got.result);
    expect("sse-daz-flags", default_mxcsr | 0x40, got.csr);
}

u16 status() {
    u16 value;
    __asm__ volatile("fnstsw %0" : "=m"(value));
    return value;
}

u16 control_word() {
    u16 value;
    __asm__ volatile("fnstcw %0" : "=m"(value));
    return value;
}

void set_control_word(u16 value) {
    __asm__ volatile("fldcw %0" : : "m"(value));
}

/* One x87 binary operation from a clear FPU, stored as a double: the result
 * and the status word's exception bits. */
#define X87_BINARY(operation, result, left, right, flags) \
    __asm__ volatile("fninit\n\tfldl %2\n\t" operation " %3\n\tfstpl %0\n\tfnstsw %1" \
        : "=m"(result), "=m"(flags) \
        : "m"(left), "m"(right))

void x87_flag_cases() {
    u64 result = 0;
    u16 flags = 0;
    X87_BINARY("fdivl", result, one, zero, flags);
    expect("x87-div0-flags", 0x04, flags & 0x3f);
    expect("x87-div0-result", infinity, result);
    X87_BINARY("fdivl", result, zero, zero, flags);
    expect("x87-invalid-flags", 0x01, flags & 0x3f);
    __asm__ volatile("fninit\n\tfldl %1\n\tfsqrt\n\tfstp %%st(0)\n\tfnstsw %0"
        : "=m"(flags)
        : "m"(minus_one));
    expect("x87-sqrt-negative-flags", 0x01, flags & 0x3f);
    X87_BINARY("fdivl", result, one, three, flags);
    expect("x87-inexact-flags", 0x20, flags & 0x3f);
    expect("x87-inexact-result", third, result);
    X87_BINARY("faddl", result, one, one, flags);
    expect("x87-exact-flags", 0, flags & 0x3f);
    X87_BINARY("fmull", result, max_double, two, flags);
    expect("x87-store-overflow-flags", 0x28, flags & 0x3f);
    expect("x87-store-overflow-result", infinity, result);
    X87_BINARY("fmull", result, min_normal, min_normal, flags);
    expect("x87-store-underflow-flags", 0x30, flags & 0x3f);
    expect("x87-store-underflow-result", zero, result);
    __asm__ volatile("fninit\n\tfldl %1\n\tfnstsw %0\n\tfstp %%st(0)"
        : "=m"(flags)
        : "m"(denormal));
    expect_denormal_flag("x87-denormal-operand-flags", 0x02, flags & 0x3f, 0x02);

    u32 integer = 0;
    __asm__ volatile("fninit\n\tfldl %2\n\tfistpl %0\n\tfnstsw %1"
        : "=m"(integer), "=m"(flags)
        : "m"(quiet_nan));
    expect("x87-fist-nan-result", 0x80000000U, integer);
    expect("x87-fist-nan-flags", 0x01, flags & 0x3f);
    __asm__ volatile("fninit\n\tfldl %2\n\tfistpl %0\n\tfnstsw %1"
        : "=m"(integer), "=m"(flags)
        : "m"(ten_to_22));
    expect("x87-fist-large-result", 0x80000000U, integer);
    expect("x87-fist-large-flags", 0x01, flags & 0x3f);

    /* A quiet NaN compares unordered: FUCOMI raises nothing, FCOMI raises
	 * invalid, and both set ZF, PF and CF. */
    for (int signaling = 0; signaling < 2; ++signaling) {
        unsigned char zf = 0, pf = 0, cf = 0;
        if (signaling == 0)
            __asm__ volatile("fninit\n\tfldl %4\n\tfldl %3\n\tfucomi %%st(1), %%st\n\t"
                             "setz %0\n\tsetp %1\n\tsetc %2"
                : "=q"(zf), "=q"(pf), "=q"(cf)
                : "m"(quiet_nan), "m"(one)
                : "cc");
        else
            __asm__ volatile("fninit\n\tfldl %4\n\tfldl %3\n\tfcomi %%st(1), %%st\n\t"
                             "setz %0\n\tsetp %1\n\tsetc %2"
                : "=q"(zf), "=q"(pf), "=q"(cf)
                : "m"(quiet_nan), "m"(one)
                : "cc");
        expect(signaling ? "x87-fcomi-nan-eflags" : "x87-fucomi-nan-eflags", 7,
            static_cast<u32>(zf | pf << 1 | cf << 2));
        expect(signaling ? "x87-fcomi-nan-flags" : "x87-fucomi-nan-flags", signaling ? 0x01 : 0,
            status() & 0x3f);
    }

    /* A ninth push overflows the register stack, a pop of an empty one
	 * underflows it: IE and SF, and C1 tells which. */
    __asm__ volatile("fninit\n\tfld1\n\tfld1\n\tfld1\n\tfld1\n\tfld1\n\tfld1\n\tfld1\n\t"
                     "fld1\n\tfld1\n\tfnstsw %0"
        : "=m"(flags));
    expect("x87-stack-overflow", 0x0241, flags & 0x0241);
    __asm__ volatile("fninit\n\tfstp %%st(0)\n\tfnstsw %0" : "=m"(flags));
    expect("x87-stack-underflow", 0x0041, flags & 0x0241);

    /* SSE and x87 keep their flags apart. */
    set_mxcsr(default_mxcsr);
    X87_BINARY("fdivl", result, one, zero, flags);
    expect("x87-leaves-mxcsr", default_mxcsr, mxcsr());
    __asm__ volatile("fninit");
    (void)sse<2>(one, zero);
    expect("sse-leaves-status-word", 0, status() & 0x3f);
}

void x87_control_cases() {
    __asm__ volatile("fninit");
    expect("x87-control-default", 0x037f, control_word());
    set_control_word(0x027f);
    expect("x87-control-double", 0x027f, control_word());
    set_control_word(0x0c7f);
    expect("x87-control-chop", 0x0c7f, control_word());

    /* Precision control: single drops 2^-30 from 1, double 2^-60, and
	 * extended keeps both. */
    static const u16 precision[] = {0x007f, 0x027f, 0x037f};
    static const u64 keeps_30[] = {zero, two_to_minus_30, two_to_minus_30};
    static const u64 keeps_60[] = {zero, zero, two_to_minus_60};
    static const u64* const tiny[] = {&two_to_minus_30, &two_to_minus_60};
    static const u64* const kept[] = {keeps_30, keeps_60};
    for (int small = 0; small < 2; ++small) {
        for (int mode = 0; mode < 3; ++mode) {
            u64 result = 0;
            __asm__ volatile("fninit\n\tfldcw %1\n\tfldl %2\n\tfaddl %3\n\tfsubl %2\n\t"
                             "fstpl %0"
                : "=m"(result)
                : "m"(precision[mode]), "m"(one), "m"(*tiny[small]));
            expect(
                small ? "x87-precision-2^-60" : "x87-precision-2^-30", kept[small][mode], result);
        }
    }

    /* Rounding control: FIST, FRNDINT and a quotient's last bit. */
    static const u32 positive[] = {2, 2, 3, 2};
    static const u32 negative[] = {0xfffffffeU, 0xfffffffdU, 0xfffffffeU, 0xfffffffeU};
    static const u64 rounded[] = {two, two, three, two};
    static const u64 significand[] = {
        0xaaaaaaaaaaaaaaabULL, 0xaaaaaaaaaaaaaaaaULL, 0xaaaaaaaaaaaaaaabULL, 0xaaaaaaaaaaaaaaaaULL};
    for (u32 mode = 0; mode < 4; ++mode) {
        const u16 control = static_cast<u16>(0x037f | mode << 10);
        u32 integer = 0;
        __asm__ volatile("fninit\n\tfldcw %1\n\tfldl %2\n\tfistpl %0"
            : "=m"(integer)
            : "m"(control), "m"(two_and_a_half));
        expect("x87-round-fist", positive[mode], integer);
        __asm__ volatile("fninit\n\tfldcw %1\n\tfldl %2\n\tfistpl %0"
            : "=m"(integer)
            : "m"(control), "m"(minus_two_and_a_half));
        expect("x87-round-fist-negative", negative[mode], integer);
        u64 result = 0;
        __asm__ volatile("fninit\n\tfldcw %1\n\tfldl %2\n\tfrndint\n\tfstpl %0"
            : "=m"(result)
            : "m"(control), "m"(two_and_a_half));
        expect("x87-round-frndint", rounded[mode], result);
        unsigned char extended[16] = {};
        __asm__ volatile("fninit\n\tfldcw %1\n\tfld1\n\tfdivl %2\n\tfstpt %0"
            : "=m"(extended)
            : "m"(control), "m"(three));
        u64 mantissa = 0;
        u16 exponent = 0;
        __builtin_memcpy(&mantissa, extended, 8);
        __builtin_memcpy(&exponent, extended + 8, 2);
        expect("x87-round-fdiv-exponent", 0x3ffd, exponent);
        expect("x87-round-fdiv-mantissa", significand[mode], mantissa);
    }
    __asm__ volatile("fninit");
}

u64 bytes(const unsigned char* at, int count) {
    u64 value = 0;
    for (int index = count - 1; index >= 0; --index)
        value = value << 8 | at[index];
    return value;
}

void extended_of(const unsigned char* at, u64& mantissa, u64& exponent) {
    mantissa = bytes(at, 8);
    exponent = bytes(at + 8, 2);
}

/* The 28-byte environment and 108-byte state images of 32-bit operand size,
 * which both ABIs use for FNSTENV and FNSAVE. */
void image_cases() {
    static unsigned char environment[28];
    __asm__ volatile("fninit\n\tfld1\n\tfldz\n\tfldl %1\n\tfnstenv %0"
        : "=m"(environment)
        : "m"(infinity));
    expect("fnstenv-control", 0x037f, bytes(environment, 2));
    /* TOP is 5 after three pushes: R7 valid, R6 zero, R5 special. */
    expect("fnstenv-status-top", 0x2800, bytes(environment + 4, 2) & 0x3800);
    expect("fnstenv-tag", 0x1bff, bytes(environment + 8, 2));
    environment[0] = 0x7f;
    environment[1] = 0x02;
    __asm__ volatile("fldenv %0" : : "m"(environment));
    expect("fldenv-control", 0x027f, control_word());

    static unsigned char state[108];
    u16 after_status = 0, after_control = 0;
    __asm__ volatile("fninit\n\tfld1\n\tfldz\n\tfldl %3\n\tfnsave %0\n\tfnstsw %1\n\t"
                     "fnstcw %2"
        : "=m"(state), "=m"(after_status), "=m"(after_control)
        : "m"(infinity));
    expect("fnsave-leaves-status", 0, after_status);
    expect("fnsave-leaves-control", 0x037f, after_control);
    expect("fnsave-control", 0x037f, bytes(state, 2));
    expect("fnsave-tag", 0x1bff, bytes(state + 8, 2));
    static const u64 mantissas[] = {0x8000000000000000ULL, 0, 0x8000000000000000ULL};
    static const u64 exponents[] = {0x7fff, 0, 0x3fff};
    for (int index = 0; index < 3; ++index) {
        u64 mantissa = 0, exponent = 0;
        extended_of(state + 28 + 10 * index, mantissa, exponent);
        expect("fnsave-register-mantissa", mantissas[index], mantissa);
        expect("fnsave-register-exponent", exponents[index], exponent);
    }
    /* The third register becomes 2.0. */
    state[28 + 28] = 0x00;
    state[28 + 29] = 0x40;
    u64 reloaded = 0;
    __asm__ volatile("frstor %1\n\tfstp %%st(0)\n\tfstp %%st(0)\n\tfstpl %0"
        : "=m"(reloaded)
        : "m"(state));
    expect("frstor-register", two, reloaded);
    __asm__ volatile("fninit");
}

void fxsave_cases() {
    static unsigned char area[512] __attribute__((aligned(16)));
    static u64 pattern[16] __attribute__((aligned(16)));
    for (int index = 0; index < 16; ++index)
        pattern[index] = 0x0123456789abcdefULL * (index + 3);
    const u32 control = 0x5f80; /* round up */
    __asm__ volatile("fninit\n\tfld1\n\tldmxcsr %1\n\t"
                     "movdqa 0(%2), %%xmm0\n\tmovdqa 16(%2), %%xmm1\n\t"
                     "movdqa 32(%2), %%xmm2\n\tmovdqa 48(%2), %%xmm3\n\t"
                     "movdqa 64(%2), %%xmm4\n\tmovdqa 80(%2), %%xmm5\n\t"
                     "movdqa 96(%2), %%xmm6\n\tmovdqa 112(%2), %%xmm7\n\t"
                     "fxsave %0\n\tfstp %%st(0)"
        : "=m"(area)
        : "m"(control), "r"(pattern)
        : "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7", "memory");
    set_mxcsr(default_mxcsr);
    expect("fxsave-control", 0x037f, bytes(area, 2));
    expect("fxsave-status-top", 0x3800, bytes(area + 2, 2) & 0x3800);
    expect("fxsave-tag", 0x80, area[4]);
    expect("fxsave-mxcsr", control, bytes(area + 24, 4));
    u64 mantissa = 0, exponent = 0;
    extended_of(area + 32, mantissa, exponent);
    expect("fxsave-st0-mantissa", 0x8000000000000000ULL, mantissa);
    expect("fxsave-st0-exponent", 0x3fff, exponent);
    for (int index = 0; index < 8; ++index) {
        expect("fxsave-xmm-low", pattern[2 * index], bytes(area + 160 + 16 * index, 8));
        expect("fxsave-xmm-high", pattern[2 * index + 1], bytes(area + 168 + 16 * index, 8));
    }
    /* XMM7 and MXCSR come back from the image. */
    for (int index = 0; index < 16; ++index)
        area[160 + 16 * 7 + index] = static_cast<unsigned char>(0xa0 + index);
    area[24] = 0x80;
    area[25] = 0x3f; /* round down */
    static u64 back[2] __attribute__((aligned(16)));
    __asm__ volatile("fxrstor %1\n\tmovdqa %%xmm7, %0"
        : "=m"(back)
        : "m"(area)
        : "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7");
    expect("fxrstor-mxcsr", 0x3f80, mxcsr());
    expect("fxrstor-xmm-low", 0xa7a6a5a4a3a2a1a0ULL, back[0]);
    expect("fxrstor-xmm-high", 0xafaeadacabaaa9a8ULL, back[1]);
    set_mxcsr(default_mxcsr);
    __asm__ volatile("fninit");
}

} // namespace

extern "C" int probe_main(long*) {
    sse_cases();
    x87_flag_cases();
    x87_control_cases();
    image_cases();
    fxsave_cases();
    print("fp-env: abi=");
    print(abi);
    print(" checks=");
    print_number(checks);
    print(" failed=");
    print_number(failures);
    print(" residual=");
    print_number(residuals);
    print(" verdict=");
    print(failures == 0 ? "ok" : "fail");
    print("\n");
    return failures == 0 ? 0 : 2;
}
