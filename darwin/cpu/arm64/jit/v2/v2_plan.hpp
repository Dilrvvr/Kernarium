// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "cpu/arm64/jit/v2/v2_cssc.hpp"
#include "cpu/arm64/jit/v2/v2_exclusive.hpp"
#include "cpu/arm64/jit/v2/v2_fixups.hpp"
#include "cpu/arm64/jit/v2/v2_fp.hpp"
#include "cpu/arm64/jit/v2/v2_memory.hpp"
#include "cpu/arm64/jit/v2/v2_system.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <type_traits>

namespace uml::cpu::arm64::detail {
struct SmeEncoding;
} // namespace uml::cpu::arm64::detail

namespace uml::cpu::arm64::jit::v2 {

namespace plan {

/* What register 31 means in a field: the zero register, the stack pointer,
 * or the field is not a register at all (an immediate, a condition). */
enum class Role : std::uint8_t { none, zero, stack };

struct Shape final {
	Role rd{Role::none};
	Role rn{Role::none};
	Role rm{Role::none};
	Role ra{Role::none};
	/* The word reads its destination too (BFM, MOVK). */
	bool rd_read{};
};

enum class Kind : std::uint8_t {
	data_processing,
	pc_relative,
	branch,
	branch_link,
	branch_conditional,
	compare_branch,
	test_branch,
	branch_register,
	branch_register_link,
	memory,
	sm0_spill,
	sme_terminal,
	streaming_data,
	streaming_movprfx,
	streaming_memory,
	streaming_fp_memory,
	illegal,
	fp_data,
	/* A FEAT_CSSC word on a host without the extension (v2_cssc.hpp). */
	cssc,
	pacga,
	xpac,
	/* A system word, and one that ends its unit (MSR FPCR, SVC, BRK). */
	system,
	system_end,
	/* A HINT: a word that does nothing the guest can see. */
	hint,
	/* A FEAT_MOPS prologue or epilogue: the unit's last word, or the first of
	 * the three words of a sequence that ends it. */
	mops_end,
	/* An exclusive that no run fuses, or a CASP: the unit's last word
	 * (v2_exclusive.hpp). */
	exclusive,
	/* A word v2 does not lower, or one that a sequence's first word covers. */
	unlowered,
};

/* The decode of one word. */
struct Decoded final {
	Kind kind;
	Shape shape;
	/* The access, for Kind::memory. */
	MemoryForm memory{};
	/* The word, for Kind::fp_data. */
	FpForm fp{};
	/* The word, for Kind::system and Kind::system_end. */
	SystemForm system{};
	/* The word, for Kind::cssc. */
	CsscForm cssc{};
	/* The word that stands for this one, where the decode rewrote it. */
	std::uint32_t equivalent{};
	const ::uml::cpu::arm64::detail::SmeEncoding *sme_row{};
};

} // namespace plan

/*
 * What the compiler learned of the words of one unit: the decode of each, the
 * conditional branches that go back to an instruction of the unit, and whether
 * a word may need the guest's vectors. The scan that finds a unit's length
 * makes it (scan_unit), and the lowering of the unit reads it (lower_unit), so
 * that no word is decoded twice. It is the plan of exactly the words it was
 * made from, in the mode it was made for. A plan is made on the stack of the
 * compile that uses it, and its words' slots stay uninitialized until a word
 * is pushed.
 */
class UnitPlan final {
public:
	static constexpr std::size_t capacity = maximum_unit_instructions;
	/* back_edge() of a word that is not a back-edge. */
	static constexpr std::uint8_t no_back_edge = 0xff;

	UnitPlan() noexcept = default;
	UnitPlan(const UnitPlan &) = delete;
	UnitPlan &operator=(const UnitPlan &) = delete;

	/* Starts the plan of a unit, in `tracked` mode with `sme_mode` the
	 * guest's SVCR. */
	void begin(bool tracked, std::uint8_t sme_mode) noexcept
	{
		count_ = 0;
		tracked_ = tracked;
		sme_mode_ = sme_mode;
		may_need_fp_ = false;
		back_edge_targets_ = 0;
		exclusive_.reset();
	}

	/* Adds the decode of the next word. A plan that is full takes no more,
	 * and so has fewer words than its unit: lowering refuses it. */
	void push(const plan::Decoded &decoded) noexcept
	{
		if (count_ == capacity)
			return;
		std::construct_at(&slots_[count_].value, decoded);
		++count_;
	}

	void push_unlowered() noexcept
	{
		push(plan::Decoded{plan::Kind::unlowered, {}});
	}

	/* The plan of an exclusive run: its words are the run's, which hold no
	 * decodes. */
	void set_exclusive(const ExclusiveRun &run) noexcept
	{
		exclusive_ = run;
		count_ = run.length < capacity ? run.length : capacity;
	}

	void set_may_need_fp() noexcept { may_need_fp_ = true; }

	/* The target of the back-edge at `index`, an instruction at or before
	 * it, or none. */
	void set_back_edge(std::size_t index,
			   std::optional<std::uint32_t> target) noexcept
	{
		if (!target) {
			back_edge_[index] = no_back_edge;
			return;
		}
		back_edge_[index] = static_cast<std::uint8_t>(*target);
		back_edge_targets_ |= std::uint64_t{1} << *target;
	}

	/* The words the plan covers. */
	[[nodiscard]] std::size_t count() const noexcept { return count_; }
	[[nodiscard]] bool tracked() const noexcept { return tracked_; }
	[[nodiscard]] std::uint8_t sme_mode() const noexcept { return sme_mode_; }
	/* Whether a word may be one that holds the guest's vectors or its FP
	 * environment (UnitBuilder::note_vectors). */
	[[nodiscard]] bool may_need_fp() const noexcept { return may_need_fp_; }
	/* The run that is the whole unit, if it is one. */
	[[nodiscard]] const std::optional<ExclusiveRun> &exclusive() const noexcept
	{
		return exclusive_;
	}
	/* The decode of the word at `index`, below count() in a plan that is
	 * not an exclusive run's. */
	[[nodiscard]] const plan::Decoded &decoded(std::size_t index) const noexcept
	{
		return slots_[index].value;
	}
	[[nodiscard]] std::uint8_t back_edge(std::size_t index) const noexcept
	{
		return back_edge_[index];
	}
	/* The instructions that a back-edge of the unit branches to, by index. */
	[[nodiscard]] std::uint64_t back_edge_targets() const noexcept
	{
		return back_edge_targets_;
	}

private:
	static_assert(std::is_trivially_destructible_v<plan::Decoded>);
	static_assert(capacity <= no_back_edge);

	union Slot {
		Slot() noexcept {}
		plan::Decoded value;
	};

	std::size_t count_{};
	bool tracked_{};
	std::uint8_t sme_mode_{};
	bool may_need_fp_{};
	std::uint64_t back_edge_targets_{};
	std::optional<ExclusiveRun> exclusive_;
	std::array<std::uint8_t, capacity> back_edge_;
	std::array<Slot, capacity> slots_;
};

} // namespace uml::cpu::arm64::jit::v2
