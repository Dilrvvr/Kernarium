// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstdint>

namespace uml::cpu::x86_64 {

/* x86 guests see a counter running at least at 1 GHz. Multiplication by
 * a power of two preserves the hardware counter's ordering and wrap. */
[[nodiscard]] constexpr unsigned timestamp_shift_for(std::uint64_t frequency) noexcept
{
	unsigned shift{};
	if (frequency != 0)
		for (; frequency < 1'000'000'000; frequency <<= 1)
			++shift;
	return shift;
}

[[nodiscard]] unsigned timestamp_shift() noexcept;

} // namespace uml::cpu::x86_64
