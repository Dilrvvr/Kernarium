// SPDX-License-Identifier: GPL-2.0-or-later
/* Freestanding i386 Linux guest probe: the parts of the i386 ABI that a 32-bit
 * game and Wine's 32-bit Unix half use match x86 Linux.
 *
 * Signal frames save and restore x87, SSE and AVX state, in the rt and the old
 * form. Sigreturn, a tracer's register writes and set_thread_area() keep the
 * FS and GS selectors with their bases: a selector that sigreturn or a tracer
 * changes brings its descriptor's base, and clearing the entry a selector
 * names clears the selector. arch_prctl() has no FS or GS operations. A thread
 * gets its TLS from clone(), its robust futex is released at exit,
 * socket(AF_VSOCK) works and seccomp reports AUDIT_ARCH_I386. Prints one line
 * per case and exits with the number of failures. */

namespace {

using u8 = unsigned char;
using u32 = unsigned int;
using u64 = unsigned long long;

constexpr u32 nr_exit = 1;
constexpr u32 nr_fork = 2;
constexpr u32 nr_write = 4;
constexpr u32 nr_getpid = 20;
constexpr u32 nr_ptrace = 26;
constexpr u32 nr_kill = 37;
constexpr u32 nr_getppid = 64;
constexpr u32 nr_wait4 = 114;
constexpr u32 nr_prctl = 172;
constexpr u32 nr_rt_sigaction = 174;
constexpr u32 nr_gettid = 224;
constexpr u32 nr_futex = 240;
constexpr u32 nr_set_thread_area = 243;
constexpr u32 nr_set_robust_list = 311;
constexpr u32 nr_socket = 359;
constexpr u32 nr_arch_prctl = 384;

constexpr u32 sigill = 4;
constexpr u32 sigusr1 = 10;
constexpr u32 sigusr2 = 12;
constexpr u32 sigstop = 19;
constexpr u32 sa_siginfo = 4;
constexpr u32 sa_restorer = 0x04000000;

constexpr u32 ptrace_traceme = 0;
constexpr u32 ptrace_pokeuser = 6;
constexpr u32 ptrace_cont = 7;
constexpr u32 ptrace_getregs = 12;
constexpr u32 ptrace_setregs = 13;
constexpr u32 ptrace_syscall = 24;
constexpr u32 user_gs = 10; // index in user_regs_struct
constexpr u32 user_orig_ax = 11;

/* Offsets into the i386 struct ucontext and struct sigcontext, in words. */
constexpr u32 context_mcontext = 5;
constexpr u32 sigcontext_gs = 0;
constexpr u32 sigcontext_ip = 14;
constexpr u32 sigcontext_fpstate = 19;
/* struct _fpstate_32: the FSAVE image, then the FXSAVE and XSAVE area. */
constexpr u32 fsave_st0 = 28;
constexpr u32 fxsave = 112;

constexpr u32 entry_a = 12;
constexpr u32 entry_b = 13;
constexpr u32 selector_a = entry_a * 8 + 3;
constexpr u32 selector_b = entry_b * 8 + 3;
constexpr u32 marker_a = 0x0000aaaaU;
constexpr u32 marker_b = 0x0000bbbbU;
constexpr u32 marker_thread = 0x0000ccccU;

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
void probe_restore_old();
void probe_rt_entry();
void probe_old_entry();
__attribute__((used)) volatile u32 probe_entry_alignment;
__attribute__((used)) volatile u32 probe_old_handled;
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
        "probe_restore_old:\n"
        "	pop %eax\n"
        "	mov $119, %eax\n"
        "	int $0x80\n"
        "probe_rt_entry:\n"
        "	mov %esp, %eax\n"
        "	and $15, %eax\n"
        "	mov %eax, probe_entry_alignment\n"
        "	jmp probe_rt_signal\n"
        /* The old frame's sigcontext is at 8(%esp): skip the UD2. */
        "probe_old_entry:\n"
        "	addl $2, 64(%esp)\n"
        "	addl $1, probe_old_handled\n"
        "	ret\n"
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

long set_entry(u32 entry, const u32* block) {
    UserDesc descriptor{entry, word(block), 0xfffff, 0x51};
    return call(nr_set_thread_area, word(&descriptor));
}

void install(u32 number, void (*handler)(), u32 flags, void (*restorer)()) {
    KernelSigaction action{handler, flags, restorer, {0, 0}};
    call(nr_rt_sigaction, number, word(&action), 0, 8);
}

/* The rt handler's record of the frame it was given. */
volatile u32 handled;
volatile u32 frame_magic;
volatile u32 frame_xmm0;
volatile u32 frame_ymm_high;
bool have_avx;

} // namespace

