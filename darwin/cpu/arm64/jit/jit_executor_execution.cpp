// SPDX-License-Identifier: GPL-2.0-or-later

#include "jit_emitter.hpp"
#include "jit_executor_internal.hpp"
#include "jit_exclusive_run.hpp"

#include "jit_reservation_life.hpp"
#include "jit_semantic_memory.hpp"
#include "jit_semantic_reservation.hpp"

#include "cpu/arm64/detail/floating_exception.hpp"
#include "uml_darwin_static_mmu.h"

#include <array>
#include <cstring>
#include <optional>
#include <span>

namespace uml::cpu::arm64 {

namespace {

/* The SVCR mode of the translation cpu's next block runs. */
[[nodiscard]] std::uint8_t guest_sme_mode(const CpuState &cpu) noexcept {
  return static_cast<std::uint8_t>(cpu.svcr & svcr_mask);
}

/* The mode of the translation cpu's next block runs: its SVCR mode, and
 * whether the guest's data addresses ignore their top byte. */
[[nodiscard]] std::uint8_t guest_translation_mode(const CpuState &cpu) noexcept {
  return static_cast<std::uint8_t>(
      guest_sme_mode(cpu) | (cpu.tbi_enabled ? translation_mode_tbi : 0U));
}

/* Bits of an A64 PC that a translation key uses for its own state, which no
 * guest address a task can map has set. */
inline constexpr std::uint64_t key_state_bits =
    aarch32::aarch32_key_bit | aarch32::thumb_key_bit |
    aarch32::a64_tbi_key_bit | aarch32::a64_tracked_key_bit;

} // namespace

template <bool Aot>
[[nodiscard]] Event JitExecutor::Implementation::run_block_body(
    CpuState &cpu, StaticGuestMemory &memory, unsigned long generation,
    std::size_t &executed) {
  if (!cache_lease_.admitted()) {
    executed = 0;
    return Event::fatal;
  }
#if UML_JIT_MEASUREMENT
  ++measurement_.dispatches;
#endif
  const auto cells = thread_cells();
  const ::uml::cpu::HostCapabilitiesScope capabilities_scope{
      host_capabilities_, *cells.host_capabilities};
  executed = 0;
  floating_point_syndrome_ = 0;
  tlb_.fault_alignment = 0;
  select_cpu(cpu);
  const auto sequences =
      darwin_uml_static_vm_execution_context_sequences(execution_context_);
  preempted_ = sequences.execution_interrupt != 0;
  if (preempted_)
    return Event::interrupt;
  /* What the translations this run reaches are validated at, below: an ISB
   * leaves when the address space's code has changed since. */
  cpu.code_sequence = code_sequence_;
  cpu.code_sequence_seen = sequences.code_changes;
  const bool mapping_changed = mapping_generation_ != generation ||
                               mapping_changes_ != sequences.mapping_changes;
  /* StaticGuestMemory belongs to the task-carrier thread, while a pooled JIT
   * executor may serve a different carrier on its next guest entry. Prepare
   * each distinct per-entry memory object even when the executor's global
   * generation/change view is already current. */
  if (prepared_memory_ != &memory || mapping_changed) {
    memory.prepare(generation, sequences.mapping_changes);
    prepared_memory_ = &memory;
  }
  if (mapping_changed) {
    tlb_.prepare(generation, sequences.mapping_changes);
    mapping_generation_ = generation;
    mapping_changes_ = sequences.mapping_changes;
  }
  prepare_links(generation, sequences.code_changes);
  /*
   * A PC with a bit that a translation key reserves for its own state is
   * no mapped address; leaving it to the lookup below would run the
   * translation of another PC or ISA under it. It faults as a fetch from
   * an unmapped address does.
   */
  if ((cpu.pc & key_state_bits) != 0U) [[unlikely]] {
    pending_indirect_ = {};
    std::uint32_t unmapped{};
    (void)fetch_instruction(memory, cpu.pc, unmapped);
    return Event::memory_fault;
  }
  /*
   * The guest SVCR mode and top-byte-ignore select the translation
   * (translation_key()). Only a run that implements SME can be in a nonzero
   * SVCR mode, and the state that mode makes live is accessible before any
   * of its code runs. Nothing here changes SVCR before the block runs, so
   * each use reads it from CpuState rather than keeping it live across this
   * dispatch path.
   */
  if (guest_sme_mode(cpu) != 0U) [[unlikely]] {
    if (cpu.sme_registers == nullptr || !implements_sme(host_capabilities_))
      return Event::fatal;
    if ((cpu.pc & (alignof(std::uint32_t) - 1U)) != 0U)
      return Event::pc_alignment;
    cpu.access_sme_state();
    /* XNU resets FPSR on every kernel entry while a thread is in streaming
     * mode, so SM=1 code keeps the guest's FPCR and FPSR in CpuState and
     * never runs with the native environment active. */
    if ((cpu.svcr & svcr_sm) != 0U)
      arm64::restore_native_fp_environment(cpu);
  }
  const auto block_key =
      translation_key(cpu.pc, guest_translation_mode(cpu));
#if UML_JIT_RUNTIME_DIAGNOSTICS
  const auto pending_source =
#else
  (void)
#endif
      consume_pending_indirect(
      cpu, generation, sequences.code_changes, block_key);

  /*
   * Enabled guest exception traps and single steps are rare.  Keep them
   * completely outside the cached multi-instruction hot path so no
   * translated block can run past a potentially trapping or stepped
   * instruction.  This cold path still lowers and executes the exact native
   * JIT form; it merely limits the boundary to one guest instruction so a
   * register-only FP/SIMD operation can be committed transactionally.
   */
  const auto guest_fpcr = cpu.effective_fpcr();
  /* Streaming mode never traps a floating-point exception. */
  if (single_step_ ||
      (arm64::detail::enabled_exception_flags(guest_fpcr) != 0U &&
       (cpu.svcr & svcr_sm) == 0U)) {
#if UML_JIT_RUNTIME_DIAGNOSTICS
    indirect_link_diagnostics_.unsafe_target_refusals +=
        pending_source.has_value();
#endif
#if UML_JIT_MEASUREMENT
    /* Only an entered v2 unit contributes to the v2 step or trap counts. */
    const auto v2_before = measurement_.v2_dispatches;
    auto &mode_counts = measurement_.a64_mode[guest_sme_mode(cpu)];
    const auto stepped = run_floating_exception_mode(cpu, memory, executed);
    if (measurement_.v2_dispatches != v2_before) {
      measurement_.retired_v2 += executed;
      if (single_step_)
        ++mode_counts.steps;
      else if (stepped == Event::floating_point_trap)
        ++mode_counts.traps;
    }
    return stepped;
#else
    return run_floating_exception_mode(cpu, memory, executed);
#endif
  }

#if UML_AOT
  /* A guest in an SME mode is the JIT's alone. */
  if constexpr (Aot) {
    if (guest_sme_mode(cpu) == 0U) {
      if (const auto event = run_aot_series(cpu, memory, generation, sequences,
                                            cells, executed)) {
#if UML_JIT_MEASUREMENT
        measurement_.retired_aot_series += executed;
#endif
        return *event;
      }
    }
  }
#endif
  const auto event = run_translated_block(
      cpu, memory, generation, sequences.code_changes, block_key,
      cells, false, executed);
#if UML_AOT && UML_AOT_DIAGNOSTICS
  if constexpr (Aot)
    ::uml::cpu::arm64::aot::diagnostics::note_engine_run(executed);
#endif
  return event;
}

[[nodiscard]] Event JitExecutor::Implementation::run_block(
    CpuState &cpu, StaticGuestMemory &memory, unsigned long generation,
    std::size_t &executed) {
#if UML_JIT_MEASUREMENT
  const auto event = run_block_body<false>(cpu, memory, generation, executed);
  measurement_.retired_all += executed;
  return event;
#else
  return run_block_body<false>(cpu, memory, generation, executed);
#endif
}

#if UML_AOT
[[nodiscard]] Event JitExecutor::Implementation::run_aot_block(
    CpuState &cpu, StaticGuestMemory &memory, unsigned long generation,
    std::size_t &executed) {
#if UML_JIT_MEASUREMENT
  const auto event = run_block_body<true>(cpu, memory, generation, executed);
  measurement_.retired_all += executed;
  return event;
#else
  return run_block_body<true>(cpu, memory, generation, executed);
#endif
}
#endif

[[nodiscard]] Event JitExecutor::Implementation::run_v2_translated_block(
    CpuState &cpu, StaticGuestMemory &memory, unsigned long generation,
    std::uint64_t code_changes, std::uint64_t block_key,
    const ThreadCells &cells, bool one_block, std::size_t &executed) {
  v2_prepare_dispatch(generation, code_changes);
  if (auto *block = find(generation, code_changes, block_key, memory)) {
    if (!block->v2) [[unlikely]]
      return Event::fatal;
    if (!v2_unit_dead(*block))
      return run_v2_block(cpu, memory, cells, *block, generation, code_changes,
                          block_key, one_block, executed);
#if UML_JIT_RUNTIME_DIAGNOSTICS
    ++cache_validation_diagnostics_.v2_retired_lookups;
#endif
    *block = {};
  }

  /* Speculative fetches after the first word can fail without touching the
   * valid prefix. v2 units extend past conditional branches. */
  std::array<std::uint32_t, maximum_block_instructions> instructions{};
  const auto count = fetch_superblock_words(
      cpu.pc, instructions,
      [&](std::uint64_t address, std::uint32_t &word) {
        std::array<std::byte, sizeof(std::uint32_t)> encoded{};
        if (!memory.fetch(address, encoded))
          return false;
        std::memcpy(&word, encoded.data(), encoded.size());
        return true;
      });
  if (count == 0) {
    record_fetch_fault(memory);
    return Event::memory_fault;
  }
  const auto fetched = std::span{instructions}.first(count);
#if UML_JIT_MEASUREMENT
  V2RequestParts parts{};
  V2RequestWork work{};
  const auto compile_start = jit_measurement_ticks();
#endif
  const auto placement = compile_v2_block(generation, code_changes, block_key,
                                          cpu.pc, fetched
#if UML_JIT_MEASUREMENT
                                          , &parts, &work
#endif
                                          );
#if UML_JIT_MEASUREMENT
  work.declined = placement.block == nullptr;
  measurement_.publish_v2_request(jit_measurement_ticks() - compile_start,
                                  parts, work);
#endif
  if (placement.block != nullptr)
    return run_v2_block(cpu, memory, cells, *placement.block, generation,
                        code_changes, block_key, one_block, executed);
  return recover_v2_block(placement.status, cpu, memory, generation, cells,
                          translation_key_mode(block_key), executed);
}

[[nodiscard]] JitFunction JitExecutor::Implementation::store_tracked_variant(
    CompiledBlock &block, const JitTranslation &compiled,
    std::size_t guest_units) {
  if (compiled.words.empty() ||
      compiled.guest_instructions != block.instruction_count ||
      guest_units != block.saved_units ||
      !valid_link_state_metadata(compiled.accesses_fp_state,
                                 compiled.native_fp) ||
      compiled.direct_memory_write_mask != block.direct_memory_write_mask)
    return nullptr;

  auto *code = tracked_store_arena_.store(compiled.words);
  if (code == nullptr) {
    clear_tracked_store_cache();
    code = tracked_store_arena_.store(compiled.words);
    if (code == nullptr)
      return nullptr;
  }
  block.tracked_function = sign_jit_function<JitFunction>(code);
  return block.tracked_function;
}

void JitExecutor::Implementation::clear_tracked_store_cache() noexcept {
#if UML_JIT_MEASUREMENT
  // Every caller's clear is outside any request bracket: time it here.
  JitOutsideClear timing{measurement_};
#endif
  for (auto &set : *block_cache_)
    for (auto &block : set.ways)
      block.tracked_function = nullptr;
  tracked_store_arena_.reset();
}

[[nodiscard]] Event JitExecutor::Implementation::run_floating_exception_mode(
    CpuState &cpu, StaticGuestMemory &memory, std::size_t &executed) {
  executed = 0;
#if UML_JIT_RUNTIME_DIAGNOSTICS
  sample_dispatch();
#endif
  std::uint32_t instruction{};
  if (!fetch_instruction(memory, cpu.pc, instruction))
    return Event::memory_fault;

  /* The transaction below runs on a copy of CpuState, which would alias
   * the SME register file; streaming mode needs none, as it never traps. */
  const auto guest_fpcr = cpu.effective_fpcr();
  if ((cpu.svcr & svcr_sm) != 0U ||
      !arm64::detail::needs_floating_exception_transaction(guest_fpcr,
                                                           instruction))
    return run_v2_single(cpu, instruction, guest_translation_mode(cpu),
                         false, executed);

  /*
   * A previous native block may have retained the guest environment in
   * host registers.  Materialize it before taking the isolated snapshot.
   */
  arm64::restore_native_fp_environment(cpu);
  cpu.access_fp_state();
  const auto original_fpsr = cpu.fpsr;
  auto isolated = cpu;
  isolated.fpsr &= ~arm64::detail::fpsr_exception_cumulative_mask;
  isolated.gadget_host_fpcr = 0;
  isolated.gadget_host_fpsr = 0;
  isolated.gadget_fp_active = false;
  isolated.gadget_indirect_miss = nullptr;
  const auto event = run_v2_single(
      isolated, instruction, guest_translation_mode(cpu), true, executed);
  if (event != Event::continued)
    return event;
  const auto decision = arm64::detail::decide_a64_floating_exception(
      cpu.fpcr, original_fpsr, isolated.fpsr, instruction,
      cpu.vectors[(instruction >> 5U) & 31U].bytes,
      isolated.vectors[instruction & 31U].bytes);
  if (decision.traps()) {
    cpu.fpsr = decision.committed_fpsr;
    floating_point_syndrome_ = decision.syndrome;
    executed = 0;
    return Event::floating_point_trap;
  }
  isolated.fpsr =
      (isolated.fpsr & ~arm64::detail::fpsr_exception_cumulative_mask) |
      (decision.committed_fpsr &
       arm64::detail::fpsr_exception_cumulative_mask);
  cpu = isolated;
  reconcile_reservation(cpu, executed);
#if UML_JIT_RUNTIME_DIAGNOSTICS
  cache_validation_diagnostics_.v2_retired += executed;
#endif
  return event;
}

[[nodiscard]] bool JitExecutor::Implementation::fetch_instruction(
    StaticGuestMemory &memory, std::uint64_t pc, std::uint32_t &instruction) {
  if (memory.fetch(pc, std::as_writable_bytes(
                           std::span{&instruction, std::size_t{1}})))
    return true;
  record_fetch_fault(memory);
  return false;
}

[[nodiscard]] std::optional<
    JitExecutor::Implementation::SingleInstructionTranslation>
JitExecutor::Implementation::store_single_translation(
    const JitTranslation &compiled) {
  if (compiled.words.empty() || compiled.guest_instructions != 1U ||
      !valid_link_state_metadata(compiled.accesses_fp_state,
                                 compiled.native_fp))
    return std::nullopt;
  /* The arena holds only the translation about to run, so a reset cannot
   * discard code that is still executing. */
#if UML_JIT_MEASUREMENT
  {
    JitOutsideClear timing{measurement_};
#endif
  single_instruction_arena_.reset();
#if UML_JIT_MEASUREMENT
  }
#endif
  auto *code = single_instruction_arena_.store(compiled.words);
  if (code == nullptr)
    return std::nullopt;
  return SingleInstructionTranslation{
      .function = sign_jit_function<JitFunction>(code),
      .memory_write_mask = compiled.memory_write_mask,
      .direct_memory_write_mask = compiled.direct_memory_write_mask,
      .accesses_fp_state = compiled.accesses_fp_state,
      .native_fp = compiled.native_fp,
  };
}

[[nodiscard]] Event JitExecutor::Implementation::invoke_single_instruction(
    const SingleInstructionTranslation &translation, CpuState &target,
    bool tracked_stores, bool restore_environment, std::size_t &executed,
    std::uint32_t &deferred_exclusive) {
  if (tracked_stores)
    tracked_store_ranges_.fill({});
  std::uint8_t link_capabilities =
      translation.direct_memory_write_mask != 0
          ? link_capability(JitLinkCapability::store_publication)
          : std::uint8_t{0};
  JitChainState chain{
      .stores = tracked_stores ? tracked_store_ranges_.data() : nullptr,
  };
  if (translation.accesses_fp_state) {
    target.access_fp_state();
    link_capabilities |=
        link_capability(JitLinkCapability::fp_state_materialized);
    if (translation.native_fp) {
      activate_native_fp_environment(target);
      link_capabilities |=
          link_capability(JitLinkCapability::native_fp_environment);
    }
  }
  chain.link_selector = checked_link_selector(link_capabilities);
#if UML_JIT_RUNTIME_DIAGNOSTICS
  count_dispatch();
#endif
  const auto result = translation.function(&target, &tlb_, &chain);
  if (restore_environment)
    arm64::restore_native_fp_environment(target);
  if (tracked_stores)
    jit::semantic::invalidate_store_ranges(
        target,
        std::span<const JitStoreRange>{tracked_store_ranges_}.first(1U));
  const auto unpacked = unpack_jit_result(result);
  executed = unpacked.retired;
  deferred_exclusive = chain.deferred_exclusive_instruction;
  const auto event = unpacked.event;
  if (event == Event::memory_fault)
    tlb_.discard(tlb_.fault_address);
  return event;
}

void JitExecutor::Implementation::select_cpu(CpuState &cpu) noexcept {
  if (current_cpu_ == &cpu)
    return;
  pending_indirect_ = {};
  v2_vectors_warm_ = 0;
  if (current_cpu_ != nullptr) {
    arm64::restore_native_fp_environment(*current_cpu_);
    /* The run on the vCPU left ends here, as end_execution ends it. */
    note_run_end(*current_cpu_);
  }
  release_current_reservation();
  current_cpu_ = &cpu;
  /* A run begins here with no exclusive monitor the executor opened (the
   * entry cleared it), so a monitor the run was handed is never aged. */
  cpu.jit_reservation.open = false;
}

void JitExecutor::Implementation::release_current_reservation() noexcept {
  if (current_cpu_ == nullptr ||
      store_participant_.reservation_cpu.load(
          std::memory_order_seq_cst) != current_cpu_)
    return;
  store_participant_.reservation_cpu.store(nullptr,
                                           std::memory_order_seq_cst);
  end_jit_reservation(*current_cpu_);
}

void JitExecutor::Implementation::reconcile_reservation(
    CpuState &cpu, std::size_t retired) noexcept {
  if (cpu.exclusive_size != 0) {
    /* An open reservation ages by this dispatch. One past its bound is
     * cleared and ended below, as a store-exclusive's end of it is. */
    if (!age_reservation(cpu, retired)) {
      store_participant_.reservation_cpu.store(
          &cpu, std::memory_order_seq_cst);
      return;
    }
  }
  if (store_participant_.reservation_cpu.load(
          std::memory_order_seq_cst) != &cpu)
    return;
  store_participant_.reservation_cpu.store(nullptr,
                                           std::memory_order_seq_cst);
  end_jit_reservation(cpu);
}

[[nodiscard]] Event
JitExecutor::Implementation::run_deferred_exclusive_instruction(
    CpuState &cpu, std::uint32_t instruction, std::size_t &executed) {
  const auto result =
      uml_arm64_jit_execute_exclusive(&cpu, &tlb_, instruction);
  const auto [event, retired] = unpack_jit_result(result);
  executed = retired;
  if (event == Event::memory_fault)
    tlb_.discard(tlb_.fault_address);
  return event;
}

void JitExecutor::Implementation::record_pending_indirect(void *pointer, std::uint64_t source_pc,
                             CpuState &cpu,
                             unsigned long generation,
                             std::uint64_t changes) noexcept {
  /*
   * Resolve the translation-owned source address before touching the
   * generated-code pointer. A miss can therefore never turn a corrupted or
   * stale pointer into a host dereference.
   */
  /* An AArch32 key never has the top-byte-ignore bit, so only an A64 PC
   * that would alias a translation of another mode has it. */
  if ((cpu.pc & (alignof(std::uint32_t) - 1U)) != 0U ||
      (cpu.pc & (aarch32::a64_tbi_key_bit | aarch32::a64_tracked_key_bit)) !=
          0U) {
    pending_indirect_ = {};
    return;
  }
  auto *site = indirect_links_.find(source_pc, generation);
  if (site == nullptr || static_cast<void *>(site) != pointer) {
    pending_indirect_ = {};
    return;
  }
  pending_indirect_ = {
      .source_pc = source_pc,
      .target_key =
          translation_key(cpu.pc, translation_key_mode(source_pc)),
      .cpu = &cpu,
      .generation = generation,
      .code_changes = changes,
      .link_epoch = link_epoch_,
      .valid = true,
  };
#if UML_JIT_RUNTIME_DIAGNOSTICS
  ++indirect_link_diagnostics_.misses;
#endif
}

[[nodiscard]] std::optional<std::uint64_t>
JitExecutor::Implementation::consume_pending_indirect(CpuState &cpu, unsigned long generation,
                         std::uint64_t changes,
                         std::uint64_t target_key) noexcept {
  const auto pending = pending_indirect_;
  pending_indirect_ = {};
  if (!pending.valid || pending.cpu != &cpu ||
      pending.generation != generation ||
      pending.code_changes != changes ||
      pending.link_epoch != link_epoch_ ||
      pending.target_key != target_key) {
#if UML_JIT_RUNTIME_DIAGNOSTICS
    indirect_link_diagnostics_.scope_rejections += pending.valid;
#endif
    return std::nullopt;
  }
  return pending.source_pc;
}

void JitExecutor::Implementation::prepare_links(unsigned long generation, std::uint64_t changes) {
  if (link_generation_ == generation && link_code_changes_ == changes &&
      link_context_ != nullptr)
    return;
  if (!link_sequence_initialized_)
    link_sequence_initialized_ = true;
  pending_indirect_ = {};

  auto *selected = &link_contexts_.front();
  for (auto &context : link_contexts_) {
    if (context.epoch != 0 && context.generation == generation) {
      selected = &context;
      break;
    }
    if (context.stamp < selected->stamp)
      selected = &context;
  }
  link_context_ = selected;
  if (selected->epoch != 0 && selected->generation == generation &&
      selected->code_changes != changes &&
      retire_changed_code(generation, selected->code_changes, changes)) {
    /* Only the records the changed code touches are inactive now. The
     * context keeps its epoch, so the other records, and the sites and
     * table entries that name them, stay as they are: every way a guest
     * can change code publishes the ranges it changed (a range of length
     * zero names the whole space), and a record refuses while it is
     * inactive. */
#if UML_JIT_RUNTIME_DIAGNOSTICS
    ++cache_validation_diagnostics_.link_ranged_passes;
#endif
    selected->code_changes = changes;
  } else if (selected->epoch == 0 || selected->generation != generation ||
             selected->code_changes != changes) {
#if UML_JIT_RUNTIME_DIAGNOSTICS
    cache_validation_diagnostics_.link_wipes += selected->epoch != 0;
#endif
    deactivate_indirect_links();
    deactivate_links();
    *selected = {.generation = generation,
                 .code_changes = changes,
                 .epoch = ++next_link_epoch_};
  }
  selected->stamp = ++link_context_stamp_;
  link_epoch_ = selected->epoch;
  link_generation_ = generation;
  link_code_changes_ = changes;
}

#if UML_AOT
namespace {

/* What one series of entries may charge before it returns to the dispatcher:
 * the JIT's own chain limit, so that rewritten code leaves a vCPU as quick to
 * stop and to interrupt as the JIT alone. The series charges each entry what
 * it reported and the unpaid run (RUN_LIMIT, 32) it may have started with,
 * and the last entry may end two instructions past what it was given: a
 * series that ends in an entry runs at most 4096 + 32 + 2 = 4130
 * instructions (the gadget executor's bound, 16418, is four times the budget
 * and the same slack). A series that ends in a step runs the entries that
 * stopped inside the budget (4096 + 32) and then the step, which is a
 * translated block of up to maximum_block_instructions (64): the bound of
 * how long a vCPU goes without polling is 4096 + 32 + 64 = 4192. The
 * differential test holds both (dispatch_bound()). A call that ran an
 * entry returns to the dispatcher for the poll, whatever it reported. What
 * the gadget executor's "fall through to the engine's block" is here is the
 * block run_translated_block runs at the PC with its links, up to the same
 * chain limit before anything is read: only a call that ran nothing goes on
 * into it. A step is that block run alone (one_block, no links) in the call
 * that found it, and the series ends after it. The count is the entries' and
 * the step's own (executor.cpp states the contract): a call retried after its
 * step could not be built may charge the charge point it paid before
 * again. */
inline constexpr std::uint64_t aot_entry_budget = maximum_chain_instructions;

} // namespace

/* What the series of entries (cpu/arm64/aot/aot_entry_loop.hpp) asks of this
 * executor. */
struct JitExecutor::Implementation::AotHost final {
  Implementation &executor;
  unsigned long generation;
  const darwin_uml_static_sequences &sequences;
  const ThreadCells &cells;

