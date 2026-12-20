// SPDX-License-Identifier: GPL-2.0-or-later
#include "graphics_wait_record.hpp"

#include "fixed_text.hpp"

#include <algorithm>
#include <charconv>
#include <initializer_list>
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

/* The longest entry the record writes: its lines and three whole stacks. */
constexpr std::size_t entry_bytes = 12288;
/* The stacks of a slot a later one can point to, and the shortest run of
 * outermost frames worth a pointer. */
constexpr std::size_t listed_limit = 24;
constexpr std::size_t shared_tail_min = 4;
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
constexpr const char *queue_words[] = {"the threaded context's worker",
	"the driver's submit thread", "a pipeline cache thread"};
static_assert(std::size(queue_words) ==
	static_cast<std::size_t>(Queue::pipeline_cache) + 1);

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

[[nodiscard]] bool named(const Frame &frame, std::string_view symbol) noexcept
{
	return frame.symbol != nullptr && std::string_view{frame.symbol} == symbol;
}

[[nodiscard]] bool same_frame(const Frame &one, const Frame &other) noexcept
{
	return one.image == other.image && one.offset == other.offset;
}

[[nodiscard]] bool same_frames(const Stack &one, const Stack &other) noexcept
{
	if (one.count != other.count || one.gap_at != other.gap_at ||
	    one.omitted != other.omitted)
		return false;
	for (std::size_t index = 0; index < one.count; ++index)
		if (!same_frame(one.frames[index], other.frames[index]))
			return false;
	return true;
}

/* How many outermost frames `one` shares with `listed`, none of them at or
 * inside what `one` left out, which it writes itself, nor inside what `listed`
 * left out. */
[[nodiscard]] std::size_t shared_tail(
	const Stack &one, const Stack &listed) noexcept
{
	const std::size_t floor = one.omitted != 0 ? one.gap_at + 1 : 0;
	const std::size_t other_floor = listed.omitted != 0 ? listed.gap_at : 0;
	std::size_t shared = 0;
	while (one.count - shared > floor &&
	       listed.count - shared > other_floor &&
	       same_frame(one.frames[one.count - 1 - shared],
		       listed.frames[listed.count - 1 - shared]))
		++shared;
	return shared;
}

/* The stacks a slot holds, numbered from 1 in the order it holds them. */
struct Listed final {
	std::array<const Stack *, listed_limit> stacks{};
	std::size_t count{};
};

/* The lines of a stack, after `whose` it is. What an earlier stack of the slot
 * already says is pointed to: a waiting thread's stack is often the same from
 * one call to the next, and its outermost frames almost always. */
void stack_lines(FixedText &text, std::string_view whose, const Stack &stack,
	Listed &listed) noexcept
{
	if (!stack.taken)
		return;
	text.text(whose).text(" (").text(stack.waiting ? "waiting" : "running");
	std::size_t shared = 0;
	std::size_t shared_with = 0;
	for (std::size_t index = 0; index < listed.count; ++index) {
		if (same_frames(stack, *listed.stacks[index])) {
			text.text("): in the same frames as stack ");
			count(text, index + 1).text(" above\n");
			return;
		}
		const std::size_t found = shared_tail(stack, *listed.stacks[index]);
		if (found > shared) {
			shared = found;
			shared_with = index;
		}
	}
	if (listed.count < listed.stacks.size()) {
		listed.stacks[listed.count++] = &stack;
		text.text(", stack ");
		count(text, listed.count);
	}
	text.text("), innermost first:\n");
	const std::size_t own =
		shared >= shared_tail_min ? stack.count - shared : stack.count;
	for (std::size_t index = 0; index < own; ++index) {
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
	if (own != stack.count) {
		text.text("  ... then the outermost ");
		count(text, stack.count - own).text(" frames of stack ");
		count(text, shared_with + 1).text(" above\n");
	}
}

/* How much of an entry's stacks is written: what does not fit is said to be
 * left out. */
enum class Detail : std::uint8_t {
	full,
	service_thread,
	none,
};

void entry_stacks(FixedText &text, const Stack &stack, const Peers &peers,
	Detail detail, Listed &listed) noexcept
{
	if (!stack.taken)
		return;
	if (detail == Detail::none) {
		text.text(" the stacks taken here were left out for room\n");
		return;
	}
	stack_lines(text, " where the service thread was", stack, listed);
	if (!peers.looked)
		return;
	if (peers.busy == 0) {
		text.text(" the thread it waited for: none of the driver's queue"
			  " threads was found at a job\n");
		return;
	}
	if (detail == Detail::service_thread) {
		text.text(" the stacks of the driver's threads at a job were left"
			  " out for room\n");
		return;
	}
	for (std::size_t index = 0; index < peers.count; ++index) {
		const Peer &peer = peers.found[index];
		char whose[96];
		FixedText made{whose, sizeof(whose)};
		made.text(" a driver thread at a job then, ")
			.text(queue_words[static_cast<std::size_t>(peer.queue)]);
		stack_lines(text, {whose, made.size()}, peer.stack, listed);
	}
	if (peers.busy > peers.count) {
		text.text(" and ");
		count(text, peers.busy - peers.count)
			.text(" more driver threads at a job, not listed\n");
	}
}

void record_entry(FixedText &text, const Record &record,
	std::uint64_t start_ns, Detail detail, Listed &listed) noexcept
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
	entry_stacks(text, record.stack, record.peers, detail, listed);
}

