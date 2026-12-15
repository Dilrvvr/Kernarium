// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "../domain_heap.hpp"
#include "page_index.hpp"

#include <array>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <memory>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#ifndef UML_MEMORY_ALLOCATION_TESTING
#define UML_MEMORY_ALLOCATION_TESTING 0
#endif

namespace uml::memory {

namespace testing {
struct NativeDirectSyncAccess;
}

/* The owning space serializes advance() and remember() with its slot mutex.
 * Readers only touch these atomics. Slot addresses fit in 48 bits and have
 * at least 12 low zero bits. */
template<unsigned EpochBits>
class NativeDirectSyncCache final {
	static_assert(EpochBits > 0 && EpochBits <= 28);
	static_assert(std::atomic<std::uint64_t>::is_always_lock_free);
	static constexpr auto epoch_mask = (std::uint64_t{1} << EpochBits) - 1;
	static constexpr std::size_t entries = 4096;

public:
	void advance() noexcept
	{
		const auto next = epoch_.load(std::memory_order_relaxed) + 1;
		if ((next & epoch_mask) == 0)
			for (auto &entry : slots_)
				entry.store(0, std::memory_order_relaxed);
		/* Publish the cleared table before reusing a tag. Acquire ordering
		 * keeps the subsequent slot changes after invalidation. */
		epoch_.fetch_add(1, std::memory_order_acq_rel);
	}

	void remember(std::uintptr_t slot, unsigned host_page_shift) noexcept
	{
		if (!eligible(slot))
			return;
		const auto epoch = epoch_.load(std::memory_order_relaxed);
		slots_[(slot >> host_page_shift) % entries].store(word(slot, epoch),
			std::memory_order_release);
	}

	[[nodiscard]] bool contains(std::uintptr_t slot,
		unsigned host_page_shift) const noexcept
	{
		if (!eligible(slot))
			return false;
		const auto epoch = epoch_.load(std::memory_order_acquire);
		const auto entry = slots_[(slot >> host_page_shift) % entries].load(
			std::memory_order_acquire);
		/* A published entry is a verdict reached under the mutex. The
		 * full epoch check also rejects a reader that overlaps tag reuse. */
		return entry == word(slot, epoch) &&
			epoch_.load(std::memory_order_acquire) == epoch;
	}

private:
	[[nodiscard]] static bool eligible(std::uintptr_t slot) noexcept
	{
		return slot != 0 && slot < (std::uintptr_t{1} << 48);
	}

	[[nodiscard]] static std::uint64_t word(std::uintptr_t slot,
		std::uint64_t epoch) noexcept
	{
		return (slot >> 12) | ((epoch & epoch_mask) << 36);
	}

	std::atomic<std::uint64_t> epoch_{};
	std::array<std::atomic<std::uint64_t>, entries> slots_{};
};

/* Every native index is keyed by a host page or slot address, and takes its
 * nodes from the heap of the unit that owns it. */
using PageAddressSet = std::unordered_set<std::uintptr_t, PageAddressHash,
	std::equal_to<std::uintptr_t>, DomainAllocator<std::uintptr_t>>;
template <typename Value>
using PageAddressMap =
	std::unordered_map<std::uintptr_t, Value, PageAddressHash,
		std::equal_to<std::uintptr_t>,
		DomainAllocator<std::pair<const std::uintptr_t, Value>>>;

class NativeAddressSpace final {
public:
	NativeAddressSpace() noexcept;
	~NativeAddressSpace();
	int map_direct(std::uintptr_t address, int fd, std::uint64_t offset,
		std::uint64_t length, int protection);
	int protect_direct(
		std::uintptr_t address, std::uint64_t length, int protection);
	int unmap_direct(std::uintptr_t address, std::uint64_t length);
	int flush_direct(std::uintptr_t address, std::uint64_t length);
	/* Validate a direct range, using a cached verdict for a single slot.
	 * Return 1 when a shadow holds part of the range. */
	int sync_direct_unless_shadow(
		std::uintptr_t address, std::uint64_t length) const;
	int retry_direct(std::uintptr_t address, bool execute, bool write) const;
	void retire() noexcept;
	[[nodiscard]] static bool needs_shadow(
		std::uintptr_t address, std::uint64_t offset,
		std::uint64_t length) noexcept;
	[[nodiscard]] bool contains_shadow(
		std::uintptr_t address, std::uint64_t length) const;
	int map(std::uintptr_t address, int fd, std::uint64_t offset,
		std::uint64_t length, int protection);
	int publish_backing(int fd, std::uint64_t offset, std::uint64_t length);
	int protect(std::uintptr_t address, std::uint64_t length,
		    int protection);
	int unmap(std::uintptr_t address, std::uint64_t length);
	int flush(std::uintptr_t address, std::uint64_t length);
	int refresh(std::uintptr_t address, std::uint64_t length);
	int reload_from_backing(std::uintptr_t address, std::uint64_t length);
	int retry(std::uintptr_t address, bool execute, bool write) const;
	/* Keep the class definition identical in production and allocation-test
	 * translation units.  The definitions exist only in the separately built
	 * test variant, so ordinary products still expose no test symbols or work. */
	[[nodiscard]] std::size_t mapping_count_for_testing() const noexcept;
	[[nodiscard]] std::size_t materialized_slot_count_for_testing() const
		noexcept;
	[[nodiscard]] std::size_t direct_mapping_count_for_testing() const
		noexcept;
	/* Whether a mapping's page copy is zero once the mapping is destroyed. */
	[[nodiscard]] static bool mapping_clears_its_page_copy_for_testing()
		noexcept;

private:
	friend struct testing::NativeDirectSyncAccess;

