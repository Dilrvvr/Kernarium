// SPDX-License-Identifier: GPL-2.0-or-later
// Which guest processes have a request waiting behind a closed request gate:
// the production Virtio-GPU device behind the production transport, with the
// gate the runtime closes while the application is in the background and the
// guest keeps running (Andarium's Keep media playing). The gate keeps the
// contexts whose requests the device left unanswered, and the runtime hands the
// application their owners (heldWaiterProcesses), which the application freezes
// until the gate opens: a process that waits on the held GPU for longer than
// its own watchdog allows kills itself.
#include "held_gate_support.hpp"

#include "held_waiters.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <functional>
#include <string>
#include <thread>

namespace uml::gpu::testing {
namespace {

/* Contexts of processes the guest kernel named, and of one it did not. */
constexpr std::uint32_t chromeGpuContext = 5;
constexpr std::uint32_t chromeSecondContext = 6;
constexpr std::uint32_t unnamedContext = 7;
constexpr std::uint32_t otherProcessContext = 8;
constexpr std::uint32_t chromeGpuPid = 2400;
constexpr std::uint32_t otherProcessPid = 3100;

/* A context the guest creates with a debug name, as a guest kernel with the
 * process naming gives it: the name, then "|pid=<tgid>|comm=<command>". */
[[nodiscard]] std::vector<std::uint8_t> namedContextCreate(
    std::uint32_t contextId, const std::string& debugName)
{
    protocol::GpuContextCreate create {};
    create.header.type = static_cast<std::uint32_t>(GpuCommand::contextCreate);
    create.header.contextId = contextId;
    create.nameLength = static_cast<std::uint32_t>(debugName.size());
    create.contextInit = protocol::virglCapsetId;
    require(debugName.size() <= create.debugName.size());
    std::memcpy(create.debugName.data(), debugName.data(), debugName.size());
    const auto bytes = bytesOf(create);
    return {bytes.begin(), bytes.end()};
}

[[nodiscard]] std::string kernelName(std::uint32_t pid, const std::string& command)
{
    return "gl|pid=" + std::to_string(pid) + "|comm=" + command;
}

[[nodiscard]] std::string commandOf(const ProcessIdentity& process)
{
    return {process.command.data()};
}

/* Contexts made before the gate closes: the named ones of the processes the
 * kernel named, and optionally one it did not. A guest page holds only a few
 * requests of this size, so a row makes the contexts it uses. */
struct NamedContext {
    std::uint32_t context;
    std::uint32_t pid;
    std::string command;
};

HeldSetup withNamedContexts(std::vector<NamedContext> named, bool unnamed = false)
{
    HeldSetup setup;
    setup.renderer = [](FenceHoldingRenderer& renderer) { renderer.setCreationsSucceed(true); };
    setup.beforeHold = [named = std::move(named), unnamed](OpenGate& open) {
        for (const auto& context : named)
            (void)sendOpen(open, namedContextCreate(context.context, kernelName(context.pid, context.command)));
        if (unnamed)
            (void)sendOpen(open, contextCreate(unnamedContext));
    };
    return setup;
}

const NamedContext chromeGpu {chromeGpuContext, chromeGpuPid, "ileged_process0"};
const NamedContext chromeSecond {chromeSecondContext, chromeGpuPid, "ileged_process0"};
const NamedContext otherProcess {otherProcessContext, otherProcessPid, "droid.launcher3"};

/* A request that stays parked however much else the device learns to keep: an
 * inline write into a buffer, which reads the guest's pages. */
[[nodiscard]] std::vector<std::uint8_t> parkedSubmit(std::uint32_t context)
{
    return submitOf(context, 0, {virglCommand(8, 0), virglCommand(9, 0)});
}

[[nodiscard]] std::vector<std::uint32_t> waitingContexts(const Held& held)
{
    std::array<std::uint32_t, RequestGate::maximumWaiters> contexts {};
    const auto count = held.gate.waiters(contexts);
    return {contexts.begin(), contexts.begin() + static_cast<std::ptrdiff_t>(count)};
}

/* The server has taken what the guest sent, and the gate holds `count` waiting
 * contexts: the kick reaches the server on its own channel, so the settle of
 * the socket does not say the queue was walked. */
void settleRequests(Held& held, std::size_t count)
{
    held.guest.kickControl();
    settle(held.socket);
    awaitCondition([&] { return waitingContexts(held).size() == count; });
}

[[nodiscard]] std::vector<ProcessIdentity> waitingProcesses(Held& held, std::size_t room = 16)
{
    std::vector<ProcessIdentity> processes(room);
    const auto count = heldWaiterProcesses(held.gate, held.renderer.graphicsLedger(), processes);
    processes.resize(count);
    return processes;
}

/* A request the device leaves unanswered names its context's process, and a
 * context the kernel did not name names none.
 * Mutant: the transport notes no waiter, or the device names no requester. */
void aWaitingRequestNamesItsProcess()
{
    withClosedGate([](Held& held) {
        require(waitingContexts(held).empty() && waitingProcesses(held).empty(),
            "a gate that waits for nobody named a process");
        (void)send(held, parkedSubmit(chromeGpuContext));
        (void)send(held, parkedSubmit(unnamedContext));
        settleRequests(held, 2);
        require(held.answered() == 0 && held.calls() == 0);
        require(waitingContexts(held) == std::vector<std::uint32_t> {chromeGpuContext, unnamedContext},
            "the contexts of the waiting requests were not the gate's");
        const auto processes = waitingProcesses(held);
        require(processes.size() == 1 && processes[0].pid == chromeGpuPid &&
                    commandOf(processes[0]) == "ileged_process0",
            "the process of the waiting request was not named, or a context the kernel did not name was");
    }, withNamedContexts({chromeGpu}, true));
}

/* A request the device answered and keeps to run at the opening is not
 * waiting: its process need not be frozen, because it was answered.
 * Mutant: the transport notes every request it offers, answered or not. */
void aKeptRequestDoesNotCount()
{
    withClosedGate([](Held& held) {
        const auto finish = send(held, glFinishSubmit(otherProcessContext, heldFenceId));
        const auto query = send(held, displayInfoQuery(), sizeof(protocol::GpuDisplayInfo));
        requireAnsweredWithoutTheGpu(held, 2, "the kept request and the query were not answered while held");
        (void)finish;
        (void)query;
        require(waitingContexts(held).empty() && waitingProcesses(held).empty(),
            "a request the gate answered was counted as waiting");
        /* What waits behind a request that was answered still counts. */
        (void)send(held, parkedSubmit(otherProcessContext));
        settleRequests(held, 1);
        const auto processes = waitingProcesses(held);
        require(processes.size() == 1 && processes[0].pid == otherProcessPid,
            "the request that waits was not named after the ones that were answered");
    }, withNamedContexts({otherProcess}));
}

/* A process with two contexts that both wait is named once, and no more
 * processes than the caller has room for are handed up.
 * Mutant: the processes are not deduplicated, or the room is not honoured. */
void aProcessIsNamedOnceWhateverItsContextsAndTheRoomBoundsThem()
{
    withClosedGate([](Held& held) {
        (void)send(held, parkedSubmit(chromeGpuContext));
        (void)send(held, parkedSubmit(chromeSecondContext));
        (void)send(held, parkedSubmit(otherProcessContext));
        settleRequests(held, 3);
        const auto processes = waitingProcesses(held);
        require(processes.size() == 2 && processes[0].pid == chromeGpuPid &&
                    processes[1].pid == otherProcessPid,
            "a process with two waiting contexts was not named once, in the order it began to wait");
        const auto room = waitingProcesses(held, 1);
        require(room.size() == 1 && room[0].pid == chromeGpuPid,
            "more processes than the caller's room were handed up");
        require(waitingProcesses(held, 0).empty());
    }, withNamedContexts({chromeGpu, chromeSecond, otherProcess}));
}

/* A context the guest destroys while the gate is held no longer has anyone
 * waiting on its behalf.
 * Mutant: the destroy leaves the entry. */
void aDestroyedContextLeavesTheSet()
{
    withClosedGate([](Held& held) {
        (void)send(held, parkedSubmit(chromeGpuContext));
        (void)send(held, parkedSubmit(otherProcessContext));
        settleRequests(held, 2);
        require(waitingProcesses(held).size() == 2);
        /* The teardown of the Chrome context is answered and kept. */
        (void)send(held, contextDestroy(chromeGpuContext));
        requireAnsweredWithoutTheGpu(held, 1, "the teardown was not answered while held");
        const auto after = waitingProcesses(held);
        require(waitingContexts(held) == std::vector<std::uint32_t> {otherProcessContext} &&
                    after.size() == 1 && after[0].pid == otherProcessPid,
            "a destroyed context still had its process named");
    }, withNamedContexts({chromeGpu, otherProcess}));
}

/* A context the kept commands made again under a number a process had has an
 * owner the host does not know yet: it names not the process the ledger still
 * has for that number.
 * Mutant: the made context is named after the number's old owner. */
void aContextMadeWhileHeldIsNotNamedAfterTheNumbersOldOwner()
{
    withClosedGate([](Held& held) {
        (void)send(held, contextDestroy(chromeGpuContext));
        (void)send(held, namedContextCreate(chromeGpuContext, kernelName(4200, "other.process")));
        (void)send(held, parkedSubmit(chromeGpuContext));
        /* A query behind them: its answer says the three before it were taken. */
        (void)send(held, displayInfoQuery(), sizeof(protocol::GpuDisplayInfo));
        requireAnsweredWithoutTheGpu(held, 3, "the teardown, the creation and the query were not answered while held");
        require(waitingContexts(held).empty() && waitingProcesses(held).empty(),
            "a context made while the gate was held was named after the process of the number's old owner");
    }, withNamedContexts({chromeGpu}));
}

/* The set lasts as long as the closing: the release empties it, and the next
 * hold starts without the old one's waiters.
 * Mutant: the release leaves the set. */
void theSetIsEmptyAtTheReleaseAndTheNextHoldStartsEmpty()
{
    withClosedGate([](Held& held) {
        (void)send(held, parkedSubmit(chromeGpuContext));
        settleRequests(held, 1);
        require(waitingProcesses(held).size() == 1);
        held.gate.release();
        awaitCondition([&] { return held.answered() == 1; });
        require(waitingContexts(held).empty() && waitingProcesses(held).empty(),
            "the release left a waiter");
        require(held.gate.hold(std::chrono::milliseconds {500}), "the gate did not close again");
        require(waitingContexts(held).empty() && waitingProcesses(held).empty(),
            "the next hold started with the last one's waiter");
        (void)send(held, parkedSubmit(otherProcessContext));
        settleRequests(held, 1);
        const auto processes = waitingProcesses(held);
        require(processes.size() == 1 && processes[0].pid == otherProcessPid);
    }, withNamedContexts({chromeGpu, otherProcess}));
}

/* The end of the connection empties the set, whatever the gate does next: a
 * guest that restarts has other processes under the same numbers.
 * Mutant: the server keeps the set when its connection ends. */
void theSetIsEmptyWhenTheConnectionEnds()
{
    FenceHoldingRenderer renderer;
    renderer.setCreationsSucceed(true);
    auto server = makeGpuVhostUserServerOnDependencies(std::make_shared<PlainDisplay>(), renderer);
    const auto gate = std::make_shared<RequestGate>();
    server->setRequestGate(gate);
    withServerConnection(*server, [&](int socket) {
        GpuGuest guest(socket, true);
        OpenGate open {renderer, guest, *gate, socket};
        (void)sendOpen(open, namedContextCreate(
            chromeGpuContext, kernelName(chromeGpuPid, "ileged_process0")));
        settle(socket);
        require(gate->hold(std::chrono::milliseconds {500}), "the gate did not close");
        (void)guest.post(parkedSubmit(chromeGpuContext));
        guest.kickControl();
        awaitCondition([&] {
            std::array<std::uint32_t, RequestGate::maximumWaiters> contexts {};
            return gate->waiters(contexts) == 1;
        });
    });
    std::array<std::uint32_t, RequestGate::maximumWaiters> contexts {};
    require(gate->held() && gate->waiters(contexts) == 0,
        "the end of the connection left a waiter on a gate that is still closed");
}

/* A kernel that names no process leaves nobody to name.
 * Mutant: an unnamed context is given a process. */
void aKernelWithoutProcessNamingNamesNobody()
{
    withClosedGate([](Held& held) {
        (void)send(held, parkedSubmit(heldContextId));
        settleRequests(held, 1);
        require(waitingContexts(held) == std::vector<std::uint32_t> {heldContextId},
            "the waiting context was not the gate's");
        require(waitingProcesses(held).empty(), "a context with no process in its name named one");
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
        {"waiting-request-names-its-process", aWaitingRequestNamesItsProcess},
        {"kept-request-does-not-count", aKeptRequestDoesNotCount},
        {"process-named-once-and-room-bounds", aProcessIsNamedOnceWhateverItsContextsAndTheRoomBoundsThem},
        {"destroyed-context-leaves", aDestroyedContextLeavesTheSet},
        {"made-context-not-named-after-old-owner", aContextMadeWhileHeldIsNotNamedAfterTheNumbersOldOwner},
        {"empty-at-release", theSetIsEmptyAtTheReleaseAndTheNextHoldStartsEmpty},
        {"empty-at-connection-end", theSetIsEmptyWhenTheConnectionEnds},
        {"unnamed-kernel", aKernelWithoutProcessNamingNamesNobody},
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
    std::puts("gpu held waiters ok");
    return 0;
}
