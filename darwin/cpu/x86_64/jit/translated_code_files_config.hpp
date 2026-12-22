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

namespace uml::cpu::x86_64::jit {

inline constexpr std::size_t translated_files_limit_bytes = 256U * 1024U * 1024U;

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
	/* The build whose translations these are; empty is the image this code
	 * is in. */
	std::optional<ImageIdentity> image;
};

} // namespace uml::cpu::x86_64::jit
