// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "cpu/arm64/jit/v2/v2_abi.hpp"
#include "cpu/arm64/jit/v2/v2_fixups.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

namespace uml::cpu::arm64::jit::v2 {

/* The A64 words a unit is made of that are not the guest's own. */
namespace encode {

[[nodiscard]] constexpr std::uint32_t movz(
    unsigned rd, std::uint16_t imm, unsigned halfword) noexcept {
    return 0xd280'0000U | (halfword << 21U) | (std::uint32_t{imm} << 5U) | rd;
}

[[nodiscard]] constexpr std::uint32_t movk(
    unsigned rd, std::uint16_t imm, unsigned halfword) noexcept {
    return 0xf280'0000U | (halfword << 21U) | (std::uint32_t{imm} << 5U) | rd;
}

/* x[rd] = x[rn] -/+ imm12, rn and rd not SP. */
[[nodiscard]] constexpr std::uint32_t sub_immediate(
    unsigned rd, unsigned rn, unsigned imm12) noexcept {
    return 0xd100'0000U | (imm12 << 10U) | (rn << 5U) | rd;
}

[[nodiscard]] constexpr std::uint32_t add_immediate(
    unsigned rd, unsigned rn, unsigned imm12) noexcept {
    return 0x9100'0000U | (imm12 << 10U) | (rn << 5U) | rd;
}

/* x[rt] = [sp + offset], offset a multiple of 8. */
[[nodiscard]] constexpr std::uint32_t load_sp(unsigned rt, unsigned offset) noexcept {
    return 0xf940'03e0U | ((offset / 8U) << 10U) | rt;
}

[[nodiscard]] constexpr std::uint32_t store_sp(unsigned rt, unsigned offset) noexcept {
    return 0xf900'03e0U | ((offset / 8U) << 10U) | rt;
}

/* UBFX x[rd], x[rn], #lsb, #width. */
[[nodiscard]] constexpr std::uint32_t ubfx(
    unsigned rd, unsigned rn, unsigned lsb, unsigned width) noexcept {
    return 0xd340'0000U | (lsb << 16U) | ((lsb + width - 1U) << 10U) | (rn << 5U) | rd;
}

/* x[rd] = x[rn] + (x[rm] << shift). */
[[nodiscard]] constexpr std::uint32_t add_shifted(
    unsigned rd, unsigned rn, unsigned rm, unsigned shift) noexcept {
    return 0x8b00'0000U | (rm << 16U) | (shift << 10U) | (rn << 5U) | rd;
}

/* x[rd] = x[rn] + extend(x[rm]) << amount: option 2 UXTW, 3 UXTX (LSL), 6
 * SXTW, 7 SXTX; rn and rd are not SP. */
[[nodiscard]] constexpr std::uint32_t add_extended(
    unsigned rd, unsigned rn, unsigned rm, unsigned option, unsigned amount) noexcept {
    return 0x8b20'0000U | (rm << 16U) | (option << 13U) | (amount << 10U) | (rn << 5U) | rd;
}

/* LDR and STR of x[rt] or w[rt] at [x[rn], #offset]: offset a multiple of the
 * size, at most 4095 of them. */
[[nodiscard]] constexpr std::uint32_t load_x(unsigned rt, unsigned rn, unsigned offset) noexcept {
    return 0xf940'0000U | ((offset / 8U) << 10U) | (rn << 5U) | rt;
}

[[nodiscard]] constexpr std::uint32_t store_x(unsigned rt, unsigned rn, unsigned offset) noexcept {
    return 0xf900'0000U | ((offset / 8U) << 10U) | (rn << 5U) | rt;
}

[[nodiscard]] constexpr std::uint32_t load_w(unsigned rt, unsigned rn, unsigned offset) noexcept {
    return 0xb940'0000U | ((offset / 4U) << 10U) | (rn << 5U) | rt;
}

[[nodiscard]] constexpr std::uint32_t store_w(unsigned rt, unsigned rn, unsigned offset) noexcept {
    return 0xb900'0000U | ((offset / 4U) << 10U) | (rn << 5U) | rt;
}

/* w[rd] = w[rn] & w[rm]; x[rd] = x[rn] - x[rm]. */
[[nodiscard]] constexpr std::uint32_t and_w(unsigned rd, unsigned rn, unsigned rm) noexcept {
    return 0x0a00'0000U | (rm << 16U) | (rn << 5U) | rd;
}

[[nodiscard]] constexpr std::uint32_t sub_x(unsigned rd, unsigned rn, unsigned rm) noexcept {
    return 0xcb00'0000U | (rm << 16U) | (rn << 5U) | rd;
}

/* x[rd] = x[rn] & ~63, rn the zero register for 31. */
[[nodiscard]] constexpr std::uint32_t and_clear_low_six(unsigned rd, unsigned rn) noexcept {
    return 0x927a'e400U | (rn << 5U) | rd;
}

/* STP xzr, xzr, [x[rn], #offset], offset a multiple of 8 (-512..504). */
[[nodiscard]] constexpr std::uint32_t store_zero_pair(unsigned rn, int offset) noexcept {
    return 0xa900'7c1fU | ((static_cast<std::uint32_t>(offset / 8) & 0x7fU) << 15U) | (rn << 5U);
}

/* CBZ x[rt], with the displacement left to a fixup. */
[[nodiscard]] constexpr std::uint32_t compare_zero(unsigned rt) noexcept {
    return 0xb400'0000U | rt;
}

/* x[rd] = x[rn] ^ (x[rm] >> shift). */
[[nodiscard]] constexpr std::uint32_t eor_shifted_right(
    unsigned rd, unsigned rn, unsigned rm, unsigned shift) noexcept {
    return 0xca40'0000U | (rm << 16U) | (shift << 10U) | (rn << 5U) | rd;
}

/* x[rd] = x[rn] & 15. */
[[nodiscard]] constexpr std::uint32_t and_low_nibble(unsigned rd, unsigned rn) noexcept {
    return 0x9240'0c00U | (rn << 5U) | rd;
}

/* x[rd] = x[rn] & ((1 << bits) - 1), for 1 <= bits <= 63. */
[[nodiscard]] constexpr std::uint32_t and_low_bits(
    unsigned rd, unsigned rn, unsigned bits) noexcept {
    return 0x9240'0000U | ((bits - 1U) << 10U) | (rn << 5U) | rd;
}
/* LDP x[rt], x[rt2], [x[rn], #offset], offset a multiple of 8 (-512..504). */
[[nodiscard]] constexpr std::uint32_t load_pair(
    unsigned rt, unsigned rt2, unsigned rn, int offset) noexcept {
    return 0xa940'0000U | ((static_cast<std::uint32_t>(offset / 8) & 0x7fU) << 15U) | (rt2 << 10U) |
        (rn << 5U) | rt;
}

/* CBNZ x[rt] with the displacement left to a fixup. */
[[nodiscard]] constexpr std::uint32_t compare_nonzero(unsigned rt) noexcept {
    return 0xb500'0000U | rt;
}

/* ADR x[rd], . (its own address). */
[[nodiscard]] constexpr std::uint32_t address_of_self(unsigned rd) noexcept {
    return 0x1000'0000U | rd;
}

/* x[rd] = x[rn] -/+ (imm12 << 12). */
[[nodiscard]] constexpr std::uint32_t sub_immediate_shifted(
    unsigned rd, unsigned rn, unsigned imm12) noexcept {
    return 0xd140'0000U | (imm12 << 10U) | (rn << 5U) | rd;
}

[[nodiscard]] constexpr std::uint32_t add_immediate_shifted(
    unsigned rd, unsigned rn, unsigned imm12) noexcept {
    return 0x9140'0000U | (imm12 << 10U) | (rn << 5U) | rd;
}

/* x[rd] = x[rm], and x[rd] = xzr when rm is 31. */
[[nodiscard]] constexpr std::uint32_t move_x(unsigned rd, unsigned rm) noexcept {
    return 0xaa00'03e0U | (rm << 16U) | rd;
}

/* TBZ w[rt], #bit (a bit below 32), with the displacement left to a fixup. */
[[nodiscard]] constexpr std::uint32_t test_bit_zero_w(unsigned rt, unsigned bit) noexcept {
    return 0x3600'0000U | (bit << 19U) | rt;
}

/* TBNZ x[rt], #bit, with the displacement left to a fixup. */
[[nodiscard]] constexpr std::uint32_t test_bit_nonzero(unsigned rt, unsigned bit) noexcept {
    return 0x3700'0000U | ((bit >> 5U) << 31U) | ((bit & 31U) << 19U) | rt;
}

/* x[rd] = x[rn] | x[rm]. */
[[nodiscard]] constexpr std::uint32_t orr_x(unsigned rd, unsigned rn, unsigned rm) noexcept {
    return 0xaa00'0000U | (rm << 16U) | (rn << 5U) | rd;
}

/* BR x[rn]. */
[[nodiscard]] constexpr std::uint32_t branch_register(unsigned rn) noexcept {
    return 0xd61f'0000U | (rn << 5U);
}

/* ADR x[rd], the word `words` before this one (a negative or zero distance
 * of at most a megabyte). */
[[nodiscard]] constexpr std::uint32_t address_behind(unsigned rd, unsigned words) noexcept {
    const auto bytes = static_cast<std::uint32_t>(-static_cast<int>(4U * words)) & 0x1f'ffffU;
    return 0x1000'0000U | ((bytes & 3U) << 29U) | ((bytes >> 2U) << 5U) | rd;
}

inline constexpr std::uint32_t branch = 0x1400'0000U;
/* BL with its offset to be fixed up. */
inline constexpr std::uint32_t branch_link = 0x9400'0000U;
inline constexpr std::uint32_t nop = 0xd503'201fU;

} // namespace encode

/* A memory access's cold stub, as the unit records it: what a MemSite
 * (v2_runtime.hpp) is made of once the unit has its place. */
struct SiteRecord final {
    /* The index of the stub's first word, and of the label the unit goes on
	 * at after a refill. */
    std::uint16_t stub_word{};
    std::uint16_t resume_word{};
    std::uint32_t instruction{};
    std::uint8_t index{};
    Helper helper{Helper::memory};
    bool write{};
    bool sp_base{};
    /* The bytes from the address the probe tests that the access (a run's
	 * accesses together) covers. */
    std::uint16_t span{};
    /* The alignment an ordered or atomic access needs to be served by its
	 * translation, 1 for no requirement. */
    std::uint8_t align{1};
    /* The stub has no label to go on at: whatever reaches it leaves
	 * through the terminal exit, a refill never resumes it. */
    bool terminal_only : 1 {};
    /* The stub is a run's (lower_run): its helper runs the run's first access
	 * alone and the unit leaves after it. */
    bool run : 1 {};
    /* The stub names no number: it is a call of the slab's shared probe
	 * (straddle_probe), which the slow path finds the record of by the
	 * label the call returns to. number_sites() writes nothing for it. */
    bool call : 1 {};
};

/* The unit builder holds two arrays of them, and the executor's context holds
 * the builder, which the cache budget charges. */
static_assert(sizeof(SiteRecord) == 16);

inline constexpr std::uint16_t no_word = 0xffff;

/* The number a cold stub carries until it is placed (UnitBuilder::
 * number_sites): no record has it, so a stub that was never numbered reaches
 * the site table as an unknown site and takes the fatal exit, and never
 * another unit's record. */
inline constexpr std::uint32_t unnumbered_site = 0xffff'ffffU;

/*
 * A unit under construction: the words of one translation of up to 64 guest
 * instructions and the fixups of its branches, with the shapes every unit
 * shares. A unit begins with its charge (`sub budget, budget, #length`, then
 * a test of the sign that leaves for the budget exit, which in a unit with a
 * store also fails in a dispatch that must track stores (budget_sign_bit,
 * v2_abi.hpp), and, in a unit that holds
 * SIMD&FP words, the test of what the dispatch set up), holds the lowering of
 * its guest instructions, and ends by leaving through ExitKind exits, each of
 * which adds back its refund, puts the guest PC to resume at in scratch0 and
 * branches to the exit of its slab's thunk copy. Nothing in the unit knows
 * where it will be placed: displacements are fixups, resolved at install().
 */
/* How a unit leaves and what it records. An ordinary unit leaves through
 * links and indirect probes that the executor patches and trains, and loops
 * on a back-edge. An unlinked unit has none of them: every exit is the
 * thunk's `continued` exit with the next PC in scratch0 (the executor's
 * dispatcher is the only way on), no branch goes back, so each instruction
 * runs at most once in a dispatch, and nothing in it may be patched or
 * trained. A tracked unit is an unlinked one that also records the host
 * range of each store it makes (UML_V2_CTX_STORES) and is entered by any
 * dispatch whose budget has the sign bit clear, stores or not. */
enum class UnitMode : std::uint8_t {
    linked,
    unlinked,
    tracked,
};

class UnitBuilder final {
public:
    /* The words of a unit: a guest instruction takes at most 21 of them (a
	 * pair through SP with a virtual register: the SP check, the address,
	 * the probe, the two loads, the access, the writeback and the stub),
	 * and the charge and exits take the few more. The builder holds half as
	 * many again, which is the room a lowering that takes more words for an
	 * instruction (the tracking of a store, a spill of a vector register)
	 * has before a unit is cut short: a unit that does not fit is compiled
	 * again from a prefix of its words (exhausted()). */
    static constexpr std::size_t capacity_words = 3072;

