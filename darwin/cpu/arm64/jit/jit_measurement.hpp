// SPDX-License-Identifier: GPL-2.0-or-later
//
// The counters of a phone measurement build (CMake option
// UML_JIT_MEASUREMENT, off): what a run of the JIT executor retires on each
// path, what compiling costs, and how often the cache is recycled, summed
// over every executor of the process and written to stderr as one JITMEAS
// line every ten seconds and at exit.
//
// This is not the test diagnostics (UML_JIT_RUNTIME_DIAGNOSTICS): it holds no
// hook a test drives and adds a few counter stores per dispatch, so a
// measured run behaves as the product does. A product compiles none of it:
// the executor's sites and jit_measurement.cpp exist only with the option,
// and scripts/check-no-aot-diagnostics.py refuses a binary that holds the
// reporter unless the package names a measurement build.

#pragma once

#if UML_JIT_MEASUREMENT

#include <cstddef>
#include <cstdint>

namespace uml::cpu::arm64 {

/* Every counter of one executor. The reporter reads them without
 * synchronisation while the executor's thread writes them: the line is a
 * measurement, not a contract. */
#define UML_JIT_MEASUREMENT_FIELDS(X)                                          \
  /* Guest instructions retired, by the path that retired them: the run of a  \
   * v2 unit, the run of anything else the executor ran (a legacy block, its  \
   * tracked variant, one instruction), the series of ahead-of-time entries   \
   * (the JIT steps it resolves included), those steps alone, and every run. */ \
  X(retired_v2)                                                                \
  X(retired_legacy)                                                            \
  X(retired_aot_series)                                                        \
  X(retired_aot_steps)                                                         \
  X(retired_all)                                                               \
  /* v2: the units compiled, the guest instructions and executable words      \
   * they hold, the units entered, and the compiles it declined (the legacy   \
   * backend then lowers the block). */                                        \
  X(v2_units)                                                                  \
  X(v2_guest_instructions)                                                     \
  X(v2_words)                                                                  \
  X(v2_dispatches)                                                             \
  X(v2_declined)                                                               \
  /* v2: the links made at an exit, the exits a link was refused at because    \
   * the target is of another translation mode and for any other reason,       \
   * the indirect branches that missed the table and went to the dispatcher,   \
   * and the guard exits, an estimate: a dispatch of a unit that needs more    \
   * of the vectors or the FP environment than the previous run set up, at     \
   * the PC that run left at with no link site, indirect miss or exhausted     \
   * budget (a unit entered by a link or an indirect hit left at its entry;    \
   * a semantic exit into such a unit counts too). */                          \
  X(v2_links_made)                                                             \
  X(v2_link_refusals_mode)                                                     \
  X(v2_link_refusals_other)                                                    \
  X(v2_indirect_misses)                                                        \
  X(v2_guard_exits)                                                            \
  /* v2 under a held reservation (the dispatch's publication tracks stores):  \
   * the dispatches that began at a unit without stores, which chain or run   \
   * alone, and at a unit with stores, which runs as the legacy tracked       \
   * variant, and the guest instructions each retired. */                     \
  X(v2_held_free_dispatches)                                                   \
  X(v2_held_free_retired)                                                      \
  X(v2_held_store_dispatches)                                                  \
  X(v2_held_store_retired)                                                     \
  /* Recycled caches, by the table that was full: every clear_cache, the      \
   * code arena, the legacy link tables, v2's table of units and of links. */ \
  X(cache_clears)                                                              \
  X(arena_resets)                                                              \
  X(link_table_resets)                                                         \
  X(v2_unit_pool_resets)                                                       \
  X(v2_edge_pool_resets)                                                       \
  /* Blocks stored without the guest words that validate them. */              \
  X(saved_word_shortfalls)                                                     \
  /* The host ticks and the number of the compiles that missed the cache, of  \
   * each backend (compiling, installing and recording the block). */          \
  X(compile_ticks_v2)                                                          \
  X(compiles_v2)                                                               \
  X(compile_ticks_legacy)                                                      \
  X(compiles_legacy)

struct JitMeasurement final {
#define UML_JIT_MEASUREMENT_DECLARE(name) std::uint64_t name{};
  UML_JIT_MEASUREMENT_FIELDS(UML_JIT_MEASUREMENT_DECLARE)
#undef UML_JIT_MEASUREMENT_DECLARE
};

/* An executor's counters count in the process's line from the first call
 * until the second, which folds them into the sum of the retired. The
 * first call starts the thread that writes the line. */
void register_jit_measurement(const JitMeasurement *counters, bool v2);
void unregister_jit_measurement(const JitMeasurement *counters);

/* The line for `tag` (no newline), as written; the number of characters, or
 * the capacity when it did not fit. */
std::size_t format_jit_measurement(char *out, std::size_t capacity,
                                   const char *tag, std::uint64_t wall_seconds,
                                   std::uint64_t uptime_ticks);

/* The host ticks of the clock the compile counters use. */
[[nodiscard]] std::uint64_t jit_measurement_ticks() noexcept;

} // namespace uml::cpu::arm64

#endif
