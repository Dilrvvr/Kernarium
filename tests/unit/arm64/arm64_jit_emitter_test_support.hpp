// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "a64_body_inspection.hpp"
#include "cpu/arm64/jit/jit_test_api.hpp"
#include "require.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>

namespace arm64_jit_emitter_test {

using uml::testing::require;
using uml::testing::a64::indirect_branch;
namespace jit_test = uml::cpu::arm64::jit::testing;

[[nodiscard]] inline std::int64_t sign_extend(std::uint32_t value,
                                       unsigned bits) noexcept {
  const auto shift = 32U - bits;
  return static_cast<std::int32_t>(value << shift) >> shift;
}

[[nodiscard]] inline std::optional<std::int64_t>
immediate_branch_target(std::uint32_t word, std::size_t source) {
  std::int64_t displacement{};
  if ((word & 0x7c00'0000U) == 0x1400'0000U)
    displacement = sign_extend(word & 0x03ff'ffffU, 26);
  else if ((word & 0xff00'0010U) == 0x5400'0000U)
    displacement = sign_extend((word >> 5U) & 0x7ffffU, 19);
  else if ((word & 0x7e00'0000U) == 0x3400'0000U)
    displacement = sign_extend((word >> 5U) & 0x7ffffU, 19);
  else if ((word & 0x7e00'0000U) == 0x3600'0000U)
    displacement = sign_extend((word >> 5U) & 0x3fffU, 14);
  else
    return std::nullopt;
  return static_cast<std::int64_t>(source) + displacement;
}

[[nodiscard]] inline bool is_move_wide_to(std::uint32_t word,
                                   unsigned destination) noexcept {
  const auto shape = word & 0xff80'001fU;
  return shape == (0xd280'0000U | (destination & 31U)) ||
         shape == (0xf280'0000U | (destination & 31U));
}

[[nodiscard]] constexpr std::uint32_t
move_wide(bool keep, unsigned destination, unsigned immediate,
          unsigned half) noexcept {
  return (keep ? 0xf280'0000U : 0xd280'0000U) |
         ((half & 3U) << 21U) | ((immediate & 0xffffU) << 5U) |
         (destination & 31U);
}

[[nodiscard]] constexpr std::uint32_t
move_not_wide(unsigned destination, unsigned immediate,
              unsigned half) noexcept {
  return 0x9280'0000U | ((half & 3U) << 21U) |
         ((immediate & 0xffffU) << 5U) | (destination & 31U);
}

inline void out_of_range_literal_uses_cold_absolute_fallback() {
  constexpr std::uintptr_t pointer = 0x1234'5678'9abc'def0ULL;
  const auto words =
      jit_test::compile_stable_pointer_load_for_testing(pointer, 1);
  require(words.size() == 7,
          "out-of-range pointer fallback changed size");
  const auto entry_target = immediate_branch_target(words[0], 0);
  require(entry_target && *entry_target == 2,
          "out-of-range pointer does not branch to its cold fallback");
  require(words[1] == 0xd65f'03c0U,
          "pointer fallback does not resume at the original continuation");
  std::size_t materialization_words = 0;
  std::size_t literal_loads = 0;
  for (const auto word : words) {
    materialization_words += is_move_wide_to(word, 12);
    literal_loads +=
        (word & 0xff00'001fU) == (0x5800'0000U | 12U);
    require(!indirect_branch(word),
            "pointer fallback introduces a register branch");
  }
  require(materialization_words == 4 && literal_loads == 0,
          "out-of-range pointer does not use exact MOV-wide fallback");
  const auto resume_target =
      immediate_branch_target(words.back(), words.size() - 1U);
  require(resume_target && *resume_target == 1,
          "pointer fallback does not branch back to the hot continuation");
}

inline void two_pointer_literals_use_the_fixed_capacity_pool() {
  constexpr std::uintptr_t first = 0x1234'5678'9abc'def0ULL;
  constexpr std::uintptr_t second = 0xfedc'ba98'7654'3210ULL;
  const auto words = jit_test::compile_two_stable_pointer_loads_for_testing(
      first, second, std::size_t{1} << 18U);
  constexpr std::array expected{
      0x5800'008cU, // ldr x12, literal at word 4
      0x5800'00adU, // ldr x13, literal at word 6
      0xd65f'03c0U, // ret
      0x0000'0000U, // eight-byte pool alignment
      0x9abc'def0U,
      0x1234'5678U,
      0x7654'3210U,
      0xfedc'ba98U,
  };
  require(std::equal(expected.begin(), expected.end(), words.begin(),
                     words.end()),
          "two-pointer literal pool changed its exact layout");
}

inline void two_out_of_range_literals_use_independent_cold_fallbacks() {
  constexpr std::uintptr_t first = 0x1234'5678'9abc'def0ULL;
  constexpr std::uintptr_t second = 0xfedc'ba98'7654'3210ULL;
  const auto words = jit_test::compile_two_stable_pointer_loads_for_testing(
      first, second, 1);
  require(words.size() == 13,
          "two-pointer cold fallback changed size");
  require(immediate_branch_target(words[0], 0) == 3 &&
              immediate_branch_target(words[1], 1) == 8,
          "two-pointer fallbacks do not have independent entry branches");
  require(words[2] == 0xd65f'03c0U,
          "two-pointer fallbacks displaced the hot continuation");
  require(immediate_branch_target(words[7], 7) == 1 &&
              immediate_branch_target(words[12], 12) == 2,
          "two-pointer fallbacks do not resume at their own continuations");
  std::size_t first_materialization_words = 0;
  std::size_t second_materialization_words = 0;
  for (const auto word : words) {
    first_materialization_words += is_move_wide_to(word, 12);
    second_materialization_words += is_move_wide_to(word, 13);
    require((word & 0xff00'001fU) != (0x5800'0000U | 12U) &&
                (word & 0xff00'001fU) != (0x5800'0000U | 13U),
            "out-of-range two-pointer fallback retains a literal load");
    require(!indirect_branch(word),
            "two-pointer fallback introduces a register branch");
  }
  require(first_materialization_words == 4 &&
              second_materialization_words == 4,
          "two-pointer fallback does not materialize both exact pointers");
}

inline void constant_materialization_starts_at_the_first_nonzero_half() {
  constexpr unsigned destination = 7;
  const auto zero =
      jit_test::materialize_constant_for_testing(destination, 0);
  constexpr std::array zero_expected{
      move_wide(false, destination, 0, 0),
  };
  require(zero.size() == zero_expected.size() &&
          std::equal(zero_expected.begin(), zero_expected.end(), zero.begin()));

  const auto upper = jit_test::materialize_constant_for_testing(
      destination, std::uint64_t{0x1234} << 32U);
  constexpr std::array upper_expected{
      move_wide(false, destination, 0x1234, 2),
  };
  require(upper.size() == upper_expected.size() &&
          std::equal(upper_expected.begin(), upper_expected.end(),
                     upper.begin()));

  const auto sparse = jit_test::materialize_constant_for_testing(
      destination, 0xabcd'0000'5678'0000ULL);
  constexpr std::array sparse_expected{
      move_wide(false, destination, 0x5678, 1),
      move_wide(true, destination, 0xabcd, 3),
  };
  require(sparse.size() == sparse_expected.size() &&
          std::equal(sparse_expected.begin(), sparse_expected.end(),
                     sparse.begin()));
}

inline void constant_materialization_uses_inversion_only_when_shorter() {
  constexpr unsigned destination = 7;
  const auto all_ones = jit_test::materialize_constant_for_testing(
      destination, ~std::uint64_t{0});
  constexpr std::array all_ones_expected{
      move_not_wide(destination, 0, 0),
  };
  require(all_ones.size() == all_ones_expected.size() &&
          std::equal(all_ones_expected.begin(), all_ones_expected.end(),
                     all_ones.begin()));

  const auto complement_63 = jit_test::materialize_constant_for_testing(
      destination, ~std::uint64_t{63});
  constexpr std::array complement_63_expected{
      move_not_wide(destination, 63, 0),
  };
  require(complement_63.size() == complement_63_expected.size() &&
          std::equal(complement_63_expected.begin(),
                     complement_63_expected.end(), complement_63.begin()));

  const auto sparse_complement = jit_test::materialize_constant_for_testing(
      destination, 0xffff'1234'ffff'5678ULL);
  constexpr std::array sparse_complement_expected{
      move_not_wide(destination, 0xa987, 0),
      move_wide(true, destination, 0x1234, 2),
  };
  require(
      sparse_complement.size() == sparse_complement_expected.size() &&
      std::equal(sparse_complement_expected.begin(),
                 sparse_complement_expected.end(), sparse_complement.begin()));

  const auto tie = jit_test::materialize_constant_for_testing(
      destination, 0xffff'0000'ffff'0000ULL);
  constexpr std::array tie_expected{
      move_wide(false, destination, 0xffff, 1),
      move_wide(true, destination, 0xffff, 3),
  };
  require(tie.size() == tie_expected.size() &&
          std::equal(tie_expected.begin(), tie_expected.end(), tie.begin()));
}

} // namespace arm64_jit_emitter_test
