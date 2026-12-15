/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#include "cpu/x86_64/cpuid.hpp"
#include "cpu/x86_64/cpu_state.hpp"

#include <cstdint>
#include <initializer_list>
#include <string_view>

namespace uml::test::x86_64_cpuid {

using cpu::x86_64::CpuidResult;

/* The guest's default CPUID. Keep this independent of the production
 * table and brand string. */
[[nodiscard]] constexpr CpuidResult baseline(std::uint32_t leaf,
	std::uint32_t subleaf) noexcept
{
	switch (leaf) {
	case 0: return {13, 0x756e6547, 0x6c65746e, 0x49656e69};
	case 1: return {0x000306c3, 0x00000800, 0x7ed83203, 0x07888111};
	case 7:
		if (subleaf == 0)
			return {1, 0x218c0329, 0x00400001, 0x00000010};
		if (subleaf == 1)
			return {0x10, 0, 0, 0};
		return {};
	case 13:
		if (subleaf == 0)
			return {7, 832, 832, 0};
		if (subleaf == 1)
			return {1, 0, 0, 0};
		if (subleaf == 2)
			return {256, 576, 0, 0};
		return {};
	case 0x80000000U: return {0x80000008U, 0, 0, 0};
	case 0x80000001U: return {0, 0, 0x121, 0x20100800};
	case 0x80000002U: return {0x6e72654b, 0x75697261, 0x6956206d, 0x61757472};
	case 0x80000003U: return {0x5043206c, 0x55, 0, 0};
	default: return {};
	}
}

#ifdef UML_X86_CPUID_EXPECTED_PROFILE
inline constexpr std::string_view profile = UML_X86_CPUID_EXPECTED_PROFILE;
#else
inline constexpr std::string_view profile{};
#endif

[[nodiscard]] constexpr bool selected(std::string_view name) noexcept
{
	auto names = profile;
	while (!names.empty()) {
		const auto comma = names.find(',');
		if (names.substr(0, comma) == name)
			return true;
		if (comma == std::string_view::npos)
			break;
		names.remove_prefix(comma + 1);
	}
	return false;
}

[[nodiscard]] constexpr CpuidResult expected(std::uint32_t leaf,
	std::uint32_t subleaf) noexcept
{
	auto result = baseline(leaf, subleaf);
	if (profile.empty())
		return result;
	// Independent coordinates for every single-feature selection.
	if (leaf == 7 && subleaf == 0) {
		result.ecx &= ~0x1U;
		result.ecx |= selected("vaes") ? 0x200 : 0;
		result.ecx |= selected("vpclmulqdq") ? 0x400 : 0;
		result.ecx |= selected("prefetchwt1") ? 0x1 : 0;
		result.edx |= selected("serialize") ? 0x4000 : 0;
	}
	if (leaf == 7 && subleaf == 1)
		result.edx |= selected("avx_ne_convert") ? 0x20 : 0;
	if (leaf == 13 && subleaf == 1)
		result.eax = selected("xsaveopt") ? 0x1 : 0;
	if (leaf == 0x80000001U) {
		result.ecx &= ~0x101U;
		result.ecx |= selected("lahf_lm") ? 0x1 : 0;
		result.ecx |= selected("prefetchw") ? 0x100 : 0;
		result.ecx |= selected("sse4a") ? 0x40 : 0;
		result.edx |= selected("rdtscp") ? 0x08000000 : 0;
	}
	if (leaf == 0x80000008U)
		result.ebx |= selected("clzero") ? 0x1 : 0;
	return result;
}

using cpu::x86_64::CpuState;
using cpu::x86_64::Register;

inline constexpr std::uint64_t input_flags[] = {0x202, 0xed7};

inline void seed(CpuState &state, std::uint32_t leaf,
	std::uint32_t subleaf, std::uint64_t flags)
{
	state.gpr(Register::rax) = 0xbaadf00d00000000ULL | leaf;
	state.gpr(Register::rbx) = 0x12345678abcdef01ULL;
	state.gpr(Register::rcx) = 0xcafefeed00000000ULL | subleaf;
	state.gpr(Register::rdx) = 0x23456789abcdef02ULL;
	state.rflags = flags;
}

[[nodiscard]] inline bool matches(const CpuState &state, CpuidResult words,
	std::uint64_t flags)
{
	return state.gpr(Register::rax) == words.eax &&
		state.gpr(Register::rbx) == words.ebx &&
		state.gpr(Register::rcx) == words.ecx &&
		state.gpr(Register::rdx) == words.edx && state.rflags == flags;
}

template<class Check>
void for_each_query(Check check)
{
	for (std::uint32_t leaf = 0; leaf <= 0x1f; ++leaf)
		check(leaf, 0);
	for (std::uint32_t leaf = 0x80000000U; leaf <= 0x80000020U; ++leaf)
		check(leaf, 0);
	for (const std::uint32_t leaf : {0x40000000U, 0x40000001U, 0x4fffffffU,
	     0x800000ffU, 0x8000ffffU, 0xfffffffeU, 0xffffffffU})
		check(leaf, 0);

	for (const std::uint32_t subleaf : {1U, 2U, 3U, 0xffffffffU}) {
		check(7, subleaf);
		check(13, subleaf);
	}
	for (std::uint32_t leaf = 0x80000002U; leaf <= 0x80000004U; ++leaf) {
		check(leaf, 1);
		check(leaf, 0xffffffffU);
	}
	for (const std::uint32_t leaf :
	     {0U, 1U, 0x80000001U, 0x80000008U, 0xffffffffU})
		check(leaf, 0xffffffffU);
}

} // namespace uml::test::x86_64_cpuid
