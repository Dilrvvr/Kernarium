// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

/* What a segment file of the translated-code store holds, and the keyed tags
 * over it. A segment is a header, the entries and an index of the entries:
 *
 *   [Header, padded to header_bytes][Entry ...][Row ...]
 *
 * Header::index_offset ends the entries and Header::entries counts the rows.
 * An entry is Entry, its Runs of guest bytes, its sites packed into 32 bits
 * each, its code and the values of the runs' bytes, padded to 8 bytes. */

#include "translated_code_gmac.hpp"

#include <FEXCore/Core/EmbedderCodeStore.h>

#include <CommonCrypto/CommonHMAC.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string_view>

namespace uml::cpu::x86_64::jit::files {

inline constexpr std::array<char, 8> magic{'u', 'm', 'l', 'x', '8', '6', 't', 'c'};
inline constexpr std::uint32_t format_version = 1;
inline constexpr std::size_t header_bytes = 4096;
inline constexpr std::size_t segment_bytes = 1024U * 1024U;
inline constexpr std::size_t maximum_rows = segment_bytes / 256;
inline constexpr std::size_t header_kinds = 64;
inline constexpr std::size_t maximum_runs = 127;

struct Kind {
	std::uint64_t mode;
	FEXCore::Context::StoreConfiguration config;
	bool operator==(const Kind &) const = default;
};
static_assert(sizeof(Kind) == 56);

struct Header {
	std::array<char, 8> magic;
	std::uint32_t version;
	std::uint32_t entries;
	std::uint32_t index_offset;
	std::uint32_t kinds;
	std::array<std::uint8_t, 16> image;
	std::array<std::uint8_t, 16> segment;
	std::array<std::uint8_t, 16> tag;
	std::array<Kind, header_kinds> kind;
};
static_assert(sizeof(Header) <= header_bytes);

struct Row {
	std::uint64_t hash;
	std::uint32_t offset;
	std::uint32_t size;
};
static_assert(sizeof(Row) == 16);

struct Entry {
	std::array<std::uint8_t, 16> tag;
	std::uint64_t rip;
	std::uint32_t size;
	std::uint32_t code_size;
	std::uint32_t entry_offset;
	std::uint16_t sites;
	std::uint8_t kind;
	std::uint8_t runs_and_stubs;
};
static_assert(sizeof(Entry) == 40);

struct Run {
	std::uint16_t offset;
	std::uint16_t length;
};

/* The subkeys of one build's files: another build's entries do not verify
 * even in a file whose header were accepted. */
class Keys final {
public:
	Keys(std::span<const std::uint8_t, 32> key, std::span<const std::uint8_t, 16> image) noexcept
		: entry_{derive(key, image, "uml x86 code files 1 entry")},
		  header_{derive(key, image, "uml x86 code files 1 header")}
	{
	}

	~Keys()
	{
		wipe(entry_.data(), entry_.size());
		wipe(header_.data(), header_.size());
	}

	Keys(const Keys &) = delete;
	Keys &operator=(const Keys &) = delete;

	/* The key of one segment's entries, made from the whole of its random
	 * id: no two segments share one unless their ids are equal. */
	[[nodiscard]] Gmac segment_gmac(std::span<const std::uint8_t, 16> segment) const noexcept
	{
		CCHmacContext context;
		CCHmacInit(&context, kCCHmacAlgSHA256, entry_.data(), entry_.size());
		CCHmacUpdate(&context, segment.data(), segment.size());
		Subkey digest;
		CCHmacFinal(&context, digest.data());
		wipe(&context, sizeof(context));
		Gmac result{std::span<const std::uint8_t, 16>{digest.data(), 16}};
		wipe(digest.data(), digest.size());
		return result;
	}

	/* An entry keeps its place and its bytes, so under its segment's key
	 * its nonce, the entry's offset, is used once. `data` is the entry after
	 * its tag. */
	static void entry_tag(const Gmac &segment, std::uint32_t offset, std::span<const std::uint8_t> data,
		std::span<std::uint8_t, 16> out) noexcept
	{
		std::array<std::uint8_t, 12> nonce{};
		std::memcpy(nonce.data() + 8, &offset, sizeof(offset));
		segment.tag(nonce, data, out);
	}

	/* The header and the index are written again as a segment grows, under
	 * the same id, so their tag takes no nonce. */
	void header_tag(const Header &header, std::span<const Row> rows,
		std::span<std::uint8_t, 16> out) const noexcept
	{
		auto untagged = header;
		untagged.tag = {};
		CCHmacContext context;
		CCHmacInit(&context, kCCHmacAlgSHA256, header_.data(), header_.size());
		CCHmacUpdate(&context, &untagged, sizeof(untagged));
		CCHmacUpdate(&context, rows.data(), rows.size_bytes());
		std::array<std::uint8_t, 32> digest;
		CCHmacFinal(&context, digest.data());
		std::memcpy(out.data(), digest.data(), out.size());
		wipe(&context, sizeof(context));
	}

private:
	using Subkey = std::array<std::uint8_t, 32>;

	static Subkey derive(std::span<const std::uint8_t, 32> key,
		std::span<const std::uint8_t, 16> image, std::string_view label) noexcept
	{
		CCHmacContext context;
		CCHmacInit(&context, kCCHmacAlgSHA256, key.data(), key.size());
		CCHmacUpdate(&context, label.data(), label.size());
		CCHmacUpdate(&context, image.data(), image.size());
		Subkey result;
		CCHmacFinal(&context, result.data());
		wipe(&context, sizeof(context));
		return result;
	}

	Subkey entry_;
	Subkey header_;
};

} // namespace uml::cpu::x86_64::jit::files
