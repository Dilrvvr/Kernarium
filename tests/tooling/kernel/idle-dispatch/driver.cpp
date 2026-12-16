// SPDX-License-Identifier: GPL-2.0-or-later
// Runs the Darwin port's real descriptor dispatch (irq.c), idle wait (time.c)
// and IPI code (smp.c) together, on this thread as CPU0, and checks that the
// empty event check around the idle wait loses and delays nothing. CPU0 asks
// the dispatch queue what is pending on both sides of every idle wait, and
// those two questions return at once; an event that arrives after the first
// one and before the wait blocks must still end the wait, a timer that falls
// due in between must not be slept on, and console, network and device events
// that arrive while CPU0 alternates between work and idle must all be handled
// and soon.
#include <algorithm>
#include <atomic>
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <csetjmp>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <functional>
#include <pthread.h>
#include <random>
#include <signal.h>
#include <sys/event.h>
#include <sys/socket.h>
#include <thread>
#include <time.h>
#include <unistd.h>
#include <vector>

extern "C" {
#include <os.h>
#include "irq.h"
int darwin_clock_init(void);
unsigned long long darwin_poll_nsecs(void);
void os_init_smp(void);
void os_idle_sleep(void);
int os_timer_create(void);
int os_timer_one_shot(int cpu, unsigned long long nsecs);
void os_timer_disable(int cpu);
int os_setup_epoll(void);
int os_add_epoll_fd(int events, int fd, void* data);
int os_del_epoll_fd(int fd);
int os_waiting_for_events_epoll(void);
void* os_epoll_get_data_pointer(int index);
int os_epoll_triggered(int index, int events);
void os_close_epoll_fd(void);
int darwin_irq_set_notification(int fd, int notify);
}

static unsigned long long raw_ns() {
    return clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
}
static void sleep_us(long us) {
    timespec t{us / 1000000, (us % 1000000) * 1000L};
    nanosleep(&t, nullptr);
}
template <typename T> static T next_symbol(const char* name) {
    return reinterpret_cast<T>(dlsym(RTLD_NEXT, name));
}

// What the dispatch queue's polls and the idle waits did. A queue keeps the
// call flavour of its first use, so a poll that is not made through kevent64()
// on the queue that registrations were made through fails outright.
static std::atomic<long> empty_polls{0}, full_polls{0}, sleeps{0};
// Only CPU0's own waits are counted; the notification thread waits for edges.
static thread_local bool is_cpu0 = false;
// Run once on the calling thread when a poll of the dispatch queue returns
// nothing: a sender, or a clock, that races exactly there.
static std::function<void()> after_empty_poll;
static std::atomic<int> hook_runs{0};
extern "C" {
int kevent(int queue, const struct kevent* changes, int nchanges, struct kevent* events,
    int nevents, const struct timespec* timeout) {
    static auto real = next_symbol<int (*)(
        int, const struct kevent*, int, struct kevent*, int, const struct timespec*)>("kevent");
    // A wait that can sleep: it asks for events and either has no timeout, has
    // one that is not zero, or arms a timer with it.
    if (is_cpu0 && nevents > 0 && (!timeout || timeout->tv_sec || timeout->tv_nsec || nchanges > 0))
        sleeps++;
    return real(queue, changes, nchanges, events, nevents, timeout);
}
int kevent64(int queue, const struct kevent64_s* changes, int nchanges, struct kevent64_s* events,
    int nevents, unsigned flags, const struct timespec* timeout) {
    static auto real = next_symbol<int (*)(int, const struct kevent64_s*, int, struct kevent64_s*,
        int, unsigned, const struct timespec*)>("kevent64");
    if (nevents <= 0)
        return real(queue, changes, nchanges, events, nevents, flags, timeout);
    // Checked before the call, which with another flag would not return.
    assert(flags == KEVENT_FLAG_IMMEDIATE && !timeout &&
        "a poll of the dispatch queue returns at once");
    int count = real(queue, changes, nchanges, events, nevents, flags, timeout);
    assert(count >= 0 && "a poll of the dispatch queue does not fail");
    if (count > 0) {
        full_polls++;
    } else {
        empty_polls++;
        if (after_empty_poll) {
            auto hook = std::move(after_empty_poll);
            after_empty_poll = nullptr;
            hook_runs++;
            hook();
        }
    }
    return count;
}
}

