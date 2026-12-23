// SPDX-License-Identifier: GPL-2.0-or-later
/* Freestanding x86 Linux guest probe: INT 0x80 from 64-bit code leaves the
 * whole registers to the program, its tracer and seccomp and gives the call
 * their low halves, as x86-64 Linux does.
 *
 * The x86-64 build sets the upper halves of RAX, RBX, RCX, RDX, RSI, RDI and
 * RBP and reads them back after the call, from a forked child, from signal
 * frames (of a call a signal interrupts and starts again, with registers the
 * handler changes, and of one that only raises a signal), from a tracer at the
 * entry, exit and signal stops, which changes arguments and the number, from
 * /proc/<pid>/syscall and from seccomp filters. It also maps memory with INT
 * 0x80, below 4 GiB, and has seccomp trap a number a tracer set. Numbers are
 * ints: a tracer's number below -1 fails with ENOSYS whatever RAX it left,
 * and a SYSCALL read numbered with bit 63 set starts again after a signal as
 * any read does, as an fstat so numbered writes x86's struct stat. A tracer
 * still reads a call's number at a second signal stop, and after a handler
 * returned, restart_syscall fails with EINTR. The i386 build executes SYSCALL,
 * which an Intel CPU has not in 32-bit code. Prints one line per case and exits
 * with the number of failures. */

#if defined(__x86_64__)

#include "probe_support.hpp"

namespace {

using probe::put;
using probe::put_hex;
using probe::u32;
using probe::u64;
using probe::u8;

constexpr long nr_read = 0;
constexpr long nr_write = 1;
constexpr long nr_open = 2;
constexpr long nr_close = 3;
constexpr long nr_fstat = 5;
constexpr long nr_mmap = 9;
constexpr long nr_rt_sigaction = 13;
constexpr long nr_pipe = 22;
constexpr long nr_sched_yield = 24;
constexpr long nr_nanosleep = 35;
constexpr long nr_setitimer = 38;
constexpr long nr_getpid = 39;
constexpr long nr_fork = 57;
constexpr long nr_exit_group = 231;
constexpr long nr_wait4 = 61;
constexpr long nr_kill = 62;
constexpr long nr_ptrace = 101;
constexpr long nr_prctl = 157;
constexpr long nr_mount = 165;
constexpr long nr_restart_syscall = 219;
constexpr long nr_seccomp = 317;

/* The i386 numbers INT 0x80 takes. */
constexpr u64 ia32_nr_fork = 2;
constexpr u64 ia32_nr_read = 3;
constexpr u64 ia32_nr_write = 4;
constexpr u64 ia32_nr_getpid = 20;
constexpr u64 ia32_nr_kill = 37;
constexpr u64 ia32_nr_getppid = 64;
constexpr u64 ia32_nr_uname = 122;
constexpr u64 ia32_nr_sched_yield = 158;
constexpr u64 ia32_nr_mmap2 = 192;
constexpr u64 ia32_nr_arch_prctl = 384;

constexpr u64 audit_arch_i386 = 0x40000003;
constexpr u64 arch_get_cpuid = 0x1011;

constexpr long sigkill = 9;
constexpr long sigusr1 = 10;
constexpr long sigusr2 = 12;
constexpr long sigalrm = 14;
constexpr long sigstop = 19;
constexpr long sigsys = 31;
constexpr u64 sa_siginfo = 4;
constexpr u64 sa_restorer = 0x04000000;
constexpr u64 sa_restart = 0x10000000;

constexpr long ptrace_traceme = 0;
constexpr long ptrace_peekdata = 2;
constexpr long ptrace_peekuser = 3;
constexpr long ptrace_cont = 7;
constexpr long ptrace_getregs = 12;
constexpr long ptrace_setregs = 13;
constexpr long ptrace_syscall = 24;
constexpr long ptrace_setoptions = 0x4200;
constexpr long ptrace_get_syscall_info = 0x420e;
constexpr long ptrace_set_syscall_info = 0x4212;
constexpr long ptrace_o_tracesysgood = 1;

/* Indexes in user_regs_struct. */
constexpr unsigned user_rbp = 4;
constexpr unsigned user_rbx = 5;
constexpr unsigned user_rax = 10;
constexpr unsigned user_rcx = 11;
constexpr unsigned user_rdx = 12;
constexpr unsigned user_rsi = 13;
constexpr unsigned user_rdi = 14;
constexpr unsigned user_orig_rax = 15;
constexpr unsigned user_registers = 27;
/* The same registers in struct ucontext, in words: uc_flags, uc_link and
 * stack_t, then r8-r15, rdi, rsi, rbp, rbx, rdx, rax, rcx, rsp and rip. */
constexpr unsigned frame_rdi = 13;
constexpr unsigned frame_rsi = 14;
constexpr unsigned frame_rbp = 15;
constexpr unsigned frame_rbx = 16;
constexpr unsigned frame_rdx = 17;
constexpr unsigned frame_rax = 18;
constexpr unsigned frame_rcx = 19;
constexpr unsigned frame_rip = 21;

constexpr u64 eintr = static_cast<u64>(-4);
constexpr u64 enosys = static_cast<u64>(-38);
constexpr u64 erestartsys = static_cast<u64>(-512);
constexpr u64 eintr_from_seccomp = static_cast<u64>(-77);

/* The registers INT 0x80 takes a number and its six arguments in. */
struct Registers {
    u64 rax, rbx, rcx, rdx, rsi, rdi, rbp;
};

constexpr u64 Registers::* argument_fields[] = {&Registers::rbx, &Registers::rcx, &Registers::rdx,
    &Registers::rsi, &Registers::rdi, &Registers::rbp};
constexpr const char* argument_names[] = {"RBX", "RCX", "RDX", "RSI", "RDI", "RBP"};

/* Upper halves that tell the registers apart; `set` tells writers apart. */
u64 high(unsigned index, unsigned set = 1) {
    return (0x11110000UL * set + 0x1111UL * (index + 1)) << 32;
}

/* Registers whose upper halves are set and whose lower halves are the
 * number and the arguments given. */
Registers registers(u64 number, u64 a0 = 0, u64 a1 = 0, u64 a2 = 0, u64 a3 = 0, u64 a4 = 0,
    u64 a5 = 0, unsigned set = 1) {
    const u64 low[] = {a0, a1, a2, a3, a4, a5};
    Registers result{};
    result.rax = high(6, set) | number;
    for (unsigned index = 0; index < 6; ++index)
        result.*argument_fields[index] = high(index, set) | static_cast<u32>(low[index]);
    return result;
}

} // namespace