  [[nodiscard]] static constexpr std::uint64_t entry_budget() noexcept {
    return aot_entry_budget;
  }
  [[nodiscard]] void *execution_context() const noexcept {
    return executor.execution_context_;
  }
  [[nodiscard]] bool single_step() const noexcept {
    return executor.single_step_;
  }
  /* An entry stores straight to guest memory, so it runs inside the store
   * publication of a block with direct stores. While any vCPU holds a
   * reservation a block's stores are tracked, which rewritten code cannot
   * do: the entry is refused and the JIT's block runs. */
  [[nodiscard]] std::optional<::uml::cpu::arm64::aot::EnterResult> enter(
      CpuState &cpu, const ::uml::cpu::arm64::aot::Hit &hit,
      std::uint64_t budget,
      const ::uml::cpu::arm64::aot::CrossTable &cross) const {
    JitBlockPublication publication{executor.store_participant_,
                                    *cells.store_participant};
    if (publication.needs_tracking())
      return std::nullopt;
#if UML_JIT_MEASUREMENT
    const auto entered = ::uml::cpu::arm64::aot::enter(
        cpu, executor.tlb_, hit, budget, cross);
    if (!entered)
      return std::nullopt;
    ++executor.measurement_.aot_entries;
    executor.measurement_.aot_budget_exits +=
        entered->reason == ::uml::cpu::arm64::aot::Reason::budget;
    return entered;
#else
    return ::uml::cpu::arm64::aot::enter(cpu, executor.tlb_, hit, budget,
                                         cross);
#endif
  }
  /* The JIT has no cheap way to run one instruction, so the block at the PC
   * runs, and the series ends after it. */
  [[nodiscard]] ::uml::cpu::arm64::aot::StepResult step(
      CpuState &cpu, StaticGuestMemory &memory, std::size_t &stepped) const {
    return {executor.resolve_aot_step(cpu, memory, generation, sequences,
                                      cells, stepped),
            false};
  }
};

[[nodiscard]] std::optional<Event> JitExecutor::Implementation::run_aot_series(
    CpuState &cpu, StaticGuestMemory &memory, unsigned long generation,
    const darwin_uml_static_sequences &sequences, const ThreadCells &cells,
    std::size_t &executed) {
  if (!aot_)
    aot_ = std::make_unique<AotState>();
#if UML_JIT_MEASUREMENT
  ++measurement_.aot_series;
#endif
  AotHost host{*this, generation, sequences, cells};
  return ::uml::cpu::arm64::aot::EntryLoop<AotHost>::run(
      host, aot_->entry, cpu, memory, generation, sequences.code_changes,
      sequences.mapping_changes, executed);
}

[[nodiscard]] Event JitExecutor::Implementation::resolve_aot_step(
    CpuState &cpu, StaticGuestMemory &memory, unsigned long generation,
    const darwin_uml_static_sequences &sequences, const ThreadCells &cells,
    std::size_t &executed) {
  executed = 0;
  /* Rewritten code may have written the FPCR, so the trap enables are read
   * again: with any set, the instruction runs alone, as the run's own cold
   * path runs it. The mode of the translation is the guest's, which
   * rewritten code leaves as it found it. */
#if UML_JIT_MEASUREMENT
  const auto event =
      (single_step_ ||
       (arm64::detail::enabled_exception_flags(cpu.effective_fpcr()) != 0U &&
        (cpu.svcr & svcr_sm) == 0U))
          ? run_floating_exception_mode(cpu, memory, executed)
          : run_translated_block(
                cpu, memory, generation, sequences.code_changes,
                translation_key(cpu.pc, guest_translation_mode(cpu)),
                cells, true, executed);
  measurement_.retired_aot_steps += executed;
  return event;
#else
  if (single_step_ ||
      (arm64::detail::enabled_exception_flags(cpu.effective_fpcr()) != 0U &&
       (cpu.svcr & svcr_sm) == 0U))
    return run_floating_exception_mode(cpu, memory, executed);
  return run_translated_block(
      cpu, memory, generation, sequences.code_changes,
      translation_key(cpu.pc, guest_translation_mode(cpu)),
      cells, true, executed);
#endif
}
#endif

} // namespace uml::cpu::arm64
