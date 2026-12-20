// SPDX-License-Identifier: GPL-2.0-or-later
/* The AArch32 decoder (darwin/cpu/arm64/aarch32): the generated encoding
 * table, the IT rules, the profile's gates and the operands the Decode
 * pseudocode computes. The stored sample words and the exhaustive 16-bit
 * Thumb space are checked against the answers the generator computed
 * independently (tests/tooling/arm64/a32_expected.py) and against what LLVM
 * MC decodes. Thumb words are also decoded against the trees alone, every
 * 16-bit one and 32-bit ones at the edges of rows and prefixes and at random,
 * so the prefix tables read first cannot change an answer. The UNPREDICTABLE
 * encodings the decoder refuses are pinned by kind, each with the nearest word
 * that executes (unpredictable_pins.tsv, hand-curated and read by the corpus's
 * absent suite too). The data directory is the first argument. */
#include "aarch32_decoder/operands_digest.hpp"
#include "cpu/arm64/aarch32/decode.hpp"
#include "cpu/arm64/aarch32/decode_reference.hpp"
#include "cpu/arm64/aarch32/decode_support.hpp"
#include "require.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <map>
#include <random>
#include <sstream>
#include <string>
#include <vector>

namespace {

using ::uml::testing::require;
using namespace ::uml::cpu::arm64::aarch32;

using Row = std::vector<std::string>;

std::vector<Row> read_tsv(const std::string &path)
{
	std::ifstream input(path);
	require(input.is_open(), "the decoder test data is missing");
	std::vector<Row> rows;
	std::string line;
	std::getline(input, line);
	while (std::getline(input, line)) {
		Row row;
		std::stringstream stream(line);
		std::string cell;
		while (std::getline(stream, cell, '\t'))
			row.push_back(cell);
		rows.push_back(std::move(row));
	}
	return rows;
}

Form form_named(const std::string &name)
{
	static const std::map<std::string, Form> forms = [] {
		std::map<std::string, Form> result;
		for (std::size_t index = 0; index < kFormCount; ++index)
			result.emplace(kForms[index].name, static_cast<Form>(index));
		return result;
	}();
	const auto found = forms.find(name);
	require(found != forms.end(), "the test data names a form the table lacks");
	return found->second;
}

const char *status_name(Status status)
{
	switch (status) {
	case Status::ok:
		return "ok";
	case Status::nop:
		return "nop";
	case Status::undefined:
		return "undefined";
	}
	return "?";
}

const char *reason_name(Reason reason)
{
	switch (reason) {
	case Reason::none:
		return "none";
	case Reason::unallocated:
		return "unallocated";
	case Reason::unpredictable:
		return "unpredictable";
	case Reason::profile:
		return "profile";
	case Reason::feature:
		return "feature";
	}
	return "?";
}

const char *sysreg_name(SysReg sysreg)
{
	static const char *const names[] = {
		"none", "tpidruro", "tpidrurw_read", "tpidrurw_write", "cntfrq",
		"cntvct", "cp15_dsb", "cp15_dmb", "cp15_isb", "read_zero",
	};
	return names[static_cast<std::size_t>(sysreg)];
}

Isa isa_named(const std::string &name)
{
	return name == "A32" ? Isa::a32 : name == "T16" ? Isa::t16 : Isa::t32;
}

Instruction decode(Isa isa, std::uint32_t word, const Profile &profile, ItState it = {})
{
	return isa == Isa::a32 ? decode_a32(word, profile) : decode_thumb(word, it, profile);
}

const Profile complete;

[[noreturn]] void fail_word(const char *what, Isa isa, std::uint32_t word, const Instruction &result)
{
	std::fprintf(stderr, "%s: isa %d word %08x decoded %s %s %s\n", what, static_cast<int>(isa),
		word, result.info().name, status_name(result.status), reason_name(result.reason));
	std::abort();
}

/* The table ----------------------------------------------------------------- */

void test_table()
{
	require(kForms[static_cast<std::size_t>(Form::Undefined)].name == std::string("Undefined"));
	require(kForms[static_cast<std::size_t>(Form::ReservedHint)].name == std::string("ReservedHint"));
	for (std::size_t index = 0; index < kFormCount; ++index) {
		const FormInfo &info = kForms[index];
		require(info.name != nullptr && info.name[0] != '\0');
		require((info.program == kNoProgram) == (info.availability != Availability::implemented
			|| index < 2));
		if (info.feature != kNoFeature)
			require(info.level == Level::complete);
	}
	for (std::size_t index = 0; index < kRowCount; ++index) {
		require(kRows[index].form < kFormCount);
		require(kRows[index].constraint_first + kRows[index].constraint_count <= kConstraintCount);
	}
	for (const std::uint16_t root : kTreeRoots)
		require(root < kNodeCount);
	/* IT's operands sit where decode.cpp reads them. */
	const Instruction it = decode_thumb(0xBF080000, ItState{}, complete);
	require(it.form == Form::IT_T1 && it.status == Status::ok);
}

void test_it_state()
{
	/* ITT NE: firstcond 0001, mask 1100. */
	ItState state = ItState::from_it(1, 0b1100);
	require(state.active() && !state.last() && state.cond() == 1 && state.remaining() == 2);
	state = state.advance();
	require(state.active() && state.last() && state.cond() == 1 && state.remaining() == 1);
	state = state.advance();
	require(!state.active() && state.bits() == 0 && state.remaining() == 0);
	/* ITETT EQ: then, else, then, then. */
	state = ItState::from_it(0, 0b1001);
	require(state.cond() == 0 && state.remaining() == 4);
	state = state.advance();
	require(state.cond() == 1 && state.remaining() == 3);
	state = state.advance();
	require(state.cond() == 0 && state.remaining() == 2);
	state = state.advance();
	require(state.cond() == 0 && state.last());
	require(state.advance().bits() == 0);
	/* IT AL with an else-less block of one. */
	state = ItState::from_it(14, 0b1000);
	require(state.cond() == 14 && state.last() && state.remaining() == 1);
}

void test_support_helpers()
{
	using namespace ::uml::cpu::arm64::aarch32::detail;
	require(sint(0xFF, 8) == -1 && sint(0x7F, 8) == 127 && sint(0x80000000, 32) == -2147483648LL);
	require(lowest_set_bit(0, 8) == 8 && lowest_set_bit(0x10, 8) == 4);
	require(decode_imm_shift(0, 5).amount == 5 && decode_imm_shift(1, 0).amount == 32);
	require(decode_imm_shift(2, 0).type == SRType::ASR && decode_imm_shift(3, 0).type == SRType::RRX);
	require(decode_imm_shift(3, 4).type == SRType::ROR && decode_imm_shift(3, 4).amount == 4);
	/* ARM modified immediates: 0xFF ror 8, with the carry-out of a rotation. */
	require(a32_expand_imm(0x4FF) == 0xFF000000 && a32_expand_imm_c(0x4FF).carry == 1);
	require(a32_expand_imm_c(0x0FF).carry_in && a32_expand_imm(0x0FF) == 0xFF);
	require(t32_expand_imm(0x1AB) == 0x00AB00AB && t32_expand_imm(0x2AB) == 0xAB00AB00);
	require(t32_expand_imm(0x3AB) == 0xABABABAB && t32_expand_imm_c(0x3AB).carry_in);
	require(t32_expand_imm(0x4FF) == 0x7F800000 && !t32_expand_imm_c(0x4FF).carry_in);
	require(t32_expand_imm(0x8FF) == 0x007F8000 && t32_expand_imm(0xC7F) == 0x0000FF00);
	/* VFPExpandImm: 0x70 is 1.0 and 0xF0 is -1.0 in single and double. */
	require(vfp_expand_imm(0x70, 32) == 0x3F800000 && vfp_expand_imm(0xF0, 32) == 0xBF800000);
	require(vfp_expand_imm(0x70, 64) == 0x3FF0000000000000ULL);
	require(vfp_expand_imm(0x70, 16) == 0x3C00);
	/* AdvSIMDExpandImm: byte replication and the per-byte mask. */
	require(advsimd_expand_imm(0, 0, 0xAB) == 0x000000AB000000ABULL);
	require(advsimd_expand_imm(0, 0xE, 0xAB) == 0xABABABABABABABABULL);
	require(advsimd_expand_imm(1, 0xE, 0xA5) == 0xFF00FF0000FF00FFULL);
	require(advsimd_expand_imm(0, 0xF, 0x70) == 0x3F8000003F800000ULL);
	require(fp_decode_rm(0) == FPRounding::TIEAWAY && fp_decode_rm(3) == FPRounding::NEGINF);
}

/* Hand-checked decodes -------------------------------------------------------- */

struct Expectation {
	Isa isa;
	std::uint32_t word;
	const char *form;
	Status status;
	Reason reason;
};

void expect(const Expectation &want, const Profile &profile = complete, ItState it = {})
{
	const Instruction result = decode(want.isa, want.word, profile, it);
	if (std::string(result.info().name) != want.form || result.status != want.status
		|| result.reason != want.reason)
		fail_word(want.form, want.isa, want.word, result);
}

void test_forms()
{
	constexpr Status ok = Status::ok;
	constexpr Status nop = Status::nop;
	constexpr Status bad = Status::undefined;
	const Expectation cases[] = {
		{Isa::a32, 0xe0910002, "ADDS_r_A1", ok, Reason::none},
		{Isa::a32, 0xe12fff1e, "BX_A1", ok, Reason::none},
		/* BXJ behaves as BX; CPS is a NOP at EL0. */
		{Isa::a32, 0xe12fff20, "BXJ_A1", ok, Reason::none},
		{Isa::a32, 0xf10c0080, "CPSID_A1_AS", nop, Reason::none},
		{Isa::t16, 0xb6720000, "CPSID_T1_AS", nop, Reason::none},
		/* UDF and the hints are instructions; reserved hints are NOPs. */
		{Isa::a32, 0xe7f000f0, "UDF_A1", ok, Reason::none},
		{Isa::a32, 0xe320f000, "NOP_A1", ok, Reason::none},
		{Isa::a32, 0xe320f0ff, "DBG_A1", ok, Reason::none},
		{Isa::a32, 0xe320f0a0, "ReservedHint", nop, Reason::none},
		/* SWP is not in Armv8 AArch32 at all; SETEND BE and the privileged
		 * forms are UNDEFINED at EL0, and SETEND LE is a NOP. */
		{Isa::a32, 0xe1000090, "Undefined", bad, Reason::unallocated},
		{Isa::a32, 0xf1010000, "SETEND_A1", nop, Reason::none},
		{Isa::a32, 0xf1010200, "SETEND_A1", bad, Reason::profile},
		{Isa::t16, 0xb6500000, "SETEND_T1", nop, Reason::none},
		{Isa::t16, 0xb6580000, "SETEND_T1", bad, Reason::profile},
		{Isa::a32, 0xe14f0000, "MRS_A1_AS", bad, Reason::profile},
		{Isa::a32, 0xe10f0000, "MRS_A1_AS", ok, Reason::none},
		{Isa::a32, 0xe128f000, "MSR_r_A1_AS", ok, Reason::none},
		{Isa::a32, 0xe16ff000, "MSR_r_A1_AS", bad, Reason::profile},
		{Isa::a32, 0xe8f00006, "LDM_A1", ok, Reason::none},
		{Isa::a32, 0xe8d08002, "LDM_e_A1_AS", bad, Reason::profile},
		{Isa::a32, 0xf96d0513, "SRSDB_A1_AS", bad, Reason::profile},
		{Isa::a32, 0xf8bd0a00, "RFEIA_A1_AS", bad, Reason::profile},
		{Isa::a32, 0xe160006e, "ERET_A1", bad, Reason::profile},
		{Isa::a32, 0xe1400070, "HVC_A1", bad, Reason::profile},
		/* An exception return through a data-processing instruction. */
		{Isa::a32, 0xe25ef004, "SUBS_i_A1", bad, Reason::unpredictable},
		{Isa::a32, 0xe24ef004, "SUB_i_A1", ok, Reason::none},
		/* CMP (register) T2 with two low registers executes as the compare
		 * (cmp r0,r1; cmp r0,r0; cmp r7,r7); with the PC as an operand
		 * (cmp r0,pc; cmp pc,r0; cmp pc,pc) it stays UNPREDICTABLE. */
		{Isa::t16, 0x45080000, "CMP_r_T2", ok, Reason::none},
		{Isa::t16, 0x45000000, "CMP_r_T2", ok, Reason::none},
		{Isa::t16, 0x453f0000, "CMP_r_T2", ok, Reason::none},
		{Isa::t16, 0x45780000, "CMP_r_T2", bad, Reason::unpredictable},
		{Isa::t16, 0x45870000, "CMP_r_T2", bad, Reason::unpredictable},
		{Isa::t16, 0x45ff0000, "CMP_r_T2", bad, Reason::unpredictable},
		/* T32 STM, STMDB, LDM and LDMDB of one register execute as a
		 * one-word transfer, with and without writeback; {sp!, pc} and
		 * {sp!, lr} are pops and pushes of one register. */
		{Isa::t32, 0xe8800004, "STM_T2", ok, Reason::none},
		{Isa::t32, 0xe8a00004, "STM_T2", ok, Reason::none},
		{Isa::t32, 0xe9000004, "STMDB_T1", ok, Reason::none},
		{Isa::t32, 0xe9200004, "STMDB_T1", ok, Reason::none},
		{Isa::t32, 0xe92d4000, "STMDB_T1", ok, Reason::none},
		{Isa::t32, 0xe8900004, "LDM_T2", ok, Reason::none},
		{Isa::t32, 0xe8b00004, "LDM_T2", ok, Reason::none},
		{Isa::t32, 0xe8bd0004, "LDM_T2", ok, Reason::none},
		{Isa::t32, 0xe8bd8000, "LDM_T2", ok, Reason::none},
		{Isa::t32, 0xe9100004, "LDMDB_T1", ok, Reason::none},
		{Isa::t32, 0xe9300004, "LDMDB_T1", ok, Reason::none},
		{Isa::t32, 0xe9308000, "LDMDB_T1", ok, Reason::none},
		/* The rest of what the XML calls UNPREDICTABLE stays: an empty
		 * list, the PC as the base, writeback of a base in the list, the SP
		 * or the PC stored and the SP loaded. */
		{Isa::t32, 0xe8800000, "STM_T2", bad, Reason::unpredictable},
		{Isa::t32, 0xe9000000, "STMDB_T1", bad, Reason::unpredictable},
		{Isa::t32, 0xe8900000, "LDM_T2", bad, Reason::unpredictable},
		{Isa::t32, 0xe9100000, "LDMDB_T1", bad, Reason::unpredictable},
		{Isa::t32, 0xe88f0004, "STM_T2", bad, Reason::unpredictable},
		{Isa::t32, 0xe90f0004, "STMDB_T1", bad, Reason::unpredictable},
		{Isa::t32, 0xe89f0004, "LDM_T2", bad, Reason::unpredictable},
		{Isa::t32, 0xe91f0004, "LDMDB_T1", bad, Reason::unpredictable},
		{Isa::t32, 0xe8a20004, "STM_T2", bad, Reason::unpredictable},
		{Isa::t32, 0xe9220004, "STMDB_T1", bad, Reason::unpredictable},
		{Isa::t32, 0xe8b20004, "LDM_T2", bad, Reason::unpredictable},
		{Isa::t32, 0xe9320004, "LDMDB_T1", bad, Reason::unpredictable},
		{Isa::t32, 0xe8a00003, "STM_T2", bad, Reason::unpredictable},
		{Isa::t32, 0xe8802000, "STM_T2", bad, Reason::unpredictable},
		{Isa::t32, 0xe8808000, "STM_T2", bad, Reason::unpredictable},
		{Isa::t32, 0xe9002000, "STMDB_T1", bad, Reason::unpredictable},
		{Isa::t32, 0xe9008000, "STMDB_T1", bad, Reason::unpredictable},
		{Isa::t32, 0xe8902000, "LDM_T2", bad, Reason::unpredictable},
		{Isa::t32, 0xe9102000, "LDMDB_T1", bad, Reason::unpredictable},
		/* VMRS and VMSR reach FPSCR only. */
		{Isa::a32, 0xeef10a10, "VMRS_A1_AS", ok, Reason::none},
		{Isa::a32, 0xeef1fa10, "VMRS_A1_AS", ok, Reason::none},
		{Isa::a32, 0xeef00a10, "VMRS_A1_AS", bad, Reason::profile},
		{Isa::a32, 0xeee10a10, "VMSR_A1_AS", ok, Reason::none},
		{Isa::a32, 0xeee80a10, "VMSR_A1_AS", bad, Reason::profile},
		/* Coprocessor accesses outside the profile's registers. */
		{Isa::a32, 0xee110e10, "MRC_A1", bad, Reason::profile},
		{Isa::a32, 0xee0d0f70, "MCR_A1", bad, Reason::profile},
		/* The Armv8 and optional extensions. */
		{Isa::a32, 0xe1910c9f, "LDA_A1", ok, Reason::none},
		{Isa::a32, 0xe1010042, "CRC32B_A1", ok, Reason::none},
		{Isa::a32, 0xf3b00302, "AESE_A1", ok, Reason::none},
		{Isa::a32, 0xfe800a81, "VMAXNM_A2_S", ok, Reason::none},
		{Isa::a32, 0xeeb30b41, "VCVTB_A1_HD", ok, Reason::none},
		{Isa::a32, 0xeeb30a60, "VCVTB_A1_HS", ok, Reason::none},
		{Isa::t32, 0xf3bf8f5b, "DMB_T1", ok, Reason::none},
		{Isa::t32, 0xe8dff000, "TBB_T1", ok, Reason::none},
		{Isa::t32, 0xfb91f0f2, "SDIV_T1", ok, Reason::none},
		{Isa::t32, 0xf85dfb04, "LDR_i_T4_post", ok, Reason::none},
		{Isa::t16, 0xbd100000, "POP_T1", ok, Reason::none},
		{Isa::t32, 0xee1d0f70, "MRC_T1", ok, Reason::none},
		{Isa::t32, 0xf7ffffff, "BL_i_T1", ok, Reason::none},
	};
	for (const Expectation &want : cases)
		expect(want);
	/* A load of the PC alone is a branch: in an IT block it must be last. */
	for (const std::uint32_t word : {0xe8bd8000U, 0xe9108000U}) {
		const char *form = word >> 24 == 0xe9U ? "LDMDB_T1" : "LDM_T2";
		expect({Isa::t32, word, form, ok, Reason::none}, complete, ItState{0x08});
		expect({Isa::t32, word, form, bad, Reason::unpredictable}, complete,
			ItState{0x04});
	}
}

void test_features()
{
	/* The profile has the integer instructions, the Armv8 acquire/release
	 * group, VFP and NEON, and the other Armv8 additions whatever the
	 * optional features are. */
	const Expectation integer{Isa::a32, 0xe0910002, "ADDS_r_A1", Status::ok, Reason::none};
	const Expectation neon{Isa::a32, 0xf2220844, "VADD_i_A1_Q", Status::ok, Reason::none};
	const Expectation lda{Isa::a32, 0xe1910c9f, "LDA_A1", Status::ok, Reason::none};
	const Expectation vsel{Isa::a32, 0xfe800a81, "VMAXNM_A2_S", Status::ok, Reason::none};
	for (const Expectation &want : {integer, neon, lda, vsel}) {
		expect(want);
		expect(want, Profile{FeatureSet{}});
	}
	/* A feature the profile lacks makes its instructions UNDEFINED, and no
	 * other. */
	Profile no_crc{FeatureSet::all().without(Feature::crc32)};
	expect({Isa::a32, 0xe1010042, "CRC32B_A1", Status::undefined, Reason::feature}, no_crc);
	expect({Isa::t16, 0x18880000, "ADD_r_T1", Status::ok, Reason::none}, no_crc);
	Profile no_aes{FeatureSet::all().without(Feature::aes)};
	expect({Isa::a32, 0xf3b00302, "AESE_A1", Status::undefined, Reason::feature}, no_aes);
	/* VMULL.P64 checks FEAT_PMULL in its Decode pseudocode. */
	Profile no_pmull{FeatureSet::all().without(Feature::pmull)};
	expect({Isa::a32, 0xf2a10e02, "VMULL_i_A1", Status::ok, Reason::none});
	expect({Isa::a32, 0xf2a10e02, "VMULL_i_A1", Status::undefined, Reason::feature}, no_pmull);
	/* The T32 form's Decode pseudocode calls a missing FEAT_PMULL
	 * UNPREDICTABLE, after the same call for an IT block. The reason is the
	 * feature, in and out of a block; with the feature an IT block stays
	 * UNPREDICTABLE, and the encodings the program refuses earlier (U set,
	 * size 1) stay unallocated. */
	constexpr std::uint32_t p64 = 0xefaa0e00; /* vmull.p64 q0, d10, d0 */
	const ItState in_it = ItState::from_it(0, 0b1000);
	expect({Isa::t32, p64, "VMULL_i_T1", Status::ok, Reason::none});
	expect({Isa::t32, p64, "VMULL_i_T1", Status::undefined, Reason::feature}, no_pmull);
	expect(
		{Isa::t32, p64, "VMULL_i_T1", Status::undefined, Reason::unpredictable}, complete, in_it);
	expect({Isa::t32, p64, "VMULL_i_T1", Status::undefined, Reason::feature}, no_pmull, in_it);
	expect({Isa::t32, p64, "VMULL_i_T1", Status::undefined, Reason::feature}, Profile{FeatureSet{}},
		in_it);
	/* An odd Vd is refused after the feature, as the A32 form does. */
	expect({Isa::t32, 0xefaa1e00, "VMULL_i_T1", Status::undefined, Reason::feature}, no_pmull);
	expect({Isa::a32, 0xf2a11e02, "VMULL_i_A1", Status::undefined, Reason::feature}, no_pmull);
	expect({Isa::t32, 0xefaa1e00, "VMULL_i_T1", Status::undefined, Reason::unallocated});
	/* The other VMULL (integer) forms need no feature, in a block or not. */
	expect({Isa::t32, 0xefaa0c00, "VMULL_i_T1", Status::ok, Reason::none}, no_pmull, in_it);
	expect({Isa::t32, 0xefaa0c00, "VMULL_i_T1", Status::ok, Reason::none}, no_pmull);
	expect({Isa::t32, 0xffaa0e00, "VMULL_i_T1", Status::undefined, Reason::unallocated}, no_pmull);
	expect({Isa::t32, 0xef9a0e00, "VMULL_i_T1", Status::undefined, Reason::unallocated}, no_pmull);
	/* FEAT_FP16 gates the half-precision forms of VABS. */
	Profile no_fp16{FeatureSet::all().without(Feature::fp16)};
	const Instruction half = decode_a32(0xeeb009c1, complete);
	require(half.status == Status::ok);
	const Instruction half_no = decode_a32(0xeeb009c1, no_fp16);
	require(half_no.status == Status::undefined && half_no.reason == Reason::feature);
}

void test_coprocessor_registers()
{
	struct Case {
		Isa isa;
		std::uint32_t word;
		SysReg want;
	};
	const Case cases[] = {
		{Isa::a32, 0xee1d0f70, SysReg::tpidruro},
		{Isa::a32, 0xee1d0f50, SysReg::tpidrurw_read},
		{Isa::a32, 0xee0d0f50, SysReg::tpidrurw_write},
		{Isa::a32, 0xee1e0f10, SysReg::cntfrq},
		{Isa::a32, 0xee070fba, SysReg::cp15_dmb},
		{Isa::a32, 0xee070f9a, SysReg::cp15_dsb},
		{Isa::a32, 0xee070f95, SysReg::cp15_isb},
		{Isa::a32, 0xec510f1e, SysReg::cntvct},
		{Isa::t32, 0xee1d0f70, SysReg::tpidruro},
		{Isa::t32, 0xee0d0f50, SysReg::tpidrurw_write},
		{Isa::t32, 0xec510f1e, SysReg::cntvct},
		/* PMUSERENR and the Jazelle ID register read as zero. */
		{Isa::a32, 0xee191f1e, SysReg::read_zero},
		{Isa::a32, 0xeef01e10, SysReg::read_zero},
		{Isa::a32, 0xeef0fe10, SysReg::read_zero},
		{Isa::t32, 0xee191f1e, SysReg::read_zero},
		{Isa::t32, 0xeef01e10, SysReg::read_zero},
	};
	for (const Case &c : cases) {
		const Instruction result = decode(c.isa, c.word, complete);
		if (result.status != Status::ok || result.sysreg != c.want)
			fail_word("coprocessor register", c.isa, c.word, result);
	}
}

/* Operands the Decode pseudocode computes, checked against the assembly. */
void test_operands()
{
	Instruction i = decode_a32(0xe0910002, complete); /* adds r0, r1, r2 */
	require(i.operands.d == 0 && i.operands.n == 1 && i.operands.m == 2 && i.operands.setflags);
	require(i.operands.shift_t == SRType::LSL && i.operands.shift_n == 0);
	i = decode_a32(0x00810002, complete); /* addeq r0, r1, r2 */
	require(i.cond == 0 && !i.operands.setflags);
	/* ADD r0, r1, r2, lsl #3 */
	i = decode_a32(0xe0810182, complete);
	require(i.operands.shift_t == SRType::LSL && i.operands.shift_n == 3 && i.operands.m == 2);
	/* AND takes the raw imm12 (the XML expands it at execution). */
	i = decode_a32(0xe20104ff, complete);
	require(i.operands.a32 && i.operands.imm == 0x4ff && !i.operands.setflags);
	/* mov r0, #0xff000000 (ARM modified immediate, rotated; carry-out set) */
	i = decode_a32(0xe3a004ff, complete);
	require(static_cast<std::uint32_t>(i.operands.imm32) == 0xFF000000 && !i.operands.carry_flags
		&& i.operands.carry == 1);
	/* movs r0, #0xff: the carry-out is the carry flag. */
	i = decode_a32(0xe3b000ff, complete);
	require(static_cast<std::uint32_t>(i.operands.imm32) == 0xFF && i.operands.carry_flags
		&& i.operands.setflags);
	/* ldr r0, [r1, #-8]! : pre-indexed, subtracting, writeback */
	i = decode_a32(0xe5310008, complete);
	require(i.operands.t == 0 && i.operands.n == 1 && !i.operands.add && i.operands.index
		&& i.operands.wback && static_cast<std::uint32_t>(i.operands.imm32) == 8);
	/* ldm r0, {r1, r2} */
	i = decode_a32(0xe8900006, complete);
	require(i.operands.n == 0 && i.operands.registers == 0x0006 && !i.operands.wback);
	/* ldrex r0, [r1] */
	i = decode_a32(0xe1910f9f, complete);
	require(i.operands.t == 0 && i.operands.n == 1);
	/* cmp r0, r1 in CMP (register) T2 */
	i = decode_thumb(0x45080000, ItState{}, complete);
	require(i.status == Status::ok && i.operands.n == 0 && i.operands.m == 1 && i.length == 2);
	require(i.operands.shift_t == SRType::LSL && i.operands.shift_n == 0);
	/* stm.w r0,{r2}: a block transfer of one register */
	i = decode_thumb(0xe8800004, ItState{}, complete);
	require(i.status == Status::ok && i.operands.n == 0 && i.operands.registers == 0x0004
		&& !i.operands.wback && i.length == 4);
	/* mrs r0, apsr */
	i = decode_a32(0xe10f0000, complete);
	require(i.operands.d == 0 && !i.operands.read_spsr);
	/* movw r0, #0x1234 */
	i = decode_a32(0xe3010234, complete);
	require(i.status == Status::ok && i.operands.d == 0 && static_cast<std::uint32_t>(i.operands.imm32) == 0x1234);
	/* A Thumb flag-setting 16-bit instruction sets flags only outside IT. */
	i = decode_thumb(0x18880000, ItState{}, complete); /* adds r0, r1, r2 */
	require(i.status == Status::ok && i.operands.setflags && i.operands.d == 0
		&& i.operands.n == 1 && i.operands.m == 2 && i.length == 2);
	i = decode_thumb(0x18880000, ItState::from_it(0, 0b1000), complete); /* addeq */
	require(i.status == Status::ok && !i.operands.setflags && i.in_it && i.last_in_it && i.cond == 0);
	/* vadd.i32 q0, q1, q2 */
	i = decode_a32(0xf2220844, complete);
	require(i.operands.d == 0 && i.operands.n == 2 && i.operands.m == 4 && i.operands.regs == 2
		&& i.operands.esize == 32 && i.operands.elements == 2);
}

void test_thumb_it()
{
	/* it eq; addeq r0, r1, r2 */
	Instruction it = decode_thumb(0xBF080000, ItState{}, complete);
	require(it.status == Status::ok && it.length == 2 && it.it_length == 1 && !it.in_it);
	require(it.next_it == ItState::from_it(0, 8));
	Instruction add = decode_thumb(0x18880000, it.next_it, complete);
	require(add.cond == 0 && add.in_it && add.last_in_it && !add.operands.setflags);
	require(add.next_it.bits() == 0);
	/* itt ne; movne; movne */
	it = decode_thumb(0xBF1C0000, ItState{}, complete);
	require(it.it_length == 2 && it.next_it == ItState::from_it(1, 0b1100));
	Instruction first = decode_thumb(0x20010000, it.next_it, complete);
	require(first.cond == 1 && first.in_it && !first.last_in_it && first.next_it.last());
	Instruction second = decode_thumb(0x21020000, first.next_it, complete);
	require(second.cond == 1 && second.last_in_it && second.next_it.bits() == 0);
	/* IT inside an IT block, and IT with a bad condition, are UNPREDICTABLE. */
	const Instruction nested = decode_thumb(0xBF080000, ItState::from_it(0, 8), complete);
	require(nested.status == Status::undefined && nested.reason == Reason::unpredictable);
	const Instruction bad_cond = decode_thumb(0xBFF80000, ItState{}, complete);
	require(bad_cond.status == Status::undefined && bad_cond.reason == Reason::unpredictable);
	/* A branch inside a block must be its last instruction. */
	const Instruction branch_mid = decode_thumb(0x47700000, ItState::from_it(0, 0b1100), complete);
	require(branch_mid.status == Status::undefined);
	const Instruction branch_last = decode_thumb(0x47700000, ItState::from_it(0, 0b1000), complete);
	require(branch_last.status == Status::ok);
	/* B<c> is not allowed inside a block. */
	require(decode_thumb(0xd0fe0000, ItState::from_it(0, 8), complete).status == Status::undefined);
	require(decode_thumb(0xd0fe0000, ItState{}, complete).cond == 0);
	/* BKPT executes whatever the block's condition. */
	const Instruction bkpt = decode_thumb(0xbe010000, ItState::from_it(1, 8), complete);
	require(bkpt.status == Status::ok && bkpt.cond == 14);
	/* UDF is undefined whatever the block's condition, as on a Cortex-A72. */
	const Instruction udf16 = decode_thumb(0xde000000, ItState::from_it(1, 8), complete);
	require(udf16.status == Status::ok && udf16.form == Form::UDF_T1 && udf16.cond == 14);
	const Instruction udf32 = decode_thumb(0xf7f1a001, ItState::from_it(1, 8), complete);
	require(udf32.status == Status::ok && udf32.form == Form::UDF_T2 && udf32.cond == 14);
	/* Thumb lengths. */
	require(thumb_length(0xE7FE) == 2 && thumb_length(0xE800) == 4 && thumb_length(0xF000) == 4);
}

/* The UNPREDICTABLE encodings a Cortex-A72 runs (decode.cpp, executes_although_unpredictable):
 * each word it measured, in the IT state the measurement used, and the words beside it that
 * stay refused. The pinned encodings (unpredictable_pins.tsv) repeat the refused ones for the
 * corpus. */
void test_measured_encodings()
{
	const ItState eq = ItState::from_it(0, 0b1000);
	const ItState eq_first = ItState::from_it(0, 0b1100);
	const auto refused = [](Isa isa, std::uint32_t word, ItState it, Form form) {
		const Instruction result = decode(isa, word, complete, it);
		if (result.status != Status::undefined || result.reason != Reason::unpredictable
			|| result.form != form || result.cond != 14)
			fail_word("measured neighbour", isa, word, result);
	};
	/* MOV (register) T2 of 0x0000..0x003f: LSL Rd, Rm, #0, flagless in a block. */
	for (const std::uint32_t word : {0x00000000U, 0x00080000U, 0x00190000U, 0x003f0000U}) {
		const Instruction in_block = decode_thumb(word, eq, complete);
		require(in_block.status == Status::ok && in_block.reason == Reason::none
			&& in_block.form == Form::MOV_r_T2 && in_block.cond == 0 && in_block.in_it
			&& in_block.last_in_it && in_block.next_it.bits() == 0,
			"MOV (register) T2 of 0x0000..0x003f in an IT block executes");
		require(!in_block.operands.setflags && in_block.operands.shift_t == SRType::LSL
			&& in_block.operands.shift_n == 0
			&& in_block.operands.m == (word >> 19 & 7U) && in_block.operands.d == (word >> 16 & 7U),
			"the MOV in an IT block is flagless and moves Rm to Rd");
		const Instruction first = decode_thumb(word, eq_first, complete);
		require(first.status == Status::ok && first.cond == 0 && !first.last_in_it
			&& first.next_it.last(),
			"the MOV in an IT block advances the block");
		const Instruction outside = decode_thumb(word, ItState{}, complete);
		require(outside.status == Status::ok && outside.form == Form::MOV_r_T2
			&& outside.operands.setflags && !outside.in_it,
			"outside an IT block the same word is MOVS");
	}
	/* CSDB: a condition on the A32 word and an IT block around the T32 one change nothing. */
	for (const std::uint32_t word : {0x0320f014U, 0x1320f014U, 0x5320f014U}) {
		const Instruction result = decode_a32(word, complete);
		require(result.status == Status::ok && result.reason == Reason::none
			&& result.form == Form::CSDB_A1 && result.cond == static_cast<int>(word >> 28),
			"a conditional A32 CSDB executes under its condition");
	}
	const Instruction csdb = decode_thumb(0xf3af8014, eq, complete);
	require(csdb.status == Status::ok && csdb.form == Form::CSDB_T1 && csdb.cond == 0
		&& csdb.in_it && csdb.last_in_it && csdb.next_it.bits() == 0,
		"a T32 CSDB in an IT block executes under the block's condition");
	require(decode_thumb(0xf3af8014, ItState{}, complete).cond == 14, "T32 CSDB outside a block");
	/* SSBB and PSSBB are barriers, which ignore the block's condition as DSB does. */
	for (const std::uint32_t word : {0xf3bf8f40U, 0xf3bf8f44U}) {
		const Instruction result = decode_thumb(word, eq_first, complete);
		require(result.status == Status::ok && result.reason == Reason::none && result.cond == 14
			&& result.in_it && !result.last_in_it && result.next_it.last()
			&& (result.form == Form::SSBB_T1 || result.form == Form::PSSBB_T1),
			"SSBB and PSSBB in an IT block execute and advance it");
	}
	/* An empty CPS mask outside a block is a NOP. */
	for (const std::uint32_t word : {0xf1080000U, 0xf10a0000U, 0xf10c0000U, 0xf10e0000U}) {
		const Instruction result = decode_a32(word, complete);
		require(result.status == Status::nop && result.reason == Reason::none && result.cond == 14,
			"an A32 CPSIE or CPSID with an empty mask is a NOP");
	}
	for (const std::uint32_t word : {0xf3af8400U, 0xf3af8500U, 0xf3af8600U, 0xf3af8700U}) {
		const Instruction result = decode_thumb(word, ItState{}, complete);
		require(result.status == Status::nop && result.reason == Reason::none && result.cond == 14
			&& result.length == 4,
			"a T32 CPSIE or CPSID with an empty mask is a NOP");
		refused(Isa::t32, word, eq, result.form);
	}
	/* The words beside them stay refused. Every other mode, with M clear or set, keeps an
	 * empty mask refused: each of the 31 modes on each of the eight forms. */
	const struct
	{
		Isa isa;
		std::uint32_t word;
		Form form;
	} empty_masks[] = {
		{Isa::a32, 0xf1080000, Form::CPSIE_A1_AS},
		{Isa::a32, 0xf10a0000, Form::CPSIE_A1_ASM},
		{Isa::a32, 0xf10c0000, Form::CPSID_A1_AS},
		{Isa::a32, 0xf10e0000, Form::CPSID_A1_ASM},
		{Isa::t32, 0xf3af8400, Form::CPSIE_T2_AS},
		{Isa::t32, 0xf3af8500, Form::CPSIE_T2_ASM},
		{Isa::t32, 0xf3af8600, Form::CPSID_T2_AS},
		{Isa::t32, 0xf3af8700, Form::CPSID_T2_ASM},
	};
	for (const auto &mask : empty_masks)
		for (std::uint32_t mode = 1; mode < 32; ++mode)
			refused(mask.isa, mask.word | mode, ItState{}, mask.form);
	refused(Isa::t16, 0xb6600000, ItState{}, Form::CPSIE_T1_AS);
	refused(Isa::t16, 0xb6700000, ItState{}, Form::CPSID_T1_AS);
	refused(Isa::t16, 0xb6600000, eq, Form::CPSIE_T1_AS);
	refused(Isa::t16, 0xb6700000, eq, Form::CPSID_T1_AS);
	refused(Isa::a32, 0xf1080001, ItState{}, Form::CPSIE_A1_AS);
	refused(Isa::a32, 0xf10c0001, ItState{}, Form::CPSID_A1_AS);
	refused(Isa::t32, 0xf3af8401, ItState{}, Form::CPSIE_T2_AS);
	refused(Isa::t32, 0xf3af8601, ItState{}, Form::CPSID_T2_AS);
	refused(Isa::a32, 0xf10201df, ItState{}, Form::CPS_A1_AS);
	refused(Isa::t32, 0xf3af81c0, ItState{}, Form::CPS_T2_AS);
	refused(Isa::a32, 0x5320f214, ItState{}, Form::CSDB_A1);
	refused(Isa::t32, 0xf3a08014, eq, Form::CSDB_T1);
	refused(Isa::t32, 0xf3bf8f70, eq, Form::SB_T1);
}

/* The prefix tables against the trees ----------------------------------------- */

bool same(const Instruction &left, const Instruction &right)
{
	return left.form == right.form && left.status == right.status && left.reason == right.reason
		&& left.isa == right.isa && left.length == right.length && left.cond == right.cond
		&& left.in_it == right.in_it && left.last_in_it == right.last_in_it
		&& left.sysreg == right.sysreg && left.it_length == right.it_length
		&& left.next_it == right.next_it && left.word == right.word
		&& operands_equal(left.operands, right.operands);
}

void expect_as_tree(std::uint32_t word, ItState it, const Profile &profile)
{
	const Instruction table = decode_thumb(word, it, profile);
	const Instruction tree = decode_thumb_by_tree(word, it, profile);
	if (!same(table, tree)) {
		std::fprintf(stderr, "IT %02x: the tree decodes %s\n", it.bits(), tree.info().name);
		fail_word("prefix table", table.isa, word, table);
	}
}

/* Every halfword in every IT state, with the whole profile and with none, and
 * with each feature alone absent outside an IT block. The row depends on
 * neither, so this is every answer there is. */
void test_t16_table_against_tree()
{
	const Profile none{FeatureSet{}};
	std::vector<Profile> one_absent;
	for (unsigned feature = 0; feature < 32; ++feature)
		if (FeatureSet::all().has(static_cast<Feature>(feature)))
			one_absent.push_back({FeatureSet::all().without(static_cast<Feature>(feature))});
	require(one_absent.size() == 14, "a feature was added: the profiles here are stale");
	std::size_t from_table = 0;
	const std::uint64_t before = prefix_table_uses();
	for (std::uint32_t halfword = 0; halfword < 0xE800; ++halfword) {
		const std::uint32_t word = halfword << 16;
		from_table += kT16Rows[halfword << 16 >> kT16PrefixShift] != kNoT16Row;
		for (unsigned it = 0; it < 256; ++it) {
			expect_as_tree(word, ItState{static_cast<std::uint8_t>(it)}, complete);
			/* The lower halfword is not part of a 16-bit instruction,
			 * so the answer must not show it. */
			expect_as_tree(
				word | 0xFFFF, ItState{static_cast<std::uint8_t>(it)}, none);
		}
		for (const Profile &profile : one_absent)
			expect_as_tree(word, ItState{}, profile);
	}
	/* The test means something only while the table answers most words. */
	require(from_table > 0xE800 / 4 * 3, "the table answers too few 16-bit words");
	/* Equal answers would also come from a decoder that never read it. */
	require(prefix_table_uses() - before == from_table * (2 * 256 + one_absent.size()),
		"decode_thumb() does not take its rows from the table");
}

/* Which rows the T32 tree can answer with. */
std::vector<bool> wide_rows()
{
	std::vector<bool> rows(kRowCount);
	std::vector<bool> seen(kNodeCount);
	std::vector<std::uint16_t> pending{kTreeRoots[static_cast<std::size_t>(Isa::t32)]};
	while (!pending.empty()) {
		const std::uint16_t index = pending.back();
		pending.pop_back();
		if (seen[index])
			continue;
		seen[index] = true;
		const Node &node = kNodes[index];
		if (node.bit >= 0)
			pending.insert(pending.end(), {node.first, node.second});
		else
			for (unsigned leaf = 0; leaf < node.second; ++leaf)
				rows[kLeafRows[node.first + leaf]] = true;
	}
	return rows;
}

/* The walk of a 32-bit word starts at a node its upper bits pick. The words at
 * the edges of every row the tree can answer with and of every prefix, each
 * form's witness and a fixed draw of random words. */
void test_t32_starts_against_tree()
{
	const Profile none{FeatureSet{}};
	std::mt19937 random{0x7432};
	std::uint64_t checked = 0;
	const std::uint64_t before = prefix_table_uses();
	const auto check = [&](std::uint32_t word) {
		require(thumb_length(static_cast<std::uint16_t>(word >> 16)) == 4,
			"a test word of the 32-bit space is 16 bits long");
		expect_as_tree(word, ItState{}, complete);
		expect_as_tree(word, ItState{static_cast<std::uint8_t>(random())}, none);
		checked += 2;
	};
	const std::vector<bool> rows = wide_rows();
	std::size_t row_count = 0;
	for (std::size_t index = 0; index < kRowCount; ++index) {
		if (!rows[index])
			continue;
		++row_count;
		const std::uint32_t low = kRows[index].value;
		const std::uint32_t open = ~kRows[index].mask;
		check(low);
		check(low | open);
		for (std::uint32_t left = open; left != 0; left &= left - 1) {
			const std::uint32_t bit = left & -left;
			check(low | bit);
			check((low | open) & ~bit);
		}
		for (unsigned draw = 0; draw < 64; ++draw)
			check(low | (static_cast<std::uint32_t>(random()) & open));
	}
	require(row_count > 500, "the T32 tree answers with too few rows");
	std::size_t skipping = 0;
	for (std::size_t prefix = 0; prefix < kT32PrefixCount; ++prefix) {
		const std::uint32_t low =
			(kT32FirstPrefix + static_cast<std::uint32_t>(prefix)) << kT32PrefixShift;
		const std::uint32_t open = (1U << kT32PrefixShift) - 1;
		skipping += kT32Starts[prefix] != kTreeRoots[static_cast<std::size_t>(Isa::t32)];
		check(low);
		check(low | open);
		for (unsigned draw = 0; draw < 256; ++draw)
			check(low | (static_cast<std::uint32_t>(random()) & open));
	}
	require(skipping == kT32PrefixCount, "a 32-bit prefix starts its walk at the root");
	for (std::size_t index = 0; index < kFormCount; ++index)
		if (kForms[index].isa == Isa::t32 && kForms[index].witness != 0)
			check(kForms[index].witness);
	for (unsigned draw = 0; draw < (1U << 20); ++draw)
		check(0xE8000000U + static_cast<std::uint32_t>(random() % 0x18000000U));
	/* Equal answers would also come from walks that start at the root. */
	require(prefix_table_uses() - before == checked,
		"decode_thumb() does not start 32-bit words from the table");
}

/* The stored samples ------------------------------------------------------------ */

void test_samples(const std::string &directory)
{
	std::size_t count = 0;
	for (const Row &row : read_tsv(directory + "/samples.tsv")) {
		require(row.size() == 13, "a sample row has thirteen columns");
		const Isa isa = isa_named(row[0]);
		const std::uint32_t word = static_cast<std::uint32_t>(std::stoul(row[1], nullptr, 16));
		const Form form = form_named(row[3]);
		const bool violation = row[5] == "1";
		const bool llvm_accepts = row[6] != "-" && row[6] != "?";
		const Instruction result = decode(isa, word, complete);
		++count;
		if (classify(isa, word) != form || result.form != form)
			fail_word("form", isa, word, result);
		if (row[8] != status_name(result.status) || row[9] != reason_name(result.reason))
			fail_word("status", isa, word, result);
		if (row[10] != sysreg_name(result.sysreg) || std::stoi(row[11]) != result.cond)
			fail_word("sysreg or condition", isa, word, result);
		if (result.status == Status::ok) {
			char digest[17];
			std::snprintf(digest, sizeof digest, "%016llx",
				static_cast<unsigned long long>(operands_digest(result.operands)));
			if (row[12] != digest)
				fail_word("operands", isa, word, result);
			/* Whatever the decoder executes, LLVM decodes (a conditional BKPT
			 * is UNPREDICTABLE and refused). */
			if (!violation && !llvm_accepts)
				fail_word("LLVM rejects", isa, word, result);
		}
		if (violation && result.status != Status::undefined)
			fail_word("should-be bits", isa, word, result);
		if (violation)
			require(result.reason == (result.info().availability == Availability::undefined_at_el0
					? Reason::profile
					: Reason::unpredictable),
				"a should-be violation is UNPREDICTABLE unless the profile rejects the form");
		require(result.length == (isa == Isa::t16 ? 2U : 4U));
	}
	require(count > 5000, "the sample table is missing rows");
}

/* Every kind of UNPREDICTABLE encoding the decoder refuses has a pinned word
 * that it still refuses (undefined, unconditional) and the nearest word, one
 * field away, that still executes, in the IT state the row names. The corpus's
 * absent suite runs the refused rows on every engine. */
void test_unpredictable_pins(const std::string &directory)
{
	const char *const kinds[] = {
		"cps",
		"block-transfer",
		"store-exclusive-status",
		"writeback-overlap",
		"long-multiply",
		"register-pair",
		"duplicated-source",
		"it-instruction",
		"conditional-branch",
		"conditional-armv8",
		"field-bounds",
		"register-bank",
		"pc-operand",
		"it-last",
		"exception-return",
		"should-bits",
		"decode-hole",
		"measured-a72",
	};
	struct Seen
	{
		unsigned refused = 0;
		unsigned executing = 0;
	};
	std::map<std::string, Seen> seen;
	for (const char *kind : kinds)
		seen[kind];
	unsigned count = 0;
	for (const Row &row : read_tsv(directory + "/unpredictable_pins.tsv")) {
		require(row.size() == 8, "a pinned encoding has eight columns");
		require(seen.count(row[0]) == 1, "a pinned encoding names a kind the test lacks");
		const Isa isa = isa_named(row[1]);
		const std::uint32_t word = static_cast<std::uint32_t>(std::stoul(row[2], nullptr, 16));
		const ItState it{static_cast<std::uint8_t>(std::stoul(row[3], nullptr, 16))};
		const Instruction result = decode(isa, word, complete, it);
		++count;
		if (std::string(result.info().name) != row[4] || status_name(result.status) != row[5]
			|| reason_name(result.reason) != row[6]) {
			std::fprintf(stderr,
				"pinned %s (%s): %s word %s it %s wants %s %s %s, decoded %s %s %s\n",
				row[0].c_str(), row[7].c_str(), row[1].c_str(), row[2].c_str(), row[3].c_str(),
				row[4].c_str(), row[5].c_str(), row[6].c_str(), result.info().name,
				status_name(result.status), reason_name(result.reason));
			std::abort();
		}
		if (result.status == Status::undefined) {
			/* An undefined word faults whatever its condition or IT state. */
			require(result.cond == 14, "a refused pinned encoding is unconditional");
			++seen[row[0]].refused;
		} else {
			++seen[row[0]].executing;
		}
		require(result.length == (isa == Isa::t16 ? 2U : 4U));
	}
	for (const auto &[kind, found] : seen)
		require(found.refused != 0 && found.executing != 0,
			"a kind of UNPREDICTABLE encoding lacks a refused or an executing pin");
	require(count > 300, "the pinned encodings are missing rows");
}

/* The words a Cortex-A72 runs that the profile or the decode index leaves out
 * (decode.cpp, measured_neighbour): each decodes as the neighbouring word, with
 * its own word kept, and a neighbour that is refused refuses it for the same
 * reason. */
void expect_neighbour(Isa isa, std::uint32_t word, std::uint32_t neighbour, bool executes)
{
	const Instruction got = decode(isa, word, complete);
	Instruction want = decode(isa, neighbour, complete);
	want.word = word;
	if (!same(got, want) || (got.status != Status::undefined) != executes)
		fail_word("neighbour", isa, word, got);
}

void expect_refused(Isa isa, std::uint32_t word, Form form, Reason reason, ItState it = {})
{
	const Instruction got = decode(isa, word, complete, it);
	if (got.status != Status::undefined || got.reason != reason || got.form != form
		|| got.cond != 14)
		fail_word("refused", isa, word, got);
}

/* Every word that differs from `word` in exactly one bit outside `free` is
 * not one `special` picks out: the widenings of a mask or a pattern that a
 * Cortex-A72 measurement fixed bit by bit. */
template <typename Special>
void expect_no_widening(Isa isa, std::uint32_t word, std::uint32_t free, Special special)
{
	const unsigned first = isa == Isa::t16 ? 16 : 0;
	for (unsigned bit = first; bit < 32; ++bit) {
		if ((free >> bit & 1U) != 0)
			continue;
		const std::uint32_t flipped = word ^ 1U << bit;
		const Instruction got = decode(isa, flipped, complete);
		if (special(got))
			fail_word("one bit from a measured word", isa, flipped, got);
	}
}

void test_a72_executes()
{
	/* LDM and STM of user registers: the plain transfer for each of the four modes, each base
	 * and several lists (an STM that stores the PC runs too), and with W set the same one
	 * without writeback. */
	std::size_t user = 0;
	for (std::uint32_t mode = 0; mode < 4; ++mode)
		for (std::uint32_t load = 0; load < 2; ++load)
			for (const std::uint32_t base : {0U, 2U, 13U, 14U})
				for (const std::uint32_t list : {0x0001U, 0x0006U, 0x4001U, 0x2000U, 0x00ffU,
					     0x8002U, 0x8000U}) {
					const std::uint32_t word = 0xe8400000U | mode << 23 | load << 20
						| base << 16 | list;
					const bool exception_return = load != 0 && (list & 0x8000U) != 0;
					if (exception_return) {
						/* LDM (exception return) stays refused, W clear or set. */
						expect_refused(Isa::a32, word, Form::LDM_e_A1_AS, Reason::profile);
						expect_refused(Isa::a32, word | 1U << 21, Form::LDM_e_A1_AS,
							Reason::profile);
						continue;
					}
					expect_neighbour(Isa::a32, word, word & ~(1U << 22), true);
					expect_neighbour(Isa::a32, word | 1U << 21, word & ~(1U << 22), true);
					if (decode(Isa::a32, word | 1U << 21, complete).operands.wback)
						fail_word("user registers with W set write back", Isa::a32, word,
							decode(Isa::a32, word | 1U << 21, complete));
					++user;
				}
	require(user == 4 * 2 * 4 * 7 - 4 * 4 * 2, "the user-register block transfers were all checked");
	/* An empty list is a NOP whatever the mode, W, the base (the PC too) and the condition;
	 * the same list without the S bit stays UNPREDICTABLE. */
	std::size_t empty = 0;
	for (std::uint32_t mode = 0; mode < 4; ++mode)
		for (std::uint32_t load = 0; load < 2; ++load)
			for (std::uint32_t writeback = 0; writeback < 2; ++writeback)
				for (const std::uint32_t base : {0U, 3U, 13U, 14U, 15U})
					for (const std::uint32_t condition : {14U, 0U, 13U}) {
						const std::uint32_t word = condition << 28 | 0x08400000U | mode << 23
							| writeback << 21 | load << 20 | base << 16;
						const Instruction got = decode(Isa::a32, word, complete);
						if (got.status != Status::nop || got.reason != Reason::none
							|| got.form != (load != 0 ? Form::LDM_u_A1_AS : Form::STM_u_A1_AS)
							|| got.cond != condition || got.length != 4 || got.word != word)
							fail_word("an empty list of user registers", Isa::a32, word, got);
						const Instruction plain = decode(Isa::a32, word & ~(1U << 22), complete);
						if (plain.status != Status::undefined || plain.reason != Reason::unpredictable)
							fail_word("an empty list of plain registers", Isa::a32,
								word & ~(1U << 22), plain);
						++empty;
					}
	require(empty == 4 * 2 * 2 * 5 * 3, "the empty lists were all checked");
	/* The PC as the base with a list and a conditional-space word stay refused. */
	expect_refused(Isa::a32, 0xe8df0006, Form::LDM_A1, Reason::unpredictable);
	expect_refused(Isa::a32, 0xe8ff0006, Form::LDM_A1, Reason::unpredictable);
	require(decode(Isa::a32, 0xf8d00006, complete).status == Status::undefined,
		"an unconditional-space word is not a user-register transfer");
	require(decode(Isa::a32, 0xf8d00000, complete).status == Status::undefined,
		"an unconditional-space empty list is not a user-register transfer");

	/* A32 LDRD and STRD with P clear and W set, which no row owns: the post-indexed word. */
	for (const std::uint32_t word : {0xe0e020d0U, 0xe0e020f0U, 0xe0a020d0U, 0xe0a020f0U,
		     0x00e020d0U, 0xe0e5a0d4U, 0xe0e4c0f8U, 0xe0e3e0d0U})
		expect_neighbour(Isa::a32, word, word & ~(1U << 21), (word >> 12 & 1U) == 0
			&& (word >> 12 & 15U) < 14U && (word >> 16 & 15U) != (word >> 12 & 15U)
			&& (word >> 16 & 15U) != 15U);
	/* An odd register, the link register and a base that is a transfer register refuse as the
	 * post-indexed word does. */
	expect_refused(Isa::a32, 0xe0e030d0, Form::LDRD_i_A1_post, Reason::unpredictable);
	expect_refused(Isa::a32, 0xe0e0e0d0, Form::LDRD_i_A1_post, Reason::unpredictable);
	expect_refused(Isa::a32, 0xe0e220d0, Form::LDRD_i_A1_post, Reason::unpredictable);
	expect_refused(Isa::a32, 0xe0e030f0, Form::STRD_i_A1_post, Reason::unpredictable);
	require(decode(Isa::a32, 0xf0e020d0, complete).form == Form::Undefined,
		"the unconditional space has no LDRD");

	/* T32 STRD (immediate) with the PC as the base: the offset form at the word-aligned PC,
	 * with no writeback, whatever the P, U and W bits say. */
	for (const std::uint32_t word : {0xe9cf0102U, 0xe94f0102U, 0xe9ef0102U, 0xe96f0102U,
		     0xe8ef0102U, 0xe86f0102U, 0xe9cf2306U, 0xe9cf5400U, 0xe9cfc300U}) {
		const Instruction got = decode(Isa::t32, word, complete);
		const bool pre = (word >> 24 & 1U) != 0;
		if (got.status != Status::ok || got.form != (pre && (word >> 21 & 1U) == 0
				? Form::STRD_i_T1_off : pre ? Form::STRD_i_T1_pre : Form::STRD_i_T1_post)
			|| got.operands.n != 15 || got.operands.wback || !got.operands.index
			|| got.operands.t != static_cast<std::int32_t>(word >> 12 & 15U)
			|| got.operands.t2 != static_cast<std::int32_t>(word >> 8 & 15U)
			|| got.operands.add != ((word >> 23 & 1U) != 0)
			|| got.operands.imm32 != (pre ? static_cast<std::int64_t>(word & 0xffU) * 4 : 0)
			|| got.word != word || got.cond != 14)
			fail_word("STRD with the PC as its base", Isa::t32, word, got);
	}
	/* The PC as a transfer register, the exclusive store beside it and the load stay as they were. */
	expect_refused(Isa::t32, 0xe9cff102, Form::STRD_i_T1_off, Reason::unpredictable);
	expect_refused(Isa::t32, 0xe9cf0f02, Form::STRD_i_T1_off, Reason::unpredictable);
	expect_refused(Isa::t32, 0xe84f0102, Form::STREX_T1, Reason::unpredictable);
	require(decode(Isa::t32, 0xe95f0102, complete).form == Form::LDRD_l_T1,
		"LDRD with the PC as its base stays the literal form");

	/* SETEND LE is a NOP in A32 and in T16, in an IT block too; every other word is refused. */
	for (const std::uint32_t word : {0xf1010100U, 0xf1010200U, 0xf1010300U, 0xf1010800U,
		     0xf1018000U})
		expect_refused(Isa::a32, word, Form::SETEND_A1, Reason::profile);
	for (const std::uint32_t word : {0xb6580000U, 0xb6510000U, 0xb6520000U, 0xb6540000U})
		expect_refused(Isa::t16, word, Form::SETEND_T1, Reason::profile);
	for (const std::uint32_t mask : {8U, 0b1100U}) {
		const Instruction got = decode(Isa::t16, 0xb6500000, complete, ItState::from_it(0, mask));
		if (got.status != Status::nop || got.form != Form::SETEND_T1 || got.reason != Reason::none)
			fail_word("SETEND LE in an IT block", Isa::t16, 0xb6500000, got);
	}
	/* SETEND BE in an IT block that fails: the core enters big-endian whatever the condition. */
	expect_refused(Isa::t16, 0xb6580000, Form::SETEND_T1, Reason::profile, ItState::from_it(0, 8));
	/* No word one bit from SETEND LE (every should-be-zero bit and the condition included) is
	 * a SETEND that runs. */
	const auto setend_runs = [](const Instruction &got) {
		return (got.form == Form::SETEND_A1 || got.form == Form::SETEND_T1)
			&& got.status != Status::undefined;
	};
	expect_no_widening(Isa::a32, 0xf1010000, 0, setend_runs);
	expect_no_widening(Isa::t16, 0xb6500000, 0, setend_runs);

	/* PMUSERENR read into the PC changes nothing, where the Jazelle ID register clears the
	 * flags: a NOP for the first, the zero read for the second. */
	for (const Isa isa : {Isa::a32, Isa::t32}) {
		const Instruction quiet = decode(isa, 0xee19ff1e, complete);
		if (quiet.status != Status::nop || quiet.reason != Reason::none
			|| quiet.sysreg != SysReg::none || quiet.form != (isa == Isa::a32 ? Form::MRC_A1 : Form::MRC_T1))
			fail_word("PMUSERENR into the PC", isa, 0xee19ff1e, quiet);
		const Instruction flags = decode(isa, 0xeef0fe10, complete);
		if (flags.status != Status::ok || flags.sysreg != SysReg::read_zero || flags.operands.t != 15)
			fail_word("JIDR into the PC", isa, 0xeef0fe10, flags);
		/* TPIDRURO, TPIDRURW and CNTFRQ into the PC change nothing either; into another register
		 * they read the register. */
		for (const std::uint32_t word : {0xee1dff70U, 0xee1dff50U, 0xee1eff10U}) {
			const Instruction ignored = decode(isa, word, complete);
			if (ignored.status != Status::nop || ignored.reason != Reason::none
				|| ignored.sysreg != SysReg::none
				|| ignored.form != (isa == Isa::a32 ? Form::MRC_A1 : Form::MRC_T1))
				fail_word("a read into the PC", isa, word, ignored);
			const Instruction read = decode(isa, (word & ~0xf000U) | 0xe000U, complete);
			if (read.status != Status::ok || read.sysreg == SysReg::none || read.operands.t != 14)
				fail_word("a read into the link register", isa, word, read);
		}
		/* No word one bit away reads zero or runs as a NOP the same way (the condition and the
		 * destination register of an A32 word are free). */
		const std::uint32_t free = isa == Isa::a32 ? 0xe000f000U : 0xf000U;
		const auto reads_zero = [](const Instruction &got) {
			return got.status == Status::ok && got.sysreg == SysReg::read_zero;
		};
		expect_no_widening(isa, 0xee191f1e, free, reads_zero);
		expect_no_widening(isa, 0xeef01e10, free, reads_zero);
		const auto ignored_read = [](const Instruction &got) {
			const std::uint32_t body = got.word & 0x0fffffffU;
			return got.status == Status::nop && (got.form == Form::MRC_A1 || got.form == Form::MRC_T1)
				&& body != 0x0e19ff1eU && body != 0x0e1dff70U && body != 0x0e1dff50U
				&& body != 0x0e1eff10U;
		};
		for (const std::uint32_t word : {0xee19ff1eU, 0xee1dff70U, 0xee1dff50U, 0xee1eff10U})
			expect_no_widening(isa, word, isa == Isa::a32 ? 0xe0000000U : 0U, ignored_read);
	}

	/* An MSR whose x field is set writes PSTATE.E from bit 9 of its value: an immediate with
	 * that bit clear executes and one with it set stays refused; a register form executes
	 * (the engines raise the undefined instruction for a set bit when it runs). */
	for (const std::uint32_t word : {0xe322f4ffU, 0xe326f4ffU, 0xe32af001U, 0xe32ef1ffU,
		     0xe322f000U, 0xe322f180U}) {
		const Instruction got = decode(Isa::a32, word, complete);
		if (got.status != Status::ok || got.form != Form::MSR_i_A1_AS
			|| (got.operands.imm32 >> 9 & 1) != 0)
			fail_word("MSR with the x field and a clear E bit", Isa::a32, word, got);
	}
	for (const std::uint32_t word : {0xe322fc02U, 0xe322ff80U, 0xe326fc03U, 0xe32efcffU})
		expect_refused(Isa::a32, word, Form::MSR_i_A1_AS, Reason::profile);
	for (const std::uint32_t word : {0xe122f002U, 0xe126f002U, 0xe12ef003U, 0xe12ff000U,
		     0x0122f002U}) {
		const Instruction got = decode(Isa::a32, word, complete);
		if (got.status != Status::ok || got.form != Form::MSR_r_A1_AS)
			fail_word("MSR with the x field from a register", Isa::a32, word, got);
	}
	for (const std::uint32_t word : {0xf3828200U, 0xf3808f00U, 0xf3828300U}) {
		const Instruction got = decode(Isa::t32, word, complete);
		if (got.status != Status::ok || got.form != Form::MSR_r_T1_AS)
			fail_word("MSR t32 with the x field from a register", Isa::t32, word, got);
	}
	/* The SPSR, the banked registers and the program counter as the source stay refused. */
	expect_refused(Isa::a32, 0xe162f002, Form::MSR_r_A1_AS, Reason::profile);
	expect_refused(Isa::a32, 0xe122f00f, Form::MSR_r_A1_AS, Reason::unpredictable);
	expect_refused(Isa::t32, 0xf3928200, Form::MSR_r_T1_AS, Reason::profile);
	require(decode(Isa::t32, 0xf3808800, complete).status == Status::ok,
		"MSR APSR_nzcvq of a register stays");

	/* PMUSERENR and the Jazelle ID register read zero; their writes, the neighbouring
	 * registers and the other coprocessor 14 words stay refused. */
	for (const std::uint32_t word : {0xee091f1eU, 0xee191f3eU, 0xee191f1fU, 0xee1a1f1eU,
		     0xee391f1eU, 0xeef01e30U, 0xeef01e11U, 0xeed01e10U, 0xeef11e10U, 0xee001e10U})
		if (decode(Isa::a32, word, complete).status != Status::undefined)
			fail_word("a coprocessor word beside the zero registers", Isa::a32, word,
				decode(Isa::a32, word, complete));
}

void test_t16_space(const std::string &directory)
{
	std::uint32_t next = 0;
	for (const Row &row : read_tsv(directory + "/t16_reference.tsv")) {
		require(row.size() == 7, "a T16 run has seven columns");
		const std::uint32_t first = static_cast<std::uint32_t>(std::stoul(row[0], nullptr, 16));
		const std::uint32_t last = static_cast<std::uint32_t>(std::stoul(row[1], nullptr, 16));
		require(first == next && last >= first, "the T16 runs are not contiguous");
		next = last + 1;
		const Form form = form_named(row[2]);
		for (std::uint32_t halfword = first; halfword <= last; ++halfword) {
			const std::uint32_t word = halfword << 16;
			const Instruction result = decode_thumb(word, ItState{}, complete);
			if (result.form != form || row[5] != status_name(result.status)
				|| row[6] != reason_name(result.reason))
				fail_word("T16", Isa::t16, word, result);
			if (result.status == Status::ok && row[3] == "-")
				fail_word("T16 LLVM rejects", Isa::t16, word, result);
			require(result.length == 2);
		}
	}
	require(next == 0xE800, "the T16 runs do not cover the halfword space");
	/* A halfword at or above 0xE800 starts a 32-bit instruction. */
	require(decode_thumb(0xE8000000, ItState{}, complete).length == 4);
}

} // namespace

int main(int argc, char **argv)
{
	require(argc == 2, "usage: arm64_aarch32_decoder_tests <data directory>");
	test_table();
	test_it_state();
	test_support_helpers();
	test_forms();
	test_features();
	test_coprocessor_registers();
	test_operands();
	test_thumb_it();
	test_measured_encodings();
	test_a72_executes();
	test_samples(argv[1]);
	test_unpredictable_pins(argv[1]);
	test_t16_space(argv[1]);
	test_t16_table_against_tree();
	test_t32_starts_against_tree();
	std::puts("aarch32 decoder: ok");
	return 0;
}
