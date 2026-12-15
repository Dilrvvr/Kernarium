// SPDX-License-Identifier: GPL-2.0-or-later
//
// The v2 side of the JIT executor (v2/): compiling a unit of the A64 words
// v2 lowers into the executor's arena as a cached block, and running it. A v2
// block is the cache's like any other (found by its key, validated by its
// saved words, replaced and cleared with the cache) but has no link record:
// the units are linked to each other by v2's own table (v2/v2_links.hpp).

#include "jit_exclusive_run.hpp"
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

/* The dispatch budget covers the first charge of a full 64-instruction unit. */
static_assert(v2::dispatch_budget ==
              static_cast<std::int64_t>(maximum_chain_instructions));
static_assert(v2::maximum_unit_instructions == maximum_block_instructions);

} // namespace

namespace {

#if UML_JIT_RUNTIME_DIAGNOSTICS || UML_JIT_MEASUREMENT
const v2::ContextEntries &original_entries() noexcept {
  static const v2::ContextEntries entries = v2::RuntimeContext{}.entries;
  return entries;
}
#endif

#if UML_JIT_RUNTIME_DIAGNOSTICS
/* A diagnostics executor counts what its units' accesses do: the context's
 * entries are replaced by these, which count in the executor that is running
 * a unit on this thread and then do what the originals do. */
thread_local JitCacheValidationDiagnostics *counting = nullptr;
/* The test's observer of a refill (JitExecutorDiagnosticsOptions), set while
 * a dispatch runs a unit. */
thread_local void (*refill_observer)(void *) = nullptr;
thread_local void *refill_observer_context = nullptr;

v2::RefillResult counting_refill(v2::RuntimeContext *context,
                                 ::uml::memory::Tlb *tlb, std::uint64_t stub,
                                 std::uint64_t address,
                                 std::uint64_t guest_sp, std::byte *frame,
                                 std::byte *saved, std::int64_t budget) noexcept {
  if (counting != nullptr) {
    ++counting->v2_refills;
    if (const auto *site = v2::refill_site(*context, stub);
        site != nullptr && site->run)
      ++counting->v2_run_refills;
  }
  if (refill_observer != nullptr)
    refill_observer(refill_observer_context);
  const auto result = original_entries().refill(
      context, tlb, stub, address, guest_sp, frame, saved, budget);
  if (counting != nullptr && result.resume != 0) {
    const auto *site = v2::refill_site(*context, stub);
    if (site != nullptr && site->helper == v2::Helper::mops_resumable)
      ++counting->v2_mops_resumed;
  }
  return result;
}

std::uint64_t counting_terminal(CpuState *cpu, ::uml::memory::Tlb *tlb,
                                const v2::MemSite *site,
                                v2::RuntimeContext *context,
                                v2::MopsAdmission reason) noexcept {
  if (counting != nullptr)
    ++counting->v2_terminals;
  return original_entries().terminal(cpu, tlb, site, context, reason);
}
#endif

#if UML_JIT_MEASUREMENT
/* A measurement executor counts the same, in the counters of the executor that
 * is running a unit on this thread, through entries that replace the
 * context's. A refill that did not resume is classified by the order of the
 * original's own checks (v2_runtime.cpp), from the site it returned. */
thread_local JitMeasurement *measuring = nullptr;

void count_mops_refill(JitMeasurement &counters, v2::MopsAdmission admission,
                       bool resumed) noexcept {
  switch (admission) {
  case v2::MopsAdmission::resume:
    ++(resumed ? counters.v2_mops_resumed
               : counters.v2_mops_declined_transfer);
    break;
  case v2::MopsAdmission::mode:
    ++counters.v2_mops_declined_mode;
    break;
  case v2::MopsAdmission::tagged:
    ++counters.v2_mops_declined_tagged;
    break;
  case v2::MopsAdmission::crossing:
    ++counters.v2_mops_declined_crossing;
    break;
  case v2::MopsAdmission::oversize:
    ++counters.v2_mops_declined_oversize;
    break;
  case v2::MopsAdmission::source_miss:
    ++counters.v2_mops_declined_source_miss;
    break;
  case v2::MopsAdmission::destination_miss:
    ++counters.v2_mops_declined_destination_miss;
    break;
  }
}

v2::RefillResult measured_refill(v2::RuntimeContext *context,
                                 ::uml::memory::Tlb *tlb, std::uint64_t stub,
                                 std::uint64_t address,
                                 std::uint64_t guest_sp, std::byte *frame,
                                 std::byte *saved, std::int64_t budget) noexcept {
  auto *counters = measuring;
  const auto *entry = v2::refill_site(*context, stub);
  const bool mops = counters != nullptr && entry != nullptr &&
                   (entry->helper == v2::Helper::mops_resumable ||
                    entry->helper == v2::Helper::mops_sequence);
  const auto result = original_entries().refill(
      context, tlb, stub, address, guest_sp, frame, saved, budget);
  if (counters == nullptr)
    return result;
  ++counters->v2_refills;
  counters->v2_refill_site_records += context->sites.size();
  if (mops && entry->helper == v2::Helper::mops_resumable)
    count_mops_refill(*counters, v2::MopsAdmission::resume, result.resume != 0U);
  if (result.resume != 0U) {
    ++counters->v2_refill_resumed;
    return result;
  }
  const auto *site = reinterpret_cast<const v2::MemSite *>(result.value);
  if (mops || site->helper == v2::Helper::fatal || site->resume == 0 ||
      (site->sp_base && (guest_sp & 15U) != 0) ||
      (address & (site->align() - 1U)) != 0U)
    ++counters->v2_refill_term_other;
  else if ((address & (page_size - 1U)) + site->span > page_size)
    ++(site->run ? counters->v2_refill_term_run_cross
                 : counters->v2_refill_term_cross);
  else
    ++counters->v2_refill_term_fault;
  return result;
}

std::uint64_t measured_terminal(CpuState *cpu, ::uml::memory::Tlb *tlb,
                                const v2::MemSite *site,
                                v2::RuntimeContext *context,
                                v2::MopsAdmission reason) noexcept {
  if (measuring != nullptr) {
    ++measuring->v2_terminals;
    if (site->helper == v2::Helper::mops_sequence)
      count_mops_refill(*measuring, v2::MopsAdmission::mode, false);
    else if (reason != v2::MopsAdmission::resume)
      count_mops_refill(*measuring, reason, false);
  }
  return original_entries().terminal(cpu, tlb, site, context, reason);
}
#endif

} // namespace

