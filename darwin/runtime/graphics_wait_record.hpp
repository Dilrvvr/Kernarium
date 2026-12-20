// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "platform/graphics_wait_figures.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

namespace uml::runtime::graphics_wait {

/*
 * The graphics wait record: what the host's graphics side was doing when the
 * guest waited long for it.
 *
 * The guest waits while its control queue holds a request the device has not
 * answered, or while the device holds a fence back. A wait of
 * first_record_ns opens a stall and writes a record; a stall that reaches
 * second_record_ns writes a second, and its end a third. A call of the
 * service thread that takes at least graphicsLongCallNs is kept too, stall or
 * not. A closed request gate ends a stall and starts no new one.
 *
 * The text is plain words with units, for a reader who has the record alone.
 * Every record and long call may carry the service thread's stack: function
 * names where the images keep them, and image offsets for the build's symbols.
 * A service thread that waits on a fence of one of the driver's queues, or for
 * room in one, waits for another thread, so the stacks of the driver's queue threads that are at
 * a job follow, or a line saying that none was found. A stack the slot has no
 * room for, or that was never taken, is said to be so.
 *
 * A guest's Vulkan commands do not pass through the service thread: the
 * renderer runs them on a ring thread of the Vulkan context. A ring thread
 * that has used no CPU time for ring_hold_ns while it waited, and whose stack
 * then is inside a command, is kept like a slow call, with its stack and
 * whether that shows a Metal compile. Not seen are a command that keeps
 * running, one that runs between compiler waits of less than a second each,
 * and many short commands, however long together.
 *
 * Everything here is arithmetic on its arguments and on the figures
 * (platform/graphics_wait_figures.hpp): what it cannot read from them it asks
 * of the Probe, and it allocates nothing.
 */

inline constexpr std::uint64_t first_record_ns = 3'000'000'000ULL;
inline constexpr std::uint64_t second_record_ns = 15'000'000'000ULL;
/* A Metal compile is some thirty frames of system libraries deep before the
 * frame that asked for it: the walk goes further than the record keeps. */
inline constexpr std::size_t stack_walk_limit = 64;
inline constexpr std::size_t stack_frame_limit = 20;
/* The innermost frames kept when system frames have to be left out. */
inline constexpr std::size_t stack_head_frames = 6;
/* The driver threads whose stacks a sample keeps, and the frames of each: the
 * innermost two or three say what such a thread is blocked on, and below the
 * queue's own loop every one of them is the same. */
inline constexpr std::size_t peer_limit = 2;
inline constexpr std::size_t peer_frame_limit = 14;
inline constexpr std::size_t peer_head_frames = 3;
/* How long before a call turns slow a look asks for one of its own when it
 * does, so that a call that ends before the next periodic look is sampled. */
inline constexpr std::uint64_t sample_lead_ns = 500'000'000ULL;
/* The records of the session's first stall are kept, and the newest of the
 * later ones. */
inline constexpr std::size_t first_stall_records = 3;
inline constexpr std::size_t later_records = 3;
/* The session record's graphics slot. */
inline constexpr std::size_t slot_bytes = 16384;
/* How long a ring thread is inside one command without running before it is
 * kept. */
inline constexpr std::uint64_t ring_hold_ns =
	::uml::platform::graphicsLongCallNs;
/* The ring threads a look follows, and the held ones kept, the newest. */
inline constexpr std::size_t ring_limit = 64;
inline constexpr std::size_t ring_hold_records = 4;
/* The looks that find the ring threads anew after they may have changed: the
 * renderer starts one after the guest's request for it, on a thread of its
 * own. */
inline constexpr unsigned ring_find_looks = 8;
/* A look this long after the one before it times the ring threads anew: the
 * process or the watch did not run in between. */
inline constexpr std::uint64_t ring_gap_ns = 5'000'000'000ULL;

/* One return address: the image it is in, by base name, and its offset from
 * the image's start; and, where the image still names its functions, the
 * function and the offset in it. The names outlive the record, as the images
 * do. */
struct Frame final {
	const char *image{};
	std::uint64_t offset{};
	const char *symbol{};
	std::uint64_t symbol_offset{};
	/* In one of the system's libraries, or in no image at all. */
	bool system{};
};

struct Stack final {
	bool taken{};
	/* The thread waited when it was sampled, rather than ran. */
	bool waiting{};
	std::size_t count{};
	/* Innermost first. */
	std::array<Frame, stack_frame_limit> frames{};
	/* System frames left out before frames[gap_at]. */
	std::size_t gap_at{};
	std::size_t omitted{};
};

/* Keeps of a walked stack what the record has room for: the innermost
 * `head` frames, and always the first that is not the system's with its
 * callers, `limit` frames in all. */
void keep_frames(Stack &stack, std::span<const Frame> walked,
	std::size_t head = stack_head_frames,
	std::size_t limit = stack_frame_limit) noexcept;

/* The queues of the driver whose threads the service thread can wait for, in
 * the order their threads are kept. */
enum class Queue : std::uint8_t {
	/* The threaded context's worker, which runs the context's calls. */
	threaded_context,
	/* The thread that submits to the GPU. */
	submit,
	/* The threads that read and write the pipeline cache. */
	pipeline_cache,
};

/* Which queue a thread of this name serves; nothing where it is none of them.
 * Mesa names a queue's thread after the process, the queue and a number. */
[[nodiscard]] std::optional<Queue> queue_of(std::string_view name) noexcept;

/* Whether a queue thread is past its wait for the next job, from its whole
 * walk, innermost first. A walk that names no queue loop tells nothing, unless
 * it is as long as a walk can be and so did not reach the loop. */
[[nodiscard]] bool at_a_job(std::span<const Frame> walked) noexcept;

/* A queue thread's walk as the record keeps it: without the queue's loop and
 * what is below it. */
[[nodiscard]] Stack peer_stack(
	std::span<const Frame> walked, bool waiting) noexcept;

/* Whether a thread waits on a fence of one of the driver's queues or for room
 * in one, and so for another thread. */
[[nodiscard]] bool waits_for_queue(const Stack &stack) noexcept;

/* The Vulkan context whose ring a thread of this name serves, as the renderer
 * names it, `vkr-ring-<context>`; nothing for any other name. */
[[nodiscard]] std::optional<std::uint32_t> ring_of(
	std::string_view name) noexcept;

/* Whether a ring thread's walk, innermost first, is inside a command rather
 * than in one of the ring thread's own waits for more. A walk that does not
 * name the ring thread's function tells nothing, unless it is as long as a
 * walk can be and so did not reach it. */
[[nodiscard]] bool ring_in_command(std::span<const Frame> walked) noexcept;

/* Whether a walk shows the driver's or Metal's compile calls. */
[[nodiscard]] bool in_metal_compile(std::span<const Frame> walked) noexcept;

/* A ring thread's walk as the record keeps it: without the ring thread's
 * function and what is below it. */
[[nodiscard]] Stack ring_stack(
	std::span<const Frame> walked, bool waiting) noexcept;

/* One of the renderer's ring threads at a moment. */
struct RingThread final {
	/* The thread's Mach port, which no other thread has while it is
	 * held. */
	std::uint32_t port{};
	std::uint32_t context{};
	/* The CPU time it has used. */
	std::uint64_t cpu_ns{};
	bool waiting{};
};

struct RingSample final {
	Stack stack{};
	bool in_command{};
	bool compile{};
};

struct Peer final {
	Queue queue{};
	Stack stack{};
};

/* The driver's threads found at a job while the sampled thread waited. */
struct Peers final {
	/* The thread waited for a queue, so the threads were looked for. */
	bool looked{};
	/* How many were at a job, and how many of them are in `found`. */
	std::size_t busy{};
	std::size_t count{};
	std::array<Peer, peer_limit> found{};
};

/* What the record asks of the host. */
class Probe {
public:
	/* Whether the kick descriptor holds what nobody has read: a kick, or
	 * with in-band kicks any message of the front end. */
	[[nodiscard]] virtual bool kick_pending(int descriptor) noexcept = 0;
	/* The host's memory pressure level, as published. */
	[[nodiscard]] virtual int memory_pressure() noexcept = 0;
	/* The wall clock, in milliseconds since 1970 UTC: the figures' clock
	 * stops while the system sleeps. */
	[[nodiscard]] virtual std::int64_t wall_ms() noexcept = 0;
	/* The stack of the thread whose Mach port this is. */
	[[nodiscard]] virtual Stack sample(std::uint32_t thread) noexcept = 0;
	/* The driver's queue threads, other than `waiter`, that are at a job,
	 * the threaded context's before the rest: how many there are, with the
	 * stacks of the first `found` has room for. */
	[[nodiscard]] virtual std::size_t sample_busy_queue_threads(
		std::uint32_t waiter, std::span<Peer> found) noexcept = 0;
	/* Looks through the process's threads for the renderer's ring threads:
	 * how many there are, with the first `found` has room for. The caller
	 * holds the port of each of those until it releases it. */
	[[nodiscard]] virtual std::size_t find_ring_threads(
		std::span<RingThread> found) noexcept = 0;
	/* The ring thread at `thread.port` as it is now; false when it is
	 * gone. */
	[[nodiscard]] virtual bool read_ring_thread(
		RingThread &thread) noexcept = 0;
	virtual void release_ring_thread(std::uint32_t port) noexcept = 0;
	/* The stack of the ring thread as it was read, and what that says; no
	 * stack when it has run since, or is gone. */
	[[nodiscard]] virtual RingSample sample_ring(
		const RingThread &thread) noexcept = 0;

protected:
	~Probe() = default;
};

enum class Freeze : std::uint8_t {
	/* The stall reached first_record_ns. */
	first,
	/* It reached second_record_ns. */
	second,
	/* It ended: the queue moved and no fence is held that long. */
	recovered,
	/* The request gate closed while it was open. */
	held,
	/* The session ended while it was open. */
	open,
};

struct Record final {
	Freeze kind{};
	std::uint64_t stall{};
	std::uint64_t at_ns{};
	/* The wall clock at `at_ns`. */
	std::int64_t utc_ms{};
	std::uint64_t waited_ns{};
	bool ring_known{};
	std::uint16_t available{};
	std::uint16_t used{};
	bool kick_pending{};
	::uml::platform::GraphicsWaitSnapshot figures{};
	/* Fences retired, by reason, since nothing was last outstanding. */
	std::array<std::uint64_t, ::uml::platform::graphicsRetirementReasons>
		retired{};
	int pressure{};
	Stack stack{};
	Peers peers{};
};

struct LongCall final {
	::uml::platform::GraphicsLongCall call{};
	/* The wall clock when it ended. */
	std::int64_t ended_utc_ms{};
	Stack stack{};
	Peers peers{};
};

/* What became of a ring thread that was held in one command. */
enum class Hold : std::uint8_t {
	/* It was still in it at the last look. */
	held,
	/* It ran again. */
	went_on,
	/* It went, or the app paused graphics, or the watch did not run. */
	unseen,
};

struct RingHold final {
	/* The hold's and the thread's place in the session, from 1. */
	std::uint64_t number{};
	std::uint32_t thread{};
	std::uint32_t context{};
	/* Since when the thread had not run, and for how long at least. */
	std::uint64_t since_ns{};
	std::uint64_t held_ns{};
	/* The wall clock when it was sampled. */
	std::int64_t noticed_utc_ms{};
	Hold state{};
	bool compile{};
	Stack stack{};
};

class Log final {
public:
	/* `start_ns`, on the figures' clock, is the session's start: the times
	 * of the record are seconds from it. `at_start` is what the figures held
	 * then. They count since the app started, and a guest that restarts in
	 * it begins a session of its own, which counts from there and does not
	 * list the earlier one's slow calls. */
	Log(std::uint64_t start_ns,
		const ::uml::platform::GraphicsWaitSnapshot &at_start) noexcept
		: start_ns_{start_ns}, at_start_{at_start},
		  idle_retired_{at_start.fences.retirements},
		  long_seen_{at_start.longCalls}
	{
	}

