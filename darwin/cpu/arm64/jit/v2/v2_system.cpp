// SPDX-License-Identifier: GPL-2.0-or-later
#include "cpu/arm64/jit/v2/v2_system.hpp"

#include "cpu/arm64/cpu_state.hpp"
#include "cpu/arm64/detail/floating_exception.hpp"
#include "cpu/arm64/floating_controls.hpp"
#include "cpu/arm64/id_registers.hpp"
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

constexpr std::uint32_t isb_base = 0xd503'30dfU;
constexpr std::uint32_t dmb_base = 0xd503'30bfU;
constexpr std::uint32_t dsb_base = 0xd503'309fU;
constexpr std::uint32_t sb_word = 0xd503'30ffU;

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

/* DCZID_EL0 holds a 64-byte block (the log2 of its words), and CTR_EL0 the
 * cache geometry the guest is told (the legacy backend's constants). */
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

std::optional<SystemForm> decode_system(std::uint32_t word) noexcept
{
	SystemForm form;
	form.rt = static_cast<std::uint8_t>(word & 31U);
	/* DSB, DMB and ISB with any option, and SB. The reserved SB options and
	 * DSB nXS are not lowered, and the legacy backend reports them. */
	if ((word & 0xffff'f0ffU) == dsb_base || (word & 0xffff'f0ffU) == dmb_base ||
	    word == sb_word) {
		form.kind = Kind::barrier;
		return form;
	}
	if ((word & 0xffff'f0ffU) == isb_base) {
		form.kind = Kind::code_barrier;
		return form;
	}
	switch (word & 0xffff'ffe0U) {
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
		  std::uint32_t index) noexcept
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
		unit.note_fp_environment();
		unit.exit(ExitKind::semantic, index);
		return;
	}
	case Kind::fpsr_read: {
		if (rt == 31U)
			return;
		const auto destination = destination_register(rt);
		unit.emit(mrs_fpsr | destination);
		mask_w(unit, destination, fpsr_writable_mask);
		commit(unit, rt);
		unit.note_fp_environment();
		return;
	}
	case Kind::fpsr_write: {
		const auto source = source_register(unit, rt);
		unit.emit(encode::move_x(t1, source));
		load_cpu(unit);
		mask_w(unit, t1, fpsr_writable_mask);
		unit.emit(encode::store_w(t1, t0, fpsr_offset));
		unit.emit(msr_fpsr | t1);
		unit.note_fp_environment();
		return;
	}
	}
	unit.fail();
}

} // namespace uml::cpu::arm64::jit::v2
