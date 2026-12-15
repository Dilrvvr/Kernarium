// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "cpu/x86_64/gadgets/guest_sampler.hpp"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <memory>
#include <optional>
#include <string>

#include <mach/mach_types.h>

/*
 * The data types of the sampler behind guest_sampler.hpp. The sampler class
 * itself is private to guest_sampler.cpp, so the product object exports only
 * the executor's hooks. A test builds that file again with
 * UML_X86_GUEST_SAMPLER_TESTING (target
 * uml_x86_64_guest_sampler_test_variant, the way the static MMU's test
 * variants are built), which adds the controls and inspection of
 * SamplerUnderTest below; the product object has none of them.
 */
namespace uml::cpu::x86_64::gadgets::diagnostics {

/* The guest block a sample landed in. */
struct SampledBlock final {
	std::uint64_t generation{};
	std::uint64_t begin{};
	std::uint64_t end{};
	std::uint64_t thread{};
	ExecutionMode mode{};
};

/* What each table keeps; each counts what it refused. */
struct SamplerCapacities final {
	/* Distinct sampled blocks. */
	std::size_t blocks{std::size_t{1} << 20};
	/* (epoch, generation, page, content) records. */
	std::size_t pages{std::size_t{1} << 20};
	/* Distinct page contents with their executed ranges. */
	std::size_t code{std::size_t{1} << 18};
	/* Distinct host and gadget program counters, and cached names. */
	std::size_t host{std::size_t{1} << 16};
	std::size_t gadgets{std::size_t{1} << 16};
	std::size_t symbols{std::size_t{1} << 17};
};

struct SamplerOptions final {
	std::string path;
	unsigned hz{1000};
#ifdef UML_X86_GUEST_SAMPLER_TESTING
	SamplerCapacities capacities;
	/* Whether to start the periodic sampling thread. */
	bool thread{true};
	/* Fail the way creating the thread fails, after the signals are blocked. */
	bool fail_worker_start{};
#endif
};

struct SamplerStatistics final {
	std::uint64_t passes{};
	std::uint64_t samples{};
	/* Samples inside a native run, and those outside one. */
	std::uint64_t guest{};
	std::uint64_t host{};
	std::uint64_t translations{};
	std::uint64_t pages{};
	/* Guest samples whose page content cannot be named: the page changed
	 * more than once after the sample, or its record was refused. They are
	 * counted apart and listed in no block. */
	std::uint64_t ambiguous{};
	std::uint64_t dropped_blocks{};
	std::uint64_t dropped_pages{};
	std::uint64_t dropped_code{};
	std::uint64_t dropped_host{};
	std::uint64_t dropped_gadgets{};
	/* Carriers beyond the 256 a pass takes, each counted once at every pass
	 * that leaves it out. */
	std::uint64_t skipped_carriers{};
	/* Profile writes that failed; the previous profile stays. */
	std::uint64_t failed_dumps{};
};

struct GuestSamplingSlot final {
	/* A send right held for as long as the slot names the thread, so the
	 * port name cannot be reused by another thread meanwhile. Written by the
	 * executing thread under the sampler's slot mutex; read by the sampler
	 * under it. */
	thread_act_t thread{};
	/* The innermost run published on the thread, or null outside one. */
	std::atomic<const SampledRun *> run{};
};

#ifdef UML_X86_GUEST_SAMPLER_TESTING
/* A sampler with its controls and inspection, which only the test variant
 * of guest_sampler.cpp defines. */
class SamplerUnderTest {
public:
	virtual ~SamplerUnderTest() = default;
	[[nodiscard]] virtual GuestSamplingSlot *add() = 0;
	/* Writes the profile when the last slot goes, after the pass in flight
	 * has counted its samples. */
	virtual void remove(GuestSamplingSlot &slot) noexcept = 0;
	/* Names the calling thread as the slot's carrier. */
	virtual void bind(GuestSamplingSlot &slot) noexcept = 0;
	virtual void translated(const TranslatedCode &code,
		::uml::memory::GuestAddressSpace &memory,
		void *execution_context) noexcept = 0;
	/* One pass over every carrier. */
	virtual void pass() = 0;
	/* One sample of a block, taken now, and one taken when the sampler had
	 * numbered `serial` page changes. */
	virtual void record(const SampledBlock &block) noexcept = 0;
	virtual void record_taken_at(const SampledBlock &block,
		std::uint64_t serial) noexcept = 0;
	/* The page changes the sampler has numbered so far. */
	[[nodiscard]] virtual std::uint64_t serial() const noexcept = 0;
	/* One sample of a program counter. */
	virtual void record_pc(std::uintptr_t pc, bool in_run) noexcept = 0;
	[[nodiscard]] virtual SamplerStatistics statistics() const = 0;
	/* The program counters whose names the dumps have kept. */
	[[nodiscard]] virtual std::size_t symbol_cache_size() const noexcept = 0;
	/* Rewrites the profile file. */
	virtual void dump() noexcept = 0;
	/* Between choosing a carrier and suspending it. */
	virtual void before_suspend(std::function<void()> action) = 0;
	/* After every carrier is resumed, before the samples count. */
	virtual void before_aggregate(std::function<void()> action) = 0;
	/* After a translation copied and hashed a page, before it tells the
	 * tables what it saw. */
	virtual void after_page_copy(std::function<void()> action) = 0;
	/* Make the next profile write fail after its bytes were written. */
	virtual void fail_next_write() noexcept = 0;
};

/* Throws what starting the sampler throws. */
[[nodiscard]] std::unique_ptr<SamplerUnderTest> make_sampler_under_test(
	SamplerOptions options);
/* sampler_options_from_setting of the product. */
[[nodiscard]] std::optional<SamplerOptions> parse_sampler_setting(
	const char *setting);
#endif

} // namespace uml::cpu::x86_64::gadgets::diagnostics
