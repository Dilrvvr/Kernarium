// SPDX-License-Identifier: GPL-2.0-or-later
//
// Native oracle for the SVE cases that tools/arm64-tests/sve-native-corpus.py
// authors. It runs each case of a request file on this host's own CPU, an
// arm64 Linux machine with FEAT_SVE, and writes what the hardware did: the
// terminal event, the PC, the fault address and syndrome, the general,
// SIMD&FP and SVE registers, and the bytes of every data region.
// sve-native-corpus.py owns the file formats; its module docstring describes
// them. The host's C++ compiler builds this file (the command is below).
//
// A case runs on the calling thread, outside streaming mode (the host has no
// SME), at the vector length the host's kernel gives the process. The
// launcher loads the case's whole register state, including Z, P and FFR,
// and jumps to a prologue in the code page that sets X0, X16 and X17 and
// branches to the case's entry. The program ends when it traps; its SVC is
// replaced with BRK #7, so a completed case traps too. A signal handler on an
// alternate stack reads the registers from the signal frame (the kernel
// saves the live SVE state there when it delivers the signal, with no
// system call in between) and redirects the thread to a return stub that
// restores the oracle's own registers.
//
// What a case that faults leaves in Z, P and FFR is whatever the hardware
// left; the response holds it, and sve-native-corpus.py treats it as
// implementation behaviour rather than architecture.
//
// Build: g++ -std=c++20 -O2 -o sve_native_oracle sve_native_oracle.cpp

#include <errno.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/time.h>
#include <ucontext.h>
#include <unistd.h>

#include <asm/sigcontext.h>
#include <linux/prctl.h>

#include <array>
#include <string>
#include <vector>

__asm__(".arch_extension sve\n");

namespace {

constexpr uint32_t request_version = 1;
constexpr uint32_t request_version_blobs = 2;
constexpr uint32_t response_version = 1;
constexpr uintptr_t code_base = 0x4f000000;
constexpr size_t code_size = 0x4000;
constexpr uint32_t sentinel = 0xd42000e0;         // BRK #7, in place of SVC #0
constexpr uint32_t supervisor_call = 0xd4000001;  // SVC #0
constexpr uint32_t fill_word = 0xd4200240;        // BRK #0x12
constexpr uint32_t max_words = 0x200;
// The prologue sits behind the programs, with the three literals it loads.
constexpr uint32_t prologue_offset = 0x800;
constexpr uint32_t literal_offset = 0x820;
constexpr unsigned max_vl = 256;

enum Event : uint32_t {
    system_call = 0,
    memory_fault = 1,
    illegal_instruction = 3,
    breakpoint = 4,
    floating_point_trap = 5,
    fatal = 8,
};

constexpr uint8_t region_readable = 1;
constexpr uint8_t region_writable = 2;
constexpr uint8_t region_explicit = 0x80;
constexpr uint8_t region_blob = 0x40;

// The load bank, in the layout the launcher assembly reads.
struct Bank {
    uint64_t x[31];        // 0
    uint64_t sp;           // 248
    uint64_t nzcv;         // 256
    uint64_t fpcr;         // 264
    uint64_t fpsr;         // 272
    uint64_t prologue;     // 280
    alignas(16) uint8_t z[32][16];  // 288
    uint8_t p[16][2];      // 800
    uint8_t ffr[2];        // 832
};
static_assert(offsetof(Bank, sp) == 248 && offsetof(Bank, nzcv) == 256 &&
    offsetof(Bank, fpcr) == 264 && offsetof(Bank, fpsr) == 272 && offsetof(Bank, prologue) == 280 &&
    offsetof(Bank, z) == 288 && offsetof(Bank, p) == 800 && offsetof(Bank, ffr) == 832);

struct Context {
    uint64_t saved[22];  // x19-x30, sp, d8-d15, fpcr
};

}  // namespace

extern "C" {
void oracle_launch(Bank* bank, Context* context);
void oracle_return();
Context oracle_context;
}

#define Z_LOAD(n) "\tldr z" #n ", [x2, #" #n ", mul vl]\n"
#define P_LOAD(n) "\tldr p" #n ", [x2, #" #n ", mul vl]\n"