[[nodiscard]] JitExecutor::Implementation::V2Placement
JitExecutor::Implementation::compile_v2_block(
    unsigned long generation, std::uint64_t changes, std::uint64_t key,
    std::uint64_t pc, std::span<const std::uint32_t> fetched
#if UML_JIT_MEASUREMENT
    , V2RequestParts *parts, V2RequestWork *work
#endif
    ) {
#if UML_JIT_MEASUREMENT
  JitRequestClock clock;
  if (parts != nullptr)
    clock.part(parts->v2_length_ticks);
#endif
  /* A key with the tracked bit names the unit a dispatch runs while a
   * reservation is held: lowered unlinked, with its stores recorded. */
  const bool tracked =
      (translation_key_mode(key) & translation_mode_tracked) != 0U;
  const auto mode = tracked ? v2::UnitMode::tracked : v2::UnitMode::linked;
  const auto sme_mode = translation_key_mode(key) & svcr_mask;
  /* The scan decodes each word of the unit once, and leaves the decodes for
   * its lowering. The plan is on this frame: it is the one unit's. */
  v2::UnitPlan plan;
  const auto span = v2::scan_unit(fetched, tracked, sme_mode, plan);
  auto length = span.length;
  if (length == 0)
    return {.status = V2Status::fetch_fault};
  if (span.decoder_miss)
    note_v2_status(V2Status::decoder_miss);
#if UML_JIT_MEASUREMENT
  if (parts != nullptr)
    clock.part(parts->v2_lower_ticks);
#endif
  const bool tbi = (translation_key_mode(key) & translation_mode_tbi) != 0U;
  /* The executor's own builder: its bytes are not on this frame. */
  auto &unit = v2_context_->unit;
  unit.reset(pc, length, tbi, mode);
  v2::lower_unit(unit, fetched.first(length), plan);
#if UML_JIT_RUNTIME_DIAGNOSTICS
  if (v2_compile_failure_ ==
      JitExecutorDiagnosticsOptions::V2CompileFailure::lowering)
    unit.fail();
#endif
  /* A unit the builder could not hold (its words, its fixups or the records
   * of its stubs ran out; a word that a lowering refuses is no such unit) is
   * lowered again from the first half of its words, and from the first half
   * of those if it still does not fit, down to one word: at most six times.
   * The prefix is a unit as the end of the fetched words makes one, so the
   * charge, the refunds, the span and the saved words are those of its own
   * length, and the words after it begin the next unit. */
  while (!unit.ok() && unit.exhausted() && length > 1U) {
#if UML_JIT_RUNTIME_DIAGNOSTICS
    ++cache_validation_diagnostics_.v2_prefix_relowers;
#endif
    length = v2::scan_unit(fetched.first(length / 2U), tracked, sme_mode, plan)
                 .length;
    unit.reset(pc, length, tbi, mode);
    v2::lower_unit(unit, fetched.first(length), plan);
  }
  if (!unit.ok())
    return {.status = unit.exhausted() ? V2Status::builder_full
                                      : V2Status::lowering_failed};
#if UML_JIT_MEASUREMENT
  if (parts != nullptr)
    clock.part(parts->v2_store_ticks);
#endif
  auto &links = *v2_context_->links;
  /* The room for the unit's stubs' records is made before the unit is placed,
   * so that a placed unit always has them. A stub carries the index of its
   * record, which the unit is numbered with as it is placed: from the size of
   * the table, taken here, and again from the cleared table after the
   * recycle below.
   *
   * A table of units, the table of records or the arena that has no room for
   * the unit recycles the cache, once: the tables go with the arena (the
   * cache's recycling is one operation, clear_cache() and the arena's reset)
   * and the unit is placed again from the top. What is still not placed after
   * that is recovered by the caller in the single-instruction arena. */
  auto &sites = v2_context_->sites;
  v2::Installed installed;
  v2::UnitId id = v2::no_unit;
  bool recycled = false;
  const auto recycle = [&] {
#if UML_JIT_MEASUREMENT
    if (parts == nullptr) {
      // Tracked compiles have no outer timer at their call site.
      JitOutsideClear timing{measurement_};
      clear_cache();
      arena_.reset();
      return;
    }
    clock.part(parts->v2_reset_ticks);
#endif
    clear_cache();
    arena_.reset();
#if UML_JIT_MEASUREMENT
    clock.part(parts->v2_store_ticks);
#endif
  };
  for (;;) {
    enum class Full : std::uint8_t { none, units, records, arena };
    auto full = Full::none;
    if (!links.patches.has_room()) {
      full = Full::units;
    } else if (!sites.reserve_more(unit.sites().size())) {
      /* A table that could not hold the unit's records when empty would only
       * recycle again for the next one. */
      if (unit.sites().size() > sites.capacity())
        return {.status = V2Status::placement_full};
      full = Full::records;
    } else {
      const auto site_base = static_cast<std::uint32_t>(sites.size());
      installed = v2::install(arena_, unit, site_base);
      if (installed.status == v2::InstallStatus::arena_full) {
        full = Full::arena;
      } else if (installed.status != v2::InstallStatus::installed) {
        return {.status = V2Status::placement_failed};
      } else if (!v2::register_sites(sites, unit, installed.code, site_base)
#if UML_JIT_RUNTIME_DIAGNOSTICS
                 || v2_compile_failure_ ==
                        JitExecutorDiagnosticsOptions::V2CompileFailure::metadata
#endif
                 ) {
        /* The table is not the one the unit was numbered from: its stubs
         * would name other units' records (it never is). */
        recycle();
        return {.status = V2Status::metadata_failed};
      } else {
        v2::UnitInfo info{
            .key = key,
            .entry = installed.code,
            .code_bytes =
                static_cast<std::uint32_t>(unit.words().size_bytes()),
            .span_bytes = static_cast<std::uint16_t>(4U * length),
            .dispatch_only = unit.restores_entry_state() || unit.tracking(),
        };
#if UML_JIT_RUNTIME_DIAGNOSTICS
        if (v2_refuse_first_insert_) {
          info.entry = nullptr;
          v2_refuse_first_insert_ = false;
        }
#endif
        id = links.patches.add_unit(info);
        /* A table that has no room for the unit it had room for (it never
         * is): the code that was placed goes with the recycle. */
        if (id == v2::no_unit) {
#if UML_JIT_RUNTIME_DIAGNOSTICS
          ++cache_validation_diagnostics_.v2_unit_insert_refusals;
#endif
#if UML_JIT_MEASUREMENT
          ++measurement_.a64_mode[sme_mode].insert_refused;
#endif
          full = Full::units;
        }
      }
    }
    if (full == Full::none)
      break;
    if (recycled)
      return {.status = V2Status::placement_full};
#if UML_JIT_RUNTIME_DIAGNOSTICS
    if (full == Full::units)
      ++cache_validation_diagnostics_.v2_unit_pool_resets;
    else if (full == Full::records)
      ++cache_validation_diagnostics_.v2_site_table_resets;
    else
      ++cache_validation_diagnostics_.arena_resets;
#endif
#if UML_JIT_MEASUREMENT
    if (full == Full::units)
      ++work->v2_unit_pool_resets;
    else if (full == Full::records)
      ++work->v2_site_table_resets;
    else
      ++work->arena_resets;
#endif
    recycle();
    recycled = true;
  }
#if UML_JIT_MEASUREMENT
  if (parts != nullptr)
    clock.part(parts->v2_install_ticks);
#endif
#if UML_JIT_RUNTIME_DIAGNOSTICS
  cache_validation_diagnostics_.v2_placed_after_recycle += recycled;
  if (links.patches.units() > cache_validation_diagnostics_.v2_unit_high_water)
    cache_validation_diagnostics_.v2_unit_high_water = links.patches.units();
  if (v2_unit_kinds_.size() <= id)
    v2_unit_kinds_.resize(static_cast<std::size_t>(id) + 1U);
  if (!unit.sites().empty())
    v2_unit_kinds_[id] |= v2_unit_memory;
  ++cache_validation_diagnostics_.v2_units;
  if (v2::decode_exclusive_run(fetched.first(length), unit.tracking())) {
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
  ++work->v2_units;
  work->v2_guest_instructions += length;
  work->v2_words += unit.words().size();
  // The rate of the outer timer's compiles is over these alone.
  if (parts != nullptr)
    work->v2_timed_instructions += length;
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
  return {&block, span.decoder_miss ? V2Status::decoder_miss
                                    : V2Status::ready};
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
#if UML_JIT_MEASUREMENT
    {
      JitOutsideClear timing{measurement_};
#endif
    clear_cache();
    arena_.reset();
#if UML_JIT_MEASUREMENT
    }
#endif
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
#if UML_JIT_MEASUREMENT
    v2_measure_retirement(cleared);
#endif
#if UML_JIT_RUNTIME_DIAGNOSTICS
    cache_validation_diagnostics_.v2_units_retired += units;
    cache_validation_diagnostics_.v2_indirect_clears += cleared;
#endif
    links.pending = {};
  }
  context.code_changes = code_changes;
}

