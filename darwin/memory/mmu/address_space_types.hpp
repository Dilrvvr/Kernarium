// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "backing_slots.hpp"
#include "../domain_heap.hpp"
#include "fill_index.hpp"
#include "frame_accounting.hpp"
#include "mapped_backing.hpp"
#include "uml_darwin_static_mmu.h"
#include "word_shared_mutex.hpp"
#include "page_index.hpp"

#include <atomic>
#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <new>
#include <shared_mutex>
#include <span>
#include <type_traits>
#include <unordered_map>
#include <vector>

namespace uml::memory {

/* The batch planning index is keyed by guest page address. */
using GuestPageHash = PageAddressHash;

struct Mapping final {
	std::shared_ptr<MappedBacking> backing;
	std::uint64_t offset;
	int fd;
	int protection;
	bool guest_code;
	bool guest_writable;
	/* The kernel's fact that the page belongs to a file system that cannot
	 * change under the guest (meaningful only with guest_code). It belongs to
	 * the mapping: a mapping of the same frame without it never shares. */
	bool guest_immutable;
};

struct AddressSpaceLifetime final {
	std::atomic_bool retired{};
};

struct CodeChangeRecord final {
	std::atomic_uint64_t sequence{};
	std::atomic_uint64_t address{};
	std::atomic_uint64_t length{};
};

class CodeChangeRing final {
public:
#if DARWIN_UML_X86_64_JIT || (DARWIN_UML_X86_64_GUEST && UML_MEMORY_ALLOCATION_TESTING)
	static constexpr std::size_t capacity = DARWIN_UML_STATIC_X86_CODE_CHANGE_CAPACITY;
#else
	static constexpr std::size_t capacity = 1024;
#endif

	CodeChangeRing()
		: storage_{static_cast<std::byte *>(
			  HeapRegion::instance().take(storage_bytes, DomainHeap::vm_tag))}
	{
		if (storage_ == nullptr)
			throw std::bad_alloc{};
	}

	~CodeChangeRing() { HeapRegion::instance().give(storage_, storage_bytes); }
	CodeChangeRing(const CodeChangeRing &) = delete;
	CodeChangeRing &operator=(const CodeChangeRing &) = delete;

