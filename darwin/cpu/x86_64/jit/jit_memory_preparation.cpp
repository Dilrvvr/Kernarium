// SPDX-License-Identifier: GPL-2.0-or-later
#include "jit_memory_preparation.hpp"

namespace uml::cpu::x86_64::jit {

namespace {

namespace owner = ::uml::cpu::jit_memory;

[[nodiscard]] JitMemoryPreparer &process_preparer() noexcept
{
	[[clang::no_destroy]] static JitMemoryPreparer value{
		process_jit_cache_registry(),
		{.prepare = &owner::prepare_debugger_region,
			.prepared_bytes = &owner::prepared_region_bytes}};
	return value;
}

} // namespace

std::size_t jit_memory_region_bytes(std::size_t total_bytes,
	unsigned executors, std::size_t per_executor_bytes) noexcept
{
	return process_jit_cache_plan(total_bytes, executors, per_executor_bytes).geometry.executable_bytes();
}

JitMemoryStatus JitMemoryPreparer::prepare(std::size_t total_bytes,
	unsigned executors, std::size_t per_executor_bytes) noexcept
{
	const auto bytes =
		jit_memory_region_bytes(total_bytes, executors, per_executor_bytes);
	if (bytes == 0)
		return JitMemoryStatus::failed;
	/* The check, the region and the commit are one step: a second preparation
	 * waits here, so it sees the budget the first committed, never the
	 * region the first wired without it. */
	std::lock_guard lock{mutex_};
	/* A budget other than the one an earlier run published cannot be set
	 * again, whatever the region holds. */
	if (!registry_.publishable(total_bytes, executors, per_executor_bytes))
		return JitMemoryStatus::other_settings;
	switch (provider_.prepare(bytes)) {
	case owner::RegionStatus::ready:
		/* Only now are the region and the budget both in place. */
		if (!registry_.commit(provider_.prepared_bytes(), total_bytes,
				executors, per_executor_bytes))
			return registry_.publishable(
				       total_bytes, executors, per_executor_bytes) ?
				JitMemoryStatus::failed : JitMemoryStatus::other_settings;
		return JitMemoryStatus::ready;
	case owner::RegionStatus::unsupported:
		return JitMemoryStatus::unsupported;
	case owner::RegionStatus::no_debugger:
		return JitMemoryStatus::no_debugger;
	case owner::RegionStatus::failed:
	case owner::RegionStatus::smaller:
		return JitMemoryStatus::failed;
	}
	return JitMemoryStatus::failed;
}

bool JitMemoryPreparer::prepared_for(std::size_t total_bytes, unsigned executors,
	std::size_t per_executor_bytes) const noexcept
{
	const auto committed = registry_.committed();
	if (!committed)
		return false;
	return jit_prepared_region_serves(committed->region_bytes,
		jit_memory_region_bytes(total_bytes, executors, per_executor_bytes),
		committed->total_bytes == total_bytes &&
			committed->executors == executors &&
			committed->per_executor_bytes == per_executor_bytes);
}

JitMemoryStatus prepare_jit_memory(std::size_t total_bytes,
	unsigned executors, std::size_t per_executor_bytes) noexcept
{
	if (!owner::debugger_route())
		return JitMemoryStatus::unsupported;
	return process_preparer().prepare(
		total_bytes, executors, per_executor_bytes);
}

bool jit_memory_prepared_for(std::size_t total_bytes, unsigned executors,
	std::size_t per_executor_bytes) noexcept
{
	return process_preparer().prepared_for(
		total_bytes, executors, per_executor_bytes);
}

bool jit_memory_ready() noexcept
{
	return owner::available() &&
		(!owner::debugger_route() ||
			process_jit_cache_registry().committed().has_value());
}

} // namespace uml::cpu::x86_64::jit
