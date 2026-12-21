// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * A guest program that runs an I8MM word of a rewritten library on a host
 * without that extension: the word is the guest's illegal instruction, for
 * the thread that reached it alone.
 *
 * It is built like aot_guest_probe.cpp (Android arm64, the image's own
 * libc.so, no headers, no runtime of its own) and loaded into a stock
 * process: AOT_ILLEGAL_CASE=<case> AOT_ILLEGAL_OFFSET=<hex> LD_PRELOAD=<this
 * library> toybox true. The offset is the library offset of a native I8MM
 * word of libvpx.so, taken from the AOT artifact's manifest. The program
 * maps the library's executable segment read-only (the image's file system
 * is read-only, so the mapping is immutable and the component binds it),
 * seeds x0-x7 and v0-v7 and jumps to the word. The case names what happens
 * then:
 *
 *   caught   a SIGILL handler reports the signal, its code, the fault
 *            address, the program counter and whether the registers still
 *            hold the seeds, and leaves with siglongjmp.
 *   child    a forked child with the default SIGILL disposition jumps to
 *            the word; the parent reports how the child ended.
 *   die      the process keeps the crash reporter's handler and jumps to
 *            the word: it ends of SIGILL and the crash reporter logs it.
 *
 * Every line is a function of the guest's behaviour alone.
 */
#include <stddef.h>
#include <stdint.h>

extern "C" {
struct SigInfo {
    int signo;
    int err;
    int code;
    int pad;
    uint64_t addr;
};
// Bionic's LP64 struct sigaction.
struct SigAction {
    int flags;
    void (*handler)(int, SigInfo*, void*);
    uint64_t mask;
    void (*restorer)(void);
};
int sigaction(int, const SigAction*, SigAction*);
int sigsetjmp(long*, int) __attribute__((returns_twice));
void siglongjmp(long*, int) __attribute__((noreturn));
void* mmap(void*, size_t, int, int, int, long);
int open(const char*, int, ...);
long read(int, void*, size_t);
int dprintf(int, const char*, ...);
char* getenv(const char*);
int fork();
int waitpid(int, int*, int);
void _exit(int) __attribute__((noreturn));
}