/* A slow call is its two lines, and its stacks where the slot has room. */
void long_entry(FixedText &text, const LongCall &kept,
	std::uint64_t start_ns, Detail detail, Listed &listed) noexcept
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
	if (!kept.stack.taken)
		text.text(" no stack was taken of this call\n");
	entry_stacks(text, kept.stack, kept.peers, detail, listed);
}

void ring_entry(FixedText &text, const RingHold &kept,
	std::uint64_t start_ns, Detail detail, Listed &listed) noexcept
{
	text.text("\nring thread in one command: thread ");
	count(text, kept.thread).text(", of Vulkan context ");
	count(text, kept.context).text(", noticed ")
		.utc(kept.noticed_utc_ms / 1000);
	if (kept.since_ns < start_ns) {
		text.text("; began before the guest started, for at least ");
	} else {
		text.text("; from ");
		seconds(text, since(kept.since_ns, start_ns))
			.text(", for at least ");
	}
	seconds(text, kept.held_ns).text(
		kept.state == Hold::held ? ", still in it\n" :
		kept.state == Hold::went_on ? ", then went on\n" :
					       ", then not followed\n");
	text.text(" in a Metal compile: ")
		.text(kept.compile ? "yes" : "not seen").text("\n");
	if (detail == Detail::none) {
		text.text(" the stack taken here was left out for room\n");
		return;
	}
	stack_lines(text, " where the ring thread was", kept.stack, listed);
}

[[nodiscard]] bool same_name(const Frame &frame,
	std::initializer_list<std::string_view> symbols) noexcept
{
	for (const std::string_view symbol : symbols)
		if (named(frame, symbol))
			return true;
	return false;
}

/* The index of the ring thread's function in a walk, its size when absent. */
[[nodiscard]] std::size_t ring_loop_of(std::span<const Frame> walked) noexcept
{
	std::size_t at = 0;
	while (at < walked.size() && !named(walked[at], "vkr_ring_thread"))
		++at;
	return at;
}

/* Which write of the record a hold this long is in: it is written when it is
 * kept, at the stall's two times, and every second_record_ns after. */
[[nodiscard]] std::uint64_t hold_write(std::uint64_t held_ns) noexcept
{
	return held_ns >= second_record_ns ?
		1 + held_ns / second_record_ns :
		held_ns >= first_record_ns ? 1 : 0;
}

} // namespace

std::optional<std::uint32_t> ring_of(std::string_view name) noexcept
{
	constexpr std::string_view prefix = "vkr-ring-";
	if (!name.starts_with(prefix))
		return std::nullopt;
	name.remove_prefix(prefix.size());
	std::uint32_t context = 0;
	const auto [end, error] = std::from_chars(
		name.data(), name.data() + name.size(), context);
	if (error != std::errc{} || end != name.data() + name.size())
		return std::nullopt;
	return context;
}

bool ring_in_command(std::span<const Frame> walked) noexcept
{
	const std::size_t loop = ring_loop_of(walked);
	if (loop == walked.size())
		return walked.size() >= stack_walk_limit;
	/* A command is run by a call into the renderer; between commands the
	 * ring thread is in itself and the system's waits, or in the C11
	 * calls it did not inline. */
	for (std::size_t index = 0; index < loop; ++index)
		if (!walked[index].system &&
		    !same_name(walked[index],
			    {"cnd_wait", "mtx_lock", "thrd_yield",
				    "vkr_ring_relax"}))
			return true;
	return false;
}

