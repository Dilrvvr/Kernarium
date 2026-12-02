// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "cpu/jit_memory_status.hpp"
#include "jit_cache_geometry.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace uml::cpu::arm64 {

using ::uml::cpu::JitMemoryStatus;

/* Prepares the region the whole-process budget `total_bytes` over `executors`
 * needs (the arenas of every executor derive_jit_cache_geometry gives it) and
 * publishes the budget as the process's, so a run that sets the same pair
 * finds both ready. Blocks for the seconds the debugger takes: call it from a
 * worker thread, before any executor exists.
 */
[[nodiscard]] JitMemoryStatus prepare_jit_memory(std::size_t total_bytes,
	unsigned executors,
	std::size_t per_executor_bytes =
		default_jit_cache_budget_per_executor) noexcept;

/* The decision behind jit_memory_prepared_for, apart from where its three
 * inputs come from: a region of `prepared_bytes` serves a budget whose region
 * needs `needed_bytes` (zero for an invalid budget) when it holds them and
 * the budget may be published. */
[[nodiscard]] constexpr bool jit_prepared_region_serves(
	std::size_t prepared_bytes, std::size_t needed_bytes,
	bool publishable) noexcept
{
	return prepared_bytes != 0 && needed_bytes != 0 &&
		needed_bytes <= prepared_bytes && publishable;
}

/* Whether prepare_jit_memory with the same arguments would answer ready
 * without asking a debugger: a preparation has finished, its region holds the
 * bytes the budget needs, and the budget is the one it published. It reads
 * and changes nothing and takes no lock, so any thread may ask as often as it
 * likes; while a preparation is still under way it answers no, whatever the
 * region or the budget alone say. */
[[nodiscard]] bool jit_memory_prepared_for(std::size_t total_bytes,
	unsigned executors,
	std::size_t per_executor_bytes =
		default_jit_cache_budget_per_executor) noexcept;

/* The region's bytes a budget needs, zero for an invalid pair. */
[[nodiscard]] std::size_t jit_memory_region_bytes(std::size_t total_bytes,
	unsigned executors,
	std::size_t per_executor_bytes =
		default_jit_cache_budget_per_executor) noexcept;

/* What a finished preparation holds, as one value that never changes: the
 * bytes of the region and the whole-process budget published with it. It is
 * published once, when both are in place, so a reader that sees it sees them
 * together; before it nothing is prepared, and the interval between the region
 * and the budget being published is never seen. */
class JitPreparedSnapshot final {
public:
	constexpr JitPreparedSnapshot() noexcept = default;

	/* Publishes the value if none was published; a later call is ignored. */
	void publish(std::size_t region_bytes, std::size_t total_bytes,
		unsigned executors, std::size_t per_executor_bytes) noexcept;

	/* Whether the published region holds what the budget needs and the budget
	 * is the published one; false before anything is published. No lock. */
	[[nodiscard]] bool serves(std::size_t total_bytes, unsigned executors,
		std::size_t per_executor_bytes =
			default_jit_cache_budget_per_executor) const noexcept;

private:
	struct Value final {
		std::size_t region_bytes{};
		std::size_t total_bytes{};
		unsigned executors{};
		std::size_t per_executor_bytes{};
	};

	std::atomic_flag claimed_{};
	Value value_{};
	std::atomic<bool> published_{false};
};

[[nodiscard]] bool jit_debugger_attached() noexcept;

/* Tells an attached debugger to detach, for a process that will not use JIT. */
void release_jit_debugger() noexcept;

/* The bytes of executable memory a debugger prepared for this process, zero
 * before one did. They stay wired for the life of the process, used by a JIT
 * run or not. */
[[nodiscard]] std::size_t prepared_jit_region_bytes() noexcept;

} // namespace uml::cpu::arm64
