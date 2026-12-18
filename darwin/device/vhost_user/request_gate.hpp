// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "../../platform/descriptor.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <span>
#include <utility>

namespace uml::gpu {

/* Lets another thread stop a vhost-user server from handing requests to its
 * device, and later let them through again.
 *
 * Closing the gate does not touch the guest's rings: a request that arrives
 * while it is closed stays in its ring, unconsumed, whatever the ring's
 * enabled state does meanwhile, and runs in arrival order once the gate
 * opens, unless the device parks what it does not answer
 * (VhostUserDevice::parksRequestsWhileHeld), which the server then keeps in
 * the same order. A guest that suspends and resumes while the gate is closed finds
 * every request it queued still waiting. Only the device calls the server
 * makes for a request, and for the device's own event source (its timers), are
 * gated: the server leaves that source unread, a deferred request completing
 * and the control channel carry on.
 *
 * The gate also knows how busy the guest's requests are: a request that runs,
 * one the device deferred behind a renderer fence and has not answered (`owed`,
 * which the server reports), and when the last of either began or ended. That
 * is what holdWhenQuiet() waits on, so that the hold lands between two requests
 * of a guest that is finishing its work, not in the middle of it.
 *
 * One thing ends a hold's promise: the guest itself ending. A guest that is
 * shutting down finishes its GPU only after its rings drain, and a closed gate
 * drains nothing, so a held guest cannot stop. discard() turns a closed gate
 * into a discarding one for the guest that is going away: the server consumes
 * each request, those already waiting and those that arrive, and completes it
 * with the device's answer for a request that did not run, without calling the
 * device. Only a closed gate can discard, so a guest that ends while the gate
 * is open runs everything it sent. The next guest finds a plain closed gate
 * again (returnToHold()).
 *
 * A call of the device's own work, a timer of the idle trim or the memory
 * report, enters as `Activity::timer`: the hold waits for it to end as for a
 * request, but it is not the guest's activity, so it does not restart the quiet
 * time, which a timer that fires every so often would otherwise push to the
 * limit.
 *
 * The gate also keeps who is waiting: the requesters (the device's own number
 * for whoever sent it, which for the GPU is a context) with a request that the
 * closed gate left unanswered. The server notes them as it offers each request
 * to the device, any thread reads them (`waiters`), and the set lasts as long
 * as the closing: release(), discard(), returnToHold() and the end of the
 * server's connection empty it. It is bounded (`maximumWaiters`), so a guest
 * that makes many requesters cannot grow it.
 *
 * A device that asks to be told of a closing (noticeHolds()) settles what it
 * has in flight on the server's thread before the hold is done: hold() and
 * holdWhenQuiet() return `drained` only once the server has reported that it
 * did (noticeDone()), within the same budget as the wait for a running call.
 * So a device that has handed work to threads of its own, which no call of it
 * is running, is not taken for quiet.
 *
 * What a closing's answer rests on, by where the server is:
 *   not serving      no notice is owed: the answer is quiet at once;
 *   serving          the device's notice, within the budget;
 *   tearing down     the end of the teardown, whose reset settles the device
 *                    (the same wait, ended by serving(false) after it);
 *   a notice that begins after the budget ended runs nothing: the hold has
 *                    already said false (the device reads noticeDeadline()).
 * release() ends a wait that nothing is left to settle; discard() does not,
 * since the guest's requests are completed on the server's thread, which the
 * notice precedes.
 *
 * The server runs one thread; hold(), release(), discard(),
 * returnToHold() and waiters() are for any other. */
class RequestGate final {
public:
    enum class State : std::uint8_t {
        open,
        held,
        discarding,
    };

    using Clock = std::chrono::steady_clock;

    /* What an entry is: the guest's request, which the quiet time counts, or
     * the device's own timer work, which it does not. */
    enum class Activity : std::uint8_t {
        request,
        timer,
    };

