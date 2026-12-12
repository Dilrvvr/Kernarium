// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "jit_arena.hpp"
#include "jit_cache.hpp"
#include "jit_cache_geometry.hpp"
#include "jit_compile_arena.hpp"
#include "jit_executor.hpp"
#include "jit_measurement.hpp"
#include "jit_publication.hpp"
#include "jit_runtime_contract.hpp"
#include "platform/jit_link_figures.hpp"
#include "uml_darwin_static_mmu.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#ifndef UML_JIT_RUNTIME_DIAGNOSTICS
#define UML_JIT_RUNTIME_DIAGNOSTICS 0
#endif
#ifndef UML_AOT
#define UML_AOT 0
#endif

#if UML_AOT
#include "cpu/arm64/aot/aot_entry_loop.hpp"
#endif
#if UML_JIT_MEASUREMENT
#include "v2/v2_probe_shadow.hpp"
#endif

namespace uml::cpu::arm64 {

namespace jit::a32 {
struct Result;
}

namespace jit::v2 {
struct RuntimeContext;
}

using ::uml::memory::Access;
using ::uml::memory::StaticGuestMemory;
using ::uml::memory::Tlb;

/* The warm entries into blocks that a full direct-link table left without a
 * record at which an AArch32 executor recycles its cache, and the entries it
 * counts before it adds them to the process's totals
 * (platform/jit_link_figures.hpp). A recycle costs translating the live code
 * again, some microseconds a block, against some tens of nanoseconds an
 * entry, so the limit waits for the entries to have cost about as much. */
inline constexpr std::uint64_t a32_unlinked_hit_limit = std::uint64_t{1} << 22;
inline constexpr std::uint64_t a32_unlinked_hit_batch = std::uint64_t{1} << 12;

enum class JitCacheValidationResult {
  hit,
  mismatch,
  fault,
  sequence_race,
};

class JitExecutor::Implementation final {
public:
  explicit Implementation(
      JitCacheExecutorLease lease, JitExecutorOptions options
#if UML_JIT_RUNTIME_DIAGNOSTICS
      , JitExecutorDiagnosticsOptions diagnostics
#endif
  );
  ~Implementation();

  [[nodiscard]] bool begin_execution(unsigned long generation,
                                     std::uint64_t guest_pc);
  void end_execution() noexcept;
  [[nodiscard]] Event run_block(CpuState &cpu, StaticGuestMemory &memory,
                                unsigned long generation,
                                std::size_t &executed);
#if UML_AOT
  /* run_block with the ahead-of-time step (cpu/arm64/aot) in front, for an
   * executor whose aot_selected() is true. */
  [[nodiscard]] Event run_aot_block(CpuState &cpu, StaticGuestMemory &memory,
                                    unsigned long generation,
                                    std::size_t &executed);
#endif
  /* Whether the ahead-of-time component was on when this executor was made:
   * fixed for its life, false in a build without the component. */
  [[nodiscard]] bool aot_selected() const noexcept { return aot_selected_; }
  /* As run_block, for the translation the AArch32 key in cpu.pc names
   * (jit_executor_a32.cpp). */
  [[nodiscard]] Event run_a32_block(CpuState &cpu, StaticGuestMemory &memory,
                                    unsigned long generation,
                                    std::size_t &executed);
  [[nodiscard]] bool preempted() const noexcept;
  void set_single_step(bool enabled) noexcept { single_step_ = enabled; }
  [[nodiscard]] std::uint64_t fault_address() const noexcept;
  [[nodiscard]] Access fault_access() const noexcept;
  [[nodiscard]] bool fault_alignment() const noexcept;
  [[nodiscard]] std::uint32_t floating_point_syndrome() const noexcept;
  [[nodiscard]] bool budget_admitted() const noexcept;
#if UML_JIT_RUNTIME_DIAGNOSTICS
  [[nodiscard]] JitCacheValidationDiagnostics
  cache_validation_diagnostics() const noexcept;
  [[nodiscard]] JitIndirectLinkDiagnostics
  indirect_link_diagnostics() const noexcept;
  [[nodiscard]] bool tlb_fills_through_execution_context() const noexcept;
#endif

private:
  struct PendingIndirect final {
    /* The missing site's translation key, and the key of its target in
     * the site's own mode: the next block trains the site only when it
     * is that translation, so a site never links to another mode. */
    std::uint64_t source_pc{};
    std::uint64_t target_key{};
    CpuState *cpu{};
    unsigned long generation{};
    std::uint64_t code_changes{};
    std::uint64_t link_epoch{};
    bool valid{};
  };

