// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "fix.hpp"
#include "unique_descriptor.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>

namespace uml::gnss {

/* The receiver's two ends. The host side reports fixes, and learns when the
 * guest powers the receiver on and off; the device reads the fix, and owns the
 * epoch timer. Every call of the host side is safe from any thread. */
class Endpoint final {
public:
    using PowerObserver = std::function<void(bool powered)>;
    using WakeHook = std::function<void()>;

    /* The two clocks a held fix is aged by. A test supplies its own. */
    struct Clocks final {
        /* UTC in nanoseconds since 1970-01-01; the system clock when empty. */
        std::function<std::int64_t()> utcNs;
        /* A monotonic clock that goes on while the host sleeps; the system's
         * CLOCK_MONOTONIC_RAW when empty. */
        std::function<std::int64_t()> monotonicNs;
    };

    /* The fix the receiver reports now, how long ago it was measured, and how
     * much longer it stays current. */
    struct Held final {
        Fix fix;
        std::int64_t ageNs {};
        std::int64_t expiresInNs {};
    };
    /* What the device needs to make an epoch, read together: the held fix, if
     * the host has one that is still current, and how many times the host
     * has withdrawn one (clear() and the guest's power-off), which tells the
     * device that an epoch it made before is no longer true. */
    struct Snapshot final {
        std::optional<Held> held;
        std::uint64_t withdrawals {};
        /* The monotonic clock the ages and expiries are on, as read. */
        std::int64_t monotonicNs {};
    };

    /* With a `source`, the fixes come from it and report() is ignored. */
    explicit Endpoint(
        std::unique_ptr<FixSource> source = {},
        Clocks clocks = {});
    ~Endpoint();

    Endpoint(const Endpoint&) = delete;
    Endpoint& operator=(const Endpoint&) = delete;

    /* The host's newest fix. The receiver holds and repeats it as fix.hpp
     * says, so the host reports only a position that changed, and a new fix
     * is reported to the guest at once. A fix measured after the host's clock
     * says it is now was measured now. A report made while the receiver is
     * off is kept for its next power-on. The first time the endpoint is given
     * a measurement it dates it on its monotonic clock, from the fix's time and
     * the host's clock then; giving it the same measurement again (a cached
     * position the host offers once more) keeps that instant, whatever the
     * host's clock says by then, so a sample never gets younger. */
    void report(const Fix& fix);
    /* Drops the held fix: the receiver reports no fix until the next one, and
     * not a byte of what the guest has not read of it is sent. The host calls
     * it when it can no longer vouch for its position. The guest's power-off
     * drops the held fix as well, so a reopened receiver never reports the
     * position of the session before. */
    void clear();

    /* Called with true when the guest powers its receiver on and with false
     * when it powers it off or resets the device, on the device's thread, so it
     * must return quickly. It is also called with the current state when it is
     * set, if the receiver is on. Null removes it. */
    void setPowerObserver(PowerObserver observer);
    /* Called, on the device's thread and at most once a period, when the
     * guest has powered the receiver and takes none of its output: the guest
     * is suspended. It must return quickly. Null removes it. */
    void setWakeHook(WakeHook hook);
    [[nodiscard]] bool powered() const;

    /* The device's side. Every call below belongs to its thread. */

    /* A kqueue the transport polls: the epoch timer and the host's reports. */
    [[nodiscard]] int eventDescriptor() const noexcept
    {
        return queue_.get();
    }
    /* Consumes what fired and returns whether the timer was among it. Never
     * blocks. */
    [[nodiscard]] bool drain();
    /* Makes the descriptor readable, so the transport runs the device's queues
     * again. */
    void poke() noexcept;
    /* Starts the periodic timer, or restarts its period from now. */
    void startTimer(std::chrono::milliseconds period);
    void stopTimer() noexcept;

    /* Counts every report() and clear(). */
    [[nodiscard]] std::uint64_t generation() const;
    /* The held fix as of `nowUtcNs` (a source dates its own). A fix that has
     * gone past its limit is retired and stays so until the host reports
     * another measurement. */
    [[nodiscard]] Snapshot snapshot(std::int64_t nowUtcNs);
    /* The monotonic clock the snapshot's expiries are on. */
    [[nodiscard]] std::int64_t monotonicNow() const;
    /* Records the guest's power state and tells the observer. */
    void setPowered(bool powered, std::int64_t nowUtcNs);
    void requestWake();

private:
    /* A reported fix and the instant it was measured, on the monotonic clock. */
    struct Reported final {
        Fix fix;
        std::int64_t measuredNs {};
    };
    /* The newest measurement the host gave, as given, and its instant: it
     * outlives a clear and a retirement, so the same measurement offered again
     * keeps its age. */
    struct Seen final {
        Fix fix;
        std::int64_t measuredNs {};
    };

    uml::gpu::UniqueDescriptor queue_;
    mutable std::mutex mutex_;
    Clocks clocks_;
    std::unique_ptr<FixSource> source_;
    std::optional<Reported> reported_;
    std::optional<Seen> seen_;
    std::uint64_t generation_ {};
    std::uint64_t withdrawals_ {};
    bool powered_ {};
    PowerObserver observer_;
    WakeHook wakeHook_;
};

} // namespace uml::gnss
