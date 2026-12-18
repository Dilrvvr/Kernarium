// SPDX-License-Identifier: GPL-2.0-or-later
// Which fences order the commands of a guest. The production Virtio-GPU
// device behind the production transport, on a renderer whose fences the
// test retires one context at a time.
//
// A Virgl fence that carries the ring-index flag is on its context's own
// timeline: the wire completes it in order only with the fences of that
// ring, so one context's slow submission does not hold up another's answer
// or the commands that follow it. A fence without the flag is on the
// device's timeline, which the wire answers in order across every context,
// and a Venus fence still orders the queue.
#include "deferred_fences.hpp"
#include "fence_holding_gpu.hpp"

#include <array>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace uml::gpu::testing {
namespace {

/* A command the device answers at once that carries a fence on the device's
 * timeline: the wire completes it in order with the fences before it. */
[[nodiscard]] std::vector<std::uint8_t> fencedDisplayInfo(std::uint64_t fenceId)
{
    protocol::GpuControlHeader header {};
    header.type = static_cast<std::uint32_t>(GpuCommand::getDisplayInfo);
    header.flags = protocol::gpuFlagFence;
    header.fenceId = fenceId;
    const auto bytes = bytesOf(header);
    return {bytes.begin(), bytes.end()};
}

constexpr std::size_t displayInfoResponseBytes = sizeof(protocol::GpuControlHeader) +
    sizeof(protocol::GpuDisplayMode) * protocol::maxGpuScanouts;

/* Runs `body` on a connection to the device with a renderer that holds every
 * fence, once the guest has created the Virgl contexts `virglContexts` and
 * the Venus contexts `venusContexts`. */
void withContexts(
    std::span<const std::uint32_t> virglContexts,
    std::span<const std::uint32_t> venusContexts,
    const std::function<void(FenceHoldingRenderer&, GpuGuest&, std::uint16_t)>&
        body)
{
    FenceHoldingRenderer renderer;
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

/* The device has looked at what it holds a number of times without the
 * answer to anything that is still held appearing. */
void letTheDeviceLookAtTheFences(FenceHoldingRenderer& renderer)
{
    const auto before = renderer.polls().size();
    awaitCondition([&] { return renderer.polls().size() >= before + 6; });
}

/* A fence on its context's own timeline is held while the guest sends a
 * command of another context that a held fence on the device's timeline
 * would keep waiting: the command is answered at once, ahead of the fence.
 * Mutant: the server gates the queue on every held fence, as it did before
 * the timelines. */
void anOwnTimelineFenceDoesNotHoldBackACommand()
{
    const std::array<std::uint32_t, 2> virgl {3, 4};
    withContexts(virgl, {}, [](auto& renderer, auto& guest, auto created) {
        const auto fenced = guest.post(ownTimelineSubmit(3, 7));
        guest.kickControl();
        awaitCondition([&] { return renderer.fencesCreated() == 1; });
        const auto destroyed = guest.post(contextDestroy(4));
        guest.kickControl();
        awaitCondition([&] { return guest.controlUsed() == created + 1; });
        require(guest.controlUsedHead(created) == 2U * destroyed,
                "the command did not pass the fence on the context's own "
                "timeline");
        renderer.retireFences();
        awaitCondition([&] { return guest.controlUsed() == created + 2; });
        require(guest.controlUsedHead(created + 1U) == 2U * fenced,
                "the fence was not answered once retired");
    });
}

/* The same command waits behind a fence on the device's timeline, as it
 * always did: the guest ordered it after everything it had sent.
 * Mutant: the server stops gating the queue on a fence without the flag. */
void aDeviceTimelineFenceHoldsBackACommand()
{
    const std::array<std::uint32_t, 2> virgl {3, 4};
    withContexts(virgl, {}, [](auto& renderer, auto& guest, auto created) {
        const auto fenced = guest.post(fencedSubmit(3, 7));
        guest.kickControl();
        awaitCondition([&] { return renderer.fencesCreated() == 1; });
        const auto destroyed = guest.post(contextDestroy(4));
        guest.kickControl();
        letTheDeviceLookAtTheFences(renderer);
        require(guest.controlUsed() == created,
                "a command passed the fence on the device's timeline");
        renderer.retireFences();
        awaitCondition([&] { return guest.controlUsed() == created + 2; });
        require(guest.controlUsedHead(created) == 2U * fenced &&
                    guest.controlUsedHead(created + 1U) == 2U * destroyed,
                "the command was not answered after the fence");
    });
}

/* A Venus fence is flagged for its ring, but the guest's commands that
 * follow it are ordered after it on the queue all the same.
 * Mutant: queueIndependent() does not look at the context's capset. */
void aVenusFenceHoldsBackACommand()
{
    const std::array<std::uint32_t, 1> virgl {4};
    const std::array<std::uint32_t, 1> venus {5};
    withContexts(virgl, venus, [](auto& renderer, auto& guest, auto created) {
        const auto fenced = guest.post(ownTimelineSubmit(5, 7));
        guest.kickControl();
        awaitCondition([&] { return renderer.fencesCreated() == 1; });
        const auto destroyed = guest.post(contextDestroy(4));
        guest.kickControl();
        letTheDeviceLookAtTheFences(renderer);
        require(guest.controlUsed() == created,
                "a command passed a Venus fence");
        renderer.retireFences();
        awaitCondition([&] { return guest.controlUsed() == created + 2; });
        require(guest.controlUsedHead(created) == 2U * fenced &&
                    guest.controlUsedHead(created + 1U) == 2U * destroyed,
                "the command was not answered after the Venus fence");
    });
}

/* Fences on the device's timeline are answered in the order the guest sent
 * them, whichever context's renderer fence retires first: the wire takes an
 * answer as the guest's proof that every earlier one is done.
 * Mutant: DeferredFences::retire() reads each fence on its own. */
void deviceTimelineFencesRetireInOrder()
{
    const std::array<std::uint32_t, 2> virgl {3, 4};
    withContexts(virgl, {}, [](auto& renderer, auto& guest, auto created) {
        const auto first = guest.post(fencedSubmit(3, 7));
        const auto second = guest.post(fencedSubmit(4, 8));
        guest.kickControl();
        awaitCondition([&] { return renderer.fencesCreated() == 2; });
        renderer.retireContext(4);
        letTheDeviceLookAtTheFences(renderer);
        require(guest.controlUsed() == created,
                "a fence on the device's timeline was answered ahead of an "
                "earlier one");
        renderer.retireContext(3);
        awaitCondition([&] { return guest.controlUsed() == created + 2; });
        require(guest.controlUsedHead(created) == 2U * first &&
                    guest.controlUsedHead(created + 1U) == 2U * second,
                "the fences were not answered in the order they were sent");
    });
}

/* A fence on the device's timeline waits behind an earlier one for as long as
 * that one is held, and the window that bounds a stuck fence does not run out
 * for it meanwhile: when the earlier one leaves, it has the two windows of a
 * fence the renderer has not retired, from then.
 * Mutant: the hold leaves the held fence's deadline where it was. */
void aHeldFenceDoesNotAgeBehindTheOneBeforeIt()
{
    using std::chrono::milliseconds;
    DeferredFences fences;
    auto now = DeferredFences::Clock::now();
    protocol::GpuControlHeader header {};
    header.type = static_cast<std::uint32_t>(GpuCommand::submit3d);
    const DeferredFence first {.contextId = 3, .ringIndex = 0, .cookie = 1};
    const DeferredFence second {.contextId = 4, .ringIndex = 0, .cookie = 1};
    fences.defer(1, header, {}, first, now);
    fences.defer(2, header, {}, second, now);
    require(fences.gatesQueue() && fences.holdsDeviceTimeline());

    std::vector<std::uint32_t> asked;
    const auto busy = [&](const DeferredFence& fence) {
        asked.push_back(fence.contextId);
        return EBUSY;
    };
    fences.retire(now, busy);
    require(asked == std::vector<std::uint32_t> {3},
            "the fence behind a busy one was read");

    /* The first fence spends its first window, and releases the queue's
     * order. The second has been behind it all along. */
    const auto windowEnd = now + DeferredFences::maximumFenceWait;
    now = windowEnd;
    fences.retire(now, busy);
    require(fences.orderingRelaxed());

    /* The first fence's second window ends a moment after the poll that
     * found the second fence still held behind it. */
    const auto lastHeld = windowEnd + DeferredFences::maximumFenceWait - milliseconds {1};
    now = lastHeld;
    fences.retire(now, busy);
    require(!fences.empty());
    now = windowEnd + DeferredFences::maximumFenceWait;
    asked.clear();
    fences.retire(now, busy);
    require((asked == std::vector<std::uint32_t> {3, 4}),
            "the fence behind the escaped one was not read once it left");
    DeferredFences::Completion completion;
    require(fences.takeCompletion(completion) && completion.requestId == 1,
            "the stuck fence did not leave after its two windows");
    require(!fences.takeCompletion(completion),
            "the fence that had waited behind it left with it");

    /* A window after the first fence left, the second has spent its first
     * window waiting for the renderer and releases the queue's order; it
     * leaves a window after that. */
    now += DeferredFences::maximumFenceWait + milliseconds {1};
    fences.retire(now, busy);
    require(!fences.takeCompletion(completion),
            "the fence left after one window: it aged while it was held");
    now += DeferredFences::maximumFenceWait;
    fences.retire(now, busy);
    require(fences.takeCompletion(completion) && completion.requestId == 2);
    require(fences.empty() && !fences.gatesQueue());
}

/* A fence on its context's own timeline is read whatever the device's
 * timeline holds, and the other way round.
 * Mutant: retire() holds every fence behind an earlier busy one. */
void aFenceOnItsOwnTimelineIsNotHeldBehindTheDeviceTimeline()
{
    DeferredFences fences;
    const auto now = DeferredFences::Clock::now();
    protocol::GpuControlHeader header {};
    header.type = static_cast<std::uint32_t>(GpuCommand::submit3d);
    const DeferredFence device {.contextId = 3, .ringIndex = 0, .cookie = 1};
    const DeferredFence own {
        .contextId = 4, .ringIndex = 1, .cookie = 1, .ownTimeline = true};
    const DeferredFence laterDevice {
        .contextId = 5, .ringIndex = 0, .cookie = 1};
    fences.defer(1, header, {}, device, now);
    fences.defer(2, header, {}, own, now);
    fences.defer(3, header, {}, laterDevice, now);
    require(fences.gatesQueue() && fences.holdsDeviceTimeline());

    const auto status = [](const DeferredFence& fence) {
        return fence.contextId == 3 ? EBUSY : 0;
    };
    fences.retire(now, status);
    DeferredFences::Completion completion;
    require(fences.takeCompletion(completion) && completion.requestId == 2,
            "the fence on its own timeline waited for the device's");
    require(!fences.takeCompletion(completion),
            "a fence on the device's timeline passed an earlier one");

    /* Only fences on their own timelines left: nothing gates the queue and
     * the wire has no device-timeline answer to order. */
    const auto freed = [](const DeferredFence&) { return 0; };
    fences.retire(now, freed);
    require(fences.empty());
    require(!fences.gatesQueue() && !fences.holdsDeviceTimeline());
    require(fences.takeCompletion(completion) && completion.requestId == 1);
    require(fences.takeCompletion(completion) && completion.requestId == 3);

    fences.defer(4, header, {}, own, now);
    require(!fences.gatesQueue() && !fences.holdsDeviceTimeline());
    const DeferredFence venus {
        .contextId = 6, .ringIndex = 1, .cookie = 1, .ownTimeline = true, .venus = true};
    fences.defer(5, header, {}, venus, now);
    require(fences.gatesQueue() && !fences.holdsDeviceTimeline());
    fences.clear();
    require(!fences.gatesQueue() && !fences.holdsDeviceTimeline());
}

/* An answer that comes at once with a fence of the device's timeline reaches
 * the guest after the held fences of that timeline, not ahead of them: the
 * guest takes the answer as the proof that they are done. A held fence on a
 * context's own timeline is no earlier fence of this timeline.
 * Mutant: the server answers a flagless fenced command at once whatever it
 * holds. */
void aFencedAnswerWaitsBehindDeviceTimelineFences()
{
    const std::array<std::uint32_t, 2> virgl {3, 4};
    withContexts(virgl, {}, [](auto& renderer, auto& guest, auto created) {
        const auto held = guest.post(ownTimelineSubmit(3, 7));
        guest.kickControl();
        awaitCondition([&] { return renderer.fencesCreated() == 1; });
        const auto passed = guest.post(fencedDisplayInfo(8), displayInfoResponseBytes);
        guest.kickControl();
        awaitCondition([&] { return guest.controlUsed() == created + 1; });
        require(guest.controlUsedHead(created) == 2U * passed,
                "an answer waited for a fence on a context's own timeline");
        renderer.retireFences();
        awaitCondition([&] { return guest.controlUsed() == created + 2; });
        require(guest.controlUsedHead(created + 1U) == 2U * held);
    });
    withContexts(virgl, {}, [](auto& renderer, auto& guest, auto created) {
        const auto held = guest.post(fencedSubmit(3, 7));
        guest.kickControl();
        awaitCondition([&] { return renderer.fencesCreated() == 1; });
        const auto answered = guest.post(fencedDisplayInfo(8), displayInfoResponseBytes);
        guest.kickControl();
        letTheDeviceLookAtTheFences(renderer);
        require(guest.controlUsed() == created,
                "an answer with a fence reached the guest ahead of an "
                "earlier fence on the device's timeline");
        renderer.retireFences();
        awaitCondition([&] { return guest.controlUsed() == created + 2; });
        require(guest.controlUsedHead(created) == 2U * held &&
                    guest.controlUsedHead(created + 1U) == 2U * answered,
                "the answer did not come after the fence");
    });
}

/* Fences on the contexts' own timelines retire each as its context's
 * renderer fence does, whichever context sent first.
 * Mutant: retire() reads the fences of every timeline in the order held. */
void ownTimelineFencesRetireOnTheirOwn()
{
    const std::array<std::uint32_t, 2> virgl {3, 4};
    withContexts(virgl, {}, [](auto& renderer, auto& guest, auto created) {
        const auto first = guest.post(ownTimelineSubmit(3, 7));
        const auto second = guest.post(ownTimelineSubmit(4, 8));
        guest.kickControl();
        awaitCondition([&] { return renderer.fencesCreated() == 2; });
        renderer.retireContext(4);
        awaitCondition([&] { return guest.controlUsed() == created + 1; });
        require(guest.controlUsedHead(created) == 2U * second,
                "the fence of the context that was ready waited for the "
                "other's");
        renderer.retireContext(3);
        awaitCondition([&] { return guest.controlUsed() == created + 2; });
        require(guest.controlUsedHead(created + 1U) == 2U * first);
    });
}

/* A submission whose command size runs past what was sent: the device refuses
 * it before it takes a fence, and answers it, fence flag and all, at once. */
[[nodiscard]] std::vector<std::uint8_t> refusedOwnTimelineSubmit(
    std::uint32_t contextId,
    std::uint64_t fenceId)
{
    auto bytes = ownTimelineSubmit(contextId, fenceId);
    protocol::GpuSubmit3d submit {};
    std::memcpy(&submit, bytes.data(), sizeof(submit));
    submit.size = 4096;
    std::memcpy(bytes.data(), &submit, sizeof(submit));
    return bytes;
}

/* A fenced command that fails has no renderer fence to hold, and its answer
 * would complete the older fences of its timeline for the guest. It is held
 * behind them and delivered after them. A command of another timeline is not
 * held: the ring of another context, or the device's timeline against a held
 * fence on a ring of its own.
 * Mutant: the server answers a fenced command that failed at once whatever
 * it holds, or holds it behind every fence. */
void aFailedFencedCommandAnswersBehindTheOlderFencesOfItsTimeline()
{
    const std::array<std::uint32_t, 2> virgl {3, 4};
    /* The device's timeline: a submission for a context that is not there. */
    withContexts(virgl, {}, [](auto& renderer, auto& guest, auto created) {
        const auto held = guest.post(fencedSubmit(3, 7));
        guest.kickControl();
        awaitCondition([&] { return renderer.fencesCreated() == 1; });
        const auto refused = guest.post(fencedSubmit(9, 8));
        guest.kickControl();
        letTheDeviceLookAtTheFences(renderer);
        require(guest.controlUsed() == created,
                "the answer to a failed fenced command reached the guest "
                "ahead of an older fence on the device's timeline");
        renderer.retireFences();
        awaitCondition([&] { return guest.controlUsed() == created + 2; });
        require(guest.controlUsedHead(created) == 2U * held &&
                    guest.controlUsedHead(created + 1U) == 2U * refused,
                "the failed command was not answered after the older fence");
    });
    /* The context's own ring. */
    withContexts(virgl, {}, [](auto& renderer, auto& guest, auto created) {
        const auto held = guest.post(ownTimelineSubmit(3, 7));
        guest.kickControl();
        awaitCondition([&] { return renderer.fencesCreated() == 1; });
        const auto refused = guest.post(refusedOwnTimelineSubmit(3, 8));
        guest.kickControl();
        letTheDeviceLookAtTheFences(renderer);
        require(guest.controlUsed() == created,
                "the answer to a failed fenced command reached the guest "
                "ahead of an older fence on its ring");
        renderer.retireFences();
        awaitCondition([&] { return guest.controlUsed() == created + 2; });
        require(guest.controlUsedHead(created) == 2U * held &&
                    guest.controlUsedHead(created + 1U) == 2U * refused,
                "the failed command was not answered after the older fence");
    });
    /* Another ring: nothing on it is older. */
    withContexts(virgl, {}, [](auto& renderer, auto& guest, auto created) {
        const auto held = guest.post(ownTimelineSubmit(3, 7));
        guest.kickControl();
        awaitCondition([&] { return renderer.fencesCreated() == 1; });
        const auto refused = guest.post(refusedOwnTimelineSubmit(4, 8));
        guest.kickControl();
        awaitCondition([&] { return guest.controlUsed() == created + 1; });
        require(guest.controlUsedHead(created) == 2U * refused,
                "a failed command waited for a fence of another ring");
        renderer.retireFences();
        awaitCondition([&] { return guest.controlUsed() == created + 2; });
        require(guest.controlUsedHead(created + 1U) == 2U * held);
    });
}

/* The held answer of a failed command waits for the fences before it on its
 * timeline and for nothing else: it does not ask the renderer, leaves with
 * the last of them, whether they retire or are given up on, and leaves with its
 * context.
 * Mutant: retire() lets an answered entry go at once, or asks the renderer
 * about it. */
void anAnsweredCommandLeavesWithTheFencesBeforeIt()
{
    DeferredFences fences;
    auto now = DeferredFences::Clock::now();
    protocol::GpuControlHeader header {};
    header.type = static_cast<std::uint32_t>(GpuCommand::submit3d);
    const DeferredFence device {.contextId = 3, .ringIndex = 0, .cookie = 1};
    const DeferredFence deviceAnswer {.contextId = 9, .ringIndex = 0};
    const DeferredFence ring {
        .contextId = 4, .ringIndex = 1, .cookie = 1, .ownTimeline = true};
    const DeferredFence ringAnswer {
        .contextId = 4, .ringIndex = 1, .ownTimeline = true};
    const DeferredFence otherRing {
        .contextId = 4, .ringIndex = 2, .ownTimeline = true};

    require(!fences.holdsFenceOn(deviceAnswer) && !fences.holdsFenceOn(ringAnswer));
    fences.defer(1, header, {}, device, now);
    fences.defer(2, header, {}, ring, now);
    require(fences.holdsFenceOn(deviceAnswer) && fences.holdsFenceOn(ringAnswer));
    require(!fences.holdsFenceOn(otherRing),
            "a ring with no fence of its own was taken for held");
    fences.deferAnswered(3, header, {}, deviceAnswer, now);
    fences.deferAnswered(4, header, {}, ringAnswer, now);

    std::vector<std::uint64_t> asked;
    bool ringBusy = true;
    bool deviceBusy = true;
    const auto status = [&](const DeferredFence& fence) {
        asked.push_back(fence.cookie);
        require(fence.cookie != 0, "the renderer was asked about an answered command");
        return (fence.contextId == 3 ? deviceBusy : ringBusy) ? EBUSY : 0;
    };
    DeferredFences::Completion completion;
    fences.retire(now, status);
    require(!fences.takeCompletion(completion),
            "an answer was delivered while a fence before it was held");

    ringBusy = false;
    fences.retire(now, status);
    require(fences.takeCompletion(completion) && completion.requestId == 2 &&
                fences.takeCompletion(completion) && completion.requestId == 4,
            "the ring's answer did not leave with the ring's fence");
    require(!fences.takeCompletion(completion),
            "the device timeline's answer left ahead of its fence");

    deviceBusy = false;
    fences.retire(now, status);
    require(fences.takeCompletion(completion) && completion.requestId == 1 &&
                fences.takeCompletion(completion) && completion.requestId == 3,
            "the device timeline's answer did not follow its fence");
    require(fences.empty() && !fences.gatesQueue() && !fences.holdsDeviceTimeline());

    /* A fence that is given up on lets its answer go with it. */
    const auto busy = [](const DeferredFence&) { return EBUSY; };
    fences.defer(5, header, {}, device, now);
    fences.deferAnswered(6, header, {}, deviceAnswer, now);
    now += DeferredFences::maximumFenceWait;
    fences.retire(now, busy);
    require(!fences.takeCompletion(completion));
    now += DeferredFences::maximumFenceWait;
    fences.retire(now, busy);
    require(fences.takeCompletion(completion) && completion.requestId == 5 &&
                fences.takeCompletion(completion) && completion.requestId == 6,
            "the answer did not leave with the fence that was given up on");

    /* The context's end takes both. */
    fences.defer(7, header, {}, ring, now);
    fences.deferAnswered(8, header, {}, ringAnswer, now);
    fences.forgetContext(4);
    require(fences.takeCompletion(completion) && completion.requestId == 7 &&
                fences.takeCompletion(completion) && completion.requestId == 8);
    require(fences.empty() && !fences.holdsFenceOn(ringAnswer));
}

/* A fence that released the queue's order did so for as long as it is held:
 * once it has left, fences that never spent a window of their own order the
 * queue again.
 * Mutant: the relaxation lasts until the last held command has completed. */
void theQueueIsOrderedAgainOnceTheOverdueFenceHasLeft()
{
    using std::chrono::milliseconds;
    DeferredFences fences;
    auto now = DeferredFences::Clock::now();
    protocol::GpuControlHeader header {};
    header.type = static_cast<std::uint32_t>(GpuCommand::submit3d);
    const DeferredFence stuck {
        .contextId = 3, .ringIndex = 1, .cookie = 1, .ownTimeline = true};
    const DeferredFence later {
        .contextId = 4, .ringIndex = 1, .cookie = 1, .ownTimeline = true};
    const auto busy = [](const DeferredFence&) { return EBUSY; };
    fences.defer(1, header, {}, stuck, now);
    now += DeferredFences::maximumFenceWait;
    fences.retire(now, busy);
    require(fences.orderingRelaxed());

    /* A fence that comes later, which has its own windows ahead of it. */
    const auto half =
        std::chrono::duration_cast<milliseconds>(DeferredFences::maximumFenceWait) / 2;
    now += half;
    fences.defer(2, header, {}, later, now);
    fences.retire(now, busy);
    require(fences.orderingRelaxed(), "the overdue fence's release ended while it was held");

    now += half + milliseconds {1};
    fences.retire(now, busy);
    DeferredFences::Completion completion;
    require(fences.takeCompletion(completion) && completion.requestId == 1,
            "the overdue fence did not leave after its second window");
    require(!fences.empty());
    require(!fences.orderingRelaxed(),
            "the queue stayed unordered for a fence that spent no window");
}

/* The fence poll looks at each context that holds a command waiting for the
 * renderer, once. A command that was answered already waits for no renderer,
 * and may belong to the device's own context 0, which has no fences to poll:
 * it is not visited, nor does it hide the context's real fence.
 * Mutant: the poll visits the answered entries too. */
void thePollVisitsOnlyTheContextsThatWaitForTheRenderer()
{
    protocol::GpuControlHeader header {};
    header.type = static_cast<std::uint32_t>(GpuCommand::submit3d);
    const auto now = DeferredFences::Clock::now();
    const auto visited = [](const DeferredFences& fences) {
        std::vector<std::uint32_t> contexts;
        fences.forEachContext([&](std::uint32_t id) { contexts.push_back(id); });
        return contexts;
    };

    DeferredFences fences;
    require(visited(fences).empty());
    fences.deferAnswered(1, header, {}, {.contextId = 0, .ringIndex = 0}, now);
    require(visited(fences).empty(),
            "the device's own context was polled for an answered command");

    fences.deferAnswered(2, header, {}, {.contextId = 5, .ringIndex = 0}, now);
    require(visited(fences).empty(), "an answered command was polled for");

    fences.defer(3, header, {}, {.contextId = 5, .ringIndex = 0, .cookie = 1}, now);
    fences.defer(4, header, {}, {.contextId = 5, .ringIndex = 0, .cookie = 2}, now);
    fences.deferAnswered(5, header, {}, {.contextId = 0, .ringIndex = 0}, now);
    fences.defer(6, header, {}, {.contextId = 7, .ringIndex = 0, .cookie = 3}, now);
    const auto contexts = visited(fences);
    require(contexts == std::vector<std::uint32_t> {5, 7},
            "the contexts that wait for the renderer were not each visited once, alone");
}

/* A context that is destroyed while a fence of another context is held ahead
 * of its fences on the device's timeline: the wire answers that timeline in
 * order, so the answers of the destroyed context's fences leave after the
 * older fence, and not with the destruction. A fence on a ring of its own has
 * nothing before it on the device's timeline and leaves at once.
 * Mutant: forgetContext completes every fence of the context at once. */
void aDestroyedContextsAnswersStayBehindTheOlderFences()
{
    DeferredFences fences;
    auto now = DeferredFences::Clock::now();
    protocol::GpuControlHeader header {};
    header.type = static_cast<std::uint32_t>(GpuCommand::submit3d);
    const DeferredFence older {.contextId = 3, .ringIndex = 0, .cookie = 1};
    const DeferredFence first {.contextId = 4, .ringIndex = 0, .cookie = 2};
    const DeferredFence ring {
        .contextId = 4, .ringIndex = 1, .cookie = 3, .ownTimeline = true};
    const DeferredFence second {.contextId = 4, .ringIndex = 0, .cookie = 4};
    fences.defer(1, header, {}, older, now);
    fences.defer(2, header, {}, first, now);
    fences.defer(3, header, {}, ring, now);
    fences.defer(4, header, {}, second, now);

    fences.forgetContext(4);
    DeferredFences::Completion completion;
    require(fences.takeCompletion(completion) && completion.requestId == 3,
            "the fence on a ring of its own did not leave with its context");
    require(!fences.takeCompletion(completion),
            "an answer of the destroyed context left ahead of the older fence");

    std::vector<std::uint64_t> asked;
    bool olderBusy = true;
    const auto status = [&](const DeferredFence& fence) {
        asked.push_back(fence.cookie);
        require(fence.cookie == 1, "the renderer was asked about a destroyed context's fence");
        return olderBusy ? EBUSY : 0;
    };
    fences.retire(now, status);
    require(!fences.takeCompletion(completion),
            "an answer of the destroyed context left while the older fence was held");
    olderBusy = false;
    fences.retire(now, status);
    require(fences.takeCompletion(completion) && completion.requestId == 1 &&
                fences.takeCompletion(completion) && completion.requestId == 2 &&
                fences.takeCompletion(completion) && completion.requestId == 4,
            "the answers did not leave behind the older fence, in order");
    require(fences.empty() && !fences.gatesQueue() && !fences.holdsDeviceTimeline());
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
        {"own-timeline-fence-does-not-hold-back", anOwnTimelineFenceDoesNotHoldBackACommand},
        {"device-timeline-fence-holds-back", aDeviceTimelineFenceHoldsBackACommand},
        {"venus-fence-holds-back", aVenusFenceHoldsBackACommand},
        {"device-timeline-in-order", deviceTimelineFencesRetireInOrder},
        {"held-fence-does-not-age", aHeldFenceDoesNotAgeBehindTheOneBeforeIt},
        {"own-timeline-not-held-behind-device", aFenceOnItsOwnTimelineIsNotHeldBehindTheDeviceTimeline},
        {"fenced-answer-waits-behind-device-timeline", aFencedAnswerWaitsBehindDeviceTimelineFences},
        {"own-timeline-fences-retire-on-their-own", ownTimelineFencesRetireOnTheirOwn},
        {"failed-fenced-answer-waits", aFailedFencedCommandAnswersBehindTheOlderFencesOfItsTimeline},
        {"answered-leaves-with-fences-before", anAnsweredCommandLeavesWithTheFencesBeforeIt},
        {"queue-ordered-again", theQueueIsOrderedAgainOnceTheOverdueFenceHasLeft},
        {"poll-visits-waiting-contexts", thePollVisitsOnlyTheContextsThatWaitForTheRenderer},
        {"destroyed-context-answers-stay-behind", aDestroyedContextsAnswersStayBehindTheOlderFences},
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
    std::puts("gpu fence timeline ok");
    return 0;
}