    /* The records of sites a unit holds: one for each instruction of its
	 * lowering proper, and one for each member of a run's straddle (which
	 * lowers every member again, behind a call of the slab's shared check,
	 * so a unit of runs of two accesses asks for half as many again, 96 for
	 * 64 instructions). A straddle that would pass the bound is not lowered
	 * (room_for_finish) and the unit is placed without it. The least table
	 * of records holds all of a unit's (v2_runtime.hpp). */
    static constexpr std::size_t maximum_sites = 2 * maximum_unit_instructions;

    /* A unit of `length` instructions, 1 to 64, at guest `pc`, for guest
	 * data addresses that ignore their top byte or not (`tbi`), leaving
	 * and recording as `mode` says. */
    UnitBuilder(std::uint64_t pc, std::size_t length, bool tbi = false,
        UnitMode mode = UnitMode::linked) noexcept;
    /* A builder that holds no unit, and is not ok() until reset(): the one
	 * an executor keeps, so that its 12 KiB are off the stack of a compile. */
    UnitBuilder() noexcept = default;
    /* Begins a new unit as the constructor does, dropping the last one. */
    void reset(std::uint64_t pc, std::size_t length, bool tbi = false,
        UnitMode mode = UnitMode::linked) noexcept;

    /* Keeps the words after the charge for the unit's entry test of the
	 * dispatch's flags (entry_test_words, v2_abi.hpp): a lowering that may
	 * hold SIMD&FP words calls it once, before any word of the guest's is
	 * lowered, and finish() writes the test when the unit does hold them. A
	 * unit that holds them without it is not placed (it fails). */
    void reserve_entry_test() noexcept;

