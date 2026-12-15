/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#include "cpu/x86_64/cpuid.hpp"

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace uml::cpu::x86_64 {

struct CpuidFeature final {
	std::string_view name;
	std::uint32_t leaf;
	std::uint32_t subleaf;
	std::uint32_t CpuidResult::*word;
	std::uint32_t mask;
	bool default_enabled{};
};

/* Test profiles can select these bits individually. Production enables only
 * the instruction features qualified on both engines. */
// clang-format off
inline constexpr CpuidFeature proposed_cpuid_features[] = {
	{"vaes",          7, 0, &CpuidResult::ecx, 1U << 9},
	{"vpclmulqdq",    7, 0, &CpuidResult::ecx, 1U << 10},
	{"lahf_lm",       0x8000'0001U, 0, &CpuidResult::ecx, 1U << 0, true},
	{"xsaveopt",      13, 1, &CpuidResult::eax, 1U << 0, true},
	{"rdtscp",        0x8000'0001U, 0, &CpuidResult::edx, 1U << 27},
	{"prefetchw",     0x8000'0001U, 0, &CpuidResult::ecx, 1U << 8, true},
	{"prefetchwt1",   7, 0, &CpuidResult::ecx, 1U << 0, true},
	{"serialize",    7, 0, &CpuidResult::edx, 1U << 14},
	{"avx_ne_convert", 7, 1, &CpuidResult::edx, 1U << 5},
	{"clzero",        0x8000'0008U, 0, &CpuidResult::ebx, 1U << 0},
	{"sse4a",         0x8000'0001U, 0, &CpuidResult::ecx, 1U << 6},
};
// clang-format on

inline constexpr std::size_t proposed_cpuid_feature_count =
	sizeof(proposed_cpuid_features) / sizeof(CpuidFeature);
static_assert(proposed_cpuid_feature_count < 32);

struct CpuidProfile final {
	std::uint32_t enabled{};
	bool valid{true};

	[[nodiscard]] constexpr bool contains(std::size_t index) const noexcept
	{
		return (enabled & (1U << index)) != 0;
	}
};

/* Profile strings are build inputs. Unknown, empty and repeated tokens are
 * errors. An empty string selects the production profile. */
[[nodiscard]] consteval CpuidProfile cpuid_profile(std::string_view names)
{
	CpuidProfile profile{};
	if (names.empty())
		return profile;

	for (;;) {
		const auto separator = names.find(',');
		const auto name = names.substr(0, separator);
		std::size_t index = 0;
		while (index < proposed_cpuid_feature_count &&
		       proposed_cpuid_features[index].name != name)
			++index;
		if (index == proposed_cpuid_feature_count || profile.contains(index))
			return {.valid = false};

		profile.enabled |= 1U << index;
		if (separator == std::string_view::npos)
			return profile;
		names.remove_prefix(separator + 1);
	}
}

} // namespace uml::cpu::x86_64
