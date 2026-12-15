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
