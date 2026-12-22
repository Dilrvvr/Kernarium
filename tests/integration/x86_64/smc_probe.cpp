/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Code that changes while it runs, in the shapes a program that writes code
 * has, under load: each round calls 32 small functions of one page after one
 * action -- a data store on a plain page, on an executable page or on the page
 * of the code, a patched constant, a new function on the same page or on
 * another, or an mprotect round trip -- and every call must run the bytes that
 * are there. Each action is timed; the times are only printed.
 *
 * Prints "smc: abi=... <action> ns=N" lines and
 * "smc: abi=... checks=N failed=F verdict=ok|fail". */
#include "probe_linux.hpp"

using namespace linux_abi;

namespace {

using u32 = unsigned int;
using u8 = unsigned char;

constexpr word region_size = 65536;
constexpr long prot_rw = 3, prot_rx = 5, prot_rwx = 7;
#if defined(__x86_64__)
constexpr long nr_clock_gettime = 228;
#else
constexpr long nr_clock_gettime = 265;
#endif

u32 checks, failures;

void print(const char* text) {
    u32 length = 0;
    while (text[length] != 0)
        ++length;
    raw_syscall(nr_write, 1, static_cast<long>(reinterpret_cast<word>(text)), length);
}

void print_number(u32 value) {
    char buffer[12];
    int at = sizeof(buffer) - 1;
    buffer[at] = 0;
    do {
        buffer[--at] = static_cast<char>('0' + value % 10);
        value /= 10;
    } while (value != 0);
    print(buffer + at);
}

void start_line() {
    print("smc: abi=");
    print(abi);
}

u32 nanoseconds32() {
    word time[2] = {0, 0};
    raw_syscall(nr_clock_gettime, 1, static_cast<long>(reinterpret_cast<word>(time)));
    return static_cast<u32>(time[0]) * 1000000000u + static_cast<u32>(time[1]);
}

u8* map(long protection) {
    const long result = map_memory(region_size, protection, 0x22);
    if (failed(result)) {
        start_line();
        print(" setup failed\n");
        raw_syscall(nr_exit_group, 4);
    }
    return reinterpret_cast<u8*>(static_cast<word>(result));
}

/* "mov $value, %eax; add $1, %eax; ret": the same bytes in 32 and 64 bits. */
void emit(u8* at, u32 value) {
    volatile u8* code = at;
    code[0] = 0xb8;
    *reinterpret_cast<volatile u32*>(at + 1) = value;
    code[5] = 0x05;
    *reinterpret_cast<volatile u32*>(at + 6) = 1;
    code[10] = 0xc3;
}

u32 call(const u8* at) {
    return reinterpret_cast<u32 (*)()>(reinterpret_cast<word>(at))();
}

u32 calls(const u8* base) {
    u32 sum = 0;
    for (int i = 0; i < 32; ++i)
        sum += call(base + 64 * i);
    return sum;
}

enum class Action {
    plain_data,
    executable_data,
    data_on_the_code_page,
    patched_constant,
    new_function_same_page,
    new_function_another_page,
    mprotect_round_trip,
};

void run(const char* name, Action action, u32 rounds) {
    u8* code = map(prot_rwx);
    u8* data = map(action == Action::executable_data ? prot_rwx : prot_rw);
    for (u32 i = 0; i < 32; ++i)
        emit(code + 64 * i, i);
    u32 want = 0;
    for (u32 i = 0; i < 32; ++i)
        want += i + 1;
    u32 wrong = 0, best = ~0u;
    for (int pass = 0; pass < 2; ++pass) {
        const u32 start = nanoseconds32();
        for (u32 k = 0; k < rounds; ++k) {
            u32 expected = want;
            /* A function written this round, which must run. */
            const u8* fresh = nullptr;
            switch (action) {
            case Action::plain_data:
            case Action::executable_data:
                reinterpret_cast<volatile u32*>(data)[k & 63] = k;
                break;
            case Action::data_on_the_code_page:
                reinterpret_cast<volatile u32*>(code + 3072)[k & 63] = k;
                break;
            case Action::patched_constant:
                *reinterpret_cast<volatile u32*>(code + 64 * 5 + 1) = k;
                expected = want - 5 + k;
                break;
            case Action::new_function_same_page:
                fresh = code + 4096 - 64 - 64 * (k & 7);
                emit(const_cast<u8*>(fresh), k);
                break;
            case Action::new_function_another_page:
                fresh = code + 4096 + 64 * (k & 31);
                emit(const_cast<u8*>(fresh), k);
                break;
            case Action::mprotect_round_trip:
                fresh = code + 32768;
                raw_syscall(nr_mprotect, static_cast<long>(reinterpret_cast<word>(code)),
                    region_size, prot_rw);
                emit(const_cast<u8*>(fresh), k);
                raw_syscall(nr_mprotect, static_cast<long>(reinterpret_cast<word>(code)),
                    region_size, prot_rx);
                break;
            }
            if (fresh != nullptr && call(fresh) != k + 1)
                ++wrong;
            if (calls(code) != expected)
                ++wrong;
        }
        const u32 each = (nanoseconds32() - start) / rounds;
        if (each < best)
            best = each;
        if (action == Action::patched_constant) {
            emit(code + 64 * 5, 5);
        } else if (action == Action::mprotect_round_trip) {
            raw_syscall(nr_mprotect, static_cast<long>(reinterpret_cast<word>(code)), region_size,
                prot_rwx);
        }
    }
    ++checks;
    if (wrong != 0)
        ++failures;
    start_line();
    print(" ");
    print(name);
    print(wrong == 0 ? " ok ns=" : " BAD ns=");
    print_number(best);
    if (wrong != 0) {
        print(" wrong=");
        print_number(wrong);
    }
    print("\n");
    raw_syscall(nr_munmap, static_cast<long>(reinterpret_cast<word>(code)), region_size);
    raw_syscall(nr_munmap, static_cast<long>(reinterpret_cast<word>(data)), region_size);
}

} // namespace

extern "C" int probe_main(long*) {
    run("data-plain-page", Action::plain_data, 20000);
    run("data-executable-page", Action::executable_data, 20000);
    run("data-code-page", Action::data_on_the_code_page, 2000);
    run("constant-patched", Action::patched_constant, 2000);
    run("new-function-same-page", Action::new_function_same_page, 2000);
    run("new-function-another-page", Action::new_function_another_page, 2000);
    run("mprotect-64k", Action::mprotect_round_trip, 2000);
    start_line();
    print(" checks=");
    print_number(checks);
    print(" failed=");
    print_number(failures);
    print(failures == 0 ? " verdict=ok\n" : " verdict=fail\n");
    return failures != 0;
}
