// SPDX-License-Identifier: GPL-2.0-or-later
#include "graphics_wait_record.hpp"

#include "fixed_text.hpp"

#include <algorithm>
#include <charconv>
#include <span>
#include <string_view>

namespace uml::runtime::graphics_wait {
namespace {

using ::uml::platform::GraphicsActivity;
using ::uml::platform::GraphicsCall;
using ::uml::platform::graphicsLongCallNs;
using ::uml::platform::graphicsLongCalls;
using ::uml::platform::GraphicsPhase;
using ::uml::platform::GraphicsRetirement;
using ::uml::platform::GraphicsWaitFigures;
using ::uml::platform::GraphicsWaitSnapshot;

/* The longest entry the record writes. */
constexpr std::size_t entry_bytes = 5120;
/* A wait shorter than this is the ordinary run of the queue. */
constexpr std::uint64_t settled_wait_ns = 500'000'000ULL;
/* The most a function name takes in a line. */
constexpr std::size_t symbol_chars = 72;

constexpr const char *activity_names[] = {"idle, waiting for work", "command",
	"replaying commands kept during a pause", "polling fences",
	"trimming idle contexts", "checking GPU memory",
	"answering fences for a pause", "changing the display",
	"mapping GPU memory (waits for the guest)"};
constexpr const char *phase_names[] = {"", "creating a fence",
	"waiting for a fence"};
constexpr const char *kind_names[] = {"3 s snapshot", "15 s snapshot",
	"recovered", "ended because the app paused graphics",
	"still waiting when the session ended"};
constexpr const char *retirement_names[] = {"signalled by the GPU",
	"unblocked at 15 s", "forced without the GPU",
	"dropped with their context", "answered for a pause"};

static_assert(std::size(activity_names) ==
	static_cast<std::size_t>(GraphicsActivity::mapping) + 1);
static_assert(std::size(phase_names) ==
	static_cast<std::size_t>(GraphicsPhase::fenceWait) + 1);
static_assert(std::size(retirement_names) ==
	::uml::platform::graphicsRetirementReasons);

/* The virtio-gpu commands, and the two of the device's own. */
[[nodiscard]] const char *command_name(std::uint32_t command) noexcept
{
	switch (command) {
	case 0x0100: return "GET_DISPLAY_INFO";
	case 0x0101: return "RESOURCE_CREATE_2D";
	case 0x0102: return "RESOURCE_UNREF";
	case 0x0103: return "SET_SCANOUT";
	case 0x0104: return "RESOURCE_FLUSH";
	case 0x0105: return "TRANSFER_TO_HOST_2D";
	case 0x0106: return "RESOURCE_ATTACH_BACKING";
	case 0x0107: return "RESOURCE_DETACH_BACKING";
	case 0x0108: return "GET_CAPSET_INFO";
	case 0x0109: return "GET_CAPSET";
	case 0x010a: return "GET_EDID";
	case 0x010c: return "RESOURCE_CREATE_BLOB";
	case 0x010d: return "SET_SCANOUT_BLOB";
	case 0x0200: return "CTX_CREATE";
	case 0x0201: return "CTX_DESTROY";
	case 0x0202: return "CTX_ATTACH_RESOURCE";
	case 0x0203: return "CTX_DETACH_RESOURCE";
	case 0x0204: return "RESOURCE_CREATE_3D";
	case 0x0205: return "TRANSFER_TO_HOST_3D";
	case 0x0206: return "TRANSFER_FROM_HOST_3D";
	case 0x0207: return "SUBMIT_3D";
	case 0x0208: return "RESOURCE_MAP_BLOB";
	case 0x0209: return "RESOURCE_UNMAP_BLOB";
	case 0x0300: return "UPDATE_CURSOR";
	case 0x0301: return "MOVE_CURSOR";
	case 0x0f00: return "GET_MEMORY";
	case 0x0f01: return "SET_SCANOUT_DESCRIPTION";
	default: return "command";
	}
}

[[nodiscard]] const char *error_reply_name(std::uint32_t type) noexcept
{
	switch (type) {
	case 0: return "none";
	case 0x1201: return "out of memory";
	case 0x1202: return "invalid scanout";
	case 0x1203: return "invalid resource";
	case 0x1204: return "invalid context";
	case 0x1205: return "invalid parameter";
	default: return "unspecified error";
	}
}

[[nodiscard]] const char *pressure_name(int level) noexcept
{
	return level >= 2 ? "critical" : level == 1 ? "warning" : "normal";
}

[[nodiscard]] std::uint64_t since(std::uint64_t now, std::uint64_t then) noexcept
{
	return now > then ? now - then : 0;
}

/* Seconds with milliseconds, and the unit. */
FixedText &seconds(FixedText &text, std::uint64_t ns) noexcept
{
	const std::uint64_t ms = ns / 1'000'000;
	text.number(static_cast<std::int64_t>(ms / 1000)).text(".");
	const std::uint64_t rest = ms % 1000;
	if (rest < 100)
		text.text("0");
	if (rest < 10)
		text.text("0");
	return text.number(static_cast<std::int64_t>(rest)).text(" s");
}

FixedText &hex(FixedText &text, std::uint64_t value) noexcept
{
	char digits[24];
	const auto result =
		std::to_chars(digits, digits + sizeof(digits), value, 16);
	return text.text("0x").text(
		{digits, static_cast<std::size_t>(result.ptr - digits)});
}

FixedText &count(FixedText &text, std::uint64_t value) noexcept
{
	return text.number(static_cast<std::int64_t>(value));
}

void command_of(FixedText &text, std::uint32_t command) noexcept
{
	text.text(command_name(command)).text(" (");
	hex(text, command).text(")");
}

/* What a call is and what it asks for. */
void call_subject(FixedText &text, const GraphicsCall &call) noexcept
{
	text.text(activity_names[static_cast<std::size_t>(call.activity)]);
	if (call.activity != GraphicsActivity::command)
		return;
	text.text(" ");
	command_of(text, call.command);
	text.text(" of context ");
	count(text, call.context);
	if (call.command == 0x010c) {
		text.text(", ");
		count(text, call.sizeA).text(" bytes");
	} else if (call.command == 0x0101 || call.command == 0x0204) {
		text.text(", width ");
		count(text, call.sizeA & 0xffffffffU).text(" height ");
		count(text, call.sizeA >> 32U).text(" depth ");
		count(text, call.sizeB & 0xffffffffU)
			.text(" (pixels; a buffer's width is bytes), format ");
		count(text, call.sizeB >> 32U);
	}
}

[[nodiscard]] bool same_frames(const Stack &one, const Stack &other) noexcept
{
	if (one.count != other.count || one.gap_at != other.gap_at ||
	    one.omitted != other.omitted)
		return false;
	for (std::size_t index = 0; index < one.count; ++index)
		if (one.frames[index].image != other.frames[index].image ||
		    one.frames[index].offset != other.frames[index].offset)
			return false;
	return true;
}

/* `listed` is the last stack the slot holds in full, or null. */
void stack_lines(FixedText &text, const Stack &stack,
	const Stack *listed) noexcept
{
	if (!stack.taken)
		return;
	text.text(" where the service thread was (")
		.text(stack.waiting ? "waiting" : "running");
	if (listed != nullptr && same_frames(stack, *listed)) {
		text.text("): in the same frames as last listed above\n");
		return;
	}
	text.text("), innermost first:\n");
	for (std::size_t index = 0; index < stack.count; ++index) {
		const Frame &frame = stack.frames[index];
		if (stack.omitted != 0 && index == stack.gap_at) {
			text.text("  ... ");
			count(text, stack.omitted)
				.text(" frames of system libraries not listed ...\n");
		}
		text.text("  ").printable(
			frame.image != nullptr ? std::string_view{frame.image} :
			std::string_view{"?"}, false);
		if (frame.symbol != nullptr) {
			const std::string_view symbol{frame.symbol};
			text.text(" ").printable(
				symbol.substr(0, symbol_chars), false).text("+");
			hex(text, frame.symbol_offset);
		}
		text.text(" [image+");
		hex(text, frame.offset).text("]\n");
	}
}

void record_entry(FixedText &text, const Record &record,
	std::uint64_t start_ns, const Stack *listed) noexcept
{
	const GraphicsWaitSnapshot &figures = record.figures;
	text.text("\nstall ");
	count(text, record.stall).text(", ")
		.text(kind_names[static_cast<std::size_t>(record.kind)])
		.text(": ")
		.utc(record.utc_ms / 1000)
		.text(", at ");
	seconds(text, since(record.at_ns, start_ns))
		.text(", the guest had waited ");
	seconds(text, record.waited_ns).text("\n");

	text.text(" control queue: ");
	if (record.ring_known) {
		text.text("guest posted ");
		count(text, record.available).text(", device returned ");
		count(text, record.used);
		/* A position the transport has not said since its queues were
		 * reset, or since before the session's first kick, is an
		 * earlier one's. */
		if (figures.queue.kicks != 0 && figures.queue.dispatchedKnown) {
			text.text(", device took up to ");
			count(text, figures.queue.dispatched);
		}
		text.text(" (ring positions, they wrap at 65536)");
	} else {
		text.text("ring not set up");
	}
	text.text("\n since the session began: kicks ");
	count(text, figures.queue.kicks).text(", answers ");
	count(text, figures.queue.completions).text(", interrupts sent ");
	count(text, figures.queue.written)
		.text(", skipped because the guest had them off ");
	count(text, figures.queue.suppressed).text(", delayed ");
	count(text, figures.queue.blocked).text("; a kick or message from the guest unread now: ")
		.text(record.kick_pending ? "yes" : "no").text("\n");

	if (figures.interruptBlockedNs != 0) {
		text.text(" an interrupt has waited for the guest to take it for ");
		seconds(text, since(record.at_ns, figures.interruptBlockedNs))
			.text("\n");
	}

	/* What could not be read whole is not given in halves, nor as idle or
	 * none. */
	const GraphicsCall &call = figures.call;
	text.text(" service thread: ");
	if (figures.callTorn) {
		text.text("not read, it kept changing");
	} else {
		call_subject(text, call);
	}
	if (!figures.callTorn && call.activity != GraphicsActivity::idle) {
		text.text(", for ");
		seconds(text, since(record.at_ns, call.startNs));
		if (call.phase != GraphicsPhase::none)
			text.text(", now ").text(
				phase_names[static_cast<std::size_t>(call.phase)]);
		if (call.fenceNs != 0) {
			text.text(", ");
			seconds(text, call.fenceNs)
				.text(" of it in fence steps already finished");
		}
	}
	text.text("\n");

	text.text(" fences the device holds: ");
	if (figures.fencesTorn) {
		text.text("not read, they kept changing");
	} else {
		count(text, figures.fences.pending);
	}
	if (!figures.fencesTorn && figures.fences.pending != 0) {
		text.text(", the oldest held for ");
		seconds(text, since(record.at_ns, figures.fences.sinceNs))
			.text(" (context ");
		count(text, figures.fences.context).text(" ring ");
		count(text, figures.fences.ring).text(", ");
		command_of(text, figures.fences.command);
		text.text(", checked ");
		count(text, figures.fences.polls).text(" times)");
	}
	text.text("\n fences that left since the wait began:");
	for (std::size_t index = 0;
	     index < ::uml::platform::graphicsRetirementReasons; ++index) {
		text.text(index == 0 ? " " : ", ");
		count(text, record.retired[index]).text(" ")
			.text(retirement_names[index]);
	}
	text.text("\n");

	text.text(" host: memory pressure ")
		.text(pressure_name(record.pressure))
		.text("; app pausing graphics: ")
		.text(figures.held ? "yes" : "no").text(" (changed ");
	count(text, figures.holds).text(" times");
	if (figures.holds != 0 && figures.holdChangedNs != 0) {
		text.text(", last ");
		seconds(text, since(record.at_ns, figures.holdChangedNs))
			.text(" before this");
	}
	text.text(")\n GPU memory reclaims: ");
	count(text, figures.reclaim.count).text(", last took ");
	seconds(text, figures.reclaim.lastNs)
		.text(", longest since the app started ");
	seconds(text, figures.reclaim.maximumNs);
	if (figures.reclaim.activeSinceNs != 0) {
		text.text(", one running for ");
		seconds(text,
			since(record.at_ns, figures.reclaim.activeSinceNs));
	}
	text.text("\n errors: ");
	count(text, figures.errorReplies).text(" error replies to the guest (last ")
		.text(error_reply_name(figures.lastErrorReply)).text("), ");
	count(text, figures.rendererErrors).text(" renderer errors (last code ");
	count(text, figures.lastRendererError).text(")\n");
	stack_lines(text, record.stack, listed);
}

/* A slow call is its two lines, and its stack where the slot has room. */
void long_entry(FixedText &text, const LongCall &kept,
	std::uint64_t start_ns, bool with_stack,
	const Stack *listed = nullptr) noexcept
{
	const GraphicsCall &call = kept.call.call;
	text.text("\nslow call: ended ").utc(kept.ended_utc_ms / 1000);
	if (call.startNs < start_ns) {
		text.text("; began before the guest started, took ");
	} else {
		text.text("; began at ");
		seconds(text, since(call.startNs, start_ns)).text(", took ");
	}
	seconds(text, kept.call.durationNs).text(": ");
	call_subject(text, call);
	text.text("\n of that, creating and waiting for fences ");
	seconds(text, call.fenceNs).text(", reclaiming GPU memory ");
	seconds(text, call.reclaimNs).text("\n");
	if (with_stack)
		stack_lines(text, kept.stack, listed);
}

} // namespace

void keep_frames(Stack &stack, std::span<const Frame> walked) noexcept
{
	std::size_t own = 0;
	while (own < walked.size() && walked[own].system)
		++own;
	/* Nothing to leave out, or nothing further to reach. */
	const bool deep = walked.size() > stack.frames.size() &&
		own > stack_head_frames && own < walked.size();
	const std::size_t head = deep ? stack_head_frames :
		std::min(walked.size(), stack.frames.size());
	std::copy_n(walked.begin(), head, stack.frames.begin());
	stack.count = head;
	stack.gap_at = 0;
	stack.omitted = 0;
	if (!deep)
		return;
	stack.gap_at = head;
	stack.omitted = own - head;
	for (std::size_t index = own;
	     index < walked.size() && stack.count < stack.frames.size(); ++index)
		stack.frames[stack.count++] = walked[index];
}

bool Log::collect_long_calls(std::uint64_t now_ns,
	const GraphicsWaitSnapshot &seen, const GraphicsWaitFigures &figures,
	Probe &probe) noexcept
{
	/* A call that will be kept is sampled once, while it still runs. */
	const GraphicsCall &call = seen.call;
	if (call.activity != GraphicsActivity::idle &&
	    since(now_ns, call.startNs) >= graphicsLongCallNs &&
	    sampled_start_ != call.startNs && figures.serviceThread() != 0) {
		sampled_start_ = call.startNs;
		sampled_ = probe.sample(figures.serviceThread());
	}
	/* What the figures no longer keep is gone. */
	if (seen.longCalls > long_seen_ + graphicsLongCalls)
		long_seen_ = seen.longCalls - graphicsLongCalls;
	bool changed = false;
	for (; long_seen_ < seen.longCalls; ++long_seen_) {
		const auto found = figures.longCall(long_seen_);
		if (!found)
			continue;
		LongCall &kept = long_[long_total_ % long_.size()];
		kept = LongCall{.call = *found,
			.ended_utc_ms = found->endedWallMs,
			.stack = found->call.startNs == sampled_start_ ? sampled_ :
								 Stack{}};
		++long_total_;
		changed = true;
	}
	return changed;
}

GraphicsWaitSnapshot Log::of_session(
	const GraphicsWaitSnapshot &seen) const noexcept
{
	GraphicsWaitSnapshot made = seen;
	made.queue.kicks -= at_start_.queue.kicks;
	made.queue.completions -= at_start_.queue.completions;
	made.queue.written -= at_start_.queue.written;
	made.queue.suppressed -= at_start_.queue.suppressed;
	made.queue.blocked -= at_start_.queue.blocked;
	made.holds -= at_start_.holds;
	made.reclaim.count -= at_start_.reclaim.count;
	made.reclaim.totalNs -= at_start_.reclaim.totalNs;
	if (made.reclaim.count == 0)
		made.reclaim.lastNs = 0;
	made.errorReplies -= at_start_.errorReplies;
	if (made.errorReplies == 0)
		made.lastErrorReply = 0;
	made.rendererErrors -= at_start_.rendererErrors;
	if (made.rendererErrors == 0)
		made.lastRendererError = 0;
	return made;
}

void Log::add(Freeze kind, std::uint64_t now_ns, std::uint64_t waited_ns,
	const GraphicsWaitSnapshot &seen, const GraphicsWaitFigures &figures,
	Probe &probe) noexcept
{
	const auto ring = figures.readRing();
	const int kick = figures.kickDescriptor();
	Record made{};
	made.kind = kind;
	made.stall = stalls_;
	made.at_ns = now_ns;
	made.utc_ms = probe.wall_ms();
	made.waited_ns = waited_ns;
	made.ring_known = ring.has_value();
	made.available = ring ? ring->available : 0;
	made.used = ring ? ring->used : 0;
	made.kick_pending = kick >= 0 && probe.kick_pending(kick);
	made.figures = of_session(seen);
	for (std::size_t index = 0; index < made.retired.size(); ++index)
		made.retired[index] =
			seen.fences.retirements[index] - idle_retired_[index];
	made.pressure = probe.memory_pressure();
	/* The thread of a stall that ended is no longer where it waited. */
	if ((kind == Freeze::first || kind == Freeze::second) &&
	    figures.serviceThread() != 0)
		made.stack = probe.sample(figures.serviceThread());
	if (stalls_ == 1 && first_count_ < first_.size()) {
		first_[first_count_++] = made;
		return;
	}
	later_[later_total_ % later_.size()] = made;
	++later_total_;
}

bool Log::look(std::uint64_t now_ns, const GraphicsWaitFigures &figures,
	Probe &probe) noexcept
{
	if (closed_)
		return false;
	const GraphicsWaitSnapshot seen = figures.snapshot();
	/* The writer is busy: the next look reads what it wrote. */
	if (seen.torn()) {
		quiet_ = false;
		return false;
	}
	const auto ring = figures.readRing();
	bool changed = collect_long_calls(now_ns, seen, figures, probe);

	const bool queued =
		!seen.held && ring && ring->available != ring->used;
	if (!queued)
		queue_since_ = 0;
	else if (queue_since_ == 0 || ring->used != used_at_)
		queue_since_ = now_ns;
	if (ring)
		used_at_ = ring->used;
	const bool fenced = !seen.held && seen.fences.pending != 0 &&
		seen.fences.sinceNs != 0;
	/* An answer the guest was not told of keeps it waiting too. */
	const bool untold = !seen.held && seen.interruptBlockedNs != 0;
	const std::uint64_t waited = std::max({
		queue_since_ != 0 ? since(now_ns, queue_since_) : 0,
		fenced ? since(now_ns, seen.fences.sinceNs) : 0,
		untold ? since(now_ns, seen.interruptBlockedNs) : 0});

	if (!open_) {
		/* A queue that is busy without a pause moves this along too. */
		if (waited < settled_wait_ns)
			idle_retired_ = seen.fences.retirements;
		if (waited >= first_record_ns) {
			open_ = true;
			second_taken_ = false;
			onset_ns_ = now_ns - waited;
			++stalls_;
			add(Freeze::first, now_ns, waited, seen, figures, probe);
			changed = true;
		}
	} else if (waited < first_record_ns) {
		add(seen.held ? Freeze::held : Freeze::recovered, now_ns,
			since(now_ns, onset_ns_), seen, figures, probe);
		idle_retired_ = seen.fences.retirements;
		open_ = false;
		changed = true;
	} else if (!second_taken_ && waited >= second_record_ns) {
		second_taken_ = true;
		add(Freeze::second, now_ns, waited, seen, figures, probe);
		changed = true;
	}

	const int kick = figures.kickDescriptor();
	quiet_ = !open_ && queue_since_ == 0 && !fenced && !untold &&
		seen.call.activity == GraphicsActivity::idle &&
		(seen.held || kick < 0 || !probe.kick_pending(kick));
	return changed;
}

bool Log::close(std::uint64_t now_ns, const GraphicsWaitFigures &figures,
	Probe &probe) noexcept
{
	bool changed = look(now_ns, figures, probe);
	closed_ = true;
	if (open_) {
		GraphicsWaitSnapshot seen = figures.snapshot();
		for (int again = 0; seen.torn() && again < 3; ++again)
			seen = figures.snapshot();
		add(Freeze::open, now_ns, since(now_ns, onset_ns_), seen,
			figures, probe);
		open_ = false;
		changed = true;
	}
	return changed;
}

std::size_t Log::record_count() const noexcept
{
	return first_count_ +
		static_cast<std::size_t>(std::min<std::uint64_t>(
			later_total_, later_.size()));
}

const Record &Log::record(std::size_t index) const noexcept
{
	if (index < first_count_)
		return first_[index];
	const std::size_t kept = static_cast<std::size_t>(
		std::min<std::uint64_t>(later_total_, later_.size()));
	const std::uint64_t oldest = later_total_ - kept;
	return later_[(oldest + (index - first_count_)) % later_.size()];
}

std::size_t Log::long_count() const noexcept
{
	return static_cast<std::size_t>(
		std::min<std::uint64_t>(long_total_, long_.size()));
}

const LongCall &Log::long_call(std::size_t index) const noexcept
{
	const std::uint64_t oldest = long_total_ - long_count();
	return long_[(oldest + index) % long_.size()];
}

std::size_t Log::format(char *slot, std::size_t size, std::int64_t base_unix,
	std::int64_t now_unix) const noexcept
{
	if (size < 2)
		return 0;
	const std::size_t capacity = size - 1;
	FixedText text{slot, capacity};
	text.text("graphics waits of this session, which began at ")
		.utc(base_unix)
		.text(", last written at ")
		.utc(now_unix)
		.text("\nSeconds below are counted from the guest's start and, like "
		      "the durations, leave out time the device slept.\nstalls: ");
	count(text, stalls_).text(", service calls of 1 s or longer: ");
	count(text, long_total_).text("\n");

	char entry[entry_bytes];
	/* The slow calls' own lines are kept room for: they are short, and say
	 * how long the longest calls were whatever else is left out. */
	std::size_t reserved = 0;
	for (std::size_t index = 0; index < long_count(); ++index) {
		FixedText made{entry, sizeof(entry)};
		long_entry(made, long_call(index), start_ns_, false);
		reserved += made.size();
	}
	const auto append = [&text, capacity, &entry, &reserved](
				    const FixedText &made) {
		if (text.size() + made.size() + reserved > capacity)
			return false;
		text.text({entry, made.size()});
		return true;
	};
	/* The first stall's records in order, then the later ones and the slow
	 * calls newest first: what a full slot leaves out is the oldest. */
	const Stack *listed = nullptr;
	const auto append_record = [&](const Record &kept) {
		FixedText made{entry, sizeof(entry)};
		record_entry(made, kept, start_ns_, listed);
		if (append(made) && kept.stack.taken)
			listed = &kept.stack;
	};
	for (std::size_t index = 0; index < first_count_; ++index)
		append_record(first_[index]);
	for (std::size_t index = record_count(); index > first_count_; --index)
		append_record(record(index - 1));
	for (std::size_t index = long_count(); index > 0; --index) {
		const LongCall &kept = long_call(index - 1);
		FixedText shorter{entry, sizeof(entry)};
		long_entry(shorter, kept, start_ns_, false);
		reserved -= std::min(reserved, shorter.size());
		FixedText made{entry, sizeof(entry)};
		long_entry(made, kept, start_ns_, true, listed);
		if (append(made)) {
			if (kept.stack.taken)
				listed = &kept.stack;
		} else {
			FixedText again{entry, sizeof(entry)};
			long_entry(again, kept, start_ns_, false);
			append(again);
		}
	}
	slot[text.size()] = '\0';
	return text.size();
}

} // namespace uml::runtime::graphics_wait
