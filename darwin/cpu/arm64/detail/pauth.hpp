// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

/* The task's saved key immediately precedes its deferred FP vectors. */
#define UML_ARM64_PACGA_KEY_BEFORE_VECTORS 16
#define UML_ARM64_PAC_ADDRESS_BITS 47
#define UML_ARM64_PAC_RANGE_BIT 55
#define UML_ARM64_PACGA_MULTIPLIER 0x9e3779b97f4a7c15

#ifndef __ASSEMBLER__
#include "cpu/arm64/detail/instruction_primitives.hpp"

namespace uml::cpu::arm64::detail {

inline constexpr std::uint32_t xpaclri = 0xd503'20ffU;
inline constexpr unsigned pac_address_bits = UML_ARM64_PAC_ADDRESS_BITS;
inline constexpr unsigned pac_range_bit = UML_ARM64_PAC_RANGE_BIT;
#ifdef DARWIN_UML_GUEST_ADDRESS_LIMIT
static_assert((std::uint64_t{1} << pac_address_bits) == DARWIN_UML_GUEST_ADDRESS_LIMIT);
#endif

/* Address keys are always disabled. Match the Z and explicit-modifier
 * encodings separately so reserved Z encodings still fault. */
[[nodiscard]] constexpr std::uint32_t plain_pauth_branch(std::uint32_t word)
{
	if ((word & 0xffdf'f81fU) == 0xd61f'081fU ||
	    (word & 0xffdf'f800U) == 0xd71f'0800U)
		return 0xd61f'0000U | (word & 0x0020'03e0U);
	if ((word & 0xffff'fbffU) == 0xd65f'0bffU)
		return 0xd65f'03c0U;
	return word;
}

[[nodiscard]] constexpr bool disabled_pauth_data(std::uint32_t word)
{
	return (word & 0xffff'e000U) == 0xdac1'0000U ||
	       (word & 0xffff'e3e0U) == 0xdac1'23e0U;
}

[[nodiscard]] constexpr bool is_xpac(std::uint32_t word)
{
	return (word & 0xffff'fbe0U) == 0xdac1'43e0U;
}

[[nodiscard]] constexpr bool is_pacga(std::uint32_t word)
{
	return (word & 0xffe0'fc00U) == 0x9ac0'3000U;
}

[[nodiscard]] constexpr bool is_pauth_load(std::uint32_t word)
{
	return (word & 0xff20'0400U) == 0xf820'0400U;
}

[[nodiscard]] constexpr std::int64_t pauth_load_offset(std::uint32_t word)
{
	return sign_extend(((word >> 13) & 0x200U) |
			   ((word >> 12) & 0x1ffU), 10) * 8;
}

} // namespace uml::cpu::arm64::detail

#endif
