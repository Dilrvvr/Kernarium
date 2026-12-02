// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "cpu/arm64/jit/jit_arena.hpp"
#include "cpu/arm64/jit/v2/v2_indirect.hpp"
#include "cpu/arm64/jit/v2/v2_patch_table.hpp"

#include <cstddef>
#include <cstdint>

namespace uml::cpu::arm64::jit::v2 {

/*
 * What an executor keeps of the links between its v2 units: the table of
 * patched sites and active units, the table of indirect targets, and how the
 * last dispatch left. Units leave through the exit that names its site or its
 * indirect miss (v2_trampolines.S), and the dispatcher that runs the unit of
 * the target next links the site or trains the table, if the run is the one
 * the exit led to.
 */
struct PendingLink final {
	bool valid{};
	/* The site the unit left through (a patch word of `source`), or none. */
	const void *site{};
	UnitId source{};
	/* The unit left through an indirect branch's miss. */
	bool indirect{};
	/* The next dispatch this is for: the target, the run it left, and the
	 * state its links are valid in. */
	std::uint64_t target_key{};
	const void *cpu{};
	unsigned long generation{};
	std::uint64_t code_changes{};
	std::uint64_t epoch{};
	unsigned context{};
	/* The tag of the dispatch that led here. */
	std::uint64_t tag_bits{};
};

struct LinkState final {
	LinkState(std::size_t units, std::size_t edges,
		  detail::ExecutableArena &code)
		: arena{&code}, patches{units, edges, code.base()}
	{
	}

	/* The arena that holds the units, and the pages its patches wrote. */
	detail::ExecutableArena *arena;
	detail::PatchedPageSet patched;
	PatchTable patches;
	IndirectTable indirect;
	PendingLink pending;
	/* The executor's link epoch (the number its contexts were last given)
	 * that every context's owner was compared at. */
	std::uint64_t reconciled_epoch{};
	/* The table of edges was full: the dispatcher recycles the cache before it
	 * enters another unit. */
	bool reset_pending{};
	/* Whether the dispatcher makes links and trains the table (a diagnostics
	 * executor may run units unlinked). */
	bool enabled{true};
	/* The tag of the dispatch that is running. */
	std::uint64_t tag_bits{};

	/* The word writer of the link table: the arena's, which gives the word
	 * to the instruction stream as a branch or a nop may be changed while
	 * another thread executes it. */
	[[nodiscard]] WordWriter writer() noexcept
	{
		return {this, [](void *self, void *site, std::uint32_t word) noexcept {
				auto &state = *static_cast<LinkState *>(self);
				return state.arena->patch_word(site, word,
							       state.patched);
			}};
	}

	/* Forgets every unit, edge and entry, with no write: the arena's code
	 * goes with them, and the pages its patches wrote are given back before
	 * it resets (the cache is cleared first, whenever the arena is). */
	void reset() noexcept
	{
		arena->give_back_patched(patched);
		patches.reset();
		indirect.clear();
		pending = {};
		reset_pending = false;
		tag_bits = 0;
	}
};

} // namespace uml::cpu::arm64::jit::v2