  /* A private, unlinked translation of exactly one guest instruction. */
  struct SingleInstructionTranslation final {
    JitFunction function{};
    std::uint64_t memory_write_mask{};
    std::uint64_t direct_memory_write_mask{};
    bool accesses_fp_state{};
    bool native_fp{};
  };

  /* Whether `fetched`, the block's guest bytes read again, are the saved
   * words its validation holds. A block that kept no words (the arena was
   * full) has nothing to compare with, so no variant built from memory can
   * be shown to be its own: it would keep running after the code under it
   * changed back, and it would be prepared with the block's floating-point
   * metadata, not its own. Such a block never has a tracked variant, and the
   * first instruction runs as its own translation. */
  [[nodiscard]] static bool
  holds_saved_words(const CompiledBlock &block,
                    std::span<const std::byte> fetched) noexcept;
  /* The tracked variant of `block`, stored in the tracked-store arena, when
   * `compiled` (the block's code built again from memory with tracking on,
   * `guest_units` units of the key's ISA) is the same translation: its
   * instruction and unit counts, link state and direct writes are the
   * block's. Null otherwise, or when the arena has no room even after a
   * reset. */
  [[nodiscard]] JitFunction
  store_tracked_variant(CompiledBlock &block,
                        const JitTranslation &compiled,
                        std::size_t guest_units);
  void clear_tracked_store_cache() noexcept;
  [[nodiscard]] Event run_floating_exception_mode(
      CpuState &cpu, StaticGuestMemory &memory, std::size_t &executed);
  void select_cpu(CpuState &cpu) noexcept;
#if UML_JIT_RUNTIME_DIAGNOSTICS
  /* Whether any vCPU holds a reservation as a dispatch is ready to run, kept
   * for count_dispatch: the entry that makes a dispatch ready (a block found
   * or made, a single instruction about to be translated) samples it, and
   * the call that runs translated code charges it, so that a dispatch counts
   * once whichever path it takes, and one that falls back from a block to a
   * single instruction samples again. */
  void sample_dispatch() noexcept {
    dispatch_reserved_ =
        active_jit_reservations.load(std::memory_order_relaxed) != 0U;
  }
  void count_dispatch() noexcept {
    ++cache_validation_diagnostics_.dispatches;
    cache_validation_diagnostics_.reserved_dispatches += dispatch_reserved_;
  }
#endif
  void release_current_reservation() noexcept;
  /* Called at every dispatch end, with the guest instructions the dispatch
   * retired: registers or ends the vCPU's software reservation, and clears
   * one that has outlived its bound (jit_reservation_life.hpp). */
  void reconcile_reservation(CpuState &cpu, std::size_t retired) noexcept;
  [[nodiscard]] bool fetch_instruction(StaticGuestMemory &memory,
                                       std::uint64_t pc,
                                       std::uint32_t &instruction);
  /* Leaves the fault of the guest fetch that just failed in `memory` in the
   * TLB, for the entry to report as Event::memory_fault. */
  void record_fetch_fault(StaticGuestMemory &memory) noexcept {
    const auto fault = memory.last_fault();
    tlb_.fault_address = fault.address;
    tlb_.fault_access = ::uml::memory::translated_access(fault.access);
  }
  /* The translation of one instruction, built by a compiler for it, stored
   * in the single-instruction arena. Empty when it is not exactly one
   * instruction with a usable link state, or does not fit. */
  [[nodiscard]] std::optional<SingleInstructionTranslation>
  store_single_translation(const JitTranslation &compiled);
  [[nodiscard]] Event invoke_single_instruction(
      const SingleInstructionTranslation &translation, CpuState &target,
      bool tracked_stores, bool restore_environment, std::size_t &executed,
      std::uint32_t &deferred_exclusive);
  /* Runs `translation`, the untracked translation of the instruction at the
   * PC, under the store-publication protocol: as it is when no vCPU holds a
   * reservation, or as `tracked_translation()` builds it again when one
   * does.
   * Empty when that variant does not write memory as the first does. */
  template <typename TrackedTranslation>
  [[nodiscard]] std::optional<Event> invoke_single_instruction_published(
      CpuState &cpu, const SingleInstructionTranslation &translation,
      TrackedTranslation &&tracked_translation, std::size_t &executed,
      std::uint32_t &deferred_exclusive) {
    if (translation.direct_memory_write_mask == 0)
      return invoke_single_instruction(translation, cpu, false, false,
                                       executed, deferred_exclusive);
    JitBlockPublication publication{store_participant_,
                                    *thread_cells().store_participant};
    if (!publication.needs_tracking())
      return invoke_single_instruction(translation, cpu, false, false,
                                       executed, deferred_exclusive);
    const auto tracked = tracked_translation();
    if (!tracked || tracked->direct_memory_write_mask !=
                        translation.direct_memory_write_mask)
      return std::nullopt;
    return invoke_single_instruction(*tracked, cpu, true, false, executed,
                                     deferred_exclusive);
  }
  /* Runs the exclusive instruction that generated code recorded in
   * JitChainState after its direct-store publication has ended. */
  [[nodiscard]] Event run_deferred_exclusive_instruction(
      CpuState &cpu, std::uint32_t instruction, std::size_t &executed);

