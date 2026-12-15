// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "word_shared_mutex.hpp"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>

namespace uml::memory {

/* A reader-writer lock for state that every vCPU thread takes in shared mode
 * at every guest entry and that a writer takes only around a run boundary.
 *
 * WordSharedMutex keeps every reader in one word, so each shared acquisition
 * and release moves that word's cache line between the vCPUs. With several
 * vCPUs in a tight system-call loop the line, not the guest, sets the pace,
 * and a vCPU that reaches it more often makes the others slower. Here each
 * thread counts its readers in a slot of its own cache line, and a writer
 * marks every slot. A reader is one atomic add on its own line, which also
 * returns the mark, and one atomic subtract: no shared line and no more
 * barriers than the word's compare-and-swap.
 *
 * A thread keeps one slot for its life; threads past the slot count share
 * slots, which costs only contention. A shared hold is released on the thread
 * that took it, or with the slot it was taken with. The lock is not recursive:
 * a thread that holds it must not take it again, because a writer that marks
 * the slot between the two waits for the first hold while the second waits for
 * the writer.
 *
 * Writers take turns on a flag; the writer that holds it marks every slot,
 * which turns new readers away so that they cannot starve it, and waits for
 * every slot to empty. It meets the standard SharedMutex requirements, so
 * std::shared_lock, std::unique_lock and std::lock_guard work on it unchanged.
 */
class SlottedSharedMutex final {
public:
	static constexpr std::size_t slot_count = 64;

	SlottedSharedMutex() noexcept
	{
#if UML_WORD_SHARED_MUTEX_TSAN
		__tsan_mutex_create(this, __tsan_mutex_not_static);
#endif
	}

	~SlottedSharedMutex()
	{
#if UML_WORD_SHARED_MUTEX_TSAN
		__tsan_mutex_destroy(this, __tsan_mutex_not_static);
#endif
	}

	SlottedSharedMutex(const SlottedSharedMutex &) = delete;
	SlottedSharedMutex &operator=(const SlottedSharedMutex &) = delete;

	void lock() noexcept
	{
#if UML_WORD_SHARED_MUTEX_TSAN
		__tsan_mutex_pre_lock(this, 0);
#endif
		for (unsigned attempt = 0; !take_writer_turn(); ++attempt)
			shared_mutex_backoff(attempt);
		mark_slots();
		for (auto &slot : slots_)
			for (unsigned attempt = 0;
			     slot.state.load(std::memory_order_acquire) != writer_mark;
			     ++attempt)
				shared_mutex_backoff(attempt);
#if UML_WORD_SHARED_MUTEX_TSAN
		__tsan_mutex_post_lock(this, 0, 0);
#endif
	}

	[[nodiscard]] bool try_lock() noexcept
	{
#if UML_WORD_SHARED_MUTEX_TSAN
		__tsan_mutex_pre_lock(this, __tsan_mutex_try_lock);
#endif
		bool locked = take_writer_turn();
		if (locked) {
			mark_slots();
			for (auto &slot : slots_) {
				if (slot.state.load(std::memory_order_acquire) !=
				    writer_mark) {
					release_writer_turn();
					locked = false;
					break;
				}
			}
		}
#if UML_WORD_SHARED_MUTEX_TSAN
		__tsan_mutex_post_lock(this, locked ? __tsan_mutex_try_lock :
			__tsan_mutex_try_lock | __tsan_mutex_try_lock_failed, 0);
#endif
		return locked;
	}

	void unlock() noexcept
	{
#if UML_WORD_SHARED_MUTEX_TSAN
		__tsan_mutex_pre_unlock(this, 0);
#endif
		release_writer_turn();
#if UML_WORD_SHARED_MUTEX_TSAN
		__tsan_mutex_post_unlock(this, 0);
#endif
	}

	void lock_shared() noexcept
	{
		lock_shared(thread_slot());
	}

