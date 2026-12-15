// SPDX-License-Identifier: GPL-2.0-or-later
#include "cpu/jit_memory/executable_memory.hpp"
#include "cpu/jit_memory/executable_memory_testing.hpp"
#include "require.hpp"

#include <sys/mman.h>
#include <unistd.h>

#include <array>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <string>
#include <string_view>

/* The check a phone measurement build (UML_JIT_MEASUREMENT) adds to a
 * preparation: code runs in every page of the region. A page the debugger left
 * unprepared, made here by taking execute permission from one in the middle,
 * fails the preparation and is named; the first and last pages alone would not
 * see it. */
namespace {

namespace jit_memory = ::uml::cpu::jit_memory;
namespace hooks = ::uml::cpu::jit_memory::testing;
using uml::testing::require;

constexpr std::size_t page_bytes = jit_memory::host_page_bytes;
constexpr std::size_t pages = 64;
constexpr std::size_t missed_page = 37;

/* What a debugger that skipped one page would leave. */
void skip_a_page(void *executable, std::size_t) noexcept
{
	(void)mprotect(static_cast<std::byte *>(executable) +
		missed_page * page_bytes, page_bytes, PROT_READ);
}

/* Runs `body` with standard error in a temporary file, and returns what it
 * wrote there. */
template <typename Body>
[[nodiscard]] std::string standard_error_of(Body &&body)
{
	std::FILE *file = std::tmpfile();
	require(file != nullptr, "no temporary file");
	std::fflush(stderr);
	const int saved = dup(STDERR_FILENO);
	require(saved >= 0 && dup2(fileno(file), STDERR_FILENO) >= 0,
		"standard error could not be redirected");
	body();
	std::fflush(stderr);
	require(dup2(saved, STDERR_FILENO) >= 0, "standard error was not restored");
	(void)close(saved);
	std::rewind(file);
	std::string text;
	std::array<char, 256> line{};
	while (std::fgets(line.data(), line.size(), file) != nullptr)
		text += line.data();
	(void)std::fclose(file);
	return text;
}

} // namespace

int main(int argc, char **argv)
{
	try {
		const bool missed = argc == 2 && std::string_view{argv[1]} == "missed";
		require(argc == 1 || missed, "usage: [missed]");
		if (missed)
			hooks::set_blessing(skip_a_page);
		auto status = jit_memory::RegionStatus::unsupported;
		const auto said = standard_error_of([&status] {
			status = jit_memory::prepare_debugger_region(pages * page_bytes);
		});
		std::fputs(said.c_str(), stdout);
		if (missed) {
			require(status == jit_memory::RegionStatus::failed &&
					jit_memory::prepared_region_bytes() == 0,
				"a page that does not run did not fail the preparation");
			require(said.find("JITMEAS region page 37 of 64 did not run code") !=
					std::string::npos,
				"the page that did not run was not named");
		} else {
			require(status == jit_memory::RegionStatus::ready &&
					jit_memory::prepared_region_bytes() == pages * page_bytes,
				"a region with every page runnable was not prepared");
			require(said.find("JITMEAS region ran code in every one of 64 pages") !=
					std::string::npos,
				"the check of every page did not say it ran");
		}
		std::printf("Every-page check%s: ok\n", missed ? ", a page missed" : "");
		return EXIT_SUCCESS;
	} catch (const std::exception &error) {
		std::fprintf(stderr, "%s\n", error.what());
		return EXIT_FAILURE;
	}
}
