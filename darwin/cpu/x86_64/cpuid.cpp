/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "cpu/x86_64/cpuid.hpp"

#include "cpu/guest_identity.hpp"
#include "cpu/x86_64/cpuid_features.hpp"
#include "cpu/x86_64/cpuid_layout.h"

#include <array>
#include <cstddef>

#if defined(UML_X86_CPUID_TEST_PROFILE) && !defined(UML_X86_CPUID_TEST_OBJECT)
#error UML_X86_CPUID_TEST_PROFILE is restricted to the unit test CPUID object
#endif

namespace uml::cpu::x86_64 {
namespace {

struct CpuidLeaf final {
	std::uint32_t leaf;
	std::uint32_t subleaf;
	CpuidResult words;

	[[nodiscard]] constexpr bool matches(std::uint32_t query_leaf,
		std::uint32_t query_subleaf) const noexcept
	{
		return leaf == query_leaf &&
			(subleaf == UML_X86_CPUID_ANY_SUBLEAF || subleaf == query_subleaf);
	}
};

static_assert(sizeof(CpuidLeaf) == UML_X86_CPUID_LEAF_SIZE);
static_assert(offsetof(CpuidLeaf, words) == UML_X86_CPUID_WORDS_OFFSET);
static_assert(offsetof(CpuidLeaf, leaf) == 0 && offsetof(CpuidLeaf, subleaf) == 4);
static_assert(offsetof(CpuidResult, eax) == 0 && offsetof(CpuidResult, ebx) == 4 &&
	offsetof(CpuidResult, ecx) == 8 && offsetof(CpuidResult, edx) == 12);

constexpr std::uint32_t any = UML_X86_CPUID_ANY_SUBLEAF;

[[nodiscard]] consteval std::uint32_t brand_word(std::size_t offset)
{
	std::uint32_t word = 0;
	for (unsigned byte = 0; byte < 4 && offset + byte < guest_cpu_model_name.size();
	     ++byte) {
		word |= static_cast<std::uint32_t>(
			static_cast<unsigned char>(guest_cpu_model_name[offset + byte]))
			<< (8U * byte);
	}
	return word;
}

[[nodiscard]] consteval CpuidResult brand_leaf(std::size_t offset)
{
	return {brand_word(offset), brand_word(offset + 4),
		brand_word(offset + 8), brand_word(offset + 12)};
}

[[nodiscard]] consteval auto make_leaves()
{
	// Every advertised instruction feature is covered by the corpus.
	std::array leaves{
		// GenuineIntel, followed by family 6, model 0x3c, stepping 3.
		CpuidLeaf{0, any, {13, 0x756e'6547, 0x6c65'746e, 0x4965'6e69}},
		/* x87, TSC, CX8, CMOV, CLFLUSH, MMX, FXSR, SSE, SSE2, SSE3,
		 * SSSE3, SSE4.1, SSE4.2, PCLMULQDQ, FMA, CX16, MOVBE, POPCNT, AES, XSAVE/OSXSAVE,
		 * AVX, F16C and RDRAND. */
		CpuidLeaf{1, any, {0x0003'06c3, 0x0000'0800, 0x7ed8'3203, 0x0788'8111}},
		/* FSGSBASE, BMI1/2, AVX2, ERMS, RDSEED, ADX, CLFLUSHOPT, CLWB,
		 * SHA, PREFETCHWT1, RDPID and FSRM. Page-bounded
		 * REP MOVSB beats the resolver's vector copies, even at short sizes. */
		CpuidLeaf{7, 0, {1, 0x218c'0329, 0x0040'0000, 0x0000'0010}},
		// AVX-VNNI, the VEX byte and word dot products.
		CpuidLeaf{7, 1, {0x10, 0, 0, 0}},
		// XCR0 is x87+SSE+AVX. YMM_Hi128 occupies 256 bytes at offset 576.
		CpuidLeaf{13, 0, {7, 832, 832, 0}},
		// XSAVEOPT.
		CpuidLeaf{13, 1, {}},
		CpuidLeaf{13, 2, {256, 576, 0, 0}},
		CpuidLeaf{0x8000'0000U, any, {0x8000'0008U, 0, 0, 0}},
		// LAHF_LM, LZCNT, PREFETCHW, SYSCALL, NX and long mode.
		CpuidLeaf{0x8000'0001U, any, {0, 0, 0x20, 0x2010'0800}},
		CpuidLeaf{0x8000'0002U, any, brand_leaf(0)},
		CpuidLeaf{0x8000'0003U, any, brand_leaf(16)},
		CpuidLeaf{0x8000'0004U, any, brand_leaf(32)},
		CpuidLeaf{0x8000'0008U, any, {}},
		CpuidLeaf{UML_X86_CPUID_END, 0, {}},
	};

#ifdef UML_X86_CPUID_TEST_PROFILE
	constexpr std::string_view names = UML_X86_CPUID_TEST_PROFILE;
	constexpr auto profile = cpuid_profile(names);
	static_assert(profile.valid, "unknown, empty or repeated x86 CPUID test feature");
#else
	constexpr std::string_view names{};
	constexpr CpuidProfile profile{};
#endif

	for (std::size_t index = 0; index < proposed_cpuid_feature_count; ++index) {
		const auto &feature = proposed_cpuid_features[index];
		bool found = false;
		for (auto &entry : leaves) {
			if (!entry.matches(feature.leaf, feature.subleaf))
				continue;
			auto &word = entry.words.*feature.word;
			if ((word & feature.mask) != 0)
				throw "duplicate or already advertised CPUID feature";
			if (names.empty() ? feature.default_enabled : profile.contains(index))
				word |= feature.mask;
			found = true;
			break;
		}
		if (!found)
			throw "CPUID feature has no matching leaf";
	}
	return leaves;
}

constexpr auto cpuid_leaves = make_leaves();

} // namespace

const void *cpuid_table() noexcept
{
	return cpuid_leaves.data();
}

CpuidResult cpuid(std::uint32_t leaf, std::uint32_t subleaf) noexcept
{
	for (const auto &entry : cpuid_leaves) {
		if (entry.leaf == UML_X86_CPUID_END)
			break;
		if (entry.matches(leaf, subleaf))
			return entry.words;
	}
	return {};
}

} // namespace uml::cpu::x86_64