/* The shared link context may change without entering an A64 unit (a series of
 * AOT entries, a single step, a trapping FP environment, a PC that faults).
 * The patches and entries the context's old owner made in it must be gone
 * before any unit is entered: the owner, back in another context, finds its
 * units in the cache, and a unit that two contexts list is retired through
 * the wrong list. So every dispatch that follows a change in the executor's
 * contexts (its link epoch moved) compares each context's owner with the
 * executor's current owner. */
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

#if UML_JIT_MEASUREMENT
void JitExecutor::Implementation::v2_measure_training(
    std::uint64_t target, std::uint64_t tag_bits, v2::UnitId owner,
    std::uint64_t key_before) {
  auto &links = *v2_context_->links;
  ++measurement_.v2_probe_trains;
  if (probe_shadow_ == nullptr)
    probe_shadow_ = std::make_unique<v2::ProbeShadow>();
  const auto verdict =
      probe_shadow_->miss(target, tag_bits, owner, key_before);
  measurement_.v2_shadow_served_2way += verdict.two_way;
  measurement_.v2_shadow_served_8k += verdict.wide;
  measurement_.v2_shadow_served_any += verdict.any;
  measurement_.v2_shadow_desyncs += verdict.desync;
  /* The entry the training replaced named another target that was still
   * live, unless its unit has been retired since (a context that was wiped
   * leaves such entries behind). */
  if (key_before != 0 && key_before != (target | tag_bits)) {
    if (verdict.prior_owner != v2::no_unit &&
        links.patches.dead(verdict.prior_owner))
      ++measurement_.v2_probe_displaced_dead;
    else if ((key_before >> 48U) == (tag_bits >> 48U))
      ++measurement_.v2_probe_displaced_same;
    else
      ++measurement_.v2_probe_displaced_other;
  }
}