    /* How a call of holdWhenQuiet() found the guest. */
    enum class Quiet : std::uint8_t {
        /* No request ran and none was owed for the whole quiet time: the gate
         * was closed in the step that decided it. */
        idle,
        /* The guest was never quiet for that long: the gate was closed at the
         * limit. */
        limit,
        /* Someone else had closed the gate: nothing was done. */
        alreadyHeld,
    };

    struct QuietHold {
        Quiet outcome {Quiet::limit};
        /* How long the call waited before it closed the gate (or found it
         * closed), to the millisecond: the wait for a running call that a
         * closing at the limit makes (`drain`) is not in it. */
        std::chrono::milliseconds waited {};
        /* When the gate was closed, or found closed. */
        Clock::time_point closedAt {};
        /* No device call was running when the call returned, as for hold(). */
        bool drained {true};
    };

    RequestGate() : wake_("request gate wake") {}

    RequestGate(const RequestGate&) = delete;
    RequestGate& operator=(const RequestGate&) = delete;

    /* Closes the gate. When this returns true no device call is running and
     * none starts until release(). When it returns false a call was still
     * running after `budget`; the gate is closed regardless, and the call
     * ends on its own. Closing a closed gate waits again for the same
     * thing. */
    [[nodiscard]] bool hold(std::chrono::milliseconds budget) noexcept
    {
        std::unique_lock lock(mutex_);
        if (state_.load(std::memory_order_relaxed) == State::open) {
            state_.store(State::held, std::memory_order_release);
            announceHold(Clock::now() + budget);
            /* A holdWhenQuiet() that waits meanwhile has nothing left to
             * wait for. */
            if (quietWaiters_ != 0)
                idle_.notify_all();
        }
        return idle_.wait_for(lock, budget, [this] { return settled(); }) &&
            noticeDrained_;
    }

    /* Closes the gate once the guest's requests have been quiet: no device
     * call running, none owed an answer behind a fence, and none begun or
     * ended for `quiet`. The wait is to `deadline` at most, and the gate is
     * open meanwhile, so what the guest is finishing finishes. A request that
     * begins or ends during the quiet time starts it again.
     *
     * The deadline is the caller's, fixed before anything it waited for
     * before this call: a caller that was late to the gate finds it passed,
     * and closes the gate at once. The guest counts as quiet only if the
     * quiet time was complete by the deadline; a call that wakes late at the
     * deadline is a call that found the limit.
     *
     * The decision and the closing are one step under the gate's lock: a
     * request cannot enter between "quiet" and "closed", because entering
     * takes the same lock and finds the gate closed. At the deadline the gate
     * is closed whatever is running, and `drain` is waited for a running call
     * as hold() waits. A gate that was closed by another thread before or
     * during the wait ends it at once, and is left as it is (`drained` is
     * what that moment shows). A call that closes the gate ends the wait of
     * the others. */
    [[nodiscard]] QuietHold holdWhenQuiet(
        std::chrono::milliseconds quiet,
        Clock::time_point deadline,
        std::chrono::milliseconds drain) noexcept
    {
        std::unique_lock lock(mutex_);
        const auto began = Clock::now();
        ++quietWaiters_;
        QuietHold result;
        const auto closed = [&](Quiet outcome) {
            state_.store(State::held, std::memory_order_release);
            announceHold(Clock::now() + drain);
            if (quietWaiters_ > 1)
                idle_.notify_all();
            result.outcome = outcome;
            result.closedAt = Clock::now();
            result.waited = std::chrono::duration_cast<std::chrono::milliseconds>(
                result.closedAt - began);
        };
        for (;;) {
            const auto now = Clock::now();
            if (state_.load(std::memory_order_relaxed) != State::open) {
                result = {Quiet::alreadyHeld,
                          std::chrono::duration_cast<std::chrono::milliseconds>(now - began),
                          now, settled() && noticeDrained_};
                break;
            }
            const bool still = active_ == 0 && owed_ == 0;
            const auto quietAt = lastEvent_ + quiet;
            if (still && quietAt <= now && quietAt <= deadline) {
                closed(Quiet::idle);
                result.drained = idle_.wait_for(
                                     lock, drain, [this] { return settled(); }) &&
                    noticeDrained_;
                break;
            }
            if (now >= deadline) {
                closed(Quiet::limit);
                result.drained = idle_.wait_for(
                                     lock, drain, [this] { return settled(); }) &&
                    noticeDrained_;
                break;
            }
            /* Nothing to wait for but time when the guest is still: the quiet
             * time runs from its last event. Otherwise a request's end or an
             * answer wakes this. */
            auto wake = deadline;
            if (still)
                wake = std::min(wake, quietAt);
            idle_.wait_until(lock, wake);
        }
        --quietWaiters_;
        return result;
    }

