// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

/* Preparing the executable memory the x86-64 JIT needs on an iOS device,
 * where a debugger the user attached blesses one region once per process
 * (cpu/jit_memory/executable_memory.hpp), sized from the budget the JIT will
 * run with (jit_cache_geometry.hpp). The same shapes as the arm64 JIT's
 * preparation, which the runtime asks through the same calls. */

#include "cpu/jit_memory/executable_memory.hpp"
#include "cpu/jit_memory_status.hpp"
#include "jit_cache_geometry.hpp"

#include <cstddef>
#include <mutex>

namespace uml::cpu::x86_64::jit {

using ::uml::cpu::JitMemoryStatus;

/* The region an iOS device's debugger prepares, as the preparation asks for
 * it: the process's is the executable-memory owner's
 * (cpu/jit_memory/executable_memory.hpp). A parameter of the preparation, so
 * that a unit test can steer it. */
struct JitRegionProvider final {
	/* Prepares a region of at least `bytes`, as prepare_debugger_region. */
	::uml::cpu::jit_memory::RegionStatus (*prepare)(std::size_t bytes) noexcept;
	/* The bytes of the region that is ready, zero before. */
	std::size_t (*prepared_bytes)() noexcept;
};

/* The decision behind jit_memory_prepared_for, apart from where its inputs
 * come from: a region of `prepared_bytes` serves a budget whose region needs
 * `needed_bytes` (zero for an invalid budget) when it holds them and the
 * budget may be published. */
[[nodiscard]] constexpr bool jit_prepared_region_serves(
	std::size_t prepared_bytes, std::size_t needed_bytes,
	bool publishable) noexcept
{
	return prepared_bytes != 0 && needed_bytes != 0 &&
		needed_bytes <= prepared_bytes && publishable;
}

/* The region's bytes a budget needs, zero for an invalid budget. */
[[nodiscard]] std::size_t jit_memory_region_bytes(std::size_t total_bytes,
	unsigned executors,
	std::size_t per_executor_bytes = default_cache_budget_per_executor) noexcept;

/* One preparation of the executable memory over a registry and a region: the
 * check of the budget, the region's preparation and the commit of both are
 * one step, taken by one caller at a time, so two preparations never wire a
 * region for one budget and commit another, and a preparation that answers
 * ready has committed what prepared_for reads. */
class JitMemoryPreparer final {
public:
	JitMemoryPreparer(JitCacheRegistry &registry,
		const JitRegionProvider &provider) noexcept :
		registry_{registry}, provider_{provider}
	{
	}

	/* Prepares the region the whole-process budget `total_bytes` over
	 * `executors` needs (every context of every engine,
	 * jit_cache_geometry.hpp) and commits the budget as the process's, so a
	 * run that sets the same pair finds both ready. Blocks for the seconds the
	 * debugger takes, and any other preparation meanwhile: call it from a
	 * worker thread, before any engine exists. "No debugger" leaves nothing
	 * behind, so a later call tries again. */
	[[nodiscard]] JitMemoryStatus prepare(std::size_t total_bytes,
		unsigned executors, std::size_t per_executor_bytes) noexcept;

	/* Whether prepare with the same arguments would answer ready without
	 * asking a debugger: a preparation has committed, its region holds the
	 * bytes the budget needs, and the budget is the one it committed. It
	 * changes nothing and waits for no preparation, so any thread may ask as
	 * often as it likes; while a preparation is under way it answers no. */
	[[nodiscard]] bool prepared_for(std::size_t total_bytes, unsigned executors,
		std::size_t per_executor_bytes) const noexcept;

private:
	JitCacheRegistry &registry_;
	JitRegionProvider provider_;
	std::mutex mutex_;
};

/* The process's preparation over the process's registry and the owner's
 * region. A host without the region route answers unsupported and commits
 * nothing. */
[[nodiscard]] JitMemoryStatus prepare_jit_memory(std::size_t total_bytes,
	unsigned executors,
	std::size_t per_executor_bytes = default_cache_budget_per_executor) noexcept;

[[nodiscard]] bool jit_memory_prepared_for(std::size_t total_bytes,
	unsigned executors,
	std::size_t per_executor_bytes = default_cache_budget_per_executor) noexcept;

/* Whether an engine may be made now: the executable memory is ready and, on
 * the region route, a budget is committed with it. Asked at every use,
 * because on an iOS device both appear when a debugger prepares the region,
 * not before. */
[[nodiscard]] bool jit_memory_ready() noexcept;

} // namespace uml::cpu::x86_64::jit
