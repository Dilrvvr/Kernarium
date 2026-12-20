// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * The graphics wait record (runtime/graphics_wait_record) and the figures it
 * reads (platform/graphics_wait_figures.hpp), with a clock of the test's own:
 * when a record is written and when nothing is, what a stall freezes at each
 * point, how each way a fence leaves is told apart, what is kept and what is
 * forgotten, and the slot's text against the golden file
 * (tests/unit/andarium/fixtures/graphics-slot-golden.txt).
 */
#include "graphics_wait_record.hpp"
#include "require.hpp"

#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <map>
#include <string>
#include <string_view>
#include <thread>
#include <vector>
#include <sys/event.h>
#include <unistd.h>

namespace {

using namespace uml::runtime::graphics_wait;
using uml::platform::GraphicsActivity;
using uml::platform::graphicsLongCallNs;
using uml::platform::GraphicsPhase;
using uml::platform::GraphicsRetirement;
using uml::platform::GraphicsSignal;
using uml::platform::GraphicsWaitFigures;
using uml::testing::require;

constexpr std::uint64_t millisecond = 1'000'000;
constexpr std::uint64_t second = 1'000 * millisecond;
constexpr std::uint64_t session_start = 100 * second;

std::uint64_t fake_now = session_start;
/* How long the system has slept: the wall clock's lead on the figures'. */
std::int64_t fake_slept_ms = 0;

std::uint64_t fake_clock() noexcept
{
	return fake_now;
}

std::int64_t fake_wall_ms() noexcept
{
	return 1'700'000'000'000 +
		static_cast<std::int64_t>(
			(fake_now - session_start) / millisecond) +
		fake_slept_ms;
}

class FakeProbe final : public Probe {
public:
	bool kick{};
	int pressure{};
	unsigned samples{};
	Stack stack{};

	bool kick_pending(int) noexcept override
	{
		return kick;
	}
	int memory_pressure() noexcept override
	{
		return pressure;
	}
	std::int64_t wall_ms() noexcept override
	{
		return fake_wall_ms();
	}
	Stack sample(std::uint32_t) noexcept override
	{
		++samples;
		if (varied)
			stack.frames[0].offset = static_cast<std::uint64_t>(samples);
		return stack;
	}
	/* Every sample finds other frames than the one before it. */
	bool varied{};
	/* What a sweep of the driver's threads finds at a job: how many, and
	 * the first of them. */
	std::size_t busy{};
	std::array<Peer, peer_limit> threads{};
	unsigned sweeps{};

	/* The renderer's ring threads, what a sample of one finds, and how
	 * often they were looked for, read and sampled. */
	std::vector<RingThread> rings;
	RingSample ring{};
	unsigned ring_finds{};
	unsigned ring_reads{};
	unsigned ring_samples{};
	/* The CPU time the last sample was asked with. */
	std::uint64_t sampled_cpu_ns{};
	/* How many holds the record has on each port. */
	std::map<std::uint32_t, int> holds_on;

	std::size_t find_ring_threads(
		std::span<RingThread> found) noexcept override
	{
		++ring_finds;
		for (std::size_t index = 0;
		     index < rings.size() && index < found.size(); ++index) {
			found[index] = rings[index];
			++holds_on[rings[index].port];
		}
		return rings.size();
	}
	bool read_ring_thread(RingThread &thread) noexcept override
	{
		++ring_reads;
		if (holds_on[thread.port] <= 0)
			std::abort();
		for (const RingThread &there : rings)
			if (there.port == thread.port) {
				thread = there;
				return true;
			}
		return false;
	}
	void release_ring_thread(std::uint32_t port) noexcept override
	{
		/* A port released more often than it was held. */
		if (holds_on[port]-- <= 0)
			std::abort();
	}
	RingSample sample_ring(const RingThread &thread) noexcept override
	{
		++ring_samples;
		sampled_cpu_ns = thread.cpu_ns;
		return ring;
	}
	[[nodiscard]] int ports_held() const
	{
		int held = 0;
		for (const auto &[port, count] : holds_on)
			held += count;
		return held;
	}

	std::size_t sample_busy_queue_threads(
		std::uint32_t, std::span<Peer> found) noexcept override
	{
		++sweeps;
		for (std::size_t index = 0;
		     index < busy && index < found.size() &&
		     index < threads.size();
		     ++index)
			found[index] = threads[index];
		return busy;
	}
};

[[nodiscard]] Stack stack_of(
	bool waiting, std::initializer_list<Frame> frames) noexcept
{
	Stack stack{};
	stack.taken = true;
	stack.waiting = waiting;
	for (const Frame &frame : frames)
		stack.frames[stack.count++] = frame;
	return stack;
}

[[nodiscard]] Frame system_frame(std::uint64_t offset) noexcept
{
	return {"libsystem_kernel.dylib", offset, nullptr, 0, true};
}

[[nodiscard]] Frame driver_frame(
	const char *symbol, std::uint64_t offset) noexcept
{
	return {"MesaGallium", offset, symbol, 0x10, false};
}

/* The service thread in a fence of one of the driver's queues. */
[[nodiscard]] Stack queue_wait() noexcept
{
	return stack_of(true,
		{system_frame(0x2000),
			driver_frame("_util_queue_fence_wait", 0x110000),
			driver_frame("staged_sync", 0x220000),
			driver_frame("staged_flush", 0x330000),
			{"KRuntime", 0x440000, "staged_create_fence",
				0x40, false}});
}

/* A driver thread at work. */
[[nodiscard]] Stack compiling(std::uint64_t at) noexcept
{
	return stack_of(false,
		{driver_frame("kk_compile_shaders", at),
			driver_frame("zink_draw", 0x550000),
			driver_frame("staged_batch", 0x660000)});
}

[[nodiscard]] Stack two_frames() noexcept
{
	Stack stack{};
	stack.taken = true;
	stack.waiting = true;
	stack.count = 2;
	stack.frames[0] = {"libsystem_kernel.dylib", 0x1a2b};
	stack.frames[1] = {"Metal", 0xfeed};
	return stack;
}

/* The control queue and the device as the watch sees them. */
struct Scene final {
	std::uint16_t available{};
	std::uint16_t used{};
	GraphicsWaitFigures figures{&fake_clock, &fake_wall_ms};
	FakeProbe probe;
	Log log{session_start, figures.snapshot()};

	Scene()
	{
		fake_now = session_start;
		fake_slept_ms = 0;
		figures.publishRing(&available, &used);
		probe.stack = two_frames();
	}

