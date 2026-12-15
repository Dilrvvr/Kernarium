// SPDX-License-Identifier: GPL-2.0-or-later
/* How long the JIT's software reservation may stay open
 * (cpu/arm64/jit/jit_reservation_life.hpp):
 *
 * - the counting rule at its edges, on the rule itself: the dispatch that
 *   opens a reservation does not age it, exactly the bound does not clear it
 *   and one past does, a store-exclusive after a clearing marks the site and
 *   nothing else does;
 * - the executor on real guest code in A64, A32 and T32: an abandoned
 *   reservation ends within the bound and takes the vCPU's registration with
 *   it, and every sequence the bound does not cut (a short one, the recursive
 *   lock's side exit into a second store-exclusive, a short call between the
 *   load and the store) completes untouched;
 * - progress: a sequence longer than the bound, or with a long call in it,
 *   fails once and then completes, and a reservation that is only ever
 *   abandoned is cut every time, a tick after its cut included;
 * - a guest exit, a quantum boundary and a signal inside the window never
 *   carry an age or a clearing into the next entry, and a long pair whose
 *   slices end inside it (before the cut or at it, by interrupt or by
 *   instruction budget) completes under every schedule of other tasks,
 *   signals and carriers between the slices, through the engine's own loop;
 * - the slice: the cut attempt spends the slice it ran in, so the
 *   store-exclusive that marks a new site renews it, and a pair longer than
 *   half the production slice completes at its second attempt through the
 *   engine's own loop (the two carriers' third), with rewritten code's
 *   charging modelled as the AOT entry loop admits it; what the renewal does
 *   not close (a guest whose retry path cannot fit a pair into one slice) is
 *   pinned as the limit, and so is the cost of a rotation of load sites;
 * - a CLREX and the store-exclusive of a fused run end the evidence of a cut
 *   as they end the monitor, and a guest that leaves the entry after every
 *   failed store keeps what it learned;
 * - vCPUs that contend through sequences the bound cuts still exclude each
 *   other, a plain store of the same value included, and a signal handler's
 *   own pair inside the window leaves the interrupted site alone;
 * - a retry loop whose backoff ends the slice inside a pair of six branches
 *   completes at its first attempt on the default backend. */
#include "jit_test_support.hpp"
#include "runtime_test_route.hpp"

#include "cpu/arm64/aarch32/guest_key.hpp"
#include "cpu/arm64/cpu_state.hpp"
#include "cpu/arm64/engine_execution.hpp"
#include "cpu/arm64/jit/a32/a32_loop.hpp"
#include "cpu/arm64/jit/jit_cache_geometry.hpp"
#include "cpu/arm64/jit/jit_executor.hpp"
#include "cpu/arm64/jit/jit_publication.hpp"
#include "cpu/arm64/jit/jit_reservation_life.hpp"
#include "cpu/arm64/jit/jit_test_api.hpp"
#include "memory/static_guest_memory.hpp"
#include "runtime/guest_entry.hpp"

#include <array>
#include <atomic>
#include <barrier>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <memory>
#include <string_view>
#include <thread>
#include <vector>

using namespace uml::emulator::tests;

namespace {

namespace arm64 = uml::cpu::arm64;
namespace key = uml::cpu::arm64::aarch32;
using uml::cpu::EngineEvent;
using uml::cpu::arm64::JitExecutor;
using uml::memory::StaticGuestMemory;

constexpr std::size_t page = DARWIN_UML_GUEST_PAGE_SIZE;
constexpr std::uint32_t code_base = 0x00f0'0000U;
constexpr std::uint32_t data_offset = 2U * page;
constexpr std::uint32_t callee_offset = 0x800U;
constexpr std::uint32_t stored_value = 0x1234'5678U;
constexpr std::uint32_t lock_held = 1U;

enum class Isa { a64, a32, t32 };

[[nodiscard]] const char *name(Isa isa) noexcept
{
	return isa == Isa::a64 ? "A64" : isa == Isa::a32 ? "A32" : "T32";
}

/* A code region of three pages at `base`: the program at its start, a
 * callee at callee_offset, the data word in the page after the code. */
class Region final {
public:
	Region(unsigned long generation, std::uint32_t base)
		: generation_{generation}, base_{base}, backing_{3},
		  mapping_{generation, base, backing_, 3}
	{
	}

