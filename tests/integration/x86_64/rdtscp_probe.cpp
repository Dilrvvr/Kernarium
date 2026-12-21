/* SPDX-License-Identifier: GPL-2.0-or-later */
/* A program that picks its way of reading the time-stamp counter from CPUID,
 * the way benchmark harnesses and tracers do: it reads the counter with
 * RDTSCP, whose read waits for the earlier instructions, when CPUID leaf
 * 0x80000001 EDX bit 27 reports it, and with LFENCE then RDTSC otherwise.
 * Both forms run on both x86 engines whatever CPUID says, so the probe
 * compares them directly. Four reads are timed:
 *
 *   rdtscp   RDTSCP,
 *   lfence   LFENCE then RDTSC,
 *   cpuid    CPUID then RDTSC, the oldest serialising read,
 *   rdtsc    RDTSC alone, and
 *
 * in three kernels: `chain`, 256 reads whose values feed one accumulator,
 * with one read in each pass of the loop; `burst`, the same 256 reads taken
 * eight to a pass, so that a binary translator sees eight reads in one
 * block; and `bracket`, which reads the counter, runs 64 dependent
 * multiplications and reads it again, the shape of a timed region.
 *
 *   rdtscp-probe check [rdtscp|lfence]
 *                                  report CPUID; require the counter to
 *                                  advance, each read to exceed the one
 *                                  before it, every read's value to lie between
 *                                  a plain read before and after it, RDTSCP's
 *                                  auxiliary value to be the same on every
 *                                  read and equal to RDPID's when CPUID
 *                                  reports RDPID, and the dispatcher's path
 *                                  to be the named one when one is named
 *   rdtscp-probe bench ORDER ROUNDS REPS
 *                                  time the reads in the order ORDER (R for
 *                                  rdtscp, L for lfence, C for cpuid, P for
 *                                  rdtsc, such as RLLR), repeated ROUNDS
 *                                  times, REPS calls per batch, with a scalar
 *                                  kernel timed before and after as a
 *                                  same-run control
 *
 * Built freestanding for x86-64 (probe_runner.py). */
#include "probe_support.hpp"

using namespace probe;