	void post() noexcept
	{
		++available;
		figures.noteKick();
	}
	void answer() noexcept
	{
		++used;
		figures.noteCompleted(used);
		figures.noteSignal(GraphicsSignal::written);
	}
	[[nodiscard]] bool look() noexcept
	{
		return log.look(fake_now, figures, probe);
	}
	/* Whether a look after `ns` changed the record. */
	[[nodiscard]] bool after(std::uint64_t ns) noexcept
	{
		fake_now += ns;
		return look();
	}
	[[nodiscard]] std::string text() const
	{
		std::string slot(slot_bytes, '\0');
		slot.resize(log.format(
			slot.data(), slot.size(), 1'700'000'000, 1'700'000'100));
		return slot;
	}
};

void hold_fence(Scene &scene, std::uint32_t polls = 0) noexcept
{
	scene.figures.noteFences(1, fake_now, 3, 0, 0x207, polls);
}

void release_fence(Scene &scene, GraphicsRetirement reason) noexcept
{
	scene.figures.noteRetirement(reason);
	scene.figures.noteFences(0, 0, 0, 0, 0, 0);
}

void an_ordinary_frame_writes_nothing()
{
	Scene scene;
	for (int frame = 0; frame < 1000; ++frame) {
		scene.post();
		{
			const uml::platform::ScopedGraphicsCall call(scene.figures,
				GraphicsActivity::command, 0x207, 3);
			fake_now += 5 * millisecond;
		}
		require(!scene.look(), "a frame wrote the record");
		hold_fence(scene);
		require(!scene.after(10 * millisecond));
		release_fence(scene, GraphicsRetirement::signalled);
		scene.answer();
		require(!scene.after(1 * millisecond));
		require(scene.log.quiet(), "an idle device is not quiet");
	}
	require(scene.log.record_count() == 0 && scene.log.long_calls() == 0 &&
		scene.log.stalls() == 0 && scene.probe.samples == 0);
	require(scene.text() ==
			"graphics waits of this session, which began at "
			"2023-11-14T22:13:20Z, last written at 2023-11-14T22:15:00Z\n"
			"Seconds below are counted from the guest's start and, like "
			"the durations, leave out time the device slept.\n"
			"stalls: 0, service calls of 1 s or longer: 0\n"
			"busy-context requests kept from running: 0, of them let run "
			"by the bound: 0\n",
		scene.text());
}

void a_stalled_queue_is_frozen_at_three_and_fifteen_seconds_and_its_end()
{
	Scene scene;
	scene.probe.pressure = 2;
	scene.post();
	require(!scene.look() && !scene.log.quiet());
	require(!scene.after(first_record_ns - 1), "a record before 3 s");
	require(scene.after(1), "no record at 3 s");
	require(scene.log.record_count() == 1);
	const Record &first = scene.log.record(0);
	require(first.kind == Freeze::first && first.stall == 1 &&
		first.waited_ns == 3 * second && first.ring_known &&
		first.available == 1 && first.used == 0 && !first.kick_pending &&
		first.pressure == 2 && first.stack.taken);
	require(first.figures.queue.kicks == 1 &&
		first.figures.queue.completions == 0);
	require(!scene.after(second_record_ns - first_record_ns - 1));
	require(scene.after(1), "no record at 15 s");
	require(scene.log.record(1).kind == Freeze::second &&
		scene.log.record(1).waited_ns == 15 * second &&
		scene.log.record(1).stack.taken);
	require(!scene.after(5 * second), "a stall was frozen again");
	scene.answer();
	require(scene.after(millisecond), "no record at its end");
	const Record &end = scene.log.record(2);
	require(end.kind == Freeze::recovered &&
		end.waited_ns == 20 * second + millisecond && !end.stack.taken &&
		end.figures.queue.written == 1);
	require(!scene.after(second) && scene.log.quiet());
}

void a_queue_that_moves_records_nothing()
{
	Scene scene;
	for (int request = 0; request < 10; ++request)
		scene.post();
	(void)scene.look();
	for (int request = 0; request < 10; ++request) {
		require(!scene.after(2 * second), "a moving queue was stalled");
		scene.answer();
		require(!scene.look());
	}
}

void a_ring_the_transport_never_publishes_is_no_wait()
{
	Scene scene;
	scene.post();
	scene.figures.withdrawRing();
	require(!scene.look() && !scene.after(30 * second));
}

void each_way_a_fence_leaves_is_counted()
{
	struct Case final {
		GraphicsRetirement reason;
		std::size_t index;
	};
	for (const Case &with : {Case{GraphicsRetirement::signalled, 0},
		     Case{GraphicsRetirement::relaxed, 1},
		     Case{GraphicsRetirement::forced, 2},
		     Case{GraphicsRetirement::contextGone, 3},
		     Case{GraphicsRetirement::gateClosed, 4}}) {
		Scene scene;
		/* A fence that left before the wait is not counted with it. */
		release_fence(scene, with.reason);
		(void)scene.look();
		hold_fence(scene, 7);
		require(!scene.after(first_record_ns - 1));
		require(scene.after(1), "no record for a held fence");
		const Record &first = scene.log.record(0);
		require(first.figures.fences.pending == 1 &&
			first.figures.fences.context == 3 &&
			first.figures.fences.command == 0x207 &&
			first.figures.fences.polls == 7);
		release_fence(scene, with.reason);
		require(scene.after(millisecond));
		const Record &end = scene.log.record(1);
		require(end.kind == Freeze::recovered);
		for (std::size_t index = 0; index < end.retired.size(); ++index)
			require(end.retired[index] ==
					(index == with.index ? 1U : 0U),
				"a retirement counted as another");
	}
}

/* At 15 s the fence stops holding later requests back and stays held; at 30 s
 * it is answered without the renderer. */
void a_fence_relaxed_then_forced_keeps_one_stall()
{
	Scene scene;
	hold_fence(scene);
	(void)scene.look();
	require(scene.after(3 * second));
	scene.figures.noteRetirement(GraphicsRetirement::relaxed);
	require(scene.after(12 * second));
	require(scene.log.record(1).retired[1] == 1);
	require(!scene.after(14 * second), "a held fence's stall ended");
	release_fence(scene, GraphicsRetirement::forced);
	require(scene.after(second));
	require(scene.log.record(2).retired[1] == 1 &&
		scene.log.record(2).retired[2] == 1 &&
		scene.log.record(2).waited_ns == 30 * second &&
		scene.log.stalls() == 1);
}

void a_closed_gate_ends_a_stall_and_starts_none()
{
	Scene scene;
	scene.post();
	(void)scene.look();
	require(scene.after(3 * second));
	scene.figures.noteHold(true);
	require(scene.after(second));
	require(scene.log.record(1).kind == Freeze::held &&
		scene.log.record(1).figures.held &&
		scene.log.record(1).figures.holds == 1);
	require(!scene.after(60 * second), "a held device stalled");
	require(scene.log.quiet());
	/* Nor does a fence the device still holds. */
	hold_fence(scene);
	require(!scene.after(60 * second), "a held device's fence stalled");
	require(scene.log.quiet() && scene.log.stalls() == 1);
	release_fence(scene, GraphicsRetirement::gateClosed);
	/* The wait begins again where the gate opens. */
	scene.figures.noteHold(false);
	require(!scene.look());
	require(!scene.after(first_record_ns - 1));
	require(scene.after(1) && scene.log.stalls() == 2);
}

void a_stall_open_at_the_end_is_recorded_open()
{
	Scene scene;
	scene.post();
	(void)scene.look();
	require(scene.after(4 * second));
	fake_now += second;
	require(scene.log.close(fake_now, scene.figures, scene.probe));
	require(scene.log.record(1).kind == Freeze::open &&
		scene.log.record(1).waited_ns == 5 * second);
	require(!scene.log.close(fake_now, scene.figures, scene.probe),
		"a stall was closed twice");
}

/* The record says how many requests the parking of busy contexts kept from
 * running, and how many of those the bound let run. */
void the_record_counts_what_the_parking_kept()
{
	Scene scene;
	scene.figures.noteParked();
	scene.figures.noteParked();
	scene.figures.noteParked();
	scene.figures.noteParkReleasedByBound();
	scene.post();
	(void)scene.look();
	require(scene.after(4 * second));
	require(scene.text().find("\nbusy-context requests kept from running: "
				  "3, of them let run by the bound: 1\n") !=
			std::string::npos,
		scene.text());
}

void a_kick_nobody_reads_keeps_the_watch_looking()
{
	Scene scene;
	scene.figures.setKickDescriptor(5);
	scene.probe.kick = true;
	require(!scene.look());
	require(!scene.log.quiet(), "an unread kick is quiet");
	scene.probe.kick = false;
	(void)scene.look();
	require(scene.log.quiet());
}

void the_service_call_is_named_with_its_time()
{
	Scene scene;
	scene.post();
	(void)scene.look();
	scene.figures.beginCall(
		GraphicsActivity::command, 0x207, 3, 640, 480);
	fake_now += second;
	scene.figures.beginPhase(GraphicsPhase::fenceCreate);
	fake_now += second;
	scene.figures.endPhase();
	scene.figures.beginPhase(GraphicsPhase::fenceWait);
	require(scene.after(second));
	const Record &first = scene.log.record(0);
	require(first.figures.call.activity == GraphicsActivity::command &&
		first.figures.call.phase == GraphicsPhase::fenceWait &&
		first.figures.call.command == 0x207 &&
		first.figures.call.context == 3 &&
		first.figures.call.sizeA == 640 &&
		first.figures.call.sizeB == 480 &&
		first.figures.call.fenceNs == second);
	require(scene.text().find(" service thread: command SUBMIT_3D (0x207)"
				  " of context 3, for 3.000 s, now waiting for"
				  " a fence, 1.000 s of it in fence steps "
				  "already finished\n") != std::string::npos,
		scene.text());
}

void a_long_call_is_kept_and_sampled_once()
{
	Scene scene;
	const auto call = [&scene](std::uint64_t length) {
		scene.figures.beginCall(GraphicsActivity::command, 0x207, 3);
		scene.figures.beginPhase(GraphicsPhase::fenceCreate);
		fake_now += length;
		scene.figures.endPhase();
		scene.figures.endCall();
	};
	call(graphicsLongCallNs - 1);
	require(!scene.look() && scene.log.long_calls() == 0);
	{
		Scene exact;
		exact.figures.beginCall(GraphicsActivity::command, 0x207, 3);
		fake_now += graphicsLongCallNs;
		exact.figures.endCall();
		require(exact.look() && exact.log.long_calls() == 1,
			"a call of exactly the threshold was not kept");
	}
	fake_now += second;

	scene.figures.beginCall(GraphicsActivity::command, 0x207, 3);
	scene.figures.beginPhase(GraphicsPhase::fenceCreate);
	require(!scene.after(graphicsLongCallNs - 1));
	require(scene.probe.samples == 0, "a short call was sampled");
	require(!scene.after(1) && scene.probe.samples == 1);
	require(!scene.after(second) && scene.probe.samples == 1,
		"a call was sampled twice");
	scene.figures.endPhase();
	scene.figures.beginReclaim();
	fake_now += millisecond;
	scene.figures.endReclaim();
	scene.figures.endCall();
	require(scene.look(), "a long call did not change the record");
	require(scene.log.long_calls() == 1);
	const LongCall &kept = scene.log.long_call(0);
	require(kept.call.durationNs == 2 * second + millisecond &&
		kept.call.call.fenceNs == 2 * second &&
		kept.call.call.reclaimNs == millisecond && kept.stack.taken);

	/* One that ended between two looks is kept without a stack. */
	call(2 * second);
	require(scene.look() && scene.log.long_count() == 2 &&
		!scene.log.long_call(1).stack.taken);
	require(scene.text().find(" no stack was taken of this call\n") !=
			std::string::npos,
		scene.text());

	for (unsigned extra = 0; extra < 2 * uml::platform::graphicsLongCalls;
	     ++extra)
		call((3 + extra) * second);
	require(scene.look());
	require(scene.log.long_count() == uml::platform::graphicsLongCalls);
	require(scene.log.long_calls() ==
		2 + uml::platform::graphicsLongCalls);
	require(scene.log.long_call(0).call.durationNs ==
			(3 + uml::platform::graphicsLongCalls) * second,
		"the oldest kept call is not the oldest the figures kept");
}

void only_the_first_stall_and_the_newest_records_are_kept()
{
	Scene scene;
	for (int stall = 0; stall < 20; ++stall) {
		scene.post();
		(void)scene.look();
		require(scene.after(3 * second));
		require(scene.after(12 * second));
		scene.answer();
		require(scene.after(millisecond));
	}
	require(scene.log.stalls() == 20);
	require(scene.log.record_count() == first_stall_records + later_records);
	require(scene.log.record(0).stall == 1 &&
		scene.log.record(1).stall == 1 &&
		scene.log.record(2).stall == 1 &&
		scene.log.record(2).kind == Freeze::recovered);
	require(scene.log.record(3).stall == 20 &&
		scene.log.record(3).kind == Freeze::first &&
		scene.log.record(5).stall == 20 &&
		scene.log.record(5).kind == Freeze::recovered);
}

/* A compile is deep in the system's libraries before the frame that asked for
 * it: that frame and its callers are kept whatever is above them. */
void a_deep_stack_keeps_what_is_not_the_systems()
{
	std::array<Frame, stack_walk_limit> walked{};
	const auto walk = [&](std::size_t system_frames) {
		for (std::size_t index = 0; index < walked.size(); ++index)
			walked[index] = {
				.image = index < system_frames ? "Metal" :
								 "KosmicKrisp",
				.offset = 0x1000 + index,
				.system = index < system_frames};
	};
	Stack stack{};
	walk(31);
	keep_frames(stack, walked);
	require(stack.count == stack_frame_limit &&
		stack.gap_at == stack_head_frames &&
		stack.omitted == 31 - stack_head_frames);
	require(stack.frames[0].offset == 0x1000 &&
		stack.frames[stack_head_frames - 1].offset ==
			0x1000 + stack_head_frames - 1 &&
		stack.frames[stack_head_frames].offset == 0x1000 + 31 &&
		stack.frames[stack_frame_limit - 1].offset ==
			0x1000 + 31 + stack_frame_limit - stack_head_frames -
				1,
		"not the first frames of ours");
	/* With few system frames nothing is left out. */
	walk(stack_head_frames);
	keep_frames(stack, walked);
	require(stack.count == stack_frame_limit && stack.omitted == 0 &&
		stack.frames[stack_frame_limit - 1].offset ==
			0x1000 + stack_frame_limit - 1);
	/* Nor where everything fits, or nothing is ours. */
	walk(10);
	keep_frames(stack, std::span{walked}.first(12));
	require(stack.count == 12 && stack.omitted == 0 &&
		stack.frames[11].offset == 0x1000 + 11);
	walk(walked.size());
	keep_frames(stack, walked);
	require(stack.count == stack_frame_limit && stack.omitted == 0 &&
		stack.frames[stack_frame_limit - 1].offset ==
			0x1000 + stack_frame_limit - 1);

	/* The record says what it left out, and lists a stack once. */
	Scene scene;
	walk(31);
	keep_frames(scene.probe.stack, walked);
	scene.post();
	(void)scene.look();
	scene.figures.beginCall(GraphicsActivity::command, 0x207, 3);
	require(scene.after(3 * second));
	require(scene.after(12 * second));
	std::string slot(slot_bytes, '\0');
	slot.resize(scene.log.format(
		slot.data(), slot.size(), 1'700'000'000, 1'700'000'100));
	const std::size_t listed = slot.find("KosmicKrisp [image+0x101f]\n");
	require(slot.find("  ... 25 frames of system libraries not listed ...\n"
			  "  KosmicKrisp [image+0x101f]\n") !=
			std::string::npos,
		"the record does not say what it left out");
	require(slot.find("KosmicKrisp [image+0x101f]\n", listed + 1) ==
			std::string::npos &&
			slot.find("(waiting): in the same frames as stack 1 "
				  "above\n") != std::string::npos,
		"a stack is listed twice");
}

void the_slot_holds_whole_entries_and_no_more()
{
	Scene scene;
	scene.probe.stack = two_frames();
	scene.probe.stack.count = stack_frame_limit;
	scene.probe.stack.gap_at = stack_head_frames;
	scene.probe.stack.omitted = 40;
	scene.probe.varied = true;
	for (std::size_t index = 0; index < stack_frame_limit; ++index)
		scene.probe.stack.frames[index] = {
			.image = "a-framework-with-a-rather-long-name.dylib",
			.offset = 0xffffffffffffULL,
			.symbol = "a_function_whose_name_is_longer_than_the_line_"
				  "takes_and_is_cut_short_there_rather_than_"
				  "wrapping_the_line",
			.symbol_offset = 0xfffffULL};
	for (int stall = 0; stall < 6; ++stall) {
		scene.post();
		(void)scene.look();
		scene.figures.beginCall(GraphicsActivity::command, 0x207, 3);
		require(scene.after(3 * second));
		scene.figures.endCall();
		scene.figures.beginCall(GraphicsActivity::command, 0x105, 3);
		fake_now += 2 * second;
		scene.figures.endCall();
		(void)scene.look();
		require(scene.after(12 * second));
		scene.answer();
		require(scene.after(millisecond));
	}
	for (const std::size_t size :
	     {slot_bytes, std::size_t{2048}, std::size_t{64}, std::size_t{2}}) {
		std::string slot(size, 'x');
		const std::size_t used = scene.log.format(slot.data(), size,
			1'700'000'000, 1'700'000'100);
		require(used < size && slot[used] == '\0',
			"the slot overran its size");
		const std::string_view text{slot.data(), used};
		/* Below 256 bytes the two first lines themselves do not fit. */
		require(text.empty() || text.back() == '\n' || size < 256,
			"an entry was cut");
	}
	std::string slot(slot_bytes, '\0');
	slot.resize(scene.log.format(
		slot.data(), slot.size(), 1'700'000'000, 1'700'000'100));
	require(slot.find("\nstall 1, 3 s snapshot:") != std::string::npos &&
			slot.find("\nstall 6, recovered:") != std::string::npos,
		"the first stall or the newest record is missing");
	/* The longest entry there is holds its whole stack. */
	const std::size_t first = slot.find("\nstall 1, 3 s snapshot:");
	const std::string_view entry{std::string_view{slot}.substr(
		first, slot.find("\nstall ", first + 1) - first)};
	std::size_t lines = 0;
	for (std::size_t at = entry.find(" [image+0x"); at != entry.npos;
	     at = entry.find(" [image+0x", at + 1))
		++lines;
	require(lines == stack_frame_limit, "a stack was cut");
	/* Every slow call keeps its two lines, with or without a stack, in a
	 * slot the records alone would fill too. */
	for (const std::size_t size : {slot_bytes, slot_bytes / 2}) {
		std::string text(size, '\0');
		text.resize(scene.log.format(text.data(), text.size(),
			1'700'000'000, 1'700'000'100));
		std::size_t slow = 0;
		for (std::size_t at = text.find("\nslow call: ");
		     at != std::string::npos;
		     at = text.find("\nslow call: ", at + 1))
			++slow;
		require(slow == scene.log.long_count() && slow != 0,
			"a slow call's lines were left out");
	}
}

/* The figures count since the app started; a guest that restarts in it has
 * a record of its own. */
void a_restarted_guest_begins_a_record_of_its_own()
{
	Scene scene;
	scene.figures.noteHold(true);
	scene.figures.noteHold(false);
	scene.figures.noteErrorReply(0x1205);
	scene.figures.noteRendererError(7);
	scene.figures.noteParked();
	scene.figures.noteParked();
	scene.figures.noteParkReleasedByBound();
	scene.figures.beginReclaim();
	fake_now += 20 * millisecond;
	scene.figures.endReclaim();
	scene.post();
	{
		const uml::platform::ScopedGraphicsCall call(scene.figures,
			GraphicsActivity::command, 0x207, 3);
		fake_now += 1500 * millisecond;
	}
	scene.answer();
	scene.figures.noteRetirement(GraphicsRetirement::signalled);
	require(scene.look() && scene.log.long_calls() == 1);

	Log restarted{fake_now, scene.figures.snapshot()};
	require(!restarted.look(fake_now, scene.figures, scene.probe) &&
			restarted.long_calls() == 0,
		"an earlier session's slow call was listed again");
	scene.post();
	require(!restarted.look(fake_now, scene.figures, scene.probe));
	fake_now += first_record_ns;
	require(restarted.look(fake_now, scene.figures, scene.probe));
	const Record &record = restarted.record(0);
	const auto &figures = record.figures;
	require(figures.queue.kicks == 1 && figures.queue.completions == 0 &&
		figures.queue.written == 0 && figures.holds == 0 &&
		figures.errorReplies == 0 && figures.lastErrorReply == 0 &&
		figures.rendererErrors == 0 && figures.lastRendererError == 0 &&
		figures.parkedRequests == 0 && figures.parkReleasedByBound == 0 &&
		figures.reclaim.count == 0 && figures.reclaim.lastNs == 0);
	for (const std::uint64_t retired : record.retired)
		require(retired == 0);

	/* A call the earlier session began and this one saw end. */
	scene.figures.beginCall(GraphicsActivity::command, 0x207, 3);
	fake_now += 100 * millisecond;
	Log during{fake_now, scene.figures.snapshot()};
	fake_now += 2 * second;
	scene.figures.endCall();
	require(during.look(fake_now, scene.figures, scene.probe) &&
		during.long_calls() == 1);
	std::string slot(slot_bytes, '\0');
	slot.resize(during.format(slot.data(), slot.size(), 0, 0));
	require(slot.find("; began before the guest started, took 2.100 s") !=
			std::string::npos,
		slot);
}

void an_entry_has_the_wall_time_it_happened_at()
{
	Scene scene;
	scene.post();
	(void)scene.look();
	/* Ten minutes asleep, which the figures' clock does not count. */
	fake_slept_ms = 600'000;
	require(scene.after(first_record_ns));
	require(scene.log.record(0).utc_ms == 1'700'000'603'000);
	{
		const uml::platform::ScopedGraphicsCall call(scene.figures,
			GraphicsActivity::command, 0x207, 3);
		fake_now += 2 * second;
	}
	/* The watch sees the call a while after it ended, and the device has
	 * slept again in between. */
	fake_slept_ms += 600'000;
	require(scene.after(250 * millisecond));
	require(scene.log.long_call(0).ended_utc_ms == 1'700'000'605'000);
	const std::string text = scene.text();
	require(text.find("\nstall 1, 3 s snapshot: 2023-11-14T22:23:23Z, at "
			  "3.000 s, ") != std::string::npos &&
			text.find("\nslow call: ended 2023-11-14T22:23:25Z; began "
				  "at 3.000 s, took 2.000 s: ") != std::string::npos,
		text);
}

void a_queue_wait_takes_the_driver_threads_stacks()
{
	Scene scene;
	scene.probe.stack = queue_wait();
	scene.probe.busy = 1;
	scene.probe.threads[0] = {Queue::threaded_context, compiling(0xaaa)};
	scene.post();
	(void)scene.look();
	scene.figures.beginCall(GraphicsActivity::command, 0x207, 3);
	require(scene.after(3 * second), "no record at 3 s");
	const Record &first = scene.log.record(0);
	require(first.peers.looked && first.peers.busy == 1 &&
			first.peers.count == 1 &&
			first.peers.found[0].stack.frames[0].offset == 0xaaa,
		"the record lacks the thread it waited for");
	/* The call that ends was sampled as it turned slow, both threads. */
	scene.figures.endCall();
	require(scene.look() && scene.log.long_count() == 1);
	const LongCall &kept = scene.log.long_call(0);
	require(kept.stack.taken && kept.peers.looked && kept.peers.count == 1,
		"the slow call lacks the thread it waited for");

	const std::string text = scene.text();
	const std::size_t service =
		text.find(" where the service thread was (waiting, stack 1), "
			  "innermost first:\n");
	const std::size_t worker =
		text.find(" a driver thread at a job then, the threaded "
			  "context's worker (running, stack 2), innermost "
			  "first:\n  MesaGallium kk_compile_shaders+0x10 "
			  "[image+0xaaa]\n");
	require(service != std::string::npos && worker != std::string::npos &&
			service < worker,
		text);
	/* The same frames again are pointed to. */
	require(text.find(" where the service thread was (waiting): in the "
			  "same frames as stack 1 above\n a driver thread at "
			  "a job then, the threaded context's worker "
			  "(running): in the same frames as stack 2 above\n") !=
			std::string::npos,
		text);
}

void a_queue_wait_with_no_thread_at_a_job_says_so()
{
	Scene scene;
	scene.probe.stack = queue_wait();
	scene.post();
	(void)scene.look();
	require(scene.after(3 * second));
	require(scene.probe.sweeps == 1 && scene.log.record(0).peers.looked &&
		scene.log.record(0).peers.count == 0);
	const std::string text = scene.text();
	require(text.find(" the thread it waited for: none of the driver's "
			  "queue threads was found at a job\n") !=
				std::string::npos &&
			text.find("a driver thread at a job then") ==
				std::string::npos,
		text);
}

void only_a_queue_wait_takes_the_driver_threads()
{
	/* A compile on the service thread waits for another process. */
	Scene scene;
	scene.probe.stack = stack_of(true,
		{system_frame(0x3000),
			driver_frame("staged_library", 0x770000),
			driver_frame("staged_sync", 0x880000)});
	scene.probe.busy = 1;
	scene.post();
	(void)scene.look();
	require(scene.after(3 * second));
	require(scene.probe.sweeps == 0 && !scene.log.record(0).peers.looked);
	require(scene.text().find("the thread it waited for") ==
		std::string::npos);
	Stack wait = queue_wait();
	require(waits_for_queue(wait));
	wait.frames[1] = driver_frame("_util_queue_fence_wait_timeout", 0x1);
	require(waits_for_queue(wait));
	wait.taken = false;
	require(!waits_for_queue(wait));
}

/* With its queue full the service thread waits for room, behind the worker. */
void a_wait_for_room_in_a_queue_takes_the_driver_threads()
{
	Scene scene;
	scene.probe.stack = stack_of(true,
		{system_frame(0x2000), driver_frame("cnd_wait", 0x10000),
			driver_frame("util_queue_add_job_locked", 0x20000),
			driver_frame("staged_flush", 0x330000)});
	scene.probe.busy = 1;
	scene.probe.threads[0] = {Queue::threaded_context, compiling(0x1000)};
	scene.post();
	(void)scene.look();
	require(scene.after(3 * second));
	require(scene.probe.sweeps == 1 && scene.log.record(0).peers.looked);
	require(scene.text().find(" a driver thread at a job then, the threaded"
				  " context's worker") != std::string::npos,
		scene.text());
}

/* A thread only passing through the enqueue waits for nobody: running in it,
 * woken in its condition wait, or blocked in an allocation or a thread's
 * creation inside it. */
void passing_through_an_enqueue_takes_no_driver_threads()
{
	const Frame enqueue =
		driver_frame("util_queue_add_job_locked", 0x20000);
	const Frame flush = driver_frame("staged_flush", 0x330000);
	const Frame condition = driver_frame("cnd_wait", 0x10000);
	const Frame allocation{
		"libsystem_malloc.dylib", 0x4000, "calloc", 0x10, true};
	const Stack passing[] = {
		stack_of(false, {enqueue, flush}),
		stack_of(false, {condition, enqueue, flush}),
		stack_of(true,
			{system_frame(0x2000), allocation, enqueue, flush}),
		stack_of(true,
			{system_frame(0x2000),
				driver_frame("staged_thread_create", 0x30000),
				enqueue, flush}),
		/* The condition wait has to be inside the enqueue. */
		stack_of(true,
			{system_frame(0x2000), enqueue, condition, flush}),
	};
	for (const Stack &stack : passing) {
		Scene scene;
		scene.probe.stack = stack;
		scene.probe.busy = 1;
		scene.probe.threads[0] = {
			Queue::threaded_context, compiling(0x1000)};
		scene.post();
		(void)scene.look();
		require(scene.after(3 * second));
		require(scene.probe.sweeps == 0 &&
				!scene.log.record(0).peers.looked,
			scene.text());
		require(scene.text().find("thread it waited for") ==
					std::string::npos &&
				scene.text().find("a driver thread at a job") ==
					std::string::npos,
			scene.text());
	}
}

/* A slot with room for the service thread's stack but not for the driver
 * threads' says that theirs were left out; one with less says so of both. */
void a_full_slot_keeps_the_service_threads_stack_first()
{
	Scene scene;
	scene.probe.stack = queue_wait();
	scene.probe.busy = 1;
	Stack work = compiling(0x1000);
	for (; work.count < peer_frame_limit; ++work.count)
		work.frames[work.count] = driver_frame(
			"staged_compile_of_a_long_named_variant0",
			0x400000 + work.count);
	scene.probe.threads[0] = {Queue::threaded_context, work};
	scene.figures.beginCall(GraphicsActivity::command, 0x207, 7);
	require(!scene.after(graphicsLongCallNs));
	scene.figures.endCall();
	require(scene.look());
	bool service_alone = false;
	bool neither = false;
	for (std::size_t size = slot_bytes; size >= 512; size -= 16) {
		std::string slot(size, '\0');
		slot.resize(scene.log.format(
			slot.data(), slot.size(), 1'700'000'000, 1'700'000'100));
		const bool service = slot.find(" where the service thread was") !=
			std::string::npos;
		if (slot.find(" the stacks of the driver's threads at a job were"
			      " left out for room\n") != std::string::npos) {
			require(service &&
					slot.find(" a driver thread at a job") ==
						std::string::npos,
				slot);
			service_alone = true;
		}
		if (slot.find(" the stacks taken here were left out for room\n") !=
			std::string::npos) {
			require(!service, slot);
			neither = true;
		}
	}
	require(service_alone && neither);
}

void more_threads_at_a_job_than_are_kept_are_counted()
{
	Scene scene;
	scene.probe.stack = queue_wait();
	scene.probe.busy = 5;
	scene.probe.threads[0] = {Queue::threaded_context, compiling(0xaaa)};
	scene.probe.threads[1] = {Queue::submit, compiling(0xbbb)};
	scene.post();
	(void)scene.look();
	require(scene.after(3 * second));
	const std::string text = scene.text();
	require(scene.log.record(0).peers.count == peer_limit &&
			text.find(", the driver's submit thread (running") !=
				std::string::npos &&
			text.find(" and 3 more driver threads at a job, not "
				  "listed\n") != std::string::npos,
		text);
}

void the_queue_threads_are_told_apart_by_name()
{
	require(queue_of("Andarium:gdrv0") == Queue::threaded_context);
	require(queue_of("gdrv0") == Queue::threaded_context);
	require(queue_of("a:b:gdrv12") == Queue::threaded_context);
	require(queue_of("Andarium:zfq0") == Queue::submit);
	require(queue_of("Andarium:zcfq3") == Queue::pipeline_cache);
	require(queue_of("zcq0") == Queue::pipeline_cache);
	for (const std::string_view other : {"", "gdrv", "gdrv0x", "xgdrv0",
		     "Andarium:disk$0", "uml-gpu-watch", "zfq:"})
		require(!queue_of(other), "a thread of no queue");
}

void a_queue_thread_is_at_a_job_past_its_wait_for_the_next()
{
	const std::array<Frame, 6> idle{system_frame(1), system_frame(2),
		driver_frame("cnd_wait", 3),
		driver_frame("util_queue_thread_func", 4),
		driver_frame("impl_thrd_routine", 5), system_frame(6)};
	require(!at_a_job(idle), "a waiting queue thread is at a job");
	const std::array<Frame, 5> working{system_frame(1),
		driver_frame("kk_compile_shaders", 2),
		driver_frame("staged_batch", 3),
		driver_frame("util_queue_thread_func", 4),
		driver_frame("impl_thrd_routine", 5)};
	require(at_a_job(working), "a compiling thread is at no job");
	/* A thread that waits for a fence inside its job is at one. */
	const std::array<Frame, 4> fenced{system_frame(1),
		driver_frame("_util_queue_fence_wait", 2),
		driver_frame("staged_batch", 3),
		driver_frame("util_queue_thread_func", 4)};
	require(at_a_job(fenced));
	/* Without names nothing is told, unless the walk could not reach the
	 * loop. */
	std::array<Frame, stack_walk_limit> deep{};
	for (std::size_t index = 0; index < deep.size(); ++index)
		deep[index] = system_frame(index + 1);
	require(!at_a_job(std::span{deep}.first(deep.size() - 1)));
	require(at_a_job(deep), "a walk cut short is at no job");

	/* The record keeps a job's frames without the loop and below. */
	const Stack kept = peer_stack(working, false);
	require(kept.taken && !kept.waiting && kept.count == 3 &&
		kept.frames[2].offset == 3 && kept.omitted == 0);
	/* A compile deep in the system's libraries keeps what asked for it. */
	std::array<Frame, 40> compile{};
	for (std::size_t index = 0; index < compile.size(); ++index)
		compile[index] = index < 20 ?
			system_frame(index) :
			driver_frame(index == 39 ? "util_queue_thread_func" :
						   "kk_compile_shaders",
				index);
	const Stack deeper = peer_stack(compile, true);
	require(deeper.count == peer_frame_limit &&
		deeper.gap_at == peer_head_frames &&
		deeper.omitted == 20 - peer_head_frames &&
		deeper.frames[peer_head_frames].offset == 20);
}

void a_call_about_to_turn_slow_is_looked_at_when_it_does()
{
	Scene scene;
	scene.figures.beginCall(GraphicsActivity::command, 0x207, 3);
	const std::uint64_t began = fake_now;
	require(!scene.look() && scene.log.due_ns() == 0, "a young call");
	require(!scene.after(graphicsLongCallNs - sample_lead_ns - 1));
	require(scene.log.due_ns() == 0, "a look asked for too soon");
	require(!scene.after(1));
	require(scene.log.due_ns() == began + graphicsLongCallNs);
	require(scene.probe.samples == 0, "a call that is not slow was sampled");
	require(!scene.after(sample_lead_ns));
	require(scene.probe.samples == 1 && scene.log.due_ns() == 0);
	scene.figures.endCall();
	require(scene.look() && scene.log.long_call(0).stack.taken);
}

void a_slow_call_keeps_its_stack_when_the_next_is_sampled_first()
{
	Scene scene;
	scene.probe.varied = true;
	scene.figures.beginCall(GraphicsActivity::command, 0x207, 3);
	require(!scene.after(graphicsLongCallNs));
	scene.figures.endCall();
	/* The watch is late: the next call is slow already when it looks. */
	scene.figures.beginCall(GraphicsActivity::command, 0x105, 3);
	require(scene.after(graphicsLongCallNs));
	require(scene.probe.samples == 2 && scene.log.long_count() == 1 &&
		scene.log.long_call(0).stack.taken &&
		scene.log.long_call(0).stack.frames[0].offset == 1);
}

/* A session as long calls make them: waits in the same frames, compiles in
 * deep stacks that differ at the top, all in the slot with their stacks. */
void the_slot_fits_the_stacks_of_a_long_session()
{
	static const char *const names[] = {
		"_ZN6staged7Service15serveOneRequestEiRKNSt3__16atomicIbEExxxxxxxxxx",
		"_ZN6staged6Device15handleOneCommandENSt3__14spanIKhLmxxxxxxxxxx",
		"_ZN6staged8Renderer16finishOneRequestEjjyxxxxxxxxx"};
	const auto service = [] {
		Stack stack = queue_wait();
		for (std::size_t index = 0; index < 12; ++index)
			stack.frames[stack.count++] = {"KRuntime_Android_6_18_4K",
				0x800000 + index, names[index % 3], 0x100, false};
		return stack;
	}();
	const auto work = [](std::uint64_t at) {
		Stack stack{};
		stack.taken = true;
		stack.count = peer_frame_limit;
		for (std::size_t index = 0; index < stack.count; ++index)
			stack.frames[index] = {"KosmicKrisp",
				index < 4 ? at + index : 0xe0000 + index,
				"staged_compile_of_a_long_named_variant0", 0x100,
				false};
		return stack;
	};
	Scene scene;
	scene.probe.stack = service;
	scene.probe.busy = 1;
	for (std::uint64_t stall = 0; stall < 2; ++stall) {
		scene.probe.threads[0] = {Queue::threaded_context,
			work(0x1000 * (stall + 1))};
		scene.post();
		(void)scene.look();
		scene.figures.beginCall(GraphicsActivity::command, 0x207, 7);
		require(scene.after(3 * second));
		scene.figures.endCall();
		(void)scene.look();
		scene.answer();
		(void)scene.after(millisecond);
	}
	for (std::uint64_t call = 0; call < 6; ++call) {
		scene.probe.threads[0] = {Queue::threaded_context,
			work(0x10000 * (call + 1))};
		scene.figures.beginCall(GraphicsActivity::command, 0x207, 7);
		require(!scene.after(graphicsLongCallNs));
		fake_now += second;
		scene.figures.endCall();
		require(scene.look());
	}
	const std::string text = scene.text();
	require(scene.log.long_count() == uml::platform::graphicsLongCalls &&
			text.find("left out for room") == std::string::npos &&
			text.find("no stack was taken") == std::string::npos,
		text);
	std::size_t stacks = 0;
	for (std::size_t at = text.find(" where the service thread was");
	     at != std::string::npos;
	     at = text.find(" where the service thread was", at + 1))
		++stacks;
	/* The two records with stacks, and the eight slow calls. */
	require(stacks == 10, text);

	/* A slot with no room says what it left out, and keeps every call. */
	std::string small(4096, '\0');
	small.resize(scene.log.format(
		small.data(), small.size(), 1'700'000'000, 1'700'000'100));
	require(small.find(" the stacks taken here were left out for room\n") !=
			std::string::npos,
		small);
	std::size_t slow = 0;
	for (std::size_t at = small.find("\nslow call: ");
	     at != std::string::npos; at = small.find("\nslow call: ", at + 1))
		++slow;
	require(slow == scene.log.long_count(), small);
}

/* The same text whatever the machine: Andarium's parser reads the golden
 * file. */
std::string golden_text()
{
	Scene scene;
	scene.probe.pressure = 2;
	scene.figures.noteHold(true);
	scene.figures.noteHold(false);
	scene.figures.beginCall(GraphicsActivity::command, 0x207, 3);
	scene.figures.beginPhase(GraphicsPhase::fenceCreate);
	require(!scene.after(1500 * millisecond));
	scene.figures.endPhase();
	scene.figures.endCall();
	require(scene.look());
	scene.post();
	scene.figures.noteDispatched(1);
	scene.figures.beginCall(
		GraphicsActivity::command, 0x105, 3, 0x1000, 0);
	require(!scene.look());
	require(scene.after(3 * second));
	scene.figures.endCall();
	scene.figures.beginReclaim();
	fake_now += 20 * millisecond;
	scene.figures.endReclaim();
	scene.figures.noteErrorReply(0x1205);
	hold_fence(scene, 40);
	scene.probe.stack = queue_wait();
	scene.probe.busy = 1;
	scene.probe.threads[0] = {Queue::threaded_context, compiling(0xaaa)};
	require(scene.after(13 * second));
	release_fence(scene, GraphicsRetirement::signalled);
	scene.answer();
	require(scene.after(500 * millisecond));
	/* A Vulkan context's ring thread, held in a pipeline compile. */
	scene.figures.noteVenusContexts(1);
	scene.probe.rings = {
		{.port = 9, .context = 4, .cpu_ns = 5, .waiting = true}};
	scene.probe.ring = {
		.stack = stack_of(true,
			{system_frame(0x3000),
				driver_frame("mtl_new_render_pipeline", 0x770000),
				driver_frame(
					"vkr_dispatch_vkCreateGraphicsPipelines",
					0x880000)}),
		.in_command = true,
		.compile = true};
	require(!scene.look());
	require(scene.after(ring_hold_ns));
	scene.probe.rings[0].cpu_ns = 6;
	require(scene.after(250 * millisecond));
	return scene.text();
}

/* A reader that looks while the service thread writes gets a whole call and
 * whole fences, or is told that it got neither. */
void a_look_never_mixes_two_writes()
{
	GraphicsWaitFigures figures;
	std::atomic<bool> stop{false};
	std::thread writer{[&] {
		for (std::uint32_t value = 1; !stop.load(std::memory_order_relaxed);
		     ++value) {
			figures.noteFences(value, value, value, value, value, value);
			figures.beginCall(GraphicsActivity::command, value, value,
				value, value);
			figures.endCall();
			figures.noteFences(0, 0, 0, 0, 0, 0);
		}
	}};
	bool whole = true;
	std::uint64_t looks = 0;
	const std::uint64_t until = figures.now() + 300 * millisecond;
	while (figures.now() < until) {
		const auto seen = figures.snapshot();
		if (seen.torn())
			continue;
		++looks;
		const std::uint32_t held = seen.fences.pending;
		whole = whole && seen.fences.sinceNs == held &&
			seen.fences.context == held && seen.fences.ring == held &&
			seen.fences.command == held && seen.fences.polls == held;
		const bool idle = seen.call.activity == GraphicsActivity::idle;
		whole = whole && idle == (seen.call.startNs == 0) &&
			seen.call.command == seen.call.context &&
			seen.call.sizeA == seen.call.command &&
			seen.call.sizeB == seen.call.command;
	}
	stop = true;
	writer.join();
	require(whole, "a look mixed two writes");
	require(looks > 1000, "hardly a look was whole");
}

/* The count of ring changes is what makes a reader look: the contexts read
 * with it are no older. */
void a_look_reads_contexts_no_older_than_their_count()
{
	GraphicsWaitFigures figures;
	std::atomic<bool> stop{false};
	/* As many contexts as changes, one more each time. */
	std::thread writer{[&] {
		for (std::size_t made = 1; !stop.load(std::memory_order_relaxed);
		     ++made)
			figures.noteVenusContexts(made);
	}};
	/* Bounded by what was looked at, not by time: on a loaded host the
	 * threads may run little for long. The time is only against a hang. */
	constexpr std::uint64_t wanted_looks = 2'000'000;
	constexpr std::uint64_t wanted_moves = 1'000;
	std::uint64_t older = 0;
	std::uint64_t looks = 0;
	/* Looks that found the writer further on than the one before. */
	std::uint64_t moves = 0;
	std::uint64_t last = 0;
	const std::uint64_t guard = figures.now() + 120 * second;
	while ((looks < wanted_looks || moves < wanted_moves) &&
	       figures.now() < guard) {
		const auto seen = figures.snapshot();
		++looks;
		older += seen.venusContexts < seen.venusRingChanges ? 1 : 0;
		moves += seen.venusRingChanges != last ? 1 : 0;
		last = seen.venusRingChanges;
	}
	stop = true;
	writer.join();
	require(older == 0, std::to_string(older) + " of " +
				    std::to_string(looks) +
				    " looks read older contexts");
	require(looks >= wanted_looks && moves >= wanted_moves,
		"hang guard of 120 s: " + std::to_string(looks) + " looks, " +
			std::to_string(moves) + " after a new change");
}

/* A guest that restarts is served by a new connection. A first kick that
 * stalls before the transport takes it from the ring says nothing of how far
 * the last connection's ring was taken. */
void a_new_connection_does_not_give_the_last_ones_position()
{
	Scene scene;
	scene.post();
	scene.figures.noteDispatched(40000);
	scene.answer();
	scene.figures.noteConnectionEnded();
	Log restarted{fake_now, scene.figures.snapshot()};
	const auto text = [&restarted] {
		std::string slot(slot_bytes, '\0');
		slot.resize(restarted.format(slot.data(), slot.size(), 0, 0));
		return slot;
	};
	scene.post();
	require(!restarted.look(fake_now, scene.figures, scene.probe));
	fake_now += first_record_ns;
	require(restarted.look(fake_now, scene.figures, scene.probe));
	require(text().find(" control queue: guest posted 2, device returned 1"
			    " (ring positions, they wrap at 65536)\n") !=
				std::string::npos &&
			text().find("device took up to") == std::string::npos,
		text());
	/* Said again, the position is given, 0 as any other. */
	scene.figures.noteDispatched(0);
	fake_now += second_record_ns - first_record_ns;
	require(restarted.look(fake_now, scene.figures, scene.probe));
	require(text().find(" device returned 1, device took up to 0 (ring "
			    "positions") != std::string::npos,
		text());
}

/* The session ends while the service thread is in the middle of writing what
 * it does: the record says that it could not read it, and gives no half of it
 * and no idleness. */
void a_record_closed_over_a_write_says_so()
{
	GraphicsWaitFigures figures;
	std::uint16_t available = 1;
	std::uint16_t used = 0;
	figures.publishRing(&available, &used);
	FakeProbe probe;
	std::atomic<bool> stop{false};
	std::thread writer{[&] {
		for (std::uint32_t value = 1; !stop.load(std::memory_order_relaxed);
		     ++value) {
			figures.noteFences(value, value, value, value, value, value);
			figures.beginCall(GraphicsActivity::command, value, value,
				value, value);
			figures.endCall();
			figures.noteFences(0, 0, 0, 0, 0, 0);
		}
	}};
	bool whole = true;
	bool call_unread = false;
	bool fences_unread = false;
	const std::uint64_t until = figures.now() + 20 * second;
	while (!(call_unread && fences_unread) && figures.now() < until) {
		Log log{session_start, figures.snapshot()};
		/* Enough looks that the queue's own wait holds the stall open,
		 * whatever fences the writer showed. */
		std::uint64_t now = session_start;
		for (int look = 0; look < 20; ++look, now += second)
			(void)log.look(now, figures, probe);
		if (!log.close(now, figures, probe) ||
		    log.record(log.record_count() - 1).kind != Freeze::open)
			continue;
		const auto &seen = log.record(log.record_count() - 1).figures;
		if (!seen.callTorn)
			whole = whole && seen.call.command == seen.call.context;
		if (!seen.fencesTorn)
			whole = whole &&
				seen.fences.pending == seen.fences.context;
		std::string slot(slot_bytes, '\0');
		slot.resize(log.format(slot.data(), slot.size(), 0, 0));
		const auto open = slot.find("still waiting when the session ended");
		require(open != std::string::npos, slot);
		const std::string entry = slot.substr(open);
		const bool call_line = entry.find("\n service thread: not read, it "
						  "kept changing\n") !=
			std::string::npos;
		const bool fences_line = entry.find("\n fences the device holds: "
						    "not read, they kept "
						    "changing\n") !=
			std::string::npos;
		require(call_line == seen.callTorn &&
				fences_line == seen.fencesTorn,
			entry);
		call_unread = call_unread || call_line;
		fences_unread = fences_unread || fences_line;
	}
	stop = true;
	writer.join();
	require(whole, "a record mixed two writes");
	require(call_unread && fences_unread,
		"no record closed over a write said so");
}

/* The answers are in the ring and no fence is held, and the guest still
 * waits: it was not told. */
void an_interrupt_the_guest_did_not_take_is_a_wait()
{
	Scene scene;
	scene.post();
	(void)scene.look();
	++scene.used;
	scene.figures.noteCompleted(scene.used);
	scene.figures.noteSignal(GraphicsSignal::blocked);
	(void)scene.look();
	require(!scene.log.quiet(), "the watch would sleep through it");
	require(scene.after(3 * second));
	require(scene.log.record_count() == 1 &&
		scene.log.record(0).waited_ns == 3 * second);
	require(scene.text().find(" an interrupt has waited for the guest to "
				  "take it for 3.000 s\n") != std::string::npos);
	scene.figures.noteSignal(GraphicsSignal::written);
	require(scene.after(millisecond));
	require(scene.log.record(1).kind == Freeze::recovered);
}

/* A queue that is never idle after a stall still counts the next stall's
 * fences from just before it. */
void a_busy_queue_does_not_carry_an_earlier_stalls_fences()
{
	Scene scene;
	scene.post();
	(void)scene.look();
	require(scene.after(3 * second));
	scene.figures.noteRetirement(GraphicsRetirement::relaxed);
	scene.answer();
	scene.post();
	require(scene.after(millisecond));
	/* A request is in the ring at every look, and each is answered. */
	for (int round = 0; round < 20; ++round) {
		if (round == 10)
			scene.figures.noteRetirement(
				GraphicsRetirement::forced);
		scene.answer();
		scene.post();
		(void)scene.after(250 * millisecond);
	}
	require(scene.after(3 * second));
	const Record &second_stall =
		scene.log.record(scene.log.record_count() - 1);
	require(second_stall.stall == 2 &&
		second_stall.retired[static_cast<std::size_t>(
			GraphicsRetirement::relaxed)] == 0 &&
		second_stall.retired[static_cast<std::size_t>(
			GraphicsRetirement::forced)] == 0,
		"a fence retired before the stall was counted in it");
}

void the_slot_matches_the_golden_file(const char *path)
{
	const std::string text = golden_text();
	std::ifstream file{path};
	require(file.is_open(), "the golden file opens");
	const std::string golden{std::istreambuf_iterator<char>{file},
		std::istreambuf_iterator<char>{}};
	if (golden != text) {
		std::fputs(text.c_str(), stdout);
		require(false, "the slot differs from the golden file");
	}
}

/* A watch that parks is woken by the next activity, and one that would park
 * after activity it has not seen stays awake. */
void the_figures_wake_a_parked_watch()
{
	GraphicsWaitFigures figures{&fake_clock};
	const int queue = kqueue();
	require(queue >= 0);
	struct kevent event {};
	EV_SET(&event, 9, EVFILT_USER, EV_ADD | EV_CLEAR, 0, 0, nullptr);
	require(kevent(queue, &event, 1, nullptr, 0, nullptr) == 0);
	const auto woken = [queue] {
		struct kevent out {};
		const timespec wait{0, 50'000'000};
		return kevent(queue, nullptr, 0, &out, 1, &wait) == 1;
	};

	require(figures.park(queue, 9, figures.activityCount()));
	require(!woken());
	figures.noteKick();
	require(woken(), "a kick did not wake the watch");
	figures.noteKick();
	require(!woken(), "a watch that is awake was woken");

	const std::uint64_t seen = figures.activityCount();
	figures.beginCall(GraphicsActivity::command);
	require(!figures.park(queue, 9, seen),
		"a watch parked over activity it had not seen");
	figures.endCall();
	require(figures.park(queue, 9, figures.activityCount()));
	figures.noteHold(true);
	require(woken(), "the gate did not wake the watch");
	require(figures.park(queue, 9, figures.activityCount()));
	figures.beginCall(GraphicsActivity::hold);
	require(woken(), "a call did not wake the watch");
	(void)close(queue);
}

/* A ring thread in a compile it waits for. */
[[nodiscard]] RingSample compile_sample() noexcept
{
	return {.stack = stack_of(true,
			{system_frame(0x3000),
				driver_frame("mtl_new_render_pipeline", 0x770000),
				driver_frame(
					"vkr_dispatch_vkCreateGraphicsPipelines",
					0x880000)}),
		.in_command = true,
		.compile = true};
}

[[nodiscard]] RingSample idle_sample() noexcept
{
	return {.stack = stack_of(true, {system_frame(0x3100)}),
		.in_command = false,
		.compile = false};
}

/* Looks at least every second, as a watch that is up does: whether any of
 * them changed the record. */
[[nodiscard]] bool through(Scene &scene, std::uint64_t ns) noexcept
{
	bool changed = false;
	while (ns > 0) {
		const std::uint64_t step = std::min(ns, second);
		changed = scene.after(step) || changed;
		ns -= step;
	}
	return changed;
}

void a_ring_thread_held_in_a_command_is_kept_once_with_its_stack()
{
	Scene scene;
	scene.figures.noteVenusContexts(1);
	scene.probe.rings = {
		{.port = 7, .context = 3, .cpu_ns = 100, .waiting = true}};
	scene.probe.ring = compile_sample();
	const std::uint64_t began = fake_now;
	require(!scene.look() && !scene.log.quiet(), "a new ring thread");
	require(!scene.after(ring_hold_ns - sample_lead_ns - 1));
	require(scene.log.due_ns() == 0, "a look asked for too soon");
	require(!scene.after(1));
	require(scene.log.due_ns() == began + ring_hold_ns);
	require(scene.probe.ring_samples == 0, "a short hold was sampled");
	require(scene.after(sample_lead_ns), "no record of a held command");
	require(scene.probe.ring_samples == 1 && scene.log.ring_holds() == 1 &&
		scene.log.ring_hold_count() == 1 && !scene.log.quiet());
	const RingHold &kept = scene.log.ring_hold(0);
	require(kept.number == 1 && kept.thread == 1 && kept.context == 3 &&
		kept.since_ns == began && kept.held_ns == ring_hold_ns &&
		kept.state == Hold::held && kept.compile &&
		kept.stack.taken && kept.stack.count == 3);

	/* Written again when it reaches the stall's two times, not before. */
	require(!scene.after(second), "a held command was written again");
	require(!scene.after(second - 1));
	require(scene.after(1) && kept.held_ns == first_record_ns);
	require(!through(scene, second_record_ns - first_record_ns - 1));
	require(scene.after(1) && kept.held_ns == second_record_ns);
	require(scene.probe.ring_samples == 1, "a hold was sampled twice");
	std::string text = scene.text();
	require(text.find("ring threads in one command for 1 s or longer: 1\n") !=
				std::string::npos &&
			text.find("ring thread in one command: thread 1, of Vulkan "
				  "context 3, noticed ") != std::string::npos &&
			text.find("for at least 15.000 s, still in it\n"
				  " in a Metal compile: yes\n"
				  " where the ring thread was") !=
				std::string::npos &&
			text.find("mtl_new_render_pipeline") !=
				std::string::npos,
		text);

	scene.probe.rings[0].cpu_ns = 101;
	require(scene.after(250 * millisecond), "its end was not written");
	require(kept.state == Hold::went_on &&
		kept.held_ns == second_record_ns);
	text = scene.text();
	require(text.find(", then went on\n") != std::string::npos, text);
	require(scene.log.ring_holds() == 1);
}

void an_idle_ring_thread_is_sampled_once_and_never_kept()
{
	Scene scene;
	scene.figures.noteVenusContexts(1);
	scene.probe.rings = {
		{.port = 7, .context = 3, .cpu_ns = 100, .waiting = true}};
	scene.probe.ring = idle_sample();
	require(!scene.look() && !scene.after(ring_hold_ns));
	require(scene.probe.ring_samples == 1);
	/* The sweeps still owed for the new context. */
	for (unsigned look = 2; look < ring_find_looks; ++look)
		require(!scene.after(250 * millisecond));
	for (int look = 0; look < 240; ++look) {
		require(!scene.after(250 * millisecond));
		require(scene.log.quiet(), "an idle ring thread kept the watch up");
		require(scene.log.due_ns() == 0);
	}
	require(scene.probe.ring_samples == 1, "an idle thread was sampled again");
	/* The watch parks, and its next look is long after. */
	require(!scene.after(3600 * second) && scene.log.quiet() &&
		scene.probe.ring_samples == 1);
	require(scene.log.ring_holds() == 0);
	require(scene.text().find("ring thread") == std::string::npos,
		scene.text());
}

void many_short_commands_are_no_hold()
{
	Scene scene;
	scene.figures.noteVenusContexts(1);
	scene.probe.rings = {
		{.port = 7, .context = 3, .cpu_ns = 100, .waiting = true}};
	scene.probe.ring = compile_sample();
	for (int look = 0; look < 120; ++look) {
		scene.probe.rings[0].cpu_ns += 1000;
		require(!scene.after(250 * millisecond));
		require(!scene.log.quiet(), "a working ring thread is quiet");
	}
	require(scene.probe.ring_samples == 0 && scene.log.ring_holds() == 0);
}

void a_ring_thread_that_runs_is_not_sampled()
{
	Scene scene;
	scene.figures.noteVenusContexts(1);
	scene.probe.rings = {
		{.port = 7, .context = 3, .cpu_ns = 100, .waiting = false}};
	scene.probe.ring = compile_sample();
	require(!scene.look() && !through(scene, 10 * second));
	require(scene.probe.ring_samples == 0 && !scene.log.quiet());
	scene.probe.rings[0].waiting = true;
	require(scene.after(250 * millisecond));
	require(scene.log.ring_hold(0).held_ns ==
		10 * second + 250 * millisecond);
}

void a_sample_that_fails_is_not_taken_again()
{
	Scene scene;
	scene.figures.noteVenusContexts(1);
	scene.probe.rings = {
		{.port = 7, .context = 3, .cpu_ns = 100, .waiting = true}};
	require(!scene.look() && !scene.after(ring_hold_ns));
	require(scene.probe.ring_samples == 1);
	require(!through(scene, ring_find_looks * second));
	require(scene.probe.ring_samples == 1 && scene.log.quiet() &&
		scene.log.ring_holds() == 0);
}

void a_pause_and_a_gap_time_a_ring_thread_anew()
{
	Scene scene;
	scene.figures.noteVenusContexts(1);
	scene.probe.rings = {
		{.port = 7, .context = 3, .cpu_ns = 100, .waiting = true}};
	scene.probe.ring = compile_sample();
	require(!scene.look() && scene.after(ring_hold_ns));
	scene.figures.noteHold(true);
	require(scene.after(second), "a pause did not end the hold");
	require(scene.log.ring_hold(0).state == Hold::unseen &&
		scene.log.ring_hold(0).held_ns == ring_hold_ns &&
		scene.log.quiet());
	require(!scene.after(30 * second) && scene.probe.ring_samples == 1,
		"a paused thread was sampled");
	scene.figures.noteHold(false);
	require(!scene.look() && !scene.after(ring_hold_ns - 1));
	require(scene.probe.ring_samples == 1);
	require(scene.after(1), "no hold after the pause");
	require(scene.log.ring_holds() == 2 &&
		scene.log.ring_hold(1).thread == 1 &&
		scene.log.ring_hold(1).since_ns == fake_now - ring_hold_ns);

	/* The process did not run for a while: the hold ends where it was
	 * last seen, and the thread is timed anew. */
	require(scene.after(ring_gap_ns + 1));
	require(scene.log.ring_hold(1).state == Hold::unseen &&
		scene.log.ring_hold(1).held_ns == ring_hold_ns &&
		scene.log.ring_holds() == 2);
	require(!scene.after(ring_hold_ns - 1) && scene.after(1) &&
		scene.log.ring_holds() == 3);

	/* A gap as short as the watch's own lateness is no gap. */
	require(scene.after(ring_gap_ns) &&
		scene.log.ring_hold(2).state == Hold::held);
}

void a_ring_thread_that_goes_ends_its_hold()
{
	Scene scene;
	scene.figures.noteVenusContexts(1);
	scene.probe.rings = {
		{.port = 7, .context = 3, .cpu_ns = 100, .waiting = true},
		{.port = 8, .context = 4, .cpu_ns = 100, .waiting = true}};
	scene.probe.ring = compile_sample();
	require(!scene.look() && scene.after(ring_hold_ns));
	require(scene.log.ring_holds() == 2 && scene.probe.ring_samples == 2);
	require(scene.log.ring_hold(0).thread == 1 &&
		scene.log.ring_hold(1).thread == 2 &&
		scene.log.ring_hold(1).context == 4);
	scene.probe.rings.erase(scene.probe.rings.begin());
	require(scene.after(250 * millisecond));
	require(scene.log.ring_hold(0).state == Hold::unseen &&
		scene.log.ring_hold(1).state == Hold::held);
	scene.probe.rings[0].cpu_ns = 101;
	require(scene.after(250 * millisecond) &&
		scene.log.ring_hold(1).state == Hold::went_on);
}

void only_the_newest_holds_are_kept_and_the_close_writes_the_open_one()
{
	Scene scene;
	scene.figures.noteVenusContexts(1);
	scene.probe.rings = {
		{.port = 7, .context = 3, .cpu_ns = 100, .waiting = true}};
	scene.probe.ring = compile_sample();
	(void)scene.look();
	for (int hold = 0; hold < 6; ++hold) {
		++scene.probe.rings[0].cpu_ns;
		(void)scene.after(250 * millisecond);
		require(scene.after(ring_hold_ns));
	}
	require(scene.log.ring_holds() == 6 &&
		scene.log.ring_hold_count() == ring_hold_records);
	require(scene.log.ring_hold(0).number == 3 &&
		scene.log.ring_hold(ring_hold_records - 1).number == 6 &&
		scene.log.ring_hold(ring_hold_records - 1).state == Hold::held);
	const std::string text = scene.text();
	const std::size_t newest = text.find(", still in it\n");
	const std::size_t older = text.find(", then went on\n");
	require(newest != std::string::npos && older != std::string::npos &&
			newest < older,
		"the newest hold is not first");

	/* A slot with no room for the stacks still has every hold's line. */
	std::string small(1400, '\0');
	small.resize(scene.log.format(
		small.data(), small.size(), 1'700'000'000, 1'700'000'100));
	std::size_t lines = 0;
	for (std::size_t at = small.find("\nring thread in one command: ");
	     at != std::string::npos;
	     at = small.find("\nring thread in one command: ", at + 1))
		++lines;
	require(lines == ring_hold_records &&
			small.find(" the stack taken here was left out for "
				   "room\n") != std::string::npos,
		small);

	fake_now += second;
	require(scene.log.close(fake_now, scene.figures, scene.probe),
		"the close did not write the open hold");
	require(scene.log.ring_hold(ring_hold_records - 1).held_ns ==
		ring_hold_ns + second);
	require(scene.probe.ports_held() == 0, "a port was kept past the close");
}

void ring_threads_past_the_limit_are_not_followed()
{
	Scene scene;
	scene.figures.noteVenusContexts(1);
	for (std::uint32_t id = 1; id <= ring_limit + 6; ++id)
		scene.probe.rings.push_back({.port = id,
			.context = id,
			.cpu_ns = 1,
			.waiting = true});
	scene.probe.ring = idle_sample();
	require(!scene.look() && !scene.after(ring_hold_ns));
	require(scene.probe.ring_samples == ring_limit);
	require(scene.probe.ports_held() == static_cast<int>(ring_limit),
		"a port of a thread that is not followed was kept");
}

/* Finding the ring threads reads every thread of the process, so it is done
 * only while a Vulkan context is there, and then only after the rings may
 * have changed: the threads that are followed are read by their ports. */
void ring_threads_are_looked_for_only_when_they_may_have_changed()
{
	Scene scene;
	scene.probe.rings = {
		{.port = 7, .context = 3, .cpu_ns = 100, .waiting = true}};
	scene.probe.ring = compile_sample();
	require(!scene.look() && !through(scene, 10 * second));
	require(scene.probe.ring_finds == 0 && scene.probe.ring_reads == 0 &&
			scene.log.quiet(),
		"looked for with no Vulkan context");

	scene.figures.noteVenusContexts(1);
	for (unsigned look = 0; look < ring_find_looks; ++look)
		(void)scene.after(250 * millisecond);
	require(scene.probe.ring_finds == ring_find_looks &&
		scene.probe.ring_reads == 0 && scene.probe.ports_held() == 1);
	require(through(scene, 5 * second));
	require(scene.probe.ring_finds == ring_find_looks &&
			scene.probe.ring_reads != 0,
		"looked for again with nothing changed");
	require(scene.log.ring_holds() == 1);

	/* Another ring is found once the guest has asked for one. */
	scene.probe.rings.push_back(
		{.port = 8, .context = 3, .cpu_ns = 100, .waiting = true});
	(void)scene.after(250 * millisecond);
	require(scene.probe.ring_finds == ring_find_looks &&
		scene.probe.ports_held() == 1);
	scene.figures.noteVenusRingRequest();
	(void)scene.after(250 * millisecond);
	require(scene.probe.ring_finds == ring_find_looks + 1 &&
		scene.probe.ports_held() == 2);
	require(scene.log.ring_hold(0).state == Hold::held,
		"a sweep lost a hold");
	for (unsigned look = 0; look < 12; ++look)
		(void)scene.after(250 * millisecond);
	require(scene.log.ring_holds() == 2 &&
		scene.log.ring_hold(1).thread == 2);

	/* One that cannot be read any more is looked for at once. */
	const unsigned finds = scene.probe.ring_finds;
	require(finds == 2 * ring_find_looks);
	scene.probe.rings.erase(scene.probe.rings.begin());
	require(scene.after(250 * millisecond));
	require(scene.probe.ring_finds == finds + 1 &&
		scene.probe.ports_held() == 1);

	/* With the context gone its rings go, and the looks stop. */
	scene.probe.rings.clear();
	scene.figures.noteVenusContexts(0);
	require(scene.after(250 * millisecond));
	require(scene.probe.ports_held() == 0);
	const unsigned swept = scene.probe.ring_finds;
	const unsigned read = scene.probe.ring_reads;
	require(!through(scene, 10 * second));
	require(scene.probe.ring_finds == swept &&
			scene.probe.ring_reads == read && scene.log.quiet(),
		"looked for after the last context went");
}

/* A ring thread starts, and names itself, some time after it was asked for:
 * the watch must not park with sweeps for it still owed. */
void the_watch_stays_up_while_rings_are_still_looked_for()
{
	Scene scene;
	scene.figures.noteVenusContexts(1);
	for (unsigned look = 1; look < ring_find_looks; ++look) {
		(void)scene.after(250 * millisecond);
		require(!scene.log.quiet(), "quiet with sweeps owed");
	}
	(void)scene.after(250 * millisecond);
	require(scene.probe.ring_finds == ring_find_looks && scene.log.quiet(),
		"not quiet after the last sweep");

	/* A paused guest owes the watch nothing until it goes on. */
	scene.figures.noteVenusRingRequest();
	scene.figures.noteHold(true);
	(void)scene.after(250 * millisecond);
	require(scene.log.quiet(), "a paused guest kept the watch up");
	scene.figures.noteHold(false);
	(void)scene.after(250 * millisecond);
	require(!scene.log.quiet(), "the sweeps owed were forgotten");
}

/* A thread that ran while it was sampled was in another command, or in none. */
void a_sample_that_is_not_waiting_is_no_hold()
{
	Scene scene;
	scene.figures.noteVenusContexts(1);
	scene.probe.rings = {
		{.port = 7, .context = 3, .cpu_ns = 100, .waiting = true}};
	scene.probe.ring = compile_sample();
	scene.probe.ring.stack.waiting = false;
	require(!scene.look() && !scene.after(ring_hold_ns));
	require(scene.probe.ring_samples == 1 &&
		scene.probe.sampled_cpu_ns == 100 &&
		scene.log.ring_holds() == 0);
	scene.probe.ring.stack.waiting = true;
	require(!scene.after(second));
	scene.probe.rings[0].cpu_ns = 101;
	require(!scene.after(250 * millisecond));
	require(scene.after(ring_hold_ns));
	require(scene.probe.ring_samples == 2 &&
		scene.probe.sampled_cpu_ns == 101);
}

void the_ring_threads_are_told_apart_by_name()
{
	require(ring_of("vkr-ring-3") == 3u);
	require(ring_of("vkr-ring-4294967295") == 4294967295u);
	for (const std::string_view other : {"vkr-ring-", "vkr-ring-3x",
		     "vkr-ring--3", "vkr-ring-4294967296", "vkr-ringmon-3",
		     "vkr-queue-3", "avkr-ring-3", "uml-gpu-watch", ""})
		require(!ring_of(other), std::string{other});
}

void a_walk_says_whether_a_ring_thread_is_in_a_command()
{
	const auto walk = [](std::initializer_list<Frame> frames) {
		return std::vector<Frame>{frames};
	};
	const Frame loop = driver_frame("vkr_ring_thread", 0x10);
	/* Its own waits: for more, on a lock, and between looks. */
	require(!ring_in_command(walk(
		{system_frame(1), system_frame(2), loop, system_frame(3)})));
	for (const char *wait :
		{"cnd_wait", "mtx_lock", "thrd_yield", "vkr_ring_relax"})
		require(!ring_in_command(walk({system_frame(1),
				driver_frame(wait, 0x20), loop})),
			wait);
	/* A frame of its own with no name, or any other call of it. */
	require(ring_in_command(walk({system_frame(1),
		driver_frame("vkr_dispatch_vkWaitRingSeqnoMESA", 0x30),
		loop})));
	require(ring_in_command(walk({system_frame(1),
		{"MesaGallium", 0x40, nullptr, 0, false}, loop})));
	/* Below the loop is the thread's start. */
	require(!ring_in_command(walk({system_frame(1), loop,
		driver_frame("thrd_start", 0x50)})));
	/* No loop: a short walk tells nothing, a full one is deep in a call. */
	require(!ring_in_command(
		walk({system_frame(1), driver_frame("staged", 0x60)})));
	require(!ring_in_command(walk({})));
	require(ring_in_command(std::vector<Frame>(
		stack_walk_limit, system_frame(1))));

	const Stack stack = ring_stack(walk({system_frame(1),
					       driver_frame("staged", 0x60),
					       loop, system_frame(2)}),
		true);
	require(stack.taken && stack.waiting && stack.count == 2 &&
		stack.omitted == 0);
}

void a_walk_says_whether_it_is_a_metal_compile()
{
	for (const char *bridge : {"mtl_new_library",
		     "mtl_new_render_pipeline",
		     "mtl_new_compute_pipeline_state"}) {
		const std::array<Frame, 2> walked{
			system_frame(1), driver_frame(bridge, 0x10)};
		require(in_metal_compile(walked), bridge);
	}
	for (const char *symbol : {"-[MTLCompiler compileFunction:]",
		     "MTLLibraryBuilder::newLibraryWithSource"}) {
		const std::array<Frame, 1> walked{
			Frame{"Metal", 1, symbol, 0, true}};
		require(in_metal_compile(walked), symbol);
	}
	for (const Frame &frame : {
		     driver_frame("mtl_new_library_with_data", 0x10),
		     driver_frame("mtl_new_render_pipeline_descriptor", 0x10),
		     driver_frame("MTLCompiler_of_our_own", 0x10),
		     Frame{"Metal", 1, "-[_MTLDevice newBuffer]", 0, true},
		     system_frame(1)}) {
		const std::array<Frame, 1> walked{frame};
		require(!in_metal_compile(walked),
			frame.symbol != nullptr ? frame.symbol : "no name");
	}
}

} // namespace

