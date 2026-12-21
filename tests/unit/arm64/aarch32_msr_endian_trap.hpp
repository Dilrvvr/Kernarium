// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

/* The AArch32 MSR (register) whose x field writes PSTATE.E from bit 9 of its
 * register, and the whole state every engine leaves when that bit is set. The
 * profile does not model E, so a set bit under a passed condition is the
 * undefined-instruction exit (a Cortex-A72 executes the write; the contract
 * is docs/a32-instruction-coverage.md). The gadget engine's control test, the
 * JIT's and the semantic library's run this one table and this one check, so
 * the three cannot drift apart.
 *
 * At the exit every engine reports:
 *
 * - the PC at the MSR itself, in the ISA the program runs in (the key holds
 *   the Thumb state), and not at the start of the block or at the IT
 *   instruction before it;
 * - ITSTATE as the MSR sees it: the IT block not advanced past the MSR, and
 *   not rebuilt as zero;
 * - exactly the instructions before the MSR retired (an IT instruction is
 *   one), and the MSR not;
 * - N, Z, C, V, Q and GE as they were, however many fields the MSR names (a
 *   write made before the check would show), and no register changed but
 *   what the instructions before it wrote.
 *
 * A program runs three ways: whole, one instruction at a time (single step),
 * and entered at the MSR with the ITSTATE a step leaves before it (the entry
 * in the middle of an IT block); the semantic library has only the step, so
 * its whole run is a walk of steps. A row whose MSR does not trap (a failed
 * condition, a mask without the x field, a clear bit 9) runs to its SVC with
 * the flags the MSR writes. */
#include "cpu/arm64/aarch32/guest_key.hpp"
#include "cpu/arm64/cpu_state.hpp"
#include "cpu/execution_types.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>