	/* One look. Returns whether the record changed. */
	[[nodiscard]] bool look(std::uint64_t now_ns,
		const ::uml::platform::GraphicsWaitFigures &figures,
		Probe &probe) noexcept;
	/* The session ends: an open stall is recorded as open, and later looks
	 * do nothing. Returns whether the record changed. */
	[[nodiscard]] bool close(std::uint64_t now_ns,
		const ::uml::platform::GraphicsWaitFigures &figures,
		Probe &probe) noexcept;

	/* When the next look is wanted besides the periodic ones, on the figures'
	 * clock: the call in progress turns slow then; 0 when none is about
	 * to. */
	[[nodiscard]] std::uint64_t due_ns() const noexcept
	{
		return due_ns_;
	}

	/* Whether the last look found nothing to wait for, so that no time can
	 * pass into a record until something happens. */
	[[nodiscard]] bool quiet() const noexcept
	{
		return quiet_;
	}

	/* Writes the record into the slot, ends it with a NUL and returns its
	 * length. Entries that do not fit are left out. */
	std::size_t format(char *slot, std::size_t size, std::int64_t base_unix,
		std::int64_t now_unix) const noexcept;

	[[nodiscard]] std::uint64_t stalls() const noexcept
	{
		return stalls_;
	}

	/* The kept records, the first stall's first and then the later ones,
	 * oldest first. */
	[[nodiscard]] std::size_t record_count() const noexcept;
	[[nodiscard]] const Record &record(std::size_t index) const noexcept;
	/* How many long calls there were, and the kept ones, oldest first. */
	[[nodiscard]] std::uint64_t long_calls() const noexcept
	{
		return long_total_;
	}
	[[nodiscard]] std::size_t long_count() const noexcept;
	[[nodiscard]] const LongCall &long_call(std::size_t index) const noexcept;
	/* How many holds of ring threads there were, and the kept ones, oldest
	 * first. */
	[[nodiscard]] std::uint64_t ring_holds() const noexcept
	{
		return hold_total_;
	}
	[[nodiscard]] std::size_t ring_hold_count() const noexcept;
	[[nodiscard]] const RingHold &ring_hold(std::size_t index) const noexcept;

private:
	/* A ring thread the looks follow. */
	struct Ring final {
		/* The thread's port, held while it is followed. */
		std::uint32_t port{};
		std::uint32_t context{};
		std::uint32_t thread{};
		std::uint64_t cpu_ns{};
		/* The first look that found it with this CPU time. */
		std::uint64_t since_ns{};
		/* The number of its open hold; 0 when it has none. */
		std::uint64_t hold{};
		/* It was sampled with this CPU time: it is not again. */
		bool sampled{};
		bool seen{};
	};