namespace {

constexpr const char kLibrary[] = "/apex/com.android.media.swcodec/lib64/libvpx.so";
constexpr uint64_t kPage = 4096;
constexpr int kSigIll = 4;
constexpr uint32_t kFpsimdMagic = 0x46508001;
// The kernel's arm64 ucontext: flags, link, stack (24), signal mask, padding
// to 1024 bits, then the machine context (fault address, x0-x30, sp, pc,
// pstate) and, 16-byte aligned, the records that follow it.
constexpr size_t kContext = 176;
constexpr size_t kPc = kContext + 8 * 33;
constexpr size_t kRegs = kContext + 8;
constexpr size_t kRecords = 464;
constexpr size_t kVectors = kRecords + 16;

// Seeds: x0-x7 are eight words, v0-v7 are the next eight quadwords.
alignas(16) uint64_t seeds[8 + 16];
long jump[64];
uint64_t bias;
uint64_t target;

uint64_t parse_hex(const char* text) {
    uint64_t value = 0;
    if (text[0] == '0' && (text[1] == 'x' || text[1] == 'X')) {
        text += 2;
    }
    for (; *text != 0; ++text) {
        const char c = *text;
        const unsigned digit = c >= 'a' ? static_cast<unsigned>(c - 'a') + 10U
            : c >= 'A'                  ? static_cast<unsigned>(c - 'A') + 10U
                                        : static_cast<unsigned>(c - '0');
        value = (value << 4) | digit;
    }
    return value;
}

// Maps the executable segment of the library and returns the address of the
// library offset `offset` in it, or 0.
uint64_t map_library(uint64_t offset) {
    const int fd = open(kLibrary, 0);
    if (fd < 0) {
        return 0;
    }
    alignas(8) uint8_t header[4096];
    if (read(fd, header, sizeof(header)) < 64) {
        return 0;
    }
    const uint64_t phoff = *reinterpret_cast<uint64_t*>(header + 0x20);
    const unsigned phentsize = *reinterpret_cast<uint16_t*>(header + 0x36);
    const unsigned phnum = *reinterpret_cast<uint16_t*>(header + 0x38);
    for (unsigned i = 0; i < phnum && phoff + (i + 1) * phentsize <= sizeof(header); ++i) {
        const uint8_t* entry = header + phoff + i * phentsize;
        const uint32_t type = *reinterpret_cast<const uint32_t*>(entry);
        const uint32_t flags = *reinterpret_cast<const uint32_t*>(entry + 4);
        const uint64_t file_offset = *reinterpret_cast<const uint64_t*>(entry + 8);
        const uint64_t vaddr = *reinterpret_cast<const uint64_t*>(entry + 16);
        const uint64_t filesz = *reinterpret_cast<const uint64_t*>(entry + 32);
        if (type != 1 || (flags & 1) == 0 || offset < vaddr || offset >= vaddr + filesz) {
            continue;
        }
        const uint64_t length = ((file_offset & (kPage - 1)) + filesz + kPage - 1) & ~(kPage - 1);
        // PROT_READ | PROT_EXEC, MAP_PRIVATE
        void* base = mmap(nullptr, length, 5, 2, fd, static_cast<long>(file_offset & ~(kPage - 1)));
        if (base == reinterpret_cast<void*>(-1)) {
            return 0;
        }
        bias = reinterpret_cast<uint64_t>(base) + (file_offset & (kPage - 1)) - vaddr;
        return bias + offset;
    }
    return 0;
}

void on_illegal(int signo, SigInfo* info, void* context) {
    auto* bytes = static_cast<uint8_t*>(context);
    const auto* regs = reinterpret_cast<const uint64_t*>(bytes + kRegs);
    const uint64_t pc = *reinterpret_cast<const uint64_t*>(bytes + kPc);
    bool same = *reinterpret_cast<const uint32_t*>(bytes + kRecords) == kFpsimdMagic;
    for (unsigned i = 0; i < 8; ++i) {
        const auto* vector = reinterpret_cast<const uint64_t*>(bytes + kVectors + 16 * i);
        same = same && regs[i] == seeds[i] && vector[0] == seeds[8 + 2 * i] &&
            vector[1] == seeds[9 + 2 * i];
    }
    dprintf(1, "caught signo=%d code=%d addr=libvpx+%#llx pc=libvpx+%#llx regs_ok=%d\n", signo,
        info->code, static_cast<unsigned long long>(info->addr - bias),
        static_cast<unsigned long long>(pc - bias), same ? 1 : 0);
    siglongjmp(jump, 1);
}

// Loads the seeds into x0-x7 and v0-v7 and branches to the word; the word
// is illegal on the host, so it does not come back.
[[noreturn]] void jump_to_word() {
    register uint64_t destination asm("x16") = target;
    register const uint64_t* source asm("x17") = seeds;
    asm volatile("ldp x0, x1, [x17]\n"
                 "ldp x2, x3, [x17, #16]\n"
                 "ldp x4, x5, [x17, #32]\n"
                 "ldp x6, x7, [x17, #48]\n"
                 "ldp q0, q1, [x17, #64]\n"
                 "ldp q2, q3, [x17, #96]\n"
                 "ldp q4, q5, [x17, #128]\n"
                 "ldp q6, q7, [x17, #160]\n"
                 "br x16\n"
        :
        : "r"(destination), "r"(source)
        : "memory");
    __builtin_unreachable();
}

__attribute__((constructor)) void run() {
    const char* which = getenv("AOT_ILLEGAL_CASE");
    const char* offset = getenv("AOT_ILLEGAL_OFFSET");
    if (which == nullptr || offset == nullptr) {
        return;
    }
    for (unsigned i = 0; i < 8 + 16; ++i) {
        seeds[i] = 0x1111111111111111ULL * (i % 15 + 1) + i;
    }
    target = map_library(parse_hex(offset));
    if (target == 0) {
        dprintf(1, "FAIL the library cannot be mapped at %s\n", offset);
        _exit(0);
    }
    const char first = which[0];
    if (first == 'c' && which[1] == 'a') {
        SigAction action{};
        action.handler = on_illegal;
        action.flags = 4;  // SA_SIGINFO
        sigaction(kSigIll, &action, nullptr);
        if (sigsetjmp(jump, 1) == 0) {
            jump_to_word();
        }
        dprintf(1, "left by signal\n");
    } else if (first == 'c') {
        const int child = fork();
        if (child == 0) {
            SigAction action{};  // SIG_DFL
            sigaction(kSigIll, &action, nullptr);
            jump_to_word();
        }
        int status = 0;
        waitpid(child, &status, 0);
        dprintf(1, "child_status=%d sig=%d\n", status, status & 0x7f);
    } else if (first == 'd') {
        dprintf(1, "about to run the word\n");
        jump_to_word();
    } else {
        dprintf(1, "FAIL unknown case %s\n", which);
    }
    _exit(0);
}

}  // namespace
