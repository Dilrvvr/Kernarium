// SPDX-License-Identifier: GPL-2.0-or-later
//
// The measurement build's counters (cpu/arm64/jit/jit_measurement.hpp): the
// line sums every live executor's counters with those of the executors that
// have gone, names each counter and every number the phone gate reads, and
// reports a line that did not fit as the capacity; and the shadows of the table
// of indirect targets (cpu/arm64/jit/v2/v2_probe_shadow.hpp).

#include "cpu/arm64/jit/jit_measurement.hpp"
#include "cpu/arm64/jit/v2/v2_indirect.hpp"
#include "cpu/arm64/jit/v2/v2_probe_shadow.hpp"
#include "require.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <pthread.h>
#include <sstream>
#include <string>
#include <thread>
#include <fcntl.h>
#include <unistd.h>

#if !UML_JIT_MEASUREMENT
#error "this test is built with the measurement counters on"
#endif

namespace {

namespace arm64 = ::uml::cpu::arm64;

using uml::testing::require;

std::atomic<int> sigusr1_handled{0};

void count_sigusr1(int, siginfo_t *, void *) { ++sigusr1_handled; }

[[nodiscard]] std::string line(const char *tag = "test") {
	std::array<char, 8192> text{};
	const auto used = arm64::format_jit_measurement(
		text.data(), text.size(), tag, 1234U, 0U);
	require(used > 0 && used < text.size(), "the line did not fit");
	return {text.data(), used};
}

[[nodiscard]] bool has(const std::string &text, const char *needle) {
	return text.find(needle) != std::string::npos;
}

[[nodiscard]] bool same_action(const struct sigaction &a,
			       const struct sigaction &b)
{
	return a.sa_handler == b.sa_handler && a.sa_flags == b.sa_flags &&
	       std::memcmp(&a.sa_mask, &b.sa_mask, sizeof(a.sa_mask)) == 0;
}

/* The executors the registry has seen so far (the snapshot row runs first, so
 * that the reporter starts under the signal's own action). */
struct Seen final {
	unsigned live{};
	unsigned created{};
};

[[nodiscard]] Seen seen()
{
	Seen result;
	const auto text = line();
	const auto at = text.find(" live=");
	require(at != std::string::npos &&
		std::sscanf(text.c_str() + at, " live=%u created=%u",
			    &result.live, &result.created) == 2,
		"the line's header could not be read");
	return result;
}

[[nodiscard]] std::string header(const char *tag, unsigned live, unsigned created)
{
	return std::string{"JITMEAS "} + tag + " wall=1234 up_ns=0 live=" +
	       std::to_string(live) + " created=" + std::to_string(created) + " ";
}

void the_line_sums_live_and_retired_executors()
{
	const auto base = seen();
	arm64::JitMeasurement first{};
	arm64::JitMeasurement second{};
	first.retired_v2 = 5;
	first.v2_dispatches = 2;
	first.arena_resets = 1;
	first.a32_retired = 13;
	first.a32_end_system_call = 2;
	first.a64_mode[2] = {.entries = 3, .steps = 2};
	second.retired_v2 = 7;
	second.a32_retired = 17;
	second.a32_end_fault = 1;
	second.a64_mode[2] = {.entries = 4, .insert_refused = 1};
	second.a64_mode[0] = {.entries = 1, .traps = 1};
	arm64::register_jit_measurement(&first);
	arm64::register_jit_measurement(&second);
	auto text = line();
	require(has(text, header("test", base.live + 2, base.created + 2).c_str()),
		"the line's header");
	require(has(text, " retired_v2=12 "), "the retired counts are summed");
	require(has(text, " v2_dispatches=2 "), "the other executor's counter");
	require(has(text, " a32_retired=30 ") &&
		has(text, " a32_end_system_call=2 ") && has(text, " a32_end_fault=1 "),
		"mixed executor AArch32 retirement and exits are not reported separately");
	require(has(text, " arena_resets=1 "), "a reset count");
	require(has(text, " mode2_entries=7 mode2_insert_refused=1 mode2_steps=2 "),
		"the ZA-only measurements");
	require(has(text, " mode0_traps=1 "), "the trapped FP path");
	/* An executor that has gone keeps its counts in the sum, and counts
	 * nothing after it has. */
	arm64::unregister_jit_measurement(&first);
	first.retired_v2 = 1000;
	first.a32_retired = 1000;
	text = line();
	require(has(text, (" live=" + std::to_string(base.live + 1) + " created=" +
			   std::to_string(base.created + 2) + " ").c_str()),
		"the live executors after one has gone");
	require(has(text, " retired_v2=12 "),
		"the gone executor's counts are kept and no more are added");
	require(has(text, " a32_retired=30 ") &&
		has(text, " a32_end_system_call=2 ") && has(text, " a32_end_fault=1 "),
		"retiring a v2 executor lost its AArch32 measurement");
	require(has(text, " compile_ns_v2=0"),
		"the compile times close the line");
	arm64::unregister_jit_measurement(&second);
	text = line("final");
	require(has(text, "JITMEAS final ") &&
		has(text, (" live=" + std::to_string(base.live) + " created=" +
			   std::to_string(base.created + 2) + " ").c_str()),
		"the tag and the empty registry");
	require(has(text, " mode2_entries=7 "), "the retired ZA-only measurements");
}

void every_counter_is_named_in_the_line()
{
	const auto text = line();
#define UML_JIT_MEASUREMENT_NAMED(name)                                        \
	require(has(text, " " #name "="), "a counter missing from the line: " #name);
	UML_JIT_MEASUREMENT_FIELDS(UML_JIT_MEASUREMENT_NAMED)
#undef UML_JIT_MEASUREMENT_NAMED
}

/* A compile that hands a word over counts it by the class of that word: the
 * words v2 lowers to cover the gap are the ones the classes name. */
void a_handed_over_word_is_counted_by_its_class()
{
	using Class = arm64::V2DeclineClass;
	struct Row final {
		std::uint32_t word;
		Class expected;
	};
	constexpr std::array<Row, 20> rows{{
		{0xd400'0001U, Class::svc},     /* svc #0 */
		{0xd41f'ffe1U, Class::svc},     /* svc #0xffff */
		{0xd420'0000U, Class::brk},     /* brk #0 */
		{0xd43f'ffe0U, Class::brk},     /* brk #0xffff */
		{0x1ac0'4000U, Class::crc32},   /* crc32b w0, w0, w0 */
		{0x9ac3'4c41U, Class::crc32},   /* crc32x w1, w2, x3 */
		{0xd50b'7520U, Class::ic_ivau}, /* ic ivau, x0 */
		{0xd50b'753fU, Class::ic_ivau}, /* ic ivau, xzr */
		{0x1901'0440U, Class::mops},    /* cpyfp [x0]!, [x1]!, x2! */
		{0x1941'0440U, Class::mops},    /* cpyfm */
		{0x1981'0440U, Class::mops},    /* cpyfe */
		{0x19c1'0440U, Class::mops},    /* setp [x0]!, x2!, x1 */
		{0xd53b'4200U, Class::nzcv},    /* mrs x0, nzcv */
		{0xd51b'421fU, Class::nzcv},    /* msr nzcv, xzr */
		{0xd50b'7b20U, Class::dc_clean}, /* dc cvau, x0 */
		{0xd50b'7a21U, Class::dc_clean}, /* dc cvac, x1 */
		{0xd50b'7e3fU, Class::dc_clean}, /* dc civac, xzr */
		{0xd50b'7420U, Class::other},   /* dc zva, x0 */
		{0xd400'0002U, Class::other},   /* hvc */
		{0xd503'3f5fU, Class::other},   /* clrex */
	}};
	for (const auto &row : rows)
		require(arm64::classify_v2_decline(row.word) == row.expected,
			"a word is classed as the word it is");
	arm64::JitMeasurement counters{};
	for (const auto &row : rows)
		arm64::count_v2_decline(counters, row.word);
	require(counters.v2_decline_svc == 2 && counters.v2_decline_brk == 2 &&
			counters.v2_decline_crc32 == 2 &&
			counters.v2_decline_ic_ivau == 2 &&
			counters.v2_decline_mops == 4 && counters.v2_decline_nzcv == 2 &&
			counters.v2_decline_dc_clean == 3 && counters.v2_decline_other == 3,
		"each class counts its own words");
	require(counters.v2_dispatches == 0,
		"a decline is not a dispatch");
}

/* The host's count of what the process retired closes the line, for a run
 * whose time depends on the load of the machine: the instructions and cycles
 * its threads counted, and its user and system time. */
void the_line_carries_the_instructions_the_host_counted()
{
	const auto text = line();
	require(has(text, " ru_insns=") && has(text, " ru_cycles=") &&
			has(text, " ru_user_ns=") && has(text, " ru_sys_ns="),
		"the host's counts are missing from the line");
	const auto at = text.find(" ru_insns=");
	require(std::strtoull(text.c_str() + at + 10, nullptr, 10) > 0,
		"this process has retired instructions");
}

/* The guest kernel wakes a vCPU with SIGUSR1, through a handler it installs
 * on the alternate stack and without SA_RESTART. The handler is installed
 * before the first executor is registered (main), which is what starts the
 * reporter. */
void install_a_sigusr1_handler_like_the_kernels()
{
	struct sigaction wanted{};
	wanted.sa_sigaction = &count_sigusr1;
	wanted.sa_flags = SA_SIGINFO | SA_ONSTACK;
	sigemptyset(&wanted.sa_mask);
	require(::sigaction(SIGUSR1, &wanted, nullptr) == 0, "no handler");
	require(::pthread_kill(::pthread_self(), SIGUSR1) == 0 &&
			sigusr1_handled.load() == 1,
		"the handler does not run before the reporter");
}

/* The signal actions as they were before the first executor was registered
 * (main), which is what starts the reporter. */
struct SignalAction final {
	bool read{};
	struct sigaction action {};
};
std::array<SignalAction, NSIG> actions_before{};

void remember_every_signal_action()
{
	for (int number = 1; number < NSIG; ++number)
		actions_before[static_cast<std::size_t>(number)].read =
			::sigaction(number, nullptr,
				    &actions_before[static_cast<std::size_t>(number)]
					     .action) == 0;
}

/* The reporter starts with the first executor and changes no signal's action:
 * the guest kernel installs its own (SIGUSR1 wakes a vCPU), and a handler of
 * the reporter's, or an action it set aside and restored, would be one more
 * for it to replace or to hit. Every signal's handler, mask and flags are
 * those found before the reporter started, whatever the process installed
 * itself (the SIGUSR1 handler of this test). */
void the_reporter_takes_no_signal()
{
	arm64::JitMeasurement counters{};
	arm64::register_jit_measurement(&counters);
	for (int number = 1; number < NSIG; ++number) {
		const auto &before = actions_before[static_cast<std::size_t>(number)];
		struct sigaction now {};
		if (!before.read || ::sigaction(number, nullptr, &now) != 0)
			continue;
		require(same_action(before.action, now),
			"the reporter changed a signal's action");
	}
	arm64::unregister_jit_measurement(&counters);
}

/* A thread-directed SIGUSR1 must reach the kernel-style handler after the
 * reporter starts as before: this row, the last, finds the handler, its flags
 * and its delivery as they were. */
void the_reporter_left_the_sigusr1_handler_alone()
{
	struct sigaction now{};
	require(::sigaction(SIGUSR1, nullptr, &now) == 0, "no handler read");
	require(now.sa_sigaction == &count_sigusr1 &&
			(now.sa_flags & (SA_SIGINFO | SA_ONSTACK | SA_RESTART)) ==
				(SA_SIGINFO | SA_ONSTACK),
		"the reporter replaced the SIGUSR1 handler or its flags");
	require(::pthread_kill(::pthread_self(), SIGUSR1) == 0 &&
			sigusr1_handled.load() == 2,
		"a thread-directed SIGUSR1 missed the handler after the reporter");
}

void a_line_that_does_not_fit_is_the_capacity()
{
	std::array<char, 32> text{};
	const auto used = arm64::format_jit_measurement(
		text.data(), text.size(), "test", 1U, 0U);
	require(used == text.size(), "a short buffer reports its capacity");
}

void request_parts_cover_early_returns_and_retries()
{
	using arm64::JitRequestClock;
	for (unsigned path = 0; path < 3; ++path) {
		arm64::A32RequestParts parts{};
		const auto start = arm64::jit_measurement_ticks();
		JitRequestClock clock{parts.a32_compile_ticks};
		if (path == 0) {
			const auto probe = clock.begin_nested();
			const auto decode = clock.begin_nested();
			clock.end_nested(parts.a32_decode_ticks, decode);
			clock.end_nested(parts.a32_probe_ticks, probe);
			++parts.a32_probe_compiles;
		}
		clock.part(parts.a32_store_ticks);
		if (path == 1) {
			clock.part(parts.a32_reset_ticks);
			clock.part(parts.a32_retry_compile_ticks);
			clock.part(parts.a32_retry_store_ticks);
		}
		if (path == 2) {
			parts.a32_failed_ticks = parts.a32_compile_ticks;
			++parts.a32_failed_compiles;
		} else {
			clock.part(parts.a32_install_ticks);
		}
		const auto outer = clock.finish_request(start);
		const auto covered = parts.a32_compile_ticks + parts.a32_store_ticks +
			parts.a32_reset_ticks + parts.a32_retry_compile_ticks +
			parts.a32_retry_store_ticks + parts.a32_install_ticks;
		require(outer >= covered, "A32 parts are within the outer request");
		require(parts.a32_decode_ticks <= parts.a32_probe_ticks &&
			parts.a32_probe_ticks <= parts.a32_compile_ticks &&
			parts.a32_failed_ticks <= parts.a32_compile_ticks,
			"nested subsets stay within their parents");
		require(parts.a32_probe_compiles == (path == 0) &&
			parts.a32_failed_compiles == (path == 2), "attempt counts");
		if (path != 1)
			require(parts.a32_reset_ticks == 0 &&
				parts.a32_retry_compile_ticks == 0 &&
				parts.a32_retry_store_ticks == 0, "no retry parts");
	}

	for (bool recycle : {false, true}) {
		arm64::V2RequestParts parts{};
		const auto start = arm64::jit_measurement_ticks();
		{
			JitRequestClock clock{parts.v2_length_ticks};
			if (recycle) {
				clock.part(parts.v2_lower_ticks);
				clock.part(parts.v2_store_ticks);
				clock.part(parts.v2_reset_ticks);
				clock.part(parts.v2_store_ticks);
				clock.part(parts.v2_install_ticks);
			}
		}
		const auto covered = parts.v2_length_ticks + parts.v2_lower_ticks +
			parts.v2_store_ticks + parts.v2_reset_ticks + parts.v2_install_ticks;
		require(arm64::jit_measurement_ticks() - start >= covered,
			"v2 parts are within the outer request");
		if (!recycle)
			require(covered == parts.v2_length_ticks, "decline has length only");
	}
}

/* ---- a request is published whole --------------------------------------- */

/* One A32 request as a writer leaves it: 100 ticks of bracket, 60 of them
 * compiling and 40 storing, and the work those ticks paid for. */
void publish_one_a32_request(arm64::JitMeasurement &counters)
{
	arm64::A32RequestParts parts{};
	parts.a32_compile_ticks = 60;
	parts.a32_store_ticks = 40;
	arm64::A32RequestWork work{};
	work.a32_compiles = 1;
	work.a32_compiled_instructions = 7;
	work.a32_compiled_words = 31;
	work.a32_traffic_words = 3;
	work.relocation_bucket_plus_one = 3;
	counters.publish_a32_request(100, parts, work);
}

/* A request whose time an outer timer covers (90 ticks: 50 lowering, 40
 * storing) and the unit a held reservation tracks, which no timer covers. */
void publish_one_timed_v2_request(arm64::JitMeasurement &counters)
{
	arm64::V2RequestParts parts{};
	parts.v2_lower_ticks = 50;
	parts.v2_store_ticks = 40;
	arm64::V2RequestWork work{};
	work.v2_units = 1;
	work.v2_guest_instructions = 5;
	work.v2_timed_instructions = 5;
	work.v2_words = 11;
	counters.publish_v2_request(90, parts, work);
}

void publish_one_tracked_v2_unit(arm64::JitMeasurement &counters)
{
	arm64::V2RequestWork work{};
	work.v2_units = 1;
	work.v2_guest_instructions = 3;
	work.v2_words = 7;
	counters.publish_v2_work(work);
}

/* What every snapshot of a writer that publishes only the three above
 * holds, whenever it is taken: a request's time and the work paid for it
 * come in the same proportion as in one request. */
void require_whole_requests(const arm64::JitMeasurement &sample)
{
	const std::uint64_t a32 = sample.a32_requests;
	require(sample.a32_request_ticks == 100 * a32 &&
			sample.a32_compile_ticks == 60 * a32 &&
			sample.a32_store_ticks == 40 * a32 &&
			sample.a32_compiles == a32 &&
			sample.a32_compiled_instructions == 7 * a32 &&
			sample.a32_compiled_words == 31 * a32 &&
			sample.a32_traffic_words == 3 * a32 &&
			sample.a32_relocations[2] == a32,
		"a snapshot took part of an A32 request");
	const std::uint64_t timed = sample.compiles_v2;
	const std::uint64_t units = sample.v2_units;
	require(units >= timed, "a tracked unit counted before its place");
	require(sample.compile_ticks_v2 == 90 * timed &&
			sample.v2_lower_ticks == 50 * timed &&
			sample.v2_store_ticks == 40 * timed &&
			sample.v2_timed_instructions == 5 * timed &&
			sample.v2_guest_instructions == 5 * timed + 3 * (units - timed) &&
			sample.v2_words == 11 * timed + 7 * (units - timed),
		"a snapshot took part of a v2 request");
}

/* Fills the difference of two snapshots (every counter the test reads). */
[[nodiscard]] arm64::JitMeasurement difference(const arm64::JitMeasurement &after,
					       const arm64::JitMeasurement &before)
{
	arm64::JitMeasurement delta{};
#define UML_JIT_DELTA(name)                                                    \
	delta.name = static_cast<std::uint64_t>(after.name) -                  \
		     static_cast<std::uint64_t>(before.name);
	UML_JIT_MEASUREMENT_FIELDS(UML_JIT_DELTA)
#undef UML_JIT_DELTA
	for (std::size_t index = 0; index < delta.a32_relocations.size(); ++index)
		delta.a32_relocations[index] =
			static_cast<std::uint64_t>(after.a32_relocations[index]) -
			static_cast<std::uint64_t>(before.a32_relocations[index]);
	return delta;
}

/* A reader that overlaps the publications of a writer takes each request
 * whole or not at all, and the interval that follows the last one, in which
 * the executor is idle, adds nothing: the work and the time of a request are
 * never apart, in a sample or between two. */
void a_reader_takes_a_request_whole_or_not_at_all()
{
	arm64::JitMeasurement counters{};
	constexpr unsigned publications = 40000;
	std::atomic<bool> done{false};
	std::thread writer{[&] {
		for (unsigned index = 0; index < publications; ++index) {
			publish_one_a32_request(counters);
			publish_one_timed_v2_request(counters);
			if (index % 3 == 0)
				publish_one_tracked_v2_unit(counters);
		}
		done.store(true, std::memory_order_release);
	}};
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{30};
	arm64::JitMeasurement earlier{};
	unsigned sampled = 0;
	for (;;) {
		const bool finished = done.load(std::memory_order_acquire);
		arm64::JitMeasurement sample{};
		/* Whole or not at all is the test's meaning, not how soon: a writer
		 * that the host preempts inside a window is waited for. */
		require(counters.read(sample, std::chrono::seconds{30}),
			"a window stayed open");
		require_whole_requests(sample);
		/* The interval between two samples is whole requests as well. */
		require_whole_requests(difference(sample, earlier));
		earlier = sample;
		++sampled;
		if (finished)
			break;
		require(std::chrono::steady_clock::now() < deadline,
			"the writer did not finish");
	}
	writer.join();
	require(sampled > 1, "the reader never overlapped the writer");
	/* The idle interval: the writer is gone, and two samples differ in
	 * nothing. */
	arm64::JitMeasurement first{};
	arm64::JitMeasurement second{};
	require(counters.read(first, std::chrono::seconds{30}) &&
			counters.read(second, std::chrono::seconds{30}),
		"idle reads");
	const auto idle = difference(second, first);
	require(idle.a32_requests == 0 && idle.a32_request_ticks == 0 &&
			idle.a32_compile_ticks == 0 && idle.a32_compiled_words == 0 &&
			idle.compiles_v2 == 0 && idle.compile_ticks_v2 == 0 &&
			idle.v2_lower_ticks == 0 && idle.v2_guest_instructions == 0,
		"an idle interval gained work or time");
	require(first.a32_requests == publications &&
			first.compiles_v2 == publications &&
			first.v2_units == publications + (publications + 2) / 3,
		"every publication is in the last sample");
	require_whole_requests(first);
}

/* The matched count: an ordinary install and then a tracked one leave the
 * instructions of both in v2_guest_instructions and those of the first in
 * v2_timed_instructions, the count the outer timer covers. */
void a_tracked_unit_is_not_a_timed_instruction()
{
	arm64::JitMeasurement counters{};
	publish_one_timed_v2_request(counters);
	publish_one_tracked_v2_unit(counters);
	require(counters.v2_units == 2 && counters.compiles_v2 == 1 &&
			counters.v2_guest_instructions == 8 &&
			counters.v2_timed_instructions == 5,
		"the timed instructions are those of the timed compile");
	require(counters.compile_ticks_v2 == 90, "the tracked unit has no time");
}

/* A window that stays open is reported as such, with the last attempt's
 * copy, and a closed one reads whole. */
void a_window_left_open_is_torn()
{
	arm64::JitMeasurement counters{};
	publish_one_a32_request(counters);
	arm64::JitMeasurement sample{};
	const auto closed = counters.sequence.open();
	require(!counters.read(sample, std::chrono::milliseconds{5}),
		"a read inside an open window claimed to be whole");
	counters.sequence.close(closed);
	require(counters.read(sample) && sample.a32_requests == 1,
		"the closed window reads");
	/* The reporter's line says how many of its snapshots were not whole. */
	arm64::register_jit_measurement(&counters);
	const auto open_again = counters.sequence.open();
	const auto torn_text = line("torn");
	counters.sequence.close(open_again);
	arm64::unregister_jit_measurement(&counters);
	require(has(torn_text, " torn=1 "), "the line does not count a torn snapshot");
}

/* The number after `name=` in a JITTIME line. */
[[nodiscard]] std::uint64_t timing_value(const std::string &text, const char *name)
{
	const auto key = std::string{" "} + name + "=";
	const auto at = text.find(key);
	require(at != std::string::npos, "the timing line lacks a field");
	return std::strtoull(text.c_str() + at + key.size(), nullptr, 10);
}

[[nodiscard]] std::string timing_text()
{
	std::array<char, 8192> text{};
	const auto used = arm64::format_jit_time(text.data(), text.size(), "torn");
	require(used > 0 && used < text.size(), "the timing line did not fit");
	return {text.data(), used};
}

/* An executor whose window stays open for the whole bound is counted as
 * torn and adds nothing: the sum holds the whole executor before it once, not
 * twice. */
void a_torn_executor_adds_nothing_to_the_sum()
{
	const auto before = timing_value(timing_text(), "a32_requests");
	arm64::JitMeasurement first{};
	arm64::JitMeasurement second{};
	for (unsigned index = 0; index < 7; ++index)
		publish_one_a32_request(first);
	for (unsigned index = 0; index < 11; ++index)
		publish_one_a32_request(second);
	arm64::register_jit_measurement(&first);
	arm64::register_jit_measurement(&second);
	const auto whole = timing_text();
	require(timing_value(whole, "torn") == 0 &&
			timing_value(whole, "a32_requests") == before + 18,
		"two whole executors add up");
	const auto open = second.sequence.open();
	const auto torn = timing_text();
	second.sequence.close(open);
	arm64::unregister_jit_measurement(&second);
	arm64::unregister_jit_measurement(&first);
	require(timing_value(torn, "torn") == 1, "the open window is counted");
	require(timing_value(torn, "a32_requests") == before + 7,
		"the executor before it is added once, the torn one not at all");
}

void timing_line_names_its_fields_in_order()
{
	std::array<char, 8192> text{};
	const auto used = arm64::format_jit_time(text.data(), text.size(), "snap");
	require(used < text.size(), "JITTIME fits");
	std::istringstream input{std::string{text.data(), used}};
	std::string token;
	require(static_cast<bool>(input >> token) && token == "JITTIME",
		"timing prefix");
	require(static_cast<bool>(input >> token) && token == "snap", "timing tag");
	const auto field = [&](std::string_view name) {
		require(static_cast<bool>(input >> token), name);
		const auto equal = token.find('=');
		require(equal == name.size() && token.starts_with(name) &&
			token.size() > equal + 1 &&
			token.find_first_not_of("0123456789", equal + 1) == std::string::npos,
			name);
	};
	field("up_ns");
	field("wall_ns");
	field("cpu_ns");
	field("torn");
	for (const auto *name : {
		"a32_request_ticks", "a32_compile_ticks", "a32_store_ticks",
		"a32_reset_ticks", "a32_retry_compile_ticks", "a32_retry_store_ticks",
		"a32_install_ticks", "a32_decode_ticks", "a32_probe_ticks",
		"a32_failed_ticks", "a32_emit_ticks", "a32_finish_ticks",
		"a32_copy_ticks", "a32_invalidate_ticks", "compile_ticks_v2",
		"v2_length_ticks", "v2_lower_ticks", "v2_store_ticks", "v2_reset_ticks",
		"v2_install_ticks", "clear_outside_ticks", "a32_probe_compiles",
		"a32_failed_compiles", "clears_outside", "a32_requests",
		"a32_compiled_instructions", "a32_compiled_words", "compiles_v2",
		"v2_guest_instructions", "v2_timed_instructions", "arena_resets",
		"link_table_resets",
		"a32_stores_retried"})
		field(name);
	require(!(input >> token), "no other fields");
}

/* ---- the shadows of the table of indirect targets ----------------------- */

namespace v2 = ::uml::cpu::arm64::jit::v2;

constexpr std::uint64_t first_tag = v2::indirect_tag_bits(1, 0);
constexpr std::uint64_t other_tag = v2::indirect_tag_bits(2, 0);
/* Three targets of one set of the real table (and of the table of twice the
 * entries): flipping bits 14 and 2, or 15 and 3, leaves the folded index the
 * same, and the second flip leaves its thirteenth bit, which the wide table
 * indexes with, the same too; the first flip changes that bit. */
constexpr std::uint64_t target_a = 0x7f00'1230ULL;
constexpr std::uint64_t target_same_set = target_a ^ 0x4004U;
constexpr std::uint64_t target_same_slot = target_a ^ 0x8008U;

/* The real table the dispatcher keeps, as a model: one entry per index, the
 * key it names. A training reports the key it found there. */
struct RealTable final {
	std::array<std::uint64_t, v2::indirect_entry_count> key{};
	v2::ProbeShadow shadow;

	v2::ProbeShadow::Verdict train(std::uint64_t target, std::uint64_t tag,
				       v2::UnitId owner)
	{
		const auto index = v2::indirect_index_of(target);
		const auto before = key[index];
		key[index] = target | tag;
		return shadow.miss(target, tag, owner, before);
	}
};

void the_shadows_agree_on_where_the_three_targets_collide()
{
	require(v2::indirect_index_of(target_a) ==
			v2::indirect_index_of(target_same_set) &&
		v2::indirect_index_of(target_a) ==
			v2::indirect_index_of(target_same_slot),
		"the targets share an entry of the real table");
	const auto wide = [](std::uint64_t target) {
		return ((target ^ (target >> v2::indirect_fold_shift)) >>
			v2::indirect_index_shift) &
		       (2U * v2::indirect_entry_count - 1U);
	};
	require(wide(target_a) != wide(target_same_set) &&
		wide(target_a) == wide(target_same_slot),
		"the table of twice the entries tells the first two apart only");
}

void a_second_way_and_a_wider_table_serve_what_the_real_one_lost()
{
	RealTable table;
	auto verdict = table.train(target_a, first_tag, 1);
	require(!verdict.two_way && !verdict.wide && !verdict.any &&
		!verdict.desync, "a first miss is served by nothing");
	verdict = table.train(target_same_set, first_tag, 2);
	require(!verdict.any && !verdict.desync, "the partner is new");
	/* The real table now names the partner. */
	verdict = table.train(target_a, first_tag, 1);
	require(verdict.two_way, "the second way still holds the first target");
	require(verdict.wide, "so does the table of twice the entries");
	require(verdict.any && !verdict.desync, "and the one that forgets nothing");
	require(verdict.prior_owner == 2, "the entry replaced was the partner's");
}

void three_targets_of_one_slot_displace_the_second_way_in_turn()
{
	RealTable table;
	(void)table.train(target_a, first_tag, 1);
	(void)table.train(target_same_set, first_tag, 2);
	(void)table.train(target_same_slot, first_tag, 3);
	/* The third target took the first way (the toggle began there), and a
	 * missed first target takes the second, the partner's. */
	auto verdict = table.train(target_a, first_tag, 1);
	require(!verdict.two_way, "two ways hold two of the three");
	require(!verdict.wide, "the first and third share the one slot");
	require(verdict.any && !verdict.desync, "the unbounded one holds all");
	verdict = table.train(target_same_set, first_tag, 2);
	require(!verdict.two_way, "the partner was replaced in turn");
	require(verdict.wide, "the table of twice the entries has its own slot");
	require(verdict.any && !verdict.desync, "the replica kept up");
}

void a_key_of_another_tag_serves_nothing()
{
	RealTable table;
	(void)table.train(target_a, first_tag, 1);
	const auto verdict = table.train(target_a, other_tag, 2);
	require(!verdict.two_way && !verdict.wide && !verdict.any,
		"an entry of another address space or mode is a different key");
	require(!verdict.desync && verdict.prior_owner == 1,
		"it replaced the first tag's entry");
}

void a_retirement_forgets_the_units_it_names()
{
	/* A target of another set, which no retirement here names. */
	constexpr std::uint64_t other_set = 0x7f00'2230ULL;
	RealTable table;
	(void)table.train(target_a, first_tag, 1);
	(void)table.train(other_set, first_tag, 2);
	table.shadow.retire([](v2::UnitId unit) { return unit == 1; });
	/* The dispatcher clears the real entries of the retired unit as well. */
	table.key[v2::indirect_index_of(target_a)] = 0;
	auto verdict = table.train(target_a, first_tag, 1);
	require(!verdict.two_way && !verdict.wide && !verdict.any,
		"the retired unit's target is held by no shadow");
	require(!verdict.desync, "and the replica agrees with the cleared entry");
	verdict = table.train(other_set, first_tag, 2);
	require(verdict.two_way && verdict.wide && verdict.any && !verdict.desync,
		"a unit that was not retired is still held");
}

void a_clearing_forgets_everything_and_a_wrong_report_is_a_desync()
{
	RealTable table;
	(void)table.train(target_a, first_tag, 1);
	(void)table.train(target_same_set, first_tag, 2);
	table.shadow.clear();
	table.key.fill(0);
	auto verdict = table.train(target_a, first_tag, 1);
	require(!verdict.two_way && !verdict.wide && !verdict.any &&
		!verdict.desync, "nothing is held after a clearing");
	/* A report of what the real table held that differs from the replica. */
	verdict = table.shadow.miss(target_a, first_tag, 1, other_tag | target_a);
	require(verdict.desync, "a replica that was not the real table is named");
}

/* A retirement reaches the second way of a set: the owner of the target that
 * sits there is retired, and the first way's stays. */
void a_retirement_reaches_the_second_way_of_a_set()
{
	RealTable table;
	(void)table.train(target_a, first_tag, 1);
	(void)table.train(target_same_set, first_tag, 2);
	/* Both ways of the set hold a target; the second owner is retired, and
	 * the dispatcher clears the real entry that unit owned. */
	table.shadow.retire([](v2::UnitId unit) { return unit == 2; });
	table.key[v2::indirect_index_of(target_same_set)] = 0;
	auto verdict = table.train(target_a, first_tag, 1);
	require(verdict.two_way && verdict.wide && verdict.any && !verdict.desync,
		"the first way still holds its target");
	verdict = table.train(target_same_set, first_tag, 2);
	require(!verdict.two_way && !verdict.wide && !verdict.any &&
		!verdict.desync, "the retired owner's target in the second way is gone");
}

/* ---- the snapshot on SIGINFO ---------------------------------------------- */

/* stderr, redirected to a file for the reporter's lines. */
class StderrCapture final {
public:
	StderrCapture()
		: path_{std::filesystem::temp_directory_path() /
			("uml-jitmeas-" + std::to_string(::getpid()) + ".log")}
	{
		std::fflush(stderr);
		saved_ = ::dup(2);
		const int file = ::open(path_.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
		require(saved_ >= 0 && file >= 0, "stderr could not be redirected");
		::dup2(file, 2);
		::close(file);
	}
	~StderrCapture()
	{
		std::fflush(stderr);
		::dup2(saved_, 2);
		::close(saved_);
		std::filesystem::remove(path_);
	}
	StderrCapture(const StderrCapture &) = delete;
	StderrCapture &operator=(const StderrCapture &) = delete;

	[[nodiscard]] std::size_t lines(const char *prefix) const
	{
		std::ifstream in{path_};
		std::string line;
		std::size_t count = 0;
		while (std::getline(in, line))
			count += line.rfind(prefix, 0) == 0;
		return count;
	}

private:
	std::filesystem::path path_;
	int saved_{-1};
};

/* Waits, for at most five seconds, until the reporter has written `want` lines
 * that begin with `prefix`. */
[[nodiscard]] bool wait_for_lines(const StderrCapture &capture,
				  const char *prefix, std::size_t want)
{
	const auto deadline =
		std::chrono::steady_clock::now() + std::chrono::seconds{5};
	while (capture.lines(prefix) < want) {
		if (std::chrono::steady_clock::now() >= deadline)
			return false;
		std::this_thread::sleep_for(std::chrono::milliseconds{20});
	}
	return true;
}

volatile std::sig_atomic_t custom_handler_ran = 0;
void custom_handler(int) { custom_handler_ran = 1; }

/* A SIGINFO takes a snapshot in a first run and in a second, with two
 * executors each, and the reporter takes nothing of the signal: its action,
 * flags and mask are the same afterwards, whether the process holds the
 * default, ignores it or has a handler of its own, and that handler still
 * runs. */
void a_snapshot_is_taken_in_every_run_and_leaves_the_signal_as_it_was()
{
	enum class Disposition { dfl, ignored, custom };
	for (const auto disposition :
	     {Disposition::dfl, Disposition::ignored, Disposition::custom}) {
		struct sigaction held {};
		sigemptyset(&held.sa_mask);
		held.sa_handler = disposition == Disposition::dfl ? SIG_DFL
				  : disposition == Disposition::ignored ? SIG_IGN
									: &custom_handler;
		held.sa_flags = disposition == Disposition::custom
					? (SA_RESTART | SA_ONSTACK)
					: 0;
		struct sigaction original {};
		require(sigaction(SIGINFO, &held, &original) == 0, "sigaction");
		struct sigaction before {};
		require(sigaction(SIGINFO, nullptr, &before) == 0, "sigaction");
		custom_handler_ran = 0;
		{
			StderrCapture capture;
			for (int run = 0; run < 2; ++run) {
				arm64::JitMeasurement first{};
				arm64::JitMeasurement second{};
				arm64::register_jit_measurement(&first);
				arm64::register_jit_measurement(&second);
				require(::kill(::getpid(), SIGINFO) == 0, "kill");
				require(wait_for_lines(capture, "JITMEAS snap ",
						       static_cast<std::size_t>(run + 1)),
					"a snapshot was not taken in a run");
				require(wait_for_lines(capture, "JITTIME snap ",
						       static_cast<std::size_t>(run + 1)),
					"a timing snapshot was not taken in a run");
				arm64::unregister_jit_measurement(&first);
				arm64::unregister_jit_measurement(&second);
			}
		}
		struct sigaction after {};
		require(sigaction(SIGINFO, nullptr, &after) == 0, "sigaction");
		require(same_action(before, after),
			"the action, flags or mask of SIGINFO changed");
		if (disposition == Disposition::custom) {
			const auto deadline = std::chrono::steady_clock::now() +
					      std::chrono::seconds{5};
			while (custom_handler_ran == 0 &&
			       std::chrono::steady_clock::now() < deadline)
				std::this_thread::sleep_for(std::chrono::milliseconds{20});
			require(custom_handler_ran == 1,
				"a handler of the process's own did not run");
		}
		require(sigaction(SIGINFO, &original, nullptr) == 0, "sigaction");
	}
}

} // namespace

int main()
{
	install_a_sigusr1_handler_like_the_kernels();
	remember_every_signal_action();
	/* First of the rows that register an executor: the reporter starts at the
	 * first one, and that start must leave the signal as it found it. */
	a_snapshot_is_taken_in_every_run_and_leaves_the_signal_as_it_was();
	the_line_sums_live_and_retired_executors();
	every_counter_is_named_in_the_line();
	a_handed_over_word_is_counted_by_its_class();
	the_line_carries_the_instructions_the_host_counted();
	the_reporter_takes_no_signal();
	a_line_that_does_not_fit_is_the_capacity();
	request_parts_cover_early_returns_and_retries();
	a_reader_takes_a_request_whole_or_not_at_all();
	a_tracked_unit_is_not_a_timed_instruction();
	a_window_left_open_is_torn();
	a_torn_executor_adds_nothing_to_the_sum();
	timing_line_names_its_fields_in_order();
	the_shadows_agree_on_where_the_three_targets_collide();
	a_second_way_and_a_wider_table_serve_what_the_real_one_lost();
	three_targets_of_one_slot_displace_the_second_way_in_turn();
	a_key_of_another_tag_serves_nothing();
	a_retirement_forgets_the_units_it_names();
	a_clearing_forgets_everything_and_a_wrong_report_is_a_desync();
	a_retirement_reaches_the_second_way_of_a_set();
	the_reporter_left_the_sigusr1_handler_alone();
	std::puts("jit measurement tests passed");
	return 0;
}
