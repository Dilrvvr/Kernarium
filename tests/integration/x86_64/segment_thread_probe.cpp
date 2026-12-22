// SPDX-License-Identifier: GPL-2.0-or-later
/* Freestanding x86-64 Linux guest probe: two threads of one process switch
 * between 64-bit and 32-bit code while FS holds the selector of their 32-bit
 * block, as Wine's 32-bit mode inside a 64-bit process does.
 *
 * Each thread has a 64-bit TLS block, set with arch_prctl or CLONE_SETTLS, and
 * a 32-bit one, which GDT entry 12 names. The first thread runs 32-bit code,
 * returns to 64-bit code and clones the second while FS still holds the
 * selector. As on Linux, CLONE_SETTLS gives the second a null selector, and
 * FS:0 reads the 64-bit block in 64-bit code, also after a set_thread_area(),
 * and the 32-bit block after a load of the selector in 32-bit code. Exits with
 * the number of failed checks. */

#include "probe_support.hpp"

namespace {

using probe::put;
using probe::put_number;
using probe::u32;
using probe::u64;
using probe::u8;

constexpr long nr_sched_yield = 24;
constexpr long nr_arch_prctl = 158;
constexpr long nr_futex = 202;
constexpr long ia32_nr_set_thread_area = 243;
constexpr long arch_set_fs = 0x1002;
constexpr long arch_get_fs = 0x1003;
constexpr u64 clone_flags = 0x3d0f00; // a thread with CLONE_SETTLS, both tids
constexpr unsigned rounds = 500;
constexpr unsigned stack_bytes = 16384;

enum Check : unsigned {
    cloned,
    tls64_after_set_thread_area,
    teb_in_32_bit_code,
    teb_after_32_bit_code,
    tls64_after_arch_prctl,
    checks,
};

constexpr const char* names[checks] = {
    "FS selector and base of a new thread",
    "FS:0 in 64-bit code after set_thread_area",
    "FS:0 in 32-bit code with FS=0x63",
    "FS selector and base after 32-bit code",
    "FS:0 in 64-bit code after arch_prctl",
};

struct UserDesc {
    u32 entry_number;
    u32 base_addr;
    u32 limit;
    u32 flags;
};

/* Both below 4 GiB, as 32-bit code and descriptors need. */
alignas(4096) u32 tls64[2][1024];
alignas(4096) u32 teb[2][1024];
alignas(16) u8 stacks[2][stack_bytes];
UserDesc descriptors[2];
volatile u32 tids[2];
volatile u32 arrived;
u32 misses[2][checks];
u32 rounds_run[2];

} // namespace

/* int $0x80. The slice leaves the registers that carry its arguments cut to
 * 32 bits, so the call keeps RBX and RBP, which a caller expects back. */
extern "C" long probe_int80(long number, long argument);

namespace {

long syscall5(long number, long a0, long a1 = 0, long a2 = 0, long a3 = 0) {
    long result;
    register long r10 __asm__("r10") = a3;
    __asm__ volatile("syscall"
        : "=a"(result)
        : "a"(number), "D"(a0), "S"(a1), "d"(a2), "r"(r10)
        : "rcx", "r11", "memory", "cc");
    return result;
}

u32 fs_selector() {
    u32 value;
    __asm__ volatile("mov %%fs, %0" : "=r"(value));
    return value & 0xffff;
}

u32 fs_word() {
    u32 value;
    __asm__ volatile("movl %%fs:0, %0" : "=r"(value) : : "memory");
    return value;
}

u64 fs_base() {
    u64 value = 0;
    syscall5(nr_arch_prctl, arch_get_fs, reinterpret_cast<long>(&value));
    return value;
}

void set_fs(const u32* block) {
    syscall5(nr_arch_prctl, arch_set_fs, reinterpret_cast<long>(block));
}

long set_entry(u32 thread) {
    UserDesc& descriptor = descriptors[thread];
    descriptor = {12, static_cast<u32>(reinterpret_cast<u64>(teb[thread])), 0xfffff, 0x51};
    return probe_int80(ia32_nr_set_thread_area, reinterpret_cast<long>(&descriptor));
}

/* Far transfers to the 32-bit code segment, which loads FS with `selector`
 * and reads FS:0, and back to the 64-bit one. */
u32 read_in_32_bit_code(u32 selector) {
    u32 value;
    __asm__ volatile("pushq $0x23\n\t"
                     "leaq 1f(%%rip), %%rax\n\t"
                     "pushq %%rax\n\t"
                     "lretq\n\t"
                     ".code32\n"
                     "1:\n\t"
                     "movw %%dx, %%fs\n\t"
                     "movl %%fs:0, %%ecx\n\t"
                     "ljmpl $0x33, $2f\n\t"
                     ".code64\n"
                     "2:"
        : "=c"(value)
        : "d"(selector)
        : "rax", "memory", "cc");
    return value;
}

void count(u32 thread, Check check, bool passed) {
    misses[thread][check] += passed ? 0U : 1U;
}

u32 tls64_marker(u32 thread) {
    return 0x64bc0000U + thread;
}

u32 teb_marker(u32 thread) {
    return 0x32eb0000U + thread;
}

} // namespace

