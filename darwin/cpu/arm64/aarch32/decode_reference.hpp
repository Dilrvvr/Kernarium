// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "cpu/arm64/aarch32/decode.hpp"

#include <cstdint>

namespace uml::cpu::arm64::aarch32 {

/* decode_thumb() with its row found by the T16 or T32 tree from the root,
 * never through the prefix tables: what decode_thumb() must answer. Only the
 * decoder built for its test defines it. */
[[nodiscard]] Instruction decode_thumb_by_tree(
	std::uint32_t word, ItState it, const Profile &profile) noexcept;

/* How many words the decoder built for its test has looked up through a
 * prefix table (a row in kT16Rows, a start in kT32Starts), so the test can
 * tell that the tables are read at all. */
[[nodiscard]] std::uint64_t prefix_table_uses() noexcept;

} // namespace uml::cpu::arm64::aarch32
