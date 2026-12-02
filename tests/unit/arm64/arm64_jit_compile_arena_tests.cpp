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
#include "cpu/arm64/jit/jit_compiler.hpp"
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

Words capture(const arm64::JitCompiler::Result &result)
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

Words compile_a64(std::span<const std::uint32_t> block, bool tracked,
	jit::CompileArena *arena)
{
	arm64::JitCompiler compiler{
		nullptr, &direct_record, tracked, &indirect_record, arena};
	return capture(compiler.compile(0x400000, block));
}

Words compile_aarch32(std::uint64_t key, std::span<const std::byte> bytes,
	bool tracked, jit::CompileArena *arena)
{
	jit::a32::A32Compiler compiler{
		nullptr, &direct_record, tracked, &indirect_record, arena};
	return capture(compiler.compile({.key = key, .bytes = bytes}).translation);
}

/* Blocks that exercise the emitter's lists: translation and cold paths, a
 * literal pool, a fused exclusive run, runs of memory words. */
const std::array<std::vector<std::uint32_t>, 4> a64_blocks{{
	{0xd2800020U,  /* movz x0, #1 */
	 0x91000400U,  /* add x0, x0, #1 */
	 0xf9400001U,  /* ldr x1, [x0] */
	 0xf9000401U,  /* str x1, [x0, #8] */
	 0xa9400c02U,  /* ldp x2, x3, [x0] */
	 0xb5000041U}, /* cbnz x1, +8 */
	{0xc85f7c20U,  /* ldxr x0, [x1] */
	 0x91000400U,  /* add x0, x0, #1 */
	 0xc8027c20U,  /* stxr w2, x0, [x1] */
	 0x35ffffa2U}, /* cbnz w2, -12 */
	{0xf9400000U, 0xf9400401U, 0xf9400802U, 0xf9400c03U, 0xf9401004U,
	 0xf9401405U, 0xf9401806U, 0xf9401c07U, 0xf9000008U, 0xf9000409U,
	 0xf9000c0aU, 0x14000010U},
	{0x91000400U, 0x91000421U, 0x91000442U, 0xd65f03c0U /* ret */},
}};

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

void a_compilation_in_the_arena_emits_the_heap_compilations_words()
{
	jit::CompileArena arena{arm64::compile_arena_bytes};
	for (const bool tracked : {false, true}) {
		for (const auto &block : a64_blocks) {
			const auto heap = compile_a64(block, tracked, nullptr);
			require(!heap.words.empty());
			/* The arena is used again without a reset between the blocks
			 * only when the caller says so: reset, as the executor does. */
			arena.reset();
			require(compile_a64(block, tracked, &arena) == heap,
				"an A64 block differs in the arena");
			arena.reset();
			require(compile_a64(block, tracked, &arena) == heap,
				"an A64 block differs on the arena's second use");
		}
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

void a_compilation_that_fits_the_arena_allocates_nothing()
{
	jit::CompileArena arena{arm64::compile_arena_bytes};
	for (const auto &block : a64_blocks) {
		arena.reset();
		arm64::JitCompiler compiler{
			nullptr, &direct_record, false, &indirect_record, &arena};
		uml::testing::begin_allocation_count();
		const auto result = compiler.compile(0x400000, block);
		const auto allocations = uml::testing::end_allocation_count();
		require(!result.words.empty());
		require(allocations == 0,
			"an A64 compilation in the arena allocated from the heap");
	}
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

void an_arena_that_is_too_small_still_compiles_the_same_block()
{
	jit::CompileArena small{512};
	for (const auto &block : a64_blocks) {
		const auto heap = compile_a64(block, false, nullptr);
		small.reset();
		require(compile_a64(block, false, &small) == heap,
			"a compilation that outgrew its arena differs");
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
	}
}

} // namespace

int main()
{
	the_arena_hands_out_in_order_and_takes_everything_back();
	a_container_outgrowing_the_arena_takes_the_heap_for_the_rest();
	a_compilation_in_the_arena_emits_the_heap_compilations_words();
	a_compilation_that_fits_the_arena_allocates_nothing();
	an_arena_that_is_too_small_still_compiles_the_same_block();
	the_compile_arena_is_charged_to_every_executor();
	return 0;
}
