// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * What the rows of the v2 link tables read that the production code does not:
 * the walks of the tables' lists, and the indirect table's overflow state.
 * They are the friends of the two tables (v2_patch_table.hpp,
 * v2_indirect.hpp), so the production object carries no accessor that only a
 * test calls.
 */
#pragma once

#include "cpu/arm64/jit/v2/v2_indirect.hpp"
#include "cpu/arm64/jit/v2/v2_patch_table.hpp"

#include <cstddef>
#include <cstdint>

namespace uml::cpu::arm64::jit::v2 {

struct PatchTableInspector final {
	/* The units on a context's list. A walk is bounded by the table's
	 * capacity, so that a list that leads back to itself fails a row instead
	 * of hanging it. */
	[[nodiscard]] static std::size_t active_count(const PatchTable &table,
						      unsigned context) noexcept
	{
		std::size_t count = 0;
		for (UnitId id = table.contexts_[context].head;
		     id != no_unit && count <= table.unit_capacity_;
		     id = table.unit_at(id).next_active)
			++count;
		return count;
	}

	/* The unit's edges, outgoing and incoming. */
	[[nodiscard]] static std::size_t out_edges(const PatchTable &table,
						   UnitId unit) noexcept
	{
		std::size_t count = 0;
		for (auto id = table.unit_at(unit).out_head;
		     id != 0 && count <= table.edge_capacity_;
		     id = table.edges_[id - 1U].out_next)
			++count;
		return count;
	}

	/* The context lists and the index lists a unit is on. */
	[[nodiscard]] static std::size_t active_places(const PatchTable &table,
						       UnitId unit) noexcept
	{
		std::size_t places = 0;
		for (const auto &context : table.contexts_) {
			std::size_t steps = 0;
			for (UnitId id = context.head;
			     id != no_unit && steps <= table.unit_capacity_;
			     id = table.unit_at(id).next_active, ++steps)
				places += id == unit;
		}
		return places;
	}

	[[nodiscard]] static std::size_t index_places(const PatchTable &table,
						      UnitId unit) noexcept
	{
		std::size_t places = 0;
		for (std::size_t bucket = 0; bucket <= table.bucket_count_;
		     ++bucket) {
			std::size_t steps = 0;
			for (UnitId id = table.buckets_[bucket];
			     id != no_unit && steps <= table.unit_capacity_;
			     id = table.unit_at(id).page_next, ++steps)
				places += id == unit;
		}
		return places;
	}

	/* Whether every list's backward links match its forward ones. */
	[[nodiscard]] static bool linked_both_ways(const PatchTable &table) noexcept
	{
		for (const auto &context : table.contexts_) {
			UnitId previous = no_unit;
			std::size_t steps = 0;
			for (UnitId id = context.head; id != no_unit;
			     id = table.unit_at(id).next_active) {
				if (table.unit_at(id).prev_active != previous ||
				    ++steps > table.unit_capacity_)
					return false;
				previous = id;
			}
		}
		for (std::size_t bucket = 0; bucket <= table.bucket_count_;
		     ++bucket) {
			UnitId previous = no_unit;
			std::size_t steps = 0;
			for (UnitId id = table.buckets_[bucket]; id != no_unit;
			     id = table.unit_at(id).page_next) {
				if (table.unit_at(id).page_prev != previous ||
				    ++steps > table.unit_capacity_)
					return false;
				previous = id;
			}
		}
		return true;
	}

	[[nodiscard]] static std::size_t in_edges(const PatchTable &table,
						  UnitId unit) noexcept
	{
		std::size_t count = 0;
		for (auto id = table.unit_at(unit).in_head;
		     id != 0 && count <= table.edge_capacity_;
		     id = table.edges_[id - 1U].in_next)
			++count;
		return count;
	}
};

struct IndirectTableInspector final {
	[[nodiscard]] static bool overflowed(const IndirectTable &table) noexcept
	{
		return table.overflow_;
	}
	[[nodiscard]] static std::size_t listed(const IndirectTable &table) noexcept
	{
		return table.dirty_count_;
	}
	[[nodiscard]] static std::uint32_t round(const IndirectTable &table) noexcept
	{
		return table.round_;
	}
};

} // namespace uml::cpu::arm64::jit::v2