	/* Commit object lifetimes only in the Apple host page being written.
	 * Readers and competing writers may conservatively miss a record
	 * while the first writer initializes that page. */
	[[nodiscard]] CodeChangeRecord *record(std::size_t index, bool write) noexcept
	{
		const auto page = index / records_per_page;
		auto *bytes = storage_ + page * host_page_bytes;
		auto &state = states_[page];
		auto phase = state.load(std::memory_order_acquire);
		if (phase == cold && write &&
		    state.compare_exchange_strong(phase, initializing, std::memory_order_acq_rel)) {
			new (bytes) Page{};
			state.store(ready, std::memory_order_release);
			phase = ready;
		}
		if (phase != ready)
			return nullptr;
		return &(*std::launder(reinterpret_cast<Page *>(bytes)))[
			index % records_per_page];
	}

#if UML_MEMORY_ALLOCATION_TESTING
	[[nodiscard]] std::span<const std::byte> mapped_bytes_for_testing() const noexcept
	{
		return {storage_, storage_bytes};
	}
#endif

private:
	static constexpr std::size_t host_page_bytes = 16U * 1024U;
	static constexpr std::size_t records_per_page =
		host_page_bytes / sizeof(CodeChangeRecord);
	static constexpr std::size_t pages =
		(capacity + records_per_page - 1) / records_per_page;
	static constexpr std::size_t storage_bytes = pages * host_page_bytes;
	using Page = std::array<CodeChangeRecord, records_per_page>;
	static_assert(std::is_trivially_destructible_v<Page>);
	enum Phase : std::uint8_t { cold, initializing, ready };
	std::byte *const storage_;
	std::array<std::atomic<Phase>, pages> states_{};
};

struct GenerationState final {
#if DARWIN_UML_X86_64_GUEST
	/* Creating the history and assigning the accounting alias can fail. */
	GenerationState(std::shared_ptr<DomainHeap> domain_heap,
		std::shared_ptr<FrameAccountingDomain> frame_domain,
		std::uint64_t generation)
		: heap{std::move(domain_heap)}, fill_index{heap.get()},
		  accounting{std::move(frame_domain), *this, generation}
	{
	}
#else
	GenerationState() = default;
	explicit GenerationState(std::shared_ptr<DomainHeap> domain_heap)
		: heap{std::move(domain_heap)}, fill_index{heap.get()}
	{
	}
#endif
	/* The domain's heap holds the fill index's nodes and the mapping history,
	 * so a retired domain gives that bookkeeping back to the host whole. It is
	 * declared first: it outlives everything allocated from it. */
	std::shared_ptr<DomainHeap> heap;
	mutable WordSharedMutex mappings_mutex;
	/* Every page the generation maps, as one word each, which the lock-free
	 * fill of an entered context reads, and the backings the words' slots
	 * name. */
	FillIndex fill_index;
	BackingSlots backings;
	/* The pages mapped. */
	std::size_t mapped_pages{};
	std::atomic_uint64_t mapping_changes{1};
	std::atomic_uint64_t code_changes{1};
	std::atomic_uint64_t invalidation_epoch{};
	std::atomic_uint64_t execution_interrupts{};
	std::atomic_uint64_t execution_gate{};
	std::atomic_bool retired{};
	std::shared_ptr<AddressSpaceLifetime> address_space_lifetime;
	struct MappingChange final {
		std::uint64_t sequence;
		std::uint64_t address;
		std::uint64_t length;
	};
	std::deque<MappingChange, DomainAllocator<MappingChange>> mapping_history{
		DomainAllocator<MappingChange>{heap.get()}};
	/* Which bytes each code change touched. A reader only a few changes
	 * behind retires exactly the translations covering them instead of every
	 * translation it holds.
	 *
	 * The records are a sequence-stamped ring rather than a locked queue: a
	 * writer is a guest code write inside translated execution, so it cannot
	 * afford a lock every vCPU contends for, and a reader that finds the stamp
	 * it wanted missing or moved simply retires everything, which is the
	 * answer it would have had without a history at all. The stamp holds the
	 * sequence of a sealed record, 0 before the first one, or
	 * code_change_claimed while a writer holds the record. The fields are
	 * relaxed atomics because a reader copies them while the next lap's writer
	 * may store them; the stamp read after the copy is what accepts or
	 * rejects it, and the atomics are what make the rejected copy no data
	 * race.
	 */
	CodeChangeRing code_history{};
#if DARWIN_UML_X86_64_GUEST
	/* The generation's writer locations (frame_accounting.hpp), guarded by
	 * the mapping lock. */
	StateAccounting accounting;
#if UML_MEMORY_ALLOCATION_TESTING
	/* Exercise the x86-only publication rule in the mixed-ISA unit build. */
	bool filter_mapping_code_changes_for_testing{};
#endif
#endif
};

/* The bridge's own type, so the history is written straight into a caller's
 * buffer of it. */
using CodeChangeRange = darwin_uml_static_code_change;

/* The record is three words, lock-free, as it was when the fields were plain. */
static_assert(sizeof(CodeChangeRecord) ==
	3 * sizeof(std::uint64_t) &&
	alignof(CodeChangeRecord) == alignof(std::uint64_t) &&
	std::atomic_uint64_t::is_always_lock_free,
	"the code change record keeps its size and layout");

[[nodiscard]] inline std::size_t code_change_index(std::uint64_t sequence) noexcept
{
	return sequence & (CodeChangeRing::capacity - 1U);
}

static_assert((CodeChangeRing::capacity & (CodeChangeRing::capacity - 1U)) == 0,
	"the ring index masks the sequence");

/* The record protocol. A publication reserves its sequences, then claims,
 * fills and seals one record for each, so a reader either sees the whole
 * record or sees a stamp that is not the one it asked for. A stale record
 * cannot impersonate a live one: sequences never repeat, and the ring index is
 * the sequence itself.
 *
 * A record has one writer at a time. The claim is a compare-and-swap of the
 * stamp from a sealed older sequence (or the zero of a record never written)
 * to code_change_claimed, which no sequence equals. A writer that was reserved
 * a whole lap before a newer one finds a newer stamp, or a claim, and loses:
 * it writes nothing, so it can neither overwrite the newer record nor have its
 * own fields read under the newer stamp.
 *
 * A lost record is never stamped, so a reader that needs it finds another
 * stamp and retires everything, which is the answer it has when no history
 * exists. Only a reader more than a lap behind could need the record of a
 * writer that lost to a newer stamp, and the counter already sent it to retire
 * everything. The reservation precedes the claim, so the counter says a change
 * happened whether or not its record was kept. Nothing waits: a writer that
 * finds the record claimed loses, which costs the readers of its range only a
 * whole-space answer. */
inline constexpr std::uint64_t code_change_claimed = ~std::uint64_t{0};

[[nodiscard]] inline std::uint64_t reserve_code_changes(
	std::atomic_uint64_t &changes, std::size_t count) noexcept
{
	return changes.fetch_add(count, std::memory_order_acq_rel) + 1;
}

/* Claim, fill and seal are the steps of one record, in that order; fill and
 * seal belong to the writer whose claim succeeded. */
[[nodiscard]] inline bool claim_code_change(
	CodeChangeRing &ring, std::uint64_t sequence) noexcept
{
	auto *record = ring.record(code_change_index(sequence), true);
	if (record == nullptr)
		return false;
	auto stamp = record->sequence.load(std::memory_order_relaxed);
	while (stamp != code_change_claimed && stamp < sequence) {
		if (record->sequence.compare_exchange_weak(stamp,
			code_change_claimed, std::memory_order_acquire,
			std::memory_order_relaxed)) {
			/* The claim is visible before any field is written. */
			std::atomic_thread_fence(std::memory_order_release);
			return true;
		}
	}
	return false;
}

inline void fill_code_change(CodeChangeRing &ring, std::uint64_t sequence,
	const CodeChangeRange &range) noexcept
{
	auto &record = *ring.record(code_change_index(sequence), false);
	record.address.store(range.address, std::memory_order_relaxed);
	record.length.store(range.length, std::memory_order_relaxed);
}

inline void seal_code_change(
	CodeChangeRing &ring, std::uint64_t sequence) noexcept
{
	ring.record(code_change_index(sequence), false)->sequence.store(
		sequence, std::memory_order_release);
}

/* Whether the record of a reserved sequence was kept. */
inline bool publish_reserved_code_change(CodeChangeRing &ring,
	std::uint64_t sequence, const CodeChangeRange &range) noexcept
{
	if (!claim_code_change(ring, sequence))
		return false;
	fill_code_change(ring, sequence, range);
	seal_code_change(ring, sequence);
	return true;
}

inline void publish_code_changes(std::atomic_uint64_t &changes,
	CodeChangeRing &ring, std::span<const CodeChangeRange> ranges) noexcept
{
	if (ranges.empty())
		return;
	const auto first = reserve_code_changes(changes, ranges.size());
	for (std::size_t index = 0; index < ranges.size(); ++index)
		(void)publish_reserved_code_change(ring, first + index,
			ranges[index]);
}

inline void publish_code_changes(GenerationState &state,
	std::span<const CodeChangeRange> ranges) noexcept
{
	publish_code_changes(state.code_changes, state.code_history, ranges);
}

inline void publish_code_change(GenerationState &state,
	std::uint64_t address, std::uint64_t length) noexcept
{
	const CodeChangeRange range{address, length};
	publish_code_changes(state, {&range, 1});
}

/* A batch too wide to describe advances the counter and stamps nothing, which
 * tells every reader of that span to retire everything exactly once. */
inline void publish_untracked_code_changes(
	GenerationState &state, std::size_t count) noexcept
{
	if (count != 0)
		state.code_changes.fetch_add(count, std::memory_order_release);
}

/* The ranges changed after `sequence`, or -1 when the ring no longer describes
 * that whole span and the caller has to retire everything. */
[[nodiscard]] inline int code_changes_since(
	const std::atomic_uint64_t &changes, CodeChangeRing &ring,
	std::uint64_t sequence, CodeChangeRange *output, std::size_t capacity,
	std::uint64_t *current_sequence) noexcept
{
	const auto current = changes.load(std::memory_order_acquire);
	if (current_sequence != nullptr)
		*current_sequence = current;
	if (sequence >= current)
		return 0;
	if (current - sequence > capacity ||
	    current - sequence > CodeChangeRing::capacity)
		return -1;
	std::size_t count = 0;
	for (auto wanted = sequence + 1; wanted <= current; ++wanted) {
		auto *record = ring.record(code_change_index(wanted), false);
		if (record == nullptr ||
		    record->sequence.load(std::memory_order_acquire) != wanted)
			return -1;
		const CodeChangeRange range{
			record->address.load(std::memory_order_relaxed),
			record->length.load(std::memory_order_relaxed)};
		std::atomic_thread_fence(std::memory_order_acquire);
		if (record->sequence.load(std::memory_order_relaxed) != wanted)
			return -1;
		output[count++] = range;
	}
	return static_cast<int>(count);
}

[[nodiscard]] inline int code_changes_since(GenerationState &state,
	std::uint64_t sequence, CodeChangeRange *output, std::size_t capacity,
	std::uint64_t *current_sequence) noexcept
{
	return code_changes_since(state.code_changes, state.code_history,
		sequence, output, capacity, current_sequence);
}

struct MappingOperation final {
	bool map;
	std::uint64_t address;
	std::uint64_t length;
	Mapping mapping;
};

struct MappingBatch final {
	const void *address_space{};
	unsigned depth{};
	std::unordered_map<int, std::shared_ptr<MappedBacking>> backings;
	std::vector<MappingOperation> operations;
	std::uint64_t generation{};
	std::uint64_t invalidation_epoch{};
	std::shared_ptr<GenerationState> state;
};

/* A Linux page-table walker binds its thread to one generation for the walk.
 * The binding keeps the state alive and spares the batch a second lookup; it
 * does not exclude other walkers.  Walkers of one generation run together, and
 * the invalidation epoch a batch is published under is what orders them
 * against a change to the page tables they sampled. */
struct ActiveWalker final {
	const void *address_space{};
	std::uint64_t generation{};
	std::shared_ptr<GenerationState> state;
};

struct ActiveGeneration final {
	const void *address_space{};
	std::uint64_t generation{};
	std::shared_ptr<GenerationState> state;
};

struct GenerationReference final {
	std::shared_ptr<GenerationState> owner;
	GenerationState *state{};
};

/* One generation's translated run, which begin and end bracket on one thread.
 * While entered it is the thread's entered context (address_space.cpp): the
 * generation the guest instructions the thread runs belong to, whichever
 * generation the thread last activated. `previous_entered` is the context it
 * replaced there, which a nested run gets back. */
struct ExecutionContext final {
	std::shared_ptr<GenerationState> state;
	std::uint64_t generation{};
	std::uint64_t execution_interrupts{};
	bool entered{};
	ExecutionContext *previous_entered{};
};

} // namespace uml::memory
