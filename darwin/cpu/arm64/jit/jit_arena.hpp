// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "jit_linking.hpp"
#include "jit_runtime_contract.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

namespace uml::cpu::arm64::jit::detail {

/* The pages of an arena below its retired mark that patch_word has written
 * since they were last given back: the writable mapping holds an entry for
 * each, which costs the process a page on an iOS device until they go.
 * Sixteen are kept; the sixteenth gives them all back. The set belongs to
 * the v2 link state that patches the arena. */
class PatchedPageSet final {
public:
	static constexpr std::size_t batch = 16;
	/* Whether the page is in the set already. */
	[[nodiscard]] bool contains(std::uint32_t page) const noexcept
	{
		for (std::size_t index = 0; index < count_; ++index)
			if (pages_[index] == page)
				return true;
		return false;
	}
	/* Adds a page not in the set; true when the set is then full. */
	[[nodiscard]] bool add(std::uint32_t page) noexcept
	{
		pages_[count_++] = page;
		return count_ == batch;
	}
	[[nodiscard]] std::size_t size() const noexcept { return count_; }
	[[nodiscard]] std::uint32_t page(std::size_t index) const noexcept
	{
		return pages_[index];
	}
	void clear() noexcept { count_ = 0; }

private:
	std::array<std::uint32_t, batch> pages_{};
	std::size_t count_{};
};

/* The arm64 JIT's block store, link tables and literal patching, over memory
 * from cpu/jit_memory. The gadget engines do not include or call this.
 * Instructions are written at the arena's writable address and execute at its
 * mapping; the arena never writes the mapping itself. One thread at a time
 * stores into an arena (its executor's), which is what lets the arena give
 * the writable mapping's entries for its finished pages back as it fills.
 */
class ExecutableArena final {
public:
	struct StoredBlock final {
		void *code{};
		JitBlockLink *target_link{};
		std::size_t direct_link_refusals{};
		/* Set on a failed store that recycling the link table would let
		 * succeed, as opposed to a full arena. */
		bool links_exhausted{};
		/* Alignment within the arena, excluding slab head and skipped space. */
		std::size_t placement_padding_bytes{};
		std::uint64_t copy_ticks{};
		std::uint64_t invalidate_ticks{};

		[[nodiscard]] explicit operator bool() const noexcept
		{
			return code != nullptr;
		}
	};

	explicit ExecutableArena(std::size_t size) noexcept;
	~ExecutableArena();

	ExecutableArena(const ExecutableArena &) = delete;
	ExecutableArena &operator=(const ExecutableArena &) = delete;

	[[nodiscard]] bool valid() const noexcept;
	/* The bytes the arena holds. */
	[[nodiscard]] std::size_t size() const noexcept { return size_; }
	[[nodiscard]] bool has_slabs() const noexcept { return slab_bytes_ != 0; }
	/* Cuts the arena into slabs of `slab_bytes`, each beginning with a copy
	 * of `thunk` (position-independent code that the blocks of its slab
	 * branch to), so that a branch reaches the thunks from anywhere in its
	 * slab, whatever the distance between the arena and the image. A slab's
	 * copy is written, in the window that stores the first block placed in
	 * the slab, after every reset(); a block lies wholly in one slab, after
	 * its copy.
	 *
	 * A `routine`, position-independent as well, is what the BLs of a block's
	 * cold_routine relocations reach: a slab's copy of it is written by the
	 * first store_block of such a block into the slab after a reset(), in
	 * front of the block, so an arena that holds none of them pays nothing.
	 *
	 * `thunk` and `routine` must stay valid for the arena's life. Called
	 * before the first store; an arena that never calls it keeps one run of
	 * blocks and writes no copy. */
	void enable_slabs(std::span<const std::uint32_t> thunk,
		std::size_t slab_bytes,
		std::span<const std::uint32_t> routine = {}) noexcept;
	/* Where the next block of `bytes` is stored, and the start of its slab's
	 * thunk copy (null without slabs): what store() will do, without doing
	 * it, so that a block can be given its branch displacements first. Null
	 * `code` when it does not fit. */
	struct Placement final {
		std::byte *code{};
		const std::byte *thunk{};

