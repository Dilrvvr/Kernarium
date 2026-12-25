// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>

namespace uml::cpu::arm64::jit::v2 {

/*
 * The bookkeeping of the links between v2 units: which units exist and are
 * valid in a link context, and which words of one unit have been patched to
 * branch to another. The table holds no code and writes none: a WordWriter
 * does that, so the table's rules are testable without executable memory.
 *
 * A patched word is the first word of an exit site (`nop` while the site is
 * unlinked, `b target` while linked), the one form pair that the architecture
 * lets a thread execute while another modifies it (B2.2.5). A link is an
 * edge, from the site's unit to the target's, and an edge is reserved before
 * its word is written: a table with no edge left refuses the link and the
 * site stays as it was.
 *
 * A unit is a link target while it is active in a link context's epoch. A
 * context's active units are listed, so that a wipe visits only that
 * context's, and an edge belongs to its source's list, so a full wipe of a
 * context restores every patch it holds. The active units are also indexed
 * by the guest page their code begins on, so that a change to a few pages
 * visits the units on and before those pages and not every unit of the
 * context: a unit is in exactly one bucket of the index while it is on an
 * active list, and in none otherwise. A unit retired by a change is dead: its incoming edges' words are restored, its outgoing edges
 * are dropped without a write (its code is never run again, and is not
 * reused before the table is reset with the arena), and nothing but a reset
 * makes it live again.
 */

/* The guest page the index keys units by. A unit of at most
 * `unit_page_bytes` bytes of guest code lies on its first page and at most
 * the next one; one with no extent, or a longer one, is listed apart and
 * visited by every change. */
inline constexpr unsigned unit_page_shift = 12;
inline constexpr std::uint64_t unit_page_bytes = std::uint64_t{1}
						 << unit_page_shift;
/* The most pages of a change that are looked up in the index; a change that
 * names more walks the context's active units instead. */
inline constexpr std::size_t unit_index_change_pages = 64;

/* A unit's number in the table, counted from one; zero is no unit. */
using UnitId = std::uint32_t;
inline constexpr UnitId no_unit = 0;

/* The link contexts of an executor (jit_executor_internal.hpp). */
inline constexpr std::size_t patch_context_count = 64;

/* `nop` and `b .` (the displacement field zero): the words of an exit
 * site. */
inline constexpr std::uint32_t site_nop = 0xd503'201fU;
inline constexpr std::uint32_t site_branch = 0x1400'0000U;

/* How far `b` reaches either way, in bytes. */
inline constexpr std::int64_t branch_reach = std::int64_t{128} * 1024 * 1024;

struct UnitInfo final {
	/* The translation key: the guest PC with the mode the unit was made for. */
	std::uint64_t key{};
	/* The unit's first word (its charge) and its size. */
	const void *entry{};
	std::uint32_t code_bytes{};
	/* The bytes of guest code the unit was made from, from the address its
	 * key names: what a change to guest code has to touch to retire it. */
	std::uint16_t span_bytes{};
	/* Only a dispatch may enter the unit: it restores guest state from
	 * CpuState on a path out, which a link or an indirect hit does not
	 * leave current. */
	bool dispatch_only{};
};

struct CodeRange final {
	std::uint64_t address{};
	std::uint64_t length{};
};

/* What writes a site's word. It runs in the caller's context and may fail; a
 * word that did not change is not recorded as patched. */
struct WordWriter final {
	void *self{};
	bool (*write)(void *self, void *site, std::uint32_t word) noexcept =
		nullptr;
};

enum class LinkOutcome : std::uint8_t {
	linked,
	/* No edge left: the site is unchanged and the caller resets the cache. */
	edge_pool_full,
	/* The source or the target is not a valid unit of the epoch, or the
	 * site is not a word of the source that stands unlinked. */
	not_linkable,
	/* The target is of another mode than the source. */
	other_mode,
	/* The target is entered from the dispatcher only. */
	dispatch_only,
	/* The target is out of the reach of `b`. */
	out_of_reach,
	/* The word could not be written. */
	write_failed,
};

class PatchTable final {
public:
	/* A table of `units` units and `edges` edges whose code is in the arena
	 * that begins at `base`. */
	PatchTable(std::size_t units, std::size_t edges,
		   const void *base) noexcept;

