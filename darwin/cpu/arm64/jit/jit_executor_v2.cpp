// SPDX-License-Identifier: GPL-2.0-or-later
//
// The v2 side of the JIT executor (v2/): compiling a unit of the A64 words
// v2 lowers into the executor's arena as a cached block, and running it. A v2
// block is the cache's like any other (found by its key, validated by its
// saved words, replaced and cleared with the cache) but has no link record:
// the units are linked to each other by v2's own table (v2/v2_links.hpp).

#include "jit_executor_internal.hpp"
#include "jit_semantic_memory.hpp"
#include "jit_semantic_reservation.hpp"

#include "v2/v2_compiler.hpp"
#include "v2/v2_exclusive.hpp"
#include "v2/v2_links.hpp"
#include "v2/v2_runtime.hpp"

#include "cpu/arm64/jit/jit_emitter.hpp"

namespace uml::cpu::arm64 {

namespace {

namespace v2 = ::uml::cpu::arm64::jit::v2;

/* A dispatch enters a unit with the chain budget of the legacy backend, so a
 * unit (at most 64 instructions) can never fail its first charge. */
static_assert(v2::dispatch_budget ==
              static_cast<std::int64_t>(maximum_chain_instructions));
static_assert(v2::maximum_unit_instructions == maximum_block_instructions);

} // namespace

namespace {

/* The side records of a placed unit's cold stubs (v2_runtime.hpp). */
void register_sites(v2::SiteTable &table, const v2::UnitBuilder &unit,
                    const void *code) noexcept {
  const auto base = reinterpret_cast<std::uint64_t>(code);
  for (const auto &record : unit.sites()) {
    v2::MemSite site;
    site.pc = unit.pc() + 4U * std::uint64_t{record.index};
    /* The fault and the helper leave without retiring the instruction. */
    site.refund = static_cast<std::uint32_t>(unit.length()) - record.index;
    site.instruction = record.instruction;
    site.stub = base + 4U * std::uint64_t{record.stub_word};
    site.resume = record.terminal_only
                      ? 0U
                      : base + 4U * std::uint64_t{record.resume_word};
    site.helper = record.helper;
    site.write = record.write;
    site.span = record.span;
    site.align = record.align;
    site.sp_base = record.sp_base;
    table.add(site);
  }
}

#if UML_JIT_RUNTIME_DIAGNOSTICS
/* A diagnostics executor counts what its units' accesses do: the context's
 * entries are replaced by these, which count in the executor that is running
 * a unit on this thread and then do what the originals do. */
thread_local JitCacheValidationDiagnostics *counting = nullptr;
/* The test's observer of a refill (JitExecutorDiagnosticsOptions), set while
 * a dispatch runs a unit. */
thread_local void (*refill_observer)(void *) = nullptr;
thread_local void *refill_observer_context = nullptr;

const v2::ContextEntries &original_entries() noexcept {
  static const v2::ContextEntries entries = v2::RuntimeContext{}.entries;
  return entries;
}

v2::RefillResult counting_refill(v2::RuntimeContext *context,
                                 ::uml::memory::Tlb *tlb, std::uint64_t stub,
                                 std::uint64_t address,
                                 std::uint64_t guest_sp) noexcept {
  if (counting != nullptr)
    ++counting->v2_refills;
  if (refill_observer != nullptr)
    refill_observer(refill_observer_context);
  return original_entries().refill(context, tlb, stub, address, guest_sp);
}

std::uint64_t counting_terminal(CpuState *cpu, ::uml::memory::Tlb *tlb,
                                const v2::MemSite *site,
                                v2::RuntimeContext *context) noexcept {
  if (counting != nullptr)
    ++counting->v2_terminals;
  return original_entries().terminal(cpu, tlb, site, context);
}
#endif

} // namespace

[[nodiscard]] CompiledBlock *JitExecutor::Implementation::compile_v2_block(
    unsigned long generation, std::uint64_t changes, std::uint64_t key,
    std::uint64_t pc, std::span<const std::uint32_t> fetched) {
  const auto length = v2::unit_length(fetched);
  if (length == 0) {
#if UML_JIT_RUNTIME_DIAGNOSTICS
    ++cache_validation_diagnostics_.v2_handoffs_zero_length;
    if (!fetched.empty() && (fetched[0] & 0xffe0'001fU) == 0xd400'0001U)
      ++cache_validation_diagnostics_.v2_handoffs_zero_length_svc;
#endif
    return nullptr;
  }
  const bool tbi = (translation_key_mode(key) & translation_mode_tbi) != 0U;
  /* The executor's own builder: its 12 KiB are not on this frame. */
  auto &unit = v2_context_->unit;
  unit.reset(pc, length, tbi);
  v2::lower_unit(unit, fetched.first(length));
  /* A table of units that is full recycles the cache, as a full arena does. */
  auto &links = *v2_context_->links;
  if (unit.ok() && !links.patches.has_room()) {
#if UML_JIT_RUNTIME_DIAGNOSTICS
    ++cache_validation_diagnostics_.v2_unit_pool_resets;
#endif
#if UML_JIT_MEASUREMENT
    ++measurement_.v2_unit_pool_resets;
#endif
    clear_cache();
    arena_.reset();
  }
  /* The room for the unit's stubs' records is made before the unit is placed,
   * so that a placed unit always has them. */
  if (!unit.ok() || !v2_context_->sites.reserve_more(unit.sites().size())) {
#if UML_JIT_RUNTIME_DIAGNOSTICS
    ++cache_validation_diagnostics_.v2_handoffs_refused;
#endif
    return nullptr;
  }
  auto installed = v2::install(arena_, unit.words(), unit.fixups());
  if (installed.status == v2::InstallStatus::arena_full) {
    /* The cache's recycling, as a full arena takes the legacy backend's. */
#if UML_JIT_RUNTIME_DIAGNOSTICS
    ++cache_validation_diagnostics_.arena_resets;
#endif
#if UML_JIT_MEASUREMENT
    ++measurement_.arena_resets;
#endif
    clear_cache();
    arena_.reset();
    installed = v2::install(arena_, unit.words(), unit.fixups());
  }
  if (installed.status != v2::InstallStatus::installed) {
#if UML_JIT_RUNTIME_DIAGNOSTICS
    ++cache_validation_diagnostics_.v2_handoffs_refused;
#endif
    return nullptr;
  }
  register_sites(v2_context_->sites, unit, installed.code);
  const auto id = links.patches.add_unit(
      {.key = key,
       .entry = installed.code,
       .code_bytes = static_cast<std::uint32_t>(unit.words().size_bytes()),
       .span_bytes = static_cast<std::uint16_t>(4U * length),
       .dispatch_only = unit.restores_entry_state()});
  if (id == v2::no_unit) {
    /* An arena that was reset without the cache (it never is): start over. */
    clear_cache();
    arena_.reset();
    return nullptr;
  }
#if UML_JIT_RUNTIME_DIAGNOSTICS
  if (links.patches.units() > cache_validation_diagnostics_.v2_unit_high_water)
    cache_validation_diagnostics_.v2_unit_high_water = links.patches.units();
  if (v2_unit_kinds_.size() <= id)
    v2_unit_kinds_.resize(static_cast<std::size_t>(id) + 1U);
  if (!unit.sites().empty())
    v2_unit_kinds_[id] |= v2_unit_memory;
  ++cache_validation_diagnostics_.v2_units;
  if (v2::decode_exclusive_run(fetched.first(length))) {
    ++cache_validation_diagnostics_.v2_exclusive_runs;
    v2_unit_kinds_[id] |= v2_unit_exclusive_run;
  }
  if (unit.superblock()) {
    ++cache_validation_diagnostics_.v2_superblock_units;
    v2_unit_kinds_[id] |= v2_unit_superblock;
  }
  cache_validation_diagnostics_.v2_guest_instructions += length;
  cache_validation_diagnostics_.v2_words += unit.words().size();
#endif
#if UML_JIT_MEASUREMENT
  ++measurement_.v2_units;
  measurement_.v2_guest_instructions += length;
  measurement_.v2_words += unit.words().size();
#endif
  /* A store of the unit is a direct store of its block: it is published
   * (run_v2_block), and tracked while a reservation is held. */
  auto &block = store_native(
      generation, changes, key,
      sign_jit_function<JitFunction>(const_cast<void *>(installed.code)), id,
      nullptr, {}, 0, fetched.first(length), length, length,
      unit.store_mask(), unit.store_mask(), unit.uses_vectors(), false,
      unit.uses_fp_environment(), false);
  /* The block names its unit by the number the table gave it. */
  block.v2 = true;
  return &block;
}

void JitExecutor::Implementation::v2_prepare_dispatch(
    unsigned long generation, std::uint64_t code_changes) {
  auto &links = *v2_context_->links;
  if (links.reset_pending) {
    /* A table of links was full: nothing has been entered since, and the
     * dispatcher is where the cache and the arena are recycled. */
#if UML_JIT_RUNTIME_DIAGNOSTICS
    ++cache_validation_diagnostics_.v2_edge_pool_resets;
#endif
#if UML_JIT_MEASUREMENT
    ++measurement_.v2_edge_pool_resets;
#endif
    clear_cache();
    arena_.reset();
  }
  v2_sync_links(generation, code_changes);
}

/* Brings the address space's links up to date with the guest's code: a
 * context of the executor that has not been seen, or whose link epoch the
 * executor took anew, takes every patch back; code changes are retired by the
 * ranges that were published (every unit the ranges touch, on either of its
 * pages), or, when they cannot be had, as a wipe. */
void JitExecutor::Implementation::v2_sync_links(unsigned long generation,
                                                std::uint64_t code_changes) {
  auto &links = *v2_context_->links;
  if (link_context_ == nullptr)
    return;
  v2_forget_displaced_contexts();
  const auto index =
      static_cast<unsigned>(link_context_ - link_contexts_.data());
  auto &context = links.patches.context(index);
  const auto writer = links.writer();
  const auto wipe = [&] {
#if UML_JIT_RUNTIME_DIAGNOSTICS
    cache_validation_diagnostics_.v2_link_wipes += context.epoch != 0;
#endif
    links.patches.wipe_context(writer, index);
    v2::IndirectTable::drop_tags(context);
    context.epoch = links.patches.new_epoch();
    context.owner_epoch = link_epoch_;
    context.code_changes = code_changes;
    links.pending = {};
  };
  if (context.owner_epoch != link_epoch_) {
    wipe();
    return;
  }
  if (context.code_changes == code_changes)
    return;
  /* The counters of one address space only grow; anything else is a history
   * these links were not made in. */
  std::array<darwin_uml_static_code_change, 32> ranges;
  std::array<v2::CodeRange, 32> retired;
  std::uint64_t current = 0;
  int count = -1;
#if UML_JIT_RUNTIME_DIAGNOSTICS
  if (v2_before_history_read_ != nullptr)
    v2_before_history_read_(v2_before_history_read_context_);
#endif
  if (execution_context_ != nullptr && execution_generation_ == generation &&
      context.code_changes < code_changes)
    count = darwin_uml_static_vm_execution_context_code_change_ranges(
        execution_context_, context.code_changes, ranges.data(), ranges.size(),
        &current);
  bool usable = count >= 0 && current >= code_changes;
  for (int item = 0; usable && item < count; ++item) {
    const auto &range = ranges[static_cast<std::size_t>(item)];
    usable = range.length != 0;
    retired[static_cast<std::size_t>(item)] = {range.address, range.length};
  }
  if (!usable) {
    wipe();
    return;
  }
#if UML_JIT_RUNTIME_DIAGNOSTICS
  ++cache_validation_diagnostics_.v2_ranged_passes;
  const auto before = links.patches.edges();
  (void)before;
#endif
  const auto units = links.patches.retire_overlapping(
      writer, index, {retired.data(), static_cast<std::size_t>(count)});
  if (units != 0) {
    const auto cleared = links.indirect.clear_dead(
        [](const void *self, v2::UnitId unit) noexcept {
          return static_cast<const v2::PatchTable *>(self)->dead(unit);
        },
        &links.patches);
    (void)cleared;
#if UML_JIT_RUNTIME_DIAGNOSTICS
    cache_validation_diagnostics_.v2_units_retired += units;
    cache_validation_diagnostics_.v2_indirect_clears += cleared;
#endif
    links.pending = {};
  }
  context.code_changes = code_changes;
}

/* Legacy gives a link context to another address space (or wipes it) with
 * no knowledge of v2, in a run that may enter no v2 unit at all (a series of
 * AOT entries, a single step, a trapping FP environment, a PC that faults).
 * The patches and entries the context's old owner made in it must be gone
 * before any unit is entered: the owner, back in another context, finds its
 * units in the cache, and a unit that two contexts list is retired through
 * the wrong list. So every dispatch that follows a change in the executor's
 * contexts (its link epoch moved) compares each context's owner with the
 * one legacy holds now. */
void JitExecutor::Implementation::v2_forget_displaced_contexts() noexcept {
  auto &links = *v2_context_->links;
  if (links.reconciled_epoch == next_link_epoch_)
    return;
  links.reconciled_epoch = next_link_epoch_;
  const auto selected =
      static_cast<std::size_t>(link_context_ - link_contexts_.data());
  for (std::size_t item = 0; item < link_contexts_.size(); ++item) {
    const auto index = static_cast<unsigned>(item);
    auto &context = links.patches.context(index);
    /* The selected context is the sync's: it is brought up to date as a new
     * one if its owner is not the one it was. */
    if (item == selected || context.epoch == 0 ||
        context.owner_epoch == link_contexts_[item].epoch)
      continue;
#if UML_JIT_RUNTIME_DIAGNOSTICS
    ++cache_validation_diagnostics_.v2_link_wipes;
#endif
    links.patches.wipe_context(links.writer(), index);
    v2::IndirectTable::drop_tags(context);
    /* No owner brought it up to date, and the next sync of the context finds
     * it so. */
    context.epoch = 0;
    context.owner_epoch = 0;
    context.code_changes = 0;
    links.pending = {};
  }
}

[[nodiscard]] bool JitExecutor::Implementation::v2_unit_dead(
    const CompiledBlock &block) const noexcept {
  return v2_context_->links->patches.dead(
      static_cast<v2::UnitId>(block.internal_entry));
}

void JitExecutor::Implementation::v2_prepare_entry(
    CpuState &cpu, unsigned long generation, std::uint64_t code_changes,
    std::uint64_t block_key, const CompiledBlock &block) {
  auto &links = *v2_context_->links;
  /* The compile of this dispatch may have recycled the cache. */
  v2_sync_links(generation, code_changes);
  const auto index =
      static_cast<unsigned>(link_context_ - link_contexts_.data());
  auto &context = links.patches.context(index);
  const auto unit = static_cast<v2::UnitId>(block.internal_entry);
  const bool listed = links.patches.activate(unit, index, context.epoch);
  const auto pending = links.pending;
  links.pending = {};
  /* The exit is the one this run is for: the same vCPU, address space and
   * code, and the PC and mode the exit's unit went to. */
  if (listed && pending.valid && pending.cpu == &cpu &&
      pending.generation == generation &&
      pending.code_changes == code_changes && pending.epoch == context.epoch &&
      pending.context == index && pending.target_key == block_key) {
    if (pending.site != nullptr) {
#if UML_JIT_RUNTIME_DIAGNOSTICS
      ++cache_validation_diagnostics_.v2_link_site_exits;
#endif
      const auto writer = links.writer();
      switch (links.patches.link(writer, pending.source, pending.site, unit,
                                 context.epoch)) {
      case v2::LinkOutcome::linked:
#if UML_JIT_MEASUREMENT
        ++measurement_.v2_links_made;
#endif
#if UML_JIT_RUNTIME_DIAGNOSTICS
        ++cache_validation_diagnostics_.v2_links_made;
        if (links.patches.edges() >
            cache_validation_diagnostics_.v2_edge_high_water)
          cache_validation_diagnostics_.v2_edge_high_water =
              links.patches.edges();
#endif
        break;
      case v2::LinkOutcome::edge_pool_full:
        /* The site stays as it was, and the cache is recycled by the next
         * dispatch, before any unit is entered. */
        links.reset_pending = true;
        break;
      case v2::LinkOutcome::other_mode:
#if UML_JIT_MEASUREMENT
        ++measurement_.v2_link_refusals_mode;
#endif
#if UML_JIT_RUNTIME_DIAGNOSTICS
        ++cache_validation_diagnostics_.v2_link_refusals;
#endif
        break;
      case v2::LinkOutcome::not_linkable:
      case v2::LinkOutcome::dispatch_only:
      case v2::LinkOutcome::out_of_reach:
      case v2::LinkOutcome::write_failed:
#if UML_JIT_MEASUREMENT
        ++measurement_.v2_link_refusals_other;
#endif
#if UML_JIT_RUNTIME_DIAGNOSTICS
        ++cache_validation_diagnostics_.v2_link_refusals;
#endif
        break;
      }
    }
    if (pending.indirect) {
#if UML_JIT_MEASUREMENT
      ++measurement_.v2_indirect_misses;
#endif
#if UML_JIT_RUNTIME_DIAGNOSTICS
      ++cache_validation_diagnostics_.v2_indirect_misses;
#endif
      /* Any unit but one that only a dispatch may enter: the unit tests
       * what it needs of the dispatch at its own entry. */
      if (!links.patches.dispatch_only(unit) &&
          links.indirect.train(translation_key_pc(block_key),
                               pending.tag_bits,
                               links.patches.entry_of(unit), unit)) {
#if UML_JIT_RUNTIME_DIAGNOSTICS
        ++cache_validation_diagnostics_.v2_indirect_trains;
#endif
      }
    }
  }
  links.tag_bits = v2::indirect_tag_bits(links.indirect.tag_for(context),
                                         translation_key_mode(block.key));
  v2_context_->itab = links.indirect.entries();
  v2_context_->tag = links.tag_bits;
}

void JitExecutor::Implementation::v2_note_exit(CpuState &cpu,
                                               unsigned long generation,
                                               std::uint64_t code_changes,
                                               const CompiledBlock &block) {
  auto &links = *v2_context_->links;
  const auto site = v2_context_->site;
  const bool indirect = v2_context_->indirect_miss != 0U;
  if ((site == nullptr && !indirect) || !links.enabled)
    return;
  const auto index =
      static_cast<unsigned>(link_context_ - link_contexts_.data());
  links.pending = {
      .valid = true,
      .site = site,
      .source = site != nullptr ? links.patches.unit_containing(site)
                                : v2::no_unit,
      .indirect = indirect,
      .target_key = translation_key(cpu.pc, translation_key_mode(block.key)),
      .cpu = &cpu,
      .generation = generation,
      .code_changes = code_changes,
      .epoch = links.patches.context(index).epoch,
      .context = index,
      .tag_bits = links.tag_bits,
  };
  /* A site no unit holds is nothing to link. */
  if (site != nullptr && links.pending.source == v2::no_unit &&
      !indirect)
    links.pending = {};
}

/* A unit that holds SIMD or FP words runs with the guest's vectors in
 * q0-q31, which the trampoline loads from CpuState: the lazily loaded image
 * is made current first, and the guest's FP environment is live in the
 * host's registers where the unit computes in floating point, as a legacy
 * block's is (the dispatch's restore commits it at the end of the run). The
 * flags say which of the two the dispatch set up: a unit entered by a link or
 * an indirect hit tests them at its entry, and leaves before it ran anything
 * when they are not what it needs. */
void JitExecutor::Implementation::prepare_v2_fp_state(CpuState &cpu,
                                                      const CompiledBlock &block) {
  v2_context_->flags = 0;
  if (!block.accesses_fp_state)
    return;
  cpu.access_fp_state();
  v2_context_->flags = UML_V2_FLAG_VECTORS;
  if (block.native_fp) {
    activate_native_fp_environment(cpu);
    v2_context_->flags |= UML_V2_FLAG_NATIVE_FP;
  }
}

[[nodiscard]] Event JitExecutor::Implementation::enter_v2_unit(
    CpuState &cpu, CompiledBlock &block, unsigned long generation,
    std::uint64_t code_changes, bool one_block, bool tracked,
    std::size_t &executed) {
#if UML_JIT_RUNTIME_DIAGNOSTICS
  count_dispatch();
  ++cache_validation_diagnostics_.v2_dispatches;
#endif
#if UML_JIT_MEASUREMENT
  ++measurement_.v2_dispatches;
  /* The run before left at this PC with nothing to link, and the unit needs
   * more than that run set up: a unit it entered left at its entry. */
  {
    const std::uint64_t needs =
        (block.accesses_fp_state ? std::uint64_t{UML_V2_FLAG_VECTORS} : 0U) |
        (block.native_fp ? std::uint64_t{UML_V2_FLAG_NATIVE_FP} : 0U);
    if (measured_exit_pc_ == cpu.pc && (needs & ~measured_exit_flags_) != 0U)
      ++measurement_.v2_guard_exits;
    measured_exit_pc_ = ~std::uint64_t{0};
  }
#endif
  const auto *code = reinterpret_cast<const void *>(callable_address(
      reinterpret_cast<const void *>(block.function)));
  prepare_v2_fp_state(cpu, block);
  v2_context_->deferred_exclusive = 0;
  v2_context_->site = nullptr;
  v2_context_->indirect_miss = 0;
#if UML_JIT_RUNTIME_DIAGNOSTICS
  bool entered_superblock = false;
  if (v2_context_->entries.refill != &counting_refill)
    v2_context_->entries = {&counting_refill, &counting_terminal};
  {
    const auto id = static_cast<std::size_t>(block.internal_entry);
    const auto kinds = id < v2_unit_kinds_.size() ? v2_unit_kinds_[id]
                                                  : std::uint8_t{};
    cache_validation_diagnostics_.v2_memory_units +=
        (kinds & v2_unit_memory) != 0U;
    cache_validation_diagnostics_.v2_exclusive_run_entries +=
        (kinds & v2_unit_exclusive_run) != 0U;
    cache_validation_diagnostics_.v2_superblock_entries +=
        (kinds & v2_unit_superblock) != 0U;
    entered_superblock = (kinds & v2_unit_superblock) != 0U;
  }
  counting = &cache_validation_diagnostics_;
  refill_observer = v2_on_refill_;
  refill_observer_context = v2_on_refill_context_;
#endif
  /* The AOT step never chains and runs only what the unit holds. */
  const auto result = v2::enter(cpu, tlb_, *v2_context_, code,
                                block.instruction_count, one_block, tracked);
#if UML_JIT_RUNTIME_DIAGNOSTICS
  counting = nullptr;
  refill_observer = nullptr;
#endif
  debug_check_host_streaming_state(host_capabilities_);
  const auto [event, retired] = unpack_jit_result(result);
  executed = retired;
#if UML_JIT_MEASUREMENT
  /* An exit that is no link site, indirect miss or charge that failed (a
   * run whose budget is spent retired nearly all of it). */
  if (event == Event::continued && v2_context_->site == nullptr &&
      v2_context_->indirect_miss == 0U &&
      retired + v2::maximum_unit_instructions <= maximum_chain_instructions) {
    measured_exit_pc_ = cpu.pc;
    measured_exit_flags_ = v2_context_->flags;
  }
#endif
#if UML_JIT_RUNTIME_DIAGNOSTICS
  cache_validation_diagnostics_.v2_retired += retired;
  if (entered_superblock)
    cache_validation_diagnostics_.v2_superblock_retired += retired;
#endif
  if (event == Event::memory_fault)
    tlb_.discard(tlb_.fault_address);
  /* An atomic left to the dispatcher has not run: its own run reconciles. */
  if (v2_context_->deferred_exclusive == 0U)
    reconcile_reservation(cpu, executed);
  /* A unit that left through a link site or an indirect miss tells the next
   * dispatch which. */
  if (event == Event::continued)
    v2_note_exit(cpu, generation, code_changes, block);
  return event;
}

[[nodiscard]] Event JitExecutor::Implementation::enter_v2_tracked(
    CpuState &cpu, CompiledBlock &block, JitFunction tracked,
    std::size_t &executed) {
#if UML_JIT_RUNTIME_DIAGNOSTICS
  count_dispatch();
  ++cache_validation_diagnostics_.v2_handoffs_tracked;
#endif
  /* The legacy variant of the unit's words, with no link record, as the
   * legacy backend runs it with a reservation held. */
  tracked_store_ranges_.fill({});
  /* The legacy variant reads CpuState's vectors, so the image is current and
   * the environment live as for a legacy block. */
  if (block.accesses_fp_state) {
    cpu.access_fp_state();
    if (block.native_fp)
      activate_native_fp_environment(cpu);
  }
  JitChainState chain{
      .stores = tracked_store_ranges_.data(),
      .indirect_targets = indirect_targets_.get(),
      .indirect_target_tag = link_epoch_,
  };
  chain.link_selector = unlinked_chain_selector;
  const auto result = tracked(&cpu, &tlb_, &chain);
  debug_check_host_streaming_state(host_capabilities_);
  jit::semantic::invalidate_store_ranges(
      cpu, std::span<const JitStoreRange>{tracked_store_ranges_}.first(
               block.instruction_count));
  const auto [event, current_executed] = unpack_jit_result(result);
  executed = maximum_chain_instructions -
                 static_cast<std::size_t>(chain.remaining_instructions) +
             current_executed;
  if (event == Event::memory_fault)
    tlb_.discard(tlb_.fault_address);
  v2_context_->deferred_exclusive = chain.deferred_exclusive_instruction;
  if (v2_context_->deferred_exclusive == 0U)
    reconcile_reservation(cpu, executed);
  return event;
}

[[nodiscard]] JitFunction JitExecutor::Implementation::tracked_store_function_v2(
    CompiledBlock &block, StaticGuestMemory &memory) {
  if (block.tracked_function != nullptr)
    return block.tracked_function;
  if (block.saved_guest_words == nullptr)
    return nullptr;

  std::array<std::uint32_t, maximum_block_instructions> instructions{};
  for (std::size_t index = 0; index < block.instruction_count; ++index) {
    if (!memory.fetch(
            translation_key_pc(block.key) + index * sizeof(std::uint32_t),
            std::as_writable_bytes(std::span{&instructions[index], 1})))
      return nullptr;
  }
  if (!holds_saved_words(block, std::as_bytes(std::span{instructions}.first(
                                    block.instruction_count))))
    return nullptr;
  compile_arena_.reset();
  JitCompiler compiler{nullptr, nullptr, true, nullptr, &compile_arena_};
  compiler.set_translation_mode(translation_key_mode(block.key));
  const auto compiled = compiler.compile(
      translation_key_pc(block.key),
      std::span{instructions}.first(block.instruction_count));
  /* The variant is a prefix of the unit, whose stores are the unit's own up
   * to the prefix's end. */
  const auto prefix = compiled.guest_instructions;
  const auto prefix_mask = prefix >= 64U ? ~std::uint64_t{0}
                                         : (std::uint64_t{1} << prefix) - 1U;
  /* The rule: a variant that ends before the unit does so at a conditional
   * branch, where the legacy block stops and the unit goes on, or it is not
   * used. Otherwise it stopped at a word the legacy block hands to a helper
   * (a load-exclusive) or at its own register limit, and its store mask
   * says nothing of the stores after it: the helper of such a block runs
   * inside the publication that the unit's own stores open, where it can wait
   * for another vCPU's turn that waits for this publication. The dispatch then
   * runs one instruction, outside any publication. */
  if (compiled.words.empty() || prefix == 0U ||
      prefix > block.instruction_count ||
      (prefix < block.instruction_count &&
       !v2::is_conditional_branch(instructions[prefix - 1U])) ||
      !valid_link_state_metadata(compiled.accesses_fp_state,
                                 compiled.native_fp) ||
      compiled.direct_memory_write_mask !=
          (block.direct_memory_write_mask & prefix_mask))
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

[[nodiscard]] Event JitExecutor::Implementation::run_v2_block(
    CpuState &cpu, StaticGuestMemory &memory, const ThreadCells &cells,
    CompiledBlock &block, unsigned long generation, std::uint64_t code_changes,
    std::uint64_t block_key, bool one_block, std::size_t &executed) {
#if UML_JIT_RUNTIME_DIAGNOSTICS
  sample_dispatch();
#endif
  v2_prepare_entry(cpu, generation, code_changes, block_key, block);
  Event event{};
  bool tracked_unavailable = false;
  bool store_free_tracked = false;
#if UML_JIT_MEASUREMENT
  bool held_store = false;
#endif
  /* Every dispatch that may run a store holds the publication, so a unit
   * with no store of its own may be linked to one with stores, and the stores
   * of a chain are always inside it. */
  {
    JitBlockPublication publication{store_participant_,
                                    *cells.store_participant};
    if (!publication.needs_tracking()) {
      event = enter_v2_unit(cpu, block, generation, code_changes, one_block,
                            false, executed);
    } else if (block.direct_memory_write_mask == 0) {
      /* A reservation is held: the stores of the units this one links to
       * would have to be tracked. It runs below. */
      store_free_tracked = true;
    } else {
#if UML_JIT_MEASUREMENT
      held_store = true;
#endif
      const auto tracked = tracked_store_function_v2(block, memory);
      if (tracked == nullptr)
        tracked_unavailable = true;
      else
        event = enter_v2_tracked(cpu, block, tracked, executed);
    }
  }
  /* The unit has no store, and the tracked budget fails the charge of every
   * unit with one that a link or an indirect hit would enter, which leaves
   * before it ran anything, for the next dispatch to run tracked. Nothing
   * this dispatch runs stores, so it holds no publication, as a legacy block
   * with no store holds none, and chains as such a block does. */
  if (store_free_tracked)
    event = enter_v2_unit(cpu, block, generation, code_changes, one_block,
                          !one_block, executed);
#if UML_JIT_MEASUREMENT
  if (store_free_tracked) {
    ++measurement_.v2_held_free_dispatches;
    measurement_.v2_held_free_retired += executed;
  } else if (held_store && !tracked_unavailable) {
    ++measurement_.v2_held_store_dispatches;
    measurement_.v2_held_store_retired += executed;
  }
#endif
  if (!tracked_unavailable) {
    /* An atomic whose fast path declined runs here, once the publication
     * has ended: the helper takes the reservation gate. */
    if (const auto deferred = v2_context_->deferred_exclusive; deferred != 0U) {
      const auto retired_prefix = executed;
      std::size_t exclusive_executed = 0;
      event = run_deferred_exclusive_instruction(cpu, deferred,
                                                 exclusive_executed);
      executed = retired_prefix + exclusive_executed;
      reconcile_reservation(cpu, executed);
    }
    return event;
  }
  /* Nothing has run: the unit's first instruction runs as the legacy
   * backend's own single translation, which republishes and tracks its
   * stores as a tracked block does. */
#if UML_JIT_RUNTIME_DIAGNOSTICS
  ++cache_validation_diagnostics_.v2_handoffs_tracked_single;
#endif
  std::uint32_t instruction{};
  if (!fetch_instruction(memory, cpu.pc, instruction))
    return Event::memory_fault;
  return run_single_instruction(cpu, instruction, executed);
}

} // namespace uml::cpu::arm64
