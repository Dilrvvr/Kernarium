// SPDX-License-Identifier: GPL-2.0-or-later

#include "jit_executor_internal.hpp"
#include "v2/v2_links.hpp"

#include "v2/v2_runtime.hpp"

#include "cpu/arm64/aarch32/guest_key.hpp"
#include "cpu/arm64/aarch32/guest_validation.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <new>
#include <span>

namespace uml::cpu::arm64 {

[[nodiscard]] JitCacheValidationResult
JitExecutor::Implementation::validate_stale_block(
    const CompiledBlock &block, std::uint64_t changes,
    StaticGuestMemory &memory) {
  /* The saved units are the block's guest words, or for T32 its halfwords,
   * read where the key says they lie (aarch32/guest_key.hpp). */
  const auto isa = aarch32::key_isa(block.key);
  const std::size_t unit_limit =
      isa == aarch32::GuestIsa::t32 ? 2 * maximum_block_instructions
                                    : maximum_block_instructions;
  if (block.instruction_count == 0 ||
      block.instruction_count > maximum_block_instructions ||
      block.saved_units == 0 || block.saved_units > unit_limit ||
      block.saved_guest_words == nullptr)
    return JitCacheValidationResult::mismatch;

  /*
   * This runs on every stale hit in production builds, so it fetches
   * page-bounded runs and compares each run once, with the page-splitting
   * loop fetch_guest_units() (aarch32/guest_fetch.hpp) uses for a window.
   *
   * Validation reports mismatch at the first differing word, and fault only
   * for an unreadable word it reaches before any mismatch. A failed bulk fetch
   * cannot tell which of those applies, so a failed run falls back to the
   * word-at-a-time path over that run rather than reporting either outcome
   * for the whole span.
   */
  constexpr std::uint64_t guest_page_size = DARWIN_UML_GUEST_PAGE_SIZE;
  GuestWordBuffer fetched{};
  switch (aarch32::validate_guest_units(
      block.key, block.saved_units,
      reinterpret_cast<const std::byte *>(block.saved_guest_words),
      std::as_writable_bytes(std::span{fetched}), guest_page_size,
      [&memory](std::uint64_t address, std::span<std::byte> bytes) {
        return memory.fetch(address, bytes);
      },
      true)) {
  case aarch32::GuestValidation::match:
    break;
  case aarch32::GuestValidation::mismatch:
    return JitCacheValidationResult::mismatch;
  case aarch32::GuestValidation::fault:
    return JitCacheValidationResult::fault;
  }

  /*
   * The exact-byte proof is useful only for the sequence whose transition
   * caused this lookup. A concurrent code publication after the first
   * sequence snapshot must leave the old link inactive and retry through
   * the normal miss path.
   */
  const auto current =
      darwin_uml_static_vm_execution_context_sequences(execution_context_);
  if (current.execution_interrupt != 0 ||
      current.mapping_changes != mapping_changes_ ||
      current.code_changes != changes)
    return JitCacheValidationResult::sequence_race;
  return JitCacheValidationResult::hit;
}

[[nodiscard]] bool JitExecutor::Implementation::holds_saved_words(
    const CompiledBlock &block, std::span<const std::byte> fetched) noexcept {
  return block.saved_guest_words != nullptr &&
         std::memcmp(block.saved_guest_words, fetched.data(),
                     fetched.size()) == 0;
}

[[nodiscard]] CompiledBlock *JitExecutor::Implementation::find(unsigned long generation,
                                  std::uint64_t changes, std::uint64_t key,
                                  StaticGuestMemory &memory) {
  const auto set_index = cache_index(generation, key, geometry_.cache_sets);
  auto &set = (*block_cache_)[set_index];
  CompiledBlock *stale{};
  for (std::size_t way = 0; way < set.ways.size(); ++way) {
    auto &block = set.ways[way];
    if (block.function != nullptr && block.generation == generation &&
        block.code_changes == changes && block.key == key) {
      block.stamp = ++stamp_;
      activate_link(block);
      return &block;
    }
    if (block.function != nullptr && block.generation == generation &&
        block.key == key &&
        (stale == nullptr || block.stamp > stale->stamp)) {
      stale = &block;
    }
  }
#if UML_JIT_RUNTIME_DIAGNOSTICS
  if (!reuse_validated_stale_blocks_ || stale == nullptr)
#else
  if (stale == nullptr)
#endif
    return nullptr;

#if UML_JIT_RUNTIME_DIAGNOSTICS
  ++cache_validation_diagnostics_.validation_attempts;
#endif
  switch (validate_stale_block(*stale, changes, memory)) {
  case JitCacheValidationResult::hit:
#if UML_JIT_RUNTIME_DIAGNOSTICS
    ++cache_validation_diagnostics_.validation_hits;
#endif
    stale->code_changes = changes;
    stale->stamp = ++stamp_;
    activate_link(*stale);
    return stale;
  case JitCacheValidationResult::mismatch:
#if UML_JIT_RUNTIME_DIAGNOSTICS
    ++cache_validation_diagnostics_.validation_mismatches;
    /* A block with no saved words mismatches whatever it holds, so only a
     * block that was compared and found changed is a ranged miss. */
    cache_validation_diagnostics_.link_ranged_misses +=
        stale->saved_guest_words != nullptr && stale->link != nullptr &&
        stale->link->allowed_selectors != 0 &&
        stale->link->activation_epoch == link_epoch_;
#endif
    *stale = {};
    break;
  case JitCacheValidationResult::fault:
#if UML_JIT_RUNTIME_DIAGNOSTICS
    ++cache_validation_diagnostics_.validation_faults;
#endif
    *stale = {};
    break;
  case JitCacheValidationResult::sequence_race:
#if UML_JIT_RUNTIME_DIAGNOSTICS
    ++cache_validation_diagnostics_.validation_sequence_races;
#endif
    break;
  }
  return nullptr;
}

[[nodiscard]] CompiledBlock *JitExecutor::Implementation::replacement(
    unsigned long generation, std::uint64_t changes, std::uint64_t key) {
  const auto set_index = cache_index(generation, key, geometry_.cache_sets);
  auto &set = (*block_cache_)[set_index];
  std::size_t selected_way = 0;
  for (std::size_t way = 0; way < set.ways.size(); ++way)
    if (set.ways[way].function == nullptr ||
        set.ways[way].stamp < set.ways[selected_way].stamp)
      selected_way = way;
  auto *selected = &set.ways[selected_way];
#if UML_JIT_RUNTIME_DIAGNOSTICS
  cache_validation_diagnostics_.cache_replacements +=
      selected->function != nullptr;
#endif
  *selected = {};
  selected->generation = generation;
  selected->code_changes = changes;
  selected->key = key;
  selected->stamp = ++stamp_;
  return selected;
}

CompiledBlock &JitExecutor::Implementation::store_native(unsigned long generation, std::uint64_t changes,
                            std::uint64_t key, JitFunction function,
                            std::uintptr_t internal_entry,
                            JitBlockLink *target_link,
                            std::span<const JitRelocation> relocations,
                            std::size_t direct_link_refusals,
                            std::span<const std::uint32_t> guest_words,
                            std::size_t instruction_count, std::size_t units,
                            std::uint64_t memory_write_mask,
                            std::uint64_t direct_memory_write_mask,
                            bool accesses_fp_state, bool link_target_safe,
                            bool native_fp,
                            bool guest_illegal
) {
#if !UML_JIT_RUNTIME_DIAGNOSTICS
  (void)direct_link_refusals;
#endif
  auto &block = *replacement(generation, changes, key);
  if (guest_words.size() <= saved_words_capacity_ - saved_words_used_) {
    auto *saved = saved_words_.get() + saved_words_used_;
    saved_words_used_ += guest_words.size();
    std::copy(guest_words.begin(), guest_words.end(), saved);
    block.saved_guest_words = saved;
  }
#if UML_JIT_RUNTIME_DIAGNOSTICS || UML_JIT_MEASUREMENT
  else {
#if UML_JIT_RUNTIME_DIAGNOSTICS
    ++cache_validation_diagnostics_.saved_word_shortfalls;
#endif
#if UML_JIT_MEASUREMENT
    ++measurement_.saved_word_shortfalls;
#endif
  }
#endif
  block.function = function;
  block.internal_entry = internal_entry;
  block.link = target_link;
#if UML_JIT_RUNTIME_DIAGNOSTICS
  cache_validation_diagnostics_.target_link_refusals +=
      block.link == nullptr;
  cache_validation_diagnostics_.direct_link_refusals +=
      direct_link_refusals;
  if (links_.size() >
      cache_validation_diagnostics_.direct_link_table_high_water)
    cache_validation_diagnostics_.direct_link_table_high_water =
        links_.size();
#endif
  block.instruction_count = instruction_count;
  block.saved_units = static_cast<std::uint8_t>(units);
  block.memory_write_mask = memory_write_mask;
  block.direct_memory_write_mask = direct_memory_write_mask;
  block.accesses_fp_state = accesses_fp_state;
  block.link_target_safe = link_target_safe;
  block.native_fp = native_fp;
  block.guest_illegal = guest_illegal;
#if UML_JIT_RUNTIME_DIAGNOSTICS
  ++cache_validation_diagnostics_.translations;
#endif
  for (const auto &relocation : relocations)
    if (relocation.kind == JitRelocationKind::direct_link)
      refresh_cached_link_target(relocation.key);
  activate_link(block);
  return block;
}

void JitExecutor::Implementation::clear_cache() noexcept {
#if UML_JIT_MEASUREMENT
  ++measurement_.cache_clears;
  measurement_.link_records_at_clear += links_.size();
#endif
  v2_vectors_warm_ = 0;
  for (auto &set : *block_cache_)
    set = {};
  const auto generation = link_generation_;
  const auto changes = link_code_changes_;
  const auto initialized = link_sequence_initialized_;
  for (auto &context : link_contexts_) {
    link_context_ = &context;
    deactivate_indirect_links();
    discard_links();
  }
  link_contexts_ = {};
  link_context_ = nullptr;
  links_.clear();
  indirect_links_.clear();
  if (indirect_targets_ != nullptr)
    std::fill_n(indirect_targets_.get(), jit_indirect_target_count,
                JitIndirectTarget{});
  pending_indirect_ = {};
  tracked_store_arena_.reset();
  /* The cold stubs of the cleared units go with them, and the links between
   * them (the arena's code is discarded next, so no patched word is
   * written). */
  if (v2_context_ != nullptr) {
    v2_context_->sites.clear();
    v2_context_->links->reset();
#if UML_JIT_MEASUREMENT
    v2_measure_clear();
#endif
  }
#if UML_JIT_RUNTIME_DIAGNOSTICS
  v2_unit_kinds_.clear();
#endif
  saved_words_used_ = 0;
  link_generation_ = 0;
  link_code_changes_ = 0;
  ::uml::platform::noteJitUnlinkedHits(unlinked_hits_ %
                                       a32_unlinked_hit_batch);
  unlinked_hits_ = 0;
  link_sequence_initialized_ = false;
  if (initialized)
    prepare_links(generation, changes);
}

} // namespace uml::cpu::arm64