    /* Opens the gate, discarding or not, and wakes the server, which then
     * takes up the requests that waited. Opening an open gate does
     * nothing. */
    void release() noexcept
    {
        {
            std::lock_guard lock(mutex_);
            waiterCount_ = 0;
            /* A closing that was never settled is over with the gate. */
            noticePending_ = false;
            noticeDrained_ = true;
            if (state_.exchange(State::open, std::memory_order_acq_rel) ==
                State::open) {
                return;
            }
        }
        idle_.notify_all();
        (void)wake_.notify();
    }

    /* The guest this gate holds back is ending: has the server complete its
     * requests without running them, and wakes it to do so. Does nothing to
     * an open gate, which has held nothing back. Returns whether the gate is
     * discarding. */
    bool discard() noexcept
    {
        {
            std::lock_guard lock(mutex_);
            switch (state_.load(std::memory_order_relaxed)) {
            case State::open:
                return false;
            case State::discarding:
                return true;
            case State::held:
                state_.store(State::discarding, std::memory_order_release);
                /* Nothing waits any more: each request is completed. */
                waiterCount_ = 0;
                break;
            }
        }
        (void)wake_.notify();
        return true;
    }

    /* A discarding gate becomes a plain closed one, for the guest that comes
     * next. Does nothing otherwise. */
    void returnToHold() noexcept
    {
        std::lock_guard lock(mutex_);
        waiterCount_ = 0;
        if (state_.load(std::memory_order_relaxed) == State::discarding)
            state_.store(State::held, std::memory_order_release);
    }

    [[nodiscard]] State state() const noexcept
    {
        return state_.load(std::memory_order_acquire);
    }

    /* Closed, discarding or not. */
    [[nodiscard]] bool held() const noexcept
    {
        return state() != State::open;
    }

    [[nodiscard]] bool discarding() const noexcept
    {
        return state() == State::discarding;
    }

    /* The most requesters the gate names at once. A requester that would
     * pass it is not named, which leaves the application that reads them with
     * fewer to act on and changes nothing else. */
    static constexpr std::size_t maximumWaiters = 64;

    /* For the server: a request of `requester` (nonzero) waits behind the
     * closed gate. Named only while the gate is closed and not discarding,
     * so a gate that opened meanwhile keeps none. */
    void noteWaiter(std::uint32_t requester) noexcept
    {
        if (requester == 0)
            return;
        std::lock_guard lock(mutex_);
        if (state_.load(std::memory_order_relaxed) != State::held)
            return;
        const auto end = waiters_.begin() + static_cast<std::ptrdiff_t>(waiterCount_);
        if (std::find(waiters_.begin(), end, requester) != end ||
            waiterCount_ == waiters_.size())
            return;
        waiters_[waiterCount_++] = requester;
    }