  [[nodiscard]] void *execution_context(unsigned long generation);
  [[nodiscard]] static const void *
  resolve_block_link(void *context, std::uint64_t pc);
  [[nodiscard]] static const void *
  resolve_indirect_link(void *context, std::uint64_t source_pc);
  [[nodiscard]] JitBlockLink *link_for(std::uint64_t pc);
  [[nodiscard]] JitIndirectLink *
  indirect_link_for(std::uint64_t source_pc);
  void record_pending_indirect(void *pointer, std::uint64_t source_pc,
                               CpuState &cpu, unsigned long generation,
                               std::uint64_t changes) noexcept;
  [[nodiscard]] std::optional<std::uint64_t>
  consume_pending_indirect(CpuState &cpu, unsigned long generation,
                           std::uint64_t changes,
                           std::uint64_t target_key) noexcept;
  void train_indirect(std::uint64_t source_key,
                      const CompiledBlock &target);
  void discard_links() noexcept;
  void deactivate_links() noexcept;
  void deactivate_indirect_links() noexcept;
  /* Deactivates the active records of the link context whose translations
   * were made from guest code that one of `ranges` covers. */
  void deactivate_links_overlapping(
      std::span<const darwin_uml_static_code_change> ranges) noexcept;
  /* Brings the selected link context from the code changes it was current at
   * (`from`) to `to` by deactivating only the records the changes touch.
   * False, with nothing changed, when the history cannot say what changed
   * (a ring that has moved on, more changes than a query takes, a flush of
   * the whole address space): the caller then deactivates everything. */
  [[nodiscard]] bool retire_changed_code(unsigned long generation,
                                         std::uint64_t from,
                                         std::uint64_t to) noexcept;
  void prepare_links(unsigned long generation, std::uint64_t changes);
  void refresh_cached_link_target(std::uint64_t key);
  [[gnu::noinline]] void refresh_link(CompiledBlock &block);
  /* Whether the block's record was refreshed in this epoch and has not been
   * deactivated since: retire_changed_code() keeps the epoch, so the
   * block's own stamp no longer says it. */
  [[nodiscard]] bool link_is_current(const CompiledBlock &block) const noexcept {
    return block.link != nullptr && block.link_epoch == link_epoch_ &&
           block.link->activation_epoch == link_epoch_;
  }
  [[gnu::always_inline]] void activate_link(CompiledBlock &block) {
    if (block.link_epoch != link_epoch_ ||
        (block.link != nullptr && block.link->activation_epoch != link_epoch_))
      refresh_link(block);
  }