__asm__(".text\n"
        ".p2align 4\n"
        ".globl oracle_launch\n"
        ".type oracle_launch, %function\n"
        "oracle_launch:\n"
        "\tstp x19, x20, [x1, #0]\n\tstp x21, x22, [x1, #16]\n"
        "\tstp x23, x24, [x1, #32]\n\tstp x25, x26, [x1, #48]\n"
        "\tstp x27, x28, [x1, #64]\n\tstp x29, x30, [x1, #80]\n"
        "\tmov x2, sp\n\tstr x2, [x1, #96]\n"
        "\tstp d8, d9, [x1, #104]\n\tstp d10, d11, [x1, #120]\n"
        "\tstp d12, d13, [x1, #136]\n\tstp d14, d15, [x1, #152]\n"
        "\tmrs x2, fpcr\n\tstr x2, [x1, #168]\n"
        "\tadd x2, x0, #288\n" Z_LOAD(0) Z_LOAD(1) Z_LOAD(2) Z_LOAD(3) Z_LOAD(4) Z_LOAD(5) Z_LOAD(
            6) Z_LOAD(7) Z_LOAD(8) Z_LOAD(9) Z_LOAD(10) Z_LOAD(11) Z_LOAD(12) Z_LOAD(13) Z_LOAD(14)
            Z_LOAD(15) Z_LOAD(16) Z_LOAD(17) Z_LOAD(18) Z_LOAD(19) Z_LOAD(20) Z_LOAD(21) Z_LOAD(22)
                Z_LOAD(23) Z_LOAD(24) Z_LOAD(25) Z_LOAD(26) Z_LOAD(27) Z_LOAD(28) Z_LOAD(29) Z_LOAD(
                    30) Z_LOAD(31) "\tadd x2, x0, #800\n" P_LOAD(1) P_LOAD(2) P_LOAD(3) P_LOAD(4)
                    P_LOAD(5) P_LOAD(6) P_LOAD(7) P_LOAD(8) P_LOAD(9) P_LOAD(10) P_LOAD(11)
                        P_LOAD(12) P_LOAD(13) P_LOAD(14) P_LOAD(
                            15) "\tadd x3, x0, #832\n"
                                "\tldr p0, [x3]\n"
                                "\twrffr p0.b\n" P_LOAD(
                                    0) "\tldr x2, [x0, #264]\n\tmsr fpcr, x2\n"
                                       "\tldr x2, [x0, #272]\n\tmsr fpsr, x2\n"
                                       "\tldr x2, [x0, #256]\n\tmsr nzcv, x2\n"
                                       "\tldr x2, [x0, #248]\n\tmov sp, x2\n"
                                       "\tldp x1, x2, [x0, #8]\n\tldp x3, x4, [x0, #24]\n"
                                       "\tldp x5, x6, [x0, #40]\n\tldp x7, x8, [x0, #56]\n"
                                       "\tldp x9, x10, [x0, #72]\n\tldp x11, x12, [x0, #88]\n"
                                       "\tldp x13, x14, [x0, #104]\n\tldr x15, [x0, #120]\n"
                                       "\tldp x18, x19, [x0, #144]\n\tldp x20, x21, [x0, #160]\n"
                                       "\tldp x22, x23, [x0, #176]\n\tldp x24, x25, [x0, #192]\n"
                                       "\tldp x26, x27, [x0, #208]\n\tldp x28, x29, [x0, #224]\n"
                                       "\tldr x30, [x0, #240]\n"
                                       "\tldr x17, [x0, #280]\n"
                                       "\tbr x17\n"
                                       ".size oracle_launch, .-oracle_launch\n"
                                       ".p2align 4\n"
                                       ".globl oracle_return\n"
                                       ".type oracle_return, %function\n"
                                       "oracle_return:\n"
                                       "\tadrp x16, oracle_context\n"
                                       "\tadd x16, x16, :lo12:oracle_context\n"
                                       "\tldp x19, x20, [x16, #0]\n\tldp x21, x22, [x16, #16]\n"
                                       "\tldp x23, x24, [x16, #32]\n\tldp x25, x26, [x16, #48]\n"
                                       "\tldp x27, x28, [x16, #64]\n\tldp x29, x30, [x16, #80]\n"
                                       "\tldr x17, [x16, #96]\n\tmov sp, x17\n"
                                       "\tldp d8, d9, [x16, #104]\n\tldp d10, d11, [x16, #120]\n"
                                       "\tldp d12, d13, [x16, #136]\n\tldp d14, d15, [x16, #152]\n"
                                       "\tldr x17, [x16, #168]\n\tmsr fpcr, x17\n"
                                       "\tmsr fpsr, xzr\n"
                                       "\tret\n"
                                       ".size oracle_return, .-oracle_return\n");

