// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <optional>

#include <pthread.h>

#include <sys/event.h>
#include <time.h>

namespace uml::platform {

/* What the host's graphics side is doing, for the runtime's graphics wait
 * watch (runtime/graphics_wait_watch.hpp) to read when the guest may be
 * waiting for it. The GPU device and its transport write it; nothing here
 * allocates, and only the ring window takes a lock, when the guest's rings
 * change and when the watch reads them.
 *
 * The service thread of the GPU writes everything but the hold (the
 * application's thread), the reclaim figures (whichever thread reclaims, one
 * at a time) and the ring window. One copy per image, as the other published
 * figures. */

/* The clock of every time here: the host's uptime, which stops while the
 * system sleeps. */
inline std::uint64_t graphicsWaitClockNs() noexcept
{
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}

/* The wall clock, in milliseconds since 1970 UTC: it goes on while the system
 * sleeps. */
inline std::int64_t graphicsWaitWallMs() noexcept
{
    return static_cast<std::int64_t>(
        clock_gettime_nsec_np(CLOCK_REALTIME) / 1'000'000);
}

/* What the service thread is inside. */
enum class GraphicsActivity : std::uint8_t {
    idle,
    /* A request of one of the guest's queues. */
    command,
    /* Work the device kept while the request gate was held. */
    replay,
    fencePoll,
    idleTrim,
    memory,
    /* The gate closed: the pending fences are answered. */
    hold,
    display,
    /* A shared-memory map or unmap, which waits for the guest's answer. */
    mapping,
};

/* What a call is in, within its activity. */
enum class GraphicsPhase : std::uint8_t {
    none,
    fenceCreate,
    fenceWait,
};

/* What happened to a held fence. */
enum class GraphicsRetirement : std::uint8_t {
    signalled,
    /* Its first window ended: later requests no longer wait behind it. */
    relaxed,
    /* Its second window ended: answered without the renderer. */
    forced,
    contextGone,
    gateClosed,
};
inline constexpr std::size_t graphicsRetirementReasons = 5;

/* How a completion's interrupt was delivered. */
enum class GraphicsSignal : std::uint8_t {
    written,
    /* The guest had turned interrupts off. */
    suppressed,
    /* The descriptor could not take it yet; it is kept pending. */
    blocked,
};

/* A call that took at least this long is kept as a long one. */
inline constexpr std::uint64_t graphicsLongCallNs = 1'000'000'000ULL;
inline constexpr std::size_t graphicsLongCalls = 8;

/* One call of the service thread. `sizeA` and `sizeB` are what a resource
 * creation asks for (width | height << 32 and depth | format << 32, or a
 * blob's bytes and 0), and 0 for every other command. */
struct GraphicsCall final {
    GraphicsActivity activity {GraphicsActivity::idle};
    GraphicsPhase phase {GraphicsPhase::none};
    std::uint32_t command {};
    std::uint32_t context {};
    std::uint64_t sizeA {};
    std::uint64_t sizeB {};
    std::uint64_t startNs {};
    /* The time the call has spent creating and waiting for fences, and
     * reclaiming memory (on any thread) since it began. */
    std::uint64_t fenceNs {};
    std::uint64_t reclaimNs {};
};

/* A finished call that took long: `call` as it ended, with `call.startNs` its
 * start, and the wall clock at its end. */
struct GraphicsLongCall final {
    GraphicsCall call;
    std::uint64_t durationNs {};
    std::int64_t endedWallMs {};
};

struct GraphicsFences final {
    std::uint32_t pending {};
    /* The oldest held fence; `sinceNs` is when it was held. */
    std::uint64_t sinceNs {};
    std::uint32_t context {};
    std::uint32_t ring {};
    std::uint32_t command {};
    std::uint32_t polls {};
    /* How many fences each outcome has happened to. */
    std::array<std::uint64_t, graphicsRetirementReasons> retirements {};
};

/* The control queue's counts. The ring indices wrap at 65536. */
struct GraphicsQueue final {
    std::uint64_t kicks {};
    std::uint64_t completions {};
    std::uint64_t written {};
    std::uint64_t suppressed {};
    std::uint64_t blocked {};
    /* The index of the next request the transport takes, known once it has
     * said since its queues were last reset. */
    std::uint16_t dispatched {};
    bool dispatchedKnown {};
    std::uint16_t used {};
};

struct GraphicsReclaim final {
    std::uint64_t count {};
    std::uint64_t totalNs {};
    std::uint64_t lastNs {};
    std::uint64_t maximumNs {};
    std::uint64_t activeSinceNs {};
};

struct GraphicsWaitSnapshot final {
    GraphicsCall call;
    GraphicsFences fences;
    GraphicsQueue queue;
    GraphicsReclaim reclaim;
    bool held {};
    std::uint32_t holds {};
    /* When the gate last closed or opened; 0 before it first did. */
    std::uint64_t holdChangedNs {};
    /* Since when a completion's interrupt has been kept because the guest had
     * not taken what it was sent; 0 when none is. */
    std::uint64_t interruptBlockedNs {};
    std::uint32_t errorReplies {};
    std::uint32_t lastErrorReply {};
    std::uint32_t rendererErrors {};
    std::uint32_t lastRendererError {};
    /* The requests of busy Virgl contexts the device kept from running, and
     * how many of those the bound on a hold let run (busy_context_parking.hpp). */
    std::uint32_t parkedRequests {};
    std::uint32_t parkReleasedByBound {};
    /* The Vulkan (Venus) contexts there are, and a count that moves when the
     * renderer's ring threads may have come or gone. */
    std::uint32_t venusContexts {};
    std::uint64_t venusRingChanges {};
    std::uint64_t longCalls {};
    /* The call, or the fences, were being written for as long as the reader
     * looked: what it holds of that part is not to be used. */
    bool callTorn {};
    bool fencesTorn {};

