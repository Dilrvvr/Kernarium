// SPDX-License-Identifier: Apache-2.0
//
// The native half of the getdents probe (getdents_probe_apk.py).
//
// A 32-bit application that lists a directory with the old getdents system call (ARM number 141, the
// call that predates getdents64) is killed with SIGSYS where the seccomp policy of zygote-spawned
// processes does not allow it. This library makes that call the way such an application does, in the
// application's own process, on a directory descriptor, and reports one "key=value" for each fact, as
// the text its native method returns (the receiver makes it the broadcast's result data):
//
//   pointer_bytes       4 in a 32-bit process
//   control_getdents64  "pass" when getdents64 (217) on the same directory returns its entries: the
//                       directory reads and the policy lets the other call through, so a failure of
//                       the next row is the policy's
//   getdents            "pass" when getdents (141) returns the directory's entries, among them the
//                       name of the process; "error" when the call failed (getdents_errno); "fail" for
//                       any other deviation (getdents_reason)
//   getdents_entries    the number of entries the call returned
//   done                the last entry: its absence means the probe did not get this far
//
// Where the policy traps the call the process ends with SIGSYS (code SYS_SECCOMP) and reports nothing:
// the runner reads the platform's crash report from the log.
//
// No Android or bionic header is included: the library is built freestanding for armv7 with a host
// compiler.

#include <stddef.h>
#include <stdint.h>

extern "C" {
int probe_open(const char*, int, ...) __asm__("open");
int probe_close(int) __asm__("close");
int probe_getpid() __asm__("getpid");
long probe_syscall(long, ...) __asm__("syscall");
int* probe_errno() __asm__("__errno");
int probe_snprintf(char*, size_t, const char*, ...) __asm__("snprintf");
}

namespace {

struct Env {  // _JNIEnv: the only data member is the pointer to the function table
    void* const* functions;
};
using jstring = void*;
using jclass = void*;
constexpr int kNewStringUTF = 167;  // the JNI specification's index of NewStringUTF

constexpr int kOpenRead = 0;
constexpr int kOpenDirectory = 0x4000;     // O_DIRECTORY on ARM
constexpr int kOpenCloseOnExec = 0x80000;  // O_CLOEXEC
constexpr long kGetdents = 141;            // ARM EABI __NR_getdents
constexpr long kGetdents64 = 217;          // ARM EABI __NR_getdents64
constexpr const char* kDirectory = "/proc/self/task";

// What one call of a directory-listing system call returned.
struct Answer {
    int result;   // the call's return value, or -1
    int error;    // errno when it is -1
    int entries;  // the entries the buffer holds (-1: a malformed buffer)
    bool found;   // one of them is the name of this process
};

uint32_t le16(const unsigned char* p) { return static_cast<uint32_t>(p[0]) | static_cast<uint32_t>(p[1]) << 8; }

// Whether `name` is the decimal text of `number`.
bool names_number(const char* name, int number) {
    if (number <= 0 || name[0] == '\0') {
        return false;
    }
    int value = 0;
    for (const char* p = name; *p != '\0'; ++p) {
        if (*p < '0' || *p > '9' || value > 100000000) {
            return false;
        }
        value = value * 10 + (*p - '0');
    }
    return value == number;
}

// Walks the records of a getdents (old: struct linux_dirent) or getdents64 buffer.
void count_entries(const unsigned char* buffer, long size, bool old, int own_process, Answer* answer) {
    const long reclen_offset = old ? 8 : 16;
    const long name_offset = old ? 10 : 19;
    long position = 0;
    while (position + name_offset < size) {
        const long reclen = static_cast<long>(le16(buffer + position + reclen_offset));
        if (reclen < name_offset + 1 || position + reclen > size) {
            answer->entries = -1;
            return;
        }
        ++answer->entries;
        if (names_number(reinterpret_cast<const char*>(buffer + position + name_offset), own_process)) {
            answer->found = true;
        }
        position += reclen;
    }
}

// One call of the given system call on a fresh descriptor of the process's own task directory.
Answer list_directory(long number) {
    Answer answer = {0, 0, 0, false};
    alignas(8) unsigned char buffer[2048];
    const int fd = probe_open(kDirectory, kOpenRead | kOpenDirectory | kOpenCloseOnExec);
    if (fd < 0) {
        answer.result = -1;
        answer.error = *probe_errno();
        return answer;
    }
    const long size = probe_syscall(number, fd, buffer, static_cast<long>(sizeof buffer));
    if (size < 0) {
        answer.result = -1;
        answer.error = *probe_errno();
    } else {
        answer.result = static_cast<int>(size);
        count_entries(buffer, size, number == kGetdents, probe_getpid(), &answer);
    }
    probe_close(fd);
    return answer;
}

bool lists_entries(const Answer& answer) { return answer.result > 0 && answer.entries >= 3 && answer.found; }

// The report: "key=value;" entries in a buffer of the library's own.
struct Report {
    char text[256];
    size_t used = 0;

    void advance(int wrote) {
        if (wrote > 0) {
            used = used + static_cast<size_t>(wrote) < sizeof text ? used + static_cast<size_t>(wrote) : sizeof text - 1;
        }
    }
    void add(const char* key, const char* value) {
        advance(probe_snprintf(text + used, sizeof text - used, "%s=%s;", key, value));
    }
    void add(const char* key, int value) {
        advance(probe_snprintf(text + used, sizeof text - used, "%s=%d;", key, value));
    }
};

Report g_report;

const char* make_report() {
    g_report.used = 0;
    g_report.text[0] = '\0';
    g_report.add("pointer_bytes", static_cast<int>(sizeof(void*)));
    g_report.add("control_getdents64", lists_entries(list_directory(kGetdents64)) ? "pass" : "fail");
    const Answer answer = list_directory(kGetdents);  // a trap ends the process here
    if (answer.result < 0) {
        g_report.add("getdents", "error");
        g_report.add("getdents_errno", answer.error);
    } else {
        g_report.add("getdents", lists_entries(answer) ? "pass" : "fail");
        g_report.add("getdents_entries", answer.entries);
        if (!lists_entries(answer)) {
            g_report.add("getdents_reason", "entries");
        }
    }
    g_report.add("done", 1);
    return g_report.text;
}

}  // namespace

// static native String Probe.run()
extern "C" __attribute__((visibility("default"))) jstring Java_org_example_andarium_getdentsprobe_Probe_run(Env* env,
                                                                                                           jclass) {
    const auto new_string = reinterpret_cast<jstring (*)(Env*, const char*)>(env->functions[kNewStringUTF]);
    return new_string(env, make_report());
}