void JitExecutor::Implementation::v2_measure_retirement(
    std::size_t cleared) noexcept {
  measurement_.v2_probe_retired += cleared;
  if (probe_shadow_ == nullptr)
    return;
  const auto &patches = v2_context_->links->patches;
  probe_shadow_->retire([&patches](v2::UnitId unit) noexcept {
    return patches.dead(unit);
  });
}

void JitExecutor::Implementation::v2_measure_clear() noexcept {
  ++measurement_.v2_probe_clears;
  if (probe_shadow_ != nullptr)
    probe_shadow_->clear();
}
#endif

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
#if UML_JIT_RUNTIME_DIAGNOSTICS
      ++cache_validation_diagnostics_.v2_indirect_misses;
#endif
      /* Any unit but one that only a dispatch may enter: the unit tests
       * what it needs of the dispatch at its own entry. */
#if UML_JIT_MEASUREMENT
      const auto key_before =
          links.indirect
              .entries()[v2::IndirectTable::index_of(
                  translation_key_pc(block_key))]
              .key;
#endif
      if (!links.patches.dispatch_only(unit) &&
          links.indirect.train(translation_key_pc(block_key),
                               pending.tag_bits,
                               links.patches.entry_of(unit), unit)) {
#if UML_JIT_MEASUREMENT
        v2_measure_training(translation_key_pc(block_key), pending.tag_bits,
                            unit, key_before);
#endif
#if UML_JIT_RUNTIME_DIAGNOSTICS
        ++cache_validation_diagnostics_.v2_indirect_trains;
#endif
      }
    }
  }
  links.tag_bits = v2::indirect_tag_bits(links.indirect.tag_for(context),
                                         translation_key_mode(block.key));
#if UML_JIT_MEASUREMENT
  /* The tags ran out and the table was cleared whole. */
  if (context.round != measured_tag_round_) {
    measured_tag_round_ = context.round;
    v2_measure_clear();
  }
#endif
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
 * host's registers where a word of the unit reads FPCR or writes FPSR. The
 * flags say which of the two the dispatch set up: a unit entered by
 * a link or an indirect hit tests them at its entry, and leaves before it ran
 * anything when they are not what it needs.
 *
 * A dispatch that sets up what a unit does not need costs a guard exit when
 * the next unit does, so two things carry over. The vectors stay loaded for
 * the next few dispatches after a unit that held them (the trampoline moves
 * them as it does for that unit), only while the guest's image is already
 * loaded: a unit with no SIMD&FP word never loads the deferred image of a
 * thread that has none, and the window ends with the run, a change of vCPU
 * and the cache. The environment is advertised when the guest's pair is
 * already physically installed (gadget_fp_active), but only with the vectors, which
 * the entry test of a unit that needs it relies on (the flag implies loaded
 * vectors), and never in the AArch32 engine's Standard mode (a32_fp_standard,
 * which the guest's FPCR does not describe). */
