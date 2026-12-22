// SPDX-License-Identifier: GPL-2.0-or-later
/* Freestanding x86-64 Linux guest probe: the FS and GS selectors and bases
 * that a program, its new threads and its tracer see match x86-64 Linux.
 *
 * Linux loads a null selector into FS or GS whenever it sets the base:
 * arch_prctl(ARCH_SET_FS or ARCH_SET_GS) and a thread's CLONE_SETTLS. A later
 * set_thread_area() of the entry the old selector named then leaves the base
 * alone, which Wine's 32-bit mode needs. A base of TASK_SIZE_MAX or more fails
 * with EPERM (arch_prctl, clone) or EIO (ptrace), a 32-bit arch_prctl() has no
 * FS or GS operations, and clone() through int $0x80 takes a struct user_desc.
 * Prints one line per case and exits with the number of failures. */

#include "probe_support.hpp"

namespace {

using probe::put;
using probe::put_hex;
using probe::u32;
using probe::u64;
using probe::u8;

constexpr long nr_mmap = 9;
constexpr long nr_getpid = 39;
constexpr long nr_fork = 57;
constexpr long nr_exit_group = 231;
constexpr long nr_wait4 = 61;
constexpr long nr_kill = 62;
constexpr long nr_ptrace = 101;
constexpr long nr_arch_prctl = 158;
constexpr long nr_futex = 202;
constexpr long ia32_nr_set_thread_area = 243;
constexpr long ia32_nr_arch_prctl = 384;

constexpr long arch_set_gs = 0x1001;
constexpr long arch_set_fs = 0x1002;
constexpr long arch_get_fs = 0x1003;
constexpr long arch_get_gs = 0x1004;
constexpr long arch_get_cpuid = 0x1011;

constexpr long ptrace_traceme = 0;
constexpr long ptrace_peekuser = 3;
constexpr long ptrace_pokeuser = 6;
constexpr long ptrace_kill = 8;
constexpr long ptrace_getregs = 12;
constexpr long ptrace_setregs = 13;
constexpr long ptrace_setregset = 0x4205;
constexpr long nt_prstatus = 1;
constexpr long user_fs_base = 21 * 8;
constexpr long user_gs_base = 22 * 8;
constexpr unsigned user_registers = 27;

constexpr long eperm = -1;
constexpr long eio = -5;
constexpr long einval = -22;

constexpr u64 task_size_max = 0x7ffffffff000UL;
constexpr u64 clone_thread_flags = 0x50f00; // VM, FS, FILES, SIGHAND, THREAD, SYSVSEM
constexpr u64 clone_settls = 0x80000;
constexpr u64 clone_parent_settid = 0x100000;
constexpr u64 clone_child_cleartid = 0x200000;

struct UserDesc {
    u32 entry_number;
    u32 base_addr;
    u32 limit;
    u32 flags;
};

long syscall6(
    long number, long a0, long a1 = 0, long a2 = 0, long a3 = 0, long a4 = 0, long a5 = 0) {
    long result;
    register long r10 __asm__("r10") = a3;
    register long r8 __asm__("r8") = a4;
    register long r9 __asm__("r9") = a5;
    __asm__ volatile("syscall"
        : "=a"(result)
        : "a"(number), "D"(a0), "S"(a1), "d"(a2), "r"(r10), "r"(r8), "r"(r9)
        : "rcx", "r11", "memory", "cc");
    return result;
}

long ia32_call(long number, long a0, long a1 = 0) {
    long result;
    __asm__ volatile("int $0x80"
        : "=a"(result)
        : "a"(number), "b"(a0), "c"(a1)
        : "r8", "r9", "r10", "r11", "memory", "cc");
    return static_cast<int>(result);
}

u32 fs_selector() {
    u32 value;
    __asm__ volatile("mov %%fs, %0" : "=r"(value));
    return value & 0xffff;
}

u32 gs_selector() {
    u32 value;
    __asm__ volatile("mov %%gs, %0" : "=r"(value));
    return value & 0xffff;
}

void load_fs(u32 selector) {
    __asm__ volatile("mov %0, %%fs" : : "r"(selector) : "memory");
}

void load_gs(u32 selector) {
    __asm__ volatile("mov %0, %%gs" : : "r"(selector) : "memory");
}

u64 arch_base(long operation) {
    u64 value = 0;
    syscall6(nr_arch_prctl, operation, reinterpret_cast<long>(&value));
    return value;
}

u64 fs_base() {
    return arch_base(arch_get_fs);
}

u64 gs_base() {
    return arch_base(arch_get_gs);
}

long set_base(long operation, u64 base) {
    return syscall6(nr_arch_prctl, operation, static_cast<long>(base));
}

UserDesc descriptor; // below 4 GiB, where int $0x80 reads it

long set_entry(u32 entry, u64 base) {
    descriptor = {entry, static_cast<u32>(base), 0xfffff, 0x51};
    return ia32_call(ia32_nr_set_thread_area, reinterpret_cast<long>(&descriptor));
}

u32 failures;

void check(const char* name, u64 got, u64 want) {
    const bool ok = got == want;
    put(ok ? "ok   " : "FAIL ");
    put(name);
    put(" got ");
    put_hex(got);
    put(" want ");
    put_hex(want);
    put("\n");
    failures += ok ? 0U : 1U;
}

} // namespace

