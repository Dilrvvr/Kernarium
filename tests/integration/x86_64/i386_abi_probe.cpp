/* SPDX-License-Identifier: GPL-2.0-or-later */
/* The parts of the i386 Linux ABI that a 32-bit game, or Wine's 32-bit Unix
 * half, relies on: the auxiliary vector, int 0x80 and the clocks, both signal
 * frame layouts with the floating-point state in them, threads with TLS, robust
 * lists and CLEARTID, the compat forms of calls that split arguments (socketcall,
 * ipc, mmap2, ftruncate64, _llseek), seccomp's architecture, addresses above
 * 2 GiB, 16-bit addressing, which truncates at 64 KiB, the address space a task
 * gets and the calls that must not be ENOSYS.
 *
 * Prints one "i386-abi: ok|BAD name value" line per check, "i386-abi: note ..."
 * lines for what is only reported, and at the end
 * "i386-abi: checks=N failed=F verdict=ok|fail". */
#if !defined(__i386__)
#error "the i386 ABI probe is a 32-bit program"
#endif

#include "probe_linux.hpp"

using namespace linux_abi;

namespace {

using u8 = unsigned char;
using u16 = unsigned short;
using u32 = unsigned int;
using u64 = unsigned long long;

constexpr long nr_i386_alarm = 27, nr_ftruncate64 = 194, nr_fstat64 = 197, nr_socketcall = 102,
               nr_ipc = 117, nr_llseek = 140, nr_getppid = 64, nr_clock_gettime = 265,
               nr_clock_gettime64 = 403, nr_clock_nanosleep64 = 407, nr_set_thread_area = 243,
               nr_gettid = 224, nr_set_robust_list = 311, nr_futex = 240, nr_futex_time64 = 422,
               nr_rt_sigaction = 174;

u32 checks, failures;

void print(const char* text) {
    u32 length = 0;
    while (text[length] != 0)
        ++length;
    raw_syscall(nr_write, 1, reinterpret_cast<long>(text), length);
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

void print_hex(u64 value) {
    char buffer[19];
    int at = sizeof(buffer) - 1;
    buffer[at] = 0;
    do {
        buffer[--at] = "0123456789abcdef"[value & 15];
        value >>= 4;
    } while (value != 0);
    buffer[--at] = 'x';
    buffer[--at] = '0';
    print(buffer + at);
}

void check(const char* name, bool ok, u64 value) {
    ++checks;
    if (!ok)
        ++failures;
    print(ok ? "i386-abi: ok   " : "i386-abi: BAD  ");
    print(name);
    print(" ");
    print_hex(value);
    print("\n");
}

void note(const char* name, u64 value) {
    print("i386-abi: note ");
    print(name);
    print(" ");
    print_hex(value);
    print("\n");
}

template <class T> long argument(T* pointer) {
    return static_cast<long>(reinterpret_cast<word>(pointer));
}

u32 nanoseconds32() {
    u32 time[2] = {0, 0};
    raw_syscall(nr_clock_gettime, 1, argument(time));
    return time[0] * 1000000000u + time[1];
}

void sleep_milliseconds(u32 milliseconds) {
    u32 time[2] = {0, milliseconds * 1000000u};
    raw_syscall(nr_nanosleep, argument(time));
}

/* ---- the auxiliary vector and the clocks ------------------------------- */

struct Cpuid {
    u32 eax, ebx, ecx, edx;
};

Cpuid cpuid(u32 leaf, u32 subleaf = 0) {
    Cpuid result;
    __asm__ volatile("cpuid"
        : "=a"(result.eax), "=b"(result.ebx), "=c"(result.ecx), "=d"(result.edx)
        : "a"(leaf), "c"(subleaf));
    return result;
}

bool same_text(const char* left, const char* right) {
    while (*left != 0 && *left == *right) {
        ++left;
        ++right;
    }
    return *left == *right;
}

void check_auxv(long* stack) {
    const u32* at = reinterpret_cast<const u32*>(stack);
    at += 1 + at[0] + 1;
    while (*at != 0)
        ++at;
    ++at;
    u32 hwcap = 0, pagesize = 0, sysinfo = 0, ehdr = 0, minsigstack = 0;
    const char* platform = "";
    for (; at[0] != 0; at += 2) {
        switch (at[0]) {
        case 6:
            pagesize = at[1];
            break;
        case 15:
            platform = reinterpret_cast<const char*>(at[1]);
            break;
        case 16:
            hwcap = at[1];
            break;
        case 32:
            sysinfo = at[1];
            break;
        case 33:
            ehdr = at[1];
            break;
        case 51:
            minsigstack = at[1];
            break;
        default:
            break;
        }
    }
    check("auxv AT_PAGESZ", pagesize == 4096, pagesize);
    check("auxv AT_PLATFORM i686", same_text(platform, "i686"), 0);
    /* FPU, TSC, CX8, CMOV, MMX, FXSR, SSE and SSE2 of CPUID leaf 1 EDX.
	 * AT_HWCAP is only reported: the slice leaves CPUID to say. */
    constexpr u32 baseline =
        1u << 0 | 1u << 4 | 1u << 8 | 1u << 15 | 1u << 23 | 1u << 24 | 1u << 25 | 1u << 26;
    check("cpuid leaf 1 baseline", (cpuid(1).edx & baseline) == baseline, cpuid(1).edx);
    note("auxv AT_HWCAP", hwcap);
    note("auxv AT_SYSINFO", sysinfo);
    note("auxv AT_SYSINFO_EHDR", ehdr);
    note("auxv AT_MINSIGSTKSZ", minsigstack);
}

void check_clocks() {
    u32 previous = nanoseconds32();
    bool monotonic = true;
    for (int i = 0; i < 1000; ++i) {
        const u32 now = nanoseconds32();
        monotonic = monotonic && static_cast<int>(now - previous) >= 0;
        previous = now;
    }
    check("clock_gettime monotonic", monotonic, 0);
    u32 start = nanoseconds32();
    for (int i = 0; i < 4096; ++i)
        nanoseconds32();
    note("clock_gettime int 0x80 ns", (nanoseconds32() - start) >> 12);

    u64 wide[2] = {0, 0};
    u32 narrow[2] = {0, 0};
    const long wide_result = raw_syscall(nr_clock_gettime64, 1, argument(wide));
    raw_syscall(nr_clock_gettime, 1, argument(narrow));
    const u32 seconds = static_cast<u32>(wide[0]);
    check("clock_gettime64 agrees",
        wide_result == 0 && narrow[0] - seconds <= 1 && static_cast<u32>(wide[0] >> 32) == 0,
        seconds);
    u64 pause[2] = {0, 2000000};
    start = nanoseconds32();
    const long slept = raw_syscall(nr_clock_nanosleep64, 1, 0, argument(pause));
    check("clock_nanosleep_time64", slept == 0 && nanoseconds32() - start >= 2000000u,
        static_cast<u32>(slept));
}

/* ---- signal frames ----------------------------------------------------- */

struct KernelSigaction {
    void* handler;
    u32 flags;
    void* restorer;
    u32 mask[2];
};

constexpr u32 sa_siginfo = 4, sa_restorer = 0x04000000;

} // namespace

extern "C" {
volatile u32 fault_at, fault_resume;
volatile u32 old_seen, old_entry_esp;
void restore_rt();
void restore_old();
void old_handler();
}

/* The restorers Linux's i386 C libraries install, and a handler of the frame
 * without siginfo, which finds its sigcontext at ESP + 8. */
__asm__(".text\n"
        "restore_rt:\n"
        "	mov $173, %eax\n"
        "	int $0x80\n"
        "restore_old:\n"
        "	pop %eax\n"
        "	mov $119, %eax\n"
        "	int $0x80\n"
        "old_handler:\n"
        "	mov %esp, old_entry_esp\n"
        "	addl $2, 64(%esp)\n"
        "	addl $1, old_seen\n"
        "	ret\n");

namespace {

volatile u32 stage, seen;
volatile u32 frame_esp, frame_signal, frame_code, frame_address, frame_trap, frame_error;
volatile u32 frame_eip, frame_cs, frame_ss, frame_cr2;
volatile u32 frame_magic, frame_features, frame_magic2, frame_mxcsr;
volatile u64 frame_significand;
volatile u16 frame_exponent;
volatile u8 frame_xmm0, frame_ymm_high;
bool have_avx;

extern "C" void on_fault(int signal, const u32* info, u32* context) {
    /* The frame pointer is ESP at entry less 4. */
    frame_esp = reinterpret_cast<u32>(__builtin_frame_address(0)) + 4;
    seen = seen + 1;
    /* ucontext: flags, link, a stack_t of 12 bytes, then the sigcontext. */
    u32* machine = context + 5;
    u8* fp = reinterpret_cast<u8*>(machine[19]);
    frame_signal = static_cast<u32>(signal);
    frame_code = info[2];
    frame_address = info[3];
    frame_trap = machine[12];
    frame_error = machine[13];
    frame_eip = machine[14];
    frame_cs = machine[15] & 0xffff;
    frame_ss = machine[18] & 0xffff;
    frame_cr2 = machine[21];
    if (stage == 1) {
        /* An FSAVE header of 112 bytes, then the XSAVE image. */
        u8* fx = fp + 112;
        frame_magic = *reinterpret_cast<u32*>(fx + 464);
        frame_features = *reinterpret_cast<u32*>(fx + 472);
        const u32 size = *reinterpret_cast<u32*>(fx + 480);
        frame_magic2 = size <= 0x4000 ? *reinterpret_cast<u32*>(fx + size) : 0;
        frame_mxcsr = *reinterpret_cast<u32*>(fx + 24);
        frame_significand = *reinterpret_cast<u64*>(fp + 28);
        frame_exponent = *reinterpret_cast<u16*>(fp + 36);
        frame_xmm0 = fx[160];
        if (have_avx) {
            frame_ymm_high = fx[576];
            fx[576] = 0x78;
        }
        fx[160] = 0x77;
        *reinterpret_cast<u32*>(fx + 24) = 0x5f80;
        /* ST0 as 5.0 in the FXSAVE image, which Linux ignores, and as 3.0 in
		 * the FSAVE header, which it takes. */
        *reinterpret_cast<u64*>(fx + 32) = 0xa000000000000000ull;
        *reinterpret_cast<u16*>(fx + 40) = 0x4001;
        *reinterpret_cast<u64*>(fp + 28) = 0xc000000000000000ull;
        *reinterpret_cast<u16*>(fp + 36) = 0x4000;
    }
    machine[14] = fault_resume;
}

void install(int signal, void* handler, u32 flags, void (*restorer)()) {
    KernelSigaction action{handler, flags | sa_restorer, reinterpret_cast<void*>(restorer), {0, 0}};
    raw_syscall(nr_rt_sigaction, signal, argument(&action), 0, 8);
}

/* SIGILL, SIGBUS, SIGFPE and SIGSEGV end the task again. */
void default_fault_signals() {
    install(4, nullptr, 0, nullptr);
    install(7, nullptr, 0, nullptr);
    install(8, nullptr, 0, nullptr);
    install(11, nullptr, 0, nullptr);
}

alignas(32) u8 ymm_in[32], ymm_out[32];

void check_frame_with_floating_point() {
    for (int i = 0; i < 32; ++i)
        ymm_in[i] = static_cast<u8>(0x11 + i);
    const Cpuid leaf = cpuid(1);
    have_avx = (leaf.ecx >> 28 & 1) != 0 && (leaf.ecx >> 27 & 1) != 0;
    double st0 = 0;
    u32 mxcsr_after = 0;
    const u32 mxcsr_before = 0x3f80;
    stage = 1;
    seen = 0;
    if (have_avx) {
        __asm__ volatile("fninit\n\tfld1\n\tvmovdqa %[in], %%ymm0\n\tldmxcsr %[mx]\n\t"
                         "movl $2f, fault_at\n\tmovl $3f, fault_resume\n"
                         "2:\tud2\n"
                         "3:\tvmovdqa %%ymm0, %[out]\n\tfstpl %[st]\n\tstmxcsr %[after]\n\t"
                         "vzeroupper"
            : [out] "=m"(ymm_out), [st] "=m"(st0), [after] "=m"(mxcsr_after)
            : [in] "m"(ymm_in), [mx] "m"(mxcsr_before)
            : "memory");
    } else {
        __asm__ volatile("fninit\n\tfld1\n\tmovdqa %[in], %%xmm0\n\tldmxcsr %[mx]\n\t"
                         "movl $2f, fault_at\n\tmovl $3f, fault_resume\n"
                         "2:\tud2\n"
                         "3:\tmovdqa %%xmm0, %[out]\n\tfstpl %[st]\n\tstmxcsr %[after]"
            : [out] "=m"(ymm_out), [st] "=m"(st0), [after] "=m"(mxcsr_after)
            : [in] "m"(ymm_in), [mx] "m"(mxcsr_before)
            : "memory");
    }
    check("rt frame: handler ran", seen == 1 && frame_signal == 4, seen);
    check("rt frame: esp + 4 aligned to 16", (frame_esp & 15) == 12, frame_esp & 15);
    check("rt frame: trap 6, ILL_ILLOPN",
        frame_trap == 6 && frame_code == 2 && frame_eip == fault_at && frame_address == fault_at,
        frame_trap);
    check("rt frame: cs 0x23 ss 0x2b", frame_cs == 0x23 && frame_ss == 0x2b,
        frame_cs << 16 | frame_ss);
    check("rt frame: FP_XSTATE_MAGIC1 and 2",
        frame_magic == 0x46505853 && frame_magic2 == 0x46505845, frame_magic);
    check("rt frame: xfeatures", (frame_features & (have_avx ? 7u : 3u)) == (have_avx ? 7u : 3u),
        frame_features);
    check("rt frame: st0 of the FSAVE header",
        frame_significand == 0x8000000000000000ull && frame_exponent == 0x3fff, frame_exponent);
    check("rt frame: xmm0 saved", frame_xmm0 == 0x11, frame_xmm0);
    check("rt frame: xmm0 written back", ymm_out[0] == 0x77 && ymm_out[1] == 0x12, ymm_out[0]);
    if (have_avx) {
        check("rt frame: ymm high saved", frame_ymm_high == 0x21, frame_ymm_high);
        check("rt frame: ymm high written back", ymm_out[16] == 0x78 && ymm_out[17] == 0x22,
            ymm_out[16]);
    }
    check("rt frame: st0 written back", st0 == 3.0, static_cast<u32>(st0));
    check("rt frame: mxcsr saved and written back",
        frame_mxcsr == mxcsr_before && mxcsr_after == 0x5f80, mxcsr_after);
}

/* A fault at `instruction`, which the handler steps over. */
void check_faults() {
    stage = 2;
    seen = 0;
    __asm__ volatile("movl $2f, fault_at\n\tmovl $3f, fault_resume\n"
                     "2:\tmovl 0x10, %%eax\n3:"
        :
        :
        : "eax", "memory");
    check("fault: read of 0x10",
        seen == 1 && frame_signal == 11 && frame_trap == 14 && (frame_error & 7) == 4 &&
            frame_cr2 == 0x10 && frame_address == 0x10 && frame_eip == fault_at && frame_code == 1,
        frame_error);
    seen = 0;
    __asm__ volatile("movl $2f, fault_at\n\tmovl $3f, fault_resume\n"
                     "2:\tmovl $0, 0x10\n3:"
        :
        :
        : "memory");
    check("fault: write of 0x10",
        seen == 1 && frame_signal == 11 && frame_trap == 14 && (frame_error & 7) == 6 &&
            frame_cr2 == 0x10 && frame_address == 0x10 && frame_eip == fault_at,
        frame_error);
    seen = 0;
    __asm__ volatile("movl $2f, fault_at\n\tmovl $3f, fault_resume\n\t"
                     "xorl %%edx, %%edx\n\tmovl $1, %%eax\n\txorl %%ecx, %%ecx\n"
                     "2:\tdivl %%ecx\n3:"
        :
        :
        : "eax", "ecx", "edx", "memory", "cc");
    check("fault: divide by zero",
        seen == 1 && frame_signal == 8 && frame_trap == 0 && frame_code == 1 &&
            frame_eip == fault_at && frame_address == fault_at,
        frame_trap);
}

void check_old_frame() {
    old_seen = 0;
    __asm__ volatile("ud2" : : : "memory");
    check("old frame: handler and sigreturn", old_seen == 1, old_seen);
    check("old frame: esp + 4 aligned to 16", (old_entry_esp & 15) == 12, old_entry_esp & 15);
}

/* ---- threads ----------------------------------------------------------- */

struct UserDescriptor {
    u32 entry, base, limit, flags;
};

struct RobustHead {
    void* next;
    long futex_offset;
    void* pending;
};

struct RobustNode {
    void* next;
    volatile u32 futex;
};

RobustHead robust_head;
RobustNode robust_node;
volatile u32 thread_gs_value;
u32 main_tls[16], thread_tls[16];
alignas(16) u8 thread_stack[16384];

u32 read_gs() {
    u32 value;
    __asm__ volatile("movl %%gs:0, %0" : "=r"(value));
    return value;
}

extern "C" void thread_body() {
    thread_gs_value = read_gs();
    robust_head.next = &robust_node;
    robust_head.futex_offset = 4;
    robust_head.pending = nullptr;
    robust_node.next = &robust_head;
    robust_node.futex = static_cast<u32>(raw_syscall(nr_gettid));
    raw_syscall(nr_set_robust_list, argument(&robust_head), sizeof(robust_head));
}

extern "C" long i386_clone(
    u32 flags, void* stack, u32* parent_tid, UserDescriptor* tls, u32* child_tid, void (*body)());

__asm__(".text\n"
        "i386_clone:\n"
        "	push %ebp\n"
        "	push %ebx\n"
        "	push %esi\n"
        "	push %edi\n"
        "	mov 24(%esp), %ecx\n"
        "	and $-16, %ecx\n"
        "	sub $16, %ecx\n"
        "	mov 40(%esp), %eax\n"
        "	mov %eax, (%ecx)\n"
        "	mov 20(%esp), %ebx\n"
        "	mov 28(%esp), %edx\n"
        "	mov 32(%esp), %esi\n"
        "	mov 36(%esp), %edi\n"
        "	mov $120, %eax\n"
        "	int $0x80\n"
        "	test %eax, %eax\n"
        "	jnz 1f\n"
        "	pop %eax\n"
        "	add $12, %esp\n"
        "	call *%eax\n"
        "	mov $1, %eax\n"
        "	xor %ebx, %ebx\n"
        "	int $0x80\n"
        "1:	pop %edi\n"
        "	pop %esi\n"
        "	pop %ebx\n"
        "	pop %ebp\n"
        "	ret\n");

void check_threads() {
    main_tls[0] = 0xabcd1234;
    thread_tls[0] = 0x56789abc;
    UserDescriptor descriptor{~0u, reinterpret_cast<u32>(main_tls), 0xfffff, 0x51};
    const long set = raw_syscall(nr_set_thread_area, argument(&descriptor));
    check("set_thread_area(-1)", set == 0 && descriptor.entry != ~0u, descriptor.entry);
    __asm__ volatile("movw %w0, %%gs" : : "r"(descriptor.entry * 8 + 3));
    check("gs:0 reads the TLS", read_gs() == main_tls[0], read_gs());
    UserDescriptor for_thread = descriptor;
    for_thread.base = reinterpret_cast<u32>(thread_tls);
    static u32 parent_tid, child_tid;
    /* VM, FS, FILES, SIGHAND, THREAD, SYSVSEM, SETTLS, PARENT_SETTID and
	 * CHILD_CLEARTID. */
    constexpr u32 flags =
        0x100 | 0x200 | 0x400 | 0x800 | 0x10000 | 0x40000 | 0x80000 | 0x100000 | 0x200000;
    child_tid = 1;
    const long thread = i386_clone(flags, thread_stack + sizeof(thread_stack), &parent_tid,
        &for_thread, &child_tid, thread_body);
    check("clone: thread started", thread > 0 && parent_tid == static_cast<u32>(thread),
        static_cast<u32>(thread));
    for (int i = 0; i < 2000 && __atomic_load_n(&child_tid, __ATOMIC_ACQUIRE) != 0; ++i)
        sleep_milliseconds(5);
    check("clone: CLEARTID", child_tid == 0, child_tid);
    check("clone: thread's gs:0", thread_gs_value == thread_tls[0], thread_gs_value);
    check("clone: parent's gs:0 kept", read_gs() == main_tls[0], read_gs());
    /* FUTEX_OWNER_DIED, the owner's id gone. */
    for (int i = 0; i < 200 && (robust_node.futex & 0x40000000u) == 0; ++i)
        sleep_milliseconds(5);
    check("robust list: OWNER_DIED", robust_node.futex == 0x40000000u, robust_node.futex);
}

/* ---- the calls with compat argument layouts ---------------------------- */

void check_sockets() {
    const long vsock = raw_syscall(nr_socket, 40, 1, 0);
    check("socket(AF_VSOCK)", vsock >= 0, static_cast<u32>(vsock));
    const long device = raw_syscall(nr_open, argument("/dev/vsock"), 0, 0);
    if (device >= 0) {
        u32 cid = 0;
        const long result = raw_syscall(nr_ioctl, device, 0x7b9, argument(&cid));
        check("ioctl(/dev/vsock, GET_LOCAL_CID)", result == 0 && cid != 0, cid);
    } else {
        note("open(/dev/vsock)", static_cast<u32>(device));
    }
    int pair[2] = {-1, -1};
    u32 create[4] = {1, 1, 0, reinterpret_cast<u32>(pair)};
    const long made = raw_syscall(nr_socketcall, 8, argument(create));
    check("socketcall(SYS_SOCKETPAIR)", made == 0 && pair[0] >= 0, static_cast<u32>(made));
    const char message[] = "compat";
    u32 send[4] = {static_cast<u32>(pair[0]), reinterpret_cast<u32>(message), sizeof(message), 0};
    char received[sizeof(message)] = {};
    u32 receive[4] = {
        static_cast<u32>(pair[1]), reinterpret_cast<u32>(received), sizeof(received), 0};
    const long sent = raw_syscall(nr_socketcall, 9, argument(send));
    const long got = raw_syscall(nr_socketcall, 10, argument(receive));
    check("socketcall send and recv",
        sent == sizeof(message) && got == sizeof(message) && same_text(received, message),
        static_cast<u32>(got));
}

void check_large_offsets() {
    const long file = raw_syscall(nr_memfd_create, argument("large"), 0);
    check("memfd_create", file >= 0, static_cast<u32>(file));
    /* 5 GiB, then a page beyond 4 GiB written and read back every way. */
    const long sized = raw_syscall(nr_ftruncate64, file, 0x40000000, 1);
    check("ftruncate64 to 5 GiB", sized == 0, static_cast<u32>(sized));
    u32 status[24] = {};
    const long stat = raw_syscall(nr_fstat64, file, argument(status));
    check("fstat64 size", stat == 0 && status[11] == 0x40000000u && status[12] == 1, status[12]);
    constexpr u64 offset = 0x100002000ull;
    u32 word_out = 0x1020304, word_in = 0;
    const long written = write_at(file, &word_out, sizeof(word_out), offset);
    const long read = read_at(file, &word_in, sizeof(word_in), offset);
    check("pwrite64 and pread64 beyond 4 GiB", written == 4 && read == 4 && word_in == word_out,
        word_in);
    u32 low_word = 1;
    read_at(file, &low_word, sizeof(low_word), 0x2000);
    check("the low offset is untouched", low_word == 0, low_word);
    /* mmap2 counts 4 KiB pages. */
    const long mapped = raw_syscall(nr_mmap, 0, 4096, 3, 1, file, 0x100002);
    check("mmap2 beyond 4 GiB",
        !failed(mapped) && *reinterpret_cast<volatile u32*>(mapped) == word_out,
        static_cast<u32>(mapped));
    u64 position = 0;
    const long sought = raw_syscall(nr_llseek, file, 1, 0x2000, argument(&position), 0);
    u32 by_seek = 0;
    const long sequential = raw_syscall(nr_read, file, argument(&by_seek), sizeof(by_seek));
    check("_llseek beyond 4 GiB",
        sought == 0 && position == offset && sequential == 4 && by_seek == word_out, position);
    raw_syscall(nr_close, file);
}

/* ipc(2), which older i386 programs and Wine use for SysV shared memory. */
void check_ipc() {
    constexpr long shmat_call = 21, shmdt_call = 22, shmget_call = 23, shmctl_call = 24;
    const long id = raw_syscall(nr_ipc, shmget_call, 0, 8192, 01600);
    check("ipc(SHMGET)", id >= 0, static_cast<u32>(id));
    u32 address = 0;
    const long attached = raw_syscall(nr_ipc, shmat_call, id, 0, argument(&address), 0);
    bool usable = attached == 0 && address != 0;
    if (usable) {
        *reinterpret_cast<volatile u32*>(address + 4096) = 0x99;
        usable = *reinterpret_cast<volatile u32*>(address + 4096) == 0x99;
    }
    check("ipc(SHMAT)", usable, address);
    const long detached = raw_syscall(nr_ipc, shmdt_call, 0, 0, 0, static_cast<long>(address));
    const long removed = raw_syscall(nr_ipc, shmctl_call, id, 0x100, 0, 0);
    check("ipc(SHMDT and SHMCTL)", detached == 0 && removed == 0, static_cast<u32>(removed));
}

void check_futex() {
    static u32 futex;
    u32 short_time[2] = {0, 2000000};
    u64 long_time[2] = {0, 2000000};
    /* FUTEX_WAIT_PRIVATE and FUTEX_WAKE_PRIVATE. */
    const long stale = raw_syscall(nr_futex, argument(&futex), 128, 1, argument(short_time));
    const long timed = raw_syscall(nr_futex, argument(&futex), 128, 0, argument(short_time));
    const long timed64 =
        raw_syscall(nr_futex_time64, argument(&futex), 128, 0, argument(long_time));
    const long woken = raw_syscall(nr_futex, argument(&futex), 129, 1);
    check("futex wait and wake", stale == -11 && timed == -110 && woken == 0,
        static_cast<u32>(timed));
    check("futex_time64 wait", timed64 == -110, static_cast<u32>(timed64));
}

struct Filter {
    u16 code;
    u8 jump_true, jump_false;
    u32 k;
};

struct FilterProgram {
    u16 length;
    const Filter* filter;
};

int wait_for(long child) {
    int status = -1;
    raw_syscall(nr_wait4, child, argument(&status), 0, 0);
    return status;
}

void check_seccomp() {
    /* getppid fails with 77 only for an AUDIT_ARCH_I386 caller. */
    static const Filter filter[] = {
        {0x20, 0, 0, 4},
        {0x15, 0, 2, 0x40000003},
        {0x20, 0, 0, 0},
        {0x15, 1, 0, static_cast<u32>(nr_getppid)},
        {0x06, 0, 0, 0x7fff0000},
        {0x06, 0, 0, 0x00050000 | 77},
    };
    const long child = raw_syscall(nr_fork);
    if (child == 0) {
        const FilterProgram program{6, filter};
        raw_syscall(nr_prctl, 38, 1, 0, 0, 0);
        const long installed = raw_syscall(nr_prctl, 22, 2, argument(&program));
        const long result = raw_syscall(nr_getppid);
        raw_syscall(nr_exit, installed == 0 && result == -77 ? 0 : 1);
    }
    const int status = wait_for(child);
    check(
        "seccomp filter sees AUDIT_ARCH_I386", child > 0 && status == 0, static_cast<u32>(status));
}

/* ---- addresses above 2 GiB --------------------------------------------- */

void check_high_addresses() {
    constexpr u32 data = 0xf0000000u, code = 0xf0001000u;
    const long first = raw_syscall(nr_mmap, data, 4096, 3, 0x32, -1, 0);
    const long second = raw_syscall(nr_mmap, code, 4096, 7, 0x32, -1, 0);
    check("MAP_FIXED above 2 GiB",
        static_cast<u32>(first) == data && static_cast<u32>(second) == code,
        static_cast<u32>(first));
    if (static_cast<u32>(first) != data || static_cast<u32>(second) != code)
        return;
    *reinterpret_cast<volatile u32*>(data) = 0x11223344;
    u32 wrapped, displaced, negative;
    __asm__ volatile("movl (%1,%2), %0"
        : "=r"(wrapped)
        : "r"(0xffffffffu), "r"(data + 1u)
        : "memory");
    __asm__ volatile("movl 0x20000000(%1), %0"
        : "=r"(displaced)
        : "r"(data - 0x20000000u)
        : "memory");
    __asm__ volatile("movl -16(%1), %0" : "=r"(negative) : "r"(data + 16u) : "memory");
    check("address arithmetic wraps at 4 GiB",
        wrapped == 0x11223344 && displaced == 0x11223344 && negative == 0x11223344, wrapped);
    u32 loaded, copied = 0;
    u32 source = data, destination = reinterpret_cast<u32>(&copied), count = 1;
    __asm__ volatile("cld\n\tlodsl" : "=a"(loaded), "+S"(source) : : "memory");
    source = data;
    __asm__ volatile("rep movsl" : "+D"(destination), "+S"(source), "+c"(count) : : "memory");
    check("string instructions above 2 GiB",
        loaded == 0x11223344 && copied == 0x11223344 && source == data + 4, copied);
    u32 popped;
    __asm__ volatile("movl %%esp, %%esi\n\tmovl %1, %%esp\n\tpushl $0x55667788\n\t"
                     "popl %0\n\tmovl %%esi, %%esp"
        : "=a"(popped)
        : "d"(data + 4096u)
        : "esi", "memory");
    check("push and pop above 2 GiB",
        popped == 0x55667788 && *reinterpret_cast<volatile u32*>(data + 4092) == 0x55667788,
        popped);
    /* mov $0x1234, %eax; ret */
    const u8 bytes[] = {0xb8, 0x34, 0x12, 0, 0, 0xc3};
    for (u32 i = 0; i < sizeof(bytes); ++i)
        reinterpret_cast<volatile u8*>(code)[i] = bytes[i];
    const u32 returned = reinterpret_cast<u32 (*)()>(code)();
    check("code above 2 GiB", returned == 0x1234, returned);
    raw_syscall(nr_munmap, data, 8192);
}

/* ---- 16-bit addressing -------------------------------------------------- */

/* The segment a 16-bit address is an offset in when FS overrides. */
alignas(4096) u8 far_bytes[0x10000];

u8 pattern(u32 offset) {
    return static_cast<u8>(offset * 7 + (offset >> 8) + 1);
}

u32 low_dword(u32 offset) {
    return *reinterpret_cast<volatile u32*>(offset);
}

/* With the address-size prefix the offset is the low 16 bits of the base,
 * index and displacement, a string instruction takes SI, DI and CX alone, and
 * the upper halves of the registers stay as they were. The data is in the
 * first 64 KiB, which root may map. */
constexpr u32 high_bx = 0xaaaaf000u, high_si = 0xcccc2345u, high_di = 0xddddfff0u;

volatile u8* low_bytes() {
    volatile u8* bytes = nullptr;
    __asm__ volatile("" : "+r"(bytes));
    return bytes;
}

void check_address16_accesses() {
    u32 loaded, displaced, absolute, moffs;
    __asm__ volatile("movl (%%bx,%%si), %0" : "=r"(loaded) : "b"(high_bx), "S"(high_si) : "memory");
    check("address16: (bx,si) wraps", loaded == low_dword(0x1345), loaded);
    __asm__ volatile("movl 0x8001(%%bx,%%di), %0"
        : "=r"(displaced)
        : "b"(high_bx), "D"(high_di)
        : "memory");
    check("address16: disp16(bx,di) wraps", displaced == low_dword(0x6ff1), displaced);
    __asm__ volatile(".byte 0x67, 0x8b, 0x06, 0xdc, 0xfe" : "=a"(absolute) : : "memory");
    __asm__ volatile(".byte 0x67, 0xa1, 0xdc, 0xfe" : "=a"(moffs) : : "memory");
    check(
        "address16: disp16 and moffs16", absolute == low_dword(0xfedc) && moffs == absolute, moffs);
    const u32 stored = 0x600df00du;
    __asm__ volatile("pushl %%ebp\n\tmovl %1, %%ebp\n\tmovl %0, (%%bp,%%di)\n\tpopl %%ebp"
        :
        : "a"(stored), "d"(0xbbbb9000u), "D"(high_di)
        : "memory");
    check("address16: a store through (bp,di)", low_dword(0x8ff0) == stored, low_dword(0x8ff0));
    const u32 before = low_dword(0x2345);
    __asm__ volatile("lock; addl $1, (%%si)" : : "S"(high_si) : "memory", "cc");
    check("address16: LOCK ADD", low_dword(0x2345) == before + 1, low_dword(0x2345));
    u32 popped;
    __asm__ volatile("pushl -16(%%bx)\n\tpopl %0" : "=r"(popped) : "b"(high_bx) : "memory");
    check("address16: PUSH of memory", popped == low_dword(0xeff0), popped);
}

void check_address16_xlat() {
    u32 table = 0x20;
    __asm__ volatile(".byte 0x67, 0xd7" : "+a"(table) : "b"(0x1234ffffu) : "memory");
    check("address16: XLAT wraps", table == pattern(0x1f), table);
}

void check_address16_moves() {
    volatile u8* bytes = low_bytes();
    u32 source = 0x1234fffeu, destination = 0x56783000u, count = 0x9abc0004u;
    __asm__ volatile("cld\n\taddr16 rep movsb"
        : "+S"(source), "+D"(destination), "+c"(count)
        :
        : "memory");
    const bool moved = bytes[0x3000] == pattern(0xfffe) && bytes[0x3001] == pattern(0xffff) &&
        bytes[0x3002] == pattern(0) && bytes[0x3003] == pattern(1);
    check("address16: REP MOVSB wraps SI and counts in CX",
        moved && source == 0x12340002u && destination == 0x56783004u && count == 0x9abc0000u,
        source);
    destination = 0x5678fffcu;
    count = 0x9abc0002u;
    __asm__ volatile("cld\n\taddr16 rep stosl"
        : "+D"(destination), "+c"(count)
        : "a"(0x11223344u)
        : "memory");
    check("address16: REP STOSD wraps DI",
        low_dword(0xfffc) == 0x11223344u && low_dword(0) == 0x11223344u &&
            destination == 0x56780004u && count == 0x9abc0000u,
        destination);
    source = 0x12340000u;
    u32 byte = 0;
    __asm__ volatile("std\n\taddr16 lodsb\n\tcld" : "+S"(source), "+a"(byte) : : "memory", "cc");
    check("address16: LODSB downwards from SI 0", byte == 0x44 && source == 0x1234ffffu, source);
}

void check_address16_compares() {
    volatile u8* bytes = low_bytes();
    bytes[0x4000 + 5] = 0xee;
    for (u32 i = 0; i < 16; ++i)
        bytes[0x5000 + i] = bytes[0x4000 + i];
    bytes[0x5000 + 5] = 0;
    u32 source = 0x12344000u, destination = 0x56785000u, count = 0x9abc0010u;
    __asm__ volatile("cld\n\taddr16 repe cmpsb"
        : "+S"(source), "+D"(destination), "+c"(count)
        :
        : "memory", "cc");
    check("address16: REPE CMPSB stops at the difference",
        source == 0x12344006u && destination == 0x56785006u && count == 0x9abc000au, count);
    destination = 0x56784000u;
    count = 0x9abc0010u;
    __asm__ volatile("cld\n\taddr16 repne scasb"
        : "+D"(destination), "+c"(count)
        : "a"(0xeeu)
        : "memory", "cc");
    check("address16: REPNE SCASB finds the byte",
        destination == 0x56784006u && count == 0x9abc000au, destination);
}

/* FS with a base: the same forms, as offsets in that segment. */
void check_address16_segment() {
    volatile u8* bytes = low_bytes();
    for (u32 i = 0; i < 0x10000; ++i)
        far_bytes[i] = static_cast<u8>(~pattern(i));
    UserDescriptor descriptor{~0u, reinterpret_cast<u32>(far_bytes), 0xfffff, 0x51};
    const long set = raw_syscall(nr_set_thread_area, argument(&descriptor));
    check("address16: a segment for FS", set == 0, descriptor.entry);
    if (set != 0)
        return;
    __asm__ volatile("movw %w0, %%fs" : : "r"(descriptor.entry * 8 + 3));
    const u32 far_1345 = *reinterpret_cast<volatile u32*>(far_bytes + 0x1345);
    u32 through;
    __asm__ volatile("movl %%fs:(%%bx,%%si), %0"
        : "=r"(through)
        : "b"(high_bx), "S"(high_si)
        : "memory");
    check("address16: FS:(bx,si)", through == far_1345, through);
    u32 source = 0x1234fffeu, destination = 0x56783100u, count = 0x9abc0004u;
    __asm__ volatile("cld\n\trep movsb %%fs:(%%si), %%es:(%%di)"
        : "+S"(source), "+D"(destination), "+c"(count)
        :
        : "memory");
    const bool moved = bytes[0x3100] == far_bytes[0xfffe] && bytes[0x3101] == far_bytes[0xffff] &&
        bytes[0x3102] == far_bytes[0] && bytes[0x3103] == far_bytes[1];
    check("address16: REP MOVSB from FS",
        moved && source == 0x12340002u && destination == 0x56783104u && count == 0x9abc0000u,
        source);
    u32 table = 0x20;
    __asm__ volatile(".byte 0x64, 0x67, 0xd7" : "+a"(table) : "b"(0x1234ffffu) : "memory");
    check("address16: XLAT through FS", table == static_cast<u8>(~pattern(0x1f)), table);
}

/* Runs one group in a child, so that an instruction that faults ends that
 * group alone and is reported with its signal. The child's counts come back
 * through `shared`. */
void isolated(const char* name, void (*group)(), volatile u32* shared) {
    const long child = raw_syscall(nr_fork);
    if (child == 0) {
        default_fault_signals();
        group();
        shared[0] = checks;
        shared[1] = failures;
        raw_syscall(nr_exit, 0);
    }
    const int status = wait_for(child);
    if (child > 0 && status == 0) {
        checks = shared[0];
        failures = shared[1];
    } else {
        check(name, false, static_cast<u32>(status));
    }
}

void check_address16() {
    const long low = raw_syscall(nr_mmap, 0, 0x10000, 3, 0x32, -1, 0);
    check("address16: the first 64 KiB mapped", low == 0, static_cast<u32>(low));
    const long page = raw_syscall(nr_mmap, 0, 4096, 3, 0x21, -1, 0);
    if (low != 0 || failed(page))
        return;
    volatile u32* shared = reinterpret_cast<volatile u32*>(page);
    volatile u8* bytes = low_bytes();
    for (u32 i = 0; i < 0x10000; ++i)
        bytes[i] = pattern(i);
    isolated("address16: loads and stores ended", check_address16_accesses, shared);
    isolated("address16: XLAT ended", check_address16_xlat, shared);
    isolated("address16: MOVS, STOS and LODS ended", check_address16_moves, shared);
    isolated("address16: CMPS and SCAS ended", check_address16_compares, shared);
    isolated("address16: the FS forms ended", check_address16_segment, shared);
    raw_syscall(nr_munmap, 0, 0x10000);
    raw_syscall(nr_munmap, page, 4096);
}

/* ---- the calls that must exist ----------------------------------------- */

bool listed(const u16* list, u32 count, u32 number) {
    for (u32 i = 0; i < count; ++i)
        if (list[i] == number)
            return true;
    return false;
}

void check_missing_calls() {
    /* Calls that would block, end or move the probe. */
    static const u16 skipped[] = {0, 1, 2, 7, 26, 27, 29, 36, 60, 72, 82, 88, 101, 110, 111, 113,
        114, 119, 120, 142, 168, 173, 176, 179, 190, 252, 308, 309, 335, 344, 407};
    /* What a 32-bit program of today may rely on. futex and ipc take an
	 * operation, so they are checked by use above. rseq is not here: the UML
	 * kernel has none for either ABI. */
    static const u16 required[] = {93, 102, 140, 150, 174, 175, 180, 181, 186, 192, 194, 195, 197,
        219, 220, 221, 224, 239, 241, 242, 243, 244, 245, 258, 265, 270, 284, 295, 311, 312, 313,
        319, 322, 324, 327, 328, 329, 331, 332, 340, 347, 348, 353, 354, 355, 356, 359, 360, 361,
        362, 363, 364, 365, 366, 367, 368, 369, 370, 371, 372, 373, 375, 376, 377, 383, 403, 411,
        413, 414, 417, 425, 426, 427, 434, 435, 436, 437, 439, 441, 449};
    static u8 missing[472];
    print("i386-abi: note ENOSYS:");
    for (u32 number = 0; number < 472; ++number) {
        if (listed(skipped, sizeof(skipped) / 2, number))
            continue;
        const long child = raw_syscall(nr_fork);
        if (child == 0) {
            raw_syscall(nr_i386_alarm, 2);
            const long result = raw_syscall(number, -1, -1, -1, -1, -1, -1);
            raw_syscall(nr_exit, result == -38 ? 9 : 0);
        }
        const int status = wait_for(child);
        if ((status & 0x7f) == 0 && (status >> 8 & 0xff) == 9) {
            missing[number] = 1;
            print(" ");
            print_number(number);
        }
    }
    print("\n");
    u32 absent = 0, first_absent = 0;
    for (const u16 number : required) {
        if (missing[number] != 0 && absent++ == 0)
            first_absent = number;
    }
    check("required calls present (first missing)", absent == 0, first_absent);
}

void check_address_space() {
    u32 mebibytes = 0;
    for (u32 size = 256u << 20; size >= 1u << 20; size >>= 1) {
        for (;;) {
            /* PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE. */
            const long mapped = raw_syscall(nr_mmap, 0, static_cast<long>(size), 0, 0x4022, -1, 0);
            if (failed(mapped))
                break;
            mebibytes += size >> 20;
        }
    }
    check("address space free, MiB", mebibytes >= 3840, mebibytes);
}

} // namespace

extern "C" int probe_main(long* stack) {
    check_auxv(stack);
    check_clocks();
    install(4, reinterpret_cast<void*>(on_fault), sa_siginfo, restore_rt);
    install(8, reinterpret_cast<void*>(on_fault), sa_siginfo, restore_rt);
    install(11, reinterpret_cast<void*>(on_fault), sa_siginfo, restore_rt);
    check_frame_with_floating_point();
    check_faults();
    install(4, reinterpret_cast<void*>(old_handler), 0, restore_old);
    check_old_frame();
    /* No later check expects a fault here: one that comes ends the probe,
     * rather than resuming inside an earlier check. */
    default_fault_signals();
    check_threads();
    check_sockets();
    check_large_offsets();
    check_ipc();
    check_futex();
    check_seccomp();
    check_high_addresses();
    check_address16();
    check_missing_calls();
    check_address_space();
    print("i386-abi: checks=");
    print_number(checks);
    print(" failed=");
    print_number(failures);
    print(failures == 0 ? " verdict=ok\n" : " verdict=fail\n");
    return failures != 0;
}