extern "C" __attribute__((used)) void probe_rt_signal(int number, void*, u32* context) {
    u32* sigcontext = context + context_mcontext;
    handled = handled + 1;
    if (number == static_cast<int>(sigusr1)) {
        load_fs(selector_b);
        return;
    }
    if (number == static_cast<int>(sigusr2)) {
        sigcontext[sigcontext_gs] = selector_b;
        return;
    }
    u8* state = reinterpret_cast<u8*>(sigcontext[sigcontext_fpstate]);
    frame_magic = *reinterpret_cast<u32*>(state + fxsave + 464);
    frame_xmm0 = state[fxsave + 160];
    state[fxsave + 160] = 0x77;
    if (have_avx) {
        frame_ymm_high = state[fxsave + 576];
        state[fxsave + 576] = 0x78;
    }
    /* 5.0 in the FXSAVE image, which Linux ignores for i386, and 3.0 in the
     * FSAVE image, which it takes. */
    *reinterpret_cast<u64*>(state + fxsave + 32) = 0xa000000000000000ULL;
    *reinterpret_cast<u32*>(state + fxsave + 40) = 0x4001;
    *reinterpret_cast<u64*>(state + fsave_st0) = 0xc000000000000000ULL;
    *reinterpret_cast<unsigned short*>(state + fsave_st0 + 8) = 0x4000;
    sigcontext[sigcontext_ip] += 2;
}