namespace uml::emulator::tests::a32_msr_trap {

namespace key = ::uml::cpu::arm64::aarch32;

/* N, Z, C and V in bits 31:28, the sticky Q, and GE[3:0] each widened to the
 * byte lane it governs (CpuState::a32_ge_mask). */
struct Flags final {
    std::uint32_t nzcv;
    std::uint8_t q;
    std::uint32_t ge_mask;
};

struct Row final {
    const char* name;
    bool thumb;
    /* The program before its SVC: A32 words or T32 halfwords (a wide Thumb
     * instruction is two, high first). */
    std::array<std::uint32_t, 4> unit;
    std::uint32_t count;
    std::uint32_t at;     /* the MSR's byte offset */
    std::uint32_t before; /* instructions that retire before the MSR */
    std::uint8_t itstate; /* ITSTATE at the MSR */
    std::uint32_t r1;     /* the MSR's value */
    std::uint32_t r2;     /* r2 once the instructions before the MSR ran */
    Flags entry;
    bool traps;
    Flags after; /* the flags once the program ran, for a row that does not trap */
};

/* The registers every program starts with: r1 is the MSR's value, r3 the
 * source of `mov r2, r3`, which the instructions before an MSR use. */
inline constexpr std::uint32_t mov_source = 0x5a;

/* The two flag states the rows start from. Every field of one differs from
 * the other's and from the values below, so a write of any field shows. */
inline constexpr Flags z_flags{0x4000'0000U, 0, 0x00ff'00ffU}; /* Z; GE[2] and GE[0] */
inline constexpr Flags n_flags{0x8000'0000U, 1, 0xff00'ff00U}; /* N, Q; GE[3] and GE[1] */
/* Values with bit 9 set: N, C, V, Q and GE[3], GE[1]; or Z and GE[2], GE[0]. */
inline constexpr std::uint32_t value_n = 0xb80a'0200U;
inline constexpr std::uint32_t value_z = 0x4005'0200U;

/* The columns are Row's, in order. `msr cpsr_<fields>, r1` names the f, s, x
 * and c fields by the mask in bits 19:16 (A32) or 11:8 of the second halfword
 * (T32): F381 8200 is x alone and F381 8F00 all four. */
inline constexpr Row rows[] = {
    /* The reviewer's case: an IT EQ over the MSR, Z set. */
    {"it eq; msr cpsr_x (T32)", true, {0xbf08, 0xf381, 0x8200}, 3, 2, 1, 0x08, value_n, 0, z_flags,
        true, {}},
    {"it eq; msr cpsr_fsxc (T32)", true, {0xbf08, 0xf381, 0x8f00}, 3, 2, 1, 0x08, value_n, 0,
        z_flags, true, {}},
    {"mov r2, r3; it eq; msr cpsr_fsxc (T32)", true, {0x461a, 0xbf08, 0xf381, 0x8f00}, 4, 4, 2,
        0x08, value_n, mov_source, z_flags, true, {}},
    {"itt eq; mov r2, r3; msr cpsr_fx (T32)", true, {0xbf04, 0x461a, 0xf381, 0x8a00}, 4, 4, 2, 0x08,
        value_n, mov_source, z_flags, true, {}},
    {"itt eq; msr cpsr_fsxc; mov r2, r3 (T32)", true, {0xbf04, 0xf381, 0x8f00, 0x461a}, 4, 2, 1,
        0x04, value_n, 0, z_flags, true, {}},
    {"it ne; msr cpsr_fsxc (T32)", true, {0xbf18, 0xf381, 0x8f00}, 3, 2, 1, 0x18, value_z, 0,
        n_flags, true, {}},
    {"msr cpsr_fsxc (T32)", true, {0xf381, 0x8f00}, 2, 0, 0, 0, value_n, 0, z_flags, true, {}},
    {"mov r2, r3; msr cpsr_fx (T32)", true, {0x461a, 0xf381, 0x8a00}, 3, 2, 1, 0, value_z,
        mov_source, n_flags, true, {}},
    {"msr cpsr_x (A32)", false, {0xe122f001U}, 1, 0, 0, 0, value_n, 0, z_flags, true, {}},
    {"msr cpsr_fsxc (A32)", false, {0xe12ff001U}, 1, 0, 0, 0, value_n, 0, z_flags, true, {}},
    {"mov r2, r3; msr cpsr_fx (A32)", false, {0xe1a02003U, 0xe12af001U}, 2, 4, 1, 0, value_z,
        mov_source, n_flags, true, {}},
    {"mov r2, r3; msreq cpsr_fsxc (A32)", false, {0xe1a02003U, 0x012ff001U}, 2, 4, 1, 0, value_n,
        mov_source, z_flags, true, {}},
    {"mov r2, r3; msrne cpsr_fx (A32)", false, {0xe1a02003U, 0x112af001U}, 2, 4, 1, 0, value_z,
        mov_source, n_flags, true, {}},

    /* An MSR that does not trap: the check is skipped with the instruction... */
    {"it eq; msr cpsr_fsxc, Z clear (T32)", true, {0xbf08, 0xf381, 0x8f00}, 3, 2, 1, 0x08, value_z,
        0, n_flags, false, n_flags},
    {"mov r2, r3; msreq cpsr_fsxc, Z clear (A32)", false, {0xe1a02003U, 0x012ff001U}, 2, 4, 1, 0,
        value_z, mov_source, n_flags, false, n_flags},
    /* ...or has no x field, or a clear bit 9. */
    {"msr cpsr_fs, bit 9 set (T32)", true, {0xf381, 0x8c00}, 2, 0, 0, 0, value_n, 0, z_flags, false,
        {0xb000'0000U, 1, 0xff00'ff00U}},
    {"msr cpsr_fs, bit 9 set (A32)", false, {0xe12cf001U}, 1, 0, 0, 0, value_n, 0, z_flags, false,
        {0xb000'0000U, 1, 0xff00'ff00U}},
    {"msr cpsr_fx, bit 9 clear (T32)", true, {0xf381, 0x8a00}, 2, 0, 0, 0, value_z & ~0x200U, 0,
        n_flags, false, {0x4000'0000U, 0, 0xff00'ff00U}},
    {"msr cpsr_fx, bit 9 clear (A32)", false, {0xe12af001U}, 1, 0, 0, 0, value_n & ~0x200U, 0,
        z_flags, false, {0xb000'0000U, 1, 0x00ff'00ffU}},
};

enum class Run { whole, stepped, at_the_msr };

[[nodiscard]] constexpr const char* name(Run run) noexcept {
    switch (run) {
    case Run::whole:
        return "whole";
    case Run::stepped:
        return "stepped";
    default:
        return "entered at the MSR";
    }
}

/* The size of the instructions before the SVC, in bytes. */
[[nodiscard]] constexpr std::uint32_t size(const Row& row) noexcept {
    return row.count * (row.thumb ? 2U : 4U);
}

/* The SVC that ends a program. */
[[nodiscard]] constexpr std::uint32_t svc(const Row& row) noexcept {
    return row.thumb ? 0xdf00U : 0xef00'0000U;
}

[[nodiscard]] inline std::uint64_t key_at(
    const Row& row, std::uint32_t code_base, std::uint32_t offset) noexcept {
    return row.thumb ? key::t32_key(code_base + offset) : key::a32_key(code_base + offset);
}

/* The state a program starts from: at its first instruction, or at the MSR
 * with the ITSTATE a step leaves before it. */
[[nodiscard]] inline ::uml::cpu::arm64::CpuState initial_state(
    const Row& row, Run run, std::uint32_t code_base) {
    ::uml::cpu::arm64::CpuState cpu{};
    cpu.a32 = 1;
    cpu.a32_cp15ben = 1;
    cpu.registers[1] = row.r1;
    cpu.registers[3] = mov_source;
    cpu.nzcv = row.entry.nzcv;
    cpu.a32_q = row.entry.q;
    cpu.a32_ge_mask = row.entry.ge_mask;
    if (run == Run::at_the_msr) {
        cpu.pc = key_at(row, code_base, row.at);
        cpu.a32_itstate = row.itstate;
    } else {
        cpu.pc = key_at(row, code_base, 0);
    }
    return cpu;
}

[[nodiscard]] inline bool registers_are(
    const ::uml::cpu::arm64::CpuState& cpu, const Row& row, std::uint32_t r2) noexcept {
    for (unsigned n = 0; n < 15; ++n) {
        const std::uint64_t expected = n == 1 ? row.r1 : n == 2 ? r2 : n == 3 ? mov_source : 0;
        if (cpu.registers[n] != expected)
            return false;
    }
    return true;
}

[[nodiscard]] inline bool flags_are(
    const ::uml::cpu::arm64::CpuState& cpu, const Flags& flags) noexcept {
    return (cpu.nzcv & 0xf000'0000U) == flags.nzcv && cpu.a32_q == flags.q &&
        cpu.a32_ge_mask == flags.ge_mask;
}

/* What a run of a row's program ended with: the exit and the instructions the
 * engine retired, the SVC among them. */
struct Outcome final {
    ::uml::cpu::ExitReason reason;
    std::size_t retired;
};

/* Runs a row's program on an engine whose run(cpu, budget, single_step) is the
 * gadget guest's and the JIT fixture's: whole or entered at the MSR in one
 * call, stepped one instruction a call until an exit that is not a step. */
template <typename Engine>
[[nodiscard]] Outcome execute(Engine& engine, Run run, ::uml::cpu::arm64::CpuState& cpu) {
    if (run != Run::stepped) {
        const auto result = engine.run(cpu);
        return {result.reason, result.retired_instructions};
    }
    std::size_t retired = 0;
    for (unsigned steps = 0; steps < 16; ++steps) {
        const auto result = engine.run(cpu, 1, true);
        retired += result.retired_instructions;
        if (result.reason != ::uml::cpu::ExitReason::single_step)
            return {result.reason, retired};
    }
    return {::uml::cpu::ExitReason::single_step, retired};
}

/* Whether a run of `row` ended as the contract says, with the engine's own
 * report on stderr when it did not: for a row that traps, the
 * illegal-instruction exit at the MSR with the instructions before it retired
 * and the state of the header untouched; for one that does not, the SVC with
 * every instruction retired, the PC past it, the IT block finished and the
 * flags the MSR wrote. */
[[nodiscard]] inline bool run_ended_as_it_must(const Row& row, Run run, const Outcome& outcome,
    const ::uml::cpu::arm64::CpuState& cpu, std::uint32_t code_base, const char* engine) {
    const auto reason = row.traps ? ::uml::cpu::ExitReason::illegal_instruction
                                  : ::uml::cpu::ExitReason::system_call;
    const std::uint32_t end = size(row) + (row.thumb ? 2U : 4U);
    const std::uint32_t pc_at = row.traps ? row.at : end;
    const std::size_t expected_retired = !row.traps ? row.before + 2U
        : run == Run::at_the_msr                    ? 0
                                                    : row.before;
    const std::uint32_t expected_r2 = run == Run::at_the_msr ? 0 : row.r2;
    const Flags& flags = row.traps ? row.entry : row.after;
    const bool ok = outcome.reason == reason && cpu.pc == key_at(row, code_base, pc_at) &&
        outcome.retired == expected_retired && cpu.a32_itstate == (row.traps ? row.itstate : 0) &&
        flags_are(cpu, flags) && registers_are(cpu, row, expected_r2);
    if (!ok)
        std::fprintf(stderr,
            "%s, %s, %s: exit %d (want %d), pc %#llx (want %#llx), %zu retired "
            "(want %zu), ITSTATE %#x (want %#x), NZCV %#x Q %u GE %#x (want %#x %u "
            "%#x), r2 %#llx (want %#x)\n",
            engine, row.name, name(run), static_cast<int>(outcome.reason), static_cast<int>(reason),
            static_cast<unsigned long long>(cpu.pc),
            static_cast<unsigned long long>(key_at(row, code_base, pc_at)), outcome.retired,
            expected_retired, static_cast<unsigned>(cpu.a32_itstate),
            static_cast<unsigned>(row.traps ? row.itstate : 0), cpu.nzcv & 0xf000'0000U,
            static_cast<unsigned>(cpu.a32_q), cpu.a32_ge_mask, flags.nzcv,
            static_cast<unsigned>(flags.q), flags.ge_mask,
            static_cast<unsigned long long>(cpu.registers[2]), expected_r2);
    return ok;
}

} // namespace uml::emulator::tests::a32_msr_trap
