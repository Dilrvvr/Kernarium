// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "cpu/arm64/aarch32/guest_key.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>

namespace uml::cpu::arm64 {

enum class JitLinkCapability : std::uint8_t {
  store_publication = 1U << 0U,
  fp_state_materialized = 1U << 1U,
  native_fp_environment = 1U << 2U,
};

[[nodiscard]] constexpr std::uint8_t
link_capability(JitLinkCapability capability) noexcept {
  return static_cast<std::uint8_t>(capability);
}

constexpr std::array<std::uint8_t, 6> jit_link_selector_capabilities{
    0,
    link_capability(JitLinkCapability::store_publication),
    link_capability(JitLinkCapability::fp_state_materialized),
    link_capability(JitLinkCapability::store_publication) |
        link_capability(JitLinkCapability::fp_state_materialized),
    link_capability(JitLinkCapability::fp_state_materialized) |
        link_capability(JitLinkCapability::native_fp_environment),
    link_capability(JitLinkCapability::store_publication) |
        link_capability(JitLinkCapability::fp_state_materialized) |
        link_capability(JitLinkCapability::native_fp_environment),
};
constexpr std::size_t jit_link_selector_count =
    jit_link_selector_capabilities.size();
constexpr std::uint8_t invalid_link_selector = 0xffU;
/* A selector no link record allows (a record's mask has a bit for each of the
 * selectors above and none beyond): a chain started with it returns to the
 * executor at the end of its first block, whatever that block links to. */
constexpr std::uint8_t unlinked_chain_selector = 31;
static_assert(jit_link_selector_count < unlinked_chain_selector);

[[nodiscard]] constexpr bool
valid_link_capabilities(std::uint8_t capabilities) noexcept {
  const auto materialized =
      link_capability(JitLinkCapability::fp_state_materialized);
  const auto native =
      link_capability(JitLinkCapability::native_fp_environment);
  return (capabilities & native) == 0U ||
         (capabilities & materialized) != 0U;
}

[[nodiscard]] constexpr std::uint8_t
link_selector_for_capabilities(std::uint8_t capabilities) noexcept {
  for (std::size_t selector = 0;
       selector < jit_link_selector_capabilities.size(); ++selector)
    if (jit_link_selector_capabilities[selector] == capabilities)
      return static_cast<std::uint8_t>(selector);
  return invalid_link_selector;
}

[[nodiscard]] std::uint8_t
checked_link_selector(std::uint8_t capabilities) noexcept;

[[nodiscard]] constexpr std::uint8_t
link_state_requirements(bool accesses_fp_state, bool native_fp) noexcept {
  std::uint8_t requirements = 0;
  if (accesses_fp_state || native_fp)
    requirements |=
        link_capability(JitLinkCapability::fp_state_materialized);
  if (native_fp)
    requirements |=
        link_capability(JitLinkCapability::native_fp_environment);
  return requirements;
}

[[nodiscard]] constexpr bool
valid_link_state_metadata(bool accesses_fp_state, bool native_fp) noexcept {
  return accesses_fp_state || !native_fp;
}

struct alignas(64) JitBlockLink final {
  /*
   * Generated code uses raw internal-entry branch targets.  The initial C++
   * call owns the one native stack frame for the complete chain; linked
   * successors enter after their ordinary external prologue and preserve that
   * frame until a cold, terminal, or fairness exit unwinds it exactly once.
   *
   * The host-owned selector describes setup performed by the initial C++
   * entry. A zero cell returns to C++ before a successor whose store or
   * architectural-state requirements have not been established.
   *
   * All accepted setup combinations enter the same native address. A compact
   * bit mask says which of the six host-owned selectors may use it, avoiding
   * six duplicate pointers in every target anchor. The mask is nonzero only
   * while internal_entry is nonzero (activate_link and deactivate_links
   * write them together), and generated code relies on it: it tests the mask
   * and branches to the entry without testing the entry.
   */
  std::uint64_t guest_pc{};
  std::uint64_t instruction_count{};
  std::uintptr_t internal_entry{};
  std::uint64_t activation_epoch{};
  JitBlockLink *next_target{};
  std::uint32_t allowed_selectors{};
  /* The bytes of guest code the translation the record names was made from,
   * from the address its key names (aarch32::key_fetch_address): what a
   * change to guest code has to touch to invalidate it. The executor reads
   * it, generated code does not. */
  std::uint16_t guest_span_bytes{};
  /* Whether the record is on its link context's active list; the executor
   * maintains it, so a record is listed once however often it is refreshed. */
  std::uint8_t listed{};
  unsigned long generation{};
  JitBlockLink *next_active{};
};

struct JitBlockLinkActivation final {
  std::size_t instruction_count{};
  std::uintptr_t internal_entry{};
  std::uint32_t allowed_selectors{};
  std::uint16_t guest_span_bytes{};
  std::uint64_t epoch{};
};

struct JitIndirectLinkEntry final {
  std::uint64_t guest_pc{};
  const JitBlockLink *link{};
};

/* An indirect branch whose site cells miss looks its target up here before it
 * returns to the executor: a direct-mapped table of the targets every miss
 * has trained, one per executor, which the AArch32 translations and the A64
 * translations (RET, BR and BLR) share. The generated code and the executor
 * compute the index the same way. */
struct JitIndirectTarget final {
  std::uint64_t guest_pc{};
  const JitBlockLink *link{};
};

inline constexpr std::size_t jit_indirect_target_bits = 12;
inline constexpr std::size_t jit_indirect_target_count =
    std::size_t{1} << jit_indirect_target_bits;
/* The table's bytes, which an executor allocates when it first runs guest
 * code and the cache geometry charges to every executor's budget. */
inline constexpr std::size_t jit_indirect_target_bytes =
    jit_indirect_target_count * sizeof(JitIndirectTarget);

/* The epoch of a translation context in the bits no AArch32 key uses (a key
 * is at most 34 bits and carries the ISA in bits 62 and 63). */
[[nodiscard]] constexpr std::uint64_t
jit_indirect_target_tag(std::uint64_t link_epoch) noexcept {
  return (link_epoch & 0x0fff'ffffU) << 34;
}

/* What a table entry's key is for an A64 target: its PC with the marker in
 * bit 62 (no AArch32 key has it without bit 63, and an empty entry's zero never
 * matches) and the top-byte-ignore bit of the translation's key. The lookup
 * accepts only a target whose bits 48 to 63 and 0 and 1 are clear, so the PC
 * and these bits never overlap and a key names one PC and one mode.
 * A translation in a nonzero SVCR mode does not use the table. */
inline constexpr std::uint64_t jit_a64_target_marker = std::uint64_t{1} << 62;
inline constexpr std::uint64_t jit_a64_target_pc_mask =
    ~std::uint64_t{0xffff'0000'0000'0003U};

/* Whether a translation key (translation_key()) can be a table key: a mode
 * with no SVCR bit, and a PC that is a word-aligned address below 2^48. */
[[nodiscard]] constexpr bool
jit_a64_target_key_valid(std::uint64_t translation_key) noexcept {
  return (translation_key & ~jit_a64_target_pc_mask &
          ~aarch32::a64_tbi_key_bit) == 0U;
}

[[nodiscard]] constexpr std::uint64_t
jit_a64_target_key(std::uint64_t translation_key) noexcept {
  return translation_key | jit_a64_target_marker;
}

[[nodiscard]] constexpr std::size_t
jit_indirect_target_index(std::uint64_t key) noexcept {
  return static_cast<std::size_t>(((key ^ (key >> 14)) >> 2) &
                                  (jit_indirect_target_count - 1U));
}

/* An A64 site's entries are scattered by a salt of its own key, so two sites
 * rarely share an entry for the same target. The table is consulted only
 * after a site's cells miss, and a miss is also what trains the cells: a
 * target that a second site found in the first one's entry would never miss
 * at it and so never reach its cells, and every branch there would pay the
 * lookup. The salt has twelve bits, so about one pair of sites in 4,096
 * shares its entries; that costs the second site the lookup, never a wrong
 * target, since a hit compares the whole key and the epoch. */
[[nodiscard]] constexpr std::size_t
jit_a64_target_salt(std::uint64_t site_key) noexcept {
  return static_cast<std::size_t>(
      ((((site_key >> 2) * 0x9e37'79b1U) & 0xffff'ffffU) >> 20) &
      (jit_indirect_target_count - 1U));
}

[[nodiscard]] constexpr std::size_t
jit_a64_target_index(std::uint64_t pc, std::uint64_t site_key) noexcept {
  return jit_indirect_target_index(pc) ^ jit_a64_target_salt(site_key);
}

struct JitIndirectLink final {
  std::array<JitIndirectLinkEntry, 2> entries{};
  std::uint64_t source_pc{};
  std::uint64_t activation_epoch{};
  std::uint8_t next_replacement{};
  unsigned long generation{};
  JitIndirectLink *next_active{};
};

/* Generated code embeds pointers to stable records in this table's writable
 * data slab. An address-space generation and target PC identify one activation
 * anchor, shared by that executor's source blocks. Updating an anchor does
 * not open a JIT write window or modify executable memory.
 */
class JitBlockLinkTable final {
public:
  explicit JitBlockLinkTable(std::size_t capacity);
  ~JitBlockLinkTable();

  [[nodiscard]] JitBlockLink *find_or_create(
      std::uint64_t pc, unsigned long generation = 0) noexcept;

  JitBlockLinkTable(const JitBlockLinkTable &) = delete;
  JitBlockLinkTable &operator=(const JitBlockLinkTable &) = delete;

  [[nodiscard]] JitBlockLink *find(
      std::uint64_t pc, unsigned long generation = 0) const noexcept;
  void clear() noexcept;
  [[nodiscard]] std::size_t size() const noexcept;
  [[nodiscard]] std::size_t capacity() const noexcept { return capacity_; }

  /* Charges both the stable record slab and fixed reverse-index bucket heads.
   */
  [[nodiscard]] static std::size_t
  allocation_bytes(std::size_t capacity) noexcept;

private:
  std::size_t capacity_{};
  std::size_t size_{};
  std::size_t index_capacity_{};
  std::unique_ptr<JitBlockLink *[]> index_;
  JitBlockLink *records_{};
};

/*
 * Generated indirect exits embed pointers to these cells. Keep every cell
 * stable for the code arena's lifetime and bound their total number. Guest
 * targets are comparison data only; entries point exclusively to host-owned
 * JitBlockLink records, never to native code supplied by the
 * guest.
 */
class JitIndirectLinkTable final {
public:
  JitIndirectLinkTable(std::size_t capacity,
                       const JitBlockLink *empty_link);
  ~JitIndirectLinkTable();

  JitIndirectLinkTable(const JitIndirectLinkTable &) = delete;
  JitIndirectLinkTable &operator=(const JitIndirectLinkTable &) = delete;

  [[nodiscard]] JitIndirectLink *find_or_create(
      std::uint64_t source_pc, unsigned long generation = 0);
  [[nodiscard]] JitIndirectLink *find(
      std::uint64_t source_pc, unsigned long generation = 0) const noexcept;
  void reset(JitIndirectLink &site) const noexcept;
  void clear() noexcept;
  [[nodiscard]] std::size_t size() const noexcept;
  [[nodiscard]] std::size_t capacity() const noexcept { return capacity_; }

  [[nodiscard]] static std::size_t
  allocation_bytes(std::size_t capacity) noexcept;

private:
  std::size_t capacity_{};
  std::size_t size_{};
  std::size_t index_capacity_{};
  const JitBlockLink *empty_link_{};
  JitIndirectLink *records_{};
  std::unique_ptr<std::uint32_t[]> index_;
};

static_assert(
    link_capability(JitLinkCapability::store_publication) == 1U);
static_assert(jit_link_selector_count == 6);
static_assert(valid_link_capabilities(0));
static_assert(valid_link_capabilities(1));
static_assert(valid_link_capabilities(2));
static_assert(valid_link_capabilities(3));
static_assert(valid_link_capabilities(6));
static_assert(valid_link_capabilities(7));
static_assert(link_selector_for_capabilities(0) == 0);
static_assert(link_selector_for_capabilities(7) == 5);
static_assert(link_selector_for_capabilities(4) ==
              invalid_link_selector);
static_assert(alignof(JitBlockLink) == 64);
static_assert(sizeof(JitBlockLink) == 64);
static_assert(offsetof(JitBlockLink, guest_pc) == 0);
static_assert(offsetof(JitBlockLink, instruction_count) == 8);
static_assert(offsetof(JitBlockLink, internal_entry) == 16);
static_assert(sizeof(std::uintptr_t) == 8);
static_assert(offsetof(JitBlockLink, activation_epoch) == 24);
static_assert(offsetof(JitBlockLink, next_target) == 32);
static_assert(offsetof(JitBlockLink, allowed_selectors) == 40);
static_assert(offsetof(JitBlockLink, generation) == 48);
static_assert(offsetof(JitIndirectLinkEntry, guest_pc) == 0);
static_assert(offsetof(JitIndirectLinkEntry, link) == 8);
static_assert(sizeof(JitIndirectLinkEntry) == 16);
static_assert(sizeof(JitIndirectTarget) == 16);
static_assert(offsetof(JitIndirectTarget, link) == 8);
static_assert(offsetof(JitIndirectLink, entries) == 0);
static_assert(offsetof(JitIndirectLink, source_pc) == 32);

} // namespace uml::cpu::arm64
