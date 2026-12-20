// SPDX-License-Identifier: GPL-2.0-or-later

#include "host_fault.hpp"

#include "exit_drain.hpp"
#include "socket_paths.hpp"

#include <array>
#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <sys/ucontext.h>
#include <system_error>
#include <unistd.h>

namespace uml::device {

namespace {

constexpr char host_fault_prefix[] = "Darwin UML host signal ";
constexpr char host_fault_pc_prefix[] = " at pc=0x";
constexpr char host_fault_address_prefix[] = " address=0x";
constexpr std::size_t host_fault_hex_digits = sizeof(std::uintptr_t) * 2U;
constexpr std::size_t host_fault_message_capacity = 128;

constexpr std::array<int, 5> fault_signals{
	SIGABRT, SIGBUS, SIGSEGV, SIGILL, SIGFPE};

std::atomic<bool> installed{};
std::atomic<HostFaultEnd> fault_end{HostFaultEnd::exit_process};
/* What was there before, for the end that hands the signal on. Written
 * before the handler is installed and read only by it. */
struct sigaction previous_actions[32];

template<std::size_t Size>
char *append_host_fault_literal(char *output,
				const char (&literal)[Size]) noexcept
{
	for (std::size_t index = 0; index + 1U < Size; ++index)
		*output++ = literal[index];
	return output;
}

char *append_host_fault_signal(char *output, int signal) noexcept
{
	constexpr std::size_t decimal_digits =
		std::numeric_limits<unsigned int>::digits10 + 1U;
	char reversed[decimal_digits];
	std::size_t count = 0;
	unsigned int magnitude = static_cast<unsigned int>(signal);
	if (signal < 0) {
		*output++ = '-';
		magnitude = 0U - magnitude;
	}
	do {
		reversed[count++] = static_cast<char>('0' + magnitude % 10U);
		magnitude /= 10U;
	} while (magnitude != 0U);
	while (count != 0U)
		*output++ = reversed[--count];
	return output;
}

char *append_host_fault_hex(char *output, std::uintptr_t value) noexcept
{
	constexpr char digits[] = "0123456789abcdef";
	for (std::size_t index = host_fault_hex_digits; index != 0U; --index) {
		const auto shift = (index - 1U) * 4U;
		*output++ = digits[(value >> shift) & 0xfU];
	}
	return output;
}

/* Runs what was installed before this handler, then the default. */
void hand_on(int signal, siginfo_t *info, void *context) noexcept
{
	const struct sigaction previous = previous_actions[signal];
	struct sigaction fallback{};
	fallback.sa_handler = SIG_DFL;
	sigemptyset(&fallback.sa_mask);
	(void)sigaction(signal, &fallback, nullptr);
	if ((previous.sa_flags & SA_SIGINFO) != 0 &&
	    previous.sa_sigaction != nullptr) {
		previous.sa_sigaction(signal, info, context);
	} else if (previous.sa_handler != SIG_DFL &&
		   previous.sa_handler != SIG_IGN) {
		previous.sa_handler(signal);
	}
	/* The default disposition is back in place. A fault is raised again
	 * by the instruction that caused it when the handler returns, and the
	 * crash report it makes then names that instruction and its address;
	 * raising it here would put this frame and no address in its place. A
	 * signal that was only sent is raised again here. */
	const auto &interrupted = *static_cast<ucontext_t *>(context)->uc_mcontext;
	if (!signal_raised_by_the_hardware(
		    signal, interrupted.__es.__esr, interrupted.__es.__far,
		    reinterpret_cast<std::uintptr_t>(info->si_addr),
		    static_cast<std::uintptr_t>(
			    __darwin_arm_thread_state64_get_pc(interrupted.__ss))))
		(void)raise(signal);
}

void host_fault(int signal, siginfo_t *info, void *context_pointer) noexcept
{
	auto &context = *static_cast<ucontext_t *>(context_pointer);
	const auto pc = static_cast<std::uintptr_t>(
		__darwin_arm_thread_state64_get_pc(context.uc_mcontext->__ss));
	const auto address = reinterpret_cast<std::uintptr_t>(info->si_addr);
	static_assert((sizeof(host_fault_prefix) - 1U) +
			      (std::numeric_limits<unsigned int>::digits10 + 2U) +
			      (sizeof(host_fault_pc_prefix) - 1U) +
			      host_fault_hex_digits +
			      (sizeof(host_fault_address_prefix) - 1U) +
			      host_fault_hex_digits + 1U <=
		      host_fault_message_capacity);
	char message[host_fault_message_capacity];
	char *output = message;
	output = append_host_fault_literal(output, host_fault_prefix);
	output = append_host_fault_signal(output, signal);
	output = append_host_fault_literal(output, host_fault_pc_prefix);
	output = append_host_fault_hex(output, pc);
	output = append_host_fault_literal(output, host_fault_address_prefix);
	output = append_host_fault_hex(output, address);
	*output++ = '\n';
	(void)write(STDERR_FILENO, message,
		    static_cast<std::size_t>(output - message));
	/* What owns the process's record of its session is told first: the
	 * rest of this path may not return. */
	if (const auto observer = host_fault_observer(); observer != nullptr)
		observer(signal, pc, address);
	/* This path never unwinds, so the bound socket paths would survive the
	 * process and block the next run on the same names. */
	remove_registered_socket_paths();
	/* What the host's GPU was given is settled for a short while first, as a
	 * process that ends with it running stays in the host's kernel until it
	 * is over. The drain is async-signal-safe, and a fault inside it, or a
	 * second fault while it waits, finds it taken and ends the process. */
	(void)drain_before_exit(exit_drain_fault_bound);
	if (fault_end.load(std::memory_order_acquire) ==
	    HostFaultEnd::default_action) {
		/* The default disposition takes the signal when the handler
		 * returns: from the instruction that faulted, or from the
		 * raise in hand_on(). */
		hand_on(signal, info, context_pointer);
		return;
	}
	_exit(128 + signal);
}

} // namespace

bool signal_raised_by_the_hardware(int signal, std::uint32_t syndrome,
				   std::uint64_t fault_address,
				   std::uintptr_t signal_address,
				   std::uintptr_t program_counter) noexcept
{
	/* Each signal has the exception classes that raise it and no others: a
	 * syndrome the signal does not belong to is one the thread already had
	 * (the system call it was in, an earlier fault), and the signal was
	 * only sent. A syndrome of 0 is a thread that has had no exception to
	 * leave one, and is not "an instruction that is none" either: that class
	 * has its instruction-length bit set. */
	const auto exception_class = syndrome >> 26U;
	const bool instruction_length = (syndrome & (1U << 25U)) != 0U;
	const bool names_its_address =
		fault_address == static_cast<std::uint64_t>(signal_address);
	const bool at_the_instruction = signal_address == program_counter;
	switch (signal) {
	case SIGSEGV:
		switch (exception_class) {
		case 0x20: /* an instruction abort */
		case 0x21:
		case 0x24: /* a data abort */
		case 0x25:
			return names_its_address;
		default:
			return false;
		}
	case SIGBUS:
		switch (exception_class) {
		case 0x20:
		case 0x21:
		case 0x24:
		case 0x25:
			return names_its_address;
		case 0x22: /* a misaligned program counter */
			return at_the_instruction;
		case 0x26: /* a misaligned stack pointer */
			return true;
		default:
			return false;
		}
	case SIGILL:
		switch (exception_class) {
		case 0x00: /* an instruction the processor does not know */
			return instruction_length && at_the_instruction;
		case 0x07: /* a floating-point or vector register that is not usable */
		case 0x0d: /* a branch to where no landing pad is */
		case 0x0e: /* an illegal execution state */
		case 0x18: /* a system register that traps */
		case 0x19: /* a scalable vector instruction that traps */
		case 0x1c: /* a pointer authentication that fails */
		case 0x1d: /* a streaming vector instruction that traps */
			return at_the_instruction;
		default:
			return false;
		}
	case SIGFPE:
		switch (exception_class) {
		case 0x28: /* a floating-point exception, of a 32-bit program */
		case 0x2c: /* a floating-point exception */
			return at_the_instruction;
		default:
			return false;
		}
	default:
		return false;
	}
}

void install_host_faults(HostFaultEnd end)
{
	/* A second install would record this handler as the one to hand on to. */
	if (installed.exchange(true, std::memory_order_acq_rel))
		return;
	fault_end.store(end, std::memory_order_release);
	struct sigaction action{};
	action.sa_sigaction = host_fault;
	action.sa_flags = SA_SIGINFO | SA_ONSTACK;
	sigemptyset(&action.sa_mask);
	for (const int signal : fault_signals) {
		if (sigaction(signal, &action, &previous_actions[signal]) < 0)
			throw std::system_error(errno, std::system_category(),
						"installing a host fault handler");
	}
}

} // namespace uml::device