/* Loads the registers, executes INT 0x80 at probe_int80_insn and stores what
 * the call leaves in them. */
extern "C" {
void probe_int80(Registers* registers);
extern const u8 probe_int80_insn[];
void probe_restore();
/* SYSCALL with three arguments, at probe_syscall_insn. */
long probe_syscall(long number, long a0, long a1, long a2);
extern const u8 probe_syscall_insn[];
}

__asm__(".text\n"
        "probe_int80:\n"
        "	push %rbx\n"
        "	push %rbp\n"
        "	push %rdi\n"
        "	mov %rdi, %rax\n"
        "	mov 8(%rax), %rbx\n"
        "	mov 16(%rax), %rcx\n"
        "	mov 24(%rax), %rdx\n"
        "	mov 32(%rax), %rsi\n"
        "	mov 40(%rax), %rdi\n"
        "	mov 48(%rax), %rbp\n"
        "	mov (%rax), %rax\n"
        ".global probe_int80_insn\n"
        "probe_int80_insn:\n"
        "	int $0x80\n"
        "	push %rax\n"
        "	mov 8(%rsp), %rax\n"
        "	mov %rbx, 8(%rax)\n"
        "	mov %rcx, 16(%rax)\n"
        "	mov %rdx, 24(%rax)\n"
        "	mov %rsi, 32(%rax)\n"
        "	mov %rdi, 40(%rax)\n"
        "	mov %rbp, 48(%rax)\n"
        "	popq (%rax)\n"
        "	pop %rdi\n"
        "	pop %rbp\n"
        "	pop %rbx\n"
        "	ret\n"
        "probe_restore:\n"
        "	mov $15, %eax\n"
        "	syscall\n"
        "probe_syscall:\n"
        "	mov %rdi, %rax\n"
        "	mov %rsi, %rdi\n"
        "	mov %rdx, %rsi\n"
        "	mov %rcx, %rdx\n"
        ".global probe_syscall_insn\n"
        "probe_syscall_insn:\n"
        "	syscall\n"
        "	ret\n");

