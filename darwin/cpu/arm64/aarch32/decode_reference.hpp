// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "cpu/arm64/aarch32/decode.hpp"

#include <cstdint>

namespace uml::cpu::arm64::aarch32 {

/* decode_thumb() of a 16-bit instruction (halfword below 0xE800) with its row
 * found by the T16 tree alone, never by kT16Rows: what decode_thumb() must
 * answer. Only the decoder built for its test defines it. */
[[nodiscard]] Instruction decode_t16_by_tree(
	std::uint16_t halfword, ItState it, const Profile &profile) noexcept;

} // namespace uml::cpu::arm64::aarch32