    /* False once a lowering overflowed the words or the fixups: the unit is
	 * then not to be installed. */
    [[nodiscard]] bool ok() const noexcept {
        return !failed_;
    }
    /* Marks the unit refused: a lowering found a form it cannot give. */
    void fail() noexcept {
        failed_ = true;
    }
    /* Whether the unit is not ok() because the builder ran out of words,
	 * fixups or records of stubs, as opposed to a word a lowering refused: a
	 * unit of fewer instructions (a prefix of its words) may fit. */
    [[nodiscard]] bool exhausted() const noexcept {
        return exhausted_;
    }
    /* Makes the builder hold at most `words` words and `sites` records of
	 * stubs (each at most what the builder holds), from the next reset(),
	 * which keeps them: the way a test makes a unit that does not fit. */
    void limit(std::size_t words, std::size_t sites) noexcept {
        word_limit_ = words < capacity_words ? words : capacity_words;
        site_limit_ = sites < maximum_sites ? sites : maximum_sites;
    }
    [[nodiscard]] std::uint64_t pc() const noexcept {
        return pc_;
    }
    [[nodiscard]] std::size_t length() const noexcept {
        return length_;
    }
    [[nodiscard]] bool tbi() const noexcept {
        return tbi_;
    }
    [[nodiscard]] UnitMode mode() const noexcept {
        return mode_;
    }
    /* Whether the unit has no link, no indirect probe and no back-edge. */
    [[nodiscard]] bool unlinked() const noexcept {
        return mode_ != UnitMode::linked;
    }
    /* Whether every store of the unit records its host range. */
    [[nodiscard]] bool tracking() const noexcept {
        return mode_ == UnitMode::tracked;
    }
    /* The next word's index: what a label bound here names. */
    [[nodiscard]] std::size_t here() const noexcept {
        return count_;
    }
    /* The instructions of the unit that store to memory, bit by index. */
    [[nodiscard]] std::uint64_t store_mask() const noexcept {
        return store_mask_;
    }
    void note_store(std::uint32_t index) noexcept {
        store_mask_ |= std::uint64_t{1} << index;
    }
    /* Whether the unit holds a word that reads or writes the guest's vector
	 * file or its FP status: it runs with the vectors in q0-q31 (the
	 * context's flags) and the dispatcher makes CpuState's vectors current
	 * first. Whether it needs the guest's FP environment live in the host's
	 * registers as well, which every word that computes in floating point
	 * or saturates does. The unit tests that its dispatch set them up at
	 * its entry, so that a link or an indirect hit may enter it from a unit
	 * that did not. */
    [[nodiscard]] bool uses_vectors() const noexcept {
        return vectors_;
    }
    [[nodiscard]] bool uses_fp_environment() const noexcept {
        return fp_environment_;
    }
    /* Whether the unit puts guest registers or flags back from CpuState on a
	 * path out (a fused exclusive run's side exit): CpuState is where a
	 * dispatch left them, so only a dispatch may enter the unit, not a link
	 * or an indirect hit. */
    [[nodiscard]] bool restores_entry_state() const noexcept {
        return restores_entry_state_;
    }
    void note_restores_entry_state() noexcept {
        restores_entry_state_ = true;
    }
    /* Whether a conditional branch that does not end the unit is in it: the
	 * unit holds more than one basic block (a superblock). */
    [[nodiscard]] bool superblock() const noexcept {
        return superblock_;
    }
    void note_superblock() noexcept {
        superblock_ = true;
    }
    void note_vectors() noexcept {
        vectors_ = true;
    }
    void note_fp_environment() noexcept {
        vectors_ = true;
        fp_environment_ = true;
    }
    /* The numbered sites, including the inline site of a fused triple. */
    [[nodiscard]] std::span<const SiteRecord> sites() const noexcept {
        return {sites_.data(), site_count_};
    }
    [[nodiscard]] std::span<std::uint32_t> words() noexcept {
        return {words_.data(), count_};
    }
    [[nodiscard]] const FixupTable& fixups() const noexcept {
        return fixups_;
    }

