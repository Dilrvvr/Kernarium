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
 * A native exclusive run, as the legacy backend fuses it (jit_exclusive_run.hpp
 * is the one judge of the words, shared with the executor's look-ahead):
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
 * at most, and a run that names more is the legacy backend's. A discarded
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

/* The run at the front of `words`, when v2 lowers it: the words of a run the
 * judge accepts and whose registers the scratch registers hold. */
[[nodiscard]] std::optional<ExclusiveRun> decode_exclusive_run(
	std::span<const std::uint32_t> words) noexcept;

/* Lowers the run `run`, which decode_exclusive_run() found at the front of
 * `words` (whose length is the run's). */
void lower_exclusive_run(UnitBuilder &unit,
			 std::span<const std::uint32_t> words,
			 const ExclusiveRun &run) noexcept;

} // namespace uml::cpu::arm64::jit::v2
