// SPDX-License-Identifier: GPL-2.0-or-later
//
// Snapshot of what an arm64 Linux process can see of its CPU, as JSON on
// standard output: the identification registers EL0 can read (Linux emulates
// them, sanitized), the auxiliary vector's hardware capabilities, the
// writable bits of FPCR and FPSR, the vector-length controls and how they
// pass through fork and exec, the signal frame an SVE process receives and
// what a return from a signal does with an edited frame, and the ptrace
// register sets with the requests the kernel refuses.
//
// The host's own C++ compiler builds it and the output runs twice in a private
// directory on the host; tests/unit/arm64/native_oracle/README.md owns the
// data it produced and what reads it. Values that change between runs (the
// thread pointer, the counters, the flags, random data) are listed as readable
// without a value, so two runs of one host print the same text.
//
// Build: g++ -std=c++20 -O1 -o linux_cpu_snapshot linux_cpu_snapshot.cpp
// The program starts itself with --report-vl to read the vector length an
// exec leaves.

#include <elf.h>
#include <errno.h>
#include <linux/prctl.h>
#include <signal.h>
#include <setjmp.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/ptrace.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/user.h>
#include <sys/wait.h>
#include <ucontext.h>
#include <unistd.h>

#include <asm/hwcap.h>
#include <asm/ptrace.h>
#include <asm/sigcontext.h>

#include <algorithm>
#include <functional>
#include <string>
#include <vector>

#ifndef NT_ARM_SVE
#define NT_ARM_SVE 0x405
#endif
#ifndef NT_ARM_PAC_MASK
#define NT_ARM_PAC_MASK 0x406
#define NT_ARM_PACA_KEYS 0x407
#define NT_ARM_PACG_KEYS 0x408
#define NT_ARM_TAGGED_ADDR_CTRL 0x409
#define NT_ARM_PAC_ENABLED_KEYS 0x40a
#endif
#ifndef NT_ARM_SSVE
#define NT_ARM_SSVE 0x40b
#define NT_ARM_ZA 0x40c
#define NT_ARM_ZT 0x40d
#endif
#ifndef NT_ARM_FPMR
#define NT_ARM_FPMR 0x40e
#endif
#ifndef PR_SME_SET_VL
#define PR_SME_SET_VL 63
#define PR_SME_GET_VL 64
#endif
#ifndef PR_PAC_GET_ENABLED_KEYS
#define PR_PAC_GET_ENABLED_KEYS 61
#endif
#ifndef AT_HWCAP3
#define AT_HWCAP3 29
#define AT_HWCAP4 30
#endif
#ifndef AT_MINSIGSTKSZ
#define AT_MINSIGSTKSZ 51
#endif

// The SVE registers, set and stored with explicit assembler directives so the
// rest of the file builds for the base architecture.
__asm__(".arch_extension sve\n");

