// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

/* The translated-code store's second tier: finished translations kept in
 * files across app starts (README.md, "Translated code store").
 *
 * The files are data. Nothing in them is used before its bounds are checked,
 * and an entry is handed out only as the caller's private copy, whose keyed
 * tag matches. Writing is one thread's, in the background; no vCPU waits for
 * it. */

#include "translated_code_files_config.hpp"
#include "translated_code_store.hpp"

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>

namespace uml::cpu::x86_64::jit {

/* The index of what the folder holds: a slot of 8 bytes for each 256 bytes of
 * the folder's limit, within the default limit and the largest. */
[[nodiscard]] constexpr std::size_t translated_files_index_bytes(std::size_t limit) noexcept
{
	return std::bit_ceil(std::clamp(limit, translated_files_limit_bytes,
		translated_files_largest_limit_bytes)) / 32U;
}
/* Beside the index: the writer's buffers (one being filled, two waiting, one
 * being written), the filter and a record of each file, which do not grow with
 * the limit. */
inline constexpr std::size_t translated_files_other_bytes = 6U * 1024U * 1024U;
/* All the memory the files hold for themselves. The memory store gives up as
 * much, so translated_store_bytes stays what the budget is charged. */
[[nodiscard]] constexpr std::size_t translated_files_memory_bytes(std::size_t limit) noexcept
{
	return translated_files_index_bytes(limit) + translated_files_other_bytes;
}

struct TranslatedFilesCounts {
	std::uint64_t segments{}; /* files in the index */
	std::uint64_t entries{};  /* rows in the index */
	std::uint64_t disk_bytes{};
	std::uint64_t removed{}; /* files taken out at open */
	std::uint64_t hits{};
	std::uint64_t misses{};
	std::uint64_t mismatched{}; /* another translation of the same prefix */
	std::uint64_t damaged{};    /* refused by bounds or by the tag */
	std::uint64_t appended{};
	std::uint64_t refused{}; /* kept out by admission */
	std::uint64_t known{};   /* already in a file */
	std::uint64_t dropped{}; /* before the folder was read, or the writer was behind, full or failing */
	std::uint64_t buffers{}; /* the writer's, held now */
};

class TranslatedCodeFiles final {
public:
	using Page = TranslatedCodeStore::Page;

	/* Null when the folder or the identity cannot be had. The files are
	 * read on the writer's thread: a lookup finds what it has indexed so
	 * far. */
	[[nodiscard]] static std::unique_ptr<TranslatedCodeFiles> open(const TranslatedFilesConfig &config) noexcept;
	/* Writes what is pending, waiting at most the config's stop_bound for the
	 * writer's thread; one that is not done by then ends by itself. */
	~TranslatedCodeFiles();
	TranslatedCodeFiles(const TranslatedCodeFiles &) = delete;
	TranslatedCodeFiles &operator=(const TranslatedCodeFiles &) = delete;

	/* `copy` is the caller's: on success `unit` points into it. */
	[[nodiscard]] bool lookup(std::uint64_t hash, const StoreRequest &request, Page page,
		StoreCopy &copy, FEXCore::Context::StoredCode &unit) noexcept;
	/* A translation that just passed the memory store's checks. */
	void append(std::uint64_t hash, const StoreRequest &request,
		std::span<const FEXCore::Context::StoreByte> bytes,
		const FEXCore::Context::StoreEmission &emission) noexcept;
	/* Writes what is pending and returns once it is in its file. */
	void flush() noexcept;
	/* Returns once the folder's files are in the index. */
	void wait_open() noexcept;
	[[nodiscard]] TranslatedFilesCounts counts() const noexcept;

private:
	struct Impl;
	explicit TranslatedCodeFiles(std::shared_ptr<Impl> impl) noexcept;
	/* The writer's thread holds a share too, so that it can outlive this. */
	std::shared_ptr<Impl> impl_;
};

} // namespace uml::cpu::x86_64::jit