bool in_metal_compile(std::span<const Frame> walked) noexcept
{
	for (const Frame &frame : walked) {
		if (same_name(frame,
			    {"mtl_new_library", "mtl_new_render_pipeline",
				    "mtl_new_compute_pipeline_state"}))
			return true;
		if (!frame.system || frame.symbol == nullptr)
			continue;
		const std::string_view symbol{frame.symbol};
		if (symbol.find("MTLCompiler") != std::string_view::npos ||
		    symbol.find("MTLLibraryBuilder") != std::string_view::npos)
			return true;
	}
	return false;
}

Stack ring_stack(std::span<const Frame> walked, bool waiting) noexcept
{
	Stack stack{};
	stack.taken = true;
	stack.waiting = waiting;
	keep_frames(stack, walked.first(ring_loop_of(walked)));
	return stack;
}

void keep_frames(Stack &stack, std::span<const Frame> walked,
	std::size_t head, std::size_t limit) noexcept
{
	limit = std::min(limit, stack.frames.size());
	head = std::min(head, limit);
	std::size_t own = 0;
	while (own < walked.size() && walked[own].system)
		++own;
	/* Nothing to leave out, or nothing further to reach. */
	const bool deep = walked.size() > limit && own > head &&
		own < walked.size();
	const std::size_t kept = deep ? head : std::min(walked.size(), limit);
	std::copy_n(walked.begin(), kept, stack.frames.begin());
	stack.count = kept;
	stack.gap_at = 0;
	stack.omitted = 0;
	if (!deep)
		return;
	stack.gap_at = kept;
	stack.omitted = own - kept;
	for (std::size_t index = own;
	     index < walked.size() && stack.count < limit; ++index)
		stack.frames[stack.count++] = walked[index];
}

std::optional<Queue> queue_of(std::string_view name) noexcept
{
	if (const std::size_t colon = name.rfind(':');
	    colon != std::string_view::npos)
		name.remove_prefix(colon + 1);
	const std::size_t digits = name.find_first_of("0123456789");
	if (digits == std::string_view::npos ||
	    name.find_first_not_of("0123456789", digits) !=
		    std::string_view::npos)
		return std::nullopt;
	const std::string_view queue = name.substr(0, digits);
	if (queue == "gdrv")
		return Queue::threaded_context;
	if (queue == "zfq")
		return Queue::submit;
	if (queue == "zcfq" || queue == "zcq")
		return Queue::pipeline_cache;
	return std::nullopt;
}

bool at_a_job(std::span<const Frame> walked) noexcept
{
	/* The driver's innermost frame below the calls it blocks in. */
	const Frame *own = nullptr;
	bool loop = false;
	for (const Frame &frame : walked) {
		if (own == nullptr && !frame.system &&
		    !named(frame, "cnd_wait") && !named(frame, "mtx_lock"))
			own = &frame;
		loop = loop || named(frame, "util_queue_thread_func");
	}
	if (!loop)
		return walked.size() >= stack_walk_limit;
	return own != nullptr && !named(*own, "util_queue_thread_func");
}

Stack peer_stack(std::span<const Frame> walked, bool waiting) noexcept
{
	std::size_t end = 0;
	while (end < walked.size() &&
	       !named(walked[end], "util_queue_thread_func"))
		++end;
	Stack stack{};
	stack.taken = true;
	stack.waiting = waiting;
	keep_frames(stack, walked.first(end), peer_head_frames,
		peer_frame_limit);
	return stack;
}

bool waits_for_queue(const Stack &stack) noexcept
{
	/* The fence of a job, or room in a full queue. An enqueue is also
	 * passed through without waiting: it waits for room only while the
	 * thread waits in a condition wait inside it. */
	bool condition = false;
	for (std::size_t index = 0; stack.taken && index < stack.count;
	     ++index) {
		const Frame &frame = stack.frames[index];
		if (named(frame, "_util_queue_fence_wait") ||
		    named(frame, "_util_queue_fence_wait_timeout") ||
		    (stack.waiting && condition &&
			    named(frame, "util_queue_add_job_locked")))
			return true;
		condition = condition || named(frame, "cnd_wait");
	}
	return false;
}

