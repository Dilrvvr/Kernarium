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
#include <bit>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <new>
#include <os/lock.h>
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
	/* The x86-64 JIT keeps its translations when it falls behind the ring,
	 * so this history also marks which guest pages changed. */
	static constexpr std::size_t page_marks = 8192;
#else
	static constexpr std::size_t capacity = 1024;
	static constexpr std::size_t page_marks = 0;
#endif
	/* The marks cover the changes past this sequence. An address space
	 * that changes less never writes, and so never pays for, them. */
	static constexpr std::uint64_t marks_floor = capacity / 2;
	/* A wider change marks every page instead of each of its own. */
	static constexpr std::uint64_t widest_marked_change =
		std::uint64_t{2048} * DARWIN_UML_GUEST_PAGE_SIZE;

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

	/* Whether writers take turns, so that a change is counted only once its
	 * record and marks are written (the record protocol, below). The x86-64
	 * JIT, which keeps the page marks, throws compiled code away at a record
	 * it finds half written; elsewhere nothing is worth making a writer
	 * wait, and a guest's compiler writes code all the time. */
#if UML_MEMORY_ALLOCATION_TESTING
	/* Tests run both forms in one build. */
	bool writers_take_turns = page_marks != 0;
#else
	static constexpr bool writers_take_turns = page_marks != 0;
#endif

	/* The writers' turn, which CodeChangePublication takes. It is a leaf:
	 * nothing else is locked or allocated while it is held. */
	void lock_writers() noexcept { os_unfair_lock_lock(&writers_); }
	void unlock_writers() noexcept { os_unfair_lock_unlock(&writers_); }

	/* From here on the history tells no reader what changed: each one the
	 * count has moved past retires everything. Before the count moves. */
	void lose_history() noexcept
	{
		history_lost_.store(true, std::memory_order_release);
	}
	[[nodiscard]] bool history_lost() const noexcept
	{
		return history_lost_.load(std::memory_order_acquire);
	}

	/* Commit object lifetimes only in the Apple host page being written.
	 * Readers and competing writers may conservatively miss a record
	 * while the first writer initializes that page. */
	[[nodiscard]] CodeChangeRecord *record(std::size_t index, bool write) noexcept
	{
		return element<Page>(index / records_per_page,
			index % records_per_page, write);
	}

	/* Marks the pages of a change, for its writer. */
	void mark(std::uint64_t address, std::uint64_t length,
		std::uint64_t sequence) noexcept
	{
		if constexpr (page_marks != 0) {
			if (length == 0 || length > widest_marked_change) {
				all_marked_.store(sequence, std::memory_order_relaxed);
				return;
			}
			if (sequence <= marks_floor)
				return;
			const auto first = address / DARWIN_UML_GUEST_PAGE_SIZE;
			const auto count = (address % DARWIN_UML_GUEST_PAGE_SIZE + length +
				DARWIN_UML_GUEST_PAGE_SIZE - 1) / DARWIN_UML_GUEST_PAGE_SIZE;
			for (std::uint64_t index = 0; index < count; ++index)
				mark_of(first + index, true)->store(
					sequence, std::memory_order_relaxed);
		}
	}

	/* Whether the marks say which pages changed after `sequence`. The
	 * caller has read the count with acquire order, which covers the marks
	 * of every change it counts; a later one only marks more. */
	[[nodiscard]] bool marks_answer(std::uint64_t sequence) const noexcept
	{
		return page_marks != 0 && writers_take_turns &&
			sequence >= marks_floor && !history_lost() &&
			all_marked_.load(std::memory_order_relaxed) <= sequence;
	}

	/* Whether the page at `address` may have changed after `sequence`:
	 * pages share marks, so an unchanged one can say yes. */
	[[nodiscard]] bool page_marked_after(
		std::uint64_t address, std::uint64_t sequence) noexcept
	{
		if constexpr (page_marks != 0) {
			const auto *mark = mark_of(address / DARWIN_UML_GUEST_PAGE_SIZE,
				false);
			return mark != nullptr &&
				mark->load(std::memory_order_relaxed) > sequence;
		}
		return true;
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
	static constexpr std::size_t record_pages =
		(capacity + records_per_page - 1) / records_per_page;
	static constexpr std::size_t marks_per_page =
		host_page_bytes / sizeof(std::atomic_uint64_t);
	static constexpr std::size_t mark_pages = page_marks / marks_per_page;
	static constexpr std::size_t pages = record_pages + mark_pages;
	static constexpr std::size_t storage_bytes = pages * host_page_bytes;
	using Page = std::array<CodeChangeRecord, records_per_page>;
	using MarkPage = std::array<std::atomic_uint64_t, marks_per_page>;
	static_assert(std::is_trivially_destructible_v<Page> &&
		std::is_trivially_destructible_v<MarkPage>);
	static_assert(page_marks % marks_per_page == 0);

	/* Element `index` of the storage's host page `page`, which holds a
	 * `Contents`. Null while no writer has reached that page. */
	template<typename Contents>
	[[nodiscard]] typename Contents::value_type *element(
		std::size_t page, std::size_t index, bool write) noexcept
	{
		auto *bytes = storage_ + page * host_page_bytes;
		auto &state = states_[page];
		auto phase = state.load(std::memory_order_acquire);
		if (phase == cold && write &&
		    state.compare_exchange_strong(phase, initializing,
			    std::memory_order_acq_rel)) {
			new (bytes) Contents{};
			state.store(ready, std::memory_order_release);
			phase = ready;
		}
		if (phase != ready)
			return nullptr;
		return &(*std::launder(reinterpret_cast<Contents *>(bytes)))[index];
	}

	[[nodiscard]] std::atomic_uint64_t *mark_of(
		std::uint64_t page, bool write) noexcept
	{
		/* Fibonacci hashing: neighbouring pages and regions that lie a
		 * power of two apart both spread. */
		constexpr auto shift = 64 - std::countr_zero(page_marks);
		const auto slot = static_cast<std::size_t>(
			(page * 0x9e3779b97f4a7c15ULL) >> shift);
		return element<MarkPage>(record_pages + slot / marks_per_page,
			slot % marks_per_page, write);
	}

	std::byte *const storage_;
	enum Phase : std::uint8_t { cold, initializing, ready };
	std::array<std::atomic<Phase>, pages> states_{};
	os_unfair_lock writers_ = OS_UNFAIR_LOCK_INIT;
	/* The sequence of the last change that could have touched any page. */
	std::atomic_uint64_t all_marked_{};
	std::atomic_bool history_lost_{};
};

