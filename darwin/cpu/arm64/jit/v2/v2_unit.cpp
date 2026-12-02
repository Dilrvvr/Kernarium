// SPDX-License-Identifier: GPL-2.0-or-later
#include "cpu/arm64/jit/v2/v2_unit.hpp"

namespace uml::cpu::arm64::jit::v2 {

UnitBuilder::UnitBuilder(std::uint64_t pc, std::size_t length,
			 bool tbi) noexcept
{
	reset(pc, length, tbi);
}

void UnitBuilder::reset(std::uint64_t pc, std::size_t length,
			bool tbi) noexcept
{
	count_ = 0;
	fixups_.clear();
	pending_count_ = 0;
	site_count_ = 0;
	cold_exit_count_ = 0;
	back_edge_test_count_ = 0;
	sp_proven_ = false;
	store_mask_ = 0;
	vectors_ = false;
	superblock_ = false;
	fp_environment_ = false;
	restores_entry_state_ = false;
	entry_test_ = false;
	pc_ = pc;
	length_ = length;
	tbi_ = tbi;
	failed_ = false;
	if (length == 0 || length > maximum_unit_instructions) {
		failed_ = true;
		return;
	}
	emit(encode::sub_immediate(host_budget, host_budget,
				   static_cast<unsigned>(length)));
	/* The sign test leaves for the budget exit finish() places; finish()
	 * makes it the store's test in a unit with a store. */
	emit(encode::test_bit_nonzero(host_budget, budget_sign_bit));
}

void UnitBuilder::reserve_entry_test() noexcept
{
	/* The test follows the charge, before any other word: a back-edge to
	 * the first instruction lands after it, and the AOT step enters at it. */
	if (failed_ || entry_test_ || count_ != charge_words) {
		failed_ = true;
		return;
	}
	entry_test_ = true;
	for (unsigned word = 0; word < entry_test_words; ++word)
		emit(encode::nop);
}

void UnitBuilder::emit(std::uint32_t word) noexcept
{
	if (count_ == words_.size()) {
		failed_ = true;
		return;
	}
	words_[count_++] = word;
}

void UnitBuilder::load_constant(unsigned host, std::uint64_t value) noexcept
{
	bool first = true;
	for (unsigned halfword = 0; halfword < 4; ++halfword) {
		const auto part = static_cast<std::uint16_t>(value >> (16U * halfword));
		if (part == 0)
			continue;
		emit(first ? encode::movz(host, part, halfword)
			   : encode::movk(host, part, halfword));
		first = false;
	}
	if (first)
		emit(encode::movz(host, 0, 0));
}

void UnitBuilder::load_guest(unsigned host, unsigned guest) noexcept
{
	emit(encode::load_sp(host, guest_slot(guest)));
}

void UnitBuilder::store_guest(unsigned host, unsigned guest) noexcept
{
	emit(encode::store_sp(host, guest_slot(guest)));
}

std::size_t UnitBuilder::emit_forward(std::uint32_t word,
				      FixupKind kind) noexcept
{
	const auto index = count_;
	emit(word);
	/* The target is set when the label is bound. */
	if (!fixups_.add({.word = static_cast<std::uint16_t>(index), .kind = kind,
			  .external = false, .target = 0}))
		failed_ = true;
	return index;
}

void UnitBuilder::bind_forward(std::size_t word) noexcept
{
	/* Fixups are kept in the order they are added, so the one of `word` is
	 * found by its index. */
	auto &table = fixups_;
	for (std::size_t index = 0; index < table.size(); ++index) {
		if (table.fixups()[index].word == word &&
		    !table.fixups()[index].external) {
			table.retarget(index, static_cast<std::uint32_t>(count_));
			return;
		}
	}
	failed_ = true;
}

void UnitBuilder::branch_to_exit(ExitKind kind, std::uint32_t index) noexcept
{
	const auto row = exit_row(kind);
	if (!thunk_has_exit(row.event)) {
		failed_ = true;
		return;
	}
	const auto refund = exit_refund(kind, static_cast<std::uint32_t>(length_),
					index);
	if (refund != 0)
		emit(encode::add_immediate(host_budget, host_budget, refund));
	const auto word = count_;
	emit(encode::branch);
	if (!fixups_.add({.word = static_cast<std::uint16_t>(word),
			  .kind = FixupKind::branch26, .external = true,
			  .target = thunk_exit_offset(row.event)}))
		failed_ = true;
}

void UnitBuilder::exit(ExitKind kind, std::uint32_t index,
		       std::uint64_t target) noexcept
{
	load_constant(scratch0, exit_resume_pc(kind, pc_, index, target));
	branch_to_exit(kind, index);
}

void UnitBuilder::exit_register(ExitKind kind, std::uint32_t index) noexcept
{
	branch_to_exit(kind, index);
}

void UnitBuilder::link_exit(ExitKind kind, std::uint32_t index,
			    std::uint64_t target) noexcept
{
	const auto row = exit_row(kind);
	if (!thunk_has_exit(row.event) || row.resume != Resume::target) {
		failed_ = true;
		return;
	}
	const auto refund = exit_refund(kind, static_cast<std::uint32_t>(length_),
					index);
	if (refund != 0)
		emit(encode::add_immediate(host_budget, host_budget, refund));
	/* The word a link patches: while it is a nop, the unit goes on to leave. */
	const auto patch = count_;
	emit(encode::nop);
	load_constant(scratch0, exit_resume_pc(kind, pc_, index, target));
	emit(encode::address_behind(scratch1,
				    static_cast<unsigned>(count_ - patch)));
	const auto word = count_;
	emit(encode::branch);
	if (!fixups_.add({.word = static_cast<std::uint16_t>(word),
			  .kind = FixupKind::branch26, .external = true,
			  .target = thunk_link_offset()}))
		failed_ = true;
}

static_assert(indirect_entry_count == 4096 && sizeof(IndirectEntry) == 16,
	      "the probe's index is 12 bits and its entries 16 bytes");

void UnitBuilder::exit_indirect(ExitKind kind, std::uint32_t index,
				unsigned host) noexcept
{
	const auto row = exit_row(kind);
	if (!thunk_has_exit(row.event) || row.resume != Resume::target ||
	    !guest_in_host(host)) {
		failed_ = true;
		return;
	}
	const auto refund = exit_refund(kind, static_cast<std::uint32_t>(length_),
					index);
	if (refund != 0)
		emit(encode::add_immediate(host_budget, host_budget, refund));
	/* T0, T1, T2 are the scratch registers. The key is the target with the
	 * dispatch's tag, which no target with bits above 47 can equal, and a
	 * misaligned target differs in its low bits from any key that was
	 * trained; an entry that was never trained or was cleared is zero, and
	 * the tag is not. No instruction here sets the flags. */
	emit(encode::load_pair(scratch0, scratch2, 31, UML_V2_SLOT_ITAB));
	emit(encode::ubfx(scratch1, host, 48, 16));
	const auto high = emit_forward(encode::compare_nonzero(scratch1),
				       FixupKind::condition19);
	emit(encode::ubfx(scratch1, host, 2, 12));
	emit(encode::add_shifted(scratch0, scratch0, scratch1, 4));
	emit(encode::orr_x(scratch2, scratch2, host));
	emit(encode::load_pair(scratch1, scratch0, scratch0, 0));
	emit(encode::eor_shifted_right(scratch1, scratch1, scratch2, 0));
	const auto differs = emit_forward(encode::compare_nonzero(scratch1),
					  FixupKind::condition19);
	emit(encode::branch_register(scratch0));
	bind_forward(high);
	bind_forward(differs);
	emit(encode::move_x(scratch0, host));
	const auto word = count_;
	emit(encode::branch);
	if (!fixups_.add({.word = static_cast<std::uint16_t>(word),
			  .kind = FixupKind::branch26, .external = true,
			  .target = thunk_indirect_offset()}))
		failed_ = true;
}

void UnitBuilder::add_site(std::uint16_t first, std::uint16_t second,
			   const SiteRecord &site, std::uint16_t third) noexcept
{
	if (pending_count_ == pending_.size()) {
		failed_ = true;
		return;
	}
	pending_[pending_count_++] = {first, second, third, site};
}

void UnitBuilder::conditional_exit(std::uint32_t native, FixupKind kind,
				   std::uint32_t index, std::uint64_t target) noexcept
{
	if (cold_exit_count_ == cold_exits_.size()) {
		failed_ = true;
		return;
	}
	const auto word = emit_forward(native, kind);
	cold_exits_[cold_exit_count_++] = {static_cast<std::uint16_t>(word), index,
					   target};
}

void UnitBuilder::back_edge(std::uint32_t inverse, FixupKind kind,
			    std::uint32_t index,
			    std::uint32_t target_index) noexcept
{
	if (target_index > index || index >= length_ ||
	    back_edge_test_count_ == back_edge_tests_.size()) {
		failed_ = true;
		return;
	}
	const auto skip = emit_forward(inverse, kind);
	emit(encode::sub_immediate(host_budget, host_budget,
				   index - target_index + 1U));
	/* The sign test leaves for the target's exit, which finish() places. */
	const auto test = emit_forward(
		encode::test_bit_nonzero(host_budget, budget_sign_bit),
		FixupKind::test14);
	back_edge_tests_[back_edge_test_count_++] = {
		static_cast<std::uint16_t>(test),
		static_cast<std::uint8_t>(target_index)};
	const auto word = count_;
	emit(encode::branch);
	if (!fixups_.add({.word = static_cast<std::uint16_t>(word),
			  .kind = FixupKind::branch26, .external = false,
			  .target = word_of_[target_index]}))
		failed_ = true;
	bind_forward(skip);
}

void UnitBuilder::finish() noexcept
{
	if (failed_)
		return;
	/* A unit that holds the vectors was given the words of its test. */
	if (vectors_ && !entry_test_) {
		failed_ = true;
		return;
	}
	/* A unit with a store is not entered in a dispatch that must track
	 * stores: its charge tests the bit such a dispatch's budget holds set
	 * (store_charge_bit, v2_abi.hpp). */
	if (store_mask_ != 0U)
		words_[1] = encode::test_bit_nonzero(host_budget,
						     store_charge_bit);
	/* The charge's sign test (word 1) leaves for the exit that follows. */
	const auto stub = count_;
	if (!fixups_.add({.word = 1, .kind = FixupKind::test14, .external = false,
			  .target = static_cast<std::uint32_t>(stub)})) {
		failed_ = true;
		return;
	}
	/* The entry test: a unit that computes in floating point needs the
	 * native flag, which only a dispatch that set up the vectors sets, and
	 * any other that holds vector words needs the vectors'. A dispatch that
	 * set up less leaves as the charge does, before anything ran, and
	 * the dispatcher enters the unit again with what it needs. The words a
	 * unit that holds none keeps are the nops they were. */
	if (entry_test_ && vectors_) {
		const auto bit = fp_environment_ ? native_fp_flag_bit
						 : vectors_flag_bit;
		words_[charge_words] =
			encode::load_w(scratch1, 31, UML_V2_SLOT_FLAGS);
		words_[charge_words + 1] = encode::test_bit_zero_w(scratch1, bit);
		if (!fixups_.add({.word = charge_words + 1,
				  .kind = FixupKind::test14, .external = false,
				  .target = static_cast<std::uint32_t>(stub)})) {
			failed_ = true;
			return;
		}
	}
	exit(ExitKind::budget, 0);
	/* The taken side of each conditional branch that is not the unit's last. */
	for (std::size_t index = 0; index < cold_exit_count_ && !failed_; ++index) {
		bind_forward(cold_exits_[index].word);
		link_exit(ExitKind::conditional, cold_exits_[index].index,
			  cold_exits_[index].target);
	}
	/* The exit of each target a back-edge branches back to, one for all the
	 * back-edges to it. */
	std::uint64_t placed = 0;
	for (std::size_t index = 0; index < back_edge_test_count_ && !failed_;
	     ++index) {
		const auto target = back_edge_tests_[index].target_index;
		if ((placed & (std::uint64_t{1} << target)) != 0)
			continue;
		placed |= std::uint64_t{1} << target;
		for (auto other = index; other < back_edge_test_count_; ++other)
			if (back_edge_tests_[other].target_index == target)
				bind_forward(back_edge_tests_[other].word);
		exit(ExitKind::back_edge, target);
	}
	/* The cold stub of each memory access: it names itself in scratch2, so
	 * that the thunk finds its record, and leaves for the thunk. */
	for (std::size_t index = 0; index < pending_count_ && !failed_; ++index) {
		auto site = pending_[index].site;
		site.stub_word = static_cast<std::uint16_t>(count_);
		for (const auto branch : {pending_[index].first,
					  pending_[index].second,
					  pending_[index].third}) {
			if (branch == no_word)
				continue;
			bind_forward(branch);
		}
		emit(encode::address_of_self(scratch2));
		const auto word = count_;
		emit(encode::branch);
		if (!fixups_.add({.word = static_cast<std::uint16_t>(word),
				  .kind = FixupKind::branch26, .external = true,
				  .target = thunk_memory_slow_offset()}))
			failed_ = true;
		sites_[site_count_++] = site;
	}
}

} // namespace uml::cpu::arm64::jit::v2