void JitExecutor::Implementation::prepare_v2_fp_state(CpuState &cpu,
                                                      const CompiledBlock &block) {
  v2_context_->flags = 0;
  if ((cpu.svcr & svcr_sm) != 0U) {
    cpu.access_fp_state();
    v2_context_->flags = v2::streaming_entry_flags(
        cpu.svcr, sme_profile(host_capabilities_) == SmeProfile::sme2);
    return;
  }
  if (block.accesses_fp_state) {
    v2_vectors_warm_ = v2_vector_window;
  } else if (v2_vectors_warm_ != 0U && cpu.fp_loaded) {
    --v2_vectors_warm_;
#if UML_JIT_MEASUREMENT
    ++measurement_.v2_warm_vector_dispatches;
#endif
  } else {
    v2_vectors_warm_ = 0;
    return;
  }
  cpu.access_fp_state();
  v2_context_->flags = UML_V2_FLAG_VECTORS;
  if (block.native_fp) {
    /* The Standard mode that an AArch32 block left is not the guest's FPCR:
     * the environment starts again from the guest's. */
    if (cpu.gadget_fp_active && cpu.a32_fp_standard != 0U)
      arm64::restore_native_fp_environment(cpu);
    activate_native_fp_environment(cpu);
    v2_context_->flags |= UML_V2_FLAG_NATIVE_FP;
  } else if (cpu.gadget_fp_active && cpu.a32_fp_standard == 0U) {
    v2_context_->flags |= UML_V2_FLAG_NATIVE_FP;
  }
}

[[nodiscard]] Event JitExecutor::Implementation::enter_v2_unit(
    CpuState &cpu, CompiledBlock &block, unsigned long generation,
    std::uint64_t code_changes, bool one_block, bool tracked,
    std::size_t &executed, bool reconcile) {
#if UML_JIT_RUNTIME_DIAGNOSTICS
  count_dispatch();
  ++cache_validation_diagnostics_.v2_dispatches;
#endif
#if UML_JIT_MEASUREMENT
  ++measurement_.v2_dispatches;
  ++measurement_.a64_mode[cpu.svcr & svcr_mask].entries;
  /* The run before left at this PC with nothing to link, and the unit needs
   * more than that run set up: a unit it entered left at its entry. */
  {
    const std::uint64_t needs =
        (block.accesses_fp_state ? std::uint64_t{UML_V2_FLAG_VECTORS} : 0U) |
        (block.native_fp ? std::uint64_t{UML_V2_FLAG_NATIVE_FP} : 0U);
    if (measured_exit_pc_ == cpu.pc && (needs & ~measured_exit_flags_) != 0U) {
      ++measurement_.v2_guard_exits;
      measurement_.v2_guard_exits_vectors +=
          (needs & ~measured_exit_flags_ & UML_V2_FLAG_VECTORS) != 0U;
    }
    measured_exit_pc_ = ~std::uint64_t{0};
  }
#endif
  const auto *code = reinterpret_cast<const void *>(callable_address(
      reinterpret_cast<const void *>(block.function)));
  prepare_v2_fp_state(cpu, block);
#if UML_JIT_RUNTIME_DIAGNOSTICS
  cache_validation_diagnostics_.v2_dispatch_flags = v2_context_->flags;
#endif
  v2_context_->deferred_exclusive = 0;
  v2_context_->site = nullptr;
  v2_context_->indirect_miss = 0;
  /* A unit of the tracked key writes the range of each store it makes at the
   * store's index, and the dispatch
   * drains them before anything that reads the reservation. */
  const bool track_stores =
      (translation_key_mode(block.key) & translation_mode_tracked) != 0U;
  if (track_stores) {
    std::fill_n(tracked_store_ranges_.begin(), block.instruction_count,
                JitStoreRange{});
#if UML_JIT_RUNTIME_DIAGNOSTICS
    ++cache_validation_diagnostics_.v2_tracked_dispatches;
#endif
  }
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
#if UML_JIT_MEASUREMENT
  if (v2_context_->entries.refill != &measured_refill)
    v2_context_->entries = {&measured_refill, &measured_terminal};
  measuring = &measurement_;
#endif
  /* The AOT step never chains and runs only what the unit holds. */
  const auto result = v2::enter(cpu, tlb_, *v2_context_, code,
                                block.instruction_count, one_block, tracked);
#if UML_JIT_RUNTIME_DIAGNOSTICS
  counting = nullptr;
  refill_observer = nullptr;
#endif
#if UML_JIT_MEASUREMENT
  measuring = nullptr;
#endif
  debug_check_host_streaming_state(host_capabilities_);
  const auto [event, retired] = unpack_jit_result(result);
  executed = retired;
#if UML_JIT_MEASUREMENT
  measurement_.v2_probe_hits_host += v2_context_->probe_hits & 0xffffU;
  measurement_.v2_probe_hits_frame += v2_context_->probe_hits >> 16U;
  v2_context_->probe_hits = 0;
  /* A miss is counted where the unit left, not where the dispatcher trains:
   * a miss still counts when fetching or translating the target fails. */
  if (v2_context_->indirect_miss != 0U)
    ++measurement_.v2_indirect_misses;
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
  /* A floating-point transaction's unit retires only if the transaction
   * commits: its caller charges the count then. */
  if (reconcile) {
    cache_validation_diagnostics_.v2_retired += retired;
    if (entered_superblock)
      cache_validation_diagnostics_.v2_superblock_retired += retired;
  }
#endif
  if (event == Event::memory_fault)
    tlb_.discard(tlb_.fault_address);
  /* The stores the unit made, before the reservation is looked at and before
   * the deferred atomic runs: a store to the reserved granule fails the
   * store-exclusive that follows it. */
  if (track_stores)
    jit::semantic::invalidate_store_ranges(
        cpu, std::span<const JitStoreRange>{tracked_store_ranges_}.first(
                 block.instruction_count));
  /* An atomic left to the dispatcher has not run: its own run reconciles. A
   * floating-point transaction's copy of the state is no vCPU's: its caller
   * reconciles the real one when the copy is committed. */
  if (reconcile && v2_context_->deferred_exclusive == 0U)
    reconcile_reservation(cpu, executed);
  /* A unit that left through a link site or an indirect miss tells the next
   * dispatch which. */
  if (event == Event::continued)
    v2_note_exit(cpu, generation, code_changes, block);
  return event;
}

