// SPDX-License-Identifier: Apache-2.0
//
// The native half of the WebView renderer probe (webview_renderer_apk.py).
//
// Chromium keeps the lock word of every discardable shared-memory segment in the first bytes of the segment's
// mapping, and the application process (the browser side of an Android WebView) and the isolated renderer map the
// same memfd. This library lets the application watch its own side of those words: a thread started when the
// library loads scans the process's own mappings for Chromium's shared-memory regions (memfds named
// "shared_memory/<id>") about every 100 ms and, between two scans, reads the words of the regions it found as fast
// as it can. It logs, to the platform log under the tag "WRLockWord", the first 16 bytes of each region whenever
// they change, and when a region appears or goes. A line reads
//
//   WRLockWord new|changed|gone ptr=<4|8> map=<start>-<end> name=<mapping name> bytes=<16 bytes as hex, in memory order>
//
// so a segment that one side purges shows the bytes before and after. Memory is read through a pipe (write()
// copies from the user address and answers EFAULT for an unmapped one), so a region that goes between the scan
// and the read cannot fault the process.
//
// No Android or bionic header is included: the library is built freestanding with a host compiler.

#include <stddef.h>
#include <stdint.h>

extern "C" {
int probe_open(const char*, int, ...) __asm__("open");
int probe_close(int) __asm__("close");
long probe_read(int, void*, size_t) __asm__("read");
long probe_write(int, const void*, size_t) __asm__("write");
int probe_pipe(int*) __asm__("pipe");
int probe_yield() __asm__("sched_yield");
int probe_clock(int, void*) __asm__("clock_gettime");
int probe_snprintf(char*, size_t, const char*, ...) __asm__("snprintf");
int probe_log(int, const char*, const char*) __asm__("__android_log_write");
int probe_thread(unsigned long*, const void*, void* (*)(void*), void*) __asm__("pthread_create");
int probe_detach(unsigned long) __asm__("pthread_detach");
}

