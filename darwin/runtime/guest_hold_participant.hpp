// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

namespace uml::runtime {

/*
 * A part of the process that has to give way to the host's hold on the guest
 * and say when it has: the background audio hub, which ends its use of the
 * system's audio session before the guest's threads can be stopped inside it.
 * The process has one slot, empty by default, which the runtime fills and
 * the emulator calls; the framework that registers it needs nothing of the
 * emulator.
 *
 * `begin` runs on the thread that quiesces, after the guest has confirmed its
 * suspension and before the host's files are flushed. It returns true when
 * this call began a hold, and false when one was already on. `settled` runs
 * with every thread of the guest stopped, as part of the condition the hold
 * is accepted on: it reads atomics only, and neither allocates, takes a lock
 * nor waits, because a stopped thread may own any of them. When it answers
 * false everything runs again and the hold starts over. `end` runs after the
 * threads and the RAM are back and before the guest is woken; when the guest
 * is handed back for a restart or a power-off, where it is never woken; and
 * when the emulator that began the hold goes away. It runs once per hold and
 * may run from any of the three.
 *
 * The registrant keeps the structure and its context alive until it clears
 * the slot, and clears it with no emulator in a lifecycle call.
 */
struct GuestHoldParticipant final {
	void *context;
	bool (*begin)(void *context) noexcept;
	bool (*settled)(void *context) noexcept;
	void (*end)(void *context) noexcept;
};

/* Null empties the slot. */
void set_guest_hold_participant(const GuestHoldParticipant *participant) noexcept;

/* The slot's three calls. An empty slot begins nothing, accepts every moment
 * and ends nothing. */
[[nodiscard]] bool begin_guest_hold() noexcept;
[[nodiscard]] bool guest_hold_settled() noexcept;
void end_guest_hold() noexcept;

} // namespace uml::runtime
