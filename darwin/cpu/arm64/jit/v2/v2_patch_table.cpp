// SPDX-License-Identifier: GPL-2.0-or-later
#include "cpu/arm64/jit/v2/v2_patch_table.hpp"

#include "cpu/arm64/aarch32/guest_key.hpp"
#include "cpu/arm64/jit/jit_runtime_contract.hpp"

#include <algorithm>
#include <cstring>
#include <limits>
#include <new>

namespace uml::cpu::arm64::jit::v2 {

PatchTable::PatchTable(std::size_t units, std::size_t edges,
		       const void *base) noexcept
	: base_{static_cast<const std::byte *>(base)}, unit_capacity_{units},
	  edge_capacity_{edges}
{
	/* Ids are 32 bits and counted from one. */
	constexpr auto limit = std::size_t{std::numeric_limits<std::uint32_t>::max()} - 1U;
	unit_capacity_ = std::min(unit_capacity_, limit);
	edge_capacity_ = std::min(edge_capacity_, limit);
	bucket_count_ = bucket_count_for(unit_capacity_);
	units_ = std::unique_ptr<Unit[]>{
		new (std::nothrow) Unit[unit_capacity_ == 0 ? 1 : unit_capacity_]};
	edges_ = std::unique_ptr<Edge[]>{
		new (std::nothrow) Edge[edge_capacity_ == 0 ? 1 : edge_capacity_]};
	buckets_ = std::unique_ptr<UnitId[]>{
		new (std::nothrow) UnitId[bucket_count_ + 1U]()};
	/* A table with no index holds no unit: none is ever listed, so the
	 * index is not reached. */
	if (units_ == nullptr || buckets_ == nullptr)
		unit_capacity_ = 0;
	if (edges_ == nullptr)
		edge_capacity_ = 0;
}

std::size_t PatchTable::bucket_count_for(std::size_t units) noexcept
{
	return std::max<std::size_t>(units / 4U, 1U);
}

std::size_t PatchTable::allocation_bytes(std::size_t units,
					 std::size_t edges) noexcept
{
	return units * sizeof(Unit) + edges * sizeof(Edge) +
	       (bucket_count_for(units) + 1U) * sizeof(UnitId);
}

std::size_t PatchTable::bucket_of(unsigned context,
				  std::uint64_t page) const noexcept
{
	static_assert(patch_context_count <= 64);
	const auto mixed =
		((page << 6) | context) * std::uint64_t{0x9e37'79b9'7f4a'7c15U};
	/* The high half of the mix, scaled to the number of buckets. */
	return static_cast<std::size_t>((mixed >> 32) * bucket_count_ >> 32);
}

UnitId &PatchTable::index_head(const Unit &unit) noexcept
{
	if (unit.span_bytes == 0 || unit.span_bytes > unit_page_bytes)
		return buckets_[bucket_count_];
	return buckets_[bucket_of(unit.context,
		aarch32::key_fetch_address(unit.key) >> unit_page_shift)];
}

void PatchTable::list_unit(UnitId unit) noexcept
{
	auto &record = unit_at(unit);
	auto &active = contexts_[record.context].head;
	record.prev_active = no_unit;
	record.next_active = active;
	if (active != no_unit)
		unit_at(active).prev_active = unit;
	active = unit;
	auto &indexed = index_head(record);
	record.page_prev = no_unit;
	record.page_next = indexed;
	if (indexed != no_unit)
		unit_at(indexed).page_prev = unit;
	indexed = unit;
}

void PatchTable::unlist_unit(UnitId unit) noexcept
{
	auto &record = unit_at(unit);
	if (record.prev_active != no_unit)
		unit_at(record.prev_active).next_active = record.next_active;
	else
		contexts_[record.context].head = record.next_active;
	if (record.next_active != no_unit)
		unit_at(record.next_active).prev_active = record.prev_active;
	if (record.page_prev != no_unit)
		unit_at(record.page_prev).page_next = record.page_next;
	else
		index_head(record) = record.page_next;
	if (record.page_next != no_unit)
		unit_at(record.page_next).page_prev = record.page_prev;
	record.next_active = no_unit;
	record.prev_active = no_unit;
	record.page_next = no_unit;
	record.page_prev = no_unit;
	record.epoch = 0;
}

UnitId PatchTable::add_unit(const UnitInfo &info) noexcept
{
	if (unit_count_ >= unit_capacity_ || info.entry == nullptr ||
	    info.code_bytes == 0)
		return no_unit;
	const auto entry = static_cast<std::size_t>(
		static_cast<const std::byte *>(info.entry) - base_);
	if (static_cast<const std::byte *>(info.entry) < base_ ||
	    entry > std::numeric_limits<std::uint32_t>::max() - info.code_bytes)
		return no_unit;
	if (unit_count_ != 0) {
		const auto &last = units_[unit_count_ - 1U];
		if (entry < std::size_t{last.entry} + last.code_bytes)
			return no_unit;
	}
	units_[unit_count_] = Unit{
		.key = info.key,
		.epoch = 0,
		.entry = static_cast<std::uint32_t>(entry),
		.in_head = 0,
		.out_head = 0,
		.next_active = 0,
		.prev_active = 0,
		.page_next = 0,
		.page_prev = 0,
		.code_bytes = info.code_bytes,
		.span_bytes = info.span_bytes,
		.context = 0,
		.dead = false,
		.dispatch_only = info.dispatch_only,
	};
	return static_cast<UnitId>(++unit_count_);
}

UnitId PatchTable::unit_containing(const void *address) const noexcept
{
	const auto *at = static_cast<const std::byte *>(address);
	if (at < base_ || unit_count_ == 0)
		return no_unit;
	const auto offset = static_cast<std::size_t>(at - base_);
	/* The last unit that begins at or before the offset. */
	std::size_t low = 0;
	std::size_t high = unit_count_;
	while (low < high) {
		const auto middle = low + (high - low) / 2U;
		if (units_[middle].entry <= offset)
			low = middle + 1U;
		else
			high = middle;
	}
	if (low == 0)
		return no_unit;
	const auto &unit = units_[low - 1U];
	return offset < std::size_t{unit.entry} + unit.code_bytes
		       ? static_cast<UnitId>(low)
		       : no_unit;
}

const void *PatchTable::entry_of(UnitId unit) const noexcept
{
	return base_ + unit_at(unit).entry;
}

bool PatchTable::dispatch_only(UnitId unit) const noexcept
{
	return unit_at(unit).dispatch_only;
}

bool PatchTable::dead(UnitId unit) const noexcept
{
	return unit_at(unit).dead;
}

bool PatchTable::active(UnitId unit, std::uint64_t epoch) const noexcept
{
	if (unit == no_unit || unit > unit_count_)
		return false;
	const auto &record = unit_at(unit);
	return !record.dead && epoch != 0 && record.epoch == epoch;
}

bool PatchTable::activate(UnitId unit, unsigned context,
			  std::uint64_t epoch) noexcept
{
	auto &record = unit_at(unit);
	if (record.dead)
		return false;
	if (record.epoch == epoch)
		return true;
	/* An epoch other than zero is a place on a context's list, and a wipe
	 * or a retirement is what clears it: a unit on two lists would be
	 * visited through the first with the second's next, and its own list
	 * could lead back to it. */
	if (record.epoch != 0)
		return false;
	record.epoch = epoch;
	record.context = static_cast<std::uint8_t>(context);
	list_unit(unit);
	return true;
}

std::uint32_t PatchTable::allocate_edge() noexcept
{
	std::uint32_t id;
	if (free_edges_ != 0) {
		id = free_edges_;
		free_edges_ = edge_at(id).in_next;
	} else if (edge_used_ < edge_capacity_) {
		id = static_cast<std::uint32_t>(++edge_used_);
	} else {
		return 0;
	}
	++edge_live_;
	return id;
}

void PatchTable::release_edge(std::uint32_t id) noexcept
{
	edge_at(id) = Edge{};
	edge_at(id).in_next = free_edges_;
	free_edges_ = id;
	--edge_live_;
}

LinkOutcome PatchTable::link(const WordWriter &writer, UnitId source,
			     const void *site, UnitId target,
			     std::uint64_t epoch) noexcept
{
	if (!active(source, epoch) || !active(target, epoch))
		return LinkOutcome::not_linkable;
	auto &from = unit_at(source);
	auto &to = unit_at(target);
	const auto *at = static_cast<const std::byte *>(site);
	if (at < base_)
		return LinkOutcome::not_linkable;
	const auto offset = static_cast<std::size_t>(at - base_);
	if ((offset & 3U) != 0 || offset < from.entry ||
	    offset + 4U > std::size_t{from.entry} + from.code_bytes)
		return LinkOutcome::not_linkable;
	std::uint32_t word;
	std::memcpy(&word, at, sizeof(word));
	if (word != site_nop)
		return LinkOutcome::not_linkable;
	if (to.dispatch_only)
		return LinkOutcome::dispatch_only;
	/* A target's mode is its source's. What a unit needs of its dispatch (the
	 * vectors, the FP environment) is not a condition of a link: the target
	 * tests it at its own entry. */
	if (translation_key_mode(from.key) != translation_key_mode(to.key))
		return LinkOutcome::other_mode;
	const auto distance = static_cast<std::int64_t>(to.entry) -
			      static_cast<std::int64_t>(offset);
	if (distance <= -branch_reach || distance >= branch_reach ||
	    (distance & 3) != 0)
		return LinkOutcome::out_of_reach;
	/* The edge is reserved before the word is written. */
	const auto id = allocate_edge();
	if (id == 0)
		return LinkOutcome::edge_pool_full;
	const auto branch = site_branch |
			    (static_cast<std::uint32_t>(distance >> 2) & 0x03ff'ffffU);
	if (writer.write == nullptr ||
	    !writer.write(writer.self, address(static_cast<std::uint32_t>(offset)),
			  branch)) {
		release_edge(id);
		return LinkOutcome::write_failed;
	}
	auto &edge = edge_at(id);
	edge.site = static_cast<std::uint32_t>(offset);
	edge.source = source;
	edge.target = target;
	edge.in_prev = 0;
	edge.in_next = to.in_head;
	if (to.in_head != 0)
		edge_at(to.in_head).in_prev = id;
	to.in_head = id;
	edge.out_next = from.out_head;
	from.out_head = id;
	return LinkOutcome::linked;
}

void PatchTable::unlink_edge(const WordWriter &writer, std::uint32_t id,
			     bool restore, bool from_source,
			     bool from_target) noexcept
{
	auto &edge = edge_at(id);
	if (restore && writer.write != nullptr)
		(void)writer.write(writer.self, address(edge.site), site_nop);
	if (from_target) {
		auto &to = unit_at(edge.target);
		if (edge.in_prev != 0)
			edge_at(edge.in_prev).in_next = edge.in_next;
		else
			to.in_head = edge.in_next;
		if (edge.in_next != 0)
			edge_at(edge.in_next).in_prev = edge.in_prev;
	}
	if (from_source) {
		auto &from = unit_at(edge.source);
		std::uint32_t *cursor = &from.out_head;
		while (*cursor != 0 && *cursor != id)
			cursor = &edge_at(*cursor).out_next;
		if (*cursor == id)
			*cursor = edge.out_next;
	}
	release_edge(id);
}

bool PatchTable::covers(const Unit &unit,
			std::span<const CodeRange> ranges) noexcept
{
	/* A unit with no extent says nothing about what it was made from. */
	if (unit.span_bytes == 0)
		return true;
	const auto first = aarch32::key_fetch_address(unit.key);
	const auto last = first + unit.span_bytes;
	for (const auto &range : ranges) {
		const auto end = range.address + range.length;
		if (range.address < last && (end < range.address || end > first))
			return true;
	}
	return false;
}

bool PatchTable::indexable(std::span<const CodeRange> ranges) const noexcept
{
	const auto most = std::min(bucket_count_, unit_index_change_pages);
	std::size_t pages = 0;
	for (const auto &range : ranges) {
		/* A range with no length, or one that runs off the end of the
		 * address space, names no set of pages to look up. */
		if (range.length == 0 ||
		    range.address + (range.length - 1U) < range.address)
			return false;
		const auto first = range.address >> unit_page_shift;
		const auto last = (range.address + (range.length - 1U)) >>
				  unit_page_shift;
		/* The page before the first is looked up too. */
		if (last - first >= most)
			return false;
		pages += static_cast<std::size_t>(last - first) + 1U;
		if (pages > most)
			return false;
	}
	return true;
}

std::size_t PatchTable::retire_overlapping(
	const WordWriter &writer, unsigned context,
	std::span<const CodeRange> ranges,
	void (*retired)(void *self, UnitId unit) noexcept, void *self) noexcept
{
	/* First every unit the change touches is taken off the lists, marked
	 * dead and chained through `page_next`, which the index no longer uses,
	 * so that no incoming edge's source that is itself retired is written
	 * to. */
	UnitId retiring = no_unit;
	std::size_t count = 0;
	const auto retire = [&](UnitId id) noexcept {
		auto &unit = unit_at(id);
		if (unit.context != context || !covers(unit, ranges))
			return;
		unlist_unit(id);
		unit.dead = true;
		unit.page_next = retiring;
		retiring = id;
		++count;
	};
	const auto scan = [&](UnitId id) noexcept {
		while (id != no_unit) {
			const auto next = unit_at(id).page_next;
			retire(id);
			id = next;
		}
	};
	if (contexts_[context].head == no_unit)
		return 0;
	if (indexable(ranges)) {
		for (const auto &range : ranges) {
			const auto first = range.address >> unit_page_shift;
			const auto last = (range.address + (range.length - 1U)) >>
					  unit_page_shift;
			/* A unit that begins on the page before may run into
			 * the first. */
			for (auto page = first == 0 ? first : first - 1U;
			     page <= last; ++page)
				scan(buckets_[bucket_of(context, page)]);
		}
		scan(buckets_[bucket_count_]);
	} else {
		for (UnitId id = contexts_[context].head; id != no_unit;) {
			const auto next = unit_at(id).next_active;
			retire(id);
			id = next;
		}
	}
	while (retiring != no_unit) {
		const auto id = retiring;
		auto &unit = unit_at(id);
		retiring = unit.page_next;
		unit.page_next = no_unit;
		/* Incoming: the sources are live units that run, and branch no
		 * more to a unit that is gone; a dead source gets no write. */
		while (unit.in_head != 0) {
			const auto edge = unit.in_head;
			const auto source = edge_at(edge).source;
			unlink_edge(writer, edge, !unit_at(source).dead, true, true);
		}
		/* Outgoing: the unit's own words are never run again. */
		while (unit.out_head != 0) {
			const auto edge = unit.out_head;
			unit.out_head = edge_at(edge).out_next;
			unlink_edge(writer, edge, false, false, true);
		}
		if (retired != nullptr)
			retired(self, id);
	}
	return count;
}

void PatchTable::wipe_context(const WordWriter &writer,
			      unsigned context) noexcept
{
	auto &head = contexts_[context].head;
	while (head != no_unit) {
		const auto id = head;
		auto &unit = unit_at(id);
		while (unit.out_head != 0) {
			const auto edge = unit.out_head;
			unit.out_head = edge_at(edge).out_next;
			unlink_edge(writer, edge, !unit.dead, false, true);
		}
		unlist_unit(id);
	}
}

void PatchTable::reset() noexcept
{
	unit_count_ = 0;
	edge_used_ = 0;
	edge_live_ = 0;
	free_edges_ = 0;
	for (auto &context : contexts_)
		context = {};
	if (buckets_ != nullptr)
		std::fill_n(buckets_.get(), bucket_count_ + 1U, no_unit);
}

} // namespace uml::cpu::arm64::jit::v2
