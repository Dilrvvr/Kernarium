/* SPDX-License-Identifier: GPL-2.0-or-later */
/* The x86-64 guest code sampler as the product has it
 * (gadgets/guest_sampler.hpp): off unless DARWIN_UML_X86_GUEST_SAMPLES is
 * set, and the sample of a known loop with the page it ran from, which the
 * executor's hooks and the profile file show. The sampler's own logic is
 * x86_64_guest_sampler_core_tests, on a build with test controls.
 *
 * usage: x86_64_gadget_sampler_tests off|on */
#include "cpu/x86_64/code_page_digest.hpp"
#include "cpu/x86_64/cpu_state.hpp"
#include "cpu/x86_64/gadgets/executor.hpp"
#include "cpu/x86_64/gadgets/guest_sampler.hpp"
#include "cpu/x86_64/gadgets/program.hpp"
#include "require.hpp"
#include "scratch_directory.hpp"
#include "wait_until.hpp"
#include "x86_64_flat_memory.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include <unistd.h>

namespace {

using uml::testing::fail;
using uml::testing::require;
namespace x86_64 = uml::cpu::x86_64;
namespace diagnostics = uml::cpu::x86_64::gadgets::diagnostics;
using Memory = uml::test::x86_64_flat_memory::FlatMemory;

constexpr std::uint64_t loop_address = 0x1000;
constexpr std::uint64_t loop_generation = 7;
constexpr std::string_view setting_name = "DARWIN_UML_X86_GUEST_SAMPLES";

/* inc rax; jmp inc: one block of five bytes that ends in an unconditional
 * branch to itself. */
void load_loop(Memory &memory)
{
	memory.load(loop_address, {0x48, 0xff, 0xc0, 0xeb, 0xfb});
}

/* A private directory in the test's scratch directory, removed with it. */
struct Scratch final {
	Scratch() : subdirectory{"x86-sampler-XXXXXX"} {}
	[[nodiscard]] const std::filesystem::path &directory() const noexcept
	{
		return subdirectory.path();
	}
	uml::testing::ScratchSubdirectory subdirectory;
};

/* The lines of the profile, split at tabs, by their first field. */
using Lines = std::multimap<std::string, std::vector<std::string>>;

[[nodiscard]] Lines read_profile(const std::filesystem::path &path,
	std::string &header)
{
	std::ifstream in{path};
	require(in.good(), "the profile was not written");
	Lines lines;
	std::string line;
	while (std::getline(in, line)) {
		if (line.rfind("# x86 guest code samples", 0) == 0)
			header = line;
		if (line.empty() || line.front() == '#')
			continue;
		std::vector<std::string> fields;
		std::stringstream stream{line};
		std::string field;
		while (std::getline(stream, field, '\t'))
			fields.push_back(field);
		lines.emplace(fields.front(),
			std::vector<std::string>(fields.begin() + 1, fields.end()));
	}
	return lines;
}

[[nodiscard]] std::uint64_t number(const std::string &text)
{
	return std::strtoull(text.c_str(), nullptr, 0);
}

[[nodiscard]] std::uint64_t header_value(
	const std::string &header, std::string_view key)
{
	const auto needle = "\t" + std::string{key} + " ";
	const auto at = header.find(needle);
	require(at != std::string::npos, "the header lacks a count");
	return std::strtoull(header.c_str() + at + needle.size(), nullptr, 10);
}

[[nodiscard]] std::uint64_t page_digest_of(Memory &memory, std::uint64_t page)
{
	return x86_64::code_page_digest(
		std::span<const std::byte, x86_64::code_page_size>{
			memory.at(page), x86_64::code_page_size});
}

/* Runs the loop in `chunk`-instruction dispatches until `done` holds or the
 * deadline passes. */
template<typename Done>
void run_loop(x86_64::gadgets::Executor &executor, Memory &memory,
	x86_64::CpuState &cpu, std::chrono::seconds limit, Done done)
{
	const auto deadline = std::chrono::steady_clock::now() + limit;
	while (!done() && std::chrono::steady_clock::now() < deadline) {
		const auto selected = executor.select_program(
			memory, cpu.rip, x86_64::ExecutionMode::long64);
		require(selected.status == x86_64::gadgets::BuildStatus::built &&
			selected.program != nullptr, "the loop did not build");
		const auto result = x86_64::gadgets::execute(
			*selected.program, cpu, memory, executor, 2'000'000);
		require(result.event == uml::cpu::EngineEvent::continued,
			"the loop left unexpectedly");
	}
}

void off_by_default()
{
	unsetenv(std::string{setting_name}.c_str());
	require(diagnostics::guest_sampling_register() == nullptr,
		"an executor gets no slot");
	Memory memory;
	load_loop(memory);
	x86_64::CpuState cpu;
	cpu.rip = loop_address;
	{
		x86_64::gadgets::Executor executor;
		executor.prepare(memory, loop_generation);
		std::uint64_t spins = 0;
		run_loop(executor, memory, cpu, std::chrono::seconds{10},
			[&] { return ++spins > 3; });
	}
	require(cpu.registers[0] > 0, "the loop ran without a sampler");
}

void samples_a_known_loop()
{
	Scratch scratch;
	const auto path = scratch.directory() / "profile.tsv";
	const auto setting = path.string() + ":5000";
	require(setenv(std::string{setting_name}.c_str(), setting.c_str(), 1) == 0,
		"cannot set the sampling variable");
	Memory memory;
	load_loop(memory);
	x86_64::CpuState cpu;
	cpu.rip = loop_address;
	{
		x86_64::gadgets::Executor executor;
		executor.prepare(memory, loop_generation);
		/* For a fixed time, a rate that gives hundreds of passes: the sampler
		 * is not observable from here, only the profile it writes. */
		const auto end = std::chrono::steady_clock::now() + std::chrono::seconds{2};
		run_loop(executor, memory, cpu, std::chrono::seconds{30}, [&] {
			return std::chrono::steady_clock::now() >= end;
		});
	}
	/* The executor's departure was the last, which writes the profile. */
	std::string header;
	const auto lines = read_profile(path, header);
	require(header_value(header, "guest") >= 20, "the header counts samples");
	require(header_value(header, "dropped blocks") == 0 &&
		header_value(header, "dropped pages") == 0 &&
		header_value(header, "dropped code") == 0, "nothing was dropped");

	const auto expected = page_digest_of(memory, loop_address);
	std::uint64_t loop_samples = 0;
	std::uint64_t all_samples = 0;
	for (const auto &[kind, fields] : lines) {
		if (kind != "block")
			continue;
		all_samples += number(fields[0]);
		/* count epoch generation begin end mode thread digest */
		require(number(fields[2]) == loop_generation,
			"every block belongs to the address space the loop ran in");
		if (number(fields[3]) != loop_address)
			continue;
		require(number(fields[4]) == loop_address + 5, "the block's end");
		require(fields[5] == "long64", "the block's mode");
		require(number(fields[7]) == expected,
			"the block names its page's content");
		loop_samples += number(fields[0]);
	}
	require(loop_samples * 10 >= all_samples * 9 && loop_samples >= 15,
		"nearly every sample is in the loop's block");

	bool page_found = false;
	for (const auto &[kind, fields] : lines)
		if (kind == "page" && number(fields[1]) == loop_generation &&
		    number(fields[2]) == loop_address) {
			page_found = true;
			require(number(fields[3]) == expected, "the page's digest");
			require(fields[4] == "rwx", "the flat memory writes");
			require(number(fields[6]) <= loop_address &&
				number(fields[7]) >= loop_address + 0x1000,
				"the run holds the page");
		}
	require(page_found, "the page the loop ran from is described");

	bool code_found = false;
	for (const auto &[kind, fields] : lines)
		if (kind == "code" && number(fields[0]) == expected) {
			code_found = true;
			require(fields[1] == "0-5",
				"the executed bytes of the page are the loop's five");
		}
	require(code_found, "the page's executed ranges are recorded");

	bool gadget_found = false;
	for (const auto &[kind, fields] : lines)
		gadget_found = gadget_found || kind == "gadget";
	require(gadget_found, "the samples are told by gadget too");
}

} // namespace

int main(int argc, char **argv)
{
	if (argc != 2)
		fail("usage: x86_64_gadget_sampler_tests off|on");
	const std::string_view mode = argv[1];
	if (mode == "off") {
		off_by_default();
	} else if (mode == "on") {
		samples_a_known_loop();
	} else {
		fail("unknown mode");
	}
	std::puts("x86-64 guest sampler tests passed");
	return 0;
}