	PatchTable(const PatchTable &) = delete;
	PatchTable &operator=(const PatchTable &) = delete;

	/* The bytes a table of these sizes holds (what a geometry charges). */
	[[nodiscard]] static std::size_t allocation_bytes(
		std::size_t units, std::size_t edges) noexcept;

	[[nodiscard]] std::size_t unit_capacity() const noexcept
	{
		return unit_capacity_;
	}
	[[nodiscard]] std::size_t edge_capacity() const noexcept
	{
		return edge_capacity_;
	}
	[[nodiscard]] std::size_t units() const noexcept { return unit_count_; }
	/* Edges in use. */
	[[nodiscard]] std::size_t edges() const noexcept { return edge_live_; }

	/* Records a unit. The units of an arena are placed at increasing
	 * addresses between two resets, which the table relies on to find the
	 * unit that holds an address; a unit that does not follow the last one, or
	 * a full table, gives no unit. The unit is not active anywhere. */
	[[nodiscard]] UnitId add_unit(const UnitInfo &info) noexcept;
	/* Whether a unit can be added. */
	[[nodiscard]] bool has_room() const noexcept
	{
		return unit_count_ < unit_capacity_;
	}

	/* The unit whose code holds `address`, or none. */
	[[nodiscard]] UnitId unit_containing(const void *address) const noexcept;
	[[nodiscard]] const void *entry_of(UnitId unit) const noexcept;
	[[nodiscard]] bool dispatch_only(UnitId unit) const noexcept;
	[[nodiscard]] bool dead(UnitId unit) const noexcept;
	/* Whether the unit is a link target in `epoch`. */
	[[nodiscard]] bool active(UnitId unit, std::uint64_t epoch) const noexcept;

	/* Makes a live unit a link target in context `context` at `epoch`, a
	 * no-op when it already is. A unit that was active at another epoch holds
	 * no edge (a wipe took them), so it starts with none. False when the
	 * unit is not a target afterwards: it is dead, or it is still on another
	 * context's list (that context has not been wiped), and it is left
	 * there. */
	bool activate(UnitId unit, unsigned context, std::uint64_t epoch) noexcept;

	/* Patches the word at `site`, a word of `source` that stands as `nop`, to
	 * branch to `target`'s entry, when both are active in `epoch`, the
	 * target's requirements are the source's, and the entry is within reach of
	 * `b`. The edge is reserved before the word is written. */
	[[nodiscard]] LinkOutcome link(const WordWriter &writer, UnitId source,
				       const void *site, UnitId target,
				       std::uint64_t epoch) noexcept;

	/* Retires the active units of `context` that a change to guest code in
	 * `ranges` touches (a unit with no extent is always touched), and calls
	 * `retired` for each, the retired units already dead. Returns how many. */
	std::size_t retire_overlapping(
		const WordWriter &writer, unsigned context,
		std::span<const CodeRange> ranges,
		void (*retired)(void *self, UnitId unit) noexcept = nullptr,
		void *self = nullptr) noexcept;
	/* Restores every patch the context holds and makes its units inactive
	 * (live: they relink after the dispatcher validates them again). */
	void wipe_context(const WordWriter &writer, unsigned context) noexcept;
	/* Forgets every unit and edge, with no write: the arena's code is
	 * discarded with them. */
	void reset() noexcept;

