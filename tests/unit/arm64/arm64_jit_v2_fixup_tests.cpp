// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * The v2 backend's reach rules. A unit branches to the thunk copy of its own
 * slab, and every displacement is checked when the unit is installed: a far
 * target is refused and no word of the unit is changed. The arena's slabs put
 * a copy of the thunks at each slab's start and keep every block in one slab.
 */
#include "arm64_jit_emitter_test_support.hpp"
#include "jit_test_support.hpp"
#include "cpu/arm64/jit/jit_arena.hpp"
#include "cpu/arm64/jit/v2/v2_fixups.hpp"

#include <array>
#include <cstdint>
#include <cstring>
#include <vector>

using namespace uml::emulator::tests;

namespace {

namespace v2 = uml::cpu::arm64::jit::v2;
using uml::cpu::arm64::jit::detail::ExecutableArena;
using v2::Fixup;
using v2::FixupKind;
using v2::FixupTable;

constexpr std::uint64_t mib = 1024U * 1024U;
constexpr std::uint32_t b_word = 0x1400'0000U;
constexpr std::uint32_t bcond_word = 0x5400'0000U;
constexpr std::uint32_t tbz_word = 0x3600'0000U;
constexpr std::uint32_t adr_word = 0x1000'0000U;

[[nodiscard]] std::int64_t decoded_branch26(std::uint32_t word)
{
	return (static_cast<std::int64_t>(word & 0x03ff'ffffU) << 38 >> 38) * 4;
}

[[nodiscard]] std::int64_t decoded_condition19(std::uint32_t word)
{
	return (static_cast<std::int64_t>((word >> 5) & 0x7'ffffU) << 45 >> 45) * 4;
}

[[nodiscard]] std::int64_t decoded_test14(std::uint32_t word)
{
	return (static_cast<std::int64_t>((word >> 5) & 0x3fffU) << 50 >> 50) * 4;
}

[[nodiscard]] std::int64_t decoded_address21(std::uint32_t word)
{
	const auto value = ((word >> 29) & 3U) | (((word >> 5) & 0x7'ffffU) << 2);
	return static_cast<std::int64_t>(value) << 43 >> 43;
}

/* One word of `kind` at the unit's start, aimed at a thunk entry `distance`
 * bytes from it. The unit is installed at `code`; its thunk is at
 * `code + distance` less the entry's offset in it. */
[[nodiscard]] bool resolves(FixupKind kind, std::int64_t distance,
			    std::uint32_t &word)
{
	FixupTable table;
	require(table.add({.word = 0, .kind = kind, .external = true,
			   .target = 0}));
	std::array<std::uint32_t, 4> words{word, 0xd503'201fU, 0xd503'201fU,
					   0xd503'201fU};
	const std::uint64_t code = 0x1'8000'0000ULL;
	const auto ok = table.resolve(words, code, code + distance);
	word = words[0];
	require(words[1] == 0xd503'201fU);
	return ok;
}

void each_form_reaches_exactly_its_range()
{
	struct Case {
		FixupKind kind;
		std::uint32_t base;
		std::int64_t lowest;
		std::int64_t highest;
		std::int64_t (*decode)(std::uint32_t);
		/* The low bits that are not displacement (B has none). */
		std::uint32_t kept;
	};
	const std::array cases{
		Case{FixupKind::branch26, b_word, -128 * std::int64_t(mib),
		     128 * std::int64_t(mib) - 4, decoded_branch26, 0},
		Case{FixupKind::condition19, bcond_word, -std::int64_t(mib),
		     std::int64_t(mib) - 4, decoded_condition19, 3},
		Case{FixupKind::test14, tbz_word, -32 * 1024, 32 * 1024 - 4,
		     decoded_test14, 3},
	};
	for (const auto &c : cases) {
		for (const auto distance : {std::int64_t{0}, std::int64_t{4},
					    std::int64_t{-4}, c.lowest, c.highest}) {
			auto word = c.base | c.kept;
			require(resolves(c.kind, distance, word));
			require(c.decode(word) == distance);
			/* The rest of the word is as it was. */
			require((c.kind == FixupKind::branch26
					 ? (word & 0xfc00'0000U)
					 : (word & 0xff00'001fU)) ==
				(c.kind == FixupKind::branch26
					 ? c.base
					 : (c.base | c.kept)));
		}
		for (const auto distance :
		     {c.lowest - 4, c.highest + 4, c.lowest - 1 * 4096,
		      c.highest + 1 * 4096}) {
			auto word = c.base | c.kept;
			require(!resolves(c.kind, distance, word));
			require(word == (c.base | c.kept));
		}
		/* A form that counts words refuses a displacement that is not one. */
		auto word = c.base;
		require(!resolves(c.kind, 2, word));
		require(word == c.base);
	}
	for (const auto distance : {std::int64_t{0}, std::int64_t{1}, std::int64_t{-1},
				    std::int64_t{3}, -std::int64_t(mib),
				    std::int64_t(mib) - 1}) {
		auto word = adr_word | 5U;
		require(resolves(FixupKind::address21, distance, word));
		require(decoded_address21(word) == distance);
		require((word & 0x9f00'001fU) == (adr_word | 5U));
	}
	for (const auto distance : {-std::int64_t(mib) - 1, std::int64_t(mib)}) {
		auto word = adr_word;
		require(!resolves(FixupKind::address21, distance, word));
		require(word == adr_word);
	}
}

void a_unit_that_misses_one_fixup_is_refused_whole()
{
	/* A branch to the near thunk, a conditional to a word of the unit, and a
	 * far test branch: the far one refuses the unit and changes nothing. */
	FixupTable table;
	require(table.add({.word = 0, .kind = FixupKind::branch26, .external = true,
			   .target = 16}));
	require(table.add({.word = 1, .kind = FixupKind::condition19,
			   .external = false, .target = 3}));
	require(table.add({.word = 2, .kind = FixupKind::test14, .external = true,
			   .target = 0}));
	const std::array<std::uint32_t, 4> original{b_word, bcond_word, tbz_word,
						    0xd503'201fU};
	auto words = original;
	const std::uint64_t code = 0x1'8000'0000ULL;
	require(!table.resolve(words, code, code + 64 * mib));
	require(words == original);
	require(table.resolve(words, code, code - 16));
	require(decoded_branch26(words[0]) == -16 + 16);
	require(decoded_condition19(words[1]) == 8);
	require(decoded_test14(words[2]) == -16 - 8);
	/* A target the unit does not hold is refused as well. */
	FixupTable outside;
	require(outside.add({.word = 0, .kind = FixupKind::condition19,
			     .external = false, .target = 9}));
	auto again = original;
	require(!outside.resolve(again, code, code));
	require(again == original);
}

void the_table_holds_its_stated_capacity()
{
	static_assert(v2::fixup_capacity == 64U * 4U);
	FixupTable table;
	for (std::size_t index = 0; index < v2::fixup_capacity; ++index)
		require(table.add({.word = 0, .kind = FixupKind::branch26,
				   .external = true, .target = 0}));
	require(!table.add({}));
	require(table.size() == v2::fixup_capacity);
	table.clear();
	require(table.size() == 0 && table.add({}));
}

/* A synthetic slab layout as the Mac has it: an arena of 173 MiB cut into
 * slabs of 64 MiB, far from the image. A unit branches to its own slab's
 * thunk, which is never farther than a slab away, and never to another's. */
void a_unit_reaches_the_thunks_of_its_slab_only()
{
	constexpr std::uint64_t arena = 0x2'0000'0000ULL;
	constexpr std::uint64_t slab = 64 * mib;
	constexpr std::uint64_t arena_bytes = 173 * mib;
	for (std::uint64_t offset = 0; offset < arena_bytes; offset += 4 * mib + 16) {
		const auto own = arena + offset - offset % slab;
		std::array<std::uint32_t, 2> words{b_word, bcond_word};
		FixupTable table;
		require(table.add({.word = 0, .kind = FixupKind::branch26,
				   .external = true, .target = 24}));
		require(table.resolve(words, arena + offset, own));
		/* Another slab's copy, two slabs away, is out of reach whenever the
		 * displacement leaves the form's range. */
		const auto other = own >= arena + 2 * slab ? own - 2 * slab
							   : own + 2 * slab;
		auto elsewhere = std::array<std::uint32_t, 2>{b_word, bcond_word};
		const auto displacement = static_cast<std::int64_t>(other + 24) -
			static_cast<std::int64_t>(arena + offset);
		require(table.resolve(elsewhere, arena + offset, other) ==
			(displacement >= -128 * std::int64_t(mib) &&
			 displacement <= 128 * std::int64_t(mib) - 4));
	}
	/* The last word of a slab reaches its slab's copy, which is what the
	 * call (BL, the same field as B) of a straddling run's member needs at
	 * most: the farthest a member is from the shared check is a slab less a
	 * word. */
	for (std::uint64_t slab_start = 0; slab_start < arena_bytes; slab_start += slab) {
		std::array<std::uint32_t, 2> last{b_word, bcond_word};
		FixupTable last_table;
		require(last_table.add({.word = 0, .kind = FixupKind::branch26,
					.external = true, .target = 0}));
		require(last_table.resolve(last, arena + slab_start + slab - 4,
					   arena + slab_start));
	}
	/* A unit that a layout without slabs put 200 MiB from the only copy. */
	std::array<std::uint32_t, 2> words{b_word, bcond_word};
	FixupTable table;
	require(table.add({.word = 0, .kind = FixupKind::branch26,
			   .external = true, .target = 24}));
	require(!table.resolve(words, arena + 200 * mib, arena));
	require(words[0] == b_word);
}

[[nodiscard]] std::uint32_t word_at(const std::byte *base, std::size_t offset)
{
	std::uint32_t word{};
	std::memcpy(&word, base + offset, sizeof(word));
	return word;
}

void the_arena_cuts_slabs_and_writes_a_thunk_copy_in_each()
{
	require(ExecutableArena::available());
	constexpr std::size_t slab = 32 * 1024;
	constexpr std::size_t size = 4 * slab;
	std::vector<std::uint32_t> thunk{0xaaaa'0001U, 0xaaaa'0002U, 0xaaaa'0003U,
					 0xaaaa'0004U, 0xaaaa'0005U};
	ExecutableArena arena{size};
	require(arena.valid());
	arena.enable_slabs(thunk, slab);

	const std::vector<std::uint32_t> block(600, 0xd503'201fU); /* 2400 bytes */
	/* Placing writes nothing; the first store puts slab 0's copy first. */
	const auto planned = arena.placement(block.size() * 4);
	require(planned && planned.thunk == planned.code - 32);
	auto *base = static_cast<const std::byte *>(planned.thunk);
	auto *first = static_cast<std::byte *>(arena.store(block));
	require(first == planned.code);
	require(first == base + 32); /* five words, kept 16-aligned */
	for (std::size_t word = 0; word < thunk.size(); ++word)
		require(word_at(base, word * 4) == thunk[word]);

	/* Fill slab 0, then the blocks move to slab 1 after its own copy. */
	std::byte *last = first;
	std::size_t stored = 1;
	while (true) {
		const auto next = arena.placement(block.size() * 4);
		require(next.code != nullptr);
		if (next.thunk != base)
			break;
		require(next.code >= last + block.size() * 4);
		require(next.code + block.size() * 4 <= base + slab);
		last = static_cast<std::byte *>(arena.store(block));
		require(last == next.code);
		++stored;
		require(stored < 64);
	}
	const auto moved = arena.placement(block.size() * 4);
	require(moved.thunk == base + slab && moved.code == base + slab + 32);
	/* The copy of slab 1 is written with the first block placed in it. */
	require(word_at(base, slab) != thunk[0]);
	auto *second = static_cast<std::byte *>(arena.store(block));
	require(second == base + slab + 32);
	for (std::size_t word = 0; word < thunk.size(); ++word)
		require(word_at(base, slab + word * 4) == thunk[word]);

	/* A reset writes the copies again, when a slab is next used. */
	arena.reset();
	thunk.assign({0xbbbb'0001U, 0xbbbb'0002U, 0xbbbb'0003U, 0xbbbb'0004U,
		      0xbbbb'0005U});
	auto *again = static_cast<std::byte *>(arena.store(block));
	require(again == base + 32);
	require(word_at(base, 0) == 0xbbbb'0001U);
	require(word_at(base, slab) == 0xaaaa'0001U); /* not reached yet */
	for (std::size_t index = 1; index < stored; ++index)
		require(arena.store(block) != nullptr);
	while (arena.placement(block.size() * 4).thunk == base)
		require(arena.store(block) != nullptr);
	require(arena.store(block) == base + slab + 32);
	require(word_at(base, slab) == 0xbbbb'0001U);

	/* A block larger than a slab's room is refused, not split. */
	const std::vector<std::uint32_t> huge(slab / 4, 0xd503'201fU);
	require(!arena.placement(huge.size() * 4));
	require(arena.store(huge) == nullptr);
}

void without_slabs_the_arena_places_blocks_as_it_always_has()
{
	require(ExecutableArena::available());
	ExecutableArena arena{64 * 1024};
	require(arena.valid());
	const std::vector<std::uint32_t> three(3, 0xd503'201fU);
	const auto *base = static_cast<const std::byte *>(arena.placement(12).code);
	require(base != nullptr && arena.placement(12).thunk == nullptr);
	std::size_t used = 0;
	for (unsigned index = 0; index < 40; ++index) {
		const auto planned = arena.placement(12);
		auto *stored = arena.store(three);
		require(stored == base + ((used + 15U) & ~std::size_t{15}));
		require(planned.code == stored);
		used = (used + 15U & ~std::size_t{15}) + 12;
	}
}

} // namespace

int main()
{
	require(jit_available() == 1);
	arm64_jit_emitter_test::out_of_range_literal_uses_cold_absolute_fallback();
	arm64_jit_emitter_test::two_pointer_literals_use_the_fixed_capacity_pool();
	arm64_jit_emitter_test::two_out_of_range_literals_use_independent_cold_fallbacks();
	arm64_jit_emitter_test::constant_materialization_starts_at_the_first_nonzero_half();
	arm64_jit_emitter_test::constant_materialization_uses_inversion_only_when_shorter();
	each_form_reaches_exactly_its_range();
	a_unit_that_misses_one_fixup_is_refused_whole();
	the_table_holds_its_stated_capacity();
	a_unit_reaches_the_thunks_of_its_slab_only();
	the_arena_cuts_slabs_and_writes_a_thunk_copy_in_each();
	without_slabs_the_arena_places_blocks_as_it_always_has();
	return 0;
}