    [[nodiscard]] bool torn() const noexcept { return callTorn || fencesTorn; }
};

/* One Venus ring thread as the renderer library reports it. The command it
 * is in is the commandSeqno'th since the ring began; it began at
 * commandStartNs on graphicsWaitClockNs's clock, which is 0 while the thread
 * has none in hand; and the commands that took 100 ms or more have taken
 * longCommandNs between them, longCommands of them, the one in hand not
 * among them. A start that two looks see with the same number is one
 * command, which has not ended. The number can trail the start by a command,
 * and a ring's first command shows its start while the number is still 0, so
 * a non-zero start does not say the number is not 0. */
struct GraphicsRingFigures final {
    std::uint32_t context {};
    std::uint64_t ring {};
    std::uint64_t commandSeqno {};
    std::uint64_t commandStartNs {};
    std::uint64_t longCommandNs {};
    std::uint64_t longCommands {};
};

class GraphicsWaitFigures final {
public:
    using Clock = std::uint64_t (*)() noexcept;
    using WallClock = std::int64_t (*)() noexcept;

    GraphicsWaitFigures() noexcept = default;
    explicit GraphicsWaitFigures(
        Clock clock, WallClock wallClock = &graphicsWaitWallMs) noexcept
        : clock_(clock), wallClock_(wallClock)
    {
    }

    GraphicsWaitFigures(const GraphicsWaitFigures&) = delete;
    GraphicsWaitFigures& operator=(const GraphicsWaitFigures&) = delete;

    /* The clock the figures' times are on. */
    [[nodiscard]] std::uint64_t now() const noexcept { return clock_(); }

    /* The service thread's calls. A call that begins inside another replaces
     * it. */
    void beginCall(
        GraphicsActivity activity,
        std::uint32_t command = 0,
        std::uint32_t context = 0,
        std::uint64_t sizeA = 0,
        std::uint64_t sizeB = 0) noexcept
    {
        const auto now = clock_();
        noteServiceThread();
        reclaimAtCallStart_ = reclaimTotalNs_.load(std::memory_order_relaxed);
        fenceNsInCall_ = 0;
        phaseStartNs_ = 0;
        current_ = GraphicsCall {
            .activity = activity,
            .phase = GraphicsPhase::none,
            .command = command,
            .context = context,
            .sizeA = sizeA,
            .sizeB = sizeB,
            .startNs = now,
            .fenceNs = 0,
            .reclaimNs = 0,
        };
        publishCall();
        noteActivity();
    }

    void beginPhase(GraphicsPhase phase) noexcept
    {
        if (current_.activity == GraphicsActivity::idle)
            return;
        current_.phase = phase;
        phaseStartNs_ = clock_();
        publishCall();
    }