namespace {

/* The thread's stack, and the driver's threads when it waits for one. */
void sample_with_peers(std::uint32_t thread, Probe &probe, Stack &stack,
	Peers &peers) noexcept
{
	stack = probe.sample(thread);
	peers = Peers{};
	if (!waits_for_queue(stack))
		return;
	peers.looked = true;
	peers.busy = probe.sample_busy_queue_threads(thread, peers.found);
	peers.count = std::min(peers.busy, peers.found.size());
}

} // namespace

bool Log::collect_long_calls(std::uint64_t now_ns,
	const GraphicsWaitSnapshot &seen, const GraphicsWaitFigures &figures,
	Probe &probe) noexcept
{
	/* The finished calls take their samples first, before a call in progress
	 * takes the sample's place. What the figures no longer keep is gone. */
	if (seen.longCalls > long_seen_ + graphicsLongCalls)
		long_seen_ = seen.longCalls - graphicsLongCalls;
	bool changed = false;
	for (; long_seen_ < seen.longCalls; ++long_seen_) {
		const auto found = figures.longCall(long_seen_);
		if (!found)
			continue;
		const bool sampled = found->call.startNs == sampled_start_;
		LongCall &kept = long_[long_total_ % long_.size()];
		kept = LongCall{.call = *found,
			.ended_utc_ms = found->endedWallMs,
			.stack = sampled ? sampled_ : Stack{},
			.peers = sampled ? sampled_peers_ : Peers{}};
		++long_total_;
		changed = true;
	}
	/* A call that will be kept is sampled once, while it still runs. */
	const GraphicsCall &call = seen.call;
	const std::uint32_t service = figures.serviceThread();
	if (call.activity != GraphicsActivity::idle &&
	    sampled_start_ != call.startNs && service != 0) {
		const std::uint64_t age = since(now_ns, call.startNs);
		if (age >= graphicsLongCallNs) {
			sampled_start_ = call.startNs;
			sample_with_peers(service, probe, sampled_,
				sampled_peers_);
		} else if (age >= graphicsLongCallNs - sample_lead_ns) {
			look_at(call.startNs + graphicsLongCallNs);
		}
	}
	return changed;
}

void Log::look_at(std::uint64_t at_ns) noexcept
{
	if (due_ns_ == 0 || at_ns < due_ns_)
		due_ns_ = at_ns;
}

RingHold *Log::hold_of(const Ring &ring) noexcept
{
	if (ring.hold == 0)
		return nullptr;
	RingHold &kept = holds_[(ring.hold - 1) % holds_.size()];
	return kept.number == ring.hold ? &kept : nullptr;
}

bool Log::end_hold(Ring &ring, Hold how) noexcept
{
	RingHold *kept = hold_of(ring);
	ring.hold = 0;
	if (kept == nullptr)
		return false;
	kept->state = how;
	return true;
}

bool Log::follow_ring(Ring &ring, const RingThread &thread,
	std::uint64_t now_ns, bool paused, bool resumed, Probe &probe) noexcept
{
	bool changed = false;
	if (thread.cpu_ns != ring.cpu_ns) {
		changed = end_hold(ring, Hold::went_on);
		ring.cpu_ns = thread.cpu_ns;
		ring.since_ns = now_ns;
		ring.sampled = false;
	}
	/* Time the process did not run, or the guest was paused for, is no
	 * time in a command. One found between commands stays so. */
	if ((paused || resumed) && (!ring.sampled || ring.hold != 0)) {
		changed = end_hold(ring, Hold::unseen) || changed;
		ring.since_ns = now_ns;
		ring.sampled = false;
	}
	if (paused)
		return changed;
	if (ring.hold != 0) {
		rings_quiet_ = false;
		if (RingHold *kept = hold_of(ring)) {
			const std::uint64_t held = since(now_ns, ring.since_ns);
			changed = hold_write(held) != hold_write(kept->held_ns) ||
				changed;
			kept->held_ns = held;
		}
		return changed;
	}
	if (ring.sampled)
		return changed;
	rings_quiet_ = false;
	const std::uint64_t age = since(now_ns, ring.since_ns);
	if (age < ring_hold_ns) {
		if (age >= ring_hold_ns - sample_lead_ns)
			look_at(ring.since_ns + ring_hold_ns);
		return changed;
	}
	/* One that is runnable has not waited: it may yet prove to. */
	if (!thread.waiting)
		return changed;
	const RingSample sample = probe.sample_ring(thread);
	/* One sample for each stillness, whether or not it could be taken. A
	 * thread that has run since it was read gives none, and its CPU time
	 * starts it anew at the next look. */
	ring.sampled = true;
	if (!sample.stack.taken || !sample.stack.waiting || !sample.in_command)
		return changed;
	RingHold &kept = holds_[hold_total_ % holds_.size()];
	kept = RingHold{.number = ++hold_total_,
		.thread = ring.thread,
		.context = thread.context,
		.since_ns = ring.since_ns,
		.held_ns = age,
		.noticed_utc_ms = probe.wall_ms(),
		.state = Hold::held,
		.compile = sample.compile,
		.stack = sample.stack};
	ring.hold = kept.number;
	return true;
}

