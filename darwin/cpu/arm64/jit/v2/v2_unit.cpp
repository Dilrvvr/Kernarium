// SPDX-License-Identifier: GPL-2.0-or-later
#include "cpu/arm64/jit/v2/v2_unit.hpp"

#include "cpu/arm64/jit/jit_runtime_contract.hpp"

#include <algorithm>
#include <cstddef>

namespace uml::cpu::arm64::jit::v2 {

UnitBuilder::UnitBuilder(std::uint64_t pc, std::size_t length, bool tbi, UnitMode mode) noexcept {
    reset(pc, length, tbi, mode);
}

void UnitBuilder::reset(std::uint64_t pc, std::size_t length, bool tbi, UnitMode mode) noexcept {
    count_ = 0;
    fixups_.clear();
    pending_count_ = 0;
    inline_site_count_ = 0;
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
    exhausted_ = false;
    ordered_fixups_ = every_fixup;
    pc_ = pc;
    length_ = length;
    tbi_ = tbi;
    mode_ = mode;
    failed_ = false;
    if (length == 0 || length > maximum_unit_instructions) {
        failed_ = true;
        return;
    }
    emit(encode::sub_immediate(host_budget, host_budget, static_cast<unsigned>(length)));
    /* The sign test leaves for the budget exit finish() places; finish()
	 * makes it the store's test in a unit with a store. */
    emit(encode::test_bit_nonzero(host_budget, budget_sign_bit));
}

void UnitBuilder::reserve_entry_test() noexcept {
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

void UnitBuilder::emit(std::uint32_t word) noexcept {
    if (count_ >= word_limit_) {
        exhaust();
        return;
    }
    words_[count_++] = word;
}

void UnitBuilder::load_constant(unsigned host, std::uint64_t value) noexcept {
    bool first = true;
    for (unsigned halfword = 0; halfword < 4; ++halfword) {
        const auto part = static_cast<std::uint16_t>(value >> (16U * halfword));
        if (part == 0)
            continue;
        emit(first ? encode::movz(host, part, halfword) : encode::movk(host, part, halfword));
        first = false;
    }
    if (first)
        emit(encode::movz(host, 0, 0));
}

void UnitBuilder::load_guest(unsigned host, unsigned guest) noexcept {
    emit(encode::load_sp(host, guest_slot(guest)));
}

void UnitBuilder::store_guest(unsigned host, unsigned guest) noexcept {
    emit(encode::store_sp(host, guest_slot(guest)));
}

void UnitBuilder::record_store(std::uint32_t index, unsigned bytes) noexcept {
    if (!tracking())
        return;
    constexpr unsigned entry = 16;
    static_assert(sizeof(JitStoreRange) == entry && offsetof(JitStoreRange, address) == 0 &&
        offsetof(JitStoreRange, size) == 8);
    if (index >= maximum_unit_instructions || bytes == 0 || bytes > 0xffffU) {
        failed_ = true;
        return;
    }
    emit(encode::load_x(scratch2, 31, UML_V2_SLOT_CTX));
    emit(encode::load_x(scratch2, scratch2, UML_V2_CTX_STORES));
    emit(encode::store_x(scratch0, scratch2, index * entry));
    emit(encode::movz(scratch1, static_cast<std::uint16_t>(bytes), 0));
    emit(encode::store_x(scratch1, scratch2, index * entry + 8U));
}

std::size_t UnitBuilder::emit_forward(std::uint32_t word, FixupKind kind) noexcept {
    const auto index = count_;
    emit(word);
    /* The target is set when the label is bound. */
    if (!fixups_.add({.word = static_cast<std::uint16_t>(index),
            .kind = kind,
            .external = false,
            .target = 0}))
        exhaust();
    return index;
}

void UnitBuilder::bind_forward(std::size_t word) noexcept {
    /* Every lowering adds the fixup of the word it has just emitted, so the
	 * fixups are in the order of their words, and the one of `word` is found
	 * by bisection. The ones finish() adds are not, and are no label's. */
    const auto all = fixups_.fixups();
    const auto ordered = all.first(std::min<std::size_t>(all.size(), ordered_fixups_));
    const auto found = std::lower_bound(ordered.begin(), ordered.end(), word,
        [](const Fixup& fixup, std::size_t target) { return fixup.word < target; });
    if (found != ordered.end() && found->word == word && !found->external) {
        fixups_.retarget(
            static_cast<std::size_t>(found - ordered.begin()), static_cast<std::uint32_t>(count_));
        return;
    }
    failed_ = true;
}

void UnitBuilder::branch_to_exit(ExitKind kind, std::uint32_t index) noexcept {
    const auto row = exit_row(kind);
    /* An exit past the unit's last word has a refund of no count. */
    if (!thunk_has_exit(row.event) || index + (row.counted ? 1U : 0U) > length_) {
        failed_ = true;
        return;
    }
    const auto refund = exit_refund(kind, static_cast<std::uint32_t>(length_), index);
    if (refund != 0)
        emit(encode::add_immediate(host_budget, host_budget, refund));
    const auto word = count_;
    emit(encode::branch);
    if (!fixups_.add({.word = static_cast<std::uint16_t>(word),
            .kind = FixupKind::branch26,
            .external = true,
            .target = thunk_exit_offset(row.event)}))
        exhaust();
}

void UnitBuilder::exit(ExitKind kind, std::uint32_t index, std::uint64_t target) noexcept {
    load_constant(scratch0, exit_resume_pc(kind, pc_, index, target));
    branch_to_exit(kind, index);
}

void UnitBuilder::exit_register(ExitKind kind, std::uint32_t index) noexcept {
    branch_to_exit(kind, index);
}

void UnitBuilder::link_exit(ExitKind kind, std::uint32_t index, std::uint64_t target) noexcept {
    const auto row = exit_row(kind);
    if (unlinked()) {
        if (row.resume != Resume::target) {
            failed_ = true;
            return;
        }
        exit(kind, index, target);
        return;
    }
    if (!thunk_has_exit(row.event) || row.resume != Resume::target ||
        index + (row.counted ? 1U : 0U) > length_) {
        failed_ = true;
        return;
    }
    const auto refund = exit_refund(kind, static_cast<std::uint32_t>(length_), index);
    if (refund != 0)
        emit(encode::add_immediate(host_budget, host_budget, refund));
    /* The word a link patches: while it is a nop, the unit goes on to leave. */
    const auto patch = count_;
    emit(encode::nop);
    load_constant(scratch0, exit_resume_pc(kind, pc_, index, target));
    emit(encode::address_behind(scratch1, static_cast<unsigned>(count_ - patch)));
    const auto word = count_;
    emit(encode::branch);
    if (!fixups_.add({.word = static_cast<std::uint16_t>(word),
            .kind = FixupKind::branch26,
            .external = true,
            .target = thunk_link_offset()}))
        exhaust();
}

static_assert(
    sizeof(IndirectEntry) == 16, "the probe scales the index by 16, the size of an entry");

void UnitBuilder::exit_indirect(ExitKind kind, std::uint32_t index, unsigned host) noexcept {
    const auto row = exit_row(kind);
    if (!thunk_has_exit(row.event) || row.resume != Resume::target ||
        (!guest_in_host(host) && host != scratch0) || index + (row.counted ? 1U : 0U) > length_) {
        failed_ = true;
        return;
    }
    if (unlinked()) {
        /* The target is the PC the dispatcher resumes at. */
        if (host != scratch0)
            emit(encode::move_x(scratch0, host));
        branch_to_exit(kind, index);
        return;
    }
    const auto refund = exit_refund(kind, static_cast<std::uint32_t>(length_), index);
    if (refund != 0)
        emit(encode::add_immediate(host_budget, host_budget, refund));
    /* T0, T1, T2 are the scratch registers. The key is the target with the
	 * dispatch's tag, which no target with bits above 47 can equal, and a
	 * misaligned target differs in its low bits from any key that was
	 * trained; an entry that was never trained or was cleared is zero, and
	 * the tag is not. No instruction here sets the flags. */
    std::size_t high;
    std::size_t differs;
#if UML_JIT_MEASUREMENT
    /* A hit counts itself in the context (a measurement build): `base` and
	 * `work` are scratch registers that the hit no longer needs, `frame`
	 * says which half of the word counts. */
    const auto count_hit = [this](unsigned base, unsigned work, bool frame) noexcept {
        emit(encode::load_x(base, 31, UML_V2_SLOT_CTX));
        emit(encode::load_w(work, base, UML_V2_CTX_PROBE_HITS));
        emit(frame ? encode::add_immediate_shifted(work, work, 16)
                   : encode::add_immediate(work, work, 1));
        emit(encode::store_w(work, base, UML_V2_CTX_PROBE_HITS));
    };
#endif
    /* The entry's index of the target in `source`, in `dest`: the same function
	 * as indirect_index_of (v2_abi.hpp), from the same three constants, and the
	 * only place that emits it. */
    const auto emit_index = [this](unsigned dest, unsigned source) noexcept {
        emit(encode::eor_shifted_right(dest, source, source, indirect_fold_shift));
        emit(encode::ubfx(dest, dest, indirect_index_shift, indirect_index_bits));
    };
    if (host == scratch0) {
        /* The target is in T0 and no other register holds it: all of bits
		 * 63:48 are tested before the tag is merged over them, T2 keeps the
		 * key so that the target is whole again on a miss, and T0 is not
		 * written before the probe can no longer leave with it. */
        emit(encode::ubfx(scratch1, scratch0, 48, 16));
        high = emit_forward(encode::compare_nonzero(scratch1), FixupKind::condition19);
        emit(encode::load_pair(scratch1, scratch2, 31, UML_V2_SLOT_ITAB));
        emit(encode::orr_x(scratch2, scratch2, scratch0));
        emit_index(scratch0, scratch0);
        emit(encode::add_shifted(scratch1, scratch1, scratch0, 4));
        emit(encode::load_pair(scratch0, scratch1, scratch1, 0));
        emit(encode::eor_shifted_right(scratch0, scratch0, scratch2, 0));
        differs = emit_forward(encode::compare_nonzero(scratch0), FixupKind::condition19);
#if UML_JIT_MEASUREMENT
        count_hit(scratch0, scratch2, true);
#endif
        emit(encode::branch_register(scratch1));
        bind_forward(differs);
        emit(encode::ubfx(scratch0, scratch2, 0, 48));
        bind_forward(high);
    } else {
        emit(encode::load_pair(scratch0, scratch2, 31, UML_V2_SLOT_ITAB));
        emit(encode::ubfx(scratch1, host, 48, 16));
        high = emit_forward(encode::compare_nonzero(scratch1), FixupKind::condition19);
        emit_index(scratch1, host);
        emit(encode::add_shifted(scratch0, scratch0, scratch1, 4));
        emit(encode::orr_x(scratch2, scratch2, host));
        emit(encode::load_pair(scratch1, scratch0, scratch0, 0));
        emit(encode::eor_shifted_right(scratch1, scratch1, scratch2, 0));
        differs = emit_forward(encode::compare_nonzero(scratch1), FixupKind::condition19);
#if UML_JIT_MEASUREMENT
        count_hit(scratch1, scratch2, false);
#endif
        emit(encode::branch_register(scratch0));
        bind_forward(high);
        bind_forward(differs);
        emit(encode::move_x(scratch0, host));
    }
    const auto word = count_;
    emit(encode::branch);
    if (!fixups_.add({.word = static_cast<std::uint16_t>(word),
            .kind = FixupKind::branch26,
            .external = true,
            .target = thunk_indirect_offset()}))
        exhaust();
}

void UnitBuilder::mops_exit(std::uint32_t instruction, std::uint32_t index) noexcept {
    const auto first = static_cast<std::uint16_t>(here());
    emit(encode::movz(scratch2, 0, 0));
    emit(encode::movk(scratch2, 0, 1));
    const auto branch = static_cast<std::uint16_t>(here());
    emit(encode::branch);
    if (!fixups_.add({.word = branch,
            .kind = FixupKind::branch26,
            .external = true,
            .target = thunk_mops_offset()}))
        exhaust();
    const auto patch = static_cast<std::uint16_t>(here());
    emit(encode::nop);
    const auto cold = static_cast<std::uint16_t>(here());
    emit(encode::branch);
    if (!fixups_.add({.word = cold,
            .kind = FixupKind::branch26,
            .external = true,
            .target = thunk_link_offset()}))
        exhaust();
    const SiteRecord site{
        .stub_word = first,
        .resume_word = patch,
        .instruction = instruction,
        .index = static_cast<std::uint8_t>(index),
        .helper = Helper::mops_resumable,
    };
    add_site(no_word, no_word, site);
}

void UnitBuilder::straddle_probe(SiteRecord site) noexcept {
    const auto target = thunk_straddle_offset(site.write, site.span);
    if (target == 0) {
        fail();
        return;
    }
    site.stub_word = static_cast<std::uint16_t>(here());
    site.call = true;
    /* The call takes the host's link register, which is the guest's x30 and
     * waits in the frame until the probe has returned. */
    emit(encode::store_x(host_link, 31, UML_V2_SLOT_SPILL));
    const auto branch = static_cast<std::uint16_t>(here());
    emit(encode::branch_link);
    if (!fixups_.add(
            {.word = branch, .kind = FixupKind::branch26, .external = true, .target = target}))
        exhaust();
    emit(encode::load_x(host_link, 31, UML_V2_SLOT_SPILL));
    site.resume_word = static_cast<std::uint16_t>(here());
    add_site(no_word, no_word, site);
}

void UnitBuilder::add_site(std::uint16_t first, std::uint16_t second, const SiteRecord& site,
    std::uint16_t third) noexcept {
    if (pending_count_ >= site_limit_) {
        exhaust();
        return;
    }
    pending_[pending_count_++] = {first, second, third, site};
    if (site.stub_word != 0)
        ++inline_site_count_;
}

void UnitBuilder::rollback(const Checkpoint& mark) noexcept {
    count_ = mark.words;
    fixups_.truncate(mark.fixups);
    pending_count_ = mark.sites;
    inline_site_count_ = mark.inline_sites;
    sp_proven_ = mark.sp_proven;
    failed_ = false;
    exhausted_ = false;
}

bool UnitBuilder::number_sites(std::uint32_t base) noexcept {
    if (failed_ || site_count_ > unnumbered_site - base)
        return false;
    for (std::size_t index = 0; index < site_count_; ++index) {
        if (sites_[index].call)
            continue;
        const auto number = base + static_cast<std::uint32_t>(index);
        const auto word = sites_[index].stub_word;
        words_[word] = encode::movz(scratch2, number & 0xffffU, 0);
        words_[word + 1U] = encode::movk(scratch2, number >> 16U, 1);
    }
    return true;
}

bool UnitBuilder::room_for_finish() const noexcept {
    /* What finish() emits, at most: the budget exit (6 words and 3 fixups
	 * with the two it makes before it), each conditional's linked exit (8
	 * words), each back-edge target's exit (6) and each stub that is not
	 * already in the unit (3 and 1). */
    const auto stubs = pending_count_ - inline_site_count_;
    const auto words = 6U + 8U * cold_exit_count_ + 6U * back_edge_test_count_ + 3U * stubs;
    const auto fixups = 3U + cold_exit_count_ + back_edge_test_count_ + stubs;
    return !failed_ && count_ + words <= word_limit_ && fixups_.size() + fixups <= fixup_capacity;
}

void UnitBuilder::divert_site_branch(
    std::size_t site, std::uint16_t from, std::uint16_t to) noexcept {
    if (site >= pending_count_) {
        failed_ = true;
        return;
    }
    auto& pending = pending_[site];
    if (pending.first == from)
        pending.first = to;
    else if (pending.second == from)
        pending.second = to;
    else if (pending.third == from)
        pending.third = to;
    else
        failed_ = true;
}

void UnitBuilder::branch_back(std::size_t word) noexcept {
    const auto at = count_;
    emit(encode::branch);
    if (!fixups_.add({.word = static_cast<std::uint16_t>(at),
            .kind = FixupKind::branch26,
            .external = false,
            .target = static_cast<std::uint32_t>(word)}))
        exhaust();
}

void UnitBuilder::conditional_exit(
    std::uint32_t native, FixupKind kind, std::uint32_t index, std::uint64_t target) noexcept {
    if (cold_exit_count_ == cold_exits_.size()) {
        exhaust();
        return;
    }
    const auto word = emit_forward(native, kind);
    cold_exits_[cold_exit_count_++] = {static_cast<std::uint16_t>(word), index, target};
}

void UnitBuilder::back_edge(std::uint32_t inverse, FixupKind kind, std::uint32_t index,
    std::uint32_t target_index) noexcept {
    if (unlinked() || target_index > index || index >= length_) {
        failed_ = true;
        return;
    }
    if (back_edge_test_count_ == back_edge_tests_.size()) {
        exhaust();
        return;
    }
    const auto skip = emit_forward(inverse, kind);
    emit(encode::sub_immediate(host_budget, host_budget, index - target_index + 1U));
    /* The sign test leaves for the target's exit, which finish() places. */
    const auto test =
        emit_forward(encode::test_bit_nonzero(host_budget, budget_sign_bit), FixupKind::test14);
    back_edge_tests_[back_edge_test_count_++] = {
        static_cast<std::uint16_t>(test), static_cast<std::uint8_t>(target_index)};
    const auto word = count_;
    emit(encode::branch);
    if (!fixups_.add({.word = static_cast<std::uint16_t>(word),
            .kind = FixupKind::branch26,
            .external = false,
            .target = word_of_[target_index]}))
        exhaust();
    bind_forward(skip);
}

void UnitBuilder::finish(bool streaming) noexcept {
    if (failed_)
        return;
    /* A unit that holds the vectors was given the words of its test. */
    if (((vectors_ || streaming) && !entry_test_) || (vectors_ && streaming)) {
        failed_ = true;
        return;
    }
    /* A unit with a store is not entered in a dispatch that must track
	 * stores: its charge tests the bit such a dispatch's budget holds set
	 * (store_charge_bit, v2_abi.hpp). */
    if (store_mask_ != 0U && !tracking())
        words_[1] = encode::test_bit_nonzero(host_budget, store_charge_bit);
    /* The fixups of the words so far are the ones bind_forward() finds (a
	 * unit finished again keeps them). */
    if (ordered_fixups_ == every_fixup)
        ordered_fixups_ = static_cast<std::uint16_t>(fixups_.size());
    /* The charge's sign test (word 1) leaves for the exit that follows. */
    const auto stub = count_;
    if (!fixups_.add({.word = 1,
            .kind = FixupKind::test14,
            .external = false,
            .target = static_cast<std::uint32_t>(stub)})) {
        exhaust();
        return;
    }
    /* The entry test: a unit that computes in floating point needs the
	 * native flag, which only a dispatch that set up the vectors sets, and
	 * any other that holds vector words needs the vectors'. A dispatch that
	 * set up less leaves as the charge does, before anything ran, and
	 * the dispatcher enters the unit again with what it needs. The words a
	 * unit that holds none keeps are the nops they were. */
    if (entry_test_ && (vectors_ || streaming)) {
        const auto bit = streaming ? UML_V2_STREAMING_BIT
            : fp_environment_      ? native_fp_flag_bit
                                   : vectors_flag_bit;
        words_[charge_words] = encode::load_w(scratch1, 31, UML_V2_SLOT_FLAGS);
        words_[charge_words + 1] = encode::test_bit_zero_w(scratch1, bit);
        if (!fixups_.add({.word = charge_words + 1,
                .kind = FixupKind::test14,
                .external = false,
                .target = static_cast<std::uint32_t>(stub)})) {
            exhaust();
            return;
        }
    }
    exit(ExitKind::budget, 0);
    /* The taken side of each conditional branch that is not the unit's last. */
    for (std::size_t index = 0; index < cold_exit_count_ && !failed_; ++index) {
        bind_forward(cold_exits_[index].word);
        link_exit(ExitKind::conditional, cold_exits_[index].index, cold_exits_[index].target);
    }
    /* The exit of each target a back-edge branches back to, one for all the
	 * back-edges to it. */
    std::uint64_t placed = 0;
    for (std::size_t index = 0; index < back_edge_test_count_ && !failed_; ++index) {
        const auto target = back_edge_tests_[index].target_index;
        if ((placed & (std::uint64_t{1} << target)) != 0)
            continue;
        placed |= std::uint64_t{1} << target;
        for (auto other = index; other < back_edge_test_count_; ++other)
            if (back_edge_tests_[other].target_index == target)
                bind_forward(back_edge_tests_[other].word);
        exit(ExitKind::back_edge, target);
    }
    /* The cold stub of each memory access: it names its record's number in
	 * scratch2 (which number_sites() gives it when the unit is placed), so
	 * that the thunk finds its record, and leaves for the thunk. */
    for (std::size_t index = 0; index < pending_count_ && !failed_; ++index) {
        auto site = pending_[index].site;
        /* A site that has its stub in the unit (a MOPS triple's, a straddle
         * member's) has no branch for one to take. */
        if (site.stub_word != 0) {
            if (pending_[index].first != no_word || pending_[index].second != no_word ||
                pending_[index].third != no_word)
                failed_ = true;
            else
                sites_[site_count_++] = site;
            continue;
        }
        site.stub_word = static_cast<std::uint16_t>(count_);
        for (const auto branch :
            {pending_[index].first, pending_[index].second, pending_[index].third}) {
            if (branch == no_word)
                continue;
            bind_forward(branch);
        }
        emit(encode::movz(scratch2, unnumbered_site & 0xffffU, 0));
        emit(encode::movk(scratch2, unnumbered_site >> 16U, 1));
        const auto word = count_;
        emit(encode::branch);
        if (!fixups_.add({.word = static_cast<std::uint16_t>(word),
                .kind = FixupKind::branch26,
                .external = true,
                .target = thunk_memory_slow_offset()}))
            exhaust();
        sites_[site_count_++] = site;
    }
}

} // namespace uml::cpu::arm64::jit::v2
