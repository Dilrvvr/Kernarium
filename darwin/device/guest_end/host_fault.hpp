// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstdint>

namespace uml::device {

/*
 * The signals a fault of the host raises (SIGABRT, SIGBUS, SIGSEGV, SIGILL,
 * SIGFPE) end the process on a path that unwinds nothing, so the handler does
 * what an end of that kind does: it says what happened, removes the socket
 * paths this process bound, and settles what the host's GPU was given within
 * `exit_drain_fault_bound` (exit_drain.hpp), then ends the process.
 *
 * A fault in the renderer or a driver is raised on the thread that made it,
 * which then stands in this handler; the drain records it
 * (exit_drain_caller()) so that no callback waits for it.
 */
enum class HostFaultEnd {
	/* _exit(128 + signal): the launcher, whose own status is its report. */
	exit_process,
	/* The disposition that was there before runs, and then the default
	 * one, so that the system's crash report is the one it would have been:
	 * the application hosts of iOS. A fault the hardware raised runs again
	 * when the handler returns, and is reported with its own address. */
	default_action,
};

/* Installs the handler for every thread of the process. Throws
 * std::system_error when a handler cannot be installed. Once per process: a
 * later call does nothing, whatever `end` it asks for. */
void install_host_faults(HostFaultEnd end);

/* Whether the hardware raised this signal on the instruction that is about to
 * run again, which then faults again when the handler returns, with the
 * address and the code it had the first time. The exception syndrome of the
 * interrupted thread says so, not si_code: where kill() sent the signal, the
 * system fills in a positive si_code as for a fault. A signal that was only
 * sent finds the syndrome of the system call it interrupted, or of an earlier
 * fault whose address it does not carry, or none at all (0). Each signal is
 * paired with the exception classes that raise it and no other, and where the
 * signal names an address it must be the one the syndrome's fault address (an
 * abort) or the interrupted instruction (`program_counter`) has. Only the four
 * signals of a processor exception can be the hardware's. */
[[nodiscard]] bool signal_raised_by_the_hardware(
	int signal, std::uint32_t syndrome, std::uint64_t fault_address,
	std::uintptr_t signal_address, std::uintptr_t program_counter) noexcept;

} // namespace uml::device
