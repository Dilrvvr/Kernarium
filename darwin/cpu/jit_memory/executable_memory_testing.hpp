// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstddef>
#include <cstdint>

/* Steers the debugger requests of the region test variant
 * (UML_JIT_MEMORY_REGION_TEST), which never reaches a product: only that
 * variant defines these, so a product that names one fails to link. By default a
 * request is answered at once and P_TRACED reads as set, which is what the
 * region's own tests need; a test of the request itself makes requests real,
 * so that the breakpoint runs in a process no debugger services. */
namespace uml::cpu::jit_memory::testing {

/* Whether a request to an attached debugger executes `brk #0xf00d` (true)
 * or is answered at once. */
void send_real_requests(bool send) noexcept;

/* The function that answers "is a debugger attached" in place of P_TRACED; none
 * (nullptr) reads as attached. */
void set_traced_probe(bool (*probe)() noexcept) noexcept;

/* What the debugger does to a region it is asked to prepare (command 1): the
 * function runs where the request would be answered, with the executable
 * mapping's address and length, and touches the pages through it as the
 * debugger's writes do. None (nullptr) touches nothing. Used while requests
 * are answered at once; a real request has a real debugger. */
void set_blessing(void (*bless)(void *executable, std::size_t bytes) noexcept)
	noexcept;

/* Records both freshly mapped ranges before the debugger is asked. */
void set_region_mapped(
	void (*mapped)(void *executable, void *writable, std::size_t bytes) noexcept)
	noexcept;

/* Where, in each run of the check's stub, a check probe is called. */
enum class CheckPoint {
	/* The check's fault handlers are installed and nothing is armed: a fault
	 * on the checking thread here is not the check's. */
	guard_down,
	/* The check answers a fault on the checking thread, and the stub runs
	 * next. */
	guard_up,
};

/* A function the check of a prepared region calls, on the checking thread, at
 * each CheckPoint of each run of its stub. None (nullptr) calls nothing. */
void set_check_probe(void (*probe)(CheckPoint point) noexcept) noexcept;

/* Whether the owner's call that gives the writable mapping's page-table
 * entries back fails as a kernel that refuses it would (true), or goes to the
 * kernel (false). */
void refuse_retirement(bool refuse) noexcept;

/* Whether the owner's call that gives the writable mapping's page-table
 * entries back also drops the mapping's wire, as a kernel that unwires an
 * inaccessible range would. */
void unwire_on_retirement(bool unwire) noexcept;

/* How many times the owner has asked the kernel to give the writable mapping's
 * entries back, whether the call was refused or not. */
[[nodiscard]] unsigned retirement_attempts() noexcept;

/* The bytes of the prepared region that allocate has served and release has
 * not taken back, zero before it is ready. */
[[nodiscard]] std::size_t used_region_bytes() noexcept;

/* One request through the production path, with the command in x16: 0
 * answered, 1 no debugger, 2 timed out, 3 unanswered while a debugger is still
 * attached. */
[[nodiscard]] int request(std::uint64_t command) noexcept;

/* The breakpoints the trap guard has stepped over. */
[[nodiscard]] unsigned unanswered_requests_seen() noexcept;

} // namespace uml::cpu::jit_memory::testing
