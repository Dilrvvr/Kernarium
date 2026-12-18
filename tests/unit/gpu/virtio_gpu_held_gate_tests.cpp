// SPDX-License-Identifier: GPL-2.0-or-later
// What a closed request gate does to a guest's Virtio-GPU commands: the
// production device behind the production transport, on a renderer whose
// fences the test retires, with the gate the runtime closes while the
// application is in the background and the guest keeps running (Andarium's
// Keep media playing).
//
// A guest thread that waits for the answer to a command (glFinish on a fence,
// the teardown of a rendering context) waits for the return to the foreground
// unless the device answers while the gate is closed, so a command that needs
// nothing of the host's GPU is answered at once, and what the host would have
// done for it runs when the gate opens (the spool, virtio_gpu_held_spool_tests.cpp
// for what it keeps). What needs the host's GPU or its data stays in its ring.
// Every row counts what the renderer was asked while the gate was closed: it
// is nothing.
//
// The last rows are the device's own work, which the gate holds as it holds
// the guest's requests, and the debug log of what the gate held
// (`UML_GPU_HELD_REQUEST_LOG`).
#include "held_gate_support.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <string>
#include <thread>

#include <fcntl.h>
#include <poll.h>
#include <sys/stat.h>
#include <unistd.h>

namespace uml::gpu::testing {
namespace {

using Events = std::vector<std::string>;

const HeldSetup creationsSucceed {
    .renderer = [](FenceHoldingRenderer& renderer) { renderer.setCreationsSucceed(true); },
    .beforeHold = {},
};

/* The contexts of "another app" for the rows below, made before the gate
 * closes. */
HeldSetup withOtherContexts()
{
    HeldSetup setup = creationsSucceed;
    setup.beforeHold = [](OpenGate& open) {
        (void)sendOpen(open, contextCreate(otherContextA));
        (void)sendOpen(open, contextCreate(otherContextB));
    };
    return setup;
}

/* An inline write into a buffer, which reads the guest's pages, is a request
 * that stays parked however much else the device learns to keep. */
[[nodiscard]] std::vector<std::uint8_t> parkedSubmit(std::uint32_t context)
{
    return submitOf(context, 0, {virglCommand(8, 0), virglCommand(9, 0)});
}

/* A fenced SUBMIT_3D with no commands in it asks the host for nothing but the
 * fence. It is answered while the gate is closed, with its fence, so that the
 * guest thread that waits for the fence goes on; the submission runs when the
 * gate opens, without the fence, which the guest has had.
 * Mutant: the device does not answer while held (the server's held branch
 * calls no device hook). */
void anEmptyFencedSubmitIsAnsweredWhileHeld()
{
    withClosedGate([](Held& held) {
        const auto submit = send(held, fencedEmptySubmit(heldContextId, heldFenceId));
        requireAnsweredWithoutTheGpu(held, 1,
            "an empty fenced SUBMIT_3D was not answered while the gate was closed");
        const auto answer = held.guest.responseTo(submit);
        require(answer.type == static_cast<std::uint32_t>(GpuResponse::okNoData) &&
                    (answer.flags & protocol::gpuFlagFence) != 0 && answer.fenceId == heldFenceId,
                "the answer is not the submission's fence's");
        require(held.renderer.submissions() == 0 && held.renderer.fencesCreated() == 0);
        held.gate.release();
        awaitCondition([&] { return held.renderer.submissions() == 1; });
        settle(held.socket);
        require(held.answered() == 1, "the submission was answered again when it ran");
        require(held.renderer.fencesCreated() == 0,
                "the submission that ran carried the fence the guest had already been answered");
        require(held.events() == Events {"submit 3"});
    });
}

/* The same for a fenced SUBMIT_3D of one command that makes the host do
 * nothing (a NOP word), which a guest sends to order its fence after a
 * context's earlier commands. */
void aSyncOnlyFencedSubmitIsAnsweredWhileHeld()
{
    withClosedGate([](Held& held) {
        const auto submit = send(held, fencedSubmit(heldContextId, heldFenceId));
        requireAnsweredWithoutTheGpu(held, 1,
            "a sync-only fenced SUBMIT_3D was not answered while the gate was closed");
        require(held.guest.responseTo(submit).fenceId == heldFenceId);
        held.gate.release();
        awaitCondition([&] { return held.renderer.submissions() == 1; });
        require(held.renderer.fencesCreated() == 0);
    });
}

/* The teardown of a context's resource and of the context are answered while
 * the gate is closed, and run in the order they were sent when it opens: the
 * thread that destroyed a rendering context does not wait for the
 * foreground. */
void aTeardownIsAnsweredWhileHeld()
{
    HeldSetup setup = creationsSucceed;
    setup.beforeHold = [](OpenGate& open) {
        (void)sendOpen(open, resourceCreate3d(heldContextId, 9));
        (void)sendOpen(open, contextAttachResource(heldContextId, 9));
    };
    withClosedGate([](Held& held) {
        const auto detach = send(held, contextDetachResource(heldContextId, 9));
        const auto unref = send(held, resourceUnref(9));
        const auto destroy = send(held, contextDestroy(heldContextId));
        requireAnsweredWithoutTheGpu(held, 3,
            "a teardown command was not answered while the gate was closed");
        requireAnswersInOrder(held, {detach, unref, destroy});
        for (const auto number : {detach, unref, destroy})
            require(held.guest.responseType(number) == GpuResponse::okNoData);
        require(held.renderer.contextsDestroyed() == 0);
        held.gate.release();
        awaitCondition([&] { return held.renderer.contextsDestroyed() == 1; });
        settle(held.socket);
        require(held.answered() == 3, "a teardown command was answered again when it ran");
        require((held.events() == Events {"detachResource 3 9", "unref 9", "destroyContext 3"}),
                "the teardown did not run in the order it was sent");
    }, setup);
}

/* A request the device cannot answer while the gate is closed is taken out of
 * its ring, and the requests behind it that the device can answer are
 * answered: the creation of a resource, a draw, a sync and a teardown sent
 * after a transfer do not wait for it. They run, with the transfer in the
 * place it came in, when the gate opens, in the order they were sent, the
 * context still there for the submissions and the teardown last.
 * Mutant: the device does not park (the server leaves the transfer in its
 * ring with everything behind it, as before). */
void theRequestsBehindAParkedOneAreAnsweredAndRunInItsOrder()
{
    withClosedGate([](Held& held) {
        const auto transfer = send(held, transferHost3d(GpuCommand::transferToHost3d, heldContextId, 11));
        const auto create = send(held, resourceCreate3d(heldContextId, 11));
        const auto draw = send(held, fencedDraw(heldContextId, heldFenceId));
        const auto sync = send(held, fencedEmptySubmit(heldContextId, heldFenceId + 1));
        const auto destroy = send(held, contextDestroy(heldContextId));
        requireAnsweredWithoutTheGpu(held, 4,
            "the requests behind a parked one were not answered while the gate was closed");
        requireAnswersInOrder(held, {create, draw, sync, destroy});
        require(held.guest.responseTo(draw).fenceId == heldFenceId &&
                    held.guest.responseTo(sync).fenceId == heldFenceId + 1,
                "the fences of the answered requests are not the requests'");
        held.renderer.retireFences();
        held.gate.release();
        awaitCondition([&] { return held.answered() == 5; });
        settle(held.socket);
        require(held.answered() == 5, "a request was answered twice");
        requireAnswersInOrder(held, {create, draw, sync, destroy, transfer});
        require(held.renderer.submissions() == 2 && held.renderer.contextsDestroyed() == 1);
        /* The transfer ran first, as it was sent first: the resource it names
         * did not exist yet, so it was refused and the renderer was not asked. */
        require(held.guest.responseType(transfer) == GpuResponse::errorInvalidResource,
                "the transfer did not run before the creation that was sent after it");
        require(held.guest.responseType(destroy) == GpuResponse::okNoData,
                "the teardown did not find its context once the gate opened");
    });
}

/* What a person's phone showed: a client's first requests of a new rendering
 * context (a PIPE_RESOURCE_CREATE submission, the blob that names it) wait
 * for the gate to open, as every request that makes something the device has
 * no record of does, and the glFinish of two other apps' render threads and a
 * teardown behind them are answered with their fences while the gate is
 * closed, with nothing asked of the renderer. Everything runs in the order it
 * was sent when the gate opens, and the pair is answered then.
 * Mutant: the device keeps the pipe resource and the blob. */
void aNewClientsFirstRequestsWaitAndTheGlFinishBehindThemIsAnswered()
{
    const auto text = captureStdout([] {
        withClosedGate([](Held& held) {
            const auto head = send(held, pipeResourceCreateSubmit(heldContextId, 30));
            const auto blob = send(held, resourceCreateBlob(heldContextId, 30, 30));
            const auto finishA = send(held, glFinishSubmit(otherContextA, heldFenceId));
            const auto finishB = send(held, glFinishSubmit(otherContextB, heldFenceId + 1));
            const auto endA = send(held, contextDestroy(otherContextA));
            requireAnsweredWithoutTheGpu(held, 3,
                "a request behind a new client's first requests was not answered while held, or they were");
            requireAnswersInOrder(held, {finishA, finishB, endA});
            require(held.guest.responseTo(finishA).fenceId == heldFenceId &&
                        held.guest.responseTo(finishB).fenceId == heldFenceId + 1 &&
                        (held.guest.responseTo(finishA).flags & protocol::gpuFlagFence) != 0,
                    "a glFinish was not answered with its fence");
            held.gate.release();
            awaitCondition([&] { return held.answered() == 5; });
            settle(held.socket);
            require(held.answered() == 5, "a request was answered twice");
            requireAnswersInOrder(held, {finishA, finishB, endA, head, blob});
            const auto events = held.events();
            std::string seen;
            for (const auto& event : events)
                seen += event + "; ";
            require((events == Events {
                        "submit 3", "createBlob 30", "submit 5", "submit 6", "destroyContext 5"}),
                    "the requests did not run in the order they were sent: " + seen);
        }, withOtherContexts());
    });
    require(text.find("held requests: waited=2 ") != std::string::npos,
            "the pair did not wait: " + text);
}

/* What the browser of a phone showed: another app's fenced submission waits
 * (a context's inline write, which reads the guest's pages), and a client's
 * first requests in another context arrive behind it: they wait too, and
 * nothing is answered while the gate is closed, so that the client does not
 * go on to draw for as long as the gate stays closed. Everything runs in the
 * order it was sent, and is answered, when the gate opens.
 * Mutant: the device keeps the pipe resource and the blob, which it answers
 * behind the parked submission although it carries no fence. */
void aNewClientsFirstRequestsWaitBehindAFencedParkedRequest()
{
    withClosedGate([](Held& held) {
        const auto head = send(held, submitOf(
            otherContextA, heldFenceId, {virglCommand(8, 0), virglCommand(9, 0)}));
        const auto made = send(held, pipeResourceCreateSubmit(otherContextB, 40));
        const auto blob = send(held, resourceCreateBlob(otherContextB, 40, 40));
        requireNoAnswer(held,
            "a fenced request, or a client's first requests behind it, was answered while held");
        require(held.events().empty(), "a request ran while the gate was closed");
        held.renderer.retireFences();
        held.gate.release();
        awaitCondition([&] { return held.answered() == 3; });
        settle(held.socket);
        require(held.answered() == 3, "a request was answered twice");
        /* The fenced one is answered when its fence retires, the others when
         * they run: each is answered once, and they ran as they were sent. */
        std::vector<std::size_t> answered;
        for (std::size_t position = 0; position < 3; ++position)
            answered.push_back(held.guest.controlUsedHead(held.answeredAtHold + position) / 2U);
        std::sort(answered.begin(), answered.end());
        require((answered == std::vector<std::size_t> {head, made, blob}),
                "a request was not answered once the gate opened");
        require(held.guest.responseTo(head).fenceId == heldFenceId,
                "the fenced request was not answered with its fence");
        const auto events = held.events();
        std::string seen;
        for (const auto& event : events)
            seen += event + "; ";
        require((events == Events {"submit 5", "fence 5", "submit 6", "createBlob 40"}),
                "the requests did not run in the order they were sent: " + seen);
    }, withOtherContexts());
}

/* A request that stays waiting (a readback is one) is taken out of its ring,
 * and the glFinish of two other apps' render threads and a teardown behind it
 * are answered with their fences while the gate is closed, with nothing asked
 * of the renderer. Everything runs in the order it was sent when the gate
 * opens.
 * Mutant: the device does not park. */
void aTeardownBehindAParkedRequestIsAnswered()
{
    withClosedGate([](Held& held) {
        const auto head = send(held, parkedSubmit(heldContextId));
        const auto readback = send(held, transferHost3d(GpuCommand::transferFromHost3d, heldContextId, 11));
        const auto finishA = send(held, glFinishSubmit(otherContextA, heldFenceId));
        const auto finishB = send(held, glFinishSubmit(otherContextB, heldFenceId + 1));
        const auto endA = send(held, contextDestroy(otherContextA));
        requireAnsweredWithoutTheGpu(held, 3,
            "a glFinish behind a parked request was not answered while the gate was closed");
        requireAnswersInOrder(held, {finishA, finishB, endA});
        require(held.guest.responseTo(finishA).fenceId == heldFenceId &&
                    held.guest.responseTo(finishB).fenceId == heldFenceId + 1 &&
                    (held.guest.responseTo(finishA).flags & protocol::gpuFlagFence) != 0,
                "a glFinish was not answered with its fence");
        held.gate.release();
        awaitCondition([&] { return held.answered() == 5; });
        settle(held.socket);
        require(held.answered() == 5, "a request was answered twice");
        requireAnswersInOrder(held, {finishA, finishB, endA, head, readback});
        require((held.events() == Events {"submit 3", "submit 5", "submit 6", "destroyContext 5"}),
                "the requests did not run in the order they were sent");
    }, withOtherContexts());
}

/* The limit that stays: a parked request that carries a fence holds the fences
 * of the requests after it, since the guest retires its fences in order and
 * an answer ahead of the parked one's would retire it too. A request after it
 * that carries none is answered.
 * Mutant: the device answers fenced requests behind a fenced parked one. */
void aFencedParkedRequestStillHoldsLaterFences()
{
    withClosedGate([](Held& held) {
        const auto readback = send(held, withFence(
            transferHost3d(GpuCommand::transferFromHost3d, heldContextId, 11), heldFenceId));
        const auto finish = send(held, glFinishSubmit(heldContextId, heldFenceId + 1));
        const auto state = send(held, submitOf(heldContextId, 0, {virglCommand(8, 0)}));
        requireAnsweredWithoutTheGpu(held, 1,
            "a request with no fence was not answered behind a fenced parked one");
        require(held.guest.controlUsedHead(held.answeredAtHold) == 2U * state);
        held.renderer.retireFences();
        held.gate.release();
        awaitCondition([&] { return held.answered() == 3; });
        settle(held.socket);
        requireAnswersInOrder(held, {state, readback, finish});
        require(held.guest.responseTo(readback).fenceId == heldFenceId &&
                    held.guest.responseTo(finish).fenceId == heldFenceId + 1,
                "the fences did not retire in order");
    });
}

/* The guest's suspend disables and enables its rings while a request is
 * parked and a draw behind it was answered: nothing is completed, run or lost
 * by it, and when the gate opens, with the ring enabled or enabled after the
 * opening, the parked request runs where it was sent, ahead of the kept draw.
 * Mutant: a disabled ring runs or completes the parked request, or the kept
 * draw runs ahead of it. */
void aSuspendWhileRequestsAreParkedKeepsTheirOrder()
{
    for (const bool opensWhileDisabled : {false, true}) {
        withClosedGate([&](Held& held) {
            const auto head = send(held, parkedSubmit(otherContextA));
            const auto draw = send(held, fencedDraw(heldContextId, heldFenceId));
            requireAnsweredWithoutTheGpu(held, 1,
                "the draw behind a parked request was not answered while held");
            held.guest.enableRings(false);
            if (!opensWhileDisabled)
                held.guest.enableRings(true);
            settle(held.socket);
            require(held.answered() == 1 && held.calls() == 0,
                    "the suspend answered or ran a parked request");
            held.renderer.retireFences();
            held.gate.release();
            if (opensWhileDisabled) {
                settle(held.socket);
                require(held.answered() == 1 && held.calls() == 0 && held.events().empty(),
                        "a parked request ran while its ring was disabled");
                held.guest.enableRings(true);
            }
            awaitCondition([&] { return held.answered() == 2; });
            settle(held.socket);
            require(held.answered() == 2, "a request was answered twice");
            requireAnswersInOrder(held, {draw, head});
            require((held.events() == Events {"submit 5", "submit 3"}),
                    "the requests did not run in the order they were sent");
        }, withOtherContexts());
    }
}

/* What the device kept before a request was parked runs before it, and what it
 * kept after, after it: the order is the guest's, whichever the device kept
 * and whichever it parked.
 * Mutant: the parked requests run before everything the device kept, or after
 * it. */
void aKeptRequestRunsAheadOfAParkedOneThatCameAfterIt()
{
    withClosedGate([](Held& held) {
        const auto before = send(held, fencedDraw(heldContextId, heldFenceId));
        const auto parked = send(held, parkedSubmit(otherContextA));
        const auto after = send(held, fencedDraw(otherContextB, heldFenceId + 1));
        requireAnsweredWithoutTheGpu(held, 2,
            "the draws around a parked request were not answered while held");
        held.renderer.retireFences();
        held.gate.release();
        awaitCondition([&] { return held.answered() == 3; });
        settle(held.socket);
        requireAnswersInOrder(held, {before, after, parked});
        require((held.events() == Events {"submit 3", "submit 5", "submit 6"}),
                "the requests did not run in the order they were sent");
    }, withOtherContexts());
}

/* The front-end stops the control ring with a request parked and a draw kept:
 * the parked request is the driver's no more, so the gate's opening neither
 * runs nor answers it, and the draw, which the guest was answered for when it
 * was kept, runs once, as the device's own, with no second answer. The base
 * the front-end is given counts both as taken.
 * Mutant: the parked request outlives the stopped ring, or the stop resets the
 * device and drops the kept draw. */
void aStoppedRingRetiresItsParkedRequestsAndTheKeptDrawStillRuns()
{
    withClosedGate([](Held& held) {
        (void)send(held, parkedSubmit(otherContextA));
        (void)send(held, fencedDraw(heldContextId, heldFenceId));
        requireAnsweredWithoutTheGpu(held, 1,
            "the draw behind a parked request was not answered while held");
        held.guest.stop(controlQueue);
        require(held.calls() == 0 && held.renderer.contextsDestroyed() == 0,
                "stopping the ring reached the renderer while the gate was closed");
        held.renderer.retireFences();
        held.gate.release();
        awaitCondition([&] { return held.renderer.submissions() == 1; });
        settle(held.socket);
        require(held.answered() == 1 && held.renderer.submissions() == 1,
                "a request of a stopped ring ran or was answered when the gate opened");
        require((held.events() == Events {"submit 3"}),
                "the kept draw did not run alone: " + held.events().front());
    }, withOtherContexts());
}

/* The front-end stops the cursor ring while the control ring has a readback
 * parked and a query answered: nothing reaches the renderer while the gate is
 * closed, the context stays, and the readback, which belongs to the control
 * ring that was not stopped, keeps its place and is answered once when the gate
 * opens, behind the answer already given.
 * Mutant: the stop of one ring resets the device, which retires the context
 * and loses the control ring's parked request. */
void aStoppedCursorRingLeavesTheControlRingsParkedRequestAlone()
{
    withClosedGate([](Held& held) {
        const auto readback = send(held, transferHost3d(GpuCommand::transferFromHost3d, heldContextId, 11));
        const auto query = send(held, displayInfoQuery(), sizeof(protocol::GpuDisplayInfo));
        requireAnsweredWithoutTheGpu(held, 1, "the query behind the readback was not answered while held");
        held.guest.stop(cursorQueue);
        require(held.calls() == 0 && held.renderer.contextsDestroyed() == 0,
                "stopping the cursor ring reached the renderer while the gate was closed");
        held.gate.release();
        awaitCondition([&] { return held.answered() == 2; });
        settle(held.socket);
        require(held.answered() == 2, "the readback was lost or answered twice");
        requireAnswersInOrder(held, {query, readback});
        require(held.renderer.contextsDestroyed() == 0, "the stop retired the context");
    });
}

/* A guest that ends with requests parked has each of them answered once, in
 * the order they came, with the answer for a request that did not run and
 * with its fence if it carried one; the request the device had answered is
 * not answered again and nothing reaches the renderer.
 * Mutant: the parked requests are answered twice, or run. */
void aGuestThatEndsWithRequestsParkedIsAnsweredOnce()
{
    withClosedGate([](Held& held) {
        const auto head = send(held, parkedSubmit(otherContextA));
        const auto readback = send(held, withFence(
            transferHost3d(GpuCommand::transferFromHost3d, heldContextId, 11), heldFenceId));
        const auto finish = send(held, glFinishSubmit(otherContextB, heldFenceId + 1));
        const auto info = send(held, displayInfoQuery(), sizeof(protocol::GpuDisplayInfo));
        requireAnsweredWithoutTheGpu(held, 1, "the display query was not answered while held");
        require(held.gate.discard());
        awaitCondition([&] { return held.answered() == 4; });
        settle(held.socket);
        require(held.answered() == 4 && held.calls() == 0,
                "a parked request was answered twice, or the renderer was asked");
        requireAnswersInOrder(held, {info, head, readback, finish});
        require(held.guest.responseType(head) == GpuResponse::okNoData);
        require(held.guest.responseTo(readback).fenceId == heldFenceId &&
                    held.guest.responseTo(finish).fenceId == heldFenceId + 1,
                "a discarded request was not answered with its fence");
    }, withOtherContexts());
}

/* The device's own work is held with the guest's requests: the trim of idle
 * contexts, which flushes the host's GL, does not run while the gate is
 * closed, and runs once it opens.
 * Mutant: the server polls the device's event source while the gate is held. */
void theIdleTrimWaitsForTheGate()
{
    withOpenGate([](OpenGate& open) {
        open.renderer.setIdleTrimDelay(std::chrono::milliseconds {300});
        /* The timer is armed by the next command's answer. */
        (void)sendOpen(open, resourceUnref(9));
        require(open.gate.hold(std::chrono::milliseconds {500}));
        const auto calls = open.renderer.rendererCalls();
        std::this_thread::sleep_for(std::chrono::milliseconds {1200});
        require(open.renderer.idleTrims() == 0 && open.renderer.rendererCalls() == calls,
                "the idle trim ran while the gate was closed");
        open.gate.release();
        awaitCondition([&] { return open.renderer.idleTrims() >= 1; });
    });
}

/* The poll of the host's fences is the same: the host retires a fence after
 * the gate closed, and nothing is polled for it until the gate opens. The
 * fence the guest was owed was answered by the closing, without the renderer
 * and not by a poll.
 * Mutant: as above. */
void theFencePollWaitsForTheGate()
{
    withOpenGate([](OpenGate& open) {
        const auto draw = open.guest.post(fencedDraw(heldContextId, heldFenceId));
        open.guest.kickControl();
        awaitCondition([&] { return open.renderer.submissions() == 1; });
        settle(open.socket);
        require(open.gate.hold(std::chrono::milliseconds {500}));
        awaitCondition([&] { return open.guest.controlUsed() == 2; });
        open.guest.takeCalls();
        const auto calls = open.renderer.rendererCalls();
        open.renderer.retireFences();
        std::this_thread::sleep_for(std::chrono::milliseconds {800});
        require(open.guest.controlUsed() == 2 && open.renderer.rendererCalls() == calls,
                "the host's fences were polled while the gate was closed");
        open.gate.release();
        settle(open.socket);
        require(open.guest.controlUsed() == 2, "the fence was answered again by a poll");
        require(open.guest.responseTo(draw).fenceId == heldFenceId);
    });
}

/* A closing gate answers the held fences without the renderer, which may
 * never be asked about them again. The idle trim does not wait for them: the
 * context is quiet from the answer, and is trimmed once the gate opens.
 * Mutants: holdBegun() without noteFencesAnswered(), or without the arming of
 * the idle trim's timer. */
void anAnsweredFenceDoesNotHoldTheIdleTrimBack(std::uint32_t capset)
{
    const bool venus = capset == protocol::venusCapsetId;
    const unsigned perQuietPeriod =
        venus ? 1U : ContextIdleTracker::reportsPerIdlePeriod;
    const HeldSetup setup {
        .renderer = [](FenceHoldingRenderer& renderer) {
            renderer.followIdleContexts(std::chrono::milliseconds {30});
        },
    };
    withOpenGate([&](OpenGate& open) {
        const auto reports = [&] {
            return venus ? open.renderer.vulkanIdleReports()
                         : open.renderer.glIdleReports();
        };
        auto context = heldContextId;
        if (venus) {
            context = otherContextA;
            (void)sendOpen(open, contextCreate(context, capset));
        }
        /* The new context has had its trims, and no timer runs. */
        awaitCondition([&] { return reports() == perQuietPeriod; });
        const auto answered = open.guest.controlUsed();
        (void)open.guest.post(fencedSubmit(context, heldFenceId));
        open.guest.kickControl();
        awaitCondition([&] { return open.renderer.fencesCreated() == 1; });
        settle(open.socket);
        require(open.gate.hold(std::chrono::milliseconds {500}));
        awaitCondition([&] { return open.guest.controlUsed() == answered + 1U; });
        open.gate.release();
        awaitCondition([&] { return reports() == 2 * perQuietPeriod; });
    }, setup);
}

void anAnsweredVirglFenceDoesNotHoldTheIdleTrimBack()
{
    anAnsweredFenceDoesNotHoldTheIdleTrimBack(protocol::virglCapsetId);
}

void anAnsweredVenusFenceDoesNotHoldTheIdleTrimBack()
{
    anAnsweredFenceDoesNotHoldTheIdleTrimBack(protocol::venusCapsetId);
}

/* The gate closes while a pass of the server is inside the first of two fenced
 * submissions the guest sent together: the fence the guest is owed for the
 * first is answered by the closing, before the second, which the held gate
 * answers with its own, so that the guest's fences retire in the order it sent
 * them.
 * Mutant: the server tells the device of the closing only when a pass starts,
 * so that the second answer goes out first. */
void aClosingInTheMiddleOfABatchAnswersTheFencesInOrder()
{
    withOpenGate([](OpenGate& open) {
        open.renderer.setSubmitDelay(std::chrono::milliseconds {200});
        const auto first = open.guest.post(fencedDraw(heldContextId, heldFenceId));
        const auto second = open.guest.post(fencedEmptySubmit(heldContextId, heldFenceId + 1));
        open.guest.kickControl();
        awaitCondition([&] { return !open.renderer.submitTimes().empty(); });
        require(open.gate.hold(std::chrono::milliseconds {1000}), "the gate did not close");
        awaitCondition([&] { return open.guest.controlUsed() == 3; });
        require(open.guest.controlUsedHead(1) == 2U * first &&
                    open.guest.controlUsedHead(2) == 2U * second,
                "a later fence was answered before an earlier one");
        open.gate.release();
        settle(open.socket);
        require(open.guest.controlUsed() == 3, "a request was answered twice");
    });
}

/* A closing is not done when no call of the device is running: the guest's
 * contexts hand work to driver threads of their own, which reaches the host's
 * GPU after the guest's calls have returned. The device settles it when the
 * gate closes, within the hold's budget, and the hold reports the renderer
 * that could not as not drained, whether it waited for the guest to be quiet
 * or not.
 * Mutant: the device does not ask the renderer to settle, or ignores its
 * answer, or gives it a bound of its own. */
void aHoldWaitsForTheRenderersWorkToLeaveTheHostGpu()
{
    using std::chrono::milliseconds;
    withOpenGate([](OpenGate& open) {
        /* The connection's own reset settled once, with nothing to settle. */
        const auto before = open.renderer.quiesceTimeouts().size();
        open.renderer.setQuiesce(0, milliseconds {300});
        const auto began = RequestGate::Clock::now();
        require(open.gate.hold(milliseconds {2000}), "the hold gave up on a renderer that settled");
        require(RequestGate::Clock::now() - began >= milliseconds {280},
                "the hold was done before the renderer's work had left the host's GPU");
        const auto timeouts = open.renderer.quiesceTimeouts();
        require(timeouts.size() == before + 1 && timeouts.back() > milliseconds {1000} &&
                    timeouts.back() <= milliseconds {2000},
                "the renderer was not given the hold's budget");
        open.gate.release();
        settle(open.socket);

        open.renderer.setQuiesce(ETIMEDOUT);
        require(!open.gate.hold(milliseconds {1000}),
                "a renderer with work in flight was taken for quiet");
        open.gate.release();
        settle(open.socket);

        const auto waited = open.gate.holdWhenQuiet(
            milliseconds {0}, RequestGate::Clock::now() + milliseconds {5000}, milliseconds {1000});
        require(waited.outcome == RequestGate::Quiet::idle && !waited.drained,
                "the hold that waited for quiet took work in flight for drained");
        open.gate.release();
        settle(open.socket);

        /* Still at it when the budget ends. */
        open.renderer.setQuiesce(0, milliseconds {600});
        require(!open.gate.hold(milliseconds {150}), "a hold was done while the renderer was settling");
        awaitCondition([&] { return open.renderer.quiesceTimeouts().size() == before + 4; });
        require(open.renderer.quiesceTimeouts().back() <= milliseconds {150},
                "the renderer was given more than the hold's budget");
        open.gate.release();
    });
}

/* A closing whose hold has given up (its budget passed while a call of the
 * device was still running) is still noticed once that call returns, but the
 * device asks the renderer for nothing: the budget it would have had is gone,
 * and the hold has said so. A hold that follows is settled as ever.
 * Mutant: the device asks the renderer to settle a closing whose deadline has
 * passed. */
void aNoticeThatComesAfterTheBudgetRunsNothingOnTheRenderer()
{
    using std::chrono::milliseconds;
    withOpenGate([](OpenGate& open) {
        open.renderer.setSubmitDelay(milliseconds {400});
        (void)open.guest.post(unfencedSubmit(heldContextId));
        open.guest.kickControl();
        awaitCondition([&] { return !open.renderer.submitTimes().empty(); });
        const auto before = open.renderer.quiesceTimeouts().size();
        require(!open.gate.hold(milliseconds {100}),
                "a hold was done while a call of the device was running");
        awaitCondition([&] { return open.guest.controlUsed() == 2; });
        std::this_thread::sleep_for(milliseconds {300});
        require(open.renderer.quiesceTimeouts().size() == before,
                "the renderer was asked to settle a closing whose time was over");
        open.gate.release();
        settle(open.socket);

        require(open.gate.hold(milliseconds {2000}), "the next hold was not settled");
        require(open.renderer.quiesceTimeouts().size() == before + 1,
                "a hold that followed a late notice did not settle the renderer");
        open.gate.release();
    });
}

/* The evaluation of the memory report, which reads the host's memory figures
 * and frees what its drivers cache, is held too: a guest that subscribed to
 * the report is not evaluated while the gate is closed, and is once it opens.
 * Mutant: as above. */
void theMemoryEvaluationWaitsForTheGate()
{
    HeldSetup setup;
    setup.renderer = [](FenceHoldingRenderer& renderer) { renderer.offerDeviceMemory(true); };
    withOpenGate([](OpenGate& open) {
        /* The subscription's first reading arms the evaluation. */
        auto query = memoryQuery();
        virtio_gpu_uml_get_memory wire {};
        std::memcpy(&wire, query.data(), sizeof(wire));
        wire.flags = VIRTIO_GPU_UML_MEMORY_SUBSCRIBE;
        std::memcpy(query.data(), &wire, sizeof(wire));
        (void)sendOpen(open, query, sizeof(virtio_gpu_uml_memory));
        require(open.gate.hold(std::chrono::milliseconds {500}));
        /* A change of the graphics memory wakes the evaluation, on the thread
         * that made it. */
        open.renderer.graphicsLedger().notify();
        const auto reads = open.renderer.deviceMemoryReads();
        std::this_thread::sleep_for(std::chrono::milliseconds {800});
        require(open.renderer.deviceMemoryReads() == reads,
                "the memory report was evaluated while the gate was closed");
        open.gate.release();
        awaitCondition([&] { return open.renderer.deviceMemoryReads() > reads; });
    }, setup);
}

/* The device's own timer is the device's, not the guest's: a periodic timer
 * of the idle trim runs in an entry of the gate, which the hold waits for, and
 * it does not start the quiet time again, so a hold that waits for the guest
 * to be quiet lands once the guest has been, and not at its limit. The trim
 * here fires every 100 ms, as the quiet time of 400 ms is longer than it.
 * Mutant: the timer's entry is the guest's activity (enter() with no
 * Activity::timer, as every device event was before). */
void aDevicesTimerDoesNotPostponeAQuietHold()
{
    withOpenGate([](OpenGate& open) {
        open.renderer.setIdleTrimDelay(std::chrono::milliseconds {100});
        /* The timer is armed by the next command's answer. */
        (void)sendOpen(open, resourceUnref(9));
        awaitCondition([&] { return open.renderer.idleTrims() >= 3; });
        const auto limit = std::chrono::milliseconds {1500};
        const auto began = RequestGate::Clock::now();
        const auto result = open.gate.holdWhenQuiet(
            std::chrono::milliseconds {400}, began + limit, std::chrono::milliseconds {1000});
        std::printf("quiet hold: outcome=%s waited=%lld ms (quiet 400 ms, limit 1500 ms, trim every ~101 ms)\n",
                    result.outcome == RequestGate::Quiet::idle ? "idle" : "limit",
                    static_cast<long long>(result.waited.count()));
        require(result.outcome == RequestGate::Quiet::idle && result.waited < limit,
                "a timer of the device postponed the hold to its limit");
        require(result.waited < std::chrono::milliseconds {700},
                "the hold waited longer than the guest's quiet time needed");
    });
}

/* A guest that ends while the gate is closed turns it to discarding. The
 * device's event source stays masked, since the application is no nearer the
 * host's GPU: the poll of the fence and the idle trim do not run. What the
 * guest was owed behind a fence was answered when the gate closed, so its
 * shutdown does not wait for it.
 * Mutant: the event source is read while the gate discards (the renderer is
 * polled and trimmed), or the owed fence is not answered when the gate
 * closes. */
void aGuestThatEndsWhileHeldIsAnsweredWithoutTheGpu()
{
    withOpenGate([](OpenGate& open) {
        open.renderer.setIdleTrimDelay(std::chrono::milliseconds {300});
        const auto draw = open.guest.post(fencedDraw(heldContextId, heldFenceId));
        open.guest.kickControl();
        awaitCondition([&] { return open.renderer.submissions() == 1; });
        settle(open.socket);
        require(open.gate.hold(std::chrono::milliseconds {500}));
        awaitCondition([&] { return open.guest.controlUsed() == 2; });
        open.guest.takeCalls();
        const auto calls = open.renderer.rendererCalls();
        require(open.gate.discard());
        std::this_thread::sleep_for(std::chrono::milliseconds {1200});
        require(open.renderer.idleTrims() == 0 && open.renderer.rendererCalls() == calls,
                "the renderer was asked while the gate discarded");
        require(open.guest.controlUsed() == 2, "the fence was answered twice");
        const auto answer = open.guest.responseTo(draw);
        require(answer.type == static_cast<std::uint32_t>(GpuResponse::okNoData) &&
                    (answer.flags & protocol::gpuFlagFence) != 0 && answer.fenceId == heldFenceId,
                "the fence the guest was owed was not answered");
    });
}

/* A request with no readable bytes is a request like any other to the gate: a
 * closed gate answers it (a header cannot be read from it) and asks the
 * renderer nothing.
 * Mutant: the server lets a request with no readable bytes past the gate. */
void aRequestWithNoReadableBytesIsHeldLikeAnyOther()
{
    withClosedGate([](Held& held) {
        const auto empty = send(held, std::span<const std::uint8_t> {});
        requireAnsweredWithoutTheGpu(held, 1,
            "a request with no readable bytes was not answered while the gate was closed");
        require(held.guest.responseType(empty) == GpuResponse::errorInvalidParameter);
    });
}

/* A submission whose declared size is more than arrived, or is not whole
 * words, waits, and the log of what waited says it does not walk, without
 * reading past the bytes that came.
 * Mutant: the walk is bounded by the declared size (it reads past the
 * request). */
void aSubmissionThatLiesAboutItsSizeIsDescribedWithoutWalkingIt()
{
    struct Lie {
        std::uint32_t declared;
        std::string text;
    };
    const std::vector<Lie> lies {
        {4096, "SUBMIT_3D ctx=3 fence size=4096 first=cmd8/len40 cmds= (does not walk)"},
        {10, "SUBMIT_3D ctx=3 fence size=10 first=cmd8/len40 cmds= (does not walk)"},
    };
    for (const auto& lie : lies) {
        const auto text = captureStdout([&] {
            withClosedGate([&](Held& held) {
                (void)send(held, submitDeclaring(
                    heldContextId, heldFenceId, {virglCommand(8, 40), 0, 0}, lie.declared));
                requireNoAnswer(held, "a submission that lies about its size was answered while held");
                held.gate.release();
                awaitCondition([&] { return held.answered() == 1; });
            });
        });
        require(text.find("first_parked=" + lie.text) != std::string::npos,
                "the submission that lies about its size is not described as one that does not walk: " + text);
    }
}

/* What the debug log says when the gate opens: the requests that waited, in
 * the order they will run, with the fence flag and the first word of a
 * submission, and runs of the same described once; the line of what arrived
 * while the gate held; and the line of what the hold did. Requests the device
 * answered meanwhile are not among them.
 * Mutant: a request the device answered while held is logged as waiting. */
void theDebugLogNamesTheHeldCommands()
{
    const auto text = captureStdout([] {
        withClosedGate([&](Held& held) {
            /* The closing of the gate wakes the server for a pass of its
             * own. Once the server has drained that wake and then answered a
             * message, the pass is over and meets nothing posted below. */
            awaitCondition([&] {
                pollfd wake {.fd = held.gate.wakeDescriptor(), .events = POLLIN};
                return ::poll(&wake, 1, 0) == 0;
            });
            settle(held.socket);
            /* First those that wait, published together: one pass parks them
             * all, answers none, and writes its line all the same. */
            auto& guest = held.guest;
            (void)guest.place(transferHost3d(GpuCommand::transferFromHost3d, heldContextId, 11));
            (void)guest.place(submitOf(heldContextId, heldFenceId, {virglCommand(8, 0), virglCommand(9, 0)}));
            (void)guest.place(fencedDraw(heldContextId, heldFenceId + 1));
            (void)guest.place(fencedEmptySubmit(heldContextId, heldFenceId + 2));
            (void)guest.place(fencedEmptySubmit(heldContextId, heldFenceId + 3));
            guest.publishControl();
            guest.kickControl();
            awaitCondition([&] {
                std::array<std::uint32_t, 1> waiter {};
                return held.gate.waiters(waiter) != 0;
            });
            settle(held.socket);
            require(held.answered() == 0, "a request of the log row that must wait was answered");
            (void)guest.place(resourceCreate3d(heldContextId, 11));
            (void)guest.place(contextDestroy(heldContextId));
            guest.publishControl();
            requireAnsweredWithoutTheGpu(held, 2, "the log row's kept requests were not answered while held");
            held.renderer.retireFences();
            held.gate.release();
            awaitCondition([&] { return held.answered() == 7; });
        });
    });
    const std::string parked =
        "TRANSFER_FROM_HOST_3D ctx=3; "
        "SUBMIT_3D ctx=3 fence size=8 first=cmd8/len0 cmds=8,9; "
        "SUBMIT_3D ctx=3 fence size=52 first=cmd8/len12 cmds=8; "
        "SUBMIT_3D ctx=3 fence size=0 x2";
    require(text.find("queue 0, 5 waiting, in order: " + parked) != std::string::npos,
            "the log of the held commands is not as expected: " + text);
    require(text.find("request gate opened with 5 request(s) waiting") != std::string::npos,
            "the opening line is missing: " + text);
    /* What arrived while the gate held, as it arrived. */
    require(text.find("request gate held: queue 0, 5 parked now, 5 new: " + parked + "\n") !=
                std::string::npos,
            "the line of the parked requests is missing: " + text);
    /* The line of what the hold did, with the first request that waited. */
    require(text.find("held requests: waited=5 answered=0 spooled=2 peak_entries=2 peak_bytes=") != std::string::npos &&
                text.find(" first_parked=TRANSFER_FROM_HOST_3D ctx=3") != std::string::npos,
            "the line of what the hold did is missing: " + text);
}

} // namespace
} // namespace uml::gpu::testing

