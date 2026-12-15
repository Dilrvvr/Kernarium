// SPDX-License-Identifier: GPL-2.0-or-later
#include "cpu/arm64/jit/v2/v2_system.hpp"

#include "cpu/arm64/cpu_state.hpp"
#include "cpu/arm64/detail/floating_exception.hpp"
#include "cpu/arm64/detail/instruction_primitives.hpp"
#include "cpu/arm64/floating_controls.hpp"
#include "cpu/arm64/id_registers.hpp"
#include "cpu/arm64/jit/jit_reservation_life.hpp"
#include "cpu/arm64/jit/jit_runtime_contract.hpp"
#include "cpu/arm64/jit/v2/v2_layout.h"
#include "cpu/host_capabilities.hpp"

#include <cstddef>

namespace uml::cpu::arm64::jit::v2 {

namespace {

namespace detail = ::uml::cpu::arm64::detail;
using Kind = SystemForm::Kind;

constexpr unsigned t0 = scratch0;
constexpr unsigned t1 = scratch1;
constexpr unsigned t2 = scratch2;

/* CpuState's fields a system word reads or writes, by their offsets in the
 * frame's CpuState (the unit keeps no register for it). */
constexpr unsigned tls_offset = offsetof(CpuState, tls);
constexpr unsigned fpcr_offset = offsetof(CpuState, fpcr);
constexpr unsigned fpsr_offset = offsetof(CpuState, fpsr);
constexpr unsigned dit_offset = offsetof(CpuState, pstate_dit);
constexpr unsigned daif_offset = offsetof(CpuState, pstate_daif);
constexpr unsigned daif_access_offset = offsetof(CpuState, pstate_daif_access);
static_assert(dit_offset < 4096U && daif_offset < 4096U &&
	      daif_access_offset < 4096U);
constexpr unsigned exclusive_address_offset = offsetof(CpuState, exclusive_address);
constexpr unsigned exclusive_key_offset = offsetof(CpuState, exclusive_key);
constexpr unsigned exclusive_value_offset = offsetof(CpuState, exclusive_value);
constexpr unsigned exclusive_value2_offset = offsetof(CpuState, exclusive_value2);
constexpr unsigned exclusive_version_offset = offsetof(CpuState, exclusive_version);
constexpr unsigned exclusive_size_offset = offsetof(CpuState, exclusive_size);
constexpr unsigned reservation_cleared = reservation_cleared_offset;
static_assert(exclusive_address_offset % 8U == 0U &&
	      exclusive_address_offset < 8U * 4096U &&
	      exclusive_key_offset % 8U == 0U && exclusive_key_offset < 8U * 4096U &&
	      exclusive_value_offset % 8U == 0U &&
	      exclusive_value_offset < 8U * 4096U &&
	      exclusive_value2_offset % 8U == 0U &&
	      exclusive_value2_offset < 8U * 4096U &&
	      exclusive_version_offset % 8U == 0U &&
	      exclusive_version_offset < 8U * 4096U);
static_assert(exclusive_size_offset < 4096U && reservation_cleared < 4096U);
constexpr unsigned code_sequence_offset = offsetof(CpuState, code_sequence);
constexpr unsigned code_sequence_seen_offset =
	offsetof(CpuState, code_sequence_seen);
static_assert(tls_offset % 8U == 0U && tls_offset < 8U * 4096U);
static_assert(fpcr_offset % 4U == 0U && fpcr_offset < 4U * 4096U);
static_assert(fpsr_offset % 4U == 0U && fpsr_offset < 4U * 4096U);
static_assert(code_sequence_offset % 8U == 0U &&
	      code_sequence_offset < 8U * 4096U);
static_assert(code_sequence_seen_offset % 8U == 0U &&
	      code_sequence_seen_offset < 8U * 4096U);
static_assert(UML_V2_SLOT_CPU % 8 == 0);

/* CLREX #imm: the host's CLREX #15 is what a unit runs. */
constexpr std::uint32_t clrex_base = 0xd503'305fU;
constexpr std::uint32_t clrex_host = 0xd503'3f5fU;
constexpr std::uint32_t isb_base = 0xd503'30dfU;
constexpr std::uint32_t dmb_base = 0xd503'30bfU;
constexpr std::uint32_t dsb_base = 0xd503'309fU;
constexpr std::uint32_t sb_word = 0xd503'30ffU;

/* SVC #imm16 (LL = 1) and BRK #imm16 (LL = 0), compared under the mask that
 * leaves the immediate out. */
constexpr std::uint32_t svc_base = 0xd400'0001U;
constexpr std::uint32_t brk_base = 0xd420'0000U;
constexpr std::uint32_t exception_mask = 0xffe0'001fU;

/* The system register words, with Rt cleared. */
constexpr std::uint32_t mrs_tpidr = 0xd53b'd040U;
constexpr std::uint32_t msr_tpidr = 0xd51b'd040U;
constexpr std::uint32_t mrs_tpidrro = 0xd53b'd060U;
constexpr std::uint32_t mrs_dczid = 0xd53b'00e0U;
constexpr std::uint32_t mrs_ctr = 0xd53b'0020U;
constexpr std::uint32_t mrs_fpcr = 0xd53b'4400U;
constexpr std::uint32_t msr_fpcr = 0xd51b'4400U;
constexpr std::uint32_t mrs_fpsr = 0xd53b'4420U;
constexpr std::uint32_t msr_fpsr = 0xd51b'4420U;

/* MRS Xt of CNTFRQ_EL0, CNTVCT_EL0 and CNTVCTSS_EL0, with Rt cleared. */
constexpr std::uint32_t mrs_cntfrq = 0xd53b'e000U;
constexpr std::uint32_t mrs_cntvct = 0xd53b'e040U;
constexpr std::uint32_t mrs_cntvctss = 0xd53b'e0c0U;

/* MRS Xt, DIT and MSR DIT, Xt, with Rt cleared; MSR DIT, #imm, DAIFSet, #imm
 * and DAIFClr, #imm with the immediate (bits 11:8) cleared. */
constexpr std::uint32_t mrs_dit = 0xd53b'42a0U;
constexpr std::uint32_t msr_dit = 0xd51b'42a0U;
constexpr std::uint32_t msr_dit_immediate = 0xd503'405fU;
constexpr std::uint32_t msr_daif_set = 0xd503'40dfU;
constexpr std::uint32_t msr_daif_clear = 0xd503'40ffU;
constexpr std::uint32_t immediate_mask = 0xffff'f0ffU;

/* MRS Xt, NZCV and MSR NZCV, Xt, with Rt cleared. */
constexpr std::uint32_t mrs_nzcv = 0xd53b'4200U;
constexpr std::uint32_t msr_nzcv = 0xd51b'4200U;

/* DC CVAU, DC CVAC and DC CIVAC, Xt, with Rt cleared. */
constexpr std::uint32_t dc_cvac = 0xd50b'7a20U;
constexpr std::uint32_t dc_cvau = 0xd50b'7b20U;
constexpr std::uint32_t dc_civac = 0xd50b'7e20U;

/* IC IVAU, Xt, with Rt cleared. */
constexpr std::uint32_t ic_ivau = 0xd50b'7520U;

/* DCZID_EL0 holds a 64-byte block (the log2 of its words), and CTR_EL0 the
 * guest-visible cache geometry. */
constexpr std::uint64_t dczid_value = 4;
constexpr std::uint64_t ctr_value = 0x8444'8004U;

[[nodiscard]] constexpr bool is_virtual(unsigned guest) noexcept
{
	return guest != 31U && !guest_in_host(guest);
}

/* CpuState's address in scratch0. */
void load_cpu(UnitBuilder &unit) noexcept
{
	unit.emit(encode::load_sp(t0, UML_V2_SLOT_CPU));
}

/* LDRB w[rt], [x[rn], #offset] and STRB w[rt], [x[rn], #offset]. */
[[nodiscard]] constexpr std::uint32_t load_byte(unsigned rt, unsigned rn,
						unsigned offset) noexcept
{
	return 0x3940'0000U | (offset << 10U) | (rn << 5U) | rt;
}

[[nodiscard]] constexpr std::uint32_t store_byte(unsigned rt, unsigned rn,
						 unsigned offset) noexcept
{
	return 0x3900'0000U | (offset << 10U) | (rn << 5U) | rt;
}

/* x[rd] = x[rn] << 24, as UBFM. */
[[nodiscard]] constexpr std::uint32_t shift_left_24(unsigned rd, unsigned rn) noexcept
{
	return 0xd340'0000U | (40U << 16U) | (39U << 10U) | (rn << 5U) | rd;
}

/* x[rd] = value & mask, in scratch2's help; for the 32-bit registers. */
void mask_w(UnitBuilder &unit, unsigned reg, std::uint32_t mask) noexcept
{
	unit.load_constant(t2, mask);
	unit.emit(encode::and_w(reg, reg, t2));
}

/* The host register that holds the guest's source register: the zero
 * register for 31, the pinned register, or scratch1 loaded from the frame. */
[[nodiscard]] unsigned source_register(UnitBuilder &unit, unsigned guest) noexcept
{
	if (guest == 31U)
		return host_zero;
	if (is_virtual(guest)) {
		unit.load_guest(t1, guest);
		return t1;
	}
	return guest;
}

/* The host register a read computes into, and the store after it. */
[[nodiscard]] unsigned destination_register(unsigned guest) noexcept
{
	return is_virtual(guest) ? t1 : guest;
}

void commit(UnitBuilder &unit, unsigned guest) noexcept
{
	if (is_virtual(guest))
		unit.store_guest(t1, guest);
}

} // namespace

std::optional<SystemForm> decode_system(std::uint32_t word, std::uint8_t sme_mode) noexcept
{
	SystemForm form;
	form.rt = static_cast<std::uint8_t>(word & 31U);
	const auto system = word & 0xffff'ffe0U;
	const auto field = (word >> 8) & 15U;
	if (((word & 0xffff'f0ffU) == 0xd503'407fU &&
	     field >= 2U && field <= 7U) ||
	    system == 0xd53b'4240U || system == 0xd51b'4240U ||
	    system == 0xd53b'd0a0U || system == 0xd51b'd0a0U) {
		if (!implements_sme(::uml::cpu::host_capabilities()))
			return std::nullopt;
		switch (system) {
		case 0xd53b'4240U:
			form.kind = SystemForm::Kind::constant_read;
			form.value = sme_mode & svcr_mask;
			break;
		case 0xd53b'd0a0U:
			form.kind = SystemForm::Kind::tpidr2_read;
			break;
		case 0xd51b'd0a0U:
			form.kind = SystemForm::Kind::tpidr2_write;
			break;
		default:
			form.kind = SystemForm::Kind::svcr_write;
			break;
		}
		return form;
	}
	/* UDF #imm16: the permanently undefined space. */
	if ((word & 0xffff'0000U) == 0U) {
		form.kind = Kind::undefined;
		return form;
	}
	/* CLREX, with any immediate. */
	if ((word & 0xffff'f0ffU) == clrex_base) {
		form.kind = Kind::clear_exclusive;
		return form;
	}
	/* DSB, DMB and ISB with any option, and SB. The reserved SB options and
	 * DSB nXS exit as illegal instructions. */
	if ((word & 0xffff'f0ffU) == dsb_base || (word & 0xffff'f0ffU) == dmb_base ||
	    word == sb_word) {
		form.kind = Kind::barrier;
		return form;
	}
	if ((word & 0xffff'f0ffU) == isb_base) {
		form.kind = Kind::code_barrier;
		return form;
	}
	if ((word & exception_mask) == svc_base) {
		form.kind = Kind::supervisor_call;
		return form;
	}
	if ((word & exception_mask) == brk_base) {
		form.kind = Kind::breakpoint;
		return form;
	}
	/* MSR DAIFSet and DAIFClr take any immediate; MSR DIT, #imm needs the
	 * host's FEAT_DIT, as the register forms do. */
	if ((word & immediate_mask) == msr_daif_set ||
	    (word & immediate_mask) == msr_daif_clear) {
		form.kind = (word & immediate_mask) == msr_daif_set ? Kind::daif_set
								    : Kind::daif_clear;
		form.value = (word >> 8) & 15U;
		return form;
	}
	if ((word & immediate_mask) == msr_dit_immediate) {
		if (!::uml::cpu::host_capabilities().has(::uml::cpu::ArmFeature::dit))
			return std::nullopt;
		form.kind = Kind::dit_immediate;
		form.value = (word >> 8) & 1U;
		return form;
	}
	switch (word & 0xffff'ffe0U) {
	case mrs_cntfrq:
	case mrs_cntvct:
		form.kind = Kind::counter_read;
		form.value = word & 0xffff'ffe0U;
		return form;
	case mrs_cntvctss:
		if (!::uml::cpu::host_capabilities().has(::uml::cpu::ArmFeature::ecv))
			return std::nullopt;
		form.kind = Kind::counter_read;
		form.value = word & 0xffff'ffe0U;
		return form;
	case mrs_dit:
	case msr_dit:
		if (!::uml::cpu::host_capabilities().has(::uml::cpu::ArmFeature::dit))
			return std::nullopt;
		form.kind = (word & 0xffff'ffe0U) == mrs_dit ? Kind::dit_read
							     : Kind::dit_write;
		return form;
	case mrs_tpidr:
		form.kind = Kind::tpidr_read;
		return form;
	case msr_tpidr:
		form.kind = Kind::tpidr_write;
		return form;
	case mrs_tpidrro:
		form.kind = Kind::constant_read;
		form.value = 0;
		return form;
	case mrs_dczid:
		form.kind = Kind::constant_read;
		form.value = dczid_value;
		return form;
	case mrs_ctr:
		form.kind = Kind::constant_read;
		form.value = ctr_value;
		return form;
	case mrs_fpcr:
		form.kind = Kind::fpcr_read;
		return form;
	case msr_fpcr:
		form.kind = Kind::fpcr_write;
		return form;
	case mrs_fpsr:
		form.kind = Kind::fpsr_read;
		return form;
	case msr_fpsr:
		form.kind = Kind::fpsr_write;
		return form;
	case mrs_nzcv:
		form.kind = Kind::nzcv_read;
		return form;
	case msr_nzcv:
		form.kind = Kind::nzcv_write;
		return form;
	case dc_cvac:
	case dc_cvau:
	case dc_civac:
		form.kind = Kind::cache_clean;
		return form;
	case ic_ivau:
		form.kind = Kind::code_synchronize;
		return form;
	default:
		break;
	}
	if (detail::emulated_id_register(word)) {
		form.kind = Kind::constant_read;
		form.value = detail::emulated_id_register_value(word);
		return form;
	}
	return std::nullopt;
}

void lower_system(UnitBuilder &unit, std::uint32_t word, const SystemForm &form,
		  std::uint32_t index, bool streaming) noexcept
{
	const unsigned rt = form.rt;
	switch (form.kind) {
	case Kind::barrier: {
		/* SB is the host's where it has it, else a DSB and an ISB. */
		const auto barrier = lower_memory_barrier(
			word, ::uml::cpu::host_capabilities().has(
				      ::uml::cpu::ArmFeature::sb));
		for (std::size_t word_index = 0; word_index < barrier.count;
		     ++word_index)
			unit.emit(barrier.words[word_index]);
		return;
	}
	case Kind::code_barrier: {
		/* After the barrier, a context synchronization point: when the
		 * address space's code-change sequence has moved since this run
		 * began, another vCPU changed and invalidated code, so the unit
		 * leaves at the next instruction and the dispatcher fetches
		 * anew. The check changes no flag. */
		unit.emit(word);
		load_cpu(unit);
		unit.emit(encode::load_x(t1, t0, code_sequence_offset));
		unit.emit(encode::load_x(t0, t0, code_sequence_seen_offset));
		unit.emit(encode::load_x(t1, t1, 0));
		unit.emit(encode::sub_x(t1, t1, t0));
		const auto unchanged = unit.emit_forward(encode::compare_zero(t1),
							 FixupKind::condition19);
		unit.exit(ExitKind::code_changed, index);
		unit.bind_forward(unchanged);
		return;
	}
	case Kind::tpidr_read:
		if (rt == 31U)
			return;
		load_cpu(unit);
		unit.emit(encode::load_x(destination_register(rt), t0, tls_offset));
		commit(unit, rt);
		return;
	case Kind::tpidr_write: {
		const auto source = source_register(unit, rt);
		load_cpu(unit);
		unit.emit(encode::store_x(source, t0, tls_offset));
		return;
	}
	case Kind::constant_read:
		if (rt == 31U)
			return;
		unit.load_constant(destination_register(rt), form.value);
		commit(unit, rt);
		return;
	case Kind::fpcr_read: {
		if (rt == 31U)
			return;
		/* CpuState's FPCR is the guest's only once the context's lazily
		 * restored floating-point image is loaded, which the dispatcher
		 * does for a unit that holds a vector word. */
		if (!streaming)
			unit.note_vectors();
		const auto destination = destination_register(rt);
		load_cpu(unit);
		unit.emit(encode::load_w(destination, t0, fpcr_offset));
		mask_w(unit, destination,
		       fpcr_writable_mask_for(::uml::cpu::host_capabilities()));
		commit(unit, rt);
		return;
	}
	case Kind::fpcr_write: {
		/* The guest's FPCR, masked, is CpuState's; the host's has the
		 * exception enables cleared. The unit ends: an enable the write
		 * set must reach the dispatcher's check. */
		const auto mask =
			fpcr_writable_mask_for(::uml::cpu::host_capabilities());
		const auto source = source_register(unit, rt);
		unit.emit(encode::move_x(t1, source));
		load_cpu(unit);
		mask_w(unit, t1, mask);
		unit.emit(encode::store_w(t1, t0, fpcr_offset));
		mask_w(unit, t1, mask & ~detail::fpcr_exception_enable_mask);
		unit.emit(msr_fpcr | t1);
		if (!streaming)
			unit.note_fp_environment();
		unit.exit(ExitKind::semantic, index);
		return;
	}
	case Kind::fpsr_read: {
		if (rt == 31U)
			return;
		const auto destination = destination_register(rt);
		if (streaming) {
			load_cpu(unit);
			unit.emit(encode::load_w(destination, t0, fpsr_offset));
		} else {
			unit.emit(mrs_fpsr | destination);
			unit.note_fp_environment();
		}
		mask_w(unit, destination, fpsr_writable_mask);
		commit(unit, rt);
		return;
	}
	case Kind::fpsr_write: {
		const auto source = source_register(unit, rt);
		unit.emit(encode::move_x(t1, source));
		load_cpu(unit);
		mask_w(unit, t1, fpsr_writable_mask);
		unit.emit(encode::store_w(t1, t0, fpsr_offset));
		if (!streaming) {
			unit.emit(msr_fpsr | t1);
			unit.note_fp_environment();
		}
		return;
	}
	case Kind::nzcv_read: {
		/* A unit's flags are the host's, so the host's own read is the
		 * guest's: the four flags in bits 31:28 and nothing else. */
		if (rt == 31U)
			return;
		unit.emit(mrs_nzcv | destination_register(rt));
		commit(unit, rt);
		return;
	}
	case Kind::nzcv_write: {
		/* The host's write takes the four flags of the register and
		 * ignores the rest, as the guest's does. A source of the frame is
		 * loaded into scratch1, which changes no flag. */
		const auto source = source_register(unit, rt);
		unit.emit(msr_nzcv | source);
		return;
	}
	case Kind::cache_clean:
		/* Nothing: guest writes already reach the memory the code is read
		 * from, and the word reads no register and takes no fault. */
		return;
	case Kind::counter_read: {
		/* The host's own read: a guest sees the host's counter. */
		if (rt == 31U)
			return;
		unit.emit(static_cast<std::uint32_t>(form.value) |
			  destination_register(rt));
		commit(unit, rt);
		return;
	}
	case Kind::dit_read: {
		if (rt == 31U)
			return;
		const auto destination = destination_register(rt);
		load_cpu(unit);
		unit.emit(load_byte(destination, t0, dit_offset));
		unit.emit(shift_left_24(destination, destination));
		commit(unit, rt);
		return;
	}
	case Kind::dit_write: {
		/* Bit 24 of the register is PSTATE.DIT, which CpuState keeps as
		 * a byte. */
		const auto source = source_register(unit, rt);
		unit.emit(encode::ubfx(t1, source, 24, 1));
		load_cpu(unit);
		unit.emit(store_byte(t1, t0, dit_offset));
		return;
	}
	case Kind::dit_immediate:
		unit.load_constant(t1, form.value);
		load_cpu(unit);
		unit.emit(store_byte(t1, t0, dit_offset));
		return;
	case Kind::daif_set:
	case Kind::daif_clear: {
		/* EL0 may change DAIF only where CpuState says so; otherwise the
		 * word is the guest's illegal instruction at the word, which
		 * retires nothing. */
		load_cpu(unit);
		unit.emit(load_byte(t1, t0, daif_access_offset));
		const auto allowed = unit.emit_forward(encode::compare_nonzero(t1),
						       FixupKind::condition19);
		unit.exit(ExitKind::illegal, index);
		unit.bind_forward(allowed);
		unit.emit(load_byte(t1, t0, daif_offset));
		unit.load_constant(t2, form.value);
		/* ORR w1, w1, w2 for DAIFSet and BIC w1, w1, w2 for DAIFClr. */
		unit.emit((form.kind == Kind::daif_set ? 0x2a00'0000U : 0x0a20'0000U) |
			  (t2 << 16U) | (t1 << 5U) | t1);
		unit.emit(store_byte(t1, t0, daif_offset));
		return;
	}
	case Kind::supervisor_call:
		/* The registers and flags go to CpuState in the exit's thunk, as
		 * at every other. */
		unit.exit(ExitKind::system_call, index);
		return;
	case Kind::breakpoint:
		unit.exit(ExitKind::breakpoint, index);
		return;
	case Kind::undefined:
		unit.exit(ExitKind::illegal, index);
		return;
	case Kind::clear_exclusive:
		/* The host's monitor, and the software monitor with every field an
		 * exclusive load fills. The unit leaves unlinked: the dispatcher ends the vCPU's reservation
		 * before the code after the CLREX runs. */
		unit.emit(clrex_host);
		load_cpu(unit);
		unit.load_constant(t1, ~std::uint64_t{0});
		unit.emit(encode::store_x(t1, t0, exclusive_address_offset));
		for (const unsigned offset :
		     {exclusive_key_offset, exclusive_value_offset,
		      exclusive_value2_offset, exclusive_version_offset})
			unit.emit(encode::store_x(31, t0, offset));
		unit.emit(store_byte(31, t0, exclusive_size_offset));
		unit.emit(store_byte(31, t0, reservation_cleared));
		unit.exit(ExitKind::semantic, index);
		return;
	case Kind::tpidr2_read:
		if (rt != host_zero) {
			load_cpu(unit);
			unit.emit(encode::load_x(destination_register(rt), t0,
						    offsetof(CpuState, tpidr2)));
			commit(unit, rt);
		}
		return;
	case Kind::tpidr2_write: {
		const auto source = source_register(unit, rt);
		load_cpu(unit);
		unit.emit(encode::store_x(source, t0, offsetof(CpuState, tpidr2)));
		return;
	}
	case Kind::svl_read:
	case Kind::svl_add: {
		const bool read = form.kind == Kind::svl_read;
		if (read && rt == host_zero)
			return;
		const auto rn = (word >> 16) & 31U;
		const auto source = read ? host_zero : rn == 31U ? host_guest_sp
								: source_register(unit, rn);
		const auto destination =
			rt == 31U ? host_guest_sp : destination_register(rt);
		const auto multiple = detail::sign_extend((word >> 5) & 63U, 6);
		load_cpu(unit);
		unit.emit(encode::load_w(t0, t0, offsetof(CpuState, sme_svl)));
		if ((word & 0x0040'0000U) != 0U)
			unit.emit(encode::ubfx(t0, t0, 3, 61));
		unit.load_constant(t2, multiple);
		// MADD Xd, SVL (or SVL / 8), signed multiple, Xn.
		unit.emit(0x9b00'0000U | (t2 << 16) | (source << 10) |
			  (t0 << 5) | destination);
		if (rt == 31U)
			unit.forget_sp();
		else
			commit(unit, rt);
		return;
	}
	case Kind::svcr_write:
	case Kind::code_synchronize: {
		/* The unit leaves for the helper that publishes the code change
		 * (v2_runtime.cpp). No refill resumes the stub. */
		const auto leave = unit.emit_forward(encode::branch,
						     FixupKind::branch26);
		SiteRecord site;
		site.instruction = word;
		site.index = static_cast<std::uint8_t>(index);
		site.helper = form.kind == Kind::svcr_write ? Helper::sme_svcr
							   : Helper::code_synchronize;
		site.terminal_only = true;
		unit.add_site(static_cast<std::uint16_t>(leave), no_word, site);
		return;
	}
	}
	unit.fail();
}

} // namespace uml::cpu::arm64::jit::v2
