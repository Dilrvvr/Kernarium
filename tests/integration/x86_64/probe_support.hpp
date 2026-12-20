/* SPDX-License-Identifier: GPL-2.0-or-later */
/* The freestanding runtime the CPU-feature probes share (vaes_probe.cpp,
 * vpclmulqdq_probe.cpp and rdtscp_probe.cpp): system calls, console output,
 * the clock, a deterministic random generator, CPUID and the process entry.
 * A probe defines `int probe_main(long *stack)`, which receives the initial
 * stack (argc, then argv); its return value is the exit status. */
#pragma once

/* The x86 JIT runs a tight loop faster or slower depending on where the loop
 * sits in guest code and where its operand arrays sit in memory; the gadget
 * engine does not show it. Building with -DPROBE_PAD=N (a multiple of 16)
 * moves every kernel and, behind it, the data by N bytes, so a comparison can
 * be made at several placements. */
#ifndef PROBE_PAD
#define PROBE_PAD 0
#endif
#define PROBE_STRING_(text) #text
#define PROBE_STRING(text) PROBE_STRING_(text)
__asm__(".text\n\t.p2align 4\n\t.skip " PROBE_STRING(
    PROBE_PAD) ", 0x90\n"
               ".bss\n\t.p2align 6\n\t.skip " PROBE_STRING(PROBE_PAD) "\n\t.text\n");

namespace probe {

using u8 = unsigned char;
using u16 = unsigned short;
using u32 = unsigned int;
using u64 = unsigned long;
using i64 = long;

inline long raw_syscall(long number, long a0 = 0, long a1 = 0, long a2 = 0) {
    long result;
    __asm__ volatile("syscall"
        : "=a"(result)
        : "a"(number), "D"(a0), "S"(a1), "d"(a2)
        : "rcx", "r11", "memory", "cc");
    return result;
}

constexpr long nr_write = 1;
constexpr long nr_clock_gettime = 228;

inline void put(const char* text) {
    long length = 0;
    while (text[length] != '\0')
        ++length;
    raw_syscall(nr_write, 1, reinterpret_cast<long>(text), length);
}

inline void put_number(u64 value) {
    char text[24];
    int position = 23;
    text[position] = '\0';
    do {
        text[--position] = static_cast<char>('0' + value % 10);
        value /= 10;
    } while (value != 0);
    put(text + position);
}

inline void put_hex(u64 value) {
    char text[19];
    int position = 18;
    text[position] = '\0';
    do {
        text[--position] = "0123456789abcdef"[value & 0xf];
        value >>= 4;
    } while (value != 0);
    text[--position] = 'x';
    text[--position] = '0';
    put(text + position);
}

inline bool equal(const char* left, const char* right) {
    while (*left != '\0' && *left == *right) {
        ++left;
        ++right;
    }
    return *left == *right;
}

/* A count is a positive decimal number that fills the whole text, small
 * enough for 64 bits; it divides the time of a batch. */
inline bool parse_count(const char* text, u64& value) {
    if (*text == '\0')
        return false;
    u64 result = 0;
    for (; *text != '\0'; ++text) {
        if (*text < '0' || *text > '9')
            return false;
        const u64 digit = static_cast<u64>(*text - '0');
        if (result > (~u64{0} - digit) / 10)
            return false;
        result = result * 10 + digit;
    }
    value = result;
    return result != 0;
}

inline u64 now_ns() {
    struct {
        long seconds;
        long nanoseconds;
    } time{};
    raw_syscall(nr_clock_gettime, 1, reinterpret_cast<long>(&time));
    return static_cast<u64>(time.seconds) * 1000000000UL + static_cast<u64>(time.nanoseconds);
}

inline u32 random_state = 0x2545f491U;

inline u32 random_word() {
    random_state ^= random_state << 13;
    random_state ^= random_state >> 17;
    random_state ^= random_state << 5;
    return random_state;
}

struct Cpuid {
    u32 eax, ebx, ecx, edx;
};

inline Cpuid cpuid(u32 leaf, u32 subleaf) {
    Cpuid result;
    __asm__ volatile("cpuid"
        : "=a"(result.eax), "=b"(result.ebx), "=c"(result.ecx), "=d"(result.edx)
        : "a"(leaf), "c"(subleaf));
    return result;
}

inline u64 xgetbv0() {
    u32 low, high;
    __asm__ volatile("xgetbv" : "=a"(low), "=d"(high) : "c"(0));
    return (static_cast<u64>(high) << 32) | low;
}

/* Leaf 7 subleaf 0 is readable, the operating system enables YMM state and
 * the processor has AVX2. */
inline bool has_avx2() {
    if (cpuid(0, 0).eax < 7)
        return false;
    const Cpuid one = cpuid(1, 0);
    if ((one.ecx >> 27 & 1) == 0 || (one.ecx >> 28 & 1) == 0 || (xgetbv0() & 6) != 6)
        return false;
    return (cpuid(7, 0).ebx >> 5 & 1) != 0;
}

/* A plain dependent integer chain: it uses none of the features under test,
 * so its two timings in one run bracket a change of the machine's speed. */
inline u64 control_kernel(u64 iterations) {
    u64 value = 0x9e3779b97f4a7c15UL;
    for (u64 i = 0; i < iterations; ++i) {
        value ^= value << 13;
        value ^= value >> 7;
        value ^= value << 17;
        value += i;
    }
    return value;
}

inline volatile u64 sink;

inline void row(const char* kernel, const char* arm, u64 batch, u64 ns, u64 calls) {
    put("bench ");
    put(kernel);
    put(" ");
    put(arm);
    put(" batch=");
    put_number(batch);
    put(" ns_per_call=");
    put_number(ns / calls);
    put("\n");
}

} // namespace probe

int probe_main(long* stack);

extern "C" {

/* The compiler may turn a loop into these; a freestanding program has no
 * libc to provide them. */
void* memset(void* destination, int value, unsigned long count) {
    void* result = destination;
    __asm__ volatile("rep stosb" : "+D"(destination), "+c"(count) : "a"(value) : "memory");
    return result;
}

void* memcpy(void* destination, const void* source, unsigned long count) {
    void* result = destination;
    __asm__ volatile("rep movsb" : "+D"(destination), "+S"(source), "+c"(count) : : "memory");
    return result;
}

int probe_entry(long* stack) {
    return probe_main(stack);
}
}

__asm__(".text\n"
        ".global _start\n"
        ".type _start,@function\n"
        "_start:\n"
        "	xor %ebp, %ebp\n"
        "	mov %rsp, %rdi\n"
        "	and $-16, %rsp\n"
        "	call probe_entry\n"
        "	mov %eax, %edi\n"
        "	mov $231, %eax\n"
        "	syscall\n"
        "	hlt\n"
        ".size _start,.-_start\n");