namespace {

void frame_cases() {
    u32 a = 1;
    u32 b = 0;
    u32 c = 0;
    u32 d = 0;
    __asm__ volatile("cpuid" : "+a"(a), "=b"(b), "+c"(c), "=d"(d));
    have_avx = (c & (1U << 27)) != 0 && (c & (1U << 28)) != 0;

    static u8 in[32] __attribute__((aligned(32)));
    static u8 out[32] __attribute__((aligned(32)));
    for (u32 index = 0; index < 32; ++index)
        in[index] = static_cast<u8>(0x11 + index);
    double st0 = 0;
    install(sigill, probe_rt_entry, sa_siginfo | sa_restorer, probe_restore_rt);
    if (have_avx) {
        __asm__ volatile("fninit\n\tfld1\n\tvmovdqa %1, %%ymm0\n\tud2\n\t"
                         "vmovdqa %%ymm0, %2\n\tfstpl %0"
            : "=m"(st0)
            : "m"(in), "m"(out)
            : "memory");
    } else {
        __asm__ volatile("fninit\n\tfld1\n\tmovdqa %1, %%xmm0\n\tud2\n\t"
                         "movdqa %%xmm0, %2\n\tfstpl %0"
            : "=m"(st0)
            : "m"(in), "m"(out)
            : "memory");
    }
    check("rt frame: handler ran", handled, 1);
    check("rt frame: (esp + 4) % 16 at entry", (probe_entry_alignment + 4) % 16, 0);
    check("rt frame: XSAVE magic", frame_magic, 0x46505853);
    check("rt frame: xmm0 saved", frame_xmm0, 0x11);
    check("rt frame: xmm0 written back", out[0] | (u32{out[1]} << 8), 0x1277);
    if (have_avx) {
        check("rt frame: ymm0 high half saved", frame_ymm_high, 0x21);
        check("rt frame: ymm0 high half written back", out[16] | (u32{out[17]} << 8), 0x2278);
    }
    check("rt frame: st0 written back", st0 == 3.0 ? 1 : 0, 1);

    install(sigill, probe_old_entry, sa_restorer, probe_restore_old);
    __asm__ volatile("ud2");
    check("old frame: handler ran", probe_old_handled, 1);
}

void segment_cases() {
    set_entry(entry_b, block_b);
    install(sigusr1, probe_rt_entry, sa_siginfo | sa_restorer, probe_restore_rt);
    install(sigusr2, probe_rt_entry, sa_siginfo | sa_restorer, probe_restore_rt);
    const u32 self = static_cast<u32>(call(nr_getpid));

    load_fs(selector_a);
    call(nr_kill, self, sigusr1); // the handler loads FS with entry B
    check("sigreturn of a changed FS: selector", fs_selector(), selector_a);
    check("sigreturn of a changed FS: FS:0", fs_word(), marker_a);

    load_gs(selector_a);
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

long stop_self() {
    return call(nr_kill, static_cast<u32>(call(nr_getpid)), sigstop);
}

void tracer_cases() {
    const long pid = call(nr_fork);
    if (pid == 0) {
        call(nr_ptrace, ptrace_traceme);
        load_gs(selector_a);
        stop_self();
        u32 wrong = gs_word() == marker_b ? 0U : 1U;
        stop_self();
        wrong |= gs_word() == marker_a ? 0U : 2U;
        load_gs(selector_b);
        UserDesc empty{entry_b, 0, 0, 0x28};
        stop_self();
        call(nr_set_thread_area, word(&empty));
        call(nr_exit, wrong);
    }
    const u32 child = static_cast<u32>(pid);
    u32 status = 0;
    static u32 registers[17];
    call(nr_wait4, child, word(&status));
    check("PTRACE_POKEUSER(gs)",
        static_cast<u32>(call(nr_ptrace, ptrace_pokeuser, child, user_gs * 4, selector_b)), 0);
    call(nr_ptrace, ptrace_cont, child);
    call(nr_wait4, child, word(&status));
    call(nr_ptrace, ptrace_getregs, child, 0, word(registers));
    check("PTRACE_GETREGS gs", registers[user_gs] & 0xffff, selector_b);
    registers[user_gs] = selector_a;
    check("PTRACE_SETREGS",
        static_cast<u32>(call(nr_ptrace, ptrace_setregs, child, 0, word(registers))), 0);
    call(nr_ptrace, ptrace_cont, child);
    call(nr_wait4, child, word(&status));
    /* The stops at the entry and the exit of set_thread_area(). */
    for (u32 stop = 0; stop < 2; ++stop) {
        call(nr_ptrace, ptrace_syscall, child);
        call(nr_wait4, child, word(&status));
    }
    call(nr_ptrace, ptrace_getregs, child, 0, word(registers));
    check("syscall-exit stop of set_thread_area()", registers[user_orig_ax], nr_set_thread_area);
    check("GS selector there, of the entry it cleared", registers[user_gs] & 0xffff, 0);
    call(nr_ptrace, ptrace_cont, child);
    call(nr_wait4, child, word(&status));
    check("tracee's GS:0 after a tracer's GS (1 POKEUSER, 2 SETREGS)", status >> 8, 0);
}

u32 robust_head[3];
u32 robust_node[2];
volatile u32 thread_tid;
volatile u32 thread_word;
alignas(16) u8 thread_stack[16384];

void thread_body() {
    thread_word = gs_word();
    /* head { next, futex offset, pending } and one entry { next, futex }. */
    robust_head[0] = word(robust_node);
    robust_head[1] = 4;
    robust_head[2] = 0;
    robust_node[0] = word(robust_head);
    robust_node[1] = static_cast<u32>(call(nr_gettid));
    call(nr_set_robust_list, word(robust_head), sizeof(robust_head));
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
    check("robust futex: FUTEX_OWNER_DIED",
        __atomic_load_n(&robust_node[1], __ATOMIC_ACQUIRE) & 0x40000000U, 0x40000000);
}

/* A child installs a filter that fails getppid() of an i386 task with 77. */
void seccomp_case() {
    const long pid = call(nr_fork);
    if (pid == 0) {
        struct Instruction {
            unsigned short code;
            u8 jump_true;
            u8 jump_false;
            u32 value;
        };
        Instruction filter[] = {
            {0x20, 0, 0, 4},          // load arch
            {0x15, 0, 2, 0x40000003}, // AUDIT_ARCH_I386
            {0x20, 0, 0, 0},          // load nr
            {0x15, 1, 0, nr_getppid},
            {0x06, 0, 0, 0x7fff0000},      // allow
            {0x06, 0, 0, 0x00050000 | 77}, // errno
        };
        struct {
            unsigned short size;
            Instruction* instructions;
        } program{6, filter};
        call(nr_prctl, 38, 1); // PR_SET_NO_NEW_PRIVS
        const long installed = call(nr_prctl, 22, 2, word(&program));
        const long result = call(nr_getppid);
        call(nr_exit, installed == 0 && result == -77 ? 0 : 1);
    }
    u32 status = 1;
    call(nr_wait4, static_cast<u32>(pid), word(&status));
    check("seccomp filter sees AUDIT_ARCH_I386", status, 0);
}

} // namespace

extern "C" __attribute__((used)) int probe_main32() {
    block_a[0] = marker_a;
    block_b[0] = marker_b;
    block_thread[0] = marker_thread;
    UserDesc first{~0U, word(block_a), 0xfffff, 0x51};
    check("set_thread_area(-1)", static_cast<u32>(call(nr_set_thread_area, word(&first))), 0);
    check("set_thread_area(-1) entry", first.entry_number, entry_a);
    load_gs(selector_a);
    check("GS:0", gs_word(), marker_a);

    frame_cases();
    segment_cases();
    tracer_cases();
    thread_cases();

    const long socket = call(nr_socket, 40, 1, 0); // AF_VSOCK, SOCK_STREAM
    check("socket(AF_VSOCK)", socket >= 0 ? 1U : 0U, 1);
    seccomp_case();
    put(failures == 0 ? "i386 ABI as Linux\n" : "i386 ABI differs from Linux\n");
    return static_cast<int>(failures);
}
