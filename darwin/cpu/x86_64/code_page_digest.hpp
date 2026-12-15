// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <CommonCrypto/CommonDigest.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

/*
 * The content identity of one 4 KiB guest page, as the x86-64 profiling tools
 * name code: what the host can say about a page without a path. The first
 * eight bytes of the page's SHA-256, read as a big-endian integer, so the
 * digest is the leading 16 hex digits of `sha256sum` of the page. All 64 bits
 * are independent (two CRC-32 of one page differ by a constant, so they would
 * carry 32), and the hardware hash costs less than a table CRC. 0 and
 * all-ones are reserved (0 marks "no digest", all-ones is FEXCore's code-map
 * sentinel) and map to 1.
 * tests/perf/symbolize_x86_guest_samples.py computes the same value for
 * every executable page of the files it indexes, which is how a sampled page
 * finds its file. Both engines share this header (uml_x86_64_target).
 */
namespace uml::cpu::x86_64 {

inline constexpr std::size_t code_page_size = 4096;

/* The digest a hash value stands for. */
[[nodiscard]] constexpr std::uint64_t unreserved_digest(
	std::uint64_t value) noexcept
{
	return value == 0 || value == ~std::uint64_t{0} ? 1 : value;
}

[[nodiscard]] inline std::uint64_t code_page_digest(
	std::span<const std::byte, code_page_size> page) noexcept
{
	std::array<unsigned char, CC_SHA256_DIGEST_LENGTH> hash;
	CC_SHA256(page.data(), static_cast<CC_LONG>(page.size()), hash.data());
	std::uint64_t value = 0;
	for (std::size_t index = 0; index < 8; ++index)
		value = (value << 8U) | hash[index];
	return unreserved_digest(value);
}

} // namespace uml::cpu::x86_64
