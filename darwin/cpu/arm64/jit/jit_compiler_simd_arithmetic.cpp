// SPDX-License-Identifier: GPL-2.0-or-later
#include "jit_compiler_families.hpp"

namespace uml::cpu::arm64::jit {

[[nodiscard]] bool JitCompilerFamilies::recognized_simd_floating_indexed(
    std::uint32_t instruction) noexcept {
  const bool vector = (instruction & 0x9f00'0400U) == 0x0f00'0000U;
  const bool scalar = (instruction & 0xdf00'0400U) == 0x5f00'0000U;
  if (!vector && !scalar)
    return false;
  const bool extended = (instruction & 0x2000'0000U) != 0;
  const unsigned size = (instruction >> 22) & 3U;
  const unsigned operation = (instruction >> 12) & 15U;
  const bool floating =
      operation == 9U || (!extended && (operation == 1U || operation == 5U));
  if (!floating)
    return false;
  /* The vector size=01, ordinary-multiply slot is FDOT after FEAT_F16F32DOT,
   * not a reserved member of this family. */
  return !(vector && size == 1U && !extended && operation == 9U);
}

[[nodiscard]] bool JitCompilerFamilies::valid_simd_floating_indexed(
    std::uint32_t instruction) noexcept {
  if (!recognized_simd_floating_indexed(instruction))
    return false;
  const bool vector = (instruction & 0x1000'0000U) == 0;
  const bool q = (instruction & 0x4000'0000U) != 0;
  const unsigned size = (instruction >> 22) & 3U;
  return size != 1U && !(size == 3U && vector && !q) &&
         !(size == 3U && (instruction & 0x0020'0000U) != 0);
}

[[nodiscard]] bool JitCompilerFamilies::recognized_simd_integer_indexed(
    std::uint32_t instruction) noexcept {
  const bool vector = (instruction & 0x9f00'0400U) == 0x0f00'0000U;
  const bool scalar = (instruction & 0xdf00'0400U) == 0x5f00'0000U;
  if (!vector && !scalar)
    return false;
  const bool unsigned_group = (instruction & 0x2000'0000U) != 0;
  const unsigned operation = (instruction >> 12) & 15U;
  if (unsigned_group)
    return operation == 0U || operation == 2U || operation == 4U ||
           operation == 6U || operation == 10U || operation == 13U ||
           operation == 15U;
  return operation == 2U || operation == 3U || operation == 6U ||
         operation == 7U || operation == 8U || operation == 10U ||
         operation == 11U || operation == 12U || operation == 13U;
}

[[nodiscard]] bool JitCompilerFamilies::valid_simd_integer_indexed(
    std::uint32_t instruction) noexcept {
  if (!recognized_simd_integer_indexed(instruction))
    return false;
  const unsigned size = (instruction >> 22) & 3U;
  if (size != 1U && size != 2U)
    return false;
  const bool scalar = (instruction & 0x1000'0000U) != 0;
  if (!scalar)
    return true;
  const bool unsigned_group = (instruction & 0x2000'0000U) != 0;
  const unsigned operation = (instruction >> 12) & 15U;
  return unsigned_group
             ? operation == 13U || operation == 15U
             : operation == 3U || operation == 7U || operation == 11U ||
                   operation == 12U || operation == 13U;
}

} // namespace uml::cpu::arm64::jit