	/* Follows the renderer's ring threads. Returns whether the record
	 * changed. */
	[[nodiscard]] bool follow_rings(std::uint64_t now_ns,
		const ::uml::platform::GraphicsWaitSnapshot &seen,
		Probe &probe) noexcept;
	/* Follows the threads a sweep found: the new ones join, the others it
	 * did not find leave. */
	[[nodiscard]] bool keep_rings(std::span<const RingThread> found,
		std::uint64_t now_ns, Probe &probe) noexcept;
	[[nodiscard]] bool follow_ring(Ring &ring, const RingThread &thread,
		std::uint64_t now_ns, bool paused, bool resumed,
		Probe &probe) noexcept;
	/* The ring's open hold, if it is still kept. */
	[[nodiscard]] RingHold *hold_of(const Ring &ring) noexcept;
	[[nodiscard]] bool end_hold(Ring &ring, Hold how) noexcept;
	/* The next look of its own is wanted at `at_ns`, if none sooner. */
	void look_at(std::uint64_t at_ns) noexcept;

	[[nodiscard]] bool collect_long_calls(std::uint64_t now_ns,
		const ::uml::platform::GraphicsWaitSnapshot &seen,
		const ::uml::platform::GraphicsWaitFigures &figures,
		Probe &probe) noexcept;
	/* `seen` with its counts taken from the session's start. */
	[[nodiscard]] ::uml::platform::GraphicsWaitSnapshot of_session(
		const ::uml::platform::GraphicsWaitSnapshot &seen) const noexcept;
	void add(Freeze kind, std::uint64_t now_ns, std::uint64_t waited_ns,
		const ::uml::platform::GraphicsWaitSnapshot &seen,
		const ::uml::platform::GraphicsWaitFigures &figures,
		Probe &probe) noexcept;