    void emit(std::uint32_t word) noexcept;
    /* `host` = value, in as few words as MOVZ and MOVK take. */
    void load_constant(unsigned host, std::uint64_t value) noexcept;
    /* host = guest x`guest`, or guest x`guest` = host, for a register that
	 * lives in the frame. */
    void load_guest(unsigned host, unsigned guest) noexcept;
    void store_guest(unsigned host, unsigned guest) noexcept;
    /* In a tracked unit, records the host range of the store of instruction
	 * `index` that has been made: the host address in scratch0 and `bytes`
	 * its size, written to the context's array of ranges at the
	 * instruction's index (UML_V2_CTX_STORES). Scratch1 and scratch2 are
	 * written; in any other unit it emits nothing. */
    void record_store(std::uint32_t index, unsigned bytes) noexcept;
    /* Emits `word`, a branch whose displacement is left to a fixup of
	 * `kind`, to a word of the unit that bind_forward() names later. */
    [[nodiscard]] std::size_t emit_forward(std::uint32_t word, FixupKind kind) noexcept;
    void bind_forward(std::size_t word) noexcept;

    /* Leaves at instruction `index` with the exit table's row for `kind`
	 * (v2_abi.hpp): `target` is where a branch goes. exit_register() leaves
	 * with the target already in scratch0. */
    void exit(ExitKind kind, std::uint32_t index, std::uint64_t target = 0) noexcept;
    void exit_register(ExitKind kind, std::uint32_t index) noexcept;
    /* A leaving exit that a link can patch (ExitKind::end and conditional, to
	 * a target that is a constant): its refund, then a `nop` that becomes a
	 * branch to the target's unit, then the exit of exit() that names the
	 * site in x27 and goes to the thunk's link exit. In an unlinked unit it
	 * is exit(): no word is patchable. */
    void link_exit(ExitKind kind, std::uint32_t index, std::uint64_t target) noexcept;
    /* A leaving indirect branch through the host register `host` (not a
	 * scratch register, and not one that is written before the branch), or
	 * through scratch0 with the target in it (a register of the frame loaded
	 * there, or the one BLR is about to write): the probe of the table of
	 * targets, the branch to what it names, and, on a miss, the exit with the
	 * target as the PC and the miss noted. A target with any bit above 47 set
	 * leaves at once with all of it as the PC, whatever the table holds. In
	 * an unlinked unit it is the exit with the target as the PC and no probe,
	 * so the table is neither read nor trained. */
    void exit_indirect(ExitKind kind, std::uint32_t index, unsigned host) noexcept;

