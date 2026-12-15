// SPDX-License-Identifier: GPL-2.0-or-later

#include "jit_executor_internal.hpp"

#include "cpu/arm64/aarch32/guest_key.hpp"
#include "uml_darwin_static_mmu.h"

namespace uml::cpu::arm64 {

[[nodiscard]] void *JitExecutor::Implementation::execution_context(unsigned long generation) {
  if (execution_context_ != nullptr && execution_generation_ == generation)
    return execution_context_;
  /* The TLB fills a miss through the context while it is entered, so it
   * lets go of one that is replaced before it is destroyed. */
  tlb_.execution_context = nullptr;
  darwin_uml_static_vm_execution_context_destroy(execution_context_);
  execution_context_ =
      darwin_uml_static_vm_execution_context_create(generation);
  execution_generation_ = execution_context_ != nullptr ? generation : 0;
  tlb_.execution_context = execution_context_;
  const auto *sequence =
      execution_context_ != nullptr
          ? darwin_uml_static_vm_execution_context_code_sequence(
                execution_context_)
          : nullptr;
  code_sequence_ = sequence != nullptr ? sequence : &arm64::no_code_changes;
  return execution_context_;
}

[[nodiscard]] const void *
JitExecutor::Implementation::resolve_block_link(void *context, std::uint64_t pc) {
  return static_cast<Implementation *>(context)->link_for(pc);
}

[[nodiscard]] const void *
JitExecutor::Implementation::resolve_indirect_link(void *context, std::uint64_t source_pc) {
  return static_cast<Implementation *>(context)->indirect_link_for(source_pc);
}

[[nodiscard]] JitBlockLink *JitExecutor::Implementation::link_for(std::uint64_t pc) {
  (void)pc;
  /* The literal is replaced with the private table's unique target anchor before
   * the code is published. A nonnull sentinel asks the compiler for the
   * linked shape without allocating target-owned storage during lowering.
   */
  return &empty_link_;
}

[[nodiscard]] JitIndirectLink *
JitExecutor::Implementation::indirect_link_for(std::uint64_t source_pc) {
  auto *site = indirect_links_.find_or_create(source_pc, link_generation_);
#if UML_JIT_RUNTIME_DIAGNOSTICS
  indirect_link_diagnostics_.capacity_refusals += site == nullptr;
  if (indirect_links_.size() > indirect_link_diagnostics_.table_high_water)
    indirect_link_diagnostics_.table_high_water = indirect_links_.size();
#endif
  return site;
}

void JitExecutor::Implementation::train_indirect(std::uint64_t source_key,
                    const CompiledBlock &target) {
  if (indirect_targets_ != nullptr && link_is_current(target) &&
      target.link_target_safe) {
    const auto target_pc = translation_key_pc(target.key);
    if (aarch32::key_is_aarch32(target.key)) {
      indirect_targets_[jit_indirect_target_index(target_pc)] = {
          .guest_pc = target_pc | jit_indirect_target_tag(link_epoch_),
          .link = target.link};
    } else if (jit_a64_target_key_valid(target.key)) {
      /* The record carries the epoch the lookup compares, so the entry is
       * the target's only while the record stays active in this context. */
      indirect_targets_[jit_a64_target_index(target_pc, source_key)] = {
          .guest_pc = jit_a64_target_key(target.key), .link = target.link};
    }
  }
  /* consume_pending_indirect() matched the target with the key of the
   * site's own mode, so the site never links to code of another mode. */
  auto *site = indirect_links_.find(source_key, link_generation_);
  if (site == nullptr || !link_is_current(target) ||
      !target.link_target_safe) {
#if UML_JIT_RUNTIME_DIAGNOSTICS
    ++indirect_link_diagnostics_.unsafe_target_refusals;
#endif
    return;
  }
  if (site->activation_epoch != link_epoch_) {
    indirect_links_.reset(*site);
    site->activation_epoch = link_epoch_;
    site->next_active = link_context_->active_indirect_links;
    link_context_->active_indirect_links = site;
  }
  /* Generated code compares a cell with the guest's branch target. */
  const auto target_pc = translation_key_pc(target.key);
  for (std::size_t index = 0; index < site->entries.size(); ++index) {
    auto &entry = site->entries[index];
    if (entry.guest_pc != target_pc)
      continue;
    entry.link = target.link;
#if UML_JIT_RUNTIME_DIAGNOSTICS
    ++indirect_link_diagnostics_.trains;
#endif
    return;
  }
  const auto replacement = site->next_replacement & 1U;
  auto &entry = site->entries[replacement];
  /*
   * Publish the host-owned entry table before the comparison key. Execution
   * is single-threaded per executor, but this order also prevents a matching
   * key from ever exposing an uninitialized pointer during diagnostics.
   */
  entry.link = target.link;
  entry.guest_pc = target_pc;
  site->next_replacement ^= 1U;
#if UML_JIT_RUNTIME_DIAGNOSTICS
  ++indirect_link_diagnostics_.trains;
#endif
}

void JitExecutor::Implementation::discard_links() noexcept {
  if (link_context_ == nullptr)
    return;
  link_context_->active_links = nullptr;
}

void JitExecutor::Implementation::deactivate_links() noexcept {
  if (link_context_ == nullptr)
    return;
  for (auto *link = link_context_->active_links; link != nullptr;
       link = link->next_active)
    arena_.deactivate_links({&link, 1});
  discard_links();
}

void JitExecutor::Implementation::deactivate_links_overlapping(
    std::span<const darwin_uml_static_code_change> ranges) noexcept {
  if (link_context_ == nullptr)
    return;
  auto **cursor = &link_context_->active_links;
  while (auto *link = *cursor) {
#if UML_JIT_RUNTIME_DIAGNOSTICS
    ++cache_validation_diagnostics_.link_records_walked;
#endif
    /* A record with no extent says nothing about what it was made from. */
    bool covered = link->guest_span_bytes == 0;
    if (!covered) {
      const auto first = aarch32::key_fetch_address(link->guest_pc);
      const auto last = first + link->guest_span_bytes;
      for (const auto &range : ranges) {
        const auto end = range.address + range.length;
        if (range.address < last && (end < range.address || end > first)) {
          covered = true;
          break;
        }
      }
    }
    if (!covered) {
      cursor = &link->next_active;
      continue;
    }
    *cursor = link->next_active;
    link->next_active = nullptr;
    arena_.deactivate_links({&link, 1});
#if UML_JIT_RUNTIME_DIAGNOSTICS
    ++cache_validation_diagnostics_.link_records_retired;
#endif
  }
}

[[nodiscard]] bool JitExecutor::Implementation::retire_changed_code(
    unsigned long generation, std::uint64_t from, std::uint64_t to) noexcept {
  /* The counters of one address space only grow; anything else is a context
   * this history does not describe. */
  if (link_context_ == nullptr || from >= to || execution_context_ == nullptr ||
      execution_generation_ != generation)
    return false;
  std::array<darwin_uml_static_code_change, 32> ranges;
  std::uint64_t current = 0;
  const auto count = darwin_uml_static_vm_execution_context_code_change_ranges(
      execution_context_, from, ranges.data(), ranges.size(), &current);
  if (count < 0 || current < to)
    return false;
  for (int index = 0; index < count; ++index)
    if (ranges[static_cast<std::size_t>(index)].length == 0)
      return false;
  deactivate_links_overlapping(
      {ranges.data(), static_cast<std::size_t>(count)});
  return true;
}

void JitExecutor::Implementation::deactivate_indirect_links() noexcept {
  if (link_context_ == nullptr)
    return;
  for (auto *site = link_context_->active_indirect_links; site != nullptr;
       site = site->next_active) {
#if UML_JIT_RUNTIME_DIAGNOSTICS
    ++indirect_link_diagnostics_.deactivated_sites;
#endif
    indirect_links_.reset(*site);
  }
  link_context_->active_indirect_links = nullptr;
}

[[gnu::noinline]] void JitExecutor::Implementation::refresh_link(CompiledBlock &block) {
  if (block.link == nullptr) {
    block.link_epoch = link_epoch_;
    return;
  }
  JitBlockLinkActivation activation{
      .instruction_count = block.instruction_count,
      .guest_span_bytes = static_cast<std::uint16_t>(
          block.saved_units *
          aarch32::isa_unit_bytes(aarch32::key_isa(block.key))),
      .epoch = link_epoch_,
  };
  if (block.link_target_safe) {
    const auto requirements =
        link_state_requirements(block.accesses_fp_state, block.native_fp);
    const auto publication =
        link_capability(JitLinkCapability::store_publication);
    for (std::size_t index = 0;
         index < jit_link_selector_capabilities.size(); ++index) {
      const auto capabilities = jit_link_selector_capabilities[index];
      if ((capabilities & requirements) != requirements ||
          (block.direct_memory_write_mask != 0 &&
           (capabilities & publication) == 0U))
        continue;
      activation.allowed_selectors |= std::uint32_t{1} << index;
    }
    activation.internal_entry = block.internal_entry;
  }
  arena_.activate_link(*block.link, activation);
  /* The list holds every record that has been active since it was last
   * emptied or unlinked, once: a record refreshed without selectors (and so
   * not listed) can be refreshed with them later in the same epoch. */
  if (activation.allowed_selectors != 0 && block.link->listed == 0) {
    block.link->listed = 1;
    block.link->next_active = link_context_->active_links;
    link_context_->active_links = block.link;
  }
  block.link_epoch = link_epoch_;
}

void JitExecutor::Implementation::refresh_cached_link_target(
    std::uint64_t key) {
  if (link_generation_ == 0)
    return;
  auto &set = (*block_cache_)[cache_index(
      link_generation_, key, geometry_.cache_sets)];
  for (auto &block : set.ways) {
    if (block.function == nullptr || block.generation != link_generation_ ||
        block.code_changes != link_code_changes_ || block.key != key)
      continue;
    refresh_link(block);
    return;
  }
}

} // namespace uml::cpu::arm64
