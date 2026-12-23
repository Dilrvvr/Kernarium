// SPDX-License-Identifier: GPL-2.0-or-later
/* Freestanding i386 Linux guest probe: the FS and GS selectors and bases of a
 * 32-bit program match x86 Linux.
 *
 * Sigreturn and a tracer's register writes give a selector they change its
 * descriptor's base, from the GDT or the LDT, set_thread_area() clearing the
 * entry a selector names clears the selector, sigreturn reads a selector it
 * cannot load as null, a tracer may not write a selector without RPL 3, the
 * NT_386_TLS regset reads and writes the TLS entries and is in a core dump
 * only while one is set, arch_prctl() has no FS or GS operations, and a
 * thread gets its TLS from clone(). Prints one line per case and exits with
 * the number of failures. */

namespace {

using u8 = unsigned char;
using u32 = unsigned int;

constexpr u32 nr_exit = 1;
constexpr u32 nr_fork = 2;
constexpr u32 nr_read = 3;
constexpr u32 nr_write = 4;
constexpr u32 nr_open = 5;
constexpr u32 nr_close = 6;
constexpr u32 nr_unlink = 10;
constexpr u32 nr_chdir = 12;
constexpr u32 nr_lseek = 19;
constexpr u32 nr_getpid = 20;
constexpr u32 nr_ptrace = 26;
constexpr u32 nr_kill = 37;
constexpr u32 nr_setrlimit = 75;
constexpr u32 nr_wait4 = 114;
constexpr u32 nr_modify_ldt = 123;
constexpr u32 nr_rt_sigaction = 174;
constexpr u32 nr_futex = 240;
constexpr u32 nr_set_thread_area = 243;
constexpr u32 nr_arch_prctl = 384;

constexpr u32 sighup = 1;
constexpr u32 sigusr1 = 10;
constexpr u32 sigusr2 = 12;
constexpr u32 sigalrm = 14;
constexpr u32 sigstop = 19;
constexpr u32 sigabrt = 6;
constexpr u32 sa_siginfo = 4;
constexpr u32 sa_restorer = 0x04000000;

constexpr u32 ptrace_traceme = 0;
constexpr u32 ptrace_pokeuser = 6;
constexpr u32 ptrace_cont = 7;
constexpr u32 ptrace_kill = 8;
constexpr u32 ptrace_getregs = 12;
constexpr u32 ptrace_setregs = 13;
constexpr u32 ptrace_syscall = 24;
constexpr u32 ptrace_getregset = 0x4204;
constexpr u32 ptrace_setregset = 0x4205;
constexpr u32 nt_prstatus = 1;
constexpr u32 nt_386_tls = 0x200;
/* Indexes in user_regs_struct. */
constexpr u32 user_ds = 7;
constexpr u32 user_es = 8;
constexpr u32 user_fs = 9;
constexpr u32 user_gs = 10;
constexpr u32 user_orig_ax = 11;
constexpr u32 user_cs = 13;
constexpr u32 user_ss = 16;
constexpr u32 eio = static_cast<u32>(-5);
constexpr u32 einval = static_cast<u32>(-22);

/* Offsets into the i386 struct ucontext and struct sigcontext, in words. */
constexpr u32 context_mcontext = 5;
constexpr u32 sigcontext_gs = 0;
constexpr u32 sigcontext_es = 2;
constexpr u32 sigcontext_ds = 3;

constexpr u32 entry_a = 12;
constexpr u32 entry_b = 13;
constexpr u32 selector_a = entry_a * 8 + 3;
constexpr u32 selector_b = entry_b * 8 + 3;
constexpr u32 selector_ldt = 0 * 8 + 4 + 3;
constexpr u32 selector_ldt_moved = 1 * 8 + 4 + 3;
constexpr u32 selector_empty = 7 * 8 + 3; // an empty GDT entry
constexpr u32 selector_empty_tls = 14 * 8 + 3;
constexpr u32 flat_data = 0x2b;
constexpr u32 flat_code = 0x23;
constexpr u32 per_cpu = 15 * 8 + 3; // the read-only per-CPU segment
constexpr u32 selector_execute_only = 2 * 8 + 4 + 3;
constexpr u32 marker_a = 0x0000aaaaU;
constexpr u32 marker_b = 0x0000bbbbU;
constexpr u32 marker_thread = 0x0000ccccU;
constexpr u32 marker_ldt = 0x0000ddddU;

struct UserDesc {
    u32 entry_number;
    u32 base_addr;
    u32 limit;
    u32 flags;
};

struct KernelSigaction {
    void (*handler)();
    u32 flags;
    void (*restorer)();
    u32 mask[2];
};

} // namespace