extern "C" long probe_clone(u64 flags, void* stack, u32* parent_tid, u32* child_tid, u64 tls);

__asm__(".text\n"
        "probe_int80:\n"
        "	push %rbx\n"
        "	push %rbp\n"
        "	mov %rdi, %rax\n"
        "	mov %rsi, %rbx\n"
        "	int $0x80\n"
        "	cltq\n"
        "	pop %rbp\n"
        "	pop %rbx\n"
        "	ret\n"
        "probe_clone:\n"
        "	mov %rcx, %r10\n"
        "	mov $56, %eax\n"
        "	syscall\n"
        "	test %rax, %rax\n"
        "	jz 1f\n"
        "	ret\n"
        "1:	xor %ebp, %ebp\n"
        "	pop %rdi\n"
        "	pop %rax\n"
        "	call *%rax\n"
        "	mov $60, %eax\n"
        "	xor %edi, %edi\n"
        "	syscall\n"
        "	hlt\n");

namespace {

void thread_body(u64 thread);

long start_thread(u32 thread) {
    u64* top = reinterpret_cast<u64*>(stacks[thread] + stack_bytes);
    top[-2] = thread;
    top[-1] = reinterpret_cast<u64>(thread_body);
    u32* tid = const_cast<u32*>(&tids[thread]);
    return probe_clone(clone_flags, top - 2, tid, tid, reinterpret_cast<u64>(tls64[thread]));
}

void thread_body(u64 argument) {
    const u32 thread = static_cast<u32>(argument);
    if (thread == 1) {
        count(thread, cloned,
            fs_selector() == 0 && fs_base() == reinterpret_cast<u64>(tls64[thread]));
    }
    set_entry(thread);
    count(thread, tls64_after_set_thread_area, fs_word() == tls64_marker(thread));
    if (thread == 0) {
        count(thread, teb_in_32_bit_code, read_in_32_bit_code(0x63) == teb_marker(thread));
        const long second = start_thread(1);
        set_fs(tls64[thread]);
        if (second <= 0) {
            count(thread, cloned, false);
            return;
        }
    }
    __atomic_add_fetch(&arrived, 1, __ATOMIC_ACQ_REL);
    while (__atomic_load_n(&arrived, __ATOMIC_ACQUIRE) < 2)
        syscall5(nr_sched_yield, 0);
    for (unsigned round = 0; round < rounds; ++round) {
        count(thread, teb_in_32_bit_code, read_in_32_bit_code(0x63) == teb_marker(thread));
        count(thread, teb_after_32_bit_code,
            fs_selector() == 0x63 && fs_base() == reinterpret_cast<u64>(teb[thread]));
        set_fs(tls64[thread]);
        count(thread, tls64_after_arch_prctl,
            fs_selector() == 0 && fs_word() == tls64_marker(thread));
        set_entry(thread);
        count(thread, tls64_after_set_thread_area, fs_word() == tls64_marker(thread));
        ++rounds_run[thread];
    }
}

void join(u32 thread) {
    for (;;) {
        const u32 tid = __atomic_load_n(&tids[thread], __ATOMIC_ACQUIRE);
        if (tid == 0)
            return;
        syscall5(nr_futex, reinterpret_cast<long>(&tids[thread]), 0, tid);
    }
}

} // namespace

int probe_main(long*) {
    for (u32 thread = 0; thread < 2; ++thread) {
        tls64[thread][0] = tls64_marker(thread);
        teb[thread][0] = teb_marker(thread);
    }
    if (start_thread(0) <= 0) {
        put("FAIL clone\n");
        return 1;
    }
    join(0);
    join(1);
    unsigned failed = 0;
    for (u32 thread = 0; thread < 2; ++thread) {
        const bool ran = rounds_run[thread] == rounds;
        failed += ran ? 0U : 1U;
        put(ran ? "ok   thread " : "FAIL thread ");
        put_number(thread);
        put(": every round run\n");
        for (unsigned check = 0; check < checks; ++check) {
            const u32 count = misses[thread][check];
            failed += count != 0 ? 1U : 0U;
            put(count == 0 ? "ok   thread " : "FAIL thread ");
            put_number(thread);
            put(": ");
            put(names[check]);
            put(", wrong ");
            put_number(count);
            put("\n");
        }
    }
    put(failed == 0 ? "segment threads as Linux\n" : "segment threads differ from Linux\n");
    return static_cast<int>(failed);
}
