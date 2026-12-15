// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "cpu/arm64/jit/jit_cache_geometry.hpp"

namespace uml::testing {

/* The geometry pins use the default AOT footprint: one binder and entry
 * state per executor (aot_runtime.hpp), and one shared verdict table
 * (shared_verdicts.hpp). With no AOT component, give the JIT the same
 * remainder directly. A budget too small to fund the reference footprint
 * already goes entirely to the JIT in the reference build. */
[[nodiscard]] inline std::size_t jit_budget_for_aot_fixture(
	std::size_t total, unsigned executors) noexcept
{
	if (UML_JIT_BUDGET_TEST_HAS_AOT)
		return total;
	namespace arm64 = ::uml::cpu::arm64;
	constexpr std::size_t kib = 1024U;
	constexpr std::size_t reference_charge_per_executor = 1728U * kib;
	constexpr std::size_t reference_process_charge = 1024U * kib;
	const auto charge = reference_charge_per_executor * executors +
		reference_process_charge;
	if (total < charge + arm64::minimum_jit_cache_budget(executors))
		return total;
	return total - charge;
}

} // namespace uml::testing
