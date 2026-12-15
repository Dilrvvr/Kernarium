// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstdint>

namespace arm64_ordered_encoding_test {

[[nodiscard]] constexpr std::uint32_t
atomic(unsigned size, bool acquire, bool release, unsigned operation,
       unsigned base, unsigned source, unsigned destination) noexcept {
  const bool swap = operation == 8U;
  return 0x3820'0000U | ((size & 3U) << 30U) |
         (static_cast<unsigned>(acquire) << 23U) |
         (static_cast<unsigned>(release) << 22U) |
         ((source & 31U) << 16U) |
         (static_cast<unsigned>(swap) << 15U) |
         ((swap ? 0U : operation & 7U) << 12U) |
         ((base & 31U) << 5U) | (destination & 31U);
}

[[nodiscard]] constexpr std::uint32_t
compare_swap(unsigned size, bool acquire, bool release, unsigned base,
             unsigned compare, unsigned replacement) noexcept {
  return 0x08a0'0000U | ((size & 3U) << 30U) |
         (static_cast<unsigned>(acquire) << 22U) |
         ((compare & 31U) << 16U) |
         (static_cast<unsigned>(release) << 15U) |
         (31U << 10U) | ((base & 31U) << 5U) |
         (replacement & 31U);
}

/* STLR, LDAR and LDAPR have no offset; the unscaled forms carry a signed nine
 * bits, 0 STLUR, 1 LDAPUR, 2 and 3 the sign-extending LDAPUR. */
[[nodiscard]] constexpr std::uint32_t
ordered(std::uint32_t form, unsigned size, unsigned base,
        unsigned transfer) noexcept {
  return form | ((size & 3U) << 30U) | ((base & 31U) << 5U) |
         (transfer & 31U);
}

constexpr std::uint32_t stlr_form = 0x089f'fc00U;
constexpr std::uint32_t ldar_form = 0x08df'fc00U;
constexpr std::uint32_t ldapr_form = 0x38bf'c000U;

[[nodiscard]] constexpr std::uint32_t
ordered_unscaled(unsigned operation, unsigned size, int offset,
                 unsigned base, unsigned transfer) noexcept {
  return 0x1900'0000U | (operation << 22U) |
         (static_cast<std::uint32_t>(offset & 0x1ff) << 12U) |
         ordered(0U, size, base, transfer);
}

} // namespace arm64_ordered_encoding_test
