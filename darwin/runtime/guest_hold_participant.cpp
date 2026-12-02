// SPDX-License-Identifier: GPL-2.0-or-later

#include "guest_hold_participant.hpp"

#include <atomic>

namespace uml::runtime {
namespace {

/* Read with an atomic load alone: `settled` runs with every thread of the
 * guest stopped. */
std::atomic<const GuestHoldParticipant *> slot{nullptr};

} // namespace

void set_guest_hold_participant(const GuestHoldParticipant *participant) noexcept
{
	slot.store(participant, std::memory_order_release);
}

bool begin_guest_hold() noexcept
{
	const auto *const participant = slot.load(std::memory_order_acquire);
	return participant != nullptr && participant->begin != nullptr &&
		participant->begin(participant->context);
}

bool guest_hold_settled() noexcept
{
	const auto *const participant = slot.load(std::memory_order_acquire);
	return participant == nullptr || participant->settled == nullptr ||
		participant->settled(participant->context);
}

void end_guest_hold() noexcept
{
	const auto *const participant = slot.load(std::memory_order_acquire);
	if (participant != nullptr && participant->end != nullptr)
		participant->end(participant->context);
}

} // namespace uml::runtime
