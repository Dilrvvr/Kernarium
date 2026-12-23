// SPDX-License-Identifier: GPL-2.0-or-later
//
// The cold paths of a translation, emitted after its hot code: the exits a
// guard branches to, which report a fault or run an instruction the hot path
// declined.

#include "a32_compiler.hpp"
#include "a32_cold_record.h"
#include "a32_encoders.hpp"
#include "a32_helpers.hpp"
#include "cpu/arm64/jit/jit_a32_frame.hpp"
#include "cpu/arm64/jit/jit_semantic_memory.hpp"

#include <array>
#include <cstdlib>
#include <cstring>

/* The bridge to the TLB walk (jit_tlb_translate.S). */
extern "C" void uml_arm64_jit_tlb_walk_preserving() noexcept;

namespace uml::cpu::arm64::jit {

std::span<const std::uint32_t> a32_cold_routine() noexcept {
  static_assert(offsetof(CpuState, a32_cross) == UML_A32_COLD_STAGING &&
                sizeof(CpuState::a32_cross) == 64U);
  struct Copy final {
    std::array<std::uint32_t, 512> words{};
    std::size_t size{};
  };
  static const Copy copy = [] {
    Copy built;
    const auto bytes = uml_arm64_jit_a32_cold_layout[0];
    const auto literals = uml_arm64_jit_a32_cold_layout[1];
    /* In the order of the template's literals. */
    const std::array<std::uintptr_t, 3> calls{
        callable_address(reinterpret_cast<const void *>(
            &uml_arm64_jit_tlb_walk_preserving)),
        callable_address(reinterpret_cast<const void *>(
            &uml_arm64_jit_a32_execute_in_block)),
        callable_address(
            reinterpret_cast<const void *>(&uml_arm64_jit_a32_leave))};
    if (bytes > sizeof(built.words) || literals + sizeof(calls) > bytes)
      std::abort();
    std::memcpy(built.words.data(), uml_arm64_jit_a32_cold, bytes);
    std::memcpy(built.words.data() + literals / sizeof(std::uint32_t),
                calls.data(), sizeof(calls));
    built.size = bytes / sizeof(std::uint32_t);
    return built;
  }();
  return {copy.words.data(), copy.size};
}

} // namespace uml::cpu::arm64::jit