    void endPhase() noexcept
    {
        if (current_.activity == GraphicsActivity::idle ||
            current_.phase == GraphicsPhase::none) {
            return;
        }
        fenceNsInCall_ += clock_() - phaseStartNs_;
        current_.phase = GraphicsPhase::none;
        current_.fenceNs = fenceNsInCall_;
        publishCall();
    }

    void endCall() noexcept
    {
        if (current_.activity == GraphicsActivity::idle)
            return;
        const auto now = clock_();
        const auto duration = now - current_.startNs;
        if (duration >= graphicsLongCallNs) {
            auto ended = current_;
            ended.phase = GraphicsPhase::none;
            ended.fenceNs = fenceNsInCall_;
            ended.reclaimNs =
                reclaimTotalNs_.load(std::memory_order_relaxed) -
                reclaimAtCallStart_;
            keepLongCall(ended, duration);
        }
        current_ = GraphicsCall {};
        publishCall();
    }

    /* The control queue, written by the transport on the service thread. */
    void noteKick() noexcept
    {
        noteServiceThread();
        bump(kicks_);
        noteActivity();
    }

    /* The index of the next request the transport will take from the ring. */
    void noteDispatched(std::uint16_t dispatched) noexcept
    {
        dispatched_.store(
            dispatchedKnownBit | dispatched, std::memory_order_relaxed);
    }

    /* The transport's queues began again: how far it had taken and the
     * interrupt it kept went with them. */
    void noteQueuesReset() noexcept
    {
        dispatched_.store(0, std::memory_order_relaxed);
        noteInterruptDropped();
    }

    void noteCompleted(std::uint16_t used) noexcept
    {
        bump(completions_);
        used_.store(used, std::memory_order_relaxed);
    }

    void noteSignal(GraphicsSignal signal) noexcept
    {
        switch (signal) {
        case GraphicsSignal::written:
            bump(written_);
            noteInterruptDropped();
            break;
        case GraphicsSignal::suppressed:
            bump(suppressed_);
            break;
        case GraphicsSignal::blocked:
            bump(blocked_);
            if (interruptBlocked_.load(std::memory_order_relaxed) == 0) {
                interruptBlocked_.store(clock_(), std::memory_order_relaxed);
                /* Nothing else need happen while the guest waits. */
                noteActivity();
            }
            break;
        }
    }

    /* No interrupt is kept any more: the ring or its descriptor went. */
    void noteInterruptDropped() noexcept
    {
        interruptBlocked_.store(0, std::memory_order_relaxed);
    }

    /* The connection ended: its socket, its queues and the thread that served
     * it, whose port another thread may be given. */
    void noteConnectionEnded() noexcept
    {
        serviceThread_.store(0, std::memory_order_relaxed);
        noteQueuesReset();
        setKickDescriptor(-1);
    }

    /* The descriptor the watch may poll to see a kick the service thread has
     * not read: the kick's own, or the socket in-band kicks arrive on; -1
     * when there is none. A change wakes a parked watch, to watch the new
     * one. */
    void setKickDescriptor(int descriptor) noexcept
    {
        if (kickDescriptor_.exchange(descriptor, std::memory_order_relaxed) !=
            descriptor)
            noteActivity();
    }

    [[nodiscard]] int kickDescriptor() const noexcept
    {
        return kickDescriptor_.load(std::memory_order_relaxed);
    }

    /* The guest's control rings, for the watch to read their indices. Called
     * with the pointers to the ring headers' index fields, before the watch
     * may look, and withdrawn before the guest memory they point into goes. */
    void publishRing(
        const std::uint16_t* available, const std::uint16_t* used) noexcept
    {
        const std::lock_guard lock(ringMutex_);
        availableIndex_ = available;
        usedIndex_ = used;
    }

    void withdrawRing() noexcept
    {
        publishRing(nullptr, nullptr);
    }

    struct RingIndices final {
        std::uint16_t available {};
        std::uint16_t used {};
    };

