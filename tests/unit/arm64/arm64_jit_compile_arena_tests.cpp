// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * The arena of an executor's compilations (jit_compile_arena.hpp): what it
 * hands out and takes back, and that a compilation in it emits exactly the
 * words of one on the heap and, once the arena has served one, allocates
 * nothing.
 */
#include "cpu/arm64/aarch32/guest_key.hpp"
#include "cpu/arm64/jit/a32/a32_compiler.hpp"
#include "cpu/arm64/jit/jit_cache_geometry.hpp"
#include "cpu/arm64/jit/jit_compile_arena.hpp"
#include "allocation_failure.hpp"
#include "require.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <vector>

namespace {

namespace arm64 = ::uml::cpu::arm64;
namespace jit = ::uml::cpu::arm64::jit;

using uml::testing::require;

/* Resolvers that give every key its own record, as the executor's do. */
const void *direct_record(void *, std::uint64_t key)
{
	return reinterpret_cast<const void *>(
		0x7000000000ULL + ((key * 0x9e3779b97f4a7c15ULL) >> 24U & 0xfffffff0ULL));
}
const void *indirect_record(void *, std::uint64_t key)
{
	return reinterpret_cast<const void *>(
		0x7800000000ULL + ((key * 0xc2b2ae3d27d4eb4fULL) >> 24U & 0xfffffff0ULL));
}

struct Words final {
	std::vector<std::uint32_t> words;
	std::vector<std::uint64_t> relocations;
	std::array<std::uint64_t, 9> facts{};
	bool operator==(const Words &) const = default;
};

Words capture(const arm64::JitTranslation &result)
{
	Words captured;
	captured.words.assign(result.words.begin(), result.words.end());
	for (const auto &relocation : result.relocations) {
		captured.relocations.push_back(relocation.word);
		captured.relocations.push_back(relocation.key);
		captured.relocations.push_back(
			static_cast<std::uint64_t>(relocation.kind));
	}
	captured.facts = {result.executable_words, result.hot_words,
		result.internal_entry_word, result.guest_instructions,
		result.memory_write_mask, result.direct_memory_write_mask,
		static_cast<std::uint64_t>(result.accesses_fp_state) |
			static_cast<std::uint64_t>(result.native_fp) << 1U |
			static_cast<std::uint64_t>(result.link_target_safe) << 2U |
			static_cast<std::uint64_t>(result.guest_illegal) << 3U,
		result.direct_link_refusals, result.indirect_link_refusals};
	return captured;
}

Words compile_aarch32(std::uint64_t key, std::span<const std::byte> bytes,
	bool tracked, jit::CompileArena *arena)
{
	jit::a32::A32Compiler compiler{
		nullptr, &direct_record, tracked, &indirect_record, arena};
	return capture(compiler.compile({.key = key, .bytes = bytes}).translation);
}

/* A32: a counted loop with memory in it, and a straight block; T32 likewise. */
const std::array<std::vector<std::uint32_t>, 3> a32_blocks{{
	{0xe2500001U /* subs r0, r0, #1 */, 0x1afffffdU /* bne .-8 */},
	{0xe3a00001U, 0xe2800001U, 0xe5901000U, 0xe5801004U, 0xe1a00000U,
	 0xea000002U},
	{0xe2500001U, 0xe5911000U, 0xe5821000U, 0x1afffffbU},
}};
const std::array<std::vector<std::uint16_t>, 2> t32_blocks{{
	{0x3801U /* subs r0, #1 */, 0xd1fdU /* bne .-6 */},
	{0x2001U, 0x3001U, 0x6801U, 0x6041U, 0xe002U},
}};

std::vector<std::byte> bytes_of(const std::vector<std::uint32_t> &words)
{
	std::vector<std::byte> bytes(words.size() * sizeof(std::uint32_t));
	std::memcpy(bytes.data(), words.data(), bytes.size());
	return bytes;
}

std::vector<std::byte> bytes_of(const std::vector<std::uint16_t> &halves)
{
	std::vector<std::byte> bytes(halves.size() * sizeof(std::uint16_t));
	std::memcpy(bytes.data(), halves.data(), bytes.size());
	return bytes;
}

void the_arena_hands_out_in_order_and_takes_everything_back()
{
	jit::CompileArena arena{256};
	require(arena.capacity() == 256 && arena.used() == 0);
	auto *first = arena.allocate(10, 1);
	auto *second = arena.allocate(8, 8);
	require(first != nullptr && second != nullptr && first != second);
	require(reinterpret_cast<std::uintptr_t>(second) % 8U == 0);
	require(arena.owns(first) && arena.owns(second));
	require(!arena.owns(&arena));
	const auto mark = arena.mark();
	require(arena.allocate(100, 8) != nullptr);
	arena.rewind(mark);
	require(arena.used() == mark);
	require(arena.allocate(arena.capacity(), 1) == nullptr,
		"a request that does not fit was served");
	require(arena.used() == mark, "a refused request moved the arena");
	arena.reset();
	require(arena.used() == 0);
	auto *again = arena.allocate(10, 1);
	require(again == first, "reset did not start over");
}

void a_container_outgrowing_the_arena_takes_the_heap_for_the_rest()
{
	jit::CompileArena arena{64};
	jit::ArenaVector<std::uint32_t> values{
		jit::ArenaAllocator<std::uint32_t>{&arena}};
	values.reserve(8);
	require(arena.owns(values.data()));
	for (std::uint32_t index = 0; index < 100; ++index)
		values.push_back(index);
	require(!arena.owns(values.data()),
		"a vector larger than the arena kept its storage there");
	for (std::uint32_t index = 0; index < 100; ++index)
		require(values[index] == index);
	/* No arena: the heap throughout. */
	jit::ArenaVector<std::uint32_t> plain;
	plain.push_back(1);
	require(!arena.owns(plain.data()));
	require(jit::ArenaAllocator<int>{&arena} ==
		jit::ArenaAllocator<long>{&arena});
	require(!(jit::ArenaAllocator<int>{&arena} == jit::ArenaAllocator<int>{}));
}

void emits_the_heap_compilations_words_in_an_arena_of(std::size_t capacity)
{
	jit::CompileArena arena{capacity};
	for (const bool tracked : {false, true}) {
		for (const auto &block : a32_blocks) {
			const auto bytes = bytes_of(block);
			const auto key = arm64::aarch32::a32_key(0x10000);
			const auto heap = compile_aarch32(key, bytes, tracked, nullptr);
			require(!heap.words.empty());
			arena.reset();
			require(compile_aarch32(key, bytes, tracked, &arena) == heap,
				"an A32 block differs in the arena");
		}
		for (const auto &block : t32_blocks) {
			const auto bytes = bytes_of(block);
			const auto key = arm64::aarch32::t32_key(0x10000);
			const auto heap = compile_aarch32(key, bytes, tracked, nullptr);
			require(!heap.words.empty());
			arena.reset();
			require(compile_aarch32(key, bytes, tracked, &arena) == heap,
				"a T32 block differs in the arena");
		}
	}
}

/* In the legacy executor's arena and in the v2 executor's, which is smaller
 * by what the v2 context has grown. */
void a_compilation_in_the_arena_emits_the_heap_compilations_words()
{
	emits_the_heap_compilations_words_in_an_arena_of(arm64::compile_arena_bytes);
	emits_the_heap_compilations_words_in_an_arena_of(
		arm64::jit_v2_compile_arena_bytes());
}

void a_compilation_that_fits_the_arena_allocates_nothing()
{
	/* The v2 executor's arena, the smaller of the two: what fits it fits the
	 * legacy executor's. */
	jit::CompileArena arena{arm64::jit_v2_compile_arena_bytes()};
	const auto check_aarch32 = [&](std::uint64_t key,
		const std::vector<std::byte> &bytes) {
		arena.reset();
		jit::a32::A32Compiler compiler{
			nullptr, &direct_record, false, &indirect_record, &arena};
		uml::testing::begin_allocation_count();
		const auto result = compiler.compile({.key = key, .bytes = bytes});
		const auto allocations = uml::testing::end_allocation_count();
		require(!result.translation.words.empty());
		require(allocations == 0,
			"an AArch32 compilation in the arena allocated from the heap");
	};
	for (const auto &block : a32_blocks)
		check_aarch32(arm64::aarch32::a32_key(0x10000), bytes_of(block));
	for (const auto &block : t32_blocks)
		check_aarch32(arm64::aarch32::t32_key(0x10000), bytes_of(block));
}

/* An arena of no capacity takes no heap storage itself and serves nothing:
 * every container of a compilation is the heap's, as with no arena. */
void an_arena_of_no_capacity_allocates_nothing_and_serves_nothing()
{
	uml::testing::begin_allocation_count();
	{
		jit::CompileArena none{0};
		const auto made = uml::testing::end_allocation_count();
		require(made == 0, "an arena of no capacity allocated storage");
		require(none.capacity() == 0 && none.used() == 0);
		require(none.allocate(1, 1) == nullptr,
			"an arena of no capacity served a request");
		require(none.allocate(0, 1) == nullptr);
		jit::ArenaVector<std::uint32_t> values{
			jit::ArenaAllocator<std::uint32_t>{&none}};
		for (std::uint32_t index = 0; index < 10; ++index)
			values.push_back(index);
		require(!none.owns(values.data()) && none.used() == 0,
			"a container took storage from an arena of no capacity");
		for (std::uint32_t index = 0; index < 10; ++index)
			require(values[index] == index);
		none.reset();
	}

}

void the_compile_arena_is_charged_to_every_executor()
{
	/* Whatever the arena costs comes out of the code arena: the geometry's
	 * total does not exceed the budget it was derived from. */
	for (const std::size_t budget :
		{std::size_t{64} << 20U, std::size_t{256} << 20U, std::size_t{2} << 30U}) {
		const auto geometry = arm64::derive_jit_cache_geometry(budget, 1);
		require(geometry.valid() && geometry.total_bytes() <= budget);
		require(geometry.total_bytes() >= arm64::compile_arena_bytes);
		/* The v2 executor's arena is smaller by what its context has
		 * grown, and is charged at that size, never more than the legacy
		 * executor's. */
		require(arm64::jit_v2_compile_arena_bytes() <=
			arm64::compile_arena_bytes);
	}
}

} // namespace

int main()
{
	the_arena_hands_out_in_order_and_takes_everything_back();
	a_container_outgrowing_the_arena_takes_the_heap_for_the_rest();
	a_compilation_in_the_arena_emits_the_heap_compilations_words();
	a_compilation_that_fits_the_arena_allocates_nothing();
	an_arena_of_no_capacity_allocates_nothing_and_serves_nothing();
	the_compile_arena_is_charged_to_every_executor();
	return 0;
}
