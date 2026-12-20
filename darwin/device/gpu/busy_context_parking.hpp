// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>

namespace uml::gpu {

/* How long a request that carries a fence on the device's timeline is held at
 * the head of the control ring for a busy Virgl context that is inside a Metal
 * compile, at the most. It stays under the 3 s after which SurfaceFlinger
 * reports a fence it waits on, and the compile bursts of a cold shader cache,
 * which run 2 to 8 s, are mostly covered by the held request's retry rather
 * than by a call of the service thread. What the other contexts wait for the
 * head of the ring is this, at the worst, for each such request. */
inline constexpr std::chrono::milliseconds busyCompileHold {2000};

/* How the Virtio-GPU backend keeps the requests of a busy Virgl context
 * waiting in the server (README, "Busy Virgl contexts"). */
struct BusyContextParking final {
    /* How many fences a context holds before its next request waits. Zero
     * keeps nothing waiting. */
    std::size_t fenceLimit {};
    /* What one context may have waiting: half of what the server keeps in all
     * (its ring's size and four MiB), so that one context cannot fill the
     * list and hold the head of the ring. A context over its share is let
     * run, as it runs when nothing waits, until its fences fall below the
     * limit. */
    std::uint32_t contextRequests {128};
    std::size_t contextBytes {std::size_t {2} << 20U};
    /* How long a context's requests wait for its fences, at the most: the
     * longest a fence is held before the device lets its ordering go, so
     * that no context keeps what waits behind it, the compositor's requests
     * among them, for longer than a fence is kept. Past it the context is let
     * run, as for its share. */
    std::chrono::steady_clock::duration wait {std::chrono::seconds {15}};
    /* How long a request that carries a fence on the device's timeline is
     * held at the head of the ring while its busy context is inside a compile
     * (busyCompileHold): past it, or when the compile ends, it runs. Zero
     * holds none. */
    std::chrono::steady_clock::duration compileHold {busyCompileHold};
    /* How often the service looks for a compile while it holds a request. */
    std::chrono::steady_clock::duration compileLook {std::chrono::milliseconds {50}};
    /* Whether a thread of the host's driver is inside a Metal compile. Empty
     * asks the runtime's watch (platform/graphics_wait_figures.hpp), which
     * sees none when it does not run. */
    std::function<bool()> compiling;
};

/* The orders a request joins. A key names what the request touches, and the
 * requests that share one run in the order they came: its context, each
 * resource it names, the scanout and the aperture. The kind is in the top
 * half, so that a context and a resource of the same number are two keys. */
namespace parking_key {

inline constexpr std::uint64_t contextKind = 0;
inline constexpr std::uint64_t resourceKind = std::uint64_t {1} << 32U;
inline constexpr std::uint64_t scanoutKind = std::uint64_t {2} << 32U;
inline constexpr std::uint64_t apertureKind = std::uint64_t {3} << 32U;

[[nodiscard]] constexpr std::uint64_t context(std::uint32_t id) noexcept
{
    return contextKind | id;
}

[[nodiscard]] constexpr std::uint64_t resource(std::uint32_t id) noexcept
{
    return resourceKind | id;
}

/* One key for the device's only scanout, and one for its host-visible
 * aperture, which the mapping of every blob shares. */
inline constexpr std::uint64_t scanout = scanoutKind;
inline constexpr std::uint64_t aperture = apertureKind;

[[nodiscard]] constexpr bool isContext(std::uint64_t key) noexcept
{
    return (key >> 32U) == 0;
}

} // namespace parking_key

} // namespace uml::gpu
