// SPDX-License-Identifier: GPL-2.0-or-later
#include "cpu/arm64/jit/v2/v2_exclusive.hpp"

#include "cpu/arm64/cpu_state.hpp"
#include "cpu/arm64/detail/instruction_primitives.hpp"
#include "cpu/arm64/jit/jit_exclusive_run.hpp"
#include "cpu/arm64/jit/jit_reservation_life.hpp"
#include "cpu/arm64/jit/v2/v2_layout.h"
#include "cpu/arm64/jit/v2/v2_probe.hpp"
#include "cpu/host_capabilities.hpp"

#include <algorithm>
#include <bit>

namespace uml::cpu::arm64::jit::v2 {

namespace {

constexpr unsigned t0 = scratch0;
constexpr unsigned t1 = scratch1;
constexpr unsigned t2 = scratch2;

/* The scratch registers that hold the frame's registers of a run, in the
 * order a run takes them; the translated address keeps scratch0. */
constexpr std::array<unsigned, 2> scratch_pool{t1, t2};

constexpr unsigned registers_offset = offsetof(CpuState, registers);
constexpr unsigned nzcv_offset = offsetof(CpuState, nzcv);
constexpr unsigned exclusive_size_offset = offsetof(CpuState, exclusive_size);
constexpr unsigned exclusive_key_offset = offsetof(CpuState, exclusive_key);
constexpr unsigned reservation_cleared = reservation_cleared_offset;
static_assert(registers_offset % 8U == 0U && registers_offset + 31U * 8U < 32760U);
static_assert(nzcv_offset % 4U == 0U && nzcv_offset < 4U * 4096U);
static_assert(exclusive_key_offset % 8U == 0U);
static_assert(exclusive_size_offset < 4096U && reservation_cleared < 4096U);

/* CLREX #15, the host's: the attempt is discarded. */
constexpr std::uint32_t clrex = 0xd503'3f5fU;
/* MSR NZCV, x[rt]. */
[[nodiscard]] constexpr std::uint32_t msr_nzcv(unsigned rt) noexcept
{
	return 0xd51b'4200U | rt;
}
/* STRB wzr, [x[rn], #offset]. */
[[nodiscard]] constexpr std::uint32_t store_byte_zero(unsigned rn,
						      unsigned offset) noexcept
{
	return 0x3900'0000U | (offset << 10U) | (rn << 5U) | 31U;
}

enum class RunClass : std::uint8_t {
	move_wide,
	add_sub_immediate,
	add_sub_shifted,
	logical_shifted,
	logical_immediate,
	compare_branch,
	test_branch,
	branch_condition,
};

/* The registers and flags a middle or side exit reads and writes. Register 31
 * is the zero register in every field a run names. */
struct Operands final {
	RunClass kind{};
	unsigned rd{31U};
	unsigned rn{31U};
	unsigned rm{31U};
	bool reads_rd{};
	bool reads_rn{};
	bool reads_rm{};
	bool writes_rd{};
	bool writes_flags{};
};

[[nodiscard]] Operands operands_of(std::uint32_t word) noexcept
{
	Operands operands;
	operands.rd = word & 31U;
	operands.rn = (word >> 5U) & 31U;
	operands.rm = (word >> 16U) & 31U;
	const unsigned opc = (word >> 29U) & 3U;
	if ((word & 0x1f80'0000U) == 0x1280'0000U) {
		operands.kind = RunClass::move_wide;
		operands.reads_rd = opc == 3U;
		operands.writes_rd = true;
	} else if ((word & 0x1f80'0000U) == 0x1100'0000U) {
		operands.kind = RunClass::add_sub_immediate;
		operands.reads_rn = true;
		operands.writes_rd = true;
		operands.writes_flags = (word & 0x2000'0000U) != 0U;
	} else if ((word & 0x1f20'0000U) == 0x0b00'0000U) {
		operands.kind = RunClass::add_sub_shifted;
		operands.reads_rn = operands.reads_rm = true;
		operands.writes_rd = true;
		operands.writes_flags = (word & 0x2000'0000U) != 0U;
	} else if ((word & 0x1f00'0000U) == 0x0a00'0000U) {
		operands.kind = RunClass::logical_shifted;
		operands.reads_rn = operands.reads_rm = true;
		operands.writes_rd = true;
		operands.writes_flags = opc == 3U;
	} else if ((word & 0x1f80'0000U) == 0x1200'0000U) {
		operands.kind = RunClass::logical_immediate;
		operands.reads_rn = true;
		operands.writes_rd = true;
		operands.writes_flags = opc == 3U;
	} else if ((word & 0x7e00'0000U) == 0x3400'0000U) {
		operands.kind = RunClass::compare_branch;
		operands.reads_rd = true;
	} else if ((word & 0x7e00'0000U) == 0x3600'0000U) {
		operands.kind = RunClass::test_branch;
		operands.reads_rd = true;
	} else {
		operands.kind = RunClass::branch_condition;
	}
	/* A write to the zero register is no write; a flag-setting form with it
	 * as the result (CMP, CMN, TST) sets the flags alone. */
	operands.writes_rd = operands.writes_rd && operands.rd != 31U;
	return operands;
}

/* The word offset a side exit's branch encodes. */
[[nodiscard]] std::int64_t side_exit_words(std::uint32_t word,
					   RunClass kind) noexcept
{
	return kind == RunClass::test_branch
		       ? detail::sign_extend((word >> 5U) & 0x3fffU, 14)
		       : detail::sign_extend((word >> 5U) & 0x7'ffffU, 19);
}

/* The host register that holds guest x`guest` in the interval: the zero
 * register, a pinned register as it is, or the scratch of a frame's. */
[[nodiscard]] unsigned host_of(const ExclusiveRun &run, unsigned guest) noexcept
{
	if (guest == 31U)
		return 31U;
	if (!probe::is_virtual(guest))
		return guest;
	for (std::size_t index = 0; index < run.shadow_count; ++index)
		if (run.shadows[index].guest == guest)
			return run.shadows[index].host;
	return 31U;
}

} // namespace

bool is_deferred_exclusive(std::uint32_t word) noexcept
{
	const bool load = (word & 0x0040'0000U) != 0U;
	const unsigned status = (word >> 16U) & 31U;
	const unsigned second = (word >> 10U) & 31U;
	const unsigned size = word >> 30U;
	if ((word & 0xbfa0'0000U) == 0x0820'0000U) {
		/* CASP: Rt2 is 31, and Rs and Rt name an even register. It is
		 * FEAT_LSE: a guest that is not told of the extension has the
		 * illegal instruction. */
		const unsigned replacement = word & 31U;
		return ::uml::cpu::host_capabilities().has(
			       ::uml::cpu::ArmFeature::lse) &&
		       second == 31U && (status & 1U) == 0U &&
		       (replacement & 1U) == 0U && size <= 1U;
	}
	if ((word & 0xbfa0'0000U) == 0x8820'0000U) {
		/* LDXP, STXP: a pair of 4 or 8 bytes; a load reads no status and
		 * names two registers. */
		const unsigned first = word & 31U;
		return size >= 2U && (!load || (status == 31U && first != second));
	}
	if ((word & 0x3fa0'0000U) == 0x0800'0000U)
		return second == 31U && (!load || status == 31U);
	return false;
}

bool begins_exclusive_run(std::uint32_t word) noexcept
{
	const auto kind = exclusive_run_word_kind(word);
	return kind == ExclusiveRunWord::load_exclusive ||
	       kind == ExclusiveRunWord::load_pair;
}

void lower_deferred_exclusive(UnitBuilder &unit, std::uint32_t word,
			      std::uint32_t index) noexcept
{
	/* The unit leaves for the helper, whose own exit is the unit's last. */
	const auto leave = unit.emit_forward(encode::branch, FixupKind::branch26);
	SiteRecord site;
	site.instruction = word;
	site.index = static_cast<std::uint8_t>(index);
	site.helper = Helper::exclusive;
	site.terminal_only = true;
	unit.add_site(static_cast<std::uint16_t>(leave), no_word, site);
}

std::optional<ExclusiveRun> decode_exclusive_run(
	std::span<const std::uint32_t> words, bool tracked) noexcept
{
	if (words.size() < 2U)
		return std::nullopt;
	const auto load_kind = exclusive_run_word_kind(words[0]);
	if (load_kind != ExclusiveRunWord::load_exclusive &&
	    load_kind != ExclusiveRunWord::load_pair)
		return std::nullopt;
	const auto store_kind = load_kind == ExclusiveRunWord::load_pair
					? ExclusiveRunWord::store_pair
					: ExclusiveRunWord::store_exclusive;
	/* The first store-exclusive, with only middles and side exits before it
	 * and no more than four of them. */
	std::size_t store_index = 0;
	const auto limit =
		std::min(words.size(), maximum_exclusive_run_middles + 2U);
	for (std::size_t index = 1; index < limit && store_index == 0U; ++index) {
		const auto kind = exclusive_run_word_kind(words[index]);
		if (kind == store_kind)
			store_index = index;
		else if (kind != ExclusiveRunWord::middle &&
			 kind != ExclusiveRunWord::side_exit)
			return std::nullopt;
	}
	if (store_index == 0U)
		return std::nullopt;

	const auto load = words[0];
	const auto store = words[store_index];
	ExclusiveRun run;
	run.length = store_index + 1U;
	run.pair = load_kind == ExclusiveRunWord::load_pair;
	const unsigned size = load >> 30U;
	run.bytes = 1U << (size + (run.pair ? 1U : 0U));
	run.base = (load >> 5U) & 31U;
	run.load_rt = load & 31U;
	run.store_rt = store & 31U;
	run.status = (store >> 16U) & 31U;
	if (run.pair) {
		run.load_rt2 = (load >> 10U) & 31U;
		run.store_rt2 = (store >> 10U) & 31U;
	}
	/* The access is one: one size, one base, no offset fields. */
	if ((store >> 30U) != size || ((store >> 5U) & 31U) != run.base ||
	    ((load >> 16U) & 31U) != 31U ||
	    (!run.pair && (((load >> 10U) & 31U) != 31U ||
			   ((store >> 10U) & 31U) != 31U)))
		return std::nullopt;
	/* Rt = Xn, Ws = Rt and Ws = Xn are constrained unpredictable, and so is a
	 * load pair of one register twice: the semantic path keeps its
	 * behaviour. */
	if (run.load_rt == run.base || run.status == run.store_rt ||
	    run.status == run.base)
		return std::nullopt;
	if (run.pair && (run.load_rt2 == run.base || run.load_rt2 == run.load_rt ||
			 run.status == run.store_rt2))
		return std::nullopt;

	/* A tracked unit tells a store that was made from one that was not by
	 * the status, which the zero register does not hold. */
	if (tracked && run.status == 31U)
		return std::nullopt;

	/* The registers the interval reads and writes, in program order. */
	std::array<bool, 32> seen{};
	std::array<bool, 32> read{};
	std::array<bool, 32> written{};
	std::array<bool, 32> live_in{};
	const auto note_read = [&](unsigned guest) {
		if (guest == 31U)
			return;
		if (!seen[guest])
			live_in[guest] = true;
		seen[guest] = true;
		read[guest] = true;
	};
	const auto note_write = [&](unsigned guest) {
		if (guest == 31U)
			return true;
		/* The base is the address the run is on: a write to it is the
		 * semantic path's. */
		if (guest == run.base)
			return false;
		seen[guest] = true;
		written[guest] = true;
		return true;
	};
	if (!note_write(run.load_rt) || (run.pair && !note_write(run.load_rt2)))
		return std::nullopt;
	for (std::size_t index = 1; index < store_index; ++index) {
		const auto word = words[index];
		const auto operands = operands_of(word);
		if (exclusive_run_word_kind(word) == ExclusiveRunWord::side_exit) {
			/* A branch back into the run is not one that leaves it. */
			const auto target = static_cast<std::int64_t>(index) +
					    side_exit_words(word, operands.kind);
			if (target >= 0 &&
			    target <= static_cast<std::int64_t>(store_index))
				return std::nullopt;
			run.side_exits = true;
		}
		if (operands.reads_rd)
			note_read(operands.rd);
		if (operands.reads_rn)
			note_read(operands.rn);
		if (operands.reads_rm)
			note_read(operands.rm);
		if (operands.writes_rd && !note_write(operands.rd))
			return std::nullopt;
		if (operands.writes_flags)
			run.writes_flags = true;
	}
	note_read(run.store_rt);
	if (run.pair)
		note_read(run.store_rt2);
	/* The status is written by the store: a register the run read is
	 * allowed. */
	const bool status_written = run.status != 31U;
	if (status_written && run.status == run.base)
		return std::nullopt;

	/* The frame's registers the interval names, each in a scratch register:
	 * the ones it reads or writes, and the status. */
	const auto hold = [&](unsigned guest, bool live, bool write) {
		for (std::size_t index = 0; index < run.shadow_count; ++index)
			if (run.shadows[index].guest == guest) {
				run.shadows[index].written |= write;
				return true;
			}
		if (run.shadow_count == run.shadows.size())
			return false;
		run.shadows[run.shadow_count] = {
			static_cast<std::uint8_t>(guest),
			static_cast<std::uint8_t>(scratch_pool[run.shadow_count]), live,
			write};
		++run.shadow_count;
		return true;
	};
	for (unsigned guest = 0; guest < 31U; ++guest) {
		if (!probe::is_virtual(guest) || (!read[guest] && !written[guest]))
			continue;
		if (!hold(guest, live_in[guest], written[guest]))
			return std::nullopt;
	}
	if (status_written && probe::is_virtual(run.status) &&
	    !hold(run.status, false, true))
		return std::nullopt;
	/* The registers a discarded attempt has to put back. */
	for (unsigned guest = 0; guest < 31U; ++guest)
		if (written[guest] && !probe::is_virtual(guest))
			run.restored |= 1U << guest;
	return run;
}

void lower_exclusive_run(UnitBuilder &unit, std::span<const std::uint32_t> words,
			 const ExclusiveRun &run) noexcept
{
	const auto load = words[0];
	const std::uint32_t store_index = static_cast<std::uint32_t>(run.length - 1U);
	const auto store = words[store_index];

	/* The address, SP's alignment and the access's checked first: whatever
	 * fails is the semantic instruction's, after the unit. */
	std::uint16_t sp_branch = no_word;
	if (run.base == 31U)
		sp_branch = static_cast<std::uint16_t>(probe::emit_sp_check(unit));
	const auto base = probe::address_register(unit, run.base, t0);
	probe::emit_address(unit, base, 0);
	std::uint16_t align_branch = no_word;
	if (run.bytes > 1U) {
		unit.emit(encode::and_low_bits(t1, t0, std::countr_zero(run.bytes)));
		align_branch = static_cast<std::uint16_t>(unit.emit_forward(
			encode::compare_nonzero(t1), FixupKind::condition19));
	}
	/* Both permissions are resolved before the monitor is taken, and the
	 * two translations must be one host address: the write's delta is kept in
	 * the frame across the read's probe. */
	const auto write_miss =
		static_cast<std::uint16_t>(probe::emit_probe(unit, true, run.bytes, true));
	const auto write_resume = static_cast<std::uint16_t>(unit.here());
	unit.emit(encode::store_sp(t2, UML_V2_SLOT_SPILL));
	const auto read_miss =
		static_cast<std::uint16_t>(probe::emit_probe(unit, false, run.bytes, true));
	const auto read_resume = static_cast<std::uint16_t>(unit.here());
	unit.emit(encode::load_sp(t1, UML_V2_SLOT_SPILL));
	unit.emit(encode::eor_shifted_right(t1, t1, t2, 0));
	const auto mismatch = static_cast<std::uint16_t>(unit.emit_forward(
		encode::compare_nonzero(t1), FixupKind::condition19));
	unit.emit(encode::add_shifted(t0, t0, t2, 0));

	/* The frame's registers the interval reads, in their scratch. */
	for (std::size_t index = 0; index < run.shadow_count; ++index)
		if (run.shadows[index].live_in)
			unit.load_guest(run.shadows[index].host, run.shadows[index].guest);

	/* The interval: the host's load and store on the translated address, and
	 * between them only the run's own words. */
	constexpr std::uint32_t operand_fields =
		(31U << 16U) | (31U << 10U) | (31U << 5U) | 31U;
	unit.emit((load & ~operand_fields) | (31U << 16U) |
		  (host_of(run, run.load_rt2) << 10U) | (t0 << 5U) |
		  host_of(run, run.load_rt));
	std::array<std::uint16_t, maximum_exclusive_run_middles> leaving{};
	std::size_t leaving_count = 0;
	for (std::size_t index = 1; index < store_index; ++index) {
		const auto word = words[index];
		const auto operands = operands_of(word);
		std::uint32_t word_fields = word;
		const auto replaced = [&](unsigned shift, unsigned guest) {
			word_fields = (word_fields & ~(31U << shift)) |
				      (host_of(run, guest) << shift);
		};
		switch (operands.kind) {
		case RunClass::compare_branch:
			leaving[leaving_count++] = static_cast<std::uint16_t>(
				unit.emit_forward(
					(word & 0xff00'0000U) | host_of(run, operands.rd),
					FixupKind::condition19));
			break;
		case RunClass::test_branch:
			leaving[leaving_count++] = static_cast<std::uint16_t>(
				unit.emit_forward(
					(word & 0xfff8'0000U) | host_of(run, operands.rd),
					FixupKind::test14));
			break;
		case RunClass::branch_condition:
			leaving[leaving_count++] = static_cast<std::uint16_t>(
				unit.emit_forward(0x5400'0000U | (word & 15U),
						  FixupKind::condition19));
			break;
		default:
			replaced(0U, operands.rd);
			if (operands.kind != RunClass::move_wide) {
				replaced(5U, operands.rn);
				if (operands.kind == RunClass::add_sub_shifted ||
				    operands.kind == RunClass::logical_shifted)
					replaced(16U, operands.rm);
			}
			unit.emit(word_fields);
			break;
		}
	}
	/* A status that is the zero register stays one: the host discards it
	 * too. */
	unit.emit((store & ~operand_fields) | (host_of(run, run.status) << 16U) |
		  (host_of(run, run.store_rt2) << 10U) | (t0 << 5U) |
		  host_of(run, run.store_rt));

	/* The store is done: the frame's registers the interval wrote are the
	 * guest's, and the software monitor is over. */
	for (std::size_t index = 0; index < run.shadow_count; ++index)
		if (run.shadows[index].written)
			unit.store_guest(run.shadows[index].host, run.shadows[index].guest);
	/* A tracked unit records the range written, when the status says it was:
	 * a store-exclusive that failed wrote nothing. The status is read before
	 * the record takes the scratch registers it may be held in. */
	if (unit.tracking()) {
		const auto failed = unit.emit_forward(
			encode::compare_nonzero(host_of(run, run.status)),
			FixupKind::condition19);
		unit.record_store(store_index, run.bytes);
		unit.bind_forward(failed);
	}
	unit.emit(encode::load_sp(t0, UML_V2_SLOT_CPU));
	unit.emit(store_byte_zero(t0, exclusive_size_offset));
	unit.emit(encode::store_x(31, t0, exclusive_key_offset));
	unit.emit(store_byte_zero(t0, reservation_cleared));
	unit.note_store(store_index);
	unit.link_exit(ExitKind::end, store_index,
		       unit.pc() + 4U * run.length);

	/* A branch of the run left it: the attempt is discarded. The registers it
	 * wrote and the flags it set are put back from CpuState, where the unit's
	 * entry left them (the unit is the run alone), the host's monitor is
	 * ended, and the unit leaves for the dispatcher, which runs the load as
	 * the semantic instruction. */
	std::uint16_t rollback_exit = no_word;
	if (run.side_exits) {
		unit.note_restores_entry_state();
		for (std::size_t index = 0; index < leaving_count; ++index)
			unit.bind_forward(leaving[index]);
		unit.emit(clrex);
		unit.emit(encode::load_sp(t0, UML_V2_SLOT_CPU));
		for (unsigned guest = 0; guest < 31U; ++guest)
			if ((run.restored & (1U << guest)) != 0U)
				unit.emit(encode::load_x(guest, t0, registers_offset + 8U * guest));
		if (run.writes_flags) {
			unit.emit(encode::load_w(t1, t0, nzcv_offset));
			unit.emit(msr_nzcv(t1));
		}
		rollback_exit = static_cast<std::uint16_t>(
			unit.emit_forward(encode::branch, FixupKind::branch26));
	}

	/* The stubs: the write's and the read's probes refill and go on; the
	 * checks that failed and the rollback leave through the terminal exit,
	 * which runs the load as the deferred semantic instruction. */
	SiteRecord site;
	site.instruction = load;
	site.index = 0;
	site.helper = Helper::exclusive;
	site.span = static_cast<std::uint8_t>(run.bytes);
	site.align = static_cast<std::uint8_t>(run.bytes);
	site.write = true;
	site.sp_base = run.base == 31U;
	site.resume_word = write_resume;
	unit.add_site(write_miss, sp_branch, site, align_branch);
	site.write = false;
	site.sp_base = false;
	site.resume_word = read_resume;
	unit.add_site(read_miss, no_word, site);
	site.terminal_only = true;
	site.align = 1;
	unit.add_site(mismatch, rollback_exit, site);
}

} // namespace uml::cpu::arm64::jit::v2
