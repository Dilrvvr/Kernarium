// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * The executable words v2 emits for each guest instruction of a body of
 * code, the figure kill criterion 1 of the design holds to 7.0 words per
 * guest instruction on its reference sample. The units are cut as the
 * dispatcher cuts them in a linear sweep: from the first word, each unit as
 * long as unit_length() says, a word v2 does not lower skipped.
 *
 *   uml_arm64_jit_v2_density_tests --sample FILE [--tbi]
 *
 * prints the figure for a raw file of little-endian A64 words (by path
 * only: the sample is not tracked). Without arguments it checks the
 * accounting on synthetic code, which is what the registered row runs.
 */
#include "cpu/arm64/jit/v2/v2_compiler.hpp"
#include "cpu/arm64/jit/v2/v2_patch_table.hpp"
#include "require.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <span>
#include <string>
#include <vector>

namespace {

namespace v2 = uml::cpu::arm64::jit::v2;

using uml::testing::require;

constexpr std::uint64_t sweep_pc = 0x4000'0000U;

struct Density final {
	/* Units made, and the guest instructions and words they hold. */
	std::uint64_t units{};
	std::uint64_t guest{};
	std::uint64_t words{};
	/* The words of the units placed as the arena places them (16 bytes). */
	std::uint64_t placed_bytes{};
	/* Memory accesses' cold stubs. */
	std::uint64_t sites{};
	/* The exits that link (a nop that the dispatcher patches to a branch). */
	std::uint64_t link_sites{};
	/* Words that no unit holds: v2 does not lower them, or its lowering
	 * refused the unit. */
	std::uint64_t unlowered{};
	std::uint64_t refused_units{};
	std::uint64_t refused_guest{};
	/* The units that hold more than one basic block (a conditional branch
	 * before their last word). */
	std::uint64_t superblocks{};
	std::uint64_t widest{};
};

[[nodiscard]] Density measure(std::span<const std::uint32_t> text, bool tbi)
{
	Density density;
	v2::UnitBuilder unit;
	for (std::size_t index = 0; index < text.size();) {
		const auto rest = text.subspan(index);
		const auto length = v2::unit_length(rest);
		if (length == 0) {
			++density.unlowered;
			++index;
			continue;
		}
		unit.reset(sweep_pc + 4U * index, length, tbi);
		v2::lower_unit(unit, rest.first(length));
		if (!unit.ok()) {
			++density.refused_units;
			density.refused_guest += length;
			index += length;
			continue;
		}
		++density.units;
		density.guest += length;
		density.words += unit.words().size();
		density.placed_bytes += (unit.words().size_bytes() + 15U) & ~std::size_t{15};
		density.sites += unit.sites().size();
		for (const auto word : unit.words())
			density.link_sites += word == v2::site_nop;
		density.widest = std::max<std::uint64_t>(density.widest, length);
		for (std::size_t word = 0; word + 1 < length; ++word)
			if (v2::is_conditional_branch(rest[word])) {
				++density.superblocks;
				break;
			}
		index += length;
	}
	return density;
}

void report(const char *label, const Density &density, std::size_t total)
{
	const auto per = [&](std::uint64_t value) {
		return density.guest == 0 ? 0.0
					  : static_cast<double>(value) / density.guest;
	};
	std::printf("%s: %zu guest words; units %llu (%.2f g/u, widest %llu, "
		    "superblocks %llu), lowered %llu (%.1f %%), unlowered %llu, "
		    "refused units %llu (%llu guest)\n"
		    "%s: words/guest %.3f, placed bytes/guest %.2f, sites/guest %.3f\n"
		    "%s: placed bytes/unit %.1f, memory sites/unit %.2f, "
		    "link sites/unit %.2f\n",
		    label, total, static_cast<unsigned long long>(density.units),
		    density.units == 0
			    ? 0.0
			    : static_cast<double>(density.guest) / density.units,
		    static_cast<unsigned long long>(density.widest),
		    static_cast<unsigned long long>(density.superblocks),
		    static_cast<unsigned long long>(density.guest),
		    100.0 * static_cast<double>(density.guest) /
			    static_cast<double>(total),
		    static_cast<unsigned long long>(density.unlowered),
		    static_cast<unsigned long long>(density.refused_units),
		    static_cast<unsigned long long>(density.refused_guest), label,
		    per(density.words), per(density.placed_bytes), per(density.sites),
		    label,
		    density.units == 0 ? 0.0
				       : static_cast<double>(density.placed_bytes) /
						 density.units,
		    density.units == 0 ? 0.0
				       : static_cast<double>(density.sites) / density.units,
		    density.units == 0
			    ? 0.0
			    : static_cast<double>(density.link_sites) / density.units);
}

int sample(const std::string &path, bool tbi)
{
	std::ifstream file{path, std::ios::binary};
	if (!file) {
		std::fprintf(stderr, "cannot read %s\n", path.c_str());
		return 2;
	}
	const std::vector<char> bytes{std::istreambuf_iterator<char>{file},
				      std::istreambuf_iterator<char>{}};
	std::vector<std::uint32_t> text(bytes.size() / sizeof(std::uint32_t));
	std::memcpy(text.data(), bytes.data(), text.size() * sizeof(std::uint32_t));
	report(tbi ? "tbi" : "no-tbi", measure(text, tbi), text.size());
	return 0;
}

/* The accounting on code whose answer is known without a figure to pin: the
 * words of units, lowered or not, are the words that were swept. */
void the_sweep_accounts_for_every_word()
{
	constexpr std::uint32_t add = 0x9100'0400U;  /* add x0, x0, #1 */
	constexpr std::uint32_t ret = 0xd65f'03c0U;  /* ret */
	constexpr std::uint32_t svc = 0xd400'0001U;  /* svc #0, not lowered */
	std::vector<std::uint32_t> text;
	for (unsigned block = 0; block < 5; ++block) {
		for (unsigned index = 0; index < 3 + block; ++index)
			text.push_back(add);
		text.push_back(ret);
		text.push_back(svc);
	}
	const auto density = measure(text, false);
	require(density.refused_units == 0, "a unit of adds was refused");
	require(density.guest + density.unlowered == text.size(),
		"a word is neither in a unit nor skipped");
	require(density.unlowered == 5, "the SVCs are the words v2 leaves");
	require(density.units == 5 && density.widest == 8,
		"a unit is the adds and the RET that ends it");
	require(density.words > density.guest && density.placed_bytes % 16 == 0,
		"every guest instruction takes at least a word");
	require(density.sites == 0 && density.superblocks == 0,
		"adds hold no memory access and no branch before the RET");
}

} // namespace

int main(int argc, char **argv)
{
	std::string path;
	bool tbi = false;
	for (int index = 1; index < argc; ++index) {
		if (std::strcmp(argv[index], "--sample") == 0 && index + 1 < argc)
			path = argv[++index];
		else if (std::strcmp(argv[index], "--tbi") == 0)
			tbi = true;
		else
			return 2;
	}
	if (!path.empty())
		return sample(path, tbi);
	the_sweep_accounts_for_every_word();
	std::puts("jit v2 density tests passed");
	return 0;
}