  [[nodiscard]] JitCacheValidationResult validate_stale_block(
      const CompiledBlock &block, std::uint64_t changes,
      StaticGuestMemory &memory);
  /* The block cache keys a block by generation, code changes and its
   * translation_key(pc, mode). */
  [[nodiscard]] CompiledBlock *find(unsigned long generation,
                                    std::uint64_t changes, std::uint64_t key,
                                    StaticGuestMemory &memory);
  [[nodiscard]] CompiledBlock *replacement(unsigned long generation,
                                           std::uint64_t changes,
                                           std::uint64_t key);
  /* Stores a translation as the cache slot's block. `guest_words` is copied
   * to the executor's saved-word arena as the block's validation words, or
   * left out when the arena is full. The block counts `instruction_count`
   * instructions and covers `units` guest units: words for A64 and A32,
   * halfwords for T32. */
  CompiledBlock &store_native(unsigned long generation, std::uint64_t changes,
                              std::uint64_t key, JitFunction function,
                              std::uintptr_t internal_entry,
                              JitBlockLink *target_link,
                              std::span<const JitRelocation> relocations,
                              std::size_t direct_link_refusals,
                              std::span<const std::uint32_t> guest_words,
                              std::size_t instruction_count,
                              std::size_t units,
                              std::uint64_t memory_write_mask,
                              std::uint64_t direct_memory_write_mask,
                              bool accesses_fp_state, bool link_target_safe,
                              bool native_fp,
                              bool guest_illegal
  );
  void clear_cache() noexcept;
  /* Counts a warm entry into a block without a record, and says whether the
   * entries have come to the limit. */
  [[nodiscard]] bool count_unlinked_hit() noexcept {
    if ((++unlinked_hits_ % a32_unlinked_hit_batch) == 0)
      ::uml::platform::noteJitUnlinkedHits(a32_unlinked_hit_batch);
#if UML_JIT_RUNTIME_DIAGNOSTICS
    return unlinked_hits_ >= unlinked_hit_limit_;
#else
    return unlinked_hits_ >= a32_unlinked_hit_limit;
#endif
  }