    [[nodiscard]] std::optional<RingIndices> readRing() const noexcept
    {
        const std::lock_guard lock(ringMutex_);
        if (availableIndex_ == nullptr || usedIndex_ == nullptr)
            return std::nullopt;
        return RingIndices {
            .available = __atomic_load_n(availableIndex_, __ATOMIC_ACQUIRE),
            .used = __atomic_load_n(usedIndex_, __ATOMIC_ACQUIRE),
        };
    }

    /* The device's held fences, after they changed or were looked at. */
    void noteFences(std::uint32_t pending, std::uint64_t sinceNs,
        std::uint32_t context, std::uint32_t ring, std::uint32_t command,
        std::uint32_t polls) noexcept
    {
        const auto sequence = fenceSequence_.load(std::memory_order_relaxed);
        fenceSequence_.store(sequence + 1U, std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_release);
        fencePending_.store(pending, std::memory_order_relaxed);
        fenceSince_.store(sinceNs, std::memory_order_relaxed);
        fenceContext_.store(context, std::memory_order_relaxed);
        fenceRing_.store(ring, std::memory_order_relaxed);
        fenceCommand_.store(command, std::memory_order_relaxed);
        fencePolls_.store(polls, std::memory_order_relaxed);
        fenceSequence_.store(sequence + 2U, std::memory_order_release);
    }

    void noteRetirement(
        GraphicsRetirement reason, std::uint64_t count = 1) noexcept
    {
        bump(retirements_[static_cast<std::size_t>(reason)], count);
    }

    /* The application's thread: the request gate closed or opened. */
    void noteHold(bool held) noexcept
    {
        if (held_.exchange(held, std::memory_order_relaxed) != held) {
            bump(holds_);
            holdChanged_.store(clock_(), std::memory_order_relaxed);
        }
        noteActivity();
    }

    void noteErrorReply(std::uint32_t type) noexcept
    {
        bump(errorReplies_);
        lastErrorReply_.store(type, std::memory_order_relaxed);
    }

    void noteRendererError(std::uint32_t code) noexcept
    {
        bump(rendererErrors_);
        lastRendererError_.store(code, std::memory_order_relaxed);
    }

    /* The device kept a request of a busy context from running: once for each
     * request, whether it waits in the server's list or at the head of the
     * ring. */
    void noteParked() noexcept { bump(parkedRequests_); }

    /* The bound on a request's hold ended it: the request ran. */
    void noteParkReleasedByBound() noexcept { bump(parkReleasedByBound_); }

    /* Looks whether a thread of the host's driver is inside a Metal compile.
     * The runtime's watch sets it while it runs; nothing is set otherwise,
     * and no compile is then seen. */
    using CompileLook = bool (*)() noexcept;
    void setCompileLook(CompileLook look) noexcept
    {
        compileLook_.store(look, std::memory_order_release);
    }

    [[nodiscard]] bool metalCompileInProgress() const noexcept
    {
        const auto look = compileLook_.load(std::memory_order_acquire);
        return look != nullptr && look();
    }

    /* The device, after a Venus context was made or went, and when the guest
     * asked the renderer for a ring: its ring threads come and go with these
     * and with nothing else. */
    void noteVenusContexts(std::size_t contexts) noexcept
    {
        venusContexts_.store(static_cast<std::uint32_t>(contexts),
            std::memory_order_relaxed);
        noteVenusRingRequest();
    }

    /* The count moves after what it tells of was written, and is read
     * before it: a reader that sees a change sees the contexts of it. */
    void noteVenusRingRequest() noexcept
    {
        bump(venusRingChanges_, 1, std::memory_order_release);
    }

    /* A reclaim of cached GPU memory, from whichever thread runs it; the
     * caller lets one run at a time. */
    void beginReclaim() noexcept
    {
        reclaimActive_.store(clock_(), std::memory_order_relaxed);
    }

    void endReclaim() noexcept
    {
        const auto began = reclaimActive_.exchange(0, std::memory_order_relaxed);
        if (began == 0)
            return;
        const auto duration = clock_() - began;
        bump(reclaimCount_);
        bump(reclaimTotalNs_, duration);
        reclaimLastNs_.store(duration, std::memory_order_relaxed);
        if (duration > reclaimMaximumNs_.load(std::memory_order_relaxed))
            reclaimMaximumNs_.store(duration, std::memory_order_relaxed);
    }