    /* The inline numbered entry and patchable exit of a linked triple. */
    void mops_exit(std::uint32_t instruction, std::uint32_t index) noexcept;

    /* A member of a straddling run calls the thunk's shared probe of its
	 * slab (thunk_straddle_offset): `site.write` and `site.span` choose the
	 * entry, so that the probe reads neither from the record. The guest's
	 * link register waits in the frame (UML_V2_SLOT_SPILL) while the call
	 * has it, and the call returns with the access's translation in
	 * scratch2. The three words of the call and the site's resume label,
	 * which follows them, are emitted here, where the stub of any other site
	 * is emitted by finish(); the site has no branch that leaves for a stub
	 * and carries no number: the probe's slow path names it by the label the
	 * call returns to. A span with no entry fails the unit. */
    void straddle_probe(SiteRecord site) noexcept;

    /* Records the cold stub of a memory access: the conditional branches at
	 * words `first`, `second` and `third` (each but the first is no_word
	 * for none) all leave for it. finish() emits the stub and aims the
	 * branches at it. */
    void add_site(std::uint16_t first, std::uint16_t second, const SiteRecord& site,
        std::uint16_t third = no_word) noexcept;

    /* Where a lowering after the unit's last word may go back to: the words,
	 * the fixups and the stubs it added are dropped, and the unit is as it
	 * was (a unit that had failed has no checkpoint to return to). */
    struct Checkpoint final {
        std::size_t words{};
        std::size_t fixups{};
        std::size_t sites{};
        std::size_t inline_sites{};
        bool sp_proven{};
    };
    [[nodiscard]] Checkpoint checkpoint() const noexcept {
        return {count_, fixups_.size(), pending_count_, inline_site_count_, sp_proven_};
    }
    void rollback(const Checkpoint& mark) noexcept;
    /* Whether finish() still has the room for the exits and the stubs
	 * recorded so far. */
    [[nodiscard]] bool room_for_finish() const noexcept;
    /* The index among the stubs of the one add_site recorded last. */
    [[nodiscard]] std::size_t last_site() const noexcept {
        return pending_count_ - 1U;
    }
    /* Gives stub `site` the branch at word `to` in the place of its branch at
	 * word `from`, which the caller has aimed at cold code of its own that
	 * ends in `to`: only what `to` lets through leaves for the stub. */
    void divert_site_branch(std::size_t site, std::uint16_t from, std::uint16_t to) noexcept;
    /* A branch to the earlier word `word` of the unit. */
    void branch_back(std::size_t word) noexcept;