// What the kernel provides around the three files.
static std::atomic<bool> timer_fired{false};
static std::jmp_buf init_escape;
static bool initializing = false;
static int stop_pipe[2] = {-1, -1};
extern "C" {
int uml_ncpus = 2;
void panic(const char* format, ...) {
    // os_init_smp() ends by asking the carrier machinery, which this test does
    // not start, to name CPU0. Everything it sets up has been done by then.
    if (initializing && strstr(format, "fixed carrier"))
        std::longjmp(init_escape, 1);
    std::fprintf(stderr, "panic: %s\n", format);
    std::abort();
}
void os_warn(const char* format, ...) {
    std::fprintf(stderr, "warning: %s", format);
}
int um_set_signals(int) {
    return 1;
}
int um_get_signals(void) {
    return 1;
}
void um_trace_signals_on(void) {}
void um_trace_signals_off(void) {}
void unblock_signals(void) {}
int darwin_timers_cooperative(void) {
    return 1;
}
void timer_handler(int, void*, struct uml_pt_regs*) {
    timer_fired = true;
}
int darwin_uml_stop_fd(void) {
    return stop_pipe[0];
}
void darwin_host_stop_checkpoint(void) {}
int darwin_task_shutdown_requested(void) {
    return 0;
}
int darwin_reserve_embedded_thread(void) {
    return 0;
}
void darwin_release_embedded_thread(void) {}
void darwin_timer_kernel_checkpoint(void) {}
void os_set_thread_name(const char*) {}
int os_set_fd_block(int fd, int blocking) {
    int flags = fcntl(fd, F_GETFL);
    return fcntl(fd, F_SETFL, blocking ? flags & ~O_NONBLOCK : flags | O_NONBLOCK);
}
int os_set_exec_close(int fd) {
    return fcntl(fd, F_SETFD, FD_CLOEXEC);
}
void set_sigstack(void*, int) {}
void new_thread(void*, jmp_buf*, void (*)(void)) {}
void new_thread_handler(void) {}
void uml_finishsetup(void) {}
void uml_start_secondary(void*) {}
void uml_ipi_handler_mask(unsigned) {}
}

// A source of host events, as the guest's console, network and devices are:
// the reading end is registered with the dispatch queue, and every record is a
// timestamp, so that the handler can say how late it took it.
struct Source {
    explicit Source(const char* label) : name(label) {}
    const char* name;
    int reader = -1, writer = -1;
    std::atomic<long> sent{0}, taken{0};
    std::atomic<long long> latest{0};
    long long worst = 0;
    unsigned char carry[8] = {};
    size_t carried = 0;
};
static Source sources[3] = {Source("console"), Source("network"), Source("device")};
// The handler the kernel runs for the edge: ask the queue until it has nothing
// more, and take what each descriptor holds.
static void drain(Source& source) {
    unsigned char buffer[512];
    ssize_t got;
    while ((got = read(source.reader, buffer, sizeof buffer)) > 0) {
        long long now = (long long)raw_ns();
        for (ssize_t at = 0; at < got; at++) {
            source.carry[source.carried++] = buffer[at];
            if (source.carried < 8)
                continue;
            uint64_t stamp;
            memcpy(&stamp, source.carry, 8);
            source.carried = 0;
            source.worst = std::max(source.worst, now - (long long)stamp);
            source.latest = now;
            source.taken++;
        }
    }
}
extern "C" void sigio_handler(int, struct siginfo*, struct uml_pt_regs*, void*) {
    int count;
    while ((count = os_waiting_for_events_epoll()) > 0)
        for (int index = 0; index < count; index++) {
            auto* source = static_cast<Source*>(os_epoll_get_data_pointer(index));
            if (os_epoll_triggered(index, os_event_mask(IRQ_READ)))
                drain(*source);
        }
}