    [[nodiscard]] GraphicsWaitSnapshot snapshot() const noexcept
    {
        GraphicsWaitSnapshot result;
        const bool call = readWhole(callSequence_,
            [&] { result.call = callCells_.load(); });
        const bool fences = readWhole(fenceSequence_, [&] {
            result.fences.pending =
                fencePending_.load(std::memory_order_relaxed);
            result.fences.sinceNs =
                fenceSince_.load(std::memory_order_relaxed);
            result.fences.context =
                fenceContext_.load(std::memory_order_relaxed);
            result.fences.ring = fenceRing_.load(std::memory_order_relaxed);
            result.fences.command =
                fenceCommand_.load(std::memory_order_relaxed);
            result.fences.polls =
                fencePolls_.load(std::memory_order_relaxed);
        });
        result.callTorn = !call;
        result.fencesTorn = !fences;
        for (std::size_t index = 0; index < graphicsRetirementReasons; ++index) {
            result.fences.retirements[index] =
                retirements_[index].load(std::memory_order_relaxed);
        }
        result.queue.kicks = kicks_.load(std::memory_order_relaxed);
        result.queue.completions = completions_.load(std::memory_order_relaxed);
        result.queue.written = written_.load(std::memory_order_relaxed);
        result.queue.suppressed = suppressed_.load(std::memory_order_relaxed);
        result.queue.blocked = blocked_.load(std::memory_order_relaxed);
        const auto dispatched = dispatched_.load(std::memory_order_relaxed);
        result.queue.dispatched = static_cast<std::uint16_t>(dispatched);
        result.queue.dispatchedKnown = (dispatched & dispatchedKnownBit) != 0;
        result.queue.used = used_.load(std::memory_order_relaxed);
        result.reclaim.count = reclaimCount_.load(std::memory_order_relaxed);
        result.reclaim.totalNs = reclaimTotalNs_.load(std::memory_order_relaxed);
        result.reclaim.lastNs = reclaimLastNs_.load(std::memory_order_relaxed);
        result.reclaim.maximumNs =
            reclaimMaximumNs_.load(std::memory_order_relaxed);
        result.reclaim.activeSinceNs =
            reclaimActive_.load(std::memory_order_relaxed);
        result.held = held_.load(std::memory_order_relaxed);
        result.holds = holds_.load(std::memory_order_relaxed);
        result.holdChangedNs = holdChanged_.load(std::memory_order_relaxed);
        result.interruptBlockedNs =
            interruptBlocked_.load(std::memory_order_relaxed);
        result.errorReplies = errorReplies_.load(std::memory_order_relaxed);
        result.lastErrorReply = lastErrorReply_.load(std::memory_order_relaxed);
        result.rendererErrors = rendererErrors_.load(std::memory_order_relaxed);
        result.parkedRequests = parkedRequests_.load(std::memory_order_relaxed);
        result.parkReleasedByBound =
            parkReleasedByBound_.load(std::memory_order_relaxed);
        result.lastRendererError =
            lastRendererError_.load(std::memory_order_relaxed);
        result.venusRingChanges =
            venusRingChanges_.load(std::memory_order_acquire);
        result.venusContexts = venusContexts_.load(std::memory_order_relaxed);
        result.longCalls = longTotal_.load(std::memory_order_acquire);
        return result;
    }

    /* The long call numbered `number` (from 0), while the last
     * `graphicsLongCalls` of them still hold it. */
    [[nodiscard]] std::optional<GraphicsLongCall> longCall(
        std::uint64_t number) const noexcept
    {
        const auto& entry = long_[number % graphicsLongCalls];
        const auto before = entry.sequence.load(std::memory_order_acquire);
        if (before != 2U * (number + 1U))
            return std::nullopt;
        GraphicsLongCall result;
        result.call = entry.call.load();
        result.durationNs = entry.duration.load(std::memory_order_relaxed);
        result.endedWallMs = entry.endedWallMs.load(std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_acquire);
        if (entry.sequence.load(std::memory_order_relaxed) != before)
            return std::nullopt;
        return result;
    }

    /* The Mach port of the service thread, for the watch to sample its
     * stack; 0 before its first kick or call. */
    [[nodiscard]] std::uint32_t serviceThread() const noexcept
    {
        return serviceThread_.load(std::memory_order_relaxed);
    }

