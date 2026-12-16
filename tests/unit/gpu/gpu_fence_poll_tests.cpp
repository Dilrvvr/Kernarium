// SPDX-License-Identifier: GPL-2.0-or-later
// How the device polls the fences it holds for a guest. The production
// Virtio-GPU device behind the production transport, on a renderer whose
// fences the test retires and whose polls it records: the poll timer starts
// once the fence is held and not before the host has run the command, backs
// off while the fence stays busy, and polls the Virgl renderer once for all
// of its contexts.
#include "deferred_fences.hpp"
#include "fence_holding_gpu.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <vector>

#include <sys/resource.h>

namespace uml::gpu::testing {
namespace {

using Clock = FenceHoldingRenderer::Clock;
using Microseconds = std::chrono::duration<double, std::micro>;

/* A poll waits at least its interval, less what the clocks of the timer and
 * of the test may disagree by. */
constexpr double timerTolerance = 0.9;

/* Runs `body` on a connection to the device with a renderer that holds every
 * fence, once the guest has created the contexts: Virgl for those named in
 * `virglContexts`, Venus for those in `venusContexts`. */
void withContexts(
    std::span<const std::uint32_t> virglContexts,
    std::span<const std::uint32_t> venusContexts,
    const std::function<void(
        FenceHoldingRenderer&, GpuGuest&, std::uint32_t)>& body,
    const std::function<void(FenceHoldingRenderer&)>& prepare = {})
{
    FenceHoldingRenderer renderer;
    if (prepare)
        prepare(renderer);
    auto server = makeGpuVhostUserServerOnDependencies(
        std::make_shared<PlainDisplay>(), renderer);
    std::optional<GpuGuest> guest;
    withServerConnection(*server, [&](int socket) {
        guest.emplace(socket, true);
        std::uint16_t created = 0;
        for (const auto context : virglContexts) {
            (void)guest->post(contextCreate(context));
            ++created;
        }
        for (const auto context : venusContexts) {
            (void)guest->post(contextCreate(context, protocol::venusCapsetId));
            ++created;
        }
        guest->kickControl();
        awaitCondition([&] { return guest->controlUsed() == created; });
        body(renderer, *guest, created);
    });
}

/* A guest whose submission takes 3 ms of host time before the device holds
 * its fence has not started waiting for the fence until then. The poll for it
 * starts when the fence is held: it never comes sooner than its first
 * interval after that. */
void thePollStartsOnceTheFenceIsHeld()
{
    const std::array<std::uint32_t, 1> virgl {3};
    withContexts(virgl, {}, [](auto& renderer, auto& guest, auto created) {
        renderer.setSubmitDelay(std::chrono::milliseconds {3});
        (void)guest.post(fencedSubmit(3, 7));
        guest.kickControl();
        awaitCondition([&] { return !renderer.polls().empty(); });
        const auto firstPoll = renderer.polls().front().when;
        const auto held = renderer.lastFenceCreated();
        const auto wait =
            std::chrono::duration_cast<Microseconds>(firstPoll - held);
        require(wait.count() >= fencePollSchedule.front() * timerTolerance,
                "the first poll came before the fence's first interval had "
                "passed: the timer ran while the host was still encoding "
                "the command");
        /* The one arm is the one the held fence made: an arm before the
         * command would have been the second. */
        require(renderer.polls().front().armsBefore == 1,
                "the timer was armed other than once for the first fence");
        renderer.retireFences();
        awaitCondition([&] { return guest.controlUsed() == created + 1; });
    });
}

/* A submission that holds nothing and leaves the renderer no work has no
 * poll to start. */
void anIdleSubmitArmsNothing()
{
    const std::array<std::uint32_t, 1> virgl {3};
    withContexts(virgl, {}, [](auto& renderer, auto& guest, auto created) {
        (void)guest.post(unfencedSubmit(3));
        guest.kickControl();
        awaitCondition([&] { return guest.controlUsed() == created + 1; });
        settle(guest.socket());
        require(renderer.arms().empty(),
                "a submission that held nothing armed the fence timer");
    });
}

/* While the fence stays busy each poll waits longer than the one before, up
 * to a millisecond, and the polls of a long fence are a few dozen in the time
 * that a fixed interval of 100 us polls 300 times. */
void theIntervalBacksOffWhileTheFenceStaysBusy()
{
    const std::array<std::uint32_t, 1> virgl {3};
    withContexts(virgl, {}, [](auto& renderer, auto& guest, auto created) {
        (void)guest.post(fencedSubmit(3, 7));
        guest.kickControl();
        awaitCondition([&] { return renderer.polls().size() >= 8; });
        const auto polls = renderer.polls();
        for (std::size_t index = 1; index < polls.size(); ++index) {
            const auto gap = std::chrono::duration_cast<Microseconds>(
                polls[index].when - polls[index - 1].when);
            const auto interval =
                fencePollSchedule[std::min(index, fencePollSchedule.size() - 1)];
            require(gap.count() >= interval * timerTolerance,
                    "a poll came sooner than the interval that follows the "
                    "polls before it");
        }
        /* The window is counted from the first poll: every poll after it
         * waited at least as long as the schedule says, so at most this many
         * fit, whatever the host does meanwhile. */
        const auto window = std::chrono::milliseconds {30};
        std::this_thread::sleep_for(window);
        const auto first = renderer.polls().front().when;
        std::size_t inWindow = 0;
        for (const auto& poll : renderer.polls()) {
            if (poll.when - first <= window)
                ++inWindow;
        }
        require(inWindow <= 36,
                "a busy fence was polled as often as a fixed 100 us interval "
                "would");
        renderer.retireFences();
        awaitCondition([&] { return guest.controlUsed() == created + 1; });
    });
}

/* Two Virgl contexts and a Venus one hold a fence each. A Virgl poll retires
 * the fences of every Virgl context, so the tick polls one of them, and the
 * Venus context, whose fences retire only when it is polled, as well. */
void aVirglPollServesEveryVirglContext()
{
    const std::array<std::uint32_t, 2> virgl {3, 4};
    const std::array<std::uint32_t, 1> venus {5};
    withContexts(virgl, venus, [](auto& renderer, auto& guest, auto created) {
        (void)guest.post(fencedSubmit(3, 7));
        (void)guest.post(fencedSubmit(4, 8));
        (void)guest.post(fencedSubmit(5, 9));
        guest.kickControl();
        awaitCondition([&] { return renderer.fencesCreated() == 3; });
        /* The timer's ticks run on the thread that holds the commands, so a
         * tick is wholly before the last fence is held or wholly after. */
        const auto lastHeld = renderer.lastFenceCreated();
        awaitCondition([&] {
            std::size_t after = 0;
            for (const auto& poll : renderer.polls()) {
                if (poll.when > lastHeld)
                    ++after;
            }
            return after >= 6;
        });
        const auto polls = renderer.polls();
        std::size_t ticks = 0;
        for (const auto& poll : polls) {
            if (poll.when <= lastHeld)
                continue;
            require(poll.contextId == (ticks % 2 == 0 ? 3U : 5U),
                    "a tick did not poll one Virgl context and the Venus "
                    "context, in that order");
            ++ticks;
        }
        renderer.retireFences();
        awaitCondition([&] { return guest.controlUsed() == created + 3; });
    });
}

/* The schedule's step after the cap's: the fence poll has backed off to the
 * longest interval after this many arms (the first, and one per busy poll). */
constexpr std::size_t armsAtTheCap = fencePollSchedule.size();

/* How many arms of the first fence's poll have run, and a command arrives
 * while it waits at the longest interval: `command` is posted on the device's
 * thread, right after the arm that is the cap's. */
template <typename Command>
void aCommandArrivesWhileThePollIsAtTheCap(Command command)
{
    const std::array<std::uint32_t, 2> virgl {3, 4};
    withContexts(virgl, {}, [&](auto& renderer, auto& guest, auto created) {
        std::atomic_bool posted {};
        renderer.onArm([&](std::size_t armed) {
            if (armed != armsAtTheCap || posted.exchange(true))
                return;
            (void)guest.post(command());
            guest.kickControl();
        });
        (void)guest.post(fencedSubmit(3, 7));
        guest.kickControl();
        awaitCondition([&] { return renderer.arms().size() > armsAtTheCap + 2; });
        const auto arms = renderer.arms();
        require(arms[armsAtTheCap - 1].microseconds == fencePollSchedule.back(),
                "the poll was not at its longest interval");
        /* The next arm is the command's, which started the intervals over
         * and brought the tick forward to the first of them; the one after,
         * the first poll's, backs off from there. A host that stalled until
         * the tick was due before it ran the command left nothing to bring
         * forward, but even then the intervals start over. */
        require(arms[armsAtTheCap].microseconds < fencePollSchedule.back(),
                "a command that handed the host work left the poll at its "
                "longest interval");
        const auto ran = std::chrono::duration_cast<Microseconds>(
            renderer.submitTimes().back() - arms[armsAtTheCap - 1].when);
        if (ran.count() < fencePollSchedule.back() * 0.5) {
            require(arms[armsAtTheCap].microseconds ==
                        fencePollSchedule.front(),
                    "the tick was not brought forward to the first interval");
            require(arms[armsAtTheCap + 1].microseconds ==
                        fencePollSchedule[1],
                    "the intervals did not start over from the first");
        }
        renderer.retireFences();
        awaitCondition([&] { return guest.controlUsed() == created + 2; });
    });
}

/* A submission that carries no fence still hands the host work, and the held
 * fence may be waiting for it. */
void anUnfencedSubmitStartsThePollOver()
{
    aCommandArrivesWhileThePollIsAtTheCap(
        [] { return unfencedSubmit(4); });
}

/* A fence held while another waits reuses the timer that is running, which
 * is brought forward to the first interval, not left to its own. */
void aFenceHeldWhileAnotherWaitsStartsThePollOver()
{
    aCommandArrivesWhileThePollIsAtTheCap(
        [] { return fencedSubmit(4, 8); });
}

/* Fence B becomes ready just after a look at it, while the poll is at its
 * longest interval, and about a third of a millisecond later a command of
 * another context arrives that takes five milliseconds of host time. B was
 * ready first, so it is on the used ring first: the device looks at B before
 * it runs the command, as the tick that the command delays would have. */
void aReadyFenceIsPublishedBeforeALongCommand()
{
    const std::array<std::uint32_t, 2> virgl {3, 4};
    withContexts(virgl, {}, [](auto& renderer, auto& guest, auto created) {
        std::atomic<std::size_t> commandNumber {~std::size_t {}};
        std::atomic_bool posted {};
        renderer.onBusyRead([&](std::uint32_t contextId, unsigned reads) {
            if (contextId != 3 || reads != armsAtTheCap - 1 ||
                posted.exchange(true)) {
                return;
            }
            /* B is ready from the next look, and the next tick is a
             * millisecond away. The look the command finds due is the one
             * the first interval after this one allows. */
            renderer.retireContext(3);
            std::this_thread::sleep_for(std::chrono::microseconds {300});
            renderer.setSubmitDelay(std::chrono::milliseconds {5});
            commandNumber = guest.post(unfencedSubmit(4));
            guest.kickControl();
        });
        const auto fenced = guest.post(fencedSubmit(3, 7));
        guest.kickControl();
        awaitCondition([&] { return guest.controlUsed() == created + 2; });
        require(guest.controlUsedHead(created) == 2U * fenced,
                "the fence that was ready came after the long command");
        require(guest.controlUsedHead(created + 1U) ==
                    2U * commandNumber.load(),
                "the long command did not complete second");
    });
}

/* A context is not due for an idle trim while it waits for a fence, so the
 * trim's timer is not armed while the device holds the last fence of a guest
 * that then sends nothing. The retirement is where the quiet period starts:
 * it arms the timer, and the context is trimmed.
 * Mutant: pollHeldFences() does not arm the idle trim after a retirement. */
void aRetiredFenceBringsTheIdleTrim(std::uint32_t capset)
{
    const std::array<std::uint32_t, 1> context {3};
    const bool venus = capset == protocol::venusCapsetId;
    const std::span<const std::uint32_t> one {context};
    const std::span<const std::uint32_t> none;
    const unsigned perQuietPeriod =
        venus ? 1U : ContextIdleTracker::reportsPerIdlePeriod;
    withContexts(
        venus ? none : one,
        venus ? one : none,
        [&](auto& renderer, auto& guest, auto created) {
            const auto reports = [&] {
                return venus ? renderer.vulkanIdleReports()
                             : renderer.glIdleReports();
            };
            /* The new context has had its trims, and no timer runs. */
            awaitCondition([&] { return reports() == perQuietPeriod; });
            (void)guest.post(fencedSubmit(3, 7));
            guest.kickControl();
            awaitCondition([&] { return renderer.fencesCreated() == 1; });
            renderer.retireFences();
            awaitCondition([&] { return guest.controlUsed() == created + 1; });
            awaitCondition([&] { return reports() == 2 * perQuietPeriod; });
        },
        [](FenceHoldingRenderer& renderer) {
            renderer.followIdleContexts(std::chrono::milliseconds {30});
        });
}

void aRetiredVirglFenceBringsTheIdleTrim()
{
    aRetiredFenceBringsTheIdleTrim(protocol::virglCapsetId);
}

void aRetiredVenusFenceBringsTheIdleTrim()
{
    aRetiredFenceBringsTheIdleTrim(protocol::venusCapsetId);
}

/* The one 8-byte count a notification writes to an interrupt descriptor. */
constexpr std::size_t notificationSize = sizeof(std::uint64_t);

/* The interrupt descriptor of one queue that the guest does not read for the
 * whole of a test. */
enum class Unread {
    control,
    cursor,
};

/* Whether `heads` are exactly the heads of the commands `expected`, in any
 * order: each completed once. */
[[nodiscard]] bool completedExactlyOnce(
    const GpuGuest& guest,
    std::size_t firstEntry,
    std::vector<std::uint32_t> expected)
{
    std::vector<std::uint32_t> heads;
    for (std::size_t entry = firstEntry; entry < firstEntry + expected.size(); ++entry)
        heads.push_back(guest.controlUsedHead(entry));
    std::sort(heads.begin(), heads.end());
    std::sort(expected.begin(), expected.end());
    return heads == expected;
}

/* Fence X is held on context 3 or 4 and fence Y on the other; the poll is at
 * its longest interval. When the later context's fence is ready first the
 * fences are on their contexts' own timelines: the device retires fences of
 * its own timeline in the order they were sent, whichever is ready.
 * X is ready before a command of context 5 which takes
 * three milliseconds of host time, Y while it runs, and the guest reads the
 * interrupt descriptor of `unread` from the start of the test to its end:
 * the pipe is full, so no notification can be written. The device keeps
 * serving the renderer all the same: X is on the used ring when the command
 * starts and Y soon after it ends, though the guest has not read anything.
 * The control queue's guest then reads, and is notified once for all the
 * entries; when it is the cursor queue's descriptor that is full, the control
 * queue's guest is notified at once. */
void aFenceBecomesReadyDuringALongCommand(Unread unread, bool firstIsReady)
{
    const std::array<std::uint32_t, 3> virgl {3, 4, 5};
    withContexts(virgl, {}, [&](auto& renderer, auto& guest, auto created) {
        const auto fullQueue =
            unread == Unread::control ? controlQueue : cursorQueue;
        guest.takeCalls();
        const auto filled = guest.fillCalls(fullQueue);
        require(filled >= 8U * notificationSize,
                "the interrupt descriptor took too few notifications to be a "
                "full one");

        const std::uint32_t readyContext = firstIsReady ? 3U : 4U;
        const std::uint32_t laterContext = firstIsReady ? 4U : 3U;
        std::atomic<std::size_t> commandNumber {~std::size_t {}};
        std::atomic_bool posted {};
        renderer.onBusyRead([&](std::uint32_t contextId, unsigned reads) {
            if (contextId != readyContext || reads != armsAtTheCap - 1 ||
                posted.exchange(true)) {
                return;
            }
            /* X is ready from the next look, and the command that arrives a
             * third of a millisecond later takes three milliseconds. */
            renderer.retireContext(readyContext);
            std::this_thread::sleep_for(std::chrono::microseconds {300});
            renderer.setSubmitDelay(std::chrono::milliseconds {3});
            commandNumber = guest.post(fencedSubmit(5, 9));
            guest.kickControl();
        });
        const auto submit = [firstIsReady](std::uint32_t context, std::uint64_t fence) {
            return firstIsReady ? fencedSubmit(context, fence)
                                : ownTimelineSubmit(context, fence);
        };
        const auto first = guest.post(submit(3, 7));
        const auto second = guest.post(submit(4, 8));
        guest.kickControl();
        awaitCondition([&] { return posted.load(); });

        const auto deadline = Clock::now() + std::chrono::milliseconds {200};
        while (renderer.submitTimes().size() < 3 && Clock::now() < deadline)
            std::this_thread::sleep_for(std::chrono::microseconds {100});
        require(renderer.submitTimes().size() >= 3,
                "the command did not start while the guest read nothing");
        /* X was published by the look before the command ran, though its
         * notification could not be written. */
        require(guest.controlUsed() >= created + 1,
                "the fence that was ready before the command was not on the "
                "used ring when the command began");

        /* Y is ready while the command runs, and is polled once it ends. */
        renderer.retireContext(laterContext);
        const auto publishDeadline = Clock::now() + std::chrono::seconds {2};
        while (guest.controlUsed() < created + 2 && Clock::now() < publishDeadline)
            std::this_thread::sleep_for(std::chrono::microseconds {50});
        const auto publishedAt = Clock::now();
        require(guest.controlUsed() == created + 2,
                "the fence that became ready during the command was never "
                "on the used ring while the guest read nothing: the device "
                "waited for the guest");
        /* A tick polls it about two milliseconds after the command; the
         * bound leaves room for a loaded host and not for a wait on the
         * guest, which is not over until the guest reads. */
        const auto commandEnded = renderer.submitEnds().at(2);
        const auto late = std::chrono::duration_cast<Microseconds>(
            publishedAt - commandEnded);
        require(late.count() < 50'000,
                "the fence that became ready during the command was on the "
                "used ring long after the command ended");

        if (unread == Unread::control) {
            /* The guest reads again, and was owed one notification, however
             * many entries the device published meanwhile. */
            const auto read = GpuGuest::readCalls(
                guest.calls(controlQueue).readEnd.get(),
                filled + notificationSize);
            require(read >= filled + notificationSize,
                    "the guest was not notified once it read its descriptor");
            require(read == filled + notificationSize,
                    "the guest was notified more than once for the entries "
                    "that were published while it did not read");
        } else {
            require(guest.called(500),
                    "the guest was not notified of the control queue while "
                    "the cursor queue's descriptor was full");
        }

        /* Nothing is lost, and nothing is answered twice. */
        renderer.retireFences();
        awaitCondition([&] { return guest.controlUsed() == created + 3; });
        require(completedExactlyOnce(
                    guest,
                    created,
                    {static_cast<std::uint32_t>(2U * first),
                     static_cast<std::uint32_t>(2U * second),
                     static_cast<std::uint32_t>(2U * commandNumber.load())}),
                "a held command did not complete exactly once");
    });
}

void aFullDescriptorHoldsNothingBackFirstReady()
{
    aFenceBecomesReadyDuringALongCommand(Unread::control, true);
}

void aFullDescriptorHoldsNothingBackSecondReady()
{
    aFenceBecomesReadyDuringALongCommand(Unread::control, false);
}

/* The cursor queue's guest does not read either, and the control queue's
 * fences are still published and notified. */
void aFullCursorDescriptorHoldsNoControlFenceBackFirstReady()
{
    aFenceBecomesReadyDuringALongCommand(Unread::cursor, true);
}

void aFullCursorDescriptorHoldsNoControlFenceBackSecondReady()
{
    aFenceBecomesReadyDuringALongCommand(Unread::cursor, false);
}

/* Four commands complete one after the other while the guest reads nothing:
 * all four are on the used ring, and the guest, when it reads, is notified
 * once. */
void manyCompletionsLeaveOneNotificationPending()
{
    const std::array<std::uint32_t, 1> virgl {3};
    withContexts(virgl, {}, [](auto&, auto& guest, auto created) {
        guest.takeCalls();
        const auto filled = guest.fillCalls(controlQueue);
        std::vector<std::uint32_t> heads;
        for (std::size_t completed = 1; completed <= 4; ++completed) {
            const auto number = guest.post(unfencedSubmit(3));
            heads.push_back(static_cast<std::uint32_t>(2U * number));
            guest.kickControl();
            awaitCondition([&] { return guest.controlUsed() == created + completed; });
        }
        require(completedExactlyOnce(guest, created, heads),
                "a command did not complete exactly once");
        const auto read = GpuGuest::readCalls(
            guest.calls(controlQueue).readEnd.get(), filled + notificationSize);
        require(read >= filled + notificationSize,
                "the guest was not notified once it read its descriptor");
        require(read == filled + notificationSize,
                "the guest was notified once for each of the entries that "
                "were published while it did not read");
    });
}

/* Runs `end` with a notification pending for the control queue, whose pipe is
 * full, then lets the guest read the pipe that the device wrote to before.
 * The notification was for the descriptor and the queue as they were: it is
 * written neither to that pipe nor, when `end` replaces it, to the new one.
 * `end` returns the pipe it replaced, if it did. */
template <typename End>
void anEndedNotificationIsNotWritten(End end)
{
    const std::array<std::uint32_t, 1> virgl {3};
    withContexts(virgl, {}, [&](auto&, auto& guest, auto created) {
        guest.takeCalls();
        const auto filled = guest.fillCalls(controlQueue);
        (void)guest.post(unfencedSubmit(3));
        guest.kickControl();
        awaitCondition([&] { return guest.controlUsed() == created + 1; });
        /* The device has handled the kick, and has the notification to
         * write when this is answered. */
        settle(guest.socket());

        const std::optional<Pipe> replaced = end(guest);
        const int before = replaced ? replaced->readEnd.get()
                                    : guest.calls(controlQueue).readEnd.get();
        require(GpuGuest::readCalls(before, 0) == filled,
                "a notification that was pending when the queue ended was "
                "written to the descriptor it was pending for");
        if (replaced) {
            require(GpuGuest::readCalls(
                        guest.calls(controlQueue).readEnd.get(), 0) == 0,
                    "a notification that was pending when the descriptor was "
                    "replaced was written to the new one");
        }
    });
}

/* The front-end gives the queue another interrupt descriptor. */
void aReplacedDescriptorTakesNoPendingNotification()
{
    anEndedNotificationIsNotWritten([](GpuGuest& guest) {
        return std::optional<Pipe> {guest.replaceCalls(controlQueue)};
    });
}

/* The front-end stops the queue (GET_VRING_BASE). */
void aStoppedQueueTakesNoPendingNotification()
{
    anEndedNotificationIsNotWritten([](GpuGuest& guest) {
        guest.stop(controlQueue);
        return std::optional<Pipe> {};
    });
}

/* The front-end gives up the device (RESET_OWNER). */
void aResetDeviceTakesNoPendingNotification()
{
    anEndedNotificationIsNotWritten([](GpuGuest& guest) {
        guest.resetOwner();
        return std::optional<Pipe> {};
    });
}

/* The driver ends: its rings are disabled and retired. */
void aRetiredRingTakesNoPendingNotification()
{
    anEndedNotificationIsNotWritten([](GpuGuest& guest) {
        guest.endDriver();
        return std::optional<Pipe> {};
    });
}

/* The guest closes its end of the interrupt descriptor while a notification
 * waits for it, which takes the connection down the way a failed write always
 * has: the retry is a write to a descriptor nobody reads, which fails, and
 * does not go on. */
void aClosedDescriptorEndsTheConnection()
{
    const std::array<std::uint32_t, 1> virgl {3};
    withContexts(virgl, {}, [](auto&, auto& guest, auto created) {
        guest.takeCalls();
        (void)guest.fillCalls(controlQueue);
        (void)guest.post(unfencedSubmit(3));
        guest.kickControl();
        awaitCondition([&] { return guest.controlUsed() == created + 1; });
        settle(guest.socket());
        guest.closeCalls(controlQueue);
        waitForConnectionClose(guest.socket());
    });
}

/* How much processor time this process has used. */
[[nodiscard]] std::chrono::microseconds processorTime()
{
    rusage usage {};
    require(::getrusage(RUSAGE_SELF, &usage) == 0);
    const auto micros = [](const timeval& value) {
        return std::chrono::seconds {value.tv_sec} +
            std::chrono::microseconds {value.tv_usec};
    };
    return std::chrono::duration_cast<std::chrono::microseconds>(
        micros(usage.ru_utime) + micros(usage.ru_stime));
}

/* A notification the guest does not take waits for the descriptor to take
 * output, and nothing else: with nothing held and nothing to read, the
 * device uses no processor time while the guest reads nothing. */
void anUnwrittenNotificationCostsNoWork()
{
    const std::array<std::uint32_t, 1> virgl {3};
    withContexts(virgl, {}, [](auto&, auto& guest, auto created) {
        guest.takeCalls();
        const auto filled = guest.fillCalls(controlQueue);
        (void)guest.post(unfencedSubmit(3));
        guest.kickControl();
        awaitCondition([&] { return guest.controlUsed() == created + 1; });
        settle(guest.socket());
        const auto before = processorTime();
        std::this_thread::sleep_for(std::chrono::milliseconds {300});
        const auto used = processorTime() - before;
        require(used < std::chrono::milliseconds {60},
                "the device kept working while a notification waited for a "
                "descriptor that took nothing");
        /* The retry is not lost for it. */
        const auto read = GpuGuest::readCalls(
            guest.calls(controlQueue).readEnd.get(), filled + notificationSize);
        require(read == filled + notificationSize,
                "the notification was not written once the guest read");
    });
}


/* How many times the device polled the renderer itself since `since`. */
std::size_t rendererPollsSince(FenceHoldingRenderer& renderer, Clock::time_point since)
{
    std::size_t count = 0;
    for (const auto when : renderer.rendererPolls()) {
        if (when >= since)
            ++count;
    }
    return count;
}

/* A guest whose only held fences are Venus ones, while the renderer owns
 * retired host memory, still has the renderer polled: that poll is what
 * releases the memory, and no Virgl fence is there to drive it. It is polled
 * every ten milliseconds, not at every tick of a fence's poll, which comes
 * every millisecond or sooner: the memory waits for a GPU that finishes in
 * its own time.
 * Mutants: the fence poll looks at the renderer only for a Virgl context
 * (no poll at all), or at every tick (thirty times too many). */
void aVenusOnlyFenceStillPollsTheRendererForItsMemory()
{
    const std::array<std::uint32_t, 1> venus {5};
    withContexts({}, venus, [](auto& renderer, auto& guest, auto created) {
        renderer.setRendererWork(true, false);
        const auto began = Clock::now();
        (void)guest.post(fencedSubmit(5, 9));
        guest.kickControl();
        awaitCondition([&] { return renderer.fencesCreated() == 1; });
        std::this_thread::sleep_for(std::chrono::milliseconds {300});
        const auto polls = rendererPollsSince(renderer, began);
        require(polls >= 5,
                "the renderer was not polled for its memory while only a Venus fence was held");
        require(polls <= 36,
                "the renderer was polled at the pace of the fence's ticks, not every ten milliseconds");
        renderer.setRendererWork(false, false);
        renderer.retireFences();
        awaitCondition([&] { return guest.controlUsed() == created + 1; });
    });
}

/* Retired host memory with no fence held and no query waiting is looked at
 * every ten milliseconds, and the look stops when the memory is free.
 * Mutants: the renderer is polled at the first interval of a fence's poll
 * (a hundred microseconds), or the poll goes on when nothing is left. */
void retiredMemoryIsPolledEveryTenMilliseconds()
{
    const std::array<std::uint32_t, 1> virgl {3};
    withContexts(virgl, {}, [](auto& renderer, auto& guest, auto created) {
        renderer.setRendererWork(true, false);
        const auto began = Clock::now();
        (void)guest.post(unfencedSubmit(3));
        guest.kickControl();
        awaitCondition([&] { return guest.controlUsed() == created + 1; });
        std::this_thread::sleep_for(std::chrono::milliseconds {300});
        const auto polls = rendererPollsSince(renderer, began);
        require(polls >= 5, "retired memory was not looked at");
        require(polls <= 40, "retired memory was looked at much oftener than every ten milliseconds");
        renderer.setRendererWork(false, false);
        std::this_thread::sleep_for(std::chrono::milliseconds {50});
        const auto settled = renderer.rendererPolls().size();
        std::this_thread::sleep_for(std::chrono::milliseconds {300});
        require(renderer.rendererPolls().size() == settled,
                "the renderer was polled with nothing left to free");
    });
}

/* A query that a guest thread spins on is looked at within the first
 * interval, as before: it does not wait ten milliseconds.
 * Mutant: a waiting query is polled at the memory's pace. */
void aWaitingQueryIsPolledAtTheFencePace()
{
    const std::array<std::uint32_t, 1> virgl {3};
    withContexts(virgl, {}, [](auto& renderer, auto& guest, auto created) {
        renderer.setRendererWork(true, true);
        const auto began = Clock::now();
        (void)guest.post(unfencedSubmit(3));
        guest.kickControl();
        awaitCondition([&] { return guest.controlUsed() == created + 1; });
        std::this_thread::sleep_for(std::chrono::milliseconds {300});
        require(rendererPollsSince(renderer, began) >= 60,
                "a waiting query was polled at the pace of retired memory");
        renderer.setRendererWork(false, false);
    });
}

/* The device always offers the Virgl fence timelines, the bit the kernel's
 * header names, so a driver that has them negotiates them. */
void theDeviceOffersTheVirglFenceTimelines()
{
    FenceHoldingRenderer renderer;
    auto server = makeGpuVhostUserServerOnDependencies(
        std::make_shared<PlainDisplay>(), renderer);
    withServerConnection(*server, [](int socket) {
        require((getFeatures(socket) &
                    protocol::virtioGpuFeatureUmlVirglContextFence) != 0,
                "the device did not offer the Virgl fence timelines");
    });
}

} // namespace
} // namespace uml::gpu::testing