static void send_record(Source& source) {
    uint64_t stamp = raw_ns();
    source.sent++;
    assert(write(source.writer, &stamp, 8) == 8);
}
static long taken_in_all() {
    long total = 0;
    for (Source& source : sources)
        total += source.taken;
    return total;
}
// A source that the host can leave unread for as long as it stalls must not
// refuse a record: a datagram socket of this host holds 32 of them before it
// refuses the next with ENOBUFS, which a stall of the reader of some 60 ms
// reaches, where a stream, or a pipe, holds the 2400 bytes of a source's whole
// busy run several times over. The readiness filters do not tell the two apart,
// and the handler reassembles records from bytes.
static void open_sources() {
    int pair[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
    sources[0].reader = pair[0], sources[0].writer = pair[1];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
    sources[1].reader = pair[0], sources[1].writer = pair[1];
    assert(pipe(pair) == 0);
    sources[2].reader = pair[0], sources[2].writer = pair[1];
    for (Source& source : sources) {
        assert(os_set_fd_block(source.reader, 0) == 0 && os_set_fd_block(source.writer, 0) == 0);
        assert(os_add_epoll_fd(os_event_mask(IRQ_READ), source.reader, &source) == 0);
    }
}
static void close_sources() {
    for (Source& source : sources) {
        assert(os_del_epoll_fd(source.reader) == 0);
        close(source.reader);
        close(source.writer);
    }
}

// One idle cycle with a clock deadline `deadline_ms` away, timed from the
// call to its return.
static double cycle(double deadline_ms) {
    timer_fired = false;
    os_timer_one_shot(0, (unsigned long long)(deadline_ms * 1e6));
    long long start = (long long)raw_ns();
    os_idle_sleep();
    return (double)((long long)raw_ns() - (long long)start) / 1e6;
}

int main() {
    is_cpu0 = true;
    assert(pipe(stop_pipe) == 0 && os_set_fd_block(stop_pipe[0], 0) == 0);
    assert(darwin_clock_init() == 0);
    initializing = true;
    if (setjmp(init_escape) == 0)
        os_init_smp();
    initializing = false;
    assert(os_timer_create() == 0);
    assert(os_setup_epoll() == 0);
    open_sources();
    cycle(2);

    // Pending before the question, with nothing to tell the idle queue: the
    // dispatch before the wait finds it through the poll alone, runs its
    // handler, and so the wait does not sleep. The notification of the
    // descriptor is off so that no edge left for the idle entry can stand in.
    for (Source& source : sources) {
        assert(darwin_irq_set_notification(source.reader, 0) == 0);
        long sleeps_before = sleeps, taken_before = source.taken;
        send_record(source);
        double ms = cycle(5000);
        std::printf("%s pending before the idle wait: %.2f ms\n", source.name, ms);
        assert(source.taken == taken_before + 1 && !timer_fired && ms < 2500);
        assert(
            sleeps == sleeps_before && "a pending event is found by the dispatch before the wait");
        assert(darwin_irq_set_notification(source.reader, 1) == 0);
    }

    // Arriving between the question and the wait: the dispatch asked, found
    // nothing, and the event is written before the wait begins. The wait must
    // end at once with the event handled, not at its deadline.
    for (Source& source : sources) {
        long taken_before = source.taken, runs = hook_runs;
        after_empty_poll = [&source] { send_record(source); };
        double ms = cycle(5000);
        std::printf("%s between the question and the wait: %.2f ms\n", source.name, ms);
        assert(
            hook_runs == runs + 1 && "the dispatch before the wait asked once and found nothing");
        assert(source.taken == taken_before + 1 && !timer_fired && ms < 2500);
    }

    // Arriving while the wait blocks.
    for (Source& source : sources) {
        long taken_before = source.taken;
        std::thread sender([&source] {
            sleep_us(30000);
            send_record(source);
        });
        double ms = cycle(5000);
        sender.join();
        std::printf("%s during the wait: %.2f ms\n", source.name, ms);
        assert(source.taken == taken_before + 1 && !timer_fired && ms < 2500);
    }

    // Three edges at once, each written once and never again: the one poll that
    // takes them returns all three, whether they were pending before the
    // question or arrived between it and the wait, and no later write makes up
    // for one that is dropped.
    for (bool between : {false, true}) {
        long taken_before[3], runs = hook_runs, sleeps_before = sleeps;
        for (int number = 0; number < 3; number++) {
            taken_before[number] = sources[number].taken;
            if (!between)
                assert(darwin_irq_set_notification(sources[number].reader, 0) == 0);
        }
        auto send_all = [] {
            for (Source& source : sources)
                send_record(source);
        };
        double ms;
        if (between) {
            after_empty_poll = send_all;
            ms = cycle(5000);
        } else {
            send_all();
            ms = cycle(5000);
        }
        std::printf("all three %s: %.2f ms\n",
            between ? "between the question and the wait" : "pending before the idle wait", ms);
        for (int number = 0; number < 3; number++) {
            assert(
                sources[number].taken == taken_before[number] + 1 && "no edge of several is lost");
            if (!between)
                assert(darwin_irq_set_notification(sources[number].reader, 1) == 0);
        }
        assert(!timer_fired && ms < 2500);
        assert(between ? hook_runs == runs + 1 : sleeps == sleeps_before);
    }

    // A timer that falls due between the question and the wait: the wait is
    // made with what is left of the deadline after the question, not before
    // it, so it does not sleep on a time that has gone.
    {
        long long hook_end = 0;
        long runs = hook_runs;
        after_empty_poll = [&hook_end] {
            sleep_us(250000);
            hook_end = (long long)raw_ns();
        };
        double total = cycle(150);
        long long late = (long long)raw_ns() - hook_end;
        std::printf("timer due between the question and the wait: returned %.2f ms after it\n",
            (double)late / 1e6);
        assert(hook_runs == runs + 1 && timer_fired && total >= 150);
        assert(late < 100000000 && "the wait does not sleep on a deadline that has gone");
    }

    // A busy guest: CPU0 works, asks, and idles in turn while the console, the
    // network and a device each send records at their own pace. Nothing is
    // lost, and nothing is late by more than a stall of the host's own.
    {
        constexpr int records = 300;
        std::atomic<int> done{0};
        std::vector<std::thread> producers;
        for (int number = 0; number < 3; number++)
            producers.emplace_back([number, &done] {
                std::mt19937 random(number + 1);
                for (int record = 0; record < records; record++) {
                    sleep_us(300 + random() % 3700);
                    send_record(sources[number]);
                }
                done++;
            });
        long base_taken[3], base_sum = taken_in_all(), base_empty = empty_polls,
                            base_full = full_polls;
        for (int number = 0; number < 3; number++) {
            base_taken[number] = sources[number].taken;
            sources[number].worst = 0;
        }
        std::mt19937 random(7);
        long long limit = (long long)raw_ns() + 20000000000LL;
        unsigned long long ticks = 0;
        while (
            (done < 3 || taken_in_all() - base_sum < 3L * records) && (long long)raw_ns() < limit) {
            cycle(1000);
            // CPU0 at work: a burst of its own, then the tick's dispatch.
            unsigned long long busy_until = raw_ns() + random() % 1000000;
            while (raw_ns() < busy_until) {
            }
            struct uml_pt_regs registers = {};
            (void)darwin_irq_dispatch(0, darwin_poll_nsecs(), &registers);
            ticks++;
        }
        for (std::thread& producer : producers)
            producer.join();
        // What the handler took after the last cycle began its wait is in the
        // next cycle's dispatch; one more of each settles the rest.
        os_timer_disable(0);
        for (int attempt = 0; attempt < 3; attempt++)
            cycle(2);
        long long worst = 0;
        for (int number = 0; number < 3; number++) {
            Source& source = sources[number];
            std::printf("%s busy: sent %ld, handled %ld, latest wait %.2f ms\n", source.name,
                source.sent.load(), source.taken.load(), (double)source.worst / 1e6);
            assert(source.taken - base_taken[number] == records && "no record is lost");
            worst = std::max(worst, source.worst);
        }
        std::printf(
            "busy guest: %llu cycles, %ld empty and %ld non-empty polls, worst delay %.2f ms\n",
            ticks, empty_polls - base_empty, full_polls - base_full, (double)worst / 1e6);
        assert(worst < 400000000 && "no record waits for the deadline of an idle wait");
    }
    close_sources();
    os_close_epoll_fd();
    std::puts(
        "PASS idle dispatch: pending, between the question and the wait, during the wait, three at once, a timer due, busy guest");
    return 0;
}
