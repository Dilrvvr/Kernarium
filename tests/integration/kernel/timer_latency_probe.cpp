// SPDX-License-Identifier: GPL-2.0-or-later
//
// Guest timer latency probe (tests/integration/android/run_android_timer_latency.py).
// It uses no C library. One spinner of the SCHED_IDLE policy runs on every
// eligible CPU, so that no CPU goes idle while the main thread, pinned to the
// first of them, arms timers and waits for them. Every deadline and stamp is
// CLOCK_MONOTONIC, the clock the kernel trace is taken on.
//
// usage: timer_latency_probe [reps] [syscall|compute]
//
// Output, one line each:
//   P <tid> <cpus>
//   S <rep> <kind> <index> <deadline> <stamp> <count> <uncertainty>
//   E <reps> <cpus>
// P follows once every spinner has reported that it holds its CPU and policy,
// and E only when every one of them still ran at the end.
// Times are in nanoseconds. <kind> is 0 timerfd one-shot, 1 timerfd periodic,
// 2 nanosleep, 3 setitimer one-shot, 4 setitimer periodic. <uncertainty> is
// the width of the window the deadline was read in (0 when the deadline is an
// absolute argument, -1 when the interval timer could not be read and the
// deadline is the one implied by the previous one).
//
// tests/tooling/android/timer_probe_shim.cpp builds this file for the host, on
// a stand-in for the system calls, to check the handling of the spinners.

using u64 = unsigned long;

