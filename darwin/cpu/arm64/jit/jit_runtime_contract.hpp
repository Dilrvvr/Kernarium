// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "cpu/arm64/aarch32/guest_key.hpp"
#include "cpu/arm64/cpu_state.hpp"
#include "cpu/arm64/detail/instruction_primitives.hpp"
#include "cpu/engine.hpp"
#include "uml_darwin_static_mmu.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

namespace uml::memory {
struct Tlb;
}

namespace uml::cpu::arm64 {

using Event = ::uml::cpu::EngineEvent;

inline constexpr std::size_t maximum_block_instructions = 64;
/* The block cache, link tables, and arena are one coupled resource sized from
 * the process budget. Arena exhaustion clears the block cache. See
 * jit_cache_geometry.hpp.
 */
inline constexpr std::size_t cache_ways = 4;
inline constexpr std::size_t single_instruction_arena_size = 16U * 1024U;
inline constexpr std::uint64_t page_size = DARWIN_UML_GUEST_PAGE_SIZE;
inline constexpr unsigned page_shift = DARWIN_UML_GUEST_PAGE_SHIFT;
inline constexpr std::size_t maximum_chain_instructions = 4096;

/* The mode a translation is compiled for: the guest SVCR mode (svcr_sm and
 * svcr_za) in the two low bits, and translation_mode_tbi when the guest's
 * data addresses ignore their top byte (CpuState::tbi_enabled), so the code
 * strips it inline instead of testing the flag at every access.
 */
inline constexpr std::uint8_t translation_mode_tbi = 4;
static_assert((translation_mode_tbi & svcr_mask) == 0);

/* A translation compiled to record the host range of every store it makes
 * (aarch32::a64_tracked_key_bit), for a vCPU that holds an exclusive
 * reservation. It is a mode of its own, so no link, indirect site or block
 * of another mode reaches it. */
inline constexpr std::uint8_t translation_mode_tracked = 8;
static_assert((translation_mode_tracked & (svcr_mask | translation_mode_tbi)) ==
              0);

/* A translation's key: its guest PC with its mode (above). The SVCR mode
 * is in the two low bits, which every PC that reaches a translation leaves
 * clear; the top-byte-ignore bit is aarch32::a64_tbi_key_bit and the tracked
 * bit is aarch32::a64_tracked_key_bit, neither of which a user PC reaches.
 * The block cache, every link record and every indirect site use the key,
 * so code compiled for one mode only ever runs, links or chains in that
 * mode. A mode-0 key is its PC.
 */
[[nodiscard]] constexpr std::uint64_t
translation_key(std::uint64_t pc, std::uint8_t mode) noexcept {
  return pc | (mode & svcr_mask) |
         ((mode & translation_mode_tbi) != 0U ? aarch32::a64_tbi_key_bit
                                              : std::uint64_t{0}) |
         ((mode & translation_mode_tracked) != 0U
              ? aarch32::a64_tracked_key_bit
              : std::uint64_t{0});
}

[[nodiscard]] constexpr std::uint64_t
translation_key_pc(std::uint64_t key) noexcept {
  return key & ~(std::uint64_t{svcr_mask} | aarch32::a64_tbi_key_bit |
                 aarch32::a64_tracked_key_bit);
}

[[nodiscard]] constexpr std::uint8_t
translation_key_mode(std::uint64_t key) noexcept {
  return static_cast<std::uint8_t>(
      (key & svcr_mask) |
      ((key & aarch32::a64_tbi_key_bit) != 0U ? translation_mode_tbi : 0U) |
      ((key & aarch32::a64_tracked_key_bit) != 0U ? translation_mode_tracked
                                                  : 0U));
}

static_assert(translation_key(0x4000'1000U, 0) == 0x4000'1000U);
static_assert(translation_key_pc(translation_key(0x4000'1000U, 3)) ==
              0x4000'1000U);
static_assert(translation_key_mode(translation_key(0x4000'1000U, 2)) == 2);
static_assert(translation_key(0x4000'1000U, translation_mode_tbi) ==
              (aarch32::a64_tbi_key_bit | 0x4000'1000U));
static_assert(translation_key_pc(translation_key(
                  0x4000'1000U, translation_mode_tbi | 3U)) == 0x4000'1000U);
static_assert(translation_key_mode(translation_key(
                  0x4000'1000U, translation_mode_tbi | 1U)) ==
              (translation_mode_tbi | 1U));
static_assert(!aarch32::key_is_aarch32(
    translation_key(0x4000'1000U, translation_mode_tbi)));
static_assert(translation_key(0x4000'1000U, translation_mode_tracked) ==
              (aarch32::a64_tracked_key_bit | 0x4000'1000U));
static_assert(translation_key_pc(translation_key(
                  0x4000'1000U, translation_mode_tracked |
                                    translation_mode_tbi | 3U)) ==
              0x4000'1000U);
static_assert(translation_key_mode(translation_key(
                  0x4000'1000U, translation_mode_tracked | 1U)) ==
              (translation_mode_tracked | 1U));
static_assert(translation_key_mode(translation_key(
                  0x4000'1000U, translation_mode_tracked |
                                    translation_mode_tbi)) ==
              (translation_mode_tracked | translation_mode_tbi));
static_assert(!aarch32::key_is_aarch32(
    translation_key(0x4000'1000U, translation_mode_tracked)));

[[nodiscard]] constexpr bool
obvious_translated_block_terminator(std::uint32_t instruction) noexcept {
  return (instruction & 0x7c00'0000U) == 0x1400'0000U ||
         (instruction & 0xff00'0000U) == 0x5400'0000U ||
         (instruction & 0x7e00'0000U) == 0x3400'0000U ||
         (instruction & 0x7e00'0000U) == 0x3600'0000U ||
         (instruction & 0xfe00'0000U) == 0xd600'0000U ||
         (instruction & 0xff00'0000U) == 0xd400'0000U;
}

static_assert(obvious_translated_block_terminator(0x1400'0000U));
static_assert(obvious_translated_block_terminator(0x9400'0000U));
static_assert(obvious_translated_block_terminator(0x5400'0000U));
static_assert(obvious_translated_block_terminator(0xb400'0000U));
static_assert(obvious_translated_block_terminator(0x3600'0000U));
static_assert(obvious_translated_block_terminator(0xd61f'0000U));
static_assert(obvious_translated_block_terminator(0xd63f'0000U));
static_assert(obvious_translated_block_terminator(0xd65f'0000U));
static_assert(obvious_translated_block_terminator(0xd400'0001U));
static_assert(!obvious_translated_block_terminator(0xd503'201fU));
static_assert(!obvious_translated_block_terminator(0x6f40'0000U));

struct JitBarrierLowering final {
  std::array<std::uint32_t, 2> words{};
  std::size_t count{};
};

[[nodiscard]] constexpr JitBarrierLowering
lower_memory_barrier(std::uint32_t instruction, bool native_sb) noexcept {
  constexpr std::uint32_t dsb_base = 0xd503'309fU;
  constexpr std::uint32_t isb_sy = 0xd503'3fdfU;
  constexpr std::uint32_t sb = 0xd503'30ffU;

  if (instruction == sb) {
    if (native_sb)
      return {{{instruction, 0}}, 1};
    return {{{dsb_base | (15U << 8U), isb_sy}}, 2};
  }
  return {{{instruction, 0}}, 1};
}

/* Callers pass the instruction field already masked to `bits`. */
using detail::sign_extend;

[[nodiscard]] constexpr std::uint64_t
pack_jit_result(Event event, std::size_t retired) noexcept {
  return static_cast<std::uint32_t>(event) |
         (static_cast<std::uint64_t>(retired) << 32U);
}

struct JitResult final {
  Event event;
  std::size_t retired;
};

[[nodiscard]] constexpr JitResult
unpack_jit_result(std::uint64_t result) noexcept {
  return {static_cast<Event>(static_cast<std::int32_t>(result & 0xffff'ffffU)),
          static_cast<std::size_t>(result >> 32U)};
}

/*
 * A translation has two executor-owned link operands: a direct successor key
 * whose mutable descriptor is regenerated beside the installed code, and an
 * indirect-link site. Recording the literal cell of each, with the neutral
 * guest key it resolves from, lets the arena point the stored code at the
 * executor's current link records.
 */
enum class JitRelocationKind : std::uint8_t {
  direct_link,
  indirect_link,
  /* A BL to the AArch32 cold routine's copy in the translation's slab. */
  cold_routine,
};

struct JitRelocation final {
  /* Index of the low half of the 64-bit literal pool slot, or of the BL. */
  std::size_t word{};
  /* Translation key (translation_key()) the pointer is resolved from: the
   * branch target for a direct link, the branch source for an indirect one.
   */
  std::uint64_t key{};
  JitRelocationKind kind{};
};

using LinkResolver = const void *(*)(void *, std::uint64_t);
using IndirectLinkResolver = const void *(*)(void *, std::uint64_t);

/* A view of a translation's compiler-owned storage. Consume it before the
 * compiler is destroyed or its compile arena is reset. */
struct JitTranslation final {
  std::span<const std::uint32_t> words;
  /* The executable prefix of words, before the literal pool. */
  std::size_t executable_words{};
  /* Where this translation emitted executor-owned link operands, by the
   * neutral guest key the executor resolves each from. */
  std::span<const JitRelocation> relocations;
  /* Configured link resolvers can refuse stable direct or indirect records
   * when their bounded tables are full. Such code remains correct through
   * the ordinary C++ fallback, but is a degraded result.
   */
  std::size_t direct_link_refusals{};
  std::size_t indirect_link_refusals{};
  std::size_t guest_instructions{};
  std::size_t hot_words{};
  /* The words of the cold paths of an AArch32 translation by kind (A32
   * compiler only; zero elsewhere): TLB refills, page crossings, floating
   * point slow paths, then the exits a ColdPath names (fault, helper,
   * exclusive helper, exclusive rollback, undefined, branch, code change). */
  std::array<std::uint32_t, 10> cold_words{};
  std::size_t internal_entry_word{};
  std::uint64_t memory_write_mask{};
  std::uint64_t direct_memory_write_mask{};
  bool accesses_fp_state{};
  bool link_target_safe{true};
  bool native_fp{};
  bool guest_illegal{};
};

struct JitStoreRange final {
  /* The tracked-only program records the translated backing address so
   * distinct guest virtual aliases share one reservation identity.
   */
  std::uint64_t address;
  std::uint64_t size;
};

struct JitChainState final {
  /*
   * Instructions still available before the current translated block. The
   * persistent ABI keeps the same value in x20 and publishes it on return.
   */
  std::uint64_t remaining_instructions{maximum_chain_instructions};
  JitStoreRange *stores{};
  void *indirect_miss{};
  std::uint8_t link_selector{};
  /*
   * A helper-sensitive cold path cannot run while the outer direct-store
   * publication is alive. Generated code records the translated exclusive
   * instruction here and returns without retiring it; run_block executes that
   * exact word after the publication scope has ended. Zero (UDF #0) is never
   * deferred and means that no instruction is pending.
   */
  std::uint32_t deferred_exclusive_instruction{};
  /* The translation key of the indirect site that missed. */
  std::uint64_t indirect_source_pc{};
  /* The executor's table of trained indirect targets (JitIndirectTarget),
   * where the indirect branches of the AArch32 translations and of the A64
   * translations in SVCR mode zero look after their site's cells. */
  const void *indirect_targets{};
  /* The link epoch of the translation context the chain runs in: a table
   * entry trained under another context or another address space names a
   * translation of other guest memory and must not match. An AArch32 entry
   * carries it in its key, shifted to the bits above an AArch32 key
   * (jit_indirect_target_tag()), and this field is that shifted value; an A64
   * entry's record holds the epoch it was activated in, which the lookup
   * compares with this field holding the epoch itself. */
  std::uint64_t indirect_target_tag{};
  /* The links the chain took, direct and indirect: counted by the code of a
   * translation compiled to count them (the measurement build's executor asks
   * for it), and zero otherwise. */
  std::uint64_t link_transitions{};
};

using JitFunction = std::uint64_t (*)(CpuState *, ::uml::memory::Tlb *,
                                      JitChainState *);

/* What an AArch32 translation compiled to count them counts (the measurement
 * build's executor asks for it, with the links): the guest memory
 * instructions it executes inline (a skipped condition is none), the tag
 * lookups of the TLB its hot paths make and those its cold paths make (a
 * crossing access, a retry after a straddle), and the refills of the TLB. They
 * live only in the measurement build executor's storage, sizeof
 * (JitChainState) bytes past the chain state its translations reach through
 * x19; a product's chain state does not hold them. */
struct JitChainTraffic final {
  std::uint64_t memory_accesses{};
  std::uint64_t tlb_probes_hot{};
  std::uint64_t tlb_probes_cold{};
  std::uint64_t tlb_refills{};
};

static_assert(offsetof(JitChainState, remaining_instructions) == 0);
static_assert(offsetof(JitChainState, stores) == 8);
static_assert(offsetof(JitChainState, indirect_miss) == 16);
static_assert(offsetof(JitChainState, link_selector) == 24);
static_assert(offsetof(JitChainState, deferred_exclusive_instruction) == 28);
static_assert(offsetof(JitChainState, indirect_source_pc) == 32);
static_assert(offsetof(JitChainState, indirect_targets) == 40);
static_assert(offsetof(JitChainState, indirect_target_tag) == 48);
static_assert(offsetof(JitChainState, link_transitions) == 56);
static_assert(sizeof(JitChainState) == 64);
static_assert(sizeof(JitChainTraffic) == 32);
static_assert(sizeof(JitStoreRange) == 16);
static_assert(sizeof(JitChainState::link_selector) == 1);

} // namespace uml::cpu::arm64