/* clone(2) and clone through int $0x80, whose child runs the function and
 * argument its new stack holds, then exits. */
extern "C" {
long probe_clone(u64 flags, void* stack, u32* parent_tid, u32* child_tid, u64 tls);
long probe_clone_ia32(u64 flags, void* stack, u32* tid, UserDesc* tls);
}

__asm__(".text\n"
        "probe_clone:\n"
        "	mov %rcx, %r10\n"
        "	mov $56, %eax\n"
        "	syscall\n"
        "	test %rax, %rax\n"
        "	jz probe_thread\n"
        "	ret\n"
        "probe_clone_ia32:\n"
        "	push %rbx\n"
        "	mov %rdi, %rbx\n" // flags
        "	mov %rdx, %rdi\n" // child tid
        "	mov %rsi, %rdx\n" // stack, moved to rcx below
        "	mov %rcx, %rsi\n" // user_desc
        "	mov %rdx, %rcx\n" // stack
        "	mov %rdi, %rdx\n" // parent tid
        "	mov $120, %eax\n"
        "	int $0x80\n"
        "	test %eax, %eax\n"
        "	jz probe_thread\n"
        "	pop %rbx\n"
        "	movslq %eax, %rax\n"
        "	ret\n"
        "probe_thread:\n"
        "	xor %ebp, %ebp\n"
        "	pop %rdi\n"
        "	pop %rax\n"
        "	call *%rax\n"
        "	mov $60, %eax\n"
        "	xor %edi, %edi\n"
        "	syscall\n"
        "	hlt\n");