	/* What the executor remembers of a context between two dispatches (the
	 * epoch and code changes it was brought to). */
	struct Context final {
		/* The epoch units are active in, drawn from new_epoch() at each
		 * wipe; zero before the context first is brought up to date. */
		std::uint64_t epoch{};
		/* The executor's own link epoch the context was brought up to date
		 * for, and the guest code changes it was brought to. */
		std::uint64_t owner_epoch{};
		std::uint64_t code_changes{};
		/* The tag of the context in the indirect table, counted from one
		 * (zero: none drawn), and the round of tags it was drawn in. */
		std::uint16_t tag{};
		std::uint32_t round{};
		UnitId head{};
	};
	/* A number no earlier epoch had, for the context a wipe has just
	 * emptied. */
	[[nodiscard]] std::uint64_t new_epoch() noexcept { return ++epochs_; }
	[[nodiscard]] Context &context(unsigned index) noexcept
	{
		return contexts_[index];
	}
	[[nodiscard]] const Context &context(unsigned index) const noexcept
	{
		return contexts_[index];
	}

private:
	/* The rows' walks of the lists (arm64_jit_v2_table_inspectors.hpp). */
	friend struct PatchTableInspector;

	struct Unit final {
		std::uint64_t key;
		std::uint64_t epoch;
		std::uint32_t entry;
		std::uint32_t in_head;
		std::uint32_t out_head;
		std::uint32_t next_active;
		std::uint32_t prev_active;
		/* The neighbours in the unit's bucket of the page index. */
		std::uint32_t page_next;
		std::uint32_t page_prev;
		std::uint32_t code_bytes;
		std::uint16_t span_bytes;
		std::uint8_t context;
		bool dead;
		bool dispatch_only;
	};
	struct Edge final {
		std::uint32_t site;
		std::uint32_t source;
		std::uint32_t target;
		std::uint32_t in_next;
		std::uint32_t in_prev;
		std::uint32_t out_next;
	};
	static_assert(sizeof(Edge) == 24);

	[[nodiscard]] Unit &unit_at(UnitId id) noexcept { return units_[id - 1U]; }
	[[nodiscard]] const Unit &unit_at(UnitId id) const noexcept
	{
		return units_[id - 1U];
	}
	[[nodiscard]] Edge &edge_at(std::uint32_t id) noexcept
	{
		return edges_[id - 1U];
	}
	[[nodiscard]] std::uint32_t allocate_edge() noexcept;
	void release_edge(std::uint32_t id) noexcept;
	/* Removes the edge from its target's incoming list and its source's
	 * outgoing list and frees it, restoring the site's word unless `restore`
	 * is false. */
	void unlink_edge(const WordWriter &writer, std::uint32_t id,
			 bool restore, bool from_source,
			 bool from_target) noexcept;
	[[nodiscard]] static bool covers(const Unit &unit,
					 std::span<const CodeRange> ranges)
		noexcept;
	/* The buckets a table of `units` units has, a quarter as many: not
	 * rounded to a power of two, so that the bytes a geometry charges grow
	 * with the units and leave no step of the arena unused. One more entry
	 * after them heads the list of the units every change visits. */
	[[nodiscard]] static std::size_t bucket_count_for(
		std::size_t units) noexcept;
	[[nodiscard]] std::size_t bucket_of(unsigned context,
					    std::uint64_t page) const noexcept;
	/* The head of the list of the index a unit belongs on. */
	[[nodiscard]] UnitId &index_head(const Unit &unit) noexcept;
	/* Puts a unit on, and takes it off, its context's active list and the
	 * index. */
	void list_unit(UnitId unit) noexcept;
	void unlist_unit(UnitId unit) noexcept;
	/* Whether the change's pages are few enough to be looked up. */
	[[nodiscard]] bool indexable(std::span<const CodeRange> ranges) const
		noexcept;
	[[nodiscard]] void *address(std::uint32_t offset) const noexcept
	{
		return const_cast<std::byte *>(base_) + offset;
	}

	const std::byte *base_;
	std::size_t unit_capacity_;
	std::size_t edge_capacity_;
	std::size_t unit_count_{};
	std::size_t edge_used_{};
	std::size_t edge_live_{};
	std::uint32_t free_edges_{};
	std::uint64_t epochs_{};
	std::size_t bucket_count_{};
	std::unique_ptr<Unit[]> units_;
	std::unique_ptr<Edge[]> edges_;
	std::unique_ptr<UnitId[]> buckets_;
	std::array<Context, patch_context_count> contexts_{};
};

} // namespace uml::cpu::arm64::jit::v2
