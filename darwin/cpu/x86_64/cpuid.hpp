/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#include <cstdint>

namespace uml::cpu::x86_64 {

struct CpuidResult final {
	std::uint32_t eax;
	std::uint32_t ebx;
	std::uint32_t ecx;
	std::uint32_t edx;

	bool operator==(const CpuidResult &) const = default;
};

/* Both engines read one immutable CPUID table. The x86 kernel mirrors the
 * production capability words for /proc/cpuinfo. */
[[nodiscard]] CpuidResult cpuid(std::uint32_t leaf, std::uint32_t subleaf) noexcept;

/* A CPUID stream operand points to this table for the life of the image.
 * Its entries use the layout in cpuid_layout.h. */
[[nodiscard]] const void *cpuid_table() noexcept;

} // namespace uml::cpu::x86_64
