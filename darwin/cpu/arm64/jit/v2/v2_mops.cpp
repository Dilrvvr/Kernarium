// SPDX-License-Identifier: GPL-2.0-or-later
#include "cpu/arm64/jit/v2/v2_mops.hpp"

#include "cpu/arm64/detail/memory_copy_set.hpp"

namespace uml::cpu::arm64::jit::v2 {

bool decode_mops_stage(std::uint32_t word, MopsStage &stage) noexcept
{
	const auto mops = detail::decode_mops(word);
	if (!mops.recognized || !mops.valid)
		return false;
	stage = mops.stage == 0U   ? MopsStage::prologue
		: mops.stage == 1U ? MopsStage::main
				   : MopsStage::epilogue;
	return true;
}

std::size_t mops_sequence_length(std::span<const std::uint32_t> words) noexcept
{
	if (words.size() < 3U)
		return 1;
	const auto mops = detail::decode_mops(words[0]);
	if (!mops.recognized || !mops.valid || mops.stage != 0U)
		return 1;
	if (words[1] != detail::mops_stage_word(words[0], mops.family, 1U) ||
	    words[2] != detail::mops_stage_word(words[0], mops.family, 2U))
		return 1;
	return 3;
}

void lower_mops(UnitBuilder &unit, std::uint32_t first, std::uint32_t index,
		std::size_t length, bool streaming) noexcept
{
	if (length != 1U && length != 3U) {
		unit.fail();
		return;
	}
	if (length == 3U && !unit.unlinked() && !streaming) {
		unit.mops_exit(first, index);
	} else {
		const auto leave = unit.emit_forward(encode::branch, FixupKind::branch26);
		const SiteRecord site{
			.instruction = first,
			.index = static_cast<std::uint8_t>(index),
			.helper = length == 3U ? Helper::mops_sequence : Helper::mops,
			.terminal_only = true,
		};
		unit.add_site(static_cast<std::uint16_t>(leave), no_word, site);
	}
	/* The fused sequence marks its epilogue as a unit store. A standalone
	 * epilogue publishes through its helper. */
	if (length == 3U)
		unit.note_store(index + 2U);
}

} // namespace uml::cpu::arm64::jit::v2