[[nodiscard]] JitExecutor::Implementation::V2Placement
JitExecutor::Implementation::v2_tracked_unit(
    CpuState &cpu, StaticGuestMemory &memory, unsigned long generation,
    std::uint64_t code_changes, std::uint64_t block_key) {
  const auto key = translation_key(
      translation_key_pc(block_key),
      translation_key_mode(block_key) | translation_mode_tracked);
  auto *unit = find(generation, code_changes, key, memory);
  if (unit != nullptr && v2_unit_dead(*unit)) {
#if UML_JIT_RUNTIME_DIAGNOSTICS
    ++cache_validation_diagnostics_.v2_retired_lookups;
#endif
    *unit = {};
    unit = nullptr;
  }
  if (unit == nullptr) {
    /* The words the plain unit was compiled from, read again: the unit is
     * the tracked lowering of the superblock at this PC. */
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
    if (count == 0)
      return {.status = V2Status::fetch_fault};
#if UML_JIT_MEASUREMENT
    // No outer timer covers a tracked unit's compile; its work reaches the
    // reporter on its own, with no timed instruction.
    V2RequestWork work{};
#endif
    const auto placement = compile_v2_block(
        generation, code_changes, key, cpu.pc,
        std::span{instructions}.first(count)
#if UML_JIT_MEASUREMENT
        , nullptr, &work
#endif
        );
#if UML_JIT_MEASUREMENT
    measurement_.publish_v2_work(work);
#endif
    unit = placement.block;
    if (unit == nullptr)
      return placement;
  }
  /* The compile may have recycled the cache, and a unit is retired by a
   * change to guest code only while it is on its context's list. */
  v2_sync_links(generation, code_changes);
  if (link_context_ != nullptr) {
    auto &links = *v2_context_->links;
    const auto index =
        static_cast<unsigned>(link_context_ - link_contexts_.data());
    (void)links.patches.activate(static_cast<v2::UnitId>(unit->internal_entry),
                                 index, links.patches.context(index).epoch);
  }
  return {unit};
}

[[nodiscard]] Event JitExecutor::Implementation::run_v2_deferred_exclusive(
    CpuState &cpu, std::size_t &executed) {
#if UML_JIT_RUNTIME_DIAGNOSTICS
  cache_validation_diagnostics_.v2_deferred_under_publication +=
      current_jit_store_participant != nullptr;
#endif
  const auto deferred = v2_context_->deferred_exclusive;
  const auto retired_prefix = executed;
  /* The words before it are a dispatch of their own as far as the age of a
   * held reservation goes, as when the word was a block of its own: a chain
   * of units that ran past the bound before a store-exclusive cuts the
   * reservation first, and the store-exclusive fails. */
  if (retired_prefix != 0U)
    reconcile_reservation(cpu, retired_prefix);
  std::size_t exclusive_executed = 0;
  const auto event = run_deferred_exclusive_instruction(
      cpu, deferred, exclusive_executed);
  executed = retired_prefix + exclusive_executed;
  reconcile_reservation(cpu, exclusive_executed);
  return event;
}

