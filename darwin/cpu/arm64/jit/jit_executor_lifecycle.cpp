// SPDX-License-Identifier: GPL-2.0-or-later

#include "jit_a32_frame.hpp"
#include "jit_executor_internal.hpp"
#include "jit_reservation_life.hpp"
#include "v2/v2_links.hpp"
#include "v2/v2_runtime.hpp"

#include <algorithm>

namespace uml::cpu::arm64 {

#if UML_JIT_RUNTIME_DIAGNOSTICS
namespace {

[[nodiscard]] std::size_t diagnostic_table_capacity(
    const std::optional<std::size_t> &requested,
    std::size_t production_capacity) noexcept {
  return std::min(requested.value_or(production_capacity),
                  production_capacity);
}

} // namespace
#endif

JitExecutor::Implementation::Implementation(
    JitCacheExecutorLease lease, JitExecutorOptions options
#if UML_JIT_RUNTIME_DIAGNOSTICS
    , JitExecutorDiagnosticsOptions diagnostics
#endif
)
    : cache_lease_{std::move(lease)},
      geometry_{tiered_jit_cache_geometry_for_v2(cache_lease_.geometry())},
      block_cache_{std::make_unique<BlockCache>(geometry_.cache_sets)},
#if UML_JIT_RUNTIME_DIAGNOSTICS
      saved_words_capacity_{diagnostic_table_capacity(
          diagnostics.saved_word_capacity,
          geometry_.saved_guest_word_bytes() / sizeof(std::uint32_t))},
#else
      saved_words_capacity_{geometry_.saved_guest_word_bytes() /
                            sizeof(std::uint32_t)},
#endif
      saved_words_{std::make_unique_for_overwrite<std::uint32_t[]>(
          saved_words_capacity_)},
      empty_link_{.guest_pc = 1},
#if UML_JIT_RUNTIME_DIAGNOSTICS
      links_{diagnostic_table_capacity(diagnostics.direct_link_capacity,
                                       geometry_.block_links)},
      indirect_links_{diagnostic_table_capacity(
                          diagnostics.indirect_link_capacity,
                          geometry_.indirect_links),
                      &empty_link_},
#else
      links_{geometry_.block_links},
      indirect_links_{geometry_.indirect_links, &empty_link_},
#endif
#if UML_JIT_RUNTIME_DIAGNOSTICS
      arena_{diagnostics.unavailable_arena ==
                     JitExecutorDiagnosticsOptions::UnavailableArena::code
                 ? 0U
                 : diagnostics.code_arena_size == 0
                       ? geometry_.arena_bytes
                       : std::min(diagnostics.code_arena_size,
                                  geometry_.arena_bytes)},
#else
      arena_{geometry_.arena_bytes},
#endif
      tracked_store_arena_{geometry_.tracked_store_arena_bytes},
#if UML_JIT_RUNTIME_DIAGNOSTICS
      single_instruction_arena_{
          diagnostics.unavailable_arena ==
                  JitExecutorDiagnosticsOptions::UnavailableArena::single_instruction
              ? 0U : single_instruction_arena_size},
#else
      single_instruction_arena_{single_instruction_arena_size},
#endif
      compile_arena_{geometry_.linkless() ? 0U : jit_v2_compile_arena_bytes()},
#if UML_JIT_RUNTIME_DIAGNOSTICS
      reuse_validated_stale_blocks_{
          diagnostics.reuse_validated_stale_blocks},
      v2_refuse_first_insert_{diagnostics.v2_refuse_first_insert},
      v2_compile_failure_{diagnostics.v2_compile_failure},
#endif
      host_capabilities_{options.host_capabilities} {
  // Leave at least 16 KiB of the fixed 64 KiB executor allowance for its
  // allocation and publication-registry bookkeeping in every build flavor.
  static_assert(sizeof(Implementation) <= sizeof(Tlb) + 48U * 1024U);
  tlb_.unaligned_atomics = host_capabilities_.has(ArmFeature::lse2);
#if UML_JIT_RUNTIME_DIAGNOSTICS
  cache_validation_diagnostics_.compile_arena_capacity =
      compile_arena_.capacity();
  if (diagnostics.a32_unlinked_hit_limit)
    unlinked_hit_limit_ = *diagnostics.a32_unlinked_hit_limit;
#endif
  /* The arena's slabs each begin with the thunks v2's units exit through,
   * and hold the AArch32 translations' cold routine where one calls it. */
  arena_.enable_slabs(::uml::cpu::arm64::jit::v2::thunk_words(),
                      ::uml::cpu::arm64::jit::v2::slab_bytes,
                      ::uml::cpu::arm64::jit::a32_cold_routine());
  auto v2_sites = ::uml::cpu::arm64::jit::v2::site_capacity(arena_.size());
#if UML_JIT_RUNTIME_DIAGNOSTICS
  v2_sites = diagnostic_table_capacity(diagnostics.v2_site_capacity, v2_sites);
#endif
  v2_context_ = std::make_unique<::uml::cpu::arm64::jit::v2::RuntimeContext>(
      v2_sites);
  v2_context_->sites.set_base(arena_.base());
  v2_context_->tracked_stores = tracked_store_ranges_.data();
#if UML_JIT_RUNTIME_DIAGNOSTICS
  v2_context_->unit.limit(
      diagnostics.v2_builder_words.value_or(
          ::uml::cpu::arm64::jit::v2::UnitBuilder::capacity_words),
      diagnostics.v2_builder_sites.value_or(
          ::uml::cpu::arm64::jit::v2::UnitBuilder::maximum_sites));
#endif
  const auto tables = jit_v2_tables(geometry_.arena_bytes);
  auto v2_units = tables.units;
  auto v2_edges = tables.edges;
#if UML_JIT_RUNTIME_DIAGNOSTICS
  v2_units = diagnostic_table_capacity(diagnostics.v2_unit_capacity, v2_units);
  v2_edges = diagnostic_table_capacity(diagnostics.v2_edge_capacity, v2_edges);
  cache_validation_diagnostics_.v2_unit_capacity = v2_units;
  cache_validation_diagnostics_.v2_edge_capacity = v2_edges;
#endif
  v2_context_->links = std::make_unique<::uml::cpu::arm64::jit::v2::LinkState>(
      v2_units, v2_edges, arena_);
#if UML_JIT_RUNTIME_DIAGNOSTICS
  v2_context_->links->enabled = diagnostics.v2_links;
  v2_before_history_read_ = diagnostics.before_v2_history_read;
  v2_before_history_read_context_ = diagnostics.before_v2_history_read_context;
  v2_on_refill_ = diagnostics.on_v2_refill;
  v2_on_refill_context_ = diagnostics.on_v2_refill_context;
  v2_before_recovery_ = diagnostics.before_v2_recovery;
  v2_before_recovery_context_ = diagnostics.before_v2_recovery_context;
  v2_after_recovery_placement_ = diagnostics.after_v2_recovery_placement;
  v2_after_recovery_placement_context_ =
      diagnostics.after_v2_recovery_placement_context;
#endif
#if UML_AOT
  aot_selected_ = ::uml::cpu::arm64::aot::enabled();
#endif
#if UML_JIT_RUNTIME_DIAGNOSTICS
  cache_validation_diagnostics_.direct_link_table_capacity =
      links_.capacity();
  indirect_link_diagnostics_.table_capacity = indirect_links_.capacity();
#endif
  register_jit_store_participant(store_participant_);
  /* Registration moved the state to the participant's slot, where it stays. */
  v2_context_->store_state = &store_participant_.state();
#if UML_JIT_MEASUREMENT
  register_jit_measurement(&measurement_, measurement_options_.tick_ms);
#endif
}

JitExecutor::Implementation::~Implementation() {
#if UML_JIT_MEASUREMENT
  unregister_jit_measurement(&measurement_);
#endif
  if (current_cpu_ != nullptr) {
    arm64::restore_native_fp_environment(*current_cpu_);
    note_run_end(*current_cpu_);
  }
  release_current_reservation();
  unregister_jit_store_participant(store_participant_);
  tlb_.execution_context = nullptr;
  darwin_uml_static_vm_execution_context_destroy(execution_context_);
}

[[nodiscard]] bool JitExecutor::Implementation::begin_execution(unsigned long generation,
                                   std::uint64_t guest_pc) {
  if (!cache_lease_.admitted() || !arena_.valid() ||
      !single_instruction_arena_.valid())
    return false;
  prepared_memory_ = nullptr;
  auto *context = execution_context(generation);
  if (context == nullptr ||
      darwin_uml_static_vm_execution_context_begin(context, guest_pc) != 0)
    return false;
  thread_cells_ = resolve_thread_cells();
  return true;
}

void JitExecutor::Implementation::end_execution() noexcept {
  v2_vectors_warm_ = 0;
  thread_cells_ = {};
  pending_indirect_ = {};
  if (v2_context_ != nullptr)
    v2_context_->links->pending = {};
  prepared_memory_ = nullptr;
  /* A clearing by the bound ends with its run: the entry that follows
   * cleared the monitor, so the next store-exclusive's failure is the
   * entry's, and AOT code is out only until then. The run a renewal was
   * asked for has ended, so the ask is answered. */
  if (current_cpu_ != nullptr) {
    arm64::restore_native_fp_environment(*current_cpu_);
    note_run_end(*current_cpu_);
  }
  release_current_reservation();
  current_cpu_ = nullptr;
  if (execution_context_ != nullptr)
    (void)darwin_uml_static_vm_execution_context_end(execution_context_);
}

[[nodiscard]] bool JitExecutor::Implementation::preempted() const noexcept { return preempted_; }

[[nodiscard]] std::uint64_t JitExecutor::Implementation::fault_address() const noexcept {
  return tlb_.fault_address;
}

bool JitExecutor::Implementation::fault_alignment() const noexcept {
  return tlb_.fault_alignment != 0;
}

bool JitExecutor::fault_alignment() const noexcept {
  return implementation_ != nullptr && implementation_->fault_alignment();
}

[[nodiscard]] Access JitExecutor::Implementation::fault_access() const noexcept {
  return tlb_.fault_access;
}

[[nodiscard]] std::uint32_t JitExecutor::Implementation::floating_point_syndrome() const noexcept {
  return floating_point_syndrome_;
}

[[nodiscard]] bool
JitExecutor::Implementation::budget_admitted() const noexcept {
  return cache_lease_.admitted();
}

#if UML_JIT_RUNTIME_DIAGNOSTICS
[[nodiscard]] JitCacheValidationDiagnostics
JitExecutor::Implementation::cache_validation_diagnostics() const noexcept {
  return cache_validation_diagnostics_;
}

[[nodiscard]] JitIndirectLinkDiagnostics
JitExecutor::Implementation::indirect_link_diagnostics() const noexcept {
  return indirect_link_diagnostics_;
}

[[nodiscard]] bool
JitExecutor::Implementation::tlb_fills_through_execution_context() const noexcept {
  return execution_context_ != nullptr &&
         tlb_.execution_context == execution_context_;
}
#endif

JitExecutor::JitExecutor() : JitExecutor{JitExecutorOptions{}} {}

JitExecutor::JitExecutor(JitExecutorOptions options)
    : implementation_{[&] {
        JitCacheExecutorLease lease;
        if (!lease.admitted())
          return std::unique_ptr<Implementation>{};
        return std::make_unique<Implementation>(
          std::move(lease), options
#if UML_JIT_RUNTIME_DIAGNOSTICS
          , JitExecutorDiagnosticsOptions{}
#endif
        );
      }()} {}

std::unique_ptr<JitExecutor>
JitExecutor::make_for_managed_pool(JitExecutorOptions options) {
  return std::unique_ptr<JitExecutor>{
      new JitExecutor{ManagedPoolConstruction{}, options}};
}

JitExecutor::JitExecutor(ManagedPoolConstruction, JitExecutorOptions options)
    : implementation_{[&] {
        JitCacheExecutorLease lease{
            JitCacheExecutorLease::Admission::managed_pool};
        if (!lease.admitted())
          return std::unique_ptr<Implementation>{};
        return std::make_unique<Implementation>(
            std::move(lease), options
#if UML_JIT_RUNTIME_DIAGNOSTICS
            , JitExecutorDiagnosticsOptions{}
#endif
        );
      }()} {}

#if UML_JIT_RUNTIME_DIAGNOSTICS
JitExecutor::JitExecutor(JitExecutorOptions options,
                         JitExecutorDiagnosticsOptions diagnostics)
    : implementation_{[&] {
        JitCacheExecutorLease lease;
        if (!lease.admitted())
          return std::unique_ptr<Implementation>{};
        return std::make_unique<Implementation>(
            std::move(lease), options, diagnostics);
      }()} {}
#endif

JitExecutor::~JitExecutor() = default;

bool JitExecutor::begin_execution(unsigned long generation,
                                  std::uint64_t guest_pc) {
  return implementation_ != nullptr &&
         implementation_->begin_execution(generation, guest_pc);
}

void JitExecutor::end_execution() noexcept {
  if (implementation_ != nullptr)
    implementation_->end_execution();
}

Event JitExecutor::run_block(CpuState &cpu, StaticGuestMemory &memory,
                             unsigned long generation, std::size_t &executed) {
  if (implementation_ == nullptr) {
    executed = 0;
    return Event::fatal;
  }
  return implementation_->run_block(cpu, memory, generation, executed);
}

#if UML_AOT
Event JitExecutor::run_aot_block(CpuState &cpu, StaticGuestMemory &memory,
                                 unsigned long generation,
                                 std::size_t &executed) {
  if (implementation_ == nullptr) {
    executed = 0;
    return Event::fatal;
  }
  return implementation_->run_aot_block(cpu, memory, generation, executed);
}
#endif

bool JitExecutor::aot_selected() const noexcept {
  return implementation_ != nullptr && implementation_->aot_selected();
}

bool JitExecutor::preempted() const noexcept {
  return implementation_ != nullptr && implementation_->preempted();
}

void JitExecutor::set_single_step(bool enabled) noexcept {
  if (implementation_ != nullptr)
    implementation_->set_single_step(enabled);
}

std::uint64_t JitExecutor::fault_address() const noexcept {
  return implementation_ == nullptr ? 0 : implementation_->fault_address();
}

Access JitExecutor::fault_access() const noexcept {
  return implementation_ == nullptr ? Access::read
                                    : implementation_->fault_access();
}

std::uint32_t JitExecutor::floating_point_syndrome() const noexcept {
  return implementation_ == nullptr
             ? 0
             : implementation_->floating_point_syndrome();
}

bool JitExecutor::budget_admitted() const noexcept {
  return implementation_ != nullptr;
}

#if UML_JIT_RUNTIME_DIAGNOSTICS
JitCacheValidationDiagnostics
JitExecutor::cache_validation_diagnostics() const noexcept {
  return implementation_ == nullptr
             ? JitCacheValidationDiagnostics{}
             : implementation_->cache_validation_diagnostics();
}

JitIndirectLinkDiagnostics
JitExecutor::indirect_link_diagnostics() const noexcept {
  return implementation_ == nullptr
             ? JitIndirectLinkDiagnostics{}
             : implementation_->indirect_link_diagnostics();
}

bool JitExecutor::tlb_fills_through_execution_context() const noexcept {
  return implementation_ != nullptr &&
         implementation_->tlb_fills_through_execution_context();
}
#endif

bool native_jit_available() noexcept {
  return jit::detail::ExecutableArena::available();
}

} // namespace uml::cpu::arm64
