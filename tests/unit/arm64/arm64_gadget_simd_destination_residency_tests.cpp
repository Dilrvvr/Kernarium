// SPDX-License-Identifier: GPL-2.0-or-later
#include "arm64_engine_test_support.hpp"
#include "arm64_gadget_test_support.hpp"
#include "require.hpp"

#include "cpu/arm64/gadgets/gadget_symbols.hpp"
#include "cpu/arm64/gadgets/program.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory_resource>
#include <span>

namespace arm64_simd_three_same_test {

namespace arm64 = uml::cpu::arm64;
namespace engine_tests = uml::emulator::tests;

struct Registers final {
	unsigned destination;
	unsigned left;
	unsigned right;
};

[[nodiscard]] constexpr std::uint32_t instruction_4s(
	unsigned opcode, Registers registers)
{
	return 0x4ea0'0400U | (opcode << 11) | (registers.right << 16) |
		(registers.left << 5) | registers.destination;
}

[[nodiscard]] inline arm64::CpuState state(unsigned seed = 0)
{
	arm64::CpuState cpu{};
	for (unsigned reg = 0; reg < cpu.vectors.size(); ++reg)
		for (unsigned byte = 0; byte < cpu.vectors[reg].bytes.size(); ++byte)
			cpu.vectors[reg].bytes[byte] = static_cast<std::byte>(
				seed * 67U + reg * 29U + byte * 17U + 3U);
	for (unsigned reg = 0; reg < cpu.registers.size(); ++reg)
		cpu.registers[reg] = 0x1020'3040'5060'7080ULL ^
			(static_cast<std::uint64_t>(reg + seed) *
			 0x0101'0101'0101'0101ULL);
	cpu.sp = 0xfeed'face'cafe'bee0ULL;
	cpu.nzcv = 0xa000'0000U;
	cpu.fpcr = 0x0040'0000U;
	cpu.fpsr = seed & 1U;
	cpu.tls = 0xfedc'ba98'7654'3210ULL;
	return cpu;
}

[[nodiscard]] std::uint32_t read_lane(
	const std::array<std::byte, 16> &bytes, unsigned lane)
{
	std::uint32_t value = 0;
	for (unsigned byte = 0; byte < 4; ++byte)
		value |= std::to_integer<std::uint32_t>(bytes[4U * lane + byte])
			<< (8U * byte);
	return value;
}

void write_lane(std::array<std::byte, 16> &bytes, unsigned lane,
	std::uint32_t value)
{
	for (unsigned byte = 0; byte < 4; ++byte)
		bytes[4U * lane + byte] =
			static_cast<std::byte>((value >> (8U * byte)) & 0xffU);
}

void apply_4s(arm64::CpuState &state, Registers registers, bool accumulate)
{
	for (unsigned lane = 0; lane < 4; ++lane) {
		const auto left = read_lane(state.vectors[registers.left].bytes, lane);
		const auto right = read_lane(state.vectors[registers.right].bytes, lane);
		auto &destination = state.vectors[registers.destination].bytes;
		const auto value = accumulate ?
			read_lane(destination, lane) + left * right : left + right;
		write_lane(destination, lane, value);
	}
}

[[nodiscard]] inline engine_tests::NativeRequirements native_requirements()
{
	return engine_tests::NativeRequirements::features(
		::uml::cpu::ArmFeature::advanced_simd);
}

} // namespace arm64_simd_three_same_test

namespace test = arm64_simd_three_same_test;
namespace arm64 = uml::cpu::arm64;
namespace gadgets = arm64::gadgets;
namespace selection = gadgets::selection;

namespace {

using uml::emulator::tests::Gadget;
using uml::testing::require;
using uml::emulator::tests::address;

[[nodiscard]] constexpr std::uint32_t mla(
	unsigned destination, unsigned left = 8U, unsigned right = 9U)
{
	return test::instruction_4s(18, {destination, left, right});
}

void exact_run_shape()
{
	constexpr std::uint64_t base = 0x91'0000;
	constexpr std::array run{
		mla(0), mla(0), mla(0), mla(0),
	};
	const auto built = gadgets::Builder{}.build(
		base, run, {}, std::pmr::get_default_resource());
	const auto words = built.program.words();
	require(built.complete);
	require(built.program.instruction_count() == run.size());

	require(words.size() == 14U);
	require(words[0] == address(
		selection::uml_arm64_gadget_simd_destination_resident_load));
	for (std::size_t index = 0; index < run.size(); ++index)
		require(words[2U + index * 2U] == address(selection::
			uml_arm64_gadget_simd_destination_resident_mla_4s));
	require(words[10] == address(
		selection::uml_arm64_gadget_simd_destination_resident_flush));
	require(words[12] == address(selection::uml_arm64_gadget_interrupt));
}

void unsafe_or_short_runs_use_ordinary_gadgets()
{
	constexpr std::uint64_t base = 0x92'0000;
	constexpr std::array short_run{mla(0), mla(0), mla(0)};
	constexpr std::array aliased{
		mla(0, 0, 9), mla(0, 0, 9), mla(0, 0, 9), mla(0, 0, 9),
	};
	constexpr std::array outside_bank{
		mla(8, 16, 17), mla(8, 16, 17),
		mla(8, 16, 17), mla(8, 16, 17),
	};
	for (const auto instructions : {
		std::span<const std::uint32_t>{short_run},
		std::span<const std::uint32_t>{aliased},
		std::span<const std::uint32_t>{outside_bank},
	}) {
		const auto built = gadgets::Builder{}.build(
			base, instructions, {}, std::pmr::get_default_resource());
		require(built.complete);
		require(built.program.words().front() == address(
			selection::uml_arm64_gadget_simd_three_same_mla_4s));
	}
}

void dirty_destination_is_flushed_before_linking()
{
	constexpr std::uint64_t base = 0x93'0000;
	constexpr std::array run{
		mla(0), mla(0), mla(0), mla(0),
	};
	const gadgets::BlockLink target{};
	const auto built = gadgets::Builder{}.build(base, run,
		[&](std::uint64_t) { return &target; },
		std::pmr::get_default_resource());
	const auto words = built.program.words();
	require(words[10] == address(
		selection::uml_arm64_gadget_simd_destination_resident_flush));
	require(words[12] == address(selection::uml_arm64_gadget_branch_linked));
}

void runtime_result_is_visible_to_the_next_instruction()
{
	constexpr std::uint32_t svc = 0xd400'0001U;
	const auto native = test::native_requirements();
	const std::array code{
		test::engine_tests::ProgramWord{0, mla(0)},
		test::engine_tests::ProgramWord{4, mla(0)},
		test::engine_tests::ProgramWord{8, mla(0)},
		test::engine_tests::ProgramWord{12, mla(0)},
		test::engine_tests::ProgramWord{
			16, test::instruction_4s(16, {1, 0, 8})},
		test::engine_tests::ProgramWord{20, svc},
	};
	auto initial = test::state(7);
	auto expected = initial;
	for (unsigned iteration = 0; iteration < 4U; ++iteration)
		test::apply_4s(expected, {0, 8, 9}, true);
	test::apply_4s(expected, {1, 0, 8}, false);
	expected.pc = test::engine_tests::engine_test_code_base + 24U;

	test::engine_tests::EngineHarness harness;
	harness.check_program({
		.name = "gadget-simd-destination-residency-runtime",
		.code = code,
		.initial = initial,
		.expected = expected,
		.native = native,
		.expected_instructions = code.size(),
	});
	harness.print_summary("arm64-gadget-simd-destination-residency");
}

} // namespace

int main()
{
	exact_run_shape();
	unsafe_or_short_runs_use_ordinary_gadgets();
	dirty_destination_is_flushed_before_linking();
	runtime_result_is_visible_to_the_next_instruction();
	return 0;
}