[[nodiscard]] JitExecutor::Implementation::V2Status
JitExecutor::Implementation::place_v2_single(
    const CpuState &cpu, std::uint32_t instruction, std::uint8_t mode,
    bool tracked, CompiledBlock &block) {
  const std::array<std::uint32_t, 1> words{instruction};
  v2::UnitPlan plan;
  const auto span = v2::scan_unit(words, tracked, mode & svcr_mask, plan);
  if (span.decoder_miss)
    note_v2_status(V2Status::decoder_miss);
  auto &unit = v2_context_->unit;
  unit.reset(cpu.pc, 1U, (mode & translation_mode_tbi) != 0U,
             tracked ? v2::UnitMode::tracked : v2::UnitMode::unlinked);
  v2::lower_unit(unit, words, plan);
  if (!unit.ok())
    return unit.exhausted() ? V2Status::builder_full
                            : V2Status::lowering_failed;
  /* The arena holds only the unit about to run, so a reset cannot discard
   * code that is still executing. Its slabs begin with the thunk copy that a unit branches to;
   * they are on only while the unit is placed, as the AArch32 engine stores
   * its own single instruction in this arena. */
#if UML_JIT_MEASUREMENT
  {
    JitOutsideClear timing{measurement_};
#endif
  single_instruction_arena_.reset();
#if UML_JIT_MEASUREMENT
  }
#endif
  v2::use_slabs(single_instruction_arena_);
  const auto installed = v2::install(single_instruction_arena_, unit,
                                     v2::single_site_number);
  single_instruction_arena_.enable_slabs({}, 0);
  if (installed.status != v2::InstallStatus::installed)
    return installed.status == v2::InstallStatus::arena_full
               ? V2Status::placement_full : V2Status::placement_failed;
  if (!v2::register_single_site(*v2_context_, unit, installed.code,
                                single_instruction_arena_.base()))
    return V2Status::metadata_failed;
  block = {};
  block.key = translation_key(
      cpu.pc, static_cast<std::uint8_t>(
                  mode | (tracked ? translation_mode_tracked : 0U)));
  block.function = sign_jit_function<JitFunction>(
      const_cast<void *>(installed.code));
  block.internal_entry = v2::no_unit;
  block.instruction_count = 1;
  block.memory_write_mask = unit.store_mask();
  block.direct_memory_write_mask = unit.store_mask();
  block.accesses_fp_state = unit.uses_vectors();
  block.native_fp = unit.uses_fp_environment();
  block.v2 = true;
  return span.decoder_miss ? V2Status::decoder_miss : V2Status::ready;
}

void JitExecutor::Implementation::note_v2_status(V2Status status) noexcept {
#if UML_JIT_RUNTIME_DIAGNOSTICS
  auto &counts = cache_validation_diagnostics_;
  switch (status) {
  case V2Status::ready:
  case V2Status::fetch_fault:
    break;
  case V2Status::decoder_miss:
    ++counts.v2_decoder_misses;
    break;
  case V2Status::builder_full:
    ++counts.v2_builder_failures;
    break;
  case V2Status::lowering_failed:
    ++counts.v2_lowering_failures;
    break;
  case V2Status::placement_full:
  case V2Status::placement_failed:
    ++counts.v2_placement_failures;
    break;
  case V2Status::metadata_failed:
    ++counts.v2_metadata_failures;
    break;
  }
#else
  (void)status;
#endif
}

[[nodiscard]] Event JitExecutor::Implementation::enter_v2_single(
    CpuState &cpu, CompiledBlock &block, bool transaction,
    std::size_t &executed) {
  /* Nothing that an earlier unit's exit left to link names this run. */
  v2_context_->links->pending = {};
#if UML_JIT_RUNTIME_DIAGNOSTICS
  ++cache_validation_diagnostics_.v2_single_units;
#endif
  return enter_v2_unit(cpu, block, 0, 0, true, false, executed, !transaction);
}

[[nodiscard]] Event JitExecutor::Implementation::run_v2_single(
    CpuState &cpu, std::uint32_t instruction, std::uint8_t mode,
    bool transaction, std::size_t &executed) {
  CompiledBlock block;
  const auto status = place_v2_single(cpu, instruction, mode, false, block);
  if (status != V2Status::ready && status != V2Status::decoder_miss) {
    note_v2_status(status);
    return Event::fatal;
  }
  if (transaction) {
    /* This snapshot cannot roll back guest memory accesses. */
    if (block.direct_memory_write_mask != 0U ||
        !v2_context_->unit.sites().empty()) {
      note_v2_status(V2Status::metadata_failed);
      return Event::fatal;
    }
    const auto event = enter_v2_single(cpu, block, true, executed);
    /* The copy retains the guest's flags; the host takes its environment
     * back before the caller decides whether the transaction commits. */
    arm64::restore_native_fp_environment(cpu);
    return event;
  }

  Event event{};
  if (block.direct_memory_write_mask == 0U) {
    event = enter_v2_single(cpu, block, false, executed);
  } else {
    JitBlockPublication publication{store_participant_,
                                    *thread_cells().store_participant};
    if (publication.needs_tracking()) {
      const auto stores = block.direct_memory_write_mask;
      const auto tracked = place_v2_single(cpu, instruction, mode, true, block);
      if (tracked != V2Status::ready) {
        note_v2_status(tracked);
        return Event::fatal;
      }
      if (block.direct_memory_write_mask != stores) {
        note_v2_status(V2Status::metadata_failed);
        return Event::fatal;
      }
    }
    event = enter_v2_single(cpu, block, false, executed);
  }
  if (v2_context_->deferred_exclusive != 0U)
    event = run_v2_deferred_exclusive(cpu, executed);
  return event;
}

