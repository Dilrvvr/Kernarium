// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "require.hpp"

#include <algorithm>
#include <cstdint>
#include <span>

extern "C" {
void uml_arm64_gadget_sysreg_cntfrq_read();
void uml_arm64_gadget_sysreg_cntvct_read();
void uml_arm64_gadget_sysreg_fpsr_read();
}

namespace arm64_counter_gadget_test {

using uml::testing::require;

[[nodiscard]] constexpr bool is_counter_read(
	std::uint32_t word, std::uint32_t system) noexcept
{
	return (word & 0xffff'ffe0U) == system;
}

[[nodiscard]] constexpr bool is_call(std::uint32_t word) noexcept
{
	return (word & 0xfc00'0000U) == 0x9400'0000U ||
	       (word & 0xffff'fc1fU) == 0xd63f'0000U;
}

inline void require_direct_counter_gadget(void (*first)(), void (*next)(),
					  std::uint32_t opcode)
{
	const auto begin = reinterpret_cast<std::uintptr_t>(first);
	const auto end = reinterpret_cast<std::uintptr_t>(next);
	require(end > begin, "counter gadget link order changed");
	require((end - begin) % sizeof(std::uint32_t) == 0,
		"counter gadget is not word aligned");
	require(end - begin <= 128U, "counter gadget unexpectedly expanded");
	const std::span<const std::uint32_t> words{
		reinterpret_cast<const std::uint32_t *>(begin),
		(end - begin) / sizeof(std::uint32_t),
	};
	require(std::ranges::count_if(words, [opcode](std::uint32_t word) {
			return is_counter_read(word, opcode);
		}) == 1, "counter gadget must contain exactly one native MRS");
	require(std::ranges::none_of(words, is_call),
		"counter gadget must not call a helper");
}

inline void gadget_counter_reads_are_direct()
{
	require_direct_counter_gadget(uml_arm64_gadget_sysreg_cntfrq_read,
				      uml_arm64_gadget_sysreg_cntvct_read, 0xd53b'e000U);
	require_direct_counter_gadget(uml_arm64_gadget_sysreg_cntvct_read,
				      uml_arm64_gadget_sysreg_fpsr_read, 0xd53b'e040U);
}

} // namespace arm64_counter_gadget_test
