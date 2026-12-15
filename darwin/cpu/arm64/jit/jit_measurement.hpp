// SPDX-License-Identifier: GPL-2.0-or-later
//
// The counters of a phone measurement build (CMake option
// UML_JIT_MEASUREMENT, off): what a run of the JIT executor retires on each
// path, what compiling costs, and how often the cache is recycled, summed
// over every executor of the process and written to stderr as one JITMEAS
// line every ten seconds, at exit and on SIGINFO (the difference of two lines
// is what ran between them). The line ends with the instructions and cycles
// the host counted for the whole process, and its user and system time, where
// the OS reports them.
//
// This is not the test diagnostics (UML_JIT_RUNTIME_DIAGNOSTICS): it holds no
// hook a test drives and adds a few counter stores per dispatch, so a
// measured run behaves as the product does. A product compiles none of it:
// the executor's sites and jit_measurement.cpp exist only with the option,
// and scripts/check-no-aot-diagnostics.py refuses a binary that holds the
// reporter unless the package names a measurement build.

#pragma once

#if UML_JIT_MEASUREMENT

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <mach/mach_time.h>

namespace uml::cpu::arm64 {

#define UML_JIT_A32_REQUEST_PARTS(X) \
  X(a32_compile_ticks) \
  X(a32_store_ticks) \
  X(a32_reset_ticks) \
  X(a32_retry_compile_ticks) \
  X(a32_retry_store_ticks) \
  X(a32_install_ticks) \
  X(a32_decode_ticks) \
  X(a32_probe_ticks) \
  X(a32_probe_compiles) \
  X(a32_failed_ticks) \
  X(a32_failed_compiles) \
  X(a32_emit_ticks) \
  X(a32_finish_ticks) \
  X(a32_copy_ticks) \
  X(a32_invalidate_ticks)

#define UML_JIT_V2_REQUEST_PARTS(X) \
  X(v2_length_ticks) \
  X(v2_lower_ticks) \
  X(v2_store_ticks) \
  X(v2_reset_ticks) \
  X(v2_install_ticks)

/* What one request leaves besides its time: the counts of the work it did,
 * which a reader takes together with the request's ticks. The A32 request
 * stages them while it runs and publishes them once, with its parts; the
 * install fields are those of the translation it stored. */
#define UML_JIT_A32_REQUEST_WORK(X) \
  X(a32_compiles) \
  X(a32_stores_retried) \
  X(link_table_resets) \
  X(arena_resets) \
  X(a32_compiled_instructions) \
  X(a32_compiled_words) \
  X(a32_compiled_hot_words) \
  X(a32_compiled_fp_blocks) \
  X(a32_compiled_fp_words) \
  X(a32_cold_words_tlb) \
  X(a32_cold_words_cross) \
  X(a32_cold_words_float) \
  X(a32_cold_words_fault) \
  X(a32_cold_words_slow) \
  X(a32_cold_words_excl_slow) \
  X(a32_cold_words_excl_rollback) \
  X(a32_cold_words_illegal) \
  X(a32_cold_words_branch) \
  X(a32_cold_words_code_changed) \
  X(a32_sites) \
  X(a32_sites_eligible) \
  X(a32_sites_not_kept) \
  X(a32_sites_scratch_window) \
  X(a32_sites_dirty_vector) \
  X(a32_sites_pending_shadow) \
  X(a32_sites_address) \
  X(a32_sites_no_head) \
  X(a32_sites_other_slow) \
  X(a32_sites_dirty_vector_shadowed) \
  X(a32_needs_s) \
  X(a32_crossing_paths) \
  X(a32_crossing_tests) \
  X(a32_fold_sites) \
  X(a32_slow_eligible) \
  X(a32_slow_excluded) \
  X(a32_all_convert) \
  X(a32_last_refill_read) \
  X(a32_last_refill_write) \
  X(a32_last_slow) \
  X(a32_bulk_tail) \
  X(a32_direct_exits_with_record) \
  X(a32_direct_exits_without_record) \
  X(a32_indirect_exits_with_record) \
  X(a32_indirect_exits_without_record) \
  X(a32_first_fallbacks) \
  X(a32_noncanonical_targets) \
  X(a32_kept_entry) \
  X(a32_pool_padding_words) \
  X(a32_traffic_words) \
  X(a32_placement_padding_bytes)

/* The v2 request's work: the units it placed and what they hold, the
 * instructions of the placement an outer timer covered (a tracked unit is
 * placed with none), and the tables it recycled. */
#define UML_JIT_V2_REQUEST_WORK(X) \
  X(v2_units) \
  X(v2_guest_instructions) \
  X(v2_words) \
  X(v2_timed_instructions) \
  X(v2_unit_pool_resets) \
  X(v2_site_table_resets) \
  X(arena_resets)

// JITTIME prints ticks in nanoseconds, followed by the request and work totals.
#define UML_JIT_TIME_TICKS(X) \
  X(a32_request_ticks) \
  X(a32_compile_ticks) \
  X(a32_store_ticks) \
  X(a32_reset_ticks) \
  X(a32_retry_compile_ticks) \
  X(a32_retry_store_ticks) \
  X(a32_install_ticks) \
  X(a32_decode_ticks) \
  X(a32_probe_ticks) \
  X(a32_failed_ticks) \
  X(a32_emit_ticks) \
  X(a32_finish_ticks) \
  X(a32_copy_ticks) \
  X(a32_invalidate_ticks) \
  X(compile_ticks_v2) \
  X(v2_length_ticks) \
  X(v2_lower_ticks) \
  X(v2_store_ticks) \
  X(v2_reset_ticks) \
  X(v2_install_ticks) \
  X(clear_outside_ticks)

#define UML_JIT_TIME_COUNTS(X) \
  X(a32_probe_compiles) \
  X(a32_failed_compiles) \
  X(clears_outside) \
  X(a32_requests) \
  X(a32_compiled_instructions) \
  X(a32_compiled_words) \
  X(compiles_v2) \
  X(v2_guest_instructions) \
  X(v2_timed_instructions) \
  X(arena_resets) \
  X(link_table_resets) \
  X(a32_stores_retried)

/* Every scalar counter of one executor. */
#define UML_JIT_MEASUREMENT_FIELDS(X)                                          \
  /* Guest instructions retired, by the path that retired them: the run of a  \
   * v2 unit, the series of ahead-of-time entries                             \
   * (the JIT steps it resolves included), those steps alone, and every run. */ \
  X(retired_v2)                                                                \
  X(retired_aot_series)                                                        \
  X(retired_aot_steps)                                                         \
  X(retired_all)                                                               \
  /* The dispatcher's entries (every run of the executor's run_block), the    \
   * calls of the ahead-of-time series among them, the entries of rewritten   \
   * code the series made, and those that ran out the budget they were given  \
   * (each ends its series: the dispatcher looks the same address up again). */ \
  X(dispatches)                                                                \
  X(aot_series)                                                                \
  X(aot_entries)                                                               \
  X(aot_budget_exits)                                                          \
  /* Units compiled, their instructions and words, entries and declines. */ \
  X(v2_units)                                                                  \
  X(v2_guest_instructions)                                                     \
  /* Of those instructions, the ones whose compile an outer timer covered:   \
   * the unit tracked under a held reservation is compiled without one. */    \
  X(v2_timed_instructions)                                                     \
  X(v2_words)                                                                  \
  X(v2_dispatches)                                                             \
  X(v2_declined)                                                               \
  /* Compile declines by class of entry word (V2DeclineClass). */              \
  X(v2_decline_svc)                                                            \
  X(v2_decline_brk)                                                            \
  X(v2_decline_crc32)                                                          \
  X(v2_decline_ic_ivau)                                                        \
  X(v2_decline_mops)                                                           \
  X(v2_decline_nzcv)                                                           \
  X(v2_decline_dc_clean)                                                       \
  X(v2_decline_other)                                                          \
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
  /* Of those, the units that needed the vectors the dispatch had not loaded  \
   * (the rest needed the FP environment that it had not installed). */       \
  X(v2_guard_exits_vectors)                                                    \
  /* The integer units a dispatch entered with the guest's vectors loaded     \
   * because a unit before them held them (the warm window). */               \
  X(v2_warm_vector_dispatches)                                                 \
  /* v2 under a held reservation (the dispatch's publication tracks stores):  \
   * the dispatches that began at a unit without stores, which chain or run   \
   * alone, and at a unit with stores, which runs tracked, and the guest      \
   * instructions each retired. */                     \
  X(v2_held_free_dispatches)                                                   \
  X(v2_held_free_retired)                                                      \
  X(v2_held_store_dispatches)                                                  \
  X(v2_held_store_retired)                                                     \
  /* Recycled caches, by the table that was full: every clear_cache, the      \
   * code arena, A32 link tables, and A64 unit and link tables. */ \
  X(cache_clears)                                                              \
  X(arena_resets)                                                              \
  X(link_table_resets)                                                         \
  X(v2_unit_pool_resets)                                                       \
  X(v2_site_table_resets)                                                      \
  X(v2_edge_pool_resets)                                                       \
  /* The probes of v2's table of indirect targets. The units count their      \
   * hits (through a host register; through a frame register or BLR x30);     \
   * the executor counts the misses (v2_indirect_misses, where the unit left, \
   * so that a miss whose target v2 declines or that faults is one too) and,  \
   * of them, the trainings; the misses that did not train are the            \
   * difference. The dispatcher counts the trainings that put a target in     \
   * the entry of another that was still named (of the same address space,    \
   * of another that holds a tag, of one whose unit was retired already), the \
   * entries a retirement cleared and the whole clearings. The shadow tables  \
   * see every training and retirement and say how many of the trained        \
   * misses a second way (4096 sets of two, replaced in turn), a table of     \
   * 8192 entries and a table that forgets nothing would have served; the     \
   * desyncs are the misses at which the shadow of the real table differed    \
   * from it (a fault of the shadow, zero when it is right). */               \
  X(v2_probe_hits_host)                                                        \
  X(v2_probe_hits_frame)                                                       \
  X(v2_probe_trains)                                                           \
  X(v2_probe_displaced_same)                                                   \
  X(v2_probe_displaced_other)                                                  \
  X(v2_probe_displaced_dead)                                                   \
  X(v2_probe_retired)                                                          \
  X(v2_probe_clears)                                                           \
  X(v2_shadow_served_2way)                                                     \
  X(v2_shadow_served_8k)                                                       \
  X(v2_shadow_served_any)                                                      \
  X(v2_shadow_desyncs)                                                         \
  /* Blocks stored without the guest words that validate them. */              \
  X(saved_word_shortfalls)                                                     \
  /* The host ticks and the number of the compiles that missed the cache, of  \
   * each backend (compiling, installing and recording the block). */          \
  X(compile_ticks_v2)                                                          \
  X(compiles_v2)                                                               \
  /* v2's memory slow path: the entries of the refill (a probe that missed or  \
   * a check that failed), those that went on in the unit with the TLB          \
   * filled, those that left through the terminal exit (the helper runs the     \
   * instruction and the unit ends) by what sent them there (the span of a      \
   * run that leaves its page, an access that does, a translation that failed,  \
   * anything else: SP's alignment, an access that needs alignment, a stub with \
   * no label to resume at), the records of the site table summed over the      \
   * entries, and the terminal exits themselves. */                            \
  X(v2_refills)                                                                \
  X(v2_refill_resumed)                                                         \
  X(v2_refill_term_run_cross)                                                  \
  X(v2_refill_term_cross)                                                      \
  X(v2_refill_term_fault)                                                      \
  X(v2_refill_term_other)                                                      \
  X(v2_refill_site_records)                                                    \
  X(v2_terminals)                                                              \
  X(v2_mops_resumed)                                                           \
  X(v2_mops_declined_mode)                                                     \
  X(v2_mops_declined_tagged)                                                   \
  X(v2_mops_declined_crossing)                                                 \
  X(v2_mops_declined_source_miss)                                              \
  X(v2_mops_declined_destination_miss)                                         \
  X(v2_mops_declined_transfer)                                                 \
  /* AArch32: the entries of the executor (each is one dispatch, which a      \
   * chain of linked blocks may run on), the guest instructions they retired,  \
   * the dispatches that began under a held reservation (they run the tracked  \
   * variant of a block with stores), the one-instruction translations run     \
   * without a block, the atomics a block handed back to the executor, and the \
   * compiles of blocks. The recycled caches above count AArch32's too. */    \
  X(a32_dispatches)                                                            \
  X(a32_retired)                                                               \
  X(a32_held_dispatches)                                                       \
  X(a32_singles)                                                               \
  X(a32_deferred_exclusives)                                                   \
  X(a32_compiles)                                                              \
  /* AArch32: what ended each dispatch (the retirements of the others are     \
   * the chain's): an event of the guest (system call, fault, any other),     \
   * an indirect branch that missed, a chain that used up its 4096            \
   * instructions (an estimate: the run is within a block of the bound),      \
   * and any other return to the dispatcher (a link that was not made, a      \
   * code change, an ITSTATE, a helper that ended the block). Then the calls  \
   * of the helper, the links (direct and indirect) the chains took, and what \
   * the compiles stored: guest instructions, words (and the words of the     \
   * hot code among them), and those of the blocks that touch the             \
   * floating-point state. */                                                 \
  X(a32_end_system_call)                                                       \
  X(a32_end_fault)                                                             \
  X(a32_end_other_event)                                                       \
  X(a32_end_indirect_miss)                                                     \
  X(a32_end_budget)                                                            \
  X(a32_end_unlinked)                                                          \
  X(a32_helper_calls)                                                          \
  X(a32_link_transitions)                                                      \
  /* What the translations counted: the guest memory instructions executed   \
   * inline, the tag lookups of the hot paths and of the cold paths, and the   \
   * refills (JitChainTraffic). */                                             \
  X(a32_memory_accesses)                                                       \
  X(a32_tlb_probes_hot)                                                        \
  X(a32_tlb_probes_cold)                                                       \
  X(a32_tlb_refills)                                                           \
  X(a32_compiled_instructions)                                                 \
  X(a32_compiled_words)                                                        \
  X(a32_compiled_hot_words)                                                    \
  X(a32_compiled_fp_blocks)                                                    \
  X(a32_compiled_fp_words)                                                     \
  /* The words of the cold paths compiled, by kind: TLB refill, page           \
   * crossing, floating-point slow path, fault exit, helper, exclusive         \
   * helper, exclusive rollback, undefined, branch taken out of a block,       \
   * code-change exit. */                                                      \
  X(a32_cold_words_tlb)                                                        \
  X(a32_cold_words_cross)                                                      \
  X(a32_cold_words_float)                                                      \
  X(a32_cold_words_fault)                                                      \
  X(a32_cold_words_slow)                                                       \
  X(a32_cold_words_excl_slow)                                                  \
  X(a32_cold_words_excl_rollback)                                              \
  X(a32_cold_words_illegal)                                                    \
  X(a32_cold_words_branch)                                                     \
  X(a32_cold_words_code_changed)                                               \
  /* The direct-link records the table held at each clear of the cache (their \
   * sum), against the table's capacity: how close the table came to recycling \
   * the cache before the arena did. */                                        \
  X(link_records_at_clear) \
  X(v2_mops_declined_oversize) \
  UML_JIT_A32_REQUEST_PARTS(X) \
  UML_JIT_V2_REQUEST_PARTS(X) \
  X(a32_request_ticks) \
  X(a32_requests) \
  X(a32_stores_retried) \
  X(clear_outside_ticks) \
  X(clears_outside) \
  X(a32_sites) \
  X(a32_sites_eligible) \
  X(a32_sites_not_kept) \
  X(a32_sites_scratch_window) \
  X(a32_sites_dirty_vector) \
  X(a32_sites_pending_shadow) \
  X(a32_sites_address) \
  X(a32_sites_no_head) \
  X(a32_sites_other_slow) \
  X(a32_sites_dirty_vector_shadowed) \
  X(a32_needs_s) \
  X(a32_crossing_paths) \
  X(a32_crossing_tests) \
  X(a32_fold_sites) \
  X(a32_slow_eligible) \
  X(a32_slow_excluded) \
  X(a32_all_convert) \
  X(a32_last_refill_read) \
  X(a32_last_refill_write) \
  X(a32_last_slow) \
  X(a32_bulk_tail) \
  X(a32_direct_exits_with_record) \
  X(a32_direct_exits_without_record) \
  X(a32_indirect_exits_with_record) \
  X(a32_indirect_exits_without_record) \
  X(a32_first_fallbacks) \
  X(a32_noncanonical_targets) \
  X(a32_kept_entry) \
  X(a32_pool_padding_words) \
  X(a32_traffic_words) \
  X(a32_placement_padding_bytes)

// The histogram's buckets use bit_width, including a bucket for zero.
inline constexpr unsigned a32_relocation_buckets = 16;

#define UML_JIT_PART_DECLARE(name) std::uint64_t name{};
struct A32RequestParts final {
  UML_JIT_A32_REQUEST_PARTS(UML_JIT_PART_DECLARE)
};
struct V2RequestParts final {
  UML_JIT_V2_REQUEST_PARTS(UML_JIT_PART_DECLARE)
};
#undef UML_JIT_PART_DECLARE

#define UML_JIT_WORK_DECLARE(name) std::uint32_t name{};
struct A32RequestWork final {
  UML_JIT_A32_REQUEST_WORK(UML_JIT_WORK_DECLARE)
  /* The histogram bucket of the translation stored, plus one (0: none). */
  std::uint8_t relocation_bucket_plus_one{};
};
struct V2RequestWork final {
  UML_JIT_V2_REQUEST_WORK(UML_JIT_WORK_DECLARE)
  /* The compile declined, and the word it found first when it had one. */
  bool declined{};
  bool has_decline_word{};
  std::uint32_t decline_word{};
};
#undef UML_JIT_WORK_DECLARE

/* The reporter reads live counters concurrently with execution. A counter
 * that stands alone is sampled by itself. What must be read together (a
 * request's ticks, its parts and the work they paid for) is written in one
 * publication window and read as one snapshot (JitMeasurement::read);
 * executor lifetime is guarded by the registry. */
class JitMeasurementCounter final {
public:
  JitMeasurementCounter() noexcept = default;
  JitMeasurementCounter(std::uint64_t value) noexcept : value_{value} {}
  JitMeasurementCounter(const JitMeasurementCounter &other) noexcept
      : value_{static_cast<std::uint64_t>(other)} {}
  JitMeasurementCounter &operator=(const JitMeasurementCounter &other) noexcept {
    value_.store(other, std::memory_order_relaxed);
    return *this;
  }
  operator std::uint64_t() const noexcept {
    return value_.load(std::memory_order_relaxed);
  }
  void operator+=(std::uint64_t amount) noexcept {
    value_.fetch_add(amount, std::memory_order_relaxed);
  }
  void operator++() noexcept { *this += 1U; }

private:
  std::atomic<std::uint64_t> value_{};
};
static_assert(sizeof(JitMeasurementCounter) == sizeof(std::uint64_t));

/* A sequence number around the publications of one executor: odd while a
 * window is open. A copy starts a counter of its own. */
class JitMeasurementSequence final {
public:
  JitMeasurementSequence() noexcept = default;
  JitMeasurementSequence(const JitMeasurementSequence &) noexcept {}
  JitMeasurementSequence &operator=(const JitMeasurementSequence &) noexcept {
    return *this;
  }

