// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "cpu/arm64/jit/v2/v2_abi.hpp"
#include "cpu/arm64/jit/v2/v2_patch_table.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>

namespace uml::cpu::arm64::jit::v2 {

/*
 * The table of indirect targets of a v2 executor: guest PC -> the host entry
 * of the unit that was made for it, which an indirect branch of a unit probes
 * in place (UnitBuilder::exit_indirect) and branches through on a hit.
 *
 * An entry's key is the target with the tag of the dispatch, so one table
 * serves every link context of the executor: the tag names the context (its
 * address space and epoch) and the translation mode. What a unit needs of its
 * dispatch (the vectors, the FP environment) is no part of it: the unit tests
 * that at its entry. A cleared entry is zero, which no key equals: a tag is
 * never zero. A target with a bit above 47 never names an entry.
 *
 * The dispatcher trains an entry when an indirect branch missed and the unit
 * it went to has been found or compiled. The entry's owner is that unit: a
 * ranged retirement clears the entries whose owner it retired, from a list of
 * the entries trained since the table was last cleared (all of them once the
 * list overflowed). The table is cleared whole by an arena reset and by the
 * wrap of the tags.
 */

/* The tag bits of a key: the 13-bit tag and the translation mode. */
[[nodiscard]] constexpr std::uint64_t indirect_tag_bits(
	std::uint16_t tag, unsigned mode) noexcept
{
	return (std::uint64_t{tag} << 51U) | (std::uint64_t{mode & 7U} << 48U);
}

/* The largest 13-bit tag. */
inline constexpr std::uint16_t indirect_tag_limit = 8191;
inline constexpr std::size_t indirect_dirty_capacity = 1024;

class IndirectTable final {
public:
	IndirectTable();

	IndirectTable(const IndirectTable &) = delete;
	IndirectTable &operator=(const IndirectTable &) = delete;

	/* The bytes a table holds (what a geometry charges). */
	[[nodiscard]] static constexpr std::size_t allocation_bytes() noexcept
	{
		return indirect_entry_count *
			       (sizeof(IndirectEntry) + sizeof(UnitId)) +
		       indirect_dirty_capacity * sizeof(std::uint16_t) +
		       indirect_entry_count / 8U;
	}

	[[nodiscard]] const IndirectEntry *entries() const noexcept
	{
		return entries_.get();
	}

	/* The tag of `context`, drawn from the counter when the context has
	 * none. A counter that has run out clears the table whole and begins a
	 * new round, which gives every context a fresh tag when it is next
	 * asked. */
	[[nodiscard]] std::uint16_t tag_for(PatchTable::Context &context) noexcept;
	/* Forgets the tag of a context a wipe emptied. */
	static void drop_tags(PatchTable::Context &context) noexcept;

	/* Names `host_entry` for `target` under `tag_bits`, owned by `owner`.
	 * False when the target cannot be keyed (a bit above 47, or not a
	 * multiple of four). */
	[[nodiscard]] bool train(std::uint64_t target, std::uint64_t tag_bits,
				 const void *host_entry, UnitId owner) noexcept;

	/* Clears every entry whose owner `dead` names (the listed ones, or all
	 * of them once the list overflowed). Returns how many it cleared. */
	std::size_t clear_dead(bool (*dead)(const void *self, UnitId unit) noexcept,
			       const void *self) noexcept;
	/* Clears every entry. */
	void clear() noexcept;

	/* The entry a target maps to (the index a unit's probe computes). */
	[[nodiscard]] static constexpr std::size_t index_of(
		std::uint64_t target) noexcept
	{
		return indirect_index_of(target);
	}

private:
	/* The rows' view of the overflow state
	 * (arm64_jit_v2_table_inspectors.hpp). */
	friend struct IndirectTableInspector;

	std::unique_ptr<IndirectEntry[]> entries_;
	std::unique_ptr<UnitId[]> owners_;
	std::unique_ptr<std::uint16_t[]> dirty_;
	std::unique_ptr<std::uint8_t[]> listed_;
	std::size_t dirty_count_{};
	bool overflow_{};
	std::uint16_t next_tag_{1};
	std::uint32_t round_{1};
};

} // namespace uml::cpu::arm64::jit::v2