	class WriterGuard;
	class ReaderGuard;

	class SlotMutex final {
		friend class WriterGuard;
		friend class ReaderGuard;

		void lock() const { mutex_.lock(); }
		void unlock() const noexcept { mutex_.unlock(); }

		mutable std::mutex mutex_;
	};

	class WriterGuard final {
	public:
		explicit WriterGuard(NativeAddressSpace &space);
		~WriterGuard();
		WriterGuard(const WriterGuard &) = delete;
		WriterGuard &operator=(const WriterGuard &) = delete;

	private:
		NativeAddressSpace &space_;
	};

	class ReaderGuard final {
	public:
		/* The const receiver and copied result keep the locked observation
		 * inside the guard. */
		template<auto Read, typename... Args>
		[[nodiscard]] static auto read(const NativeAddressSpace &space,
			Args &&...args)
		{
			static_assert(std::is_integral_v<decltype(
				(space.*Read)(std::forward<Args>(args)...))>);
			const ReaderGuard guard{space.slot_mutex_};
			return (space.*Read)(std::forward<Args>(args)...);
		}

		ReaderGuard(const ReaderGuard &) = delete;
		ReaderGuard &operator=(const ReaderGuard &) = delete;

	private:
		explicit ReaderGuard(const SlotMutex &mutex) : mutex_{mutex}
		{
			mutex_.lock();
		}
		~ReaderGuard() { mutex_.unlock(); }

		const SlotMutex &mutex_;
	};

	int sync_direct_locked(std::uintptr_t address, std::uint64_t length) const;
	int retry_direct_locked(std::uintptr_t address, bool execute, bool write) const;
	int retry_locked(std::uintptr_t address, bool execute, bool write) const;
	[[nodiscard]] std::size_t mapping_count_locked() const noexcept;
	[[nodiscard]] std::size_t materialized_slot_count_locked() const noexcept;
	[[nodiscard]] std::size_t direct_mapping_count_locked() const noexcept;

	[[nodiscard]] bool cached_direct_range(
		std::uintptr_t address, std::uint64_t length) const noexcept;
	struct BackingIdentity final {
		std::uint64_t device;
		std::uint64_t inode;

		[[nodiscard]] bool operator==(
			const BackingIdentity &) const noexcept = default;
	};

	struct BackingPageKey final {
		BackingIdentity identity;
		std::uint64_t offset;

		[[nodiscard]] bool operator==(
			const BackingPageKey &) const noexcept = default;
	};

	struct BackingPageKeyHash final {
		[[nodiscard]] std::size_t operator()(
			const BackingPageKey &key) const noexcept;
	};

	struct Mapping final {
		int fd;
		std::uint64_t offset;
		int protection;
		BackingIdentity identity;
		/* A copy of the guest page as the shadow slot last agreed with its
		 * backing. It dies with the mapping and takes nothing of a guest's
		 * memory with it into freed heap, which a guest that restarts itself
		 * hands to its successor in the same process. */
		std::array<std::byte, 4096> original{};
		bool loaded{};

		~Mapping()
		{
			/* The copy holds guest data only once it is loaded. Darwin has
			 * no explicit_bzero and exposes memset_s only for C11 Annex K;
			 * the empty asm that reads the pointer and clobbers memory is
			 * what stops the compiler from dropping the clear as a dead
			 * store to a dying object. */
			if (!loaded)
				return;
			std::memset(original.data(), 0, original.size());
			__asm__ __volatile__("" : : "r"(original.data()) : "memory");
		}
	};
	struct DirectMapping final {
		int fd;
		std::uint64_t offset;
		int protection;
	};
	struct DirectTransition final {
		std::uintptr_t slot{};
		PageAddressSet::node_type direct_slot;
		PageAddressMap<DirectMapping>::node_type direct_mapping;
		bool converted{};
	};
	struct DirectTransitionGuard final {
		DirectTransitionGuard(
			NativeAddressSpace &owner, std::size_t capacity);
		~DirectTransitionGuard();
		DirectTransitionGuard(const DirectTransitionGuard &) = delete;
		DirectTransitionGuard &operator=(
			const DirectTransitionGuard &) = delete;
		void commit() noexcept { committed = true; }

