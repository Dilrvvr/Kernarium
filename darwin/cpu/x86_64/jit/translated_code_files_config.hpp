// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

/* Where the translated-code store keeps translations across app starts
 * (translated_code_files.hpp), apart from it so that a caller needs none of
 * the engine's headers. */

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace uml::cpu::x86_64::jit {

/* How much the folder holds. The index, and with it all the memory the files
 * take from the memory store, follows (translated_code_files.hpp): 256 MiB
 * takes an 8 MiB index and 14 MiB in all, 512 MiB 16 and 22, 1024 MiB 32
 * and 38. */
inline constexpr std::size_t translated_files_limit_bytes = 256U * 1024U * 1024U;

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
	std::size_t limit_bytes{translated_files_limit_bytes};
	/* How long a translation waits for its file at most. */
	std::chrono::milliseconds flush_interval{std::chrono::seconds{10}};
	/* How long closing the files waits for the writer's thread at most. */
	std::chrono::milliseconds stop_bound{std::chrono::seconds{10}};
	/* The build whose translations these are; empty is the image this code
	 * is in. */
	std::optional<ImageIdentity> image;
};

} // namespace uml::cpu::x86_64::jit
