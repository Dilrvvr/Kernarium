// SPDX-License-Identifier: GPL-2.0-or-later
#include "shared_mutex_contract.hpp"
#include "slotted_shared_mutex.hpp"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <mutex>
#include <set>
#include <shared_mutex>
#include <thread>
#include <vector>

namespace {

using uml::memory::SlottedSharedMutex;
using uml::testing::shared_mutex_contract::expect;

constexpr const char *lock_name = "slotted shared mutex";

/* Threads that run at once count in slots of their own, so their readers
 * touch no common line: that is what the lock is for. */
[[nodiscard]] bool live_threads_take_separate_slots()
{
	constexpr unsigned threads = 8;
	std::mutex mutex;
	std::set<std::size_t> slots;
	std::atomic<unsigned> arrived{};
	std::vector<std::thread> running;
	for (unsigned index = 0; index < threads; ++index) {
		running.emplace_back([&] {
			const auto slot = SlottedSharedMutex::thread_slot();
			{
				std::lock_guard lock{mutex};
				slots.insert(slot);
			}
			/* Stay alive until every thread has its slot. */
			arrived.fetch_add(1);
			(void)uml::testing::waitUntil(
				[&] { return arrived.load() == threads; },
				std::chrono::seconds{10});
		});
	}
	for (auto &thread : running)
		thread.join();
	return expect(lock_name, slots.size() == threads,
		"two live threads shared a reader slot");
}

/* With no writer about, a second shared hold on one thread counts in the same
 * slot, and a writer waits for both releases. The lock is not recursive: a
 * writer that marked the slot between the two holds would wait for the first
 * while the second waited for it. */
[[nodiscard]] bool two_uncontended_holds_count_twice()
{
	SlottedSharedMutex mutex;
	const auto before = SlottedSharedMutex::thread_slot();
	mutex.lock_shared();
	mutex.lock_shared();
	const bool same_slot = SlottedSharedMutex::thread_slot() == before;
	mutex.unlock_shared();
	const bool kept_out = !mutex.try_lock();
	mutex.unlock_shared();
	const bool admitted = mutex.try_lock();
	if (admitted)
		mutex.unlock();
	return expect(lock_name, same_slot, "a thread changed its slot") &&
		expect(lock_name, kept_out,
			"a writer entered beside a second hold") &&
		expect(lock_name, admitted, "a writer was refused a free lock");
}

/* Threads past the slot count share slots. Two holders in one slot are two
 * readers, and the writer waits for both. */
[[nodiscard]] bool threads_that_share_a_slot_both_hold()
{
	SlottedSharedMutex mutex;
	std::atomic<bool> release_first{false};
	std::atomic<bool> first_holds{false};
	std::atomic<std::size_t> first_slot{SlottedSharedMutex::slot_count};
	std::thread first{[&] {
		first_slot.store(SlottedSharedMutex::thread_slot());
		std::shared_lock hold{mutex};
		first_holds.store(true);
		(void)uml::testing::waitUntil(
			[&] { return release_first.load(); },
			std::chrono::seconds{10});
	}};
	const bool first_ready = uml::testing::waitUntil(
		[&] { return first_holds.load(); }, std::chrono::seconds{10});

	/* Each new thread takes the next slot; within one round of them one
	 * lands on the first thread's. */
	bool shared_slot = false;
	bool kept_out_by_both = false;
	bool kept_out_by_first = false;
	for (std::size_t round = 0;
	     first_ready && !shared_slot &&
	     round <= SlottedSharedMutex::slot_count; ++round) {
		std::thread probe{[&] {
			if (SlottedSharedMutex::thread_slot() != first_slot.load())
				return;
			shared_slot = true;
			mutex.lock_shared();
			kept_out_by_both = !mutex.try_lock();
			mutex.unlock_shared();
			kept_out_by_first = !mutex.try_lock();
		}};
		probe.join();
	}
	release_first.store(true);
	first.join();
	const bool admitted = mutex.try_lock();
	if (admitted)
		mutex.unlock();
	return expect(lock_name, first_ready, "the first holder never started") &&
		expect(lock_name, shared_slot, "no thread landed on a used slot") &&
		expect(lock_name, kept_out_by_both,
			"a writer entered beside two holders of one slot") &&
		expect(lock_name, kept_out_by_first,
			"one holder's release freed the other's hold") &&
		expect(lock_name, admitted, "a writer was refused a free lock");
}

/* A writer marks every slot before it looks for readers. One refused by a
 * reader on another thread takes its marks back, so readers on every other
 * slot are admitted at once, and a writer that holds the lock turns them away
 * only until it unlocks. */
[[nodiscard]] bool a_refused_writer_leaves_readers_admitted()
{
	SlottedSharedMutex mutex;
	std::atomic<bool> holding{};
	std::atomic<bool> release{};
	std::thread reader{[&] {
		mutex.lock_shared();
		holding.store(true);
		(void)uml::testing::waitUntil([&] { return release.load(); },
			std::chrono::seconds{10});
		mutex.unlock_shared();
	}};
	(void)uml::testing::waitUntil([&] { return holding.load(); },
		std::chrono::seconds{10});
	const bool refused = !mutex.try_lock();
	const bool admitted_after_refusal = mutex.try_lock_shared();
	if (admitted_after_refusal)
		mutex.unlock_shared();
	release.store(true);
	reader.join();

	mutex.lock();
	bool turned_away = true;
	std::thread probe{[&] {
		turned_away = !mutex.try_lock_shared();
		if (!turned_away)
			mutex.unlock_shared();
	}};
	probe.join();
	mutex.unlock();
	const bool admitted_after_unlock = mutex.try_lock_shared();
	if (admitted_after_unlock)
		mutex.unlock_shared();
	return expect(lock_name, holding.load(), "the reader never started") &&
		expect(lock_name, refused, "a writer entered beside a reader") &&
		expect(lock_name, admitted_after_refusal,
			"a refused writer left readers turned away") &&
		expect(lock_name, turned_away,
			"a reader entered beside a writer") &&
		expect(lock_name, admitted_after_unlock,
			"an unlocked writer left readers turned away");
}

/* A blocking writer waits for a reader on any slot, the last included: it
 * enters only once the reader has released. A writer that skipped the
 * reader's slot while draining would enter at once. */
[[nodiscard]] bool a_blocking_writer_waits_for_the_last_slot()
{
	constexpr auto last = SlottedSharedMutex::slot_count - 1;
	SlottedSharedMutex mutex;
	std::atomic<std::size_t> probe_slot{SlottedSharedMutex::slot_count};
	std::atomic<bool> holding{false};
	std::atomic<bool> release{false};
	std::atomic<bool> released{false};
	const auto hold_on_the_last_slot = [&] {
		const auto slot = SlottedSharedMutex::thread_slot();
		if (slot != last) {
			probe_slot.store(slot);
			return;
		}
		mutex.lock_shared();
		holding.store(true);
		probe_slot.store(slot);
		(void)uml::testing::waitUntil([&] { return release.load(); },
			std::chrono::seconds{10});
		released.store(true);
		mutex.unlock_shared();
	};

	/* Each new thread takes the next slot; within one round of them one
	 * lands on the last. */
	std::thread holder;
	for (std::size_t round = 0;
	     !holding.load() && round <= SlottedSharedMutex::slot_count;
	     ++round) {
		probe_slot.store(SlottedSharedMutex::slot_count);
		holder = std::thread{hold_on_the_last_slot};
		(void)uml::testing::waitUntil(
			[&] {
				return probe_slot.load() !=
					SlottedSharedMutex::slot_count;
			},
			std::chrono::seconds{10});
		if (!holding.load())
			holder.join();
	}

	std::atomic<bool> entered{false};
	std::atomic<bool> entered_beside_reader{false};
	std::thread writer;
	if (holding.load()) {
		writer = std::thread{[&] {
			std::lock_guard lock{mutex};
			entered_beside_reader.store(!released.load());
			entered.store(true);
		}};
	}
	/* A writer that missed the reader is in within this time. */
	const bool kept_out = !uml::testing::waitUntil(
		[&] { return entered.load(); }, std::chrono::milliseconds{200});
	release.store(true);
	const bool entered_after_release = uml::testing::waitUntil(
		[&] { return entered.load(); }, std::chrono::seconds{10});
	if (holder.joinable())
		holder.join();
	if (writer.joinable())
		writer.join();
	return expect(lock_name, holding.load(), "no thread held the last slot") &&
		expect(lock_name, kept_out && !entered_beside_reader.load(),
			"a writer entered beside a reader on the last slot") &&
		expect(lock_name, entered_after_release,
			"a writer stayed out after the last reader left");
}

/* A caller that keeps its thread's slot takes and releases a hold with it,
 * and a writer stays out until that release. */
[[nodiscard]] bool a_hold_with_a_kept_slot_turns_a_writer_away()
{
	SlottedSharedMutex mutex;
	const auto slot = SlottedSharedMutex::thread_slot();
	mutex.lock_shared(slot);
	const bool refused = !mutex.try_lock();
	mutex.unlock_shared(slot);
	const bool admitted = mutex.try_lock();
	if (admitted)
		mutex.unlock();
	return expect(lock_name, refused,
		       "a writer entered beside a hold with a kept slot") &&
		expect(lock_name, admitted,
			"a writer stayed out after a kept-slot hold left");
}

} // namespace

int main()
{
	using namespace uml::testing::shared_mutex_contract;
	const bool passed =
		writers_exclude_readers_and_each_other<SlottedSharedMutex>(
			lock_name) &&
		readers_hold_the_lock_together<SlottedSharedMutex>(lock_name) &&
		a_waiting_writer_is_not_starved<SlottedSharedMutex>(lock_name) &&
		live_threads_take_separate_slots() &&
		two_uncontended_holds_count_twice() &&
		threads_that_share_a_slot_both_hold() &&
		a_refused_writer_leaves_readers_admitted() &&
		a_blocking_writer_waits_for_the_last_slot() &&
		a_hold_with_a_kept_slot_turns_a_writer_away();
	return passed ? 0 : 1;
}
