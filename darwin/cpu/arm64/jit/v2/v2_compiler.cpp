// SPDX-License-Identifier: GPL-2.0-or-later
#include "cpu/arm64/jit/v2/v2_compiler.hpp"

#include "cpu/arm64/detail/instruction_primitives.hpp"
#include "cpu/arm64/detail/memory_copy_set.hpp"
#include "cpu/arm64/detail/pauth.hpp"
#include "cpu/arm64/detail/simd_floating_classes.hpp"
#include "cpu/arm64/detail/sm0_vector_length.hpp"
#include "cpu/arm64/jit/jit_sme_support.hpp"
#include "cpu/arm64/jit/v2/v2_cssc.hpp"
#include "cpu/arm64/jit/v2/v2_exclusive.hpp"
#include "cpu/arm64/jit/v2/v2_fp.hpp"
#include "cpu/arm64/jit/v2/v2_memory.hpp"
#include "cpu/arm64/jit/v2/v2_mops.hpp"
#include "cpu/arm64/jit/v2/v2_plan.hpp"
#include "cpu/arm64/jit/v2/v2_probe.hpp"
#include "cpu/arm64/jit/v2/v2_system.hpp"
#include "cpu/host_capabilities.hpp"

#include <algorithm>
#include <array>
#include <optional>