/* The renderer's ring figures reach whoever asks through the source the GPU
 * device sets while its renderer is up: none before one is set and none once
 * it is cleared, and never more than the caller has room for. */
constexpr uml::platform::GraphicsRingFigures fake_rings[] = {
	{.context = 3, .ring = 7, .commandSeqno = 5, .commandStartNs = 90,
		.longCommandNs = 400, .longCommands = 2},
	{.context = 4, .ring = 8},
};

std::size_t fake_ring_source(
	uml::platform::GraphicsRingFigures *out, std::size_t max) noexcept
{
	std::size_t count = 0;
	for (const auto &ring : fake_rings) {
		if (count == max)
			break;
		out[count++] = ring;
	}
	return count;
}

void the_ring_figures_come_from_the_source_that_is_set()
{
	GraphicsWaitFigures figures;
	std::array<uml::platform::GraphicsRingFigures, 4> out {};
	require(figures.ringFiguresSource() == nullptr,
		"a source was set before one was given");
	require(figures.readRingFigures(out.data(), out.size()) == 0,
		"ring figures were read before a source was set");

	figures.setRingFiguresSource(&fake_ring_source);
	require(figures.ringFiguresSource() == &fake_ring_source,
		"the source that was set is not the one kept");
	require(figures.readRingFigures(out.data(), out.size()) == 2,
		"the source's rings were not read");
	require(out[0].context == 3 && out[0].ring == 7 &&
			out[0].commandSeqno == 5 && out[0].commandStartNs == 90 &&
			out[0].longCommandNs == 400 && out[0].longCommands == 2,
		"a ring's figures were not passed on whole");
	require(out[1].ring == 8, "the second ring was not passed on");
	require(figures.readRingFigures(out.data(), 1) == 1,
		"more rings were read than there was room for");
	require(figures.readRingFigures(out.data(), 0) == 0,
		"rings were read into no room");

	figures.setRingFiguresSource(nullptr);
	require(figures.ringFiguresSource() == nullptr,
		"the source was kept after it was cleared");
	require(figures.readRingFigures(out.data(), out.size()) == 0,
		"ring figures were read after the source was cleared");
}