namespace {

// ---------------------------------------------------------------- output

std::string out;

void put(const std::string& text) {
    out += text;
}

std::string hex(uint64_t value, int digits = 0) {
    char buffer[40];
    if (digits)
        snprintf(buffer, sizeof buffer, "\"0x%0*llx\"", digits, (unsigned long long)value);
    else
        snprintf(buffer, sizeof buffer, "\"0x%llx\"", (unsigned long long)value);
    return buffer;
}

std::string quote(const std::string& text) {
    std::string result = "\"";
    for (char c : text) {
        if (c == '"' || c == '\\') {
            result += '\\';
            result += c;
        } else if (c == '\n') {
            result += "\\n";
        } else if (c == '\t') {
            result += "\\t";
        } else if (static_cast<unsigned char>(c) < 0x20) {
            char buffer[8];
            snprintf(buffer, sizeof buffer, "\\u%04x", c);
            result += buffer;
        } else {
            result += c;
        }
    }
    return result + "\"";
}

std::string bytes_hex(const uint8_t* data, size_t size) {
    static const char digits[] = "0123456789abcdef";
    std::string result = "\"";
    for (size_t i = 0; i < size; ++i) {
        result += digits[data[i] >> 4];
        result += digits[data[i] & 15];
    }
    return result + "\"";
}

std::string number(long long value) {
    return std::to_string(value);
}

// ------------------------------------------------------------ system registers

sigjmp_buf jump;
volatile sig_atomic_t guarded;

void on_sigill(int) {
    if (guarded)
        siglongjmp(jump, 1);
    _exit(70);
}

uint8_t* code_page;

// Runs `word`, which must leave its result in X0, and stores it in `value`.
// False if the instruction raises SIGILL.
bool run_read(uint32_t word, uint64_t& value) {
    uint32_t* code = reinterpret_cast<uint32_t*>(code_page);
    code[0] = word;
    code[1] = 0xd65f03c0;  // RET
    __builtin___clear_cache(reinterpret_cast<char*>(code), reinterpret_cast<char*>(code + 2));
    guarded = 1;
    if (sigsetjmp(jump, 1) == 0) {
        value = reinterpret_cast<uint64_t (*)()>(code)();
        guarded = 0;
        return true;
    }
    guarded = 0;
    return false;
}

uint32_t mrs(unsigned op1, unsigned crn, unsigned crm, unsigned op2) {
    return 0xd5380000u | op1 << 16 | crn << 12 | crm << 8 | op2 << 5;
}

// The registers whose value changes from run to run or from thread to thread.
bool volatile_register(unsigned op1, unsigned crn, unsigned crm, unsigned op2) {
    const unsigned key = op1 << 12 | crn << 8 | crm << 4 | op2;
    switch (key) {
    case 3 << 12 | 13 << 8 | 0 << 4 | 2:  // TPIDR_EL0
    case 3 << 12 | 13 << 8 | 0 << 4 | 3:  // TPIDRRO_EL0
    case 3 << 12 | 14 << 8 | 0 << 4 | 1:  // CNTPCT_EL0
    case 3 << 12 | 14 << 8 | 0 << 4 | 2:  // CNTVCT_EL0
    case 3 << 12 | 14 << 8 | 0 << 4 | 5:  // CNTPCTSS_EL0
    case 3 << 12 | 14 << 8 | 0 << 4 | 6:  // CNTVCTSS_EL0
    case 3 << 12 | 4 << 8 | 2 << 4 | 0:   // NZCV
    case 3 << 12 | 2 << 8 | 4 << 4 | 0:   // RNDR
    case 3 << 12 | 2 << 8 | 4 << 4 | 1:   // RNDRRS
        return true;
    }
    return false;
}

void system_registers() {
    put("  \"system_registers\": {\n");
    put("    \"note\": \"op0 = 3; every register an EL0 MRS reads without SIGILL; "
        "a register with no value changes between runs\",\n");
    put("    \"readable\": [\n");
    bool first = true;
    for (unsigned op1 = 0; op1 < 8; ++op1)
        for (unsigned crn = 0; crn < 16; ++crn)
            for (unsigned crm = 0; crm < 16; ++crm)
                for (unsigned op2 = 0; op2 < 8; ++op2) {
                    uint64_t value = 0;
                    if (!run_read(mrs(op1, crn, crm, op2), value))
                        continue;
                    char name[40];
                    snprintf(name, sizeof name, "S3_%u_C%u_C%u_%u", op1, crn, crm, op2);
                    if (!first)
                        put(",\n");
                    first = false;
                    put(std::string("      {\"name\": \"") + name + "\"");
                    if (volatile_register(op1, crn, crm, op2))
                        put(", \"value\": null}");
                    else
                        put(", \"value\": " + hex(value, 16) + "}");
                }
    put("\n    ]\n  },\n");
}

// ---------------------------------------------------------------- FP control

uint64_t read_fpcr() {
    uint64_t value;
    __asm__ volatile("mrs %0, fpcr" : "=r"(value));
    return value;
}
void write_fpcr(uint64_t value) {
    __asm__ volatile("msr fpcr, %0" : : "r"(value));
}
uint64_t read_fpsr() {
    uint64_t value;
    __asm__ volatile("mrs %0, fpsr" : "=r"(value));
    return value;
}
void write_fpsr(uint64_t value) {
    __asm__ volatile("msr fpsr, %0" : : "r"(value));
}

void fp_control() {
    const uint64_t fpcr0 = read_fpcr();
    const uint64_t fpsr0 = read_fpsr();
    write_fpcr(~0ull);
    const uint64_t fpcr_ones = read_fpcr();
    write_fpcr(0);
    const uint64_t fpcr_zero = read_fpcr();
    write_fpsr(~0ull);
    const uint64_t fpsr_ones = read_fpsr();
    write_fpsr(0);
    const uint64_t fpsr_zero = read_fpsr();
    // Each FPCR bit alone, which says whether it is writable and holds.
    uint64_t sticking = 0;
    for (unsigned bit = 0; bit < 64; ++bit) {
        write_fpcr(1ull << bit);
        if (read_fpcr() == 1ull << bit)
            sticking |= 1ull << bit;
    }
    write_fpcr(0);
    put("  \"fp_control\": {\n");
    put("    \"fpcr_at_start\": " + hex(fpcr0, 8) + ",\n");
    put("    \"fpsr_at_start\": " + hex(fpsr0, 8) + ",\n");
    put("    \"fpcr_after_write_all_ones\": " + hex(fpcr_ones, 8) + ",\n");
    put("    \"fpcr_after_write_zero\": " + hex(fpcr_zero, 8) + ",\n");
    put("    \"fpcr_bits_that_hold_alone\": " + hex(sticking, 8) + ",\n");
    put("    \"fpsr_after_write_all_ones\": " + hex(fpsr_ones, 8) + ",\n");
    put("    \"fpsr_after_write_zero\": " + hex(fpsr_zero, 8) + "\n  },\n");
}

// ------------------------------------------------------------------ auxv, cpuinfo

struct Cap {
    const char* name;
    int which;  // 1 = AT_HWCAP, 2 = AT_HWCAP2
    unsigned bit;
};

#define CAP1(n, b) {n, 1, b}
#define CAP2(n, b) {n, 2, b}
const Cap caps[] = {
    CAP1("fp", 0),
    CAP1("asimd", 1),
    CAP1("evtstrm", 2),
    CAP1("aes", 3),
    CAP1("pmull", 4),
    CAP1("sha1", 5),
    CAP1("sha2", 6),
    CAP1("crc32", 7),
    CAP1("atomics", 8),
    CAP1("fphp", 9),
    CAP1("asimdhp", 10),
    CAP1("cpuid", 11),
    CAP1("asimdrdm", 12),
    CAP1("jscvt", 13),
    CAP1("fcma", 14),
    CAP1("lrcpc", 15),
    CAP1("dcpop", 16),
    CAP1("sha3", 17),
    CAP1("sm3", 18),
    CAP1("sm4", 19),
    CAP1("asimddp", 20),
    CAP1("sha512", 21),
    CAP1("sve", 22),
    CAP1("asimdfhm", 23),
    CAP1("dit", 24),
    CAP1("uscat", 25),
    CAP1("ilrcpc", 26),
    CAP1("flagm", 27),
    CAP1("ssbs", 28),
    CAP1("sb", 29),
    CAP1("paca", 30),
    CAP1("pacg", 31),
    CAP2("dcpodp", 0),
    CAP2("sve2", 1),
    CAP2("sveaes", 2),
    CAP2("svepmull", 3),
    CAP2("svebitperm", 4),
    CAP2("svesha3", 5),
    CAP2("svesm4", 6),
    CAP2("flagm2", 7),
    CAP2("frint", 8),
    CAP2("svei8mm", 9),
    CAP2("svef32mm", 10),
    CAP2("svef64mm", 11),
    CAP2("svebf16", 12),
    CAP2("i8mm", 13),
    CAP2("bf16", 14),
    CAP2("dgh", 15),
    CAP2("rng", 16),
    CAP2("bti", 17),
    CAP2("mte", 18),
    CAP2("ecv", 19),
    CAP2("afp", 20),
    CAP2("rpres", 21),
    CAP2("mte3", 22),
    CAP2("sme", 23),
    CAP2("sme_i16i64", 24),
    CAP2("sme_f64f64", 25),
    CAP2("sme_i8i32", 26),
    CAP2("sme_f16f32", 27),
    CAP2("sme_b16f32", 28),
    CAP2("sme_f32f32", 29),
    CAP2("sme_fa64", 30),
    CAP2("wfxt", 31),
};

void auxiliary_vector() {
    const unsigned long hwcap = getauxval(AT_HWCAP);
    const unsigned long hwcap2 = getauxval(AT_HWCAP2);
    const unsigned long hwcap3 = getauxval(AT_HWCAP3);
    const unsigned long hwcap4 = getauxval(AT_HWCAP4);
    put("  \"auxv\": {\n");
    put("    \"AT_HWCAP\": " + hex(hwcap, 16) + ",\n");
    put("    \"AT_HWCAP2\": " + hex(hwcap2, 16) + ",\n");
    put("    \"AT_HWCAP3\": " + hex(hwcap3, 16) + ",\n");
    put("    \"AT_HWCAP4\": " + hex(hwcap4, 16) + ",\n");
    put("    \"AT_PAGESZ\": " + number(getauxval(AT_PAGESZ)) + ",\n");
    put("    \"AT_CLKTCK\": " + number(getauxval(AT_CLKTCK)) + ",\n");
    put("    \"AT_MINSIGSTKSZ\": " + number(getauxval(AT_MINSIGSTKSZ)) + ",\n");
    const char* platform = reinterpret_cast<const char*>(getauxval(AT_PLATFORM));
    put("    \"AT_PLATFORM\": " + quote(platform ? platform : "") + ",\n");
    put("    \"AT_HWCAP_names\": [");
    bool first = true;
    for (const Cap& cap : caps) {
        const unsigned long word = cap.which == 1 ? hwcap : hwcap2;
        if (word >> cap.bit & 1) {
            put(std::string(first ? "" : ", ") + quote(cap.name));
            first = false;
        }
    }
    put("],\n");
    put("    \"AT_HWCAP_bits_without_a_name\": {\"AT_HWCAP\": ");
    unsigned long named1 = 0, named2 = 0;
    for (const Cap& cap : caps)
        (cap.which == 1 ? named1 : named2) |= 1ul << cap.bit;
    put(hex(hwcap & ~named1, 16) + ", \"AT_HWCAP2\": " + hex(hwcap2 & ~named2, 16) + "}\n  },\n");
}

std::string read_file(const char* path) {
    FILE* file = fopen(path, "r");
    if (!file)
        return "";
    std::string result;
    char buffer[4096];
    size_t count;
    while ((count = fread(buffer, 1, sizeof buffer, file)) > 0)
        result.append(buffer, count);
    fclose(file);
    return result;
}

std::string field_of(const std::string& text, const std::string& key) {
    size_t at = 0;
    while ((at = text.find(key, at)) != std::string::npos) {
        if (at == 0 || text[at - 1] == '\n') {
            size_t colon = text.find(':', at);
            size_t end = text.find('\n', colon);
            size_t begin = colon + 1;
            while (begin < end && (text[begin] == ' ' || text[begin] == '\t'))
                ++begin;
            return text.substr(begin, end - begin);
        }
        at += key.size();
    }
    return "";
}

void cpuinfo() {
    const std::string text = read_file("/proc/cpuinfo");
    // Whether every processor prints the same features.
    std::vector<std::string> features;
    size_t position = 0;
    while ((position = text.find("Features", position)) != std::string::npos) {
        size_t colon = text.find(':', position);
        size_t end = text.find('\n', colon);
        features.push_back(text.substr(colon + 2, end - colon - 2));
        position = end;
    }
    bool same = !features.empty();
    for (const std::string& value : features)
        same = same && value == features.front();
    put("  \"cpuinfo\": {\n");
    put("    \"features\": " + quote(features.empty() ? "" : features.front()) + ",\n");
    put("    \"every_processor_prints_the_same_features\": " +
        std::string(same ? "true" : "false") + ",\n");
    put("    \"cpu_implementer\": " + quote(field_of(text, "CPU implementer")) + ",\n");
    put("    \"cpu_architecture\": " + quote(field_of(text, "CPU architecture")) + ",\n");
    put("    \"cpu_variant\": " + quote(field_of(text, "CPU variant")) + ",\n");
    put("    \"cpu_part\": " + quote(field_of(text, "CPU part")) + ",\n");
    put("    \"cpu_revision\": " + quote(field_of(text, "CPU revision")) + "\n");
    put("  },\n");
    put("  \"sysfs\": {\n");
    put("    \"midr_el1\": " +
        quote(
            read_file("/sys/devices/system/cpu/cpu0/regs/identification/midr_el1").substr(0, 18)) +
        ",\n");
    put("    \"revidr_el1\": " +
        quote(read_file("/sys/devices/system/cpu/cpu0/regs/identification/revidr_el1")
                .substr(0, 18)) +
        ",\n");
    std::string sve = read_file("/proc/sys/abi/sve_default_vector_length");
    while (!sve.empty() && sve.back() == '\n')
        sve.pop_back();
    std::string tagged = read_file("/proc/sys/abi/tagged_addr_disabled");
    while (!tagged.empty() && tagged.back() == '\n')
        tagged.pop_back();
    put("    \"abi_sve_default_vector_length\": " + quote(sve) + ",\n");
    put("    \"abi_tagged_addr_disabled\": " + quote(tagged) + "\n  },\n");
}

// ---------------------------------------------------------------- prctl

void vector_length_controls() {
    put("  \"prctl\": {\n");
    put("    \"PR_SVE_GET_VL\": " + number(prctl(PR_SVE_GET_VL)) + ",\n");
    put("    \"PR_SME_GET_VL\": ");
    errno = 0;
    long sme = prctl(PR_SME_GET_VL);
    put("{\"result\": " + number(sme) + ", \"errno\": " + number(sme < 0 ? errno : 0) + "},\n");
    put("    \"PR_SME_SET_VL_64\": ");
    errno = 0;
    sme = prctl(PR_SME_SET_VL, 64);
    put("{\"result\": " + number(sme) + ", \"errno\": " + number(sme < 0 ? errno : 0) + "},\n");
    put("    \"PR_SVE_SET_VL\": [\n");
    const long requests[] = {
        0, 1, 15, 16, 17, 31, 32, 48, 64, 128, 256, 512, 1024, 2048, 8192, 0xfff0, 0xffff};
    bool first = true;
    for (long request : requests)
        for (long flags : {0l, (long)PR_SVE_VL_INHERIT}) {
            errno = 0;
            long result = prctl(PR_SVE_SET_VL, request | flags);
            put(std::string(first ? "" : ",\n") + "      {\"request\": " + number(request) +
                ", \"flags\": " + hex(flags) + ", \"result\": " + number(result) +
                ", \"errno\": " + number(result < 0 ? errno : 0) +
                ", \"vector_length_after\": " + number(prctl(PR_SVE_GET_VL)) + "}");
            first = false;
        }
    put("\n    ],\n");
    // Deferred to the next exec: the current length must not change.
    errno = 0;
    long onexec = prctl(PR_SVE_SET_VL, 32 | PR_SVE_SET_VL_ONEXEC);
    put("    \"PR_SVE_SET_VL_ONEXEC_32\": {\"result\": " + number(onexec) +
        ", \"errno\": " + number(onexec < 0 ? errno : 0) +
        ", \"get_after\": " + number(prctl(PR_SVE_GET_VL)) + "},\n");
    prctl(PR_SVE_SET_VL, 16);
    errno = 0;
    long tagged = prctl(PR_GET_TAGGED_ADDR_CTRL, 0, 0, 0, 0);
    put("    \"PR_GET_TAGGED_ADDR_CTRL\": {\"result\": " + number(tagged) +
        ", \"errno\": " + number(tagged < 0 ? errno : 0) + "},\n");
    errno = 0;
    long keys = prctl(PR_PAC_GET_ENABLED_KEYS, 0, 0, 0, 0);
    put("    \"PR_PAC_GET_ENABLED_KEYS\": {\"result\": " + number(keys) +
        ", \"errno\": " + number(keys < 0 ? errno : 0) + "}\n  },\n");
}

// ------------------------------------------------------------ SVE state helpers

alignas(16) uint8_t pattern_z[32][16];
alignas(16) uint8_t pattern_p[16][2];
uint8_t pattern_ffr[2];

void make_patterns(unsigned seed) {
    for (unsigned n = 0; n < 32; ++n)
        for (unsigned b = 0; b < 16; ++b)
            pattern_z[n][b] = (uint8_t)(seed + n * 16 + b * 7 + 1);
    for (unsigned n = 0; n < 16; ++n) {
        pattern_p[n][0] = (uint8_t)(seed * 3 + n * 11 + 0x11);
        pattern_p[n][1] = (uint8_t)(seed * 5 + n * 13 + 0x22);
    }
    pattern_ffr[0] = (uint8_t)(seed + 0x5a);
    pattern_ffr[1] = (uint8_t)(seed + 0xa5);
}

#define LDR_Z(n) "ldr z" #n ", [x0, #" #n ", mul vl]\n"
#define LDR_P(n) "ldr p" #n ", [x1, #" #n ", mul vl]\n"

// Loads Z0-Z31, P0-P15 and FFR from the patterns. P0-P15 are stored one
// predicate register per 2 bytes, as LDR (predicate) reads them at VL = 16.
// Inline: a function return would restore D8-D15, which clears the upper
// bits of Z8-Z15 and so changes the state it just loaded.
__attribute__((always_inline)) inline void load_sve_state() {
    __asm__ volatile("mov x0, %[z]\n mov x1, %[p]\n" LDR_Z(0) LDR_Z(1) LDR_Z(2) LDR_Z(3) LDR_Z(4)
            LDR_Z(5) LDR_Z(6) LDR_Z(7) LDR_Z(8) LDR_Z(9) LDR_Z(10) LDR_Z(11) LDR_Z(12) LDR_Z(13)
                LDR_Z(14) LDR_Z(15) LDR_Z(16) LDR_Z(17) LDR_Z(18) LDR_Z(19) LDR_Z(20) LDR_Z(21)
                    LDR_Z(22) LDR_Z(23) LDR_Z(24) LDR_Z(25) LDR_Z(26) LDR_Z(27) LDR_Z(28) LDR_Z(29)
                        LDR_Z(30) LDR_Z(31) LDR_P(0) LDR_P(1) LDR_P(2) LDR_P(3) LDR_P(4) LDR_P(5)
                            LDR_P(6) LDR_P(7) LDR_P(8) LDR_P(9) LDR_P(10) LDR_P(11) LDR_P(12)
                                LDR_P(13) LDR_P(14) LDR_P(15) "ldr p0, [%[f]]\n"
                                                              "wrffr p0.b\n"
                                                              "ldr p0, [x1, #0, mul vl]\n"
        :
        : [z] "r"(pattern_z), [p] "r"(pattern_p), [f] "r"(pattern_ffr)
        : "x0", "x1", "memory", "v0", "v1", "v2", "v3", "v4", "v5", "v6", "v7", "v8", "v9", "v10",
        "v11", "v12", "v13", "v14", "v15", "v16", "v17", "v18", "v19", "v20", "v21", "v22", "v23",
        "v24", "v25", "v26", "v27", "v28", "v29", "v30", "v31");
}

// ---------------------------------------------------------------- signal frame

struct FrameRecord {
    uint32_t magic;
    uint32_t size;
    std::string detail;
};

struct FrameReport {
    std::vector<FrameRecord> records;
    long frame_bytes = 0;
    bool valid = false;
    std::string comparison;
};

FrameReport report;
volatile int expect_pattern;

void describe_frame(int signal_number, siginfo_t*, void* context) {
    ucontext_t* uc = static_cast<ucontext_t*>(context);
    if (signal_number == SIGTRAP)
        uc->uc_mcontext.pc += 4;  // past the BRK
    report = FrameReport{};
    report.valid = true;
    // The frame starts at the ucontext, which the kernel places at the end of
    // the siginfo; the interrupted SP minus the ucontext is its size.
    report.frame_bytes = (long)(uc->uc_mcontext.sp - reinterpret_cast<uint64_t>(uc));
    uint8_t* cursor = reinterpret_cast<uint8_t*>(uc->uc_mcontext.__reserved);
    uint8_t* begin = cursor;
    for (int guard = 0; guard < 32; ++guard) {
        const _aarch64_ctx* head = reinterpret_cast<const _aarch64_ctx*>(cursor);
        FrameRecord record{head->magic, head->size, ""};
        char text[256];
        if (head->magic == FPSIMD_MAGIC) {
            const fpsimd_context* fp = reinterpret_cast<const fpsimd_context*>(cursor);
            snprintf(text, sizeof text, "fpsr=0x%08x fpcr=0x%08x", fp->fpsr, fp->fpcr);
            record.detail = text;
        } else if (head->magic == ESR_MAGIC) {
            record.detail = "esr_context";
        } else if (head->magic == SVE_MAGIC) {
            const sve_context* sve = reinterpret_cast<const sve_context*>(cursor);
            snprintf(text, sizeof text, "vl=%u flags=0x%x registers=%s", sve->vl,
                (unsigned)sve->flags, head->size > sizeof(sve_context) ? "present" : "absent");
            record.detail = text;
            if (head->size > sizeof(sve_context) && expect_pattern) {
                const unsigned vq = sve_vq_from_vl(sve->vl);
                bool zok = true, pok = true, fok = true;
                for (unsigned n = 0; n < 32; ++n)
                    zok = zok && !memcmp(cursor + SVE_SIG_ZREG_OFFSET(vq, n), pattern_z[n], 16);
                for (unsigned n = 0; n < 16; ++n)
                    pok = pok && !memcmp(cursor + SVE_SIG_PREG_OFFSET(vq, n), pattern_p[n], 2);
                fok = !memcmp(cursor + SVE_SIG_FFR_OFFSET(vq), pattern_ffr, 2);
                snprintf(text, sizeof text,
                    "z_offset0=%zu z_offset1=%zu p_offset0=%zu ffr_offset=%zu "
                    "z_match=%d p_match=%d ffr_match=%d",
                    (size_t)SVE_SIG_ZREG_OFFSET(vq, 0), (size_t)SVE_SIG_ZREG_OFFSET(vq, 1),
                    (size_t)SVE_SIG_PREG_OFFSET(vq, 0), (size_t)SVE_SIG_FFR_OFFSET(vq), zok, pok,
                    fok);
                report.comparison = text;
            }
        } else if (head->magic == EXTRA_MAGIC) {
            record.detail = "extra_context";
        }
        report.records.push_back(record);
        if (head->magic == 0)
            break;
        cursor += head->size;
        if (cursor - begin > 65536)
            break;
    }
}

std::string frame_json(const char* label) {
    std::string text = "    {\"state\": " + quote(label) +
        ", \"frame_bytes\": " + number(report.frame_bytes) + ", \"records\": [";
    bool first = true;
    for (const FrameRecord& record : report.records) {
        text += std::string(first ? "" : ", ") + "{\"magic\": " + hex(record.magic, 8) +
            ", \"size\": " + number(record.size) + ", \"detail\": " + quote(record.detail) + "}";
        first = false;
    }
    text += "]";
    if (!report.comparison.empty())
        text += ", \"layout\": " + quote(report.comparison);
    return text + "}";
}

void signal_frames() {
    struct sigaction action;
    memset(&action, 0, sizeof action);
    action.sa_sigaction = describe_frame;
    action.sa_flags = SA_SIGINFO | SA_NODEFER;
    sigaction(SIGTRAP, &action, nullptr);
    sigaction(SIGUSR1, &action, nullptr);
    put("  \"signal_frames\": [\n");

    // A process that has not executed an SVE instruction yet.
    expect_pattern = 0;
    __asm__ volatile("brk #1000" ::: "memory");
    put(frame_json("the first trap of the process, by BRK (libc may already have used SVE)") +
        ",\n");

    // After SVE state is live, trapped by BRK: no system call in between.
    make_patterns(3);
    load_sve_state();
    expect_pattern = 1;
    __asm__ volatile("brk #1000" ::: "memory");
    put(frame_json("SVE state live, trapped by BRK") + ",\n");

    // The same state, delivered at the return from a system call.
    make_patterns(9);
    load_sve_state();
    expect_pattern = 1;
    kill(getpid(), SIGUSR1);
    put(frame_json("SVE state live, delivered after a system call") + "\n  ],\n");
    expect_pattern = 0;
}

// What a system call leaves of SVE state: Z holds V, and P and FFR?
void state_after_system_call() {
    make_patterns(17);
    load_sve_state();
    getppid();
    alignas(16) uint8_t z[32][16];
    alignas(16) uint8_t p[16][2];
    uint8_t ffr[2];
    __asm__ volatile("mov x0, %[z]\n mov x1, %[p]\n"
                     "str z0, [x0, #0, mul vl]\n str z7, [x0, #7, mul vl]\n"
                     "str z31, [x0, #31, mul vl]\n"
                     "str p0, [x1, #0, mul vl]\n str p5, [x1, #5, mul vl]\n"
                     "str p15, [x1, #15, mul vl]\n"
                     "rdffr p1.b\n str p1, [%[f]]\n"
        :
        : [z] "r"(z), [p] "r"(p), [f] "r"(ffr)
        : "x0", "x1", "memory");
    put("  \"state_after_system_call\": {\n");
    put("    \"z0\": " + bytes_hex(z[0], 16) + ", \"z0_before\": " + bytes_hex(pattern_z[0], 16) +
        ",\n");
    put("    \"z31\": " + bytes_hex(z[31], 16) +
        ", \"z31_before\": " + bytes_hex(pattern_z[31], 16) + ",\n");
    put("    \"p0\": " + bytes_hex(p[0], 2) + ", \"p0_before\": " + bytes_hex(pattern_p[0], 2) +
        ",\n");
    put("    \"p15\": " + bytes_hex(p[15], 2) + ", \"p15_before\": " + bytes_hex(pattern_p[15], 2) +
        ",\n");
    put("    \"ffr\": " + bytes_hex(ffr, 2) + ", \"ffr_before\": " + bytes_hex(pattern_ffr, 2) +
        "\n  },\n");
}

// ---------------------------------------------------------------- ptrace

struct Shared {
    uint8_t z[32][16];
    uint8_t p[16][2];
    uint8_t ffr[2];
    uint32_t done;
};

std::string regset_json(pid_t child, int note, const char* name, size_t capacity, bool payload) {
    std::vector<uint8_t> buffer(capacity);
    iovec vec{buffer.data(), buffer.size()};
    errno = 0;
    long rc = ptrace(PTRACE_GETREGSET, child, (void*)(long)note, &vec);
    std::string text = std::string("    {\"set\": \"") + name + "\", \"note\": " + hex(note) +
        ", \"result\": " + number(rc) + ", \"errno\": " + number(rc < 0 ? errno : 0);
    if (rc == 0) {
        text += ", \"size\": " + number(vec.iov_len);
        if (payload)
            text += ", \"bytes\": " + bytes_hex(buffer.data(), vec.iov_len);
    }
    return text + "}";
}

std::string sve_header_json(const std::vector<uint8_t>& buffer, size_t length) {
    const user_sve_header* header = reinterpret_cast<const user_sve_header*>(buffer.data());
    char text[256];
    snprintf(text, sizeof text,
        "{\"size\": %u, \"max_size\": %u, \"vl\": %u, \"max_vl\": %u, "
        "\"flags\": \"0x%x\", \"iov_len\": %zu}",
        header->size, header->max_size, header->vl, header->max_vl, header->flags, length);
    return text;
}

int child_main(Shared* shared) {
    ptrace(PTRACE_TRACEME, 0, 0, 0);
    make_patterns(33);
    load_sve_state();
    // Trap with BRK so no system call touches the state; the tracer resumes
    // after the instruction, and the child then stores what it holds.
    __asm__ volatile("brk #1001" ::: "memory");
    __asm__ volatile("mov x0, %[z]\n mov x1, %[p]\n"
                     "str z0, [x0, #0, mul vl]\n str z1, [x0, #1, mul vl]\n"
                     "str z2, [x0, #2, mul vl]\n str z3, [x0, #3, mul vl]\n"
                     "str z4, [x0, #4, mul vl]\n str z5, [x0, #5, mul vl]\n"
                     "str z6, [x0, #6, mul vl]\n str z7, [x0, #7, mul vl]\n"
                     "str z8, [x0, #8, mul vl]\n str z9, [x0, #9, mul vl]\n"
                     "str z10, [x0, #10, mul vl]\n str z11, [x0, #11, mul vl]\n"
                     "str z12, [x0, #12, mul vl]\n str z13, [x0, #13, mul vl]\n"
                     "str z14, [x0, #14, mul vl]\n str z15, [x0, #15, mul vl]\n"
                     "str z16, [x0, #16, mul vl]\n str z17, [x0, #17, mul vl]\n"
                     "str z18, [x0, #18, mul vl]\n str z19, [x0, #19, mul vl]\n"
                     "str z20, [x0, #20, mul vl]\n str z21, [x0, #21, mul vl]\n"
                     "str z22, [x0, #22, mul vl]\n str z23, [x0, #23, mul vl]\n"
                     "str z24, [x0, #24, mul vl]\n str z25, [x0, #25, mul vl]\n"
                     "str z26, [x0, #26, mul vl]\n str z27, [x0, #27, mul vl]\n"
                     "str z28, [x0, #28, mul vl]\n str z29, [x0, #29, mul vl]\n"
                     "str z30, [x0, #30, mul vl]\n str z31, [x0, #31, mul vl]\n"
                     "str p0, [x1, #0, mul vl]\n str p1, [x1, #1, mul vl]\n"
                     "str p2, [x1, #2, mul vl]\n str p3, [x1, #3, mul vl]\n"
                     "str p4, [x1, #4, mul vl]\n str p5, [x1, #5, mul vl]\n"
                     "str p6, [x1, #6, mul vl]\n str p7, [x1, #7, mul vl]\n"
                     "str p8, [x1, #8, mul vl]\n str p9, [x1, #9, mul vl]\n"
                     "str p10, [x1, #10, mul vl]\n str p11, [x1, #11, mul vl]\n"
                     "str p12, [x1, #12, mul vl]\n str p13, [x1, #13, mul vl]\n"
                     "str p14, [x1, #14, mul vl]\n str p15, [x1, #15, mul vl]\n"
                     "rdffr p0.b\n str p0, [%[f]]\n"
        :
        : [z] "r"(shared->z), [p] "r"(shared->p), [f] "r"(shared->ffr)
        : "x0", "x1", "memory");
    shared->done = 1;
    _exit(0);
}

bool wait_stop(pid_t child, int& status) {
    return waitpid(child, &status, 0) == child && WIFSTOPPED(status);
}

void ptrace_sets() {
    Shared* shared = static_cast<Shared*>(
        mmap(nullptr, sizeof(Shared), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0));
    memset(shared, 0, sizeof(Shared));
    make_patterns(33);
    pid_t child = fork();
    if (child == 0)
        _exit(child_main(shared));
    int status = 0;
    put("  \"ptrace\": {\n");
    if (!wait_stop(child, status) || WSTOPSIG(status) != SIGTRAP) {
        put("    \"error\": \"the child did not stop at BRK\"\n  },\n");
        kill(child, SIGKILL);
        waitpid(child, &status, 0);
        return;
    }
    put("    \"sets\": [\n");
    put(regset_json(child, NT_PRSTATUS, "NT_PRSTATUS", 4096, false) + ",\n");
    put(regset_json(child, NT_PRFPREG, "NT_PRFPREG", 4096, false) + ",\n");
    put(regset_json(child, NT_ARM_TLS, "NT_ARM_TLS", 4096, false) + ",\n");
    put(regset_json(child, NT_ARM_SYSTEM_CALL, "NT_ARM_SYSTEM_CALL", 4096, false) + ",\n");
    put(regset_json(child, NT_ARM_PAC_MASK, "NT_ARM_PAC_MASK", 4096, true) + ",\n");
    put(regset_json(child, NT_ARM_PACA_KEYS, "NT_ARM_PACA_KEYS", 4096, false) + ",\n");
    put(regset_json(child, NT_ARM_PACG_KEYS, "NT_ARM_PACG_KEYS", 4096, false) + ",\n");
    put(regset_json(child, NT_ARM_TAGGED_ADDR_CTRL, "NT_ARM_TAGGED_ADDR_CTRL", 4096, true) + ",\n");
    put(regset_json(child, NT_ARM_PAC_ENABLED_KEYS, "NT_ARM_PAC_ENABLED_KEYS", 4096, true) + ",\n");
    put(regset_json(child, NT_ARM_SSVE, "NT_ARM_SSVE", 65536, false) + ",\n");
    put(regset_json(child, NT_ARM_ZA, "NT_ARM_ZA", 65536, false) + ",\n");
    put(regset_json(child, NT_ARM_ZT, "NT_ARM_ZT", 65536, false) + ",\n");
    put(regset_json(child, NT_ARM_FPMR, "NT_ARM_FPMR", 4096, false) + "\n    ],\n");

    // NT_ARM_SVE, with the register state live.
    std::vector<uint8_t> buffer(65536);
    iovec vec{buffer.data(), buffer.size()};
    long rc = ptrace(PTRACE_GETREGSET, child, (void*)(long)NT_ARM_SVE, &vec);
    put("    \"NT_ARM_SVE_live\": {\"result\": " + number(rc));
    if (rc == 0) {
        const user_sve_header* header = reinterpret_cast<const user_sve_header*>(buffer.data());
        const unsigned vq = sve_vq_from_vl(header->vl);
        put(", \"header\": " + sve_header_json(buffer, vec.iov_len));
        bool zok = true, pok = true, fok = true;
        if (header->flags & SVE_PT_REGS_SVE) {
            for (unsigned n = 0; n < 32; ++n)
                zok =
                    zok && !memcmp(buffer.data() + SVE_PT_SVE_ZREG_OFFSET(vq, n), pattern_z[n], 16);
            for (unsigned n = 0; n < 16; ++n)
                pok =
                    pok && !memcmp(buffer.data() + SVE_PT_SVE_PREG_OFFSET(vq, n), pattern_p[n], 2);
            fok = !memcmp(buffer.data() + SVE_PT_SVE_FFR_OFFSET(vq), pattern_ffr, 2);
            char text[256];
            snprintf(text, sizeof text,
                "regs_offset=%zu z0=%zu z1=%zu p0=%zu ffr=%zu fpsr=%zu fpcr=%zu "
                "z_match=%d p_match=%d ffr_match=%d",
                (size_t)SVE_PT_SVE_OFFSET, (size_t)SVE_PT_SVE_ZREG_OFFSET(vq, 0),
                (size_t)SVE_PT_SVE_ZREG_OFFSET(vq, 1), (size_t)SVE_PT_SVE_PREG_OFFSET(vq, 0),
                (size_t)SVE_PT_SVE_FFR_OFFSET(vq), (size_t)SVE_PT_SVE_FPSR_OFFSET(vq),
                (size_t)SVE_PT_SVE_FPCR_OFFSET(vq), zok, pok, fok);
            put(", \"layout\": " + quote(text));
        } else {
            put(", \"layout\": \"FPSIMD format\"");
        }
    }
    put("},\n");

    // Writes: a new pattern in SVE format, then a vector length the CPU lacks.
    make_patterns(77);
    {
        std::vector<uint8_t> image(65536);
        iovec get{image.data(), image.size()};
        ptrace(PTRACE_GETREGSET, child, (void*)(long)NT_ARM_SVE, &get);
        user_sve_header* header = reinterpret_cast<user_sve_header*>(image.data());
        const unsigned vq = sve_vq_from_vl(header->vl);
        header->flags = (header->flags & ~SVE_PT_REGS_MASK) | SVE_PT_REGS_SVE;
        for (unsigned n = 0; n < 32; ++n)
            memcpy(image.data() + SVE_PT_SVE_ZREG_OFFSET(vq, n), pattern_z[n], 16);
        for (unsigned n = 0; n < 16; ++n)
            memcpy(image.data() + SVE_PT_SVE_PREG_OFFSET(vq, n), pattern_p[n], 2);
        memcpy(image.data() + SVE_PT_SVE_FFR_OFFSET(vq), pattern_ffr, 2);
        iovec set{image.data(), SVE_PT_SIZE(vq, SVE_PT_REGS_SVE)};
        errno = 0;
        long wrote = ptrace(PTRACE_SETREGSET, child, (void*)(long)NT_ARM_SVE, &set);
        put("    \"NT_ARM_SVE_write\": {\"result\": " + number(wrote) +
            ", \"errno\": " + number(wrote < 0 ? errno : 0) + ", ");
        // The word after BRK, so the child continues and stores its state.
        user_pt_regs regs;
        iovec rv{&regs, sizeof regs};
        ptrace(PTRACE_GETREGSET, child, (void*)(long)NT_PRSTATUS, &rv);
        regs.pc += 4;
        ptrace(PTRACE_SETREGSET, child, (void*)(long)NT_PRSTATUS, &rv);
        ptrace(PTRACE_CONT, child, 0, 0);
        waitpid(child, &status, 0);
        bool zok = true, pok = true, fok = true;
        for (unsigned n = 0; n < 32; ++n)
            zok = zok && !memcmp(shared->z[n], pattern_z[n], 16);
        for (unsigned n = 0; n < 16; ++n)
            pok = pok && !memcmp(shared->p[n], pattern_p[n], 2);
        fok = !memcmp(shared->ffr, pattern_ffr, 2);
        put(std::string("\"child_saw_the_written_state\": {\"z\": ") + (zok ? "true" : "false") +
            ", \"p\": " + (pok ? "true" : "false") + ", \"ffr\": " + (fok ? "true" : "false") +
            ", \"done\": " + number(shared->done) + "}}\n");
    }
    put("  },\n");
}

// ------------------------------------------------------------- signal return

// What the program holds after a signal handler edited the frame it was given
// and returned.
struct ReturnShared {
    uint8_t z[32][16];
    uint8_t p[16][2];
    uint8_t ffr[2];
    uint64_t fpcr;
    uint64_t fpsr;
    uint32_t done;
};

#define STR_Z(n) "str z" #n ", [x0, #" #n ", mul vl]\n"
#define STR_P(n) "str p" #n ", [x1, #" #n ", mul vl]\n"

// The Z registers, the predicates and the first-fault register, stored.
__attribute__((always_inline)) inline void store_sve_state(ReturnShared* shared) {
    __asm__ volatile("mov x0, %[z]\n mov x1, %[p]\n" STR_Z(0) STR_Z(1) STR_Z(2) STR_Z(3) STR_Z(4)
            STR_Z(5) STR_Z(6) STR_Z(7) STR_Z(8) STR_Z(9) STR_Z(10) STR_Z(11) STR_Z(12) STR_Z(13)
                STR_Z(14) STR_Z(15) STR_Z(16) STR_Z(17) STR_Z(18) STR_Z(19) STR_Z(20) STR_Z(21)
                    STR_Z(22) STR_Z(23) STR_Z(24) STR_Z(25) STR_Z(26) STR_Z(27) STR_Z(28) STR_Z(29)
                        STR_Z(30) STR_Z(31) STR_P(0) STR_P(1) STR_P(2) STR_P(3) STR_P(4) STR_P(5)
                            STR_P(6) STR_P(7) STR_P(8) STR_P(9) STR_P(10) STR_P(11) STR_P(12)
                                STR_P(13) STR_P(14) STR_P(15) "rdffr p0.b\n str p0, [%[f]]\n"
        :
        : [z] "r"(shared->z), [p] "r"(shared->p), [f] "r"(shared->ffr)
        : "x0", "x1", "memory");
}

volatile int return_kind;
uint8_t edited_z[32][16];
uint8_t edited_p[16][2];
uint8_t edited_ffr[2];

enum ReturnKind {
    kReturnPlain,         // the handler changes registers and edits nothing
    kReturnEditSve,       // Z, P and FFR edited in the SVE record
    kReturnEditFpsimd,    // V5 edited in the FPSIMD record only
    kReturnEditBoth,      // V5 in the FPSIMD record and Z5 in the SVE record
    kReturnEditControl,   // FPCR and FPSR edited
    kReturnNoRegisters,   // the SVE record cut to its header
    kReturnVl32,          // the SVE record's vector length changed to 32
    kReturnVl0,           // ... to 0
    kReturnVl17,          // ... to 17
    kReturnFlagSm,        // the streaming-mode flag set in the SVE record
    kReturnFlagReserved,  // a reserved flag set in the SVE record
    kReturnKinds
};

const char* const return_labels[kReturnKinds] = {
    "the handler runs SVE instructions that change every kind of register, edits nothing",
    "Z0, Z31, P0, P15 and FFR edited in the SVE record",
    "V5 edited in the FPSIMD record, the SVE record untouched",
    "V5 edited in the FPSIMD record and Z5 differently in the SVE record",
    "FPCR and FPSR edited in the FPSIMD record",
    "the SVE record cut to its 16-byte header, a terminator after it",
    "vector length in the SVE record changed to 32",
    "vector length in the SVE record changed to 0",
    "vector length in the SVE record changed to 17",
    "the streaming-mode flag set in the SVE record",
    "a reserved flag set in the SVE record",
};

void edit_frame(int, siginfo_t*, void* context) {
    ucontext_t* uc = static_cast<ucontext_t*>(context);
    uc->uc_mcontext.pc += 4;  // past the BRK
    uint8_t* cursor = reinterpret_cast<uint8_t*>(uc->uc_mcontext.__reserved);
    fpsimd_context* fp = nullptr;
    sve_context* sve = nullptr;
    for (int guard = 0; guard < 32; ++guard) {
        _aarch64_ctx* head = reinterpret_cast<_aarch64_ctx*>(cursor);
        if (head->magic == FPSIMD_MAGIC)
            fp = reinterpret_cast<fpsimd_context*>(cursor);
        else if (head->magic == SVE_MAGIC)
            sve = reinterpret_cast<sve_context*>(cursor);
        if (head->magic == 0)
            break;
        cursor += head->size;
    }
    const int kind = return_kind;
    if (!fp || !sve)
        return;
    uint8_t* record = reinterpret_cast<uint8_t*>(sve);
    const unsigned vq = sve_vq_from_vl(sve->vl);
    switch (kind) {
    case kReturnPlain:
        __asm__ volatile("dup z0.b, #127\n dup z5.b, #-3\n dup z31.b, #1\n"
                         "ptrue p0.b\n pfalse p5.b\n ptrue p15.b\n setffr\n"
            :
            :
            : "memory", "v0", "v5", "v31");
        break;
    case kReturnEditSve:
        for (unsigned n : {0u, 31u})
            memcpy(record + SVE_SIG_ZREG_OFFSET(vq, n), edited_z[n], 16);
        for (unsigned n : {0u, 15u})
            memcpy(record + SVE_SIG_PREG_OFFSET(vq, n), edited_p[n], 2);
        memcpy(record + SVE_SIG_FFR_OFFSET(vq), edited_ffr, 2);
        break;
    case kReturnEditFpsimd:
        memcpy(&fp->vregs[5], edited_z[5], 16);
        break;
    case kReturnEditBoth:
        memcpy(&fp->vregs[5], edited_z[5], 16);
        memcpy(record + SVE_SIG_ZREG_OFFSET(vq, 5), edited_z[6], 16);
        break;
    case kReturnEditControl:
        fp->fpcr = 0x03400000;
        fp->fpsr = 0x0800001f;
        break;
    case kReturnNoRegisters: {
        const uint32_t size = sve->head.size;
        sve->head.size = sizeof(sve_context);
        memset(record + sizeof(sve_context), 0, size - sizeof(sve_context));
        break;
    }
    case kReturnVl32:
        sve->vl = 32;
        break;
    case kReturnVl0:
        sve->vl = 0;
        break;
    case kReturnVl17:
        sve->vl = 17;
        break;
    case kReturnFlagSm:
        sve->flags |= 1;  // SVE_SIG_FLAG_SM
        break;
    case kReturnFlagReserved:
        sve->flags |= 0x8000;
        break;
    }
}

std::string state_json(const ReturnShared& shared) {
    std::string text = "{";
    for (unsigned n : {0u, 5u, 31u})
        text += "\"z" + std::to_string(n) + "\": " + bytes_hex(shared.z[n], 16) + ", ";
    for (unsigned n : {0u, 5u, 15u})
        text += "\"p" + std::to_string(n) + "\": " + bytes_hex(shared.p[n], 2) + ", ";
    text += "\"ffr\": " + bytes_hex(shared.ffr, 2) + ", \"fpcr\": " + hex(shared.fpcr, 8) +
        ", \"fpsr\": " + hex(shared.fpsr, 8) + "}";
    return text;
}

void signal_return() {
    make_patterns(3);
    ReturnShared before{};
    memcpy(before.z, pattern_z, sizeof before.z);
    memcpy(before.p, pattern_p, sizeof before.p);
    memcpy(before.ffr, pattern_ffr, sizeof before.ffr);
    make_patterns(99);
    memcpy(edited_z, pattern_z, sizeof edited_z);
    memcpy(edited_p, pattern_p, sizeof edited_p);
    memcpy(edited_ffr, pattern_ffr, sizeof edited_ffr);
    ReturnShared edit{};
    memcpy(edit.z, edited_z, sizeof edit.z);
    memcpy(edit.p, edited_p, sizeof edit.p);
    memcpy(edit.ffr, edited_ffr, sizeof edit.ffr);
    put("  \"signal_return\": {\n");
    put("    \"note\": \"a BRK handler edits the frame the kernel built and returns; the "
        "program then stores its registers; the case that edits both records writes the edit "
        "pattern's Z6 to the SVE record's Z5\",\n");
    put("    \"before\": " + state_json(before) + ",\n");
    put("    \"edit\": " + state_json(edit) + ",\n");
    put("    \"cases\": [\n");
    ReturnShared* shared = static_cast<ReturnShared*>(mmap(
        nullptr, sizeof(ReturnShared), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0));
    for (int kind = 0; kind < kReturnKinds; ++kind) {
        memset(shared, 0, sizeof *shared);
        pid_t child = fork();
        if (child == 0) {
            struct sigaction action;
            memset(&action, 0, sizeof action);
            action.sa_sigaction = edit_frame;
            action.sa_flags = SA_SIGINFO | SA_NODEFER;
            sigaction(SIGTRAP, &action, nullptr);
            make_patterns(3);
            return_kind = kind;
            load_sve_state();
            __asm__ volatile("brk #1002" ::: "memory");
            store_sve_state(shared);
            shared->fpcr = read_fpcr();
            shared->fpsr = read_fpsr();
            shared->done = 1;
            _exit(0);
        }
        int status = 0;
        waitpid(child, &status, 0);
        std::string result = WIFSIGNALED(status) ? "signal " + std::to_string(WTERMSIG(status))
                                                 : "exit " + std::to_string(WEXITSTATUS(status));
        put(std::string(kind ? ",\n" : "") + "      {\"case\": " + quote(return_labels[kind]) +
            ", \"result\": " + quote(result));
        if (shared->done)
            put(", \"after\": " + state_json(*shared));
        put("}");
    }
    put("\n    ]\n  },\n");
    munmap(shared, sizeof(ReturnShared));
}

// -------------------------------------------- vector length across fork and exec

// Runs `body` in a child of this process; returns what it wrote to its pipe.
std::string run_forked(const std::function<void(int)>& body) {
    int fds[2];
    if (pipe(fds) != 0)
        return "\"pipe failed\"";
    fflush(nullptr);
    pid_t child = fork();
    if (child == 0) {
        close(fds[0]);
        body(fds[1]);
        _exit(0);
    }
    close(fds[1]);
    std::string text;
    char buffer[512];
    ssize_t count;
    while ((count = read(fds[0], buffer, sizeof buffer)) > 0)
        text.append(buffer, count);
    close(fds[0]);
    int status = 0;
    waitpid(child, &status, 0);
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
        text += std::string(text.empty() ? "" : " ") + "(ended: " +
            (WIFSIGNALED(status) ? "signal " + std::to_string(WTERMSIG(status))
                                 : "exit " + std::to_string(WEXITSTATUS(status))) +
            ")";
    return text;
}

void write_all(int fd, const std::string& text) {
    size_t done = 0;
    while (done < text.size()) {
        ssize_t count = write(fd, text.data() + done, text.size() - done);
        if (count <= 0)
            return;
        done += count;
    }
}

struct VectorLengthScenario {
    const char* name;
    std::vector<long> steps;
    long extra;  // a third prctl argument after the steps, or 0
};

void vector_length_inheritance() {
    const long inherit = PR_SVE_VL_INHERIT, onexec = PR_SVE_SET_VL_ONEXEC;
    const std::vector<VectorLengthScenario> scenarios = {
        {"nothing set", {}, 0},
        {"length 16", {16}, 0},
        {"length 16, inherit", {16 | inherit}, 0},
        {"length 16, for the next exec", {16 | onexec}, 0},
        {"length 16 inherit, then 16 for the next exec", {16 | inherit, 16 | onexec}, 0},
        {"length 16 for the next exec, then 16", {16 | onexec, 16}, 0},
        {"length 16, inherit and for the next exec", {16 | onexec | inherit}, 0},
        {"length 8, inherit", {8 | inherit}, 0},
        {"length 32 (above the host's), inherit", {32 | inherit}, 0},
        {"length 32 (above the host's), for the next exec", {32 | onexec}, 0},
        {"a flag bit the kernel does not define", {16 | (1l << 19)}, 0},
        {"a flag bit between the length field and the inherit flag", {16 | (1l << 16)}, 0},
        {"a nonzero third argument", {}, 1},
    };
    put("  \"vector_length_inheritance\": [\n");
    bool first = true;
    for (const VectorLengthScenario& scenario : scenarios) {
        std::string text = run_forked([&](int fd) {
            std::string record = "{\"steps\": [";
            bool first_step = true;
            for (long step : scenario.steps) {
                errno = 0;
                long result = prctl(PR_SVE_SET_VL, step);
                record += std::string(first_step ? "" : ", ") + "{\"argument\": " + hex(step) +
                    ", \"result\": " + number(result) +
                    ", \"errno\": " + number(result < 0 ? errno : 0) + "}";
                first_step = false;
            }
            if (scenario.extra) {
                errno = 0;
                long result = prctl(PR_SVE_SET_VL, 16, scenario.extra);
                record += "{\"argument\": 16, \"extra\": " + number(scenario.extra) +
                    ", \"result\": " + number(result) +
                    ", \"errno\": " + number(result < 0 ? errno : 0) + "}";
            }
            record += "], \"get\": " + hex(prctl(PR_SVE_GET_VL));
            record += ", \"in_a_forked_child\": " +
                run_forked([](int pipe_fd) { write_all(pipe_fd, hex(prctl(PR_SVE_GET_VL))); });
            record += ", \"after_exec\": " + run_forked([](int pipe_fd) {
                dup2(pipe_fd, 1);
                execl("/proc/self/exe", "linux_cpu_snapshot", "--report-vl", nullptr);
            });
            record += "}";
            write_all(fd, record);
        });
        put(std::string(first ? "" : ",\n") + "    {\"scenario\": " + quote(scenario.name) +
            ", \"observed\": " + text + "}");
        first = false;
    }
    put("\n  ],\n");
}

// -------------------------------------------------------------- ptrace refusals

pid_t stopped_child(Shared* shared) {
    memset(shared, 0, sizeof(Shared));
    pid_t child = fork();
    if (child == 0)
        _exit(child_main(shared));
    int status = 0;
    if (!wait_stop(child, status) || WSTOPSIG(status) != SIGTRAP) {
        kill(child, SIGKILL);
        waitpid(child, &status, 0);
        return -1;
    }
    return child;
}

// Resumes the child past its BRK and waits for it; what it then holds is in
// `shared`.
void finish_child(pid_t child) {
    user_pt_regs regs;
    iovec rv{&regs, sizeof regs};
    ptrace(PTRACE_GETREGSET, child, (void*)(long)NT_PRSTATUS, &rv);
    regs.pc += 4;
    ptrace(PTRACE_SETREGSET, child, (void*)(long)NT_PRSTATUS, &rv);
    ptrace(PTRACE_CONT, child, 0, 0);
    int status = 0;
    waitpid(child, &status, 0);
    if (WIFSTOPPED(status)) {
        kill(child, SIGKILL);
        waitpid(child, &status, 0);
    }
}

std::string header_text(const std::vector<uint8_t>& buffer, size_t length) {
    if (length < sizeof(user_sve_header))
        return "null";
    return sve_header_json(buffer, length);
}

struct RegsetCall {
    long result;
    int error;
    size_t length;
};

RegsetCall regset_call(__ptrace_request request, pid_t child, int note,
    std::vector<uint8_t>& buffer, size_t length, bool null) {
    iovec vec{null ? nullptr : buffer.data(), length};
    errno = 0;
    long result = ptrace(request, child, (void*)(long)note, &vec);
    return {result, result < 0 ? errno : 0, vec.iov_len};
}

void ptrace_refusals() {
    Shared* shared = static_cast<Shared*>(
        mmap(nullptr, sizeof(Shared), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0));
    make_patterns(33);
    put("  \"ptrace_refusals\": {\n");
    put("    \"note\": \"requests on NT_ARM_SVE of a stopped child that holds live SVE state\",\n");
    pid_t child = stopped_child(shared);
    if (child < 0) {
        put("    \"error\": \"the child did not stop at BRK\"\n  },\n");
        return;
    }
    std::vector<uint8_t> buffer(65536);
    put("    \"get\": [\n");
    bool first = true;
    auto get_record = [&](const std::string& name, pid_t target, int note, size_t length,
                          bool null) {
        std::fill(buffer.begin(), buffer.end(), 0);
        RegsetCall call = regset_call(PTRACE_GETREGSET, target, note, buffer, length, null);
        put(std::string(first ? "" : ",\n") + "      {\"request\": " + quote(name) +
            ", \"result\": " + number(call.result) + ", \"errno\": " + number(call.error) +
            ", \"returned_length\": " + number(call.length) + ", \"header\": " +
            (call.result == 0 ? header_text(buffer, call.length) : "null") + "}");
        first = false;
    };
    // Lengths that are and are not a multiple of 16, below, at and above the
    // 592 bytes of the SVE format, and the boundaries inside the record
    // (the header, every Z register, every P register, FFR).
    for (size_t length : {0ul, 1ul, 8ul, 15ul, 16ul, 17ul, 31ul, 32ul, 48ul, 100ul, 528ul, 544ul,
             560ul, 576ul, 591ul, 592ul, 593ul, 608ul, 4096ul, 65536ul})
        get_record(
            "buffer of " + std::to_string(length) + " bytes", child, NT_ARM_SVE, length, false);
    get_record("a null buffer pointer", child, NT_ARM_SVE, 100, true);
    get_record("a note type the kernel does not define", child, 0x4ff, 100, false);
    get_record("note type 0", child, 0, 100, false);
    get_record("a process that does not exist", 0x7ffffff0, NT_ARM_SVE, 100, false);
    get_record("this process, which is not traced", getpid(), NT_ARM_SVE, 100, false);
    put("\n    ],\n");
    kill(child, SIGKILL);
    int status = 0;
    waitpid(child, &status, 0);

    struct Write {
        const char* name;
        std::function<void(user_sve_header&)> edit;
        size_t length;  // the iov_len of the request; 0 is a request for no bytes
        bool null;
        bool fill = false;  // the register part of the buffer holds fill_byte
    };
    const uint8_t fill_byte = 0xa5;
    const unsigned vq = 1;
    const size_t whole = SVE_PT_SIZE(vq, SVE_PT_REGS_SVE);
    const std::vector<Write> writes = {
        {"the header alone, in FPSIMD format",
            [](user_sve_header& h) {
                h.flags = (h.flags & ~SVE_PT_REGS_MASK) | SVE_PT_REGS_FPSIMD;
            },
            sizeof(user_sve_header), false},
        {"the header alone, in SVE format",
            [](user_sve_header& h) { h.flags = (h.flags & ~SVE_PT_REGS_MASK) | SVE_PT_REGS_SVE; },
            sizeof(user_sve_header), false},
        {"SVE format, registers cut short",
            [](user_sve_header& h) { h.flags = (h.flags & ~SVE_PT_REGS_MASK) | SVE_PT_REGS_SVE; },
            sizeof(user_sve_header) + 100, false},
        {"SVE format, the whole record",
            [](user_sve_header& h) { h.flags = (h.flags & ~SVE_PT_REGS_MASK) | SVE_PT_REGS_SVE; },
            whole, false},
        {"fewer bytes than a header", [](user_sve_header&) {}, 8, false},
        {"no bytes", [](user_sve_header&) {}, 0, false},
        {"a header and 8 bytes",
            [](user_sve_header& h) { h.flags = (h.flags & ~SVE_PT_REGS_MASK) | SVE_PT_REGS_SVE; },
            sizeof(user_sve_header) + 8, false, true},
        {"SVE format, 32 bytes: the header and Z0",
            [](user_sve_header& h) { h.flags = (h.flags & ~SVE_PT_REGS_MASK) | SVE_PT_REGS_SVE; },
            32, false, true},
        {"SVE format, 528 bytes: the header and every Z",
            [](user_sve_header& h) { h.flags = (h.flags & ~SVE_PT_REGS_MASK) | SVE_PT_REGS_SVE; },
            528, false, true},
        {"SVE format, 544 bytes: through P7",
            [](user_sve_header& h) { h.flags = (h.flags & ~SVE_PT_REGS_MASK) | SVE_PT_REGS_SVE; },
            544, false, true},
        {"SVE format, 560 bytes: through P15",
            [](user_sve_header& h) { h.flags = (h.flags & ~SVE_PT_REGS_MASK) | SVE_PT_REGS_SVE; },
            560, false, true},
        {"SVE format, 576 bytes: through FFR",
            [](user_sve_header& h) { h.flags = (h.flags & ~SVE_PT_REGS_MASK) | SVE_PT_REGS_SVE; },
            576, false, true},
        {"SVE format, 608 bytes: past the record",
            [](user_sve_header& h) { h.flags = (h.flags & ~SVE_PT_REGS_MASK) | SVE_PT_REGS_SVE; },
            608, false, true},
        {"SVE format, 592 bytes filled",
            [](user_sve_header& h) { h.flags = (h.flags & ~SVE_PT_REGS_MASK) | SVE_PT_REGS_SVE; },
            whole, false, true},
        {"FPSIMD format, 32 bytes: the header and V0",
            [](user_sve_header& h) {
                h.flags = (h.flags & ~SVE_PT_REGS_MASK) | SVE_PT_REGS_FPSIMD;
            },
            32, false, true},
        {"FPSIMD format, 528 bytes filled",
            [](user_sve_header& h) {
                h.flags = (h.flags & ~SVE_PT_REGS_MASK) | SVE_PT_REGS_FPSIMD;
            },
            528, false, true},
        {"a null buffer pointer", [](user_sve_header&) {}, sizeof(user_sve_header), true},
        {"vector length 0", [](user_sve_header& h) { h.vl = 0; }, sizeof(user_sve_header), false},
        {"vector length 1", [](user_sve_header& h) { h.vl = 1; }, sizeof(user_sve_header), false},
        {"vector length 15", [](user_sve_header& h) { h.vl = 15; }, sizeof(user_sve_header), false},
        {"vector length 17", [](user_sve_header& h) { h.vl = 17; }, sizeof(user_sve_header), false},
        {"vector length 32", [](user_sve_header& h) { h.vl = 32; }, sizeof(user_sve_header), false},
        {"vector length 8192", [](user_sve_header& h) { h.vl = 8192; }, sizeof(user_sve_header),
            false},
        {"vector length 65535", [](user_sve_header& h) { h.vl = 0xffff; }, sizeof(user_sve_header),
            false},

        {"inherit flag", [](user_sve_header& h) { h.flags |= SVE_PT_VL_INHERIT; },
            sizeof(user_sve_header), false},
        {"for-the-next-exec flag", [](user_sve_header& h) { h.flags |= SVE_PT_VL_ONEXEC; },
            sizeof(user_sve_header), false},
        {"a flag bit the kernel does not define", [](user_sve_header& h) { h.flags |= 0x8; },
            sizeof(user_sve_header), false},
        {"the high flag bit", [](user_sve_header& h) { h.flags |= 0x8000; },
            sizeof(user_sve_header), false},
        {"a size field that lies", [](user_sve_header& h) { h.size = 12345; },
            sizeof(user_sve_header), false},
        {"a maximum-length field that lies", [](user_sve_header& h) { h.max_vl = 4096; },
            sizeof(user_sve_header), false},
    };
    put("    \"set\": [\n");
    first = true;
    for (const Write& write : writes) {
        pid_t target = stopped_child(shared);
        if (target < 0)
            continue;
        std::fill(buffer.begin(), buffer.end(), 0);
        RegsetCall read = regset_call(PTRACE_GETREGSET, target, NT_ARM_SVE, buffer, 65536, false);
        user_sve_header* header = reinterpret_cast<user_sve_header*>(buffer.data());
        write.edit(*header);
        if (write.fill) {
            // The registers, not FPSR and FPCR (a garbage control register
            // would change what the child can do).
            const size_t end = (header->flags & SVE_PT_REGS_MASK) == SVE_PT_REGS_SVE
                ? sizeof(user_sve_header) + 32 * 16 + 16 * 2 + 16
                : sizeof(user_sve_header) + 32 * 16;
            std::fill(buffer.begin() + sizeof(user_sve_header), buffer.begin() + end, fill_byte);
        }
        RegsetCall call =
            regset_call(PTRACE_SETREGSET, target, NT_ARM_SVE, buffer, write.length, write.null);
        std::vector<uint8_t> after(65536);
        RegsetCall again = regset_call(PTRACE_GETREGSET, target, NT_ARM_SVE, after, 65536, false);
        finish_child(target);
        bool z_kept = true, p_zero = true;
        unsigned z_filled = 0, p_filled = 0;
        for (unsigned n = 0; n < 32; ++n) {
            z_kept = z_kept && !memcmp(shared->z[n], pattern_z[n], 16);
            bool filled = true;
            for (unsigned b = 0; b < 16; ++b)
                filled = filled && shared->z[n][b] == fill_byte;
            z_filled += filled;
        }
        for (unsigned n = 0; n < 16; ++n) {
            p_zero = p_zero && shared->p[n][0] == 0 && shared->p[n][1] == 0;
            p_filled += shared->p[n][0] == fill_byte && shared->p[n][1] == fill_byte;
        }
        put(std::string(first ? "" : ",\n") + "      {\"write\": " + quote(write.name) +
            ", \"initial_read\": " + number(read.result) + ", \"result\": " + number(call.result) +
            ", \"errno\": " + number(call.error) + ", \"header_after\": " +
            (again.result == 0 ? header_text(after, again.length) : "null") +
            ", \"child_resumed\": " + number(shared->done) + ", \"z_unchanged\": " +
            (z_kept ? "true" : "false") + ", \"p_all_zero\": " + (p_zero ? "true" : "false") +
            ", \"z_filled\": " + number(z_filled) + ", \"p_filled\": " + number(p_filled) +
            ", \"ffr\": " + bytes_hex(shared->ffr, 2) + "}");
        first = false;
    }
    put("\n    ]\n  },\n");
    munmap(shared, sizeof(Shared));
}

}  // namespace