namespace uml::cpu::arm64::jit::a32 {

void A32Compiler::emit_cold_paths() {
  cold_words_ = {};
  auto mark = emitter_.size();
  const auto counted = [&](std::size_t kind) {
    cold_words_[kind] += static_cast<std::uint32_t>(emitter_.size() - mark);
    mark = emitter_.size();
  };
  for (const auto &path : translation_cold_) {
    if (!emit_shared_site(path))
      emit_translation_cold(path);
    counted(0);
  }
  for (const auto &path : crossing_cold_) {
    /* A shared site leaves the crossing to the routine. */
    if (!emitter_.referenced(path.label))
      continue;
    emit_crossing_cold(path);
    counted(1);
  }
  for (const auto &path : float_cold_) {
    if (!probing_)
      ++counts_.slow_excluded;
    bind(path.label);
    emit_fp_write(true);
    emit_vec3(path.base, path.dest, path.a, path.b);
    emit_fp_write(false);
    emitter_.branch(path.continuation);
    counted(2);
  }
  for (const auto &cold : cold_) {
    /* An edge that a shared site took over is bound there only if something
     * referred to it by then. A later reference gets the edge's own path. */
    if (cold.emitted && !emitter_.referenced(cold.label))
      continue;
    struct Counter final {
      decltype(counted) &count;
      std::size_t kind;
      ~Counter() { count(kind); }
    } counter{counted, 3U + static_cast<std::size_t>(cold.kind)};
    if (!probing_) {
      const bool uses_tail = cold.kind == ColdPath::Kind::slow;
      if (!cold.memory_site &&
          (uses_tail || cold.kind == ColdPath::Kind::exclusive_slow ||
           cold.kind == ColdPath::Kind::exclusive_rollback)) {
        const bool eligible = site_reason(cold, 8) == SiteReason::eligible;
        counts_.slow_eligible += eligible;
        counts_.slow_excluded += !eligible;
        if (uses_tail)
          unconverted_slow_ |= !eligible;
      } else if (uses_tail) {
        unconverted_slow_ |= cold.unconverted_site;
      }
    }
    if (shares_cold_path(cold)) {
      bind(cold.label);
      call_shared_cold_path();
      emit(1U << UML_A32_COLD_NO_SITE | cold_record_flags(cold));
      emit(block_[cold.index].pc);
      emit(block_[cold.index].inst.word);
      emit_cold_record_vectors(cold.dirty_vectors);
      continue;
    }
    set_exit_gpr_mask(cold.dirty_gprs);
    set_exit_vector_mask(cold.dirty_vectors);
    for (std::size_t index = 0; index < 2U * cold.pending_count; ++index)
      exit_pending_[index] = cold.pending[index];
    exit_pending_count_ = cold.pending_count;
    exit_pending_set_ = true;
    bind(cold.label);
    /* Every edge leading here is flag-neutral: publish the translation-time
     * snapshot on this arm only, then let the exit consume CpuState. */
    publish_cold_flags(cold.flags);
    assume_flags_in_memory();
    count_ = cold.index;
    const auto &d = cur();
    switch (cold.kind) {
    case ColdPath::Kind::memory_fault:
      exit_event(Event::memory_fault, key_of(d), d.it);
      break;
    case ColdPath::Kind::illegal:
      exit_event(Event::illegal_instruction, key_of(d), d.it);
      break;
    case ColdPath::Kind::branch:
      exit_direct(cold.target, 0U, cold.index + 1U);
      break;
    case ColdPath::Kind::code_changed:
      exit_event(Event::continued, next_key(), d.inst.next_it.bits());
      break;
    case ColdPath::Kind::slow:
      emit_slow_helper(cold);
      break;
    case ColdPath::Kind::exclusive_slow:
      /* A dispatch holds the store publication for its whole invocation (a
       * chain may reach a block with stores), and the serialized exclusive
       * helper waits for every other vCPU's: two vCPUs could wait on each
       * other. The helper runs after the executor ends the publication
       * instead. */
      emit_deferred_exclusive(cold);
      break;
    case ColdPath::Kind::exclusive_rollback:
      /* The run is discarded and the load-exclusive that opens it runs again
       * after the executor ends this block's publication. A run that is
       * entered only from the executor has empty exit masks (CpuState holds
       * the registers). One that a predecessor may have linked to puts back
       * what it overwrote, and the exit publishes all fifteen. */
      for (std::size_t index = 0; index < cold.restores; ++index)
        emit(enc::mov(cold.restore_host[index], cold.restore_from[index]));
      emit(0xd503'3f5fU); // clrex
      emit_deferred_exclusive(cold);
      break;
    }
    exit_pending_set_ = false;
  }
  emit_shared_tails();
}

void A32Compiler::emit_slow_helper(const ColdPath &cold) {
  /* The helper restores the host's own FPCR and FPSR before it runs. The call
   * is shared by every slow path of the translation: this one flushes what it
   * holds and passes its instruction, its key without the bits every key of
   * the translation has and, packed, its ITSTATE and the instructions the
   * block retired before it. */
  const auto &d = cur();
  spill_gprs_for_terminal_call();
  if (!slow_tail_)
    slow_tail_ = emitter_.make_label();
  emitter_.load_constant(2, d.inst.word);
  emitter_.load_constant(3, key_of(d) & ~key_base());
  emitter_.load_constant(
      4, d.it | (static_cast<std::uint64_t>(cold.index) << 8U));
  emitter_.branch(*slow_tail_);
}

void A32Compiler::emit_shared_tails() {
  const auto counted = [&](std::size_t kind, std::size_t first) {
    cold_words_[kind] += static_cast<std::uint32_t>(emitter_.size() - first);
  };
  /* Nothing flushes in a tail: every path that reaches it has done so. */
  set_exit_gpr_mask(0);
  set_exit_vector_mask(0);
  assume_flags_in_memory();
  if (slow_tail_) {
    const auto first = emitter_.size();
    bind(*slow_tail_);
    /* x3 holds the key without its top bits. */
    emit(0xf2e0'0003U | ((key_base() >> 48U) << 5U)); // movk x3, #.., lsl #48
    emitter_.store_x(3, 15, offsetof(CpuState, pc));
    emitter_.move_x(0, 15);
    emitter_.move_x(1, 14);
    emitter_.call(
        reinterpret_cast<const void *>(&uml_arm64_jit_a32_execute_in_block));
    emitter_.return_dynamic(0U);
    counted(3U + static_cast<std::size_t>(ColdPath::Kind::slow), first);
  }
  if (bulk_flush_label_) {
    const auto first = emitter_.size();
    bind(*bulk_flush_label_);
    for (unsigned guest = 0; guest + 1U < 15U; guest += 2U)
      emitter_.store_pair_x(resident_gpr_hosts[guest],
                            resident_gpr_hosts[guest + 1U], 15,
                            register_offset(guest, false));
    emitter_.store_x(resident_gpr_hosts[14], 15, register_offset(14U, false));
    emit(0xd65f'03c0U); // ret
    counted(3U + static_cast<std::size_t>(ColdPath::Kind::branch), first);
  }
  /* The refill tails (one a kind of access) are an interface other code
   * builds on, so it stays as it is: a path enters one with `bl`, with the
   * guest address in x1 and the TLB in x14, and the tail returns to it with
   * the host pointer in x0, or zero for a fault. It changes no flag and no
   * register that holds a value of the translation: the bridge it jumps to
   * (jit_tlb_translate.S) names the scratch registers it clobbers, and the
   * link register is the caller's `bl` (x30 holds no value in a translation's
   * body). The access kind is the tail's, which a caller picks by which it
   * calls. A path that probes a group of accesses calls the tail of the
   * access that missed and no other. */
  for (unsigned write = 0; write < 2U; ++write) {
    if (!refill_tail_[write])
      continue;
    const auto first = emitter_.size();
    bind(*refill_tail_[write]);
    emitter_.move_x(0, 14);
    emitter_.load_constant(2, write);
    emitter_.jump_preserving_flags(
        reinterpret_cast<const void *>(&uml_arm64_jit_tlb_translate_preserving));
    counted(0U, first);
  }
}

void A32Compiler::emit_deferred_exclusive(const ColdPath &cold) {
  const auto &d = cur();
  store_it(d.it);
  store_pc(key_of(d));
  emitter_.load_constant(0, d.inst.word);
  emitter_.store_w(0, 19, offsetof(JitChainState, deferred_exclusive_instruction));
  /* The instruction at the key has not executed. */
  return_constant(Event::continued, cold.index);
}

} // namespace uml::cpu::arm64::jit::a32
