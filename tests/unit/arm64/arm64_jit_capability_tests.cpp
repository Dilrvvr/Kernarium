// SPDX-License-Identifier: GPL-2.0-or-later
#include "arm64_jit_v2_exit_test_support.hpp"
#include "jit_test_support.hpp"
#include "cpu/arm64/jit/jit_test_api.hpp"
#include "cpu/arm64/jit/v2/v2_compiler.hpp"
#include "cpu/arm64/sme_profile.hpp"

#include <algorithm>
#include <array>
#include <span>

using namespace uml::emulator::tests;

namespace {

namespace v2 = uml::cpu::arm64::jit::v2;

constexpr std::uint64_t feature_gate_pc = 0x4f90'0000;

[[nodiscard]] constexpr std::uint32_t pstate_immediate(
	unsigned immediate, unsigned op2) noexcept
{
	return 0xd503'401fU | ((immediate & 15U) << 8U) |
		((op2 & 7U) << 5U);
}

[[nodiscard]] bool is_host_key_operation(std::uint32_t instruction)
{
	if ((instruction & 0xffff'c000U) == 0xdac1'0000U ||
	    (instruction & 0xffff'f800U) == 0xdac1'4000U ||
	    (instruction & 0xffe0'fc00U) == 0x9ac0'3000U ||
	    (instruction & 0xfedf'f800U) == 0xd61f'0800U ||
	    (instruction & 0xffff'fbffU) == 0xd65f'0bffU ||
	    (instruction & 0xff20'0400U) == 0xf820'0400U)
		return true;
	if ((instruction & 0xffff'f01fU) != 0xd503'201fU)
		return false;
	const unsigned immediate = (instruction >> 5) & 0x7fU;
	return immediate == 7U || immediate == 8U || immediate == 10U ||
		immediate == 12U || immediate == 14U ||
		(immediate >= 24U && immediate <= 31U);
}

/* No guest address or generic key operation executes a host PAuth word.
 * Disabled-key hints lower exactly like NOP. */
void pointer_authentication_uses_no_host_keys()
{
	constexpr std::uint64_t pc = 0x4fa0'0000;
	constexpr std::array supported{
		0xdac1'0020U, // pacia x0, x1
		0xdac1'23e0U, // paciza x0
		0xdac1'43e0U, // xpaci x0
		0xd503'20ffU, // xpaclri
		0x9ac2'3020U, // pacga x0, x1, x2
		0xd71f'083fU, // braa x1, sp
		0xd63f'081fU, // blraaz x0
		0xd65f'0bffU, // retaa
		0xf820'0420U, // ldraa x0, [x1]
		0xf8a0'0c20U, // ldrab x0, [x1]!
	};
	for (const auto instruction : supported) {
		const std::array guest{instruction};
		v2::UnitBuilder v2_unit{pc, guest.size()};
		v2::lower_unit(v2_unit, guest);
		require(v2_unit.ok() && !v2_exit_test::exits_illegal(v2_unit),
			"v2 rejected an allocated pointer authentication instruction");
		require(std::ranges::none_of(v2_unit.words(), is_host_key_operation));
	}
	const std::array nop{0xd503'201fU, 0xd400'0001U};
	v2::UnitBuilder v2_nop{pc, nop.size()};
	v2::lower_unit(v2_nop, nop);
	require(v2_nop.ok());
	for (const auto immediate :
	     {8U, 10U, 12U, 14U, 24U, 25U, 26U, 27U, 28U, 29U, 30U, 31U,
	      39U}) {
		const std::array guest{0xd503'201fU | immediate << 5,
				       0xd400'0001U};
		v2::UnitBuilder v2_unit{pc, guest.size()};
		v2::lower_unit(v2_unit, guest);
		require(v2_unit.ok() && std::ranges::equal(v2_unit.words(), v2_nop.words()),
			"v2 pointer authentication hint did more work than NOP");
		require(std::ranges::none_of(v2_unit.words(), is_host_key_operation));
	}
}

void v2_feature_gates(std::uint32_t instruction, uml::cpu::ArmFeature feature,
		      bool available, bool expected)
{
	auto host = uml::cpu::host_capabilities();
	host.supported.set(static_cast<std::size_t>(feature), available);
	if (feature == uml::cpu::ArmFeature::sme && !available)
		host.sme_svl_bytes = 0;
	const uml::cpu::HostCapabilitiesScope scope{host};
	const std::array guest{instruction};
	v2::UnitBuilder unit{feature_gate_pc, guest.size()};
	v2::lower_unit(unit, guest);
	require(unit.ok() && v2_exit_test::exits_illegal(unit) != expected,
		"v2 feature gate selected the wrong terminal");
	require(!unit.uses_vectors() && !unit.uses_fp_environment());
}

void require_translation_feature_gate(std::uint32_t instruction,
	uml::cpu::ArmFeature feature)
{
	v2_feature_gates(instruction, feature, false, false);
	v2_feature_gates(instruction, feature, true, true);
}

void stateful_system_instructions_are_translation_feature_gated()
{
	using uml::cpu::ArmFeature;

	for (unsigned immediate = 0; immediate < 16; ++immediate) {
		require_translation_feature_gate(
			pstate_immediate(immediate, 2), ArmFeature::dit);
		/* MSR TCO stays UNDEFINED even on an MTE host: it compiles to
		 * the same illegal terminal as an unallocated field. */

		v2_feature_gates(pstate_immediate(immediate, 4), ArmFeature::mte, true, false);
	}

	/* The virtual CPU implements neither FEAT_SSBS nor FEAT_FP8: MSR SSBS
	 * and MRS and MSR of FPMR compile to the same illegal terminal as an
	 * unknown word, even on a host that has them. It implements FEAT_SME
	 * exactly when the host profile does (the guest-SME policy), whatever
	 * the translation's features say; without it, SMSTART and SMSTOP are
	 * that terminal too. */
	for (unsigned immediate = 0; immediate < 16; ++immediate) {
		v2_feature_gates(pstate_immediate(immediate, 1), ArmFeature::ssbs, true, false);
		v2_feature_gates(pstate_immediate(immediate, 3), ArmFeature::sme,
				 false, false);
	}
	for (unsigned transfer = 0; transfer < 32; ++transfer)
		for (const std::uint32_t access : {0xd53b'4440U, 0xd51b'4440U})
			v2_feature_gates(access | transfer, ArmFeature::fp8, true, false);
}

/* LDAPR needs FEAT_LRCPC on the host, and STLUR, LDAPUR and its sign-extending
 * forms need FEAT_LRCPC2; without it each is UNDEFINED, retires nothing and
 * exits illegal. STLR and LDAR need neither. */
void ordered_accesses_need_their_host_feature()
{
	using uml::cpu::ArmFeature;

	const auto rebased = [](std::uint32_t form, unsigned base) {
		return (form & ~(31U << 5)) | base << 5;
	};
	for (const unsigned base : {5U, 31U}) {
		const auto ldapr = rebased(0x38bf'c0c4U, base); // ldaprb w4, [x6]


		v2_feature_gates(ldapr, ArmFeature::lrcpc, false, false);
		v2_feature_gates(ldapr, ArmFeature::lrcpc, true, true);
		v2_feature_gates(ldapr, ArmFeature::lrcpc2, false, true);
		for (const auto form :
		     {0xd900'00c2U,    // stlur x2, [x6]
		      0xd940'00c4U,    // ldapur x4, [x6]
		      0x9980'00c4U,    // ldapursw x4, [x6]
		      0x1980'00c4U,    // ldapursb x4, [x6]
		      0x59c0'00c4U}) { // ldapursh w4, [x6]
			const auto word = rebased(form, base);


			v2_feature_gates(word, ArmFeature::lrcpc2, false, false);
			v2_feature_gates(word, ArmFeature::lrcpc2, true, true);
			v2_feature_gates(word, ArmFeature::lrcpc, false, true);
		}
		for (const auto form : {0xc89f'fcc2U, 0xc8df'fcc4U}) { // stlr, ldar
			for (const auto missing :
			     {ArmFeature::lrcpc, ArmFeature::lrcpc2}) {

				v2_feature_gates(rebased(form, base), missing, false, true);
			}
		}
	}
}

} // namespace

int main()
{
	require(jit_available() == 1);
	require(uml::cpu::arm64::jit::testing::block_link_table_is_bounded(1));
	require(uml::cpu::arm64::jit::testing::block_link_table_is_bounded(7));
	pointer_authentication_uses_no_host_keys();
	stateful_system_instructions_are_translation_feature_gated();
	ordered_accesses_need_their_host_feature();
	require(uml::cpu::arm64::jit::testing::
		invalid_emitter_metadata_is_rejected_for_testing());
	return 0;
}
