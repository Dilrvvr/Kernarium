// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

/* Where the translated-code store keeps translations across app starts
 * (translated_code_files.hpp), apart from it so that a caller needs none of
 * the engine's headers. */

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <optional>
#include <string>
#include <string_view>

namespace uml::cpu::x86_64::jit {

/* How much the folder holds, and the most a measurement may set instead. The
 * index, and with it all the memory the files take from the memory store,
 * follows (translated_code_files.hpp): 256 MiB takes an 8 MiB index and 14 MiB
 * in all, 512 MiB 16 and 22, 1024 MiB 32 and 38. */
inline constexpr std::size_t translated_files_limit_bytes = 256U * 1024U * 1024U;
inline constexpr std::size_t translated_files_largest_limit_bytes = 4U * translated_files_limit_bytes;

/* A measurement's limit, set in the environment at launch: 512 or 1024, in
 * MiB. Anything else is translated_files_limit_bytes. */
inline constexpr const char *translated_files_limit_variable = "DARWIN_UML_X86_CODE_CACHE_MIB";

[[nodiscard]] inline std::size_t configured_translated_files_limit_bytes() noexcept
{
	const auto *value = std::getenv(translated_files_limit_variable);
	const std::string_view text{value != nullptr ? value : ""};
	if (text == "512")
		return 2U * translated_files_limit_bytes;
	if (text == "1024")
		return translated_files_largest_limit_bytes;
	return translated_files_limit_bytes;
}

/* The file the writer's thread makes in a folder before it reads anything
 * there, so that an application can tell a start that opened the folder from one
 * that did not (KernariumRuntime.h, KERNARIUM_RUNTIME_TRANSLATION_OPENED_FILE). */
inline constexpr std::string_view translated_files_opened_name{"translated.opened"};

using TranslatedFilesKey = std::array<std::uint8_t, 32>;
using ImageIdentity = std::array<std::uint8_t, 16>;

struct TranslatedFilesConfig {
	TranslatedFilesConfig() = default;
	TranslatedFilesConfig(const TranslatedFilesConfig &) = default;
	TranslatedFilesConfig &operator=(const TranslatedFilesConfig &) = default;
	~TranslatedFilesConfig(); /* wipes the key */

	/* An absolute path to a folder of this process's own. Made if missing. */
	std::string directory;
	TranslatedFilesKey key{};
	std::size_t limit_bytes{configured_translated_files_limit_bytes()};
	/* How long a translation waits for its file at most. */
	std::chrono::milliseconds flush_interval{std::chrono::seconds{10}};
	/* How long closing the files waits for the writer's thread at most. */
	std::chrono::milliseconds stop_bound{std::chrono::seconds{10}};
	/* The build whose translations these are; empty is the image this code
	 * is in. */
	std::optional<ImageIdentity> image;
};

} // namespace uml::cpu::x86_64::jit
