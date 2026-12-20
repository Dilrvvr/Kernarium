// SPDX-License-Identifier: GPL-2.0-or-later
//
// The system calls of tests/integration/kernel/timer_latency_probe.cpp, on the
// host, as far as its handling of the spinners needs them
// (test_timer_latency.py).  The probe sees two CPUs.  Its spinners are real
// processes that sleep, and its first timer fails, so that a probe whose
// spinners are in order ends with status 12.
//
// usage: timer_probe_shim [affinity|exit]
//   affinity  the second spinner cannot take its CPU
//   exit      the second spinner ends once it spins

#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <cerrno>
#include <cstdlib>
#include <cstring>

extern "C" [[noreturn]] void probe_main(long* stack);

namespace {

const char* fault = "";
unsigned long mask = 0;
pid_t parent = 0;

struct TimeSpec {
    long seconds;
    long nanoseconds;
};

long status_of(long result) {
    return result < 0 ? -errno : result;
}

}  // namespace

extern "C" long probe_test_call(long number, long a, long b, long c, long, long) {
    switch (number) {
    case 123:  // sched_getaffinity: two CPUs
        *reinterpret_cast<unsigned long*>(c) = 3;
        return sizeof(unsigned long);
    case 220:  // clone
        return status_of(fork());
    case 122:  // sched_setaffinity
        mask = *reinterpret_cast<const unsigned long*>(c);
        return getpid() != parent && mask == 2 && !std::strcmp(fault, "affinity") ? -EINVAL : 0;
    case 59:  // pipe2
        return status_of(pipe(reinterpret_cast<int*>(a)));
    case 63:  // read
        return status_of(read(static_cast<int>(a), reinterpret_cast<void*>(b), c));
    case 64: {  // write
        const long written = status_of(write(static_cast<int>(a), reinterpret_cast<void*>(b), c));
        if (a == 1)
            usleep(300000);  // Long enough for a spinner that ends to be gone.
        return written;
    }
    case 57:  // close
        return status_of(close(static_cast<int>(a)));
    case 73: {  // ppoll
        pollfd entry{};
        std::memcpy(&entry, reinterpret_cast<void*>(a), sizeof(entry));
        const auto* limit = reinterpret_cast<const TimeSpec*>(c);
        return status_of(poll(
            &entry, 1, static_cast<int>(limit->seconds * 1000 + limit->nanoseconds / 1000000)));
    }
    case 260:  // wait4
        return status_of(
            waitpid(static_cast<pid_t>(a), reinterpret_cast<int*>(b), c ? WNOHANG : 0));
    case 129:  // kill
        return status_of(kill(static_cast<pid_t>(a), static_cast<int>(b)));
    case 113: {  // clock_gettime
        timespec now{};
        clock_gettime(CLOCK_MONOTONIC, &now);
        *reinterpret_cast<TimeSpec*>(b) = {now.tv_sec, now.tv_nsec};
        return 0;
    }
    case 173:  // getppid: what a spinner does over and over
        if (!std::strcmp(fault, "exit") && mask == 2)
            _exit(0);
        if (getppid() != parent)
            _exit(0);  // A spinner never outlives its probe.
        usleep(5000);
        return parent;
    case 178:  // gettid
        return getpid();
    case 119:  // sched_setscheduler
    case 135:  // rt_sigprocmask
        return 0;
    case 93:  // exit
        _exit(static_cast<int>(a));
    default:  // timerfd_create and every other timer
        return -ENOSYS;
    }
}

int main(int count, char** arguments) {
    if (count > 1)
        fault = arguments[1];
    parent = getpid();
    char repetitions[] = "1";
    long stack[] = {2, reinterpret_cast<long>(arguments[0]), reinterpret_cast<long>(repetitions)};
    probe_main(stack);
}