    /* Whether the watch sleeps until the next activity. */
    [[nodiscard]] bool parked() const noexcept
    {
        return parked_.load(std::memory_order_seq_cst);
    }

    /* A count that grows with every kick, call and hold, for the watch to
     * see whether anything happened since it last looked. */
    [[nodiscard]] std::uint64_t activityCount() const noexcept
    {
        return activity_.load(std::memory_order_seq_cst);
    }

    /* The watch sleeps: the next activity triggers the user event `identifier`
     * of `queue`. Returns false, leaving the watch awake, when something
     * happened after `seen`. */
    [[nodiscard]] bool park(
        int queue, std::uintptr_t identifier, std::uint64_t seen) noexcept
    {
        wakeQueue_.store(queue, std::memory_order_relaxed);
        wakeIdentifier_.store(identifier, std::memory_order_relaxed);
        parked_.store(true, std::memory_order_seq_cst);
        if (activity_.load(std::memory_order_seq_cst) == seen)
            return true;
        parked_.store(false, std::memory_order_seq_cst);
        return false;
    }

    void unpark() noexcept
    {
        parked_.store(false, std::memory_order_seq_cst);
    }

    /* Where the Venus ring threads' figures are read from: the GPU device
     * sets it once its renderer is up and clears it when the renderer goes.
     * The source never blocks and may be called from any thread. */
    using RingFiguresSource =
        std::size_t (*)(GraphicsRingFigures* out, std::size_t max) noexcept;

    void setRingFiguresSource(RingFiguresSource source) noexcept
    {
        ringFiguresSource_.store(source, std::memory_order_release);
    }

    /* The source that is set, or none. */
    [[nodiscard]] RingFiguresSource ringFiguresSource() const noexcept
    {
        return ringFiguresSource_.load(std::memory_order_acquire);
    }

    /* The figures of at most `max` ring threads, as many as there are; none
     * before a source is set. */
    [[nodiscard]] std::size_t readRingFigures(
        GraphicsRingFigures* out, std::size_t max) const noexcept
    {
        const auto source = ringFiguresSource();
        return source != nullptr ? source(out, max) : 0U;
    }

private:
    /* The fields of a call, each of them atomic. */
    struct CallCells final {
        std::atomic<std::uint64_t> what {0};
        std::atomic<std::uint64_t> who {0};
        std::atomic<std::uint64_t> sizeA {0};
        std::atomic<std::uint64_t> sizeB {0};
        std::atomic<std::uint64_t> startNs {0};
        std::atomic<std::uint64_t> fenceNs {0};
        std::atomic<std::uint64_t> reclaimNs {0};

        void store(const GraphicsCall& call) noexcept
        {
            what.store(static_cast<std::uint64_t>(call.activity) |
                    static_cast<std::uint64_t>(call.phase) << 8U,
                std::memory_order_relaxed);
            who.store(static_cast<std::uint64_t>(call.command) |
                    static_cast<std::uint64_t>(call.context) << 32U,
                std::memory_order_relaxed);
            sizeA.store(call.sizeA, std::memory_order_relaxed);
            sizeB.store(call.sizeB, std::memory_order_relaxed);
            startNs.store(call.startNs, std::memory_order_relaxed);
            fenceNs.store(call.fenceNs, std::memory_order_relaxed);
            reclaimNs.store(call.reclaimNs, std::memory_order_relaxed);
        }

        [[nodiscard]] GraphicsCall load() const noexcept
        {
            const auto kind = what.load(std::memory_order_relaxed);
            const auto requester = who.load(std::memory_order_relaxed);
            return GraphicsCall {
                .activity = static_cast<GraphicsActivity>(kind & 0xffU),
                .phase = static_cast<GraphicsPhase>(kind >> 8U & 0xffU),
                .command = static_cast<std::uint32_t>(requester),
                .context = static_cast<std::uint32_t>(requester >> 32U),
                .sizeA = sizeA.load(std::memory_order_relaxed),
                .sizeB = sizeB.load(std::memory_order_relaxed),
                .startNs = startNs.load(std::memory_order_relaxed),
                .fenceNs = fenceNs.load(std::memory_order_relaxed),
                .reclaimNs = reclaimNs.load(std::memory_order_relaxed),
            };
        }
    };