/* Set while this thread publishes a code change. Atomic, so that a signal
 * handler on the thread may read it. */
inline thread_local std::atomic_bool publishing_code_change{};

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
	 * The records are a sequence-stamped ring that its readers take no lock
	 * on (the record protocol, below). The stamp holds the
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

/* The record protocol. A publication claims, fills and seals one record for
 * each change's sequence, so a reader, which checks the stamp on both sides of
 * its copy, takes a whole record or none. A stale record cannot impersonate a
 * live one: sequences never repeat, and the ring index is the sequence itself.
 *
 * The claim puts code_change_claimed, which no sequence equals, in the stamp
 * before a field changes.
 *
 * Where writers do not take turns, a publication reserves its sequences by
 * moving the count and then writes their records, and nothing waits. A reader
 * that arrives in between finds a counted change without its record and
 * retires everything. There the claim is a compare-and-swap of the stamp from
 * a sealed older sequence (or the zero of a record never written): a writer
 * that finds a newer stamp or a claim, which only one reserved a whole lap
 * ago or in another such writer's way can, loses and writes nothing, and a
 * reader that needs its record retires everything.
 *
 * Where they do (writers_take_turns), a writer takes the ring's turn, writes
 * records and page marks, and only then moves the count, past all of its
 * sequences at once. Only that writer writes records meanwhile, so its claim
 * is a plain store. The move releases records and marks, and the turn's
 * release and acquire put those of every earlier writer before them, so each
 * sequence a reader saw counted has a sealed record. A sequence published
 * without a record keeps another stamp, which sends its readers to the page
 * marks. A publication that has returned is in the count.
 *
 * Nothing asks for a turn it holds: the kernel does not preempt its own code,
 * and nothing it runs in an interrupt, which can land on a writer's thread,
 * publishes a change. That is a rule of another code base, and the lock ends
 * the process that breaks it, so a publication that finds its thread already
 * publishing takes no turn: it writes nothing, loses the history and counts
 * its changes. The count only ever moves by additions, so a writer whose turn
 * it interrupted cannot move it back. */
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