namespace {

[[noreturn]] void fail(const std::string& message) {
    fprintf(stderr, "sve_native_oracle: %s\n", message.c_str());
    exit(1);
}

// Base fills, as the corpus pack defines them (tests/unit/arm64/corpus/
// README.md), so a request names only the registers a case sets.
uint64_t base_x(unsigned index) {
    return 0x5eed000000000000ULL | static_cast<uint64_t>(index) << 40 | 0x01010101ULL * (index + 1);
}

uint8_t base_v(unsigned index, unsigned byte) {
    return static_cast<uint8_t>(((16 * index + byte) * 0x9d + 0x3b) & 0xff);
}

uint8_t fill_hash(uint32_t index) {
    return static_cast<uint8_t>((index * 0x9e3779b1U) >> 24);
}

uint8_t base_p(unsigned index, unsigned byte) {
    return fill_hash(0x2000 | index << 5 | byte);
}

uint8_t region_fill(uint32_t seed, uint32_t offset) {
    return fill_hash(seed * 0x01000193U + offset);
}

struct State {
    std::array<uint64_t, 32> x{};  // X0-X30, then SP
    uint32_t nzcv = 0;
    uint32_t fpcr = 0;
    uint32_t fpsr = 0;
    std::array<std::array<uint8_t, 16>, 32> z{};
    std::array<std::array<uint8_t, 2>, 16> p{};
    std::array<uint8_t, 2> ffr{};
};

State base_state() {
    State state;
    for (unsigned i = 0; i < 31; ++i)
        state.x[i] = base_x(i);
    state.x[31] = base_x(31);
    for (unsigned i = 0; i < 32; ++i)
        for (unsigned b = 0; b < 16; ++b)
            state.z[i][b] = base_v(i, b);
    for (unsigned i = 0; i < 16; ++i)
        for (unsigned b = 0; b < 2; ++b)
            state.p[i][b] = base_p(i, b);
    state.ffr = {static_cast<uint8_t>(fill_hash(0x3000)), static_cast<uint8_t>(fill_hash(0x3001))};
    return state;
}

struct Reader {
    const std::vector<uint8_t>& data;
    size_t offset = 0;
    const uint8_t* take(size_t size) {
        if (offset + size > data.size())
            fail("truncated request");
        const uint8_t* at = data.data() + offset;
        offset += size;
        return at;
    }
    template <typename T> T get() {
        T value;
        memcpy(&value, take(sizeof value), sizeof value);
        return value;
    }
};

struct Region {
    uint64_t address;
    uint32_t size;
    uint8_t flags;
    std::vector<uint8_t> initial;
};

struct Case {
    std::vector<uint32_t> words;
    uint32_t entry;
    State state;
    std::vector<Region> regions;
};

void read_state(Reader& in, State& state) {
    const uint32_t xmask = in.get<uint32_t>();
    for (unsigned i = 0; i < 32; ++i)
        if (xmask >> i & 1)
            state.x[i] = in.get<uint64_t>();
    state.nzcv = in.get<uint32_t>();
    state.fpcr = in.get<uint32_t>();
    state.fpsr = in.get<uint32_t>();
    const uint32_t zmask = in.get<uint32_t>();
    for (unsigned i = 0; i < 32; ++i)
        if (zmask >> i & 1)
            memcpy(state.z[i].data(), in.take(16), 16);
    const uint16_t pmask = in.get<uint16_t>();
    for (unsigned i = 0; i < 16; ++i)
        if (pmask >> i & 1)
            memcpy(state.p[i].data(), in.take(2), 2);
    if (in.get<uint8_t>())
        memcpy(state.ffr.data(), in.take(2), 2);
}

void write_state(std::vector<uint8_t>& out, const State& initial, const State& final_state) {
    auto put = [&](const void* data, size_t size) {
        const uint8_t* bytes = static_cast<const uint8_t*>(data);
        out.insert(out.end(), bytes, bytes + size);
    };
    uint32_t xmask = 0;
    for (unsigned i = 0; i < 32; ++i)
        if (initial.x[i] != final_state.x[i])
            xmask |= 1u << i;
    put(&xmask, 4);
    for (unsigned i = 0; i < 32; ++i)
        if (xmask >> i & 1)
            put(&final_state.x[i], 8);
    put(&final_state.nzcv, 4);
    put(&final_state.fpcr, 4);
    put(&final_state.fpsr, 4);
    uint32_t zmask = 0;
    for (unsigned i = 0; i < 32; ++i)
        if (initial.z[i] != final_state.z[i])
            zmask |= 1u << i;
    put(&zmask, 4);
    for (unsigned i = 0; i < 32; ++i)
        if (zmask >> i & 1)
            put(final_state.z[i].data(), 16);
    uint16_t pmask = 0;
    for (unsigned i = 0; i < 16; ++i)
        if (initial.p[i] != final_state.p[i])
            pmask |= 1u << i;
    put(&pmask, 2);
    for (unsigned i = 0; i < 16; ++i)
        if (pmask >> i & 1)
            put(final_state.p[i].data(), 2);
    const uint8_t ffr_changed = initial.ffr != final_state.ffr;
    put(&ffr_changed, 1);
    if (ffr_changed)
        put(final_state.ffr.data(), 2);
}

// ----------------------------------------------------------------- running

struct Outcome {
    uint32_t event = fatal;
    uint32_t signo = 0;
    uint32_t si_code = 0;
    uint64_t pc = 0;
    uint64_t fault_address = 0;
    uint64_t esr = 0;
    bool sve_registers = false;
    State state;
};

Outcome g_outcome;
volatile sig_atomic_t g_running;

void capture(ucontext_t* uc, Outcome& outcome) {
    mcontext_t& mc = uc->uc_mcontext;
    for (unsigned i = 0; i < 31; ++i)
        outcome.state.x[i] = mc.regs[i];
    outcome.state.x[31] = mc.sp;
    outcome.state.nzcv = static_cast<uint32_t>(mc.pstate) & 0xf0000000u;
    outcome.pc = mc.pc;
    uint8_t* cursor = reinterpret_cast<uint8_t*>(mc.__reserved);
    for (unsigned guard = 0; guard < 16; ++guard) {
        const _aarch64_ctx* head = reinterpret_cast<const _aarch64_ctx*>(cursor);
        if (head->magic == 0 || head->size < sizeof(_aarch64_ctx))
            break;
        if (head->magic == FPSIMD_MAGIC) {
            const fpsimd_context* fp = reinterpret_cast<const fpsimd_context*>(cursor);
            outcome.state.fpsr = fp->fpsr;
            outcome.state.fpcr = fp->fpcr;
            for (unsigned i = 0; i < 32; ++i)
                memcpy(outcome.state.z[i].data(), &fp->vregs[i], 16);
        } else if (head->magic == ESR_MAGIC) {
            outcome.esr = reinterpret_cast<const esr_context*>(cursor)->esr;
        } else if (head->magic == SVE_MAGIC) {
            const sve_context* sve = reinterpret_cast<const sve_context*>(cursor);
            if (head->size > sizeof(sve_context) && sve->vl == 16) {
                outcome.sve_registers = true;
                const unsigned vq = 1;
                for (unsigned i = 0; i < 32; ++i)
                    memcpy(outcome.state.z[i].data(), cursor + SVE_SIG_ZREG_OFFSET(vq, i), 16);
                for (unsigned i = 0; i < 16; ++i)
                    memcpy(outcome.state.p[i].data(), cursor + SVE_SIG_PREG_OFFSET(vq, i), 2);
                memcpy(outcome.state.ffr.data(), cursor + SVE_SIG_FFR_OFFSET(vq), 2);
            }
        }
        cursor += head->size;
    }
}

void on_signal(int signo, siginfo_t* info, void* context) {
    if (!g_running)
        _exit(97);
    g_running = 0;
    ucontext_t* uc = static_cast<ucontext_t*>(context);
    Outcome& outcome = g_outcome;
    outcome = Outcome{};
    outcome.signo = static_cast<uint32_t>(signo);
    outcome.si_code = static_cast<uint32_t>(info->si_code);
    // A register state that holds no SVE registers (a system call in the
    // case discarded them) leaves P and FFR zero.
    capture(uc, outcome);
    // The kernel leaves the syndrome of the last memory fault in the signal
    // frame of a trap that does not set one (a BRK, an undefined instruction):
    // only the two fault signals carry a syndrome of their own.
    if (signo != SIGSEGV && signo != SIGBUS)
        outcome.esr = 0;
    if (!outcome.sve_registers) {
        for (auto& p : outcome.state.p)
            p = {0, 0};
        outcome.state.ffr = {0, 0};
    }
    switch (signo) {
    case SIGTRAP: {
        // BRK #7 stands for the case's SVC; any other BRK is a breakpoint.
        uint32_t word = 0;
        if (outcome.pc >= code_base && outcome.pc < code_base + code_size)
            word = *reinterpret_cast<const uint32_t*>(outcome.pc);
        outcome.event = word == sentinel ? system_call : breakpoint;
        break;
    }
    case SIGILL:
        outcome.event = illegal_instruction;
        break;
    case SIGSEGV:
    case SIGBUS:
        outcome.event = memory_fault;
        outcome.fault_address = reinterpret_cast<uint64_t>(info->si_addr);
        break;
    case SIGFPE:
        outcome.event = floating_point_trap;
        break;
    default:
        outcome.event = fatal;
        break;
    }
    uc->uc_mcontext.pc = reinterpret_cast<uint64_t>(&oracle_return);
}

void install_handlers() {
    static uint8_t stack[1 << 18];
    stack_t alt{};
    alt.ss_sp = stack;
    alt.ss_size = sizeof stack;
    if (sigaltstack(&alt, nullptr) != 0)
        fail("sigaltstack");
    struct sigaction action;
    memset(&action, 0, sizeof action);
    action.sa_sigaction = on_signal;
    action.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigfillset(&action.sa_mask);
    for (int signo : {SIGTRAP, SIGILL, SIGSEGV, SIGBUS, SIGFPE, SIGALRM})
        if (sigaction(signo, &action, nullptr) != 0)
            fail("sigaction");
}

uint8_t* g_code;

void write_program(const Case& c) {
    uint32_t* code = reinterpret_cast<uint32_t*>(g_code);
    for (uint32_t i = 0; i < max_words; ++i)
        code[i] = fill_word;
    for (size_t i = 0; i < c.words.size(); ++i)
        code[i] = c.words[i] == supervisor_call ? sentinel : c.words[i];
    // The prologue: X0, X16 and X17 from the literals, then the entry.
    const uint32_t at = prologue_offset / 4;
    code[at + 0] = 0x58000000 | ((((literal_offset - prologue_offset) / 4)) << 5) | 0;
    code[at + 1] = 0x58000000 | ((((literal_offset + 8 - (prologue_offset + 4)) / 4)) << 5) | 16;
    code[at + 2] = 0x58000000 | ((((literal_offset + 16 - (prologue_offset + 8)) / 4)) << 5) | 17;
    const int64_t distance = (static_cast<int64_t>(c.entry) * 4 - (prologue_offset + 12)) / 4;
    code[at + 3] = 0x14000000 | (static_cast<uint32_t>(distance) & 0x03ffffff);
}

void write_literals(const State& state) {
    uint64_t* literals = reinterpret_cast<uint64_t*>(g_code + literal_offset);
    literals[0] = state.x[0];
    literals[1] = state.x[16];
    literals[2] = state.x[17];
}

void fill_bank(Bank& bank, const State& state) {
    memset(&bank, 0, sizeof bank);
    for (unsigned i = 0; i < 31; ++i)
        bank.x[i] = state.x[i];
    bank.sp = state.x[31];
    bank.nzcv = state.nzcv;
    bank.fpcr = state.fpcr;
    bank.fpsr = state.fpsr;
    bank.prologue = code_base + prologue_offset;
    for (unsigned i = 0; i < 32; ++i)
        memcpy(bank.z[i], state.z[i].data(), 16);
    for (unsigned i = 0; i < 16; ++i)
        memcpy(bank.p[i], state.p[i].data(), 2);
    memcpy(bank.ffr, state.ffr.data(), 2);
}

struct Mapped {
    uint64_t address;
    size_t size;
};

constexpr size_t page_size = 4096;

std::vector<uint8_t> run_case(const Case& c) {
    // The data regions: filled, then given the protection the case asks for.
    std::vector<Mapped> mapped;
    for (const Region& region : c.regions) {
        const size_t size = (region.size + page_size - 1) & ~(page_size - 1);
        void* at = mmap(reinterpret_cast<void*>(region.address), size, PROT_READ | PROT_WRITE,
            MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
        if (at == MAP_FAILED)
            fail("mmap of a data region");
        memcpy(at, region.initial.data(), region.size);
        int prot = PROT_NONE;
        if (region.flags & region_writable)
            prot = PROT_READ | PROT_WRITE;
        else if (region.flags & region_readable)
            prot = PROT_READ;
        if (mprotect(at, size, prot) != 0)
            fail("mprotect of a data region");
        mapped.push_back({region.address, size});
    }
    write_program(c);
    write_literals(c.state);
    __builtin___clear_cache(
        reinterpret_cast<char*>(g_code), reinterpret_cast<char*>(g_code + code_size));
    static Bank bank;
    fill_bank(bank, c.state);
    itimerval timer{};
    timer.it_value.tv_sec = 2;
    setitimer(ITIMER_REAL, &timer, nullptr);
    g_running = 1;
    oracle_launch(&bank, &oracle_context);
    itimerval stop{};
    setitimer(ITIMER_REAL, &stop, nullptr);
    Outcome& outcome = g_outcome;

    std::vector<uint8_t> out;
    auto put = [&](const void* data, size_t size) {
        const uint8_t* bytes = static_cast<const uint8_t*>(data);
        out.insert(out.end(), bytes, bytes + size);
    };
    const uint32_t pc_offset = outcome.pc >= code_base && outcome.pc < code_base + code_size
        ? static_cast<uint32_t>(outcome.pc - code_base)
        : 0xffffffffu;
    put(&outcome.event, 4);
    put(&pc_offset, 4);
    put(&outcome.fault_address, 8);
    const uint32_t esr = static_cast<uint32_t>(outcome.esr);
    put(&esr, 4);
    put(&outcome.signo, 4);
    put(&outcome.si_code, 4);
    const uint8_t sve = outcome.sve_registers;
    put(&sve, 1);
    write_state(out, c.state, outcome.state);
    for (size_t i = 0; i < c.regions.size(); ++i) {
        const Region& region = c.regions[i];
        mprotect(
            reinterpret_cast<void*>(mapped[i].address), mapped[i].size, PROT_READ | PROT_WRITE);
        const uint8_t* now = reinterpret_cast<const uint8_t*>(mapped[i].address);
        std::vector<std::pair<uint32_t, uint32_t>> runs;
        for (uint32_t offset = 0; offset < region.size;) {
            if (now[offset] == region.initial[offset]) {
                ++offset;
                continue;
            }
            uint32_t end = offset;
            while (end < region.size && now[end] != region.initial[end])
                ++end;
            runs.push_back({offset, end - offset});
            offset = end;
        }
        const uint32_t count = static_cast<uint32_t>(runs.size());
        put(&count, 4);
        for (const auto& run : runs) {
            put(&run.first, 4);
            put(&run.second, 4);
            put(now + run.first, run.second);
        }
        munmap(reinterpret_cast<void*>(mapped[i].address), mapped[i].size);
    }
    return out;
}

std::vector<uint8_t> read_file(const char* path) {
    FILE* file = fopen(path, "rb");
    if (!file)
        fail(std::string("cannot open ") + path);
    std::vector<uint8_t> data;
    uint8_t buffer[65536];
    size_t count;
    while ((count = fread(buffer, 1, sizeof buffer, file)) > 0)
        data.insert(data.end(), buffer, buffer + count);
    fclose(file);
    return data;
}

std::string read_text(const char* path) {
    FILE* file = fopen(path, "r");
    if (!file)
        return "";
    char buffer[256];
    std::string text;
    if (fgets(buffer, sizeof buffer, file))
        text = buffer;
    fclose(file);
    while (!text.empty() && (text.back() == '\n' || text.back() == ' '))
        text.pop_back();
    return text;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc != 3)
        fail("usage: sve_native_oracle REQUEST RESPONSE");
    const long vl = prctl(PR_SVE_GET_VL);
    if (vl < 0)
        fail("the host has no SVE");
    const unsigned vector_length = static_cast<unsigned>(vl & PR_SVE_VL_LEN_MASK);
    if (vector_length != 16)
        fail("the oracle runs at a vector length of 16 bytes only; set "
             "the default vector length or run it on a 128-bit host");
    if (prctl(PR_SVE_SET_VL, 16) < 0)
        fail("cannot set the vector length");
    const std::vector<uint8_t> request = read_file(argv[1]);
    Reader in{request};
    if (memcmp(in.take(8), "UMLSVEQ\0", 8) != 0)
        fail("not a request");
    const uint32_t kind = in.get<uint32_t>();
    if (kind != request_version && kind != request_version_blobs)
        fail("unsupported request version");
    if (in.get<uint32_t>() != vector_length)
        fail("the request is for another vector length");
    const uint32_t count = in.get<uint32_t>();
    std::vector<std::pair<const uint8_t*, uint32_t>> blobs;
    if (kind == request_version_blobs) {
        const uint32_t blob_count = in.get<uint32_t>();
        for (uint32_t i = 0; i < blob_count; ++i) {
            const uint32_t size = in.get<uint32_t>();
            blobs.push_back({in.take(size), size});
        }
    }

    g_code = static_cast<uint8_t*>(
        mmap(reinterpret_cast<void*>(code_base), code_size, PROT_READ | PROT_WRITE | PROT_EXEC,
            MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0));
    if (g_code != reinterpret_cast<uint8_t*>(code_base))
        fail("cannot map the code page");
    install_handlers();

    std::vector<uint8_t> response;
    auto put = [&](const void* data, size_t size) {
        const uint8_t* bytes = static_cast<const uint8_t*>(data);
        response.insert(response.end(), bytes, bytes + size);
    };
    put("UMLSVER\0", 8);
    const uint32_t version = response_version;
    put(&version, 4);
    put(&vector_length, 4);
    const uint64_t hwcap = getauxval(AT_HWCAP);
    const uint64_t hwcap2 = getauxval(AT_HWCAP2);
    put(&hwcap, 8);
    put(&hwcap2, 8);
    const uint64_t midr = strtoull(read_text("/sys/devices/system/cpu/cpu0/regs/"
                                             "identification/midr_el1")
                                       .c_str(),
        nullptr, 16);
    put(&midr, 8);
    put(&count, 4);

    const State base = base_state();
    for (uint32_t index = 0; index < count; ++index) {
        Case c;
        c.state = base;
        const uint32_t word_count = in.get<uint32_t>();
        c.entry = in.get<uint32_t>();
        if (word_count > max_words)
            fail("a program is too long");
        for (uint32_t i = 0; i < word_count; ++i)
            c.words.push_back(in.get<uint32_t>());
        read_state(in, c.state);
        const uint8_t region_count = in.get<uint8_t>();
        for (uint8_t r = 0; r < region_count; ++r) {
            Region region;
            region.address = in.get<uint64_t>();
            region.size = in.get<uint32_t>();
            region.flags = in.get<uint8_t>();
            region.initial.resize(region.size);
            if (region.flags & region_blob) {
                const uint32_t blob = in.get<uint32_t>();
                if (blob >= blobs.size() || blobs[blob].second != region.size)
                    fail("a region names a blob of another size");
                memcpy(region.initial.data(), blobs[blob].first, region.size);
                region.flags &= ~region_blob;
            } else if (region.flags & region_explicit) {
                memcpy(region.initial.data(), in.take(region.size), region.size);
                region.flags &= ~region_explicit;
            } else {
                const uint32_t seed = in.get<uint32_t>();
                for (uint32_t i = 0; i < region.size; ++i)
                    region.initial[i] = region_fill(seed, i);
            }
            c.regions.push_back(std::move(region));
        }
        const std::vector<uint8_t> result = run_case(c);
        put(result.data(), result.size());
    }
    FILE* file = fopen(argv[2], "wb");
    if (!file || fwrite(response.data(), 1, response.size(), file) != response.size() ||
        fclose(file) != 0)
        fail("cannot write the response");
    return 0;
}
