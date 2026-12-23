// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

/* The devices whose x86-64 JIT a macOS run reproduces: each one's process
 * memory limit and the vCPU count an application gives its guest there
 * (guest_memory_budget.hpp, application_vcpu_limit). A run takes its cache
 * budget from them by the rule the device's application follows, so the JIT's
 * plan is the device's. Header-only, for the emulator's options. */

#include "guest_memory_budget.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace uml::runtime::x86_jit_device {

struct Device final {
	std::string_view name;
	std::uint32_t limit_mib;
	unsigned vcpus;
};

inline constexpr std::array<Device, 3> devices{{
	{"ipad-mini-6", 2867, 6},
	{"iphone-15-pro-max", 6144, 6},
	{"ipad-mini-8", 12288, 6},
}};

/* The device a run reproduces when it names none. */
inline constexpr const Device &default_device = devices[2];

[[nodiscard]] constexpr const Device *find(std::string_view name) noexcept
{
	for (const auto &device : devices)
		if (device.name == name)
			return &device;
	return nullptr;
}

/* The process limit a macOS run's JIT budget derives from: the named device's,
 * else the one the run states (--memory-limit=, UML_MEMORY_LIMIT_MIB), else the
 * default device's. */
[[nodiscard]] constexpr std::size_t limit_bytes(
	const Device *named, std::size_t stated_bytes) noexcept
{
	if (named == nullptr && stated_bytes != 0)
		return stated_bytes;
	const auto &device = named != nullptr ? *named : default_device;
	return static_cast<std::size_t>(device.limit_mib) *
		static_cast<std::size_t>(guest_memory::mebibyte);
}

/* The whole-process cache budget of a guest of `guest_memory_bytes` at
 * `executors` vCPUs: what the application on the device derives from its
 * limit. */
[[nodiscard]] constexpr std::size_t cache_budget(std::size_t guest_memory_bytes,
	const Device *named, std::size_t stated_limit_bytes,
	unsigned executors) noexcept
{
	return guest_memory::jit_cache_budget(guest_memory_bytes,
		limit_bytes(named, stated_limit_bytes), executors, true);
}

} // namespace uml::runtime::x86_jit_device