  /* Opens a window, waiting for any other that is open (a few stores long),
   * and returns the number close() stores. */
  [[nodiscard]] std::uint64_t open() noexcept {
    auto seen = value_.load(std::memory_order_relaxed);
    for (;;) {
      if ((seen & 1U) == 0U &&
          value_.compare_exchange_weak(seen, seen + 1U,
                                       std::memory_order_relaxed)) {
        std::atomic_thread_fence(std::memory_order_release);
        return seen + 2U;
      }
      if ((seen & 1U) != 0U)
        seen = value_.load(std::memory_order_relaxed);
    }
  }
  void close(std::uint64_t closed) noexcept {
    value_.store(closed, std::memory_order_release);
  }
  [[nodiscard]] std::uint64_t acquire() const noexcept {
    return value_.load(std::memory_order_acquire);
  }
  /* Whether the number is still `seen`, after the reads it brackets. */
  [[nodiscard]] bool unchanged(std::uint64_t seen) const noexcept {
    std::atomic_thread_fence(std::memory_order_acquire);
    return value_.load(std::memory_order_relaxed) == seen;
  }

private:
  std::atomic<std::uint64_t> value_{};
};

struct JitMeasurement final {
  struct A64Mode final {
    JitMeasurementCounter entries{};
    JitMeasurementCounter insert_refused{};
    JitMeasurementCounter steps{};
    JitMeasurementCounter traps{};
  };
  std::array<A64Mode, 4> a64_mode{};
  std::array<JitMeasurementCounter, a32_relocation_buckets> a32_relocations{};
#define UML_JIT_MEASUREMENT_DECLARE(name) JitMeasurementCounter name{};
  UML_JIT_MEASUREMENT_FIELDS(UML_JIT_MEASUREMENT_DECLARE)
#undef UML_JIT_MEASUREMENT_DECLARE
  JitMeasurementSequence sequence;