    struct LongEntry final {
        std::atomic<std::uint64_t> sequence {0};
        CallCells call;
        std::atomic<std::uint64_t> duration {0};
        std::atomic<std::int64_t> endedWallMs {0};
    };

    /* Above the 16 bits of a ring position. */
    static constexpr std::uint32_t dispatchedKnownBit = 1U << 16U;

    static void bump(std::atomic<std::uint64_t>& counter,
        std::uint64_t by = 1,
        std::memory_order order = std::memory_order_relaxed) noexcept
    {
        /* One writer at a time, so no read-modify-write is needed. */
        counter.store(counter.load(std::memory_order_relaxed) + by, order);
    }

    static void bump(std::atomic<std::uint32_t>& counter) noexcept
    {
        counter.store(counter.load(std::memory_order_relaxed) + 1U,
            std::memory_order_relaxed);
    }

    void publishCall() noexcept
    {
        const auto sequence = callSequence_.load(std::memory_order_relaxed);
        callSequence_.store(sequence + 1U, std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_release);
        callCells_.store(current_);
        callSequence_.store(sequence + 2U, std::memory_order_release);
    }

    /* Runs `read` until it saw what one write of `sequence`'s cells left;
     * false where a writer was in the way every time. The writer is between
     * its two stores for a few instructions, unless it was preempted. */
    template <typename Read>
    [[nodiscard]] static bool readWhole(
        const std::atomic<std::uint64_t>& sequence, Read&& read) noexcept
    {
        for (unsigned attempt = 0; attempt < 64U; ++attempt) {
            const auto before = sequence.load(std::memory_order_acquire);
            if ((before & 1U) != 0)
                continue;
            read();
            std::atomic_thread_fence(std::memory_order_acquire);
            if (sequence.load(std::memory_order_relaxed) == before)
                return true;
        }
        return false;
    }

    void keepLongCall(
        const GraphicsCall& call, std::uint64_t duration) noexcept
    {
        const auto number = longTotal_.load(std::memory_order_relaxed);
        auto& entry = long_[number % graphicsLongCalls];
        entry.sequence.store(2U * number + 1U, std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_release);
        entry.call.store(call);
        entry.duration.store(duration, std::memory_order_relaxed);
        /* Now: the watch may read it only after the system has slept. */
        entry.endedWallMs.store(wallClock_(), std::memory_order_relaxed);
        entry.sequence.store(2U * (number + 1U), std::memory_order_release);
        longTotal_.store(number + 1U, std::memory_order_release);
    }

    void noteServiceThread() noexcept
    {
        serviceThread_.store(pthread_mach_thread_np(pthread_self()),
            std::memory_order_relaxed);
    }

    /* One write and one read with sequential consistency, so that a watch
     * that parks either sees this activity or is woken by it. The service
     * thread and the application's both come here. */
    void noteActivity() noexcept
    {
        activity_.fetch_add(1U, std::memory_order_seq_cst);
        if (!parked_.load(std::memory_order_seq_cst))
            return;
        if (!parked_.exchange(false, std::memory_order_seq_cst))
            return;
        struct kevent trigger {};
        EV_SET(&trigger, wakeIdentifier_.load(std::memory_order_relaxed),
            EVFILT_USER, 0, NOTE_TRIGGER, 0, nullptr);
        (void)::kevent(wakeQueue_.load(std::memory_order_relaxed), &trigger, 1,
            nullptr, 0, nullptr);
    }

    Clock clock_ {&graphicsWaitClockNs};
    WallClock wallClock_ {&graphicsWaitWallMs};

    std::atomic<std::uint64_t> callSequence_ {0};
    CallCells callCells_;
    /* The service thread's own copy. */
    GraphicsCall current_;
    std::uint64_t fenceNsInCall_ {};
    std::uint64_t phaseStartNs_ {};
    std::uint64_t reclaimAtCallStart_ {};

    std::atomic<std::uint64_t> kicks_ {0};
    std::atomic<std::uint64_t> completions_ {0};
    std::atomic<std::uint64_t> written_ {0};
    std::atomic<std::uint64_t> suppressed_ {0};
    std::atomic<std::uint64_t> blocked_ {0};
    std::atomic<std::uint32_t> dispatched_ {0};
    std::atomic<std::uint16_t> used_ {0};
    std::atomic<int> kickDescriptor_ {-1};