/* The claim of the writer with the turn, which no other writer contends. */
inline void claim_code_change_in_turn(
	CodeChangeRing &ring, std::uint64_t sequence) noexcept
{
	ring.record(code_change_index(sequence), true)->sequence.store(
		code_change_claimed, std::memory_order_relaxed);
	/* The claim is visible before any field is written. */
	std::atomic_thread_fence(std::memory_order_release);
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

/* Whether the record of a sequence was kept. */
inline bool publish_reserved_code_change(CodeChangeRing &ring,
	std::uint64_t sequence, const CodeChangeRange &range) noexcept
{
	if (!claim_code_change(ring, sequence))
		return false;
	fill_code_change(ring, sequence, range);
	seal_code_change(ring, sequence);
	return true;
}

/* One writer's turn: the changes it adds are counted when it ends. */
class CodeChangePublication final {
public:
	CodeChangePublication(
		std::atomic_uint64_t &changes, CodeChangeRing &ring) noexcept
		: changes_{changes}, ring_{ring},
		  within_{publishing_code_change.load(std::memory_order_relaxed)}
	{
		if (within_)
			return;
		publishing_code_change.store(true, std::memory_order_relaxed);
		/* A handler on this thread sees the flag before the turn is taken. */
		std::atomic_signal_fence(std::memory_order_seq_cst);
		ring_.lock_writers();
		/* Only the writer with the turn writes records. */
		last_ = changes_.load(std::memory_order_relaxed);
	}

	~CodeChangePublication()
	{
		if (within_)
			ring_.lose_history();
		changes_.fetch_add(added_, std::memory_order_release);
		if (within_)
			return;
		ring_.unlock_writers();
		std::atomic_signal_fence(std::memory_order_seq_cst);
		publishing_code_change.store(false, std::memory_order_relaxed);
	}

	CodeChangePublication(const CodeChangePublication &) = delete;
	CodeChangePublication &operator=(const CodeChangePublication &) = delete;

	/* The sequence the next change takes, of a writer with the turn. */
	[[nodiscard]] std::uint64_t next_sequence() const noexcept
	{
		return last_ + added_ + 1;
	}

	/* One change, with the record its readers replay. */
	void add(const CodeChangeRange &range) noexcept
	{
		const auto sequence = next_sequence();
		++added_;
		if (within_)
			return;
		claim_code_change_in_turn(ring_, sequence);
		fill_code_change(ring_, sequence, range);
		seal_code_change(ring_, sequence);
		ring_.mark(range.address, range.length, sequence);
	}

	/* One change with no record, only its pages marked: a batch too wide
	 * to replay. */
	void add_unrecorded(const CodeChangeRange &range) noexcept
	{
		const auto sequence = next_sequence();
		++added_;
		if (!within_)
			ring_.mark(range.address, range.length, sequence);
	}

private:
	std::atomic_uint64_t &changes_;
	CodeChangeRing &ring_;
	const bool within_;
	std::uint64_t last_{};
	std::uint64_t added_{};
};

inline void publish_code_changes(std::atomic_uint64_t &changes,
	CodeChangeRing &ring, std::span<const CodeChangeRange> ranges) noexcept
{
	if (ranges.empty())
		return;
	if (ring.writers_take_turns) {
		CodeChangePublication publication{changes, ring};
		for (const auto &range : ranges)
			publication.add(range);
		return;
	}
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

/* For a reader the ranges cannot serve: marks in `changed` each of the
 * `count` guest pages that may have changed after `sequence`, and returns how
 * many it marked, or -1 when the history cannot tell them apart and the
 * caller has to retire everything. A marked page may be unchanged; one that
 * changed is never left unmarked. */
[[nodiscard]] inline int code_pages_changed_since(
	const std::atomic_uint64_t &changes, CodeChangeRing &ring,
	std::uint64_t sequence, const std::uint64_t *pages, std::size_t count,
	std::uint8_t *changed) noexcept
{
	/* The marks of every change counted here are visible from here on. */
	(void)changes.load(std::memory_order_acquire);
	if (!ring.marks_answer(sequence))
		return -1;
	int marked = 0;
	for (std::size_t index = 0; index < count; ++index) {
		changed[index] = ring.page_marked_after(pages[index], sequence);
		marked += changed[index];
	}
	return marked;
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
	    current - sequence > CodeChangeRing::capacity || ring.history_lost())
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