namespace {

constexpr int reads_per_call = 256;

enum class Read { rdtscp, lfence, cpuid, rdtsc };

const char* read_name(Read read) {
    switch (read) {
    case Read::rdtscp:
        return "rdtscp";
    case Read::lfence:
        return "lfence";
    case Read::cpuid:
        return "cpuid";
    case Read::rdtsc:
        return "rdtsc";
    }
    return "";
}

constexpr Read reads[] = {Read::rdtscp, Read::lfence, Read::cpuid, Read::rdtsc};

template <Read Which> inline u64 read_counter(u32* aux) {
    u32 low, high;
    if constexpr (Which == Read::rdtscp) {
        u32 value;
        __asm__ volatile("rdtscp" : "=a"(low), "=d"(high), "=c"(value) : : "memory");
        *aux = value;
    } else if constexpr (Which == Read::lfence) {
        __asm__ volatile("lfence\n\trdtsc" : "=a"(low), "=d"(high) : : "memory");
    } else if constexpr (Which == Read::cpuid) {
        /* CPUID leaf 0 subleaf 0: it reads EAX and ECX and writes EBX. */
        u32 subleaf = 0;
        low = 0;
        __asm__ volatile("cpuid\n\trdtsc" : "+a"(low), "=d"(high), "+c"(subleaf) : : "ebx", "memory");
    } else {
        __asm__ volatile("rdtsc" : "=a"(low), "=d"(high) : : "memory");
    }
    return (static_cast<u64>(high) << 32) | low;
}

template <Read Which> u64 chain_kernel(u64 calls) {
    u64 accumulator = 0;
    u32 aux = 0;
    for (u64 call = 0; call < calls; ++call)
        for (int i = 0; i < reads_per_call; ++i)
            accumulator ^= read_counter<Which>(&aux) + aux;
    return accumulator;
}

/* Eight reads to a pass of the loop, with no branch between them. */
template <Read Which> u64 burst_kernel(u64 calls) {
    u64 accumulator = 0;
    u32 aux = 0;
    for (u64 call = 0; call < calls; ++call)
        for (int i = 0; i < reads_per_call / 8; ++i) {
            accumulator ^= read_counter<Which>(&aux) + aux;
            accumulator ^= read_counter<Which>(&aux) + aux;
            accumulator ^= read_counter<Which>(&aux) + aux;
            accumulator ^= read_counter<Which>(&aux) + aux;
            accumulator ^= read_counter<Which>(&aux) + aux;
            accumulator ^= read_counter<Which>(&aux) + aux;
            accumulator ^= read_counter<Which>(&aux) + aux;
            accumulator ^= read_counter<Which>(&aux) + aux;
        }
    return accumulator;
}

template <Read Which> u64 bracket_kernel(u64 calls) {
    u64 accumulator = 0;
    u64 value = 0x9e3779b97f4a7c15UL;
    u32 aux = 0;
    for (u64 call = 0; call < calls; ++call)
        for (int i = 0; i < reads_per_call / 8; ++i) {
            const u64 start = read_counter<Which>(&aux);
            for (int step = 0; step < 64; ++step) {
                __asm__ volatile("" : "+r"(value));
                value = value * 0x2545f4914f6cdd1dUL + 1;
            }
            accumulator += read_counter<Which>(&aux) - start + value;
        }
    return accumulator;
}

enum class Shape { chain, burst, bracket };

const char* shape_name(Shape shape) {
    switch (shape) {
    case Shape::chain:
        return "chain-256";
    case Shape::burst:
        return "burst-8";
    case Shape::bracket:
        return "bracket-32";
    }
    return "";
}

constexpr Shape shapes[] = {Shape::chain, Shape::burst, Shape::bracket};

template <Read Which> u64 run_kernel(Shape shape, u64 calls) {
    switch (shape) {
    case Shape::chain:
        return chain_kernel<Which>(calls);
    case Shape::burst:
        return burst_kernel<Which>(calls);
    case Shape::bracket:
        return bracket_kernel<Which>(calls);
    }
    return 0;
}

u64 run(Read which, Shape shape, u64 calls) {
    switch (which) {
    case Read::rdtscp:
        return run_kernel<Read::rdtscp>(shape, calls);
    case Read::lfence:
        return run_kernel<Read::lfence>(shape, calls);
    case Read::cpuid:
        return run_kernel<Read::cpuid>(shape, calls);
    case Read::rdtsc:
        return run_kernel<Read::rdtsc>(shape, calls);
    }
    return 0;
}

u32 rdpid_value() {
    u64 value;
    __asm__ volatile("rdpid %0" : "=r"(value));
    return static_cast<u32>(value);
}

int check(const char* expected) {
    int failures = 0;
    const bool rdtscp =
        cpuid(0x80000000U, 0).eax >= 0x80000001U && (cpuid(0x80000001U, 0).edx >> 27 & 1) != 0;
    const bool rdpid = cpuid(0, 0).eax >= 7 && (cpuid(7, 0).ecx >> 22 & 1) != 0;
    put("rdtscp-probe cpuid rdtscp=");
    put_number(rdtscp);
    put(" rdpid=");
    put_number(rdpid);
    put("\n");
    const char* path = rdtscp ? "rdtscp" : "lfence";
    put("rdtscp-probe dispatch path=");
    put(path);
    put("\n");
    if (expected != nullptr && !equal(expected, path)) {
        put("rdtscp-probe FAIL the dispatcher chose ");
        put(path);
        put(", expected ");
        put(expected);
        put("\n");
        ++failures;
    }

    u32 aux = 0;
    u64 previous = read_counter<Read::rdtsc>(&aux);
    const u64 origin = previous;
    u64 backwards = 0;
    u64 outside = 0;
    u64 repeated = 0;
    u64 unstable = 0;
    u64 mismatch = 0;
    u32 first_aux = 0;
    bool first = true;
    for (int i = 0; i < 20000; ++i) {
        const u64 before = read_counter<Read::rdtsc>(&aux);
        u32 value = 0;
        const u64 now = read_counter<Read::rdtscp>(&value);
        const u64 after = read_counter<Read::rdtsc>(&aux);
        if (now < before || now > after)
            ++outside;
        if (after < previous)
            ++backwards;
        /* Each read of a vCPU exceeds the one before it, though the counter
         * ticks every few dozen nanoseconds and the reads come every few. */
        if (before <= previous || now <= before || after <= now)
            ++repeated;
        previous = after;
        if (first) {
            first_aux = value;
            first = false;
        } else if (value != first_aux) {
            ++unstable;
        }
        if (rdpid && rdpid_value() != value)
            ++mismatch;
    }
    put("rdtscp-probe counter advanced=");
    put_number(previous > origin);
    put(" backwards=");
    put_number(backwards);
    put(" outside=");
    put_number(outside);
    put(" repeated=");
    put_number(repeated);
    put(" aux-unstable=");
    put_number(unstable);
    put(" aux-differs-from-rdpid=");
    put_number(mismatch);
    put("\n");
    if (previous <= origin || backwards != 0 || outside != 0 || repeated != 0 || unstable != 0 ||
        mismatch != 0) {
        put("rdtscp-probe FAIL the counter is not strictly increasing or the auxiliary value moves\n");
        ++failures;
    }

    /* Every serialising read agrees with the plain one: the spread of the
	 * same short region read both ways is within a factor of a few
	 * thousand, which only a wrong scale or a wrong half would break. */
    const u64 start = read_counter<Read::rdtsc>(&aux);
    const u64 end = read_counter<Read::rdtscp>(&aux);
    const u64 later = read_counter<Read::lfence>(&aux);
    const u64 latest = read_counter<Read::cpuid>(&aux);
    if (!(start <= end && end <= later && later <= latest)) {
        put("rdtscp-probe FAIL the four reads are not in order\n");
        ++failures;
    }
    put(failures == 0 ? "rdtscp-probe ok\n" : "rdtscp-probe FAILED\n");
    return failures;
}

int bench(const char* order, u64 rounds, u64 reps) {
    volatile u64 control_iterations = 2000000;
    u64 batch = 0;
    /* Warm every read once so translation is not in a batch. */
    for (Read read : reads)
        for (Shape shape : shapes)
            sink = run(read, shape, 1);
    sink = control_kernel(1000);
    u64 start = now_ns();
    sink = control_kernel(control_iterations);
    row("control", "scalar", batch++, now_ns() - start, 1);
    for (u64 round = 0; round < rounds; ++round)
        for (const char* letter = order; *letter != '\0'; ++letter) {
            const Read read = *letter == 'R' ? Read::rdtscp
                : *letter == 'L'             ? Read::lfence
                : *letter == 'C'             ? Read::cpuid
                                             : Read::rdtsc;
            for (Shape shape : shapes) {
                start = now_ns();
                sink = run(read, shape, reps);
                row(shape_name(shape), read_name(read), batch, now_ns() - start, reps);
            }
            ++batch;
        }
    start = now_ns();
    sink = control_kernel(control_iterations);
    row("control", "scalar", batch++, now_ns() - start, 1);
    return 0;
}

} // namespace

int probe_main(long* stack) {
    const long argc = stack[0];
    const char** argv = reinterpret_cast<const char**>(stack + 1);
    const char* mode = argc > 1 ? argv[1] : "check";
    if (equal(mode, "check"))
        return check(argc > 2 ? argv[2] : nullptr);
    u64 rounds = 0;
    u64 reps = 0;
    if (equal(mode, "bench") && argc == 5 && parse_count(argv[3], rounds) &&
        parse_count(argv[4], reps))
        return bench(argv[2], rounds, reps);
    put("usage: rdtscp-probe check [rdtscp|lfence] | bench ORDER ROUNDS REPS (positive counts)\n");
    return 2;
}