namespace {

long syscall6(
    long number, long a0 = 0, long a1 = 0, long a2 = 0, long a3 = 0, long a4 = 0, long a5 = 0) {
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

template <typename T> long address(T* pointer) {
    return reinterpret_cast<long>(pointer);
}

u32 failures;

void check(const char* name, const char* detail, u64 got, u64 want) {
    const bool ok = got == want;
    put(ok ? "ok   " : "FAIL ");
    put(name);
    put(detail);
    put(" got ");
    put_hex(got);
    put(" want ");
    put_hex(want);
    put("\n");
    failures += ok ? 0U : 1U;
}

/* RBX, RCX, RDX, RSI, RDI and RBP are whole. */
void check_arguments(const char* name, const Registers& got, const Registers& want) {
    for (unsigned index = 0; index < 6; ++index) {
        put((got.*argument_fields[index]) == (want.*argument_fields[index]) ? "ok   " : "FAIL ");
        put(name);
        put(": ");
        put(argument_names[index]);
        put(" got ");
        put_hex(got.*argument_fields[index]);
        put(" want ");
        put_hex(want.*argument_fields[index]);
        put("\n");
        failures += (got.*argument_fields[index]) == (want.*argument_fields[index]) ? 0U : 1U;
    }
}

Registers from_user(const u64* user) {
    return {user[user_rax], user[user_rbx], user[user_rcx], user[user_rdx], user[user_rsi],
        user[user_rdi], user[user_rbp]};
}

Registers from_frame(const u64* frame) {
    return {frame[frame_rax], frame[frame_rbx], frame[frame_rcx], frame[frame_rdx],
        frame[frame_rsi], frame[frame_rdi], frame[frame_rbp]};
}

struct SignalAction {
    void (*handler)(int, void*, u64*);
    u64 flags;
    void (*restorer)();
    u64 mask;
};

void handle(long signal, void (*handler)(int, void*, u64*), u64 flags) {
    SignalAction action{handler, sa_siginfo | sa_restorer | flags, probe_restore, 0};
    syscall6(nr_rt_sigaction, signal, address(&action), 0, 8);
}

/* Data a call reads or writes, below 4 GiB, where INT 0x80 reaches it. */
struct {
    u8 text[16];
    u8 name[6 * 65];
} data;

u8 input[16];

struct Pipe {
    int read_end;
    int write_end;
};

Pipe make_pipe() {
    Pipe result{-1, -1};
    syscall6(nr_pipe, address(&result));
    return result;
}

/* Returns the bytes a pipe holds, without waiting for more. */
u64 take(const Pipe& pipe, const char* want) {
    u8 byte[16]{};
    const Pipe end = pipe;
    syscall6(nr_write, end.write_end, address("$"), 1);
    const long count = syscall6(nr_read, end.read_end, address(byte), sizeof(byte));
    long length = 0;
    while (want[length] != '\0')
        ++length;
    if (count != length + 1)
        return 0;
    for (long index = 0; index < length; ++index)
        if (byte[index] != static_cast<u8>(want[index]))
            return 0;
    return 1;
}

int wait_status(long pid) {
    int status = 0;
    syscall6(nr_wait4, pid, address(&status), 0, 0);
    return status;
}

void calls() {
    const Pipe pipe = make_pipe();
    data.text[0] = 'h';
    data.text[1] = 'i';
    Registers regs = registers(ia32_nr_write, static_cast<u64>(pipe.write_end),
        static_cast<u64>(address(data.text)), 2, 4, 5, 6);
    Registers want = regs;
    probe_int80(&regs);
    check("write", ": result", regs.rax, 2);
    check_arguments("write", regs, want);
    check("write", ": data", take(pipe, "hi"), 1);

    regs = registers(ia32_nr_getpid, 1, 2, 3, 4, 5, 6);
    want = regs;
    probe_int80(&regs);
    check("getpid, RAX's upper half set", ": result", regs.rax,
        static_cast<u64>(syscall6(nr_getpid)));
    check_arguments("getpid", regs, want);

    /* All six arguments: length, protection, flags and a file of -1. */
    regs = registers(ia32_nr_mmap2, 0, 4096, 3, 0x22, 0xffffffffU, 0);
    want = regs;
    probe_int80(&regs);
    const bool page = regs.rax != 0 && regs.rax < 0xfffff000U && (regs.rax & 0xfff) == 0;
    check("mmap2", ": a page below 4 GiB", page ? 1 : regs.rax, 1);
    check_arguments("mmap2", regs, want);

    /* It maps top down in the 32-bit address space, so MAP_32BIT, which
     * would keep it below 2 GiB, does nothing; a free hint is taken, and
     * SYSCALL's mmap() is as before. */
    regs = registers(ia32_nr_mmap2, 0, 4096, 3, 0x62, 0xffffffffU, 0);
    probe_int80(&regs);
    check("mmap2 with MAP_32BIT", ": from 2 GiB",
        regs.rax >= 0x80000000U && regs.rax < 0xfffff000U ? 1 : regs.rax, 1);
    regs = registers(ia32_nr_mmap2, 0x20000000, 4096, 3, 0x22, 0xffffffffU, 0);
    probe_int80(&regs);
    check("mmap2 at a free hint", ": there", regs.rax, 0x20000000);
    const u64 wide = static_cast<u64>(syscall6(nr_mmap, 0, 4096, 3, 0x22, -1, 0));
    check("SYSCALL's mmap()", ": above 4 GiB", wide > 0xffffffffUL ? 1 : wide, 1);

    regs = registers(ia32_nr_uname, static_cast<u64>(address(data.name)));
    want = regs;
    probe_int80(&regs);
    check("uname", ": result", regs.rax, 0);
    check("uname", ": machine", data.name[4 * 65] == 'x' && data.name[4 * 65 + 3] == '_', 1);
    check_arguments("uname", regs, want);

    regs = registers(ia32_nr_arch_prctl, arch_get_cpuid);
    want = regs;
    probe_int80(&regs);
    check("arch_prctl(ARCH_GET_CPUID)", ": result", regs.rax, 1);
    check_arguments("arch_prctl", regs, want);

    regs = registers(ia32_nr_fork, 1, 2, 3, 4, 5, 6);
    want = regs;
    probe_int80(&regs);
    if (regs.rax == 0) {
        failures = 0;
        check_arguments("forked child", regs, want);
        syscall6(nr_exit_group, static_cast<long>(failures));
    }
    /* The child's lines come first. */
    const u64 status = static_cast<u64>(wait_status(static_cast<long>(regs.rax)));
    check_arguments("fork", regs, want);
    check("fork", ": child status", status, 0);
}

/* What the handlers of the signal cases saw and do. */
Registers handler_saw;
u64 handler_replaces_rbx;
u64 alarms;
u64 handled;
int spare_end;

void on_usr1(int, void*, u64* frame) {
    handler_saw = from_frame(frame);
    frame[frame_rbx] = handler_replaces_rbx;
    ++handled;
}

/* The interrupted call's frame points at INT 0x80 again, with its number in
 * RAX; a signal before the call leaves the whole RAX there. */
void on_alarm(int, void*, u64* frame) {
    if (frame[frame_rip] != reinterpret_cast<u64>(probe_int80_insn) ||
        frame[frame_rax] != ia32_nr_read) {
        if (++alarms == 200) // about 4 s: end the wait
            syscall6(nr_write, spare_end, address("?"), 1);
        return;
    }
    handler_saw = from_frame(frame);
    frame[frame_rbx] = handler_replaces_rbx;
    ++handled;
    const long off[4] = {};
    syscall6(nr_setitimer, 0, address(off), 0);
}

/* Without SA_RESTART the frame is past INT 0x80, with -EINTR in RAX. */
void on_alarm_eintr(int, void*, u64* frame) {
    if (frame[frame_rip] != reinterpret_cast<u64>(probe_int80_insn) + 2 ||
        frame[frame_rax] != eintr) {
        if (++alarms == 200)
            syscall6(nr_write, spare_end, address("?"), 1);
        return;
    }
    ++handled;
    const long off[4] = {};
    syscall6(nr_setitimer, 0, address(off), 0);
}

void arm_timer() {
    const long interval[4] = {0, 20000, 0, 20000};
    syscall6(nr_setitimer, 0, address(interval), 0);
}

void disarm_timer() {
    const long off[4] = {};
    syscall6(nr_setitimer, 0, address(off), 0);
}

/* A number that runs as read, since x86 takes a call number as an int. */
constexpr u64 odd_read = (1UL << 63) | nr_read;
int moved_to;

/* The interrupted call's frame points at SYSCALL again, with its whole number
 * in RAX; the handler moves it to another file. */
void on_alarm_odd(int, void*, u64* frame) {
    if (frame[frame_rip] != reinterpret_cast<u64>(probe_syscall_insn) ||
        frame[frame_rax] != odd_read) {
        if (++alarms == 200)
            syscall6(nr_write, spare_end, address("?"), 1);
        return;
    }
    frame[frame_rdi] = static_cast<u64>(moved_to);
    ++handled;
    disarm_timer();
}

/* Without SA_RESTART it is past SYSCALL, with -EINTR in RAX. */
void on_alarm_odd_eintr(int, void*, u64* frame) {
    if (frame[frame_rip] != reinterpret_cast<u64>(probe_syscall_insn) + 2 ||
        frame[frame_rax] != eintr) {
        if (++alarms == 200)
            syscall6(nr_write, spare_end, address("?"), 1);
        return;
    }
    ++handled;
    disarm_timer();
}

void odd_numbers() {
    const Pipe empty = make_pipe();
    const Pipe full = make_pipe();
    syscall6(nr_write, full.write_end, address("more"), 4);
    spare_end = empty.write_end;
    moved_to = full.read_end;

    handle(sigalrm, on_alarm_odd, sa_restart);
    handled = 0;
    alarms = 0;
    arm_timer();
    long result = probe_syscall(static_cast<long>(odd_read), empty.read_end, address(input), 4);
    disarm_timer();
    check("odd-numbered read", ": handled", handled, 1);
    check("odd-numbered read", ": result from the handler's file", static_cast<u64>(result), 4);

    handle(sigalrm, on_alarm_odd_eintr, 0);
    handled = 0;
    alarms = 0;
    arm_timer();
    result = probe_syscall(static_cast<long>(odd_read), empty.read_end, address(input), 4);
    disarm_timer();
    check("odd-numbered read without SA_RESTART", ": handled", handled, 1);
    check("odd-numbered read without SA_RESTART", ": result", static_cast<u64>(result), eintr);

    /* fstat is answered outside the table, whose arm64 struct stat has the
     * mode elsewhere. */
    u64 stat[18]{};
    result =
        probe_syscall(static_cast<long>((1UL << 63) | nr_fstat), full.read_end, address(stat), 0);
    check("odd-numbered fstat", ": result", static_cast<u64>(result), 0);
    check("odd-numbered fstat", ": a pipe's mode at x86's offset", stat[3] & 0170000, 0010000);
}

void on_count(int, void*, u64*) {
    ++handled;
}

/* The handler's return clears what restart_syscall would run. */
void restart_block() {
    handle(sigalrm, on_count, 0);
    handled = 0;
    const long once[4] = {0, 0, 0, 200000};
    const long request[2] = {3, 0};
    long left[2];
    syscall6(nr_setitimer, 0, address(once), 0);
    long result = syscall6(nr_nanosleep, address(request), address(left));
    check("interrupted nanosleep", ": result", static_cast<u64>(result), eintr);
    check("interrupted nanosleep", ": handled", handled, 1);
    result = syscall6(nr_restart_syscall);
    check("restart_syscall after the handler", ": result", static_cast<u64>(result), eintr);
}

void signals() {
    handle(sigusr1, on_usr1, 0);
    Registers regs =
        registers(ia32_nr_kill, static_cast<u64>(syscall6(nr_getpid)), sigusr1, 3, 4, 5, 6);
    const Registers want = regs;
    handled = 0;
    handler_replaces_rbx = high(0, 2) | 5;
    probe_int80(&regs);
    check("kill raising a signal", ": handled", handled, 1);
    check_arguments("kill's signal frame", handler_saw, want);
    check("kill raising a signal", ": RBX the handler wrote", regs.rbx, handler_replaces_rbx);
    check("kill raising a signal", ": RCX after sigreturn", regs.rcx, want.rcx);
    check("kill raising a signal", ": RBP after sigreturn", regs.rbp, want.rbp);

    /* A read that a signal interrupts starts again from the registers the
     * handler leaves, so from another pipe. */
    const Pipe empty = make_pipe();
    const Pipe full = make_pipe();
    syscall6(nr_write, full.write_end, address("more"), 4);
    handle(sigalrm, on_alarm, sa_restart);
    spare_end = empty.write_end;
    handled = 0;
    alarms = 0;
    Registers read = registers(ia32_nr_read, static_cast<u64>(empty.read_end),
        static_cast<u64>(address(input)), 4, 4, 5, 6);
    const Registers interrupted = read;
    handler_replaces_rbx = high(0, 3) | static_cast<u32>(full.read_end);
    arm_timer();
    probe_int80(&read);
    check("restarted read", ": handled", handled, 1);
    check_arguments("interrupted read's frame", handler_saw, interrupted);
    check("interrupted read's frame", ": RAX", handler_saw.rax, ia32_nr_read);
    check("restarted read", ": result", read.rax, 4);
    check("restarted read", ": from the handler's file", input[0] == 'm' && input[3] == 'e', 1);
    check("restarted read", ": RBX", read.rbx, handler_replaces_rbx);
    check("restarted read", ": RCX", read.rcx, interrupted.rcx);
    check("restarted read", ": RBP", read.rbp, interrupted.rbp);

    /* Without SA_RESTART it fails with EINTR. */
    handle(sigalrm, on_alarm_eintr, 0);
    handled = 0;
    alarms = 0;
    Registers once = registers(ia32_nr_read, static_cast<u64>(empty.read_end),
        static_cast<u64>(address(input)), 4, 4, 5, 6);
    const Registers before = once;
    arm_timer();
    probe_int80(&once);
    check("interrupted read", ": handled", handled, 1);
    check("interrupted read", ": result", once.rax, eintr);
    check_arguments("interrupted read", once, before);
}

/* ptrace(2) on the child. */
long trace(long request, long pid, long at = 0, long value = 0) {
    return syscall6(nr_ptrace, request, pid, at, value);
}

u64 user[user_registers];

/* Waits for a stop with `signal` and reads its registers. */
bool stop(long pid, long signal, const char* name) {
    const int status = wait_status(pid);
    const bool ok = status == static_cast<int>(signal << 8 | 0x7f) &&
        trace(ptrace_getregs, pid, 0, address(user)) == 0;
    if (!ok)
        check(name, ": stop", static_cast<u64>(status), static_cast<u64>(signal << 8 | 0x7f));
    return ok;
}

/* The next system call stop. */
bool call_stop(long pid, const char* name, long signal = 0) {
    trace(ptrace_syscall, pid, 0, signal);
    return stop(pid, 0x85, name);
}

struct SyscallInfo {
    u8 op;
    u8 reserved;
    probe::u16 flags;
    u32 arch;
    u64 instruction_pointer;
    u64 stack_pointer;
    u64 nr;
    u64 args[6];
    u64 padding[2];
};

SyscallInfo info;

/* The files of the traced calls, open in both processes. */
Pipe traced_out, traced_moved, traced_empty, traced_data;

/* Every system call between the SIGSTOP and the end of the fourth stops
 * the tracee, so it checks what it got only then. */
void traced_child() {
    trace(ptrace_traceme, 0);
    syscall6(nr_kill, syscall6(nr_getpid), sigstop);
    const u64 text = static_cast<u64>(address(data.text));
    const u64 name = static_cast<u64>(address(data.name));
    /* 1: the tracer moves the write to another file. */
    Registers write =
        registers(ia32_nr_write, static_cast<u64>(traced_out.write_end), text, 2, 4, 5, 6);
    probe_int80(&write);
    /* 2: the tracer interrupts the read, then points it at data. */
    Registers read = registers(ia32_nr_read, static_cast<u64>(traced_empty.read_end),
        static_cast<u64>(address(input)), 4, 4, 5, 6);
    probe_int80(&read);
    /* 3: the tracer makes getpid uname through orig_rax. */
    Registers number = registers(ia32_nr_getpid, name, 2, 3, 4, 5, 6);
    const Registers number_want = number;
    probe_int80(&number);
    /* 4: the tracer makes it a write through PTRACE_SET_SYSCALL_INFO. */
    Registers set = registers(ia32_nr_getpid, 1, 2, 3, 4, 5, 6);
    probe_int80(&set);
    /* 5 and 6: the tracer sets a number below -1 and writes RAX. */
    Registers below = registers(ia32_nr_getpid, 1, 2, 3, 4, 5, 6);
    probe_int80(&below);
    const long below_syscall = syscall6(nr_getpid);

    failures = 0;
    check("traced write", ": result", write.rax, 2);
    check("traced write", ": RBX the tracer wrote", write.rbx,
        high(0, 4) | static_cast<u32>(traced_moved.write_end));
    check("traced read", ": result", read.rax, 4);
    check("traced read", ": RBX the tracer wrote", read.rbx,
        high(0, 5) | static_cast<u32>(traced_data.read_end));
    check("getpid made uname", ": result", number.rax, 0);
    check_arguments("getpid made uname", number, number_want);
    check("call set through SYSCALL_INFO", ": result", set.rax, 4);
    check_arguments("call set through SYSCALL_INFO", set,
        registers(ia32_nr_getpid, static_cast<u64>(traced_out.write_end), text, 4, 4, 5, 6, 6));
    check("number below -1", ": result", below.rax, enosys);
    check("number below -1, SYSCALL", ": result", static_cast<u64>(below_syscall), enosys);
    syscall6(nr_exit_group, static_cast<long>(failures));
}

void tracing() {
    traced_out = make_pipe();
    traced_moved = make_pipe();
    traced_empty = make_pipe();
    traced_data = make_pipe();
    syscall6(nr_write, traced_data.write_end, address("data"), 4);
    for (u8& byte : data.name)
        byte = 0; // calls() left the machine there
    data.text[0] = 'a';
    data.text[1] = 'b';
    data.text[2] = 'c';
    data.text[3] = 'd';
    const u64 text = static_cast<u64>(address(data.text));
    const long pid = syscall6(nr_fork);
    if (pid == 0)
        traced_child();
    if (!stop(pid, sigstop, "tracee")) {
        syscall6(nr_kill, pid, sigkill);
        return;
    }
    trace(ptrace_setoptions, pid, 0, ptrace_o_tracesysgood);
    bool ok = true;

    /* 1 */
    Registers want =
        registers(ia32_nr_write, static_cast<u64>(traced_out.write_end), text, 2, 4, 5, 6);
    ok = call_stop(pid, "write's entry");
    if (ok) {
        check("write's entry", ": orig_rax", user[user_orig_rax], ia32_nr_write);
        check("write's entry", ": RAX", user[user_rax], enosys);
        check_arguments("write's entry", from_user(user), want);
        check("write's entry", ": PEEKUSER rbx",
            trace(ptrace_peekuser, pid, user_rbx * 8, address(&info)) == 0
                ? *reinterpret_cast<u64*>(&info)
                : 0,
            want.rbx);
        info = {};
        check("write's entry", ": GET_SYSCALL_INFO",
            static_cast<u64>(trace(ptrace_get_syscall_info, pid, sizeof(info), address(&info)) > 0),
            1);
        check("write's entry", ": arch", info.arch, audit_arch_i386);
        check("write's entry", ": nr", info.nr, ia32_nr_write);
        const Registers seen{
            0, info.args[0], info.args[1], info.args[2], info.args[3], info.args[4], info.args[5]};
        check_arguments("write's SYSCALL_INFO", seen, want);
        user[user_rbx] = high(0, 4) | static_cast<u32>(traced_moved.write_end);
        want.rbx = user[user_rbx];
        check("write's entry", ": SETREGS",
            static_cast<u64>(trace(ptrace_setregs, pid, 0, address(user))), 0);
        ok = call_stop(pid, "write's exit");
    }
    if (ok) {
        check("write's exit", ": RAX", user[user_rax], 2);
        check("write's exit", ": orig_rax", user[user_orig_rax], ia32_nr_write);
        check_arguments("write's exit", from_user(user), want);
        check("write's exit", ": the tracer's file", take(traced_moved, "ab"), 1);
    }

    /* 2 */
    want = registers(ia32_nr_read, static_cast<u64>(traced_empty.read_end),
        static_cast<u64>(address(input)), 4, 4, 5, 6);
    ok = ok && call_stop(pid, "read's entry");
    if (ok) {
        syscall6(nr_kill, pid, sigusr1);
        ok = call_stop(pid, "interrupted read's exit");
    }
    if (ok) {
        check("interrupted read's exit", ": RAX", user[user_rax], erestartsys);
        check_arguments("interrupted read's exit", from_user(user), want);
        trace(ptrace_syscall, pid);
        ok = stop(pid, sigusr1, "read's signal stop");
    }
    if (ok) {
        check("read's signal stop", ": RAX", user[user_rax], erestartsys);
        check("read's signal stop", ": orig_rax", user[user_orig_rax], ia32_nr_read);
        check_arguments("read's signal stop", from_user(user), want);
        user[user_rbx] = high(0, 5) | static_cast<u32>(traced_data.read_end);
        want.rbx = user[user_rbx];
        trace(ptrace_setregs, pid, 0, address(user));
        ok = call_stop(pid, "restarted read's entry");
    }
    if (ok) {
        check("restarted read's entry", ": orig_rax", user[user_orig_rax], ia32_nr_read);
        check_arguments("restarted read's entry", from_user(user), want);
        ok = call_stop(pid, "restarted read's exit");
    }
    if (ok) {
        check("restarted read's exit", ": RAX", user[user_rax], 4);
        check_arguments("restarted read's exit", from_user(user), want);
    }

    /* 3 */
    want = registers(ia32_nr_getpid, static_cast<u64>(address(data.name)), 2, 3, 4, 5, 6);
    ok = ok && call_stop(pid, "getpid's entry");
    if (ok) {
        user[user_orig_rax] = high(6, 7) | ia32_nr_uname;
        trace(ptrace_setregs, pid, 0, address(user));
        ok = call_stop(pid, "changed call's exit");
    }
    if (ok) {
        check("changed call's exit", ": RAX", user[user_rax], 0);
        check_arguments("changed call's exit", from_user(user), want);
        /* The tracee's copy of the name, which fork() did not share. */
        const long machine =
            trace(ptrace_peekdata, pid, address(data.name) + 4 * 65, address(&info));
        check("changed call's exit", ": machine",
            machine == 0 ? *reinterpret_cast<u64*>(&info) & 0xffffffffffffUL : 0,
            0x34365f363878UL); // "x86_64"
    }

    /* 4 */
    ok = ok && call_stop(pid, "second getpid's entry");
    if (ok) {
        const Registers set =
            registers(ia32_nr_getpid, static_cast<u64>(traced_out.write_end), text, 4, 4, 5, 6, 6);
        info = {};
        trace(ptrace_get_syscall_info, pid, sizeof(info), address(&info));
        info.nr = ia32_nr_write;
        for (unsigned index = 0; index < 6; ++index)
            info.args[index] = set.*argument_fields[index];
        check("second getpid's entry", ": SET_SYSCALL_INFO",
            static_cast<u64>(trace(ptrace_set_syscall_info, pid, sizeof(info), address(&info))), 0);
        ok = call_stop(pid, "set call's exit");
        if (ok) {
            check("set call's exit", ": RAX", user[user_rax], 4);
            check_arguments("set call's exit", from_user(user), set);
            check("set call's exit", ": data", take(traced_out, "abcd"), 1);
        }
    }

    /* 5 and 6: x86 Linux fails every number it has no call for but -1,
     * whatever the tracer left in RAX. */
    const char* below_names[] = {"number below -1's stops", "number below -1's stops, SYSCALL"};
    for (unsigned index = 0; index < 2; ++index) {
        ok = ok && call_stop(pid, below_names[index]);
        if (ok) {
            user[user_orig_rax] = static_cast<u64>(-2);
            user[user_rax] = 0x1234;
            trace(ptrace_setregs, pid, 0, address(user));
            ok = call_stop(pid, below_names[index]);
        }
        if (ok)
            check(below_names[index], ": RAX at exit", user[user_rax], enosys);
    }
    if (!ok)
        syscall6(nr_kill, pid, sigkill);
    else
        trace(ptrace_cont, pid);
    check("tracee", ": status", static_cast<u64>(wait_status(pid)), 0);
}

/* x86-64 Linux keeps a call's number for the tracer while it delivers
 * signals. */
void second_signal() {
    const Pipe empty = make_pipe();
    const long pid = syscall6(nr_fork);
    if (pid == 0) {
        handle(sigusr1, on_count, 0);
        handle(sigusr2, on_count, 0);
        trace(ptrace_traceme, 0);
        syscall6(nr_kill, syscall6(nr_getpid), sigstop);
        const long result = probe_syscall(nr_read, empty.read_end, address(input), 1);
        syscall6(nr_exit_group, static_cast<u64>(result) == eintr ? 0 : 1);
    }
    if (!stop(pid, sigstop, "second signal tracee")) {
        syscall6(nr_kill, pid, sigkill);
        return;
    }
    trace(ptrace_setoptions, pid, 0, ptrace_o_tracesysgood);
    bool ok = call_stop(pid, "two signals' read, entry");
    if (ok) {
        syscall6(nr_kill, pid, sigusr1);
        ok = call_stop(pid, "two signals' read, exit");
    }
    if (ok) {
        trace(ptrace_cont, pid);
        ok = stop(pid, sigusr1, "first signal stop");
    }
    if (ok) {
        syscall6(nr_kill, pid, sigusr2);
        trace(ptrace_cont, pid, 0, sigusr1);
        ok = stop(pid, sigusr2, "second signal stop");
    }
    if (!ok) {
        syscall6(nr_kill, pid, sigkill);
    } else {
        check("second signal stop", ": orig_rax", user[user_orig_rax], nr_read);
        trace(ptrace_cont, pid, 0, sigusr2);
    }
    check("second signal tracee", ": status", static_cast<u64>(wait_status(pid)), 0);
}

/* The hexadecimal number at `text`, which starts with "0x". */
u64 parse_hex(const u8*& text) {
    u64 value = 0;
    for (text += 2; *text != ' ' && *text != '\n' && *text != '\0'; ++text)
        value = value * 16 + (*text <= '9' ? *text - '0' : *text - 'a' + 10);
    if (*text == ' ')
        ++text;
    return value;
}

/* /proc/<pid>/syscall of a child blocked in the call. */
void proc_view() {
    syscall6(nr_mount, address("proc"), address("/proc"), address("proc"), 0, 0);
    const Pipe pipe = make_pipe();
    Registers regs = registers(ia32_nr_read, static_cast<u64>(pipe.read_end),
        static_cast<u64>(address(input)), 4, 4, 5, 6);
    const Registers want = regs;
    const long pid = syscall6(nr_fork);
    if (pid == 0) {
        probe_int80(&regs);
        syscall6(nr_exit_group, 0);
    }
    static char path[64] = "/proc/";
    unsigned length = 6;
    u64 digits = 1;
    while (static_cast<u64>(pid) / digits >= 10)
        digits *= 10;
    for (; digits != 0; digits /= 10)
        path[length++] = static_cast<char>('0' + static_cast<u64>(pid) / digits % 10);
    for (const char* tail = "/syscall"; *tail != '\0'; ++tail)
        path[length++] = *tail;
    static u8 line[256];
    bool blocked = false;
    for (unsigned attempt = 0; attempt < 500 && !blocked; ++attempt) {
        const long file = syscall6(nr_open, address(path), 0);
        const long count = syscall6(nr_read, file, address(line), sizeof(line) - 1);
        syscall6(nr_close, file);
        line[count > 0 ? count : 0] = '\0';
        blocked = line[0] == '3' && line[1] == ' ';
        if (!blocked) {
            const long pause[2] = {0, 10000000};
            syscall6(nr_nanosleep, address(pause), 0);
        }
    }
    check("/proc/<pid>/syscall", ": the blocked read", blocked, 1);
    if (blocked) {
        const u8* text = line + 2;
        Registers seen{};
        for (unsigned index = 0; index < 6; ++index)
            seen.*argument_fields[index] = parse_hex(text);
        check_arguments("/proc/<pid>/syscall", seen, want);
    }
    syscall6(nr_write, pipe.write_end, address("done"), 4);
    check("/proc/<pid>/syscall", ": child status", static_cast<u64>(wait_status(pid)), 0);
}

struct FilterStep {
    probe::u16 code;
    u8 jump_true;
    u8 jump_false;
    u32 value;
};

struct FilterProgram {
    probe::u16 length;
    const FilterStep* steps;
};

constexpr probe::u16 load_word = 0x20;  // BPF_LD | BPF_W | BPF_ABS
constexpr probe::u16 jump_equal = 0x15; // BPF_JMP | BPF_JEQ | BPF_K
constexpr probe::u16 give = 0x06;       // BPF_RET | BPF_K
constexpr u32 data_nr = 0;
constexpr u32 data_arch = 4;
constexpr u32 data_first_high = 16 + 4;
constexpr u32 data_sixth_high = 16 + 5 * 8 + 4;
constexpr u32 allow = 0x7fff0000;
constexpr u32 fail_with_77 = 0x00050000 | 77;
constexpr u32 trap = 0x00030000;

u64 sigsys_number;
u64 sigsys_arch;

void on_sigsys(int, void* information, u64* frame) {
    handler_saw = from_frame(frame);
    sigsys_number = static_cast<const u32*>(information)[6];
    sigsys_arch = static_cast<const u32*>(information)[7];
    ++handled;
}

/* A filter sees the whole registers, and SECCOMP_RET_TRAP's handler too. */
void filtered_child() {
    failures = 0;
    const FilterStep steps[] = {
        {load_word, 0, 0, data_arch},
        {jump_equal, 0, 9, static_cast<u32>(audit_arch_i386)},
        {load_word, 0, 0, data_nr},
        {jump_equal, 0, 5, static_cast<u32>(ia32_nr_getppid)},
        {load_word, 0, 0, data_first_high},
        {jump_equal, 0, 5, static_cast<u32>(high(0) >> 32)},
        {load_word, 0, 0, data_sixth_high},
        {jump_equal, 0, 3, static_cast<u32>(high(5) >> 32)},
        {give, 0, 0, fail_with_77},
        {jump_equal, 0, 1, static_cast<u32>(ia32_nr_sched_yield)},
        {give, 0, 0, trap},
        {give, 0, 0, allow},
    };
    const FilterProgram program{sizeof(steps) / sizeof(steps[0]), steps};
    syscall6(nr_prctl, 38, 1); // PR_SET_NO_NEW_PRIVS
    check("seccomp", ": filter installed",
        static_cast<u64>(syscall6(nr_seccomp, 1, 0, address(&program))), 0);

    Registers regs = registers(ia32_nr_getppid, 1, 2, 3, 4, 5, 6);
    Registers want = regs;
    probe_int80(&regs);
    check("seccomp filter saw the whole arguments", ": result", regs.rax, eintr_from_seccomp);
    check_arguments("call a filter refused", regs, want);

    handle(sigsys, on_sigsys, 0);
    handled = 0;
    regs = registers(ia32_nr_sched_yield, 1, 2, 3, 4, 5, 6);
    want = regs;
    probe_int80(&regs);
    check("seccomp trap", ": handled", handled, 1);
    check("seccomp trap", ": si_syscall", sigsys_number, ia32_nr_sched_yield);
    check("seccomp trap", ": si_arch", sigsys_arch, audit_arch_i386);
    check("seccomp trap", ": frame RAX", handler_saw.rax, ia32_nr_sched_yield);
    check_arguments("seccomp trap's frame", handler_saw, want);
    check_arguments("call a filter trapped", regs, want);
    syscall6(nr_exit_group, static_cast<long>(failures));
}

void filtering() {
    const long pid = syscall6(nr_fork);
    if (pid == 0)
        filtered_child();
    check("seccomp", ": child status", static_cast<u64>(wait_status(pid)), 0);
}

/* Traps sched_yield, which the tracer makes of two getpids. */
void rolled_back_child() {
    trace(ptrace_traceme, 0);
    const FilterStep steps[] = {
        {load_word, 0, 0, data_nr},
        {jump_equal, 1, 0, static_cast<u32>(ia32_nr_sched_yield)},
        {jump_equal, 0, 1, static_cast<u32>(nr_sched_yield)},
        {give, 0, 0, trap},
        {give, 0, 0, allow},
    };
    const FilterProgram program{sizeof(steps) / sizeof(steps[0]), steps};
    syscall6(nr_prctl, 38, 1); // PR_SET_NO_NEW_PRIVS
    if (syscall6(nr_seccomp, 1, 0, address(&program)) != 0)
        syscall6(nr_exit_group, 1);
    syscall6(nr_kill, syscall6(nr_getpid), sigstop);
    Registers regs = registers(ia32_nr_getpid, 1, 2, 3, 4, 5, 6);
    probe_int80(&regs);
    syscall6(nr_getpid);
    syscall6(nr_exit_group, 0);
}

/* The number PTRACE_SET_SYSCALL_INFO set is what a trap leaves in RAX. */
void rolling_back() {
    const long pid = syscall6(nr_fork);
    if (pid == 0)
        rolled_back_child();
    if (!stop(pid, sigstop, "filtered tracee")) {
        syscall6(nr_kill, pid, sigkill);
        return;
    }
    trace(ptrace_setoptions, pid, 0, ptrace_o_tracesysgood);
    const u64 numbers[] = {ia32_nr_sched_yield, nr_sched_yield};
    const char* names[] = {"trapped INT 0x80", "trapped SYSCALL"};
    bool ok = true;
    for (unsigned index = 0; index < 2 && ok; ++index) {
        ok = call_stop(pid, names[index]);
        if (!ok)
            break;
        info = {};
        trace(ptrace_get_syscall_info, pid, sizeof(info), address(&info));
        info.nr = numbers[index];
        check(names[index], ": SET_SYSCALL_INFO",
            static_cast<u64>(trace(ptrace_set_syscall_info, pid, sizeof(info), address(&info))), 0);
        trace(ptrace_cont, pid);
        ok = stop(pid, sigsys, names[index]);
        if (ok)
            check(names[index], ": RAX is the number set", user[user_rax], numbers[index]);
    }
    if (!ok)
        syscall6(nr_kill, pid, sigkill);
    else
        trace(ptrace_cont, pid);
    check("filtered tracee", ": status", static_cast<u64>(wait_status(pid)), 0);
}

} // namespace

int probe_main(long*) {
    calls();
    signals();
    odd_numbers();
    restart_block();
    tracing();
    second_signal();
    proc_view();
    filtering();
    rolling_back();
    return static_cast<int>(failures);
}

#else // i386

namespace {

long int80(long number, long a0 = 0, long a1 = 0, long a2 = 0, long a3 = 0) {
    long result;
    __asm__ volatile("int $0x80"
        : "=a"(result)
        : "a"(number), "b"(a0), "c"(a1), "d"(a2), "S"(a3)
        : "memory", "cc");
    return result;
}

void put(const char* text) {
    long length = 0;
    while (text[length] != '\0')
        ++length;
    int80(4, 1, reinterpret_cast<long>(text), length);
}

} // namespace

extern "C" int probe_main() {
    const long pid = int80(2); // fork
    if (pid == 0) {
        long result = 20; // getpid, were SYSCALL a system call here
        __asm__ volatile("syscall" : "+a"(result) : : "ecx", "edx", "memory", "cc");
        int80(252, 100);
    }
    int status = 0;
    int80(114, pid, reinterpret_cast<long>(&status), 0, 0);
    const bool ok = (status & 0x7f) == 4; // SIGILL
    put(ok ? "ok   " : "FAIL ");
    put("SYSCALL in 32-bit code raises SIGILL\n");
    return ok ? 0 : 1;
}

__asm__(".text\n"
        ".global _start\n"
        "_start:\n"
        "	xor %ebp, %ebp\n"
        "	and $-16, %esp\n"
        "	call probe_main\n"
        "	mov %eax, %ebx\n"
        "	mov $252, %eax\n"
        "	int $0x80\n"
        "	hlt\n");

#endif
