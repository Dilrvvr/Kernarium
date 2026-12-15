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
//    least the time it took and no more than the test measured, and a short
//    command after it, in one batch or the next, leaves the count at that;
//  - rings of another context are independent, and a ring that has gone is no
//    longer listed;
//  - the reader names at most as many rings as it is asked for; and
//  - more rings than the table has slots all run, the table lists the first
//    ones only, and a slot a ring gave up is a later ring's.

#include "require.hpp"
#include "venus_ring.hpp"
#include "virgl_renderer.hpp"
#include "platform/graphics_wait_figures.hpp"

#include <array>
#include <chrono>
#include <cstdio>
#include <memory>
#include <optional>
#include <thread>
#include <vector>

#include <time.h>

namespace {

using uml::platform::GraphicsRingFigures;
using uml::testing::require;
using namespace uml::gpu::testing::venus;
using namespace std::chrono_literals;

constexpr std::size_t tableSlots = 64;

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
        Stream batch;
        for (int i = 0; i < 3; ++i)
            Ring::shortCommand(batch);
        ring.submit(batch);
        require(ring.drained());
        const auto figures = waitFor(ctx, 7, [](const auto& f) {
            return f.commandSeqno == 3 && f.commandStartNs == 0;
        });
        require(figures.longCommands == 0);
        require(figures.longCommandNs == 0);

        Stream more;
        Ring::shortCommand(more);
        ring.submit(more);
        require(ring.drained());
        waitFor(ctx, 7, [](const auto& f) { return f.commandSeqno == 4 && f.commandStartNs == 0; });
    }
    vkr_renderer_destroy_context(ctx);
}

void longCommandIsCounted()
{
    const auto ctx = makeContext();
    {
        Ring::Region region(ctx, 100, 1);
        Ring ring(ctx, region, 0, 7);

        Stream batch;
        Ring::waitCommand(batch, 1);        // returns once the context submits 1
        Ring::shortCommand(batch);          // and a short one follows in the batch
        const auto began = uptimeNs();
        ring.submit(batch);

        // The ring is in the command: its number and a start since `began`.
        const auto inHand = waitFor(ctx, 7, [](const auto& f) {
            return f.commandSeqno == 1 && f.commandStartNs != 0;
        });
        require(inHand.commandStartNs >= began);
        require(inHand.commandStartNs <= uptimeNs());
        require(inHand.longCommands == 0);

        std::this_thread::sleep_for(150ms);
        // The same command, at a later look: the same number and start.
        const auto later = need(ctx, 7);
        require(later.commandSeqno == inHand.commandSeqno);
        require(later.commandStartNs == inHand.commandStartNs);
        require(later.longCommands == 0);

        ring.submitSeqno(1);
        require(ring.drained());
        const auto elapsed = uptimeNs() - began;
        const auto over = waitFor(ctx, 7, [](const auto& f) {
            return f.commandSeqno == 2 && f.commandStartNs == 0;
        });
        require(over.longCommands == 1);
        require(over.longCommandNs >= 150'000'000);
        require(over.longCommandNs <= elapsed);

        // A second long one, and the short one after it in the batch is not
        // one, nor is the next batch's.
        Stream second;
        Ring::waitCommand(second, 2);
        Ring::shortCommand(second);
        const auto beganSecond = uptimeNs();
        ring.submit(second);
        waitFor(ctx, 7, [](const auto& f) { return f.commandSeqno == 3 && f.commandStartNs != 0; });
        std::this_thread::sleep_for(120ms);
        ring.submitSeqno(2);
        require(ring.drained());
        const auto twice = waitFor(ctx, 7, [](const auto& f) {
            return f.commandSeqno == 4 && f.commandStartNs == 0;
        });
        require(twice.longCommands == 2);
        require(twice.longCommandNs >= over.longCommandNs + 120'000'000);
        require(twice.longCommandNs - over.longCommandNs <= uptimeNs() - beganSecond);

        Stream shorts;
        Ring::shortCommand(shorts);
        ring.submit(shorts);
        require(ring.drained());
        const auto last = waitFor(ctx, 7, [](const auto& f) {
            return f.commandSeqno == 5 && f.commandStartNs == 0;
        });
        require(last.longCommands == 2);
        require(last.longCommandNs == twice.longCommandNs);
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
        waitFor(first, 7, [](const auto& f) { return f.commandSeqno == 1 && f.commandStartNs != 0; });

        Stream shorts;
        Ring::shortCommand(shorts);
        b1.submit(shorts);
        require(b1.drained());
        waitFor(second, 7, [](const auto& f) { return f.commandSeqno == 1 && f.commandStartNs == 0; });
        require(need(first, 7).commandStartNs != 0);     // a is still in its command
        require(need(second, 8).commandSeqno == 0);

        // At most as many as asked for.
        std::array<GraphicsRingFigures, 8> out {};
        require(uml::gpu::VirglRenderer::readVenusRingFigures(out.data(), 0) == 0);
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
             Case {"idle rings are listed", idleRingsAreListed},
             Case {"short commands leave no long ones", shortCommandsLeaveNoLongOnes},
             Case {"a long command is counted", longCommandIsCounted},
             Case {"rings are independent", ringsAreIndependent},
             Case {"a full table still runs", aFullTableStillRuns},
         }) {
        std::fprintf(stderr, "ring figures case: %s\n", c.name);
        c.run();
    }

    vkr_renderer_fini();
    return 0;
}