	void put32(std::size_t offset, std::uint32_t word)
	{
		backing_.put32(offset, word);
	}
	void put16(std::size_t offset, std::uint16_t half)
	{
		backing_.put(offset, std::as_bytes(std::span{&half, 1}));
	}
	[[nodiscard]] std::uint32_t get32(std::size_t offset) const
	{
		std::uint32_t word;
		backing_.get(offset, std::as_writable_bytes(std::span{&word, 1}));
		return word;
	}
	void changed(std::size_t offset, std::size_t length) const
	{
		require(darwin_uml_static_vm_invalidate_code_generation(
			generation_, base_ + offset, length) == 0);
	}
	[[nodiscard]] unsigned long generation() const noexcept
	{
		return generation_;
	}
	[[nodiscard]] std::uint32_t base() const noexcept { return base_; }

private:
	unsigned long generation_;
	std::uint32_t base_;
	JitBacking backing_;
	JitMapping mapping_;
};

/* A program: the words (A64, A32) or halfwords (T32) of a unit of code. */
using Units = std::vector<std::uint32_t>;

void write(Region &region, Isa isa, const Units &units, std::size_t offset = 0)
{
	const auto unit = isa == Isa::t32 ? 2U : 4U;
	for (std::size_t index = 0; index < units.size(); ++index) {
		if (isa == Isa::t32)
			region.put16(offset + index * unit,
				     static_cast<std::uint16_t>(units[index]));
		else
			region.put32(offset + index * unit, units[index]);
	}
	region.changed(offset, units.size() * unit);
}

[[nodiscard]] std::uint32_t signed_field(int value, unsigned bits) noexcept
{
	return static_cast<std::uint32_t>(value) & ((1U << bits) - 1U);
}

/* The A64 forms. x1 holds the data address, w4 the stored value, x6 counts
 * attempts and x0 the body's instructions; the exclusive pair is the 32-bit
 * LDXR/STXR with status w5. */
namespace a64 {
constexpr std::uint32_t ldxr = 0x885f'7c23U;     // ldxr w3, [x1]
constexpr std::uint32_t ldaxr_w2 = 0x885f'fc22U; // ldaxr w2, [x1]
constexpr std::uint32_t stxr = 0x8805'7c24U;     // stxr w5, w4, [x1]
constexpr std::uint32_t stxr_w3 = 0x8803'7c22U;  // stxr w3, w2, [x1]
constexpr std::uint32_t body = 0x9100'0400U;     // add x0, x0, #1
constexpr std::uint32_t attempt = 0x9100'04c6U;  // add x6, x6, #1
constexpr std::uint32_t add_w2 = 0x1100'0442U;   // add w2, w2, #1
constexpr std::uint32_t svc = 0xd400'0001U;
/* msr fpcr, xzr: a word that ends a unit of the default backend without a
 * link, so that a long body is more than one dispatch. */
constexpr std::uint32_t msr_fpcr_xzr = 0xd51b'441fU;
constexpr std::uint32_t ret = 0xd65f'03c0U;
constexpr std::uint32_t cmp_x6_6 = 0xf100'18dfU; // cmp x6, #6
[[nodiscard]] constexpr std::uint32_t cbnz_w(unsigned rt, int words)
{
	return 0x3500'0000U | (signed_field(words, 19) << 5) | rt;
}
[[nodiscard]] constexpr std::uint32_t cbnz_x7(int words)
{
	return 0xb500'0000U | (signed_field(words, 19) << 5) | 7U;
}
[[nodiscard]] constexpr std::uint32_t b_lt(int words)
{
	return 0x5400'000bU | (signed_field(words, 19) << 5);
}
[[nodiscard]] constexpr std::uint32_t bl(int words)
{
	return 0x9400'0000U | signed_field(words, 26);
}
/* The second word (x2, in A32 and T32 r8) and the words that use it. */
constexpr std::uint32_t clrex = 0xd503'3f5fU;
constexpr std::uint32_t stxr_second = 0x8805'7c44U;  // stxr w5, w4, [x2]
constexpr std::uint32_t ldxr_second = 0x885f'7c46U;  // ldxr w6, [x2]
constexpr std::uint32_t add_w6 = 0x1100'04c6U;       // add w6, w6, #1
constexpr std::uint32_t stxr_w7 = 0x8807'7c46U;      // stxr w7, w6, [x2]
constexpr std::uint32_t str_w6 = 0xb900'0026U;       // str w6, [x1]
constexpr std::uint32_t branch_next = 0x1400'0001U;  // b .+4
} // namespace a64

/* The A32 forms: r0 holds the data address, r1 the stored value, r4 counts
 * the body and r5 the attempts. */
namespace a32 {
constexpr std::uint32_t ldrex = 0xe190'2f9fU;   // ldrex r2, [r0]
constexpr std::uint32_t strex = 0xe180'3f91U;   // strex r3, r1, [r0]
constexpr std::uint32_t body = 0xe284'4001U;    // add r4, r4, #1
constexpr std::uint32_t attempt = 0xe285'5001U; // add r5, r5, #1
constexpr std::uint32_t cmp_r3 = 0xe353'0000U;  // cmp r3, #0
constexpr std::uint32_t cmp_r5_6 = 0xe355'0006U;
constexpr std::uint32_t svc = 0xef00'0000U;
constexpr std::uint32_t bx_lr = 0xe12f'ff1eU;
[[nodiscard]] constexpr std::uint32_t branch(std::uint32_t condition,
					     int from, int to)
{
	return (condition << 28) | 0x0a00'0000U |
	       signed_field(to - (from + 2), 24);
}
constexpr std::uint32_t ne = 1, lt = 11;
constexpr std::uint32_t clrex = 0xf57f'f01fU;
constexpr std::uint32_t strex_second = 0xe188'3f91U; // strex r3, r1, [r8]
constexpr std::uint32_t ldrex_second = 0xe198'6f9fU; // ldrex r6, [r8]
constexpr std::uint32_t add_r6 = 0xe286'6001U;       // add r6, r6, #1
constexpr std::uint32_t strex_r7 = 0xe188'7f96U;     // strex r7, r6, [r8]
[[nodiscard]] constexpr std::uint32_t bl(int from, int to)
{
	return 0xeb00'0000U | signed_field(to - (from + 2), 24);
}
} // namespace a32

/* The T32 forms, in halfwords, with the registers of the A32 forms. */
namespace t32 {
constexpr std::uint32_t ldrex_1 = 0xe850U, ldrex_2 = 0x2f00U; // r2, [r0]
constexpr std::uint32_t strex_1 = 0xe840U, strex_2 = 0x1300U; // r3, r1, [r0]
constexpr std::uint32_t body = 0x3401U;     // adds r4, #1
constexpr std::uint32_t attempt = 0x3501U;  // adds r5, #1
constexpr std::uint32_t cmp_r3 = 0x2b00U;   // cmp r3, #0
constexpr std::uint32_t cmp_r5_6 = 0x2d06U; // cmp r5, #6
constexpr std::uint32_t svc = 0xdf00U;
[[nodiscard]] constexpr std::uint32_t conditional(unsigned condition, int from,
						  int to)
{
	return 0xd000U | (condition << 8) | signed_field(to - (from + 2), 8);
}
constexpr unsigned eq = 0, ge = 10;
constexpr std::uint32_t clrex_1 = 0xf3bfU, clrex_2 = 0x8f2fU;
constexpr std::uint32_t strex_second_1 = 0xe848U, strex_second_2 = 0x1300U;
[[nodiscard]] constexpr std::uint32_t jump(int from, int to)
{
	return 0xe000U | signed_field(to - (from + 2), 11);
}
} // namespace t32

void repeat(Units &units, std::uint32_t word, unsigned count)
{
	units.insert(units.end(), count, word);
}

/* A load-exclusive, `body` instructions and the SVC: the pair is never
 * completed. */
[[nodiscard]] Units abandoned(Isa isa, unsigned body)
{
	Units units;
	switch (isa) {
	case Isa::a64:
		units.push_back(a64::ldxr);
		repeat(units, a64::body, body);
		units.push_back(a64::svc);
		break;
	case Isa::a32:
		units.push_back(a32::ldrex);
		repeat(units, a32::body, body);
		units.push_back(a32::svc);
		break;
	case Isa::t32:
		units.insert(units.end(), {t32::ldrex_1, t32::ldrex_2});
		repeat(units, t32::body, body);
		units.push_back(t32::svc);
		break;
	}
	return units;
}

/* A load-exclusive, `body` instructions, one store-exclusive (status in w5,
 * r3) and the SVC. A nonzero `boundary` makes the A64 body word of that index
 * a word that ends the dispatch: the default backend runs a chain of its
 * units in one dispatch otherwise, and a long pair has no point between its
 * words at which another vCPU can act. */
[[nodiscard]] Units sequence(Isa isa, unsigned body, unsigned boundary = 0)
{
	Units units;
	switch (isa) {
	case Isa::a64:
		units.push_back(a64::ldxr);
		repeat(units, a64::body, body);
		if (boundary != 0)
			units[1U + boundary] = a64::msr_fpcr_xzr;
		units.insert(units.end(), {a64::stxr, a64::svc});
		break;
	case Isa::a32:
		units.push_back(a32::ldrex);
		repeat(units, a32::body, body);
		units.insert(units.end(), {a32::strex, a32::svc});
		break;
	case Isa::t32:
		units.insert(units.end(), {t32::ldrex_1, t32::ldrex_2});
		repeat(units, t32::body, body);
		units.insert(units.end(),
			     {t32::strex_1, t32::strex_2, t32::svc});
		break;
	}
	return units;
}

/* The retry loop of a guest: count the attempt, load, `body` instructions,
 * store and run again while the store failed. The status ends zero. */
[[nodiscard]] Units retry_loop(Isa isa, unsigned body)
{
	const int n = static_cast<int>(body);
	Units units;
	switch (isa) {
	case Isa::a64:
		units.insert(units.end(), {a64::attempt, a64::ldxr});
		repeat(units, a64::body, body);
		units.insert(units.end(),
			     {a64::stxr, a64::cbnz_w(5, -(n + 3)), a64::svc});
		break;
	case Isa::a32:
		units.insert(units.end(), {a32::attempt, a32::ldrex});
		repeat(units, a32::body, body);
		units.insert(units.end(),
			     {a32::strex, a32::cmp_r3,
			      a32::branch(a32::ne, n + 4, 0), a32::svc});
		break;
	case Isa::t32:
		/* A conditional branch reaches 128 halfwords back, so the loop
		 * leaves by a short forward branch and returns by a jump. */
		units.insert(units.end(),
			     {t32::attempt, t32::ldrex_1, t32::ldrex_2});
		repeat(units, t32::body, body);
		units.insert(units.end(),
			     {t32::strex_1, t32::strex_2, t32::cmp_r3,
			      t32::conditional(t32::eq, n + 6, n + 8),
			      t32::jump(n + 7, 0), t32::svc});
		break;
	}
	return units;
}

/* A load-exclusive and `body` instructions that are never followed by a
 * store-exclusive, run six times at the one site. */
[[nodiscard]] Units abandon_loop(Isa isa, unsigned body)
{
	const int n = static_cast<int>(body);
	Units units;
	switch (isa) {
	case Isa::a64:
		units.insert(units.end(), {a64::attempt, a64::ldxr});
		repeat(units, a64::body, body);
		units.insert(units.end(), {a64::cmp_x6_6,
					   a64::b_lt(-(n + 3)), a64::svc});
		break;
	case Isa::a32:
		units.insert(units.end(), {a32::attempt, a32::ldrex});
		repeat(units, a32::body, body);
		units.insert(units.end(),
			     {a32::cmp_r5_6, a32::branch(a32::lt, n + 3, 0),
			      a32::svc});
		break;
	case Isa::t32:
		units.insert(units.end(),
			     {t32::attempt, t32::ldrex_1, t32::ldrex_2});
		repeat(units, t32::body, body);
		units.insert(units.end(),
			     {t32::cmp_r5_6,
			      t32::conditional(t32::ge, n + 4, n + 6),
			      t32::jump(n + 5, 0), t32::svc});
		break;
	}
	return units;
}

/* A load-exclusive, `body` instructions, a CLREX, a store-exclusive to the
 * second word (x2, r8) and the SVC: the guest abandoned its pair and stores
 * somewhere else. */
[[nodiscard]] Units clrex_then_store(Isa isa, unsigned body)
{
	Units units;
	switch (isa) {
	case Isa::a64:
		units.push_back(a64::ldxr);
		repeat(units, a64::body, body);
		units.insert(units.end(),
			     {a64::clrex, a64::stxr_second, a64::svc});
		break;
	case Isa::a32:
		units.push_back(a32::ldrex);
		repeat(units, a32::body, body);
		units.insert(units.end(),
			     {a32::clrex, a32::strex_second, a32::svc});
		break;
	case Isa::t32:
		units.insert(units.end(), {t32::ldrex_1, t32::ldrex_2});
		repeat(units, t32::body, body);
		units.insert(units.end(),
			     {t32::clrex_1, t32::clrex_2, t32::strex_second_1,
			      t32::strex_second_2, t32::svc});
		break;
	}
	return units;
}

/* A load-exclusive, `body` instructions, a branch to the next instruction
 * (so that a block starts there), a pair on the second word that the engine
 * runs natively (an increment), and a store-exclusive of the first word's
 * pair: the fused run ended the monitor, so the store fails. A64 and A32. */
[[nodiscard]] Units fused_then_store(Isa isa, unsigned body)
{
	const int n = static_cast<int>(body);
	Units units;
	if (isa == Isa::a64) {
		units.push_back(a64::ldxr);
		repeat(units, a64::body, body);
		units.insert(units.end(),
			     {a64::branch_next, a64::ldxr_second, a64::add_w6,
			      a64::stxr_w7, a64::stxr, a64::svc});
	} else {
		units.push_back(a32::ldrex);
		repeat(units, a32::body, body);
		units.insert(units.end(),
			     {a32::branch(14, n + 1, n + 2), a32::ldrex_second,
			      a32::add_r6, a32::strex_r7, a32::strex,
			      a32::svc});
	}
	return units;
}

/* The retry loop with a call between the load and the store, to a callee at
 * callee_offset of `callee_body` instructions (A64 and A32). */
[[nodiscard]] Units call_loop(Isa isa)
{
	Units units;
	if (isa == Isa::a64) {
		units = {a64::attempt, a64::ldxr, a64::bl(
				 static_cast<int>(callee_offset / 4U) - 2),
			 a64::stxr, a64::cbnz_w(5, -4), a64::svc};
	} else {
		units = {a32::attempt, a32::ldrex,
			 a32::bl(2, static_cast<int>(callee_offset / 4U)),
			 a32::strex, a32::cmp_r3,
			 a32::branch(a32::ne, 5, 0), a32::svc};
	}
	return units;
}

[[nodiscard]] Units callee(Isa isa, unsigned body)
{
	Units units;
	repeat(units, isa == Isa::a64 ? a64::body : a32::body, body);
	units.push_back(isa == Isa::a64 ? a64::ret : a32::bx_lr);
	return units;
}

/* The recursive lock of the Android runtime: the lock word is held, so the
 * fused run side-exits at the branch and the guest stores through the same
 * reservation at the branch's target.
 *
 *   ldaxr w2, [x1]; cbnz w2, held; stxr w3, w4, [x1]; svc;
 *   nop; held: add w2, w2, #1; stxr w3, w2, [x1]; svc */
[[nodiscard]] Units recursive_lock()
{
	return {a64::ldaxr_w2, a64::cbnz_w(2, 4), 0x8803'7c24U, a64::svc,
		0xd503'201fU, a64::add_w2, a64::stxr_w3, a64::svc};
}

/* One guest and the executor that runs it: the engine's dispatches, one run_block at a
 * time, so that a test sees the monitor between two of them. */
class Session final {
public:
	Session(Isa isa, Region &region, std::uint32_t entry = 0)
		: isa_{isa}, region_{region}
	{
		const auto data = region.base() + data_offset;
		const auto address = region.base() + entry;
		if (isa == Isa::a64) {
			cpu_.pc = address;
			cpu_.registers[1] = data;
			cpu_.registers[4] = stored_value;
			cpu_.registers[7] = 1;
			cpu_.tbi_enabled = true;
		} else {
			cpu_.a32 = 1;
			cpu_.pc = isa == Isa::t32 ? key::t32_key(address)
						  : key::a32_key(address);
			cpu_.registers[0] = data;
			cpu_.registers[1] = stored_value;
		}
	}

	void begin()
	{
		require(executor_.begin_execution(region_.generation(), cpu_.pc));
	}
	void end() { executor_.end_execution(); }

	struct Dispatch final {
		EngineEvent event{};
		std::size_t executed{};
	};
	[[nodiscard]] Dispatch dispatch()
	{
		Dispatch result;
		result.event = isa_ == Isa::a64
			? executor_.run_block(cpu_, memory_, region_.generation(),
					      result.executed)
			: executor_.run_a32_block(cpu_, memory_,
						  region_.generation(),
						  result.executed);
		if (result.event != EngineEvent::continued &&
		    result.event != EngineEvent::system_call)
			std::printf("unexpected event %d at pc %#llx\n",
				    static_cast<int>(result.event),
				    static_cast<unsigned long long>(cpu_.pc));
		require(result.event == EngineEvent::continued ||
			result.event == EngineEvent::system_call);
		return result;
	}

	/* One run of the engine's own loop from an entry, as the runtime makes
	 * it: the entry clears the monitor, and the loop ends at the budget, at
	 * the first block boundary where `poll` answers true (an interrupt), or
	 * at an exit of the guest. */
	[[nodiscard]] uml::cpu::ExecutionResult run(
		std::size_t budget, uml::cpu::InterruptPoll poll = nullptr)
	{
		uml::runtime::clear_entry_monitor(cpu_);
		uml::cpu::ExecutionRequest request{
			.cpu = cpu_,
			.memory = memory_,
			.translated_memory = &memory_,
			.generation = region_.generation(),
			.instruction_budget = budget,
			.interrupt = {.poll = poll, .poll_context = &cpu_},
		};
		return isa_ == Isa::a64
			? arm64::detail::run_translated(executor_, request)
			: arm64::jit::a32::run_a32_loop(executor_, request);
	}
	/* The same, through the entry `Entry` names (A64 only): the unit engine
	 * has no rewritten code, so a test charges the returns it covers as
	 * rewritten code charges them (CoveredReturns). */
	template<typename Entry>
	[[nodiscard]] uml::cpu::ExecutionResult run_as(std::size_t budget)
	{
		uml::runtime::clear_entry_monitor(cpu_);
		uml::cpu::ExecutionRequest request{
			.cpu = cpu_,
			.memory = memory_,
			.translated_memory = &memory_,
			.generation = region_.generation(),
			.instruction_budget = budget,
		};
		return arm64::detail::run_translated_entry<Entry>(
			executor_, request);
	}
	/* The guest's second word, which x2 (r8) holds. */
	void use_second_word()
	{
		cpu_.registers[isa_ == Isa::a64 ? 2 : 8] =
			region_.base() + data_offset + 64U;
	}

	JitExecutor &executor() { return executor_; }
	arm64::CpuState &cpu() { return cpu_; }
	[[nodiscard]] bool open() const { return cpu_.exclusive_size != 0; }
	/* The architectural status register of the store-exclusive. */
	[[nodiscard]] std::uint64_t status() const
	{
		return cpu_.registers[isa_ == Isa::a64 ? 5 : 3];
	}
	[[nodiscard]] std::uint64_t body_count() const
	{
		return cpu_.registers[isa_ == Isa::a64 ? 0 : 4];
	}
	[[nodiscard]] std::uint64_t attempts() const
	{
		return cpu_.registers[isa_ == Isa::a64 ? 6 : 5];
	}
	/* The PC of the program's first instruction, as the guest's site key. */
	[[nodiscard]] std::uint64_t site(std::uint32_t offset) const
	{
		const auto address = region_.base() + offset;
		return isa_ == Isa::a64 ? address
			: isa_ == Isa::t32 ? key::t32_key(address)
					   : key::a32_key(address);
	}

private:
	Isa isa_;
	Region &region_;
	JitExecutor executor_;
	StaticGuestMemory memory_;
	arm64::CpuState cpu_{};
};

[[nodiscard]] unsigned active_reservations()
{
	return arm64::jit::testing::exclusive_monitor_state_for_testing()
		.active_reservations;
}

[[nodiscard]] std::uint32_t data_word(const Region &region)
{
	return region.get32(data_offset);
}

/* Dispatches until the SVC, with a bound that fails a loop that never ends.
 * Returns the number of dispatches. */
unsigned run_to_svc(Session &session, unsigned limit = 4096)
{
	for (unsigned count = 1; count <= limit; ++count)
		if (session.dispatch().event == EngineEvent::system_call)
			return count;
	require(false, "the guest did not reach its SVC");
	return 0;
}

/* The runs of one guest until an exit that is not a renewal. The engine's
 * loop ends a run, as a spent budget does, right after a store-exclusive has
 * marked a site that none had marked, so that the retry starts with a fresh
 * slice, and the runtime answers by entering again: this is that, counting
 * the renewals. A renewal retires fewer instructions than the budget. */
uml::cpu::ExecutionResult run_renewing(
	Session &session, std::size_t budget, unsigned *renewals = nullptr,
	uml::cpu::InterruptPoll poll = nullptr)
{
	for (unsigned count = 0; count < 64; ++count) {
		const auto result = session.run(budget, poll);
		if (result.reason != uml::cpu::ExitReason::instruction_budget ||
		    result.retired_instructions >= budget)
			return result;
		if (renewals != nullptr)
			++*renewals;
	}
	require(false, "a guest was renewed without end");
	return {};
}

/* The rule on its own, without an executor. */
void the_rule_at_its_edges()
{
	arm64::CpuState cpu{};
	constexpr std::uint64_t site = 0x1000;
	const auto open = [&](std::uint64_t at) {
		cpu.exclusive_size = 4;
		cpu.exclusive_key = 0x40;
		arm64::note_reservation_opened(cpu, at);
	};

	/* A monitor the executor did not open is never aged, whatever passes. */
	cpu.exclusive_size = 4;
	cpu.exclusive_key = 0x40;
	for (unsigned dispatch = 0; dispatch < 1000; ++dispatch)
		require(!arm64::age_reservation(cpu, 1000U));
	require(cpu.exclusive_size == 4 && cpu.exclusive_key == 0x40);
	cpu.clear_exclusive_monitor();

	/* The dispatch that ran the load-exclusive does not age it, however
	 * many instructions it retired before the load. */
	open(site);
	require(!arm64::age_reservation(cpu, 100000U));
	require(cpu.jit_reservation.dispatches == 0 &&
		cpu.jit_reservation.instructions == 0);

	/* Exactly the instruction bound stays; one more is cleared. */
	require(!arm64::age_reservation(cpu, arm64::reservation_bound_instructions));
	require(cpu.exclusive_size == 4);
	require(arm64::age_reservation(cpu, 1U));
	require(cpu.exclusive_size == 0 && cpu.exclusive_key == 0 &&
		cpu.exclusive_address == ~std::uint64_t{0});

	/* The same bound reached in several dispatches. */
	open(site);
	require(!arm64::age_reservation(cpu, 0));
	require(!arm64::age_reservation(cpu, 30U));
	require(!arm64::age_reservation(cpu, 34U));
	require(arm64::age_reservation(cpu, 1U));

	/* Exactly the dispatch bound stays; one more is cleared, whatever the
	 * dispatches retired. */
	open(site);
	require(!arm64::age_reservation(cpu, 0)); // the opening dispatch
	for (unsigned dispatch = 0; dispatch < arm64::reservation_bound_dispatches;
	     ++dispatch)
		require(!arm64::age_reservation(cpu, 0));
	require(cpu.exclusive_size == 4);
	require(arm64::age_reservation(cpu, 0));

	/* A count too large to add saturates, and clears. */
	open(site);
	require(!arm64::age_reservation(cpu, 0));
	require(arm64::age_reservation(
		cpu, std::numeric_limits<std::size_t>::max()));

	/* A store-exclusive after a clearing marks the site that was cleared,
	 * and only after one. */
	open(site);
	arm64::note_store_exclusive(cpu);
	require(!arm64::reservation_site_is_long(cpu.jit_reservation, site));
	require(!cpu.jit_reservation.renew,
		"a store-exclusive that followed no cut asked for a renewal");
	require(!arm64::age_reservation(cpu, 0));
	require(arm64::age_reservation(cpu, 1000U));
	require(cpu.jit_reservation.cleared);
	require(!cpu.jit_reservation.renew,
		"a cut asked for a renewal before its store-exclusive");
	require(!arm64::reservation_site_is_long(cpu.jit_reservation, site));
	arm64::note_store_exclusive(cpu);
	require(!cpu.jit_reservation.cleared);
	require(arm64::reservation_site_is_long(cpu.jit_reservation, site));
	require(cpu.jit_reservation.renew,
		"a store-exclusive that marked a new site asked for no renewal");
	/* The end of the run answers the ask, and ends a clearing as well. */
	cpu.jit_reservation.cleared = true;
	arm64::note_run_end(cpu);
	require(!cpu.jit_reservation.renew && !cpu.jit_reservation.cleared);
	/* A store-exclusive that finds its bit marked already asks for nothing,
	 * whatever else it follows (the bound never cuts such a site, so this
	 * is the branch that keeps a renewal from being asked for twice). */
	cpu.jit_reservation.cleared = true;
	cpu.jit_reservation.cleared_site = site;
	arm64::note_store_exclusive(cpu);
	require(!cpu.jit_reservation.cleared && !cpu.jit_reservation.renew,
		"a renewal was asked for without a new bit");

	/* The marked site is never cleared by the bound again, at any age. */
	open(site);
	require(!arm64::age_reservation(cpu, 0));
	for (unsigned dispatch = 0; dispatch < 1000; ++dispatch)
		require(!arm64::age_reservation(cpu, 1000U));
	require(cpu.exclusive_size == 4);

	/* An open at another site is cut as before; a new load-exclusive after a
	 * clearing ends the clearing's evidence. */
	constexpr std::uint64_t other = 0x2004;
	using arm64::reservation_life_detail::filter_bit;
	static_assert(filter_bit(site).word != filter_bit(other).word ||
		      filter_bit(site).mask != filter_bit(other).mask);
	open(other);
	require(!arm64::age_reservation(cpu, 0));
	require(arm64::age_reservation(cpu, 1000U));
	open(other);
	require(!cpu.jit_reservation.cleared);
	arm64::note_store_exclusive(cpu);
	require(!arm64::reservation_site_is_long(cpu.jit_reservation, other));

	/* A renewal is asked for once for each bit the filter gains and never
	 * otherwise: over any number of sites that are cut and then completed,
	 * as many renewals as bits, at most the filter's 256. */
	{
		arm64::CpuState many{};
		unsigned renewals = 0;
		for (std::uint64_t at = 0x10000; at < 0x10000 + 8U * 5000U;
		     at += 8U) {
			many.exclusive_size = 4;
			many.exclusive_key = 0x40;
			arm64::note_reservation_opened(many, at);
			(void)arm64::age_reservation(many, 0);
			if (!arm64::age_reservation(many, 1000U))
				continue;
			arm64::note_store_exclusive(many);
			if (many.jit_reservation.renew)
				++renewals;
			arm64::note_run_end(many);
		}
		unsigned bits = 0;
		for (const auto word : many.jit_reservation.long_sites)
			bits += static_cast<unsigned>(std::popcount(word));
		require(renewals == bits && bits <= 256,
			"the renewals did not match the bits the filter gained");
	}

	std::printf("the counting rule at its edges\n");
}

/* One dispatch per instruction: the reservation ends at the fifth dispatch
 * that finds it open, not the fourth, and takes its registration with it. */
void single_steps_count_dispatches(unsigned long generation)
{
	Region region{generation, code_base};
	write(region, Isa::a64, abandoned(Isa::a64, 20));
	Session session{Isa::a64, region};
	session.executor().set_single_step(true);
	session.begin();
	require(active_reservations() == 0);
	require(session.dispatch().executed == 1);
	require(session.open() && active_reservations() == 1);
	for (unsigned dispatch = 1;
	     dispatch <= arm64::reservation_bound_dispatches; ++dispatch) {
		require(session.dispatch().executed == 1);
		require(session.open(), "an age within the bound clears");
		require(active_reservations() == 1);
	}
	require(session.dispatch().executed == 1);
	require(!session.open(), "the dispatch past the bound does not clear");
	require(session.cpu().exclusive_key == 0);
	require(active_reservations() == 0, "the registration outlives the monitor");
	session.end();
	std::printf("single steps count dispatches\n");
}

/* The dispatches of a run, observed: the model of the rule is the sum of the
 * dispatches after the one that opened the reservation. */
void an_abandoned_reservation_is_cleared(Isa isa, unsigned long generation)
{
	Region region{generation, code_base};
	write(region, isa, abandoned(isa, 400));
	Session session{isa, region};
	session.begin();
	bool opened = false;
	bool cleared = false;
	unsigned dispatches = 0;
	std::size_t instructions = 0;
	for (unsigned count = 0; count < 4096; ++count) {
		const auto result = session.dispatch();
		if (!opened) {
			opened = session.open();
			if (opened)
				require(active_reservations() == 1);
		} else if (!cleared) {
			++dispatches;
			instructions += result.executed;
			const bool expected =
				dispatches > arm64::reservation_bound_dispatches ||
				instructions > arm64::reservation_bound_instructions;
			if (result.event == EngineEvent::system_call)
				break;
			require(session.open() == !expected,
				"the monitor does not follow the bound");
			cleared = !session.open();
			require(active_reservations() == (cleared ? 0U : 1U));
		}
		if (result.event == EngineEvent::system_call)
			break;
	}
	require(opened && cleared, "an abandoned reservation outlived its bound");
	require(session.cpu().exclusive_key == 0);
	require(!session.open());
	session.end();
	require(active_reservations() == 0);
	std::printf("%s abandoned reservation is cleared within the bound\n",
		    name(isa));
}

/* The first dispatch after the load retires exactly the bound in a block of
 * 64: the reservation stays; the next block ends it. */
void exactly_the_bound_stays(unsigned long generation)
{
	Region region{generation, code_base};
	Units units{a64::ldxr};
	repeat(units, a64::body, 128);
	units.push_back(a64::svc);
	write(region, Isa::a64, units);
	Session session{Isa::a64, region};
	session.begin();
	(void)session.dispatch();
	require(session.open());
	const auto first = session.dispatch();
	require(first.executed == arm64::reservation_bound_instructions,
		"a block of the bound's size is not what the dispatch ran");
	require(session.open(), "exactly the bound clears");
	(void)session.dispatch();
	require(!session.open(), "one past the bound stays");
	session.end();
	std::printf("exactly the bound stays\n");
}

/* A sequence the bound does not touch, and the recursive lock's. */
void a_short_sequence_completes(Isa isa, unsigned long generation)
{
	Region region{generation, code_base};
	write(region, isa, sequence(isa, 8));
	region.put32(data_offset, 0);
	Session session{isa, region};
	session.begin();
	(void)run_to_svc(session);
	require(session.status() == 0, "a short pair failed");
	require(data_word(region) == stored_value);
	require(!session.cpu().jit_reservation.cleared);
	session.end();
	std::printf("%s short sequence completes\n", name(isa));
}

void the_recursive_lock_takes_its_lock(unsigned long generation)
{
	Region region{generation, code_base};
	write(region, Isa::a64, recursive_lock());
	region.put32(data_offset, lock_held);
	Session session{Isa::a64, region};
	session.begin();
	(void)run_to_svc(session);
	require(session.cpu().registers[3] == 0, "the second store-exclusive failed");
	require(data_word(region) == lock_held + 1U);
	require(!session.cpu().jit_reservation.cleared);
	session.end();
	std::printf("the recursive lock takes its lock\n");
}

/* A single store-exclusive after the bound has cleared: it fails, and the
 * guest's loop is what completes. */
void a_cleared_store_exclusive_fails(Isa isa, unsigned long generation)
{
	Region region{generation, code_base};
	write(region, isa, sequence(isa, 200));
	region.put32(data_offset, 0);
	Session session{isa, region};
	session.begin();
	(void)run_to_svc(session);
	require(session.status() == 1, "a store-exclusive after the bound passed");
	require(data_word(region) == 0, "a cleared reservation stored");
	/* It was completing the sequence: the site is known as long now. */
	require(arm64::reservation_site_is_long(session.cpu().jit_reservation,
						session.site(0)),
		"a store-exclusive after the cut did not mark the site");
	session.end();
	std::printf("%s store-exclusive after the bound fails\n", name(isa));
}

/* Progress: a sequence longer than the bound fails once and completes. */
void a_long_sequence_completes(Isa isa, unsigned body, unsigned long generation)
{
	Region region{generation, code_base};
	write(region, isa, retry_loop(isa, body));
	region.put32(data_offset, 0);
	Session session{isa, region};
	session.begin();
	(void)run_to_svc(session);
	require(session.status() == 0);
	require(data_word(region) == stored_value);
	require(session.attempts() == 2,
		"a long sequence took other than one failure and one success");
	require(session.body_count() == 2U * body);
	/* The first attempt's load-exclusive sits at the second unit. */
	require(arm64::reservation_site_is_long(
		session.cpu().jit_reservation,
		session.site(isa == Isa::t32 ? 2U : 4U)));
	session.end();
	require(active_reservations() == 0);
	std::printf("%s sequence of %u instructions completes\n", name(isa), body);
}

/* A call between the load and the store: a short callee completes at the
 * first attempt, a long one after one failure. */
void a_call_between_load_and_store(Isa isa, unsigned callee_body,
				   unsigned attempts, unsigned long generation)
{
	Region region{generation, code_base};
	write(region, isa, call_loop(isa));
	write(region, isa, callee(isa, callee_body), callee_offset);
	region.put32(data_offset, 0);
	Session session{isa, region};
	session.begin();
	(void)run_to_svc(session);
	require(session.status() == 0);
	require(data_word(region) == stored_value);
	require(session.attempts() == attempts,
		"a call between the load and the store");
	session.end();
	std::printf("%s call of %u instructions between load and store completes "
		    "in %u attempt(s)\n",
		    name(isa), callee_body, attempts);
}

/* A reservation only ever abandoned is cut every time, not only the first:
 * evidence, not the clearing, marks a site. */
void abandonment_is_cut_every_time(Isa isa, unsigned long generation)
{
	Region region{generation, code_base};
	/* One instruction a dispatch, so that every pass has the boundaries a
	 * first pass of linked blocks has, and the cut is not a matter of how
	 * far a chain ran. */
	write(region, isa, abandon_loop(isa, 12));
	Session session{isa, region};
	session.executor().set_single_step(true);
	session.begin();
	unsigned cuts = 0;
	bool was_open = false;
	for (unsigned count = 0; count < 4096; ++count) {
		const auto result = session.dispatch();
		const bool is_open = session.open();
		if (was_open && !is_open)
			++cuts;
		was_open = is_open;
		if (result.event == EngineEvent::system_call)
			break;
	}
	require(session.attempts() == 6);
	require(cuts == 6, "an abandoned site stopped being cut");
	require(!arm64::reservation_site_is_long(session.cpu().jit_reservation,
						 session.site(isa == Isa::t32 ? 2U : 4U)));
	session.end();
	std::printf("%s abandonment is cut every time\n", name(isa));
}

/* A guest exit, and the entry that follows, begin a reservation's account
 * afresh: the monitor is cleared at every entry, as the runtime does. */
void an_exit_does_not_carry_an_age(unsigned long generation)
{
	Region region{generation, code_base};
	/* A, 50 instructions, an SVC; B, 50 instructions, an SVC. */
	Units units{a64::ldxr};
	repeat(units, a64::body, 50);
	units.push_back(a64::svc);
	const auto second = static_cast<std::uint32_t>(units.size() * 4U);
	units.push_back(a64::ldxr);
	repeat(units, a64::body, 50);
	units.push_back(a64::svc);
	write(region, Isa::a64, units);
	Session session{Isa::a64, region};
	session.begin();
	(void)run_to_svc(session);
	require(session.open(), "the first window was cut");
	session.end();
	/* Entry: the kernel returns to the other site with no monitor. */
	uml::runtime::clear_entry_monitor(session.cpu());
	session.cpu().pc = region.base() + second;
	session.begin();
	(void)run_to_svc(session);
	require(session.open(), "an age carried over an exit");
	session.end();
	std::printf("an exit does not carry an age\n");
}

/* A signal that arrives after the bound has cleared a reservation, handled
 * by code with no exclusive, and returned from: the interrupted sequence's
 * store-exclusive fails because the entry cleared the monitor, which is no
 * evidence about the site. The loop then takes the bound's own failure
 * (which is evidence) and completes: three attempts, where a clearing that
 * outlived the signal would take two. */
void a_signal_inside_the_window(Isa isa, unsigned long generation)
{
	constexpr std::uint32_t handler = 0xa00U;
	Region region{generation, code_base};
	write(region, isa, retry_loop(isa, 200));
	Units plain;
	repeat(plain, isa == Isa::a64 ? a64::body
		       : isa == Isa::a32 ? a32::body : t32::body, 4);
	plain.push_back(isa == Isa::a64 ? a64::svc
			: isa == Isa::a32 ? a32::svc : t32::svc);
	write(region, isa, plain, handler);
	region.put32(data_offset, 0);
	Session session{isa, region};
	/* One instruction a dispatch: each attempt has the boundaries of a first
	 * pass whether or not its blocks are linked yet. */
	session.executor().set_single_step(true);
	session.begin();
	unsigned count = 0;
	while (!(session.cpu().jit_reservation.cleared && !session.open())) {
		require(++count < 4096, "the bound never cleared");
		(void)session.dispatch();
	}
	require(session.attempts() == 1);
	const auto interrupted = session.cpu().pc;
	session.end();
	/* The signal's entry: no monitor, the handler's frame. */
	uml::runtime::clear_entry_monitor(session.cpu());
	session.cpu().pc = session.site(handler);
	session.begin();
	(void)run_to_svc(session, 100000);
	session.end();
	/* Its return resumes the interrupted instruction. */
	session.cpu().pc = interrupted;
	session.begin();
	(void)run_to_svc(session, 100000);
	require(session.status() == 0);
	require(data_word(region) == stored_value);
	require(session.attempts() == 3,
		"a clearing carried across the signal's entry");
	session.end();
	std::printf("%s signal inside the window\n", name(isa));
}

/* The signal's store-exclusive is not the evidence of the bound: with the
 * monitor cleared by an entry, not by the bound, the site stays unmarked. */
void an_entry_clear_marks_nothing(unsigned long generation)
{
	Region region{generation, code_base};
	write(region, Isa::a64, sequence(Isa::a64, 8));
	region.put32(data_offset, 0);
	Session session{Isa::a64, region};
	session.begin();
	(void)session.dispatch();
	require(session.open());
	session.end();
	uml::runtime::clear_entry_monitor(session.cpu());
	session.begin();
	(void)run_to_svc(session);
	require(session.status() == 1, "the entry did not end the reservation");
	require(!arm64::reservation_site_is_long(session.cpu().jit_reservation,
						 session.site(0)));
	session.end();
	std::printf("an entry's clear marks no site\n");
}

/* A clearing in one run is not the evidence of the next run's store-exclusive. */
void a_clearing_does_not_outlive_its_run(unsigned long generation)
{
	Region region{generation, code_base};
	write(region, Isa::a64, abandoned(Isa::a64, 200));
	/* The next run's store-exclusive, with no load before it. */
	const auto stray = static_cast<std::uint32_t>(abandoned(Isa::a64, 200).size() * 4U);
	region.put32(stray, a64::stxr);
	region.put32(stray + 4U, a64::svc);
	region.changed(stray, 8);
	Session session{Isa::a64, region};
	session.begin();
	unsigned count = 0;
	while (!session.cpu().jit_reservation.cleared) {
		require(++count < 4096);
		(void)session.dispatch();
	}
	session.end();
	require(!session.cpu().jit_reservation.cleared,
		"a clearing outlived its run");
	uml::runtime::clear_entry_monitor(session.cpu());
	session.cpu().pc = region.base() + stray;
	session.begin();
	(void)run_to_svc(session);
	require(!arm64::reservation_site_is_long(session.cpu().jit_reservation,
						 session.site(0)),
		"a clearing of an earlier run marked a site");
	session.end();
	std::printf("a clearing does not outlive its run\n");
}

/* Two vCPUs increment a word through a sequence the bound cuts, each from
 * its own executor on its own thread: every increment lands exactly once. */
void contending_vcpus_exclude_each_other(unsigned long generation)
{
	constexpr unsigned increments = 300;
	Region region{generation, code_base};
	Units units{a64::ldxr, 0x1100'0463U /* add w3, w3, #1 */};
	repeat(units, a64::body, 100);
	units.insert(units.end(),
		     {0x8805'7c23U /* stxr w5, w3, [x1] */,
		      a64::cbnz_w(5, -(103)),
		      0xd100'04e7U /* sub x7, x7, #1 */,
		      a64::cbnz_x7(-(105)), a64::svc});
	write(region, Isa::a64, units);
	region.put32(data_offset, 0);
	std::barrier start{2};
	std::atomic<bool> failed{false};
	const auto worker = [&] {
		const auto owned = std::make_unique<Session>(Isa::a64, region);
		auto &session = *owned;
		session.cpu().registers[7] = increments;
		session.begin();
		start.arrive_and_wait();
		for (unsigned count = 0; count < 2'000'000; ++count)
			if (session.dispatch().event == EngineEvent::system_call)
				break;
		if (session.cpu().registers[7] != 0)
			failed = true;
		session.end();
	};
	std::thread other{worker};
	worker();
	other.join();
	require(!failed.load(), "a vCPU did not finish its increments");
	require(data_word(region) == 2U * increments,
		"an increment was lost or repeated");
	require(active_reservations() == 0);
	std::printf("two vCPUs contending through cut sequences exclude each "
		    "other\n");
}


/* A poll that answers true once the bound has cleared a reservation: an
 * interrupt that arrives between the cut and the store-exclusive. */
bool after_the_cut(void *context) noexcept
{
	const auto &cpu = *static_cast<const arm64::CpuState *>(context);
	return cpu.jit_reservation.cleared && cpu.exclusive_size == 0;
}

/* A poll that answers true while a reservation is open: an interrupt that
 * arrives before the cut. */
bool while_open(void *context) noexcept
{
	return static_cast<const arm64::CpuState *>(context)->exclusive_size != 0;
}

constexpr std::size_t unbounded = std::size_t{1} << 40;

enum class Tick { interrupt, budget };

[[nodiscard]] const char *name(Tick tick) noexcept
{
	return tick == Tick::interrupt ? "interrupt" : "instruction-budget";
}

/* The budget at which a run of `isa`'s retry loop ends right after the bound
 * has cleared the reservation: measured on a run of its own, whose
 * interrupt ends at the cut. */
[[nodiscard]] std::size_t budget_at_the_cut(Isa isa, unsigned long generation)
{
	Region region{generation, code_base};
	write(region, isa, retry_loop(isa, 200));
	Session session{isa, region};
	const auto result = session.run(unbounded, after_the_cut);
	require(result.reason == uml::cpu::ExitReason::interrupt,
		"the bound never cleared the reservation");
	return result.retired_instructions;
}

enum class Where { before_the_cut, after_the_cut };

/* A tick inside the pair, before the cut or after it, is no evidence of
 * anything: the entry that follows cleared the monitor, the store-exclusive
 * fails on that, and the bound cuts the next attempt again, as it does an
 * abandoned reservation. The loop still completes, at the third attempt: the
 * cut's own store-exclusive marks the site, and the attempt after it runs as
 * the code before the bound ran. */
void a_tick_inside_the_pair_is_no_evidence(Isa isa, Tick tick, Where where,
					   unsigned long generation)
{
	const auto budget = tick == Tick::budget && where == Where::after_the_cut
		? budget_at_the_cut(isa, generation + 0x1000UL) : 0U;
	Region region{generation, code_base};
	write(region, isa, retry_loop(isa, 200));
	region.put32(data_offset, 0);
	Session session{isa, region};
	const auto site = session.site(isa == Isa::t32 ? 2U : 4U);
	const auto poll = where == Where::before_the_cut ? while_open
							 : after_the_cut;
	const auto first = tick == Tick::interrupt
		? session.run(unbounded, poll)
		: session.run(where == Where::before_the_cut ? 2U : budget);
	require(first.reason == (tick == Tick::interrupt
		? uml::cpu::ExitReason::interrupt
		: uml::cpu::ExitReason::instruction_budget));
	const auto &life = session.cpu().jit_reservation;
	require(session.attempts() == 1 && data_word(region) == 0 &&
		session.open() == (where == Where::before_the_cut),
		"the run did not end inside the pair");
	require(!life.cleared, "a clearing outlived its run");
	require(!arm64::reservation_site_is_long(life, site),
		"a tick inside the pair marked a site");
	unsigned renewals = 0;
	const auto second = run_renewing(session, unbounded, &renewals);
	require(second.reason == uml::cpu::ExitReason::system_call);
	require(session.status() == 0 && data_word(region) == stored_value);
	require(session.attempts() == 3,
		"a tick inside the pair took other than three attempts");
	require(renewals == 1,
		"the cut's store-exclusive did not renew the slice once");
	std::printf("%s %s tick %s the cut completes in three attempts\n",
		    name(isa), name(tick),
		    where == Where::before_the_cut ? "before" : "after");
}

/* What the kernel does between the end of a slice and the resumption of the
 * task, which the executor cannot know: another task's entry on the carrier,
 * a signal's handler, the task coming back on another carrier, and where the
 * slices end inside the pair. */
struct Schedule final {
	bool other_task{};
	bool signal{};
	bool carrier{};
	/* The slices end before the cut, not at it. */
	bool early{};
	/* ... in an instruction-budget exit, not an interrupt. */
	bool budget{};
	/* The move to the other carrier comes first, then the signal, then
	 * the other task. */
	bool reversed{};
	/* Two slices end inside the pair, not one. */
	bool twice{};
};

/* The architectural state of a task, which the kernel loads into whichever
 * carrier it runs on; the carrier's own account of reservations stays. */
void move_task(Session &from, Session &to)
{
	auto &source = from.cpu();
	auto &target = to.cpu();
	target.registers = source.registers;
	target.sp = source.sp;
	target.pc = source.pc;
	target.nzcv = source.nzcv;
	target.tls = source.tls;
	target.a32 = source.a32;
	target.a32_q = source.a32_q;
	target.a32_itstate = source.a32_itstate;
	target.a32_ge_mask = source.a32_ge_mask;
	target.a32_fpscr_nzcv = source.a32_fpscr_nzcv;
	target.a32_tpidruro = source.a32_tpidruro;
}

[[nodiscard]] std::uint32_t svc_unit(Isa isa) noexcept
{
	return isa == Isa::a64 ? a64::svc
		: isa == Isa::a32 ? a32::svc : t32::svc;
}

/* A long pair whose slices end inside it completes under every schedule of
 * what the kernel does at the end of a slice, within the attempts of the
 * slices that ended inside it, one on each carrier it visits, and one more:
 * the cut's own store-exclusive marks the site, and the attempt after it runs
 * as the code before the bound ran, so it needs no more than the code before
 * the bound needed. Nothing is carried across a slice's end, so nothing of
 * what comes between can matter. */
void a_long_pair_completes_under_every_schedule(Isa isa, Schedule schedule,
						unsigned long generation)
{
	constexpr std::uint32_t handler = 0xa00U;
	constexpr std::uint32_t other = 0xb00U;
	Region region{generation, code_base};
	write(region, isa, retry_loop(isa, 200));
	Units plain;
	repeat(plain, isa == Isa::a64 ? a64::body
		       : isa == Isa::a32 ? a32::body : t32::body, 4);
	plain.push_back(svc_unit(isa));
	write(region, isa, plain, handler);
	write(region, isa, {svc_unit(isa)}, other);
	region.put32(data_offset, 0);
	/* The schedule's bits, in the order of the struct, for a failure. */
	char label[8]{};
	{
		const bool bits[]{schedule.other_task, schedule.signal,
				  schedule.carrier, schedule.early,
				  schedule.budget, schedule.reversed,
				  schedule.twice};
		for (std::size_t index = 0; index < std::size(bits); ++index)
			label[index] = bits[index] ? '1' : '0';
	}
	const auto cut_budget = schedule.budget && !schedule.early
		? budget_at_the_cut(isa, generation + 0x1000UL) : 0U;
	const unsigned ticked = schedule.twice ? 2U : 1U;
	constexpr std::size_t free_slice = 20000;
	std::array<std::unique_ptr<Session>, 2> carriers{
		std::make_unique<Session>(isa, region),
		std::make_unique<Session>(isa, region)};
	Session *at = carriers[0].get();
	const auto run_other = [&] {
		at->cpu().pc = at->site(other);
		require(at->run(unbounded).reason ==
			uml::cpu::ExitReason::system_call);
	};
	const auto run_handler = [&] {
		at->cpu().pc = at->site(handler);
		require(at->run(unbounded).reason ==
			uml::cpu::ExitReason::system_call);
	};
	const auto change_carrier = [&](std::uint64_t resume_at) {
		at->cpu().pc = resume_at;
		Session *to = at == carriers[0].get() ? carriers[1].get()
						       : carriers[0].get();
		move_task(*at, *to);
		at = to;
	};
	for (unsigned slices = 0;; ++slices) {
		if (slices >= 12)
			std::printf("%s schedule %s\n", name(isa), label);
		require(slices < 12, "a long pair never completed");
		const bool tick = slices < ticked;
		/* A slice nothing ends is long enough for the pair and its
		 * retries, and ends in a failure of the test when it is not. */
		const auto result = !tick ? at->run(free_slice)
			: schedule.budget
				? at->run(schedule.early ? 2U : cut_budget)
				: at->run(unbounded, schedule.early ? while_open
								    : after_the_cut);
		if (result.reason == uml::cpu::ExitReason::system_call)
			break;
		require(result.reason == (schedule.budget || !tick
			? uml::cpu::ExitReason::instruction_budget
			: uml::cpu::ExitReason::interrupt));
		const auto resume_at = at->cpu().pc;
		if (schedule.reversed) {
			if (schedule.carrier)
				change_carrier(resume_at);
			if (schedule.signal)
				run_handler();
			if (schedule.other_task)
				run_other();
		} else {
			if (schedule.other_task)
				run_other();
			if (schedule.signal)
				run_handler();
			if (schedule.carrier)
				change_carrier(resume_at);
		}
		at->cpu().pc = resume_at;
	}
	require(at->status() == 0 && data_word(region) == stored_value);
	/* The slices that ended inside the pair, a cut on each carrier the task
	 * visits (a mark belongs to the carrier's vCPU state, and the slice a
	 * mark renews ends too, which the schedule then acts on), and the
	 * attempt that completes. */
	const unsigned limit = ticked + (schedule.carrier ? 2U : 1U) + 1U;
	if (at->attempts() > limit)
		std::printf("%s schedule %s: %llu attempts, at most %u "
			    "expected\n",
			    name(isa), label,
			    static_cast<unsigned long long>(at->attempts()),
			    limit);
	require(at->attempts() <= limit,
		"a long pair took more attempts than its slices and one cut");
	std::printf("%s long pair under the schedule %s completes in %llu "
		    "attempts\n",
		    name(isa), label,
		    static_cast<unsigned long long>(at->attempts()));
}

/* A reservation at a site that a store-exclusive marked is what an open
 * reservation was before the bound: a write by another vCPU between the
 * load-exclusive and the store-exclusive, of the value that is there already
 * included, still fails the store-exclusive. Without `learn` the pair is
 * short and the bound never touches it, which is the control. */
void a_write_in_an_exempt_pair_is_noticed(Isa isa, unsigned long generation,
					  bool learn = true)
{
	constexpr std::uint32_t holder_entry = 0x400U;
	constexpr std::uint32_t writer_entry = 0xe00U;
	Region region{generation, code_base};
	write(region, isa, sequence(isa, learn ? 300 : 8, learn ? 150 : 0),
	      holder_entry);
	Units store;
	switch (isa) {
	case Isa::a64:
		store = {a64::str_w6, a64::svc};
		break;
	case Isa::a32:
		store = {0xe580'6000U /* str r6, [r0] */, a32::svc};
		break;
	case Isa::t32:
		store = {0x6006U /* str r6, [r0] */, t32::svc};
		break;
	}
	write(region, isa, store, writer_entry);
	region.put32(data_offset, 0);
	std::atomic<unsigned> turn{0};
	const auto step = [&](unsigned number, auto &&body) {
		const auto until = std::chrono::steady_clock::now() +
				   std::chrono::seconds{20};
		while (turn.load(std::memory_order_acquire) != number) {
			require(std::chrono::steady_clock::now() < until,
				"a vCPU waited for its turn too long");
			std::this_thread::yield();
		}
		body();
		turn.store(number + 1U, std::memory_order_release);
	};
	std::thread holder{[&] {
		const auto owned = std::make_unique<Session>(isa, region, holder_entry);
		auto &session = *owned;
		/* The cut and the store-exclusive after it mark the site. */
		if (learn) {
			require(run_renewing(session, unbounded).reason ==
				uml::cpu::ExitReason::system_call);
			require(session.status() == 1);
			require(arm64::reservation_site_is_long(
					session.cpu().jit_reservation,
					session.site(holder_entry)),
				"the store after the cut did not mark the site");
			session.cpu().pc = session.site(holder_entry);
			uml::runtime::clear_entry_monitor(session.cpu());
		}
		session.begin();
		step(0, [&] {
			(void)session.dispatch();
			require(session.open(),
				"the load-exclusive opened no reservation");
			/* Well past the bound, and still open. */
			std::size_t after = 0;
			while (learn &&
			       after <= 2 * arm64::reservation_bound_instructions) {
				after += session.dispatch().executed;
				require(session.open(),
					"the exempt site was cut");
			}
		});
		step(2, [&] {
			(void)run_to_svc(session);
			require(session.status() == 1,
				"a store-exclusive succeeded after a store to its word");
			require(data_word(region) == 0,
				"the holder's store reached memory");
		});
		session.end();
	}};
	std::thread writer{[&] {
		const auto owned = std::make_unique<Session>(isa, region, writer_entry);
		auto &session = *owned;
		session.begin();
		step(1, [&] {
			(void)run_to_svc(session);
			require(data_word(region) == 0);
		});
		session.end();
	}};
	holder.join();
	writer.join();
	require(active_reservations() == 0);
	std::printf("%s a write in a %s pair is noticed\n", name(isa),
		    learn ? "exempt" : "short");
}

/* The price of marking only at a store-exclusive, pinned: an abandoned
 * reservation is cut again after a tick, however often it ends in one, and
 * its site is never exempt. */
void an_abandoned_site_is_cut_after_a_tick(unsigned long generation)
{
	Region region{generation, code_base};
	write(region, Isa::a64, abandoned(Isa::a64, 200));
	Session session{Isa::a64, region};
	for (unsigned tick = 0; tick < 3; ++tick) {
		require(session.run(unbounded, after_the_cut).reason ==
			uml::cpu::ExitReason::interrupt,
			"an abandoned reservation was not cut");
		require(!session.open() &&
			!arm64::reservation_site_is_long(
				session.cpu().jit_reservation, session.site(0)),
			"a tick after an abandonment exempted its site");
		session.cpu().pc = session.site(0);
	}
	require(active_reservations() == 0);
	std::printf("an abandoned site is cut after a tick\n");
}

/* A CLREX ends the evidence of a cut as it ends the monitor: a
 * store-exclusive that follows (to another word) is not the pair the cut
 * ended, and marks nothing. */
void a_clrex_ends_the_evidence(Isa isa, unsigned long generation)
{
	Region region{generation, code_base};
	write(region, isa, clrex_then_store(isa, 150));
	Session session{isa, region};
	session.use_second_word();
	session.begin();
	bool cut = false;
	for (unsigned count = 0;; ++count) {
		require(count < 4096, "the guest did not reach its SVC");
		const auto result = session.dispatch();
		cut = cut || session.cpu().jit_reservation.cleared;
		if (result.event == EngineEvent::system_call)
			break;
	}
	require(cut, "the bound never cut the reservation");
	require(session.status() == 1, "the store after a CLREX succeeded");
	require(!arm64::reservation_site_is_long(session.cpu().jit_reservation,
						 session.site(0)),
		"a CLREX left the evidence of the cut to a later store");
	session.end();
	std::printf("%s CLREX ends the evidence of a cut\n", name(isa));
}

/* The same for the store-exclusive of a fused run, which runs natively and
 * ends the monitor in generated code. */
void a_fused_run_ends_the_evidence(Isa isa, unsigned long generation)
{
	Region region{generation, code_base};
	write(region, isa, fused_then_store(isa, 150));
	region.put32(data_offset, 0);
	Session session{isa, region};
	session.use_second_word();
	session.begin();
	bool cut = false;
	for (unsigned count = 0;; ++count) {
		require(count < 4096, "the guest did not reach its SVC");
		const auto result = session.dispatch();
		cut = cut || session.cpu().jit_reservation.cleared;
		if (result.event == EngineEvent::system_call)
			break;
	}
	require(cut, "the bound never cut the reservation");
	/* The increment ran natively: it opened no software reservation. */
	require(session.cpu().jit_reservation.site == session.site(0),
		"the pair was not run natively");
	/* Its own store-exclusive may fail (nothing here is to say it must
	 * not); what matters is that the pair ran, and ended the monitor. */
	require(session.cpu().registers[6] == 1,
		"the fused pair did not run");
	require(session.status() == 1, "the store after a fused run succeeded");
	require(!arm64::reservation_site_is_long(session.cpu().jit_reservation,
						 session.site(0)),
		"a fused run left the evidence of the cut to a later store");
	session.end();
	std::printf("%s fused run ends the evidence of a cut\n", name(isa));
}

/* A guest that leaves the entry after every failed store-exclusive and
 * retries the same long pair across entries keeps what it learned: the
 * second attempt completes. A learned site that did not outlive the entry
 * would fail every attempt. */
void a_retry_across_entries_completes(Isa isa, unsigned long generation)
{
	constexpr unsigned body = 200;
	Region region{generation, code_base};
	write(region, isa, retry_loop(isa, body));
	region.put32(data_offset, 0);
	Session session{isa, region};
	/* The instruction after the store-exclusive, where a dispatch ends. */
	const auto after_store = session.site(
		isa == Isa::t32 ? (body + 5U) * 2U : (body + 3U) * 4U);
	session.begin();
	unsigned entries = 1;
	for (unsigned count = 0;; ++count) {
		require(count < 4096,
			"a long pair retried across entries never completed");
		if (session.dispatch().event == EngineEvent::system_call)
			break;
		/* A failed store ends the entry, and the guest comes back with
		 * no monitor. */
		if (session.cpu().pc == after_store && session.status() != 0) {
			session.end();
			uml::runtime::clear_entry_monitor(session.cpu());
			session.begin();
			++entries;
		}
	}
	require(session.status() == 0 && data_word(region) == stored_value);
	require(session.attempts() == 2 && entries == 2,
		"a learned site did not outlive the guest's entries");
	session.end();
	std::printf("%s retry across entries completes\n", name(isa));
}

/* A signal handler that runs a pair of its own inside the window: its
 * success, or its own cut, says nothing about the interrupted site. */
void a_signal_handler_with_a_pair(Isa isa, unsigned long generation)
{
	constexpr std::uint32_t handler = 0xa00U;
	Region region{generation, code_base};
	write(region, isa, retry_loop(isa, 200));
	write(region, isa, sequence(isa, 8), handler);
	region.put32(data_offset, 0);
	Session session{isa, region};
	session.executor().set_single_step(true);
	session.begin();
	const auto outer = session.site(isa == Isa::t32 ? 2U : 4U);
	unsigned count = 0;
	while (!(session.cpu().jit_reservation.cleared && !session.open())) {
		require(++count < 4096, "the bound never cleared");
		(void)session.dispatch();
	}
	require(session.attempts() == 1);
	const auto interrupted = session.cpu().pc;
	session.end();
	/* The signal's entry: the handler's own pair completes, in blocks, not
	 * one instruction a dispatch, which no pair of any length survives. */
	uml::runtime::clear_entry_monitor(session.cpu());
	session.cpu().pc = session.site(handler);
	session.executor().set_single_step(false);
	session.begin();
	(void)run_to_svc(session, 100000);
	require(session.status() == 0, "the handler's pair failed");
	require(data_word(region) == stored_value);
	require(!arm64::reservation_site_is_long(session.cpu().jit_reservation,
						 outer),
		"the handler's pair marked the interrupted site");
	session.end();
	/* Its return resumes the interrupted instruction. */
	uml::runtime::clear_entry_monitor(session.cpu());
	session.cpu().pc = interrupted;
	session.executor().set_single_step(true);
	session.begin();
	(void)run_to_svc(session, 100000);
	require(session.status() == 0);
	require(session.attempts() == 3,
		"a signal handler's pair changed what the loop learned");
	session.end();
	std::printf("%s signal handler with a pair of its own\n", name(isa));
}

/* Three vCPUs: one abandons a reservation on a word and the bound cuts it
 * while a second vCPU holds a live reservation on the same word, and the
 * third stores the value that is already there with a plain store. The
 * second vCPU's store-exclusive must fail: a store to the word is what ends
 * its reservation, whatever the value, and the first vCPU's cut must not
 * have stopped the stores from being tracked. */
void a_cut_leaves_another_vcpus_reservation_tracked(unsigned long generation)
{
	constexpr std::uint32_t holder_entry = 0x400U;
	constexpr std::uint32_t writer_entry = 0x600U;
	Region region{generation, code_base};
	write(region, Isa::a64, abandoned(Isa::a64, 200));
	write(region, Isa::a64, sequence(Isa::a64, 8), holder_entry);
	write(region, Isa::a64, {a64::str_w6, a64::svc}, writer_entry);
	region.put32(data_offset, 0);
	std::atomic<unsigned> turn{0};
	/* A step runs on the thread that owns that vCPU, in order. */
	const auto step = [&](unsigned number, auto &&body) {
		const auto until = std::chrono::steady_clock::now() +
				   std::chrono::seconds{20};
		while (turn.load(std::memory_order_acquire) != number) {
			require(std::chrono::steady_clock::now() < until,
				"a vCPU waited for its turn too long");
			std::this_thread::yield();
		}
		body();
		turn.store(number + 1U, std::memory_order_release);
	};
	/* The holder: opens its reservation first, stores last. */
	std::thread holder{[&] {
		const auto owned =
			std::make_unique<Session>(Isa::a64, region, holder_entry);
		auto &session = *owned;
		session.begin();
		step(0, [&] {
			(void)session.dispatch();
			require(session.open() && active_reservations() == 1);
		});
		step(4, [&] {
			(void)run_to_svc(session);
			require(session.status() == 1,
				"a store-exclusive succeeded after a store to its word");
			require(data_word(region) == 0,
				"the holder's store reached memory");
		});
		session.end();
	}};
	/* The abandoner: its reservation is cut while the holder's stands. */
	std::thread abandoner{[&] {
		const auto owned = std::make_unique<Session>(Isa::a64, region);
		auto &session = *owned;
		session.begin();
		step(1, [&] {
			(void)session.dispatch();
			require(active_reservations() == 2);
		});
		step(2, [&] {
			unsigned count = 0;
			while (session.open()) {
				require(++count < 4096, "the bound never cut");
				(void)session.dispatch();
			}
			require(session.cpu().jit_reservation.cleared);
			require(active_reservations() == 1,
				"the cut ended more than its own registration");
		});
		session.end();
	}};
	/* The writer: stores the value that is there already. */
	std::thread writer{[&] {
		const auto owned =
			std::make_unique<Session>(Isa::a64, region, writer_entry);
		auto &session = *owned;
		session.begin();
		step(3, [&] {
			(void)run_to_svc(session);
			require(data_word(region) == 0);
		});
		session.end();
	}};
	holder.join();
	abandoner.join();
	writer.join();
	require(active_reservations() == 0);
	std::printf("a cut leaves another vCPU's reservation tracked\n");
}

/* The run on a vCPU ends when its executor leaves it for another, and when
 * the executor goes: a clearing by the bound and an ask for a renewal end
 * with the run, as end_execution ends them, so that a vCPU is never left
 * with AOT code out of it, or a renewal asked, by a run that is over. */
void a_run_ends_when_its_vcpu_is_left_or_its_executor_is_gone(
	unsigned long generation)
{
	Region region{generation, code_base};
	write(region, Isa::a64, retry_loop(Isa::a64, 200));
	write(region, Isa::a64, {a64::svc}, 0xb00U);
	region.put32(data_offset, 0);
	const auto vcpu = [&](std::uint32_t entry) {
		arm64::CpuState cpu{};
		cpu.pc = region.base() + entry;
		cpu.registers[1] = region.base() + data_offset;
		cpu.registers[4] = stored_value;
		cpu.tbi_enabled = true;
		return cpu;
	};
	/* Dispatches until `reached` holds of the first vCPU. */
	const auto until = [&](JitExecutor &executor, StaticGuestMemory &memory,
			       arm64::CpuState &cpu, auto &&reached) {
		for (unsigned count = 0; count < 4096 && !reached(); ++count) {
			std::size_t executed = 0;
			(void)executor.run_block(cpu, memory, region.generation(),
						 executed);
		}
		require(reached(), "the guest never reached the state");
	};
	for (const bool store : {false, true}) {
		auto cpu = vcpu(0);
		auto other = vcpu(0xb00U);
		StaticGuestMemory memory;
		const auto reached = [&] {
			return store ? cpu.jit_reservation.renew
				     : cpu.jit_reservation.cleared;
		};
		{
			JitExecutor executor;
			require(executor.begin_execution(region.generation(),
							 cpu.pc));
			until(executor, memory, cpu, reached);
			/* Another vCPU on the same executor: the first is left. */
			std::size_t executed = 0;
			(void)executor.run_block(other, memory, region.generation(),
						 executed);
			require(!cpu.jit_reservation.cleared &&
				!cpu.jit_reservation.renew,
				"a vCPU the executor left kept its clearing");
			executor.end_execution();
		}
		cpu = vcpu(0);
		{
			JitExecutor executor;
			require(executor.begin_execution(region.generation(),
							 cpu.pc));
			until(executor, memory, cpu, reached);
			/* The executor goes with the run under way. */
		}
		require(!cpu.jit_reservation.cleared &&
			!cpu.jit_reservation.renew,
			"a vCPU kept its clearing when its executor was gone");
	}
	std::printf("a run ends when its vCPU is left or its executor is gone\n");
}

/* ---- Progress at the production slice -------------------------------------
 *
 * The cut attempt spends the slice it runs in, and the retry would start in
 * what is left of it: a pair that took more than half a slice then meets the
 * slice's end inside its second attempt, and the rewritten code's charging of
 * the tail that follows can keep it there for good. The store-exclusive that
 * marks a new site ends the run, as a spent budget does (the engine's loop,
 * JitExecutor::renewal_pending), and the retry starts with a fresh slice.
 * These run the engine's own multi-slice loop at the budget the runtime
 * gives (static_guest.cpp), one run per slice, with what the kernel does
 * between them. */

/* The slice the runtime gives a vCPU. */
constexpr std::size_t production_slice = 64U * 1024U;

/* What rewritten code charges: an entry is paid for the instructions it ran
 * and for the unpaid run it may have started with (aot_entry_loop.hpp), so a
 * covered call and its return cost tens of units, not two. The unit engine
 * has no rewritten code, so this entry charges as the rewritten code would,
 * in the cases the AOT entry loop admits it: no monitor open, no cut
 * standing, no vCPU holding a reservation. `Loop` covers the whole of
 * call_pair's loop (35 units to the iteration, as measured on rewritten
 * code), otherwise the return of the callee alone is covered (33). With
 * `Renews` false the ask for a renewal never reaches the loop, which is the
 * engine without the renewal. */
template<bool Renews, bool Loop>
struct Covered final : arm64::detail::A64Entry {
	[[nodiscard]] static std::size_t charge_at(std::uint64_t pc) noexcept
	{
		if constexpr (Loop) {
			switch (pc - code_base) {
			case 3U * 4U:
			case 4U * 4U:
			case callee_offset:
				return 9;
			case 5U * 4U:
				return 8;
			default:
				return 0;
			}
		} else {
			return pc == code_base + callee_offset ? 33 : 0;
		}
	}

	template<typename Executor>
	[[nodiscard]] static EngineEvent run_block(
		Executor &executor, arm64::CpuState &cpu,
		StaticGuestMemory &memory, unsigned long generation,
		std::size_t &instructions)
	{
		const auto charge = charge_at(cpu.pc);
		const bool admitted = charge != 0 && cpu.exclusive_size == 0 &&
			cpu.exclusive_key == 0 && !cpu.jit_reservation.cleared &&
			active_reservations() == 0;
		EngineEvent event;
		if (admitted) {
			executor.set_single_step(true);
			event = executor.run_block(cpu, memory, generation,
						   instructions);
			executor.set_single_step(false);
			require(event == EngineEvent::continued && instructions == 1);
			instructions = charge;
		} else {
			event = executor.run_block(cpu, memory, generation,
						   instructions);
		}
		if constexpr (!Renews)
			cpu.jit_reservation.renew = false;
		return event;
	}
};

/* The plain entry with the ask for a renewal hidden from the loop. */
struct WithoutRenewal final : arm64::detail::A64Entry {
	template<typename Executor>
	[[nodiscard]] static EngineEvent run_block(
		Executor &executor, arm64::CpuState &cpu,
		StaticGuestMemory &memory, unsigned long generation,
		std::size_t &instructions)
	{
		const auto event = executor.run_block(cpu, memory, generation,
						      instructions);
		cpu.jit_reservation.renew = false;
		return event;
	}
};

enum class How { plain, plain_without_renewal, covered,
		 covered_without_renewal, looped, looped_without_renewal };

[[nodiscard]] uml::cpu::ExecutionResult run_how(Session &session, How how,
						std::size_t budget)
{
	switch (how) {
	case How::plain:
		return session.run(budget);
	case How::plain_without_renewal:
		return session.run_as<WithoutRenewal>(budget);
	case How::covered:
		return session.run_as<Covered<true, false>>(budget);
	case How::covered_without_renewal:
		return session.run_as<Covered<false, false>>(budget);
	case How::looped:
		return session.run_as<Covered<true, true>>(budget);
	case How::looped_without_renewal:
		return session.run_as<Covered<false, true>>(budget);
	}
	return {};
}

/* The slices of one task: the first slice's budget (a task that entered the
 * slice part way), whether the task changes carrier at every slice end, and
 * the control that marks the pair's site before the first attempt, which is
 * the code before the bound (it never cuts a marked site). */
struct Slices final {
	std::size_t first{production_slice};
	bool alternate{};
	std::uint32_t marked{};
	/* The slice limit, and the failed stores after which a guest that
	 * yields on a failure is given up. */
	unsigned limit{16};
	unsigned yields{};
	std::uint32_t done_at{};
	std::uint32_t yield_at{};
};

struct Outcome final {
	bool done{};
	unsigned slices{};
	unsigned renewals{};
	unsigned yields{};
	std::uint64_t attempts{};
};

/* Runs a task's slices until its SVC. A guest with `yield_at` leaves at a
 * failed store by a system call that returns zero and goes on; the SVC at
 * `done_at` is its end. */
[[nodiscard]] Outcome run_slices(Isa isa, Region &region, How how,
				 const Slices &plan)
{
	std::array<std::unique_ptr<Session>, 2> carriers{
		std::make_unique<Session>(isa, region),
		std::make_unique<Session>(isa, region)};
	if (plan.marked != 0U) {
		for (auto &carrier : carriers) {
			const auto bit = arm64::reservation_life_detail::filter_bit(
				carrier->site(plan.marked));
			carrier->cpu().jit_reservation.long_sites[bit.word] |=
				bit.mask;
		}
	}
	Session *at = carriers[0].get();
	Outcome out;
	while (out.slices < plan.limit) {
		const auto budget = out.slices == 0 ? plan.first
						    : production_slice;
		++out.slices;
		const auto result = run_how(*at, how, budget);
		if (result.reason == uml::cpu::ExitReason::system_call) {
			if (plan.yield_at != 0U &&
			    at->cpu().pc == region.base() + plan.yield_at) {
				++out.yields;
				at->cpu().registers[0] = 0;
				if (out.yields >= plan.yields)
					break;
				continue;
			}
			out.done = at->status() == 0 &&
				   data_word(region) == stored_value;
			break;
		}
		require(result.reason == uml::cpu::ExitReason::instruction_budget,
			"a slice ended other than by its budget");
		if (result.retired_instructions < budget)
			++out.renewals;
		if (plan.alternate) {
			Session *to = at == carriers[0].get() ? carriers[1].get()
							       : carriers[0].get();
			move_task(*at, *to);
			at = to;
		}
	}
	out.attempts = at->attempts();
	return out;
}

/* A load-exclusive, a counted loop of two instructions and a store-exclusive
 * that retries while it failed: the pair is 2 * `iterations` instructions
 * long. The registers are free ones (x9, r9, r7). */
[[nodiscard]] Units counted_pair(Isa isa, unsigned n)
{
	switch (isa) {
	case Isa::a64:
		return {a64::attempt, a64::ldxr, 0xd280'0009U | (n << 5),
			0x5100'0529U, a64::cbnz_w(9, -1), a64::stxr,
			a64::cbnz_w(5, -6), a64::svc};
	case Isa::a32:
		return {a32::attempt, a32::ldrex,
			0xe300'9000U | ((n >> 12) << 16) | (n & 0xfffU),
			0xe259'9001U, a32::branch(a32::ne, 4, 3), a32::strex,
			a32::cmp_r3, a32::branch(a32::ne, 7, 0), a32::svc};
	case Isa::t32:
		return {t32::attempt, t32::ldrex_1, t32::ldrex_2,
			0xf240U | (((n >> 11) & 1U) << 10) | ((n >> 12) & 0xfU),
			(((n >> 8) & 7U) << 12) | (7U << 8) | (n & 0xffU),
			0x3f01U, t32::conditional(1, 6, 5), t32::strex_1,
			t32::strex_2, t32::cmp_r3, t32::conditional(1, 10, 0),
			t32::svc};
	}
	return {};
}

/* A load-exclusive, `iterations` calls of a callee that returns at once, and
 * a store-exclusive that retries (A64): four instructions to the iteration,
 * the callee's return covered. */
[[nodiscard]] Units call_pair(unsigned n)
{
	return {a64::attempt, a64::ldxr, 0xd280'0008U | (n << 5),
		a64::bl(static_cast<int>(callee_offset / 4U) - 3),
		0x5100'0508U, a64::cbnz_w(8, -2), a64::stxr,
		a64::cbnz_w(5, -7), a64::svc};
}

/* A pair longer than half a slice, in every ISA, through the engine's loop
 * with no rewritten code: the cut attempt spends the slice, the store that
 * marks the site renews it, and the second attempt completes (a carrier that
 * has not learned the site cuts once more). */
void a_pair_over_half_a_slice_completes_in_two_attempts(
	Isa isa, bool alternate, unsigned long generation)
{
	Region region{generation, code_base};
	write(region, isa, counted_pair(isa, 20000));
	region.put32(data_offset, 0);
	const auto out = run_slices(isa, region, How::plain,
				    {.alternate = alternate});
	const unsigned expected = alternate ? 3U : 2U;
	std::printf("%s a pair of 40,000 instructions at %zu%s: %u attempts, "
		    "%u slices, %u renewals\n",
		    name(isa), production_slice,
		    alternate ? " on two carriers" : "", unsigned(out.attempts),
		    out.slices, out.renewals);
	require(out.done, "the pair never completed");
	require(out.attempts == expected && out.renewals == expected - 1U &&
		out.slices == expected,
		"the retry of a cut pair did not start with a fresh slice");
}

/* The reviewers' seven cases of a pair that calls into rewritten code, and
 * a two-carrier case that every backend needs the renewal for, `first` being
 * the budget of the slice the task entered the pair in: without the renewal
 * the retry starts in a depleted slice, and the tail after its end is charged
 * as rewritten code charges it. */
struct CallCase final {
	const char *name;
	unsigned iterations;
	std::size_t first;
	bool alternate;
};

void a_call_pair_completes_at_the_production_slice(const CallCase &c,
						   unsigned long generation)
{
	const auto run = [&](unsigned long gen, How how, std::uint32_t marked) {
		Region region{gen, code_base};
		write(region, Isa::a64, call_pair(c.iterations));
		write(region, Isa::a64, callee(Isa::a64, 0), callee_offset);
		region.put32(data_offset, 0);
		return run_slices(Isa::a64, region, how,
				  {.first = c.first, .alternate = c.alternate,
				   .marked = marked, .limit = 24});
	};
	/* The code before the bound, which never cut: a marked site. */
	const auto old = run(generation, How::looped, 4U);
	/* The bound without the renewal, and as it is. */
	const auto before = run(generation + 1U,
				How::looped_without_renewal, 0U);
	const auto after = run(generation + 2U, How::looped, 0U);
	std::printf("%s: attempts old tree %llu, without the renewal %s%llu "
		    "(%u slices), with it %llu (%u slices, %u renewals)\n",
		    c.name, static_cast<unsigned long long>(old.attempts),
		    before.done ? "" : "not completed after ",
		    static_cast<unsigned long long>(before.attempts),
		    before.slices, static_cast<unsigned long long>(after.attempts),
		    after.slices, after.renewals);
	require(old.done && old.attempts == 1 && old.slices == 1,
		"the control (a marked site) did not complete at once");
	require(!before.done || before.attempts > after.attempts,
		"the case needs no renewal: it is no case");
	const unsigned expected = c.alternate ? 3U : 2U;
	require(after.done && after.attempts == expected &&
		after.renewals == expected - 1U && after.slices == expected,
		"the retry of a cut pair did not start with a fresh slice");
}

/* The failure path of a guest: yield and back off, then retry the same pair.
 * ... */
constexpr std::uint32_t backoff_done_at = 8U * 4U;
constexpr std::uint32_t backoff_yield_at = 10U * 4U;

[[nodiscard]] Units backoff_pair(unsigned pair, unsigned backoff)
{
	return {a64::attempt, a64::ldxr, 0xd280'0009U | (pair << 5),
		0x5100'0529U, a64::cbnz_w(9, -1), a64::stxr,
		a64::cbnz_w(5, 2), a64::svc, 0xd280'0f88U /* mov x8, #124 */,
		a64::svc, 0xd280'0009U | (backoff << 5), 0x5100'0529U,
		a64::cbnz_w(9, -1), 0x1400'0000U | signed_field(-13, 26)};
}

/* A guest that backs off for 60,000 instructions after a failed store and
 * then runs a pair of 20,000 retires about 80,000 instructions from one
 * failed store to the next: no slice holds the retry path and its pair, so
 * the guest only ever completed on its first try, and the renewal cannot
 * change that. The limit, pinned. */
void a_pair_that_cannot_fit_its_retry_path_is_the_limit(
	unsigned long generation)
{
	const auto run = [&](unsigned long gen, How how, std::uint32_t marked) {
		Region region{gen, code_base};
		write(region, Isa::a64, backoff_pair(10000, 30000));
		region.put32(data_offset, 0);
		return run_slices(Isa::a64, region, how, {
			.marked = marked, .limit = 400, .yields = 40,
			.done_at = backoff_done_at, .yield_at = backoff_yield_at});
	};
	const auto old = run(generation, How::covered, 4U);
	const auto before = run(generation + 1U, How::covered_without_renewal, 0U);
	const auto after = run(generation + 2U, How::covered, 0U);
	std::printf("backoff 60,000 after a pair of 20,000: old tree done at "
		    "attempt %llu, without the renewal %u failed stores and %s, "
		    "with it %u and %s\n",
		    static_cast<unsigned long long>(old.attempts), before.yields,
		    before.done ? "done" : "not done", after.yields,
		    after.done ? "done" : "not done");
	require(old.done && old.attempts == 1,
		"the control (a marked site) did not complete at once");
	require(!before.done && before.yields == 40,
		"the renewal is not what keeps this guest from completing");
	require(!after.done && after.yields == 40,
		"the limit changed: a guest whose retry path cannot fit its "
		"pair now completes, or fails in another way");
}

/* A load-exclusive, six untaken conditional branches and a store-exclusive;
 * on a failed store a yield and a backoff of `backoff` instructions (from the
 * yield's return to the load-exclusive), then the same pair again. */
[[nodiscard]] Units retry_loop(unsigned backoff)
{
	const unsigned padding = (backoff - 3U) % 2U;
	const unsigned iterations = (backoff - 3U - padding) / 2U;
	Units words{a64::attempt, a64::ldxr};
	for (unsigned branch = 0; branch < 6; ++branch)
		words.push_back(a64::cbnz_w(10, 1));
	words.push_back(a64::stxr);
	words.push_back(a64::cbnz_w(5, 2));
	words.push_back(a64::svc);
	words.push_back(0xd280'0f88U);  // mov x8, #124
	words.push_back(a64::svc);      // the yield
	words.push_back(0xd280'0009U | (iterations << 5));
	if (padding != 0U)
		words.push_back(0xd503'201fU);  // nop
	words.push_back(0x5100'0529U);  // sub w9, w9, #1
	words.push_back(a64::cbnz_w(9, -1));
	words.push_back(0x1400'0000U |
			signed_field(-static_cast<int>(words.size()), 26));
	return words;
}

constexpr std::uint32_t retry_loop_yield_at = 13U * 4U;

/* A retry loop whose backoff leaves the slice's last instructions inside the
 * pair (the slice is 65,536; at 65,532 four remain: the load-exclusive and
 * three branches) meets the entry that clears the monitor at every retry, if
 * its first store fails. The default backend ages the reservation by its own
 * units, and the six branches are one of them, so the first store does not
 * fail and the guest completes at its first attempt at every backoff around
 * the slice. (The legacy backend's cold run ends a dispatch at each branch,
 * ages the reservation past the bound, fails the first store and then never
 * completes at 65,529 to 65,535, which is the limit that the reservation
 * life states: it is not asserted here.) */
void a_retry_loop_with_a_backoff_around_the_slice_completes(
	unsigned long generation)
{
	for (unsigned backoff = 65520U; backoff <= 65544U; ++backoff) {
		Region region{generation++, code_base};
		write(region, Isa::a64, retry_loop(backoff));
		region.put32(data_offset, 0);
		const auto out = run_slices(Isa::a64, region, How::plain, {
			.limit = 400, .yields = 40,
			.yield_at = retry_loop_yield_at});
		if (!out.done || out.attempts != 1U)
			std::fprintf(stderr, "backoff %u: %s after %llu attempts "
				     "(%u failed stores)\n", backoff,
				     out.done ? "done" : "not done",
				     static_cast<unsigned long long>(out.attempts),
				     out.yields);
		require(out.done && out.attempts == 1U && out.yields == 0U,
			"a retry loop around the slice did not complete at its "
			"first attempt");
	}
}

/* A peer vCPU on its own thread whose reservation is held (opened and left
 * alone) or abandoned and cut by the bound, while `body` runs. */
enum class Peer { none, holds, cut };

constexpr std::uint32_t peer_entry = 0xc00U;

template<typename Body>
void with_peer(Region &region, Peer peer, Body &&body)
{
	if (peer == Peer::none) {
		body();
		return;
	}
	std::atomic<unsigned> state{0};
	const auto wait_for = [&](unsigned wanted) {
		const auto until = std::chrono::steady_clock::now() +
				   std::chrono::seconds{20};
		while (state.load(std::memory_order_acquire) != wanted) {
			require(std::chrono::steady_clock::now() < until,
				"a vCPU waited for its turn too long");
			std::this_thread::yield();
		}
	};
	std::thread vcpu{[&] {
		const auto owned =
			std::make_unique<Session>(Isa::a64, region, peer_entry);
		auto &session = *owned;
		/* Another word than the task's. */
		session.cpu().registers[1] += 64U;
		session.begin();
		if (peer == Peer::holds) {
			(void)session.dispatch();
			require(session.open(),
				"the load-exclusive opened no reservation");
		} else {
			unsigned count = 0;
			while (!session.cpu().jit_reservation.cleared) {
				require(++count < 4096, "the bound never cut");
				(void)session.dispatch();
			}
		}
		state.store(1, std::memory_order_release);
		wait_for(2);
		session.end();
	}};
	wait_for(1);
	require(active_reservations() == (peer == Peer::holds ? 1U : 0U));
	body();
	state.store(2, std::memory_order_release);
	vcpu.join();
	require(active_reservations() == 0);
}

/* A guest that makes 1,620 calls into covered code, 56,700 units when
 * rewritten code is admitted and 5,000 when it is not, and then a pair of
 * 20,000 instructions. */
constexpr std::uint32_t calls_done_at = 13U * 4U;
constexpr std::uint32_t calls_yield_at = 15U * 4U;

[[nodiscard]] Units calls_before_the_pair(unsigned pair)
{
	return {0xd280'0008U | (810U << 5),
		a64::bl(static_cast<int>(callee_offset / 4U) - 1),
		a64::bl(static_cast<int>(callee_offset / 4U) - 2),
		0x5100'0508U, a64::cbnz_w(8, -3), a64::attempt, a64::ldxr,
		0xd280'0009U | (pair << 5), 0x5100'0529U, a64::cbnz_w(9, -1),
		a64::stxr, a64::cbnz_w(5, 2), a64::svc,
		0xd280'0f88U /* mov x8, #124 */, a64::svc,
		0x1400'0000U | signed_field(-15, 26)};
}

/* The second reviewer's shape: another vCPU's reservation, which held
 * rewritten code out of the guest's calls, is cut, so that the calls before
 * the pair cost 56,700 and the pair cannot follow them in one slice. What
 * the peer did to the budget the guest has before its pair is no more than
 * rewritten code's charging; the guest's own retry path never fits a pair
 * into one slice once the peer does not hold the code out, with the bound
 * or without it (the last case): the same limit as the backoff. While the
 * peer's reservation stands, the renewal completes it at the second attempt
 * as the old tree did at the first. */
void a_peers_cut_changes_the_budget_before_a_pair(unsigned long generation)
{
	const auto run = [&](unsigned long gen, Peer peer, std::uint32_t marked,
			     How how = How::covered) {
		Region region{gen, code_base};
		write(region, Isa::a64, calls_before_the_pair(10000));
		write(region, Isa::a64, callee(Isa::a64, 0), callee_offset);
		write(region, Isa::a64, abandoned(Isa::a64, 200), peer_entry);
		region.put32(data_offset, 0);
		Outcome out;
		with_peer(region, peer, [&] {
			out = run_slices(Isa::a64, region, how, {
				.marked = marked, .limit = 400, .yields = 40,
				.done_at = calls_done_at,
				.yield_at = calls_yield_at});
		});
		return out;
	};
	/* constexpr offsets: the LDXR is the seventh word of the program. */
	const auto old = run(generation, Peer::holds, 6U * 4U);
	const auto held = run(generation + 1U, Peer::holds, 0U);
	const auto cut = run(generation + 2U, Peer::cut, 0U);
	const auto cut_before = run(generation + 4U, Peer::cut, 0U,
				    How::covered_without_renewal);
	const auto alone = run(generation + 3U, Peer::none, 6U * 4U);
	std::printf("1,620 calls before a pair of 20,000: held peer, old "
		    "tree: attempt %llu; held peer, now: attempt %llu; peer "
		    "cut, now: %u failed stores, %s; no peer, old tree: %u "
		    "failed stores, %s\n",
		    static_cast<unsigned long long>(old.attempts),
		    static_cast<unsigned long long>(held.attempts), cut.yields,
		    cut.done ? "done" : "not done", alone.yields,
		    alone.done ? "done" : "not done");
	require(old.done && old.attempts == 1,
		"the old tree's completion with a peer holding the code out");
	require(held.done && held.attempts == 2,
		"a held peer: the renewal did not complete at the second attempt");
	require(!cut_before.done && cut_before.yields == 40,
		"the renewal is not what keeps this guest from completing");
	require(!cut.done && cut.yields == 40 && !alone.done &&
		alone.yields == 40,
		"the limit changed: a guest whose retry path cannot fit its "
		"pair now completes, or fails in another way");
}

/* A guest that loads at a different site on each attempt, round a ring of
 * 33 sites of which the 33rd shares a bit of the filter with the first: each
 * of the first 32 costs a failed attempt and, with the renewal, one early
 * end of the slice; the 33rd is marked already and completes. The cost is
 * bounded by the filter: 256 bits, so at most 256 failed attempts and slice
 * ends in a vCPU's life. */
void rotating_sites_are_bounded_by_the_filter(unsigned long generation)
{
	Region region{generation, code_base};
	using arm64::reservation_life_detail::filter_bit;
	const auto bit_of = [](unsigned offset) {
		const auto bit = filter_bit(code_base + offset + 4U);
		return bit.word * 64U + std::countr_zero(bit.mask);
	};
	std::array<bool, 256> used{};
	std::vector<unsigned> sites;
	for (unsigned at = 0; sites.size() < 33 && at + 32U < data_offset;
	     at += 4U) {
		const auto bit = bit_of(at);
		if (sites.size() == 32 ? bit != bit_of(sites[0]) : used[bit])
			continue;
		sites.push_back(at);
		used[bit] = true;
		at += 28U;
	}
	require(sites.size() == 33, "no ring of 33 sites was found");
	for (unsigned index = 0; index < sites.size(); ++index) {
		Units units{a64::attempt, a64::ldxr, 0xd280'0009U | (500U << 5),
			    0x5100'0529U, a64::cbnz_w(9, -1), a64::stxr};
		units.push_back(a64::cbnz_w(
			5, static_cast<int>(sites[(index + 1) % sites.size()]) / 4 -
				   static_cast<int>(sites[index]) / 4 - 6));
		units.push_back(a64::svc);
		write(region, Isa::a64, units, sites[index]);
	}
	region.put32(data_offset, 0);
	/* The ring starts at its first site, which the control marks. */
	constexpr unsigned limit = 64;
	const auto run = [&](std::uint32_t marked, How how) {
		std::array<std::unique_ptr<Session>, 1> one{
			std::make_unique<Session>(Isa::a64, region, sites[0])};
		auto &session = *one[0];
		if (marked != 0U) {
			const auto bit = filter_bit(session.site(marked));
			session.cpu().jit_reservation.long_sites[bit.word] |=
				bit.mask;
		}
		region.put32(data_offset, 0);
		Outcome out;
		while (out.slices < limit) {
			++out.slices;
			const auto result = run_how(session, how, production_slice);
			if (result.reason == uml::cpu::ExitReason::system_call) {
				out.done = data_word(region) == stored_value;
				break;
			}
			require(result.reason ==
				uml::cpu::ExitReason::instruction_budget);
			++out.renewals;
		}
		out.attempts = session.attempts();
		return out;
	};
	const auto old = run(sites[0] + 4U, How::plain);
	const auto before = run(0U, How::plain_without_renewal);
	const auto after = run(0U, How::plain);
	std::printf("a ring of 33 sites over 32 filter bits: old tree %llu "
		    "attempts, without the renewal %llu attempts and %u slice "
		    "ends, with it %llu attempts and %u slice ends\n",
		    static_cast<unsigned long long>(old.attempts),
		    static_cast<unsigned long long>(before.attempts),
		    before.renewals, static_cast<unsigned long long>(after.attempts),
		    after.renewals);
	require(old.done && old.attempts == 1 && old.renewals == 0);
	require(before.done && before.attempts == 33 && before.renewals == 0);
	require(after.done && after.attempts == 33 && after.renewals == 32,
		"a new site no longer costs one failed attempt and one renewal");
}

/* The tests at the production slice, in a fixed order; `which` is the
 * number of the one to run, or 0 for all of them. */
void production_slice_tests(unsigned long &generation, unsigned which)
{
	unsigned item = 0;
	const auto selected = [&] {
		++item;
		return which == 0 || which == item;
	};
	for (const auto isa : {Isa::a64, Isa::a32, Isa::t32})
		for (const bool alternate : {false, true}) {
			generation++;
			if (selected())
				a_pair_over_half_a_slice_completes_in_two_attempts(
					isa, alternate, generation);
		}
	for (const CallCase &c : {
		     CallCase{"N=9200, a fresh slice", 9200, production_slice, false},
		     CallCase{"N=14000, a fresh slice", 14000, production_slice, false},
		     CallCase{"N=15000, a fresh slice", 15000, production_slice, false},
		     CallCase{"N=9200, two carriers", 9200, production_slice, true},
		     CallCase{"N=14000, two carriers", 14000, production_slice, true},
		     CallCase{"N=2800, first slice 12500", 2800, 12500, false},
		     CallCase{"N=2800, first slice 14000", 2800, 14000, false},
		     CallCase{"N=2800, first slice 15000", 2800, 15000, false}}) {
		generation += 3;
		if (selected())
			a_call_pair_completes_at_the_production_slice(c, generation);
	}
	generation += 3;
	if (selected())
		a_pair_that_cannot_fit_its_retry_path_is_the_limit(generation);
	generation += 30;
	if (selected())
		a_retry_loop_with_a_backoff_around_the_slice_completes(generation);
	generation += 5;
	if (selected())
		a_peers_cut_changes_the_budget_before_a_pair(generation);
	generation += 1;
	if (selected())
		rotating_sites_are_bounded_by_the_filter(generation);
	generation += 1;
	if (selected())
		a_run_ends_when_its_vcpu_is_left_or_its_executor_is_gone(
			generation);
}

} // namespace

/* With any argument the rule's own test is skipped, so that a change to the
 * rule shows in the executor's tests as well. With `slice` and a number only
 * that one of the tests at the production slice runs (a mutation's check
 * that each of them fails). */
int main(int argc, char **argv)
{
	const uml::testing::RuntimeTestRoute runtime_route;
	constexpr std::size_t mib = std::size_t{1024} * 1024U;
	require(arm64::set_jit_cache_budget(4U * 256U * mib, 4));
	unsigned long generation = 0x30a4'2000UL;
	if (argc >= 2 && std::string_view{argv[1]} == "slice") {
		production_slice_tests(
			generation,
			argc >= 3 ? static_cast<unsigned>(std::atoi(argv[2])) : 0U);
		return 0;
	}
	if (argc < 2)
		the_rule_at_its_edges();
	single_steps_count_dispatches(generation++);
	exactly_the_bound_stays(generation++);
	the_recursive_lock_takes_its_lock(generation++);
	for (const auto isa : {Isa::a64, Isa::a32, Isa::t32}) {
		an_abandoned_reservation_is_cleared(isa, generation++);
		a_short_sequence_completes(isa, generation++);
		a_cleared_store_exclusive_fails(isa, generation++);
		a_long_sequence_completes(isa, 100, generation++);
		abandonment_is_cut_every_time(isa, generation++);
		a_signal_inside_the_window(isa, generation++);
		for (const auto tick : {Tick::interrupt, Tick::budget})
			for (const auto where :
			     {Where::before_the_cut, Where::after_the_cut})
				a_tick_inside_the_pair_is_no_evidence(
					isa, tick, where, generation++);
		for (unsigned bits = 0; bits < 128; ++bits) {
			const Schedule schedule{
				.other_task = (bits & 1U) != 0U,
				.signal = (bits & 2U) != 0U,
				.carrier = (bits & 4U) != 0U,
				.early = (bits & 8U) != 0U,
				.budget = (bits & 16U) != 0U,
				.reversed = (bits & 32U) != 0U,
				.twice = (bits & 64U) != 0U};
			const auto kinds = (schedule.other_task ? 1U : 0U) +
					   (schedule.signal ? 1U : 0U) +
					   (schedule.carrier ? 1U : 0U);
			/* One thing between the slices has no order. */
			if (schedule.reversed && kinds < 2U)
				continue;
			a_long_pair_completes_under_every_schedule(
				isa, schedule, generation++);
		}
		a_write_in_an_exempt_pair_is_noticed(isa, generation++, false);
		a_write_in_an_exempt_pair_is_noticed(isa, generation++);
		a_clrex_ends_the_evidence(isa, generation++);
		a_retry_across_entries_completes(isa, generation++);
		a_signal_handler_with_a_pair(isa, generation++);
	}
	for (const auto isa : {Isa::a64, Isa::a32})
		a_fused_run_ends_the_evidence(isa, generation++);
	an_abandoned_site_is_cut_after_a_tick(generation++);
	a_long_sequence_completes(Isa::a64, 1500, generation++);
	for (const auto isa : {Isa::a64, Isa::a32}) {
		a_call_between_load_and_store(isa, 3, 1, generation++);
		a_call_between_load_and_store(isa, 150, 2, generation++);
	}
	an_exit_does_not_carry_an_age(generation++);
	an_entry_clear_marks_nothing(generation++);
	a_clearing_does_not_outlive_its_run(generation++);
	contending_vcpus_exclude_each_other(generation++);
	a_cut_leaves_another_vcpus_reservation_tracked(generation++);
	production_slice_tests(generation, 0);
	return 0;
}
