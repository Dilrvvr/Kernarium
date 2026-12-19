// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * The v2 backend's entry and exits: the trampoline that enters a unit, the
 * exit table (resume PC and refund of each kind of exit, and the progress
 * budget they feed), the frame a host unwinder walks through translated
 * code, and the thunks every slab of the arena carries.
 */
#include "arm64_exclusive_retry.hpp"
#include "jit_exclusive_run_support.hpp"
#include "a64_register_operands.hpp"
#include "jit_test_support.hpp"
#include "cpu/arm64/fp_environment.hpp"
#include "cpu/arm64/jit/jit_runtime_contract.hpp"
#include "cpu/arm64/jit/v2/v2_compiler.hpp"
#include "cpu/arm64/jit/v2/v2_indirect.hpp"
#include "cpu/arm64/jit/v2/v2_patch_table.hpp"
#include "cpu/arm64/jit/v2/v2_memory.hpp"
#include "cpu/arm64/jit/v2/v2_runtime.hpp"
#include "cpu/arm64/jit/v2/v2_unit.hpp"
#include "cpu/jit_memory/executable_memory.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <execinfo.h>
#include <limits>
#include <memory>
#include <new>
#include <pthread.h>
#include <set>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace uml::emulator::tests;

namespace {

namespace arm64 = uml::cpu::arm64;
namespace v2 = uml::cpu::arm64::jit::v2;
using arm64::CpuState;
using uml::cpu::arm64::jit::detail::ExecutableArena;
using uml::cpu::arm64::jit::detail::PatchedPageSet;
using v2::Event;
using v2::ExitKind;
using v2::UnitBuilder;

constexpr std::uint64_t unit_pc = 0x4f00'0000;
constexpr std::uint32_t add_x0_one = 0x9100'0400U;   // add x0, x0, #1
constexpr std::uint32_t nop = 0xd503'201fU;

struct Outcome final {
    Event event{};
    std::size_t retired{};
};

/* The one caller of the trampoline, with a name the unwinder checks. */
extern "C" [[gnu::noinline]] std::uint64_t uml_v2_test_enter(CpuState* cpu, uml::memory::Tlb* tlb,
    const void* entry, std::int64_t budget, std::int64_t b0, v2::RuntimeContext* context) {
    const auto result = uml_arm64_jit_v2_enter(cpu, tlb, entry, budget, b0, context);
    asm volatile("" ::: "memory");
    return result;
}

/* The trampoline's caller with the caller's d8-d15 set and read back. It is
 * written in assembly so that no compiler-saved copy stands between the
 * values it sets and the ones the trampoline returns: it keeps the caller's
 * own d8-d15 as the calling convention asks and sets the eight sentinels
 * from `sentinels`, calls the trampoline, and stores the low halves it finds
 * in `seen`. */
extern "C" std::uint64_t uml_v2_test_enter_between_d8_to_d15(CpuState* cpu, uml::memory::Tlb* tlb,
    const void* entry, std::int64_t budget, std::int64_t b0, v2::RuntimeContext* context,
    const std::uint64_t* sentinels, std::uint64_t* seen);

asm(R"(
	.text
	.p2align	4
	.globl	_uml_v2_test_enter_between_d8_to_d15
_uml_v2_test_enter_between_d8_to_d15:
	sub	sp, sp, #96
	stp	x29, x30, [sp]
	stp	x19, x20, [sp, #16]
	stp	d8, d9, [sp, #32]
	stp	d10, d11, [sp, #48]
	stp	d12, d13, [sp, #64]
	stp	d14, d15, [sp, #80]
	mov	x19, x7
	ldp	d8, d9, [x6]
	ldp	d10, d11, [x6, #16]
	ldp	d12, d13, [x6, #32]
	ldp	d14, d15, [x6, #48]
	bl	_uml_arm64_jit_v2_enter
	stp	d8, d9, [x19]
	stp	d10, d11, [x19, #16]
	stp	d12, d13, [x19, #32]
	stp	d14, d15, [x19, #48]
	ldp	d8, d9, [sp, #32]
	ldp	d10, d11, [sp, #48]
	ldp	d12, d13, [sp, #64]
	ldp	d14, d15, [sp, #80]
	ldp	x19, x20, [sp, #16]
	ldp	x29, x30, [sp]
	add	sp, sp, #96
	ret
)");

[[nodiscard]] Outcome unpack(std::uint64_t result) {
    const auto [event, retired] = arm64::unpack_jit_result(result);
    return {event, retired};
}

class Fixture final {
public:
    explicit Fixture(std::size_t arena_bytes = 1024 * 1024, std::size_t slab_bytes = 0)
        : arena{arena_bytes}, tlb{std::make_unique<uml::memory::Tlb>()} {
        require(arena.valid());
        if (slab_bytes == 0)
            v2::use_slabs(arena);
        else
            arena.enable_slabs(v2::thunk_words(), slab_bytes);
        context.sites.set_base(arena.base());
    }

    /* Installs the unit and returns its code. */
    [[nodiscard]] const void* install(UnitBuilder& unit) {
        unit.finish();
        require(unit.ok());
        const auto installed =
            v2::install(arena, unit, static_cast<std::uint32_t>(context.sites.size()));
        require(installed.status == v2::InstallStatus::installed);
        return installed.code;
    }

    [[nodiscard]] Outcome run(
        const void* code, CpuState& cpu, std::int64_t budget = v2::dispatch_budget) {
        return unpack(uml_v2_test_enter(&cpu, tlb.get(), code, budget, budget, &context));
    }

    ExecutableArena arena;
    std::unique_ptr<uml::memory::Tlb> tlb;
    v2::RuntimeContext context;
};

[[nodiscard]] CpuState distinct_state() {
    CpuState cpu{};
    for (unsigned index = 0; index < 31; ++index)
        cpu.registers[index] = 0x0101'0101'0000'0000ULL * (index + 1U) + index;
    cpu.sp = 0x7fff'1234'5670ULL;
    cpu.pc = 0x1111;
    return cpu;
}

/* The design's exit table, as the rows of its section 2 state it. */
void the_exit_table_gives_each_exit_its_resume_and_refund() {
    constexpr std::uint32_t length = 9;
    for (std::uint32_t index = 0; index < length; ++index) {
        const std::uint64_t pc = unit_pc + 4U * index;
        const std::uint64_t target = 0x5000'0000;
        /* external conditional (taken), end, SVC, BRK, illegal, semantic,
		 * ISB: the instruction counts; its resume is as the row says. */
        require(v2::exit_refund(ExitKind::conditional, length, index) == length - 1 - index);
        require(v2::exit_resume_pc(ExitKind::conditional, unit_pc, index, target) == target);
        require(v2::exit_row(ExitKind::conditional).event == Event::continued);
        require(v2::exit_refund(ExitKind::end, length, index) == length - 1 - index);
        require(v2::exit_resume_pc(ExitKind::end, unit_pc, index, target) == target);
        require(v2::exit_row(ExitKind::system_call).event == Event::system_call);
        require(v2::exit_refund(ExitKind::system_call, length, index) == length - 1 - index);
        require(v2::exit_resume_pc(ExitKind::system_call, unit_pc, index, 0) == pc + 4);
        require(v2::exit_row(ExitKind::breakpoint).event == Event::breakpoint);
        require(v2::exit_refund(ExitKind::breakpoint, length, index) == length - 1 - index);
        require(v2::exit_resume_pc(ExitKind::breakpoint, unit_pc, index, 0) == pc);
        require(v2::exit_row(ExitKind::illegal).event == Event::illegal_instruction);
        /* Nothing retires at an illegal instruction. */
        require(v2::exit_refund(ExitKind::illegal, length, index) == length - index);
        require(v2::exit_resume_pc(ExitKind::illegal, unit_pc, index, 0) == pc);
        require(v2::exit_row(ExitKind::semantic).event == Event::continued);
        require(v2::exit_row(ExitKind::code_changed).event == Event::continued);
        require(v2::exit_row(ExitKind::deferred_exclusive).event == Event::continued);
        require(v2::exit_refund(ExitKind::semantic, length, index) == length - 1 - index);
        require(v2::exit_resume_pc(ExitKind::semantic, unit_pc, index, 0) == pc + 4);
        require(v2::exit_refund(ExitKind::code_changed, length, index) == length - 1 - index);
        require(v2::exit_resume_pc(ExitKind::code_changed, unit_pc, index, 0) == pc + 4);
        /* A data or alignment fault, and a deferred exclusive: the word does
		 * not retire, so its refund is one more. */
        require(v2::exit_row(ExitKind::fault).event == Event::memory_fault);
        require(v2::exit_refund(ExitKind::fault, length, index) == length - index);
        require(v2::exit_resume_pc(ExitKind::fault, unit_pc, index, 0) == pc);
        require(v2::exit_refund(ExitKind::deferred_exclusive, length, index) == length - index);
        require(v2::exit_resume_pc(ExitKind::deferred_exclusive, unit_pc, index, 0) == pc);
        /* A back-edge the budget could not pay for, named by the
		 * instruction it goes back to: that instruction, with everything
		 * from it on refunded (the branch itself retired, and the charge
		 * took the instructions from the target to it again). */
        require(v2::exit_row(ExitKind::back_edge).event == Event::continued);
        require(v2::exit_refund(ExitKind::back_edge, length, index) == length - index);
        require(v2::exit_resume_pc(ExitKind::back_edge, unit_pc, index, 0) == pc);
    }
    /* The charge that fails: the unit's start, nothing run, all refunded. */
    require(v2::exit_refund(ExitKind::budget, length, 0) == length);
    require(v2::exit_resume_pc(ExitKind::budget, unit_pc, 0, 0) == unit_pc);
}

/* Every register, the stack pointer and the flags go in and come out of the
 * frame, and the guest's x18, x23-x29 are not the host's. */
void the_guest_state_goes_through_the_frame_unchanged() {
    Fixture fixture;
    UnitBuilder unit{unit_pc, 1};
    unit.emit(nop);
    unit.exit(ExitKind::end, 0, 0x4f00'1000);
    const auto* code = fixture.install(unit);
    auto cpu = distinct_state();
    cpu.nzcv = 0xa000'0000U;
    const auto before = cpu;
    const auto outcome = fixture.run(code, cpu);
    require(outcome.event == Event::continued && outcome.retired == 1);
    require(cpu.pc == 0x4f00'1000);
    require(cpu.registers == before.registers);
    require(cpu.sp == before.sp);
    require(cpu.nzcv == before.nzcv);
}

/* The unit's own words see the guest's registers where the register map puts
 * them, write them back, and leave the flags their words set. */
void a_unit_reads_and_writes_the_registers_of_the_map() {
    Fixture fixture;
    /* x1 = x2 + 5; guest x25 += 1 (the frame); SP += 16; cmp x1, x1. */
    UnitBuilder unit{unit_pc, 4};
    unit.emit(0x9100'1441U); // add x1, x2, #5
    unit.load_guest(v2::scratch0, 25);
    unit.emit(0x9100'0400U | (v2::scratch0 << 5U) | v2::scratch0);
    unit.store_guest(v2::scratch0, 25);
    unit.emit(0x9100'42f7U); // add x23, x23, #16: the guest's SP
    unit.emit(0xeb01'003fU); // cmp x1, x1
    unit.exit(ExitKind::end, 3, unit_pc + 16);
    const auto* code = fixture.install(unit);
    auto cpu = distinct_state();
    cpu.nzcv = 0;
    const auto before = cpu;
    const auto outcome = fixture.run(code, cpu);
    require(outcome.event == Event::continued && outcome.retired == 4);
    require(cpu.registers[1] == before.registers[2] + 5);
    require(cpu.registers[25] == before.registers[25] + 1);
    require(cpu.sp == before.sp + 16);
    require(cpu.nzcv == 0x6000'0000U); /* Z and C */
    for (unsigned index = 0; index < 31; ++index)
        if (index != 1 && index != 25)
            require(cpu.registers[index] == before.registers[index]);

    /* The flags the guest enters with are the host's while the unit runs. */
    UnitBuilder select{unit_pc, 1};
    select.emit(0x9a82'0020U); // csel x0, x1, x2, eq
    select.exit(ExitKind::end, 0, unit_pc + 4);
    const auto* selecting = fixture.install(select);
    for (const auto z : {0U, 1U}) {
        auto state = distinct_state();
        state.nzcv = z << 30U;
        const auto start = state;
        require(fixture.run(selecting, state).retired == 1);
        require(state.registers[0] == (z != 0 ? start.registers[1] : start.registers[2]));
        require(state.nzcv == start.nzcv);
    }
}

/* Where an exit resumes the guest, as the design's table states it. */
enum class Resumes : std::uint8_t { target, the_word, the_next_word };

/* Each kind of exit of the table, at the middle and the ends of a unit of
 * five: its event, its resume PC and the instructions it retires, as the
 * design states them here (the table's own rows are not asked). */
void each_exit_reports_what_its_row_says() {
    struct Row final {
        ExitKind kind;
        Event event;
        Resumes resumes;
        bool retires_its_word;
    };
    const std::array rows{
        Row{ExitKind::conditional, Event::continued, Resumes::target, true},
        Row{ExitKind::end, Event::continued, Resumes::target, true},
        Row{ExitKind::system_call, Event::system_call, Resumes::the_next_word, true},
        Row{ExitKind::breakpoint, Event::breakpoint, Resumes::the_word, true},
        Row{ExitKind::illegal, Event::illegal_instruction, Resumes::the_word, false},
        Row{ExitKind::fault, Event::memory_fault, Resumes::the_word, false},
        /* A semantic operation that completed, and an ISB that found the
		 * code changed: the next word, the dispatcher decides. */
        Row{ExitKind::semantic, Event::continued, Resumes::the_next_word, true},
        Row{ExitKind::code_changed, Event::continued, Resumes::the_next_word, true},
        /* An exclusive left to the dispatcher: the word itself, not run. */
        Row{ExitKind::deferred_exclusive, Event::continued, Resumes::the_word, false},
        /* A back-edge that the budget could not pay: the instruction it
		 * goes back to, which the unit's exit names by its index. */
        Row{ExitKind::back_edge, Event::continued, Resumes::the_word, false},
    };
    Fixture fixture;
    constexpr std::uint32_t length = 5;
    constexpr std::uint64_t target = 0x4f10'0000;
    for (const auto& row : rows) {
        for (std::uint32_t index = 0; index < length; ++index) {
            UnitBuilder unit{unit_pc, length};
            for (std::uint32_t before = 0; before < index; ++before)
                unit.emit(add_x0_one);
            unit.exit(row.kind, index, target);
            const auto* code = fixture.install(unit);
            CpuState cpu{};
            const auto outcome = fixture.run(code, cpu);
            const std::uint64_t word = unit_pc + 4U * index;
            require(outcome.event == row.event);
            require(cpu.pc ==
                (row.resumes == Resumes::target            ? target
                        : row.resumes == Resumes::the_word ? word
                                                           : word + 4));
            require(outcome.retired == index + (row.retires_its_word ? 1U : 0U));
            require(cpu.registers[0] == index);
        }
    }
}

/* A unit whose charge fails (the budget it was entered with is less than its
 * length) leaves at its start having run nothing and retired nothing. */
void a_failed_charge_leaves_at_the_start_with_nothing_run() {
    Fixture fixture;
    UnitBuilder unit{unit_pc, 5};
    for (unsigned index = 0; index < 4; ++index)
        unit.emit(add_x0_one);
    unit.exit(ExitKind::end, 4, 0x4f20'0000);
    const auto* code = fixture.install(unit);
    for (const std::int64_t budget : {0, 1, 4}) {
        CpuState cpu{};
        const auto outcome = fixture.run(code, cpu, budget);
        require(outcome.event == Event::continued && outcome.retired == 0);
        require(cpu.pc == unit_pc && cpu.registers[0] == 0);
    }
    CpuState cpu{};
    const auto outcome = fixture.run(code, cpu, 5);
    require(outcome.retired == 5 && cpu.registers[0] == 4 && cpu.pc == 0x4f20'0000);
}

/* A unit of 64 instructions entered with the dispatch's budget runs whole:
 * its charge cannot fail, so every dispatch makes progress. */
void a_full_unit_at_dispatch_start_runs_whole() {
    static_assert(v2::dispatch_budget >= 64);
    Fixture fixture;
    UnitBuilder unit{unit_pc, 64};
    for (unsigned index = 0; index < 63; ++index)
        unit.emit(add_x0_one);
    unit.exit(ExitKind::end, 63, unit_pc + 64 * 4);
    const auto* code = fixture.install(unit);
    CpuState cpu{};
    const auto outcome = fixture.run(code, cpu);
    require(outcome.event == Event::continued && outcome.retired == 64);
    require(cpu.registers[0] == 63 && cpu.pc == unit_pc + 256);
}

/* The AOT step: a unit entered past its two-word charge, with a budget that
 * no charge empties, retires exactly the instructions it runs. */
void a_step_enters_past_the_charge_and_retires_its_instructions() {
    Fixture fixture;
    for (const std::uint32_t length : {1U, 2U, 5U, 64U}) {
        UnitBuilder unit{unit_pc, length};
        for (std::uint32_t index = 0; index + 1 < length; ++index)
            unit.emit(add_x0_one);
        unit.emit(length == 1 ? nop : add_x0_one);
        unit.exit(ExitKind::end, length - 1, 0x4f30'0000);
        const auto* code = fixture.install(unit);
        CpuState cpu{};
        const auto outcome =
            unpack(v2::enter(cpu, *fixture.tlb, fixture.context, code, length, true));
        require(outcome.event == Event::continued);
        require(outcome.retired == length);
        require(cpu.registers[0] == (length == 1 ? 0U : length));
        require(cpu.pc == 0x4f30'0000);
        /* The same unit entered as a dispatch retires the same. */
        cpu = {};
        const auto dispatched =
            unpack(v2::enter(cpu, *fixture.tlb, fixture.context, code, length, false));
        require(dispatched.retired == length && cpu.pc == 0x4f30'0000);
    }
    /* A step runs a unit that a dispatch's small budget would refuse: the
	 * charge it skipped counts as paid, and nothing it leaves by is chained. */
    UnitBuilder unit{unit_pc, 3};
    unit.emit(add_x0_one);
    unit.emit(add_x0_one);
    unit.emit(add_x0_one);
    unit.exit(ExitKind::end, 2, 0x4f30'0000);
    const auto* code = fixture.install(unit);
    CpuState cpu{};
    require(fixture.run(code, cpu, 2).retired == 0);
    cpu = {};
    require(unpack(v2::enter(cpu, *fixture.tlb, fixture.context, code, 3, true)).retired == 3 &&
        cpu.registers[0] == 3);
    /* A step ending in a conditional exit counts the instructions it ran
	 * and not the ones after the branch: add; cbz x0 is taken at index 1
	 * of a unit of five whose charge was skipped. */
    UnitBuilder branchy{unit_pc, 5};
    branchy.emit(add_x0_one);
    branchy.exit(ExitKind::conditional, 1, 0x4f40'0000);
    const auto* branched = fixture.install(branchy);
    cpu = {};
    const auto partial = unpack(v2::enter(cpu, *fixture.tlb, fixture.context, branched, 5, true));
    require(partial.retired == 2 && cpu.pc == 0x4f40'0000);
}

/* The AOT step never chains: a target that the unit's exit has been linked
 * to is entered at its charge, which a step's budget fails, so the step
 * returns at the target with only its own instructions retired. The units
 * below are lowered as the compiler does (no second finish), and a site is
 * patched as the dispatcher patches it, through the arena. */
[[nodiscard]] const void* install_lowered(Fixture& fixture, UnitBuilder& unit) {
    require(unit.ok());
    const auto installed =
        v2::install(fixture.arena, unit, static_cast<std::uint32_t>(fixture.context.sites.size()));
    require(installed.status == v2::InstallStatus::installed);
    return installed.code;
}

/* The words of `unit` that are a patch word of an exit site, in order. */
[[nodiscard]] std::vector<std::size_t> patch_sites(std::span<std::uint32_t> words) {
    std::vector<std::size_t> sites;
    for (std::size_t index = 0; index < words.size(); ++index)
        if (words[index] == v2::site_nop)
            sites.push_back(index);
    return sites;
}

/* Links the site at `word` of the unit at `source` to `target` as the
 * dispatcher does, through the link table and the arena's word writer. The
 * units are `source_bytes` and `target_bytes` long. */
struct UnitAt final {
    const void* code;
    std::uint32_t bytes;
    std::uint64_t pc;
};

void link_site(Fixture& fixture, const UnitAt& source, std::size_t word, const UnitAt& target) {
    v2::PatchTable table{8, 8, fixture.arena.base()};
    /* The units of an arena are added in the order they lie in it. */
    const bool source_first = source.code < target.code;
    v2::UnitId ids[2]{};
    for (const bool is_source : {source_first, !source_first}) {
        const auto& unit = is_source ? source : target;
        const auto id = table.add_unit(
            {.key = unit.pc, .entry = unit.code, .code_bytes = unit.bytes, .span_bytes = 4});
        require(id != v2::no_unit);
        ids[is_source ? 0 : 1] = id;
        table.activate(id, 0, 1);
    }
    struct ArenaWriter final {
        ExecutableArena* arena;
        PatchedPageSet patched;
    } arena_writer{&fixture.arena, {}};
    const v2::WordWriter writer{
        &arena_writer, [](void* self, void* site, std::uint32_t word) noexcept {
            auto& state = *static_cast<ArenaWriter*>(self);
            return state.arena->patch_word(site, word, state.patched);
        }};
    require(table.link(writer, ids[0], static_cast<const std::uint32_t*>(source.code) + word,
                ids[1], 1) == v2::LinkOutcome::linked);
}

/* A one-word unit of an SVC at `pc`, which a dispatch runs and a step never
 * reaches. */
[[nodiscard]] UnitAt install_svc_unit(Fixture& fixture, std::uint64_t pc) {
    UnitBuilder unit{pc, 1};
    unit.exit(ExitKind::system_call, 0);
    unit.finish();
    const auto bytes = static_cast<std::uint32_t>(unit.words().size_bytes());
    return {install_lowered(fixture, unit), bytes, pc};
}

[[nodiscard]] UnitAt install_unit(Fixture& fixture, UnitBuilder& unit) {
    const auto bytes = static_cast<std::uint32_t>(unit.words().size_bytes());
    return {install_lowered(fixture, unit), bytes, unit.pc()};
}

/* What a step and a dispatch do at a unit that leads to the SVC unit: the
 * step returns at the target having run only the unit's own instruction, and
 * the dispatch runs on into the SVC. */
void require_step_stops_at_the_target(Fixture& fixture, const void* code, std::size_t length,
    std::uint64_t target_pc, CpuState state) {
    auto cpu = state;
    const auto step = unpack(v2::enter(cpu, *fixture.tlb, fixture.context, code, length, true));
    require(step.event == Event::continued && step.retired == 1);
    require(cpu.pc == target_pc);
    cpu = state;
    const auto dispatch = fixture.run(code, cpu);
    require(dispatch.event == Event::system_call && dispatch.retired == 2);
    require(cpu.pc == target_pc + 4);
}

void an_aot_step_taken_to_a_linked_svc_returns_at_the_target() {
    Fixture fixture;
    const std::uint64_t target_pc = unit_pc + 8;
    const auto target = install_svc_unit(fixture, target_pc);
    /* cbnz x1, target: taken, to the SVC. */
    const std::array<std::uint32_t, 1> words{0xb500'0041U};
    UnitBuilder source{unit_pc, 1};
    v2::lower_unit(source, words);
    const auto sites = patch_sites(source.words());
    /* The not-taken exit's patch word, then the taken one's. */
    require(sites.size() == 2);
    const auto linked = install_unit(fixture, source);
    const auto* code = linked.code;
    CpuState state{};
    state.registers[1] = 1;
    /* Unlinked, the step leaves through the link exit at the same place. */
    {
        auto cpu = state;
        const auto step = unpack(v2::enter(cpu, *fixture.tlb, fixture.context, code, 1, true));
        require(step.event == Event::continued && step.retired == 1);
        require(cpu.pc == target_pc);
        require(fixture.context.site == static_cast<const std::uint32_t*>(code) + sites[1]);
    }
    link_site(fixture, linked, sites[1], target);
    require_step_stops_at_the_target(fixture, code, 1, target_pc, state);
}

void an_aot_step_at_a_linked_end_returns_at_the_target() {
    Fixture fixture;
    const std::uint64_t target_pc = unit_pc + 4;
    const auto target = install_svc_unit(fixture, target_pc);
    /* add x0, x0, #1, the unit's only word: its end leads to the SVC. */
    const std::array<std::uint32_t, 1> words{add_x0_one};
    UnitBuilder source{unit_pc, 1};
    v2::lower_unit(source, words);
    const auto sites = patch_sites(source.words());
    require(sites.size() == 1);
    const auto linked = install_unit(fixture, source);
    link_site(fixture, linked, sites[0], target);
    require_step_stops_at_the_target(fixture, linked.code, 1, target_pc, CpuState{});
}

void an_aot_step_at_an_indirect_hit_returns_at_the_target() {
    Fixture fixture;
    const std::uint64_t target_pc = unit_pc + 0x40;
    const auto target = install_svc_unit(fixture, target_pc);
    /* br x16. */
    const std::array<std::uint32_t, 1> words{0xd61f'0200U};
    UnitBuilder source{unit_pc, 1};
    v2::lower_unit(source, words);
    const auto* code = install_lowered(fixture, source);
    v2::IndirectTable table;
    const auto tag = v2::indirect_tag_bits(1, 0);
    require(table.train(target_pc, tag, target.code, 1));
    fixture.context.itab = table.entries();
    fixture.context.tag = tag;
    CpuState state{};
    state.registers[16] = target_pc;
    require_step_stops_at_the_target(fixture, code, 1, target_pc, state);
    /* Without the entry the probe misses, and the exit notes the miss. */
    table.clear();
    auto cpu = state;
    const auto missed = fixture.run(code, cpu);
    require(missed.event == Event::continued && missed.retired == 1 && cpu.pc == target_pc &&
        fixture.context.indirect_miss != 0);
}

/* A unit of five words with a back-edge, lowered as the compiler does:
 * add x1; L: add x0; cbnz x3, L; add x2; add x2. */
constexpr std::uint32_t add_x1_one = 0x9100'0421U;
constexpr std::uint32_t add_x2_one = 0x9100'0442U;
constexpr std::uint32_t cbnz_x3_back_one = 0xb5ff'ffe3U;  // cbnz x3, .-4

[[nodiscard]] const void* install_back_edge_unit(Fixture& fixture) {
    const std::array<std::uint32_t, 5> words{
        add_x1_one, add_x0_one, cbnz_x3_back_one, add_x2_one, add_x2_one};
    UnitBuilder unit{unit_pc, 5};
    v2::lower_unit(unit, words);
    return install_lowered(fixture, unit);
}

/* A back-edge at j to t charges the instructions from t to j again; when
 * that charge empties the budget the unit leaves at t with the branch
 * retired and everything after t refunded (the design's L=5 case: a budget of
 * five takes the branch of the first pass, and leaves with three retired at
 * the second instruction). A budget that pays for passes runs them, and the
 * unit never retires more than it was given. */
void a_back_edge_the_budget_cannot_pay_resumes_at_its_target() {
    Fixture fixture;
    const auto* code = install_back_edge_unit(fixture);
    CpuState taken{};
    taken.registers[3] = 1;
    for (std::int64_t budget = 5; budget <= 14; ++budget) {
        auto cpu = taken;
        const auto outcome = fixture.run(code, cpu, budget);
        /* The charge fails at the k-th taken back-edge: the passes paid
		 * for, and the one the exit refunds. */
        const auto passes = (budget - 5) / 2 + 1;
        require(outcome.event == Event::continued);
        require(outcome.retired == static_cast<std::size_t>(1 + 2 * passes));
        require(outcome.retired <= static_cast<std::size_t>(budget));
        require(cpu.pc == unit_pc + 4);
        require(cpu.registers[0] == static_cast<std::uint64_t>(passes));
        require(cpu.registers[1] == 1 && cpu.registers[2] == 0);
    }
    /* Not taken: the unit runs its five and leaves at its end. */
    CpuState fallen{};
    const auto outcome = fixture.run(code, fallen, 5);
    require(outcome.event == Event::continued && outcome.retired == 5);
    require(fallen.pc == unit_pc + 20 && fallen.registers[0] == 1 && fallen.registers[2] == 2);
}

/* A loop in a unit runs without the dispatcher while the budget pays, and the
 * count it retires is the instructions it ran: a counted loop of three words
 * and a tail, whatever the iterations. */
void a_back_edge_loop_retires_every_pass_exactly() {
    Fixture fixture;
    /* L: sub x3, x3, #1; add x0; cbnz x3, L; add x2 */
    const std::array<std::uint32_t, 4> words{0xd100'0463U, add_x0_one, 0xb5ff'ffc3U, add_x2_one};
    UnitBuilder unit{unit_pc, 4};
    v2::lower_unit(unit, words);
    const auto* code = install_lowered(fixture, unit);
    for (const std::uint64_t count : {1U, 2U, 7U, 100U, 1000U}) {
        CpuState cpu{};
        cpu.registers[3] = count;
        const auto outcome = fixture.run(code, cpu);
        require(outcome.event == Event::continued);
        require(outcome.retired == 3 * count + 1);
        require(cpu.registers[0] == count && cpu.registers[2] == 1);
        require(cpu.pc == unit_pc + 16);
    }
    /* More passes than a dispatch pays for: the unit leaves at its head
	 * with at most the dispatch's budget retired, and the guest has run
	 * exactly what the retired count says. */
    CpuState cpu{};
    cpu.registers[3] = 100000;
    const auto outcome = fixture.run(code, cpu);
    require(outcome.event == Event::continued);
    require(outcome.retired <= static_cast<std::size_t>(v2::dispatch_budget));
    require(outcome.retired > static_cast<std::size_t>(v2::dispatch_budget) - 64);
    require(cpu.pc == unit_pc && cpu.registers[2] == 0);
    require(cpu.registers[3] + cpu.registers[0] == 100000);
    require(outcome.retired == 3 * cpu.registers[0]);
}

/* The AOT step through a unit with a back-edge: a taken back-edge returns at
 * its head with the instructions up to and including the branch retired, and
 * the step does not run a second pass. */
void an_aot_step_with_a_taken_back_edge_returns_at_its_head() {
    Fixture fixture;
    const auto* code = install_back_edge_unit(fixture);
    CpuState taken{};
    taken.registers[3] = 1;
    auto cpu = taken;
    auto step = unpack(v2::enter(cpu, *fixture.tlb, fixture.context, code, 5, true));
    require(step.event == Event::continued && step.retired == 3);
    require(cpu.pc == unit_pc + 4 && cpu.registers[0] == 1 && cpu.registers[1] == 1 &&
        cpu.registers[2] == 0);
    /* Entered again at the head: the same branch, the same count. */
    step = unpack(v2::enter(cpu, *fixture.tlb, fixture.context, code, 5, true));
    require(step.retired == 3);
    /* Not taken, the step runs to the unit's end. */
    CpuState fallen{};
    cpu = fallen;
    step = unpack(v2::enter(cpu, *fixture.tlb, fixture.context, code, 5, true));
    require(step.retired == 5 && cpu.pc == unit_pc + 20);
    /* A back-edge to the unit's first word: L: add x0; cbnz x3, L; add x2. */
    const std::array<std::uint32_t, 3> words{add_x0_one, 0xb5ff'ffe3U, add_x2_one};
    UnitBuilder head{unit_pc, 3};
    v2::lower_unit(head, words);
    const auto* looped = install_lowered(fixture, head);
    cpu = taken;
    step = unpack(v2::enter(cpu, *fixture.tlb, fixture.context, looped, 3, true));
    require(step.event == Event::continued && step.retired == 2);
    require(cpu.pc == unit_pc && cpu.registers[0] == 1);
}

/* One call from translated code into the host, the way a later step's slow
 * paths will make it: the frame record at x29 chains the host's frames. */
struct Walk final {
    std::array<void*, 8> frames{};
    int count{};
};

Walk captured_walk;

extern "C" [[gnu::noinline]] void uml_v2_test_probe() {
    captured_walk.count =
        ::backtrace(captured_walk.frames.data(), static_cast<int>(captured_walk.frames.size()));
}

[[nodiscard]] bool inside(const void* address, const void* begin, std::size_t bytes) {
    const auto value = reinterpret_cast<std::uintptr_t>(address);
    const auto start = reinterpret_cast<std::uintptr_t>(begin);
    return value >= start && value < start + bytes;
}

void a_host_unwinder_walks_through_a_unit_by_its_frame_record() {
    Fixture fixture;
    UnitBuilder unit{unit_pc, 3};
    unit.emit(nop);
    unit.load_constant(v2::scratch0, reinterpret_cast<std::uintptr_t>(&uml_v2_test_probe));
    unit.emit(0xd63f'0000U | (v2::scratch0 << 5U)); // blr x26
    unit.exit(ExitKind::end, 2, 0x4f40'0000);
    const auto* code = fixture.install(unit);
    CpuState cpu{};
    captured_walk = {};
    require(fixture.run(code, cpu).event == Event::continued);
    /* [0] is the probe's own return, [1] the unit's call, [2] the caller of
	 * the trampoline, then its callers up to main. */
    require(captured_walk.count >= 5);
    require(inside(captured_walk.frames[1], code, 4096));
    Dl_info caller{};
    require(::dladdr(captured_walk.frames[2], &caller) != 0 &&
        caller.dli_saddr == reinterpret_cast<void*>(&uml_v2_test_enter));
    Dl_info main_info{};
    require(::dladdr(captured_walk.frames[captured_walk.count - 1], &main_info) != 0);
}

/* A host signal that arrives while a unit runs sees the same frame: the
 * interrupted x29 chains to the caller of the trampoline. */
struct SignalWalk final {
    std::atomic<bool> seen{false};
    std::uintptr_t pc{};
    std::uintptr_t return_address{};
    std::uintptr_t second_return_address{};
};

SignalWalk signal_walk;
std::atomic<int> spin_flag{0};
/* The unit's code, [begin, end): a signal samples the frame only at a PC in
 * it. One that arrives before the unit started, or after it left, finds the
 * test's own frames and is left for the sender to send again. */
std::atomic<std::uintptr_t> unit_begin{0};
std::atomic<std::uintptr_t> unit_end{0};

void on_signal(int, siginfo_t*, void* context) {
    auto* state = &static_cast<ucontext_t*>(context)->uc_mcontext->__ss;
    const std::uintptr_t pc = __darwin_arm_thread_state64_get_pc(*state);
    if (pc < unit_begin.load() || pc >= unit_end.load())
        return;
    signal_walk.pc = pc;
    const auto* frame =
        reinterpret_cast<const std::uintptr_t*>(__darwin_arm_thread_state64_get_fp(*state));
    signal_walk.return_address = frame[1];
    const auto* outer = reinterpret_cast<const std::uintptr_t*>(frame[0]);
    signal_walk.second_return_address = outer[1];
    signal_walk.seen.store(true);
    spin_flag.store(1);
}

void a_signal_inside_a_unit_sees_the_frame_record() {
    Fixture fixture;
    /* load the flag's address, then spin until a handler sets it. */
    UnitBuilder unit{unit_pc, 3};
    unit.load_constant(v2::scratch0, reinterpret_cast<std::uintptr_t>(&spin_flag));
    unit.emit(0xb940'0340U | v2::scratch1);  // ldr w27, [x26]
    unit.emit(0x34ff'ffe0U | v2::scratch1);  // cbz w27, back to the ldr
    unit.emit(nop);
    unit.exit(ExitKind::end, 2, 0x4f50'0000);
    const auto* code = fixture.install(unit);
    unit_begin.store(reinterpret_cast<std::uintptr_t>(code));
    unit_end.store(
        reinterpret_cast<std::uintptr_t>(code) + unit.words().size() * sizeof(std::uint32_t));

    struct sigaction action{};
    action.sa_sigaction = on_signal;
    action.sa_flags = SA_SIGINFO;
    sigemptyset(&action.sa_mask);
    struct sigaction previous{};
    require(::sigaction(SIGUSR1, &action, &previous) == 0);
    spin_flag.store(0);
    signal_walk.seen.store(false);
    signal_walk.pc = signal_walk.return_address = signal_walk.second_return_address = 0;
    const auto target = ::pthread_self();
    /* A delivery outside the unit is ignored: this one arrives, to this
	 * thread, before the unit runs. */
    require(::pthread_kill(target, SIGUSR1) == 0);
    require(!signal_walk.seen.load());
    std::thread sender{[target] {
        for (unsigned attempt = 0; attempt < 500 && !signal_walk.seen.load(); ++attempt) {
            ::usleep(10'000);
            if (!signal_walk.seen.load())
                ::pthread_kill(target, SIGUSR1);
        }
        spin_flag.store(1); /* never leaves the unit spinning */
    }};
    CpuState cpu{};
    const auto outcome = fixture.run(code, cpu);
    sender.join();
    require(::sigaction(SIGUSR1, &previous, nullptr) == 0);
    unit_begin.store(0);
    unit_end.store(0);
    require(signal_walk.seen.load());
    require(outcome.event == Event::continued);
    require(inside(reinterpret_cast<const void*>(signal_walk.pc), code, 4096));
    Dl_info caller{};
    require(::dladdr(reinterpret_cast<void*>(signal_walk.return_address), &caller) != 0 &&
        caller.dli_saddr == reinterpret_cast<void*>(&uml_v2_test_enter));
    /* The record behind it is the test's own frame. */
    require(signal_walk.second_return_address != 0);
}

/* A unit of any slab leaves through its own slab's thunk copy: every branch
 * it makes out of itself lands in that copy, and runs. */
void a_unit_in_a_later_slab_exits_through_its_own_thunk() {
    constexpr std::size_t slab = 16 * 1024;
    Fixture fixture{4 * slab, slab};
    const auto thunk_bytes = v2::thunk_words().size_bytes();
    std::set<const void*> thunks;
    for (unsigned made = 0; made < 2000; ++made) {
        UnitBuilder unit{unit_pc, 64};
        for (unsigned index = 0; index < 63; ++index)
            unit.emit(add_x0_one);
        unit.exit(ExitKind::system_call, 63);
        unit.finish();
        require(unit.ok());
        const auto place = fixture.arena.placement(unit.words().size_bytes());
        if (!place)
            break;
        const auto installed = v2::install(fixture.arena, unit, 0);
        require(installed.status == v2::InstallStatus::installed && installed.code == place.code);
        thunks.insert(place.thunk);
        unsigned external = 0;
        for (const auto& fixup : unit.fixups().fixups()) {
            if (!fixup.external || fixup.kind != v2::FixupKind::branch26)
                continue;
            ++external;
            const auto word = unit.words()[fixup.word];
            const auto displacement =
                (static_cast<std::int64_t>(word & 0x03ff'ffffU) << 38 >> 38) * 4;
            const auto landing =
                reinterpret_cast<std::uintptr_t>(installed.code) + 4U * fixup.word + displacement;
            const auto start = reinterpret_cast<std::uintptr_t>(place.thunk);
            require(landing >= start && landing < start + thunk_bytes);
        }
        require(external != 0);
        CpuState cpu{};
        const auto outcome = fixture.run(installed.code, cpu);
        require(outcome.event == Event::system_call && outcome.retired == 64);
        require(cpu.pc == unit_pc + 64 * 4 && cpu.registers[0] == 63);
    }
    require(thunks.size() >= 3);
}

/* A unit whose own displacement does not reach is refused, and the arena is
 * as it was; so is any unit where the arena has no thunk copies. */
void a_unit_that_does_not_reach_is_refused_and_stores_nothing() {
    Fixture fixture;
    const auto before = fixture.arena.placement(16);
    std::vector<std::uint32_t> words(9000, nop);
    v2::FixupTable fixups;
    words[0] = 0x3600'0000U; /* tbz x0, #0, far */
    require(
        fixups.add({.word = 0, .kind = v2::FixupKind::test14, .external = false, .target = 8999}));
    const auto installed = v2::install(fixture.arena, words, fixups);
    require(installed.status == v2::InstallStatus::out_of_reach && installed.code == nullptr);
    require(words[0] == 0x3600'0000U);
    require(fixture.arena.placement(16).code == before.code);

    ExecutableArena bare{64 * 1024};
    require(bare.valid());
    UnitBuilder unit{unit_pc, 1};
    unit.emit(nop);
    unit.exit(ExitKind::end, 0, 0);
    unit.finish();
    const auto refused = v2::install(bare, unit, 0);
    require(refused.status == v2::InstallStatus::out_of_reach);
}

/* The memory slow path (v2_memory.cpp, v2_trampolines.S): the bridge a stub
 * calls the refill through, and the terminal exit a refill that refuses leaves
 * by. Units here are hand-built with the entries of the context replaced, so
 * that what the bridge restores is the bridge's. */

/* The number a stub of `unit` carries, from its words. */
[[nodiscard]] std::uint32_t stub_number(UnitBuilder& unit, std::size_t site) {
    const auto word = unit.sites()[site].stub_word;
    const auto low = (unit.words()[word] >> 5U) & 0xffffU;
    const auto high = (unit.words()[word + 1U] >> 5U) & 0xffffU;
    return low | (high << 16U);
}

/* One site per access, recorded as the executor records it: after the unit
 * was installed from the size the table has now. */
void record_sites(v2::RuntimeContext& context, UnitBuilder& unit, const void* code) {
    require(context.sites.reserve_more(unit.sites().size()));
    const auto base = static_cast<std::uint32_t>(context.sites.size());
    /* A member's call (straddle_probe) carries no number: the slow path finds
     * its record by the word the call returns to. */
    for (std::size_t site = 0; site < unit.sites().size(); ++site)
        require(unit.sites()[site].call || stub_number(unit, site) == base + site);
    require(v2::register_sites(context.sites, unit, code, base));
}

/* Lowers the guest word `access` as instruction `index` of `unit`. */
void lower_access(UnitBuilder& unit, std::uint32_t access, std::uint32_t index) {
    const auto form = v2::decode_memory(access);
    require(form.has_value());
    v2::lower_memory(unit, access, *form, index);
}

struct RefillSeen final {
    unsigned calls{};
    std::uint64_t stub{};
    std::uint64_t address{};
    std::uint64_t guest_sp{};
    std::uint64_t fpcr{};
    std::uint64_t fpsr{};
};

RefillSeen refill_seen;
/* The host page the stub's refill serves the guest page of its access with. */
std::uintptr_t refill_host_page = 0;

[[nodiscard]] v2::RefillResult serve(v2::RuntimeContext* context, std::uint64_t stub,
    std::uint64_t address, std::uint64_t guest_sp) {
    ++refill_seen.calls;
    refill_seen.stub = stub;
    refill_seen.address = address;
    refill_seen.guest_sp = guest_sp;
    asm volatile("mrs %0, fpcr" : "=r"(refill_seen.fpcr));
    asm volatile("mrs %0, fpsr" : "=r"(refill_seen.fpsr));
    const auto* site = context->sites.find(stub);
    require(site != nullptr);
    /* The host's address of the access, as a delta from the guest's. */
    return {reinterpret_cast<std::uint64_t>(context->sites.base()) + site->resume,
        refill_host_page + (address & 0xfffU) - address};
}

/* A refill that leaves nothing of the caller's alone that the C++ ABI lets it
 * take: the caller-saved registers, every vector register in full, the flags
 * and the FP environment. */
v2::RefillResult clobbering_refill(v2::RuntimeContext* context, uml::memory::Tlb*,
    std::uint64_t stub, std::uint64_t address, std::uint64_t guest_sp, std::byte*, std::byte*,
    std::int64_t) noexcept {
    const auto result = serve(context, stub, address, guest_sp);
    asm volatile("movz x9, #0x0300, lsl #16\n"
                 "msr fpcr, x9\n"
                 "movz x9, #0x9f\n"
                 "movk x9, #0x8000, lsl #16\n"
                 "msr fpsr, x9\n"
                 "mov x9, #0\n"
                 "cmp x9, #1\n"
                 "movi v0.2d, #0xffffffffffffffff\n"
                 "movi v1.2d, #0xffffffffffffffff\n"
                 "movi v2.2d, #0xffffffffffffffff\n"
                 "movi v3.2d, #0xffffffffffffffff\n"
                 "movi v4.2d, #0xffffffffffffffff\n"
                 "movi v5.2d, #0xffffffffffffffff\n"
                 "movi v6.2d, #0xffffffffffffffff\n"
                 "movi v7.2d, #0xffffffffffffffff\n"
                 "movi v8.2d, #0xffffffffffffffff\n"
                 "movi v9.2d, #0xffffffffffffffff\n"
                 "movi v10.2d, #0xffffffffffffffff\n"
                 "movi v11.2d, #0xffffffffffffffff\n"
                 "movi v12.2d, #0xffffffffffffffff\n"
                 "movi v13.2d, #0xffffffffffffffff\n"
                 "movi v14.2d, #0xffffffffffffffff\n"
                 "movi v15.2d, #0xffffffffffffffff\n"
                 "movi v16.2d, #0xffffffffffffffff\n"
                 "movi v17.2d, #0xffffffffffffffff\n"
                 "movi v18.2d, #0xffffffffffffffff\n"
                 "movi v19.2d, #0xffffffffffffffff\n"
                 "movi v20.2d, #0xffffffffffffffff\n"
                 "movi v21.2d, #0xffffffffffffffff\n"
                 "movi v22.2d, #0xffffffffffffffff\n"
                 "movi v23.2d, #0xffffffffffffffff\n"
                 "movi v24.2d, #0xffffffffffffffff\n"
                 "movi v25.2d, #0xffffffffffffffff\n"
                 "movi v26.2d, #0xffffffffffffffff\n"
                 "movi v27.2d, #0xffffffffffffffff\n"
                 "movi v28.2d, #0xffffffffffffffff\n"
                 "movi v29.2d, #0xffffffffffffffff\n"
                 "movi v30.2d, #0xffffffffffffffff\n"
                 "movi v31.2d, #0xffffffffffffffff\n"
                 "movz x0, #0xd000\n"
                 "movz x1, #0xd001\n"
                 "movz x2, #0xd002\n"
                 "movz x3, #0xd003\n"
                 "movz x4, #0xd004\n"
                 "movz x5, #0xd005\n"
                 "movz x6, #0xd006\n"
                 "movz x7, #0xd007\n"
                 "movz x8, #0xd008\n"
                 "movz x9, #0xd009\n"
                 "movz x10, #0xd00a\n"
                 "movz x11, #0xd00b\n"
                 "movz x12, #0xd00c\n"
                 "movz x13, #0xd00d\n"
                 "movz x14, #0xd00e\n"
                 "movz x15, #0xd00f\n"
                 "movz x16, #0xd010\n"
                 "movz x17, #0xd011\n" ::
                     : "x0", "x1", "x2", "x3", "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11",
        "x12", "x13", "x14", "x15", "x16", "x17", "v0", "v1", "v2", "v3", "v4", "v5", "v6", "v7",
        "v8", "v9", "v10", "v11", "v12", "v13", "v14", "v15", "v16", "v17", "v18", "v19", "v20",
        "v21", "v22", "v23", "v24", "v25", "v26", "v27", "v28", "v29", "v30", "v31", "cc",
        "memory");
    return result;
}

v2::RefillResult plain_refill(v2::RuntimeContext* context, uml::memory::Tlb*, std::uint64_t stub,
    std::uint64_t address, std::uint64_t guest_sp, std::byte*, std::byte*, std::int64_t) noexcept {
    return serve(context, stub, address, guest_sp);
}

bool streaming_terminal;
bool streaming_refill_saw_host_mode;

v2::RefillResult streaming_proof_refill(v2::RuntimeContext* context, uml::memory::Tlb* tlb,
    std::uint64_t stub, std::uint64_t address, std::uint64_t guest_sp, std::byte*, std::byte*,
    std::int64_t) noexcept {
    streaming_refill_saw_host_mode =
        arm64::host_streaming_state_clear(uml::cpu::host_capabilities());
    if (!streaming_refill_saw_host_mode)
        return {0, reinterpret_cast<std::uint64_t>(context->sites.find(stub))};
    const auto result =
        clobbering_refill(context, tlb, stub, address, guest_sp, nullptr, nullptr, 0);
    asm volatile("msr fpcr, %0" ::"r"(refill_seen.fpcr));
    /* The ABI does not preserve FPSR across a C++ call. The terminal
	 * path still has to return its caller's flags. */
    return streaming_terminal
        ? v2::RefillResult{0, reinterpret_cast<std::uint64_t>(context->sites.find(stub))}
        : result;
}

void streaming_pair_refill_restores_the_bridge_and_caller() {
    const auto& host = uml::cpu::host_capabilities();
    if (!arm64::implements_sme(host)) {
        std::puts("streaming pair refill skipped: SME profile unavailable");
        return;
    }
    constexpr std::uint32_t ldp_q0_q1_x2 = 0xad40'0440U;
    constexpr std::uint32_t add_x17_x17_one = 0x9100'0631U;
    constexpr std::uint32_t svc = 0xd400'0001U;
    const std::array words{ldp_q0_q1_x2, add_x17_x17_one, svc};
    constexpr std::array<std::uint64_t, 8> sentinels{0x5eed'0008'0000'0008ULL,
        0x5eed'0009'0000'0009ULL, 0x5eed'000a'0000'000aULL, 0x5eed'000b'0000'000bULL,
        0x5eed'000c'0000'000cULL, 0x5eed'000d'0000'000dULL, 0x5eed'000e'0000'000eULL,
        0x5eed'000f'0000'000fULL};
    for (const auto terminal : {false, true}) {
        Fixture fixture;
        fixture.context.flags = v2::streaming_entry_flags(arm64::svcr_sm, false);
        fixture.context.entries.refill = &streaming_proof_refill;
        streaming_terminal = terminal;
        streaming_refill_saw_host_mode = false;
        refill_seen = {};

        UnitBuilder unit{unit_pc, words.size()};
        require(v2::unit_length(words, false, arm64::svcr_sm) == words.size());
        v2::lower_unit(unit, words, arm64::svcr_sm);
        require(unit.ok());
        const auto installed = v2::install(fixture.arena, unit, 0);
        require(installed.status == v2::InstallStatus::installed);
        record_sites(fixture.context, unit, installed.code);

        alignas(16) std::array<std::byte, 32> data{};
        data.fill(std::byte{0x73});
        refill_host_page = reinterpret_cast<std::uintptr_t>(data.data());
        auto cpu = distinct_state();
        auto file = arm64::SmeRegisterFile::for_host(host);
        cpu.bind_sme_registers(file);
        cpu.pc = unit_pc;
        cpu.registers[2] = 0x6300'0000U;
        cpu.nzcv = 0xa000'0000U;
        cpu.svcr = arm64::svcr_sm;
        const auto svl = file.svl();
        std::memset(file.data(), 0, arm64::sme_storage_size(svl));
        for (unsigned z = 0; z < 32; ++z)
            std::memset(file.data() + arm64::sme_z_offset(svl, z), z + 1U, svl);
        const auto before = cpu.registers;
        const auto sp = cpu.sp;
        std::array<std::uint64_t, 8> seen{};
        std::uint64_t host_fpsr = 0;
        std::uint64_t after = 0;
        constexpr std::uint64_t fpsr = 0x10;
        asm volatile("mrs %0, fpsr" : "=r"(host_fpsr));
        asm volatile("msr fpsr, %0" ::"r"(fpsr));
        const auto result = unpack(uml_v2_test_enter_between_d8_to_d15(&cpu, fixture.tlb.get(),
            installed.code, v2::dispatch_budget, v2::dispatch_budget, &fixture.context,
            sentinels.data(), seen.data()));
        asm volatile("mrs %0, fpsr" : "=r"(after));
        asm volatile("msr fpsr, %0" ::"r"(host_fpsr));
        require(streaming_refill_saw_host_mode);
        if (seen != sentinels || after != fpsr || refill_seen.fpsr != fpsr)
            std::fprintf(stderr, "streaming terminal=%d d8-d15=%s fpsr=%#llx refill=%#llx\n",
                terminal, seen == sentinels ? "equal" : "changed",
                static_cast<unsigned long long>(after),
                static_cast<unsigned long long>(refill_seen.fpsr));
        require(seen == sentinels && after == fpsr && refill_seen.fpsr == fpsr);
        require(refill_seen.calls == 1 && refill_seen.address == before[2]);
        require(result.event == (terminal ? Event::memory_fault : Event::system_call));
        require(result.retired == (terminal ? 0U : words.size()));
        require(cpu.pc == unit_pc + (terminal ? 0U : words.size() * 4U));
        require(cpu.nzcv == 0xa000'0000U && cpu.sp == sp);
        for (unsigned gpr = 0; gpr < before.size(); ++gpr)
            require(cpu.registers[gpr] == before[gpr] + (!terminal && gpr == 17));
        for (unsigned z = 0; z < 32; ++z) {
            const auto* value = file.data() + arm64::sme_z_offset(svl, z);
            for (unsigned offset = 0; offset < svl; ++offset) {
                const auto expected = !terminal && z < 2 ? (offset < 16 ? 0x73U : 0U) : z + 1U;
                require(value[offset] == static_cast<std::byte>(expected));
            }
        }
        require(arm64::host_streaming_state_clear(host));
        std::printf("native streaming LDP Q: %s, SVL %u bytes\n",
            terminal ? "faulting terminal" : "inline resume", svl);
    }
}

[[nodiscard]] constexpr std::uint32_t dup_2d(unsigned rd, unsigned rn) {
    return 0x4e08'0c00U | (rn << 5U) | rd;
}

[[nodiscard]] constexpr std::uint32_t stp_q(
    unsigned rt, unsigned rt2, unsigned rn, unsigned offset) {
    return 0xad00'0000U | (((offset / 16U) & 0x7fU) << 15U) | (rt2 << 10U) | (rn << 5U) | rt;
}

[[nodiscard]] constexpr std::uint32_t mrs_fpcr(unsigned rt) {
    return 0xd53b'4400U | rt;
}

[[nodiscard]] constexpr std::uint32_t mrs_fpsr(unsigned rt) {
    return 0xd53b'4420U | rt;
}

[[nodiscard]] std::uint64_t q_pattern(unsigned index) {
    return 0x0123'4567'89ab'cdefULL * (index + 1U) + index;
}

/* Runs the unit and returns to the caller with the callee-saved low halves of
 * v8-v15 as the caller had them: a unit that seeds the vector registers
 * overwrites them, and the compiler saves what an asm statement clobbers. */
[[gnu::noinline]] Outcome run_keeping_d8_to_d15(Fixture& fixture, const void* code, CpuState& cpu) {
    const auto outcome = fixture.run(code, cpu);
    asm volatile("" ::: "v8", "v9", "v10", "v11", "v12", "v13", "v14", "v15");
    return outcome;
}

/* A unit that holds the guest's vectors in q0-q31 has set the caller's
 * v8-v15 to the guest's and its own, and every kind of exit gives the caller
 * its d8-d15 back and the guest's vector file back to CpuState. */
void a_unit_holding_the_guest_vectors_returns_the_callers_d8_to_d15() {
    for (const auto kind : {ExitKind::end, ExitKind::system_call}) {
        Fixture fixture;
        fixture.context.flags = UML_V2_FLAG_VECTORS;
        UnitBuilder unit{unit_pc, 1};
        /* The unit writes its own pattern over v8-v15. */
        for (unsigned index = 8; index < 16; ++index) {
            unit.load_constant(v2::scratch0, q_pattern(index));
            unit.emit(dup_2d(index, v2::scratch0));
        }
        if (kind == ExitKind::end)
            unit.exit(kind, 0, unit_pc + 4);
        else
            unit.exit(kind, 0);
        const auto* code = fixture.install(unit);

        CpuState cpu = distinct_state();
        for (unsigned index = 0; index < 32; ++index) {
            const std::uint64_t half = 0xa5a5'0000'0000'0000ULL | index;
            std::memcpy(cpu.vectors[index].bytes.data(), &half, sizeof(half));
            std::memcpy(cpu.vectors[index].bytes.data() + 8, &half, sizeof(half));
        }
        constexpr std::array<std::uint64_t, 8> sentinels{0x5eed'0008'0000'0008ULL,
            0x5eed'0009'0000'0009ULL, 0x5eed'000a'0000'000aULL, 0x5eed'000b'0000'000bULL,
            0x5eed'000c'0000'000cULL, 0x5eed'000d'0000'000dULL, 0x5eed'000e'0000'000eULL,
            0x5eed'000f'0000'000fULL};
        std::array<std::uint64_t, 8> seen{};
        const auto outcome = unpack(
            uml_v2_test_enter_between_d8_to_d15(&cpu, fixture.tlb.get(), code, v2::dispatch_budget,
                v2::dispatch_budget, &fixture.context, sentinels.data(), seen.data()));
        require(outcome.event == (kind == ExitKind::end ? Event::continued : Event::system_call));
        /* The caller's d8-d15 are back, each one's own. */
        for (unsigned index = 0; index < 8; ++index)
            require(seen[index] == sentinels[index]);
        /* The guest's file went back to CpuState with the unit's pattern in
		 * v8-v15 and the guest's own in the others. */
        for (unsigned index = 0; index < 32; ++index) {
            std::uint64_t low = 0;
            std::memcpy(&low, cpu.vectors[index].bytes.data(), sizeof(low));
            require(low ==
                (index >= 8 && index < 16 ? q_pattern(index) : (0xa5a5'0000'0000'0000ULL | index)));
        }
    }
}

/* The environment pairs of the bridge rows: the guest's (FZ, and the
 * cumulative flags with QC), the host's that CpuState keeps for it, and what
 * the clobbering refill writes over whatever it finds. */
constexpr std::uint64_t bridge_guest_fpcr = 0x0100'0000U;
constexpr std::uint64_t bridge_guest_fpsr = 0x0800'0013U;
constexpr std::uint64_t bridge_host_fpcr = 0x00c0'0000U;
constexpr std::uint64_t clobbered_fpcr = 0x0300'0000U;
constexpr std::uint64_t clobbered_fpsr_bits = 0x9fU;

/* How a run of the bridge is set up. */
struct BridgeCase final {
    /* The dispatch's flags (UML_V2_FLAG_*). */
    std::uint64_t flags{};
    /* Whether the guest's FP environment is live in the host's registers
	 * (CpuState::gadget_fp_active), whatever the flags say. */
    bool active{};
    /* The FPSR of the host pair CpuState keeps for an active environment. */
    std::uint64_t host_fpsr{0x10};
    /* The guest's FPSR while it is active. */
    std::uint64_t guest_fpsr{bridge_guest_fpsr};
    decltype(v2::ContextEntries::refill) refill{&clobbering_refill};
    /* Null leaves the context's own terminal function. */
    decltype(v2::ContextEntries::terminal) terminal{};
};

/* What a run of the bridge left. */
struct BridgeRun final {
    Outcome outcome{};
    CpuState before{};
    CpuState cpu{};
    /* q0-q31 as the unit saw them after the refill (words 0-63), then its
	 * FPCR, its FPSR and the x16 and x17 the refill left. */
    std::array<std::uint64_t, 68> dump{};
    /* The host's FPCR and FPSR once the unit left, before the process's own
	 * are back. */
    std::uint64_t hardware_fpcr{};
    std::uint64_t hardware_fpsr{};
};

/* Runs the unit with `fpcr` and `fpsr` in the host's registers and returns
 * the pair the unit left there. The process's own pair is back afterwards. */
[[gnu::noinline]] Outcome run_under_environment(Fixture& fixture, const void* code, CpuState& cpu,
    std::uint64_t fpcr, std::uint64_t fpsr, std::uint64_t& final_fpcr, std::uint64_t& final_fpsr) {
    std::uint64_t saved_fpcr = 0;
    std::uint64_t saved_fpsr = 0;
    asm volatile("mrs %0, fpcr" : "=r"(saved_fpcr));
    asm volatile("mrs %0, fpsr" : "=r"(saved_fpsr));
    asm volatile("msr fpcr, %0" ::"r"(fpcr));
    asm volatile("msr fpsr, %0" ::"r"(fpsr));
    const auto outcome = run_keeping_d8_to_d15(fixture, code, cpu);
    asm volatile("mrs %0, fpcr" : "=r"(final_fpcr));
    asm volatile("mrs %0, fpsr" : "=r"(final_fpsr));
    asm volatile("msr fpcr, %0" ::"r"(saved_fpcr));
    asm volatile("msr fpsr, %0" ::"r"(saved_fpsr));
    return outcome;
}

alignas(4096) std::array<std::uint64_t, 512> bridge_host_page{};
alignas(16) std::array<std::uint64_t, 68> bridge_dump{};

/* The unit: instruction 0 fills the vector file, instruction 1 is a load
 * that misses, and what follows it dumps what the refill left to the unit. */
[[nodiscard]] BridgeRun run_bridge_case(const BridgeCase& setup) {
    Fixture fixture;
    bridge_host_page = {};
    bridge_host_page[1] = 0x0f0f'1e1e'2d2d'3c3cULL;
    bridge_dump = {};
    refill_host_page = reinterpret_cast<std::uintptr_t>(bridge_host_page.data());
    refill_seen = {};
    fixture.context.entries.refill = setup.refill;
    if (setup.terminal != nullptr)
        fixture.context.entries.terminal = setup.terminal;
    fixture.context.flags = setup.flags;

    UnitBuilder unit{unit_pc, 2};
    for (unsigned index = 0; index < 32; ++index) {
        unit.load_constant(v2::scratch0, q_pattern(index));
        unit.emit(dup_2d(index, v2::scratch0));
    }
    lower_access(unit, 0xf940'0020U, 1);
    for (unsigned pair = 0; pair < 16; ++pair)
        unit.emit(stp_q(2 * pair, 2 * pair + 1, 2, 32 * pair));
    /* x16 and x17 as the refill left them to the unit, before the reads of
	 * the FP environment reuse them. */
    unit.emit(0xf900'0000U | (66U << 10U) | (2U << 5U) | 16U);
    unit.emit(0xf900'0000U | (67U << 10U) | (2U << 5U) | 17U);
    unit.emit(mrs_fpcr(16));
    unit.emit(mrs_fpsr(17));
    unit.emit(0xf900'0000U | (64U << 10U) | (2U << 5U) | 16U);
    unit.emit(0xf900'0000U | (65U << 10U) | (2U << 5U) | 17U);
    unit.exit(ExitKind::end, 1, unit_pc + 8);
    const auto* code = fixture.install(unit);
    record_sites(fixture.context, unit, code);

    BridgeRun run;
    run.cpu = distinct_state();
    run.cpu.registers[1] = 0x6000'0000'0000ULL + 8;
    run.cpu.registers[2] = reinterpret_cast<std::uintptr_t>(bridge_dump.data());
    run.cpu.nzcv = 0x6000'0000U;
    run.cpu.sp = 0x7fff'0000'1230ULL;
    run.before = run.cpu;
    std::uint64_t fpcr = bridge_host_fpcr;
    std::uint64_t fpsr = setup.host_fpsr;
    if (setup.active) {
        run.cpu.gadget_fp_active = true;
        run.cpu.gadget_host_fpcr = bridge_host_fpcr;
        run.cpu.gadget_host_fpsr = setup.host_fpsr;
        fpcr = bridge_guest_fpcr;
        fpsr = setup.guest_fpsr;
    }
    run.outcome = run_under_environment(
        fixture, code, run.cpu, fpcr, fpsr, run.hardware_fpcr, run.hardware_fpsr);
    run.dump = bridge_dump;
    return run;
}

/* What every run of the bridge keeps, whatever the unit holds: the unit's
 * registers and flags, and the access's result. */
void require_bridge_kept_the_guest_registers(const BridgeRun& run) {
    require(run.outcome.event == Event::continued);
    /* Both instructions retired, the access through the refill. */
    require(run.outcome.retired == 2);
    require(refill_seen.calls == 1);
    require(refill_seen.address == run.before.registers[1]);
    require(refill_seen.guest_sp == run.before.sp);
    require(run.cpu.registers[0] == bridge_host_page[1]);
    for (unsigned index = 3; index < 16; ++index)
        require(run.cpu.registers[index] == run.before.registers[index]);
    /* The refill clobbered x16 and x17: the unit has its own back. */
    require(run.dump[66] == run.before.registers[16]);
    require(run.dump[67] == run.before.registers[17]);
    require(run.cpu.registers[30] == run.before.registers[30]);
    require(run.cpu.nzcv == run.before.nzcv);
}

/* The refill may use every caller-saved register, every vector register and
 * the flags and the FP environment, and the unit goes on with its own: the
 * vector file when its dispatch says it holds it, and the guest's FP pair
 * when that is live in the host's registers (whether the dispatch's flags
 * ask for the environment or not). */
void the_bridge_keeps_what_the_refill_may_not_change() {
    for (const bool active : {false, true}) {
        for (const std::uint64_t flags : {std::uint64_t{UML_V2_FLAG_VECTORS},
                 std::uint64_t{UML_V2_FLAG_VECTORS | UML_V2_FLAG_NATIVE_FP}}) {
            const auto run = run_bridge_case({.flags = flags, .active = active});
            require_bridge_kept_the_guest_registers(run);
            /* All 32 registers in full survive. */
            for (unsigned index = 0; index < 32; ++index)
                require(run.dump[2 * index] == q_pattern(index) &&
                    run.dump[2 * index + 1] == q_pattern(index));
            if (active) {
                /* The refill saw the host pair, and the unit has the
				 * guest's own back. */
                require(refill_seen.fpcr == bridge_host_fpcr);
                require(refill_seen.fpsr == 0x10U);
                require(run.dump[64] == bridge_guest_fpcr);
                require(run.dump[65] == bridge_guest_fpsr);
                require(run.cpu.registers[17] == bridge_guest_fpsr);
                require(run.cpu.gadget_fp_active);
                require(run.hardware_fpcr == bridge_guest_fpcr);
                require(run.hardware_fpsr == bridge_guest_fpsr);
            } else {
                /* Nothing of the guest's is in the host's registers:
				 * the refill saw the pair the host had, and the bridge
				 * puts no pair back, so what it left is the unit's
				 * (the switches are serializing, and the bridge makes
				 * none that no guest state asks for). */
                require(refill_seen.fpcr == bridge_host_fpcr);
                require(refill_seen.fpsr == 0x10U);
                require(run.dump[64] == clobbered_fpcr);
                require((run.dump[65] & clobbered_fpsr_bits) == clobbered_fpsr_bits);
                require(!run.cpu.gadget_fp_active);
            }
        }
    }
}

/* A unit whose dispatch holds no vectors has none in q0-q31 (the guest's are
 * in CpuState), so the bridge spills and reloads none: what the refill did
 * to the caller-saved vector registers stays. The guest's FP environment may
 * still be live then (an AOT step, a legacy block or a dispatch that needed
 * none left it), and is the bridge's to protect all the same. */
void the_bridge_spills_the_vectors_only_for_a_unit_that_holds_them() {
    for (const bool active : {false, true}) {
        const auto run = run_bridge_case({.flags = 0, .active = active});
        require_bridge_kept_the_guest_registers(run);
        /* The clobbered registers that no calling convention preserves
		 * were not restored (v8-v15's low halves are the callee's to
		 * keep, and the refill's compiler does). */
        for (unsigned index = 0; index < 32; ++index) {
            if (index >= 8 && index < 16)
                continue;
            require(run.dump[2 * index] == ~std::uint64_t{0} &&
                run.dump[2 * index + 1] == ~std::uint64_t{0});
        }
        require(refill_seen.fpcr == bridge_host_fpcr);
        require(refill_seen.fpsr == 0x10U);
        if (active) {
            require(run.dump[64] == bridge_guest_fpcr);
            require(run.dump[65] == bridge_guest_fpsr);
            require(run.cpu.gadget_fp_active);
        } else {
            require(run.dump[64] == clobbered_fpcr);
            require(!run.cpu.gadget_fp_active);
        }
    }
}

/* A refill that names the number it was handed and has the unit take the
 * terminal exit of a site that no record numbers. */
v2::RefillResult numbering_refill(v2::RuntimeContext*, uml::memory::Tlb*, std::uint64_t stub,
    std::uint64_t address, std::uint64_t guest_sp, std::byte*, std::byte*, std::int64_t) noexcept {
    static const v2::MemSite fatal{.helper = v2::Helper::fatal};
    ++refill_seen.calls;
    refill_seen.stub = stub;
    refill_seen.address = address;
    refill_seen.guest_sp = guest_sp;
    return {0, reinterpret_cast<std::uint64_t>(&fatal)};
}

/* A unit is numbered from the base it is installed with: each stub carries the
 * index of its site in the order of the unit's sites, a stub that was not
 * numbered carries the number no record has, and placing the unit again
 * numbers it from the new base. */
void install_numbers_the_stubs_from_the_base_it_is_given() {
    Fixture fixture;
    UnitBuilder unit{unit_pc, 3};
    lower_access(unit, 0xf9400025, 0);  // ldr x5, [x1]
    lower_access(unit, 0xf9000023, 1);  // str x3, [x1]
    lower_access(unit, 0xf9400426, 2);  // ldr x6, [x1, #8]
    unit.exit(ExitKind::end, 2);
    unit.finish();
    require(unit.ok() && unit.sites().size() == 3);
    for (std::size_t site = 0; site < 3; ++site)
        require(stub_number(unit, site) == v2::unnumbered_site);
    for (const std::uint32_t base : {7U, 0U, 100000U}) {
        const auto installed = v2::install(fixture.arena, unit, base);
        require(installed.status == v2::InstallStatus::installed);
        for (std::size_t site = 0; site < 3; ++site)
            require(stub_number(unit, site) == base + site);
        /* The installed code carries the number, not the builder's words
		 * alone: the first access misses, and the refill is handed the
		 * first stub's number, whose upper half is in its own word. */
        fixture.context.entries.refill = &numbering_refill;
        refill_seen = {};
        CpuState cpu = distinct_state();
        cpu.registers[1] = 0x6000'0000'1000ULL;
        cpu.pc = unit_pc;
        require(fixture.run(installed.code, cpu).event == Event::fatal);
        require(refill_seen.calls == 1 && refill_seen.stub == base);
    }
    /* Numbers that would reach the placeholder are refused with the arena
	 * as it was. */
    const auto before = fixture.arena.placement(16);
    const auto refused = v2::install(fixture.arena, unit, v2::unnumbered_site - 2U);
    require(refused.status == v2::InstallStatus::out_of_reach);
    require(fixture.arena.placement(16).code == before.code);
    require(v2::install(fixture.arena, unit, v2::unnumbered_site - 3U).status ==
        v2::InstallStatus::installed);
}

/* A stub whose number no record has takes the fatal exit: it never resumes at
 * another unit's label, whether the table holds fewer records than the number
 * (a unit numbered from a table that was not the one it was registered in) or
 * the stub was never numbered.  The displaced read is no way around it: the
 * stubs run with one that covers their address, beside a record that the
 * cleared table left past its end. */
void a_stub_that_no_record_numbers_takes_the_fatal_exit() {
    Fixture fixture;
    const auto cold_unit = [&](std::uint32_t word) {
        UnitBuilder unit{unit_pc, 2};
        lower_access(unit, word, 0);
        unit.exit(ExitKind::end, 1);
        return unit;
    };
    /* Two sites that a miss would resume. */
    auto first = cold_unit(0xf9400025);  // ldr x5, [x1]
    auto second = cold_unit(0xf9400026); // ldr x6, [x1]
    const auto* first_code = fixture.install(first);
    record_sites(fixture.context, first, first_code);
    const auto* second_code = fixture.install(second);
    record_sites(fixture.context, second, second_code);
    require(fixture.context.sites.size() == 2);
    require(fixture.context.sites.find(0) != nullptr && fixture.context.sites.find(1) != nullptr);
    require(fixture.context.sites.find(2) == nullptr &&
        fixture.context.sites.find(v2::unnumbered_site) == nullptr);
    /* A unit numbered past the table, and one that was never numbered. */
    auto past = cold_unit(0xf9400027);   // ldr x7, [x1]
    const auto* past_code = fixture.install(past);
    auto unnumbered = cold_unit(0xf9400028);  // ldr x8, [x1]
    unnumbered.finish();
    require(unnumbered.ok());
    const auto raw = v2::install(fixture.arena, unnumbered.words(), unnumbered.fixups());
    require(raw.status == v2::InstallStatus::installed);
    require(stub_number(unnumbered, 0) == v2::unnumbered_site);
    /* The second site's record stays in memory, past the table's end. */
    fixture.context.sites.clear();
    record_sites(fixture.context, first, first_code);
    require(fixture.context.sites.find(1) == nullptr);
    static constexpr std::array<std::byte, 4096> displaced{};
    constexpr std::uint64_t address = 0x6000'0000'1000ULL;
    fixture.tlb->victim_page = address >> DARWIN_UML_GUEST_PAGE_SHIFT;
    fixture.tlb->victim_delta = reinterpret_cast<std::uintptr_t>(displaced.data()) - address;
    for (const void* code : {second_code, past_code, raw.code}) {
        CpuState cpu = distinct_state();
        cpu.registers[1] = address;
        cpu.pc = unit_pc;
        const auto outcome = fixture.run(code, cpu);
        require(outcome.event == Event::fatal);
    }
}

/* A site table holds at most its capacity: what would take it beyond is
 * refused with nothing added, and clearing it makes the room again. */
void a_site_table_refuses_what_would_pass_its_capacity() {
    v2::SiteTable table{4};
    require(table.capacity() == 4);
    require(table.reserve_more(3));
    for (std::uint64_t index = 0; index < 3; ++index) {
        v2::MemSite site;
        site.pc = 0x1000 + 16 * index;
        table.add(site);
    }
    require(table.size() == 3);
    require(!table.reserve_more(2));
    require(table.size() == 3);
    require(table.reserve_more(1));
    table.clear();
    require(table.size() == 0);
    require(table.reserve_more(4));
    require(!table.reserve_more(5));
    /* An arena's capacity is one record to 64 bytes, and a unit's worth at
	 * the least. */
    require(v2::site_capacity(16 * 1024) == 256);
    require(v2::site_capacity(1024) == v2::UnitBuilder::maximum_sites);
}

/* A member that called the shared probe is found by the word its call
 * returned to: the record whose label is the word after it, among records
 * with no label, and no record for any other word. */
void a_site_table_finds_the_member_that_returned_to_a_word() {
    constexpr std::array<std::uint32_t, 10> labels{0, 0, 0x100, 0, 0, 0x140, 0x144, 0, 0, 0x1000};
    v2::SiteTable empty{4};
    require(empty.find_return(0x7c) == nullptr && empty.find_return(0) == nullptr);
    for (std::size_t count = 1; count <= labels.size(); ++count) {
        v2::SiteTable table{16};
        require(table.reserve_more(count));
        for (std::size_t index = 0; index < count; ++index) {
            v2::MemSite site;
            site.pc = 0x4000 + 4 * index;
            site.resume = labels[index];
            table.add(site);
        }
        for (std::uint64_t offset = 0; offset <= 0x1010; offset += 4) {
            const auto* found = table.find_return(offset);
            const auto wanted = std::find(labels.begin(), labels.begin() + count, offset + 4);
            if (wanted == labels.begin() + count) {
                require(found == nullptr);
            } else {
                require(found != nullptr);
                require(found->resume == offset + 4);
                require(
                    found->pc == 0x4000 + 4 * static_cast<std::uint64_t>(wanted - labels.begin()));
            }
        }
        require(table.find_return(0xffff'ffff'ffff'fffcULL) == nullptr);
    }
    /* A table of records that have no label has no member. */
    v2::SiteTable unlabelled{8};
    require(unlabelled.reserve_more(5));
    for (std::size_t index = 0; index < 5; ++index)
        unlabelled.add(v2::MemSite{});
    for (std::uint64_t offset = 0; offset < 64; offset += 4)
        require(unlabelled.find_return(offset) == nullptr);
}

/* What the slow path hands the refill names a record by its form: a stub's
 * number, the one-instruction unit's, the address of a MOPS record with the
 * marker bit, or a straddle member's call, the offset of its return with the
 * call bit. A call from below the table's base has an offset that wraps into
 * the marker's bit as well as carrying its own, and no record has both: it
 * names none, and the address the marker bit would give is never used. */
void a_stub_operand_with_the_call_and_marker_bits_both_names_no_record() {
    constexpr auto marker = std::uint64_t{1} << UML_V2_MOPS_SITE_BIT;
    constexpr auto call = std::uint64_t{1} << UML_V2_CALL_SITE_BIT;
    v2::RuntimeContext context;
    context.sites.set_base(reinterpret_cast<const void*>(std::uintptr_t{0x10000}));
    require(context.sites.reserve_more(3));
    for (const std::uint32_t label : {0U, 0x104U, 0x204U}) {
        v2::MemSite site;
        site.pc = 0x4000 + label;
        site.resume = label;
        context.sites.add(site);
    }
    context.single_site.pc = 0x9000;
    v2::MemSite marked;
    marked.pc = 0x7000;
    /* A number of the table, the unit of one instruction's, a MOPS record. */
    require(v2::refill_site(context, 0) == context.sites.find(0));
    require(v2::refill_site(context, 2)->pc == 0x4000 + 0x204);
    require(v2::refill_site(context, v2::single_site_number) == &context.single_site);
    require(v2::refill_site(context, reinterpret_cast<std::uint64_t>(&marked) | marker) == &marked);
    /* A member's call: the record whose label is the word after its return. */
    require(v2::refill_site(context, call | 0x100)->pc == 0x4000 + 0x104);
    require(v2::refill_site(context, call | 0x200)->pc == 0x4000 + 0x204);
    require(v2::refill_site(context, call | 0x1fc) == nullptr);
    /* The return of a call below the base, as the slow path forms it: the
     * difference wraps, and the call's bit is set over the marker's. */
    const auto wrapped = [&](std::uint64_t returned) {
        const auto base = reinterpret_cast<std::uint64_t>(context.sites.base());
        return (returned - base) | call;
    };
    require((wrapped(0x8000) & marker) != 0 && (wrapped(0x8000) & call) != 0);
    require(v2::refill_site(context, wrapped(0x8000)) == nullptr);
    require(v2::refill_site(context, wrapped(0xfffc)) == nullptr);
    /* Neither the offset of a record nor a marked record's address reads. */
    require(v2::refill_site(context, marker | call | 0x100) == nullptr);
    require(v2::refill_site(context, marker | call | reinterpret_cast<std::uint64_t>(&marked)) ==
        nullptr);
    require(v2::refill_site(context, marker | call) == nullptr);
}

/* The search by a return word is the same over a table that spans many
 * buckets of its index: labels on both sides of each 4 KiB boundary, gaps of
 * several empty buckets, records with no label, a label past the last bucket,
 * a table cleared and filled again, and a table whose labels were added out of
 * order, which is searched whole. */
void the_search_by_a_return_word_agrees_with_a_scan_in_every_shape_of_table() {
    constexpr std::size_t capacity = 16384;
    const auto agrees = [](const v2::SiteTable& table, const std::vector<std::uint32_t>& labels) {
        std::vector<std::uint64_t> probes;
        for (const auto label : labels) {
            if (label == 0)
                continue;
            for (const std::int64_t around : {-8, -4, 0, 4, 8})
                probes.push_back(
                    static_cast<std::uint64_t>(static_cast<std::int64_t>(label) - 4 + around));
        }
        for (std::uint64_t offset = 0; offset < (24U << 14); offset += 0x1ffc)
            probes.push_back(offset);
        probes.push_back(~std::uint64_t{0} - 3);
        for (const auto offset : probes) {
            const auto* found = table.find_return(offset);
            const auto wanted = std::find(labels.begin(), labels.end(), offset + 4);
            if (offset + 4 == 0 || wanted == labels.end()) {
                if (found != nullptr)
                    return false;
            } else if (found == nullptr || found->resume != offset + 4 ||
                found->pc != 0x4000 + static_cast<std::uint64_t>(wanted - labels.begin())) {
                return false;
            }
        }
        return true;
    };
    const auto fill = [](v2::SiteTable& table, const std::vector<std::uint32_t>& labels) {
        require(table.reserve_more(labels.size()));
        for (std::size_t index = 0; index < labels.size(); ++index) {
            v2::MemSite site;
            site.pc = 0x4000 + index;
            site.resume = labels[index];
            table.add(site);
        }
    };
    /* Ascending labels: dense in some buckets, none in others, a pair that
     * straddles a boundary, and some past the last bucket (257 for 16384). */
    std::vector<std::uint32_t> labels;
    std::uint32_t at = 0x20;
    for (std::size_t index = 0; index < 3000; ++index) {
        at += 4 + 4 * static_cast<std::uint32_t>((index * 7919) % 60);
        if (index % 400 == 399)
            at += 3U << 12;
        labels.push_back(index % 37 == 5 ? 0U : at);
    }
    labels.push_back(0x3fffU & ~3U);
    labels.back() = std::max(labels.back(), *std::max_element(labels.begin(), labels.end()) + 4);
    for (const std::uint32_t label : {0x1004'0000U, 0x1004'0004U})
        labels.push_back(label);
    v2::SiteTable table{capacity};
    fill(table, labels);
    require(agrees(table, labels));
    /* Boundary words of every bucket in range. */
    std::vector<std::uint32_t> edges;
    for (std::uint32_t bucket = 1; bucket < 40; ++bucket)
        for (const std::uint32_t edge : {(bucket << 12) - 4, bucket << 12, (bucket << 12) + 4})
            edges.push_back(edge);
    std::sort(edges.begin(), edges.end());
    v2::SiteTable edge_table{capacity};
    fill(edge_table, edges);
    require(agrees(edge_table, edges));
    /* The same table after a clear holds nothing and takes the next records. */
    table.clear();
    require(table.find_return(labels[40] - 4) == nullptr);
    std::vector<std::uint32_t> again(labels.begin() + 100, labels.begin() + 600);
    fill(table, again);
    require(agrees(table, again));
    require(table.find_return(labels[40] - 4) == nullptr);
    /* Labels out of order: every one is found. */
    std::vector<std::uint32_t> shuffled(labels.begin(), labels.begin() + 500);
    std::reverse(shuffled.begin() + 100, shuffled.begin() + 300);
    v2::SiteTable unordered{capacity};
    fill(unordered, shuffled);
    require(agrees(unordered, shuffled));
    /* Order is the table's again once it is cleared. */
    unordered.clear();
    fill(unordered, again);
    require(agrees(unordered, again));
}

/* The thunk reads a site's helper and flags as one halfword, which is zero
 * for a plain read whatever the memory the record was made in held. */
void a_plain_sites_kind_has_no_padding() {
    alignas(v2::MemSite) std::array<std::byte, sizeof(v2::MemSite)> storage;
    storage.fill(std::byte{0xff});
    const auto* site = ::new (storage.data()) v2::MemSite;
    std::uint16_t kind = 0xffff;
    std::memcpy(&kind, storage.data() + UML_V2_SITE_KIND, sizeof(kind));
    require(site->helper == v2::Helper::memory && kind == 0);
}

/* A hit never calls the refill; a miss calls it once and the unit goes on at
 * its label with the host's address. */
void a_hit_skips_the_refill_and_a_miss_calls_it_once() {
    Fixture fixture;
    alignas(4096) static std::array<std::uint64_t, 512> host_page{};
    host_page = {};
    host_page[3] = 0x1234'5678'9abc'def0ULL;
    refill_host_page = reinterpret_cast<std::uintptr_t>(host_page.data());
    refill_seen = {};
    fixture.context.entries.refill = &plain_refill;
    UnitBuilder unit{unit_pc, 3};
    /* ldr x0, [x1, #24]; str x2, [x1, #32]; ldr x3, [x1, #24] */
    lower_access(unit, 0xf940'0c20U, 0);
    lower_access(unit, 0xf900'1022U, 1);
    lower_access(unit, 0xf940'0c23U, 2);
    unit.exit(ExitKind::end, 2, unit_pc + 12);
    const auto* code = fixture.install(unit);
    record_sites(fixture.context, unit, code);

    constexpr std::uint64_t guest_page = 0x6000'0000'1000ULL;
    CpuState cpu = distinct_state();
    cpu.registers[1] = guest_page;
    cpu.registers[2] = 0xfeed'f00dULL;
    /* The first read misses (the TLB is empty), and the unit goes on. */
    auto outcome = fixture.run(code, cpu);
    require(outcome.event == Event::continued && outcome.retired == 3);
    require(refill_seen.calls == 1 + 1 + 1);
    /* Fill the entry the way a translation does, for reads and writes. */
    auto& entry = fixture.tlb->entries[(guest_page >> 12) & (uml::memory::tlb_entry_count - 1)];
    entry.read_page = guest_page >> 12;
    entry.read_data_minus_address = refill_host_page - guest_page;
    entry.write_page = guest_page >> 12;
    entry.write_data_minus_address = refill_host_page - guest_page;
    refill_seen = {};
    cpu = distinct_state();
    cpu.registers[1] = guest_page;
    cpu.registers[2] = 0xfeed'f00dULL;
    outcome = fixture.run(code, cpu);
    require(outcome.event == Event::continued && outcome.retired == 3);
    require(refill_seen.calls == 0);
    require(cpu.registers[0] == host_page[3] && cpu.registers[3] == host_page[3]);
    require(host_page[4] == 0xfeed'f00dULL);
    /* An entry that keys another page is a miss. */
    entry.read_page = (guest_page >> 12) + 1;
    entry.write_page = (guest_page >> 12) + 1;
    cpu = distinct_state();
    cpu.registers[1] = guest_page;
    outcome = fixture.run(code, cpu);
    require(outcome.event == Event::continued && outcome.retired == 3);
    require(refill_seen.calls == 3);
}

struct TerminalSeen final {
    unsigned calls{};
    std::uint64_t pc{};
    std::uint32_t instruction{};
    std::uint32_t refund{};
    v2::Helper helper{};
    bool write{};
    std::uint8_t span{};
    std::uint64_t sp{};
};

TerminalSeen terminal_seen;
Event terminal_event = Event::memory_fault;
std::size_t terminal_retired = 0;

v2::RefillResult refusing_refill(v2::RuntimeContext* context, uml::memory::Tlb*, std::uint64_t stub,
    std::uint64_t, std::uint64_t, std::byte*, std::byte*, std::int64_t) noexcept {
    return {0, reinterpret_cast<std::uint64_t>(context->sites.find(stub))};
}

std::uint64_t recording_terminal(CpuState* cpu, uml::memory::Tlb*, const v2::MemSite* site,
    v2::RuntimeContext*, v2::MopsAdmission) noexcept {
    ++terminal_seen.calls;
    terminal_seen.pc = cpu->pc;
    terminal_seen.instruction = site->instruction;
    terminal_seen.refund = site->refund;
    terminal_seen.helper = site->helper;
    terminal_seen.write = site->write;
    terminal_seen.span = site->span;
    terminal_seen.sp = cpu->sp;
    /* A helper that completed its instruction moves the PC on. */
    if (terminal_event == Event::continued)
        cpu->pc += 4;
    return arm64::pack_jit_result(terminal_event, terminal_retired);
}

/* The terminal exit stores the state with the instruction's PC and runs the
 * helper; the unit's instructions before it retired, the helper's own count
 * is added, and nothing after it runs. */
void the_terminal_exit_reports_the_instruction_and_its_count() {
    struct Row final {
        Event event;
        std::size_t helper_retired;
    };
    for (const auto row :
        {Row{Event::memory_fault, 0}, Row{Event::continued, 1}, Row{Event::system_call, 1}}) {
        for (const std::uint32_t index : {0U, 2U, 4U}) {
            Fixture fixture;
            fixture.context.entries.refill = &refusing_refill;
            fixture.context.entries.terminal = &recording_terminal;
            terminal_seen = {};
            terminal_event = row.event;
            terminal_retired = row.helper_retired;
            constexpr std::uint32_t length = 5;
            UnitBuilder unit{unit_pc, length};
            for (std::uint32_t before = 0; before < index; ++before)
                unit.emit(add_x0_one);
            /* stp x2, x3, [x1] */
            lower_access(unit, 0xa900'0c22U, index);
            for (std::uint32_t after = index + 1; after < length; ++after)
                unit.emit(add_x0_one);
            unit.exit(ExitKind::end, length - 1, unit_pc + 4U * length);
            const auto* code = fixture.install(unit);
            record_sites(fixture.context, unit, code);
            CpuState cpu = distinct_state();
            cpu.registers[0] = 0;
            const auto outcome = fixture.run(code, cpu);
            require(terminal_seen.calls == 1);
            require(outcome.event == row.event);
            require(outcome.retired == index + row.helper_retired);
            require(terminal_seen.pc == unit_pc + 4U * index);
            require(terminal_seen.instruction == 0xa900'0c22U);
            require(terminal_seen.refund == length - index);
            require(terminal_seen.helper == v2::Helper::pair);
            require(terminal_seen.write && terminal_seen.span == 16);
            require(terminal_seen.sp == cpu.sp);
            /* The adds before the instruction ran, those after did not. */
            require(cpu.registers[0] == index);
            require(cpu.pc == unit_pc + 4U * index + (row.event == Event::continued ? 4U : 0U));
        }
    }
}

/* The records of a table are for the whole arena, whatever its slabs: a unit
 * in the first slab, with a unit in a later one placed after it, still resumes
 * where its own stub's record says after a refill, and leaves with its own
 * instruction, pc and refund through the terminal exit. */
void a_site_of_the_first_slab_works_after_a_later_slab_is_filled() {
    constexpr std::size_t slab = 16 * 1024;
    alignas(4096) static std::array<std::uint64_t, 512> host_page{};
    for (const bool terminal : {false, true}) {
        Fixture fixture{4 * slab, slab};
        host_page = {};
        host_page[3] = 0x1234'5678'9abc'def0ULL;
        refill_host_page = reinterpret_cast<std::uintptr_t>(host_page.data());
        refill_seen = {};
        terminal_seen = {};
        terminal_event = Event::memory_fault;
        terminal_retired = 0;
        fixture.context.entries.refill = terminal ? &refusing_refill : &plain_refill;
        fixture.context.entries.terminal = &recording_terminal;
        /* The adds before the load; ldr x0, [x1, #24]; add; add. The units
		 * differ in the adds before the load, so that a unit that resumed at
		 * the other's resume offset would not run as its own. */
        const auto make = [&](std::uint64_t pc, unsigned leading) {
            UnitBuilder unit{pc, 3 + leading};
            for (unsigned index = 0; index < leading; ++index)
                unit.emit(add_x0_one);
            lower_access(unit, 0xf940'0c20U, leading);
            unit.emit(add_x0_one);
            unit.emit(add_x0_one);
            unit.exit(ExitKind::end, 2 + leading, pc + 12 + 4 * leading);
            return unit;
        };
        auto first = make(unit_pc, 1);
        const auto* first_code = fixture.install(first);
        record_sites(fixture.context, first, first_code);
        const auto first_thunk = fixture.arena.placement(16).thunk;
        /* Units with no access fill the first slab, to where the second
		 * unit does not fit in it. */
        auto probe = make(unit_pc + 0x1000, 3);
        probe.finish();
        require(probe.ok());
        const auto second_bytes = probe.words().size_bytes();
        for (;;) {
            const auto place = fixture.arena.placement(second_bytes);
            require(static_cast<bool>(place));
            if (place.thunk != first_thunk)
                break;
            UnitBuilder filler{unit_pc, 8};
            for (unsigned index = 0; index < 7; ++index)
                filler.emit(add_x0_one);
            filler.exit(ExitKind::system_call, 7);
            filler.finish();
            require(filler.ok());
            const auto installed = v2::install(
                fixture.arena, filler, static_cast<std::uint32_t>(fixture.context.sites.size()));
            require(installed.status == v2::InstallStatus::installed);
        }
        auto second = make(unit_pc + 0x1000, 3);
        const auto* second_code = fixture.install(second);
        record_sites(fixture.context, second, second_code);
        require(fixture.arena.placement(16).thunk != first_thunk);
        const auto offset = reinterpret_cast<std::uintptr_t>(second_code) -
            reinterpret_cast<std::uintptr_t>(fixture.arena.base());
        require(offset >= slab);
        struct Unit final {
            const void* code;
            std::uint64_t pc;
            std::uint64_t stub;
            unsigned leading;
        };
        for (const auto& unit :
            {Unit{first_code, unit_pc, 0, 1}, Unit{second_code, unit_pc + 0x1000, 1, 3}}) {
            refill_seen = {};
            terminal_seen = {};
            CpuState cpu = distinct_state();
            cpu.registers[0] = 0;
            cpu.registers[1] = 0x6000'0000'1000ULL;
            const auto outcome = fixture.run(unit.code, cpu);
            require(refill_seen.calls == 1 || terminal);
            if (!terminal) {
                require(outcome.event == Event::continued && outcome.retired == 3 + unit.leading);
                require(refill_seen.stub == unit.stub);
                /* The load ran, between the adds: x0 holds the page's word
				 * plus the two adds after it. */
                require(cpu.registers[0] == host_page[3] + 2);
            } else {
                require(terminal_seen.calls == 1);
                require(outcome.event == Event::memory_fault && outcome.retired == unit.leading);
                require(terminal_seen.pc == unit.pc + 4U * unit.leading);
                require(terminal_seen.instruction == 0xf940'0c20U);
                require(terminal_seen.refund == 3);
            }
        }
    }
}

/* A terminal helper that does what the executor's materializer does before
 * the semantic path may look at CpuState: it ends the guest's environment,
 * which commits the status the hardware holds. */
std::uint64_t materializing_terminal(CpuState* cpu, uml::memory::Tlb*, const v2::MemSite*,
    v2::RuntimeContext*, v2::MopsAdmission) noexcept {
    arm64::restore_native_fp_environment(*cpu);
    cpu->access_fp_state();
    return arm64::pack_jit_result(Event::memory_fault, 0);
}

/* The host pair is what the hardware holds once a terminal exit has run, and
 * the guest's FPSR (its cumulative flags and QC among them) is CpuState's,
 * whatever the dispatch's flags were. */
void require_the_environment_ended_with_the_guests_status(
    const BridgeRun& run, const BridgeCase& setup) {
    require(run.hardware_fpcr == bridge_host_fpcr);
    require(run.hardware_fpsr == setup.host_fpsr);
    require(!run.cpu.gadget_fp_active);
    require(run.cpu.fpsr == (setup.guest_fpsr & arm64::fpsr_writable_mask));
}

/* A refill that refuses takes the terminal exit, whose helper runs on
 * CpuState. The guest's pair is in the host's registers while the unit runs,
 * and the helper's materializer samples that register: the bridge has to give
 * it the guest's status (the host's pair is what it must find installed, and
 * the status committed, before the helper starts). With the guest's QC set
 * and the host's FPSR zero, losing the guest's pair loses QC. */
void a_terminal_refill_keeps_the_guests_fpsr_for_the_materializer() {
    for (const std::uint64_t flags : {std::uint64_t{0}, std::uint64_t{UML_V2_FLAG_VECTORS},
             std::uint64_t{UML_V2_FLAG_VECTORS | UML_V2_FLAG_NATIVE_FP}}) {
        for (const std::uint64_t guest_fpsr : {std::uint64_t{0x0800'0000U}, bridge_guest_fpsr}) {
            const BridgeCase setup{.flags = flags,
                .active = true,
                .host_fpsr = 0,
                .guest_fpsr = guest_fpsr,
                .refill = &refusing_refill,
                .terminal = &materializing_terminal};
            const auto run = run_bridge_case(setup);
            require(run.outcome.event == Event::memory_fault);
            require(run.outcome.retired == 1);
            /* The helper ran with CpuState holding the guest's FPSR. */
            require_the_environment_ended_with_the_guests_status(run, setup);
            require((run.cpu.fpsr & 0x0800'0000U) != 0);
        }
    }
}

/* The exits that leave the materializing to a later boundary (a fault, and
 * an atomic left to the dispatcher) end the same way: the guest's status is
 * CpuState's, and the boundary that restores the environment finds nothing
 * live to sample. */
void a_fault_or_deferred_exit_leaves_the_guests_fpsr_to_the_later_boundary() {
    for (const auto helper : {v2::Helper::fault, v2::Helper::exclusive}) {
        for (const std::uint64_t flags :
            {std::uint64_t{0}, std::uint64_t{UML_V2_FLAG_VECTORS | UML_V2_FLAG_NATIVE_FP}}) {
            Fixture fixture;
            fixture.context.flags = flags;
            constexpr std::uint32_t load_word = 0xf940'0020U;
            UnitBuilder unit{unit_pc, 1};
            lower_access(unit, load_word, 0);
            unit.exit(ExitKind::end, 0, unit_pc + 4);
            const auto* code = fixture.install(unit);
            /* The site's record names the helper the executor's
			 * own terminal function runs, with no resume; the stub
			 * carries the number of the record's place. */
            require(fixture.context.sites.reserve_more(1));
            require(stub_number(unit, 0) == fixture.context.sites.size());
            v2::MemSite site;
            site.pc = unit_pc;
            site.refund = 1;
            site.instruction = load_word;
            site.helper = helper;
            site.span = 8;
            fixture.context.sites.add(site);

            CpuState cpu = distinct_state();
            cpu.registers[1] = 0x6000'0000'0000ULL;
            cpu.gadget_fp_active = true;
            cpu.gadget_host_fpcr = bridge_host_fpcr;
            cpu.gadget_host_fpsr = 0;
            std::uint64_t final_fpcr = 0;
            std::uint64_t final_fpsr = 0;
            const auto outcome = run_under_environment(
                fixture, code, cpu, bridge_guest_fpcr, bridge_guest_fpsr, final_fpcr, final_fpsr);
            require(outcome.event ==
                (helper == v2::Helper::fault ? Event::memory_fault : Event::continued));
            require(outcome.retired == 0);
            require(fixture.context.deferred_exclusive ==
                (helper == v2::Helper::exclusive ? load_word : 0U));
            /* What the executor does at the boundary that follows. */
            arm64::restore_native_fp_environment(cpu);
            require(cpu.fpsr == bridge_guest_fpsr);
            require(!cpu.gadget_fp_active);
            require(final_fpcr == bridge_host_fpcr);
            require(final_fpsr == 0);
        }
    }
}

/* A record names where its unit resumes by 32 bits from the arena's base: a
 * table with no base, a unit below it (by however few bytes) and a unit whose
 * emitted words reach past 32 bits from it are refused with nothing added
 * (the executor recycles the cache), and the arena's own base and the last
 * place the whole unit still fits take the unit. The bound is the emitted
 * host extent, which is longer than the guest length. */
void a_unit_the_records_cannot_name_is_not_registered() {
    Fixture fixture;
    UnitBuilder unit{unit_pc, 3};
    unit.emit(add_x0_one);
    lower_access(unit, 0xf940'0c20U, 1);
    unit.emit(add_x0_one);
    unit.exit(ExitKind::end, 2, unit_pc + 12);
    const auto* code = fixture.install(unit);
    /* A long unit, whose own length is a good part of the wrap below. */
    UnitBuilder wide{unit_pc, 64};
    for (std::uint32_t index = 0; index < 31; ++index)
        wide.emit(add_x0_one);
    lower_access(wide, 0xf940'0c20U, 31);
    for (std::uint32_t index = 32; index < 64; ++index)
        wide.emit(add_x0_one);
    wide.exit(ExitKind::end, 63, unit_pc + 256);
    const auto* wide_code = fixture.install(wide);
    require(unit.here() > unit.length() && wide.here() > wide.length());

    const auto place = [&](const UnitBuilder& built, const void* at, const void* base) {
        v2::SiteTable table{16};
        require(table.reserve_more(built.sites().size()));
        if (base != nullptr)
            table.set_base(base);
        const auto taken = v2::register_sites(table, built, at, 0);
        require(table.size() == (taken ? built.sites().size() : 0));
        return taken;
    };
    const auto beside = [](const void* at, std::int64_t offset) {
        return reinterpret_cast<const void*>(
            reinterpret_cast<std::uintptr_t>(at) + static_cast<std::uintptr_t>(offset));
    };
    const auto address = reinterpret_cast<std::uintptr_t>(code);
    require(!place(unit, code, nullptr));
    require(!place(unit, code, reinterpret_cast<const void*>(address + 4096)));
    require(!place(unit, code, reinterpret_cast<const void*>(address - (std::uintptr_t{5} << 30))));
    require(place(unit, code, fixture.arena.base()));

    /* Below the base by less than the unit's guest length in bytes: the
	 * difference wraps back into the 32 bits. */
    for (const std::int64_t below : {4, 8, 12})
        require(!place(unit, code, beside(code, below)));
    for (const std::int64_t below : {4, 64, 252, 256})
        require(!place(wide, wide_code, beside(wide_code, below)));

    /* Above the base by up to 32 bits less the unit's words, which an
	 * offset past that cannot name; the guest length alone undercounts
	 * them. */
    constexpr std::int64_t most = std::numeric_limits<std::uint32_t>::max();
    for (const auto* built : {&unit, &wide}) {
        const auto* at = built == &unit ? code : wide_code;
        const auto words = static_cast<std::int64_t>(built->here());
        const auto guest = static_cast<std::int64_t>(built->length());
        require(place(*built, at, beside(at, -(most - 4 * words))));
        require(!place(*built, at, beside(at, -(most - 4 * words + 1))));
        require(!place(*built, at, beside(at, -(most - 4 * guest))));
    }
}

/* With top-byte-ignore the unit untags the address of every base before it
 * probes: the refill is asked for the untagged address, and the entry it
 * fills serves the next tagged access, whatever the tag. */
void top_byte_ignore_probes_the_untagged_address() {
    struct Row final {
        std::uint32_t word;
        std::uint64_t offset;
        bool loads;
    };
    constexpr std::uint64_t tag = 0xab00'0000'0000'0000ULL;
    constexpr std::uint64_t guest_page = 0x6000'0000'1000ULL;
    constexpr std::uint64_t address = guest_page + 0x40;
    for (const auto& row : {
             Row{0xf940'0020U, 0, true},    // ldr x0, [x1]
             Row{0xf940'0820U, 16, true},   // ldr x0, [x1, #16]
             Row{0xf863'6820U, 0x20, true}, // ldr x0, [x1, x3]
             Row{0xf863'4820U, 0x20, true}, // ldr x0, [x1, w3, uxtw]
             Row{0xf940'03e0U, 0, true},    // ldr x0, [sp]
             Row{0xf940'07e0U, 8, true},    // ldr x0, [sp, #8]
             Row{0xa940'1020U, 0, true},    // ldp x0, x4, [x1]
             Row{0xf840'8c20U, 8, true},    // ldr x0, [x1, #8]!
             Row{0xf800'8422U, 0, false},   // str x2, [x1], #8
         }) {
        Fixture fixture;
        alignas(4096) static std::array<std::uint64_t, 512> host_page{};
        for (std::size_t index = 0; index < host_page.size(); ++index)
            host_page[index] = 0x1000U + index;
        refill_host_page = reinterpret_cast<std::uintptr_t>(host_page.data());
        fixture.context.entries.refill = &plain_refill;
        UnitBuilder unit{unit_pc, 1, true};
        lower_access(unit, row.word, 0);
        unit.exit(ExitKind::end, 0, unit_pc + 4);
        const auto* code = fixture.install(unit);
        record_sites(fixture.context, unit, code);
        auto& entry = fixture.tlb->entries[(guest_page >> 12) & (uml::memory::tlb_entry_count - 1)];

        for (const bool filled : {false, true}) {
            if (filled) {
                entry.read_page = guest_page >> 12;
                entry.read_data_minus_address = refill_host_page - guest_page;
                entry.write_page = guest_page >> 12;
                entry.write_data_minus_address = refill_host_page - guest_page;
            }
            refill_seen = {};
            CpuState cpu = distinct_state();
            cpu.registers[1] = tag | address;
            cpu.registers[2] = 0xfeed'f00dULL;
            cpu.registers[3] = 0x20;
            cpu.sp = tag | address;
            const auto before = cpu;
            require(fixture.run(code, cpu).event == Event::continued);
            /* A miss is asked for the untagged address, once; a hit asks
			 * for nothing. */
            require(refill_seen.calls == (filled ? 0U : 1U));
            if (!filled)
                require(refill_seen.address == address + row.offset);
            if (row.loads) {
                require(cpu.registers[0] == 0x1000U + (0x40U + row.offset) / 8U);
            } else {
                require(host_page[0x40 / 8] == 0xfeed'f00dULL);
            }
            /* A written-back base keeps its tag. */
            if (row.word == 0xf840'8c20U || row.word == 0xf800'8422U)
                require(cpu.registers[1] == before.registers[1] + 8U);
        }
    }
}

/* The AOT step enters a unit past its charge: a memory unit retires what it
 * runs, through a refill, and a terminal exit retires the instructions
 * before it and the helper's own. */
void a_step_through_a_memory_unit_retires_what_it_runs() {
    alignas(4096) static std::array<std::uint64_t, 512> host_page{};
    host_page = {};
    host_page[2] = 0x0bad'cafe'0bad'cafeULL;
    refill_host_page = reinterpret_cast<std::uintptr_t>(host_page.data());
    constexpr std::uint64_t guest_page = 0x6000'0000'1000ULL;
    for (const bool refuses : {false, true}) {
        Fixture fixture;
        refill_seen = {};
        terminal_seen = {};
        terminal_event = Event::memory_fault;
        terminal_retired = 0;
        fixture.context.entries.refill = refuses ? &refusing_refill : &plain_refill;
        fixture.context.entries.terminal = &recording_terminal;
        constexpr std::uint32_t length = 4;
        UnitBuilder unit{unit_pc, length};
        unit.emit(add_x0_one);
        lower_access(unit, 0xf940'0820U, 1);  // ldr x0, [x1, #16]
        unit.emit(add_x0_one);
        unit.emit(add_x0_one);
        unit.exit(ExitKind::end, 3, unit_pc + 16);
        const auto* code = fixture.install(unit);
        record_sites(fixture.context, unit, code);
        CpuState cpu{};
        cpu.registers[0] = 100;
        cpu.registers[1] = guest_page;
        const auto outcome =
            unpack(v2::enter(cpu, *fixture.tlb, fixture.context, code, length, true));
        if (refuses) {
            require(outcome.event == Event::memory_fault);
            require(outcome.retired == 1 && terminal_seen.calls == 1);
            require(cpu.pc == unit_pc + 4 && cpu.registers[0] == 101);
        } else {
            require(outcome.event == Event::continued);
            require(outcome.retired == length && refill_seen.calls == 1);
            /* add, the load that replaced x0, then two adds. */
            require(cpu.registers[0] == 0x0bad'cafe'0bad'cafeULL + 2);
            require(cpu.pc == unit_pc + 16);
        }
    }
}

/* A misaligned SP leaves for the stub before the access even when the TLB
 * holds the page: the check is the unit's own, and the stub's refill, which
 * sees the SP, leaves for the terminal exit. */
void a_misaligned_sp_leaves_through_the_check_when_the_page_is_cached() {
    Fixture fixture;
    alignas(4096) static std::array<std::uint64_t, 512> host_page{};
    host_page = {};
    refill_host_page = reinterpret_cast<std::uintptr_t>(host_page.data());
    terminal_seen = {};
    terminal_event = Event::memory_fault;
    terminal_retired = 0;
    /* The context's own refill: it leaves a misaligned SP for the terminal
	 * exit and is never reached by an access that finds its entry. */
    fixture.context.entries.terminal = &recording_terminal;
    constexpr std::uint64_t guest_page = 0x6000'0000'1000ULL;
    auto& entry = fixture.tlb->entries[(guest_page >> 12) & (uml::memory::tlb_entry_count - 1)];
    entry.read_page = guest_page >> 12;
    entry.read_data_minus_address = refill_host_page - guest_page;
    entry.write_page = guest_page >> 12;
    entry.write_data_minus_address = refill_host_page - guest_page;
    /* ldr x0, [sp, #8] and str x2, [sp] */
    for (const std::uint32_t access : {0xf940'07e0U, 0xf900'03e2U}) {
        UnitBuilder unit{unit_pc, 1};
        lower_access(unit, access, 0);
        unit.exit(ExitKind::end, 0, unit_pc + 4);
        const auto* code = fixture.install(unit);
        record_sites(fixture.context, unit, code);
        terminal_seen = {};
        CpuState cpu = distinct_state();
        cpu.registers[0] = 0x7777;
        cpu.sp = guest_page + 0x808;
        const auto outcome = fixture.run(code, cpu);
        require(outcome.event == Event::memory_fault && outcome.retired == 0);
        /* The terminal exit ran with the instruction. */
        require(terminal_seen.calls == 1);
        require(terminal_seen.instruction == access && terminal_seen.sp == cpu.sp);
        require(cpu.registers[0] == 0x7777 && host_page[0x100] == 0);
        /* With SP aligned the same unit does the access. */
        cpu = distinct_state();
        cpu.sp = guest_page + 0x800;
        const auto aligned = fixture.run(code, cpu);
        require(aligned.event == Event::continued && aligned.retired == 1);
        require(terminal_seen.calls == 1 && cpu.registers[0] != 0x7777);
    }
}

/* A step places the one instruction it runs in an arena of its own, numbered
 * from single_site_number: the context's own refill finds that stub's record in
 * the context, whatever the table holds, and resumes the unit at its label in
 * the arena the unit is in; a unit of more stubs than the one is refused. */
void a_one_instruction_unit_in_another_arena_refills_from_its_own_record() {
    alignas(4096) static std::array<std::uint64_t, 512> host_page{};
    host_page = {};
    host_page[2] = 0x1122'3344'5566'7788ULL;
    constexpr std::uint64_t guest_page = 0x6000'0000'1000ULL;
    Fixture fixture;
    auto& entry = fixture.tlb->entries[(guest_page >> 12) & (uml::memory::tlb_entry_count - 1)];
    entry.read_page = guest_page >> 12;
    entry.read_data_minus_address = reinterpret_cast<std::uintptr_t>(host_page.data()) - guest_page;
    /* A table that holds a site of its own, which the stub must not reach. */
    {
        UnitBuilder other{unit_pc, 1};
        lower_access(other, 0xf940'0020U, 0);  // ldr x0, [x1]
        other.exit(ExitKind::end, 0, unit_pc + 4);
        const auto* code = fixture.install(other);
        record_sites(fixture.context, other, code);
    }
    require(fixture.context.sites.size() == 1);

    ExecutableArena single{16 * 1024};
    require(single.valid());
    v2::use_slabs(single);
    UnitBuilder unit{unit_pc + 0x100, 1};
    lower_access(unit, 0xf940'0820U, 0);  // ldr x0, [x1, #16]
    unit.exit(ExitKind::end, 0, unit_pc + 0x104);
    unit.finish();
    require(unit.ok() && unit.sites().size() == 1);
    const auto installed = v2::install(single, unit, v2::single_site_number);
    require(installed.status == v2::InstallStatus::installed);
    require(stub_number(unit, 0) == v2::single_site_number);
    /* No table of this context's holds the unit's arena: the record is the
	 * context's. */
    require(v2::register_single_site(fixture.context, unit, installed.code, single.base()));
    require(fixture.context.sites.size() == 1);
    const auto& site = fixture.context.single_site;
    require(site.pc == unit_pc + 0x100 && site.instruction == 0xf940'0820U);
    require(site.resume != 0 && !site.write && site.span == 8);

    const auto resumed = fixture.context.entries.refill(&fixture.context, fixture.tlb.get(),
        v2::single_site_number, guest_page + 16, 0, nullptr, nullptr, 0);
    require(resumed.resume == reinterpret_cast<std::uint64_t>(single.base()) + site.resume);
    require(resumed.resume >= reinterpret_cast<std::uint64_t>(installed.code) &&
        resumed.resume <
            reinterpret_cast<std::uint64_t>(installed.code) + unit.words().size_bytes());
    require(resumed.value == reinterpret_cast<std::uint64_t>(host_page.data()) - guest_page);
    /* The table's own number reaches the table's site, in its own arena. */
    const auto table = fixture.context.entries.refill(
        &fixture.context, fixture.tlb.get(), 0, guest_page, 0, nullptr, nullptr, 0);
    require(table.resume ==
        reinterpret_cast<std::uint64_t>(fixture.arena.base()) +
            fixture.context.sites.find(0)->resume);
    /* An access that crosses the page is the site's terminal exit. */
    const auto missed = fixture.context.entries.refill(&fixture.context, fixture.tlb.get(),
        v2::single_site_number, guest_page + 4092, 0, nullptr, nullptr, 0);
    require(missed.resume == 0 &&
        missed.value == reinterpret_cast<std::uint64_t>(&fixture.context.single_site));

    /* The unit runs from its own arena, and its stub leaves the way the site
	 * says. */
    fixture.context.entries.terminal = &recording_terminal;
    terminal_seen = {};
    terminal_event = Event::memory_fault;
    terminal_retired = 0;
    CpuState cpu{};
    cpu.registers[1] = guest_page + 4092 - 16;
    const auto outcome =
        unpack(v2::enter(cpu, *fixture.tlb, fixture.context, installed.code, 1, true));
    require(outcome.event == Event::memory_fault && outcome.retired == 0);
    require(terminal_seen.calls == 1 && terminal_seen.instruction == 0xf940'0820U);

    /* More than the one stub is no unit of a step. */
    UnitBuilder two{unit_pc + 0x200, 2};
    lower_access(two, 0xf940'0820U, 0);
    lower_access(two, 0xf940'0c22U, 1);  // ldr x2, [x1, #24]
    two.exit(ExitKind::end, 1, unit_pc + 0x208);
    two.finish();
    require(two.ok() && two.sites().size() == 2);
    ExecutableArena bare{16 * 1024};
    v2::use_slabs(bare);
    require(
        v2::install(bare, two, v2::single_site_number).status == v2::InstallStatus::out_of_reach);
    require(!v2::register_single_site(fixture.context, two, installed.code, single.base()));
    /* And a unit below the base the offsets are from is refused. */
    require(!v2::register_single_site(
        fixture.context, unit, installed.code, static_cast<const std::byte*>(installed.code) + 64));
    /* And an arena with no base has no offsets to give, whatever the code
	 * address (here one the offsets would reach). */
    require(!v2::register_single_site(
        fixture.context, unit, reinterpret_cast<const void*>(std::uintptr_t{0x1000}), nullptr));
}

struct MopsRefillObservation final {
    decltype(v2::ContextEntries::refill) original{};
    std::uint64_t host_fpcr{};
    std::uint64_t host_fpsr{};
    v2::RefillResult result{};
    unsigned calls{};
};

MopsRefillObservation mops_refill;

v2::RefillResult observe_mops_refill(v2::RuntimeContext* context, uml::memory::Tlb* tlb,
    std::uint64_t stub, std::uint64_t source, std::uint64_t guest_sp, std::byte* frame,
    std::byte* saved, std::int64_t budget) noexcept {
    ++mops_refill.calls;
    asm volatile("mrs %0, fpcr" : "=r"(mops_refill.host_fpcr));
    asm volatile("mrs %0, fpsr" : "=r"(mops_refill.host_fpsr));
    mops_refill.result =
        mops_refill.original(context, tlb, stub, source, guest_sp, frame, saved, budget);
    return mops_refill.result;
}

struct MopsTerminalObservation final {
    decltype(v2::ContextEntries::terminal) original{};
    std::array<std::uint64_t, 31> registers{};
    std::uint64_t pc{};
    std::uint64_t sp{};
    std::uint64_t fault_address{};
    std::uint64_t host_fpcr{};
    std::uint64_t host_fpsr{};
    std::uint32_t guest_fpsr{};
    v2::MopsAdmission reason{};
    unsigned calls{};
};

MopsTerminalObservation mops_terminal;

std::uint64_t observe_mops_terminal(CpuState* cpu, uml::memory::Tlb* tlb, const v2::MemSite* site,
    v2::RuntimeContext* context, v2::MopsAdmission reason) noexcept {
    ++mops_terminal.calls;
    mops_terminal.registers = cpu->registers;
    mops_terminal.pc = cpu->pc;
    mops_terminal.sp = cpu->sp;
    mops_terminal.fault_address = tlb->fault_address;
    mops_terminal.guest_fpsr = cpu->fpsr;
    asm volatile("mrs %0, fpcr" : "=r"(mops_terminal.host_fpcr));
    asm volatile("mrs %0, fpsr" : "=r"(mops_terminal.host_fpsr));
    mops_terminal.reason = reason;
    return mops_terminal.original(cpu, tlb, site, context, reason);
}

/* The simulated AOT entry bypasses the charge even in a linked unit.
 * A normal entry executes its trained successor only if it can pay. */
void a_mops_bridge_restores_fp_and_respects_the_link_budget() {
    constexpr std::uint64_t guest_page = 0x6000'0000'1000ULL;
    constexpr std::uint64_t next_pc = unit_pc + 12;
    constexpr auto prologue = 0x1900'0400U | (19U << 16) | (30U << 5) | 18U;
    constexpr std::array words{prologue, prologue | (1U << 22), prologue | (2U << 22)};
    /* The bridge resumes only under a direct store publication, which a
	 * dispatch of an executor holds; no executor publishes for a fixture. */
    const std::atomic<arm64::JitStoreState> publication{arm64::JitStoreState::direct};
    Fixture fixture;
    fixture.context.store_state = &publication;
    alignas(4096) std::array<std::byte, 4096> data{};
    const auto key = guest_page >> DARWIN_UML_GUEST_PAGE_SHIFT;
    auto& entry = fixture.tlb->entries[key & (uml::memory::tlb_entry_count - 1)];
    const auto delta = reinterpret_cast<std::uintptr_t>(data.data()) - guest_page;
    entry = {key, delta, key, delta};
    UnitBuilder source{unit_pc, words.size()};
    v2::lower_unit(source, words);
    const auto sites = patch_sites(source.words());
    require(sites.size() == 1);
    const auto linked = install_unit(fixture, source);
    record_sites(fixture.context, source, linked.code);
    UnitBuilder successor{next_pc, 3};
    successor.emit(mrs_fpcr(4));
    successor.emit(mrs_fpsr(5));
    successor.exit(ExitKind::system_call, 2);
    successor.finish();
    const auto target = install_unit(fixture, successor);
    link_site(fixture, linked, sites[0], target);
    mops_refill.original = fixture.context.entries.refill;
    fixture.context.entries.refill = &observe_mops_refill;
    mops_terminal.original = fixture.context.entries.terminal;
    fixture.context.entries.terminal = &observe_mops_terminal;
    mops_terminal.calls = 0;
    mops_refill.calls = 0;
    auto initial = distinct_state();
    initial.pc = unit_pc;
    initial.registers[18] = guest_page + 32;
    initial.registers[19] = guest_page;
    initial.registers[30] = 16;
    initial.nzcv = 0x9000'0000U;

    for (const auto budget : {3, 6}) {
        data.fill(std::byte{0x5a});
        std::fill(data.begin() + 32, data.begin() + 48, std::byte{0});
        auto cpu = initial;
        const auto outcome = fixture.run(linked.code, cpu, budget);
        require(mops_refill.result.resume ==
            reinterpret_cast<std::uint64_t>(fixture.arena.base()) +
                fixture.context.sites.find(0)->resume);
        require(outcome.retired == static_cast<std::size_t>(budget));
        require(outcome.event == (budget == 3 ? Event::continued : Event::system_call));
        require(cpu.pc == (budget == 3 ? next_pc : next_pc + 12));
        require(cpu.registers[18] == guest_page + 48 && cpu.registers[30] == 0);
        require(cpu.registers[19] == guest_page + 16 && cpu.nzcv == 0x2000'0000U);
        require(std::equal(data.begin(), data.begin() + 16, data.begin() + 32));
    }

    auto cpu = initial;
    const auto step =
        unpack(v2::enter(cpu, *fixture.tlb, fixture.context, linked.code, words.size(), true));
    require(step.event == Event::continued && step.retired == words.size());
    require(cpu.pc == next_pc && cpu.registers[30] == 0);
    require(mops_terminal.calls == 1 && mops_refill.calls == 2);
    require(mops_terminal.reason == v2::MopsAdmission::mode);
    require(mops_terminal.registers == initial.registers && mops_terminal.sp == initial.sp);

    /* An integer unit can inherit a live guest environment. The observer
	 * sees the host pair and the linked unit reads the restored guest pair. */
    cpu = initial;
    cpu.gadget_fp_active = true;
    cpu.gadget_host_fpcr = bridge_host_fpcr;
    cpu.gadget_host_fpsr = 0x10;
    std::uint64_t final_fpcr{}, final_fpsr{};
    const auto outcome = run_under_environment(
        fixture, linked.code, cpu, bridge_guest_fpcr, bridge_guest_fpsr, final_fpcr, final_fpsr);
    require(outcome.event == Event::system_call && outcome.retired == 6);
    require(mops_refill.host_fpcr == bridge_host_fpcr && mops_refill.host_fpsr == 0x10);
    require(cpu.registers[4] == bridge_guest_fpcr && cpu.registers[5] == bridge_guest_fpsr);

    /* Each permission miss reaches P with the original state and leaves
	 * the fault record alone until the terminal helper resolves it. */
    for (const bool write : {true, false}) {
        entry = {key, delta, key, delta};
        (write ? entry.write_page : entry.read_page) = uml::memory::tlb_empty_key;
        fixture.tlb->fault_address = 0;
        mops_terminal.calls = 0;
        cpu = initial;
        const auto fault = fixture.run(linked.code, cpu);
        require(fault.event == Event::memory_fault && fault.retired == 2);
        require(mops_terminal.calls == 1 && mops_refill.calls == 3);
        require(mops_terminal.reason ==
            (write ? v2::MopsAdmission::destination_miss : v2::MopsAdmission::source_miss));
        require(mops_terminal.pc == unit_pc && mops_terminal.fault_address == 0);
        require(mops_terminal.registers == initial.registers && mops_terminal.sp == initial.sp);
        require(cpu.pc == unit_pc + 8);
        require(cpu.registers == initial.registers && cpu.nzcv == 0x2000'0000U);
        require(fixture.tlb->fault_address == guest_page + (write ? 32U : 0U));
    }
    /* Every operand-only refusal enters that same terminal helper before
	 * the refill, including a crossing of either operand. */
    struct Row final {
        unsigned operand;
        std::uint64_t value;
        v2::MopsAdmission reason;
        unsigned source_offset{};
    };
    for (const auto row : {
             Row{30, 8192, v2::MopsAdmission::oversize, 16},
             Row{30, 4097, v2::MopsAdmission::oversize},
             Row{30, 8193, v2::MopsAdmission::oversize},
             Row{18, guest_page + 4090, v2::MopsAdmission::crossing},
             Row{19, guest_page + 4090, v2::MopsAdmission::crossing},
             Row{18, guest_page | 0xab00'0000'0000'0000ULL, v2::MopsAdmission::tagged},
             Row{19, guest_page | 0xab00'0000'0000'0000ULL, v2::MopsAdmission::tagged},
         }) {
        entry = {key, delta, key, delta};
        fixture.tlb->fault_address = 0;
        mops_terminal.calls = 0;
        cpu = initial;
        cpu.registers[row.operand] = row.value;
        cpu.registers[19] += row.source_offset;
        const auto expected = cpu.registers;
        if (row.operand == 30) {
            cpu.gadget_fp_active = true;
            cpu.gadget_host_fpcr = bridge_host_fpcr;
            cpu.gadget_host_fpsr = 0x10;
            (void)run_under_environment(fixture, linked.code, cpu, bridge_guest_fpcr,
                bridge_guest_fpsr, final_fpcr, final_fpsr);
            require(mops_terminal.host_fpcr == bridge_host_fpcr);
            require(mops_terminal.host_fpsr == 0x10);
            require(mops_terminal.guest_fpsr == bridge_guest_fpsr);
        } else {
            (void)fixture.run(linked.code, cpu);
        }
        const bool declined = mops_terminal.calls == 1 && mops_refill.calls == 3 &&
            mops_terminal.reason == row.reason && mops_terminal.pc == unit_pc;
        if (!declined)
            std::fprintf(stderr, "MOPS x%u=%llu did not decline with reason %u\n", row.operand,
                static_cast<unsigned long long>(row.value), static_cast<unsigned>(row.reason));
        require(declined);
        require(mops_terminal.registers == expected && mops_terminal.sp == initial.sp);
        require(mops_terminal.fault_address == 0);
    }

    /* Distinct guest pages can name overlapping host bytes. The shared
	 * forward copy retains its sequential 64-byte block behavior. */
    const auto alias_page = guest_page + 4096;
    const auto alias_key = alias_page >> DARWIN_UML_GUEST_PAGE_SHIFT;
    auto& alias = fixture.tlb->entries[alias_key & (uml::memory::tlb_entry_count - 1)];
    alias.read_page = alias_key;
    alias.read_data_minus_address = reinterpret_cast<std::uintptr_t>(data.data()) - alias_page;
    entry = {key, delta, key, delta};
    for (unsigned i = 0; i < data.size(); ++i)
        data[i] = static_cast<std::byte>(i);
    auto expected = data;
    std::memmove(expected.data() + 1, expected.data(), 64);
    std::memmove(expected.data() + 65, expected.data() + 64, 10);
    cpu = initial;
    cpu.registers[18] = guest_page + 1;
    cpu.registers[19] = alias_page;
    cpu.registers[30] = 74;
    mops_terminal.calls = 0;
    const auto alias_result = fixture.run(linked.code, cpu, 3);
    require(alias_result.event == Event::continued && alias_result.retired == 3);
    require(mops_terminal.calls == 0 && mops_refill.calls == 4);
    require(data == expected);
}

/* The guest page of the one-address row below and the word, in each of its two
 * host pages, that the run's address is. */
constexpr std::uint64_t one_address_guest_page = 0x6000'0000'1000ULL;
constexpr std::size_t one_address_slot = 0x40U / 8U;

/* The words the pages start with, and what the run makes of the read page. */
constexpr std::uint64_t one_address_read_start = 0x1000;
constexpr std::uint64_t one_address_write_start = 0x2000;

using OneAddressPage = std::array<std::uint64_t, 4096>;

/* Everything the one-address run of the row below leaves for the row to look
 * at: the terminal calls it made, its outcome, the vCPU it ended in and the
 * two host pages as they ended. */
struct OneAddressRun final {
    unsigned terminal_calls;
    Event event;
    std::size_t retired;
    CpuState cpu;
    OneAddressPage read_page;
    OneAddressPage write_page;
};

/* A host page as the run begins: zero but for the word at the run's address. */
[[nodiscard]] OneAddressPage one_address_page(std::uint64_t word) {
    OneAddressPage page{};
    page[one_address_slot] = word;
    return page;
}

/* The state the run starts in: every register and vector distinct, flags and
 * the floating-point control and status set, and a monitor open, which the
 * run's store ends whatever its status. */
[[nodiscard]] CpuState one_address_start() {
    auto cpu = distinct_state();
    cpu.registers[1] = one_address_guest_page + 0x40U;
    cpu.registers[2] = 0x7777;
    cpu.registers[4] = 0x8888;
    cpu.pc = unit_pc;
    cpu.nzcv = 0x6000'0000U;
    cpu.fpcr = 0x0100'0000U;
    cpu.fpsr = 0x10U;
    for (std::size_t vector = 0; vector < cpu.vectors.size(); ++vector)
        for (std::size_t byte = 0; byte < 16; ++byte)
            cpu.vectors[vector].bytes[byte] = static_cast<std::byte>(vector * 16U + byte + 1U);
    cpu.exclusive_size = 8;
    cpu.exclusive_key = 0x1234'5678U;
    cpu.jit_reservation.cleared = true;
    return cpu;
}

/* The state the three words end in when the store's status is `status`: the
 * loaded word plus one in x2, the status in x4, the pc after the words, the
 * monitor ended, and everything else as it began. */
[[nodiscard]] CpuState one_address_end(const CpuState& start, std::uint64_t status) {
    auto cpu = start;
    cpu.registers[2] = one_address_read_start + 1U;
    cpu.registers[4] = status;
    cpu.pc = start.pc + 12U;
    cpu.exclusive_size = 0;
    cpu.exclusive_key = 0;
    cpu.jit_reservation.cleared = false;
    return cpu;
}

[[nodiscard]] bool same_one_address_state(const CpuState& a, const CpuState& b) {
    return a.registers == b.registers && a.sp == b.sp && a.pc == b.pc && a.nzcv == b.nzcv &&
        a.fpcr == b.fpcr && a.fpsr == b.fpsr &&
        std::memcmp(a.vectors.data(), b.vectors.data(), sizeof(a.vectors)) == 0 &&
        a.exclusive_size == b.exclusive_size && a.exclusive_key == b.exclusive_key &&
        a.jit_reservation.cleared == b.jit_reservation.cleared;
}

/* The host's store-exclusive may lose its monitor to an interrupt or a
 * preemption between the load and the store, as the architecture allows any
 * to, and the guest then retries on its status. A lost store is the run that
 * completes as one that stored does, in everything it leaves (every register
 * and vector, the pc after the three words, the flags, the floating-point
 * control and status, the monitor the store ends, every word of both pages),
 * but for the status 1 and the read page as it began: any other result is not
 * a loss, and is no run again. */
[[nodiscard]] bool a_lost_one_address_store(const OneAddressRun& run, const CpuState& start) {
    static const auto read_page = one_address_page(one_address_read_start);
    static const auto write_page = one_address_page(one_address_write_start);
    return run.terminal_calls == 0 && run.event == Event::continued && run.retired == 3 &&
        same_one_address_state(run.cpu, one_address_end(start, 1)) && run.read_page == read_page &&
        run.write_page == write_page;
}

/* An exclusive run resolves its write and its read translation before it
 * takes the monitor, and the two must be one host address: a page whose
 * halves of the TLB entry name different host pages (a write alias that is not
 * the read mapping) leaves through the run's mismatch exit, which runs the
 * load as the semantic instruction, with nothing of the run done. With one
 * address the same words complete: the run is run again while its store lost
 * its monitor (a_lost_one_address_store), and the run that does not must have
 * made its store, once, in the read page, and ended the monitor. */
void an_exclusive_run_whose_tlb_halves_differ_leaves_by_its_mismatch_exit() {
    using namespace uml::emulator::tests::a64;
    const std::vector<std::uint32_t> words{load_exclusive(3, false, 2, 1),
        add_sub_immediate(true, false, false, 2, 2, 1), store_exclusive(3, false, 4, 2, 1)};
    require(v2::unit_length(words) == 3);
    constexpr std::uint64_t guest_page = one_address_guest_page;
    alignas(16384) static OneAddressPage read_page;
    alignas(16384) static OneAddressPage write_page;
    struct Row final {
        bool different;
    };
    for (const auto row : {Row{false}, Row{true}}) {
        read_page = one_address_page(one_address_read_start);
        write_page = one_address_page(one_address_write_start);
        constexpr std::size_t slot = one_address_slot;
        Fixture fixture;
        fixture.context.entries.terminal = &recording_terminal;
        terminal_seen = {};
        terminal_event = Event::continued;
        terminal_retired = 0;
        UnitBuilder unit{unit_pc, 3};
        v2::lower_unit(unit, words);
        require(unit.ok());
        const auto* code = fixture.install(unit);
        record_sites(fixture.context, unit, code);
        std::size_t terminal_only_sites = 0;
        for (const auto& record : unit.sites())
            terminal_only_sites += record.terminal_only;
        /* The mismatch exit has a terminal-only record: no refill resumes it. */
        require(terminal_only_sites >= 1);
        auto& entry = fixture.tlb->entries[(guest_page >> 12) & (uml::memory::tlb_entry_count - 1)];
        entry.read_page = guest_page >> 12;
        entry.read_data_minus_address =
            reinterpret_cast<std::uintptr_t>(read_page.data()) - guest_page;
        entry.write_page = guest_page >> 12;
        entry.write_data_minus_address =
            reinterpret_cast<std::uintptr_t>(row.different ? write_page.data() : read_page.data()) -
            guest_page;
        const auto start = one_address_start();
        /* One run of the unit from the state the row starts it in, with both
         * pages as they began. */
        const auto run_once = [&] {
            read_page = one_address_page(one_address_read_start);
            write_page = one_address_page(one_address_write_start);
            terminal_seen = {};
            CpuState cpu = start;
            const auto outcome = fixture.run(code, cpu);
            return OneAddressRun{
                terminal_seen.calls, outcome.event, outcome.retired, cpu, read_page, write_page};
        };
        if (!row.different) {
            /* One host address: the run completed, and no exit was taken. */
            const auto run = run_exclusive(run_once, [&](const OneAddressRun& seen) {
                return a_lost_one_address_store(seen, start);
            });
            require(!run.lost);
            const auto& seen = run.result;
            require(seen.terminal_calls == 0);
            require(seen.event == Event::continued && seen.retired == 3);
            require(seen.cpu.registers[2] == one_address_read_start + 1U &&
                seen.cpu.registers[4] == 0);
            require(seen.read_page[slot] == one_address_read_start + 1U &&
                seen.write_page[slot] == one_address_write_start);
            /* The whole state and both whole pages of the run that stored. */
            require(same_one_address_state(seen.cpu, one_address_end(start, 0)));
            require(seen.read_page == one_address_page(one_address_read_start + 1U));
            require(seen.write_page == one_address_page(one_address_write_start));
            continue;
        }
        /* Two: the load is the semantic instruction's, nothing ran before it
		 * and neither page was touched. */
        const auto seen = run_once();
        require(terminal_seen.calls == 1);
        require(terminal_seen.helper == v2::Helper::exclusive);
        require(terminal_seen.instruction == words[0]);
        require(terminal_seen.pc == unit_pc);
        require(terminal_seen.refund == 3);
        require(seen.event == Event::continued && seen.retired == 0);
        require(seen.cpu.registers[2] == 0x7777 && seen.cpu.registers[4] == 0x8888);
        require(seen.read_page[slot] == one_address_read_start &&
            seen.write_page[slot] == one_address_write_start);
    }
}

/* What the row above retries is a store that lost its monitor and nothing
 * else: the result of a run that stored, of one that left by an exit, and
 * every result that differs from a loss in one observable (the outcome, each
 * of the thirty-one registers, each vector, the pc, sp, flags, floating-point
 * control and status, each field of the monitor the store ends, and every
 * word of both pages), are no loss and are run no more. A loss is run again at
 * most exclusive_attempts times. */
void the_one_address_run_is_run_again_for_a_lost_store_and_nothing_else() {
    const auto start = one_address_start();
    const OneAddressRun lost{0, Event::continued, 3, one_address_end(start, 1),
        one_address_page(one_address_read_start), one_address_page(one_address_write_start)};
    const auto is_lost = [&](const OneAddressRun& seen) {
        return a_lost_one_address_store(seen, start);
    };
    require(is_lost(lost));
    /* A store that was made leaves the status 0, the monitor ended, and the
     * read page written. */
    auto stored = lost;
    stored.cpu = one_address_end(start, 0);
    stored.read_page = one_address_page(one_address_read_start + 1U);
    require(!is_lost(stored));
    /* The mismatch exit: a terminal call, no retired word, the vCPU and the
     * pages untouched. */
    auto mismatch_exit = lost;
    mismatch_exit.terminal_calls = 1;
    mismatch_exit.retired = 0;
    mismatch_exit.cpu = start;
    require(!is_lost(mismatch_exit));
    /* Each observable of a loss, taken alone to another value, is no loss and
     * is the last run: it is not run again. */
    const auto other = [&](auto change) {
        auto seen = lost;
        change(seen);
        require(!is_lost(seen));
        unsigned runs = 0;
        const auto once = run_exclusive([&] { return ++runs == 1 ? seen : stored; }, is_lost);
        require(runs == 1 && once.attempts == 1 && !once.lost);
    };
    other([](OneAddressRun& seen) { seen.terminal_calls = 1; });
    other([](OneAddressRun& seen) { seen.event = Event::memory_fault; });
    other([](OneAddressRun& seen) { seen.event = Event::system_call; });
    other([](OneAddressRun& seen) { seen.retired = 2; });
    other([](OneAddressRun& seen) { seen.retired = 4; });
    for (unsigned index = 0; index < 31; ++index)
        other([&](OneAddressRun& seen) { seen.cpu.registers[index] ^= 1U; });
    other([](OneAddressRun& seen) { seen.cpu.registers[2] = 0x1000; });
    other([](OneAddressRun& seen) { seen.cpu.registers[2] = 0x7777; });
    other([](OneAddressRun& seen) { seen.cpu.registers[4] = 0; });
    other([](OneAddressRun& seen) { seen.cpu.registers[4] = 2; });
    other([](OneAddressRun& seen) { seen.cpu.registers[4] = 0x8888; });
    other([](OneAddressRun& seen) { seen.cpu.pc += 4U; });
    other([](OneAddressRun& seen) { seen.cpu.pc -= 4U; });
    other([](OneAddressRun& seen) { seen.cpu.pc = unit_pc; });
    other([](OneAddressRun& seen) { ++seen.cpu.sp; });
    other([](OneAddressRun& seen) { seen.cpu.nzcv ^= 0x4000'0000U; });
    other([](OneAddressRun& seen) { seen.cpu.nzcv = 0; });
    other([](OneAddressRun& seen) { seen.cpu.fpcr ^= 1U; });
    other([](OneAddressRun& seen) { seen.cpu.fpsr ^= 1U; });
    for (std::size_t vector = 0; vector < lost.cpu.vectors.size(); ++vector) {
        other([&](OneAddressRun& seen) { seen.cpu.vectors[vector].bytes[0] ^= std::byte{1}; });
        other([&](OneAddressRun& seen) { seen.cpu.vectors[vector].bytes[15] ^= std::byte{1}; });
    }
    /* The monitor the store ends: left open, as it began, or set otherwise. */
    other([&](OneAddressRun& seen) { seen.cpu.exclusive_size = start.exclusive_size; });
    other([](OneAddressRun& seen) { seen.cpu.exclusive_size = 1; });
    other([&](OneAddressRun& seen) { seen.cpu.exclusive_key = start.exclusive_key; });
    other([](OneAddressRun& seen) { seen.cpu.exclusive_key = 1; });
    other([](OneAddressRun& seen) { seen.cpu.jit_reservation.cleared = true; });
    /* The read and write pages: the word at the address written, the store in
     * the wrong page, and every other word of either page changed. */
    other([](OneAddressRun& seen) { seen.read_page[one_address_slot] = 0; });
    other([](OneAddressRun& seen) {
        seen.read_page[one_address_slot] = one_address_read_start + 1U;
    });
    other([](OneAddressRun& seen) { seen.write_page[one_address_slot] = 0; });
    other([](OneAddressRun& seen) {
        seen.write_page[one_address_slot] = one_address_write_start + 1U;
    });
    other([](OneAddressRun& seen) {
        seen.write_page[one_address_slot] = one_address_read_start + 1U;
    });
    other([](OneAddressRun& seen) { seen.read_page.front() ^= 1U; });
    other([](OneAddressRun& seen) { seen.read_page.back() ^= 1U; });
    other([](OneAddressRun& seen) { seen.write_page.front() ^= 1U; });
    other([](OneAddressRun& seen) { seen.write_page.back() ^= 1U; });
    auto page_word = lost;
    for (std::size_t word = 0; word < page_word.read_page.size(); ++word) {
        page_word.read_page[word] ^= 1U;
        require(!is_lost(page_word));
        page_word.read_page[word] ^= 1U;
        page_word.write_page[word] ^= 1U;
        require(!is_lost(page_word));
        page_word.write_page[word] ^= 1U;
    }
    require(is_lost(page_word));
    /* A loss is run again, and the run that stored ends it. */
    unsigned runs = 0;
    const auto retried = run_exclusive([&] { return ++runs < 3 ? lost : stored; }, is_lost);
    require(runs == 3 && retried.attempts == 3 && !retried.lost);
    /* A store that is lost in every run is run exclusive_attempts times and is
     * still a loss. */
    runs = 0;
    const auto never = run_exclusive([&] { ++runs; return lost; }, is_lost);
    require(runs == exclusive_attempts && never.attempts == exclusive_attempts && never.lost);
}

/* The shared probe of a run's straddle (Lv2_straddle in v2_trampolines.S).
 *
 * A run whose span may cross a page end (33 bytes or more, or through SP and
 * not inside one 16-byte block) is followed, after its unit's last word, by
 * each of its accesses again: the access's address, and a call of the entry of
 * the slab's thunk for its direction and size (the guest's x30 to the frame,
 * bl, x30 back), which returns to the access or leaves for the memory slow
 * path as a stub does. A kind below is a run of two accesses placed so that
 * the run crosses the end of the first guest page and each access lies in one
 * page: the run's own probe misses, and each member is a call of the shared
 * one. Together the kinds call each of its twelve entries, one for each
 * direction and each size of the accesses of a run, from one byte to
 * thirty-two. */
constexpr std::uint64_t straddle_page = 0x6000'0000'1000ULL;
/* The end of the first page, where the second begins. */
constexpr std::uint64_t straddle_end = straddle_page + 0x1000U;
/* The memory a kind moves lies in the last 32 bytes of the first page and the
 * first 32 of the second. */
constexpr std::uint64_t straddle_window = straddle_end - 32U;

/* LDR or STR of the register `rt` off x`rn`, with an unsigned offset of
 * `offset` bytes. */
[[nodiscard]] constexpr std::uint32_t straddle_single(
    bool write, unsigned size_log2, unsigned rt, unsigned rn, unsigned offset) {
    return 0x3900'0000U | (size_log2 << 30U) | (write ? 0U : 0x0040'0000U) |
        (((offset >> size_log2) & 0xfffU) << 10U) | (rn << 5U) | rt;
}

/* LDP or STP of x, or of q when `vector`, with an offset of `offset` bytes. */
[[nodiscard]] constexpr std::uint32_t straddle_pair(
    bool write, bool vector, unsigned rt, unsigned rt2, unsigned rn, unsigned offset) {
    return (vector ? 0xad00'0000U : 0xa900'0000U) | (write ? 0U : 0x0040'0000U) |
        (((offset >> (vector ? 4U : 3U)) & 0x7fU) << 15U) | (rt2 << 10U) | (rn << 5U) | rt;
}

/* What an access moves: the register (x, or q when `vector`), how many of its
 * bytes, and where they are, in bytes from the base register's value. */
struct StraddleTransfer final {
    unsigned reg;
    unsigned bytes;
    std::int64_t offset;
    bool vector;
};

struct StraddleKind final {
    const char* name;
    /* The run's two accesses and an instruction after them. */
    std::array<std::uint32_t, 3> words;
    bool write;
    /* The bytes of each access: the entry of the shared probe it calls. */
    unsigned span;
    /* The base register of both (31 is SP), which points `span` bytes below
     * the end of the first page. */
    unsigned base;
    /* What the accesses move: this many for each, the first access's first. */
    unsigned per_access;
    std::array<StraddleTransfer, 4> transfers;
    /* The first access is the one in the second page. */
    bool reversed;
    /* The registers are the guest's vectors. */
    bool vector;

    /* Whether the first access can be moved to cross the page end: SP is
     * aligned, and a byte does not cross. */
    [[nodiscard]] constexpr bool can_cross() const {
        return base != 31U && span >= 2U && !reversed;
    }
};

/* Two accesses of one register of 2^size_log2 bytes each: the second
 * `distance` bytes above the first, or below it when `reversed`. The first
 * ends at the end of the page, and the second ends no later than 32 bytes
 * above it. */
[[nodiscard]] constexpr StraddleKind single_kind(const char* name, bool write, unsigned size_log2,
    unsigned base, unsigned reg0, unsigned reg1, unsigned distance, bool reversed = false) {
    const auto bytes = 1U << size_log2;
    const auto at0 = reversed ? distance : 0U;
    const auto at1 = reversed ? 0U : distance;
    return StraddleKind{name,
        {straddle_single(write, size_log2, reg0, base, at0),
            straddle_single(write, size_log2, reg1, base, at1), add_x0_one},
        write, bytes, base, 1U,
        {StraddleTransfer{reg0, bytes, at0, false}, StraddleTransfer{reg1, bytes, at1, false}},
        reversed, false};
}

/* Two pairs of registers, the second `distance` bytes above the first (just
 * above it when `distance` is zero). */
[[nodiscard]] constexpr StraddleKind pair_kind(const char* name, bool write, bool vector,
    unsigned base, unsigned reg0, unsigned reg1, unsigned reg2, unsigned reg3,
    unsigned distance = 0) {
    const auto bytes = vector ? 16U : 8U;
    const auto span = 2U * bytes;
    const auto second = distance == 0U ? span : distance;
    return StraddleKind{name,
        {straddle_pair(write, vector, reg0, reg1, base, 0),
            straddle_pair(write, vector, reg2, reg3, base, second), add_x0_one},
        write, span, base, 2U,
        {StraddleTransfer{reg0, bytes, 0, vector}, StraddleTransfer{reg1, bytes, bytes, vector},
            StraddleTransfer{reg2, bytes, second, vector},
            StraddleTransfer{reg3, bytes, second + bytes, vector}},
        false, vector};
}

/* The entries of the shared probe: x loads and stores of each size, pairs of
 * x (through SP and through x1) and of q, then the guest's x30 as a transfer
 * and as a base, and the accesses in the other order. */
constexpr std::array straddle_kinds{
    single_kind("load registers", false, 3, 1, 3, 4, 32),
    single_kind("store registers", true, 3, 1, 3, 4, 32),
    pair_kind("load pairs of SP", false, false, 31, 3, 4, 5, 6),
    pair_kind("store pairs of SP", true, false, 31, 3, 4, 5, 6),
    pair_kind("load pairs of x", false, false, 1, 3, 4, 5, 6, 32),
    pair_kind("store pairs of x", true, false, 1, 3, 4, 5, 6, 32),
    single_kind("load bytes", false, 0, 1, 3, 4, 32),
    single_kind("store bytes", true, 0, 1, 3, 4, 32),
    single_kind("load halves", false, 1, 1, 3, 4, 32),
    single_kind("store halves", true, 1, 1, 3, 4, 32),
    single_kind("load words", false, 2, 1, 3, 4, 32),
    single_kind("store words", true, 2, 1, 3, 4, 32),
    pair_kind("load pairs of q", false, true, 1, 0, 1, 2, 3),
    pair_kind("store pairs of q", true, true, 1, 0, 1, 2, 3),
    single_kind("load x30 then x4", false, 3, 1, 30, 4, 32),
    single_kind("store x30 then x4", true, 3, 1, 30, 4, 32),
    single_kind("load off x30", false, 3, 30, 3, 4, 32),
    single_kind("store off x30", true, 3, 30, 3, 4, 32),
    single_kind("load in reverse", false, 3, 1, 3, 4, 32, true),
    single_kind("store in reverse", true, 3, 1, 3, 4, 32, true),
};

/* The host pages of the two guest pages. */
alignas(4096) std::array<std::uint64_t, 512> straddle_low_page;
alignas(4096) std::array<std::uint64_t, 512> straddle_high_page;
bool straddle_high_refused = false;

[[nodiscard]] std::uintptr_t straddle_host_page(std::uint64_t address) {
    return reinterpret_cast<std::uintptr_t>((address >> 12U) == (straddle_page >> 12U)
            ? straddle_low_page.data()
            : straddle_high_page.data());
}

/* A refill that serves the guest's two pages from the host pages above, as
 * the real one does: an access that crosses the end of its page is for the
 * helper, and the second page is refused when it is told to. */
v2::RefillResult straddle_refill(v2::RuntimeContext* context, uml::memory::Tlb*, std::uint64_t stub,
    std::uint64_t address, std::uint64_t guest_sp, std::byte*, std::byte*, std::int64_t) noexcept {
    ++refill_seen.calls;
    refill_seen.stub = stub;
    refill_seen.address = address;
    refill_seen.guest_sp = guest_sp;
    const auto* site = v2::refill_site(*context, stub);
    if (site == nullptr || (straddle_high_refused && (address >> 12U) != (straddle_page >> 12U)) ||
        (address & 0xfffU) + site->span > 0x1000U)
        return {0, reinterpret_cast<std::uint64_t>(site)};
    return {reinterpret_cast<std::uint64_t>(context->sites.base()) + site->resume,
        straddle_host_page(address) + (address & 0xfffU) - address};
}

/* What a page's entry of the TLB holds: nothing, or the page's translation
 * for reads, or for writes. */
enum class TlbHalf { none, read, write };

struct StraddleTlb final {
    TlbHalf low;
    TlbHalf high;
};

void straddle_fill_tlb(uml::memory::Tlb& tlb, StraddleTlb pages) {
    const auto set = [&tlb](std::uint64_t guest, TlbHalf half) {
        auto& entry = tlb.entries[(guest >> 12U) & (uml::memory::tlb_entry_count - 1)];
        entry = {};
        const auto delta = straddle_host_page(guest) - guest;
        if (half == TlbHalf::read) {
            entry.read_page = guest >> 12U;
            entry.read_data_minus_address = delta;
        } else if (half == TlbHalf::write) {
            entry.write_page = guest >> 12U;
            entry.write_data_minus_address = delta;
        }
    };
    set(straddle_page, pages.low);
    set(straddle_end, pages.high);
}

/* What a straddling run's two members meet: a TLB that holds both pages (in
 * the half of the run's direction alone), none (a refill serves each), the
 * second page refused, from a TLB that holds the first and the other
 * direction's half of the second (a page that is read-only to a store), or
 * from none; and, for a kind that can, a first access moved to cross the page
 * end, which the shared probe misses and the helper takes. */
enum class Straddle { cached, refilled, refused_after_hit, refused_after_refill, crossing };

constexpr std::array all_straddles{Straddle::cached, Straddle::refilled,
    Straddle::refused_after_hit, Straddle::refused_after_refill};

[[nodiscard]] constexpr bool refuses_second(Straddle scenario) {
    return scenario == Straddle::refused_after_hit || scenario == Straddle::refused_after_refill;
}

[[nodiscard]] constexpr StraddleTlb straddle_tlb(const StraddleKind& kind, Straddle scenario) {
    const auto direction = kind.write ? TlbHalf::write : TlbHalf::read;
    const auto other = kind.write ? TlbHalf::read : TlbHalf::write;
    switch (scenario) {
    case Straddle::cached:
    case Straddle::crossing:
        return {direction, direction};
    case Straddle::refused_after_hit:
        return {direction, other};
    default:
        return {TlbHalf::none, TlbHalf::none};
    }
}

/* How many of the run's accesses complete: both, the first alone, or none (the
 * first access that is refused is the one in the second page). */
[[nodiscard]] constexpr unsigned straddle_completed(const StraddleKind& kind, Straddle scenario) {
    if (scenario == Straddle::crossing)
        return 0U;
    if (!refuses_second(scenario))
        return 2U;
    return kind.reversed ? 0U : 1U;
}

/* How many times the refill is called. */
[[nodiscard]] constexpr unsigned straddle_refills(const StraddleKind& kind, Straddle scenario) {
    switch (scenario) {
    case Straddle::cached:
        return 0U;
    case Straddle::refilled:
        return 2U;
    case Straddle::refused_after_hit:
    case Straddle::crossing:
        return 1U;
    case Straddle::refused_after_refill:
        return kind.reversed ? 1U : 2U;
    }
    return 0U;
}

/* Where the base register points: the first access ends at the end of the
 * page, or a byte beyond it. */
[[nodiscard]] constexpr std::uint64_t straddle_base(const StraddleKind& kind, Straddle scenario) {
    return straddle_end - kind.span + (scenario == Straddle::crossing ? 1U : 0U);
}

/* The memory the run reads and writes: the last four words of the first page
 * and the first four of the second. */
using StraddleMemory = std::array<std::uint64_t, 8>;
/* The guest's q0-q3. */
using StraddleQuads = std::array<std::uint64_t, 8>;

[[nodiscard]] StraddleMemory straddle_memory() {
    StraddleMemory memory;
    std::copy_n(straddle_low_page.data() + 508, 4, memory.data());
    std::copy_n(straddle_high_page.data(), 4, memory.data() + 4);
    return memory;
}

[[nodiscard]] StraddleQuads straddle_quads(const CpuState& cpu) {
    StraddleQuads quads;
    for (unsigned quad = 0; quad < 4; ++quad)
        std::memcpy(quads.data() + 2U * quad, cpu.vectors[quad].bytes.data(), 16);
    return quads;
}

struct StraddleRunState final {
    Outcome outcome{};
    std::array<std::uint64_t, 31> registers{};
    std::uint64_t sp{};
    std::uint64_t pc{};
    std::uint32_t nzcv{};
    StraddleMemory memory{};
    StraddleQuads quads{};
    unsigned refills{};
    unsigned terminals{};
    std::uint32_t terminal_instruction{};
    unsigned terminal_span{};

    [[nodiscard]] bool operator==(const StraddleRunState& other) const {
        return outcome.event == other.outcome.event && outcome.retired == other.outcome.retired &&
            registers == other.registers && sp == other.sp && pc == other.pc &&
            nzcv == other.nzcv && memory == other.memory && quads == other.quads &&
            refills == other.refills && terminals == other.terminals &&
            terminal_instruction == other.terminal_instruction &&
            terminal_span == other.terminal_span;
    }
};

[[nodiscard]] CpuState straddle_cpu(
    const StraddleKind& kind, Straddle scenario = Straddle::cached) {
    CpuState cpu = distinct_state();
    cpu.registers[1] = straddle_end - 8U;
    cpu.registers[3] = 0xa3a3'0000'a3a3'0003ULL;
    cpu.registers[4] = 0xa4a4'0000'a4a4'0004ULL;
    cpu.registers[5] = 0xa5a5'0000'a5a5'0005ULL;
    cpu.registers[6] = 0xa6a6'0000'a6a6'0006ULL;
    cpu.registers[9] = 0x9999'0000'9999'0009ULL;
    cpu.registers[10] = 0xaaaa'0000'aaaa'000aULL;
    cpu.sp = 0x7fff'1234'5670ULL;
    if (kind.base == 31U)
        cpu.sp = straddle_base(kind, scenario);
    else
        cpu.registers[kind.base] = straddle_base(kind, scenario);
    for (unsigned quad = 0; quad < 4; ++quad) {
        const std::uint64_t halves[2] = {
            0xd0d0'0000'0000'0001ULL | (std::uint64_t{quad} << 8U), 0xd0d0'0000'0000'0002ULL};
        std::memcpy(cpu.vectors[quad].bytes.data(), halves, sizeof(halves));
    }
    cpu.nzcv = 0xa000'0000U;
    cpu.pc = unit_pc;
    return cpu;
}

void straddle_reset_memory() {
    for (std::size_t word = 0; word < straddle_low_page.size(); ++word) {
        straddle_low_page[word] = 0xb0b0'0000'0000'0000ULL | word;
        straddle_high_page[word] = 0xc0c0'0000'0000'0000ULL | word;
    }
}

/* The unit of a straddling run: its code, the slab thunk it leaves through,
 * and the words of the call sequences of its two members. */
struct StraddleUnit final {
    const std::uint32_t* code{};
    std::size_t words{};
    const std::byte* thunk{};
    std::uint32_t first_member{};
    std::uint32_t last_resume{};
};

/* Lowers the kind's words, installs them in `fixture`'s arena and records
 * their sites. */
[[nodiscard]] StraddleUnit install_straddle_run(
    Fixture& fixture, UnitBuilder& unit, const StraddleKind& kind, std::uint8_t sme_mode = 0) {
    v2::lower_unit(unit, kind.words, sme_mode);
    require(unit.ok());
    /* Each member calls the entry of its direction and size, once. */
    const auto entry = v2::thunk_straddle_offset(kind.write, kind.span);
    require(entry != 0);
    unsigned calls = 0;
    for (const auto& fixup : unit.fixups().fixups())
        calls += fixup.external && fixup.kind == v2::FixupKind::branch26 && fixup.target == entry;
    require(calls == 2);
    unsigned inline_members = 0;
    StraddleUnit result;
    for (const auto& site : unit.sites()) {
        if (site.run)
            continue;
        /* The call sequence: the guest's x30 to the frame, bl the entry, and
         * x30 back from the frame; then the access, which the call's site
         * resumes. */
        require(site.call && site.stub_word != 0 && site.resume_word == site.stub_word + 3U);
        require(unit.words()[site.stub_word] ==
            v2::encode::store_x(v2::host_link, 31, UML_V2_SLOT_SPILL));
        require(unit.words()[site.stub_word + 1U] == v2::encode::branch_link);
        require(unit.words()[site.stub_word + 2U] ==
            v2::encode::load_x(v2::host_link, 31, UML_V2_SLOT_SPILL));
        if (inline_members++ == 0)
            result.first_member = site.stub_word;
        result.last_resume = site.resume_word;
    }
    require(inline_members == 2);
    const auto place = fixture.arena.placement(unit.words().size_bytes());
    require(place && place.thunk != nullptr);
    const auto* code = install_lowered(fixture, unit);
    require(code == static_cast<const void*>(place.code));
    record_sites(fixture.context, unit, code);
    result.code = static_cast<const std::uint32_t*>(code);
    result.words = unit.words().size();
    result.thunk = place.thunk;
    return result;
}

/* Runs `body`, which enters the unit, and returns with the caller's d8-d15 as
 * they were: a unit that holds the guest's vectors writes them, and the
 * compiler saves what an asm statement clobbers. */
template <typename Body> [[gnu::noinline]] Outcome keeping_d8_to_d15(Body&& body) {
    const auto outcome = body();
    asm volatile("" ::: "v8", "v9", "v10", "v11", "v12", "v13", "v14", "v15");
    return outcome;
}

/* Runs the unit once as the scenario says, with the guest's x9 and x10 and the
 * flags set to values the shared probe must hand back. */
[[nodiscard]] StraddleRunState run_straddle(Fixture& fixture, const StraddleUnit& unit,
    const StraddleKind& kind, Straddle scenario, bool step = false,
    const arm64::SmeRegisterFile* streaming = nullptr) {
    straddle_reset_memory();
    straddle_high_refused = refuses_second(scenario);
    straddle_fill_tlb(*fixture.tlb, straddle_tlb(kind, scenario));
    fixture.context.entries.refill = &straddle_refill;
    fixture.context.entries.terminal = &recording_terminal;
    if (kind.vector)
        fixture.context.flags |= UML_V2_FLAG_VECTORS;
    refill_seen = {};
    terminal_seen = {};
    terminal_event = Event::memory_fault;
    terminal_retired = 0;
    CpuState cpu = straddle_cpu(kind, scenario);
    if (streaming != nullptr) {
        cpu.bind_sme_registers(*streaming);
        cpu.svcr = arm64::svcr_sm;
    }
    StraddleRunState state;
    state.outcome = keeping_d8_to_d15([&] {
        return step ? unpack(v2::enter(
                          cpu, *fixture.tlb, fixture.context, unit.code, kind.words.size(), true))
                    : fixture.run(unit.code, cpu);
    });
    std::copy_n(cpu.registers.data(), 31, state.registers.data());
    state.sp = cpu.sp;
    state.pc = cpu.pc;
    state.nzcv = cpu.nzcv;
    state.memory = straddle_memory();
    state.quads = straddle_quads(cpu);
    state.refills = refill_seen.calls;
    state.terminals = terminal_seen.calls;
    state.terminal_instruction = terminal_seen.instruction;
    state.terminal_span = terminal_seen.span;
    return state;
}

/* What the guest's own instructions do on the pages, which the first run of
 * each scenario must show: the accesses that complete, and then the exit for
 * the first that does not (a page refused, or an access that crosses the end
 * of its page, which the shared probe sends to the helper whole), with those
 * before it retired. */
void require_straddle_result(
    const StraddleRunState& state, const StraddleKind& kind, Straddle scenario) {
    const auto completed = straddle_completed(kind, scenario);
    const auto guest = straddle_cpu(kind, scenario);
    auto registers = guest.registers;
    auto quads = straddle_quads(guest);
    straddle_reset_memory();
    auto memory = straddle_memory();
    const auto base = straddle_base(kind, scenario);
    auto* window = reinterpret_cast<std::byte*>(memory.data());
    for (unsigned access = 0; access < completed; ++access) {
        for (unsigned index = 0; index < kind.per_access; ++index) {
            const auto& transfer = kind.transfers[access * kind.per_access + index];
            auto* where =
                window + static_cast<std::ptrdiff_t>(base + transfer.offset - straddle_window);
            if (transfer.vector) {
                auto* quad = reinterpret_cast<std::byte*>(quads.data() + 2U * transfer.reg);
                if (kind.write)
                    std::memcpy(where, quad, 16);
                else
                    std::memcpy(quad, where, 16);
            } else if (kind.write) {
                std::memcpy(where, &registers[transfer.reg], transfer.bytes);
            } else {
                registers[transfer.reg] = 0;
                std::memcpy(&registers[transfer.reg], where, transfer.bytes);
            }
        }
    }
    require(state.memory == memory);
    if (completed == 2)
        ++registers[0];
    require(state.registers == registers && state.quads == quads);
    /* The registers the probe borrows, the flags and SP are the guest's. */
    require(state.nzcv == guest.nzcv && state.sp == guest.sp);
    require(state.refills == straddle_refills(kind, scenario));
    if (completed == 2) {
        require(state.outcome.event == Event::continued && state.outcome.retired == 3);
        require(state.terminals == 0 && state.pc == unit_pc + 12);
    } else {
        require(state.outcome.event == Event::memory_fault && state.outcome.retired == completed);
        require(state.terminals == 1 && state.pc == unit_pc + 4U * completed);
        require(state.terminal_instruction == kind.words[completed]);
        require(state.terminal_span == kind.span);
    }
}

/* Patching a word of translated code to `brk #0` and putting it back, as the
 * write window of the JIT memory owner asks. */
constexpr std::uint32_t brk_zero = 0xd420'0000U;

void write_code_word(const std::uint32_t* word, std::uint32_t value) {
    auto* code = const_cast<std::uint32_t*>(word);
    uml::cpu::jit_memory::set_writable(true);
    *static_cast<std::uint32_t*>(uml::cpu::jit_memory::writable_alias(code)) = value;
    uml::cpu::jit_memory::set_writable(false);
    uml::cpu::jit_memory::invalidate_instruction_cache(code, sizeof(std::uint32_t));
}

/* What the handler of the `brk` saw at the word it stopped at. It records and
 * does not require: a failure inside a handler could not be reported. */
struct TrapProbe final {
    const std::uint32_t* word{};
    std::uint32_t original{};
    std::uint64_t guest_x9{};
    std::uint64_t guest_x10{};
    /* The guest's x30 as the run starts and as it is after the run's first
     * access, which may load it. */
    std::uint64_t guest_x30{};
    std::uint64_t guest_x30_after{};
    unsigned traps{};
    unsigned nested{};
    unsigned unaligned_sp{};
    unsigned bad_frame{};
    unsigned lost_guest{};
};

TrapProbe trap_probe;

void on_nested_signal(int) {
    ++trap_probe.nested;
}

void on_unit_trap(int, siginfo_t*, void* context) {
    auto& state = static_cast<ucontext_t*>(context)->uc_mcontext->__ss;
    const std::uintptr_t pc = __darwin_arm_thread_state64_get_pc(state);
    if (pc != reinterpret_cast<std::uintptr_t>(trap_probe.word))
        std::_Exit(99); /* a stray `brk` would trap again and again */
    const std::uintptr_t sp = __darwin_arm_thread_state64_get_sp(state);
    const std::uintptr_t fp = __darwin_arm_thread_state64_get_fp(state);
    trap_probe.unaligned_sp += (sp & 15U) != 0;
    /* The frame is the unit's own (sp == x29) all the way: the probe pushes
     * nothing. The guest's x9 and x10 are in their registers, and the guest's
     * x30 is there too, or, while a call of the probe has the link register,
     * in the frame's slot for it, which is above sp. */
    trap_probe.bad_frame += fp != sp;
    trap_probe.lost_guest +=
        state.__x[9] != trap_probe.guest_x9 || state.__x[10] != trap_probe.guest_x10;
    const auto is_guests = [](std::uint64_t link) {
        return link == trap_probe.guest_x30 || link == trap_probe.guest_x30_after;
    };
    std::uint64_t link = __darwin_arm_thread_state64_get_lr(state);
    if (!is_guests(link)) {
        std::memcpy(
            &link, reinterpret_cast<const std::byte*>(fp) + UML_V2_SLOT_SPILL, sizeof(link));
        trap_probe.lost_guest += !is_guests(link);
    }
    /* A handler that ignores the red zone below the interrupted sp. */
    std::memset(reinterpret_cast<void*>(sp - 128U), 0xa5, 128);
    write_code_word(trap_probe.word, trap_probe.original);
    ::raise(SIGUSR1);
    ++trap_probe.traps;
}

/* A signal that arrives between any two instructions of a straddling run, in
 * the unit and in the entry of the shared probe that its members call, finds
 * the frame record and the guest's registers where an unwinder and the guest
 * expect them, whether the handler runs on the interrupted stack or on one of
 * its own, with a handler that clobbers the 128 bytes below the stack pointer
 * and signals again; and the run's result is the one an undisturbed run has.
 * The guest's x30 is one of those registers: a run may load it in its first
 * access, store it, or take its address from it. */
void a_signal_between_any_two_words_of_a_straddle_leaves_the_stack_and_guest_alone() {
    struct sigaction trap_action{};
    trap_action.sa_sigaction = on_unit_trap;
    sigemptyset(&trap_action.sa_mask);
    struct sigaction nested_action{};
    nested_action.sa_handler = on_nested_signal;
    sigemptyset(&nested_action.sa_mask);
    static std::array<std::byte, 128 * 1024> alternate_stack;
    stack_t alternate{};
    alternate.ss_sp = alternate_stack.data();
    alternate.ss_size = alternate_stack.size();
    stack_t previous_stack{};
    struct sigaction previous_trap{};
    struct sigaction previous_nested{};
    require(::sigaltstack(&alternate, &previous_stack) == 0);
    require(::sigaction(SIGUSR1, &nested_action, &previous_nested) == 0);

    std::size_t patched_total = 0;
    std::size_t trapped_total = 0;
    for (const auto& kind : straddle_kinds) {
        Fixture fixture;
        UnitBuilder unit{unit_pc, kind.words.size()};
        const auto run = install_straddle_run(fixture, unit, kind);
        /* Every word of the unit, of the entry of the kind's direction and
         * size, and of the tail all entries share. */
        const auto entry = v2::thunk_straddle_offset(kind.write, kind.span);
        /* An entry of one byte has no addition: its words are one fewer. */
        const std::uint32_t entry_bytes = (kind.span == 1 ? 6U : 7U) * 4U;
        const auto next = kind.span < 32 ? v2::thunk_straddle_offset(kind.write, 2 * kind.span)
            : kind.write                 ? entry + entry_bytes
                                         : v2::thunk_straddle_offset(true, 1);
        require(entry != 0 && next == entry + entry_bytes);
        const auto thunk_end = static_cast<std::uint32_t>(v2::thunk_words().size_bytes());
        const auto tail = v2::thunk_straddle_offset(true, 32) + 7U * 4U;
        require(tail < thunk_end);
        std::vector<const std::uint32_t*> targets;
        for (std::size_t word = 0; word < run.words; ++word)
            targets.push_back(run.code + word);
        for (auto offset = entry; offset < entry + entry_bytes; offset += 4)
            targets.push_back(reinterpret_cast<const std::uint32_t*>(run.thunk + offset));
        for (auto offset = tail; offset < thunk_end; offset += 4)
            targets.push_back(reinterpret_cast<const std::uint32_t*>(run.thunk + offset));
        /* The words that are the straddle's own, which a run of the scenarios
         * below must stop at: its members' call sequences and what follows
         * them, the entry, and the tail. */
        std::set<const std::uint32_t*> required;
        for (auto word = run.first_member; word <= run.last_resume; ++word)
            required.insert(run.code + word);
        required.insert(targets.begin() + static_cast<std::ptrdiff_t>(run.words), targets.end());
        std::set<const std::uint32_t*> trapped;

        for (const auto scenario : all_straddles) {
            const auto expected = run_straddle(fixture, run, kind, scenario);
            require_straddle_result(expected, kind, scenario);
            for (const bool on_stack : {false, true}) {
                trap_action.sa_flags = SA_SIGINFO | (on_stack ? SA_ONSTACK : 0);
                require(::sigaction(SIGTRAP, &trap_action, &previous_trap) == 0);
                for (const auto* target : targets) {
                    trap_probe = {};
                    trap_probe.word = target;
                    trap_probe.original = *target;
                    trap_probe.guest_x9 = 0x9999'0000'9999'0009ULL;
                    trap_probe.guest_x10 = 0xaaaa'0000'aaaa'000aULL;
                    trap_probe.guest_x30 = straddle_cpu(kind).registers[30];
                    trap_probe.guest_x30_after = expected.registers[30];
                    write_code_word(target, brk_zero);
                    const auto state = run_straddle(fixture, run, kind, scenario);
                    if (trap_probe.traps == 0)
                        write_code_word(target, trap_probe.original);
                    ++patched_total;
                    trapped_total += trap_probe.traps;
                    require(trap_probe.traps <= 1 && trap_probe.nested == trap_probe.traps);
                    require(trap_probe.unaligned_sp == 0 && trap_probe.bad_frame == 0 &&
                        trap_probe.lost_guest == 0);
                    require(*target == trap_probe.original);
                    require(state == expected);
                    if (trap_probe.traps != 0)
                        trapped.insert(target);
                }
                require(::sigaction(SIGTRAP, &previous_trap, nullptr) == 0);
            }
        }
        for (const auto* word : required)
            require(trapped.count(word) == 1);
    }
    require(::sigaction(SIGUSR1, &previous_nested, nullptr) == 0);
    /* A thread that had no stack of its own has none again. */
    if ((previous_stack.ss_flags & SS_DISABLE) != 0) {
        stack_t disabled = alternate;
        disabled.ss_flags = SS_DISABLE;
        require(::sigaltstack(&disabled, nullptr) == 0);
    } else {
        require(::sigaltstack(&previous_stack, nullptr) == 0);
    }
    require(trapped_total > 0 && patched_total > trapped_total);
}

/* Each of the twelve entries of the shared probe serves the direction and
 * size of the members that call it. The TLB holds the half of the run's own
 * direction alone, so a member that probes the other half, or the slot of a
 * byte short of its last or past it (the last of the first access is the
 * last byte of its page, which a probe of the second page's slot misses),
 * refills where the entry of its own does not. An access that crosses the end
 * of its page, a byte beyond it, is a miss that the helper takes whole: the
 * entries of two bytes or more send it there, nothing is read or written, and
 * the accesses before it have retired. */
void each_entry_of_the_shared_probe_serves_the_direction_and_size_of_its_members() {
    std::set<std::pair<bool, unsigned>> entries;
    for (const auto& kind : straddle_kinds) {
        Fixture fixture;
        UnitBuilder unit{unit_pc, kind.words.size()};
        const auto run = install_straddle_run(fixture, unit, kind);
        for (const auto scenario : all_straddles) {
            const auto state = run_straddle(fixture, run, kind, scenario);
            require_straddle_result(state, kind, scenario);
        }
        if (kind.can_cross()) {
            const auto state = run_straddle(fixture, run, kind, Straddle::crossing);
            require_straddle_result(state, kind, Straddle::crossing);
        }
        entries.insert({kind.write, kind.span});
    }
    require(entries.size() == 12);
    for (const bool write : {false, true})
        for (const unsigned span : {1U, 2U, 4U, 8U, 16U, 32U})
            require(entries.count({write, span}) == 1);
}

/* A straddling unit placed again in the arena that holds its first copy, as a
 * republished one is, leaves the first copy's records in the table. The slow
 * path names a member by the word its call returned to, so the second copy's
 * member finds the second copy's record, and the first copy still finds its
 * own. */
void a_straddling_unit_placed_again_resumes_at_its_own_copy() {
    for (const auto& kind : straddle_kinds) {
        Fixture fixture;
        const auto check_all = [&](const StraddleUnit& run) {
            for (const auto scenario : all_straddles) {
                const auto state = run_straddle(fixture, run, kind, scenario);
                require_straddle_result(state, kind, scenario);
            }
        };
        UnitBuilder first{unit_pc, kind.words.size()};
        const auto first_run = install_straddle_run(fixture, first, kind);
        check_all(first_run);
        const auto records = fixture.context.sites.size();
        UnitBuilder other{unit_pc + 0x100, 1};
        lower_access(other, 0xf940'0020U, 0);  // ldr x0, [x1]
        other.exit(ExitKind::end, 0, unit_pc + 0x104);
        const auto* other_code = fixture.install(other);
        record_sites(fixture.context, other, other_code);
        UnitBuilder second{unit_pc, kind.words.size()};
        const auto second_run = install_straddle_run(fixture, second, kind);
        require(second_run.code != first_run.code && second_run.thunk == first_run.thunk);
        require(fixture.context.sites.size() == records + 1 + second.sites().size());
        check_all(second_run);
        check_all(first_run);
        UnitBuilder third{unit_pc, kind.words.size()};
        const auto third_run = install_straddle_run(fixture, third, kind);
        check_all(third_run);
        check_all(second_run);
    }
}

/* A member's offset is no site number. While the TLB's displaced read
 * translation holds the member's page, the slow path serves a plain read
 * site by its number alone, and the offset of a member that sits in the
 * arena as far as a record in the table, with the bits that tag it, would
 * name that record. The member leaves for the refill as any miss does. */
void a_straddle_miss_is_never_served_from_the_victim_entry_by_another_sites_record() {
    const auto& kind = straddle_kinds[0];
    Fixture fixture;
    UnitBuilder unit{unit_pc, kind.words.size()};
    const auto run = install_straddle_run(fixture, unit, kind);
    const auto base = reinterpret_cast<std::uintptr_t>(fixture.context.sites.base());
    const auto last = reinterpret_cast<std::uintptr_t>(run.code + run.last_resume) - base;
    require(last + 8 < fixture.context.sites.capacity());
    const auto fillers = last + 8 - fixture.context.sites.size();
    require(fixture.context.sites.reserve_more(fillers));
    for (std::size_t filler = 0; filler < fillers; ++filler) {
        v2::MemSite site;
        site.span = 8;
        site.resume = 0x7fff'0000U;
        fixture.context.sites.add(site);
    }
    const auto expected = run_straddle(fixture, run, kind, Straddle::refilled);
    require_straddle_result(expected, kind, Straddle::refilled);
    fixture.tlb->victim_page = straddle_page >> DARWIN_UML_GUEST_PAGE_SHIFT;
    fixture.tlb->victim_delta = straddle_host_page(straddle_page) - straddle_page;
    require(run_straddle(fixture, run, kind, Straddle::refilled) == expected);
}

/* A member whose site the table cannot give is a miss of the shared probe
 * like any other. The slow path names the member by the word its call returned
 * to, so the table cannot give it when the unit's records were never added, when
 * they were cleared with the arena and another unit's added, when the table is
 * empty, or when the record's label is not the word after the return. The
 * member leaves by the fatal exit, as an unnumbered stub does, with the guest's
 * x9, x10, x30, SP and flags where they were and nothing read or written.
 * A table whose base lies above the return makes the offset negative: it names
 * no record either, though the wrapped value carries the bit that marks a
 * MOPS record's address. */
void a_member_the_site_table_cannot_resume_leaves_for_the_slow_path_with_the_guest_intact() {
    enum class Missing { past_the_end, unregistered, empty_table, shifted_label, base_above };
    for (const auto& kind : straddle_kinds) {
        for (const auto missing : {Missing::past_the_end, Missing::unregistered,
                 Missing::empty_table, Missing::shifted_label, Missing::base_above}) {
            Fixture fixture;
            /* One record of another unit, below the unit's. */
            UnitBuilder other{unit_pc + 0x100, 1};
            lower_access(other, 0xf940'0020U, 0);  // ldr x0, [x1]
            other.exit(ExitKind::end, 0, unit_pc + 0x104);
            const auto* other_code = fixture.install(other);
            record_sites(fixture.context, other, other_code);
            UnitBuilder unit{unit_pc, kind.words.size()};
            StraddleUnit run;
            std::size_t first_member = 0;
            if (missing == Missing::unregistered) {
                v2::lower_unit(unit, kind.words);
                require(unit.ok());
                const auto raw = v2::install(fixture.arena, unit.words(), unit.fixups());
                require(raw.status == v2::InstallStatus::installed);
                run.code = static_cast<const std::uint32_t*>(raw.code);
            } else {
                run = install_straddle_run(fixture, unit, kind);
                while (unit.sites()[first_member].run)
                    ++first_member;
                /* The table's first record is the other unit's. */
                first_member += 1;
            }
            if (missing == Missing::past_the_end || missing == Missing::empty_table)
                fixture.context.sites.clear();
            if (missing == Missing::past_the_end)
                record_sites(fixture.context, other, other_code);
            const std::size_t records = missing == Missing::empty_table ? 0U
                : missing == Missing::shifted_label || missing == Missing::base_above
                ? 1U + unit.sites().size()
                : 1U;
            require(fixture.context.sites.size() == records);
            if (missing == Missing::shifted_label) {
                const auto* record = fixture.context.sites.find(first_member);
                require(record != nullptr && record->resume != 0 && !record->run);
                const_cast<v2::MemSite*>(record)->resume += 4;
            }
            if (missing == Missing::base_above) {
                /* The arena's base is above the call's return: the offset
                 * the slow path forms wraps, with the bits that tag it. */
                fixture.context.sites.set_base(reinterpret_cast<const void*>(
                    reinterpret_cast<std::uintptr_t>(run.code) + 4U * run.words + 0x10'0000U));
            }
            straddle_reset_memory();
            const auto pristine = straddle_memory();
            /* A page the TLB holds is a hit, which the table is not read for. */
            straddle_fill_tlb(*fixture.tlb, {TlbHalf::none, TlbHalf::none});
            terminal_seen = {};
            terminal_event = Event::memory_fault;
            terminal_retired = 0;
            CpuState cpu = straddle_cpu(kind);
            if (kind.vector)
                fixture.context.flags |= UML_V2_FLAG_VECTORS;
            const auto outcome = keeping_d8_to_d15([&] { return fixture.run(run.code, cpu); });
            require(outcome.event == Event::fatal);
            const auto guest = straddle_cpu(kind);
            require(
                cpu.registers[9] == guest.registers[9] && cpu.registers[10] == guest.registers[10]);
            require(cpu.registers[30] == guest.registers[30]);
            require(cpu.sp == guest.sp && cpu.nzcv == guest.nzcv);
            require(
                cpu.registers[1] == guest.registers[1] && cpu.registers[3] == guest.registers[3]);
            require(cpu.registers[4] == guest.registers[4] &&
                straddle_quads(cpu) == straddle_quads(guest));
            /* Nothing was read or written on either page. */
            require(straddle_memory() == pristine);
        }
    }
}

/* The shared probe is the slab's own. A unit of a later slab calls the entry
 * of its slab's copy of the thunk, and runs; so do units of a slab the arena
 * has reset and filled again, with the site table cleared and numbered anew
 * from a base that is not zero. */
void a_straddle_in_a_later_slab_or_a_reused_one_calls_its_own_probe() {
    constexpr std::size_t slab = 16 * 1024;
    for (const auto& kind : straddle_kinds) {
        Fixture fixture{4 * slab, slab};
        const auto entry = v2::thunk_straddle_offset(kind.write, kind.span);
        const auto thunk_bytes = v2::thunk_words().size_bytes();
        const auto lands_in = [&](const StraddleUnit& run, UnitBuilder& unit) {
            unsigned landed = 0;
            for (const auto& fixup : unit.fixups().fixups()) {
                if (!fixup.external || fixup.kind != v2::FixupKind::branch26 ||
                    fixup.target != entry)
                    continue;
                const auto word = unit.words()[fixup.word];
                const auto displacement =
                    (static_cast<std::int64_t>(word & 0x03ff'ffffU) << 38 >> 38) * 4;
                const auto landing =
                    reinterpret_cast<std::uintptr_t>(run.code) + 4U * fixup.word + displacement;
                const auto start = reinterpret_cast<std::uintptr_t>(run.thunk);
                require(landing == start + entry && landing < start + thunk_bytes);
                ++landed;
            }
            require(landed == 2);
        };
        const auto check_all = [&](const StraddleUnit& run) {
            for (const auto scenario : all_straddles) {
                const auto state = run_straddle(fixture, run, kind, scenario);
                require_straddle_result(state, kind, scenario);
            }
        };
        UnitBuilder first{unit_pc, kind.words.size()};
        const auto first_run = install_straddle_run(fixture, first, kind);
        lands_in(first_run, first);
        check_all(first_run);

        /* Units with no access fill the first slab, to where the next does
         * not fit in it. */
        UnitBuilder probe{unit_pc, kind.words.size()};
        v2::lower_unit(probe, kind.words);
        const auto bytes = probe.words().size_bytes();
        for (;;) {
            const auto place = fixture.arena.placement(bytes);
            require(static_cast<bool>(place));
            if (place.thunk != first_run.thunk)
                break;
            UnitBuilder filler{unit_pc, 8};
            for (unsigned index = 0; index < 7; ++index)
                filler.emit(add_x0_one);
            filler.exit(ExitKind::system_call, 7);
            filler.finish();
            require(filler.ok());
            require(v2::install(fixture.arena, filler,
                        static_cast<std::uint32_t>(fixture.context.sites.size()))
                        .status == v2::InstallStatus::installed);
        }
        UnitBuilder second{unit_pc, kind.words.size()};
        const auto second_run = install_straddle_run(fixture, second, kind);
        require(second_run.thunk != first_run.thunk);
        require(reinterpret_cast<std::uintptr_t>(second_run.code) -
                reinterpret_cast<std::uintptr_t>(fixture.arena.base()) >=
            slab);
        lands_in(second_run, second);
        /* Both units, from their own slabs, with numbers that are not zero. */
        check_all(second_run);
        check_all(first_run);

        /* A reset arena and a cleared table: the unit is numbered from one
         * record of another unit, and its members are the table's. */
        fixture.arena.reset();
        fixture.context.sites.clear();
        UnitBuilder other{unit_pc + 0x100, 1};
        lower_access(other, 0xf940'0020U, 0);  // ldr x0, [x1]
        other.exit(ExitKind::end, 0, unit_pc + 0x104);
        const auto* other_code = fixture.install(other);
        record_sites(fixture.context, other, other_code);
        UnitBuilder third{unit_pc, kind.words.size()};
        const auto third_run = install_straddle_run(fixture, third, kind);
        require(fixture.context.sites.size() == 1 + third.sites().size());
        lands_in(third_run, third);
        check_all(third_run);
    }
}

/* A step runs the unit with the budget of one pass and no chaining, and
 * counts the instructions it retired: a straddling run that hits, that
 * refills, or that leaves at its second member for the terminal exit retires
 * the same as the unit does, the second member's own instruction being the
 * one that did not. */
void a_step_through_a_straddling_run_retires_what_it_runs() {
    for (const auto& kind : straddle_kinds) {
        Fixture fixture;
        UnitBuilder unit{unit_pc, kind.words.size()};
        const auto run = install_straddle_run(fixture, unit, kind);
        for (const auto scenario : all_straddles) {
            const auto stepped = run_straddle(fixture, run, kind, scenario, true);
            require_straddle_result(stepped, kind, scenario);
            /* Entered with the full budget the unit does the same. */
            require(stepped == run_straddle(fixture, run, kind, scenario));
        }
    }
}

/* A guest that is streaming runs the same straddle on the host in streaming
 * mode, where the shared probe's integer words are as legal as the unit's, and
 * the guest's Z registers stay as they were. */
void a_straddle_in_streaming_mode_runs_as_outside_it() {
    const auto& host = uml::cpu::host_capabilities();
    if (!arm64::implements_sme(host)) {
        std::puts("streaming straddle skipped: SME profile unavailable");
        return;
    }
    for (const auto& kind : straddle_kinds) {
        /* A streaming guest has no NEON registers: a q access is not its own. */
        if (kind.vector)
            continue;
        Fixture normal;
        UnitBuilder normal_unit{unit_pc, kind.words.size()};
        const auto normal_run = install_straddle_run(normal, normal_unit, kind);
        Fixture fixture;
        fixture.context.flags = v2::streaming_entry_flags(arm64::svcr_sm, false);
        require(v2::unit_length(kind.words, false, arm64::svcr_sm) == kind.words.size());
        UnitBuilder unit{unit_pc, kind.words.size()};
        const auto run = install_straddle_run(fixture, unit, kind, arm64::svcr_sm);
        for (const auto scenario : all_straddles) {
            auto file = arm64::SmeRegisterFile::for_host(host);
            const auto svl = file.svl();
            std::memset(file.data(), 0, arm64::sme_storage_size(svl));
            for (unsigned z = 0; z < 32; ++z)
                std::memset(file.data() + arm64::sme_z_offset(svl, z), z + 1U, svl);
            const auto expected = run_straddle(normal, normal_run, kind, scenario);
            const auto state = run_straddle(fixture, run, kind, scenario, false, &file);
            require_straddle_result(state, kind, scenario);
            require(state == expected);
            for (unsigned z = 0; z < 32; ++z) {
                const auto* value = file.data() + arm64::sme_z_offset(svl, z);
                for (unsigned offset = 0; offset < svl; ++offset)
                    require(value[offset] == static_cast<std::byte>(z + 1U));
            }
            require(arm64::host_streaming_state_clear(host));
        }
    }
}

/* The shared probe runs in every unit, in whatever state the guest is in:
 * the words of its thunk copy use no platform register (x18), no vector or
 * floating-point register (a unit that holds none has not set them up, and a
 * streaming one has no NEON), and set no flag (they are the guest's). The
 * words are the straddle's own, from the first entry to the end of the thunk,
 * and each must be one the scan classifies. */
void the_shared_probe_touches_no_platform_register_vector_or_flag() {
    const auto thunk = v2::thunk_words();
    const auto first = v2::thunk_straddle_offset(false, 1) / 4U;
    require(first != 0 && first < thunk.size());
    for (std::size_t index = first; index < thunk.size(); ++index) {
        const auto word = thunk[index];
        const auto names = uml::testing::a64::names_platform_register(word);
        require(names.has_value());
        if (*names)
            std::fprintf(stderr, "thunk word %zu names x18: %#x\n", index, word);
        require(!*names);
        /* The vector classes: data processing of the vector and FP file, and
         * a load or store with the V bit. */
        const bool vector_data = ((word >> 25U) & 7U) == 7U;
        const bool load_store = (word & 0x0a00'0000U) == 0x0800'0000U;
        const bool load_store_vector = load_store && (word & 0x0400'0000U) != 0U;
        /* The words that set flags: add and subtract (immediate, shifted,
         * extended register, with carry) and logical with S, conditional
         * compare, and MSR or MRS of NZCV. */
        const bool add_subtract =
            ((word & 0x1f00'0000U) == 0x1100'0000U || (word & 0x1f20'0000U) == 0x0b00'0000U ||
                (word & 0x1f20'0000U) == 0x0b20'0000U || (word & 0x1fe0'fc00U) == 0x1a00'0000U) &&
            (word & 0x2000'0000U) != 0U;
        const bool logical =
            ((word & 0x1f80'0000U) == 0x1200'0000U || (word & 0x1f00'0000U) == 0x0a00'0000U) &&
            ((word >> 29U) & 3U) == 3U;
        const bool conditional_compare = (word & 0x1fe0'0800U) == 0x1a40'0000U;
        const bool nzcv =
            (word & 0xffff'ffe0U) == 0xd51b'4200U || (word & 0xffff'ffe0U) == 0xd53b'4200U;
        if (vector_data || load_store_vector || add_subtract || logical || conditional_compare ||
            nzcv)
            std::fprintf(stderr, "thunk word %zu: %#x\n", index, word);
        require(!vector_data && !load_store_vector);
        require(!add_subtract && !logical && !conditional_compare && !nzcv);
    }
}

/* A failed requirement aborts; this names the row that was running. */
const char* current_row = "";

void report_row(int) {
    constexpr char prefix[] = "row: ";
    (void)!::write(2, prefix, sizeof(prefix) - 1);
    (void)!::write(2, current_row, std::strlen(current_row));
    (void)!::write(2, "\n", 1);
    std::signal(SIGABRT, SIG_DFL);
    std::raise(SIGABRT);
}

/* The one row to run (a substring of its name), when the test is given one. */
const char* only_row = nullptr;
std::size_t rows_run = 0;

void row(const char* name, void (*body)()) {
    if (only_row != nullptr && std::strstr(name, only_row) == nullptr)
        return;
    current_row = name;
    ++rows_run;
    body();
}

#define ROW(name) row(#name, &name)

} // namespace

int main(int argc, char** argv) {
    if (argc > 1)
        only_row = argv[1];
    require(jit_available() == 1);
    std::signal(SIGABRT, &report_row);
    ROW(the_exit_table_gives_each_exit_its_resume_and_refund);
    ROW(the_guest_state_goes_through_the_frame_unchanged);
    ROW(a_unit_reads_and_writes_the_registers_of_the_map);
    ROW(each_exit_reports_what_its_row_says);
    ROW(a_failed_charge_leaves_at_the_start_with_nothing_run);
    ROW(a_full_unit_at_dispatch_start_runs_whole);
    ROW(a_step_enters_past_the_charge_and_retires_its_instructions);
    ROW(an_aot_step_taken_to_a_linked_svc_returns_at_the_target);
    ROW(an_aot_step_at_a_linked_end_returns_at_the_target);
    ROW(an_aot_step_at_an_indirect_hit_returns_at_the_target);
    ROW(a_back_edge_the_budget_cannot_pay_resumes_at_its_target);
    ROW(a_back_edge_loop_retires_every_pass_exactly);
    ROW(an_aot_step_with_a_taken_back_edge_returns_at_its_head);
    ROW(a_host_unwinder_walks_through_a_unit_by_its_frame_record);
    ROW(a_signal_inside_a_unit_sees_the_frame_record);
    ROW(a_unit_in_a_later_slab_exits_through_its_own_thunk);
    ROW(a_site_of_the_first_slab_works_after_a_later_slab_is_filled);
    ROW(a_unit_the_records_cannot_name_is_not_registered);
    ROW(a_unit_that_does_not_reach_is_refused_and_stores_nothing);
    ROW(a_unit_holding_the_guest_vectors_returns_the_callers_d8_to_d15);
    ROW(the_bridge_keeps_what_the_refill_may_not_change);
    ROW(streaming_pair_refill_restores_the_bridge_and_caller);
    ROW(the_bridge_spills_the_vectors_only_for_a_unit_that_holds_them);
    ROW(install_numbers_the_stubs_from_the_base_it_is_given);
    ROW(a_stub_that_no_record_numbers_takes_the_fatal_exit);
    ROW(a_site_table_refuses_what_would_pass_its_capacity);
    ROW(a_site_table_finds_the_member_that_returned_to_a_word);
    ROW(a_stub_operand_with_the_call_and_marker_bits_both_names_no_record);
    ROW(the_search_by_a_return_word_agrees_with_a_scan_in_every_shape_of_table);
    ROW(a_plain_sites_kind_has_no_padding);
    ROW(a_hit_skips_the_refill_and_a_miss_calls_it_once);
    ROW(the_terminal_exit_reports_the_instruction_and_its_count);
    ROW(a_terminal_refill_keeps_the_guests_fpsr_for_the_materializer);
    ROW(a_fault_or_deferred_exit_leaves_the_guests_fpsr_to_the_later_boundary);
    ROW(top_byte_ignore_probes_the_untagged_address);
    ROW(a_misaligned_sp_leaves_through_the_check_when_the_page_is_cached);
    ROW(a_step_through_a_memory_unit_retires_what_it_runs);
    ROW(a_mops_bridge_restores_fp_and_respects_the_link_budget);
    ROW(an_exclusive_run_whose_tlb_halves_differ_leaves_by_its_mismatch_exit);
    ROW(the_one_address_run_is_run_again_for_a_lost_store_and_nothing_else);
    ROW(a_one_instruction_unit_in_another_arena_refills_from_its_own_record);
    ROW(a_signal_between_any_two_words_of_a_straddle_leaves_the_stack_and_guest_alone);
    ROW(each_entry_of_the_shared_probe_serves_the_direction_and_size_of_its_members);
    ROW(a_straddling_unit_placed_again_resumes_at_its_own_copy);
    ROW(a_straddle_miss_is_never_served_from_the_victim_entry_by_another_sites_record);
    ROW(a_member_the_site_table_cannot_resume_leaves_for_the_slow_path_with_the_guest_intact);
    ROW(a_straddle_in_a_later_slab_or_a_reused_one_calls_its_own_probe);
    ROW(a_step_through_a_straddling_run_retires_what_it_runs);
    ROW(a_straddle_in_streaming_mode_runs_as_outside_it);
    ROW(the_shared_probe_touches_no_platform_register_vector_or_flag);
    if (rows_run == 0) {
        std::fprintf(stderr, "no row matches \"%s\"\n", only_row);
        return 1;
    }
    return 0;
}
