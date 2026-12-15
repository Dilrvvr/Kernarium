// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * The integer words the v2 backend lowers to the host's own word where the
 * host has the extension: CRC32 and CRC32C of every size. The same guest
 * programs run by an executor with the v2 backend and by one with the legacy
 * backend must leave the same registers, memory, event and retired count; the
 * rows also state that v2 ran the words itself, that the reserved forms and a
 * host without the extension are the legacy backend's, and that the decision
 * to lower a word is the legacy backend's. The instruction corpus holds the
 * architectural results (arm64-base-crc-*).
 */
#include "arm64_jit_gadget_reference.hpp"

#include "cpu/arm64/jit/v2/v2_compiler.hpp"
#include "cpu/host_capabilities.hpp"

#include <array>
#include <cstdio>

using namespace uml::emulator::tests;

namespace {

using namespace v2_rows;
namespace v2 = uml::cpu::arm64::jit::v2;

/* CRC32{B,H,W,X} and CRC32C{B,H,W,X}: sf is set for the X forms alone. */
[[nodiscard]] constexpr std::uint32_t crc32(unsigned size, bool castagnoli,
					    unsigned rd, unsigned rn,
					    unsigned rm) noexcept
{
	return 0x1ac0'4000U | (size == 3U ? 0x8000'0000U : 0U) | (rm << 16) |
	       (castagnoli ? 0x1000U : 0U) | (size << 10) | (rn << 5) | rd;
}

/* The registers a word names, through every kind of guest register: pinned,
 * the frame's (x18, x24 and x29), the zero register as a source and as the
 * destination, and the destination as a source. */
struct Registers final {
	unsigned rd, rn, rm;
};

constexpr std::array<Registers, 9> register_shapes{{
	{5, 6, 7},    {18, 24, 29}, {31, 6, 7},  {5, 31, 31}, {24, 24, 24},
	{5, 5, 5},    {29, 18, 0},  {0, 31, 7},  {30, 3, 18},
}};