		NativeAddressSpace &owner;
		std::vector<DirectTransition> transitions;
		bool committed{};
	};

	static int identify_backing(int fd, BackingIdentity &identity) noexcept;
	int convert_direct_slot_to_shadow_locked(std::uintptr_t slot);
	int convert_shadow_slot_to_direct_locked(std::uintptr_t slot, int fd,
		std::uint64_t offset, int protection);
	int ensure_shadow_range_locked(
		std::uintptr_t address, std::uint64_t length,
		DirectTransitionGuard &guard);
	void restore_direct_transitions_locked(
		std::vector<DirectTransition> &transitions) noexcept;
	int ensure_backing_index_locked();
	void erase_backing_index_entry_locked(
		const BackingPageKey &key, std::uintptr_t page) noexcept;
	int flush_page_locked(std::uintptr_t page);
	int flush_slot_locked(std::uintptr_t slot);
	int reconcile_page_locked(std::uintptr_t page);
	int load_page_locked(std::uintptr_t page);
	int reload_page_from_backing_locked(std::uintptr_t page);
	int materialize_slot_locked(std::uintptr_t slot);
	int set_slot_protection_locked(std::uintptr_t slot, int protection);
	int update_slot_protection_locked(std::uintptr_t slot);
	[[nodiscard]] bool contains_shadow_locked(
		std::uintptr_t address, std::uint64_t length) const;
	/* Every index below takes its nodes from this heap, which retire() gives
	 * back whole. It is declared first so that it outlives them. */
	DomainHeap heap_;
	SlotMutex slot_mutex_;
	mutable NativeDirectSyncCache<28> direct_sync_cache_;
	PageAddressMap<Mapping> mappings_{DomainAllocator<char>{&heap_}};
	std::unordered_multimap<BackingPageKey, std::uintptr_t,
		BackingPageKeyHash, std::equal_to<BackingPageKey>,
		DomainAllocator<std::pair<const BackingPageKey, std::uintptr_t>>>
		backing_index_{DomainAllocator<char>{&heap_}};
	PageAddressMap<int> slot_protections_{DomainAllocator<char>{&heap_}};
	PageAddressSet materialized_slots_{DomainAllocator<char>{&heap_}};
	PageAddressMap<DirectMapping> direct_mappings_{
		DomainAllocator<char>{&heap_}};
	bool backing_index_ready_{};

	/* Every software mapping of a guest page publishes its backing first, and
	 * almost none of those pages has a shadow alias: two multi-core workloads
	 * published 1.8 million pages and 93 had one.  Asking cost an fstat and
	 * this object's mutex per page, from every vCPU at once.  The filter holds
	 * one hashed bit per backing page that some shadow maps; a clear bit lets
	 * publish_backing() return without either.  Bits are only set while
	 * mappings come and go, so a filter that has outgrown the live mappings is
	 * rebuilt from them, under an odd sequence that sends readers the slow
	 * way.  A reader that finds its bits clear and the sequence unchanged has
	 * published before any alias created later, which the mutex allowed too. */
	static constexpr std::size_t shadow_filter_bits = std::size_t{1} << 20;
	static constexpr std::uint64_t shadow_filter_scan_pages = 64;
	std::array<std::atomic<std::uint64_t>, shadow_filter_bits / 64>
		shadow_filter_{};
	std::atomic<std::uint64_t> shadow_filter_sequence_{};
	std::size_t shadow_filter_population_{};
	[[nodiscard]] static std::size_t shadow_filter_bit(
		std::uint64_t offset) noexcept;
	[[nodiscard]] bool may_alias_shadow(
		std::uint64_t offset, std::uint64_t length) const noexcept;
	void note_shadow_offset_locked(std::uint64_t offset) noexcept;
	void rebuild_shadow_filter_locked() noexcept;
	/* A cache hit is already ordered against retirement by its epoch.
	 * Locked operations check retirement here. The compiler treats errno's
	 * accessor as potentially throwing, so noexcept would add a terminate
	 * handler to its callers. */
	[[nodiscard]] bool refuse_retired_locked() const
	{
		if (!retired_.load(std::memory_order_acquire))
			return false;
		errno = ESHUTDOWN;
		return true;
	}

	PageAddressSet direct_slots_{DomainAllocator<char>{&heap_}};
	std::uint64_t ownership_id_{};
	std::atomic_bool retired_{};
};

[[nodiscard]] std::shared_ptr<NativeAddressSpace>
native_address_space() noexcept;

/* The thread cache keeps the borrow alive through the immediate bridge call. */
[[nodiscard]] NativeAddressSpace *borrow_native_address_space() noexcept;

} // namespace uml::memory