namespace {

constexpr int kLogInfo = 4;
constexpr const char* kTag = "WRLockWord";
constexpr size_t kMapsBytes = 2u << 20;
constexpr int kMaxRegions = 1024;
constexpr size_t kWordBytes = 16;
constexpr size_t kMinimumRegion =
    0x4000; // a discardable segment is at least a header page and its data
constexpr long kScanMilliseconds = 100;
constexpr int kPollsPerClockRead = 20;
constexpr int kMonotonicClock = 1;
constexpr const char* kSharedMemory = "/memfd:shared_memory/";

struct Region {
    uintptr_t start;
    uintptr_t end;
    unsigned char bytes[kWordBytes];
    bool readable;
    bool seen; // in the scan being made
    bool used;
    char name[64];
};

char g_maps[kMapsBytes];
Region g_regions[kMaxRegions];
int g_pipe[2] = {-1, -1};

void emit(const char* what, const Region& region) {
    char hex[kWordBytes * 2 + 1];
    for (size_t i = 0; i < kWordBytes; ++i) {
        static const char digits[] = "0123456789abcdef";
        hex[2 * i] = region.readable ? digits[region.bytes[i] >> 4] : '?';
        hex[2 * i + 1] = region.readable ? digits[region.bytes[i] & 15] : '?';
    }
    hex[sizeof hex - 1] = '\0';
    char line[256];
    probe_snprintf(line, sizeof line, "%s ptr=%d map=%lx-%lx name=%s bytes=%s", what,
        static_cast<int>(sizeof(void*)), static_cast<unsigned long>(region.start),
        static_cast<unsigned long>(region.end), region.name, hex);
    probe_log(kLogInfo, kTag, line);
}

// The first 16 bytes at `address`, or false when the kernel cannot copy them.
bool peek(uintptr_t address, unsigned char* out) {
    if (probe_write(g_pipe[1], reinterpret_cast<const void*>(address), kWordBytes) !=
        static_cast<long>(kWordBytes)) {
        return false;
    }
    size_t have = 0;
    while (have < kWordBytes) {
        const long got = probe_read(g_pipe[0], out + have, kWordBytes - have);
        if (got <= 0) {
            return false;
        }
        have += static_cast<size_t>(got);
    }
    return true;
}

uintptr_t parse_hex(const char*& p) {
    uintptr_t value = 0;
    for (;; ++p) {
        const char c = *p;
        unsigned digit;
        if (c >= '0' && c <= '9') {
            digit = static_cast<unsigned>(c - '0');
        } else if (c >= 'a' && c <= 'f') {
            digit = static_cast<unsigned>(c - 'a') + 10;
        } else {
            return value;
        }
        value = value << 4 | digit;
    }
}

bool starts_with(const char* text, const char* prefix) {
    for (; *prefix != '\0'; ++text, ++prefix) {
        if (*text != *prefix) {
            return false;
        }
    }
    return true;
}

Region* find(uintptr_t start) {
    Region* free_slot = nullptr;
    for (Region& region : g_regions) {
        if (region.used && region.start == start) {
            return &region;
        }
        if (!region.used && free_slot == nullptr) {
            free_slot = &region;
        }
    }
    return free_slot;
}

void scan() {
    const int fd = probe_open("/proc/self/maps", 0);
    if (fd < 0) {
        return;
    }
    size_t size = 0;
    while (size + 1 < kMapsBytes) {
        const long got = probe_read(fd, g_maps + size, kMapsBytes - 1 - size);
        if (got <= 0) {
            break;
        }
        size += static_cast<size_t>(got);
    }
    probe_close(fd);
    g_maps[size] = '\0';
    for (Region& region : g_regions) {
        region.seen = false;
    }
    for (const char* line = g_maps; *line != '\0';) {
        const char* end = line;
        while (*end != '\0' && *end != '\n') {
            ++end;
        }
        const char* p = line;
        const uintptr_t start = parse_hex(p);
        const uintptr_t stop = (++p, parse_hex(p));
        const char* name = p;
        while (name < end && *name != '/') {
            ++name;
        }
        // Chromium's shared memory is a memfd named "shared_memory/<id>": the mapping is "/memfd:shared_memory/<id> (deleted)".
        if (name < end && starts_with(name, kSharedMemory) && stop - start >= kMinimumRegion) {
            Region* region = find(start);
            if (region != nullptr) {
                unsigned char now[kWordBytes] = {};
                const bool readable = peek(start, now);
                bool changed = false;
                const char* what = "changed";
                if (!region->used) {
                    region->used = true;
                    region->start = start;
                    region->readable = !readable;
                    what = "new";
                    changed = true;
                    size_t length = 0;
                    for (; name + length < end && length + 1 < sizeof region->name; ++length) {
                        region->name[length] = name[length] == ' ' ? '_' : name[length];
                    }
                    region->name[length] = '\0';
                }
                region->end = stop;
                if (readable != region->readable) {
                    changed = true;
                }
                for (size_t i = 0; i < kWordBytes && readable; ++i) {
                    if (now[i] != region->bytes[i]) {
                        changed = true;
                    }
                    region->bytes[i] = now[i];
                }
                region->readable = readable;
                region->seen = true;
                if (changed) {
                    emit(what, *region);
                }
            }
        }
        line = *end == '\n' ? end + 1 : end;
    }
    for (Region& region : g_regions) {
        if (region.used && !region.seen) {
            emit("gone", region);
            region.used = false;
        }
    }
}

// Looks at the words of the regions the last scan found, without scanning the mappings again.
void poll() {
    for (Region& region : g_regions) {
        if (!region.used || !region.seen) {
            continue;
        }
        unsigned char now[kWordBytes] = {};
        const bool readable = peek(region.start, now);
        bool changed = readable != region.readable;
        for (size_t i = 0; i < kWordBytes && readable; ++i) {
            changed = changed || now[i] != region.bytes[i];
            region.bytes[i] = now[i];
        }
        region.readable = readable;
        if (changed) {
            emit("changed", region);
        }
    }
}

int64_t now_milliseconds() {
    struct Timespec {
        long seconds;
        long nanoseconds;
    } now = {};
    probe_clock(kMonotonicClock, &now);
    // `long` is 32 bits in the 32-bit build: the product must not be formed in it.
    return static_cast<int64_t>(now.seconds) * 1000 + now.nanoseconds / 1000000;
}

void* watch(void*) {
    for (;;) {
        scan();
        // A purge zeroes a word and the browser unmaps the region right after, so the state in between lasts a
        // fraction of a millisecond: between two scans the thread reads the words of the regions it found without a
        // pause.
        const int64_t until = now_milliseconds() + kScanMilliseconds;
        while (now_milliseconds() < until) {
            for (int i = 0; i < kPollsPerClockRead; ++i) {
                poll();
                probe_yield();
            }
        }
    }
}

__attribute__((constructor)) void start() {
    if (probe_pipe(g_pipe) != 0) {
        return;
    }
    unsigned long thread = 0;
    if (probe_thread(&thread, nullptr, watch, nullptr) == 0) {
        probe_detach(thread);
    }
}

} // namespace