namespace uml::cpu::arm64::jit::v2 {

namespace {

namespace detail = ::uml::cpu::arm64::detail;
using ::uml::cpu::ArmFeature;

using plan::Decoded;
using plan::Kind;
using plan::Role;
using plan::Shape;

using ::uml::cpu::HostCapabilities;

[[nodiscard]] constexpr bool wide(std::uint32_t word) noexcept {
    return (word & 0x8000'0000U) != 0;
}

[[nodiscard]] constexpr std::optional<Decoded> data_processing(Shape shape) {
    return Decoded{Kind::data_processing, shape};
}

/* The decode of one word, or nothing when v2 does not lower it. `host` is the
 * host's capabilities, which a compilation takes once. */
[[nodiscard]] std::optional<Decoded> decode(
    std::uint32_t word, std::uint8_t sme_mode, const HostCapabilities& host) noexcept {
    constexpr Role z = Role::zero;
    constexpr Role s = Role::stack;
    const bool streaming = (sme_mode & svcr_sm) != 0U;
    if (streaming && jit::fp_simd_word(word) && !detail::decode_mops(word).recognized) {
        if (detail::unallocated_simd_floating_class(word))
            return Decoded{Kind::illegal, {}};
        if ((word & 0x0a00'0000U) == 0x0800'0000U) {
            if (detail::classify_fp_simd_streaming(word) != detail::FpSimdStreaming::fp)
                return Decoded{Kind::illegal, {}};
            if (const auto fp = jit::decode_streaming_fp_memory(word)) {
                if (auto form = decode_memory(word)) {
                    form->slow = Helper::sme_memory;
                    return Decoded{Kind::streaming_fp_memory, {}, *form};
                }
                return Decoded{Kind::sme_terminal, {}, {.load = fp->load}};
            }
            return Decoded{Kind::illegal, {}};
        }
        if (jit::plan_streaming_fp_simd(word))
            return Decoded{Kind::streaming_data, {}};
        return Decoded{Kind::illegal, {}};
    }
    if (detail::sme_encoding_space(word)) {
        if (!implements_sme(host))
            return std::nullopt;
        if (!streaming) {
            if (const auto equivalent = detail::sm0_vector_length_equivalent(word)) {
                auto decoded = decode(*equivalent, sme_mode, host);
                if (decoded)
                    decoded->equivalent = *equivalent;
                return decoded;
            }
            if (const auto spill = detail::sm0_spill_access(word)) {
                const auto access = spill->predicate ? 0x7900'0000U : 0x3d80'0000U;
                return Decoded{Kind::sm0_spill, {},
                    {
                        .load = !spill->store,
                        .vector = !spill->predicate,
                        .slow = Helper::sm0_spill,
                        .bytes = static_cast<std::uint8_t>(spill->bytes()),
                        .rt = static_cast<std::uint8_t>(spill->predicate ? 31U : spill->transfer),
                        .rn = static_cast<std::uint8_t>(spill->base),
                        .displacement = spill->offset,
                        .access = access | (spill->store ? 0U : 0x0040'0000U),
                    }};
            }
        }
        namespace forms = jit::sme_forms;
        const auto* row =
            detail::decode_sme(word, implemented_sme_features(host), host.sme_svl_bytes);
        if (row == nullptr || !jit::implements_sme_row(*row) ||
            !detail::sme_mode_permits(*row, streaming, (sme_mode & svcr_za) != 0U))
            return std::nullopt;
        if (row->form == forms::rdsvl || row->form == forms::addsvl || row->form == forms::addspl) {
            const auto kind =
                row->form == forms::rdsvl ? SystemForm::Kind::svl_read : SystemForm::Kind::svl_add;
            return Decoded{Kind::system, {}, {}, {}, {kind, static_cast<std::uint8_t>(word & 31U)}};
        }
        if (jit::implements_sme_form(row->form))
            return Decoded{Kind::sme_terminal, {},
                {
                    .load = row->form != forms::str_za && row->form != forms::str_zt0,
                }};
        if (!streaming)
            return std::nullopt;
        if (row->memory != 0U) {
            const auto* memory = detail::sme_encoding_memory_of(*row);
            if (memory->shape == detail::SmeMemoryShape::prefetch)
                return Decoded{Kind::hint, {}};
            return Decoded{.kind = Kind::streaming_memory, .shape = {}, .sme_row = row};
        }
        if (row->form == forms::movprfx || row->form == forms::movprfx_predicated)
            return Decoded{.kind = Kind::streaming_movprfx, .shape = {}, .sme_row = row};
        if (jit::plan_sme_row(*row, word))
            return Decoded{.kind = Kind::streaming_data, .shape = {}, .sme_row = row};
        return std::nullopt;
    }
    /* ADR, ADRP. */
    if ((word & 0x1f00'0000U) == 0x1000'0000U)
        return Decoded{Kind::pc_relative, {.rd = z}};
    /* MOVN, MOVZ, MOVK. */
    if ((word & 0x1f80'0000U) == 0x1280'0000U) {
        const unsigned opcode = (word >> 29) & 3U;
        const unsigned half = (word >> 21) & 3U;
        if (opcode == 1U || (!wide(word) && half >= 2U))
            return std::nullopt;
        return data_processing({.rd = z, .rd_read = opcode == 3U});
    }
    /* ADD, ADDS, SUB, SUBS (immediate). */
    if ((word & 0x1f80'0000U) == 0x1100'0000U)
        return data_processing({.rd = (word & 0x2000'0000U) != 0 ? z : s, .rn = s});
    /* (shifted register); ROR is no shift of an add or a subtract. */
    if ((word & 0x1f20'0000U) == 0x0b00'0000U) {
        if (((word >> 22) & 3U) == 3U || (!wide(word) && ((word >> 10) & 32U) != 0))
            return std::nullopt;
        return data_processing({.rd = z, .rn = z, .rm = z});
    }
    /* (extended register); the extend's left shift is at most 4. */
    if ((word & 0x1fe0'0000U) == 0x0b20'0000U) {
        if (((word >> 10) & 7U) > 4U)
            return std::nullopt;
        return data_processing({.rd = (word & 0x2000'0000U) != 0 ? z : s, .rn = s, .rm = z});
    }
    /* ADC, ADCS, SBC, SBCS. */
    if ((word & 0x1fe0'fc00U) == 0x1a00'0000U)
        return data_processing({.rd = z, .rn = z, .rm = z});
    /* AND, ORR, EOR, ANDS (immediate). */
    if ((word & 0x1f80'0000U) == 0x1200'0000U) {
        if (!detail::decode_logical_immediate(
                wide(word), (word >> 22) & 1U, (word >> 16) & 63U, (word >> 10) & 63U))
            return std::nullopt;
        return data_processing({.rd = ((word >> 29) & 3U) == 3U ? z : s, .rn = z});
    }
    /* SBFM, BFM, UBFM. */
    if ((word & 0x1f80'0000U) == 0x1300'0000U) {
        const bool is_wide = wide(word);
        const unsigned opcode = (word >> 29) & 3U;
        const unsigned n = (word >> 22) & 1U;
        const unsigned rotate = (word >> 16) & 63U;
        const unsigned imms = (word >> 10) & 63U;
        if (opcode == 3U || n != static_cast<unsigned>(is_wide) ||
            (!is_wide && ((rotate | imms) & 32U) != 0) ||
            !detail::decode_bit_masks(is_wide, n, rotate, imms, false))
            return std::nullopt;
        return data_processing({.rd = z, .rn = z, .rd_read = opcode == 1U});
    }
    /* EXTR. */
    if ((word & 0x1f80'0000U) == 0x1380'0000U) {
        const bool is_wide = wide(word);
        if (((word >> 29) & 3U) != 0U || (word & 0x0020'0000U) != 0U ||
            ((word >> 22) & 1U) != static_cast<unsigned>(is_wide) ||
            (!is_wide && ((word >> 10) & 32U) != 0U))
            return std::nullopt;
        return data_processing({.rd = z, .rn = z, .rm = z});
    }
    /* AND, BIC, ORR, ORN, EOR, EON, ANDS, BICS (shifted register). */
    if ((word & 0x1f00'0000U) == 0x0a00'0000U) {
        if (!wide(word) && ((word >> 10) & 32U) != 0)
            return std::nullopt;
        return data_processing({.rd = z, .rn = z, .rm = z});
    }
    /* CSEL, CSINC, CSINV, CSNEG. */
    if ((word & 0x3fe0'0000U) == 0x1a80'0000U) {
        if ((word & 0x0000'0800U) != 0)
            return std::nullopt;
        return data_processing({.rd = z, .rn = z, .rm = z});
    }
    /* CCMN, CCMP: the second operand is an immediate in the form with bit
	 * 11, and the low nibble the flags to set, not a register. */
    if ((word & 0x3fe0'0000U) == 0x3a40'0000U) {
        if ((word & 0x0000'0410U) != 0)
            return std::nullopt;
        return data_processing({.rn = z, .rm = (word & 0x0800U) != 0 ? Role::none : z});
    }
    /* MADD, MSUB, SMADDL, SMSUBL, UMADDL, UMSUBL, SMULH, UMULH. */
    if ((word & 0x1f00'0000U) == 0x1b00'0000U) {
        const unsigned operation = (word >> 21) & 7U;
        if (((word >> 29) & 3U) != 0U || (operation != 0U && !wide(word)) ||
            (operation != 0U && operation != 1U && operation != 2U && operation != 5U &&
                operation != 6U))
            return std::nullopt;
        if ((operation == 2U || operation == 6U) &&
            (((word >> 10) & 31U) != 31U || (word & 0x8000U) != 0U))
            return std::nullopt;
        return data_processing({.rd = z, .rn = z, .rm = z, .ra = z});
    }
    /* UDIV, SDIV, LSLV, LSRV, ASRV, RORV. */
    switch (word & 0x7fe0'fc00U) {
    case 0x1ac0'0800U:
    case 0x1ac0'0c00U:
    case 0x1ac0'2000U:
    case 0x1ac0'2400U:
    case 0x1ac0'2800U:
    case 0x1ac0'2c00U:
        return data_processing({.rd = z, .rn = z, .rm = z});
    default:
        break;
    }
    /* CRC32{B,H,W,X} and CRC32C{B,H,W,X}: the host's own word, where the host
	 * has the extension. The X forms are the ones with sf set, and the
	 * others with it are reserved. */
    if ((word & 0x7fe0'e000U) == 0x1ac0'4000U) {
        if (!host.crc32 || wide(word) != (((word >> 10) & 3U) == 3U))
            return std::nullopt;
        return data_processing({.rd = z, .rn = z, .rm = z});
    }
    /* FEAT_FlagM and FlagM2: CFINV, RMIF, SETF8 and SETF16, and AXFLAG and
	 * XAFLAG. A unit holds the guest's NZCV in the host's, so the host's own
	 * word is the guest's, with the register of RMIF and SETF substituted.
	 * The virtual CPU requires the corresponding host feature. */
    if (word == 0xd500'401fU)
        return host.has(ArmFeature::flag_m) ? data_processing({}) : std::nullopt;
    /* The guest is told of FlagM2 only with FlagM (ID_AA64ISAR0.TS is 2
	 * only where FlagM is), so AXFLAG and XAFLAG need both bits. */
    if (word == 0xd500'403fU || word == 0xd500'405fU)
        return host.has(ArmFeature::flag_m) && host.has(ArmFeature::flag_m2) ? data_processing({})
                                                                             : std::nullopt;
    if ((word & 0xffe0'7c10U) == 0xba00'0400U || (word & 0xffff'bc1fU) == 0x3a00'080dU)
        return host.has(ArmFeature::flag_m) ? data_processing({.rn = z}) : std::nullopt;
    /* FEAT_CSSC: CTZ, CNT and ABS, and SMAX, UMAX, SMIN and UMIN (register and
	 * immediate forms). The host's own word where the host has the extension,
	 * with the registers substituted; otherwise the lowering of v2_cssc.hpp. */
    if (const auto form = decode_cssc(word)) {
        const bool two_sources = !form->immediate && (word & 0x7fe0'f000U) == 0x1ac0'6000U;
        const Shape shape{.rd = z, .rn = z, .rm = two_sources ? z : Role::none};
        if (host.cssc)
            return data_processing(shape);
        return Decoded{Kind::cssc, shape, {}, {}, {}, *form};
    }
    /* RBIT, REV16, REV32, REV, CLZ, CLS. */
    if ((word & 0x7fff'8000U) == 0x5ac0'0000U) {
        const unsigned operation = (word >> 10) & 31U;
        if (operation > 5U || (operation == 3U && !wide(word)))
            return std::nullopt;
        return data_processing({.rd = z, .rn = z});
    }
    /* B, BL. */
    if ((word & 0x7c00'0000U) == 0x1400'0000U)
        return Decoded{(word & 0x8000'0000U) != 0 ? Kind::branch_link : Kind::branch, {}};
    /* B.cond and BC.cond have the same condition and target. */
    if ((word & 0xff00'0000U) == 0x5400'0000U)
        return Decoded{Kind::branch_conditional, {}};
    /* CBZ, CBNZ. */
    if ((word & 0x7e00'0000U) == 0x3400'0000U)
        return Decoded{Kind::compare_branch, {.rn = z}};
    /* TBZ, TBNZ. */
    if ((word & 0x7e00'0000U) == 0x3600'0000U)
        return Decoded{Kind::test_branch, {.rn = z}};
    /* Disabled-key branches share the plain branch exits. */
    const auto plain = detail::plain_pauth_branch(word);
    if (plain != word)
        return Decoded{
            .kind = (plain & 0xffff'fc1fU) == 0xd63f'0000U ? Kind::branch_register_link
                                                           : Kind::branch_register,
            .shape = {.rn = z},
            .equivalent = plain,
        };
    /* BR, RET; BLR. */
    if ((word & 0xffff'fc1fU) == 0xd61f'0000U || (word & 0xffff'fc1fU) == 0xd65f'0000U)
        return Decoded{Kind::branch_register, {.rn = z}};
    if ((word & 0xffff'fc1fU) == 0xd63f'0000U)
        return Decoded{Kind::branch_register_link, {.rn = z}};
    if (detail::disabled_pauth_data(word))
        return Decoded{Kind::hint, {}};
    if (detail::is_pacga(word))
        return Decoded{Kind::pacga, {.rd = z, .rn = z, .rm = s}};
    if (detail::is_xpac(word) || word == detail::xpaclri)
        return Decoded{Kind::xpac, {.rd = z, .rd_read = true}};
    /* HINT #imm7: NOP, YIELD, WFE, WFI, SEV, SEVL, the pointer-authentication
	 * and branch-target hints (PACIASP, AUTIASP, BTI) and every other
	 * immediate. Address keys are disabled and BTI is absent. */
    /* The extended hint space is also a NOP in the virtual CPU profile. */
    if ((word & 0xffff'f01fU) == 0xd503'201fU || (word & 0xffd8'f000U) == 0xd500'2000U)
        return Decoded{Kind::hint, {}};
    /* PRFM (literal, unsigned offset, register offset with a valid extend)
	 * and PRFUM: prefetches never fault and write no register, so they do
	 * nothing here. The prefetch
	 * operation in Rt is any value. */
    if ((word & 0xff00'0000U) == 0xd800'0000U || (word & 0xffc0'0000U) == 0xf980'0000U ||
        (word & 0xffe0'0c00U) == 0xf880'0000U ||
        ((word & 0xffe0'0c00U) == 0xf8a0'0800U && (word & 0x4000U) != 0U))
        return Decoded{Kind::hint, {}};
    /* FEAT_MOPS: the main stage does nothing; the prologue and epilogue
	 * use the helper. */
    if (MopsStage stage; decode_mops_stage(word, stage))
        return stage == MopsStage::main ? Decoded{Kind::hint, {}} : Decoded{Kind::mops_end, {}};
    /* LDXR, STXR and the other exclusives that no run fuses, and CASP. */
    if (is_deferred_exclusive(word))
        return Decoded{Kind::exclusive, {}};
    /* Barriers and the system registers v2 lowers. */
    if (const auto form = decode_system(word, sme_mode))
        return Decoded{form->ends_unit() ? Kind::system_end : Kind::system, {}, {}, {}, *form};
    /* Integer loads and stores. */
    if (const auto form = decode_memory(word))
        return Decoded{Kind::memory, {}, *form};
    /* Floating-point and Advanced SIMD data processing. */
    if (const auto form = decode_fp(word, host))
        return Decoded{Kind::fp_data, {}, {}, *form};
    return std::nullopt;
}

[[nodiscard]] constexpr bool is_branch(Kind kind) noexcept {
    return kind != Kind::data_processing && kind != Kind::pc_relative && kind != Kind::memory &&
        kind != Kind::sm0_spill && kind != Kind::streaming_data &&
        kind != Kind::streaming_movprfx && kind != Kind::streaming_memory &&
        kind != Kind::streaming_fp_memory && kind != Kind::fp_data && kind != Kind::cssc &&
        kind != Kind::system && kind != Kind::hint && kind != Kind::pacga && kind != Kind::xpac;
}

/* B.cond, CBZ, CBNZ, TBZ and TBNZ: a unit goes on past them. */
[[nodiscard]] constexpr bool is_conditional(Kind kind) noexcept {
    return kind == Kind::branch_conditional || kind == Kind::compare_branch ||
        kind == Kind::test_branch;
}

/* B.cond with the condition AL or NV: taken whatever the flags, so the unit
 * ends after it as it does after B. */
[[nodiscard]] constexpr bool always_taken(std::uint32_t word) noexcept {
    return (word & 0xff00'0000U) == 0x5400'0000U && (word & 14U) == 14U;
}

/* The conditional branches a unit takes: the unit ends after the last, so
 * that it has at most this many exits that leave on a taken branch. */
inline constexpr std::size_t maximum_unit_conditionals = 6;

/* The guest registers that live in the frame (x18, x23-x29). */
[[nodiscard]] constexpr bool is_virtual(unsigned guest) noexcept {
    return guest != 31U && !guest_in_host(guest);
}

/* The host registers of the words a lowering rewrites. */
class Substitution final {
public:
    explicit Substitution(UnitBuilder& unit) noexcept : unit_{unit} {}

    /* The host register a source field of the guest word names: the
	 * stack pointer or the zero register for 31 by the field's role, the
	 * pinned register, or a scratch that holds the frame's value. */
    [[nodiscard]] unsigned source(Role role, unsigned field) noexcept {
        if (role == Role::none)
            return field;
        if (field == 31U)
            return role == Role::stack ? host_guest_sp : host_zero;
        if (!is_virtual(field))
            return field;
        for (unsigned index = 0; index < loaded_; ++index)
            if (loaded_guest_[index] == field)
                return scratch0 + index;
        if (loaded_ == scratch_count) {
            overflow_ = true;
            return scratch0;
        }
        loaded_guest_[loaded_] = field;
        unit_.load_guest(scratch0 + loaded_, field);
        return scratch0 + loaded_++;
    }

    /* The host register a destination field is computed in: a virtual
	 * register is computed in the scratch that held its old value when the
	 * word reads it, else in the first scratch, and written back by
	 * store(). */
    [[nodiscard]] unsigned destination(Role role, unsigned field, bool read) noexcept {
        if (read || role == Role::none)
            return source(role, field);
        if (field != 31U && is_virtual(field))
            return scratch0;
        return source(role, field);
    }

    void store(Role role, unsigned field, unsigned host) noexcept {
        if (role != Role::none && field != 31U && is_virtual(field))
            unit_.store_guest(host, field);
    }

    [[nodiscard]] bool overflowed() const noexcept {
        return overflow_;
    }

private:
    UnitBuilder& unit_;
    std::array<unsigned, scratch_count> loaded_guest_{};
    unsigned loaded_{};
    bool overflow_{};
};

[[nodiscard]] constexpr std::uint32_t with_field(
    std::uint32_t word, unsigned shift, unsigned host) noexcept {
    return (word & ~(31U << shift)) | (host << shift);
}

void lower_data_processing(UnitBuilder& unit, std::uint32_t word, const Shape& shape) noexcept {
    Substitution registers{unit};
    const unsigned rd = word & 31U;
    const unsigned rn = (word >> 5) & 31U;
    const unsigned ra = (word >> 10) & 31U;
    const unsigned rm = (word >> 16) & 31U;
    const auto host_rd = registers.destination(shape.rd, rd, shape.rd_read);
    const auto host_rn = registers.source(shape.rn, rn);
    const auto host_rm = registers.source(shape.rm, rm);
    const auto host_ra = registers.source(shape.ra, ra);
    if (registers.overflowed()) {
        /* Four distinct virtual sources do not exist in any form. */
        unit.fail();
        return;
    }
    auto native = word;
    if (shape.rd != Role::none)
        native = with_field(native, 0, host_rd);
    if (shape.rn != Role::none)
        native = with_field(native, 5, host_rn);
    if (shape.ra != Role::none)
        native = with_field(native, 10, host_ra);
    if (shape.rm != Role::none)
        native = with_field(native, 16, host_rm);
    unit.emit(native);
    registers.store(shape.rd, rd, host_rd);
}

void lower_sme_terminal(
    UnitBuilder& unit, std::uint32_t word, std::uint32_t index, bool store) noexcept {
    const auto leave = unit.emit_forward(encode::branch, FixupKind::branch26);
    const SiteRecord site{
        .instruction = word,
        .index = static_cast<std::uint8_t>(index),
        .helper = Helper::sme_memory,
        .terminal_only = true,
    };
    unit.add_site(static_cast<std::uint16_t>(leave), no_word, site);
    /* The helper publishes its own writes inside the dispatch publication. */
    if (store)
        unit.note_store(index);
}

void lower_streaming_data(UnitBuilder& unit, const jit::StreamingWord& plan) noexcept {
    Substitution registers{unit};
    auto word = plan.word;
    /* Scalar INC/DEC, the saturating count forms, and CLASTA/CLASTB
	 * read Rd implicitly. Length adds have a separate source field. */
    const bool reads_destination = (word & 0xff30'f800U) == 0x0430'e000U || // INC/DEC B/H/W/D
        (word & 0xff20'f000U) == 0x0420'f000U || // SQ/UQ INC/DEC B/H/W/D
        (word & 0xff38'f000U) == 0x2528'8000U || // (SQ/UQ) INCP/DECP
        (word & 0xff3e'e000U) == 0x0530'a000U;   // CLASTA/CLASTB
    for (unsigned i = 0; i < plan.gpr_count; ++i) {
        const auto& reg = plan.gprs[i];
        const auto role = reg.stack_pointer ? Role::stack : Role::zero;
        const auto host = reg.destination
            ? registers.destination(role, reg.guest, reads_destination)
            : registers.source(role, reg.guest);
        word = with_field(word, reg.low, host);
    }
    /* A slice names W12-W15, which already hold the matching guest GPRs. */
    if (registers.overflowed()) {
        unit.fail();
        return;
    }
    const auto commit = [&] {
        for (unsigned i = 0; i < plan.gpr_count; ++i) {
            const auto& reg = plan.gprs[i];
            if (reg.destination) {
                const auto role = reg.stack_pointer ? Role::stack : Role::zero;
                registers.store(role, reg.guest, (word >> reg.low) & 31U);
                if (role == Role::stack && reg.guest == 31U)
                    unit.forget_sp();
            }
        }
    };
    if (!plan.raises) {
        unit.emit(word);
        commit();
        return;
    }
    /* FP-raising words have at most one GPR operand, so scratch0 holds
	 * any substituted operand and scratch1 and scratch2 are free. */
    if (plan.gpr_count > 1U) {
        unit.fail();
        return;
    }
    using Saved = jit::StreamingWord::Saved;
    const bool predicate = plan.saved == Saved::p;
    const auto save_register = [&](bool load) {
        unit.emit(encode::load_x(scratch2, 31, UML_V2_SLOT_CPU));
        unit.emit(encode::load_x(scratch2, scratch2, offsetof(CpuState, sme_registers)));
        /* Predicate storage starts at 32 * SVL. Its own scaled
		 * immediate counts SVL / 8, so advance by 16 * SVL first. */
        const unsigned offset = plan.saved_register + (predicate ? 128U : 0U);
        if (predicate)
            unit.emit(0x0420'5800U | (scratch2 << 16) | (16U << 5) | scratch2);
        const auto op = (predicate ? 0xe580'0000U : 0xe580'4000U) ^ (load ? 0x6000'0000U : 0U);
        unit.emit(op | ((offset >> 3) << 16) | ((offset & 7U) << 10) | (scratch2 << 5) |
            plan.saved_register);
    };
    if (plan.saved != Saved::none)
        save_register(false);
    if (plan.reads_flags) {
        unit.emit(0xd53b'4200U | scratch1); // MRS NZCV
        unit.emit(encode::store_x(scratch1, 31, UML_V2_SLOT_SPILL));
    }
    const auto retry = unit.here();
    unit.emit(0xd51b'443fU); // MSR FPSR, XZR
    unit.emit(word);
    unit.emit(0xd53b'4420U | scratch1); // MRS FPSR
    /* XNU resets FPSR while running SM=1. QC marks an interruption:
	 * no FP-raising instruction in this path sets it itself. */
    const auto done = unit.emit_forward(encode::test_bit_zero_w(scratch1, 27), FixupKind::test14);
    if (plan.saved != Saved::none)
        save_register(true);
    if (plan.reads_flags) {
        unit.emit(encode::load_x(scratch1, 31, UML_V2_SLOT_SPILL));
        unit.emit(0xd51b'4200U | scratch1); // MSR NZCV
    }
    unit.branch_back(retry);
    unit.bind_forward(done);
    commit();
    unit.emit(encode::load_x(scratch2, 31, UML_V2_SLOT_CPU));
    unit.emit(encode::load_w(scratch0, scratch2, offsetof(CpuState, fpsr)));
    unit.emit(0x2a00'0000U | (scratch1 << 16) | (scratch0 << 5) | scratch0); // ORR W
    unit.emit(encode::store_w(scratch0, scratch2, offsetof(CpuState, fpsr)));
}

void lower_streaming_memory(UnitBuilder& unit, std::uint32_t word, const detail::SmeEncoding& row,
    std::uint32_t index) noexcept {
    const auto& memory = *detail::sme_encoding_memory_of(row);
    const auto* operands = detail::sme_encoding_operands_of(row);
    const auto& base = operands[memory.base_operand];
    const auto* offset =
        memory.index_operand == detail::sme_no_operand ? nullptr : &operands[memory.index_operand];
    const bool store = memory.direction == detail::SmeMemoryDirection::store;
    /* A predicate's active lanes determine the writes a peer reservation
	 * sees. The helper publishes their ranges individually. */
    if (store && unit.tracking()) {
        lower_sme_terminal(unit, word, index, true);
        return;
    }
    if (!jit::sme_operand_single_field(base, 5) ||
        (offset != nullptr && !jit::sme_operand_single_field(*offset, 5))) {
        unit.fail();
        return;
    }
    const auto svl = ::uml::cpu::host_capabilities().sme_svl_bytes;
    const auto span = jit::sme_memory_span(memory, word, svl);
    const auto rn = detail::sme_operand_number(base, word);
    const bool sp_base = rn == 31U;
    const auto sp_branch = sp_base && !unit.sp_proven()
        ? static_cast<std::uint16_t>(probe::emit_sp_check(unit))
        : no_word;
    if (sp_base)
        unit.prove_sp();
    const auto base_reg = probe::address_register(unit, rn, scratch0);
    if (memory.offset == detail::SmeAddressOffset::register_element) {
        const auto rm = detail::sme_operand_number(*offset, word);
        if (rm == 31U) {
            probe::emit_address(unit, base_reg, 0);
        } else {
            const auto offset_reg = probe::address_register(unit, rm, scratch1);
            unit.emit(encode::add_shifted(
                scratch0, base_reg, offset_reg, std::countr_zero(memory.msize / 8U)));
            if (unit.tbi())
                unit.emit(encode::ubfx(scratch0, scratch0, 0, 56));
        }
    } else {
        const auto displacement = jit::sme_memory_offset(memory, word, svl, 0);
        probe::emit_address(unit, base_reg, static_cast<std::int64_t>(displacement));
    }
    const auto miss = static_cast<std::uint16_t>(
        probe::emit_probe(unit, store, static_cast<unsigned>(span), span == 1));
    const auto resume = static_cast<std::uint16_t>(unit.here());
    unit.emit(encode::add_shifted(scratch0, scratch0, scratch2, 0));
    auto native = with_field(word, base.segments[0].low, scratch0);
    for (unsigned i = 0; i < memory.immediate_segment_count; ++i) {
        const auto& segment = memory.immediate[i];
        native &= ~(((1U << segment.width) - 1U) << segment.low);
    }
    if (offset != nullptr) {
        /* ZA slice uses XZR. SVE scalar-plus-scalar excludes that
		 * encoding and instead gets a zeroed scratch register. */
        const bool za = memory.shape == detail::SmeMemoryShape::za_slice;
        if (!za)
            unit.load_constant(scratch1, 0);
        native = with_field(native, offset->segments[0].low, za ? 31U : scratch1);
    }
    unit.emit(native);
    const SiteRecord site{
        .resume_word = resume,
        .instruction = word,
        .index = static_cast<std::uint8_t>(index),
        .helper = Helper::sme_memory,
        .write = store,
        .sp_base = sp_base,
        .span = static_cast<std::uint16_t>(span),
    };
    unit.add_site(miss, sp_branch, site);
    if (store)
        unit.note_store(index);
}

/* Hints are NOPs except for YIELD, DGH, CSDB and CLRBHB, which run as
 * host instructions. A prefetch (decode) is a NOP, whatever bits 11:5 of its
 * word are: only a word of the HINT space has an immediate. */
void lower_hint(UnitBuilder& unit, std::uint32_t word) noexcept {
    const unsigned immediate = (word >> 5) & 0x7fU;
    const bool native = (word & 0xffff'f01fU) == 0xd503'201fU &&
        (immediate == 1U || immediate == 6U || immediate == 20U || immediate == 22U);
    unit.emit(native ? word : encode::nop);
}

void lower_pacga(UnitBuilder& unit, std::uint32_t word) noexcept {
    const unsigned rd = word & 31U;
    if (rd == 31U)
        return;
    unsigned rn = (word >> 5) & 31U;
    unsigned rm = (word >> 16) & 31U;
    if (is_virtual(rn)) {
        unit.load_guest(scratch0, rn);
        rn = scratch0;
    }
    if (rm == 31U) {
        rm = host_guest_sp;
    } else if (is_virtual(rm)) {
        unit.load_guest(scratch1, rm);
        rm = scratch1;
    }
    const auto load_key_half = [&](unsigned bytes_before_vectors) {
        unit.emit(encode::load_sp(scratch2, UML_V2_SLOT_CPU));
        unit.emit(encode::load_x(scratch2, scratch2, offsetof(CpuState, deferred_vectors)));
        /* An engine state without a saved task image uses a zero key. */
        unit.emit(0xb400'0040U | scratch2); // CBZ +8
        unit.emit(0xf840'0000U | ((512U - bytes_before_vectors) << 12U) | (scratch2 << 5U) |
            scratch2); // LDUR X
    };
    load_key_half(UML_ARM64_PACGA_KEY_BEFORE_VECTORS);
    unit.emit(encode::eor_shifted_right(scratch0, rn, scratch2, 0));
    load_key_half(UML_ARM64_PACGA_KEY_BEFORE_VECTORS - sizeof(std::uint64_t));
    unit.emit(encode::eor_shifted_right(scratch1, rm, scratch2, 0));
    /* Match the data-only gadget: mix the keyed modifier into the keyed
	 * input, multiply, then fold the high bits back before truncating. */
    unit.emit(
        0x93c0'0000U | (scratch1 << 16U) | (17U << 10U) | (scratch1 << 5U) | scratch1); // ROR #17
    unit.emit(encode::add_shifted(scratch0, scratch0, scratch1, 0));
    unit.emit(encode::eor_shifted_right(scratch0, scratch0, scratch0, 29));
    unit.load_constant(scratch2, UML_ARM64_PACGA_MULTIPLIER);
    unit.emit(0x9b00'7c00U | (scratch2 << 16U) | (scratch0 << 5U) | scratch0); // MUL
    unit.emit(encode::eor_shifted_right(scratch0, scratch0, scratch0, 27));
    const unsigned destination = guest_in_host(rd) ? rd : scratch0;
    unit.emit(0x9260'7c00U | (scratch0 << 5U) | destination);
    if (!guest_in_host(rd))
        unit.store_guest(destination, rd);
}

void lower_xpac(UnitBuilder& unit, std::uint32_t word) noexcept {
    const unsigned rd = word == detail::xpaclri ? 30U : word & 31U;
    if (rd == 31U)
        return;
    const unsigned target = guest_in_host(rd) ? rd : scratch0;
    if (!guest_in_host(rd))
        unit.load_guest(target, rd);
    const bool data_tbi = word != detail::xpaclri && (word & 0x400U) != 0 && unit.tbi();
    const unsigned top = data_tbi ? 56U : 64U;
    unit.emit(0x9340'0000U | (detail::pac_range_bit << 16U) | (detail::pac_range_bit << 10U) |
        (target << 5U) | scratch1);
    unit.emit(0xb340'0000U | ((64U - detail::pac_address_bits) << 16U) |
        ((top - detail::pac_address_bits - 1U) << 10U) | (scratch1 << 5U) | target);
    if (!guest_in_host(rd))
        unit.store_guest(target, rd);
}

void lower_pc_relative(UnitBuilder& unit, std::uint32_t word, std::uint64_t pc) noexcept {
    const unsigned rd = word & 31U;
    /* The unit's PC is its key, so the address is a constant. */
    const auto immediate =
        detail::sign_extend(((word >> 5) & 0x7ffffU) << 2 | ((word >> 29) & 3U), 21);
    const std::uint64_t value = (word & 0x8000'0000U) != 0
        ? (pc & ~std::uint64_t{0xfff}) + static_cast<std::uint64_t>(immediate * 4096)
        : pc + static_cast<std::uint64_t>(immediate);
    if (rd == 31U)
        return;
    if (is_virtual(rd)) {
        unit.load_constant(scratch0, value);
        unit.store_guest(scratch0, rd);
        return;
    }
    unit.load_constant(rd, value);
}

/* A conditional branch whose host word takes the displacement from a fixup,
 * to the exit of its taken side after the exit of its other. */
void lower_conditional_exits(UnitBuilder& unit, std::uint32_t native, FixupKind kind,
    std::uint32_t index, std::uint64_t pc, std::uint64_t target) noexcept {
    const auto taken = unit.emit_forward(native, kind);
    unit.link_exit(ExitKind::end, index, pc + 4U);
    unit.bind_forward(taken);
    unit.link_exit(ExitKind::conditional, index, target);
}

void lower_branch(
    UnitBuilder& unit, std::uint32_t word, const Decoded& decoded, std::uint32_t index) noexcept {
    const std::uint64_t pc = unit.pc() + 4U * std::uint64_t{index};
    switch (decoded.kind) {
    case Kind::branch:
    case Kind::branch_link: {
        const auto target =
            pc + static_cast<std::uint64_t>(detail::sign_extend(word & 0x03ff'ffffU, 26) * 4);
        if (decoded.kind == Kind::branch_link)
            unit.load_constant(30, pc + 4U);
        unit.link_exit(ExitKind::end, index, target);
        return;
    }
    case Kind::branch_conditional:
    case Kind::compare_branch:
    case Kind::test_branch:
        /* lower_conditional, which knows what comes after. */
        break;
    case Kind::branch_register:
    case Kind::branch_register_link: {
        const unsigned rn = (word >> 5) & 31U;
        const bool links = decoded.kind == Kind::branch_register_link;
        /* A target in a host register that BLR leaves alone is probed in
		 * the table of indirect targets, in place; any other is moved to
		 * scratch0 first (it is read before BLR writes the link register)
		 * and probed there. XZR is the target 0, which no entry names: it
		 * leaves for the dispatcher. */
        if (guest_in_host(rn) && !(links && rn == 30U)) {
            if (links)
                unit.load_constant(30, pc + 4U);
            unit.exit_indirect(ExitKind::end, index, rn);
            return;
        }
        if (rn == 31U)
            unit.emit(encode::move_x(scratch0, 31));
        else if (is_virtual(rn))
            unit.load_guest(scratch0, rn);
        else
            unit.emit(encode::move_x(scratch0, rn));
        if (decoded.kind == Kind::branch_register_link)
            unit.load_constant(30, pc + 4U);
        if (rn == 31U)
            unit.exit_register(ExitKind::end, index);
        else
            unit.exit_indirect(ExitKind::end, index, scratch0);
        return;
    }
    case Kind::data_processing:
    case Kind::pc_relative:
    case Kind::memory:
    case Kind::sm0_spill:
    case Kind::sme_terminal:
    case Kind::streaming_data:
    case Kind::streaming_movprfx:
    case Kind::streaming_memory:
    case Kind::streaming_fp_memory:
    case Kind::illegal:
    case Kind::fp_data:
    case Kind::cssc:
    case Kind::system:
    case Kind::hint:
    case Kind::pacga:
    case Kind::xpac:
    case Kind::system_end:
    case Kind::mops_end:
    case Kind::exclusive:
    case Kind::unlowered:
        break;
    }
    unit.fail();
}

/* The guest instruction a conditional branch at `index` goes to, if it is one
 * of the unit's own at or before it, which makes the branch a back-edge. */
[[nodiscard]] std::optional<std::uint32_t> back_target(
    std::uint32_t word, std::uint32_t index) noexcept {
    std::int64_t displacement;
    if ((word & 0xff00'0000U) == 0x5400'0000U || (word & 0x7e00'0000U) == 0x3400'0000U)
        displacement = detail::sign_extend((word >> 5) & 0x7ffffU, 19);
    else if ((word & 0x7e00'0000U) == 0x3600'0000U)
        displacement = detail::sign_extend((word >> 5) & 0x3fffU, 14);
    else
        return std::nullopt;
    if (always_taken(word) || displacement > 0 ||
        static_cast<std::int64_t>(index) + displacement < 0)
        return std::nullopt;
    return static_cast<std::uint32_t>(static_cast<std::int64_t>(index) + displacement);
}

/* A conditional branch of a unit: the taken side leaves the unit, or goes
 * back to the instruction `back` of it (UnitPlan::no_back_edge: it does not),
 * and the unit goes on when it is not taken. At the unit's end both sides
 * leave. */
void lower_conditional(UnitBuilder& unit, std::uint32_t word, const Decoded& decoded,
    std::uint32_t index, std::uint8_t back, bool last) noexcept {
    const std::uint64_t pc = unit.pc() + 4U * std::uint64_t{index};
    std::uint32_t native;
    FixupKind kind;
    std::uint64_t target;
    if (decoded.kind == Kind::branch_conditional) {
        target =
            pc + static_cast<std::uint64_t>(detail::sign_extend((word >> 5) & 0x7ffffU, 19) * 4);
        native = 0x5400'0000U | (word & 15U);
        kind = FixupKind::condition19;
    } else {
        Substitution registers{unit};
        const auto host = registers.source(Role::zero, word & 31U);
        if (decoded.kind == Kind::compare_branch) {
            target = pc +
                static_cast<std::uint64_t>(detail::sign_extend((word >> 5) & 0x7ffffU, 19) * 4);
            native = (word & 0xff00'0000U) | host;
            kind = FixupKind::condition19;
        } else {
            target =
                pc + static_cast<std::uint64_t>(detail::sign_extend((word >> 5) & 0x3fffU, 14) * 4);
            native = (word & 0xfff8'0000U) | host;
            kind = FixupKind::test14;
        }
    }
    if (back != UnitPlan::no_back_edge) {
        /* The branch that takes the other side: B.cond with the opposite
		 * condition, CBZ and CBNZ, TBZ and TBNZ differ in one bit. */
        const auto inverse =
            decoded.kind == Kind::branch_conditional ? (native ^ 1U) : (native ^ 0x0100'0000U);
        if (!last)
            unit.note_superblock();
        unit.back_edge(inverse, kind, index, back);
        return;
    }
    if (last || always_taken(word)) {
        lower_conditional_exits(unit, native, kind, index, pc, target);
        return;
    }
    unit.note_superblock();
    unit.conditional_exit(native, kind, index, target);
}

/* Whether the instruction writes the guest's SP, which ends what an earlier
 * test of its alignment proved. */
[[nodiscard]] bool writes_sp(std::uint32_t word, const Decoded& decoded) noexcept {
    switch (decoded.kind) {
    case Kind::data_processing:
        return decoded.shape.rd == Role::stack && (word & 31U) == 31U;
    case Kind::streaming_fp_memory:
    case Kind::memory: {
        using Mode = MemoryForm::Mode;
        return decoded.memory.rn == 31U &&
            (decoded.memory.mode == Mode::pre_index || decoded.memory.mode == Mode::post_index);
    }
    default:
        return false;
    }
}

/* Whether `word` may be one whose lowering holds the guest's vectors or its
 * FP environment (UnitBuilder::note_vectors, note_fp_environment): Advanced
 * SIMD and floating-point data processing, SIMD&FP loads and stores, and the
 * moves of FPCR and FPSR. A unit with such a word keeps the words of the
 * entry's test; a unit whose lowering finds one that this missed is not
 * placed (UnitBuilder::finish). */
[[nodiscard]] constexpr bool may_need_fp(std::uint32_t word) noexcept {
    return ((word >> 25) & 7U) == 7U || (((word >> 25) & 5U) == 4U && (word & (1U << 26)) != 0U) ||
        (word & 0xffdf'ffc0U) == 0xd51b'4400U ||
        ((word & 0x4000U) != 0U && detail::sm0_spill_word(word));
}

/* Records in `plan` what lowering reads of `words`, the words of the unit
 * besides the decodes: whether one may need the vectors, and the back-edges. */
void annotate(UnitPlan& plan, std::span<const std::uint32_t> words) noexcept {
    for (std::uint32_t index = 0; index < words.size(); ++index) {
        if (may_need_fp(words[index]))
            plan.set_may_need_fp();
        plan.set_back_edge(index, back_target(words[index], index));
    }
}

/* The plan of exactly `words`, each decoded, whatever it is. */
void plan_words(std::span<const std::uint32_t> words, bool tracked, std::uint8_t sme_mode,
    UnitPlan& plan) noexcept {
    plan.begin(tracked, sme_mode);
    if (words.size() > UnitPlan::capacity)
        return;
    if (const auto run = decode_exclusive_run(words, tracked); run && run->length == words.size()) {
        plan.set_exclusive(*run);
        annotate(plan, words);
        return;
    }
    const auto& host = ::uml::cpu::host_capabilities();
    for (const auto word : words) {
        if (const auto decoded = decode(word, sme_mode, host))
            plan.push(*decoded);
        else
            plan.push_unlowered();
    }
    annotate(plan, words);
}

} // namespace

bool lowers(std::uint32_t word, std::uint8_t sme_mode) noexcept {
    return decode(word, sme_mode, ::uml::cpu::host_capabilities()).has_value();
}

bool ends_unit(std::uint32_t word) noexcept {
    const auto decoded = decode(word, 0, ::uml::cpu::host_capabilities());
    return decoded && is_branch(decoded->kind) &&
        (!is_conditional(decoded->kind) || always_taken(word));
}

bool is_conditional_branch(std::uint32_t word) noexcept {
    const auto decoded = decode(word, 0, ::uml::cpu::host_capabilities());
    return decoded && is_conditional(decoded->kind);
}

UnitSpan scan_unit(std::span<const std::uint32_t> words, bool tracked, std::uint8_t sme_mode,
    UnitPlan& plan) noexcept {
    plan.begin(tracked, sme_mode);
    /* A load-exclusive that begins an exclusive run is the unit of the run. */
    if (const auto run = decode_exclusive_run(words, tracked)) {
        plan.set_exclusive(*run);
        annotate(plan, words.first(run->length));
        return {run->length};
    }
    const auto& host = ::uml::cpu::host_capabilities();
    std::size_t length = 0;
    std::size_t conditionals = 0;
    while (length < words.size() && length < maximum_unit_instructions) {
        const auto decoded = decode(words[length], sme_mode, host);
        if (!decoded) {
            /* Leave an already lowered prefix intact. A decline at the
			 * entry PC is a terminal unit of its own in the proven modes. */
            if (length == 0) {
                plan.push_unlowered();
                annotate(plan, words.first(1));
                return {1, true};
            }
            break;
        }
        if (decoded->kind == Kind::mops_end) {
            /* A prologue and its main stage and epilogue are one helper
			 * call, which a unit never splits: a prologue whose words the
			 * limit would cut off begins the next unit, where they are
			 * visible. The sequence ends the unit. */
            const auto sequence = mops_sequence_length(words.subspan(length));
            MopsStage stage;
            const bool prologue =
                decode_mops_stage(words[length], stage) && stage == MopsStage::prologue;
            if (length + (prologue ? 3U : sequence) > maximum_unit_instructions && length != 0)
                break;
            /* The sequence's other words are the first word's. */
            plan.push(*decoded);
            for (std::size_t member = 1; member < sequence; ++member)
                plan.push_unlowered();
            annotate(plan, words.first(length + sequence));
            return {length + sequence};
        }
        /* A load-exclusive that follows other words begins the next unit,
		 * where a run of it is found; it is then a unit of its own, the
		 * dispatcher's, when none is. */
        if (decoded->kind == Kind::exclusive && length != 0 && begins_exclusive_run(words[length]))
            break;
        plan.push(*decoded);
        ++length;
        if (!is_branch(decoded->kind))
            continue;
        /* A unit goes on past a conditional branch, up to the sixth. */
        if (!is_conditional(decoded->kind) || always_taken(words[length - 1]) ||
            ++conditionals == maximum_unit_conditionals)
            break;
    }
    annotate(plan, words.first(length));
    return {length};
}

UnitSpan scan_unit(
    std::span<const std::uint32_t> words, bool tracked, std::uint8_t sme_mode) noexcept {
    UnitPlan plan;
    return scan_unit(words, tracked, sme_mode, plan);
}

void lower_unit(
    UnitBuilder& unit, std::span<const std::uint32_t> words, const UnitPlan& plan) noexcept {
    /* The check is for a caller's mistake and does not read the words: that
	 * they are the words the plan decoded is the caller's to keep. A refusal
	 * is a lowering failure, which the executor ends in a fatal event, and
	 * not a unit to lower again or a word to run alone. */
    if (words.size() != unit.length() || plan.count() != words.size() ||
        plan.tracked() != unit.tracking()) {
        unit.fail();
        return;
    }
    /* The test of the dispatch's FP setup follows the charge, in a unit
	 * that may need it. */
    const bool streaming = (plan.sme_mode() & svcr_sm) != 0U;
    if (streaming || plan.may_need_fp())
        unit.reserve_entry_test();
    if (const auto& run = plan.exclusive()) {
        lower_exclusive_run(unit, words, *run);
        unit.finish(streaming);
        return;
    }
    /* An unlinked unit has no back-edge: a branch to an instruction of the
	 * unit leaves for it, as any other taken branch. */
    const auto targets = unit.unlinked() ? 0 : plan.back_edge_targets();
    bool ended = false;
    /* The runs whose span may cross a page end, lowered after the last word. */
    std::array<RunStraddle, maximum_unit_instructions / 2> straddles;
    std::size_t straddle_count = 0;
    for (std::uint32_t index = 0; index < words.size();) {
        unit.begin_instruction(index);
        if ((targets & (std::uint64_t{1} << index)) != 0)
            unit.forget_sp();
        const auto& decoded = plan.decoded(index);
        if (decoded.kind == Kind::unlowered || ended) {
            if (!ended && words.size() == 1) {
                unit.exit(ExitKind::illegal, index);
                ended = true;
                break;
            }
            unit.fail();
            return;
        }
        const auto last = index + 1 == words.size();
        const auto word = decoded.equivalent != 0U ? decoded.equivalent : words[index];
        switch (decoded.kind) {
        case Kind::data_processing:
            lower_data_processing(unit, word, decoded.shape);
            break;
        case Kind::pc_relative:
            lower_pc_relative(unit, words[index], unit.pc() + 4U * std::uint64_t{index});
            break;
        case Kind::memory: {
            /* The accesses of the next instructions that one probe
			 * serves: a branch target begins a run, never joins one. */
            std::array<RunMember, maximum_run> run;
            std::size_t available = 0;
            run[available++] = {words[index], decoded.memory, index};
            while (available < maximum_run && index + available < words.size() &&
                (targets & (std::uint64_t{1} << (index + available))) == 0) {
                const auto& next = plan.decoded(index + available);
                if (next.kind != Kind::memory)
                    break;
                run[available] = {words[index + available], next.memory,
                    static_cast<std::uint32_t>(index + available)};
                ++available;
            }
            /* A tracked unit records each store at its own instruction's
			 * index, which a run of stores behind one probe does not. */
            const auto shared = unit.tracking() && !run[0].form.load
                ? std::size_t{1}
                : run_length(std::span<const RunMember>{run.data(), available});
            if (shared >= 2) {
                if (const auto straddle =
                        lower_run(unit, std::span<const RunMember>{run.data(), shared}))
                    straddles[straddle_count++] = *straddle;
                for (std::size_t member = 1; member < shared; ++member)
                    unit.begin_instruction(static_cast<std::uint32_t>(index + member));
                index += static_cast<std::uint32_t>(shared);
                continue;
            }
            lower_memory(unit, words[index], decoded.memory, index);
            break;
        }
        case Kind::sm0_spill:
            lower_memory(unit, words[index], decoded.memory, index);
            break;
        case Kind::sme_terminal:
            lower_sme_terminal(unit, word, index, !decoded.memory.load);
            ended = true;
            break;
        case Kind::streaming_movprfx:
            for (const auto native : jit::streaming_movprfx(
                     word, decoded.sme_row->form == jit::sme_forms::movprfx_predicated))
                if (native != 0U)
                    unit.emit(native);
            break;
        case Kind::streaming_data: {
            const auto streaming_plan = decoded.sme_row ? jit::plan_sme_row(*decoded.sme_row, word)
                                                        : jit::plan_streaming_fp_simd(word);
            if (!streaming_plan) {
                unit.fail();
                return;
            }
            lower_streaming_data(unit, *streaming_plan);
            break;
        }
        case Kind::streaming_fp_memory:
            lower_memory(unit, word, decoded.memory, index);
            break;
        case Kind::streaming_memory:
            lower_streaming_memory(unit, word, *decoded.sme_row, index);
            /* A tracked streaming store leaves through the helper.
			 * It can be followed in the unit by a branch that skips it. */
            break;
        case Kind::illegal:
            unit.exit(ExitKind::illegal, index);
            ended = true;
            break;
        case Kind::fp_data:
            lower_fp(unit, words[index], decoded.fp);
            break;
        case Kind::cssc:
            lower_cssc_emulated(unit, words[index], decoded.cssc);
            break;
        case Kind::system:
            lower_system(unit, words[index], decoded.system, index, streaming);
            break;
        case Kind::system_end:
            lower_system(unit, words[index], decoded.system, index, streaming);
            ended = true;
            break;
        case Kind::mops_end: {
            const auto sequence = mops_sequence_length(words.subspan(index));
            if (index + sequence != words.size()) {
                unit.fail();
                return;
            }
            lower_mops(unit, words[index], index, sequence, streaming);
            for (std::size_t member = 1; member < sequence; ++member)
                unit.begin_instruction(static_cast<std::uint32_t>(index + member));
            index += static_cast<std::uint32_t>(sequence);
            ended = true;
            continue;
        }
        case Kind::pacga:
            lower_pacga(unit, word);
            break;
        case Kind::xpac:
            lower_xpac(unit, word);
            break;
        case Kind::hint:
            lower_hint(unit, words[index]);
            break;
        case Kind::exclusive:
            lower_deferred_exclusive(unit, words[index], index);
            ended = true;
            break;
        case Kind::branch_conditional:
        case Kind::compare_branch:
        case Kind::test_branch: {
            const auto back = unit.unlinked() ? UnitPlan::no_back_edge : plan.back_edge(index);
            lower_conditional(unit, words[index], decoded, index, back, last);
            /* The last conditional of a unit that is no back-edge has
			 * left on both sides already. */
            ended = last && back == UnitPlan::no_back_edge;
            break;
        }
        default:
            lower_branch(unit, word, decoded, index);
            ended = true;
            break;
        }
        if (writes_sp(word, decoded))
            unit.forget_sp();
        ++index;
    }
    if (!ended)
        unit.link_exit(ExitKind::end, static_cast<std::uint32_t>(words.size() - 1),
            unit.pc() + 4U * words.size());
    for (std::size_t straddle = 0; straddle < straddle_count; ++straddle)
        lower_straddle(unit, straddles[straddle], words, plan);
    unit.finish(streaming);
}

void lower_unit(
    UnitBuilder& unit, std::span<const std::uint32_t> words, std::uint8_t sme_mode) noexcept {
    UnitPlan plan;
    plan_words(words, unit.tracking(), sme_mode, plan);
    lower_unit(unit, words, plan);
}

} // namespace uml::cpu::arm64::jit::v2
