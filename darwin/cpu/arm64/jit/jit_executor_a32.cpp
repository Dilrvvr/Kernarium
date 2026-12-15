// SPDX-License-Identifier: GPL-2.0-or-later
//
// The AArch32 side of the JIT executor: the block entry for an A32 or T32
// translation (run_a32_block), which finds or compiles the block for the key
// the task's PC holds. The cache, arena and link tables are the A64 ones.

#include "jit_emitter.hpp"
#include "jit_executor_internal.hpp"

#include "a32/a32_compiler.hpp"
#include "a32/a32_helpers.hpp"
#include "jit_semantic_memory.hpp"
#include "jit_semantic_reservation.hpp"

#include "cpu/arm64/aarch32/guest_fetch.hpp"
#include "cpu/arm64/aarch32/guest_key.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <span>
#include <utility>

namespace uml::cpu::arm64 {

namespace {

/* The most guest bytes one block reads: maximum_block_instructions T32
 * instructions of two halfwords. */
constexpr std::size_t maximum_block_bytes =
    maximum_block_instructions * sizeof(std::uint32_t);
constexpr std::size_t maximum_block_elements = maximum_block_instructions;

/* Up to bytes.size() guest bytes where the AArch32 key's code lies, the
 * count read: a page at a time, ending at an unreadable page and at the end
 * of the 4 GiB address space. Out of line, as the block entry is hot. */
[[nodiscard, gnu::noinline]] std::size_t
fetch_a32_bytes(StaticGuestMemory &memory, std::uint64_t key,
                std::span<std::byte> bytes) {
  const std::uint64_t base = aarch32::key_fetch_address(key);
  const std::uint64_t limit = std::uint64_t{1} << 32;
  const std::size_t wanted = static_cast<std::size_t>(
      std::min<std::uint64_t>(bytes.size(), limit - base));
  return aarch32::fetch_guest_units(
      base, 1, bytes.first(wanted), page_size,
      [&memory](std::uint64_t address, std::span<std::byte> out) {
        return memory.fetch(address, out);
      });
}

/* The code read at an AArch32 key. */
struct A32Code {
  std::size_t available;  // bytes read, up to the buffer's size
  std::size_t length;     // bytes of the first instruction; 0: not all read
};

/* Reads up to bytes.size() bytes of code at the key and works out the length
 * of its first instruction. Inline in the block entry, which is hot: an
 * out-of-line copy changes the registers its hit path uses. */
[[nodiscard, gnu::always_inline]] inline A32Code
fetch_a32_code(StaticGuestMemory &memory, std::uint64_t key,
               std::span<std::byte> bytes) {
  const auto available = fetch_a32_bytes(memory, key, bytes);
  std::size_t length = 4;
  if (aarch32::key_isa(key) == aarch32::GuestIsa::t32) {
    length = 2;
    if (available >= 2) {
      std::uint16_t first;
      std::memcpy(&first, bytes.data(), sizeof first);
      length = aarch32::thumb_length(first);
    }
  }
  return {.available = available, .length = available < length ? 0 : length};
}

} // namespace

/* The tracked-store variant of a block (jit_executor_execution.cpp's
 * tracked_store_function) for an AArch32 translation. */
[[nodiscard]] JitFunction JitExecutor::Implementation::tracked_store_function_a32(
    CompiledBlock &block, StaticGuestMemory &memory) {
  if (block.tracked_function != nullptr)
    return block.tracked_function;
  if (block.saved_guest_words == nullptr)
    return nullptr;
  alignas(8) std::array<std::byte, maximum_block_bytes> bytes{};
  const auto isa = aarch32::key_isa(block.key);
  const auto length = block.saved_units * aarch32::isa_unit_bytes(isa);
  if (fetch_a32_bytes(memory, block.key, std::span{bytes}.first(length)) !=
      length)
    return nullptr;
  if (!holds_saved_words(block,
                         std::span<const std::byte>{bytes}.first(length)))
    return nullptr;
  compile_arena_.reset();
  jit::a32::A32Compiler compiler{nullptr, nullptr, true, nullptr,
                                 &compile_arena_};
  const auto compiled =
      compiler.compile({.key = block.key, .bytes = std::span{bytes}.first(length)});
  return store_tracked_variant(block, compiled.translation,
                               compiled.guest_units);
}

/* A private translation of exactly the first instruction, with the ITSTATE
 * the entry holds. */
[[nodiscard]] std::optional<JitExecutor::Implementation::SingleInstructionTranslation>
JitExecutor::Implementation::translate_a32_single(
    std::uint64_t key, std::span<const std::byte> bytes, std::uint8_t itstate,
    bool track_direct_stores) {
  jit::a32::A32Compiler compiler{nullptr, nullptr, track_direct_stores};
  const auto compiled =
      compiler.compile({.key = key,
                        .bytes = bytes,
                        .itstate = aarch32::ItState{itstate},
                        .single = true});
  return store_single_translation(compiled.translation);
}

/* The exclusive a translation deferred (its cold path returned with the
 * instruction word in the chain state and its key in cpu.pc): run it now,
 * after the block's store publication has ended. */
[[nodiscard]] Event JitExecutor::Implementation::run_deferred_a32_exclusive(
    CpuState &cpu, std::uint32_t word, std::size_t &executed) {
  const auto prefix = executed;
  const auto result =
      uml_arm64_jit_a32_execute(&cpu, &tlb_, word, cpu.pc, cpu.a32_itstate);
  const auto [event, retired] = unpack_jit_result(result);
  executed = prefix + retired;
#if UML_JIT_MEASUREMENT
  ++measurement_.a32_deferred_exclusives;
  measurement_.a32_retired += retired;
  measurement_.a32_helper_calls +=
      std::exchange(jit_measurement_a32_helper_calls, std::uint64_t{});
#endif
  if (event == Event::memory_fault)
    tlb_.discard(tlb_.fault_address);
  return event;
}

/* One instruction, uncached and unlinked: an entry in the middle of an IT
 * block, a single step, or a block that could not be translated whole. */
[[nodiscard]] Event JitExecutor::Implementation::run_a32_single(
    CpuState &cpu, StaticGuestMemory &memory, std::size_t &executed) {
  executed = 0;
#if UML_JIT_RUNTIME_DIAGNOSTICS
  sample_dispatch();
#endif
#if UML_JIT_MEASUREMENT
  ++measurement_.a32_singles;
#endif
  alignas(8) std::array<std::byte, 4> bytes{};
  const auto key = cpu.pc;
  const auto code = fetch_a32_code(memory, key, bytes);
  if (code.length == 0) {
    record_fetch_fault(memory);
    return Event::memory_fault;
  }
  const auto bytes_view = std::span<const std::byte>{bytes}.first(code.length);
  const auto translation =
      translate_a32_single(key, bytes_view, cpu.a32_itstate, false);
  if (!translation)
    return Event::fatal;
  std::uint32_t deferred_exclusive = 0;
  const auto published = invoke_single_instruction_published(
      cpu, *translation,
      [&] {
        return translate_a32_single(key, bytes_view, cpu.a32_itstate, true);
      },
      executed, deferred_exclusive);
  if (!published)
    return Event::fatal;
  auto event = *published;
#if UML_JIT_MEASUREMENT
  measurement_.a32_retired += executed;
#endif
  if (deferred_exclusive != 0U)
    event = run_deferred_a32_exclusive(cpu, deferred_exclusive, executed);
  reconcile_reservation(cpu, executed);
  return event;
}

[[nodiscard]] Event JitExecutor::Implementation::run_a32_block(
    CpuState &cpu, StaticGuestMemory &memory, unsigned long generation,
    std::size_t &executed) {
  if (!cache_lease_.admitted()) {
    executed = 0;
    return Event::fatal;
  }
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
  if (!geometry_.linkless() && indirect_targets_ == nullptr)
    indirect_targets_ = std::make_unique<JitIndirectTarget[]>(
        jit_indirect_target_count);

  const auto key = cpu.pc;
  if (!aarch32::key_is_canonical(key) || !aarch32::key_is_aarch32(key))
    return Event::pc_alignment;
  const auto pending_source =
      consume_pending_indirect(cpu, generation, sequences.code_changes, key);

  /* A single step, and an entry in the middle of an IT block, run one
   * instruction at a time and never link. */
  if (single_step_ || cpu.a32_itstate != 0U)
    return run_a32_single(cpu, memory, executed);

  auto *block = find(generation, sequences.code_changes, key, memory);
  /* A block that a full table left without a record is entered through the
   * dispatcher however warm it is. Once that has happened often enough the
   * cache is recycled, so that the code that runs now gets records again. */
  if (block != nullptr && block->link == nullptr && block->link_target_safe &&
      links_.capacity() != 0 && count_unlinked_hit()) {
#if UML_JIT_RUNTIME_DIAGNOSTICS
    ++cache_validation_diagnostics_.link_table_resets;
#endif
#if UML_JIT_MEASUREMENT
    ++measurement_.link_table_resets;
#endif
    ::uml::platform::noteJitLinkRecycle();
#if UML_JIT_MEASUREMENT
    {
      JitOutsideClear timing{measurement_};
#endif
      clear_cache();
      arena_.reset();
#if UML_JIT_MEASUREMENT
    }
#endif
    block = nullptr;
  }
  if (block == nullptr) {
    alignas(8) std::array<std::byte, maximum_block_bytes> bytes{};
    const auto isa = aarch32::key_isa(key);
    const auto code = fetch_a32_code(memory, key, bytes);
    if (code.length == 0) {
      record_fetch_fault(memory);
      return Event::memory_fault;
    }
    const auto length = code.available;
    std::array<std::uint32_t, maximum_block_elements> elements{};
    std::memcpy(elements.data(), bytes.data(), length);
    const auto element_count = (length + sizeof(std::uint32_t) - 1U) /
                               sizeof(std::uint32_t);
    const auto fetched_elements =
        std::span<const std::uint32_t>{elements}.first(element_count);
    /* A compilation's words live in its compiler, which therefore outlives
     * the store. The arena is emptied once, before the first compiler;
     * the retry's compiler, made while the first is alive, takes what is
     * left of it and the heap beyond that. */
    const auto make_compiler = [&] {
      const auto direct = geometry_.linkless()
                              ? nullptr : &Implementation::resolve_block_link;
      const auto indirect = geometry_.linkless()
                                ? nullptr : &Implementation::resolve_indirect_link;
      return jit::a32::A32Compiler{this, direct, false, indirect, &compile_arena_};
    };
    const jit::a32::Request request{
        .key = key, .bytes = std::span<const std::byte>{bytes}.first(length)};
#if UML_JIT_MEASUREMENT
    jit::a32::PhaseTicks phase_ticks{};
#endif
    const auto configure = [&](jit::a32::A32Compiler &compiler) {
      compiler.count_prospective_head(arena_.has_slabs());
#if UML_JIT_MEASUREMENT
      compiler.count_link_transitions(measurement_options_.traffic);
      compiler.measure_phases(measurement_options_.phases);
      compiler.collect_phase_ticks(&phase_ticks);
#endif
    };
#if UML_JIT_MEASUREMENT
    A32RequestParts parts{};
    A32RequestWork work{};
    const auto request_start = jit_measurement_ticks();
    JitRequestClock clock{parts.a32_compile_ticks};
#endif
    compile_arena_.reset();
#if UML_JIT_MEASUREMENT
    ++work.a32_compiles;
#endif
    auto compiler = make_compiler();
    configure(compiler);
    auto compiled = compiler.compile(request);
#if UML_JIT_MEASUREMENT
    clock.part(parts.a32_store_ticks);
    const auto count_compile = [&] {
      parts.a32_decode_ticks += phase_ticks.decode;
      parts.a32_probe_ticks += phase_ticks.probe;
      parts.a32_probe_compiles += phase_ticks.probe_compiles;
      parts.a32_emit_ticks += phase_ticks.emit;
      parts.a32_finish_ticks += phase_ticks.finish;
      phase_ticks = {};
    };
    count_compile();
    // The request's bracket, parts and work reach the reporter together.
    const auto finish = [&] {
      measurement_.publish_a32_request(clock.finish_request(request_start),
                                       parts, work);
    };
#endif
#if UML_JIT_RUNTIME_DIAGNOSTICS
    cache_validation_diagnostics_.direct_link_refusals +=
        compiled.translation.direct_link_refusals;
    cache_validation_diagnostics_.indirect_link_refusals +=
        compiled.translation.indirect_link_refusals;
#endif
    const auto valid_compilation = [&](const jit::a32::Result &candidate) {
      const auto &translation = candidate.translation;
      return !translation.words.empty() &&
             translation.guest_instructions != 0 &&
             translation.guest_instructions <= maximum_block_instructions &&
             valid_link_state_metadata(translation.accesses_fp_state,
                                       translation.native_fp);
    };
    if (!valid_compilation(compiled)) {
#if UML_JIT_MEASUREMENT
      parts.a32_failed_ticks = parts.a32_compile_ticks;
      ++parts.a32_failed_compiles;
      finish();
#endif
      return run_a32_single(cpu, memory, executed);
    }
    const auto elements_of = [&](const jit::a32::Result &candidate) {
      const auto bytes_used =
          candidate.guest_units * aarch32::isa_unit_bytes(isa);
      return fetched_elements.first(
          (bytes_used + sizeof(std::uint32_t) - 1U) / sizeof(std::uint32_t));
    };
    const auto install = [&]([[maybe_unused]] const jit::a32::EmissionCounts
                                  &counts,
                              const jit::a32::Result &candidate,
                              const jit::detail::ExecutableArena::StoredBlock
                                  &stored) {
      const auto &compiled_translation = candidate.translation;
#if UML_JIT_MEASUREMENT
      work.a32_compiled_instructions +=
          compiled_translation.guest_instructions;
      work.a32_compiled_words += compiled_translation.words.size();
      work.a32_compiled_hot_words += compiled_translation.hot_words;
      work.a32_sites_eligible += counts.sites[0];
      work.a32_sites_not_kept += counts.sites[1];
      work.a32_sites_scratch_window += counts.sites[2];
      work.a32_sites_dirty_vector += counts.sites[3];
      work.a32_sites_pending_shadow += counts.sites[4];
      work.a32_sites_address += counts.sites[5];
      work.a32_sites_no_head += counts.sites[6];
      work.a32_sites_other_slow += counts.sites[7];
      work.a32_sites_dirty_vector_shadowed +=
          counts.dirty_vector_shadowed;
      work.a32_sites += counts.memory_sites;
      work.a32_needs_s += counts.needs_s;
      work.a32_crossing_paths += counts.crossing_paths;
      work.a32_crossing_tests += counts.crossing_tests;
      work.a32_fold_sites += counts.fold_sites;
      work.a32_slow_eligible += counts.slow_eligible;
      work.a32_slow_excluded += counts.slow_excluded;
      work.a32_all_convert += counts.all_convert;
      work.a32_last_refill_read += counts.last_refill_read;
      work.a32_last_refill_write += counts.last_refill_write;
      work.a32_last_slow += counts.last_slow;
      work.a32_bulk_tail += counts.bulk_tail;
      work.a32_direct_exits_with_record +=
          counts.exits.direct_with_record;
      work.a32_direct_exits_without_record +=
          counts.exits.direct_without_record;
      work.a32_indirect_exits_with_record +=
          counts.exits.indirect_with_record;
      work.a32_indirect_exits_without_record +=
          counts.exits.indirect_without_record;
      work.a32_first_fallbacks += counts.exits.first_fallbacks;
      work.a32_noncanonical_targets += counts.noncanonical_targets;
      work.a32_kept_entry += counts.kept_entry;
      work.a32_pool_padding_words += counts.pool_padding_words;
      work.a32_traffic_words += counts.traffic_words;
      work.a32_placement_padding_bytes += stored.placement_padding_bytes;
      work.relocation_bucket_plus_one = static_cast<std::uint8_t>(
          std::min<unsigned>(counts.relocation_bucket,
                             a32_relocation_buckets - 1) + 1U);
      work.a32_cold_words_tlb += compiled_translation.cold_words[0];
      work.a32_cold_words_cross += compiled_translation.cold_words[1];
      work.a32_cold_words_float += compiled_translation.cold_words[2];
      work.a32_cold_words_fault += compiled_translation.cold_words[3];
      work.a32_cold_words_slow += compiled_translation.cold_words[4];
      work.a32_cold_words_excl_slow += compiled_translation.cold_words[5];
      work.a32_cold_words_excl_rollback += compiled_translation.cold_words[6];
      work.a32_cold_words_illegal += compiled_translation.cold_words[7];
      work.a32_cold_words_branch += compiled_translation.cold_words[8];
      work.a32_cold_words_code_changed += compiled_translation.cold_words[9];
      if (compiled_translation.accesses_fp_state) {
        ++work.a32_compiled_fp_blocks;
        work.a32_compiled_fp_words += compiled_translation.words.size();
      }
#endif
      const auto internal_entry =
          reinterpret_cast<std::uintptr_t>(stored.code) +
          compiled_translation.internal_entry_word * sizeof(std::uint32_t);
      return &store_native(
          generation, sequences.code_changes, key,
          sign_jit_function<JitFunction>(stored.code), internal_entry,
          stored.target_link, compiled_translation.relocations,
          stored.direct_link_refusals, elements_of(candidate),
          compiled_translation.guest_instructions, candidate.guest_units,
          compiled_translation.memory_write_mask,
          compiled_translation.direct_memory_write_mask,
          compiled_translation.accesses_fp_state,
          compiled_translation.link_target_safe, compiled_translation.native_fp,
          compiled_translation.guest_illegal);
    };
    /* A block whose links the tables cannot take runs unlinked. */
    const auto store = [&](const jit::a32::Result &attempt) {
      return arena_.store_block(key, attempt.translation.words,
                                attempt.translation.relocations, {},
                                links_, empty_link_, generation, true
#if UML_JIT_MEASUREMENT
                                , measurement_options_.phases
#endif
                                );
    };
    auto stored = store(compiled);
#if UML_JIT_MEASUREMENT
    clock.part(stored ? parts.a32_install_ticks : parts.a32_reset_ticks);
    parts.a32_copy_ticks += stored.copy_ticks;
    parts.a32_invalidate_ticks += stored.invalidate_ticks;
#endif
    if (stored) {
      block = install(compiler.counts(), compiled, stored);
    } else {
#if UML_JIT_RUNTIME_DIAGNOSTICS
      ++(stored.links_exhausted
             ? cache_validation_diagnostics_.link_table_resets
             : cache_validation_diagnostics_.arena_resets);
#endif
#if UML_JIT_MEASUREMENT
      ++work.a32_stores_retried;
      ++(stored.links_exhausted ? work.link_table_resets : work.arena_resets);
#endif
      clear_cache();
      arena_.reset();
#if UML_JIT_MEASUREMENT
      clock.part(parts.a32_retry_compile_ticks);
#endif
      auto retry_compiler = make_compiler();
      configure(retry_compiler);
      auto retry = retry_compiler.compile(request);
#if UML_JIT_MEASUREMENT
      clock.part(parts.a32_retry_store_ticks);
      count_compile();
#endif
#if UML_JIT_RUNTIME_DIAGNOSTICS
      cache_validation_diagnostics_.direct_link_refusals +=
          retry.translation.direct_link_refusals;
      cache_validation_diagnostics_.indirect_link_refusals +=
          retry.translation.indirect_link_refusals;
#endif
      if (!valid_compilation(retry)) {
#if UML_JIT_MEASUREMENT
        parts.a32_failed_ticks = parts.a32_retry_compile_ticks;
        ++parts.a32_failed_compiles;
        finish();
#endif
        return run_a32_single(cpu, memory, executed);
      }
      stored = store(retry);
      if (!stored) {
#if UML_JIT_MEASUREMENT
        finish();
#endif
        return run_a32_single(cpu, memory, executed);
      }
#if UML_JIT_MEASUREMENT
      clock.part(parts.a32_install_ticks);
      parts.a32_copy_ticks += stored.copy_ticks;
      parts.a32_invalidate_ticks += stored.invalidate_ticks;
#endif
      block = install(retry_compiler.counts(), retry, stored);
    }
#if UML_JIT_MEASUREMENT
    finish();
#endif
  }
  if (pending_source)
    train_indirect(*pending_source, *block);
#if UML_JIT_RUNTIME_DIAGNOSTICS
  sample_dispatch();
#endif
  std::uint32_t deferred_exclusive = 0;
  /* `published` says that the dispatch holds the store publication, which a
   * chain that goes on into a block with stores needs (a link to such a block
   * requires it). */
  const auto execute_native = [&](JitFunction function, bool tracked_stores,
                                  bool published) -> Event {
#if UML_JIT_RUNTIME_DIAGNOSTICS
    count_dispatch();
#endif
#if UML_JIT_MEASUREMENT
    ++measurement_.a32_dispatches;
#endif
    if (tracked_stores)
      tracked_store_ranges_.fill({});
    std::uint8_t link_capabilities =
        published || block->direct_memory_write_mask != 0
            ? link_capability(JitLinkCapability::store_publication)
            : std::uint8_t{0};
#if UML_JIT_MEASUREMENT
    /* The traffic words follow the chain state, where the translations
     * compiled to count them look for them. */
    struct MeasuredChain final {
      JitChainState state;
      JitChainTraffic traffic;
    };
    static_assert(offsetof(MeasuredChain, traffic) == sizeof(JitChainState));
    MeasuredChain measured_chain{.state = {
        .stores = tracked_stores ? tracked_store_ranges_.data() : nullptr,
        .indirect_targets = indirect_targets_.get(),
        .indirect_target_tag = jit_indirect_target_tag(link_epoch_),
    }};
    JitChainState &chain = measured_chain.state;
#else
    JitChainState chain{
        .stores = tracked_stores ? tracked_store_ranges_.data() : nullptr,
        .indirect_targets = indirect_targets_.get(),
        .indirect_target_tag = jit_indirect_target_tag(link_epoch_),
    };
#endif
    /* The chain states what is set up, not what its first block needs: the
     * floating-point state is loaded for the whole run (and says so at no
     * cost), and the native environment, once a block has switched it on,
     * stays on until a helper or the end of the run restores it. A chain
     * that began at a block without floating-point code can then link into
     * one with it, instead of returning here for a chain that does. */
    cpu.access_fp_state();
    link_capabilities |=
        link_capability(JitLinkCapability::fp_state_materialized);
    if (block->native_fp)
      activate_native_fp_environment(cpu);
    if (cpu.gadget_fp_active)
      link_capabilities |=
          link_capability(JitLinkCapability::native_fp_environment);
    chain.link_selector = checked_link_selector(link_capabilities);
    const auto result = function(&cpu, &tlb_, &chain);
    if (tracked_stores)
      jit::semantic::invalidate_store_ranges(
          cpu, std::span<const JitStoreRange>{tracked_store_ranges_}.first(
                   block->instruction_count));
    const auto [event, current_executed] = unpack_jit_result(result);
    deferred_exclusive = chain.deferred_exclusive_instruction;
    executed = maximum_chain_instructions -
                   static_cast<std::size_t>(chain.remaining_instructions) +
               current_executed;
    if (event == Event::memory_fault)
      tlb_.discard(tlb_.fault_address);
#if UML_JIT_MEASUREMENT
    measurement_.a32_retired += executed;
    measurement_.a32_held_dispatches += tracked_stores;
    measurement_.a32_helper_calls +=
        std::exchange(jit_measurement_a32_helper_calls, std::uint64_t{});
    measurement_.a32_link_transitions += chain.link_transitions;
    measurement_.a32_memory_accesses += measured_chain.traffic.memory_accesses;
    measurement_.a32_tlb_probes_hot += measured_chain.traffic.tlb_probes_hot;
    measurement_.a32_tlb_probes_cold += measured_chain.traffic.tlb_probes_cold;
    measurement_.a32_tlb_refills += measured_chain.traffic.tlb_refills;
    if (event == Event::system_call)
      ++measurement_.a32_end_system_call;
    else if (event == Event::memory_fault)
      ++measurement_.a32_end_fault;
    else if (event != Event::continued)
      ++measurement_.a32_end_other_event;
    else if (chain.indirect_miss != nullptr)
      ++measurement_.a32_end_indirect_miss;
    else if (chain.deferred_exclusive_instruction == 0U) {
      if (executed + maximum_block_instructions > maximum_chain_instructions)
        ++measurement_.a32_end_budget;
      else
        ++measurement_.a32_end_unlinked;
    }
#endif
    if (event == Event::continued && chain.indirect_miss != nullptr)
      record_pending_indirect(chain.indirect_miss, chain.indirect_source_pc,
                              cpu, generation, sequences.code_changes);
    if (deferred_exclusive == 0U)
      reconcile_reservation(cpu, executed);
    return event;
  };

  /* Every dispatch holds the publication, so a block without stores may
   * link to one with stores and the stores of a chain are always inside it.
   * No exclusive helper runs inside it: a block hands the atomic it cannot
   * run natively back (the deferred exclusive), which runs below once the
   * publication has ended. While a reservation is held the stores of the
   * blocks a chain reaches would have to be tracked, so a block with stores
   * runs as its tracked variant, and one without runs after the publication
   * as a chain that links to no block with stores. */
  Event event{};
  bool tracked_unavailable = false;
  bool store_free_held = false;
  {
    JitBlockPublication publication{store_participant_,
                                    *cells.store_participant};
    if (!publication.needs_tracking()) {
      event = execute_native(block->function, false, true);
    } else if (block->direct_memory_write_mask == 0) {
      store_free_held = true;
    } else {
      const auto tracked = tracked_store_function_a32(*block, memory);
      if (tracked == nullptr)
        tracked_unavailable = true;
      else
        event = execute_native(tracked, true, true);
    }
  }
  if (store_free_held)
    event = execute_native(block->function, false, false);
  if (tracked_unavailable) {
    /* Nothing has executed: make progress with the first instruction as its
     * own translation. */
    return run_a32_single(cpu, memory, executed);
  }
  /* Without a deferred instruction the block's own run reconciled. */
  if (deferred_exclusive != 0U) {
    event = run_deferred_a32_exclusive(cpu, deferred_exclusive, executed);
    reconcile_reservation(cpu, executed);
  }
  return event;
}

Event JitExecutor::run_a32_block(CpuState &cpu, StaticGuestMemory &memory,
                                 unsigned long generation,
                                 std::size_t &executed) {
  if (implementation_ == nullptr) {
    executed = 0;
    return Event::fatal;
  }
  return implementation_->run_a32_block(cpu, memory, generation, executed);
}

} // namespace uml::cpu::arm64