int main(int argc, char** argv)
{
    using namespace uml::gpu::testing;
    /* Read once, when the first gate opens: set before any row runs. */
    ::setenv("UML_GPU_HELD_REQUEST_LOG", "1", 1);
    struct Case {
        std::string name;
        std::function<void()> run;
    };
    const std::vector<Case> cases {
        {"answers-empty-fenced-submit", anEmptyFencedSubmitIsAnsweredWhileHeld},
        {"answers-sync-only-fenced-submit", aSyncOnlyFencedSubmitIsAnsweredWhileHeld},
        {"answers-teardown", aTeardownIsAnsweredWhileHeld},
        {"parked-request-keeps-order", theRequestsBehindAParkedOneAreAnsweredAndRunInItsOrder},
        {"new-client-waits", aNewClientsFirstRequestsWaitAndTheGlFinishBehindThemIsAnswered},
        {"new-client-behind-fenced", aNewClientsFirstRequestsWaitBehindAFencedParkedRequest},
        {"teardown-behind-parked", aTeardownBehindAParkedRequestIsAnswered},
        {"fenced-parked-holds-fences", aFencedParkedRequestStillHoldsLaterFences},
        {"suspend-with-parked", aSuspendWhileRequestsAreParkedKeepsTheirOrder},
        {"kept-before-parked", aKeptRequestRunsAheadOfAParkedOneThatCameAfterIt},
        {"stopped-ring", aStoppedRingRetiresItsParkedRequestsAndTheKeptDrawStillRuns},
        {"stopped-cursor-ring", aStoppedCursorRingLeavesTheControlRingsParkedRequestAlone},
        {"end-with-parked", aGuestThatEndsWithRequestsParkedIsAnsweredOnce},
        {"idle-trim-waits", theIdleTrimWaitsForTheGate},
        {"answered-virgl-fence-idle-trim", anAnsweredVirglFenceDoesNotHoldTheIdleTrimBack},
        {"answered-venus-fence-idle-trim", anAnsweredVenusFenceDoesNotHoldTheIdleTrimBack},
        {"fence-poll-waits", theFencePollWaitsForTheGate},
        {"closing-mid-batch", aClosingInTheMiddleOfABatchAnswersTheFencesInOrder},
        {"hold-waits-for-renderer", aHoldWaitsForTheRenderersWorkToLeaveTheHostGpu},
        {"late-notice-runs-nothing", aNoticeThatComesAfterTheBudgetRunsNothingOnTheRenderer},
        {"memory-evaluation-waits", theMemoryEvaluationWaitsForTheGate},
        {"timer-does-not-postpone-hold", aDevicesTimerDoesNotPostponeAQuietHold},
        {"guest-ends-while-held", aGuestThatEndsWhileHeldIsAnsweredWithoutTheGpu},
        {"no-readable-bytes", aRequestWithNoReadableBytesIsHeldLikeAnyOther},
        {"size-lies", aSubmissionThatLiesAboutItsSizeIsDescribedWithoutWalkingIt},
        {"debug-log", theDebugLogNamesTheHeldCommands},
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
    std::puts("gpu held gate ok");
    return 0;
}