[[nodiscard]] Event JitExecutor::Implementation::recover_v2_block(
    V2Status status, CpuState &cpu, StaticGuestMemory &memory,
    unsigned long generation, const ThreadCells &cells, std::uint8_t mode,
    std::size_t &executed) {
  note_v2_status(status);
  if (status != V2Status::placement_full && status != V2Status::builder_full &&
      status != V2Status::fetch_fault)
    return Event::fatal;

#if UML_JIT_RUNTIME_DIAGNOSTICS
  if (v2_before_recovery_ != nullptr)
    v2_before_recovery_(v2_before_recovery_context_);
#endif
  Event event{};
  {
    /* Compilation may have recycled the cache, and the prior publication
     * is gone. Fetch with the current mappings after taking a fresh
     * publication, then lower for its current reservation state. */
    JitBlockPublication publication{store_participant_,
                                    *cells.store_participant};
    const auto sequences =
        darwin_uml_static_vm_execution_context_sequences(execution_context_);
    if (sequences.execution_interrupt != 0) {
      preempted_ = true;
      return Event::interrupt;
    }
    if (sequences.mapping_changes != mapping_changes_) {
      memory.prepare(generation, sequences.mapping_changes);
      tlb_.prepare(generation, sequences.mapping_changes);
      mapping_changes_ = sequences.mapping_changes;
    }
    std::uint32_t instruction{};
    if (!fetch_instruction(memory, cpu.pc, instruction))
      return Event::memory_fault;
    CompiledBlock block;
    const auto single = place_v2_single(cpu, instruction, mode,
                                        publication.needs_tracking(), block);
#if UML_JIT_RUNTIME_DIAGNOSTICS
    if (v2_after_recovery_placement_ != nullptr)
      v2_after_recovery_placement_(v2_after_recovery_placement_context_,
                                   execution_context_, cpu.pc,
                                   publication.needs_tracking());
#endif
    if (single != V2Status::ready && single != V2Status::decoder_miss) {
      note_v2_status(single);
      return Event::fatal;
    }
    const auto current =
        darwin_uml_static_vm_execution_context_sequences(execution_context_);
    preempted_ = current.execution_interrupt != 0;
    if (preempted_ || current.mapping_changes != sequences.mapping_changes ||
        current.code_changes != sequences.code_changes)
      return Event::interrupt;

    cpu.code_sequence_seen = sequences.code_changes;
    event = enter_v2_single(cpu, block, false, executed);
  }
  if (v2_context_->deferred_exclusive != 0U)
    event = run_v2_deferred_exclusive(cpu, executed);
  return event;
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
  V2Status tracked_failure = V2Status::ready;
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
      /* The unit's tracked lowering, with its stores recorded and no link:
       * the dispatch's next unit is the dispatcher's. */
      const auto placement = v2_tracked_unit(cpu, memory, generation,
                                             code_changes, block_key);
      if (placement.block != nullptr) {
        event = enter_v2_unit(cpu, *placement.block, generation, code_changes, one_block,
                              false, executed);
      } else {
        tracked_failure = placement.status;
      }
    }
  }
  /* The unit has no store, and the tracked budget fails the charge of every
   * unit with one that a link or an indirect hit would enter, which leaves
   * before it ran anything, for the next dispatch to run tracked. Nothing
   * this dispatch runs stores, so it holds no publication. */
  if (store_free_tracked)
    event = enter_v2_unit(cpu, block, generation, code_changes, one_block,
                          !one_block, executed);
#if UML_JIT_MEASUREMENT
  if (store_free_tracked) {
    ++measurement_.v2_held_free_dispatches;
    measurement_.v2_held_free_retired += executed;
  } else if (held_store && tracked_failure == V2Status::ready) {
    ++measurement_.v2_held_store_dispatches;
    measurement_.v2_held_store_retired += executed;
  }
#endif
  if (tracked_failure == V2Status::ready) {
    /* An atomic whose fast path declined runs here, once the publication
     * has ended. */
    if (v2_context_->deferred_exclusive != 0U)
      event = run_v2_deferred_exclusive(cpu, executed);
    return event;
  }
  return recover_v2_block(tracked_failure, cpu, memory, generation, cells,
                          translation_key_mode(block_key), executed);
}

} // namespace uml::cpu::arm64
