// SPDX-License-Identifier: GPL-2.0-or-later
/* The preparation of the x86-64 JIT's executable memory as one step. A
 * preparation is steered here over a registry and a region of its own, so the
 * interleavings that matter happen on purpose: a second preparation that asks
 * while the first is wiring its region, with the same budget and with another,
 * the debugger that is not there yet, and the registry's own rules for what a
 * commit holds and when an engine is admitted. The process's registry and the
 * owner's region, which a process prepares once, are in the geometry and
 * code-memory rows. */
#include "cpu/jit_memory/executable_memory.hpp"
#include "cpu/x86_64/jit/jit_cache_geometry.hpp"
#include "cpu/x86_64/jit/jit_memory_preparation.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdio>
#include <mutex>
#include <string>
#include <thread>

namespace {

namespace jit = uml::cpu::x86_64::jit;
namespace owner = uml::cpu::jit_memory;

constexpr std::size_t mib = 1024U * 1024U;

int failures;

void expect(bool condition, const std::string &what)
{
	if (condition)
		return;
	std::printf("FAIL %s\n", what.c_str());
	++failures;
}

/* A region that wires itself for the first request that asks, serves any
 * request it holds and refuses a larger one, as the owner's does, and can
 * hold its first caller where a real preparation waits for the debugger. */
struct FakeRegion final {
	std::mutex mutex;
	std::condition_variable changed;
	std::size_t region{};
	unsigned calls{};
	bool hold_first{};
	bool first_is_held{};
	bool released{};
	/* How many of the next requests find no debugger. */
	unsigned no_debugger{};
};

FakeRegion fake;

void reset_fake(bool hold_first, unsigned no_debugger = 0)
{
	std::lock_guard lock{fake.mutex};
	fake.region = 0;
	fake.calls = 0;
	fake.hold_first = hold_first;
	fake.first_is_held = false;
	fake.released = false;
	fake.no_debugger = no_debugger;
}

owner::RegionStatus fake_prepare(std::size_t bytes) noexcept
{
	std::unique_lock lock{fake.mutex};
	++fake.calls;
	if (fake.no_debugger != 0) {
		--fake.no_debugger;
		return owner::RegionStatus::no_debugger;
	}
	if (fake.region == 0)
		fake.region = bytes;
	if (fake.hold_first && fake.calls == 1) {
		/* The region is wired; the debugger has not finished with the
		 * preparation yet. */
		fake.first_is_held = true;
		fake.changed.notify_all();
		fake.changed.wait(lock, [] { return fake.released; });
	}
	return bytes <= fake.region ? owner::RegionStatus::ready
				    : owner::RegionStatus::smaller;
}

std::size_t fake_prepared_bytes() noexcept
{
	std::lock_guard lock{fake.mutex};
	return fake.region;
}

constexpr jit::JitRegionProvider provider{
	.prepare = &fake_prepare, .prepared_bytes = &fake_prepared_bytes};

void wait_until_the_first_is_held()
{
	std::unique_lock lock{fake.mutex};
	const bool held = fake.changed.wait_for(lock, std::chrono::seconds{10},
		[] { return fake.first_is_held; });
	expect(held, "the first preparation never reached its region");
}

void release_the_first()
{
	{
		std::lock_guard lock{fake.mutex};
		fake.released = true;
	}
	fake.changed.notify_all();
}

struct Pair final {
	std::size_t total;
	unsigned executors;
};

constexpr std::size_t per_executor = jit::default_cache_budget_per_executor;

/* Whether `done` becomes true within `window`. */
bool becomes_true(const std::atomic<bool> &done, std::chrono::milliseconds window)
{
	const auto deadline = std::chrono::steady_clock::now() + window;
	while (std::chrono::steady_clock::now() < deadline) {
		if (done.load())
			return true;
		std::this_thread::sleep_for(std::chrono::milliseconds{5});
	}
	return done.load();
}

/* Two preparations for different vCPU counts: the second asks while the first
 * has wired a region and is not done with it. The second must wait for the
 * first and then be refused, so the budget the process keeps is the one its
 * region was wired for, and never a smaller one over the larger region. */
void two_preparations_with_different_counts_keep_the_budget_the_region_was_wired_for()
{
	const Pair first{384 * mib, 6};
	const Pair second{272 * mib, 1};
	const auto first_bytes = jit::jit_memory_region_bytes(first.total, first.executors);
	const auto second_bytes = jit::jit_memory_region_bytes(second.total, second.executors);
	expect(first_bytes != 0 && second_bytes != 0 && second_bytes < first_bytes,
		"the two budgets need regions the second fits in the first");

	reset_fake(true);
	jit::JitCacheRegistry registry{true};
	jit::JitMemoryPreparer preparer{registry, provider};
	jit::JitMemoryStatus first_status{};
	jit::JitMemoryStatus second_status{};
	std::atomic<bool> second_done{false};
	std::thread holder{[&] {
		first_status = preparer.prepare(first.total, first.executors, per_executor);
	}};
	wait_until_the_first_is_held();
	std::thread asker{[&] {
		second_status =
			preparer.prepare(second.total, second.executors, per_executor);
		second_done.store(true);
	}};
	expect(!becomes_true(second_done, std::chrono::milliseconds{300}),
		"a preparation finished while another was wiring its region");
	release_the_first();
	holder.join();
	asker.join();

	expect(first_status == jit::JitMemoryStatus::ready,
		"the first preparation was not ready");
	expect(second_status == jit::JitMemoryStatus::other_settings,
		"the second preparation was not refused");
	const auto committed = registry.committed();
	expect(committed.has_value() && committed->total_bytes == first.total &&
			committed->executors == first.executors,
		"the budget the process kept is not the first's");
	expect(committed.has_value() &&
			committed->geometry.executable_bytes() == fake_prepared_bytes() &&
			committed->region_bytes == fake_prepared_bytes(),
		"the region the process wired is not the one its budget needs");
	expect(preparer.prepared_for(first.total, first.executors, per_executor) &&
			!preparer.prepared_for(second.total, second.executors, per_executor),
		"the process is prepared for the wrong budget");
}

/* Two preparations for the same budget: the second waits, and neither answers
 * ready before what prepared_for reads is in place. */
void two_identical_preparations_never_answer_ready_before_prepared_for_agrees()
{
	const Pair pair{272 * mib, 6};
	reset_fake(true);
	jit::JitCacheRegistry registry{true};
	jit::JitMemoryPreparer preparer{registry, provider};
	jit::JitMemoryStatus first_status{};
	jit::JitMemoryStatus second_status{};
	bool first_agrees = false;
	bool second_agrees = false;
	std::atomic<bool> second_done{false};
	std::thread holder{[&] {
		first_status = preparer.prepare(pair.total, pair.executors, per_executor);
		first_agrees = preparer.prepared_for(pair.total, pair.executors, per_executor);
	}};
	wait_until_the_first_is_held();
	std::thread asker{[&] {
		second_status = preparer.prepare(pair.total, pair.executors, per_executor);
		second_agrees = preparer.prepared_for(pair.total, pair.executors, per_executor);
		second_done.store(true);
	}};
	expect(!preparer.prepared_for(pair.total, pair.executors, per_executor),
		"a process whose preparation is under way is prepared");
	expect(!becomes_true(second_done, std::chrono::milliseconds{300}),
		"an identical preparation finished while the first was under way");
	release_the_first();
	holder.join();
	asker.join();
	expect(first_status == jit::JitMemoryStatus::ready &&
			second_status == jit::JitMemoryStatus::ready,
		"identical preparations were not both ready");
	expect(first_agrees && second_agrees,
		"a preparation answered ready before prepared_for agreed");
	expect(fake.calls == 2, "the second preparation did not ask the region");
}

/* A debugger that is not there leaves nothing behind: the budget is free for
 * another pair and the next preparation tries again. */
void a_debugger_that_is_not_there_leaves_nothing_behind()
{
	const Pair first{272 * mib, 6};
	const Pair second{272 * mib, 4};
	reset_fake(false, 1);
	jit::JitCacheRegistry registry{true};
	jit::JitMemoryPreparer preparer{registry, provider};
	expect(preparer.prepare(first.total, first.executors, per_executor) ==
			jit::JitMemoryStatus::no_debugger,
		"a missing debugger was not reported");
	expect(!registry.committed().has_value() &&
			registry.publishable(second.total, second.executors, per_executor) &&
			!preparer.prepared_for(first.total, first.executors, per_executor),
		"a missing debugger left a budget behind");
	expect(preparer.prepare(second.total, second.executors, per_executor) ==
			jit::JitMemoryStatus::ready,
		"the preparation did not try again with another budget");
	expect(preparer.prepared_for(second.total, second.executors, per_executor) &&
			!preparer.prepared_for(first.total, first.executors, per_executor),
		"the retry is not what the process is prepared for");
}

/* A region too small, an invalid budget and a refused region commit nothing. */
void a_preparation_that_does_not_succeed_commits_nothing()
{
	const Pair pair{272 * mib, 6};
	reset_fake(false);
	jit::JitCacheRegistry registry{true};
	jit::JitMemoryPreparer preparer{registry, provider};
	/* The fake wires itself for its first request, so a larger one is smaller
	 * than the region. */
	expect(preparer.prepare(pair.total / 2, pair.executors, per_executor) ==
			jit::JitMemoryStatus::ready,
		"the smaller budget was not prepared");
	jit::JitCacheRegistry other{true};
	jit::JitMemoryPreparer larger{other, provider};
	expect(larger.prepare(pair.total, pair.executors, per_executor) ==
			jit::JitMemoryStatus::failed,
		"a region too small for the budget served it");
	expect(!other.committed().has_value() && !other.acquire(),
		"a preparation that failed committed a budget");
	expect(larger.prepare(0, pair.executors, per_executor) ==
				jit::JitMemoryStatus::failed &&
			larger.prepare(pair.total, 0, per_executor) ==
				jit::JitMemoryStatus::failed &&
			larger.prepare(pair.total, jit::maximum_executors + 1, per_executor) ==
				jit::JitMemoryStatus::failed,
		"an invalid budget was prepared for");
}

/* What the registry commits, repeats and admits. */
void the_registry_commits_a_budget_with_its_region_and_admits_engines_after()
{
	const Pair pair{272 * mib, 4};
	const auto plan = jit::process_jit_cache_plan(pair.total, pair.executors, per_executor);
	const auto &geometry = plan.geometry;
	const auto needed = geometry.executable_bytes();
	expect(geometry.valid() && needed != 0, "the budget has no geometry");

	jit::JitCacheRegistry registry{true};
	expect(!registry.acquire() && !registry.committed().has_value(),
		"an engine was admitted before a budget was committed");
	/* A budget on its own is published and not committed. */
	expect(registry.publish(pair.total, pair.executors, per_executor) &&
			registry.publish(pair.total, pair.executors, per_executor) &&
			!registry.publish(pair.total, pair.executors + 1, per_executor),
		"the budget was not published once");
	expect(!registry.committed().has_value() && !registry.acquire(),
		"a published budget is a committed one");
	/* A region too small commits nothing. */
	expect(!registry.commit(needed - 1, pair.total, pair.executors, per_executor) &&
			!registry.commit(0, pair.total, pair.executors, per_executor) &&
			!registry.committed().has_value(),
		"a region too small for the budget was committed");
	expect(!registry.commit(needed, pair.total, pair.executors + 1, per_executor) &&
			!registry.commit(needed, 0, pair.executors, per_executor),
		"another budget was committed over the published one");
	expect(registry.commit(needed + 16 * 1024, pair.total, pair.executors,
			per_executor),
		"the budget was not committed with its region");
	const auto committed = registry.committed();
	expect(committed.has_value() && committed->region_bytes == needed + 16 * 1024 &&
			committed->geometry == geometry && committed->store_bytes == plan.store_bytes,
		"the commit does not hold the actual region and complete cache plan");
	/* An identical repeat changes nothing, a different budget fails. */
	expect(registry.commit(needed, pair.total, pair.executors, per_executor) &&
			registry.committed()->region_bytes == needed + 16 * 1024 &&
			!registry.commit(needed, pair.total, pair.executors + 1, per_executor),
		"a repeated commit changed the commit");
	/* Admission is the committed budget's executors, and a place comes back. */
	for (unsigned engine = 0; engine < pair.executors; ++engine)
		expect(registry.acquire(), "an engine within the executors was refused");
	expect(!registry.acquire(), "an engine past the executors was admitted");
	registry.release();
	expect(registry.acquire() && !registry.acquire(),
		"a place was not given back");
	for (unsigned engine = 0; engine < pair.executors + 4; ++engine)
		registry.release();
	expect(registry.acquire(), "releases past the admitted took places away");
}

void a_macos_registry_funds_the_store_without_publishing_geometry()
{
	jit::JitCacheRegistry registry{false};
	expect(registry.publish(400 * mib, 6, per_executor) &&
			!registry.committed() && registry.commit(0, 400 * mib, 6, per_executor),
		"the Mac registry cannot publish or commit geometry");
	unsigned admitted = 0;
	for (unsigned engine = 0; engine < 7; ++engine)
		admitted += registry.acquire();
	expect(admitted == 7, "a funded Mac launch capped the executors");
	auto *store = registry.store();
	expect(store != nullptr, "a funded Mac launch did not get a store");
	registry.end_run();
	const bool late = registry.acquire();
	expect(late && store == registry.store(), "store retirement closed Mac admission");
	for (unsigned engine = 0; engine < admitted + late; ++engine)
		registry.release();
	expect(registry.publish(88 * mib, 6, per_executor) && !registry.committed() &&
			registry.store() == nullptr,
		"an unfunded Mac launch inherited the preceding plan");
}

} // namespace

int main()
{
	two_preparations_with_different_counts_keep_the_budget_the_region_was_wired_for();
	two_identical_preparations_never_answer_ready_before_prepared_for_agrees();
	a_debugger_that_is_not_there_leaves_nothing_behind();
	a_preparation_that_does_not_succeed_commits_nothing();
	the_registry_commits_a_budget_with_its_region_and_admits_engines_after();
	a_macos_registry_funds_the_store_without_publishing_geometry();
	if (failures != 0) {
		std::printf("%d failures\n", failures);
		return 1;
	}
	std::puts("x86-64 JIT preparation: ok");
	return 0;
}