    /* The lowering of guest instruction `index` begins at the next word: the
	 * word a back-edge to it branches to. Instructions begin in order. */
    void begin_instruction(std::uint32_t index) noexcept {
        if (index < word_of_.size())
            word_of_[index] = static_cast<std::uint16_t>(count_);
    }

    /* A conditional branch at instruction `index`, not the unit's last, whose
	 * taken side leaves the unit for `target`: emits `native`, a conditional
	 * branch with its displacement left to a fixup of `kind`, and goes on at
	 * the next word when it is not taken. Its exit, refunding what the unit
	 * did not run (exit_refund of ExitKind::conditional), is a linked exit
	 * that finish() places after the hot path. */
    void conditional_exit(
        std::uint32_t native, FixupKind kind, std::uint32_t index, std::uint64_t target) noexcept;

    /* A conditional branch at instruction `index` whose taken side is a
	 * back-edge to instruction `target_index` of the unit (not after
	 * `index`): `inverse` is the branch that takes the opposite side, with
	 * its displacement left to a fixup of `kind`. Taken, the branch retires
	 * and instructions target_index to index run again, so it charges them
	 * (K = index - target_index + 1) and goes on at the target's first word;
	 * when the budget cannot pay, it leaves through the one exit of its
	 * target that finish() places (ExitKind::back_edge: the unit goes on at
	 * the target with L - target_index added back), so a unit whose loop
	 * outlasts the budget returns to the dispatcher. Not taken it goes on at
	 * the next word, with the flags and registers as they were. An unlinked
	 * unit has no back-edge: the builder refuses it. */
    void back_edge(std::uint32_t inverse, FixupKind kind, std::uint32_t index,
        std::uint32_t target_index) noexcept;