	/* A shared hold counted in slot `slot_index`, the calling thread's
	 * thread_slot() as a caller with per-thread state of its own keeps it.
	 * The hold is released with the same slot. */
	void lock_shared(std::size_t slot_index) noexcept
	{
#if UML_WORD_SHARED_MUTEX_TSAN
		__tsan_mutex_pre_lock(this, __tsan_mutex_read_lock);
#endif
		/* The add and a writer's mark are read-modify-writes of one word,
		 * so one of them sees the other: the reader sees the mark, or the
		 * writer waits for this count. */
		auto &slot = slots_[slot_index];
		if (slot.state.fetch_add(1, std::memory_order_acquire) & writer_mark)
			[[unlikely]]
			wait_out_writer(slot);
#if UML_WORD_SHARED_MUTEX_TSAN
		__tsan_mutex_post_lock(this, __tsan_mutex_read_lock, 0);
#endif
	}

	[[nodiscard]] bool try_lock_shared() noexcept
	{
#if UML_WORD_SHARED_MUTEX_TSAN
		__tsan_mutex_pre_lock(this,
			__tsan_mutex_read_lock | __tsan_mutex_try_lock);
#endif
		auto &slot = slots_[thread_slot()];
		const bool locked = (slot.state.fetch_add(1,
			std::memory_order_acquire) & writer_mark) == 0;
		if (!locked)
			slot.state.fetch_sub(1, std::memory_order_relaxed);
#if UML_WORD_SHARED_MUTEX_TSAN
		__tsan_mutex_post_lock(this, __tsan_mutex_read_lock |
			(locked ? __tsan_mutex_try_lock :
				__tsan_mutex_try_lock | __tsan_mutex_try_lock_failed), 0);
#endif
		return locked;
	}

	void unlock_shared() noexcept
	{
		unlock_shared(thread_slot());
	}

	void unlock_shared(std::size_t slot_index) noexcept
	{
#if UML_WORD_SHARED_MUTEX_TSAN
		__tsan_mutex_pre_unlock(this, __tsan_mutex_read_lock);
#endif
		slots_[slot_index].state.fetch_sub(1, std::memory_order_release);
#if UML_WORD_SHARED_MUTEX_TSAN
		__tsan_mutex_post_unlock(this, __tsan_mutex_read_lock);
#endif
	}

	/* The slot this thread counts its readers in: threads get consecutive
	 * slots in the order they first take any SlottedSharedMutex. */
	[[nodiscard]] static std::size_t thread_slot() noexcept
	{
		/* Constant-initialized, so a lookup needs no guard. */
		static constinit thread_local std::size_t slot = slot_count;
		if (slot == slot_count) [[unlikely]]
			slot = assign_slot();
		return slot;
	}

private:
	/* A slot's word is its reader count plus this writer's mark. */
	static constexpr std::uint64_t writer_mark = std::uint64_t{1} << 63;

	/* Apple arm64 hosts use 128-byte cache lines. */
	struct alignas(128) Slot final {
		std::atomic<std::uint64_t> state{};
	};
	static_assert(sizeof(Slot) == 128);

	[[gnu::noinline]] static std::size_t assign_slot() noexcept
	{
		static std::atomic<std::size_t> next{};
		return next.fetch_add(1, std::memory_order_relaxed) % slot_count;
	}

	[[nodiscard]] bool take_writer_turn() noexcept
	{
		bool expected = false;
		return !writer_.load(std::memory_order_relaxed) &&
			writer_.compare_exchange_strong(expected, true,
				std::memory_order_acquire, std::memory_order_relaxed);
	}

	void mark_slots() noexcept
	{
		for (auto &slot : slots_)
			slot.state.fetch_or(writer_mark, std::memory_order_relaxed);
	}

	void release_writer_turn() noexcept
	{
		for (auto &slot : slots_)
			slot.state.fetch_and(~writer_mark, std::memory_order_release);
		writer_.store(false, std::memory_order_release);
	}

	[[gnu::noinline]] static void wait_out_writer(Slot &slot) noexcept
	{
		for (unsigned attempt = 0;;) {
			slot.state.fetch_sub(1, std::memory_order_relaxed);
			while (slot.state.load(std::memory_order_acquire) &
			       writer_mark)
				shared_mutex_backoff(attempt++);
			if ((slot.state.fetch_add(1, std::memory_order_acquire) &
			     writer_mark) == 0)
				return;
		}
	}

	std::array<Slot, slot_count> slots_{};
	alignas(128) std::atomic<bool> writer_{false};
};

} // namespace uml::memory