    /* For the server: `requester` is gone (a context was destroyed), and
     * nobody waits on its behalf. */
    void forgetWaiter(std::uint32_t requester) noexcept
    {
        std::lock_guard lock(mutex_);
        const auto end = waiters_.begin() + static_cast<std::ptrdiff_t>(waiterCount_);
        const auto found = std::find(waiters_.begin(), end, requester);
        if (found == end)
            return;
        std::copy(found + 1, end, found);
        --waiterCount_;
    }

    /* For the server: its connection ended, or its device was reset, and what
     * waited went with it. */
    void clearWaiters() noexcept
    {
        std::lock_guard lock(mutex_);
        waiterCount_ = 0;
    }

    /* Copies the requesters that wait now, in the order they were named, as
     * many as `out` holds, and returns how many it wrote. None while the gate
     * is open. Any thread. */
    [[nodiscard]] std::size_t waiters(std::span<std::uint32_t> out) const noexcept
    {
        std::lock_guard lock(mutex_);
        const auto count = std::min(waiterCount_, out.size());
        std::copy_n(waiters_.begin(), count, out.begin());
        return count;
    }

    /* A device call in progress. An entry that does not own the gate means
     * it is closed, and the call must not be made. */
    class Entry final {
    public:
        Entry() = default;
        Entry(const Entry&) = delete;
        Entry& operator=(const Entry&) = delete;
        Entry(Entry&& other) noexcept
            : gate_(std::exchange(other.gate_, nullptr)),
              activity_(other.activity_)
        {
        }
        Entry& operator=(Entry&& other) noexcept
        {
            if (this != &other) {
                leave();
                gate_ = std::exchange(other.gate_, nullptr);
                activity_ = other.activity_;
            }
            return *this;
        }
        ~Entry() { leave(); }

        [[nodiscard]] explicit operator bool() const noexcept
        {
            return gate_ != nullptr;
        }

    private:
        friend class RequestGate;
        Entry(RequestGate& gate, Activity activity) noexcept
            : gate_(&gate), activity_(activity)
        {
        }

        void leave() noexcept
        {
            if (gate_ != nullptr)
                gate_->leave(activity_);
            gate_ = nullptr;
        }

        RequestGate* gate_ {};
        Activity activity_ {Activity::request};
    };

    /* For the server. */
    [[nodiscard]] Entry enter(Activity activity = Activity::request) noexcept
    {
        std::lock_guard lock(mutex_);
        if (state_.load(std::memory_order_acquire) != State::open)
            return {};
        ++active_;
        if (activity == Activity::request)
            lastEvent_ = Clock::now();
        return Entry {*this, activity};
    }

    /* For the server: how many requests the device deferred behind a renderer
     * fence and has not completed (the guest is waiting for each), as the
     * server counts them. A count that changes is an event, and a gate waiting
     * for the guest to be quiet looks again when it reaches zero. */
    void setOwed(std::size_t count) noexcept
    {
        bool wake = false;
        {
            std::lock_guard lock(mutex_);
            if (owed_ == count)
                return;
            owed_ = count;
            lastEvent_ = Clock::now();
            wake = count == 0 && quietWaiters_ != 0;
        }
        if (wake)
            idle_.notify_all();
    }

    /* For the server: whether the device asks to be told when the gate closes
     * (VhostUserDevice::wantsHoldNotice), which wakes the server then. A gate
     * that has not been asked wakes it only at release() and discard(). */
    void noticeHolds(bool wanted) noexcept
    {
        noticeHolds_.store(wanted, std::memory_order_release);
    }

    /* For the server: whether a connection is being served, which is what
     * reads the gate and tells the device of a closing. A closing waits for
     * the device's notice only while one is, and for as long as one is: the
     * server ends it after its teardown, whose reset settles what the device
     * had, so a closing that lands during the teardown is not answered before
     * the reset has ended. When it begins, this returns how many closings
     * there have been: those found no connection to tell and were answered,
     * and the server notices only the closings after them. */
    std::uint64_t serving(bool on) noexcept
    {
        std::uint64_t closings = 0;
        {
            std::lock_guard lock(mutex_);
            served_ = on;
            if (!on) {
                noticePending_ = false;
                noticeDrained_ = true;
            }
            closings = holds_.load(std::memory_order_relaxed);
        }
        idle_.notify_all();
        return closings;
    }

