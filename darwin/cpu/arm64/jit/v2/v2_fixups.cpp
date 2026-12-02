// SPDX-License-Identifier: GPL-2.0-or-later
#include "cpu/arm64/jit/v2/v2_fixups.hpp"

namespace uml::cpu::arm64::jit::v2 {

namespace {

struct Field final {
	/* The bytes a displacement may reach below and above the word. */
	std::int64_t lowest;
	std::int64_t highest;
	bool words;
};

[[nodiscard]] constexpr Field field(FixupKind kind) noexcept
{
	switch (kind) {
	case FixupKind::branch26:
		return {-(std::int64_t{1} << 27), (std::int64_t{1} << 27) - 4, true};
	case FixupKind::condition19:
		return {-(std::int64_t{1} << 20), (std::int64_t{1} << 20) - 4, true};
	case FixupKind::test14:
		return {-(std::int64_t{1} << 15), (std::int64_t{1} << 15) - 4, true};
	case FixupKind::address21:
		return {-(std::int64_t{1} << 20), (std::int64_t{1} << 20) - 1, false};
	}
	return {0, -1, true};
}

/* `word` with its displacement field replaced by `displacement`. */
[[nodiscard]] constexpr std::uint32_t patched(
	FixupKind kind, std::uint32_t word, std::int64_t displacement) noexcept
{
	const auto units = static_cast<std::uint64_t>(displacement);
	switch (kind) {
	case FixupKind::branch26:
		return (word & ~0x03ff'ffffU) |
			static_cast<std::uint32_t>((units >> 2U) & 0x03ff'ffffU);
	case FixupKind::condition19:
		return (word & ~(0x7'ffffU << 5U)) |
			static_cast<std::uint32_t>(((units >> 2U) & 0x7'ffffU) << 5U);
	case FixupKind::test14:
		return (word & ~(0x3fffU << 5U)) |
			static_cast<std::uint32_t>(((units >> 2U) & 0x3fffU) << 5U);
	case FixupKind::address21:
		return (word & ~((3U << 29U) | (0x7'ffffU << 5U))) |
			static_cast<std::uint32_t>((units & 3U) << 29U) |
			static_cast<std::uint32_t>(((units >> 2U) & 0x7'ffffU) << 5U);
	}
	return word;
}

} // namespace

bool fixup_reaches(FixupKind kind, std::int64_t displacement) noexcept
{
	const auto reach = field(kind);
	return displacement >= reach.lowest && displacement <= reach.highest &&
		(!reach.words || (displacement & 3) == 0);
}

bool FixupTable::add(Fixup fixup) noexcept
{
	if (count_ == fixups_.size())
		return false;
	fixups_[count_++] = fixup;
	return true;
}

bool FixupTable::resolve(std::span<std::uint32_t> words, std::uint64_t code,
			 std::uint64_t thunk) const noexcept
{
	const auto displacement = [&](const Fixup &fixup, std::int64_t &out) {
		if (fixup.word >= words.size() ||
		    (!fixup.external && fixup.target >= words.size()))
			return false;
		const std::uint64_t site = code + std::uint64_t{fixup.word} * 4U;
		const std::uint64_t target = fixup.external
			? thunk + fixup.target
			: code + std::uint64_t{fixup.target} * 4U;
		out = static_cast<std::int64_t>(target - site);
		return fixup_reaches(fixup.kind, out);
	};
	for (std::size_t index = 0; index < count_; ++index) {
		std::int64_t ignored = 0;
		if (!displacement(fixups_[index], ignored))
			return false;
	}
	for (std::size_t index = 0; index < count_; ++index) {
		const auto &fixup = fixups_[index];
		std::int64_t value = 0;
		(void)displacement(fixup, value);
		words[fixup.word] = patched(fixup.kind, words[fixup.word], value);
	}
	return true;
}

} // namespace uml::cpu::arm64::jit::v2