  /* The v2 backend (jit_executor_v2.cpp). compile_v2_block lowers the words
   * of `fetched` that v2 lowers and stores them as the cache's block for
   * `key`. A unit still too large after a recycle can recover using the
   * first word as a single-instruction unit. run_v2_block runs the block:
   * a dispatch enters at the unit, and the
   * AOT step (`one_block`) past its charge. compile_v2_block keeps its
   * unit's few KiB out of the frame of the dispatch path. */
  struct ThreadCells;
  enum class V2Status : std::uint8_t {
    ready,
    decoder_miss,
    fetch_fault,
    builder_full,
    lowering_failed,
    placement_full,
    placement_failed,
    metadata_failed,
  };
  struct V2Placement final {
    CompiledBlock *block{};
    V2Status status{V2Status::ready};
  };
  [[nodiscard]] Event recover_v2_block(
      V2Status status, CpuState &cpu, StaticGuestMemory &memory,
      unsigned long generation, const ThreadCells &cells, std::uint8_t mode,
      std::size_t &executed);
  void note_v2_status(V2Status status) noexcept;
  [[nodiscard, gnu::noinline]] V2Placement compile_v2_block(
      unsigned long generation, std::uint64_t changes, std::uint64_t key,
      std::uint64_t pc, std::span<const std::uint32_t> fetched
#if UML_JIT_MEASUREMENT
      , V2RequestParts *parts, V2RequestWork *work
#endif
      );
  [[nodiscard]] Event run_v2_block(CpuState &cpu, StaticGuestMemory &memory,
                                   const ThreadCells &cells,
                                   CompiledBlock &block,
                                   unsigned long generation,
                                   std::uint64_t code_changes,
                                   std::uint64_t block_key, bool one_block,
                                   std::size_t &executed);
  /* The links between v2 units. The dispatcher alone writes them, outside
   * any unit: v2_prepare_dispatch runs before a dispatch looks anything up
   * (it recycles the cache when a table of links was full, and brings the
   * address space's links up to date with the guest's code, retiring the
   * units a change touched), v2_prepare_entry before a unit is entered (it
   * links the site the last unit left by to this one, or trains the table of
   * indirect targets, if the run is the one the exit led to), and
   * v2_note_exit after (it keeps how the unit left). A retired unit is
   * dead, and its cached block is dropped at its next lookup. */
  void v2_prepare_dispatch(unsigned long generation, std::uint64_t code_changes);
  void v2_sync_links(unsigned long generation, std::uint64_t code_changes);
  /* Restores the patches of every link context the executor has given to
   * another address space since the last look (not the selected one, which
   * v2_sync_links brings up to date), and drops its old tags and entries. */
  void v2_forget_displaced_contexts() noexcept;
  [[nodiscard]] bool v2_unit_dead(const CompiledBlock &block) const noexcept;
  void v2_prepare_entry(CpuState &cpu, unsigned long generation,
                        std::uint64_t code_changes, std::uint64_t block_key,
                        const CompiledBlock &block);
  void v2_note_exit(CpuState &cpu, unsigned long generation,
                    std::uint64_t code_changes, const CompiledBlock &block);
#if UML_JIT_MEASUREMENT
  /* A measurement build's view of the table of indirect targets: a miss that
   * trained it (`key_before` is what its entry named), the units a
   * retirement cleared entries of, a clearing of the whole table. */
  void v2_measure_training(std::uint64_t target, std::uint64_t tag_bits,
                           jit::v2::UnitId owner, std::uint64_t key_before);
  void v2_measure_retirement(std::size_t cleared) noexcept;
  void v2_measure_clear() noexcept;
#endif
  /* Makes CpuState's vectors current and the FP environment live for a unit
   * that holds SIMD or FP words, and tells the trampoline whether to load
   * them. */
  void prepare_v2_fp_state(CpuState &cpu, const CompiledBlock &block);
  /* run_v2_block holds store publication for store-capable chains. A
   * reservation selects a separately lowered tracked unit when needed.
   * A plain unit entered with the `tracked` budget has no store and enters no unit that has one
   * (v2::tracked_dispatch_budget). `reconcile` is false for a
   * floating-point transaction's copy of the state, whose reservation and
   * retirement are the real state's: its caller reconciles the one and
   * charges the other when the transaction commits. */
  [[nodiscard]] Event enter_v2_unit(CpuState &cpu, CompiledBlock &block,
                                    unsigned long generation,
                                    std::uint64_t code_changes,
                                    bool one_block, bool tracked,
                                    std::size_t &executed,
                                    bool reconcile = true);
  /* Runs the atomic that the unit just entered left to the dispatcher
   * (`v2_context_->deferred_exclusive`: a load-exclusive or atomic whose
   * fast path declined), once the publication has ended: the helper takes
   * the reservation gate. `executed` is what the unit retired before it and
   * becomes the total. */
  [[nodiscard]] Event run_v2_deferred_exclusive(CpuState &cpu,
                                                std::size_t &executed);
  /* The instruction at the PC as a unit of its own, placed in the
   * single-instruction arena and described by `block` (a transient block no
   * cache holds): unlinked, or tracked when `tracked` (its stores recorded).
   * A decoder miss emits an illegal exit. Other outcomes describe failures
   * to build or place the unit. */
  [[nodiscard]] V2Status place_v2_single(const CpuState &cpu,
                                     std::uint32_t instruction,
                                     std::uint8_t mode, bool tracked,
                                     CompiledBlock &block);
  /* Runs the instruction at the PC, which the cold path runs alone (a single
   * step, an enabled floating-point trap), as that unit, entered past its
   * charge and under the store-publication protocol. With `transaction`,
   * `cpu` is the isolated copy of a floating-point transaction: the unit has
   * no memory access, the guest's FP environment is restored to the host
   * after it whatever it ended with, and the reservation is the caller's.
   * A build, placement or metadata failure returns fatal at this boundary
   * with nothing retired. */
  [[nodiscard]] Event run_v2_single(CpuState &cpu,
                                                   std::uint32_t instruction,
                                                   std::uint8_t mode,
                                                   bool transaction,
                                                   std::size_t &executed);
  [[nodiscard]] Event enter_v2_single(CpuState &cpu, CompiledBlock &block,
                                      bool transaction, std::size_t &executed);
  /* The unit that a dispatch runs, in place of the unit at `block_key`, while
   * a reservation is held and the unit has a store: the same words lowered
   * with its stores recorded and with no link, cached under the key with the
   * tracked bit. A compile may recycle the
   * cache, so a block reference taken before it names nothing after. */
  [[nodiscard]] V2Placement v2_tracked_unit(CpuState &cpu,
                                               StaticGuestMemory &memory,
                                               unsigned long generation,
                                               std::uint64_t code_changes,
                                               std::uint64_t block_key);