extern "C" {
long probe_syscall(u32 number, u32 a0, u32 a1, u32 a2, u32 a3, u32 a4, u32 a5);
long probe_clone(u32 flags, void* stack, u32* parent_tid, UserDesc* tls, u32* child_tid);
void probe_restore_rt();
void* memset(void* destination, int value, unsigned size);
}

__asm__(".text\n"
        "probe_syscall:\n"
        "	push %ebx\n"
        "	push %esi\n"
        "	push %edi\n"
        "	push %ebp\n"
        "	mov 20(%esp), %eax\n"
        "	mov 24(%esp), %ebx\n"
        "	mov 28(%esp), %ecx\n"
        "	mov 32(%esp), %edx\n"
        "	mov 36(%esp), %esi\n"
        "	mov 40(%esp), %edi\n"
        "	mov 44(%esp), %ebp\n"
        "	int $0x80\n"
        "	pop %ebp\n"
        "	pop %edi\n"
        "	pop %esi\n"
        "	pop %ebx\n"
        "	ret\n"
        "probe_clone:\n"
        "	push %ebx\n"
        "	push %esi\n"
        "	push %edi\n"
        "	mov 16(%esp), %ebx\n"
        "	mov 20(%esp), %ecx\n"
        "	mov 24(%esp), %edx\n"
        "	mov 28(%esp), %esi\n"
        "	mov 32(%esp), %edi\n"
        "	mov $120, %eax\n"
        "	int $0x80\n"
        "	test %eax, %eax\n"
        "	jnz 1f\n"
        "	pop %eax\n"
        "	call *%eax\n"
        "	mov $1, %eax\n"
        "	xor %ebx, %ebx\n"
        "	int $0x80\n"
        "1:	pop %edi\n"
        "	pop %esi\n"
        "	pop %ebx\n"
        "	ret\n"
        "probe_restore_rt:\n"
        "	mov $173, %eax\n"
        "	int $0x80\n"
        ".globl _start\n"
        "_start:\n"
        "	and $-16, %esp\n"
        "	call probe_main32\n"
        "	mov %eax, %ebx\n"
        "	mov $252, %eax\n"
        "	int $0x80\n");

void* memset(void* destination, int value, unsigned size) {
    u8* bytes = static_cast<u8*>(destination);
    for (unsigned index = 0; index < size; ++index)
        bytes[index] = static_cast<u8>(value);
    return destination;
}

