// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "platform/host_capabilities.hpp"

namespace uml::cpu {

using ::uml::platform::ArmFeature;
using ::uml::platform::ArmFeatureSet;
using ::uml::platform::HostCapabilities;

/* Direct CPU unit tests intentionally use only the Apple arm64 ABI baseline.
 * Production engines always receive the complete probed profile from runtime.
 */
[[nodiscard]] inline const HostCapabilities &baseline_host_capabilities() noexcept
{
	static const HostCapabilities capabilities = [] {
		HostCapabilities result;
		result.supported.set(
			static_cast<std::size_t>(ArmFeature::floating_point));
		result.supported.set(
			static_cast<std::size_t>(ArmFeature::advanced_simd));
		result.floating_point = true;
		result.advanced_simd = true;
		return result;
	}();
	return capabilities;
}

inline const HostCapabilities *process_host_capabilities = nullptr;
inline thread_local const HostCapabilities *active_host_capabilities = nullptr;

/* Test and embedding process setup may install one immutable default before
 * worker threads start. Per-engine scopes still take precedence.
 */
[[nodiscard]] inline bool install_process_host_capabilities(
	const HostCapabilities &capabilities) noexcept
{
	if (process_host_capabilities != nullptr)
		return process_host_capabilities == &capabilities;
	process_host_capabilities = &capabilities;
	return true;
}

[[nodiscard]] inline const HostCapabilities &host_capabilities() noexcept
{
	if (active_host_capabilities != nullptr)
		return *active_host_capabilities;
	return process_host_capabilities != nullptr ? *process_host_capabilities :
		baseline_host_capabilities();
}

/* This thread's cell of the active capabilities. A loop that enters a scope
 * for every block it runs, on one thread, resolves the cell once: a
 * thread-local lookup is a call on Apple hosts. */
[[nodiscard]] inline const HostCapabilities *&
active_host_capabilities_cell() noexcept
{
	return active_host_capabilities;
}

class HostCapabilitiesScope final {
public:
	/* `cell` is this thread's active_host_capabilities_cell(). */
	HostCapabilitiesScope(const HostCapabilities &capabilities,
		const HostCapabilities *&cell) noexcept
		: cell_{&cell}, previous_{cell}
	{
		cell = &capabilities;
	}

	explicit HostCapabilitiesScope(
		const HostCapabilities &capabilities) noexcept
		: HostCapabilitiesScope{capabilities, active_host_capabilities}
	{
	}

	~HostCapabilitiesScope()
	{
		*cell_ = previous_;
	}

	HostCapabilitiesScope(const HostCapabilitiesScope &) = delete;
	HostCapabilitiesScope &operator=(const HostCapabilitiesScope &) = delete;

private:
	const HostCapabilities **cell_;
	const HostCapabilities *previous_;
};

} // namespace uml::cpu