[[nodiscard]] arm64::CpuState crc_state()
{
	auto cpu = initial_state();
	for (unsigned index = 0; index < 31; ++index)
		cpu.registers[index] = 0x0123'4567'89ab'cdefULL * (index + 3U) ^
				       (0xfedc'ba98'7654'3210ULL >> index);
	return cpu;
}

[[nodiscard]] std::uint32_t crc_expected(std::uint32_t accumulator,
					 std::uint64_t data,
					 unsigned size, bool castagnoli)
{
	const auto polynomial = castagnoli ? 0x82f6'3b78U : 0xedb8'8320U;
	for (unsigned bit = 0; bit < (8U << size); ++bit) {
		const bool low = ((accumulator ^ data) & 1U) != 0U;
		accumulator = (accumulator >> 1U) ^ (low ? polynomial : 0U);
		data >>= 1U;
	}
	return accumulator;
}

void crc_results_and_aliasing_follow_the_reflected_polynomials()
{
	if (!uml::cpu::host_capabilities().crc32)
		return;
	std::vector<std::uint32_t> words;
	auto cpu = crc_state();
	auto expected = cpu.registers;
	const auto operand = [&](unsigned reg) -> std::uint64_t {
		return reg == 31U ? 0U : expected[reg];
	};
	for (const bool castagnoli : {false, true}) {
		for (unsigned size = 0; size < 4; ++size) {
			for (const auto &r : register_shapes) {
				words.push_back(crc32(size, castagnoli, r.rd, r.rn, r.rm));
				if (r.rd != 31U)
					expected[r.rd] = crc_expected(
						static_cast<std::uint32_t>(operand(r.rn)),
						operand(r.rm), size, castagnoli);
			}
		}
	}
	words.push_back(svc);
	Machine machine{next_generation++, words};
	auto executor = make_executor();
	for (unsigned pass = 0; pass < 2; ++pass) {
		cpu = crc_state();
		const auto result = run(executor, machine, cpu);
		if (pass == 0)
			require_v2_ran(result, words.size());
		else
			require(result.v2_counts.units == 0);
		require(result.v2_counts.dispatches != 0);
		require(result.event == Event::system_call && result.executed == words.size());
		require(result.cpu.registers == expected, "v2 CRC changed the register result");
	}
}

/* Every form through every shape of registers, in one unit. */
void every_crc32_form_matches_the_gadget_engine()
{
	if (!uml::cpu::host_capabilities().crc32)
		return;
	std::vector<std::uint32_t> words;
	for (const bool castagnoli : {false, true})
		for (unsigned size = 0; size < 4; ++size)
			for (const auto &shape : register_shapes)
				words.push_back(
					crc32(size, castagnoli, shape.rd, shape.rn, shape.rm));
	for (const auto word : words)
		require(v2::lowers(word));
	words.push_back(svc);
	const auto cpu = crc_state();
	const auto runs = compare_twice(words, cpu);
	const auto &result = runs.v2_cold;
	require(result.event == Event::system_call);
	require(result.executed == words.size());
	require_v2_ran_warm(runs, words.size());
	/* The program computed: the destinations changed. */
	require(result.cpu.registers[5] != cpu.registers[5] &&
		result.cpu.registers[18] != cpu.registers[18]);
	/* A CRC32 of a 32-bit accumulator leaves the upper half clear. */
	require((result.cpu.registers[24] >> 32) == 0);
}

/* Reserved CRC32 encodings exit directly in v2 with the legacy outcome. */
void the_reserved_forms_take_the_v2_illegal_exit()
{
	for (const bool castagnoli : {false, true}) {
		for (unsigned size = 0; size < 4; ++size) {
			/* The reserved pairing of sf and sz. */
			const auto valid = crc32(size, castagnoli, 5, 6, 7);
			const auto reserved = valid ^ 0x8000'0000U;
			require(!v2::lowers(reserved));
			const auto result = compare_case({reserved, svc}, crc_state());
			require(result.v2.event == Event::illegal_instruction &&
				result.v2.executed == 0);
			require(result.v2.v2_counts.guest_instructions == 1);
		}
	}
}

/* The JIT profile omits CRC32 where the host lacks it. */
void a_host_without_crc32_takes_the_v2_illegal_exit()
{
	auto without = uml::platform::apple::probed_host_capabilities();
	without.crc32 = false;
	without.supported.reset(static_cast<std::size_t>(uml::cpu::ArmFeature::crc32));
	const uml::cpu::HostCapabilitiesScope scope{without};
	for (const bool castagnoli : {false, true}) {
		for (unsigned size = 0; size < 4; ++size) {
			const auto word = crc32(size, castagnoli, 5, 6, 7);
			require(!v2::lowers(word));
			const std::vector<std::uint32_t> words{word, svc};
			Machine machine{next_generation++, words};
			auto executor = make_executor();
			auto cpu = crc_state();
			const auto result = run(executor, machine, cpu);
			require(cpu.registers == crc_state().registers);
			require(result.event == Event::illegal_instruction &&
				result.executed == 0 && result.cpu.pc == code_base);
			require(result.v2_counts.guest_instructions == 1);
		}
	}
}

/* The decision to lower a CRC32 word is the legacy backend's, on the host's
 * own profile and on one without the extension, for every form and for
 * registers of each kind. */
void crc32_lowering_follows_the_profile_and_width()
{
	const auto host = uml::platform::apple::probed_host_capabilities();
	auto without = host;
	without.crc32 = false;
	without.supported.reset(static_cast<std::size_t>(uml::cpu::ArmFeature::crc32));
	std::size_t lowered = 0;
	for (const auto &profile : {host, without}) {
		const uml::cpu::HostCapabilitiesScope scope{profile};
		for (unsigned size = 0; size < 4; ++size) {
			for (const bool castagnoli : {false, true}) {
				for (const bool wide : {false, true}) {
					for (const unsigned rd : {0U, 5U, 18U, 30U, 31U}) {
						for (const unsigned rn : {0U, 24U, 31U}) {
							for (const unsigned rm : {7U, 29U, 31U}) {
								auto word = crc32(size, castagnoli, rd, rn, rm);
								word = (word & 0x7fff'ffffU) |
								       (wide ? 0x8000'0000U : 0U);
								const bool v2_lowers = v2::lowers(word);
								require(v2_lowers == (profile.crc32 && wide == (size == 3U)),
									"v2 CRC lowered the wrong width or profile");

								lowered += v2_lowers;
							}
						}
					}
				}
			}
		}
	}
	require(!host.crc32 || lowered != 0);
}

} // namespace

int main(int argc, char **argv)
{
	if (argc > 1)
		only_row = argv[1];
	const uml::testing::RuntimeTestRoute runtime_route;
	require(arm64::set_jit_cache_budget(256U * 1024U * 1024U, 2));
	require(jit_available() == 1);
	std::signal(SIGABRT, &report_row);
	ROW(every_crc32_form_matches_the_gadget_engine);
	ROW(crc_results_and_aliasing_follow_the_reflected_polynomials);
	ROW(the_reserved_forms_take_the_v2_illegal_exit);
	ROW(a_host_without_crc32_takes_the_v2_illegal_exit);
	ROW(crc32_lowering_follows_the_profile_and_width);
	if (rows_run == 0) {
		std::fprintf(stderr, "no row matches \"%s\"\n", only_row);
		return 1;
	}
	return 0;
}
