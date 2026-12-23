// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <filesystem>
#include <optional>
#include <string>

namespace uml::gpu {

/*
 * For a test launcher that times first compiles (`--cold-metal-cache`).
 *
 * The macOS launchers share one bundle identifier and so one Metal shader
 * cache (metal_shader_cache.hpp). A launch that has to compile everything anew
 * therefore takes a cache of its own, empty, and leaves the shared one as it
 * is: removing that one would take it from the launchers that run beside this
 * one, and they would write it again while this one measures.
 *
 * Metal's public API cannot place the cache. Its binary exports
 * MTLSetShaderCachePath, which applies to the first use only, so this runs
 * before anything creates a Metal device. The function is not a public one:
 * no product links this library.
 */

/* Makes this process's Metal cache an empty directory below `parent`, one per
 * process, after removing those of processes that are gone. Returns the
 * directory, or nothing with `reason` saying why: the launch is then not a
 * cold one and must not go on as if it were. */
[[nodiscard]] std::optional<std::filesystem::path> use_cold_metal_shader_cache(
    const std::filesystem::path& parent, std::string& reason) noexcept;

/* The same, below `cold-metal-cache` in this process's own cache directory:
 * `<user cache directory>/<bundle identifier>`. A process without a bundle
 * identifier has none. */
[[nodiscard]] std::optional<std::filesystem::path> use_own_cold_metal_shader_cache(
    std::string& reason) noexcept;

/* Removes a directory the calls above returned, as the process ends. A later
 * cold launch removes the one a killed process left. */
void remove_cold_metal_shader_cache(const std::filesystem::path& directory) noexcept;

} // namespace uml::gpu
