// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

namespace uml::cpu::arm64::jit::v2 {

/* The A64 forms whose displacement a unit takes when it is installed. A unit
 * is compiled before its address is known: it holds these words with the
 * displacement field zero, and resolve() fills each one in once the unit's
 * place and its slab's thunk copy are known. */
enum class FixupKind : std::uint8_t {
	/* B, BL: imm26 words, +-128 MiB. */
	branch26,
	/* B.cond, CBZ, CBNZ: imm19 words, +-1 MiB. */
	condition19,
	/* TBZ, TBNZ: imm14 words, +-32 KiB. */
	test14,
	/* ADR: immhi:immlo bytes, +-1 MiB. */
	address21,
};

/* Whether the form encodes `displacement` (bytes from the word to its
 * target): in range, and a whole number of words where the form counts words. */
[[nodiscard]] bool fixup_reaches(FixupKind kind,
				 std::int64_t displacement) noexcept;

struct Fixup final {
	/* The word to patch, by index in the unit. */
	std::uint16_t word{};
	FixupKind kind{};
	/* A target inside the unit is a word index; an external one is a byte
	 * offset in the thunk copy of the unit's slab. */
	bool external{};
	std::uint32_t target{};
};

/* Every lowering states how many fixups one guest instruction takes at most
 * (`fixups_per_instruction`, checked where it is lowered), so a unit of
 * `maximum_unit_instructions` cannot overflow the table. */
inline constexpr std::size_t maximum_unit_instructions = 64;
inline constexpr std::size_t fixups_per_instruction = 4;
inline constexpr std::size_t fixup_capacity =
	maximum_unit_instructions * fixups_per_instruction;

class FixupTable final {
public:
	[[nodiscard]] bool add(Fixup fixup) noexcept;
	void clear() noexcept { count_ = 0; }
	/* Drops the fixups after the first `count`. */
	void truncate(std::size_t count) noexcept
	{
		if (count < count_)
			count_ = count;
	}
	/* Sets the target of the fixup at `index`, a word of the unit. */
	void retarget(std::size_t index, std::uint32_t target) noexcept
	{
		if (index < count_)
			fixups_[index].target = target;
	}
	[[nodiscard]] std::size_t size() const noexcept { return count_; }
	[[nodiscard]] std::span<const Fixup> fixups() const noexcept
	{
		return {fixups_.data(), count_};
	}

	/* Fills in the displacement of every fixup in `words`, the unit that will
	 * run at address `code`, whose slab's thunk copy starts at `thunk`. Each
	 * displacement is checked first: when any is out of reach (or a target is
	 * outside the unit) it returns false and has changed no word, so a unit
	 * that does not reach its thunks is never emitted. */
	[[nodiscard]] bool resolve(std::span<std::uint32_t> words,
				   std::uint64_t code,
				   std::uint64_t thunk) const noexcept;

private:
	std::array<Fixup, fixup_capacity> fixups_{};
	std::size_t count_{};
};

} // namespace uml::cpu::arm64::jit::v2