  /* Runs `body`, whose counter updates a reader takes together or not at
   * all. The executor's thread does it; the window is a few stores long and
   * decode and emission are never inside one. */
  template <class Body> void publish(Body &&body) noexcept {
    const auto closed = sequence.open();
    body();
    sequence.close(closed);
  }
  /* A request's bracket, its parts and its work, in one window. */
  void publish_a32_request(std::uint64_t request_ticks,
                           const A32RequestParts &parts,
                           const A32RequestWork &work) noexcept;
  void publish_v2_request(std::uint64_t request_ticks,
                          const V2RequestParts &parts,
                          const V2RequestWork &work) noexcept;
  /* The work of a placement that no timer covers. */
  void publish_v2_work(const V2RequestWork &work) noexcept;
  void publish_outside_clear(std::uint64_t ticks) noexcept;

  /* A copy of every counter that no publication window overlapped. Waits for
   * an open window for `bound`; false when one stayed open (the copy is then
   * the last attempt's and may mix two states). */
  [[nodiscard]] bool read(JitMeasurement &into,
                          std::chrono::milliseconds bound =
                              std::chrono::milliseconds{50}) const noexcept;
};

/* The calls of the AArch32 helper on this thread since the executor last
 * took them. */
extern thread_local std::uint64_t jit_measurement_a32_helper_calls;

/* The word a v2 compile found first and does not lower, by what it is. */
enum class V2DeclineClass : std::uint8_t {
  svc,
  brk,
  crc32,
  ic_ivau,
  mops,
  /* MRS and MSR of NZCV. */
  nzcv,
  /* DC CVAU, CVAC and CIVAC. */
  dc_clean,
  other,
};

[[nodiscard]] V2DeclineClass classify_v2_decline(std::uint32_t word) noexcept;

/* Counts one compile that handed `word` over (a v2_decline_* counter). */
void count_v2_decline(JitMeasurement &counters, std::uint32_t word) noexcept;

inline void JitMeasurement::publish_a32_request(
    std::uint64_t request_ticks, const A32RequestParts &parts,
    const A32RequestWork &work) noexcept {
  publish([&] {
    a32_request_ticks += request_ticks;
    ++a32_requests;
#define UML_JIT_ADD_PART(name) name += parts.name;
    UML_JIT_A32_REQUEST_PARTS(UML_JIT_ADD_PART)
#undef UML_JIT_ADD_PART
#define UML_JIT_ADD_WORK(name) name += work.name;
    UML_JIT_A32_REQUEST_WORK(UML_JIT_ADD_WORK)
#undef UML_JIT_ADD_WORK
    if (work.relocation_bucket_plus_one != 0U)
      ++a32_relocations[work.relocation_bucket_plus_one - 1U];
  });
}

inline void JitMeasurement::publish_v2_work(const V2RequestWork &work) noexcept {
  publish([&] {
#define UML_JIT_ADD_WORK(name) name += work.name;
    UML_JIT_V2_REQUEST_WORK(UML_JIT_ADD_WORK)
#undef UML_JIT_ADD_WORK
    v2_declined += work.declined;
    if (work.has_decline_word)
      count_v2_decline(*this, work.decline_word);
  });
}

inline void JitMeasurement::publish_v2_request(
    std::uint64_t request_ticks, const V2RequestParts &parts,
    const V2RequestWork &work) noexcept {
  publish([&] {
    compile_ticks_v2 += request_ticks;
    ++compiles_v2;
#define UML_JIT_ADD_PART(name) name += parts.name;
    UML_JIT_V2_REQUEST_PARTS(UML_JIT_ADD_PART)
#undef UML_JIT_ADD_PART
#define UML_JIT_ADD_WORK(name) name += work.name;
    UML_JIT_V2_REQUEST_WORK(UML_JIT_ADD_WORK)
#undef UML_JIT_ADD_WORK
    v2_declined += work.declined;
    if (work.has_decline_word)
      count_v2_decline(*this, work.decline_word);
  });
}

inline void JitMeasurement::publish_outside_clear(std::uint64_t ticks) noexcept {
  publish([&] {
    clear_outside_ticks += ticks;
    ++clears_outside;
  });
}

/* An executor's counters count in the process's line from the first call
 * until the second, which folds them into the sum of the retired. The
 * first call starts the thread that writes the line. */
struct JitMeasurementOptions final {
  bool traffic{true};
  bool phases{};
  unsigned tick_ms{};
};

[[nodiscard]] JitMeasurementOptions jit_measurement_options() noexcept;
void register_jit_measurement(const JitMeasurement *counters,
                              unsigned tick_ms = 0);
void unregister_jit_measurement(const JitMeasurement *counters);

/* The line for `tag` (no newline), as written; the number of characters, or
 * the capacity when it did not fit. */
std::size_t format_jit_measurement(char *out, std::size_t capacity,
                                   const char *tag, std::uint64_t wall_seconds,
                                   std::uint64_t uptime_ticks);

std::size_t format_jit_time(char *out, std::size_t capacity, const char *tag);

[[nodiscard]] inline std::uint64_t jit_measurement_ticks() noexcept {
  return mach_absolute_time();
}

// Reuse the same stamp at the boundary of two exclusive parts. A part may
// resume after a reset. An explicit finish lets A32 end before its fallback;
// v2 ends on return and keeps its outer stamps in the caller.
class JitRequestClock final {
public:
  JitRequestClock() noexcept = default;
  explicit JitRequestClock(std::uint64_t &first) noexcept { part(first); }
  ~JitRequestClock() { finish(); }
  JitRequestClock(const JitRequestClock &) = delete;
  JitRequestClock &operator=(const JitRequestClock &) = delete;

