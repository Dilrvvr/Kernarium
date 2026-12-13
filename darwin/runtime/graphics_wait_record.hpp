// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "platform/graphics_wait_figures.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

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
/* The records of the session's first stall are kept, and the newest of the
 * later ones. */
inline constexpr std::size_t first_stall_records = 3;
inline constexpr std::size_t later_records = 3;
/* The session record's graphics slot. */
inline constexpr std::size_t slot_bytes = 16384;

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
 * frames, and always the first that is not the system's with its callers. */
void keep_frames(Stack &stack, std::span<const Frame> walked) noexcept;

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
};

struct LongCall final {
	::uml::platform::GraphicsLongCall call{};
	/* The wall clock when it ended. */
	std::int64_t ended_utc_ms{};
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

private:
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
	bool quiet_{true};

	std::array<Record, first_stall_records> first_{};
	std::size_t first_count_{};
	std::array<Record, later_records> later_{};
	std::uint64_t later_total_{};

	/* The call in progress that was sampled, by its start. */
	std::uint64_t sampled_start_{};
	Stack sampled_{};
	std::uint64_t long_seen_{};
	std::array<LongCall, ::uml::platform::graphicsLongCalls> long_{};
	std::uint64_t long_total_{};
};

} // namespace uml::runtime::graphics_wait
