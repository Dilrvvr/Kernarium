// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstdint>

namespace uml::runtime::testing {

/*
 * What the stall watch's test variant (stall_watch.cpp built with
 * UML_STALL_WATCH_TESTING, which the product's watch never is) says of each
 * look at the carriers, so that a test reads when the watch took its
 * observation from the watch and not from its own clock, which a loaded host
 * delays.
 */
struct StallWatchLook {
	/* stall_clock_ns() when the look began. */
	std::uint64_t at_ns;
	/* How late the watch woke for it, as the watch measured it. */
	std::uint32_t late_ms;
	/* The first look after a sleep, which starts the measurement over. */
	bool after_sleep;
	/* The process's counters were sampled with this look. */
	bool sampled;
	/* The stall events opened so far: the event the record numbers N opened
	 * at the first look that says N or more. */
	std::uint32_t events;
};

using StallWatchLookHook = void (*)(const StallWatchLook &look, void *context);

/* Sets the function called, on the watch's thread, at the end of every look;
 * null removes it. A hook may take time (a slow host), and may read the
 * process's counters: it is called with the look's figures already taken. */
void set_stall_watch_look_hook(StallWatchLookHook hook, void *context) noexcept;

} // namespace uml::runtime::testing
