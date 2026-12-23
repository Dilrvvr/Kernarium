// SPDX-License-Identifier: GPL-2.0-or-later
/* The sizes a host gives the x86-64 JIT's code buffers and lookup cache, and
 * the address spaces it may keep, are checked in a release build, where
 * FEXCore's assertions are compiled out: a size taken unchecked leaves a
 * buffer with no room, which every compile would clear the cache for again,
 * forever, or a table a branch to guest address 1 would read an empty entry
 * of, and a count taken unchecked asks the region for more contexts than it
 * holds. A bad size stops the process with a message, so each case runs in a
 * process of its own: this program, run again with the case's number. */
#include "cpu/execution_types.hpp"
#include "cpu/x86_64/cpu_state.hpp"
#include "cpu/x86_64/jit/fex_engine.hpp"
#include "platform/apple/host_features.hpp"

#include "jit_flat_memory.hpp"

#include <sys/wait.h>

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

namespace {

namespace x86_64 = uml::cpu::x86_64;

constexpr std::uint64_t code_base = 0x10000;

struct Case {
	const char *what;
	x86_64::jit::FexEngineOptions options;
	/* A fragment of the message the process stops with; empty if it must
	 * not stop. */
	const char *message;
};

const Case cases[] = {
	{"a code pool of the least size", {.code_pool_bytes = 64 * 1024}, ""},
	{"a code pool that starts whole", {.code_pool_bytes = 1024 * 1024,
		.code_pool_start_bytes = 1024 * 1024}, ""},
	{"a lookup cache of a size the host sets well", {.lookup_l1_entries = 16 * 1024}, ""},
	{"a code pool of less than four pages", {.code_pool_bytes = 48 * 1024},
		"at least 64 KiB"},
	{"a code pool of one page", {.code_pool_bytes = 16 * 1024}, "at least 64 KiB"},
	{"a code pool that is not whole pages", {.code_pool_bytes = 64 * 1024 + 100},
		"whole 16 KiB pages"},
	{"a code pool longer than a branch reaches across",
		{.code_pool_bytes = 128 * 1024 * 1024 + 16 * 1024}, "at most 128 MiB"},
	{"a lookup cache of one entry", {.lookup_l1_entries = 1}, "power of two entries"},
	{"a lookup cache of entries that are not a power of two",
		{.lookup_l1_entries = 10000}, "power of two entries"},
	{"a lookup cache smaller than its smallest size", {.lookup_l1_entries = 4096}, "power of two entries"},
	{"an engine that keeps two address spaces", {.maximum_spaces = 2}, ""},
	{"an engine that keeps the most address spaces",
		{.maximum_spaces = x86_64::jit::maximum_spaces_limit}, ""},
	{"an engine that keeps more address spaces than the limit",
		{.maximum_spaces = x86_64::jit::maximum_spaces_limit + 1},
		"at most 64 address spaces"},
};

/* The one case: an engine with the options, and one run of a program that
 * ends in a system call. */
int run_case(const Case &chosen)
{
	uml::testing::FlatMemory memory;
	auto *code = memory.add_region(code_base, 0x1000, true);
	const std::uint8_t program[] = {0xb8, 1, 0, 0, 0, 0x0f, 0x05};
	std::memcpy(code, program, sizeof program);
	x86_64::jit::FexEngine engine{
		uml::platform::apple::probed_host_capabilities(), chosen.options};
	constexpr unsigned long generation = 1;
	std::uint64_t seen_mapping = 0;
	std::uint64_t seen_code = 0;
	if (!engine.consumed_sequences(generation, x86_64::ExecutionMode::long64,
		seen_mapping, seen_code))
		engine.apply_changes(generation, x86_64::ExecutionMode::long64,
			{.mapping_sequence = 1, .code_sequence = 1}, false);
	uml::cpu::InterruptToken interrupt{};
	x86_64::CpuState cpu{};
	cpu.rip = code_base;
	cpu.rflags = 0x202;
	const auto result = engine.run(cpu, memory, {
		.generation = generation,
		.instruction_budget = 100,
		.execution_context = nullptr,
		.interrupt = &interrupt,
		.orders_stores = false,
	});
	return result.execution.reason == uml::cpu::ExitReason::system_call &&
		cpu.gpr(x86_64::Register::rax) == 1 ? 0 : 3;
}

int failures;

void expect(bool condition, const char *what)
{
	if (condition)
		return;
	std::printf("FAIL %s\n", what);
	++failures;
}

} // namespace

int main(int argc, char **argv)
{
	if (argc == 3 && std::strcmp(argv[1], "--case") == 0)
		return run_case(cases[std::atoi(argv[2])]);
	for (std::size_t index = 0; index < std::size(cases); ++index) {
		const std::string command = std::string{"exec '"} + argv[0] +
			"' --case " + std::to_string(index) + " 2>&1";
		std::string output;
		auto *pipe = popen(command.c_str(), "r");
		if (pipe == nullptr) {
			expect(false, "the case starts");
			continue;
		}
		char chunk[256];
		while (std::fgets(chunk, sizeof chunk, pipe) != nullptr)
			output += chunk;
		const int status = pclose(pipe);
		const bool must_stop = cases[index].message[0] != '\0';
		if (must_stop) {
			expect(WIFSIGNALED(status) || (WIFEXITED(status) && WEXITSTATUS(status) != 0),
				cases[index].what);
			expect(output.find(cases[index].message) != std::string::npos,
				cases[index].what);
		} else {
			expect(WIFEXITED(status) && WEXITSTATUS(status) == 0, cases[index].what);
		}
		if (failures != 0)
			std::printf("%s: status %d, output: %s\n", cases[index].what,
				status, output.c_str());
	}
	if (failures != 0)
		return 1;
	std::puts("x86-64 JIT host size tests passed");
	return 0;
}