		[[nodiscard]] explicit operator bool() const noexcept
		{
			return code != nullptr;
		}
	};
	[[nodiscard]] Placement placement(std::size_t bytes) const noexcept;
	[[nodiscard]] void *store(
		std::span<const std::uint32_t> words) noexcept;
	/* Stores an ordinary cached translation whose translation_key() is
	 * `key`. Direct literals point at the link table's unique anchor for
	 * their address space and target key; indirect literals
	 * retain their compiler value, or take the supplied value when `values`
	 * is not empty. Literal patching happens
	 * in the same JIT write window as code publication. Records of exited
	 * address spaces stay in the table until the caller recycles it, so a
	 * table that holds records but has no room for this block's fails the
	 * store (`links_exhausted`); only an empty table too small for the block
	 * publishes unlinked exits. With `allow_unlinked` the table's full state
	 * never fails a store: the block takes the records that fit, its own
	 * first, and an exit whose target has none points at `empty_link` and
	 * leaves for the executor. The missing records are never made later: a
	 * record leaves only with the whole table, together with the code that
	 * holds its address.
	 */
	[[nodiscard]] StoredBlock store_block(
		std::uint64_t key,
		std::span<const std::uint32_t> words,
		std::span<const JitRelocation> relocations,
		std::span<const std::uintptr_t> values,
		JitBlockLinkTable &links,
		JitBlockLink &empty_link,
		unsigned long generation = 0,
		bool allow_unlinked = false,
		[[maybe_unused]] bool measure_phases = false) noexcept;
	void activate_link(JitBlockLink &link,
		const JitBlockLinkActivation &activation) noexcept;
	void deactivate_links(
		std::span<JitBlockLink *const> active_targets) noexcept;
	void reset() noexcept;

	/* The start of the arena's executable mapping: what the addresses of the
	 * blocks it stores are counted from. */
	[[nodiscard]] const void *base() const noexcept { return mapping_; }
	/* Rewrites the aligned word at `address`, a word of a block stored since
	 * the last reset, and publishes it. Only the forms that the architecture
	 * lets one thread execute while another modifies them may be written
	 * (B, NOP, B2.2.5): the caller's rule, which the arena cannot check. The
	 * write goes through the owner's window or alias as a store does. A page
	 * of the arena that was already retired holds an entry of the writable
	 * mapping again after the write: `patched`, the owner's set for this
	 * arena, takes the page, and gives its pages back in batches. False when
	 * the address is not a word the arena has stored. */
	[[nodiscard]] bool patch_word(void *address, std::uint32_t word,
				      PatchedPageSet &patched) noexcept;
	/* Gives back the pages of `patched`, a call for each run of pages that
	 * follow each other: the owner does it before the arena resets, so that
	 * the fill that wrote them ends with them given back. */
	void give_back_patched(PatchedPageSet &patched) noexcept;

	[[nodiscard]] static bool available() noexcept;

private:
	void *mapping_{};
	/* Where the arena's instructions are written: mapping_ on macOS, inside
	 * the write window, and its writable alias on an iOS device. Code executes
	 * and is made visible at mapping_ either way. */
	std::byte *writable_{};
	std::size_t used_{};
	std::size_t size_{};
	/* The arena's pages below this offset have been retired, in the sense of
	 * jit_memory::retire_written_pages: the writable mapping holds no entry for
	 * them. Never above the last whole page below used_. */
	std::size_t retired_{};
	/* The slabs (enable_slabs): zero without them. */
	std::span<const std::uint32_t> thunk_{};
	std::span<const std::uint32_t> routine_{};
	std::size_t slab_bytes_{};
	/* The slabs, counted from the first, whose thunk copy has been written
	 * since the last reset. */
	std::size_t slabs_written_{};
	/* Where the routine's newest copy of this fill begins: only the slab the
	 * next block goes to can need it, as used_ only grows until reset(). */
	static constexpr std::size_t no_routine = static_cast<std::size_t>(-1);
	std::size_t routine_at_{no_routine};

	/* The offset the next block of `bytes` takes: the next 16-byte boundary,
	 * moved past a slab's thunk copy and into the next slab when it would
	 * not fit. An offset beyond the arena when nothing fits. */
	[[nodiscard]] std::size_t place(std::size_t bytes) const noexcept;
	/* Writes the thunk copy of the slab that holds `offset` when it has none
	 * yet, in the caller's write window, and returns its offset and bytes
	 * for the instruction-cache invalidation after the window. */
	struct ThunkWrite final {
		std::size_t offset{};
		std::size_t bytes{};
	};
	[[nodiscard]] ThunkWrite write_thunk(std::size_t offset) noexcept;

	/* Retires the whole pages the arena has finished with, once a chunk of
	 * them has gathered. The arena is the only writer of its pages, and the
	 * next store begins at or after used_, so a page below it is not written
	 * again until reset. */
	void retire_completed() noexcept;
};

} // namespace uml::cpu::arm64::jit::detail