namespace {

constexpr long sys_read = 63, sys_write = 64, sys_close = 57, sys_ppoll = 73, sys_exit = 93,
               sys_clock_nanosleep = 115, sys_clock_gettime = 113, sys_setaffinity = 122,
               sys_getaffinity = 123, sys_setscheduler = 119, sys_kill = 129, sys_sigprocmask = 135,
               sys_sigtimedwait = 137, sys_getppid = 173, sys_gettid = 178, sys_clone = 220,
               sys_wait4 = 260, sys_setitimer = 103, sys_getitimer = 102, sys_timerfd_create = 85,
               sys_timerfd_settime = 86, sys_pipe2 = 59;
constexpr long clock_monotonic = 1, sig_alarm = 14, sig_child = 17, sig_kill = 9, sched_idle = 5,
               abs_time = 1, nonblock = 04000, error_again = 11, no_hang = 1;
constexpr long second = 1000000000, millisecond = 1000000, microsecond = 1000;
constexpr long period = 11 * millisecond;
constexpr long ready_limit = 5 * second;
constexpr int samples = 96, max_cpus = 64;
constexpr u64 alarm_set = 1UL << (sig_alarm - 1);

#ifdef TIMER_PROBE_HOST_TEST
extern "C" long probe_test_call(long number, long a, long b, long c, long d, long e);

long call(long number, long a = 0, long b = 0, long c = 0, long d = 0, long e = 0) {
    return probe_test_call(number, a, b, c, d, e);
}
#else
long call(long number, long a = 0, long b = 0, long c = 0, long d = 0, long e = 0) {
    register long x0 asm("x0") = a;
    register long x1 asm("x1") = b;
    register long x2 asm("x2") = c;
    register long x3 asm("x3") = d;
    register long x4 asm("x4") = e;
    register long x8 asm("x8") = number;
    asm volatile("svc 0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x8) : "memory");
    return x0;
}
#endif

template <typename T> long address(T* pointer) {
    return reinterpret_cast<long>(pointer);
}

struct TimeSpec {
    long seconds;
    long fraction;
};
struct IntervalTimer {
    TimeSpec period;
    TimeSpec first;
};
struct PollEntry {
    int descriptor;
    short events;
    short returned;
};

long spinners[max_cpus];
int spinner_count;

[[noreturn]] void finish(int status) {
    for (int i = 0; i < spinner_count; ++i) {
        call(sys_kill, spinners[i], sig_kill);
        int child = 0;
        call(sys_wait4, spinners[i], address(&child));
    }
    call(sys_exit, status);
    __builtin_unreachable();
}

void require(bool condition, int code) {
    if (!condition)
        finish(code);
}

TimeSpec nanoseconds(long value) {
    return {value / second, value % second};
}
TimeSpec microseconds(long value) {
    return {value / second, value % second / microsecond};
}
long from_microseconds(const TimeSpec& value) {
    return value.seconds * second + value.fraction * microsecond;
}

long now() {
    TimeSpec out;
    require(call(sys_clock_gettime, clock_monotonic, address(&out)) == 0, 10);
    return out.seconds * second + out.fraction;
}

char* append(char* out, long value) {
    if (value < 0) {
        *out++ = '-';
        value = -value;
    }
    char reverse[24];
    int size = 0;
    do {
        reverse[size++] = char('0' + value % 10);
        value /= 10;
    } while (value);
    while (size)
        *out++ = reverse[--size];
    return out;
}

void emit(char tag, const long* values, int count) {
    char line[200];
    char* end = line;
    *end++ = tag;
    for (int i = 0; i < count; ++i) {
        *end++ = ' ';
        end = append(end, values[i]);
    }
    *end++ = '\n';
    require(call(sys_write, 1, address(line), end - line) == end - line, 11);
}

void row(long rep, long kind, long index, long deadline, long stamp, long count, long uncertainty) {
    const long values[] = {rep, kind, index, deadline, stamp, count, uncertainty};
    emit('S', values, 7);
}

long delay_of(int index, bool sleeping) {
    constexpr long delays[] = {600 * microsecond, 2 * millisecond, 7 * millisecond};
    return sleeping && index % 3 == 0 ? 500 * microsecond : delays[index % 3];
}

void timerfd_rows(long rep, bool periodic) {
    const long kind = periodic ? 1 : 0;
    const long descriptor = call(sys_timerfd_create, clock_monotonic, nonblock);
    require(descriptor >= 0, 12);
    long due = 0;
    for (int i = 0; i < samples; ++i) {
        if (!periodic || i == 0) {
            due = now() + (periodic ? period : delay_of(i, false));
            const IntervalTimer timer{nanoseconds(periodic ? period : 0), nanoseconds(due)};
            require(call(sys_timerfd_settime, descriptor, abs_time, address(&timer)) == 0, 13);
        }
        PollEntry entry{static_cast<int>(descriptor), 1, 0};
        const TimeSpec timeout{2, 0};
        require(call(sys_ppoll, address(&entry), 1, address(&timeout)) == 1, 14);
        const long stamp = now();
        u64 expirations = 0, duplicate = 0;
        require(call(sys_read, descriptor, address(&expirations), sizeof(expirations)) ==
                sizeof(expirations),
            15);
        if (!periodic)
            require(
                call(sys_read, descriptor, address(&duplicate), sizeof(duplicate)) == -error_again,
                16);
        row(rep, kind, i, due, stamp, static_cast<long>(expirations), 0);
        due += period * static_cast<long>(expirations);
    }
    require(call(sys_close, descriptor) == 0, 17);
}

void sleep_rows(long rep) {
    for (int i = 0; i < samples; ++i) {
        const long due = now() + delay_of(i, true);
        const TimeSpec request = nanoseconds(due);
        require(call(sys_clock_nanosleep, clock_monotonic, abs_time, address(&request)) == 0, 18);
        row(rep, 2, i, due, now(), 1, 0);
    }
}

struct Deadline {
    long time;
    long uncertainty;
};

// The kernel's own next expiry of ITIMER_REAL.  The remaining time it reports
// counts from the moment of the reading, which lies between the stamps around
// the call, and is cut to whole microseconds.  Each further reading narrows the
// window the expiry lies in, so a stall during one reading does not matter.  An
// expired one-shot timer, or a periodic one whose signal is still pending, has
// no expiry left to read.
Deadline read_interval(long fallback) {
    long low = 0, high = 0;
    for (int attempt = 0; attempt < 8; ++attempt) {
        IntervalTimer value{};
        const long before = now();
        require(call(sys_getitimer, 0, address(&value)) == 0, 19);
        const long after = now();
        const long remaining = from_microseconds(value.first);
        if (remaining == 0)
            break;
        const long first = before + remaining, last = after + remaining + microsecond;
        if (low == 0 || first > low)
            low = first;
        if (high == 0 || last < high)
            high = last;
        if (high - low <= 10 * microsecond)
            break;
    }
    if (low == 0)
        return {fallback, -1};
    return {low + (high - low) / 2, high - low};
}

void interval_rows(long rep, bool periodic) {
    const long kind = periodic ? 4 : 3;
    const TimeSpec timeout{2, 0}, no_wait{0, 0};
    Deadline due{0, 0};
    for (int i = 0; i < samples; ++i) {
        if (!periodic || i == 0) {
            const long delay = periodic ? period : delay_of(i, false);
            const IntervalTimer timer{microseconds(periodic ? period : 0), microseconds(delay)};
            const long before = now();
            require(call(sys_setitimer, 0, address(&timer)) == 0, 20);
            due = read_interval(before + delay);
        }
        require(call(sys_sigtimedwait, address(&alarm_set), 0, address(&timeout),
                    sizeof(alarm_set)) == sig_alarm,
            21);
        const long stamp = now();
        row(rep, kind, i, due.time, stamp, 1, due.uncertainty);
        if (periodic) {
            // Dequeuing the signal rearmed the timer: ask the kernel when
            // it expires next.
            const long elapsed = stamp - due.time;
            const long skipped = (elapsed < 0 ? 0 : elapsed) / period + 1;
            due = read_interval(due.time + skipped * period);
        } else {
            require(call(sys_sigtimedwait, address(&alarm_set), 0, address(&no_wait),
                        sizeof(alarm_set)) == -error_again,
                22);
        }
    }
    const IntervalTimer disabled{};
    require(call(sys_setitimer, 0, address(&disabled)) == 0, 23);
    call(sys_sigtimedwait, address(&alarm_set), 0, address(&no_wait), sizeof(alarm_set));
}

[[noreturn]] void spin(bool compute) {
    if (compute)
        for (volatile u64 counter = 0;; counter = counter + 1) {
        }
    for (;;)
        call(sys_getppid);
}

// Waits, no longer than ready_limit, for a byte from every spinner.
void wait_for_spinners(int descriptor, long count) {
    const long limit = now() + ready_limit;
    long ready = 0;
    while (ready < count) {
        const long left = limit - now();
        require(left > 0, 31);
        PollEntry entry{descriptor, 1, 0};
        const TimeSpec timeout = nanoseconds(left);
        require(call(sys_ppoll, address(&entry), 1, address(&timeout)) == 1, 31);
        char bytes[max_cpus];
        const long got = call(sys_read, descriptor, address(bytes), count - ready);
        require(got > 0, 31);
        ready += got;
    }
}

// A spinner that ended no longer keeps its CPU busy: the run gives no evidence.
void check_spinners() {
    int status = 0;
    require(call(sys_wait4, -1, address(&status), no_hang) == 0, 32);
}

long parse(const char* text) {
    long value = 0;
    for (; *text >= '0' && *text <= '9'; ++text)
        value = value * 10 + (*text - '0');
    return value;
}

}  // namespace

extern "C" [[noreturn]] void probe_main(long* stack) {
    const long argument_count = stack[0];
    char** arguments = reinterpret_cast<char**>(stack + 1);
    const long reps = argument_count > 1 ? parse(arguments[1]) : 1;
    const bool compute = argument_count > 2 && arguments[2][0] == 'c';

    u64 eligible = 0;
    require(call(sys_getaffinity, 0, sizeof(eligible), address(&eligible)) > 0, 24);
    require(eligible != 0 && reps > 0, 25);
    long cpus = 0;
    int ready[2] = {-1, -1};
    require(call(sys_pipe2, address(ready)) == 0, 31);
    for (u64 remaining = eligible; remaining; remaining &= remaining - 1) {
        const u64 cpu = remaining & -remaining;
        const long pid = call(sys_clone, sig_child);
        require(pid >= 0, 26);
        if (!pid) {
            spinner_count = 0;
            const int priority = 0;
            require(call(sys_setaffinity, 0, sizeof(cpu), address(&cpu)) == 0, 27);
            require(call(sys_setscheduler, 0, sched_idle, address(&priority)) == 0, 28);
            const char report = 'r';
            require(call(sys_write, ready[1], address(&report), 1) == 1, 31);
            spin(compute);
        }
        spinners[spinner_count++] = pid;
        ++cpus;
    }
    const u64 first = eligible & -eligible;
    require(call(sys_setaffinity, 0, sizeof(first), address(&first)) == 0, 29);
    require(call(sys_sigprocmask, 0, address(&alarm_set), 0, sizeof(alarm_set)) == 0, 30);
    wait_for_spinners(ready[0], cpus);
    const long header[] = {call(sys_gettid), cpus};
    emit('P', header, 2);
    for (long rep = 0; rep < reps; ++rep) {
        check_spinners();
        timerfd_rows(rep, false);
        check_spinners();
        timerfd_rows(rep, true);
        check_spinners();
        sleep_rows(rep);
        check_spinners();
        interval_rows(rep, false);
        check_spinners();
        interval_rows(rep, true);
    }
    check_spinners();
    const long trailer[] = {reps, cpus};
    emit('E', trailer, 2);
    finish(0);
}

#ifndef TIMER_PROBE_HOST_TEST
asm(".global _start\n"
    ".type _start, %function\n"
    "_start:\n"
    "    mov x0, sp\n"
    "    and sp, x0, #-16\n"
    "    b probe_main\n");
#endif
