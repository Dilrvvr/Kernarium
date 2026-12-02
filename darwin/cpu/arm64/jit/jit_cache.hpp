// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "jit_compiler.hpp"
#include "jit_linking.hpp"
#include "jit_runtime_contract.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace uml::cpu::arm64 {

struct CompiledBlock final {
  unsigned long generation{};
  std::uint64_t code_changes{};
  /* translation_key(): the guest PC with the mode (SVCR mode and
   * top-byte ignore) the block was compiled for, which also selects its
   * cache set. */
  std::uint64_t key{};
  JitFunction function{};
  JitFunction tracked_function{};
  std::uintptr_t internal_entry{};
  JitBlockLink *link{};
  std::uint64_t stamp{};
  std::uint64_t link_epoch{};
  std::uint64_t memory_write_mask{};
  std::uint64_t direct_memory_write_mask{};
  std::size_t instruction_count{};
  /* Exact guest bytes used to validate this block after an unrelated global
   * code-sequence change, kept at their length in the executor's saved-word
   * arena and valid until the cache is cleared. Null when the arena had no
   * room: the block runs, and a stale lookup retranslates it.
   */
  const std::uint32_t *saved_guest_words{};
  bool accesses_fp_state{};
  bool link_target_safe{};
  bool native_fp{};
  bool guest_illegal{};
  /* A unit of the v2 backend: its function is the code, entered through
   * uml_arm64_jit_v2_enter, and it has no link record. */
  bool v2{};
  /* The guest units the block covers, in what padding left: words for A64
   * and A32, halfwords for T32 (aarch32::isa_unit_bytes of the key's ISA),
   * at most twice maximum_block_instructions. For A64 and A32 it is
   * instruction_count. */
  std::uint8_t saved_units{};
};

struct CacheSet final {
  std::array<CompiledBlock, cache_ways> ways{};
};

/* Sized at construction from the JIT cache budget; see
 * jit_cache_geometry.hpp. cache_index() must be given the same set count.
 */
using BlockCache = std::vector<CacheSet>;
using GuestWordBuffer =
    std::array<std::uint32_t, maximum_block_instructions>;

[[nodiscard]] constexpr std::size_t
cache_index(unsigned long generation, std::uint64_t pc,
            std::size_t sets) noexcept {
  const auto mixed = pc ^ (pc >> 17U) ^
                     (static_cast<std::uint64_t>(generation) * 0x9e37'79b9U);
  return static_cast<std::size_t>(mixed) & (sets - 1);
}

} // namespace uml::cpu::arm64