    /* For the server: the device has settled what it had in flight for the
     * closing it was told of (VhostUserDevice::holdBegun(); `holds` is the
     * count that closing had, holds()), or could not within the time it had
     * (`drained` false). The hold that waits for it returns. */
    void noticeDone(std::uint64_t holds, bool drained) noexcept
    {
        {
            std::lock_guard lock(mutex_);
            /* A notice of an earlier closing that ends after the gate
             * opened and closed again settles nothing of the new one. */
            if (!noticePending_ || holds != holds_.load(std::memory_order_relaxed))
                return;
            noticePending_ = false;
            noticeDrained_ = drained;
        }
        idle_.notify_all();
    }

    /* For the server: when the hold that closed the gate stops waiting for
     * the device's notice. */
    [[nodiscard]] Clock::time_point noticeDeadline() const noexcept
    {
        std::lock_guard lock(mutex_);
        return noticeDeadline_;
    }

    /* How many times the gate has closed from open, which only grows: a server
     * that has told its device of a closing sees a later one by the count,
     * whatever the gate did between. */
    [[nodiscard]] std::uint64_t holds() const noexcept
    {
        return holds_.load(std::memory_order_acquire);
    }

    /* A descriptor that polls readable after release() or discard(), and after
     * a closing when the server asked for it (noticeHolds()), until
     * acknowledgeWake(). */
    [[nodiscard]] int wakeDescriptor() const noexcept
    {
        return wake_.descriptor();
    }

    void acknowledgeWake() const noexcept { (void)wake_.drain(); }

private:
    /* The gate has just closed from open, under the lock. A device that asked
     * for the notice has until `deadline` to settle what it has in flight. */
    void announceHold(Clock::time_point deadline) noexcept
    {
        holds_.fetch_add(1, std::memory_order_acq_rel);
        if (noticeHolds_.load(std::memory_order_acquire)) {
            noticePending_ = served_;
            noticeDrained_ = true;
            noticeDeadline_ = deadline;
            (void)wake_.notify();
        }
    }

    /* No device call is running and the device has settled its notice. */
    [[nodiscard]] bool settled() const noexcept
    {
        return active_ == 0 && !noticePending_;
    }

    void leave(Activity activity) noexcept
    {
        {
            std::lock_guard lock(mutex_);
            --active_;
            if (activity == Activity::request)
                lastEvent_ = Clock::now();
        }
        idle_.notify_all();
    }

    uml::platform::WakeSocket wake_;
    mutable std::mutex mutex_;
    std::condition_variable idle_;
    std::atomic<State> state_ {State::open};
    std::atomic<std::uint64_t> holds_ {};
    std::atomic<bool> noticeHolds_ {false};
    unsigned active_ {};
    /* The closing was announced to a device that asked for the notice, which
     * has not settled yet; what it reported; and when the hold stops
     * waiting. */
    bool noticePending_ {};
    bool noticeDrained_ {true};
    /* A connection is being served (serving()). */
    bool served_ {};
    Clock::time_point noticeDeadline_ {};
    /* Requests the device deferred and has not completed (setOwed). */
    std::size_t owed_ {};
    /* When a request last began or ended, or the owed count last changed. The
     * gate counts a guest as quiet from there. Never set means long ago. */
    Clock::time_point lastEvent_ {};
    /* Calls of holdWhenQuiet() that are waiting. */
    unsigned quietWaiters_ {};
    /* The requesters with a request waiting (noteWaiter), the first
     * `waiterCount_` of the array, in the order they were named. */
    std::array<std::uint32_t, maximumWaiters> waiters_ {};
    std::size_t waiterCount_ {};
};

} // namespace uml::gpu