int main(int argc, char** argv)
{
    using namespace uml::gpu::testing;
    struct Case {
        std::string name;
        std::function<void()> run;
    };
    const std::vector<Case> cases {
        {"first-poll-after-the-fence-is-held", thePollStartsOnceTheFenceIsHeld},
        {"backoff-while-busy", theIntervalBacksOffWhileTheFenceStaysBusy},
        {"one-virgl-poll-per-tick", aVirglPollServesEveryVirglContext},
        {"idle-submit-arms-nothing", anIdleSubmitArmsNothing},
        {"retired-virgl-fence-brings-idle-trim", aRetiredVirglFenceBringsTheIdleTrim},
        {"retired-venus-fence-brings-idle-trim", aRetiredVenusFenceBringsTheIdleTrim},
        {"unfenced-submit-starts-over", anUnfencedSubmitStartsThePollOver},
        {"held-fence-starts-over", aFenceHeldWhileAnotherWaitsStartsThePollOver},
        {"ready-fence-before-long-command", aReadyFenceIsPublishedBeforeALongCommand},
        {"full-call-socket-first-ready", aFullDescriptorHoldsNothingBackFirstReady},
        {"full-call-socket-second-ready", aFullDescriptorHoldsNothingBackSecondReady},
        {"full-cursor-socket-first-ready", aFullCursorDescriptorHoldsNoControlFenceBackFirstReady},
        {"full-cursor-socket-second-ready", aFullCursorDescriptorHoldsNoControlFenceBackSecondReady},
        {"one-notification-for-many-entries", manyCompletionsLeaveOneNotificationPending},
        {"replaced-descriptor-drops-notification", aReplacedDescriptorTakesNoPendingNotification},
        {"stopped-queue-drops-notification", aStoppedQueueTakesNoPendingNotification},
        {"reset-device-drops-notification", aResetDeviceTakesNoPendingNotification},
        {"retired-ring-drops-notification", aRetiredRingTakesNoPendingNotification},
        {"closed-descriptor-ends-connection", aClosedDescriptorEndsTheConnection},
        {"unwritten-notification-costs-no-work", anUnwrittenNotificationCostsNoWork},
        {"venus-only-fence-polls-renderer-memory", aVenusOnlyFenceStillPollsTheRendererForItsMemory},
        {"retired-memory-polled-every-ten-ms", retiredMemoryIsPolledEveryTenMilliseconds},
        {"waiting-query-polled-at-fence-pace", aWaitingQueryIsPolledAtTheFencePace},
        {"offers-the-virgl-fence-timelines", theDeviceOffersTheVirglFenceTimelines},
    };
    try {
        for (const auto& test : cases) {
            if (argc > 1 && std::string {argv[1]} != test.name)
                continue;
            test.run();
        }
    } catch (const std::exception& error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
    std::puts("gpu fence poll ok");
    return 0;
}