int main(int argc, char** argv) {
    if (argc > 1 && !strcmp(argv[1], "--report-vl")) {
        printf("%s", hex(prctl(PR_SVE_GET_VL)).c_str());
        return 0;
    }
    alarm(240);
    code_page = static_cast<uint8_t*>(mmap(
        nullptr, 4096, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    struct sigaction action;
    memset(&action, 0, sizeof action);
    action.sa_handler = on_sigill;
    sigaction(SIGILL, &action, nullptr);

    put("{\n  \"schema\": 1,\n");
    put("  \"machine\": \"an arm64 Linux host with SVE2 (Neoverse V2)\",\n");
    {
        char release[256] = "";
        FILE* file = fopen("/proc/sys/kernel/osrelease", "r");
        if (file) {
            if (fgets(release, sizeof release, file))
                release[strcspn(release, "\n")] = 0;
            fclose(file);
        }
        put("  \"kernel_release\": " + quote(release) + ",\n");
    }
    cpuinfo();
    auxiliary_vector();
    system_registers();
    fp_control();
    vector_length_controls();
    vector_length_inheritance();
    signal_frames();
    state_after_system_call();
    signal_return();
    ptrace_sets();
    ptrace_refusals();
    put("  \"end\": true\n}\n");
    fwrite(out.data(), 1, out.size(), stdout);
    return 0;
}
