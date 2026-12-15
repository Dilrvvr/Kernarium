// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * The plan that a scan leaves for the lowering of its unit
 * (v2_plan.hpp): each word of a unit is decoded once, by the scan, and
 * the lowering reads the decodes, the back-edges and the test for the
 * guest's vectors from the plan. A unit lowered from the plan of its scan
 * must be, word for word, the unit that the same words lower to when no
 * scan has planned them (lower_unit decodes them itself): its words, its
 * fixups, its stub records, its store mask and its flags. The rows state
 * it over a deterministic stream of windows of guest words that reaches
 * each kind of word the compiler lowers, in every unit mode, with and
 * without the top-byte tag, with the guest in each streaming mode, for
 * builders that run out of room and so retry from a prefix. One plan
 * serves the whole stream, so a plan that keeps what an earlier unit left
 * is caught too. The lowering uses the decodes of the scan and not a decode
 * of its own. A plan is refused for a unit it was not made for.
 */
#include "jit_test_support.hpp"
#include "cpu/arm64/detail/memory_copy_set.hpp"
#include "cpu/arm64/jit/v2/v2_compiler.hpp"
#include "cpu/host_capabilities.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <span>
#include <vector>

using namespace uml::emulator::tests;

namespace {

namespace arm64 = uml::cpu::arm64;
namespace v2 = uml::cpu::arm64::jit::v2;
using uml::cpu::ArmFeature;
using Kind = v2::plan::Kind;

/* xorshift64*: the same stream on every host. */
class Random final {
public:
	[[nodiscard]] std::uint32_t next() noexcept
	{
		state_ ^= state_ >> 12;
		state_ ^= state_ << 25;
		state_ ^= state_ >> 27;
		return static_cast<std::uint32_t>((state_ * 0x2545'f491'4f6c'dd1dULL) >> 32);
	}
	[[nodiscard]] std::uint32_t below(std::uint32_t bound) noexcept
	{
		return next() % bound;
	}

private:
	std::uint64_t state_{0x9e37'79b9'7f4a'7c15ULL};
};

/* A class of words: `fixed` are the bits a word of the class has the value
 * of, and the others are the stream's. */
struct Pattern final {
	std::uint32_t value;
	std::uint32_t fixed;
};

constexpr std::array patterns{
	Pattern{0x1100'0000U, 0x1f00'0000U}, // add, sub: immediate
	Pattern{0x0b00'0000U, 0x1f20'0000U}, // add, sub: shifted register
	Pattern{0x0b20'0000U, 0x1f20'0000U}, // add, sub: extended register
	Pattern{0x0a00'0000U, 0x1f00'0000U}, // logical: shifted register
	Pattern{0x1200'0000U, 0x1f80'0000U}, // logical: immediate
	Pattern{0x1280'0000U, 0x1f80'0000U}, // move wide
	Pattern{0x1300'0000U, 0x1f80'0000U}, // bitfield
	Pattern{0x1380'0000U, 0x1f80'0000U}, // extract
	Pattern{0x1a00'0000U, 0x1f00'0000U}, // carry, conditional compare and select
	Pattern{0x1b00'0000U, 0x1f00'0000U}, // multiply
	Pattern{0x1ac0'0000U, 0x1fe0'0000U}, // divide, shift
	Pattern{0x5ac0'0000U, 0x5fe0'0000U}, // one source
	Pattern{0x1000'0000U, 0x1f00'0000U}, // adr, adrp
	Pattern{0x3900'0000U, 0x3b00'0000U}, // load, store: unsigned offset
	Pattern{0x3800'0000U, 0x3b20'0000U}, // load, store: unscaled, pre, post
	Pattern{0x3820'0800U, 0x3b20'0c00U}, // load, store: register offset
	Pattern{0x2800'0000U, 0x3b00'0000U}, // load, store pair
	Pattern{0x3800'0000U, 0x3b00'0000U}, // load, store: every class of the group
	Pattern{0x1800'0000U, 0x3b00'0000U}, // load literal
	Pattern{0x0800'0000U, 0x3f00'0000U}, // exclusive and ordered
	Pattern{0x3820'0000U, 0x3f20'0c00U}, // atomic memory
	Pattern{0x0c00'0000U, 0xbe00'0000U}, // SIMD load, store structure
	Pattern{0x1e20'0000U, 0x1f20'0000U}, // scalar floating point
	Pattern{0x0e20'8400U, 0x9f20'8400U}, // SIMD three same
	Pattern{0x0e00'0000U, 0x9f00'0000U}, // SIMD
	Pattern{0x0f00'0000U, 0x9f00'0000U}, // SIMD by element
	Pattern{0x0400'0000U, 0x1e00'0000U}, // streaming-mode vectors
	Pattern{0xc000'0000U, 0xde00'0000U}, // SME
	Pattern{0xe100'0000U, 0xff00'0000U}, // SME array loads
	Pattern{0x1400'0000U, 0x7c00'0000U}, // b, bl
	Pattern{0x3400'0000U, 0x7e00'0000U}, // cbz, cbnz
	Pattern{0x3600'0000U, 0x7e00'0000U}, // tbz, tbnz
	Pattern{0x5400'0000U, 0xff00'0010U}, // b.cond
	Pattern{0xd600'0000U, 0xfe00'0000U}, // br, blr, ret
	Pattern{0xd400'0000U, 0xff00'0000U}, // svc, brk
	Pattern{0xd500'0000U, 0xfff0'0000U}, // system
	Pattern{0xd510'0000U, 0xffd0'0000U}, // msr, mrs
	Pattern{0x0000'0000U, 0xfe00'0000U}, // reserved
};

/* How many of the first patterns are of words a unit goes on over; the rest
 * end it, or are not the compiler's. */
constexpr std::size_t continuing = 29;

/* Words that name an instruction exactly: hints, barriers, the system
 * registers the compiler reads and writes itself, and the words that end a
 * unit. */
constexpr std::array exact{
	0xd503'201fU, 0xd503'203fU, 0xd503'205fU, 0xd503'207fU, 0xd503'209fU, 0xd503'20dfU,
	0xd503'233fU, 0xd503'23bfU, 0xd503'245fU, 0xd503'3bbfU, 0xd503'3f9fU, 0xd503'3fdfU,
	0xd503'3f5fU, 0xd53b'4200U, 0xd51b'4200U, 0xd53b'd040U, 0xd51b'd040U, 0xd53b'4400U,
	0xd51b'4400U, 0xd53b'4420U, 0xd51b'4420U, 0xd53b'e000U, 0xd53b'e040U, 0xd503'477fU,
	0xd503'467fU, 0xd503'437fU, 0xd503'427fU, 0xd503'457fU, 0xd503'447fU, 0xd503'403fU,
	0xd503'401fU, 0xd400'0001U, 0xd420'0000U, 0xd65f'03c0U, 0xd61f'0020U, 0xd63f'0020U,
	0x1400'0004U, 0x9400'0010U, 0x04bf'5820U, 0xd500'401fU, 0xd503'3f1fU, 0xd503'3f7fU,
	/* Pointer authentication, and the words of the SME families: a scalar
	 * spill of a vector and of a predicate, a MOVPRFX, and LDR, STR and ZERO
	 * of ZA and ZT0. */
	0x9ac2'3020U, 0xdac1'43e0U, 0xdac1'47e0U, 0xd503'20ffU, 0x8580'4000U, 0xe580'4000U,
	0x8580'0000U, 0xe580'0000U, 0x0420'bc20U, 0xe100'0000U, 0xe120'0000U, 0xe11f'8000U,
	0xe13f'8000U, 0xc008'00ffU, 0xc048'0001U,
};

/* A register field of `word`, replaced now and then: the registers that live
 * in the frame, the stack pointer and the zero register among them. */
[[nodiscard]] std::uint32_t mutate(Random &random, std::uint32_t word)
{
	for (const unsigned shift : {0U, 5U, 10U, 16U})
		if (random.below(3) == 0U)
			word = (word & ~(31U << shift)) | (random.below(32) << shift);
	return word;
}

/* A conditional branch of one of its three forms, `distance` words from
 * itself. */
[[nodiscard]] std::uint32_t conditional(Random &random, std::int32_t distance)
{
	const auto offset19 = (static_cast<std::uint32_t>(distance) & 0x7ffffU) << 5U;
	const auto offset14 = (static_cast<std::uint32_t>(distance) & 0x3fffU) << 5U;
	switch (random.below(3)) {
	case 0:
		return 0x5400'0000U | offset19 | random.below(16);
	case 1:
		return 0x3400'0000U | offset19 | random.below(32) | (random.below(2) << 24U) |
		       (random.below(2) << 31U);
	default:
		return 0x3600'0000U | offset14 | random.below(32) | (random.below(2) << 24U) |
		       (random.below(32) << 19U);
	}
}

/* The words of one window: classes of words, accesses through one base,
 * branches back into the window, exclusive runs, FEAT_MOPS sequences and
 * noise. A dense window holds mostly words a unit goes on over. */
[[nodiscard]] std::vector<std::uint32_t> window(Random &random)
{
	std::vector<std::uint32_t> words;
	const auto wanted = 1U + random.below(70);
	const bool dense = random.below(2) != 0U;
	while (words.size() < wanted) {
		const auto choice = random.below(100);
		if (choice < (dense ? 60U : 24U)) {
			const auto &pattern = patterns[random.below(continuing)];
			words.push_back((random.next() & ~pattern.fixed) | pattern.value);
		} else if (choice < (dense ? 64U : 38U)) {
			const auto &pattern = patterns[random.below(patterns.size())];
			words.push_back((random.next() & ~pattern.fixed) | pattern.value);
		} else if (choice < (dense ? 70U : 50U)) {
			words.push_back(mutate(random, exact[random.below(exact.size())]));
		} else if (choice < 72U) {
			words.push_back(random.next());
		} else if (choice < 84U) {
			/* Accesses through one base at offsets that follow each other. */
			const auto base = random.below(32);
			const auto op = std::array{0xf940'0000U, 0xf900'0000U, 0xb940'0000U,
						   0xb900'0000U, 0x3dc0'0000U, 0x3d80'0000U,
						   0xa940'0000U, 0xa900'0000U}[random.below(8)];
			const auto members = 2U + random.below(7);
			const auto first = random.below(16);
			for (unsigned member = 0; member < members; ++member)
				words.push_back(op | ((first + member) << 10U) | (base << 5U) |
						random.below(32));
		} else if (choice < 92U) {
			/* A conditional branch, mostly back to a word of the window. */
			const auto here = static_cast<std::uint32_t>(words.size());
			const bool back = random.below(4) != 0U && here != 0U;
			const auto distance = back ? -static_cast<std::int32_t>(1U + random.below(here))
						   : static_cast<std::int32_t>(1U + random.below(8));
			words.push_back(conditional(random, distance));
		} else if (choice < 96U) {
			/* An exclusive run, or a load-exclusive without one. */
			const auto base = random.below(31);
			const auto data = random.below(31);
			const auto status = random.below(31);
			words.push_back(0xc85f'7c00U | (base << 5U) | data);
			if (random.below(4) != 0U) {
				words.push_back(0x9100'0400U | (data << 5U) | data);
				words.push_back(0xc800'7c00U | (status << 16U) | (base << 5U) | data);
			}
		} else if (choice < 99U) {
			/* A FEAT_MOPS sequence, or its prologue alone. */
			for (;;) {
				const auto prologue = (random.next() & ~0x00c0'0000U & ~0x0000'f000U) |
						      0x1900'0400U;
				const auto mops = arm64::detail::decode_mops(prologue);
				if (!mops.recognized || !mops.valid || mops.stage != 0U)
					continue;
				words.push_back(prologue);
				if (random.below(4) != 0U) {
					words.push_back(arm64::detail::mops_stage_word(
						prologue, mops.family, 1U));
					words.push_back(arm64::detail::mops_stage_word(
						prologue, mops.family, 2U));
				}
				break;
			}
		} else {
			words.push_back(0x9100'0400U);
		}
	}
	words.resize(wanted);
	return words;
}

/* Everything that a lowered unit holds. */
struct Snapshot final {
	bool ok{};
	bool exhausted{};
	std::size_t length{};
	std::vector<std::uint32_t> words;
	std::vector<v2::Fixup> fixups;
	std::vector<v2::SiteRecord> sites;
	std::uint64_t store_mask{};
	bool uses_vectors{};
	bool uses_fp_environment{};
	bool restores_entry_state{};
	bool superblock{};
};

[[nodiscard]] Snapshot capture(v2::UnitBuilder &unit, std::size_t length)
{
	Snapshot snapshot;
	snapshot.ok = unit.ok();
	snapshot.exhausted = unit.exhausted();
	snapshot.length = length;
	const auto words = unit.words();
	snapshot.words.assign(words.begin(), words.end());
	const auto fixups = unit.fixups().fixups();
	snapshot.fixups.assign(fixups.begin(), fixups.end());
	const auto sites = unit.sites();
	snapshot.sites.assign(sites.begin(), sites.end());
	snapshot.store_mask = unit.store_mask();
	snapshot.uses_vectors = unit.uses_vectors();
	snapshot.uses_fp_environment = unit.uses_fp_environment();
	snapshot.restores_entry_state = unit.restores_entry_state();
	snapshot.superblock = unit.superblock();
	return snapshot;
}

[[nodiscard]] bool same(const v2::SiteRecord &a, const v2::SiteRecord &b)
{
	return a.stub_word == b.stub_word && a.resume_word == b.resume_word &&
	       a.instruction == b.instruction && a.index == b.index && a.helper == b.helper &&
	       a.write == b.write && a.sp_base == b.sp_base && a.span == b.span &&
	       a.align == b.align && a.terminal_only == b.terminal_only && a.run == b.run;
}

[[nodiscard]] bool same(const v2::Fixup &a, const v2::Fixup &b)
{
	return a.word == b.word && a.kind == b.kind && a.external == b.external &&
	       a.target == b.target;
}

[[nodiscard]] bool same(const Snapshot &a, const Snapshot &b)
{
	return a.ok == b.ok && a.exhausted == b.exhausted && a.length == b.length &&
	       a.words == b.words && a.store_mask == b.store_mask &&
	       a.uses_vectors == b.uses_vectors &&
	       a.uses_fp_environment == b.uses_fp_environment &&
	       a.restores_entry_state == b.restores_entry_state &&
	       a.superblock == b.superblock &&
	       std::equal(a.fixups.begin(), a.fixups.end(), b.fixups.begin(), b.fixups.end(),
			  [](const auto &x, const auto &y) { return same(x, y); }) &&
	       std::equal(a.sites.begin(), a.sites.end(), b.sites.begin(), b.sites.end(),
			  [](const auto &x, const auto &y) { return same(x, y); });
}

struct Configuration final {
	v2::UnitMode mode;
	bool tbi;
	std::uint8_t sme_mode;
	/* A builder with room for this many words, 0 for the whole builder. */
	std::size_t room;
};

/* What the stream reached. */
std::array<std::size_t, static_cast<std::size_t>(Kind::unlowered) + 1> kinds_seen{};
std::size_t units_compared = 0;
std::size_t retries_compared = 0;
std::size_t exclusive_runs = 0;
std::size_t back_edges = 0;
std::size_t needing_vectors = 0;

void note(const v2::UnitPlan &plan)
{
	if (plan.exclusive()) {
		++exclusive_runs;
		return;
	}
	for (std::size_t index = 0; index < plan.count(); ++index) {
		++kinds_seen[static_cast<std::size_t>(plan.decoded(index).kind)];
		if (plan.back_edge(index) != v2::UnitPlan::no_back_edge)
			++back_edges;
	}
	if (plan.may_need_fp())
		++needing_vectors;
}

/* One unit as an executor compiles it: the scan leaves the plan, which the
 * lowering reads, and a unit that did not fit is scanned again over the first
 * half of its words and lowered again from that plan. */
[[nodiscard]] std::vector<Snapshot> with_plan(v2::UnitBuilder &unit, v2::UnitPlan &plan,
					      std::span<const std::uint32_t> fetched,
					      const Configuration &configuration,
					      std::uint64_t pc)
{
	const bool tracked = configuration.mode == v2::UnitMode::tracked;
	std::vector<Snapshot> attempts;
	auto length = v2::scan_unit(fetched, tracked, configuration.sme_mode, plan).length;
	if (length == 0)
		return attempts;
	note(plan);
	unit.reset(pc, length, configuration.tbi, configuration.mode);
	v2::lower_unit(unit, fetched.first(length), plan);
	attempts.push_back(capture(unit, length));
	while (!unit.ok() && unit.exhausted() && length > 1U) {
		length = v2::scan_unit(fetched.first(length / 2U), tracked, configuration.sme_mode,
				       plan)
				 .length;
		unit.reset(pc, length, configuration.tbi, configuration.mode);
		v2::lower_unit(unit, fetched.first(length), plan);
		attempts.push_back(capture(unit, length));
	}
	return attempts;
}

/* The same words with no plan of the scan: the length of the unit alone, and
 * the lowering that decodes the words itself. */
[[nodiscard]] std::vector<Snapshot> on_their_own(v2::UnitBuilder &unit,
						 std::span<const std::uint32_t> fetched,
						 const Configuration &configuration,
						 std::uint64_t pc)
{
	const bool tracked = configuration.mode == v2::UnitMode::tracked;
	std::vector<Snapshot> attempts;
	auto length = v2::unit_length(fetched, tracked, configuration.sme_mode);
	if (length == 0)
		return attempts;
	unit.reset(pc, length, configuration.tbi, configuration.mode);
	v2::lower_unit(unit, fetched.first(length), configuration.sme_mode);
	attempts.push_back(capture(unit, length));
	while (!unit.ok() && unit.exhausted() && length > 1U) {
		length = v2::unit_length(fetched.first(length / 2U), tracked,
					 configuration.sme_mode);
		unit.reset(pc, length, configuration.tbi, configuration.mode);
		v2::lower_unit(unit, fetched.first(length), configuration.sme_mode);
		attempts.push_back(capture(unit, length));
	}
	return attempts;
}

/* A host with the extensions the compiler lowers natively, and one with the
 * SME2 profile at a streaming vector length of 64 bytes and no native CSSC. */
[[nodiscard]] uml::cpu::HostCapabilities rich_host(bool sme)
{
	auto host = uml::cpu::baseline_host_capabilities();
	host.supported.set();
	host.fp16 = host.cssc = host.aes = host.pmull = host.sha1 = host.sha2 = true;
	host.crc32 = host.sha3 = host.sha512 = host.jscvt_subnormal_flags_correct = true;
	for (const auto feature : {ArmFeature::sme, ArmFeature::sme2, ArmFeature::sme_f64f64,
				   ArmFeature::sme_i16i64})
		host.supported.set(static_cast<std::size_t>(feature), sme);
	if (sme) {
		host.supported.reset(static_cast<std::size_t>(ArmFeature::cssc));
		host.cssc = false;
	}
	host.sme_svl_bytes = sme ? 64 : 0;
	return host;
}

/* The plan and the unit built from it, against the words on their own. */
void compare(v2::UnitBuilder &planned, v2::UnitBuilder &alone, v2::UnitPlan &plan,
	     std::span<const std::uint32_t> fetched, const Configuration &configuration,
	     std::uint64_t pc)
{
	for (auto *unit : {&planned, &alone}) {
		if (configuration.room == 0)
			unit->limit(v2::UnitBuilder::capacity_words, v2::UnitBuilder::maximum_sites);
		else
			unit->limit(configuration.room, 4);
	}
	const auto expected = on_their_own(alone, fetched, configuration, pc);
	const auto actual = with_plan(planned, plan, fetched, configuration, pc);
	require(actual.size() == expected.size(), "a plan changes how often a unit is retried");
	for (std::size_t attempt = 0; attempt < actual.size(); ++attempt)
		require(same(actual[attempt], expected[attempt]),
			"a unit lowered from its plan is not the unit of its words on their own");
	units_compared += actual.size();
	retries_compared += actual.empty() ? 0U : actual.size() - 1U;
}

void a_unit_lowered_from_its_plan_is_the_unit_of_its_words_on_their_own()
{
	Random random;
	static v2::UnitBuilder planned;
	static v2::UnitBuilder alone;
	/* One plan for the stream, dirty from the unit before. */
	static v2::UnitPlan plan;
	const auto poor = uml::cpu::baseline_host_capabilities();
	const auto rich = rich_host(false);
	const auto streaming = rich_host(true);
	constexpr unsigned windows = 4000;
	for (unsigned index = 0; index < windows; ++index) {
		const auto words = window(random);
		const std::uint64_t pc = 0x40'0000U + 4U * index;
		const std::size_t room = random.below(3) == 0U ? 60U + random.below(200U) : 0U;
		for (const auto mode :
		     {v2::UnitMode::linked, v2::UnitMode::unlinked, v2::UnitMode::tracked}) {
			const bool tbi = random.below(2) != 0U;
			{
				const uml::cpu::HostCapabilitiesScope scope{poor};
				compare(planned, alone, plan, words, {mode, tbi, 0, room}, pc);
			}
			{
				const uml::cpu::HostCapabilitiesScope scope{rich};
				compare(planned, alone, plan, words, {mode, !tbi, 0, room}, pc);
			}
			const uml::cpu::HostCapabilitiesScope scope{streaming};
			for (std::uint8_t sme = 0; sme < 4; ++sme)
				compare(planned, alone, plan, words, {mode, tbi, sme, room}, pc);
		}
	}
	std::printf("compared %zu units: %zu retried from a prefix, %zu exclusive runs, "
		    "%zu back-edges, %zu units that may need the vectors\n",
		    units_compared, retries_compared, exclusive_runs, back_edges, needing_vectors);
	require(retries_compared != 0U, "the stream makes builders that run out of room");
	require(exclusive_runs != 0U, "the stream holds exclusive runs");
	require(back_edges != 0U, "the stream holds branches back into a unit");
	require(needing_vectors != 0U, "the stream holds units that may need the vectors");
}

void the_stream_reaches_every_kind_of_word_the_plan_holds()
{
	constexpr std::array names{
		"data_processing",   "pc_relative",       "branch",           "branch_link",
		"branch_conditional", "compare_branch",   "test_branch",      "branch_register",
		"branch_register_link", "memory",         "sm0_spill",        "sme_terminal",
		"streaming_data",    "streaming_movprfx", "streaming_memory", "streaming_fp_memory",
		"illegal",           "fp_data",           "cssc",             "pacga",
		"xpac",              "system",            "system_end",       "hint",
		"mops_end",          "exclusive",         "unlowered",
	};
	static_assert(names.size() == static_cast<std::size_t>(Kind::unlowered) + 1);
	for (std::size_t kind = 0; kind < kinds_seen.size(); ++kind)
		std::printf("  %-22s %zu\n", names[kind], kinds_seen[kind]);
	for (std::size_t kind = 0; kind < kinds_seen.size(); ++kind)
		require(kinds_seen[kind] != 0U, "a kind of word is never planned by the stream");
}

/* The lowering reads the decodes of the scan and does not decode the words
 * again. CTZ is the host's own word where the host has FEAT_CSSC and a
 * sequence of the compiler's own where it has not, so a unit scanned under
 * one host and lowered under the other shows which of the two decodes the
 * lowering used. */
void a_unit_is_lowered_from_the_decodes_of_its_scan()
{
	const std::array<std::uint32_t, 1> words{0x5ac0'1800U}; // ctz w0, w0
	static v2::UnitBuilder unit;
	static v2::UnitPlan plan;
	const auto poor = uml::cpu::baseline_host_capabilities();
	const auto rich = rich_host(false);
	const auto lowered = [&](const v2::UnitPlan *scanned) {
		unit.limit(v2::UnitBuilder::capacity_words, v2::UnitBuilder::maximum_sites);
		unit.reset(0x40'0000U, 1, false, v2::UnitMode::linked);
		if (scanned != nullptr)
			v2::lower_unit(unit, words, *scanned);
		else
			v2::lower_unit(unit, words, std::uint8_t{0});
		require(unit.ok(), "a CTZ is not lowered");
		return capture(unit, 1);
	};
	const auto scan = [&](const uml::cpu::HostCapabilities &host) {
		const uml::cpu::HostCapabilitiesScope scope{host};
		require(v2::scan_unit(words, false, 0, plan).length == 1 && plan.count() == 1,
			"a CTZ is not scanned");
		require(plan.decoded(0).kind == (host.cssc ? Kind::data_processing : Kind::cssc),
			"the host does not decide how a CTZ is decoded");
	};
	const auto alone = [&](const uml::cpu::HostCapabilities &host) {
		const uml::cpu::HostCapabilitiesScope scope{host};
		return lowered(nullptr);
	};
	const auto native = alone(rich);
	const auto emulated = alone(poor);
	require(!same(native, emulated), "the two hosts lower a CTZ alike");
	/* Scanned where the host has CSSC and lowered where it has not. */
	scan(rich);
	{
		const uml::cpu::HostCapabilitiesScope scope{poor};
		require(same(lowered(&plan), native),
			"the lowering does not use the decode of the scan: a CTZ scanned as the "
			"host's own word is lowered as the sequence");
	}
	/* And the other way. */
	scan(poor);
	{
		const uml::cpu::HostCapabilitiesScope scope{rich};
		require(same(lowered(&plan), emulated),
			"the lowering does not use the decode of the scan: a CTZ scanned as the "
			"sequence is lowered as the host's own word");
	}
}

void a_plan_is_refused_for_a_unit_it_was_not_made_for()
{
	const std::array<std::uint32_t, 4> words{0x9100'0400U, 0x9100'0400U, 0x9100'0400U,
						 0xd65f'03c0U};
	v2::UnitPlan plan;
	require(v2::scan_unit(words, false, 0, plan).length == 4 && plan.count() == 4);
	static v2::UnitBuilder unit;
	unit.limit(v2::UnitBuilder::capacity_words, v2::UnitBuilder::maximum_sites);
	/* The unit it was made for. */
	unit.reset(0x40'0000U, 4, false, v2::UnitMode::linked);
	v2::lower_unit(unit, words, plan);
	require(unit.ok());
	/* A shorter unit of the same words. */
	unit.reset(0x40'0000U, 3, false, v2::UnitMode::linked);
	v2::lower_unit(unit, std::span{words}.first(3), plan);
	require(!unit.ok() && !unit.exhausted());
	/* A unit of another tracking. */
	unit.reset(0x40'0000U, 4, false, v2::UnitMode::tracked);
	v2::lower_unit(unit, words, plan);
	require(!unit.ok() && !unit.exhausted());
	/* Words that are not the length of the unit. */
	unit.reset(0x40'0000U, 4, false, v2::UnitMode::linked);
	v2::lower_unit(unit, std::span{words}.first(3), plan);
	require(!unit.ok() && !unit.exhausted());
}

} // namespace

int main()
{
	a_unit_lowered_from_its_plan_is_the_unit_of_its_words_on_their_own();
	the_stream_reaches_every_kind_of_word_the_plan_holds();
	a_unit_is_lowered_from_the_decodes_of_its_scan();
	a_plan_is_refused_for_a_unit_it_was_not_made_for();
	return 0;
}