	std::uint64_t start_ns_;
	::uml::platform::GraphicsWaitSnapshot at_start_;

	/* Since when the queue has not moved while it held a request; 0 while it
	 * holds none. */
	std::uint64_t queue_since_{};
	std::uint16_t used_at_{};
	std::array<std::uint64_t, ::uml::platform::graphicsRetirementReasons>
		idle_retired_{};
	bool open_{};
	bool closed_{};
	bool second_taken_{};
	std::uint64_t onset_ns_{};
	std::uint64_t stalls_{};
	/* The busy-context parking's counters since the session began
	 * (figures.parkedRequests, parkReleasedByBound). */
	std::uint32_t parked_{};
	std::uint32_t park_released_{};
	bool quiet_{true};

	std::array<Record, first_stall_records> first_{};
	std::size_t first_count_{};
	std::array<Record, later_records> later_{};
	std::uint64_t later_total_{};

	/* The call in progress that was sampled, by its start. */
	std::uint64_t sampled_start_{};
	Stack sampled_{};
	Peers sampled_peers_{};
	std::uint64_t due_ns_{};
	std::uint64_t long_seen_{};
	std::array<LongCall, ::uml::platform::graphicsLongCalls> long_{};
	std::uint64_t long_total_{};

	std::array<Ring, ring_limit> rings_{};
	std::size_t ring_count_{};
	std::uint32_t ring_threads_total_{};
	std::array<RingHold, ring_hold_records> holds_{};
	std::uint64_t hold_total_{};
	std::uint64_t rings_looked_ns_{};
	/* The figures' count of ring changes, as last seen, and the looks left
	 * that find the ring threads anew. */
	std::uint64_t ring_changes_{};
	unsigned ring_finds_{};
	/* Whether no ring thread had run or could turn out to be held. */
	bool rings_quiet_{true};
};

} // namespace uml::runtime::graphics_wait
