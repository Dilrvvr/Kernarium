// SPDX-License-Identifier: GPL-2.0-or-later
#include "cpu/jit_memory/executable_memory.hpp"

#include <cstddef>
#include <cstdio>
#include <cstdlib>

/* Linked into the region-route variants of the x86-64 JIT tests
 * (uml_add_x86_64_test_binary REGION), and into nothing else. Before main, it
 * prepares the process's one region the way an iOS device's debugger does,
 * with no debugger: mapped read-execute, written through its alias, wired.
 * Every code buffer and dispatcher of the engines the test makes is then
 * served from it, and a write to its executable mapping, a protection change
 * of it or a read past it stops the test. The size holds eight address spaces
 * with the largest code buffer a test asks for, and costs the test process
 * that much wired memory. */
namespace {

constexpr std::size_t region_bytes = std::size_t{64} * 1024U * 1024U;

[[maybe_unused]] const bool prepared = [] {
	namespace jit_memory = ::uml::cpu::jit_memory;
	if (jit_memory::prepare_debugger_region(region_bytes) !=
		jit_memory::RegionStatus::ready) {
		std::fputs("the test's JIT memory region could not be prepared\n",
			stderr);
		std::abort();
	}
	return true;
}();

} // namespace
