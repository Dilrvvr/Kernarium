// SPDX-License-Identifier: GPL-2.0-or-later
#include "cpu/x86_64/timestamp.hpp"

namespace uml::cpu::x86_64 {

unsigned timestamp_shift() noexcept
{
	static const unsigned shift = [] {
		std::uint64_t frequency{};
		asm volatile("mrs %0, cntfrq_el0" : "=r"(frequency));
		return timestamp_shift_for(frequency);
	}();
	return shift;
}

} // namespace uml::cpu::x86_64
