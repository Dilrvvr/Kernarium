// SPDX-License-Identifier: GPL-2.0-or-later
// A guest's suspend with a fenced command still on the host. The guest
// suspends by disabling its two rings and resumes by enabling them; the
// production Virtio-GPU device behind the production transport, on a renderer
// whose fences the test retires, must keep its contexts through the suspend:
// the fenced command answers once, at the ring's enable or when its fence
// retires after it, and the command queued behind it runs against the context
// it was sent for. A guest that does not come back resets the device, and
// nothing is written to a ring it never enabled again.
#include "fence_holding_gpu.hpp"

#include <cstdio>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace uml::gpu::testing {
namespace {

constexpr std::uint32_t contextId = 3;
constexpr std::uint64_t fenceId = 7;

/* The service's state once the guest's context has a fenced command on the
 * host and another behind it, in the ring: the fence is busy. */
struct Session {
    FenceHoldingRenderer& renderer;
    GpuGuest& guest;
    int socket;
    std::size_t submit;
    std::size_t destroy;
};

/* Runs `body` on a connection whose guest created a context, queued a fenced
 * submission and a context destroy behind it, and has them held by the
 * device. `afterEnd` runs once the connection has ended. */
void withHeldFence(
    const std::function<void(const Session&)>& body,
    const std::function<void(const Session&)>& afterEnd = {})
{
    FenceHoldingRenderer renderer;
    auto server = makeGpuVhostUserServerOnDependencies(
        std::make_shared<PlainDisplay>(), renderer);
    std::optional<GpuGuest> guest;
    std::size_t submit = 0;
    std::size_t destroy = 0;

    withServerConnection(*server, [&](int socket) {
        guest.emplace(socket, true);
        const auto create = guest->post(contextCreate(contextId));
        guest->kickControl();
        awaitCondition([&] { return guest->controlUsed() == 1; });
        require(guest->responseType(create) == GpuResponse::okNoData);

        submit = guest->post(fencedSubmit(contextId, fenceId));
        destroy = guest->post(contextDestroy(contextId));
        guest->kickControl();
        awaitCondition([&] { return renderer.submissions() == 1; });
        /* The server has taken the submission once a message sent after it
         * is answered. */
        settle(socket);
        require(guest->controlUsed() == 1, "the fenced command answered before its fence retired");
        guest->takeCalls();
        body({renderer, *guest, socket, submit, destroy});
    });
    if (afterEnd)
        afterEnd({renderer, *guest, -1, submit, destroy});
}

void requireFenceAnsweredOnce(const Session& session)
{
    const auto& guest = session.guest;
    require(guest.controlUsed() == 3, "the ring did not carry the fence's answer and the destroy's");
    require(guest.controlUsedHead(1) == 2U * session.submit &&
                guest.controlUsedHead(2) == 2U * session.destroy,
            "the answers came in another order");
    const auto fence = guest.responseTo(session.submit);
    require(fence.type == static_cast<std::uint32_t>(GpuResponse::okNoData) &&
                (fence.flags & protocol::gpuFlagFence) != 0 && fence.fenceId == fenceId,
            "the fenced command's answer is not its fence's");
    require(guest.responseType(session.destroy) == GpuResponse::okNoData,
            "the command behind the fence did not find its context");
}

/* The guest suspends and wakes: the fence retires while the rings are
 * disabled, or after they are enabled again. Either way the device keeps its
 * context, the fence's answer reaches the guest once, at the enable or at the
 * retirement, and the command behind it runs and finds its context. */
void aSuspendKeepsTheContextAndAnswersTheFence(bool retiresWhileDisabled)
{
    withHeldFence([&](const Session& session) {
        auto& renderer = session.renderer;
        auto& guest = session.guest;
        const int socket = session.socket;
        const auto resets = renderer.fenceStateResets();
        const auto reads = renderer.retirementsRead();

        guest.enableRings(false);
        require(renderer.contextsDestroyed() == 0 && renderer.fenceStateResets() == resets,
                "the ring disable reset the device");
        if (retiresWhileDisabled) {
            renderer.retireFences();
            awaitCondition([&] { return renderer.retirementsRead() > reads; });
            /* The server has handled the retirement once a message sent
             * after it is answered. */
            settle(socket);
            require(guest.controlUsed() == 1, "a used ring was written while its ring was disabled");
            require(!guest.called(), "the guest was called while its rings were disabled");
        }

        guest.enableRings(true);
        if (retiresWhileDisabled) {
            require(guest.controlUsed() == 3, "the held answer and the queued command did not follow the enable");
        } else {
            require(guest.controlUsed() == 1, "the command behind a busy fence ran");
            renderer.retireFences();
            awaitCondition([&] { return guest.controlUsed() == 3; });
        }
        requireFenceAnsweredOnce(session);
        require(renderer.contextsDestroyed() == 1 && renderer.fenceStateResets() == resets,
                "the suspend reset the device");
        /* No further answer comes for the fence. */
        settle(socket);
        require(guest.controlUsed() == 3);
    });
}

/* A guest that never enables its rings again resets the device once its
 * driver ends, with the fence retired or not, and nothing is written to the
 * rings it left disabled. */
void aTeardownResetsTheDeviceAndWritesNothing(bool retiresBeforeTheEnd)
{
    withHeldFence([&](const Session& session) {
        auto& renderer = session.renderer;
        auto& guest = session.guest;
        const int socket = session.socket;
        const auto resets = renderer.fenceStateResets();
        const auto reads = renderer.retirementsRead();

        guest.enableRings(false);
        if (retiresBeforeTheEnd) {
            renderer.retireFences();
            awaitCondition([&] { return renderer.retirementsRead() > reads; });
        }
        (void)getFeatures(socket);
        require(renderer.contextsDestroyed() == 1 && renderer.fenceStateResets() == resets + 1,
                "the features request after the disables did not reset the device");
        renderer.retireFences();
        settle(socket);
        require(guest.controlUsed() == 1, "an answer was written to a ring the guest retired");
        require(!guest.called(), "the guest was called after its driver ended");
    });
}

/* A guest that is gone for good, whose connection ends with its rings
 * disabled, leaves the device reset. */
void theEndOfTheConnectionResetsTheDevice()
{
    withHeldFence(
        [&](const Session& session) {
            session.guest.enableRings(false);
            require(session.renderer.contextsDestroyed() == 0);
        },
        [&](const Session& session) {
            require(session.renderer.contextsDestroyed() == 1 &&
                        session.renderer.fenceStateResets() >= 1,
                    "the end of the connection did not reset the device");
            require(session.guest.controlUsed() == 1,
                    "an answer was written to a ring the guest never enabled again");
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
        {"retires-while-disabled", [] { aSuspendKeepsTheContextAndAnswersTheFence(true); }},
        {"retires-after-enable", [] { aSuspendKeepsTheContextAndAnswersTheFence(false); }},
        {"teardown-fence-busy", [] { aTeardownResetsTheDeviceAndWritesNothing(false); }},
        {"teardown-fence-retired", [] { aTeardownResetsTheDeviceAndWritesNothing(true); }},
        {"connection-end", theEndOfTheConnectionResetsTheDevice},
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
    std::puts("gpu suspend held fence ok");
    return 0;
}