  void part(std::uint64_t &next) noexcept {
    const auto now = jit_measurement_ticks();
    if (current_)
      *current_ += now - stamp_;
    current_ = &next;
    stamp_ = now;
  }

  void finish() noexcept {
    if (current_)
      finish_at(jit_measurement_ticks());
  }

  std::uint64_t finish_request(std::uint64_t start) noexcept {
    const auto end = jit_measurement_ticks();
    const auto request_end = jit_measurement_ticks();
    finish_at(end);
    return request_end - start;
  }

  [[nodiscard]] static std::uint64_t begin_nested() noexcept {
    return jit_measurement_ticks();
  }
  static void end_nested(std::uint64_t &total, std::uint64_t start) noexcept {
    total += jit_measurement_ticks() - start;
  }

private:
  void finish_at(std::uint64_t end) noexcept {
    *current_ += end - stamp_;
    current_ = nullptr;
  }

  std::uint64_t *current_{};
  std::uint64_t stamp_{};
};

class JitOutsideClear final {
public:
  explicit JitOutsideClear(JitMeasurement &measurement) noexcept
      : measurement_{measurement} {}
  ~JitOutsideClear() {
    measurement_.publish_outside_clear(jit_measurement_ticks() - start_);
  }

private:
  JitMeasurement &measurement_;
  std::uint64_t start_{jit_measurement_ticks()};
};

} // namespace uml::cpu::arm64

#endif
