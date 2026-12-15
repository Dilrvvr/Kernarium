// SPDX-License-Identifier: GPL-2.0-or-later
#include "arm64_base_control_test_support.hpp"

#include "cpu/arm64/gadgets/program.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <set>

namespace uml::emulator::tests::base_control {
namespace {

namespace gadgets = arm64::gadgets;

void production_specialization()
{
	constexpr auto base = engine_test_code_base;
	constexpr std::int64_t displacement = 0x100;
	const auto target = base + displacement;
	std::set<std::uintptr_t> entries;
	for (unsigned condition = 0; condition < 16; ++condition) {
		const auto instruction = encode_conditional_branch(
			false, condition, displacement);
		const auto built =
			gadgets::Builder{}.build(base, std::array{instruction});
		require(built.complete && built.program.words().size() == 3U,
			"B.cond retained unexpected runtime operands");
		require(built.program.words()[1] == target &&
				built.program.words()[2] == base + 4,
			"B.cond targets were not resolved during translation");
		entries.insert(built.program.words()[0]);

		/* BC.cond (FEAT_HBC) is B.cond with its consistent-branch hint
		 * set, which has no architectural effect: the same program. */
		const auto consistent = gadgets::Builder{}.build(
			base, std::array{instruction | 0x10U});
		require(consistent.complete &&
				consistent.program.words().size() == 3U &&
				std::equal(built.program.words().begin(),
					   built.program.words().end(),
					   consistent.program.words().begin()),
			"BC.cond did not build the program of B.cond");
	}
	require(entries.size() == 15U,
		"B.cond did not select 14 conditions plus the always form");
}

/* The compare-and-branch fusions take BC.cond as they take B.cond: one entry
 * for the pair, the same program words, and the same exceptions - SP as the
 * compared register, and the always conditions, which have no fused entry -
 * stay two entries. */
void fused_compare_specialization()
{
	constexpr auto base = engine_test_code_base;
	constexpr std::int64_t displacement = 0x100;
	constexpr std::uint32_t cmp_x3_immediate = 0xf100'147fU; // cmp x3, #5
	constexpr std::uint32_t cmp_x3_x4 = 0xeb04'007fU;
	constexpr std::uint32_t cmp_sp_immediate = 0xf100'17ffU; // cmp sp, #5
	struct Compare {
		std::uint32_t word;
		bool fusible;
	};
	for (const auto compare : {Compare{cmp_x3_immediate, true},
				   Compare{cmp_x3_x4, true},
				   Compare{cmp_sp_immediate, false}}) {
		const auto alone =
			gadgets::Builder{}.build(base, std::array{compare.word});
		require(alone.complete && !alone.program.words().empty(),
			"a compare did not build alone");
		for (unsigned condition = 0; condition < 16; ++condition) {
			const auto plain = gadgets::Builder{}.build(
				base, std::array{compare.word,
						 encode_conditional_branch(
							 false, condition,
							 displacement)});
			const auto consistent = gadgets::Builder{}.build(
				base, std::array{compare.word,
						 encode_conditional_branch(
							 true, condition,
							 displacement)});
			require(plain.complete && consistent.complete &&
					plain.program.instruction_count() ==
						consistent.program
							.instruction_count() &&
					std::equal(plain.program.words().begin(),
						   plain.program.words().end(),
						   consistent.program.words()
							   .begin(),
						   consistent.program.words()
							   .end()),
				"CMP and BC.cond did not build the program of "
				"CMP and B.cond");
			const bool fused = compare.fusible && condition < 14U;
			require((plain.program.words()[0] !=
				 alone.program.words()[0]) == fused,
				"the fused entry's presence changed with the "
				"consistent-branch hint");
		}
	}
}

} // namespace
} // namespace uml::emulator::tests::base_control

int main()
{
	uml::emulator::tests::base_control::production_specialization();
	uml::emulator::tests::base_control::fused_compare_specialization();
	return 0;
}