    std::atomic<std::uint64_t> fenceSequence_ {0};
    std::atomic<std::uint32_t> fencePending_ {0};
    std::atomic<std::uint64_t> fenceSince_ {0};
    std::atomic<std::uint32_t> fenceContext_ {0};
    std::atomic<std::uint32_t> fenceRing_ {0};
    std::atomic<std::uint32_t> fenceCommand_ {0};
    std::atomic<std::uint32_t> fencePolls_ {0};
    std::array<std::atomic<std::uint64_t>, graphicsRetirementReasons>
        retirements_ {};

    std::atomic<bool> held_ {false};
    std::atomic<std::uint32_t> holds_ {0};
    std::atomic<std::uint64_t> holdChanged_ {0};
    std::atomic<std::uint64_t> interruptBlocked_ {0};
    std::atomic<std::uint32_t> errorReplies_ {0};
    std::atomic<std::uint32_t> lastErrorReply_ {0};
    std::atomic<std::uint32_t> rendererErrors_ {0};
    std::atomic<std::uint32_t> lastRendererError_ {0};
    std::atomic<std::uint32_t> parkedRequests_ {0};
    std::atomic<std::uint32_t> parkReleasedByBound_ {0};
    std::atomic<CompileLook> compileLook_ {nullptr};
    std::atomic<std::uint32_t> venusContexts_ {0};
    std::atomic<std::uint64_t> venusRingChanges_ {0};
    std::atomic<RingFiguresSource> ringFiguresSource_ {nullptr};

    std::atomic<std::uint64_t> reclaimCount_ {0};
    std::atomic<std::uint64_t> reclaimTotalNs_ {0};
    std::atomic<std::uint64_t> reclaimLastNs_ {0};
    std::atomic<std::uint64_t> reclaimMaximumNs_ {0};
    std::atomic<std::uint64_t> reclaimActive_ {0};

    std::array<LongEntry, graphicsLongCalls> long_ {};
    std::atomic<std::uint64_t> longTotal_ {0};

    std::atomic<std::uint32_t> serviceThread_ {0};

    std::atomic<std::uint64_t> activity_ {0};
    std::atomic<bool> parked_ {false};
    std::atomic<int> wakeQueue_ {-1};
    std::atomic<std::uintptr_t> wakeIdentifier_ {0};

    mutable std::mutex ringMutex_;
    const std::uint16_t* availableIndex_ {};
    const std::uint16_t* usedIndex_ {};
};

namespace detail {
inline GraphicsWaitFigures graphicsWaitFiguresInstance;
} // namespace detail

/* The figures of the GPU service of this process. */
[[nodiscard]] inline GraphicsWaitFigures& graphicsWaitFigures() noexcept
{
    return detail::graphicsWaitFiguresInstance;
}

/* One call of the service thread, from here to the end of the scope. */
class ScopedGraphicsCall final {
public:
    ScopedGraphicsCall(GraphicsWaitFigures& figures, GraphicsActivity activity,
        std::uint32_t command = 0, std::uint32_t context = 0,
        std::uint64_t sizeA = 0, std::uint64_t sizeB = 0) noexcept
        : figures_(figures)
    {
        figures_.beginCall(activity, command, context, sizeA, sizeB);
    }
    ~ScopedGraphicsCall() { figures_.endCall(); }

    ScopedGraphicsCall(const ScopedGraphicsCall&) = delete;
    ScopedGraphicsCall& operator=(const ScopedGraphicsCall&) = delete;

private:
    GraphicsWaitFigures& figures_;
};

/* A phase of the call the service thread is in; no effect outside one. */
class ScopedGraphicsPhase final {
public:
    ScopedGraphicsPhase(
        GraphicsWaitFigures& figures, GraphicsPhase phase) noexcept
        : figures_(figures)
    {
        figures_.beginPhase(phase);
    }
    ~ScopedGraphicsPhase() { figures_.endPhase(); }

    ScopedGraphicsPhase(const ScopedGraphicsPhase&) = delete;
    ScopedGraphicsPhase& operator=(const ScopedGraphicsPhase&) = delete;

private:
    GraphicsWaitFigures& figures_;
};

} // namespace uml::platform
