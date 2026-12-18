// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "cpu/arm64/cpu_state.hpp"
#include "cpu/arm64/jit/jit_sme_transition.hpp"
#include "cpu/arm64/jit/v2/v2_layout.h"
#include "cpu/arm64/layout/assembly_offsets.h"
#include "cpu/execution_types.hpp"

#include <cstddef>
#include <cstdint>

/*
 * The contract between a v2 unit, the trampoline that enters it
 * (v2_trampolines.S) and the executor. The README of cpu/arm64/jit states
 * what v2 is; this is the register map, the frame, and the exits.
 */
namespace uml::cpu::arm64::jit::v2 {

using Event = ::uml::cpu::EngineEvent;

/* Set the streaming flag only with a nonzero host mode. The exit uses the
 * recorded mode to decide whether it must leave host streaming mode. */
[[nodiscard]] constexpr std::uint64_t streaming_entry_flags(std::uint8_t svcr, bool sme2) noexcept {
    const auto mode = jit_sme_host_mode(svcr, sme2);
    return mode == 0U
        ? 0U
        : UML_V2_FLAG_STREAMING | (std::uint64_t{mode} << UML_V2_STREAMING_MODE_SHIFT);
}

/* Which helper of the semantic path the cold exit of a memory access runs
 * when the unit cannot go on inline. `fatal` is the default for a stub
 * without a site record. */
enum class Helper : std::uint8_t {
    /* The cold action for the word: an ordinary access
	 * (a misaligned SP base is the alignment fault), a pair, a structure,
	 * an ordered load or store (LDAR, STLR), the semantic memory helper of
	 * the forms that raise their own alignment fault (LDAPR, LDAPUR,
	 * STLUR), and an atomic, which the dispatcher runs once the unit's
	 * publication has ended (the deferred exclusive). */
    memory,
    pair,
    structure,
    ordered,
    semantic,
    exclusive,
    /* DC ZVA: nothing to run, the memory fault the translation recorded
	 * is the instruction's. */
    fault,
    /* IC IVAU: the word is the unit's last, and the helper publishes the
	 * code change of the address its register names. */
    code_synchronize,
    /* FEAT_MOPS: one stage the helper runs (a prologue or an epilogue), and
	 * a prologue with the main stage and epilogue after it as one. */
    mops,
    mops_sequence,
    mops_resumable,
    sm0_spill,
    sme_svcr,
    sme_memory,
    fatal,
};

/* Host registers a unit uses besides the ones that hold the guest's. */
inline constexpr unsigned host_zero = 31;
/* The guest's x30 lives in the host's link register (guest_in_host), so a call
 * a unit makes (the straddle's probe) moves it aside first. */
inline constexpr unsigned host_link = 30;
inline constexpr unsigned host_guest_sp = 23;
inline constexpr unsigned host_budget = 24;
inline constexpr unsigned host_tlb = 25;
inline constexpr unsigned scratch0 = 26;
inline constexpr unsigned scratch1 = 27;
inline constexpr unsigned scratch2 = 28;
inline constexpr unsigned scratch_count = 3;

/* Whether guest x`guest` lives in the host register of the same number: x0-x17,
 * x19-x22 and x30. The others (x18, which is Darwin's; x23, which the guest's
 * SP replaces; x24-x28, the budget, the TLB and the scratch; x29, the host
 * frame pointer) live in the frame. */
[[nodiscard]] constexpr bool guest_in_host(unsigned guest) noexcept {
    return guest <= 17U || (guest >= 19U && guest <= 22U) || guest == 30U;
}

/* The slot of a guest register that lives in the frame, as an offset from sp. */
[[nodiscard]] constexpr unsigned guest_slot(unsigned guest) noexcept {
    return UML_V2_SLOT_GUEST + 8U * (guest == 18U ? 0U : guest - 22U);
}

static_assert(guest_slot(18) == UML_V2_SLOT_GUEST);
static_assert(guest_slot(23) == UML_V2_SLOT_GUEST + 8);
static_assert(guest_slot(29) == UML_V2_SLOT_GUEST + 8 * (UML_V2_GUEST_SLOTS - 1));
static_assert(UML_V2_SLOT_GUEST + 8 * UML_V2_GUEST_SLOTS == UML_V2_SLOT_HOST);
static_assert(UML_V2_SLOT_HOST + 8 * 10 == UML_V2_SLOT_CTX);
static_assert(UML_V2_SLOT_SITE == UML_V2_SLOT_CTX + 8);
static_assert(UML_V2_SLOT_FLAGS == UML_V2_SLOT_SITE + 8);
static_assert(UML_V2_SLOT_SPILL == UML_V2_SLOT_FLAGS + 8);
static_assert(UML_V2_SLOT_SPILL + 8 <= UML_V2_SLOT_ITAB);
static_assert(UML_V2_SLOT_TAG == UML_V2_SLOT_ITAB + 8);
static_assert(UML_V2_SLOT_TAG + 8 <= UML_V2_SLOT_D8);
/* ldp reaches the pair from sp. */
static_assert(UML_V2_SLOT_ITAB % 8 == 0 && UML_V2_SLOT_ITAB <= 504);
static_assert(UML_V2_SLOT_D8 % 16 == 0 && UML_V2_SLOT_D8 > UML_V2_SLOT_FLAGS);
static_assert(UML_V2_SLOT_D8 + 8 * 8 == UML_V2_FRAME_BYTES);
static_assert(offsetof(CpuState, vectors) == UML_GADGET_CPU_V0);
/* stp q reaches the vector file from CpuState's base. */
static_assert(UML_GADGET_CPU_V0 + 31 * 16 <= 1008);
static_assert(UML_V2_BRIDGE_Q + 32 * 16 == UML_V2_BRIDGE_BYTES);
static_assert(UML_V2_BRIDGE_BYTES % 16 == 0);
static_assert(UML_V2_BRIDGE_FPCR + 16 == UML_V2_BRIDGE_ACTIVE);
static_assert(UML_V2_BRIDGE_ACTIVE + 16 == UML_V2_BRIDGE_Q);
static_assert(UML_V2_BRIDGE_X30 + 16 == UML_V2_BRIDGE_FPCR);
static_assert(UML_V2_BRIDGE_X30 == 18 * 8);
static_assert(UML_V2_FRAME_BYTES % 16 == 0);
static_assert(UML_V2_SLOT_CPU + 8 == UML_V2_SLOT_B0);
static_assert(offsetof(CpuState, registers) == UML_GADGET_CPU_X0);
static_assert(offsetof(CpuState, sp) == UML_GADGET_CPU_SP);
static_assert(offsetof(CpuState, pc) == UML_GADGET_CPU_PC);
static_assert(offsetof(CpuState, nzcv) == UML_GADGET_CPU_NZCV);
static_assert(offsetof(CpuState, gadget_fp_active) == UML_ARM64_CPU_FP_ACTIVE);
static_assert(offsetof(CpuState, gadget_host_fpcr) == UML_ARM64_CPU_HOST_FPCR);
static_assert(offsetof(CpuState, gadget_host_fpsr) == UML_ARM64_CPU_HOST_FPSR);
static_assert(static_cast<int>(Event::system_call) == UML_GADGET_EVENT_SYSCALL);
static_assert(static_cast<int>(Event::memory_fault) == UML_GADGET_EVENT_MEMORY_FAULT);
static_assert(static_cast<int>(Event::illegal_instruction) == UML_GADGET_EVENT_ILLEGAL);
static_assert(static_cast<int>(Event::breakpoint) == UML_GADGET_EVENT_BREAKPOINT);
static_assert(static_cast<int>(Event::continued) == 0);

/* A unit begins with its charge, `sub budget, budget, #L` and a test of the
 * sign, so a unit entered past those two words has charged nothing. */
inline constexpr unsigned charge_words = 2;
inline constexpr std::uint64_t charge_bytes = 4U * charge_words;

/* The bit of the budget a test reads: every back-edge and the charge of a
 * unit with no store test bit 61, the sign of what is left of the dispatch's
 * budget; the charge of a unit with a store tests bit 63. A dispatch that must
 * not enter a unit with a store (a reservation is held, so the unit's stores
 * would have to be tracked) is entered with 2^62 less (tracked_budget_offset):
 * bit 61 is still the sign of what is left, and bit 63 is set until the
 * dispatch ends, so a unit with a store that a link or an indirect hit enters
 * leaves through its budget exit before it ran anything. A budget a dispatch
 * holds otherwise never reaches 2^61 either way, so there both bits are the
 * sign. */
inline constexpr unsigned budget_sign_bit = 61;
inline constexpr unsigned store_charge_bit = 63;
inline constexpr std::int64_t tracked_budget_offset = std::int64_t{1} << 62;

[[nodiscard]] constexpr bool budget_bit(std::int64_t budget, unsigned bit) noexcept {
    return ((static_cast<std::uint64_t>(budget) >> bit) & 1U) != 0U;
}

/* A unit that holds SIMD&FP words (UnitBuilder::reserve_entry_test) follows
 * its charge with `ldr w27, [sp, #UML_V2_SLOT_FLAGS]` and a `tbz` of the bit
 * of the flag it needs, which leaves for the budget exit when the dispatch did
 * not set it up. A unit that computes in floating point tests the native
 * flag, which is set only with the vectors', and the others test the
 * vectors'. A link or an indirect hit to the unit tests nothing. */
inline constexpr unsigned entry_test_words = 2;
inline constexpr unsigned vectors_flag_bit = 0;
inline constexpr unsigned native_fp_flag_bit = 1;
static_assert((1U << vectors_flag_bit) == UML_V2_FLAG_VECTORS);
static_assert((1U << native_fp_flag_bit) == UML_V2_FLAG_NATIVE_FP);

/* The budget of a dispatch, and the instructions a dispatch may retire in all
 * (jit_runtime_contract.hpp). A unit is at most 64 instructions, so the first
 * unit's charge can never fail and every dispatch makes progress. */
inline constexpr std::int64_t dispatch_budget = 4096;

/* The AOT step enters past the charge with a budget no charge can empty
 * (2^40): the step never chains, and retires exactly what it runs. Its b0 is
 * the unit's instruction count less that budget, so the charge that was
 * skipped counts as paid. */
inline constexpr std::int64_t step_budget = -(std::int64_t{1} << 40);

[[nodiscard]] constexpr std::int64_t step_b0(std::size_t instructions) noexcept {
    return static_cast<std::int64_t>(instructions) + step_budget;
}

/* The budget of a dispatch that runs no unit with a store (above). */
inline constexpr std::int64_t tracked_dispatch_budget = dispatch_budget - tracked_budget_offset;
/* What is left runs from the budget down to a charge or a back-edge past the
 * end (at most 64 below zero). In a tracked dispatch bit 63 stays set while
 * bit 61 is the sign of what is left; the step fails every test. */
static_assert(!budget_bit(tracked_dispatch_budget, budget_sign_bit) &&
    budget_bit(tracked_dispatch_budget, store_charge_bit));
static_assert(!budget_bit(tracked_dispatch_budget - dispatch_budget, budget_sign_bit) &&
    budget_bit(tracked_dispatch_budget - dispatch_budget, store_charge_bit));
static_assert(budget_bit(tracked_dispatch_budget - dispatch_budget - 1, budget_sign_bit) &&
    budget_bit(tracked_dispatch_budget - dispatch_budget - 64, budget_sign_bit) &&
    budget_bit(tracked_dispatch_budget - dispatch_budget - 64, store_charge_bit));
static_assert(!budget_bit(dispatch_budget, budget_sign_bit) &&
    !budget_bit(dispatch_budget, store_charge_bit) && budget_bit(-1, budget_sign_bit) &&
    budget_bit(-64, budget_sign_bit));
static_assert(budget_bit(step_budget - 4096, budget_sign_bit) &&
    budget_bit(step_budget - 4096, store_charge_bit));

/* Every way a unit leaves. `retired = b0 - (budget + refund)`: the unit's
 * charge took its whole length off the budget, so each exit adds back what it
 * did not run, and one more for an instruction that does not retire. */
enum class ExitKind : std::uint8_t {
    /* The charge failed: the unit's start, nothing run. */
    budget,
    /* A conditional branch taken. */
    conditional,
    /* A unit's end: the fall-through to its next word, a direct branch, an
	 * indirect branch (resolved by the dispatcher in v2's first steps). */
    end,
    /* SVC: the instruction after it. */
    system_call,
    /* BRK retires at its PC. An illegal instruction does not retire. */
    breakpoint,
    illegal,
    /* A data or alignment fault: the faulting word, not retired. */
    fault,
    /* A semantic operation that completed: the instruction after it. */
    semantic,
    /* An exclusive left to the dispatcher: the word itself, not retired. */
    deferred_exclusive,
    /* An ISB that found the code changed: the instruction after it. */
    code_changed,
    /* A taken back-edge to instruction t of the unit that the budget could
	 * not pay for (v2_unit.hpp, back_edge): the branch retired, so the unit
	 * goes on at t, and the refund is L - t. */
    back_edge,
};

enum class Resume : std::uint8_t {
    unit_start,
    target,
    instruction,
    next_instruction,
};

struct ExitRow final {
    Event event;
    Resume resume;
    /* Whether the instruction the exit is at counts as retired. */
    bool counted;
};

[[nodiscard]] constexpr ExitRow exit_row(ExitKind kind) noexcept {
    switch (kind) {
    case ExitKind::budget:
        return {Event::continued, Resume::unit_start, false};
    case ExitKind::conditional:
    case ExitKind::end:
        return {Event::continued, Resume::target, true};
    case ExitKind::system_call:
        return {Event::system_call, Resume::next_instruction, true};
    case ExitKind::breakpoint:
        return {Event::breakpoint, Resume::instruction, true};
    case ExitKind::illegal:
        /* Report the illegal instruction at its PC with zero retirement. */
        return {Event::illegal_instruction, Resume::instruction, false};
    case ExitKind::fault:
        return {Event::memory_fault, Resume::instruction, false};
    case ExitKind::semantic:
    case ExitKind::code_changed:
        return {Event::continued, Resume::next_instruction, true};
    case ExitKind::deferred_exclusive:
    case ExitKind::back_edge:
        return {Event::continued, Resume::instruction, false};
    }
    return {Event::fatal, Resume::instruction, false};
}

/* What the exit at instruction `index` of a unit of `length` adds back to the
 * budget: the instructions after it, and it too when it does not retire. */
[[nodiscard]] constexpr std::uint32_t exit_refund(
    ExitKind kind, std::uint32_t length, std::uint32_t index) noexcept {
    return length - index - (exit_row(kind).counted ? 1U : 0U);
}

/* The guest PC an exit resumes at. `unit_pc` is the unit's first word,
 * `index` the instruction the exit is at, `target` where a branch goes. */
[[nodiscard]] constexpr std::uint64_t exit_resume_pc(
    ExitKind kind, std::uint64_t unit_pc, std::uint32_t index, std::uint64_t target) noexcept {
    const auto pc = unit_pc + 4U * std::uint64_t{index};
    switch (exit_row(kind).resume) {
    case Resume::unit_start:
        return unit_pc;
    case Resume::target:
        return target;
    case Resume::instruction:
        return pc;
    case Resume::next_instruction:
        return pc + 4U;
    }
    return pc;
}

/* Where the exit that leaves with `event` begins in a slab's thunk copy
 * (v2_trampolines.S); the events it serves are those of the exit table above.
 * Every offset is zero for an event the thunk has no exit for, and
 * thunk_has_exit() says which. */
[[nodiscard]] bool thunk_has_exit(Event event) noexcept;
[[nodiscard]] std::uint32_t thunk_exit_offset(Event event) noexcept;

/* Where the entry of the memory slow path begins in the thunk copy: the
 * stub of a memory access branches to it (v2_trampolines.S). */
[[nodiscard]] std::uint32_t thunk_memory_slow_offset() noexcept;

/* The entries of the thunk's shared probe of a run's straddle, one for each
 * direction of an access and each size in bytes it may have: a member of a
 * straddling run enters its slab's copy by the one of its own (v2_trampolines.S;
 * lower_straddle in v2_memory.hpp). A size has an entry when it is a power of two
 * up to 32, which every access of a run is; thunk_straddle_offset() of any
 * other is zero. */
[[nodiscard]] constexpr bool straddle_span_supported(unsigned span) noexcept {
    return span != 0U && span <= 32U && (span & (span - 1U)) == 0U;
}
[[nodiscard]] std::uint32_t thunk_straddle_offset(bool write, unsigned span) noexcept;

/* An entry of the table of indirect targets that an indirect branch probes:
 * its key is the guest target with the dispatch's tag (a nonzero value in the
 * bits above 47, which no guest address has), and the unit's host entry. The
 * entries are 16 bytes each. */
struct alignas(16) IndirectEntry final {
    std::uint64_t key{};
    std::uint64_t entry{};
};
inline constexpr std::size_t indirect_entry_count = 4096;
static_assert(sizeof(IndirectEntry) == 16);

/* The index of a target: its bits 13:2 xor-ed with its bits 25:14, so that
 * targets a multiple of 16 KiB apart (the span of bits 13:2 alone) do not
 * share an entry unless the bits above 13 cancel. The probe a unit holds and
 * the trainer both take it from here. A probe's index only picks the entry:
 * the comparison of the whole key decides a hit, so two targets that share an
 * entry cost a miss, never a wrong jump. */
inline constexpr unsigned indirect_index_shift = 2;
inline constexpr unsigned indirect_index_bits = 12;
inline constexpr unsigned indirect_fold_shift = 12;
static_assert(indirect_entry_count == (std::size_t{1} << indirect_index_bits));

[[nodiscard]] constexpr std::size_t indirect_index_of(std::uint64_t target) noexcept {
    return static_cast<std::size_t>(
        ((target ^ (target >> indirect_fold_shift)) >> indirect_index_shift) &
        (indirect_entry_count - 1U));
}

/* A table that names no target, which a context that has no links probes. */
[[nodiscard]] const IndirectEntry* empty_indirect_table() noexcept;

/* Where the two exits that note how they left begin in the thunk copy. Both
 * leave as a continued exit does, with the guest PC to resume at in x26: the
 * link exit of a site whose patch word is in x27 (the executor links the
 * site when the PC's unit exists), and the exit of an indirect branch that
 * missed the table of targets. */
[[nodiscard]] std::uint32_t thunk_mops_offset() noexcept;
[[nodiscard]] std::uint32_t thunk_link_offset() noexcept;
[[nodiscard]] std::uint32_t thunk_indirect_offset() noexcept;

} // namespace uml::cpu::arm64::jit::v2
