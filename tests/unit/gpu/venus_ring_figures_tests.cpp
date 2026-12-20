// SPDX-License-Identifier: GPL-2.0-or-later

// The host's graphics wait record asks the renderer where each ring thread is
// in its commands: the number of the command it is in, when it began, and what
// the long ones have taken between them. The figures are what tell a ring that
// is stuck in one long command from a ring that runs many short ones, which a
// reader that only samples the thread's CPU time cannot tell apart.
//
// A ring runs commands that return at once, and commands that return when the
// context says so, which makes a command as long as the test wants. This test
// drives real rings in-process and reads the figures through the host's reader
// (the one the platform's wait figures call):
//
//  - a ring that has run nothing is listed, with its context and ring ids, and
//    with a zero command number, start and long total;
//  - short commands advance the command number, and leave no start and no
//    long command when the ring has run them;
//  - a command in hand shows its number and its start, on the host's uptime
//    clock, and the same start at a later look;
//  - the command that took a long time is counted when it is over, with at
//    least the time it took and no more than the test measured, whether the
//    next command of its batch closes it or the end of the batch does, and a
//    short command after it leaves the count at that; a command of 60 ms is
//    not one;
//  - a command that fails leaves its ring with none in hand;
//  - rings of another context are independent, and a ring that has gone is no
//    longer listed;
//  - the reader names at most as many rings as it is asked for, and none when
//    it is given nowhere to put them;
//  - more rings than the table has slots all run, the table lists the first
//    ones only, and a slot a ring gave up is a later ring's; and
//  - while rings run commands that are long and short, in batches that end on a
//    long one and in batches that do not, and two threads look at them as
//    fast as they can, no look finds a command in hand counted as long, a
//    command that is over left out, totals that do not agree, or a start
//    older than the batch it is in.
//
// A command that is meant to be short counts as long if the host holds the
// ring thread for 100 ms in it. The test bounds the time of every such
// command by what it measured around the step, and asks for the exact count
// only where that bound is under 100 ms; where the host held the step it asks
// for the count within the range the commands allow, and says so.

/* The renderer's ring figures are one of its unstable calls. */
#define VIRGL_RENDERER_UNSTABLE_APIS
#include "require.hpp"
#include "venus_ring.hpp"
#include "virgl_renderer.hpp"
#include "platform/graphics_wait_figures.hpp"

#include <virglrenderer.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <sys/sysctl.h>
#include <time.h>

