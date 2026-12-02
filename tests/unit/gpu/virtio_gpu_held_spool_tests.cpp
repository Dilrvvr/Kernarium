// SPDX-License-Identifier: GPL-2.0-or-later
// What the device keeps while the request gate is closed and runs when it
// opens (VirtioGpuDevice::processHeld): the production device behind the
// production transport, on a renderer that counts what it is asked, with the
// gate the runtime closes while the application is in the background and the
// guest keeps running (Andarium's Keep media playing).
//
// A command that needs nothing of the host's GPU is answered at once and
// kept, in order, with the fence it carried answered and not run; it runs
// when the gate opens. A command that needs the host's GPU or its data stays
// in its ring, and so do the ones behind it. Nothing reaches the renderer
// while the gate is closed: every row counts what it was asked.
//
// Each row names the mutant that turns it red, which the row's author ran.
#include "held_gate_support.hpp"

#include "virtio_gpu_device.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <functional>
#include <string>
#include <thread>

namespace uml::gpu::testing {
namespace {

using Events = std::vector<std::string>;

const HeldSetup creationsSucceed {
    .renderer = [](FenceHoldingRenderer& renderer) { renderer.setCreationsSucceed(true); },
    .beforeHold = {},
};

/* A buffer of the commands that change state, create and destroy objects and
 * draw, the way a guest's flush of its command stream sends them: a context
 * made current (SET_SUB_CTX), an object created, a framebuffer set, a clear, a
 * draw and an object destroyed. */
[[nodiscard]] std::vector<std::uint8_t> mixedSubmit(std::uint64_t fence)
{
    return submitOf(heldContextId, fence, {
        virglCommand(28, 1), 1U,
        virglCommand(1, 0),
        virglCommand(5, 0),
        virglCommand(7, 0),
        virglCommand(8, 0),
        virglCommand(3, 0),
    });
}

bool noGuestReads(std::uint64_t, std::span<std::uint8_t>)
{
    return false;
}

std::span<std::uint8_t> noGuestMappings(std::uint64_t, std::size_t)
{
    return {};
}

/* Whether any renderer event names the id. */
[[nodiscard]] bool mentions(const Events& events, const std::string& id)
{
    for (const auto& event : events) {
        if (event.size() > id.size() && event.compare(event.size() - id.size() - 1, 1, " ") == 0 &&
            event.compare(event.size() - id.size(), id.size(), id) == 0)
            return true;
    }
    return false;
}

/* A request that needs nothing of the host's GPU, and that the device
 * answers while the gate is closed: the display, the memory report and a
 * cursor command. The cursor command is consumed.
 * Mutant: the device answers none of them while held. */
void queriesAreAnsweredFromTheDevicesOwnFigures()
{
    HeldSetup setup;
    setup.renderer = [](FenceHoldingRenderer& renderer) { renderer.offerDeviceMemory(true); };
    withClosedGate([](Held& held) {
        const auto info = send(held, displayInfoQuery(), sizeof(protocol::GpuDisplayInfo));
        const auto memory = send(held, memoryQuery(), sizeof(virtio_gpu_uml_memory));
        requireAnsweredWithoutTheGpu(held, 2, "a query was not answered while the gate was closed");
        require(held.guest.responseType(info) == GpuResponse::okDisplayInfo);
        require(held.guest.responseType(memory) == GpuResponse::okUmlMemory);
        held.guest.postCursor(cursorCommand());
        held.guest.kickCursor();
        awaitCondition([&] { return held.guest.cursorUsed() == 1; });
        require(held.calls() == 0, "a cursor command reached the renderer");
    }, setup);
}

/* A query for a capability set that the guest has fetched already is
 * answered from the device's copy, with nothing asked of the renderer, and so
 * is one of a kind the device does not offer, which it refuses; a set it has
 * not fetched waits and runs when the gate opens, and a request behind it that
 * the device can answer is answered meanwhile.
 * Mutant: the capability sets are not kept (the device asks the renderer
 * each time, so the cached query waits as the uncached one does). */
void aCachedCapsetIsAnsweredAndAnUncachedOneWaits()
{
    HeldSetup setup;
    setup.beforeHold = [](OpenGate& open) {
        constexpr std::size_t room = sizeof(protocol::GpuCapsetInfo);
        const auto fetched = sendOpen(open, capsetInfoQuery(protocol::virglCapsetIndex), room);
        require(open.guest.responseType(fetched) == GpuResponse::okCapsetInfo);
    };
    withClosedGate([](Held& held) {
        constexpr std::size_t room = sizeof(protocol::GpuCapsetInfo);
        const auto cached = send(held, capsetInfoQuery(protocol::virglCapsetIndex), room);
        const auto refused = send(held, capsetQuery(99));
        requireAnsweredWithoutTheGpu(held, 2,
            "a capability set that was fetched was not answered while the gate was closed");
        require(held.guest.responseType(cached) == GpuResponse::okCapsetInfo);
        require(held.guest.responseType(refused) == GpuResponse::errorInvalidParameter);
        const auto uncached = send(held, capsetInfoQuery(protocol::virgl2CapsetIndex), room);
        const auto behind = send(held, capsetInfoQuery(protocol::virglCapsetIndex), room);
        held.guest.kickControl();
        settle(held.socket);
        awaitCondition([&] { return held.answered() >= 3; });
        settle(held.socket);
        require(held.answered() == 3 && held.calls() == 0,
                "an unfetched capability set was answered, or the renderer asked, while the gate was closed");
        require(held.guest.responseType(behind) == GpuResponse::okCapsetInfo,
                "the request behind an unfetched capability set was not answered while held");
        releaseAndRequireAnswersInOrder(held, {cached, refused, behind, uncached});
        require((held.events() == Events {"capset " + std::to_string(protocol::virgl2CapsetId)}),
                "the renderer was asked for something other than the unfetched set, once");
        require(held.guest.responseType(uncached) == GpuResponse::okCapsetInfo);
    }, setup);
}

/* A submission of mixed commands, with a fence, is answered with the fence,
 * kept, and run when the gate opens without it.
 * Mutant: the submission's commands are not checked, so any is kept (the
 * rows below that name a command are red); or none is kept (this row is). */
void aMixedFencedSubmissionIsKeptAndAnswered()
{
    withClosedGate([](Held& held) {
        const auto submit = send(held, mixedSubmit(heldFenceId));
        requireAnsweredWithoutTheGpu(held, 1, "a mixed submission was not answered while held");
        const auto answer = held.guest.responseTo(submit);
        require(answer.type == static_cast<std::uint32_t>(GpuResponse::okNoData) &&
                    (answer.flags & protocol::gpuFlagFence) != 0 && answer.fenceId == heldFenceId &&
                    answer.contextId == heldContextId,
                "the answer is not the submission's, with its fence");
        held.gate.release();
        awaitCondition([&] { return held.renderer.submissions() == 1; });
        settle(held.socket);
        require(held.answered() == 1 && held.renderer.fencesCreated() == 0);
    });
}

/* The creation and the end of a resource and of a context, in the order a
 * guest's teardown and next start send them, are answered at once and judged
 * against what the commands before them will have made: a resource's end then
 * its creation under the same number, and a context's end then its creation,
 * are as valid as they will be when they run. They run in the order sent.
 * Mutant: the device judges each command against its own tables, which the
 * commands kept before it have not changed yet (the creation of the number
 * that is still in use waits, and the row is red). */
void aNumberReusedWhileHeldIsAnsweredAsItWillBe()
{
    HeldSetup setup = creationsSucceed;
    setup.beforeHold = [](OpenGate& open) {
        (void)sendOpen(open, resourceCreate3d(heldContextId, 11));
    };
    withClosedGate([](Held& held) {
        const auto unref = send(held, resourceUnref(11));
        const auto create = send(held, resourceCreate3d(heldContextId, 11));
        const auto destroy = send(held, contextDestroy(heldContextId));
        const auto make = send(held, contextCreate(heldContextId));
        const auto submit = send(held, fencedEmptySubmit(heldContextId, heldFenceId));
        requireAnsweredWithoutTheGpu(held, 5, "a command was not answered while the gate was closed");
        requireAnswersInOrder(held, {unref, create, destroy, make, submit});
        for (const auto number : {unref, create, destroy, make, submit})
            require(held.guest.responseType(number) == GpuResponse::okNoData);
        held.gate.release();
        awaitCondition([&] { return held.renderer.submissions() == 1; });
        settle(held.socket);
        require((held.events() == Events {
                    "unref 11", "createResource3d 11", "destroyContext 3", "createContext 3", "submit 3"}),
                "the commands did not run in the order they were sent");
        require(held.answered() == 5);
    }, setup);
}

/* A creation of a number that is in use, which the device would refuse, waits
 * and is refused when it runs; so does a context made twice.
 * Mutant: the device judges each command by what it can parse and not by the
 * numbers in use. */
void aCreationOfANumberInUseWaitsToBeRefused()
{
    HeldSetup setup = creationsSucceed;
    setup.beforeHold = [](OpenGate& open) {
        (void)sendOpen(open, resourceCreate3d(heldContextId, 11));
    };
    withClosedGate([](Held& held) {
        const auto create = send(held, resourceCreate3d(heldContextId, 11));
        const auto make = send(held, contextCreate(heldContextId));
        requireNoAnswer(held, "a creation of a number in use was answered while held");
        releaseAndRequireAnswersInOrder(held, {create, make});
        require(held.guest.responseType(create) == GpuResponse::errorInvalidParameter,
                "the device did not refuse the number in use once the gate opened");
        require(held.guest.responseType(make) == GpuResponse::errorInvalidParameter);
    }, setup);
}

/* A resource's backing is attached and detached in order while the gate is
 * closed, judged against the commands before it: attaching one that is
 * attached waits to be refused.
 * Mutant: the view of the backing is not kept. */
void aBackingIsAttachedAndDetachedInOrder()
{
    HeldSetup setup = creationsSucceed;
    setup.beforeHold = [](OpenGate& open) {
        (void)sendOpen(open, resourceCreate3d(heldContextId, 11));
    };
    withClosedGate([](Held& held) {
        const auto attach = send(held, resourceAttachBacking(11));
        const auto detach = send(held, resourceDetachBacking(11));
        const auto again = send(held, resourceAttachBacking(11));
        requireAnsweredWithoutTheGpu(held, 3, "a backing command was not answered while held");
        const auto twice = send(held, resourceAttachBacking(11));
        held.guest.kickControl();
        settle(held.socket);
        require(held.answered() == 3 && held.calls() == 0,
                "a second attachment was answered while held");
        held.gate.release();
        awaitCondition([&] { return held.answered() == 4; });
        require(held.guest.responseType(twice) == GpuResponse::errorInvalidParameter);
        require((held.events() == Events {"attachBacking 11", "detachBacking 11", "attachBacking 11"}),
                "the backing did not follow the order it was sent in");
        (void)attach;
        (void)detach;
        (void)again;
    }, setup);
}

/* The end of a host-visible blob that is not mapped is kept like the end of
 * a resource; the end of a Venus context's blob waits.
 * Mutant: every blob's end is kept, or none is. */
void aBlobsEndIsKeptUnlessItIsVenus()
{
    HeldSetup setup = creationsSucceed;
    setup.beforeHold = [](OpenGate& open) {
        (void)sendOpen(open, contextCreate(5, protocol::venusCapsetId));
        (void)sendOpen(open, resourceCreateBlob(heldContextId, 22));
        (void)sendOpen(open, resourceCreateBlob(5, 23));
    };
    withClosedGate([](Held& held) {
        const auto plain = send(held, resourceUnref(22));
        requireAnsweredWithoutTheGpu(held, 1, "the end of a blob was not answered while held");
        const auto venus = send(held, resourceUnref(23));
        held.guest.kickControl();
        settle(held.socket);
        require(held.answered() == 1 && held.calls() == 0,
                "the end of a Venus blob was answered while held");
        (void)plain;
        held.gate.release();
        awaitCondition([&] { return held.answered() == 2; });
        require(held.guest.responseType(venus) == GpuResponse::okNoData);
        require((held.events() == Events {"unref 22", "unref 23"}));
    }, setup);
}

/* Whether a request carries a fence. */
[[nodiscard]] bool carriesAFence(const std::vector<std::uint8_t>& request)
{
    protocol::GpuControlHeader header {};
    require(request.size() >= sizeof(header));
    std::memcpy(&header, request.data(), sizeof(header));
    return (header.flags & protocol::gpuFlagFence) != 0;
}

/* A request the device cannot answer without the host is not answered while
 * the gate is closed, and runs, answered, when it opens. A request behind it
 * that the device could keep is answered at once, unless the waiting request
 * carries a fence that it must not overtake: then it waits too, and the two
 * are answered in the order they came. */
void requireItWaits(
    const char* what,
    const std::vector<std::uint8_t>& request,
    const HeldSetup& setup = {},
    std::size_t room = sizeof(protocol::GpuControlHeader))
{
    withClosedGate([&](Held& held) {
        const auto waiting = send(held, request, room);
        const auto behind = send(held, fencedEmptySubmit(heldContextId, heldFenceId));
        if (carriesAFence(request)) {
            requireNoAnswer(held, what);
            releaseAndRequireAnswersInOrder(held, {waiting, behind});
        } else {
            requireAnsweredWithoutTheGpu(held, 1, what);
            require(held.guest.responseTo(behind).fenceId == heldFenceId,
                    "the request behind a waiting one was not answered while held");
            releaseAndRequireAnswersInOrder(held, {behind, waiting});
        }
    }, setup);
}

/* The commands of a submission that return host data, move data between the
 * host and the guest's memory, or make something the device has no record of
 * keep the submission in its ring, as does one that does not walk to its end
 * or holds a command no one knows. PIPE_RESOURCE_CREATE (48) is among them,
 * at its length too.
 * Mutant: the command check keeps every submission whose first command is
 * known, or follows the design's first list of numbers (21, 43, 44, 45, 47),
 * or keeps RESOURCE_INLINE_WRITE (9), or PIPE_RESOURCE_CREATE. */
void aSubmissionOfCommandsThatNeedTheHostWaits()
{
    constexpr std::uint32_t inlineWrite = 9;
    constexpr std::uint32_t getQueryResult = 21;
    constexpr std::uint32_t getQueryResultQbo = 42;
    constexpr std::uint32_t transfer3d = 43;
    constexpr std::uint32_t copyTransfer3d = 45;
    constexpr std::uint32_t pipeResourceCreate = 48;
    for (const auto command : {inlineWrite, getQueryResult, getQueryResultQbo, transfer3d, copyTransfer3d, pipeResourceCreate, 63U}) {
        const auto what = "a submission of command " + std::to_string(command) +
            " was answered while the gate was closed";
        /* A draw first, so that the command is not the first one. */
        requireItWaits(what.c_str(), submitOf(heldContextId, heldFenceId, {
            virglCommand(8, 0), virglCommand(command, 0)}));
    }
    requireItWaits("a submission that does not end with a command was answered while held",
        submitOf(heldContextId, heldFenceId, {virglCommand(8, 7)}));
    /* The command at the length a client sends it, first in its submission. */
    std::vector<std::uint32_t> pipeResource(12, 0);
    pipeResource[0] = virglCommand(pipeResourceCreate, 11);
    requireItWaits("a PIPE_RESOURCE_CREATE of its length was answered while held",
        submitOf(heldContextId, heldFenceId, pipeResource));
}

/* What a new client sends first, a PIPE_RESOURCE_CREATE and the blob that
 * names it, waits for the gate to open like every request that makes
 * something the device has no record of, and so do the attachment and the
 * end of the blob behind them, which name a resource that is not there yet.
 * They run in the order they were sent when it opens, and are answered then.
 * Mutant: the device keeps a PIPE_RESOURCE_CREATE of its length and the blob
 * that takes the resource by its blob ID. */
void aPipeResourceAndTheBlobNamingItWait()
{
    withClosedGate([](Held& held) {
        const auto made = send(held, pipeResourceCreateSubmit(heldContextId, 77));
        const auto blob = send(held, resourceCreateBlob(heldContextId, 30, 77));
        const auto attach = send(held, contextAttachResource(heldContextId, 30));
        const auto end = send(held, resourceUnref(30));
        requireNoAnswer(held,
            "a pipe resource, its blob or what names the blob was answered while held");
        require(held.events().empty() && held.calls() == 0,
                "a pipe resource or its blob reached the renderer while held");
        held.gate.release();
        awaitCondition([&] { return held.answered() == 4; });
        settle(held.socket);
        require(held.answered() == 4, "a request was answered twice");
        requireAnswersInOrder(held, {made, blob, attach, end});
        const auto events = held.events();
        require(events.size() >= 3 && events[0] == "submit 3" && events[1] == "createBlob 30" &&
                    events.back() == "unref 30",
                "the pipe resource, its blob and its end did not run in order");
    }, creationsSucceed);
}

/* The padding that a guest's flush puts before its commands, an END_TRANSFERS
 * command of 1,023 words ahead of a SET_SUB_CTX, is not a transfer: a
 * submission that is only that is kept.
 * Mutant: END_TRANSFERS is among the commands that wait. */
void thePaddingOfAFlushIsKept()
{
    withClosedGate([](Held& held) {
        /* The padding is shorter here than in a real flush, which the test's
         * page cannot hold: the same command, the same walk. */
        std::vector<std::uint32_t> words(8, 0);
        words[0] = virglCommand(44, 5);
        words[6] = virglCommand(28, 1);
        words[7] = 1;
        const auto submit = send(held, submitOf(heldContextId, heldFenceId, words));
        requireAnsweredWithoutTheGpu(held, 1, "the padding of a flush was not answered while held");
        require(held.guest.responseTo(submit).fenceId == heldFenceId);
    });
}

/* Transfers between a resource and the guest's memory, the mapping of a blob
 * and everything of a Venus context wait: the host's data is not there to be
 * moved, and the guest's memory is the guest's to reuse once it is answered.
 * Mutant: the device keeps every command whose context is not Venus. */
void whatNeedsTheHostWaits()
{
    requireItWaits("a transfer to the host was answered while held",
        transferHost3d(GpuCommand::transferToHost3d, heldContextId, 11));
    requireItWaits("a transfer from the host was answered while held",
        transferHost3d(GpuCommand::transferFromHost3d, heldContextId, 11));
    requireItWaits("the mapping of a blob was answered while held", resourceMapBlob(22), creationsSucceed);
    requireItWaits("the creation of a Venus context was answered while held",
        contextCreate(5, protocol::venusCapsetId));
    HeldSetup venus;
    venus.beforeHold = [](OpenGate& open) {
        (void)sendOpen(open, contextCreate(5, protocol::venusCapsetId));
    };
    requireItWaits("a submission to a Venus context was answered while held",
        fencedEmptySubmit(5, heldFenceId), venus);
    requireItWaits("the end of a Venus context was answered while held", contextDestroy(5), venus);
}

/* A command that needs the display, the scanout or the 2D path waits too,
 * and so does a capability set the guest has not fetched. */
void theDisplayAndTheScanoutWait()
{
    protocol::GpuResourceFlush flush {};
    flush.header.type = static_cast<std::uint32_t>(GpuCommand::resourceFlush);
    flush.rectangle = {.x = 0, .y = 0, .width = 1, .height = 1};
    flush.resourceId = 11;
    const auto flushBytes = bytesOf(flush);
    requireItWaits("a flush was answered while held", {flushBytes.begin(), flushBytes.end()});
    protocol::GpuSetScanout scanout {};
    scanout.header.type = static_cast<std::uint32_t>(GpuCommand::setScanout);
    scanout.scanoutId = protocol::primaryScanoutId;
    scanout.resourceId = 11;
    scanout.rectangle = {.x = 0, .y = 0, .width = 8, .height = 8};
    const auto scanoutBytes = bytesOf(scanout);
    requireItWaits("a scanout was answered while held", {scanoutBytes.begin(), scanoutBytes.end()});
}

/* A fence the guest is owed when the gate closes could not retire while it is
 * closed, so it is answered then, without the renderer and with no request
 * to prompt it, closing the gate after the request's time or at the limit of
 * a wait for quiet. The guest's waits behind it end, and the fenced requests
 * after it are answered with their own fences, in the order they came, as they
 * are when no fence was owed: nothing is owed for the length of a hold.
 * Mutant: the fence is answered only when the gate opens, or the device is
 * not told of the closing. */
void aFenceOwedWhenTheGateClosesIsAnsweredAtOnce()
{
    for (const bool atTheLimit : {false, true}) {
        withOpenGate([&](OpenGate& open) {
            const auto draw = open.guest.post(fencedDraw(heldContextId, heldFenceId));
            open.guest.kickControl();
            awaitCondition([&] { return open.renderer.submissions() == 1; });
            settle(open.socket);
            require(open.guest.controlUsed() == 1, "the draw was answered before its fence retired");
            if (atTheLimit) {
                const auto result = open.gate.holdWhenQuiet(
                    std::chrono::milliseconds {50},
                    RequestGate::Clock::now() + std::chrono::milliseconds {150},
                    std::chrono::milliseconds {500});
                require(result.outcome == RequestGate::Quiet::limit,
                        "the gate closed before its limit with a fence owed");
            } else {
                require(open.gate.hold(std::chrono::milliseconds {500}));
            }
            awaitCondition([&] { return open.guest.controlUsed() == 2; });
            const auto calls = open.renderer.rendererCalls();
            const auto answer = open.guest.responseTo(draw);
            require(answer.type == static_cast<std::uint32_t>(GpuResponse::okNoData) &&
                        (answer.flags & protocol::gpuFlagFence) != 0 && answer.fenceId == heldFenceId,
                    "the fence the guest was owed was not answered when the gate closed");

            const auto info = open.guest.post(displayInfoQuery(), sizeof(protocol::GpuDisplayInfo));
            const auto sync = open.guest.post(fencedEmptySubmit(heldContextId, heldFenceId + 1));
            const auto unref = open.guest.post(resourceUnref(9));
            open.guest.kickControl();
            awaitCondition([&] { return open.guest.controlUsed() == 4; });
            settle(open.socket);
            require(open.guest.controlUsed() == 4 && open.renderer.rendererCalls() == calls,
                    "a request was not answered with a fence owed before the closing, or the renderer was asked");
            require(open.guest.responseType(info) == GpuResponse::okDisplayInfo);
            require(open.guest.responseTo(sync).fenceId == heldFenceId + 1,
                    "the fence of a request after the owed one was not answered");
            open.renderer.retireFences();
            open.gate.release();
            awaitCondition([&] { return open.guest.controlUsed() == 5; });
            settle(open.socket);
            require(open.guest.controlUsed() == 5, "an answered request was answered again");
            require(open.guest.responseType(unref) == GpuResponse::errorInvalidResource,
                    "the request that waited did not run when the gate opened");
        });
    }
}

/* The spool's bounds: a command that would pass either bound waits in its
 * ring, with the ones behind it, and everything runs in order when the gate
 * opens. The line of the gate's opening says how much was kept, that the
 * bound was reached, and what waited first.
 * Mutant: the entries are not counted. */
void theSpoolsEntriesAreBounded()
{
    HeldSetup setup;
    setup.renderer = [](FenceHoldingRenderer& renderer) { renderer.setHeldSpoolBounds(3, 1U << 20U); };
    const auto text = captureStdout([&] {
        withClosedGate([](Held& held) {
            std::vector<std::size_t> numbers;
            for (std::uint64_t fence = 1; fence <= 5; ++fence)
                numbers.push_back(send(held, fencedEmptySubmit(heldContextId, heldFenceId + fence)));
            held.guest.kickControl();
            awaitCondition([&] { return held.answered() == 3; });
            settle(held.socket);
            require(held.answered() == 3 && held.calls() == 0,
                    "the spool kept more than its bound, or asked the renderer");
            releaseAndRequireAnswersInOrder(held, numbers);
            /* The two that waited run as the guest sent them, with their fences. */
            require((held.events() == Events {
                        "submit 3", "submit 3", "submit 3", "submit 3", "fence 3", "submit 3", "fence 3"}),
                    "the commands did not run in the order they were sent");
        }, setup);
    });
    const auto bytes = 3U * fencedEmptySubmit(heldContextId, heldFenceId).size();
    require(text.find("held requests: waited=2 answered=0 spooled=3 peak_entries=3 peak_bytes=" +
                      std::to_string(bytes) +
                      " bound_reached=1 first_parked=SUBMIT_3D ctx=3 fence size=0") != std::string::npos,
            "the line of what the hold did is not as expected: " + text);
}

void theSpoolsBytesAreBounded()
{
    HeldSetup setup;
    const auto size = fencedEmptySubmit(heldContextId, heldFenceId).size();
    setup.renderer = [size](FenceHoldingRenderer& renderer) {
        renderer.setHeldSpoolBounds(100, 3U * size + 1U);
    };
    withClosedGate([](Held& held) {
        std::vector<std::size_t> numbers;
        for (std::uint64_t fence = 1; fence <= 4; ++fence)
            numbers.push_back(send(held, fencedEmptySubmit(heldContextId, heldFenceId + fence)));
        held.guest.kickControl();
        awaitCondition([&] { return held.answered() == 3; });
        settle(held.socket);
        require(held.answered() == 3 && held.calls() == 0,
                "the spool kept more than its bytes' bound, or asked the renderer");
        releaseAndRequireAnswersInOrder(held, numbers);
    }, setup);
}

/* The backing the held rows give a resource: the guest's page at the offset
 * of resourceAttachBacking(), 128 bytes. */
constexpr std::size_t backingOffset = 0x300;
constexpr std::size_t backingLength = 0x80;

[[nodiscard]] std::vector<std::uint8_t> backingPattern(std::uint8_t first)
{
    std::vector<std::uint8_t> bytes(backingLength);
    for (std::size_t index = 0; index < bytes.size(); ++index)
        bytes[index] = static_cast<std::uint8_t>(first + index);
    return bytes;
}

/* A resource with its backing made while the gate was open, whose bytes the
 * guest has written. */
[[nodiscard]] HeldSetup withABackedResource(std::uint8_t first, std::uint32_t bind = 2)
{
    HeldSetup setup = creationsSucceed;
    setup.beforeHold = [first, bind](OpenGate& open) {
        (void)sendOpen(open, resourceCreate3d(
            heldContextId, 11, bind == 2 ? pipeTexture2d : pipeBuffer, bind));
        (void)sendOpen(open, resourceAttachBacking(11));
        const auto pattern = backingPattern(first);
        std::memcpy(open.guest.memory().data() + backingOffset, pattern.data(), pattern.size());
    };
    return setup;
}

/* A transfer to the host is answered while the gate is closed with the bytes it
 * reads copied from the guest's backing as they were when it arrived, from its
 * offset on, and it runs on the copy when the gate opens, whatever the guest
 * has put in its pages meanwhile. A transfer from the host, one of a resource
 * a kept command made, one whose copy would pass the spool's bytes, one of a
 * buffer that keeps its storage in the guest's pages, and one of a Venus
 * context wait.
 * Mutant: the transfer reads the guest's pages when it runs, or waits, or the
 * copy is not bounded. */
void aTransferToTheHostIsKeptWithTheBytesItReads()
{
    for (const std::uint64_t offset : {std::uint64_t {0}, std::uint64_t {0x10}}) {
        withClosedGate([offset](Held& held) {
            const auto transfer = send(held, transferHost3d(
                GpuCommand::transferToHost3d, heldContextId, 11, offset));
            const auto behind = send(held, fencedEmptySubmit(heldContextId, heldFenceId));
            requireAnsweredWithoutTheGpu(held, 2, "a transfer to the host was not answered while held");
            requireAnswersInOrder(held, {transfer, behind});
            /* The guest reuses its pages once the transfer is answered. */
            const auto reused = backingPattern(0xa0);
            std::memcpy(held.guest.memory().data() + backingOffset, reused.data(), reused.size());
            held.renderer.retireFences();
            held.gate.release();
            awaitCondition([&] { return !held.renderer.transferredBytes().empty(); });
            settle(held.socket);
            const auto sent = held.renderer.transferredBytes();
            require(sent.size() == 1, "the transfer ran more than once");
            const auto expected = backingPattern(0x20);
            require(sent[0].size() == backingLength - offset &&
                        std::equal(sent[0].begin(), sent[0].end(),
                            expected.begin() + static_cast<std::ptrdiff_t>(offset)),
                    "the transfer did not run on the bytes the guest had written when it sent it");
            require(held.answered() == 2, "a request was answered twice");
        }, withABackedResource(0x20));
    }

    requireItWaits("a transfer from the host was answered while held",
        transferHost3d(GpuCommand::transferFromHost3d, heldContextId, 11), withABackedResource(0x20));
    requireItWaits("a transfer past the end of the backing was answered while held",
        transferHost3d(GpuCommand::transferToHost3d, heldContextId, 11, backingLength), withABackedResource(0x20));
    requireItWaits("a transfer of a buffer in the guest's pages was answered while held",
        transferHost3d(GpuCommand::transferToHost3d, heldContextId, 11), withABackedResource(0x20, virglBindCustom));
    requireItWaits("a transfer of a resource that does not exist was answered while held",
        transferHost3d(GpuCommand::transferToHost3d, heldContextId, 12), withABackedResource(0x20));

    /* A resource a kept command ended is gone, though the device still has it. */
    withClosedGate([](Held& held) {
        const auto end = send(held, resourceUnref(11));
        const auto transfer = send(held, transferHost3d(GpuCommand::transferToHost3d, heldContextId, 11));
        requireAnsweredWithoutTheGpu(held, 1, "the end of a resource was not answered while held");
        held.gate.release();
        awaitCondition([&] { return held.answered() == 2; });
        requireAnswersInOrder(held, {end, transfer});
        require(held.guest.responseType(transfer) == GpuResponse::errorInvalidResource &&
                    held.renderer.transferredBytes().empty(),
                "a transfer of a resource a kept command ended was kept");
    }, withABackedResource(0x20));

    /* A resource made by a kept command has no backing of the device's yet. */
    withClosedGate([](Held& held) {
        const auto made = send(held, resourceCreate3d(heldContextId, 12));
        const auto backed = send(held, resourceAttachBacking(12));
        const auto transfer = send(held, transferHost3d(GpuCommand::transferToHost3d, heldContextId, 12));
        requireAnsweredWithoutTheGpu(held, 2,
            "the creation and the backing of a resource were not answered while held");
        held.gate.release();
        awaitCondition([&] { return held.answered() == 3; });
        requireAnswersInOrder(held, {made, backed, transfer});
        require(held.renderer.transferredBytes().empty(),
                "a transfer of a resource made while held ran on a copy of pages it had no backing for");
    }, withABackedResource(0x20));

    /* A copy that would pass the spool's bytes waits, and is reported. */
    HeldSetup small = withABackedResource(0x20);
    const auto before = small.renderer;
    small.renderer = [before](FenceHoldingRenderer& renderer) {
        before(renderer);
        renderer.setHeldSpoolBounds(64, sizeof(protocol::GpuTransferHost3d) + backingLength - 1U);
    };
    const auto text = captureStdout([&] {
        requireItWaits("a transfer whose copy passes the spool's bytes was answered while held",
            transferHost3d(GpuCommand::transferToHost3d, heldContextId, 11), small);
    });
    require(text.find("bound_reached=1") != std::string::npos,
            "the line of what the hold did does not say the bound was reached: " + text);

    /* The copies count against the spool's bytes: the second of two transfers
     * that would not fit together waits. */
    HeldSetup two = withABackedResource(0x20);
    const auto prepared = two.renderer;
    two.renderer = [prepared](FenceHoldingRenderer& renderer) {
        prepared(renderer);
        renderer.setHeldSpoolBounds(
            64, sizeof(protocol::GpuTransferHost3d) + backingLength + 100U);
    };
    withClosedGate([](Held& held) {
        const auto first = send(held, transferHost3d(GpuCommand::transferToHost3d, heldContextId, 11));
        const auto second = send(held, transferHost3d(GpuCommand::transferToHost3d, heldContextId, 11));
        requireAnsweredWithoutTheGpu(held, 1,
            "the second transfer was answered although the copies would pass the spool's bytes");
        held.gate.release();
        awaitCondition([&] { return held.answered() == 2; });
        requireAnswersInOrder(held, {first, second});
    }, two);
}

/* A command that names a resource whose creation is parked is parked too, and
 * everything runs in the order it came: the device's view of the numbers has
 * not seen the creation, and a kept command is judged by the view, so the
 * backing and the end of such a buffer are not kept ahead of its creation.
 * A draw sent after them is answered meanwhile.
 * Mutant: a command that names an unknown number is kept. */
void aCommandNamingAParkedCreationIsParkedToo()
{
    withClosedGate([](Held& held) {
        const auto create = send(held, resourceCreate3d(heldContextId, 30, pipeBuffer, virglBindCustom));
        const auto attach = send(held, resourceAttachBacking(30));
        const auto attachContext = send(held, contextAttachResource(heldContextId, 30));
        const auto end = send(held, resourceUnref(30));
        const auto draw = send(held, fencedEmptySubmit(heldContextId, heldFenceId));
        requireAnsweredWithoutTheGpu(held, 1,
            "a command was answered ahead of the creation it names, or the draw behind it was not");
        require(held.guest.responseTo(draw).fenceId == heldFenceId);
        held.renderer.retireFences();
        held.gate.release();
        awaitCondition([&] { return held.answered() == 5; });
        settle(held.socket);
        require(held.answered() == 5, "a request was answered twice");
        requireAnswersInOrder(held, {draw, create, attach, attachContext, end});
        require(held.guest.responseType(create) == GpuResponse::okNoData &&
                    held.guest.responseType(end) == GpuResponse::okNoData,
                "the parked creation, or what names it, was refused when the gate opened");
    }, creationsSucceed);
}

/* A transfer to the host is not kept behind a request that waits and may write
 * the guest's pages: the readback ahead of it writes the backing it would copy,
 * so the copy would be of bytes the guest's order has already replaced. It
 * waits, in its place, and runs on the pages when the readback has written
 * them. A request after it that needs nothing of the host is answered meanwhile.
 * Mutant: the transfer is kept whatever waits ahead of it, or only when the
 * readback names another resource. */
void aTransferBehindAParkedReadbackRunsOnWhatTheReadbackWrote()
{
    /* The readback is of the resource the transfer names, and of another that
     * shares its pages. */
    for (const std::uint32_t readOf : {11U, 12U}) {
        auto setup = withABackedResource(0x20);
        const auto base = setup.renderer;
        setup.renderer = [base](FenceHoldingRenderer& renderer) {
            base(renderer);
            renderer.readbackWrites(0x77);
        };
        const auto before = setup.beforeHold;
        setup.beforeHold = [before](OpenGate& open) {
            before(open);
            (void)sendOpen(open, resourceCreate3d(heldContextId, 12, pipeTexture2d, 2));
            (void)sendOpen(open, resourceAttachBacking(12));
        };
        withClosedGate([readOf](Held& held) {
            const auto readback = send(held, transferHost3d(GpuCommand::transferFromHost3d, heldContextId, readOf));
            const auto upload = send(held, transferHost3d(GpuCommand::transferToHost3d, heldContextId, 11));
            const auto draw = send(held, fencedEmptySubmit(heldContextId, heldFenceId));
            requireAnsweredWithoutTheGpu(held, 1,
                "the transfer behind a parked readback was answered while held, or the draw behind it was not");
            require(held.guest.controlUsedHead(held.answeredAtHold) == 2U * draw);
            held.renderer.retireFences();
            held.gate.release();
            awaitCondition([&] { return held.answered() == 3; });
            settle(held.socket);
            require(held.answered() == 3, "a request was answered twice");
            requireAnswersInOrder(held, {draw, readback, upload});
            const auto ran = held.renderer.pageTransfers();
            require(ran.size() == 1 && !ran[0].empty() && ran[0][0] == 0x77 &&
                        held.renderer.transferredBytes().empty(),
                    "the transfer ran on bytes from before the readback");
        }, setup);
    }
}

/* The same for a transfer behind a parked request that names its resource: a
 * detach that carries a fence waits behind a fenced request that waits (the
 * guest retires its fences in order), and a transfer that carries none adds
 * nothing to the order of the fences, so it would copy the backing the detach
 * leaves in place. It waits behind the detach, and runs when the gate opens, on
 * the resource the detach left without backing.
 * Mutant: a transfer is kept whatever parked request names its resource. */
void aTransferBehindAParkedRequestNamingItsResourceWaits()
{
    withClosedGate([](Held& held) {
        /* A transfer of a resource the device does not know of waits, and its
         * fence holds the later ones. */
        const auto head = send(held, withFence(
            transferHost3d(GpuCommand::transferToHost3d, heldContextId, 12), heldFenceId));
        const auto detach = send(held, withFence(resourceDetachBacking(11), heldFenceId + 1));
        const auto upload = send(held, transferHost3d(GpuCommand::transferToHost3d, heldContextId, 11));
        requireNoAnswer(held,
            "the detach was answered ahead of a fence, or the transfer behind it was answered while held");
        held.renderer.retireFences();
        held.gate.release();
        awaitCondition([&] { return held.answered() == 3; });
        settle(held.socket);
        require(held.answered() == 3, "a request was answered twice");
        std::vector<std::size_t> answered;
        for (std::size_t position = 0; position < 3; ++position)
            answered.push_back(held.guest.controlUsedHead(held.answeredAtHold + position) / 2U);
        std::sort(answered.begin(), answered.end());
        require((answered == std::vector<std::size_t> {head, detach, upload}),
                "a request was not answered once the gate opened");
        require(held.renderer.transferredBytes().empty(),
                "the transfer ran on a copy of the backing the detach had ended");
    }, withABackedResource(0x20));
}

/* The copy of a kept transfer is taken across every piece of backing it reads:
 * from its offset to the end of the backing, whichever pieces of the guest's
 * page they are.
 * Mutant: the copy takes the first piece only, or restarts at each. */
void aKeptTransferCopiesAcrossSeveralPiecesOfBacking()
{
    const std::vector<std::pair<std::size_t, std::size_t>> pieces {
        {0x300, 0x30}, {0x340, 0x20}, {0x380, 0x40}};
    HeldSetup setup = creationsSucceed;
    setup.beforeHold = [pieces](OpenGate& open) {
        (void)sendOpen(open, resourceCreate3d(heldContextId, 11, pipeTexture2d, 2));
        (void)sendOpen(open, resourceAttachBackingEntries(11, pieces));
        std::uint8_t value = 0x10;
        for (const auto& [offset, length] : pieces) {
            for (std::size_t index = 0; index < length; ++index)
                open.guest.memory()[offset + index] = value++;
        }
    };
    constexpr std::uint64_t offset = 0x38;
    withClosedGate([&pieces](Held& held) {
        std::vector<std::uint8_t> expected;
        for (const auto& [start, length] : pieces) {
            for (std::size_t index = 0; index < length; ++index)
                expected.push_back(held.guest.memory()[start + index]);
        }
        expected.erase(expected.begin(), expected.begin() + offset);
        const auto upload = send(held, transferHost3d(
            GpuCommand::transferToHost3d, heldContextId, 11, offset));
        requireAnsweredWithoutTheGpu(held, 1, "the transfer was not answered while held");
        /* The guest reuses all of its pages once it is answered. */
        for (const auto& [start, length] : pieces)
            std::memset(held.guest.memory().data() + start, 0xee, length);
        held.gate.release();
        awaitCondition([&] { return !held.renderer.transferredBytes().empty(); });
        settle(held.socket);
        const auto sent = held.renderer.transferredBytes();
        require(sent.size() == 1 && sent[0] == expected,
                "the copy did not run on the bytes of every piece of the backing");
        require(held.answered() == 1 && held.guest.responseTo(upload).type != 0);
    }, setup);
}

/* A buffer the renderer keeps in the guest's own pages (a PIPE_BUFFER with the
 * CUSTOM or the STAGING bind) reads and writes those pages when it is created,
 * backed, unbacked and ended, and so does an inline write into it, and the
 * guest may have reused the pages by the time a kept command runs: all of
 * these wait in their ring, with the request behind them. A buffer of any
 * other bind, and a texture that carries the same bit, are kept as before.
 * Mutant: the buffers are not told apart (they are kept like any resource). */
void aBufferInTheGuestsPagesWaits()
{
    for (const auto bind : {virglBindCustom, virglBindStaging}) {
        requireItWaits("the creation of a buffer in the guest's pages was answered while held",
            resourceCreate3d(heldContextId, 30, pipeBuffer, bind), creationsSucceed);
    }
    HeldSetup made = creationsSucceed;
    made.beforeHold = [](OpenGate& open) {
        (void)sendOpen(open, resourceCreate3d(heldContextId, 30, pipeBuffer, virglBindCustom));
        (void)sendOpen(open, resourceCreate3d(heldContextId, 31, pipeBuffer, virglBindStaging));
    };
    for (const std::uint32_t id : {30U, 31U}) {
        requireItWaits("the backing of a buffer in the guest's pages was attached while held",
            resourceAttachBacking(id), made);
        requireItWaits("the backing of a buffer in the guest's pages was detached while held",
            resourceDetachBacking(id), made);
        requireItWaits("a buffer in the guest's pages was ended while held", resourceUnref(id), made);
    }
    requireItWaits("an inline write was answered while held",
        submitOf(heldContextId, heldFenceId, {virglCommand(8, 0), virglCommand(9, 0)}));

    withClosedGate([](Held& held) {
        (void)send(held, resourceCreate3d(heldContextId, 40, pipeBuffer, 1U << 4U));
        (void)send(held, resourceCreate3d(heldContextId, 41, pipeTexture2d, virglBindCustom));
        (void)send(held, resourceAttachBacking(40));
        (void)send(held, resourceDetachBacking(40));
        (void)send(held, resourceUnref(40));
        requireAnsweredWithoutTheGpu(held, 5,
            "a buffer that is not in the guest's pages, or a texture, was not kept while held");
    }, creationsSucceed);
}

/* The numbers the kept commands made and ended are remembered until the spool
 * is empty, and a gate that closes again before then, over and over, does not
 * let it be: what is remembered is bounded as the spool is, and a command
 * that would add a number past the bound waits in its ring. Here the spool has
 * a command in it throughout, as each hold keeps one more and each release
 * runs one, and the bound is eight.
 * Mutant: the numbers are not counted. */
void theViewOfKeptNumbersIsBoundedAcrossReHolds()
{
    FenceHoldingRenderer renderer;
    renderer.setCreationsSucceed(true);
    renderer.setHeldSpoolBounds(8, 1U << 20U);
    VirtioGpuDevice device {renderer, noGuestReads, noGuestMappings};
    const auto context = contextCreate(heldContextId);
    require(!device.process(context, false).empty());
    constexpr auto room = sizeof(protocol::GpuControlHeader);
    const auto keep = [&](const std::vector<std::uint8_t>& request) {
        return device.processHeld(request, false, false, room).answered;
    };
    std::size_t kept = 0;
    require(keep(fencedEmptySubmit(heldContextId, heldFenceId)));
    std::size_t spooled = 1;
    for (std::uint32_t id = 1; id <= 40; ++id) {
        if (keep(resourceCreate3d(heldContextId, id))) {
            ++kept;
            ++spooled;
        }
        /* The release runs one command, and the gate closes again. */
        if (spooled > 1) {
            (void)device.replayOneSpooled();
            --spooled;
        }
    }
    require(kept == 8, "the numbers of the kept commands were not bounded: " + std::to_string(kept));
    require(device.takeHeldFigures().boundReached, "the bound was not reported");
    while (device.hasSpooledWork())
        (void)device.replayOneSpooled();
    require(keep(resourceCreate3d(heldContextId, 100)),
            "the view of the kept numbers was not released once the spool had run");
}

/* The replay of a context's end reports it: the transport forgets what it
 * learned of the context's fences, as it does for the end a guest sends
 * through an open gate, so that a context that is given the same number does
 * not inherit its history.
 * Mutant: the replay reports no context. */
void aReplayedContextEndIsReported()
{
    FenceHoldingRenderer renderer;
    renderer.setCreationsSucceed(true);
    VirtioGpuDevice device {renderer, noGuestReads, noGuestMappings};
    require(!device.process(contextCreate(heldContextId), false).empty());
    constexpr auto room = sizeof(protocol::GpuControlHeader);
    require(device.processHeld(contextDestroy(heldContextId), false, false, room).answered);
    require(device.processHeld(contextCreate(heldContextId), false, false, room).answered);
    const auto ended = device.replayOneSpooled();
    require(ended.has_value() && *ended == heldContextId,
            "the replay of a context's end did not report the context");
    require(!device.replayOneSpooled().has_value(),
            "the replay of a context's creation reported a context that ended");
}

/* The spool runs in the order it was kept and carries no fence: the renderer
 * is asked for each command once and for no fence, and no command is
 * answered twice.
 * Mutant: the replay leaves the fence flag on (the renderer is asked for a
 * fence for each command that carried one), or runs the newest first. */
void theSpoolRunsInOrderWithoutItsFences()
{
    HeldSetup setup = creationsSucceed;
    withClosedGate([](Held& held) {
        std::vector<std::size_t> numbers;
        numbers.push_back(send(held, resourceCreate3d(heldContextId, 11)));
        numbers.push_back(send(held, contextAttachResource(heldContextId, 11)));
        numbers.push_back(send(held, fencedDraw(heldContextId, heldFenceId)));
        numbers.push_back(send(held, mixedSubmit(heldFenceId + 1)));
        numbers.push_back(send(held, fencedEmptySubmit(heldContextId, heldFenceId + 2)));
        numbers.push_back(send(held, resourceUnref(11)));
        requireAnsweredWithoutTheGpu(held, 6, "a command was not answered while the gate was closed");
        requireAnswersInOrder(held, numbers);
        held.gate.release();
        awaitCondition([&] { return held.events().size() == 6; });
        settle(held.socket);
        require((held.events() == Events {
                    "createResource3d 11", "attachResource 3 11", "submit 3", "submit 3", "submit 3", "unref 11"}),
                "the spool did not run in the order it was kept, or asked for a fence");
        require(held.renderer.fencesCreated() == 0 && held.answered() == 6);
    }, setup);
}

/* A gate that closes again while the spool runs stops after the command that
 * is running: the rest stays, and runs when the gate opens next, before any
 * request.
 * Mutant: the spool runs whole inside one entry of the gate. */
void aGateThatClosesAgainStopsTheReplay()
{
    HeldSetup setup;
    setup.renderer = [](FenceHoldingRenderer& renderer) {
        renderer.setSubmitDelay(std::chrono::milliseconds {300});
    };
    withClosedGate([](Held& held) {
        for (std::uint64_t fence = 1; fence <= 3; ++fence)
            (void)send(held, fencedEmptySubmit(heldContextId, heldFenceId + fence));
        requireAnsweredWithoutTheGpu(held, 3, "a command was not answered while the gate was closed");
        held.gate.release();
        awaitCondition([&] { return !held.renderer.submitTimes().empty(); });
        /* Closes once the command that runs has ended. */
        require(held.gate.hold(std::chrono::milliseconds {2000}), "the running command did not end");
        std::this_thread::sleep_for(std::chrono::milliseconds {500});
        require(held.renderer.submissions() == 1,
                "the replay went on after the gate closed again");
        held.gate.release();
        awaitCondition([&] { return held.renderer.submissions() == 3; });
        settle(held.socket);
        require(held.answered() == 3, "a command was answered again when it ran");
    }, setup);
}

/* A gate that discards, because the guest is ending, drops the spool: nothing
 * of it reaches the renderer, even once the gate is open again. The
 * requests that waited are completed without running.
 * Mutant: the discard leaves the spool, which runs at the next opening. */
void aDiscardDropsTheSpool()
{
    withClosedGate([](Held& held) {
        (void)send(held, resourceCreate3d(heldContextId, 11));
        (void)send(held, fencedDraw(heldContextId, heldFenceId));
        requireAnsweredWithoutTheGpu(held, 2, "a command was not answered while the gate was closed");
        (void)send(held, transferHost3d(GpuCommand::transferToHost3d, heldContextId, 11));
        (void)send(held, fencedEmptySubmit(heldContextId, heldFenceId + 1));
        held.guest.kickControl();
        settle(held.socket);
        require(held.gate.discard());
        awaitCondition([&] { return held.answered() == 4; });
        require(held.calls() == 0, "the discard reached the renderer");
        held.gate.release();
        settle(held.socket);
        std::this_thread::sleep_for(std::chrono::milliseconds {400});
        require(held.events().empty() && held.calls() == 0,
                "the spool ran after the discard, when the gate opened");
    }, creationsSucceed);
}

/* The end of the connection while the gate is closed resets the device, and
 * the spool goes with it: what it made, which the renderer never heard of, is
 * neither made nor undone on the renderer.
 * Mutant: the reset runs the spool. */
void aResetDropsTheSpool()
{
    FenceHoldingRenderer renderer;
    renderer.setCreationsSucceed(true);
    auto server = makeGpuVhostUserServerOnDependencies(std::make_shared<PlainDisplay>(), renderer);
    const auto gate = std::make_shared<RequestGate>();
    server->setRequestGate(gate);
    withServerConnection(*server, [&](int socket) {
        GpuGuest guest(socket, true);
        (void)guest.post(contextCreate(heldContextId));
        guest.kickControl();
        awaitCondition([&] { return guest.controlUsed() == 1; });
        require(gate->hold(std::chrono::milliseconds {500}), "the gate did not close");
        const auto calls = renderer.rendererCalls();
        (void)guest.post(contextCreate(5));
        (void)guest.post(resourceCreate3d(5, 11));
        guest.kickControl();
        awaitCondition([&] { return guest.controlUsed() == 3; });
        settle(socket);
        require(renderer.rendererCalls() == calls, "a command reached the renderer while held");
        /* The connection ends with the gate still closed. */
    });
    gate->release();
    const auto events = renderer.events();
    require(!mentions(events, "5") && !mentions(events, "11"),
            "the renderer heard of what the spool kept, which the reset dropped");
    require(renderer.contextsDestroyed() == 1, "the reset did not end the context that was made");
}

/* A short hold, as Picture in Picture's, in which the guest sends a few
 * commands that the device keeps: they run when the gate opens, and a second
 * hold keeps and runs as cleanly, with the figures of each in the line of its
 * opening.
 * Mutant: the view of the kept commands is not released when the spool has
 * run (the creation of a number the first hold ended waits in the second). */
void aShortHoldReplaysCleanly()
{
    std::string errors;
    const auto text = captureStdout([&] {
        errors = captureOutput(STDERR_FILENO, [] {
            withClosedGate([](Held& held) {
                (void)send(held, fencedDraw(heldContextId, heldFenceId));
                /* The renderer refuses it when it runs, which the guest was
                 * not told. */
                (void)send(held, resourceCreate3d(heldContextId, 12));
                (void)send(held, fencedEmptySubmit(heldContextId, heldFenceId + 1));
                requireAnsweredWithoutTheGpu(held, 3, "a command was not answered while the gate was closed");
                held.gate.release();
                awaitCondition([&] { return held.events().size() == 3; });
                settle(held.socket);
                require((held.events() == Events {"submit 3", "createResource3d 12", "submit 3"}),
                        "the replay did not run every command, in order, past the one that failed");
                require(held.gate.hold(std::chrono::milliseconds {500}));
                const auto before = held.guest.controlUsed();
                held.guest.takeCalls();
                /* The number the refused creation named is free, as the device
                 * has it, and the view of what was kept is gone. */
                (void)send(held, resourceCreate3d(heldContextId, 12));
                held.guest.kickControl();
                awaitCondition([&] { return held.guest.controlUsed() == before + 1; });
                held.gate.release();
                awaitCondition([&] { return held.events().size() == 4; });
                settle(held.socket);
                require(held.guest.controlUsed() == before + 1, "a command was answered when it ran");
            });
        });
    });
    const auto first = text.find("held requests: waited=0 answered=0 spooled=3 peak_entries=3");
    require(first != std::string::npos, "the first hold's line is missing: " + text);
    require(text.find("held requests: waited=0 answered=0 spooled=1 peak_entries=1", first) != std::string::npos,
            "the second hold's line is missing, or carries the first's figures: " + text);
    /* One line for each replay, whatever failed in it. */
    const auto failure = errors.find("Virtio-GPU held replay: 1 command(s) failed, the first command 0x0204");
    require(failure != std::string::npos, "the failed command was not logged: " + errors);
    require(errors.find("Virtio-GPU held replay", failure + 1) != std::string::npos &&
                errors.find("Virtio-GPU held replay", errors.find("Virtio-GPU held replay", failure + 1) + 1) ==
                    std::string::npos,
            "the failures were not logged once for each replay: " + errors);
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
        {"queries", queriesAreAnsweredFromTheDevicesOwnFigures},
        {"cached-capset", aCachedCapsetIsAnsweredAndAnUncachedOneWaits},
        {"mixed-submission", aMixedFencedSubmissionIsKeptAndAnswered},
        {"number-reuse", aNumberReusedWhileHeldIsAnsweredAsItWillBe},
        {"number-in-use", aCreationOfANumberInUseWaitsToBeRefused},
        {"backing", aBackingIsAttachedAndDetachedInOrder},
        {"blob-end", aBlobsEndIsKeptUnlessItIsVenus},
        {"commands-that-need-the-host", aSubmissionOfCommandsThatNeedTheHostWaits},
        {"flush-padding", thePaddingOfAFlushIsKept},
        {"needs-the-host", whatNeedsTheHostWaits},
        {"display-and-scanout", theDisplayAndTheScanoutWait},
        {"fence-owed", aFenceOwedWhenTheGateClosesIsAnsweredAtOnce},
        {"bound-entries", theSpoolsEntriesAreBounded},
        {"bound-bytes", theSpoolsBytesAreBounded},
        {"replay-order", theSpoolRunsInOrderWithoutItsFences},
        {"guest-page-buffers", aBufferInTheGuestsPagesWaits},
        {"named-by-parked", aCommandNamingAParkedCreationIsParkedToo},
        {"transfer-to-host", aTransferToTheHostIsKeptWithTheBytesItReads},
        {"transfer-after-readback", aTransferBehindAParkedReadbackRunsOnWhatTheReadbackWrote},
        {"transfer-after-named", aTransferBehindAParkedRequestNamingItsResourceWaits},
        {"transfer-pieces", aKeptTransferCopiesAcrossSeveralPiecesOfBacking},
        {"pipe-resource-blob", aPipeResourceAndTheBlobNamingItWait},
        {"bound-view", theViewOfKeptNumbersIsBoundedAcrossReHolds},
        {"replay-context-end", aReplayedContextEndIsReported},
        {"re-hold", aGateThatClosesAgainStopsTheReplay},
        {"discard", aDiscardDropsTheSpool},
        {"reset", aResetDropsTheSpool},
        {"short-hold", aShortHoldReplaysCleanly},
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
    std::puts("gpu held spool ok");
    return 0;
}
