// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "cpu/arm64/jit/v2/v2_unit.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

namespace uml::cpu::arm64::jit::v2 {

/*
 * A native exclusive run. The decoder and executor look-ahead share the
 * word checks in jit_exclusive_run.hpp:
 *
 *   ldxr Rt, [Xn]  M1 .. Mk  stxr Ws, Rd, [Xn]         0 <= k <= 4
 *
 * and the same with a pair on both ends. The run is a unit of its own: the
 * address is translated for write and for read before the host's monitor is
 * taken, the words between the host's load and store touch no memory, and the
 * store is the host's, so the guest's pair is atomic on the host's monitor.
 * A conditional branch among the middles leaves the run: the attempt is
 * discarded and the unit leaves for the dispatcher, which runs the
 * load-exclusive as the semantic instruction and goes on from there. So do an
 * access the translation does not serve (misaligned, unmapped, not writable).
 *
 * The words run on the guest's own host registers; the frame's (x18, x23-x29)
 * are held in the scratch registers that the translated address leaves, two
 * at most. A run that names more uses the deferred path. A discarded
 * attempt restores the registers it wrote from CpuState, where the unit's
 * entry left them.
 */
struct ExclusiveRun final {
	/* The words of the run, from the load to the store. */
	std::size_t length{};
	bool pair{};
	/* The bytes the one access covers. */
	unsigned bytes{};
	/* The base register (31 is SP) and the registers of the two ends. */
	unsigned base{};
	unsigned load_rt{};
	unsigned load_rt2{31};
	unsigned store_rt{};
	unsigned store_rt2{31};
	unsigned status{};
	bool side_exits{};
	bool writes_flags{};
	/* The frame's registers the interval names and the scratch each is
	 * held in. */
	struct Shadow final {
		std::uint8_t guest{};
		std::uint8_t host{};
		bool live_in{};
		bool written{};
	};
	std::array<Shadow, 2> shadows{};
	std::size_t shadow_count{};
	/* The pinned guest registers the interval writes, by number: restored
	 * from CpuState when the attempt is discarded. */
	std::uint32_t restored{};
};

/*
 * The exclusives no run fuses, and the compare-and-swap pairs: LDXR, LDAXR,
 * STXR, STLXR, LDXP, LDAXP, STXP, STLXP and CASP in every size and ordering,
 * in their allocated encodings. The word is a unit's last: the unit leaves through
 * the terminal exit of a helper that sends it to the dispatcher, which runs
 * it once the unit's publication has ended, because the helper takes the
 * reservation gate that a publication must not hold (an exclusive operation
 * waits for the publications of the other vCPUs, and a store of theirs inside
 * one may wait for this gate). The unit's words before it retire, and a
 * reservation held across them ages by them as by a dispatch of their own
 * before the word runs; the word and what follows it are the dispatcher's and
 * the next unit's. The word's stores are published by the helper, not by the
 * unit, so the word is no store of its unit.
 */
[[nodiscard]] bool is_deferred_exclusive(std::uint32_t word) noexcept;

/* Whether `word` is a load-exclusive that may begin a fused run (LDXR, LDAXR,
 * LDXP, LDAXP): it is the first word of a unit, where decode_exclusive_run()
 * finds the run, and never one that follows other words. */
[[nodiscard]] bool begins_exclusive_run(std::uint32_t word) noexcept;

/* Lowers `word`, a word is_deferred_exclusive() accepted, as instruction
 * `index` of the unit. */
void lower_deferred_exclusive(UnitBuilder &unit, std::uint32_t word,
			      std::uint32_t index) noexcept;

/* The run at the front of `words`, when v2 lowers it: the words of a run the
 * judge accepts and whose registers the scratch registers hold. A tracked
 * unit (`tracked`) records the range of the store only when the store-exclusive
 * succeeded, which it reads from the status register, so a run whose status is
 * the zero register is the deferred words' instead. */
[[nodiscard]] std::optional<ExclusiveRun> decode_exclusive_run(
	std::span<const std::uint32_t> words, bool tracked = false) noexcept;

/* Lowers the run `run`, which decode_exclusive_run() found at the front of
 * `words` (whose length is the run's). */
void lower_exclusive_run(UnitBuilder &unit,
			 std::span<const std::uint32_t> words,
			 const ExclusiveRun &run) noexcept;

} // namespace uml::cpu::arm64::jit::v2