namespace {

using uml::platform::GraphicsRingFigures;
using uml::testing::require;
using namespace uml::gpu::testing::venus;
using namespace std::chrono_literals;

constexpr std::size_t tableSlots = VIRGL_VENUS_RING_FIGURES_MAX;
constexpr std::uint64_t longCommandNs = VIRGL_VENUS_LONG_COMMAND_NS;
// The bytes the library gives a slot of its table (VKR_RING_FIGURES_LINE).
constexpr std::size_t slotBytes = 128;

std::uint64_t uptimeNs() { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }

std::vector<GraphicsRingFigures> readAll()
{
    std::array<GraphicsRingFigures, tableSlots + 8> out {};
    const auto count = uml::gpu::VirglRenderer::readVenusRingFigures(out.data(), out.size());
    require(count <= tableSlots);
    return {out.begin(), out.begin() + static_cast<std::ptrdiff_t>(count)};
}

std::optional<GraphicsRingFigures> find(std::uint32_t ctx, std::uint64_t ring)
{
    for (const auto& figures : readAll())
        if (figures.context == ctx && figures.ring == ring)
            return figures;
    return std::nullopt;
}

GraphicsRingFigures need(std::uint32_t ctx, std::uint64_t ring)
{
    const auto figures = find(ctx, ring);
    require(figures.has_value());
    return *figures;
}

// The figures of a ring once `ready` holds, or a failure after a while.
template <typename Ready>
GraphicsRingFigures waitFor(std::uint32_t ctx, std::uint64_t ring, Ready ready)
{
    const auto deadline = std::chrono::steady_clock::now() + 10s;
    for (;;) {
        const auto figures = find(ctx, ring);
        if (figures && ready(*figures))
            return *figures;
        require(std::chrono::steady_clock::now() < deadline);
        std::this_thread::sleep_for(1ms);
    }
}

// The ring has run `commands` of its commands in all, and has none in hand.
GraphicsRingFigures waitIdleAt(std::uint32_t ctx, std::uint64_t ring, std::uint64_t commands)
{
    return waitFor(ctx, ring, [commands](const auto& f) {
        return f.commandSeqno == commands && f.commandStartNs == 0;
    });
}

// A ring in a command: its number, and a start.
GraphicsRingFigures waitInCommand(std::uint32_t ctx, std::uint64_t ring, std::uint64_t command)
{
    return waitFor(ctx, ring, [command](const auto& f) {
        return f.commandSeqno == command && f.commandStartNs != 0;
    });
}

// What a step of a test added to the long commands, against what it meant to:
// `wanted` commands were long by design, and `others` were meant to be short.
// Those count as long only if the host held the ring thread in one for the
// threshold, and `windowNs` is a bound the test took, by its own clock, on
// the time any of them took. Under the threshold the count is exact.
void requireLongCommands(const GraphicsRingFigures& before, const GraphicsRingFigures& after,
    std::uint64_t wanted, std::uint64_t others, std::uint64_t windowNs)
{
    require(after.longCommands >= before.longCommands);
    const auto added = after.longCommands - before.longCommands;
    require(added >= wanted);
    require(added <= wanted + others);
    if (windowNs < longCommandNs) {
        require(added == wanted);
    } else {
        std::fprintf(stderr,
            "  the host held a step for %llu ms: its short commands may count as long (%llu added)\n",
            static_cast<unsigned long long>(windowNs / 1'000'000),
            static_cast<unsigned long long>(added));
    }
}

void logRenderer(int, const char* message, void*)
{
    std::fprintf(stderr, "  renderer: %s", message);
}
void retireFence(std::uint32_t, std::uint32_t, std::uint64_t) {}
void contextFatal(std::uint32_t) {}

std::uint32_t nextContext = 1;
std::uint32_t makeContext()
{
    const std::uint32_t id = nextContext++;
    require(vkr_renderer_create_context(id, virtgpuDrmCapsetVenus, 4, "ring"));
    return id;
}

// The table's slots are one cache line each, so the ring threads that write
// theirs do not slow each other. The library takes 128 bytes for a slot: the
// line of every Apple host. A host with a larger line needs a larger slot.
void aSlotIsAsBigAsTheHostsCacheLine()
{
    std::size_t line = 0;
    std::size_t size = sizeof(line);
    require(sysctlbyname("hw.cachelinesize", &line, &size, nullptr, 0) == 0);
    require(line > 0);
    require(line <= slotBytes);
}

void idleRingsAreListed()
{
    const auto ctx = makeContext();
    {
        Ring::Region region(ctx, 100, 1);
        Ring ring(ctx, region, 0, 7);
        const auto figures = need(ctx, 7);
        require(figures.commandSeqno == 0);
        require(figures.commandStartNs == 0);
        require(figures.longCommandNs == 0);
        require(figures.longCommands == 0);
    }
    require(!find(ctx, 7).has_value());
    vkr_renderer_destroy_context(ctx);
}

void shortCommandsLeaveNoLongOnes()
{
    const auto ctx = makeContext();
    {
        Ring::Region region(ctx, 100, 1);
        Ring ring(ctx, region, 0, 7);
        const auto none = need(ctx, 7);
        Stream batch;
        for (int i = 0; i < 3; ++i)
            Ring::shortCommand(batch);
        const auto began = uptimeNs();
        ring.submit(batch);
        const auto figures = waitIdleAt(ctx, 7, 3);
        requireLongCommands(none, figures, 0, 3, uptimeNs() - began);
        require(ring.drained());
        if (figures.longCommands == 0)
            require(figures.longCommandNs == 0);

        Stream more;
        Ring::shortCommand(more);
        const auto beganMore = uptimeNs();
        ring.submit(more);
        const auto after = waitIdleAt(ctx, 7, 4);
        requireLongCommands(figures, after, 0, 1, uptimeNs() - beganMore);
        require(ring.drained());
    }
    vkr_renderer_destroy_context(ctx);
}

// A command that takes less than the threshold is not a long one, however
// long it is: the ring thread waits 60 ms for the context.
void aMediumCommandIsNotLong()
{
    const auto ctx = makeContext();
    {
        Ring::Region region(ctx, 100, 1);
        Ring ring(ctx, region, 0, 7);
        const auto before = need(ctx, 7);

        Stream batch;
        Ring::waitCommand(batch, 1);
        const auto began = uptimeNs();
        ring.submit(batch);
        waitInCommand(ctx, 7, 1);
        std::this_thread::sleep_for(60ms);
        ring.submitSeqno(1);
        const auto after = waitIdleAt(ctx, 7, 1);
        requireLongCommands(before, after, 0, 1, uptimeNs() - began);
        require(ring.drained());
    }
    vkr_renderer_destroy_context(ctx);
}

void longCommandIsCounted()
{
    const auto ctx = makeContext();
    {
        Ring::Region region(ctx, 100, 1);
        Ring ring(ctx, region, 0, 7);
        const auto none = need(ctx, 7);

        Stream batch;
        Ring::waitCommand(batch, 1);        // returns once the context submits 1
        Ring::shortCommand(batch);          // and a short one follows in the batch
        const auto began = uptimeNs();
        ring.submit(batch);

        // The ring is in the command: its number and a start since `began`.
        const auto inHand = waitInCommand(ctx, 7, 1);
        require(inHand.commandStartNs >= began);
        require(inHand.commandStartNs <= uptimeNs());
        require(inHand.longCommands == 0);

        std::this_thread::sleep_for(150ms);
        // The same command, at a later look: the same number and start.
        const auto later = need(ctx, 7);
        require(later.commandSeqno == inHand.commandSeqno);
        require(later.commandStartNs == inHand.commandStartNs);
        require(later.longCommands == 0);

        const auto released = uptimeNs();
        ring.submitSeqno(1);
        const auto over = waitIdleAt(ctx, 7, 2);
        const auto elapsed = uptimeNs() - began;
        // The wait is long; the short command after it, which closes it, is not.
        requireLongCommands(none, over, 1, 1, uptimeNs() - released);
        require(ring.drained());
        require(over.longCommandNs >= 150'000'000);
        require(over.longCommandNs <= elapsed);

        // A second long one, and the short one after it in the batch is not
        // one, nor is the next batch's.
        Stream second;
        Ring::waitCommand(second, 2);
        Ring::shortCommand(second);
        const auto beganSecond = uptimeNs();
        ring.submit(second);
        waitInCommand(ctx, 7, 3);
        std::this_thread::sleep_for(120ms);
        const auto releasedSecond = uptimeNs();
        ring.submitSeqno(2);
        const auto twice = waitIdleAt(ctx, 7, 4);
        requireLongCommands(over, twice, 1, 1, uptimeNs() - releasedSecond);
        require(ring.drained());
        require(twice.longCommandNs >= over.longCommandNs + 120'000'000);
        require(twice.longCommandNs - over.longCommandNs <= uptimeNs() - beganSecond);

        Stream shorts;
        Ring::shortCommand(shorts);
        const auto beganShort = uptimeNs();
        ring.submit(shorts);
        const auto last = waitIdleAt(ctx, 7, 5);
        requireLongCommands(twice, last, 0, 1, uptimeNs() - beganShort);
        require(ring.drained());
        if (last.longCommands == twice.longCommands)
            require(last.longCommandNs == twice.longCommandNs);
    }
    vkr_renderer_destroy_context(ctx);
}

// A batch that ends on a long command has nothing after it to close the
// command, so the end of the batch does.
void aLongCommandThatEndsABatchIsCounted()
{
    const auto ctx = makeContext();
    {
        Ring::Region region(ctx, 100, 1);
        Ring ring(ctx, region, 0, 7);

        Stream batch;
        Ring::waitCommand(batch, 1);
        const auto began = uptimeNs();
        ring.submit(batch);
        waitInCommand(ctx, 7, 1);
        std::this_thread::sleep_for(150ms);
        ring.submitSeqno(1);

        // The first look that finds the ring without a command in hand finds
        // the command counted: the only command it has run is the long one.
        const auto over = waitIdleAt(ctx, 7, 1);
        require(over.longCommands == 1);
        require(over.longCommandNs >= 150'000'000);
        require(over.longCommandNs <= uptimeNs() - began);
        require(ring.drained());

        // The next batch is short, and the count stays.
        Stream shorts;
        Ring::shortCommand(shorts);
        const auto beganShort = uptimeNs();
        ring.submit(shorts);
        const auto after = waitIdleAt(ctx, 7, 2);
        requireLongCommands(over, after, 0, 1, uptimeNs() - beganShort);
        require(ring.drained());
    }
    vkr_renderer_destroy_context(ctx);
}

// A command the renderer cannot run ends the ring thread, and the thread has
// none in hand: a ring that said otherwise would look stuck for ever.
void aFailedCommandLeavesTheRingIdle()
{
    const auto ctx = makeContext();
    {
        Ring::Region region(ctx, 100, 1);
        Ring ring(ctx, region, 0, 7);

        Stream bad;
        bad.u32(0x7ffffff0);                // not a command type
        bad.u32(0);
        // The ring thread may end the context before the wake is submitted.
        ring.submit(bad, true);
        waitIdleAt(ctx, 7, 1);
        // The ring thread has ended and the context has failed with it: the
        // context's destruction takes the ring.
        ring.abandon();
    }
    vkr_renderer_destroy_context(ctx);
}

void ringsAreIndependent()
{
    const auto first = makeContext();
    const auto second = makeContext();
    {
        Ring::Region regionA(first, 100, 1);
        Ring::Region regionB(second, 200, 2);
        Ring a(first, regionA, 0, 7);
        Ring b1(second, regionB, 0, 7);        // the same ring id, another context
        Ring b2(second, regionB, 1, 8);

        Stream hold;
        Ring::waitCommand(hold, 1);
        a.submit(hold);
        waitInCommand(first, 7, 1);

        Stream shorts;
        Ring::shortCommand(shorts);
        b1.submit(shorts);
        require(b1.drained());
        waitIdleAt(second, 7, 1);
        require(need(first, 7).commandStartNs != 0);     // a is still in its command
        require(need(second, 8).commandSeqno == 0);

        // At most as many as asked for, and none to nowhere.
        std::array<GraphicsRingFigures, 8> out {};
        require(uml::gpu::VirglRenderer::readVenusRingFigures(out.data(), 0) == 0);
        require(uml::gpu::VirglRenderer::readVenusRingFigures(nullptr, out.size()) == 0);
        require(uml::gpu::VirglRenderer::readVenusRingFigures(out.data(), 1) == 1);
        std::size_t mine = 0;
        for (const auto& f : readAll())
            mine += (f.context == first || f.context == second) ? 1 : 0;
        require(mine == 3);

        b2.destroy();
        require(!find(second, 8).has_value());
        require(find(second, 7).has_value());

        a.submitSeqno(1);
        require(a.drained());
    }
    vkr_renderer_destroy_context(first);
    vkr_renderer_destroy_context(second);
    require(!find(first, 7).has_value());
    require(!find(second, 7).has_value());
}

void aFullTableStillRuns()
{
    // Rings beyond the table's slots run all the same, and are not listed; the
    // slots of rings that went are given out again.
    constexpr std::uint32_t rings = tableSlots + 4;
    const auto ctx = makeContext();
    {
        // One window more, for the ring that takes a slot that was given up: a
        // window starts with its head and status at zero.
        Ring::Region region(ctx, 100, rings + 1);
        std::vector<std::unique_ptr<Ring>> made;
        for (std::uint32_t i = 0; i < rings; ++i)
            made.push_back(std::make_unique<Ring>(ctx, region, i, 1000 + i));

        std::size_t listed = 0;
        for (const auto& f : readAll())
            listed += f.context == ctx ? 1 : 0;
        require(listed == tableSlots);

        Stream shorts;
        Ring::shortCommand(shorts);
        for (auto& ring : made) {
            ring->submit(shorts);
            require(ring->drained());
        }
        // Every ring that is listed has run its command.
        for (const auto& f : readAll())
            if (f.context == ctx)
                require(f.commandSeqno == 1);

        // The last ring was without a slot or took the one that was left; its
        // slot, or one that a ring that went gives up, is the next ring's.
        made.front()->destroy();
        made[1]->destroy();
        require(!find(ctx, 1000).has_value());
        Ring again(ctx, region, rings, 5000);
        Stream one;
        Ring::shortCommand(one);
        again.submit(one);
        require(again.drained());
        require(need(ctx, 5000).commandSeqno == 1);
    }
    vkr_renderer_destroy_context(ctx);
}

// The rings of this case run, round by round, three commands each: an odd
// round's are two short ones and then a long one, so that the end of the batch
// closes the long command, and an even round's are a long one and then two
// short ones, so that the next command closes it. The long command is a wait
// that the test releases after 105 ms. Every look at a ring, on two threads
// that do nothing else, is checked against what the schedule says the ring
// can show at that command:
//  - the count of long commands is that of the commands before the one the
//    start belongs to, or of all of them when the ring has none in hand, and
//    so a long command is never both in hand and counted, nor over and not
//    counted. The start can belong to a command later than the number, for
//    the ring thread stores the start before the number: after an odd
//    round's long command, a start from the next batch (which is later than
//    that batch's submission) goes with the count that includes it;
//  - the totals agree with each other and with the threshold, and only go up;
//  - the start is not older than the batch the command is in, and not in the
//    future; and
//  - no command is counted before the test lets it go.
// A ring the host held for 100 ms in a short command counts one that is not
// in the schedule, and the case leaves that ring's looks out.
constexpr int stressRounds = 12;
constexpr std::uint32_t stressRings = 6;
constexpr std::uint64_t stressBase = 300;

// The number of the command that is the round's long one.
std::uint64_t waitCommandOf(int round)
{
    return round % 2 ? 3u * static_cast<unsigned>(round) : 3u * static_cast<unsigned>(round) - 2;
}

// How many of the schedule's long commands come before `command`.
std::uint64_t longBefore(std::uint64_t command)
{
    std::uint64_t count = 0;
    for (int round = 1; round <= stressRounds; ++round)
        count += waitCommandOf(round) < command ? 1 : 0;
    return count;
}

// What the test knows of a ring, for the readers: which of its long commands
// it has let go, and when each batch was submitted.
struct StressRing {
    std::uint32_t ctx = 0;
    std::uint64_t id = 0;
    std::atomic<int> released {0};
    std::array<std::atomic<std::uint64_t>, stressRounds + 1> submittedNs {};
};

// What a reader has seen of a ring, and what it found wrong with it.
struct Seen {
    std::uint64_t commandSeqno = 0, longCommands = 0, longCommandNs = 0;
    std::vector<std::string> violations;
};

struct Reader {
    std::array<Seen, stressRings> seen;
    std::uint64_t looks = 0;
    std::uint64_t inCommand = 0;
};

void checkLook(const StressRing& ring, Seen& seen, const GraphicsRingFigures& f,
    int releasedAfter, std::uint64_t nowNs)
{
    const auto bad = [&](const char* what) {
        char text[256];
        std::snprintf(text, sizeof(text),
            "ring %llu: %s (command %llu, start %llu, long %llu in %llu ns, %d let go)",
            static_cast<unsigned long long>(ring.id), what,
            static_cast<unsigned long long>(f.commandSeqno),
            static_cast<unsigned long long>(f.commandStartNs),
            static_cast<unsigned long long>(f.longCommands),
            static_cast<unsigned long long>(f.longCommandNs), releasedAfter);
        seen.violations.emplace_back(text);
    };

    if (f.commandSeqno < seen.commandSeqno || f.longCommands < seen.longCommands ||
        f.longCommandNs < seen.longCommandNs)
        bad("a figure went down");
    seen.commandSeqno = f.commandSeqno;
    seen.longCommands = f.longCommands;
    seen.longCommandNs = f.longCommandNs;

    if (f.longCommands > static_cast<std::uint64_t>(releasedAfter))
        bad("a long command counted before it was let go");
    if ((f.longCommands == 0) != (f.longCommandNs == 0))
        bad("the totals do not agree");
    if (f.longCommandNs < f.longCommands * longCommandNs)
        bad("a long command shorter than the threshold");
    if (f.commandStartNs > nowNs)
        bad("a start in the future");
    if (f.commandSeqno == 0) {
        if (f.longCommands != 0)
            bad("a long command before the first command");
        return;
    }
    if (f.commandSeqno > 3u * stressRounds) {
        bad("a command beyond the schedule");
        return;
    }

    const int round = static_cast<int>((f.commandSeqno - 1) / 3) + 1;
    if (f.commandStartNs != 0 &&
        f.commandStartNs < ring.submittedNs[static_cast<std::size_t>(round)].load())
        bad("a start older than the batch it is in");

    const auto before = longBefore(f.commandSeqno);
    if (f.commandSeqno == waitCommandOf(round)) {
        // In the long command, which is not counted yet; or past it with none
        // in hand, which only the end of an odd round's batch is, and then it
        // is counted. In that case the thread can already have begun the next
        // batch's command, and the start shows it before the number does.
        const auto nextBatchNs = round % 2 == 1 && round < stressRounds
            ? ring.submittedNs[static_cast<std::size_t>(round) + 1].load()
            : 0;
        const bool nextStart = f.commandStartNs != 0 && nextBatchNs != 0 &&
            f.commandStartNs >= nextBatchNs;
        const bool inHand = f.commandStartNs != 0 && !nextStart;
        const auto wanted = inHand ? before : before + 1;
        if (f.longCommands != wanted)
            bad(inHand ? "the long command in hand is counted"
                       : "the long command that is over is not counted");
    } else if (f.longCommands != before) {
        bad("the long commands counted are not those before the command");
    }
}

void lookAtRings(const std::array<StressRing, stressRings>& rings, const std::atomic<bool>& stop,
    Reader& reader)
{
    std::array<GraphicsRingFigures, tableSlots + 8> out {};
    while (!stop.load(std::memory_order_relaxed)) {
        const auto count = uml::gpu::VirglRenderer::readVenusRingFigures(out.data(), out.size());
        for (std::size_t i = 0; i < count; ++i) {
            for (std::size_t r = 0; r < stressRings; ++r) {
                if (out[i].context != rings[r].ctx || out[i].ring != rings[r].id)
                    continue;
                const int releasedAfter = rings[r].released.load(std::memory_order_acquire);
                checkLook(rings[r], reader.seen[r], out[i], releasedAfter, uptimeNs());
                ++reader.looks;
                reader.inCommand += out[i].commandStartNs != 0 ? 1 : 0;
            }
        }
    }
}

void figuresStayWholeWhileRingsRun()
{
    std::array<StressRing, stressRings> rings;
    std::vector<std::unique_ptr<Ring::Region>> regions;
    std::vector<std::unique_ptr<Ring>> made;
    for (std::uint32_t i = 0; i < stressRings; ++i) {
        rings[i].ctx = makeContext();
        rings[i].id = stressBase + i;
        regions.push_back(std::make_unique<Ring::Region>(rings[i].ctx, 100 + i, 1));
        made.push_back(std::make_unique<Ring>(rings[i].ctx, *regions[i], 0, rings[i].id));
    }

    std::atomic<bool> stop {false};
    Reader readerA, readerB;
    std::thread lookA([&] { lookAtRings(rings, stop, readerA); });
    std::thread lookB([&] { lookAtRings(rings, stop, readerB); });

    for (int round = 1; round <= stressRounds; ++round) {
        for (std::uint32_t i = 0; i < stressRings; ++i) {
            Stream batch;
            if (round % 2) {
                Ring::shortCommand(batch);
                Ring::shortCommand(batch);
                Ring::waitCommand(batch, static_cast<std::uint64_t>(round));
            } else {
                Ring::waitCommand(batch, static_cast<std::uint64_t>(round));
                Ring::shortCommand(batch);
                Ring::shortCommand(batch);
            }
            rings[i].submittedNs[static_cast<std::size_t>(round)].store(uptimeNs());
            made[i]->submit(batch);
        }
        for (std::uint32_t i = 0; i < stressRings; ++i)
            waitInCommand(rings[i].ctx, rings[i].id, waitCommandOf(round));
        std::this_thread::sleep_for(105ms);
        for (std::uint32_t i = 0; i < stressRings; ++i) {
            rings[i].released.store(round, std::memory_order_release);
            made[i]->submitSeqno(static_cast<std::uint64_t>(round));
        }
        for (std::uint32_t i = 0; i < stressRings; ++i)
            waitIdleAt(rings[i].ctx, rings[i].id, 3u * static_cast<std::uint64_t>(round));
    }

    stop.store(true);
    lookA.join();
    lookB.join();

    // A ring the host held for 100 ms in a short command counts a long
    // command that is not in the schedule, and what the readers found of it
    // means nothing. A ring that ends with the schedule's count is judged.
    std::size_t judged = 0;
    std::size_t violations = 0;
    for (std::uint32_t i = 0; i < stressRings; ++i) {
        const auto last = need(rings[i].ctx, rings[i].id);
        if (last.longCommands != static_cast<std::uint64_t>(stressRounds)) {
            std::fprintf(stderr, "  ring %llu counted %llu long commands: the host held it in a short one\n",
                static_cast<unsigned long long>(rings[i].id),
                static_cast<unsigned long long>(last.longCommands));
            continue;
        }
        ++judged;
        for (const auto* reader : {&readerA, &readerB})
            for (const auto& text : reader->seen[i].violations) {
                std::fprintf(stderr, "  %s\n", text.c_str());
                ++violations;
            }
    }
    std::fprintf(stderr, "  %llu looks, %llu of them at a command in hand; %zu of %u rings judged\n",
        static_cast<unsigned long long>(readerA.looks + readerB.looks),
        static_cast<unsigned long long>(readerA.inCommand + readerB.inCommand), judged,
        stressRings);
    require(readerA.looks + readerB.looks > 1000);
    require(violations == 0);

    made.clear();
    regions.clear();
    for (const auto& ring : rings)
        vkr_renderer_destroy_context(ring.ctx);
}

} // namespace

