// SPDX-License-Identifier: GPL-2.0-or-later
// Freestanding arm64/Linux /init of guest-console-host.
//
// It prints "CONSOLE_HOST ready" and then sleeps until the host stops the
// guest, which reaches it only through its management console. With
// console_host.hold=1 on the command line it first holds the guest's freezer:
// it mounts a FUSE file system that it serves itself, lets a child stat a file
// there, reads the request and never answers it, so the child can neither
// freeze nor be woken, and prints "CONSOLE_HOST held". A suspend of that guest
// does not finish until a wake ends it.

namespace {

constexpr long nr_mkdirat = 34;
constexpr long nr_mount = 40;
constexpr long nr_openat = 56;
constexpr long nr_close = 57;
constexpr long nr_read = 63;
constexpr long nr_write = 64;
constexpr long nr_newfstatat = 79;
constexpr long nr_nanosleep = 101;
constexpr long nr_clone = 220;

constexpr long at_fdcwd = -100;
constexpr long o_rdonly = 0;
constexpr long o_rdwr = 2;
constexpr long sigchld = 17;
constexpr unsigned int fuse_init = 26;

inline long sys(long number, long a0 = 0, long a1 = 0, long a2 = 0, long a3 = 0, long a4 = 0) {
    register long x8 __asm__("x8") = number;
    register long x0 __asm__("x0") = a0;
    register long x1 __asm__("x1") = a1;
    register long x2 __asm__("x2") = a2;
    register long x3 __asm__("x3") = a3;
    register long x4 __asm__("x4") = a4;
    __asm__ volatile("svc #0"
        : "+r"(x0)
        : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4)
        : "memory", "cc");
    return x0;
}

template <typename T> long ptr(T* p) {
    return reinterpret_cast<long>(p);
}

long console = -1;

unsigned long length(const char* s) {
    unsigned long n = 0;
    while (s[n])
        n++;
    return n;
}

void out(const char* s) {
    sys(nr_write, console, ptr(s), static_cast<long>(length(s)));
}

[[noreturn]] void sleep_forever() {
    const long request[2] = {3600, 0};
    for (;;)
        sys(nr_nanosleep, ptr(request), 0);
}

[[noreturn]] void give_up(const char* what) {
    out("CONSOLE_HOST failed: ");
    out(what);
    out("\n");
    sleep_forever();
}

bool contains(const char* text, unsigned long size, const char* word) {
    const unsigned long wanted = length(word);
    for (unsigned long at = 0; at + wanted <= size; ++at) {
        unsigned long same = 0;
        while (same < wanted && text[at + same] == word[same])
            ++same;
        if (same == wanted)
            return true;
    }
    return false;
}

bool hold_asked() {
    static char cmdline[4096];
    const long fd = sys(nr_openat, at_fdcwd, ptr("/proc/cmdline"), o_rdonly);
    if (fd < 0)
        give_up("no /proc/cmdline");
    const long size = sys(nr_read, fd, ptr(cmdline), sizeof(cmdline));
    sys(nr_close, fd);
    return size > 0 && contains(cmdline, static_cast<unsigned long>(size), "console_host.hold=1");
}

/* The wire layout of <linux/fuse.h>'s INIT reply, protocol 7. */
struct FuseInitReply {
    unsigned int length;
    int error;
    unsigned long long unique;
    unsigned int major;
    unsigned int minor;
    unsigned int unused_before_max_write[3];
    unsigned int max_write;
    unsigned int unused_after_max_write[10];
};

static_assert(sizeof(FuseInitReply) == 16 + 64);

/* Every FUSE request is read into this, which is larger than the kernel asks
 * for with a max_write of one page. */
alignas(8) char request[1U << 17];

template <typename T> T request_field(unsigned long offset) {
    T value;
    __builtin_memcpy(&value, request + offset, sizeof(value));
    return value;
}

void hold_the_freezer() {
    const long fd = sys(nr_openat, at_fdcwd, ptr("/dev/fuse"), o_rdwr);
    if (fd < 0 || fd > 9)
        give_up("no /dev/fuse");
    static char options[] = "fd=0,rootmode=40000,user_id=0,group_id=0";
    options[3] = static_cast<char>('0' + fd);
    sys(nr_mkdirat, at_fdcwd, ptr("/hold"), 0755);
    if (sys(nr_mount, ptr("hold"), ptr("/hold"), ptr("fuse"), 0, ptr(options)) != 0)
        give_up("no FUSE mount");
    if (sys(nr_read, fd, ptr(request), sizeof(request)) < 48 ||
        request_field<unsigned int>(4) != fuse_init)
        give_up("no FUSE INIT");
    const unsigned int minor = request_field<unsigned int>(44);
    static FuseInitReply reply;
    reply.length = sizeof(reply);
    reply.unique = request_field<unsigned long long>(8);
    reply.major = 7;
    reply.minor = minor < 31 ? minor : 31;
    reply.max_write = 4096;
    if (sys(nr_write, fd, ptr(&reply), sizeof(reply)) != static_cast<long>(sizeof(reply)))
        give_up("FUSE INIT refused");
    const long child = sys(nr_clone, sigchld, 0, 0, 0, 0);
    if (child == 0) {
        /* The child keeps no descriptor, so the connection is this task's
		 * alone. */
        sys(nr_close, fd);
        static char status[256];
        sys(nr_newfstatat, at_fdcwd, ptr("/hold/x"), ptr(status), 0);
        sleep_forever();
    }
    if (child < 0)
        give_up("no child");
    if (sys(nr_read, fd, ptr(request), sizeof(request)) <= 0)
        give_up("no request from the child");
    out("CONSOLE_HOST held\n");
}

} // namespace

extern "C" [[noreturn]] void _start() {
    sys(nr_mkdirat, at_fdcwd, ptr("/dev"), 0755);
    sys(nr_mkdirat, at_fdcwd, ptr("/proc"), 0755);
    sys(nr_mount, ptr("devtmpfs"), ptr("/dev"), ptr("devtmpfs"), 0, 0);
    sys(nr_mount, ptr("proc"), ptr("/proc"), ptr("proc"), 0, 0);
    console = sys(nr_openat, at_fdcwd, ptr("/dev/console"), o_rdwr);
    if (hold_asked())
        hold_the_freezer();
    out("CONSOLE_HOST ready\n");
    sleep_forever();
}