namespace {

using Body = void (*)(u64);

alignas(16) u8 thread_stack[16384];
volatile u32 thread_tid;

void* prepare_stack(Body body, u64 argument) {
    u64* top = reinterpret_cast<u64*>(thread_stack + sizeof(thread_stack));
    top[-2] = argument;
    top[-1] = reinterpret_cast<u64>(body);
    return top - 2;
}

void join_thread() {
    for (;;) {
        const u32 tid = __atomic_load_n(&thread_tid, __ATOMIC_ACQUIRE);
        if (tid == 0)
            return;
        syscall6(nr_futex, reinterpret_cast<long>(&thread_tid), 0, tid);
    }
}

/* Runs `body(argument)` on a thread that clone(2) makes with `flags` added. */
long run_thread(u64 flags, u64 tls, Body body, u64 argument) {
    u32* tid = const_cast<u32*>(&thread_tid);
    const long result =
        probe_clone(clone_thread_flags | clone_parent_settid | clone_child_cleartid | flags,
            prepare_stack(body, argument), tid, tid, tls);
    if (result > 0)
        join_thread();
    return result;
}

u8* region;

u64 block(u32 index) {
    return reinterpret_cast<u64>(region) + 0x1000UL * index;
}

u32 marker(u32 index) {
    return 0x5eed0000U + index;
}

void inheriting_thread(u64 expected_base) {
    check("thread without CLONE_SETTLS: FS selector", fs_selector(), 0x63);
    check("thread without CLONE_SETTLS: FS base", fs_base(), expected_base);
}

void settls_thread(u64 tls) {
    check("thread with CLONE_SETTLS: FS selector", fs_selector(), 0);
    check("thread with CLONE_SETTLS: FS base", fs_base(), tls);
    check("thread with CLONE_SETTLS: set_thread_area(12)",
        static_cast<u64>(set_entry(12, block(5))), 0);
    check("thread with CLONE_SETTLS: FS base after it", fs_base(), tls);
}

/* Reads GDT entry 13, which clone through int $0x80 installed for it. */
void ia32_settls_thread(u64 expected) {
    load_gs(0x6b);
    u32 value;
    __asm__ volatile("movl %%gs:0, %0" : "=r"(value));
    check("int $0x80 clone with CLONE_SETTLS: GS:0", value, expected);
}

void unwanted_thread(u64) {}

void selector_cases() {
    check("set_thread_area(12)", static_cast<u64>(set_entry(12, block(1))), 0);
    load_fs(0x63);
    check("FS=0x63: FS base", fs_base(), block(1));
    check("ARCH_SET_FS", static_cast<u64>(set_base(arch_set_fs, block(2))), 0);
    check("ARCH_SET_FS: FS selector", fs_selector(), 0);
    check("ARCH_SET_FS: FS base", fs_base(), block(2));
    set_entry(12, block(3));
    check("then set_thread_area(12): FS base", fs_base(), block(2));

    set_entry(13, block(1));
    load_gs(0x6b);
    check("GS=0x6b: GS base", gs_base(), block(1));
    check("ARCH_SET_GS", static_cast<u64>(set_base(arch_set_gs, block(2))), 0);
    check("ARCH_SET_GS: GS selector", gs_selector(), 0);
    set_entry(13, block(3));
    check("then set_thread_area(13): GS base", gs_base(), block(2));
}

void limit_cases() {
    load_fs(0x63); // entry 12 holds block 3
    check("ARCH_SET_FS(TASK_SIZE_MAX)", static_cast<u64>(set_base(arch_set_fs, task_size_max)),
        static_cast<u64>(eperm));
    check("refused ARCH_SET_FS: FS selector", fs_selector(), 0x63);
    check("refused ARCH_SET_FS: FS base", fs_base(), block(3));
    check("ARCH_SET_FS(1 << 47)", static_cast<u64>(set_base(arch_set_fs, 1UL << 47)),
        static_cast<u64>(eperm));
    check("ARCH_SET_GS(TASK_SIZE_MAX)", static_cast<u64>(set_base(arch_set_gs, task_size_max)),
        static_cast<u64>(eperm));
    check("ARCH_SET_FS(TASK_SIZE_MAX - 1)",
        static_cast<u64>(set_base(arch_set_fs, task_size_max - 1)), 0);
    check("then FS base", fs_base(), task_size_max - 1);
    set_base(arch_set_fs, block(2));

    static u64 word; // below 4 GiB, where a 32-bit pointer reaches it
    check("32-bit arch_prctl(ARCH_SET_FS)",
        static_cast<u64>(ia32_call(ia32_nr_arch_prctl, arch_set_fs, static_cast<long>(block(2)))),
        static_cast<u64>(einval));
    check("32-bit arch_prctl(ARCH_GET_FS)",
        static_cast<u64>(ia32_call(ia32_nr_arch_prctl, arch_get_fs, reinterpret_cast<long>(&word))),
        static_cast<u64>(einval));
    check("32-bit arch_prctl(ARCH_GET_CPUID)",
        static_cast<u64>(ia32_call(ia32_nr_arch_prctl, arch_get_cpuid)), 1);
}

void thread_cases() {
    set_entry(12, block(1));
    load_fs(0x63);
    check("thread without CLONE_SETTLS",
        run_thread(0, 0, inheriting_thread, block(1)) > 0 ? 1U : 0U, 1);
    check("thread with CLONE_SETTLS",
        run_thread(clone_settls, block(4), settls_thread, block(4)) > 0 ? 1U : 0U, 1);
    check("CLONE_SETTLS at TASK_SIZE_MAX",
        static_cast<u64>(run_thread(clone_settls, task_size_max, unwanted_thread, 0)),
        static_cast<u64>(eperm));

    set_entry(13, block(3));
    *reinterpret_cast<u32*>(block(6)) = marker(6);
    static UserDesc child_tls;
    child_tls = {13, static_cast<u32>(block(6)), 0xfffff, 0x51};
    u32* tid = const_cast<u32*>(&thread_tid);
    const long result = probe_clone_ia32(
        clone_thread_flags | clone_parent_settid | clone_child_cleartid | clone_settls,
        prepare_stack(ia32_settls_thread, marker(6)), tid, &child_tls);
    if (result > 0)
        join_thread(); // the thread prints its case first
    check("int $0x80 clone with CLONE_SETTLS", result > 0 ? 1U : 0U, 1);
}

long ptrace_call(long request, long pid, long address, long data) {
    return syscall6(nr_ptrace, request, pid, address, data);
}

void tracer_cases() {
    const long pid = syscall6(nr_fork, 0);
    if (pid == 0) {
        ptrace_call(ptrace_traceme, 0, 0, 0);
        syscall6(nr_kill, syscall6(nr_getpid, 0), 19);
        syscall6(nr_exit_group, 0);
    }
    u32 status = 0;
    syscall6(nr_wait4, pid, reinterpret_cast<long>(&status), 0, 0);
    check("tracee stopped", status & 0xff, 0x7f);
    check("PTRACE_POKEUSER(fs_base, 1 << 47)",
        static_cast<u64>(ptrace_call(ptrace_pokeuser, pid, user_fs_base, 1L << 47)),
        static_cast<u64>(eio));
    check("PTRACE_POKEUSER(gs_base, TASK_SIZE_MAX)",
        static_cast<u64>(
            ptrace_call(ptrace_pokeuser, pid, user_gs_base, static_cast<long>(task_size_max))),
        static_cast<u64>(eio));
    check("PTRACE_POKEUSER(fs_base)",
        static_cast<u64>(
            ptrace_call(ptrace_pokeuser, pid, user_fs_base, static_cast<long>(block(2)))),
        0);
    u64 word = 0;
    ptrace_call(ptrace_peekuser, pid, user_fs_base, reinterpret_cast<long>(&word));
    check("then PTRACE_PEEKUSER(fs_base)", word, block(2));

    static u64 registers[user_registers];
    ptrace_call(ptrace_getregs, pid, 0, reinterpret_cast<long>(registers));
    registers[user_fs_base / 8] = 1UL << 47;
    check("PTRACE_SETREGS with fs_base 1 << 47",
        static_cast<u64>(ptrace_call(ptrace_setregs, pid, 0, reinterpret_cast<long>(registers))),
        static_cast<u64>(eio));
    registers[user_fs_base / 8] = task_size_max - 1;
    check("PTRACE_SETREGS with fs_base TASK_SIZE_MAX - 1",
        static_cast<u64>(ptrace_call(ptrace_setregs, pid, 0, reinterpret_cast<long>(registers))),
        0);

    static struct {
        u64* base;
        u64 length;
    } vector;
    vector.base = registers;
    vector.length = sizeof(registers);
    registers[user_fs_base / 8] = 1UL << 47;
    check("PTRACE_SETREGSET with fs_base 1 << 47",
        static_cast<u64>(
            ptrace_call(ptrace_setregset, pid, nt_prstatus, reinterpret_cast<long>(&vector))),
        static_cast<u64>(eio));
    registers[user_fs_base / 8] = block(2);
    check("PTRACE_SETREGSET with a user fs_base",
        static_cast<u64>(
            ptrace_call(ptrace_setregset, pid, nt_prstatus, reinterpret_cast<long>(&vector))),
        0);
    ptrace_call(ptrace_kill, pid, 0, 0);
    syscall6(nr_wait4, pid, reinterpret_cast<long>(&status), 0, 0);
}

} // namespace

int probe_main(long*) {
    /* MAP_PRIVATE | MAP_ANONYMOUS | MAP_32BIT, so that a 32-bit descriptor
     * can hold a base in it. */
    const long mapped = syscall6(nr_mmap, 0, 0x8000, 3, 0x62, -1);
    if (mapped < 0) {
        put("FAIL mmap\n");
        return 1;
    }
    region = reinterpret_cast<u8*>(mapped);
    for (u32 index = 1; index < 6; ++index)
        *reinterpret_cast<u32*>(block(index)) = marker(index);
    selector_cases();
    limit_cases();
    thread_cases();
    tracer_cases();
    put(failures == 0 ? "segment bases as Linux\n" : "segment bases differ from Linux\n");
    return static_cast<int>(failures);
}