bool Log::keep_rings(std::span<const RingThread> found, std::uint64_t now_ns,
	Probe &probe) noexcept
{
	bool changed = false;
	for (std::size_t index = 0; index < ring_count_; ++index)
		rings_[index].seen = false;
	/* One already followed has a hold on its port of its own. */
	for (const RingThread &thread : found)
		for (std::size_t index = 0; index < ring_count_; ++index)
			if (rings_[index].port == thread.port) {
				rings_[index].seen = true;
				probe.release_ring_thread(thread.port);
			}
	std::size_t kept = 0;
	for (std::size_t index = 0; index < ring_count_; ++index) {
		if (rings_[index].seen) {
			rings_[kept++] = rings_[index];
		} else {
			changed = end_hold(rings_[index], Hold::unseen) ||
				changed;
			probe.release_ring_thread(rings_[index].port);
		}
	}
	ring_count_ = kept;
	for (const RingThread &thread : found) {
		bool known = false;
		for (std::size_t index = 0; index < ring_count_; ++index)
			known = known || rings_[index].port == thread.port;
		/* Those followed are all among the found, which are no more
		 * than there is room for. */
		if (known)
			continue;
		rings_[ring_count_++] = Ring{.port = thread.port,
			.context = thread.context,
			.thread = ++ring_threads_total_,
			.cpu_ns = thread.cpu_ns,
			.since_ns = now_ns};
	}
	return changed;
}

bool Log::follow_rings(std::uint64_t now_ns, const GraphicsWaitSnapshot &seen,
	Probe &probe) noexcept
{
	const bool resumed = rings_looked_ns_ != 0 &&
		since(now_ns, rings_looked_ns_) > ring_gap_ns;
	rings_looked_ns_ = now_ns;
	rings_quiet_ = true;
	/* A ring thread is a Vulkan context's: with none of those and none
	 * followed there is nothing to look for. */
	if (seen.venusContexts == 0 && ring_count_ == 0) {
		ring_finds_ = 0;
		return false;
	}
	if (seen.venusRingChanges != ring_changes_) {
		ring_changes_ = seen.venusRingChanges;
		ring_finds_ = ring_find_looks;
	}
	/* The followed threads are read by their ports. A sweep of the
	 * process's threads, which costs far more, is made only after the
	 * rings may have changed or one of them could not be read. */
	std::array<RingThread, ring_limit> found{};
	std::size_t count = ring_count_;
	bool find = ring_finds_ != 0;
	for (std::size_t index = 0; !find && index < ring_count_; ++index) {
		found[index] = {.port = rings_[index].port,
			.context = rings_[index].context};
		find = !probe.read_ring_thread(found[index]);
	}
	bool changed = false;
	if (find) {
		if (ring_finds_ != 0)
			--ring_finds_;
		count = std::min(
			probe.find_ring_threads(found), found.size());
		changed = keep_rings(
			std::span{found}.first(count), now_ns, probe);
	}
	/* A ring thread names itself some time after it was asked for: the
	 * watch stays up for the sweeps still owed. A guest that is paused
	 * wakes it again when it goes on. */
	if (ring_finds_ != 0 && seen.venusContexts != 0 && !seen.held)
		rings_quiet_ = false;
	for (std::size_t at = 0; at < count; ++at)
		for (std::size_t index = 0; index < ring_count_; ++index)
			if (rings_[index].port == found[at].port)
				changed = follow_ring(rings_[index], found[at],
						  now_ns, seen.held, resumed,
						  probe) ||
					changed;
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
	made.parkedRequests -= at_start_.parkedRequests;
	made.parkReleasedByBound -= at_start_.parkReleasedByBound;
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
	const std::uint32_t service = figures.serviceThread();
	if ((kind == Freeze::first || kind == Freeze::second) && service != 0)
		sample_with_peers(service, probe, made.stack, made.peers);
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
	due_ns_ = 0;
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
	changed = follow_rings(now_ns, seen, probe) || changed;
	const std::uint32_t parked = seen.parkedRequests - at_start_.parkedRequests;
	const std::uint32_t released =
		seen.parkReleasedByBound - at_start_.parkReleasedByBound;
	changed = parked != parked_ || released != park_released_ || changed;
	parked_ = parked;
	park_released_ = released;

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
		rings_quiet_ && seen.call.activity == GraphicsActivity::idle &&
		(seen.held || kick < 0 || !probe.kick_pending(kick));
	return changed;
}

