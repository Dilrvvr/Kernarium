// SPDX-License-Identifier: GPL-2.0-or-later
// A Virgl context that has several commands in flight on the host is kept
// from handing it more: what the guest sends for it waits in the server, in
// order, until its fences retire, and the requests of every other context are
// read meanwhile. The production Virtio-GPU device behind the production
// transport, on a renderer whose fences the test retires one context at a
// time, with the limit the test names.
#include "held_gate_support.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace uml::gpu::testing {
namespace {

/* How many fences a context holds before its next command waits. */
constexpr std::size_t holdsBeforeParking = 1;

/* Runs `body` on a connection to the device whose context limit is
 * `limit`, once the guest has created the Virgl contexts `contexts`. */
void withParking(
    std::size_t limit,
    std::span<const std::uint32_t> contexts,
    const std::function<void(FenceHoldingRenderer&, GpuGuest&, std::uint16_t)>& body,
    const std::function<void(GpuGuest&, std::uint16_t&)>& setup = {})
{
    FenceHoldingRenderer renderer;
    renderer.setCreationsSucceed(true);
    auto server = makeGpuVhostUserServerOnDependencies(
        std::make_shared<PlainDisplay>(), renderer, 0, limit);
    std::optional<GpuGuest> guest;
    withServerConnection(*server, [&](int socket) {
        guest.emplace(socket, true);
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

/* A command on the device's timeline of a context that would wait stays in
 * its ring instead, where the commands behind it are not read either, and
 * runs at once when the fences retire: the device's timeline answers in order
 * across the contexts, so such a command cannot be moved behind others.
 * Mutant: the command is kept in the server, and the one behind it runs ahead
 * of it. */
void aDeviceTimelineCommandOfABusyContextStaysInItsRing()
{
    const std::array<std::uint32_t, 2> contexts {3, 4};
    withParking(holdsBeforeParking, contexts, [](auto& renderer, auto& guest, auto created) {
        (void)guest.post(ownTimelineSubmit(3, 1));
        (void)guest.post(fencedSubmit(3, 2));
        (void)guest.post(unfencedSubmit(4));
        guest.kickControl();
        awaitCondition([&] { return renderer.submissions() == 1; });
        letTheDeviceLookAtTheFences(renderer);
        require(renderer.submissions() == 1 && guest.controlUsed() == created,
                "a command of the busy context ran, or the one behind it was read");

        renderer.retireContext(3);
        awaitCondition([&] { return guest.controlUsed() == created + 3; });
        require(eventsStarting(renderer, "submit") ==
                    std::vector<std::string>({"submit 3", "submit 3", "submit 4"}),
                "the commands did not run in the order they were sent");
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
        {"under-the-limit-never-parked", aContextUnderTheLimitIsNeverParked},
        {"busy-context-waits", aBusyContextWaitsAndTheOthersRun},
        {"released-by-own-fences", aContextIsReleasedByItsOwnFencesOnly},
        {"resource-of-a-waiting-context", aCommandNamingAWaitingContextsResourceWaitsBehindIt},
        {"resource-of-an-idle-context", aCommandNamingAnIdleContextsResourceRunsAtOnce},
        {"destroy-waits", aContextIsDestroyedAfterTheCommandsThatWait},
        {"waits-behind-after-retire", aCommandWaitsBehindTheOnesBeforeItWhenTheFencesHaveRetired},
        {"destroy-waits-after-retire", aContextIsDestroyedBehindTheCommandsThatWaitWhenTheFencesHaveRetired},
        {"reset-drops", aResetDropsTheCommandsThatWait},
        {"device-timeline-stays-in-ring", aDeviceTimelineCommandOfABusyContextStaysInItsRing},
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