    /* Whether the guest SP's 16-byte alignment has been tested on every path
	 * to the next instruction: the first access through SP tests it, the
	 * ones after it in the unit need not, until SP is written or a branch
	 * from a later instruction arrives (the back-edge target). */
    [[nodiscard]] bool sp_proven() const noexcept {
        return sp_proven_;
    }
    void prove_sp() noexcept {
        sp_proven_ = true;
    }
    void forget_sp() noexcept {
        sp_proven_ = false;
    }

    /* Ends the unit with the budget exit its charge leaves for, and the
	 * cold stubs, each of which names its record by a number that
	 * number_sites() gives it. */
    void finish(bool streaming = false) noexcept;

    /* Numbers the stubs finish() emitted `base`, `base` + 1, ... in the order
	 * of sites(): the index of each stub's record in the table of the
	 * arena's sites. False when the numbers would reach unnumbered_site;
	 * no stub is changed then. Numbering is repeatable: a unit placed again
	 * after a reset of the arena is numbered from the new base. */
    [[nodiscard]] bool number_sites(std::uint32_t base) noexcept;

private:
    void branch_to_exit(ExitKind kind, std::uint32_t index) noexcept;
    /* The unit does not fit the builder. */
    void exhaust() noexcept {
        failed_ = true;
        exhausted_ = true;
    }

    struct PendingSite final {
        std::uint16_t first{};
        std::uint16_t second{};
        std::uint16_t third{no_word};
        SiteRecord site{};
    };

    std::array<std::uint32_t, capacity_words> words_{};
    std::size_t count_{};
    FixupTable fixups_;
    std::array<PendingSite, maximum_sites> pending_{};
    std::size_t pending_count_{};
    /* How many of them have their stub already (a MOPS triple's, a straddle
	 * member's): their words and fixups are in the unit, and finish() emits
	 * no stub for them. */
    std::size_t inline_site_count_{};
    std::array<SiteRecord, maximum_sites> sites_{};
    std::size_t site_count_{};
    /* The first word of each instruction's lowering. */
    std::array<std::uint16_t, maximum_unit_instructions> word_of_{};
    /* The conditional branches whose taken side finish() gives an exit. */
    struct ColdExit final {
        std::uint16_t word{};
        std::uint32_t index{};
        std::uint64_t target{};
    };
    static constexpr std::size_t cold_exit_capacity = 8;
    std::array<ColdExit, cold_exit_capacity> cold_exits_{};
    std::size_t cold_exit_count_{};
    /* The sign tests of the back-edges, each to the exit of its target. */
    struct BackEdgeTest final {
        std::uint16_t word{};
        std::uint8_t target_index{};
    };
    std::array<BackEdgeTest, maximum_unit_instructions> back_edge_tests_{};
    std::size_t back_edge_test_count_{};
    bool sp_proven_{};
    std::uint64_t pc_{};
    std::uint64_t store_mask_{};
    std::size_t length_{};
    bool tbi_{};
    UnitMode mode_{};
    bool vectors_{};
    bool superblock_{};
    bool fp_environment_{};
    bool restores_entry_state_{};
    /* The words after the charge are kept for the entry's test. */
    bool entry_test_{};
    bool failed_{true};
    bool exhausted_{};
    /* How many of the first fixups are in the order of their words: all of
	 * them while the unit is lowered; finish() adds the others. */
    static constexpr std::uint16_t every_fixup = 0xffff;
    std::uint16_t ordered_fixups_{every_fixup};
    std::size_t word_limit_{capacity_words};
    std::size_t site_limit_{maximum_sites};
};

} // namespace uml::cpu::arm64::jit::v2