int main(int argc, char **argv)
{
	try {
		an_ordinary_frame_writes_nothing();
		a_stalled_queue_is_frozen_at_three_and_fifteen_seconds_and_its_end();
		a_queue_that_moves_records_nothing();
		a_ring_the_transport_never_publishes_is_no_wait();
		each_way_a_fence_leaves_is_counted();
		a_fence_relaxed_then_forced_keeps_one_stall();
		a_closed_gate_ends_a_stall_and_starts_none();
		a_stall_open_at_the_end_is_recorded_open();
		a_kick_nobody_reads_keeps_the_watch_looking();
		the_service_call_is_named_with_its_time();
		a_long_call_is_kept_and_sampled_once();
		a_queue_wait_takes_the_driver_threads_stacks();
		a_queue_wait_with_no_thread_at_a_job_says_so();
		only_a_queue_wait_takes_the_driver_threads();
		a_wait_for_room_in_a_queue_takes_the_driver_threads();
		passing_through_an_enqueue_takes_no_driver_threads();
		a_full_slot_keeps_the_service_threads_stack_first();
		more_threads_at_a_job_than_are_kept_are_counted();
		the_queue_threads_are_told_apart_by_name();
		a_queue_thread_is_at_a_job_past_its_wait_for_the_next();
		a_call_about_to_turn_slow_is_looked_at_when_it_does();
		a_slow_call_keeps_its_stack_when_the_next_is_sampled_first();
		the_slot_fits_the_stacks_of_a_long_session();
		a_restarted_guest_begins_a_record_of_its_own();
		the_record_counts_what_the_parking_kept();
		a_new_connection_does_not_give_the_last_ones_position();
		a_record_closed_over_a_write_says_so();
		an_entry_has_the_wall_time_it_happened_at();
		only_the_first_stall_and_the_newest_records_are_kept();
		a_deep_stack_keeps_what_is_not_the_systems();
		the_slot_holds_whole_entries_and_no_more();
		the_figures_wake_a_parked_watch();
		a_look_never_mixes_two_writes();
		a_look_reads_contexts_no_older_than_their_count();
		an_interrupt_the_guest_did_not_take_is_a_wait();
		a_busy_queue_does_not_carry_an_earlier_stalls_fences();
		a_ring_thread_held_in_a_command_is_kept_once_with_its_stack();
		an_idle_ring_thread_is_sampled_once_and_never_kept();
		many_short_commands_are_no_hold();
		a_ring_thread_that_runs_is_not_sampled();
		a_sample_that_fails_is_not_taken_again();
		a_pause_and_a_gap_time_a_ring_thread_anew();
		a_ring_thread_that_goes_ends_its_hold();
		only_the_newest_holds_are_kept_and_the_close_writes_the_open_one();
		ring_threads_past_the_limit_are_not_followed();
		ring_threads_are_looked_for_only_when_they_may_have_changed();
		the_watch_stays_up_while_rings_are_still_looked_for();
		a_sample_that_is_not_waiting_is_no_hold();
		the_ring_threads_are_told_apart_by_name();
		a_walk_says_whether_a_ring_thread_is_in_a_command();
		a_walk_says_whether_it_is_a_metal_compile();
		the_ring_figures_come_from_the_source_that_is_set();
		require(argc == 2, "the golden slot file is not given");
		the_slot_matches_the_golden_file(argv[1]);
	} catch (const std::exception &error) {
		std::fprintf(stderr, "graphics wait record test failed: %s\n",
			error.what());
		return EXIT_FAILURE;
	}
	std::puts("graphics wait record tests passed");
	return EXIT_SUCCESS;
}
