// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "cpu/arm64/jit/v2/v2_unit.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

namespace uml::cpu::arm64::jit::v2 {

/*
 * One guest memory access as v2 lowers it: a load or store of a general or a
 * SIMD&FP register or of a pair, by an immediate offset (unsigned, unscaled
 * and unprivileged), a pre- or post-indexed one, a register offset or a
 * literal, and the SIMD structure loads and stores (LD1-LD4, ST1-ST4, to a
 * lane and replicating), the ordered loads and stores (LDAR, STLR, LDAPR,
 * LDAPUR, STLUR) and the single-copy atomic read-modify-writes and
 * compare-and-swaps of FEAT_LSE, each behind the legacy backend's alignment
 * guard (an access that is not naturally aligned, or through a misaligned
 * SP, is the helper's whatever the TLB holds), and DC ZVA, the store of a
 * 64-byte block of zeros. Every other word of the load/store classes
 * (prefetches, exclusive forms) is not lowered, and the legacy backend runs
 * it.
 *
 * The access is a probe of the TLB with the address in scratch0 and, on a
 * hit, the access itself through the delta the entry holds (v2_memory.cpp).
 */
struct MemoryForm final {
	enum class Mode : std::uint8_t {
		offset,
		pre_index,
		post_index,
		register_offset,
		literal,
	};

	Mode mode{Mode::offset};
	/* DC ZVA of the block `rn` addresses: a store of 64 zero bytes. */
	bool zero_block{};
	bool pair{};
	bool load{};
	/* The transfer is of SIMD&FP registers, which are the host's own
	 * q0-q31 while the unit runs. */
	bool vector{};
	/* A SIMD structure transfer of `span` bytes: `access` is the host's
	 * word with its base and post-index fields cleared, and a post-index
	 * form adds `displacement` after the access, or the guest register `rm`
	 * when `post_register`. */
	bool structure{};
	bool post_register{};
	std::uint8_t span{};
	/* An ordered or atomic access: `access` is the guest's word, `rm` its
	 * Rs, `displacement` LDAPUR's and STLUR's offset, and `slow` the
	 * helper the legacy backend assigns the word. */
	enum class Ordering : std::uint8_t {
		none,
		load,
		store,
		atomic,
		compare_swap,
	};
	Ordering ordering{Ordering::none};
	Helper slow{Helper::memory};
	/* The bytes of each register the access transfers. */
	std::uint8_t bytes{};
	std::uint8_t rt{};
	std::uint8_t rt2{};
	/* The base register of every mode but the literal; 31 is SP. */
	std::uint8_t rn{};
	std::uint8_t rm{};
	/* The extend and the shift of a register offset. */
	std::uint8_t option{};
	std::uint8_t amount{};
	/* In bytes: added to the base for the address (offset, pre-index) or
	 * after the access (post-index), or from the PC (literal). */
	std::int32_t displacement{};
	/* The size and opcode bits of the host's own access. */
	std::uint32_t access{};
};

/* The form of `word` when v2 lowers it. A predicate here is strict: reserved
 * and unpredictable allocations are not lowered, so that the legacy backend
 * reports them as it does. */
[[nodiscard]] std::optional<MemoryForm> decode_memory(
	std::uint32_t word) noexcept;

/* Lowers the access `word` of instruction `index` of `unit` (v2_unit.hpp):
 * the check of SP's alignment where SP is the base, the address, the probe
 * and the access, and the writeback; the cold stub is recorded as a site. */
void lower_memory(UnitBuilder &unit, std::uint32_t word,
		  const MemoryForm &form, std::uint32_t index) noexcept;

/* An access of a run: its word, its form and the index of its instruction. */
struct RunMember final {
	std::uint32_t word{};
	MemoryForm form;
	std::uint32_t index{};
};

/* The most accesses one probe serves. */
inline constexpr std::size_t maximum_run = 8;

/* How many of the leading `members`, the accesses of consecutive instructions
 * of a unit, share one probe: all through the same base register in the same
 * direction by an offset (no writeback, no register offset, no literal, no
 * ordered or atomic form), none a load into that base, within 4 KiB of each
 * other and each encodable as the host's offset from the lowest address. One
 * or zero when the first stands alone. */
[[nodiscard]] std::size_t run_length(std::span<const RunMember> members) noexcept;

/* Lowers `members` (run_length of them, two or more) behind one probe: the
 * address of the lowest, the probe of the span of them all, and each access
 * at its offset from the host address. The cold stub is the first access's:
 * what it runs, it runs alone, and the unit leaves after it. */
void lower_run(UnitBuilder &unit, std::span<const RunMember> members) noexcept;

} // namespace uml::cpu::arm64::jit::v2
