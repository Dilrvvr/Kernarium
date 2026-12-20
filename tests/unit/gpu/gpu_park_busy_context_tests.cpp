// SPDX-License-Identifier: GPL-2.0-or-later
// A Virgl context that has several commands in flight on the host is kept
// from handing it more: what the guest sends for it waits in the server, in
// order, until its fences retire, and the requests of every other context are
// read meanwhile. The production Virtio-GPU device behind the production
// transport, on a renderer whose fences the test retires one context at a
// time, with the limit the test names.
#include "held_gate_support.hpp"
#include "platform/graphics_wait_figures.hpp"
#include "virtio_gpu_device.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <sys/mman.h>

namespace uml::gpu::testing {
namespace {

/* How many fences a context holds before its next command waits. */
constexpr std::size_t holdsBeforeParking = 1;

/* A display that counts how often the device blanks it. */
class ClearCountingDisplay final : public Display {
public:
    [[nodiscard]] std::uint32_t width() const noexcept override { return 64; }
    [[nodiscard]] std::uint32_t height() const noexcept override { return 64; }
    void clear() noexcept override { clears_.fetch_add(1, std::memory_order_relaxed); }
    void update(
        std::span<const std::uint8_t>,
        std::uint32_t,
        std::uint32_t,
        std::size_t,
        protocol::GpuFormat,
        std::uint32_t,
        std::uint32_t,
        std::uint32_t,
        std::uint32_t,
        std::uint32_t,
        std::uint32_t,
        const FrameDescription&) override
    {
    }
    void fillSelfTestPattern() override {}
    [[nodiscard]] std::size_t clears() const noexcept
    {
        return clears_.load(std::memory_order_relaxed);
    }

private:
    std::atomic<std::size_t> clears_ {};
};

/* Runs `body` on a connection to the device with the parking `parking` and
 * the fence window `window`, once the guest has created the Virgl contexts
 * `contexts`. */
void withParkingOptions(
    BusyContextParking parking,
    DeferredFences::Clock::duration window,
    std::span<const std::uint32_t> contexts,
    const std::function<void(FenceHoldingRenderer&, GpuGuest&, std::uint16_t)>& body,
    const std::function<void(GpuGuest&, std::uint16_t&)>& setup = {},
    std::shared_ptr<Display> display = std::make_shared<PlainDisplay>(),
    std::optional<GpuGuest::ExtraMemory> extraMemory = std::nullopt)
{
    FenceHoldingRenderer renderer;
    renderer.setCreationsSucceed(true);
    auto server = makeGpuVhostUserServerOnDependencies(
        std::move(display), renderer, 0, parking, window);
    std::optional<GpuGuest> guest;
    withServerConnection(*server, [&](int socket) {
        guest.emplace(socket, true, extraMemory);
        std::uint16_t created = 0;
        for (const auto context : contexts) {
            (void)guest->post(contextCreate(context));
            ++created;
        }
        if (setup)
            setup(*guest, created);
        guest->kickControl();
        awaitCondition([&] { return guest->controlUsed() == created; });
        body(renderer, *guest, created);
    });
}

/* The same with the context limit `limit` and the production window and caps. */
void withParking(
    std::size_t limit,
    std::span<const std::uint32_t> contexts,
    const std::function<void(FenceHoldingRenderer&, GpuGuest&, std::uint16_t)>& body,
    const std::function<void(GpuGuest&, std::uint16_t&)>& setup = {})
{
    withParkingOptions(
        BusyContextParking {.fenceLimit = limit},
        DeferredFences::maximumFenceWait,
        contexts,
        body,
        setup);
}

/* The device has looked at what it holds a number of times without any
 * request that waits having appeared on the renderer. */
void letTheDeviceLookAtTheFences(FenceHoldingRenderer& renderer)
{
    const auto before = renderer.polls().size();
    awaitCondition([&] { return renderer.polls().size() >= before + 6; });
}

[[nodiscard]] std::vector<std::string> eventsStarting(
    const FenceHoldingRenderer& renderer, const std::string& prefix)
{
    std::vector<std::string> found;
    for (auto& event : renderer.events()) {
        if (event.rfind(prefix, 0) == 0)
            found.push_back(std::move(event));
    }
    return found;
}

[[nodiscard]] std::size_t position(
    const std::vector<std::string>& events,
    const std::string& event,
    std::size_t occurrence = 0)
{
    std::size_t seen = 0;
    for (std::size_t index = 0; index < events.size(); ++index) {
        if (events[index] == event && seen++ == occurrence)
            return index;
    }
    return events.size();
}

/* A context under the limit, and one whose fences have retired, is never
 * kept from its commands: the next submission runs at once, as it did before
 * any limit.
 * Mutant: a context's commands wait one fence before the limit. */
void aContextUnderTheLimitIsNeverParked()
{
    const std::array<std::uint32_t, 1> contexts {3};
    withParking(2, contexts, [](auto& renderer, auto& guest, auto created) {
        (void)guest.post(ownTimelineSubmit(3, 1));
        (void)guest.post(ownTimelineSubmit(3, 2));
        guest.kickControl();
        awaitCondition([&] { return renderer.fencesCreated() == 2; });
        require(renderer.submissions() == 2, "a context under the limit was kept waiting");

        renderer.retireContext(3);
        awaitCondition([&] { return guest.controlUsed() == created + 2; });
        for (std::uint16_t fence = 1; fence <= 3; ++fence) {
            (void)guest.post(ownTimelineSubmit(3, 2U + fence));
            guest.kickControl();
            awaitCondition([&] { return renderer.submissions() == 2U + fence; });
            awaitCondition([&] { return guest.controlUsed() == created + 2U + fence; });
        }
        require(renderer.fencesCreated() == 5, "a retired context's command was kept waiting");
    });
}

/* A context at the limit keeps the next commands in the server and the
 * requests of another context run past them at once. When its fences retire
 * its commands run in the order they were sent, once each, and are answered.
 * Mutant: a context at the limit still runs its next command, or a command
 * that waits runs whatever its context still has in flight. */
void aBusyContextWaitsAndTheOthersRun()
{
    const std::array<std::uint32_t, 2> contexts {3, 4};
    withParking(holdsBeforeParking, contexts, [](auto& renderer, auto& guest, auto created) {
        (void)guest.post(ownTimelineSubmit(3, 1));
        (void)guest.post(ownTimelineSubmit(3, 2));
        (void)guest.post(unfencedSubmit(4));
        (void)guest.post(ownTimelineSubmit(3, 3));
        guest.kickControl();
        awaitCondition([&] { return renderer.submissions() == 2; });
        letTheDeviceLookAtTheFences(renderer);
        require(eventsStarting(renderer, "submit") ==
                    std::vector<std::string>({"submit 3", "submit 4"}),
                "a command of the busy context ran, or the other context's did not");
        require(renderer.fencesCreated() == 1);
        require(guest.controlUsed() == created + 1 &&
                    guest.controlUsedHead(created) == 2U * (created + 2U),
                "the other context's command was not answered at once");

        renderer.retireContext(3);
        awaitCondition([&] { return guest.controlUsed() == created + 4; });
        require(eventsStarting(renderer, "submit") ==
                    std::vector<std::string>({"submit 3", "submit 4", "submit 3", "submit 3"}),
                "the commands that waited did not run once each");
        require(renderer.fencesCreated() == 3);
        require(guest.controlUsedHead(created + 1U) == 2U * created &&
                    guest.controlUsedHead(created + 2U) == 2U * (created + 1U) &&
                    guest.controlUsedHead(created + 3U) == 2U * (created + 3U),
                "the commands that waited were not answered in the order they were sent");
    });
}

/* Each context waits for its own fences: when one retires, its commands run
 * and those of the other, still in flight, go on waiting.
 * Mutant: the commands that wait are released by another context's fences. */
void aContextIsReleasedByItsOwnFencesOnly()
{
    const std::array<std::uint32_t, 2> contexts {3, 4};
    withParking(holdsBeforeParking, contexts, [](auto& renderer, auto& guest, auto created) {
        (void)guest.post(ownTimelineSubmit(3, 1));
        (void)guest.post(ownTimelineSubmit(3, 2));
        (void)guest.post(ownTimelineSubmit(4, 3));
        (void)guest.post(ownTimelineSubmit(4, 4));
        guest.kickControl();
        awaitCondition([&] { return renderer.submissions() == 2; });
        letTheDeviceLookAtTheFences(renderer);
        require(renderer.submissions() == 2, "a command of a busy context ran");

        renderer.retireContext(4);
        awaitCondition([&] { return renderer.submissions() == 3; });
        letTheDeviceLookAtTheFences(renderer);
        require(eventsStarting(renderer, "submit") ==
                    std::vector<std::string>({"submit 3", "submit 4", "submit 4"}),
                "the other context's fences released this context's commands");
        awaitCondition([&] { return guest.controlUsed() == created + 2; });

        renderer.retireContext(3);
        awaitCondition([&] { return guest.controlUsed() == created + 4; });
        require(eventsStarting(renderer, "submit") ==
                    std::vector<std::string>(
                        {"submit 3", "submit 4", "submit 4", "submit 3"}));
    });
}

/* Posts the creation of `resource` on `context` and its attachment, before
 * the connection's first kick. */
void withTheResource(GpuGuest& guest, std::uint16_t& created, std::uint32_t context, std::uint32_t resource)
{
    (void)guest.post(resourceCreate3d(context, resource));
    (void)guest.post(contextAttachResource(context, resource));
    created = static_cast<std::uint16_t>(created + 2);
}

/* A command of the device's own context that names a resource a waiting
 * context holds waits behind that context's commands, so that the resource is
 * not released from under them.
 * Mutant: a command of the device's own context never waits. */
void aCommandNamingAWaitingContextsResourceWaitsBehindIt()
{
    const std::array<std::uint32_t, 1> contexts {3};
    withParking(
        holdsBeforeParking,
        contexts,
        [](auto& renderer, auto& guest, auto created) {
            (void)guest.post(ownTimelineSubmit(3, 1));
            (void)guest.post(ownTimelineSubmit(3, 2));
            (void)guest.post(resourceUnref(11));
            guest.kickControl();
            awaitCondition([&] { return renderer.submissions() == 1; });
            letTheDeviceLookAtTheFences(renderer);
            require(eventsStarting(renderer, "unref").empty(),
                    "a resource was released while the context that holds it had commands waiting");

            renderer.retireContext(3);
            awaitCondition([&] { return guest.controlUsed() == created + 3; });
            const auto events = renderer.events();
            require(position(events, "unref 11") > position(events, "submit 3", 1) &&
                        position(events, "unref 11") < events.size(),
                    "the resource was not released after the commands that waited");
        },
        [](GpuGuest& guest, std::uint16_t& created) { withTheResource(guest, created, 3, 11); });
}

/* The same command naming the resource of a context that is not waiting runs
 * at once, past the commands that wait.
 * Mutant: a command that names a resource waits for every context that waits,
 * not for those that hold it. */
void aCommandNamingAnIdleContextsResourceRunsAtOnce()
{
    const std::array<std::uint32_t, 2> contexts {3, 4};
    withParking(
        holdsBeforeParking,
        contexts,
        [](auto& renderer, auto& guest, auto created) {
            (void)guest.post(ownTimelineSubmit(3, 1));
            (void)guest.post(ownTimelineSubmit(3, 2));
            (void)guest.post(resourceUnref(12));
            guest.kickControl();
            awaitCondition([&] { return !eventsStarting(renderer, "unref").empty(); });
            require(renderer.submissions() == 1,
                    "the commands of the waiting context ran with its fence held");
            require(guest.controlUsed() == created + 1 &&
                        guest.controlUsedHead(created) == 2U * (created + 2U),
                    "the release of an idle context's resource was not answered at once");
        },
        [](GpuGuest& guest, std::uint16_t& created) { withTheResource(guest, created, 4, 12); });
}

/* Runs `check` once a context has a command waiting, its fence has retired
 * while a command of another context was still running on the host, and the
 * command `last` of the first context has been met in the same pass: the
 * context has nothing in flight, but a command of it still waits. */
void whenTheFenceRetiresBehindALongCommand(
    const std::vector<std::uint8_t>& last,
    const std::function<void(FenceHoldingRenderer&, GpuGuest&, std::uint16_t,
                             const std::array<std::size_t, 4>&)>& check)
{
    const std::array<std::uint32_t, 2> contexts {3, 4};
    withParking(holdsBeforeParking, contexts, [&](auto& renderer, auto& guest, auto created) {
        renderer.setSubmitDelay(std::chrono::milliseconds {100});
        const std::array<std::size_t, 4> numbers {
            guest.place(ownTimelineSubmit(3, 1)),
            guest.place(ownTimelineSubmit(3, 2)),
            guest.place(unfencedSubmit(4)),
            guest.place(last),
        };
        guest.publishControl();
        guest.kickControl();
        awaitCondition([&] { return !eventsStarting(renderer, "submit 4").empty(); });
        renderer.retireContext(3);
        check(renderer, guest, created, numbers);
    });
}

/* A command of a context behind one that waits waits too, though the
 * context's fences have retired by the time it is met: the two run in the
 * order they were sent.
 * Mutant: a command waits only while its context has the limit in flight. */
void aCommandWaitsBehindTheOnesBeforeItWhenTheFencesHaveRetired()
{
    whenTheFenceRetiresBehindALongCommand(
        ownTimelineSubmit(3, 3),
        [](auto& renderer, auto& guest, auto created, const auto& numbers) {
            awaitCondition([&] { return guest.controlUsed() == created + 4; });
            require(renderer.submissions() == 4);
            require(guest.controlUsedHead(created) == 2U * numbers[2] &&
                        guest.controlUsedHead(created + 1U) == 2U * numbers[0] &&
                        guest.controlUsedHead(created + 2U) == 2U * numbers[1] &&
                        guest.controlUsedHead(created + 3U) == 2U * numbers[3],
                    "a command ran ahead of the one before it that waited");
        });
}

/* The same holds for the destruction of the context.
 * Mutant: the destruction of a context waits only while the limit is in
 * flight. */
void aContextIsDestroyedBehindTheCommandsThatWaitWhenTheFencesHaveRetired()
{
    whenTheFenceRetiresBehindALongCommand(
        contextDestroy(3),
        [](auto& renderer, auto& guest, auto created, const auto&) {
            awaitCondition([&] { return renderer.contextsDestroyed() == 1; });
            awaitCondition([&] { return guest.controlUsed() == created + 4; });
            const auto events = renderer.events();
            require(position(events, "destroyContext 3") > position(events, "submit 3", 1) &&
                        position(events, "destroyContext 3") < events.size(),
                    "a context was destroyed ahead of a command that waited");
        });
}

/* The destruction of a waiting context waits in its order, so that the
 * commands before it still run on it.
 * Mutant: the destruction of a context is never kept waiting. */
void aContextIsDestroyedAfterTheCommandsThatWait()
{
    const std::array<std::uint32_t, 1> contexts {3};
    withParking(holdsBeforeParking, contexts, [](auto& renderer, auto& guest, auto created) {
        (void)guest.post(ownTimelineSubmit(3, 1));
        (void)guest.post(ownTimelineSubmit(3, 2));
        (void)guest.post(contextDestroy(3));
        guest.kickControl();
        awaitCondition([&] { return renderer.submissions() == 1; });
        letTheDeviceLookAtTheFences(renderer);
        require(renderer.contextsDestroyed() == 0,
                "a context was destroyed ahead of the commands that waited");

        renderer.retireContext(3);
        awaitCondition([&] { return guest.controlUsed() == created + 3; });
        const auto events = renderer.events();
        require(position(events, "destroyContext 3") > position(events, "submit 3", 1) &&
                    position(events, "destroyContext 3") < events.size(),
                "the context was not destroyed after the commands that waited");
    });
}

/* A reset of the device while commands wait drops them: they do not reach the
 * renderer once the fences of the next session retire. */
void aResetDropsTheCommandsThatWait()
{
    const std::array<std::uint32_t, 1> contexts {3};
    withParking(holdsBeforeParking, contexts, [](auto& renderer, auto& guest, auto) {
        (void)guest.post(ownTimelineSubmit(3, 1));
        (void)guest.post(ownTimelineSubmit(3, 2));
        guest.kickControl();
        awaitCondition([&] { return renderer.submissions() == 1; });
        letTheDeviceLookAtTheFences(renderer);

        guest.resetOwner();
        awaitCondition([&] { return renderer.fenceStateResets() >= 1; });
        renderer.retireFences();
        std::this_thread::sleep_for(std::chrono::milliseconds {300});
        require(renderer.submissions() == 1, "a command that waited ran after the reset");
    });
}

/* A command on the device's timeline answers in order across the contexts,
 * so it cannot be moved behind others, and it is not left at the head of the
 * ring either, where nothing behind it is read: the context runs as it did
 * before any limit, and the command with it. The context stays let run, a
 * submission after the command included, until its fences fall below the
 * limit.
 * Mutants: the command stays at the head of the ring until the fences retire;
 * the context is not let run after it. */
void aDeviceTimelineCommandOfABusyContextRunsInsteadOfStallingTheRing()
{
    const std::array<std::uint32_t, 2> contexts {3, 4};
    withParking(holdsBeforeParking, contexts, [](auto& renderer, auto& guest, auto) {
        (void)guest.post(ownTimelineSubmit(3, 1));
        (void)guest.post(fencedSubmit(3, 2));
        (void)guest.post(unfencedSubmit(4));
        (void)guest.post(ownTimelineSubmit(3, 3));
        guest.kickControl();
        awaitCondition([&] { return renderer.submissions() == 4; });
        require(eventsStarting(renderer, "submit") ==
                    std::vector<std::string>({"submit 3", "submit 3", "submit 4", "submit 3"}),
                "the commands did not run in the order they were sent, or waited for the fences");
    });
}

/* The two counters of the parking, as the session record keeps them, taken
 * before a test so that it reads what it did. */
struct ParkingCounters final {
    std::uint32_t parked {};
    std::uint32_t releasedByBound {};
};

[[nodiscard]] ParkingCounters parkingCounters()
{
    const auto figures = uml::platform::graphicsWaitFigures().snapshot();
    return {figures.parkedRequests, figures.parkReleasedByBound};
}

/* The parking of a context with one fence in flight: a command on the
 * device's timeline of a busy context is held at the head of the ring while
 * `compiling` says a driver thread is inside a compile, for `hold` at most. */
[[nodiscard]] BusyContextParking holdingForCompile(
    std::function<bool()> compiling, std::chrono::steady_clock::duration hold)
{
    return BusyContextParking {
        .fenceLimit = holdsBeforeParking,
        .compileHold = hold,
        .compileLook = std::chrono::steady_clock::duration::zero(),
        .compiling = std::move(compiling),
    };
}

/* A command on the device's timeline of a busy context that is inside a
 * compile stays at the head of the ring: it does not run, and nothing behind
 * it is read, as long as the compile goes on and the hold is under its bound.
 * The server goes on meanwhile: when the context's fence retires, the command
 * runs, and the request behind it. One request is counted as parked, and none
 * as let run by the bound.
 * Mutants: the command runs at once; the compile is not looked for. */
void aDeviceTimelineCommandOfACompilingContextIsHeldUnderTheBound()
{
    const std::array<std::uint32_t, 2> contexts {3, 4};
    const auto before = parkingCounters();
    withParkingOptions(
        holdingForCompile([] { return true; }, std::chrono::seconds {30}),
        DeferredFences::maximumFenceWait,
        contexts,
        [&](auto& renderer, auto& guest, auto created) {
            (void)guest.post(ownTimelineSubmit(3, 1));
            (void)guest.post(fencedSubmit(3, 2));
            (void)guest.post(unfencedSubmit(4));
            guest.kickControl();
            awaitCondition([&] { return renderer.submissions() == 1; });
            letTheDeviceLookAtTheFences(renderer);
            require(renderer.submissions() == 1 && eventsStarting(renderer, "submit 4").empty(),
                    "the command ran, or the request behind it was read, in a compile");
            require(guest.controlUsed() == created,
                    "a request was answered while the head of the ring was held");
            const auto held = parkingCounters();
            require(held.parked == before.parked + 1 &&
                        held.releasedByBound == before.releasedByBound,
                    "the held command was not counted once, or was counted as let run");

            renderer.retireContext(3);
            awaitCondition([&] { return renderer.submissions() == 3; });
            require(eventsStarting(renderer, "submit") ==
                        std::vector<std::string>({"submit 3", "submit 3", "submit 4"}),
                    "the commands did not run in the order they were sent");
            const auto done = parkingCounters();
            require(done.parked == before.parked + 1 &&
                        done.releasedByBound == before.releasedByBound,
                    "a command that ran when the fence retired was counted again, or as let run");
        });
}

/* A command held for a compile runs when the bound is over, however long the
 * compile goes on, and is counted once as let run by the bound; the request
 * behind it follows. Not before: the first look finds it held. The context
 * that was let run is held again for its next command in the compile.
 * Mutants: the bound is not applied; the hold ends at once; the command is
 * held again after it ran; a context let run is not held in a later compile. */
void aHeldDeviceTimelineCommandRunsWhenTheBoundIsOver()
{
    const std::array<std::uint32_t, 2> contexts {3, 4};
    const auto before = parkingCounters();
    withParkingOptions(
        holdingForCompile([] { return true; }, std::chrono::milliseconds {400}),
        DeferredFences::maximumFenceWait,
        contexts,
        [&](auto& renderer, auto& guest, auto) {
            const auto start = std::chrono::steady_clock::now();
            (void)guest.post(ownTimelineSubmit(3, 1));
            (void)guest.post(fencedSubmit(3, 2));
            (void)guest.post(unfencedSubmit(4));
            guest.kickControl();
            awaitCondition([&] { return renderer.submissions() == 1; });
            letTheDeviceLookAtTheFences(renderer);
            require(renderer.submissions() == 1, "the command ran before the bound was over");
            awaitCondition([&] { return renderer.submissions() == 3; });
            const auto waited = std::chrono::steady_clock::now() - start;
            require(waited >= std::chrono::milliseconds {400},
                    "the command ran before its hold of the bound");
            require(eventsStarting(renderer, "submit") ==
                        std::vector<std::string>({"submit 3", "submit 3", "submit 4"}),
                    "the commands did not run in the order they were sent");
            const auto done = parkingCounters();
            require(done.parked == before.parked + 1 &&
                        done.releasedByBound == before.releasedByBound + 1,
                    "the bound did not count the command once as let run");
            /* The context was let run, and is held in the compile that goes
             * on all the same: its next command is held for the bound again,
             * and let run by it, and was not counted before. */
            const auto again = std::chrono::steady_clock::now();
            (void)guest.post(fencedSubmit(3, 3));
            guest.kickControl();
            letTheDeviceLookAtTheFences(renderer);
            require(renderer.submissions() == 3,
                    "a command of a context let run earlier was not held in the compile");
            awaitCondition([&] { return renderer.submissions() == 4; });
            require(std::chrono::steady_clock::now() - again >= std::chrono::milliseconds {400},
                    "a command of a context let run earlier ran before its hold of the bound");
            const auto after = parkingCounters();
            require(after.parked == done.parked + 1 &&
                        after.releasedByBound == done.releasedByBound + 1,
                    "the second command was not counted once as held and once as let run");
        });
}

/* A command held for a compile runs when the compile ends, before the bound,
 * and is not counted as let run by the bound.
 * Mutant: the compile is looked for once. */
void aHeldDeviceTimelineCommandRunsWhenTheCompileEnds()
{
    const std::array<std::uint32_t, 2> contexts {3, 4};
    const auto before = parkingCounters();
    auto compiling = std::make_shared<std::atomic_bool>(true);
    withParkingOptions(
        holdingForCompile([compiling] { return compiling->load(); }, std::chrono::seconds {30}),
        DeferredFences::maximumFenceWait,
        contexts,
        [&](auto& renderer, auto& guest, auto) {
            (void)guest.post(ownTimelineSubmit(3, 1));
            (void)guest.post(fencedSubmit(3, 2));
            (void)guest.post(unfencedSubmit(4));
            guest.kickControl();
            awaitCondition([&] { return renderer.submissions() == 1; });
            letTheDeviceLookAtTheFences(renderer);
            require(renderer.submissions() == 1, "the command ran in a compile");
            compiling->store(false);
            awaitCondition([&] { return renderer.submissions() == 3; });
            const auto done = parkingCounters();
            require(done.parked == before.parked + 1 &&
                        done.releasedByBound == before.releasedByBound,
                    "the end of the compile was counted as the bound's");
        });
}

/* A context with a fence that does not retire and no compile in sight is
 * never held: its command on the device's timeline runs at once, and so does
 * the request behind it, however long the fence stays. Nothing is counted.
 * Mutant: the command is held when the context is busy, whatever the driver
 * is doing. */
void aDeviceTimelineCommandOfAStuckContextThatIsNotCompilingRuns()
{
    const std::array<std::uint32_t, 2> contexts {3, 4};
    const auto before = parkingCounters();
    withParkingOptions(
        holdingForCompile([] { return false; }, std::chrono::seconds {30}),
        DeferredFences::maximumFenceWait,
        contexts,
        [&](auto& renderer, auto& guest, auto) {
            (void)guest.post(ownTimelineSubmit(3, 1));
            (void)guest.post(fencedSubmit(3, 2));
            (void)guest.post(unfencedSubmit(4));
            guest.kickControl();
            awaitCondition([&] { return renderer.submissions() == 3; });
            letTheDeviceLookAtTheFences(renderer);
            require(eventsStarting(renderer, "submit") ==
                        std::vector<std::string>({"submit 3", "submit 3", "submit 4"}),
                    "a stuck context that is not compiling held the head of the ring");
            const auto done = parkingCounters();
            require(done.parked == before.parked && done.releasedByBound == before.releasedByBound,
                    "a command that ran at once was counted");
        });
}

/* Nothing is held when nothing is parked and the context is under its limit:
 * a compile is no reason to hold a request of a context with no fence in
 * flight, and the probe is not asked.
 * Mutant: every command on the device's timeline is held while a compile
 * goes on. */
void aDeviceTimelineCommandOfAnIdleContextIsNotHeldInACompile()
{
    const std::array<std::uint32_t, 1> contexts {3};
    const auto before = parkingCounters();
    auto looks = std::make_shared<std::atomic<std::size_t>>(0);
    withParkingOptions(
        holdingForCompile(
            [looks] {
                ++*looks;
                return true;
            },
            std::chrono::seconds {30}),
        DeferredFences::maximumFenceWait,
        contexts,
        [&](auto& renderer, auto& guest, auto created) {
            (void)guest.post(fencedSubmit(3, 1));
            guest.kickControl();
            awaitCondition([&] { return renderer.submissions() == 1; });
            awaitCondition([&] { return guest.controlUsed() == created; });
            const auto done = parkingCounters();
            require(done.parked == before.parked && done.releasedByBound == before.releasedByBound,
                    "a command of a context with nothing in flight was held");
            require(looks->load() == 0, "the driver was looked at for a context that is not busy");
        });
}

/* A command of a context that is not busy, kept behind another context's
 * waiting request through a resource they share, is not held for a compile:
 * only a busy context's command is. It waits as it did, and runs at once when
 * the contexts that hold its resource are let run.
 * Mutant: every command on the device's timeline that waits is held while a
 * compile goes on. */
void aDeviceTimelineCommandOfAnIdleContextBehindAWaitingRequestIsNotHeld()
{
    const std::array<std::uint32_t, 2> contexts {3, 4};
    const auto before = parkingCounters();
    withParkingOptions(
        holdingForCompile([] { return true; }, std::chrono::seconds {30}),
        DeferredFences::maximumFenceWait,
        contexts,
        [&](auto& renderer, auto& guest, auto created) {
            (void)guest.post(ownTimelineSubmit(3, 1));
            (void)guest.post(resourceCreate3d(3, 40));
            (void)guest.post(withFence(transferHost3d(GpuCommand::transferToHost3d, 4, 40), 9));
            (void)guest.post(resourceUnref(42));
            guest.kickControl();
            awaitCondition([&] { return renderer.submissions() == 1; });
            awaitCondition([&] { return guest.controlUsed() == created + 3; });
            const auto done = parkingCounters();
            /* Only the resource's creation, of the busy context, is kept. */
            require(done.parked == before.parked + 1 && done.releasedByBound == before.releasedByBound,
                    "a command of a context that is not busy was held");
        });
}

/* A command held for a compile with requests of its context waiting before
 * it is counted once as let run by the bound, however often the server offers
 * it again while the requests that wait run first; the requests that waited
 * run before it.
 * Mutant: a command let run by the bound is counted each time it is offered
 * again. */
void aHeldDeviceTimelineCommandBehindWaitingRequestsIsCountedOnce()
{
    const std::array<std::uint32_t, 2> contexts {3, 4};
    const auto before = parkingCounters();
    withParkingOptions(
        holdingForCompile([] { return true; }, std::chrono::milliseconds {300}),
        DeferredFences::maximumFenceWait,
        contexts,
        [&](auto& renderer, auto& guest, auto) {
            (void)guest.post(ownTimelineSubmit(3, 1));
            (void)guest.post(ownTimelineSubmit(3, 2));
            (void)guest.post(fencedSubmit(3, 3));
            (void)guest.post(unfencedSubmit(4));
            guest.kickControl();
            awaitCondition([&] { return renderer.submissions() == 1; });
            letTheDeviceLookAtTheFences(renderer);
            require(renderer.submissions() == 1, "a command ran in a compile");
            awaitCondition([&] { return renderer.submissions() == 4; });
            require(eventsStarting(renderer, "submit") ==
                        std::vector<std::string>({"submit 3", "submit 3", "submit 3", "submit 4"}),
                    "the commands did not run in the order they were sent");
            letTheDeviceLookAtTheFences(renderer);
            const auto done = parkingCounters();
            require(done.parked == before.parked + 2 &&
                        done.releasedByBound == before.releasedByBound + 1,
                    "the parked command and the held one were not counted once each");
        });
}

/* A request of a busy context that waits in the server's list is counted as
 * parked, once, whatever the driver is doing.
 * Mutant: a request kept in the list is not counted. */
void aParkedRequestIsCounted()
{
    const std::array<std::uint32_t, 1> contexts {3};
    const auto before = parkingCounters();
    withParkingOptions(
        holdingForCompile([] { return false; }, std::chrono::seconds {30}),
        DeferredFences::maximumFenceWait,
        contexts,
        [&](auto& renderer, auto& guest, auto) {
            (void)guest.post(ownTimelineSubmit(3, 1));
            (void)guest.post(ownTimelineSubmit(3, 2));
            guest.kickControl();
            awaitCondition([&] { return renderer.submissions() == 1; });
            letTheDeviceLookAtTheFences(renderer);
            const auto done = parkingCounters();
            require(done.parked == before.parked + 1 && done.releasedByBound == before.releasedByBound,
                    "the request that waits in the list was not counted once");
            renderer.retireContext(3);
            awaitCondition([&] { return renderer.submissions() == 2; });
        });
}

/* With commands of the context waiting, a command on the device's timeline
 * is let through behind them: they run first, in their order, and it runs
 * after them, within the passes of the server and not when the fences retire.
 * Mutant: the command waits for the fences. */
void aDeviceTimelineCommandRunsAfterTheOnesThatWaitWithoutTheFences()
{
    const std::array<std::uint32_t, 1> contexts {3};
    withParking(holdsBeforeParking, contexts, [](auto& renderer, auto& guest, auto) {
        (void)guest.post(ownTimelineSubmit(3, 1));
        (void)guest.post(ownTimelineSubmit(3, 2));
        (void)guest.post(fencedSubmit(3, 3));
        guest.kickControl();
        awaitCondition([&] { return renderer.submissions() == 3; });
        require(renderer.fencesCreated() == 3, "a command did not run once");
    });
}

/* The wire form of a request: a header with the context of the request. */
[[nodiscard]] std::vector<std::uint8_t> withContext(
    std::vector<std::uint8_t> request, std::uint32_t context)
{
    protocol::GpuControlHeader header {};
    std::memcpy(&header, request.data(), sizeof(header));
    header.contextId = context;
    std::memcpy(request.data(), &header, sizeof(header));
    return request;
}

[[nodiscard]] std::vector<std::uint8_t> headerOnly(std::uint32_t type)
{
    protocol::GpuControlHeader header {};
    header.type = type;
    const auto bytes = bytesOf(header);
    return {bytes.begin(), bytes.end()};
}

[[nodiscard]] std::vector<std::uint8_t> resourceCreate2d(std::uint32_t resource)
{
    protocol::GpuResourceCreate2d create {};
    create.header.type = static_cast<std::uint32_t>(GpuCommand::resourceCreate2d);
    create.resourceId = resource;
    create.format = 1;
    create.width = 16;
    create.height = 16;
    const auto bytes = bytesOf(create);
    return {bytes.begin(), bytes.end()};
}

[[nodiscard]] std::vector<std::uint8_t> transferToHost2d(std::uint32_t resource)
{
    protocol::GpuTransferToHost2d transfer {};
    transfer.header.type = static_cast<std::uint32_t>(GpuCommand::transferToHost2d);
    transfer.rectangle = {.x = 0, .y = 0, .width = 4, .height = 4};
    transfer.resourceId = resource;
    const auto bytes = bytesOf(transfer);
    return {bytes.begin(), bytes.end()};
}

[[nodiscard]] std::vector<std::uint8_t> setScanout(std::uint32_t resource)
{
    protocol::GpuSetScanout scanout {};
    scanout.header.type = static_cast<std::uint32_t>(GpuCommand::setScanout);
    scanout.rectangle = {.x = 0, .y = 0, .width = 16, .height = 16};
    scanout.resourceId = resource;
    const auto bytes = bytesOf(scanout);
    return {bytes.begin(), bytes.end()};
}

[[nodiscard]] std::vector<std::uint8_t> setScanoutBlob(std::uint32_t resource)
{
    protocol::GpuSetScanoutBlob scanout {};
    scanout.header.type = static_cast<std::uint32_t>(GpuCommand::setScanoutBlob);
    scanout.rectangle = {.x = 0, .y = 0, .width = 16, .height = 16};
    scanout.resourceId = resource;
    scanout.width = 16;
    scanout.height = 16;
    const auto bytes = bytesOf(scanout);
    return {bytes.begin(), bytes.end()};
}

[[nodiscard]] std::vector<std::uint8_t> resourceFlush(std::uint32_t resource)
{
    protocol::GpuResourceFlush flush {};
    flush.header.type = static_cast<std::uint32_t>(GpuCommand::resourceFlush);
    flush.rectangle = {.x = 0, .y = 0, .width = 16, .height = 16};
    flush.resourceId = resource;
    const auto bytes = bytesOf(flush);
    return {bytes.begin(), bytes.end()};
}

[[nodiscard]] std::vector<std::uint8_t> scanoutDescription()
{
    protocol::GpuScanoutDescription description {};
    description.header.type =
        static_cast<std::uint32_t>(GpuCommand::umlSetScanoutDescription);
    description.version = 1;
    const auto bytes = bytesOf(description);
    return {bytes.begin(), bytes.end()};
}

/* What each command orders itself by: whether it names a resource, whether
 * it changes or presents the scanout, whether it changes the host-visible
 * aperture, and whether its release of the resource ends more than the
 * resource. The one place a command's keys
 * are stated again, so that a command added to the protocol is not left with
 * none: the device does not compile without a statement for it, and this
 * test does not pass without the same one. */
struct KeyStatement {
    GpuCommand command;
    bool resource;
    bool scanout;
    bool aperture {false};
    bool releases {false};
};

constexpr std::array<KeyStatement, 27> keyStatements {{
    {GpuCommand::getDisplayInfo, false, false},
    {GpuCommand::resourceCreate2d, true, false},
    {GpuCommand::resourceUnref, true, false, false, true},
    {GpuCommand::setScanout, true, true},
    {GpuCommand::resourceFlush, true, true},
    {GpuCommand::transferToHost2d, true, false},
    {GpuCommand::resourceAttachBacking, true, false},
    {GpuCommand::resourceDetachBacking, true, false},
    {GpuCommand::getCapsetInfo, false, false},
    {GpuCommand::getCapset, false, false},
    {GpuCommand::getEdid, false, false},
    {GpuCommand::resourceCreateBlob, true, false},
    {GpuCommand::setScanoutBlob, true, true},
    {GpuCommand::contextCreate, false, false},
    {GpuCommand::contextDestroy, false, false},
    {GpuCommand::contextAttachResource, true, false},
    {GpuCommand::contextDetachResource, true, false},
    {GpuCommand::resourceCreate3d, true, false},
    {GpuCommand::transferToHost3d, true, false},
    {GpuCommand::transferFromHost3d, true, false},
    {GpuCommand::submit3d, false, false},
    {GpuCommand::resourceMapBlob, true, false, true},
    {GpuCommand::resourceUnmapBlob, true, false, true},
    {GpuCommand::updateCursor, false, false},
    {GpuCommand::moveCursor, false, false},
    {GpuCommand::umlGetMemory, false, false},
    {GpuCommand::umlSetScanoutDescription, false, true},
}};

/* Every command value that is one has a key statement, and says what the
 * statement says; no other value is a command. The walk covers the whole
 * 16-bit space of the command field, so a command added without a statement
 * here fails, and so does a statement the device does not make.
 * Mutant: a command's resource or scanout key is dropped. */
void everyCommandStatesItsKeys()
{
    constexpr std::uint32_t named = 0x5a5a5a5a;
    std::size_t commands = 0;
    for (std::uint32_t value = 0; value <= 0xffffU; ++value) {
        std::vector<std::uint8_t> request(512, 0x5a);
        protocol::GpuControlHeader header {};
        std::memcpy(&header, request.data(), sizeof(header));
        header.type = value;
        std::memcpy(request.data(), &header, sizeof(header));
        const auto keys = VirtioGpuDevice::orderingKeys(request);
        const auto stated = std::find_if(keyStatements.begin(), keyStatements.end(),
            [&](const auto& statement) {
                return static_cast<std::uint32_t>(statement.command) == value;
            });
        require(keys.has_value() == (stated != keyStatements.end()),
                "a command has no key statement here, or a statement is for no command");
        if (!keys)
            continue;
        ++commands;
        require(*keys == VirtioGpuDevice::OrderingKeys {
                    .resource = stated->resource ? named : 0U,
                    .scanout = stated->scanout,
                    .aperture = stated->aperture,
                    .releases = stated->releases},
                "a command orders itself by other keys than it states");
        /* A request too short to carry the resource names none, and is
         * answered with an error by the command itself. */
        const auto bare = VirtioGpuDevice::orderingKeys(headerOnly(value));
        require(bare.has_value() && bare->resource == 0 && bare->scanout == stated->scanout &&
                    bare->aperture == stated->aperture && bare->releases == stated->releases,
                "a request of a header's length does not order itself by its scanout alone");
    }
    require(commands == keyStatements.size(), "a statement is for no command");
    require(!VirtioGpuDevice::orderingKeys(std::span<const std::uint8_t> {}).has_value(),
            "an empty request orders itself");
}

struct NamingKind {
    const char* name;
    std::function<std::vector<std::uint8_t>(std::uint32_t context, std::uint32_t resource)> make;
};

/* A command of each kind that names a resource, from the context given. */
[[nodiscard]] const std::vector<NamingKind>& namingKinds()
{
    static const std::vector<NamingKind> kinds {
        {"create 2d", [](auto context, auto resource) {
             return withContext(resourceCreate2d(resource), context);
         }},
        {"create 3d", [](auto context, auto resource) {
             return resourceCreate3d(context, resource);
         }},
        {"create blob", [](auto context, auto resource) {
             return resourceCreateBlob(context, resource);
         }},
        {"attach backing", [](auto context, auto resource) {
             return withContext(resourceAttachBacking(resource), context);
         }},
        {"detach backing", [](auto context, auto resource) {
             return withContext(resourceDetachBacking(resource), context);
         }},
        {"transfer to host 2d", [](auto context, auto resource) {
             return withContext(transferToHost2d(resource), context);
         }},
        {"transfer to host 3d", [](auto context, auto resource) {
             return transferHost3d(GpuCommand::transferToHost3d, context, resource);
         }},
        {"transfer from host 3d", [](auto context, auto resource) {
             return transferHost3d(GpuCommand::transferFromHost3d, context, resource);
         }},
        {"map blob", [](auto context, auto resource) {
             return withContext(resourceMapBlob(resource), context);
         }},
        {"unmap blob", [](auto context, auto resource) {
             return withContext(
                 resourceCommand(GpuCommand::resourceUnmapBlob, resource), context);
         }},
        {"unref", [](auto context, auto resource) {
             return withContext(resourceUnref(resource), context);
         }},
        {"context attach", [](auto context, auto resource) {
             return contextAttachResource(context, resource);
         }},
        {"context detach", [](auto context, auto resource) {
             return contextDetachResource(context, resource);
         }},
        {"set scanout", [](auto context, auto resource) {
             return withContext(setScanout(resource), context);
         }},
        {"set scanout blob", [](auto context, auto resource) {
             return withContext(setScanoutBlob(resource), context);
         }},
        {"flush", [](auto context, auto resource) {
             return withContext(resourceFlush(resource), context);
         }},
    };
    return kinds;
}

/* Runs `check` once context 3 has the creation of resource 40 waiting behind
 * its fence, and the requests `later` have been sent behind it, in this
 * order: the numbers of the requests are those of its sends, the creation
 * third. */
void whileTheCreationOfAResourceWaits(
    const std::vector<std::vector<std::uint8_t>>& later,
    const std::function<void(FenceHoldingRenderer&, GpuGuest&, std::uint16_t,
                             const std::vector<std::size_t>&)>& check)
{
    const std::array<std::uint32_t, 2> contexts {3, 4};
    withParking(holdsBeforeParking, contexts, [&](auto& renderer, auto& guest, auto created) {
        std::vector<std::size_t> numbers {
            guest.place(ownTimelineSubmit(3, 1)),
            guest.place(ownTimelineSubmit(3, 2)),
            guest.place(resourceCreate3d(3, 40)),
        };
        for (const auto& request : later)
            numbers.push_back(guest.place(request));
        guest.publishControl();
        guest.kickControl();
        awaitCondition([&] { return renderer.submissions() == 1; });
        letTheDeviceLookAtTheFences(renderer);
        check(renderer, guest, created, numbers);
    });
}

/* A request that names a resource waits behind the one before it that
 * names it, whichever command it is and whichever context sends it: here the
 * creation of the resource waits for its context's fence, and what names the
 * resource after it does not run, or reach the host, before it. The same for
 * a request of the device's own context and of an idle one, whose commands
 * the context ordering alone does not hold back.
 * Mutant: a command, or the requests of a context, do not wait behind a
 * waiting request that names their resource. */
void everyCommandThatNamesAResourceWaitsBehindTheOneBeforeIt()
{
    for (const std::uint32_t context : {0U, 4U}) {
        for (const auto& kind : namingKinds()) {
            const std::string what =
                std::string {kind.name} + " of context " + std::to_string(context);
            whileTheCreationOfAResourceWaits(
                {kind.make(context, 40)},
                [&](auto& renderer, auto& guest, auto created, const auto& numbers) {
                    require(guest.controlUsed() == created,
                            (what + " was answered while the creation of its resource waited")
                                .c_str());
                    renderer.retireContext(3);
                    awaitCondition([&] { return guest.controlUsed() == created + 4; });
                    require(guest.controlUsedHead(created + 3U) == 2U * numbers[3],
                            (what + " was answered before the creation of its resource")
                                .c_str());
                });
        }
    }
}

/* What changes or presents the scanout waits behind the earlier request of
 * the scanout, whichever resource it names, or none: the picture and its
 * description change in the order they were sent.
 * Mutant: the scanout is not a key of the requests that change it. */
void whatChangesTheScanoutWaitsBehindTheEarlierChange()
{
    const std::vector<std::pair<const char*, std::vector<std::uint8_t>>> changes {
        {"set scanout of no resource", setScanout(0)},
        {"set scanout of another resource", setScanout(41)},
        {"set scanout blob of another resource", setScanoutBlob(41)},
        {"flush of another resource", resourceFlush(41)},
        {"scanout description", scanoutDescription()},
    };
    for (const auto& [name, change] : changes) {
        const std::string what = name;
        whileTheCreationOfAResourceWaits(
            {setScanout(40), change},
            [&](auto& renderer, auto& guest, auto created, const auto& numbers) {
                require(guest.controlUsed() == created,
                        (what + " was answered while the scanout change before it waited")
                            .c_str());
                renderer.retireContext(3);
                awaitCondition([&] { return guest.controlUsed() == created + 5; });
                require(guest.controlUsedHead(created + 4U) == 2U * numbers[4] &&
                            guest.controlUsedHead(created + 3U) == 2U * numbers[3],
                        (what + " was answered before the scanout change before it").c_str());
            });
    }
}

/* What does not touch the scanout or the resource runs past requests that
 * wait for them: a release of another resource is answered at once.
 * Mutant: the release of a resource joins the scanout's order, or waits for
 * every resource that waits. */
void whatDoesNotTouchWhatWaitsRunsAtOnce()
{
    whileTheCreationOfAResourceWaits(
        {setScanout(40), resourceUnref(42), resourceDetachBacking(43)},
        [](auto& renderer, auto& guest, auto created, const auto& numbers) {
            awaitCondition([&] { return guest.controlUsed() == created + 2; });
            require(guest.controlUsedHead(created) == 2U * numbers[4] &&
                        guest.controlUsedHead(created + 1U) == 2U * numbers[5],
                    "a request that touches nothing that waits was kept behind it");
            renderer.retireContext(3);
            awaitCondition([&] { return guest.controlUsed() == created + 6; });
        });
}

/* A change of the scanout does not wait for the context that holds its
 * resource: a guest that parks orders what a context drew by fences, and the
 * picture is not held for what another context has still to draw. What
 * releases the resource does wait.
 * Mutant: a change of the scanout waits for the contexts that hold its
 * resource. */
void aScanoutChangeDoesNotWaitForTheContextThatHoldsItsResource()
{
    const std::array<std::uint32_t, 1> contexts {3};
    withParking(
        holdsBeforeParking,
        contexts,
        [](auto& renderer, auto& guest, auto created) {
            (void)guest.post(ownTimelineSubmit(3, 1));
            (void)guest.post(ownTimelineSubmit(3, 2));
            const auto scanout = guest.post(setScanout(11));
            const auto flush = guest.post(resourceFlush(11));
            const auto unref = guest.post(resourceUnref(11));
            guest.kickControl();
            awaitCondition([&] { return guest.controlUsed() == created + 2; });
            letTheDeviceLookAtTheFences(renderer);
            require(guest.controlUsed() == created + 2 &&
                        guest.controlUsedHead(created) == 2U * scanout &&
                        guest.controlUsedHead(created + 1U) == 2U * flush,
                    "the picture waited for the context that holds its resource, or the "
                    "release of the resource did not");
            renderer.retireContext(3);
            awaitCondition([&] { return guest.controlUsed() == created + 5; });
            require(guest.controlUsedHead(created + 4U) == 2U * unref);
        },
        [](GpuGuest& guest, std::uint16_t& created) { withTheResource(guest, created, 3, 11); });
}

/* A Venus context's fences retire per context, and it is never kept waiting:
 * its second command with a fence held runs at once.
 * Mutant: a Venus context is kept waiting like a Virgl one. */
void aVenusContextIsNeverKeptWaiting()
{
    withParking(
        holdsBeforeParking,
        {},
        [](auto& renderer, auto& guest, auto) {
            (void)guest.post(ownTimelineSubmit(5, 1, 1));
            guest.kickControl();
            awaitCondition([&] { return renderer.submissions() == 1; });
            letTheDeviceLookAtTheFences(renderer);
            (void)guest.post(ownTimelineSubmit(5, 2, 1));
            guest.kickControl();
            awaitCondition([&] { return renderer.submissions() == 2; });
        },
        [](GpuGuest& guest, std::uint16_t& created) {
            (void)guest.post(contextCreate(5, protocol::venusCapsetId));
            ++created;
        });
}

/* The cursor queue is never kept waiting, whatever context its command names.
 * Mutant: a cursor command of a busy context waits behind its commands. */
void aCursorCommandOfABusyContextIsNeverKeptWaiting()
{
    const std::array<std::uint32_t, 1> contexts {3};
    withParking(holdsBeforeParking, contexts, [](auto& renderer, auto& guest, auto) {
        (void)guest.post(ownTimelineSubmit(3, 1));
        (void)guest.post(ownTimelineSubmit(3, 2));
        guest.kickControl();
        awaitCondition([&] { return renderer.submissions() == 1; });
        letTheDeviceLookAtTheFences(renderer);
        guest.postCursor(withContext(cursorCommand(), 3));
        guest.kickCursor();
        awaitCondition([&] { return guest.cursorUsed() == 1; });
    });
}

/* A Virgl context 3 is destroyed and its number is given to a Venus one,
 * whose first commands wait behind the destruction and whose later ones,
 * read while one of them still waits, wait behind it too.
 * Mutant: a Venus context's requests do not wait behind requests of its
 * number that wait. */
void aReusedContextNumberThatIsVenusNowStaysInOrder()
{
    const std::array<std::uint32_t, 1> contexts {3};
    withParking(holdsBeforeParking, contexts, [](auto& renderer, auto& guest, auto) {
        renderer.holdRing(3, 1);
        (void)guest.post(ownTimelineSubmit(3, 1));
        (void)guest.post(ownTimelineSubmit(3, 2));
        (void)guest.post(contextDestroy(3));
        (void)guest.post(contextCreate(3, protocol::venusCapsetId));
        (void)guest.post(ownTimelineSubmit(3, 3, 1));
        (void)guest.post(resourceCreateBlob(3, 50));
        guest.kickControl();
        awaitCondition([&] { return renderer.submissions() == 1; });
        letTheDeviceLookAtTheFences(renderer);

        renderer.retireContext(3);
        awaitCondition([&] { return renderer.submissions() == 3; });
        require(eventsStarting(renderer, "createBlob").empty(),
                "the blob was created while a fence of the Venus context was held");
        /* Read while the creation of the blob still waits. */
        (void)guest.post(unfencedSubmit(3));
        guest.kickControl();
        letTheDeviceLookAtTheFences(renderer);
        require(renderer.submissions() == 3,
                "a command of the Venus context ran ahead of the one that waited for its fence");

        renderer.releaseRing(3, 1);
        awaitCondition([&] { return renderer.submissions() == 4; });
        const auto events = renderer.events();
        require(position(events, "createBlob 50") < position(events, "submit 3", 3),
                "the command ran before the blob that was sent ahead of it was created");
    });
}

/* How long `body` takes, in milliseconds. */
template<typename Body>
[[nodiscard]] std::int64_t millisecondsOf(Body&& body)
{
    const auto begin = std::chrono::steady_clock::now();
    body();
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now() - begin)
        .count();
}

/* A context over its share of what the server keeps runs as it did before
 * any limit: its requests run in the order they were sent, and the requests
 * of the others behind them are read after a pass of the server, with nothing
 * left to hold the resource a request of it named.
 * Mutant: the request over the share stays at the head of the ring until the
 * fences retire, or the resource it named stays held. */
void aContextOverItsRequestsRunsInsteadOfWaiting()
{
    const std::array<std::uint32_t, 1> contexts {3};
    const BusyContextParking parking {.fenceLimit = holdsBeforeParking, .contextRequests = 2};
    withParkingOptions(
        parking, DeferredFences::maximumFenceWait, contexts, [](auto& renderer, auto& guest, auto created) {
            (void)guest.post(ownTimelineSubmit(3, 1));
            (void)guest.post(ownTimelineSubmit(3, 2));
            (void)guest.post(ownTimelineSubmit(3, 3));
            (void)guest.post(resourceCreate3d(3, 50));
            (void)guest.post(resourceUnref(50));
            guest.kickControl();
            const auto stall = millisecondsOf([&] {
                awaitCondition([&] { return !eventsStarting(renderer, "unref").empty(); });
            });
            require(stall < 1500, "a context over its share kept the others waiting");
            const auto events = renderer.events();
            require(renderer.submissions() == 3,
                    "the requests did not run once each, without the fences");
            require(position(events, "createResource3d 50") < position(events, "unref 50") &&
                        position(events, "unref 50") < events.size(),
                    "the release of the resource ran ahead of the request that created it");
            awaitCondition([&] { return guest.controlUsed() == created + 2; });
            require(guest.controlUsedHead(created) == 2U * (created + 3U) &&
                        guest.controlUsedHead(created + 1U) == 2U * (created + 4U),
                    "the creation and the release were not answered in the order they were sent");
            renderer.retireContext(3);
            awaitCondition([&] { return guest.controlUsed() == created + 5; });
            require(guest.controlUsedHead(created + 2U) == 2U * created &&
                        guest.controlUsedHead(created + 3U) == 2U * (created + 1U) &&
                        guest.controlUsedHead(created + 4U) == 2U * (created + 2U),
                    "the submissions were not answered in the order they were sent");
        });
}

/* A request of the context that would take it over its bytes is let run as
 * well, however few the requests: what a context keeps in the server is
 * bounded by size too.
 * Mutant: the bytes of a context are not bounded. */
void aContextOverItsBytesRunsInsteadOfWaiting()
{
    const std::array<std::uint32_t, 2> contexts {3, 4};
    const BusyContextParking parking {
        .fenceLimit = holdsBeforeParking, .contextRequests = 100, .contextBytes = 550};
    withParkingOptions(
        parking, DeferredFences::maximumFenceWait, contexts, [](auto& renderer, auto& guest, auto created) {
            (void)guest.post(ownTimelineSubmit(3, 1));
            (void)guest.post(ownTimelineSubmit(3, 2));
            (void)guest.post(ownTimelineSubmit(3, 3));
            (void)guest.post(unfencedSubmit(4));
            guest.kickControl();
            const auto stall = millisecondsOf([&] {
                awaitCondition([&] { return renderer.submissions() == 4; });
            });
            require(stall < 1500, "a context over its bytes kept the others waiting");
            require(eventsStarting(renderer, "submit") ==
                        std::vector<std::string>({"submit 3", "submit 3", "submit 3", "submit 4"}),
                    "the requests did not run in the order they were sent");
            renderer.retireContext(3);
            awaitCondition([&] { return guest.controlUsed() == created + 4; });
            require(guest.controlUsedHead(created) == 2U * (created + 3U) &&
                        guest.controlUsedHead(created + 1U) == 2U * created &&
                        guest.controlUsedHead(created + 2U) == 2U * (created + 1U) &&
                        guest.controlUsedHead(created + 3U) == 2U * (created + 2U),
                    "the requests were not answered in the order their fences retired");
        });
}

/* A context whose fences never retire cannot hold the compositor's requests
 * for longer than the wait: its requests that name the compositor's
 * resource, and wait for its fence, are let run when the wait is over, and
 * what the compositor sent behind them runs after them. A fresh context sent
 * in turn does not extend it: each waits from its own first request.
 * Mutant: a context's requests wait for its fences, whatever the time. */
void aContextThatNeverSignalsHoldsTheCompositorForTheWaitOnly()
{
    constexpr auto wait = std::chrono::milliseconds {150};
    const std::array<std::uint32_t, 1> contexts {3};
    const BusyContextParking parking {.fenceLimit = holdsBeforeParking, .wait = wait};
    withParkingOptions(
        parking, DeferredFences::maximumFenceWait, contexts, [&](auto& renderer, auto& guest, auto created) {
            using Clock = std::chrono::steady_clock;
            (void)guest.post(ownTimelineSubmit(3, 1));
            (void)guest.post(contextAttachResource(3, 60));
            const auto flushed = guest.post(resourceFlush(60));
            const auto sent = Clock::now();
            guest.kickControl();
            letTheDeviceLookAtTheFences(renderer);
            require(guest.controlUsed() == created,
                    "the compositor's flush ran ahead of the request of the context that waited");

            /* A fresh context takes the next turn behind it. */
            (void)guest.post(contextCreate(4));
            (void)guest.post(ownTimelineSubmit(4, 2));
            (void)guest.post(contextAttachResource(4, 60));
            const auto second = guest.post(resourceFlush(60));
            guest.kickControl();
            const auto answered = [&](std::size_t number) {
                for (std::size_t entry = created; entry < guest.controlUsed(); ++entry) {
                    if (guest.controlUsedHead(entry) == 2U * number)
                        return true;
                }
                return false;
            };
            awaitCondition([&] { return answered(flushed); });
            const auto firstStall = Clock::now() - sent;
            require(firstStall >= wait - std::chrono::milliseconds {20},
                    "the compositor's flush was not kept behind the request of the context");
            require(firstStall < wait + std::chrono::milliseconds {1500},
                    "the compositor's flush waited for longer than the wait");
            const auto secondSent = Clock::now();
            awaitCondition([&] { return answered(second); });
            require(Clock::now() - secondSent < wait + std::chrono::milliseconds {1500},
                    "a fresh context kept the compositor waiting for longer than the wait");
            require(renderer.fencesCreated() == 2,
                    "the fences of the contexts that never signal were retired");
        });
}



/* Where in the order the guest was answered `number` is, or the size of the
 * answers so far when it has not been. */
[[nodiscard]] std::size_t answeredAt(
    const GpuGuest& guest, std::size_t number, std::size_t from = 0)
{
    for (std::size_t entry = from; entry < guest.controlUsed(); ++entry) {
        if (guest.controlUsedHead(entry) == 2U * number)
            return entry;
    }
    return guest.controlUsed();
}

/* A resource a kept command attaches to its context is held for the commands
 * the context sends after it: the host has not yet been told the context
 * holds the resource, and a release of it, sent by the device's own context
 * after them, cannot run while one of them, which may draw with it, still
 * waits, though the attachment and the one before it have run.
 * Mutant: a command of the device's own context joins the contexts that
 * hold the resource by the host's ledger alone. */
void aResourceAttachedByAKeptCommandIsHeldForTheCommandsAfterIt()
{
    const std::array<std::uint32_t, 1> contexts {3};
    withParking(
        holdsBeforeParking,
        contexts,
        [](auto& renderer, auto& guest, auto created) {
            (void)guest.post(ownTimelineSubmit(3, 1));
            (void)guest.post(contextAttachResource(3, 11));
            (void)guest.post(ownTimelineSubmit(3, 2));
            (void)guest.post(ownTimelineSubmit(3, 3));
            (void)guest.post(resourceUnref(11));
            guest.kickControl();
            awaitCondition([&] { return renderer.submissions() == 1; });
            letTheDeviceLookAtTheFences(renderer);
            renderer.retireContext(3);
            awaitCondition([&] { return guest.controlUsed() == created + 5; });
            const auto events = renderer.events();
            require(renderer.submissions() == 3, "the commands did not run once each");
            require(position(events, "unref 11") > position(events, "submit 3", 2) &&
                        position(events, "unref 11") < events.size(),
                    "the resource was released ahead of a command of the context that holds it");
        },
        [](GpuGuest& guest, std::uint16_t& created) {
            (void)guest.post(resourceCreate3d(3, 11));
            ++created;
        });
}

/* The release of the resource the scanout shows ends the picture, so it
 * waits behind a change of the scanout that came before it: the picture is
 * not blanked, for as long as the change waits, ahead of the change that
 * replaces it.
 * Mutant: the release of a resource never orders itself by the scanout. */
void theReleaseOfTheResourceOnTheScanoutWaitsBehindTheChangeBeforeIt()
{
    const std::array<std::uint32_t, 1> contexts {3};
    auto display = std::make_shared<ClearCountingDisplay>();
    withParkingOptions(
        BusyContextParking {.fenceLimit = holdsBeforeParking},
        DeferredFences::maximumFenceWait,
        contexts,
        [&](auto& renderer, auto& guest, auto created) {
            const auto blanked = display->clears();
            (void)guest.post(ownTimelineSubmit(3, 1));
            (void)guest.post(contextAttachResource(3, 12));
            const auto change = guest.post(setScanout(12));
            const auto release = guest.post(resourceUnref(11));
            guest.kickControl();
            awaitCondition([&] { return renderer.submissions() == 1; });
            letTheDeviceLookAtTheFences(renderer);
            require(guest.controlUsed() == created,
                    "the release of the resource on the scanout ran ahead of the change that "
                    "waited");
            require(display->clears() == blanked,
                    "the picture was blanked ahead of the change of the scanout");
            renderer.retireContext(3);
            awaitCondition([&] { return guest.controlUsed() == created + 4; });
            require(answeredAt(guest, release) > answeredAt(guest, change),
                    "the release was answered before the change of the scanout");
        },
        [&](GpuGuest& guest, std::uint16_t& created) {
            (void)guest.post(resourceCreate3d(3, 11));
            (void)guest.post(resourceCreate3d(3, 12));
            const auto shown = guest.post(setScanout(11));
            created = static_cast<std::uint16_t>(created + 3);
            guest.kickControl();
            awaitCondition([&] { return guest.controlUsed() == created; });
            require(guest.responseType(shown) == GpuResponse::okNoData,
                    "the resource was not put on the scanout");
        },
        display);
}

/* The host-visible aperture is one thing for every resource that is mapped
 * in it, so a mapping waits behind the unmapping of another resource that
 * came before it and waits.
 * Mutant: a mapping and an unmapping order themselves by their resource
 * alone. */
void aMappingWaitsBehindTheEarlierUnmappingOfAnotherResource()
{
    whileTheCreationOfAResourceWaits(
        {resourceCommand(GpuCommand::resourceUnmapBlob, 40), resourceMapBlob(41)},
        [](auto& renderer, auto& guest, auto created, const auto& numbers) {
            require(guest.controlUsed() == created,
                    "a mapping ran ahead of the unmapping before it that waited");
            renderer.retireContext(3);
            awaitCondition([&] { return guest.controlUsed() == created + 5; });
            require(answeredAt(guest, numbers[4]) > answeredAt(guest, numbers[3]),
                    "a mapping was answered before the unmapping before it");
        });
}

/* A request that carries a fence on the device's timeline is not kept, and
 * is not left at the head of the ring while the contexts it waits behind
 * hold their fences: every context that has requests waiting is released, so
 * that what is in front of it runs, though it waits behind another context's
 * request through a resource they share.
 * Mutant: only the contexts the request names are released. */
void aDeviceTimelineRequestBehindAnotherContextsRequestDoesNotStallTheRing()
{
    const std::array<std::uint32_t, 2> contexts {3, 4};
    withParking(holdsBeforeParking, contexts, [](auto& renderer, auto& guest, auto created) {
        (void)guest.post(ownTimelineSubmit(3, 1));
        (void)guest.post(resourceCreate3d(3, 40));
        (void)guest.post(withFence(transferHost3d(GpuCommand::transferToHost3d, 4, 40), 9));
        (void)guest.post(resourceUnref(42));
        guest.kickControl();
        awaitCondition([&] { return renderer.submissions() == 1; });
        awaitCondition([&] { return guest.controlUsed() == created + 3; });
        require(renderer.submissions() == 1);
    });
}

/* A context over its share of requests is let run, and the contexts it
 * waits behind with it, so that what it had kept does not stay at the head
 * of the ring behind the requests of another context for the wait.
 * Mutant: only the context over its share is released. */
void aContextOverItsShareBehindAnotherContextDoesNotStallTheRing()
{
    const std::array<std::uint32_t, 2> contexts {3, 4};
    const BusyContextParking parking {.fenceLimit = holdsBeforeParking, .contextRequests = 2};
    withParkingOptions(
        parking, DeferredFences::maximumFenceWait, contexts, [](auto& renderer, auto& guest, auto created) {
            (void)guest.post(ownTimelineSubmit(3, 1));
            (void)guest.post(resourceCreate3d(3, 40));
            (void)guest.post(contextAttachResource(4, 40));
            (void)guest.post(ownTimelineSubmit(4, 2));
            (void)guest.post(ownTimelineSubmit(4, 3));
            (void)guest.post(resourceUnref(42));
            guest.kickControl();
            /* The creation, the attachment and the release of what is not
             * kept are answered; the submissions are answered at their fences. */
            awaitCondition([&] { return guest.controlUsed() == created + 3; });
            letTheDeviceLookAtTheFences(renderer);
            require(guest.controlUsed() == created + 3 && renderer.submissions() == 2,
                    "the requests of the context over its share did not run in order, once");
            renderer.retireContext(3);
            renderer.retireContext(4);
            awaitCondition([&] { return guest.controlUsed() == created + 6; });
            require(renderer.submissions() == 3,
                    "the request that waited for the fences of its context did not run");
        });
}

/* A request that names a context the guest never made is not remembered
 * when its fence lets the contexts through: a context made later with that
 * number is kept from the host's driver like any other.
 * Mutant: the contexts a request names are all remembered as released. */
void aContextNumberNamedBeforeItWasMadeIsNotRememberedAsReleased()
{
    const std::array<std::uint32_t, 1> contexts {3};
    withParking(holdsBeforeParking, contexts, [](auto& renderer, auto& guest, auto created) {
        (void)guest.post(ownTimelineSubmit(3, 1));
        (void)guest.post(resourceCreate3d(3, 40));
        (void)guest.post(withFence(transferHost3d(GpuCommand::transferToHost3d, 9, 40), 9));
        guest.kickControl();
        awaitCondition([&] { return renderer.submissions() == 1; });
        letTheDeviceLookAtTheFences(renderer);
        renderer.retireContext(3);
        awaitCondition([&] { return guest.controlUsed() == created + 3; });

        (void)guest.post(contextCreate(9));
        (void)guest.post(ownTimelineSubmit(9, 10));
        (void)guest.post(ownTimelineSubmit(9, 11));
        guest.kickControl();
        awaitCondition([&] { return renderer.submissions() >= 2; });
        letTheDeviceLookAtTheFences(renderer);
        require(eventsStarting(renderer, "submit") ==
                    std::vector<std::string>({"submit 3", "submit 9"}),
                "a context made after its number was named was not kept from the host's "
                "driver");
    });
}

/* A context that was let run is kept again once its fences are gone: the
 * limit is for what it has in flight, and a context with nothing in flight
 * has none of that to be let off.
 * Mutant: a context that was let run stays let run until it is destroyed. */
void aContextThatWasLetRunIsKeptAgainOnceItsFencesAreGone()
{
    const std::array<std::uint32_t, 2> contexts {3, 4};
    const BusyContextParking parking {.fenceLimit = holdsBeforeParking, .contextRequests = 1};
    withParkingOptions(
        parking, DeferredFences::maximumFenceWait, contexts, [](auto& renderer, auto& guest, auto created) {
            (void)guest.post(ownTimelineSubmit(3, 1));
            (void)guest.post(ownTimelineSubmit(3, 2));
            (void)guest.post(ownTimelineSubmit(3, 3));
            guest.kickControl();
            awaitCondition([&] { return renderer.submissions() == 3; });
            renderer.retireContext(3);
            awaitCondition([&] { return guest.controlUsed() == created + 3; });

            renderer.holdRing(3, 0);
            (void)guest.post(ownTimelineSubmit(3, 4));
            (void)guest.post(ownTimelineSubmit(3, 5));
            (void)guest.post(unfencedSubmit(4));
            guest.kickControl();
            awaitCondition([&] { return renderer.submissions() >= 5; });
            letTheDeviceLookAtTheFences(renderer);
            require(eventsStarting(renderer, "submit") ==
                        std::vector<std::string>(
                            {"submit 3", "submit 3", "submit 3", "submit 3", "submit 4"}),
                    "a context that was let run was not kept again after its fences retired");
            renderer.releaseRing(3, 0);
        });
}

/* The release of a resource that a change of the scanout, which waits, will
 * put on the scanout is ordered by the scanout as well: the live scanout is
 * not that resource yet, but by the time the release runs it is, and the
 * release then blanks it, ahead of the later change that replaces it and
 * waits for another context. The picture stays up until that change is made.
 * Mutant: the release of a resource orders itself by the scanout only when
 * the scanout shows the resource now. */
void theReleaseOfTheResourceAKeptChangeWillShowWaitsBehindTheChangeAfterIt()
{
    const std::array<std::uint32_t, 2> contexts {3, 4};
    auto display = std::make_shared<ClearCountingDisplay>();
    withParkingOptions(
        BusyContextParking {.fenceLimit = holdsBeforeParking},
        DeferredFences::maximumFenceWait,
        contexts,
        [&](auto& renderer, auto& guest, auto created) {
            /* The two context creations are answered: their slots are free. */
            guest.reuseAnsweredSlots();
            const auto blanked = display->clears();
            (void)guest.post(ownTimelineSubmit(3, 1));
            (void)guest.post(ownTimelineSubmit(4, 2));
            (void)guest.post(resourceCreate3d(3, 11));
            (void)guest.post(resourceCreate3d(4, 12));
            const auto first = guest.post(setScanout(11));
            const auto second = guest.post(setScanout(12));
            const auto release = guest.post(resourceUnref(11));
            guest.kickControl();
            awaitCondition([&] { return renderer.submissions() == 2; });
            letTheDeviceLookAtTheFences(renderer);
            require(guest.controlUsed() == created,
                    "a request ran while the contexts it waits for held their fences");

            renderer.retireContext(3);
            awaitCondition([&] {
                return answeredAt(guest, first, created) < guest.controlUsed();
            });
            letTheDeviceLookAtTheFences(renderer);
            require(answeredAt(guest, release, created) == guest.controlUsed(),
                    "the release ran while the change of the scanout after it waited");
            require(display->clears() == blanked,
                    "the picture was blanked ahead of the change of the scanout that waited");

            renderer.retireContext(4);
            awaitCondition([&] { return guest.controlUsed() == created + 7; });
            require(answeredAt(guest, release, created) > answeredAt(guest, second, created),
                    "the release was answered before the change of the scanout before it");
            require(display->clears() == blanked,
                    "the picture was blanked by the release of a resource it no longer showed");
        },
        {},
        display);
}

/* The release of a blob that a mapping, which waits, will put in the aperture
 * is ordered by the aperture as well: the blob is not mapped yet, but by the
 * time the release runs it is, and a mapping of another blob that follows it
 * must not run first, at the offset the release frees. The mapping waits for
 * one context and the release for another as well.
 * Mutant: the release of a resource orders itself by the aperture only when
 * the resource is mapped now. */
void theReleaseOfTheBlobAKeptMappingWillMapWaitsBehindTheMappingAfterIt()
{
    const std::array<std::uint32_t, 2> contexts {3, 4};
    withParking(
        holdsBeforeParking,
        contexts,
        [](auto& renderer, auto& guest, auto created) {
            guest.reuseAnsweredSlots();
            (void)guest.post(ownTimelineSubmit(3, 1));
            (void)guest.post(ownTimelineSubmit(4, 2));
            (void)guest.post(contextAttachResource(4, 50));
            const auto first = guest.post(resourceMapBlob(50));
            (void)guest.post(ownTimelineSubmit(3, 3));
            const auto release = guest.post(resourceUnref(50));
            const auto second = guest.post(resourceMapBlob(51));
            guest.kickControl();
            awaitCondition([&] { return renderer.submissions() == 2; });
            letTheDeviceLookAtTheFences(renderer);
            require(guest.controlUsed() == created,
                    "a request ran while the contexts it waits for held their fences");

            renderer.retireContext(4);
            awaitCondition([&] {
                return answeredAt(guest, first, created) < guest.controlUsed();
            });
            std::this_thread::sleep_for(std::chrono::milliseconds {300});
            require(answeredAt(guest, second, created) == guest.controlUsed(),
                    "a mapping ran ahead of the release before it, which waited");

            renderer.retireContext(3);
            awaitCondition([&] { return guest.controlUsed() == created + 7; });
            require(answeredAt(guest, second, created) > answeredAt(guest, release, created),
                    "a mapping was answered before the release before it");
        },
        [](GpuGuest& guest, std::uint16_t& created) {
            (void)guest.post(resourceCreateBlob(3, 50));
            ++created;
        });
}

/* What the server keeps for a device that parks is bounded in bytes, and a
 * request that would pass the bound is not left at the head of the ring
 * while the contexts that wait hold their fences: the device releases them,
 * what waits runs in the order it was sent, and the request is let through
 * after it. Two contexts keep requests of the largest size a request may
 * have, each within the context's own bound (set above the server's), and
 * together they pass the server's.
 * Mutant: the device does nothing when the server's bounds ask it to drain. */
void theBoundsOfTheServerReleaseTheContextsThatWait()
{
    constexpr std::uint64_t largeGuestBase = 0x10'0000;
    constexpr std::size_t large = maximumVhostUserMessagePayload;
    constexpr std::size_t requests = 4;
    const ScratchBacking memory {memoryBackingName, requests * large};
    void* const mapped = ::mmap(
        nullptr, requests * large, PROT_READ | PROT_WRITE, MAP_SHARED, memory.descriptor(), 0);
    require(mapped != MAP_FAILED, "mmap");
    /* A, B, C and D: contexts 3, 4, 3 and 4. */
    for (std::size_t request = 0; request < requests; ++request) {
        protocol::GpuSubmit3d submit {};
        submit.header.type = static_cast<std::uint32_t>(GpuCommand::submit3d);
        submit.header.contextId = static_cast<std::uint32_t>(3U + request % 2U);
        submit.size = static_cast<std::uint32_t>(large - sizeof(submit));
        std::memcpy(static_cast<std::uint8_t*>(mapped) + request * large, &submit, sizeof(submit));
    }
    require(::munmap(mapped, requests * large) == 0);

    const std::array<std::uint32_t, 2> contexts {3, 4};
    /* A context may keep more than the server does, so that the bound that
     * releases them is the server's. */
    withParkingOptions(
        BusyContextParking {.fenceLimit = holdsBeforeParking, .contextBytes = std::size_t {8} << 20U},
        DeferredFences::maximumFenceWait,
        contexts,
        [&](auto& renderer, auto& guest, auto created) {
            (void)guest.place(ownTimelineSubmit(3, 1));
            std::array<std::size_t, requests> numbers {};
            numbers[0] = guest.placeAt(largeGuestBase, static_cast<std::uint32_t>(large));
            (void)guest.place(ownTimelineSubmit(4, 2));
            for (std::size_t request = 1; request < requests; ++request) {
                numbers[request] = guest.placeAt(
                    largeGuestBase + request * large, static_cast<std::uint32_t>(large));
            }
            guest.publishControl();
            guest.kickControl();
            /* A, B and C are kept and D passes the bound: with no fence
             * retired, all four have run and been answered. */
            awaitCondition([&] { return guest.controlUsed() == created + requests; });
            auto submits = eventsStarting(renderer, "submit");
            std::sort(submits.begin(), submits.end());
            require(submits == std::vector<std::string>(
                                   {"submit 3", "submit 3", "submit 3", "submit 4", "submit 4",
                                    "submit 4"}),
                    "the requests that waited did not run, once each");
            /* Each context's requests were answered in the order they were
             * sent; the two contexts' are not ordered by one another. */
            require(answeredAt(guest, numbers[0], created) < answeredAt(guest, numbers[2], created) &&
                        answeredAt(guest, numbers[1], created) <
                            answeredAt(guest, numbers[3], created) &&
                        answeredAt(guest, numbers[3], created) < guest.controlUsed(),
                    "the requests of a context were not answered in the order they were sent");
            renderer.retireContext(3);
            renderer.retireContext(4);
            awaitCondition([&] { return guest.controlUsed() == created + requests + 2U; });
        },
        {},
        std::make_shared<PlainDisplay>(),
        GpuGuest::ExtraMemory {memory.descriptor(), largeGuestBase, requests * large});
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
        {"under-the-limit-never-parked", aContextUnderTheLimitIsNeverParked},
        {"busy-context-waits", aBusyContextWaitsAndTheOthersRun},
        {"released-by-own-fences", aContextIsReleasedByItsOwnFencesOnly},
        {"resource-of-a-waiting-context", aCommandNamingAWaitingContextsResourceWaitsBehindIt},
        {"resource-of-an-idle-context", aCommandNamingAnIdleContextsResourceRunsAtOnce},
        {"destroy-waits", aContextIsDestroyedAfterTheCommandsThatWait},
        {"waits-behind-after-retire", aCommandWaitsBehindTheOnesBeforeItWhenTheFencesHaveRetired},
        {"destroy-waits-after-retire", aContextIsDestroyedBehindTheCommandsThatWaitWhenTheFencesHaveRetired},
        {"reset-drops", aResetDropsTheCommandsThatWait},
        {"device-timeline-runs", aDeviceTimelineCommandOfABusyContextRunsInsteadOfStallingTheRing},
        {"compile-hold-under-bound", aDeviceTimelineCommandOfACompilingContextIsHeldUnderTheBound},
        {"compile-hold-bound-over", aHeldDeviceTimelineCommandRunsWhenTheBoundIsOver},
        {"compile-hold-compile-ends", aHeldDeviceTimelineCommandRunsWhenTheCompileEnds},
        {"compile-stuck-not-compiling", aDeviceTimelineCommandOfAStuckContextThatIsNotCompilingRuns},
        {"compile-idle-context", aDeviceTimelineCommandOfAnIdleContextIsNotHeldInACompile},
        {"compile-idle-behind-waiting", aDeviceTimelineCommandOfAnIdleContextBehindAWaitingRequestIsNotHeld},
        {"compile-counted-once", aHeldDeviceTimelineCommandBehindWaitingRequestsIsCountedOnce},
        {"parked-counted", aParkedRequestIsCounted},
        {"device-timeline-after-waiting", aDeviceTimelineCommandRunsAfterTheOnesThatWaitWithoutTheFences},
        {"key-statements", everyCommandStatesItsKeys},
        {"resource-key-every-command", everyCommandThatNamesAResourceWaitsBehindTheOneBeforeIt},
        {"scanout-key", whatChangesTheScanoutWaitsBehindTheEarlierChange},
        {"unrelated-runs", whatDoesNotTouchWhatWaitsRunsAtOnce},
        {"scanout-not-held-by-holders", aScanoutChangeDoesNotWaitForTheContextThatHoldsItsResource},
        {"venus-never-waits", aVenusContextIsNeverKeptWaiting},
        {"cursor-never-waits", aCursorCommandOfABusyContextIsNeverKeptWaiting},
        {"reused-id-venus", aReusedContextNumberThatIsVenusNowStaysInOrder},
        {"over-requests-runs", aContextOverItsRequestsRunsInsteadOfWaiting},
        {"over-bytes-runs", aContextOverItsBytesRunsInsteadOfWaiting},
        {"never-signals-wait", aContextThatNeverSignalsHoldsTheCompositorForTheWaitOnly},
        {"attach-kept-then-commands", aResourceAttachedByAKeptCommandIsHeldForTheCommandsAfterIt},
        {"unref-scanout-waits", theReleaseOfTheResourceOnTheScanoutWaitsBehindTheChangeBeforeIt},
        {"aperture-key", aMappingWaitsBehindTheEarlierUnmappingOfAnotherResource},
        {"device-timeline-behind-another-context", aDeviceTimelineRequestBehindAnotherContextsRequestDoesNotStallTheRing},
        {"over-share-behind-another-context", aContextOverItsShareBehindAnotherContextDoesNotStallTheRing},
        {"unmade-context-not-remembered", aContextNumberNamedBeforeItWasMadeIsNotRememberedAsReleased},
        {"released-kept-again", aContextThatWasLetRunIsKeptAgainOnceItsFencesAreGone},
        {"unref-behind-parked-scanout-flip", theReleaseOfTheResourceAKeptChangeWillShowWaitsBehindTheChangeAfterIt},
        {"map-behind-parked-map-and-unref", theReleaseOfTheBlobAKeptMappingWillMapWaitsBehindTheMappingAfterIt},
        {"global-cap-releases-gpu-device", theBoundsOfTheServerReleaseTheContextsThatWait},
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
    std::puts("gpu park busy context ok");
    return 0;
}