namespace {

template <typename T> u32 word(T value) {
    return static_cast<u32>(__builtin_bit_cast(__UINTPTR_TYPE__, value));
}

long call(u32 number, u32 a0 = 0, u32 a1 = 0, u32 a2 = 0, u32 a3 = 0) {
    return probe_syscall(number, a0, a1, a2, a3, 0, 0);
}

void put(const char* text) {
    u32 size = 0;
    while (text[size] != 0)
        ++size;
    call(nr_write, 1, word(text), size);
}

void put_hex(u32 value) {
    char text[9] = {};
    for (int digit = 7; digit >= 0; --digit, value >>= 4)
        text[digit] = "0123456789abcdef"[value & 15];
    put(text);
}

u32 failures;

void check(const char* name, u32 got, u32 want) {
    const bool ok = got == want;
    put(ok ? "ok   " : "FAIL ");
    put(name);
    put(" got 0x");
    put_hex(got);
    put(" want 0x");
    put_hex(want);
    put("\n");
    failures += ok ? 0U : 1U;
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

u32 fs_word() {
    u32 value;
    __asm__ volatile("movl %%fs:0, %0" : "=r"(value) : : "memory");
    return value;
}

u32 gs_word() {
    u32 value;
    __asm__ volatile("movl %%gs:0, %0" : "=r"(value) : : "memory");
    return value;
}

u32 block_a[16];
u32 block_b[16];
u32 block_thread[16];
u32 block_ldt[16];

long set_entry(u32 entry, const u32* block) {
    UserDesc descriptor{entry, word(block), 0xfffff, 0x51};
    return call(nr_set_thread_area, word(&descriptor));
}

long set_ldt_entry(u32 entry, const u32* block) {
    UserDesc descriptor{entry, word(block), 0xfffff, 0x51};
    return call(nr_modify_ldt, 1, word(&descriptor), sizeof(descriptor));
}

/* What SIGUSR2's handler writes into its frame: GS, and ES and DS unless
 * zero, then a SIGHUP to itself when `again` says so. SIGHUP's handler reads
 * its own frame, as sigreturn from the first left the task, and restores it. */
u32 frame_gs;
u32 frame_es;
u32 frame_ds;
u32 again;
u32 seen_gs;
u32 seen_es;
u32 seen_ds;
u32 kept_gs;
u32 moved;

void on_signal(int number, void*, u32* context) {
    u32* saved = context + context_mcontext;
    if (number == static_cast<int>(sigusr1)) {
        load_fs(selector_b);
    } else if (number == static_cast<int>(sigusr2)) {
        saved[sigcontext_gs] = frame_gs;
        if (frame_es != 0)
            saved[sigcontext_es] = frame_es;
        if (frame_ds != 0)
            saved[sigcontext_ds] = frame_ds;
        if (again != 0)
            call(nr_kill, static_cast<u32>(call(nr_getpid)), sighup);
    } else if (number == static_cast<int>(sighup)) {
        seen_gs = saved[sigcontext_gs] & 0xffff;
        seen_es = saved[sigcontext_es] & 0xffff;
        seen_ds = saved[sigcontext_ds] & 0xffff;
        saved[sigcontext_gs] = kept_gs;
        saved[sigcontext_es] = saved[sigcontext_ds] = flat_data;
    } else {
        moved = static_cast<u32>(set_ldt_entry(1, block_b));
    }
}

void install(u32 number) {
    /* SIGHUP waits for SIGUSR2's handler to return. */
    KernelSigaction action{reinterpret_cast<void (*)()>(on_signal), sa_siginfo | sa_restorer,
        probe_restore_rt, {number == sigusr2 ? 1U << (sighup - 1) : 0U, 0}};
    call(nr_rt_sigaction, number, word(&action), 0, 8);
}

void segment_cases() {
    set_entry(entry_b, block_b);
    install(sigusr1);
    install(sigusr2);
    const u32 self = static_cast<u32>(call(nr_getpid));

    load_fs(selector_a);
    call(nr_kill, self, sigusr1); // the handler loads FS with entry B
    check("sigreturn of a changed FS: selector", fs_selector(), selector_a);
    check("sigreturn of a changed FS: FS:0", fs_word(), marker_a);

    load_gs(selector_a);
    frame_gs = selector_b;
    call(nr_kill, self, sigusr2); // the handler puts entry B in the frame
    check("GS set in the signal frame: selector", gs_selector(), selector_b);
    check("GS set in the signal frame: GS:0", gs_word(), marker_b);

    check("arch_prctl(ARCH_SET_FS) is EINVAL",
        static_cast<u32>(call(nr_arch_prctl, 0x1002, word(block_b))), static_cast<u32>(-22));
    u32 base = 0;
    check("arch_prctl(ARCH_GET_GS) is EINVAL",
        static_cast<u32>(call(nr_arch_prctl, 0x1004, word(&base))), static_cast<u32>(-22));

    load_gs(selector_b);
    UserDesc empty{entry_b, 0, 0, 0x28};
    check("set_thread_area() clearing the entry in GS",
        static_cast<u32>(call(nr_set_thread_area, word(&empty))), 0);
    check("then the GS selector", gs_selector(), 0);
    set_entry(entry_b, block_b);
    load_gs(selector_a);
}

/* Selectors a signal frame names, which sigreturn loads. */
void frame_cases() {
    const u32 self = static_cast<u32>(call(nr_getpid));
    install(sighup);
    install(sigalrm);

    load_gs(selector_a);
    kept_gs = selector_a;
    frame_gs = selector_empty;
    frame_es = selector_empty;
    frame_ds = selector_empty_tls;
    again = 1;
    seen_gs = seen_es = seen_ds = ~0U;
    call(nr_kill, self, sigusr2);
    check("sigreturn of an empty GDT entry in GS", seen_gs, 0);
    check("sigreturn of an empty GDT entry in ES", seen_es, 0);
    check("sigreturn of an empty TLS entry in DS", seen_ds, 0);
    check("then GS:0, restored", gs_word(), marker_a);
    frame_es = frame_ds = 0;
    again = 0;

    frame_gs = flat_data;
    call(nr_kill, self, sigusr2);
    check("the flat data segment in the frame's GS", gs_selector(), flat_data);

    check("modify_ldt() entry 0", static_cast<u32>(set_ldt_entry(0, block_ldt)), 0);
    frame_gs = selector_ldt;
    call(nr_kill, self, sigusr2);
    const u32 loaded = gs_selector();
    check("an LDT selector in the frame's GS: selector", loaded, selector_ldt);
    check("an LDT selector in the frame's GS: GS:0", loaded == selector_ldt ? gs_word() : 0U,
        marker_ldt);

    set_ldt_entry(1, block_a);
    load_gs(selector_ldt_moved);
    moved = ~0U;
    call(nr_kill, self, sigalrm); // the handler moves LDT entry 1 to block B
    check("modify_ldt() entry 1 in a handler", moved, 0);
    check("sigreturn of an unchanged GS keeps its base", gs_word(), marker_a);
    load_gs(selector_ldt_moved);
    check("then GS loaded again", gs_word(), marker_b);

    /* The GDT's other segments load into a data register, and execute-only
     * code does not. */
    UserDesc execute_only{2, word(block_ldt), 0xfffff, 0x5d};
    check("modify_ldt() of an execute-only segment",
        static_cast<u32>(call(nr_modify_ldt, 1, word(&execute_only), sizeof(execute_only))), 0);
    frame_gs = selector_execute_only;
    frame_es = flat_code;
    frame_ds = per_cpu;
    again = 1;
    seen_gs = seen_es = seen_ds = ~0U;
    call(nr_kill, self, sigusr2);
    check("sigreturn of an execute-only segment in GS", seen_gs, 0);
    check("sigreturn of the 32-bit code segment in ES", seen_es, flat_code);
    check("sigreturn of the per-CPU segment in DS", seen_ds, per_cpu);
    frame_es = frame_ds = 0;
    again = 0;
    load_gs(selector_a);
}

long stop_self() {
    return call(nr_kill, static_cast<u32>(call(nr_getpid)), sigstop);
}

long ptrace(u32 request, u32 pid, u32 address = 0, u32 data = 0) {
    return call(nr_ptrace, request, pid, address, data);
}

/* Waits for the tracee's next stop. */
void wait_stop(u32 child) {
    u32 status = 0;
    call(nr_wait4, child, word(&status));
    if ((status & 0xff) != 0x7f)
        check("tracee stopped", status, 0x7f);
}

/* The exit status the tracee ends with, after `request` resumes it: zero for
 * a clean exit, not for a signal. */
u32 finish(u32 child, u32 request) {
    u32 status = ~0U;
    ptrace(request, child);
    call(nr_wait4, child, word(&status));
    return status;
}

u32 data_selectors_before_clearing(UserDesc* empty) {
    u32 result;
    /* DS, ES, FS and GS hold the entry while it is cleared. */
    __asm__ volatile("mov %2, %%ds\n\t"
                     "mov %2, %%es\n\t"
                     "mov %2, %%fs\n\t"
                     "mov %2, %%gs\n\t"
                     "int $0x80\n\t"
                     "mov %3, %%ds\n\t"
                     "mov %3, %%es"
        : "=a"(result)
        : "0"(nr_set_thread_area), "c"(selector_b), "d"(flat_data), "b"(empty)
        : "memory");
    return result;
}

u32 registers[17];

void tracer_cases() {
    const long pid = call(nr_fork);
    if (pid == 0) {
        ptrace(ptrace_traceme, 0);
        load_fs(selector_a);
        load_gs(selector_a);
        stop_self();
        u32 wrong = fs_word() == marker_b ? 0U : 1U;
        wrong |= gs_word() == marker_b ? 0U : 2U;
        stop_self();
        wrong |= fs_word() == marker_a ? 0U : 4U;
        wrong |= gs_word() == marker_a ? 0U : 8U;
        UserDesc empty{entry_b, 0, 0, 0x28};
        stop_self();
        data_selectors_before_clearing(&empty);
        call(nr_exit, wrong);
    }
    const u32 child = static_cast<u32>(pid);
    wait_stop(child);
    check("PTRACE_POKEUSER(fs)",
        static_cast<u32>(ptrace(ptrace_pokeuser, child, user_fs * 4, selector_b)), 0);
    check("PTRACE_POKEUSER(gs)",
        static_cast<u32>(ptrace(ptrace_pokeuser, child, user_gs * 4, selector_b)), 0);
    ptrace(ptrace_cont, child);
    wait_stop(child);
    check("PTRACE_GETREGS", static_cast<u32>(ptrace(ptrace_getregs, child, 0, word(registers))), 0);
    check("PTRACE_GETREGS fs", registers[user_fs] & 0xffff, selector_b);
    check("PTRACE_GETREGS gs", registers[user_gs] & 0xffff, selector_b);
    registers[user_fs] = selector_a;
    registers[user_gs] = selector_a;
    check("PTRACE_SETREGS", static_cast<u32>(ptrace(ptrace_setregs, child, 0, word(registers))), 0);
    ptrace(ptrace_cont, child);
    wait_stop(child);
    /* The stops at the entry and the exit of set_thread_area(). */
    for (u32 stop = 0; stop < 2; ++stop) {
        ptrace(ptrace_syscall, child);
        wait_stop(child);
    }
    check("PTRACE_GETREGS at the exit of set_thread_area()",
        static_cast<u32>(ptrace(ptrace_getregs, child, 0, word(registers))), 0);
    check("syscall-exit stop of set_thread_area()", registers[user_orig_ax], nr_set_thread_area);
    check("DS there, of the entry it cleared", registers[user_ds] & 0xffff, 0);
    check("ES there, of the entry it cleared", registers[user_es] & 0xffff, 0);
    check("FS there, of the entry it cleared", registers[user_fs] & 0xffff, 0);
    check("GS there, of the entry it cleared", registers[user_gs] & 0xffff, 0);
    check("tracee's FS:0 and GS:0 after a tracer's writes", finish(child, ptrace_cont), 0);
}

/* A 32-bit tracer's PTRACE_SETREGS writes each register it names. */
void register_cases() {
    const long pid = call(nr_fork);
    if (pid == 0) {
        ptrace(ptrace_traceme, 0);
        stop_self();
        call(nr_exit, 0);
    }
    const u32 child = static_cast<u32>(pid);
    wait_stop(child);
    u32 original[17];
    u32 read_back[17];
    ptrace(ptrace_getregs, child, 0, word(original));
    for (u32 index = 0; index < 17; ++index)
        registers[index] = original[index];
    /* EBX to EAX, ORIG_EAX, EIP and ESP take any value; CF flips. */
    static const u32 free_values[] = {0, 1, 2, 3, 4, 5, 6, 11, 12, 15};
    for (const u32 index : free_values)
        registers[index] = 0x1000U + index;
    registers[14] ^= 1U;
    check("PTRACE_SETREGS of every register",
        static_cast<u32>(ptrace(ptrace_setregs, child, 0, word(registers))), 0);
    ptrace(ptrace_getregs, child, 0, word(read_back));
    u32 differ = 0;
    for (u32 index = 0; index < 17; ++index)
        differ |= read_back[index] != registers[index] ? 1U << index : 0U;
    check("then PTRACE_GETREGS as written, registers that differ", differ, 0);
    ptrace(ptrace_setregs, child, 0, word(original));
    check("tracee with its registers put back", finish(child, ptrace_cont), 0);
}

struct Write {
    const char* name;
    u32 index;
    u32 value;
    u32 want;
};

constexpr Write writes[] = {
    {"PTRACE_POKEUSER(cs, 0)", user_cs, 0, eio},
    {"PTRACE_POKEUSER(cs, 0x20)", user_cs, 0x20, eio},
    {"PTRACE_POKEUSER(ss, 0)", user_ss, 0, eio},
    {"PTRACE_POKEUSER(ss, 0x28)", user_ss, 0x28, eio},
    {"PTRACE_POKEUSER(ds, 0x29)", user_ds, 0x29, eio},
    {"PTRACE_POKEUSER(es, 1)", user_es, 1, eio},
    {"PTRACE_POKEUSER(fs, 0x60)", user_fs, 0x60, eio},
    {"PTRACE_POKEUSER(gs, 0x68)", user_gs, 0x68, eio},
    {"PTRACE_POKEUSER(ds, 0)", user_ds, 0, 0},
    {"PTRACE_POKEUSER(cs, 0x23)", user_cs, 0x23, 0},
};

struct IoVector {
    u32* base;
    u32 length;
};

void refusal_cases() {
    const long pid = call(nr_fork);
    if (pid == 0) {
        ptrace(ptrace_traceme, 0);
        stop_self();
        call(nr_exit, 0);
    }
    const u32 child = static_cast<u32>(pid);
    wait_stop(child);
    for (const Write& write : writes)
        check(write.name,
            static_cast<u32>(ptrace(ptrace_pokeuser, child, write.index * 4, write.value)),
            write.want);
    ptrace(ptrace_getregs, child, 0, word(registers));
    registers[user_gs] = 0x68;
    check("PTRACE_SETREGS with gs 0x68",
        static_cast<u32>(ptrace(ptrace_setregs, child, 0, word(registers))), eio);
    ptrace(ptrace_getregs, child, 0, word(registers));
    registers[user_cs] = 0;
    registers[0] = 0x1234U; // EBX, which comes before CS
    static IoVector vector;
    vector = {registers, sizeof(registers)};
    check("PTRACE_SETREGSET with cs 0",
        static_cast<u32>(ptrace(ptrace_setregset, child, nt_prstatus, word(&vector))), eio);
    ptrace(ptrace_getregs, child, 0, word(registers));
    check("EBX, before the refused CS", registers[0], 0x1234U);
    ptrace(ptrace_kill, child);
    u32 status = 0;
    call(nr_wait4, child, word(&status));
}

/* The NT_386_TLS regset: the three TLS entries, as struct user_desc. */
void tls_regset_cases() {
    const long pid = call(nr_fork);
    if (pid == 0) {
        ptrace(ptrace_traceme, 0);
        load_gs(selector_b);
        stop_self();
        call(nr_exit, gs_word() == marker_thread ? 0 : 1);
    }
    const u32 child = static_cast<u32>(pid);
    wait_stop(child);
    static UserDesc entries[3];
    static IoVector vector;
    vector = {reinterpret_cast<u32*>(entries), sizeof(entries)};
    check("PTRACE_GETREGSET(NT_386_TLS)",
        static_cast<u32>(ptrace(ptrace_getregset, child, nt_386_tls, word(&vector))), 0);
    check("NT_386_TLS: entry 13", entries[1].entry_number, entry_b);
    check("NT_386_TLS: base of entry 13", entries[1].base_addr, word(block_b));
    check("NT_386_TLS: flags of entry 13", entries[1].flags, 0x51);
    check("NT_386_TLS: flags of the empty entry 14", entries[2].flags, 0x28);
    entries[0].base_addr = word(block_b);
    entries[1].base_addr = 1;
    entries[1].flags = 0x10; // neither empty nor a 32-bit segment
    vector = {reinterpret_cast<u32*>(entries), 2 * sizeof(UserDesc)};
    check("PTRACE_SETREGSET(NT_386_TLS) with a bad entry",
        static_cast<u32>(ptrace(ptrace_setregset, child, nt_386_tls, word(&vector))), einval);
    entries[0].base_addr = 0;
    vector = {reinterpret_cast<u32*>(entries), sizeof(UserDesc)};
    ptrace(ptrace_getregset, child, nt_386_tls, word(&vector));
    check("then entry 12 as it was", entries[0].base_addr, word(block_a));
    /* Clearing the entry a stopped tracee holds leaves its selector. */
    entries[1] = {entry_b, 0, 0, 0x28};
    vector = {reinterpret_cast<u32*>(entries), 2 * sizeof(UserDesc)};
    check("PTRACE_SETREGSET(NT_386_TLS) clearing entry 13",
        static_cast<u32>(ptrace(ptrace_setregset, child, nt_386_tls, word(&vector))), 0);
    ptrace(ptrace_getregs, child, 0, word(registers));
    check("GS there, of the entry cleared for it", registers[user_gs] & 0xffff, selector_b);
    entries[0] = {entry_a, word(block_a), 0xfffff, 0x51};
    entries[1] = {entry_b, word(block_thread), 0xfffff, 0x51};
    vector = {reinterpret_cast<u32*>(entries), 2 * sizeof(UserDesc)};
    check("PTRACE_SETREGSET(NT_386_TLS)",
        static_cast<u32>(ptrace(ptrace_setregset, child, nt_386_tls, word(&vector))), 0);
    check("tracee's GS:0 after NT_386_TLS", finish(child, ptrace_cont), 0);
}

/* Reads `size` bytes at `offset` of `file`. */
bool read_at(u32 file, u32 offset, void* buffer, u32 size) {
    return static_cast<u32>(call(nr_lseek, file, offset, 0)) == offset &&
        static_cast<u32>(call(nr_read, file, word(buffer), size)) == size;
}

/* The bytes of the NT_386_TLS note of the core file at `path`, 0 without
 * one, or ~0 if it cannot be read. */
u32 tls_note_size(const char* path) {
    const long file = call(nr_open, word(path));
    if (file < 0)
        return ~0U;
    static u32 header[13];
    static u32 segments[64][8];
    static u32 notes[8192];
    u32 result = ~0U;
    if (read_at(static_cast<u32>(file), 0, header, sizeof(header)) && header[0] == 0x464c457fU) {
        const u32 count = header[11] & 0xffff;
        if (count <= 64 &&
            read_at(static_cast<u32>(file), header[7], segments, count * sizeof(segments[0]))) {
            for (u32 i = 0; i < count; ++i) {
                const u32 size = segments[i][4];
                if (segments[i][0] != 4 || size > sizeof(notes) ||
                    !read_at(static_cast<u32>(file), segments[i][1], notes, size))
                    continue;
                result = 0;
                for (u32 at = 0; at + 3 <= size / 4;) {
                    const u32 name = (notes[at] + 3) / 4;
                    const u32 value = (notes[at + 1] + 3) / 4;
                    if (notes[at + 2] == nt_386_tls)
                        result = notes[at + 1];
                    at += 3 + name + value;
                }
            }
        }
    }
    call(nr_close, static_cast<u32>(file));
    return result;
}

/* What process `pid` calls its core file in /tmp with core_uses_pid, which
 * systemd sets; without it the file is /tmp/core. */
const char* numbered_core(u32 pid) {
    static char numbered[] = "/tmp/core.0000000000";
    u32 end = sizeof("/tmp/core.") - 1;
    u32 divisor = 1000000000;
    while (divisor > 1 && pid / divisor == 0)
        divisor /= 10;
    for (; divisor != 0; divisor /= 10)
        numbered[end++] = static_cast<char>('0' + pid / divisor % 10);
    numbered[end] = '\0';
    return numbered;
}

/* Removes the core file that process `pid` has in /tmp under either name. */
void remove_cores(u32 pid) {
    call(nr_unlink, word(numbered_core(pid)));
    call(nr_unlink, word("/tmp/core"));
}

/* tls_note_size() of the core file that process `pid` left in /tmp, and removes
 * it. */
u32 take_tls_note_size(u32 pid) {
    u32 size = tls_note_size(numbered_core(pid));
    if (size == ~0U)
        size = tls_note_size("/tmp/core");
    remove_cores(pid);
    return size;
}

/* A child dumps core with its TLS entries all empty, or with entry 13 alone. */
u32 dumped_tls_note_size(bool with_entry) {
    const long pid = call(nr_fork);
    if (pid == 0) {
        static const u32 unlimited[2] = {~0U, ~0U};
        call(nr_chdir, word("/tmp"));
        // A file an earlier process left under either name is not this one's.
        remove_cores(static_cast<u32>(call(nr_getpid)));
        call(nr_setrlimit, 4, word(unlimited)); // RLIMIT_CORE
        for (u32 entry = 12; entry < 15; ++entry) {
            UserDesc empty{entry, 0, 0, 0x28};
            call(nr_set_thread_area, word(&empty));
        }
        if (with_entry)
            set_entry(entry_b, block_b);
        call(nr_kill, static_cast<u32>(call(nr_getpid)), sigabrt);
        call(nr_exit, 1);
    }
    u32 status = 0;
    call(nr_wait4, static_cast<u32>(pid), word(&status));
    check("the child dumped core", status & 0xff, 0x80 | sigabrt);
    return take_tls_note_size(static_cast<u32>(pid));
}

void core_cases() {
    check("NT_386_TLS in a core dump without TLS entries", dumped_tls_note_size(false), 0);
    check("NT_386_TLS in a core dump with entry 13", dumped_tls_note_size(true),
        3 * sizeof(UserDesc));
}

volatile u32 thread_tid;
volatile u32 thread_word;
alignas(16) u8 thread_stack[16384];

void thread_body() {
    thread_word = gs_word();
}

void thread_cases() {
    void (**top)() = reinterpret_cast<void (**)()>(thread_stack + sizeof(thread_stack));
    top[-1] = thread_body;
    UserDesc tls{entry_a, word(block_thread), 0xfffff, 0x51};
    u32* tid = const_cast<u32*>(&thread_tid);
    load_gs(selector_a);
    /* A thread with CLONE_SETTLS, CLONE_PARENT_SETTID and
     * CLONE_CHILD_CLEARTID. */
    const long result = probe_clone(0x3d0f00, top - 1, tid, &tls, tid);
    check("clone", result > 0 ? 1U : 0U, 1);
    if (result <= 0)
        return;
    for (;;) {
        const u32 value = __atomic_load_n(&thread_tid, __ATOMIC_ACQUIRE);
        if (value == 0)
            break;
        call(nr_futex, word(tid), 0, value);
    }
    check("thread's GS:0", thread_word, marker_thread);
    check("parent's GS:0", gs_word(), marker_a);
}

} // namespace

extern "C" __attribute__((used)) int probe_main32() {
    block_a[0] = marker_a;
    block_b[0] = marker_b;
    block_thread[0] = marker_thread;
    block_ldt[0] = marker_ldt;
    UserDesc first{~0U, word(block_a), 0xfffff, 0x51};
    check("set_thread_area(-1)", static_cast<u32>(call(nr_set_thread_area, word(&first))), 0);
    check("set_thread_area(-1) entry", first.entry_number, entry_a);
    load_gs(selector_a);
    check("GS:0", gs_word(), marker_a);

    segment_cases();
    frame_cases();
    tracer_cases();
    register_cases();
    refusal_cases();
    tls_regset_cases();
    core_cases();
    thread_cases();

    put(failures == 0 ? "i386 selectors as Linux\n" : "i386 selectors differ from Linux\n");
    return static_cast<int>(failures);
}