int main()
{
    const vkr_renderer_callbacks callbacks {
        .debug_logger = logRenderer,
        .retire_fence = retireFence,
        .context_fatal = contextFatal,
    };
    require(vkr_renderer_init(vkrRendererThreadSync | vkrRendererAsyncFenceCb, &callbacks));

    struct Case {
        const char* name;
        void (*run)();
    };
    for (const Case& c : {
             Case {"a slot is as big as the host's cache line", aSlotIsAsBigAsTheHostsCacheLine},
             Case {"idle rings are listed", idleRingsAreListed},
             Case {"short commands leave no long ones", shortCommandsLeaveNoLongOnes},
             Case {"a medium command is not long", aMediumCommandIsNotLong},
             Case {"a long command is counted", longCommandIsCounted},
             Case {"a long command that ends a batch is counted", aLongCommandThatEndsABatchIsCounted},
             Case {"a failed command leaves the ring idle", aFailedCommandLeavesTheRingIdle},
             Case {"rings are independent", ringsAreIndependent},
             Case {"a full table still runs", aFullTableStillRuns},
             Case {"figures stay whole while rings run", figuresStayWholeWhileRingsRun},
         }) {
        std::fprintf(stderr, "ring figures case: %s\n", c.name);
        c.run();
    }

    vkr_renderer_fini();
    return 0;
}