  // The AArch32 entry (jit_executor_a32.cpp), which stores, installs and
  // publishes through the A64 functions above; a T32 block counts its saved
  // halfwords apart from its instructions.
  [[nodiscard]] JitFunction
  tracked_store_function_a32(CompiledBlock &block, StaticGuestMemory &memory);
  [[nodiscard]] std::optional<SingleInstructionTranslation>
  translate_a32_single(std::uint64_t key, std::span<const std::byte> bytes,
                       std::uint8_t itstate, bool track_direct_stores);
  [[nodiscard]] Event run_a32_single(CpuState &cpu, StaticGuestMemory &memory,
                                     std::size_t &executed);
  [[nodiscard]] Event run_deferred_a32_exclusive(CpuState &cpu,
                                                 std::uint32_t word,
                                                 std::size_t &executed);

  struct LinkContext final {
    unsigned long generation{};
    std::uint64_t code_changes{};
    std::uint64_t epoch{};
    std::uint64_t stamp{};
    JitBlockLink *active_links{};
    JitIndirectLink *active_indirect_links{};
  };

  JitCacheExecutorLease cache_lease_;
  JitCacheGeometry geometry_;
  std::unique_ptr<BlockCache> block_cache_;
  /* The saved guest words of the blocks stored since the cache was cleared,
   * one after another and allocated without value-initializing them. */
  std::size_t saved_words_capacity_{};
  std::unique_ptr<std::uint32_t[]> saved_words_;
  std::size_t saved_words_used_{};
  JitBlockLink empty_link_;
  JitBlockLinkTable links_;
  JitIndirectLinkTable indirect_links_;
  /* The second-level table of indirect targets, which the AArch32 and the
   * A64 translations share, made by the executor's first run
   * (jit_linking.hpp). */
  std::unique_ptr<JitIndirectTarget[]> indirect_targets_;
  // The inline context directory is included in the fixed executor charge.
  // Records remain bounded by the existing link-table capacities.
  std::array<LinkContext, 64> link_contexts_{};
  LinkContext *link_context_{};
  std::uint64_t next_link_epoch_{};
  std::uint64_t link_context_stamp_{};
  jit::detail::ExecutableArena arena_;
  jit::detail::ExecutableArena tracked_store_arena_;
  jit::detail::ExecutableArena single_instruction_arena_;
  /* The containers of the block compilations and of the tracked variants
   * (the single-instruction translations take the heap). */
  jit::CompileArena compile_arena_;
  Tlb tlb_;
  void *execution_context_{};
  unsigned long execution_generation_{};
  /* The execution context's code-change sequence, which every run
   * publishes in CpuState::code_sequence for the ISB to check. */
  const std::uint64_t *code_sequence_{&arm64::no_code_changes};
  StaticGuestMemory *prepared_memory_{};
  unsigned long mapping_generation_{};
  std::uint64_t mapping_changes_{};
  unsigned long link_generation_{};
  std::uint64_t link_code_changes_{};
  std::uint64_t link_epoch_{1};
  /* Warm entries into blocks without a record since the cache was cleared
   * (a32_unlinked_hit_limit). */
  std::uint64_t unlinked_hits_{};
  std::uint64_t stamp_{};
  std::array<JitStoreRange, maximum_block_instructions>
      tracked_store_ranges_{};
  JitStoreParticipant store_participant_;
  /*
   * The thread-local cells that each run of a block sets and restores (the
   * active host capabilities and the current store participant). A
   * thread-local lookup is a call on Apple hosts, so an entry loop resolves
   * them once, in begin_execution(), and drops them in end_execution(); a
   * run outside a loop, or on another thread than the one that began, takes
   * its own (thread_cells()).
   */
  struct ThreadCells final {
    const ::uml::cpu::HostCapabilities **host_capabilities{};
    JitStoreParticipant **store_participant{};
    std::uintptr_t thread{};
  };
  [[nodiscard]] static std::uintptr_t current_thread() noexcept {
    std::uintptr_t thread;
    __asm__("mrs %0, TPIDRRO_EL0" : "=r"(thread));
    return thread;
  }
  [[nodiscard]] static ThreadCells resolve_thread_cells() noexcept {
    return {&::uml::cpu::active_host_capabilities_cell(),
            &current_jit_store_participant, current_thread()};
  }
  [[nodiscard, gnu::always_inline]] ThreadCells thread_cells() const noexcept {
    if (thread_cells_.thread == current_thread())
      return thread_cells_;
    return resolve_thread_cells();
  }
  ThreadCells thread_cells_{};
  /* The body of run_block and run_aot_block: with Aot, the series of
   * ahead-of-time entries runs before the block of the PC is looked up. */
  template <bool Aot>
  [[nodiscard]] Event run_block_body(CpuState &cpu, StaticGuestMemory &memory,
                                     unsigned long generation,
                                     std::size_t &executed);
  /* Finds or compiles the unit at the PC and runs it. With `one_block`
   * execution returns at the end of that unit, regardless of its links. */
  [[nodiscard]] Event run_translated_block(
      CpuState &cpu, StaticGuestMemory &memory, unsigned long generation,
      std::uint64_t code_changes, std::uint64_t block_key,
      const ThreadCells &cells, bool one_block, std::size_t &executed) {
#if UML_JIT_MEASUREMENT
    const auto event =
#else
    return
#endif
        run_v2_translated_block(cpu, memory, generation, code_changes,
                                block_key, cells, one_block, executed);
#if UML_JIT_MEASUREMENT
    measurement_.retired_v2 += executed;
    return event;
#endif
  }
  [[nodiscard, gnu::noinline]] Event run_v2_translated_block(
      CpuState &cpu, StaticGuestMemory &memory, unsigned long generation,
      std::uint64_t code_changes, std::uint64_t block_key,
      const ThreadCells &cells, bool one_block, std::size_t &executed);
  /* The ahead-of-time component's state of this executor, made by the first
   * run that enters it (the member is there in every build, so that the
   * layout does not depend on the option). */
  struct AotState;
  std::unique_ptr<AotState> aot_;
#if UML_AOT
  struct AotHost;
  /* The series of entries of one run (jit_executor_aot.cpp): the event it
   * ends the run with, or nothing when the block at the PC is the JIT's. */
  [[nodiscard, gnu::noinline]] std::optional<Event> run_aot_series(
      CpuState &cpu, StaticGuestMemory &memory, unsigned long generation,
      const darwin_uml_static_sequences &sequences, const ThreadCells &cells,
      std::size_t &executed);
  /* Runs the instruction rewritten code left to the JIT, in the block at the
   * PC, in the same run: the chain it starts is held to that block, and
   * nothing that polls the guest's interrupts sits between the end of
   * rewritten code and the block. */
  [[nodiscard, gnu::noinline]] Event resolve_aot_step(
      CpuState &cpu, StaticGuestMemory &memory, unsigned long generation,
      const darwin_uml_static_sequences &sequences, const ThreadCells &cells,
      std::size_t &executed);
#endif
  bool aot_selected_{};
  CpuState *current_cpu_{};
  std::uint32_t floating_point_syndrome_{};
#if UML_JIT_RUNTIME_DIAGNOSTICS
  JitCacheValidationDiagnostics cache_validation_diagnostics_{};
  JitIndirectLinkDiagnostics indirect_link_diagnostics_{};
  bool dispatch_reserved_{};
  std::uint64_t unlinked_hit_limit_{a32_unlinked_hit_limit};
  /* What the counts of the units a dispatch enters ask of each unit, by the
   * unit's number: whether it holds a memory access (v2_memory_units) and
   * whether it is a fused exclusive run (v2_exclusive_run_entries) or a
   * superblock (v2_superblock_entries). One byte
   * read on a dispatch; a unit past the end has neither. */
  static constexpr std::uint8_t v2_unit_memory = 1;
  static constexpr std::uint8_t v2_unit_exclusive_run = 2;
  static constexpr std::uint8_t v2_unit_superblock = 4;
  std::vector<std::uint8_t> v2_unit_kinds_;
  /* diagnostics.before_v2_history_read and its argument. */
  void (*v2_before_history_read_)(void *){};
  void *v2_before_history_read_context_{};
  void (*v2_on_refill_)(void *){};
  void *v2_on_refill_context_{};
  void (*v2_before_recovery_)(void *){};
  void *v2_before_recovery_context_{};
  void (*v2_after_recovery_placement_)(void *, void *, std::uint64_t, bool){};
  void *v2_after_recovery_placement_context_{};
#endif
  PendingIndirect pending_indirect_{};
  bool preempted_{};
  bool single_step_{};
#if UML_JIT_RUNTIME_DIAGNOSTICS
  bool reuse_validated_stale_blocks_{};
  bool v2_refuse_first_insert_{};
  JitExecutorDiagnosticsOptions::V2CompileFailure v2_compile_failure_{};
#endif
  bool link_sequence_initialized_{};
  ::uml::cpu::HostCapabilities host_capabilities_;
  /* What a v2 unit reaches through its frame: the entries of its memory slow
   * path and the sites of its cold stubs; made with the executor when it is
   * a v2 one. Last, so that no other member moves. */
  std::unique_ptr<jit::v2::RuntimeContext> v2_context_;
  /* How many more dispatches of a unit with no SIMD&FP word keep the guest's
   * vectors loaded after a unit that held them (see prepare_v2_fp_state):
   * zero for a run that has not held them, and again at the end of a run, on
   * a change of vCPU and with the cache. */
  std::uint8_t v2_vectors_warm_{};
  /* The dispatches after a unit that held the vectors that keep them loaded. */
  static constexpr std::uint8_t v2_vector_window = 16;
#if UML_JIT_MEASUREMENT
  /* The counters of a phone measurement build (jit_measurement.hpp). */
  JitMeasurement measurement_{};
  const JitMeasurementOptions measurement_options_{jit_measurement_options()};
  /* What other tables of indirect targets would have served of the misses
   * (v2/v2_probe_shadow.hpp; made at the first training, its tables are
   * large), and the round of the tags it was last fed. */
  std::unique_ptr<jit::v2::ProbeShadow> probe_shadow_;
  std::uint32_t measured_tag_round_{1};
  /* Where the last v2 run left with no link site and no indirect miss, and
   * the flags it ran with: the next dispatch at that PC of a unit that needs
   * more than those flags counts as a guard exit. */
  std::uint64_t measured_exit_pc_{~std::uint64_t{0}};
  std::uint64_t measured_exit_flags_{};
#endif
};

#if UML_AOT
struct JitExecutor::Implementation::AotState final {
  ::uml::cpu::arm64::aot::EntryState entry;
};
#else
struct JitExecutor::Implementation::AotState final {};
#endif

} // namespace uml::cpu::arm64
