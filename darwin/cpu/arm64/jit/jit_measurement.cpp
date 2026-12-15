// SPDX-License-Identifier: GPL-2.0-or-later
//
// The reporter of the JIT measurement build (jit_measurement.hpp).

#include "jit_measurement.hpp"

#if UML_JIT_MEASUREMENT

#include "cpu/arm64/detail/memory_copy_set.hpp"

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <cstring>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <mach/mach_time.h>
#include <mutex>
#include <sys/event.h>
#include <sys/resource.h>
#include <thread>
#include <unistd.h>
#include <vector>

/* What the process retired on the host comes from proc_pid_rusage, which the
 * iOS SDKs do not publish: libproc.h exists on macOS only, and a phone
 * measurement reports its line without these four counts. */
#if __has_include(<libproc.h>)
#include <libproc.h>
#define UML_JIT_MEASUREMENT_RUSAGE 1
#else
#define UML_JIT_MEASUREMENT_RUSAGE 0
#endif

namespace uml::cpu::arm64 {

thread_local std::uint64_t jit_measurement_a32_helper_calls{};

namespace {

struct Registry final {
  std::mutex mutex;
  std::vector<const JitMeasurement *> live;
  JitMeasurement retired{};
  unsigned created{};
  bool started{};
};

/* Never destroyed: the thread and the exit hook outlive static destruction. */
Registry &registry() {
  static auto *const instance = new Registry;
  return *instance;
}

/* The sum of the retired executors and of a snapshot of each live one, taken
 * in the registry's lock (which keeps them alive, not still). `torn` counts
 * the snapshots a publication overlapped for the whole bound. */
void collect(JitMeasurement &sum, unsigned &live, unsigned &created,
             unsigned &torn);

void add(JitMeasurement &sum, const JitMeasurement &part) {
  for (std::size_t mode = 0; mode < sum.a64_mode.size(); ++mode) {
    auto &total = sum.a64_mode[mode];
    const auto &plus = part.a64_mode[mode];
    total.entries += plus.entries;
    total.insert_refused += plus.insert_refused;
    total.steps += plus.steps;
    total.traps += plus.traps;
  }
#define UML_JIT_MEASUREMENT_ADD(name) sum.name += part.name;
  UML_JIT_MEASUREMENT_FIELDS(UML_JIT_MEASUREMENT_ADD)
  for (unsigned index = 0; index < a32_relocation_buckets; ++index)
    sum.a32_relocations[index] += part.a32_relocations[index];
#undef UML_JIT_MEASUREMENT_ADD
}

[[nodiscard]] std::uint64_t nanoseconds(std::uint64_t ticks) noexcept {
  mach_timebase_info_data_t base{};
  mach_timebase_info(&base);
  return static_cast<std::uint64_t>(static_cast<double>(ticks) * base.numer /
                                    base.denom);
}

void report_time(const char *tag) {
  char line[8192];
  if (format_jit_time(line, sizeof line, tag) < sizeof line)
    std::fprintf(stderr, "%s\n", line);
  std::fflush(stderr);
}

void report(const char *tag) {
  char line[8192];
  const auto used = format_jit_measurement(
      line, sizeof line, tag, static_cast<std::uint64_t>(std::time(nullptr)),
      jit_measurement_ticks());
  if (used < sizeof line)
    std::fprintf(stderr, "%s\n", line);
  std::fflush(stderr);
}

} // namespace

JitMeasurementOptions jit_measurement_options() noexcept {
  const char *traffic = std::getenv("UML_JIT_MEASUREMENT_TRAFFIC");
  const char *phases = std::getenv("UML_JIT_MEASUREMENT_PHASES");
  JitMeasurementOptions options{
      .traffic = traffic == nullptr || std::strcmp(traffic, "0") != 0,
      .phases = phases != nullptr && std::strcmp(phases, "1") == 0};
  if (const char *tick = std::getenv("UML_JIT_MEASUREMENT_TICK_MS")) {
    unsigned value{};
    const auto end = tick + std::strlen(tick);
    const auto [ptr, error] = std::from_chars(tick, end, value);
    if (error == std::errc{} && ptr == end && value >= 10 && value <= 10000)
      options.tick_ms = value;
  }
  return options;
}

V2DeclineClass classify_v2_decline(std::uint32_t word) noexcept {
  if ((word & 0xffe0'001fU) == 0xd400'0001U)
    return V2DeclineClass::svc;
  if ((word & 0xffe0'001fU) == 0xd420'0000U)
    return V2DeclineClass::brk;
  if ((word & 0x7fe0'e000U) == 0x1ac0'4000U)
    return V2DeclineClass::crc32;
  if ((word & 0xffff'ffe0U) == 0xd50b'7520U)
    return V2DeclineClass::ic_ivau;
  if (arm64::detail::decode_mops(word).recognized)
    return V2DeclineClass::mops;
  if ((word & 0xffdf'ffe0U) == 0xd51b'4200U)
    return V2DeclineClass::nzcv;
  if ((word & 0xffff'ffe0U) == 0xd50b'7a20U ||
      (word & 0xffff'ffe0U) == 0xd50b'7b20U ||
      (word & 0xffff'ffe0U) == 0xd50b'7e20U)
    return V2DeclineClass::dc_clean;
  return V2DeclineClass::other;
}

void count_v2_decline(JitMeasurement &counters, std::uint32_t word) noexcept {
  switch (classify_v2_decline(word)) {
  case V2DeclineClass::svc:
    ++counters.v2_decline_svc;
    return;
  case V2DeclineClass::brk:
    ++counters.v2_decline_brk;
    return;
  case V2DeclineClass::crc32:
    ++counters.v2_decline_crc32;
    return;
  case V2DeclineClass::ic_ivau:
    ++counters.v2_decline_ic_ivau;
    return;
  case V2DeclineClass::mops:
    ++counters.v2_decline_mops;
    return;
  case V2DeclineClass::nzcv:
    ++counters.v2_decline_nzcv;
    return;
  case V2DeclineClass::dc_clean:
    ++counters.v2_decline_dc_clean;
    return;
  case V2DeclineClass::other:
    break;
  }
  ++counters.v2_decline_other;
}

bool JitMeasurement::read(JitMeasurement &into,
                          std::chrono::milliseconds bound) const noexcept {
  const auto deadline = std::chrono::steady_clock::now() + bound;
  for (unsigned attempt = 1;; ++attempt) {
    const auto seen = sequence.acquire();
    if ((seen & 1U) == 0U) {
      into = *this;
      if (sequence.unchanged(seen))
        return true;
    }
    // A window is a few stores long: spin, then give the writer the core.
    if (attempt % 64U == 0U) {
      if (std::chrono::steady_clock::now() >= deadline)
        return false;
      std::this_thread::yield();
    }
  }
}

namespace {

void collect(JitMeasurement &sum, unsigned &live, unsigned &created,
             unsigned &torn) {
  auto &state = registry();
  JitMeasurement snapshot{};
  std::lock_guard lock{state.mutex};
  sum = state.retired;
  /* A snapshot that was not whole is counted as torn and not added: what
   * `read` leaves in `snapshot` then is not a copy to use. */
  for (const auto *part : state.live) {
    if (part->read(snapshot))
      add(sum, snapshot);
    else
      ++torn;
  }
  live = static_cast<unsigned>(state.live.size());
  created = state.created;
}

} // namespace

void register_jit_measurement(const JitMeasurement *counters,
                              unsigned tick_ms) {
  auto &state = registry();
  std::lock_guard lock{state.mutex};
  state.live.push_back(counters);
  ++state.created;
  if (state.started)
    return;
  state.started = true;
  std::atexit([] {
    report("final");
    report_time("final");
  });
  /* A SIGINFO asks the reporter for a line at once, tagged "snap", so that a
   * run can read the counters at the edges of the phase it measures. The
   * reporter's thread watches the signal on a kqueue: nothing of the host's
   * or of the guest kernel's handling of SIGINFO (its action, flags and mask,
   * which a run's signal scope restores at its end) is taken or changed, and no
   * thread ever runs a handler for it. (Not SIGUSR1: the guest kernel's CPUs
   * wake each other with it.) The queue is made here, so that a signal sent
   * after the first executor exists is never missed. */
  int queue = kqueue();
  if (queue >= 0) {
    struct kevent change;
    EV_SET(&change, SIGINFO, EVFILT_SIGNAL, EV_ADD | EV_ENABLE | EV_CLEAR, 0, 0,
           nullptr);
    if (kevent(queue, &change, 1, nullptr, 0, nullptr) != 0) {
      close(queue);
      queue = -1;
    }
  }
  std::thread{[queue, tick_ms] {
    using namespace std::chrono;
    const auto interval = milliseconds{tick_ms == 0 ? 10000 : tick_ms};
    const auto start = steady_clock::now();
    auto next_tick = start + seconds{10};
    auto next_time = start + interval;
    for (;;) {
      const auto now = steady_clock::now();
      const auto left = std::max(steady_clock::duration{},
                                 std::min(next_tick, next_time) - now);
      bool snapshot = false;
      if (queue >= 0) {
        timespec limit{};
        const auto nanos = duration_cast<std::chrono::nanoseconds>(left).count();
        limit.tv_sec = static_cast<time_t>(nanos / 1'000'000'000);
        limit.tv_nsec = static_cast<long>(nanos % 1'000'000'000);
        struct kevent event;
        const auto got = kevent(queue, nullptr, 0, &event, 1, &limit);
        snapshot = got > 0 && event.filter == EVFILT_SIGNAL;
        /* A queue that fails other than by a signal must not spin. */
        if (got < 0 && errno != EINTR)
          std::this_thread::sleep_for(milliseconds{50});
      } else {
        std::this_thread::sleep_for(left);
      }
      if (snapshot) {
        report("snap");
        report_time("snap");
      }
      const auto woke = steady_clock::now();
      if (woke >= next_tick) {
        next_tick = woke + seconds{10};
        report("tick");
      }
      if (woke >= next_time) {
        next_time = woke + interval;
        report_time("tick");
      }
    }
  }}.detach();
}

void unregister_jit_measurement(const JitMeasurement *counters) {
  auto &state = registry();
  std::lock_guard lock{state.mutex};
  std::erase(state.live, counters);
  add(state.retired, *counters);
}

std::size_t format_jit_measurement(char *out, std::size_t capacity,
                                   const char *tag, std::uint64_t wall_seconds,
                                   std::uint64_t uptime_ticks) {
  JitMeasurement sum{};
  unsigned live = 0, created = 0, torn = 0;
  collect(sum, live, created, torn);
  std::size_t used = 0;
  const auto append = [&](const char *format, auto... values) {
    if (used >= capacity)
      return;
    const auto wrote = std::snprintf(out + used, capacity - used, format,
                                     values...);
    used = wrote < 0 ? capacity
                     : std::min(capacity, used + static_cast<std::size_t>(wrote));
  };
  append("JITMEAS %s wall=%llu up_ns=%llu live=%u created=%u"
         " torn=%u", tag,
         static_cast<unsigned long long>(wall_seconds),
         static_cast<unsigned long long>(nanoseconds(uptime_ticks)), live,
         created, torn);
  for (unsigned mode = 0; mode < sum.a64_mode.size(); ++mode) {
    const auto &counts = sum.a64_mode[mode];
    append(" mode%u_entries=%llu mode%u_insert_refused=%llu"
           " mode%u_steps=%llu mode%u_traps=%llu",
           mode, static_cast<unsigned long long>(counts.entries),
           mode, static_cast<unsigned long long>(counts.insert_refused),
           mode, static_cast<unsigned long long>(counts.steps),
           mode, static_cast<unsigned long long>(counts.traps));
  }
#define UML_JIT_MEASUREMENT_PRINT(name)                                        \
  append(" %s=%llu", #name, static_cast<unsigned long long>(sum.name));
  UML_JIT_MEASUREMENT_FIELDS(UML_JIT_MEASUREMENT_PRINT)
  for (unsigned index = 0; index < a32_relocation_buckets; ++index)
    append(" a32_relocations_%u=%llu", index,
           static_cast<unsigned long long>(sum.a32_relocations[index]));
#undef UML_JIT_MEASUREMENT_PRINT
  append(" compile_ns_v2=%llu",
         static_cast<unsigned long long>(nanoseconds(sum.compile_ticks_v2)));
  /* What the whole process retired on the host, which does not depend on the
   * load of the machine that ran it: the instructions and cycles its threads
   * counted, and its user and system time. */
#if UML_JIT_MEASUREMENT_RUSAGE
  rusage_info_v4 usage{};
  if (proc_pid_rusage(getpid(), RUSAGE_INFO_V4,
                      reinterpret_cast<rusage_info_t *>(&usage)) == 0)
    append(" ru_insns=%llu ru_cycles=%llu ru_user_ns=%llu ru_sys_ns=%llu",
           static_cast<unsigned long long>(usage.ri_instructions),
           static_cast<unsigned long long>(usage.ri_cycles),
           static_cast<unsigned long long>(nanoseconds(usage.ri_user_time)),
           static_cast<unsigned long long>(nanoseconds(usage.ri_system_time)));
#endif
  return used;
}

std::size_t format_jit_time(char *out, std::size_t capacity, const char *tag) {
  JitMeasurement sum{};
  unsigned live = 0, created = 0, torn = 0;
  collect(sum, live, created, torn);

  rusage usage{};
  getrusage(RUSAGE_SELF, &usage);
  const auto time_ns = [](const timeval &value) {
    return static_cast<std::uint64_t>(value.tv_sec) * 1'000'000'000 +
           static_cast<std::uint64_t>(value.tv_usec) * 1000;
  };
  const auto cpu = time_ns(usage.ru_utime) + time_ns(usage.ru_stime);
  const auto up = nanoseconds(jit_measurement_ticks());
  const auto wall = clock_gettime_nsec_np(CLOCK_REALTIME);
  std::size_t used = 0;
  const auto append = [&](const char *format, auto... values) {
    if (used >= capacity)
      return;
    const auto wrote = std::snprintf(out + used, capacity - used, format,
                                     values...);
    used = wrote < 0 ? capacity
                     : std::min(capacity, used + static_cast<std::size_t>(wrote));
  };
  append("JITTIME %s up_ns=%llu wall_ns=%llu cpu_ns=%llu torn=%u", tag,
         static_cast<unsigned long long>(up),
         static_cast<unsigned long long>(wall),
         static_cast<unsigned long long>(cpu), torn);
#define UML_JIT_TIME_PRINT_TICKS(name) \
  append(" %s=%llu", #name, static_cast<unsigned long long>(nanoseconds(sum.name)));
  UML_JIT_TIME_TICKS(UML_JIT_TIME_PRINT_TICKS)
#undef UML_JIT_TIME_PRINT_TICKS
#define UML_JIT_TIME_PRINT_COUNT(name) \
  append(" %s=%llu", #name, static_cast<unsigned long long>(sum.name));
  UML_JIT_TIME_COUNTS(UML_JIT_TIME_PRINT_COUNT)
#undef UML_JIT_TIME_PRINT_COUNT
  return used;
}

} // namespace uml::cpu::arm64

#endif