bool Log::close(std::uint64_t now_ns, const GraphicsWaitFigures &figures,
	Probe &probe) noexcept
{
	bool changed = look(now_ns, figures, probe);
	closed_ = true;
	/* A hold still open is written as long as it got. */
	for (std::size_t index = 0; index < ring_count_; ++index) {
		changed = rings_[index].hold != 0 || changed;
		probe.release_ring_thread(rings_[index].port);
	}
	ring_count_ = 0;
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

std::size_t Log::ring_hold_count() const noexcept
{
	return static_cast<std::size_t>(
		std::min<std::uint64_t>(hold_total_, holds_.size()));
}

const RingHold &Log::ring_hold(std::size_t index) const noexcept
{
	const std::uint64_t oldest = hold_total_ - ring_hold_count();
	return holds_[(oldest + index) % holds_.size()];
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
	count(text, long_total_);
	if (hold_total_ != 0) {
		text.text(", ring threads in one command for 1 s or longer: ");
		count(text, hold_total_);
	}
	text.text("\nbusy-context requests kept from running: ");
	count(text, parked_).text(", of them let run by the bound: ");
	count(text, park_released_).text("\n");

	char entry[entry_bytes];
	/* The own lines of the slow calls and of the held ring threads are kept
	 * room for: they are short, and say how long the longest were whatever
	 * else is left out. */
	std::size_t reserved = 0;
	for (std::size_t index = 0; index < ring_hold_count(); ++index) {
		FixedText made{entry, sizeof(entry)};
		Listed none{};
		ring_entry(made, ring_hold(index), start_ns_, Detail::none,
			none);
		reserved += made.size();
	}
	for (std::size_t index = 0; index < long_count(); ++index) {
		FixedText made{entry, sizeof(entry)};
		Listed none{};
		long_entry(made, long_call(index), start_ns_, Detail::none, none);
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
	 * calls newest first: what a full slot leaves out is the oldest. An
	 * entry that does not fit with its stacks is written with fewer. */
	constexpr Detail details[] = {
		Detail::full, Detail::service_thread, Detail::none};
	Listed listed{};
	const auto append_entry = [&](const auto &write) {
		for (const Detail detail : details) {
			FixedText made{entry, sizeof(entry)};
			Listed with = listed;
			write(made, detail, with);
			if (append(made)) {
				listed = with;
				return;
			}
		}
	};
	const auto append_record = [&](const Record &kept) {
		append_entry([&](FixedText &made, Detail detail, Listed &with) {
			record_entry(made, kept, start_ns_, detail, with);
		});
	};
	for (std::size_t index = 0; index < first_count_; ++index)
		append_record(first_[index]);
	for (std::size_t index = record_count(); index > first_count_; --index)
		append_record(record(index - 1));
	for (std::size_t index = ring_hold_count(); index > 0; --index) {
		const RingHold &kept = ring_hold(index - 1);
		FixedText shortest{entry, sizeof(entry)};
		Listed none{};
		ring_entry(shortest, kept, start_ns_, Detail::none, none);
		reserved -= std::min(reserved, shortest.size());
		append_entry([&](FixedText &made, Detail detail, Listed &with) {
			ring_entry(made, kept, start_ns_, detail, with);
		});
	}
	for (std::size_t index = long_count(); index > 0; --index) {
		const LongCall &kept = long_call(index - 1);
		FixedText shortest{entry, sizeof(entry)};
		Listed none{};
		long_entry(shortest, kept, start_ns_, Detail::none, none);
		reserved -= std::min(reserved, shortest.size());
		append_entry([&](FixedText &made, Detail detail, Listed &with) {
			long_entry(made, kept, start_ns_, detail, with);
		});
	}
	slot[text.size()] = '\0';
	return text.size();
}

} // namespace uml::runtime::graphics_wait
