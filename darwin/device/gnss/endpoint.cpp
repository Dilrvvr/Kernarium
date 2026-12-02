// SPDX-License-Identifier: GPL-2.0-or-later

#include "endpoint.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <limits>
#include <stdexcept>

#include <sys/event.h>
#include <sys/time.h>
#include <time.h>

namespace uml::gnss {
namespace {

constexpr std::uintptr_t reportIdentifier = 1;
constexpr std::uintptr_t timerIdentifier = 2;

[[nodiscard]] std::int64_t systemUtcNs()
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

/* CLOCK_MONOTONIC_RAW counts the time the host sleeps; the standard library's
 * steady clock on this platform does not. */
[[nodiscard]] std::int64_t systemMonotonicNs()
{
    return static_cast<std::int64_t>(::clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW));
}

/* Whether two reports are one measurement of one position. */
[[nodiscard]] bool sameMeasurement(const Fix& a, const Fix& b)
{
    return a.utcNs == b.utcNs && a.latitude == b.latitude &&
        a.longitude == b.longitude && a.approximate == b.approximate &&
        a.horizontalAccuracy == b.horizontalAccuracy;
}

/* A time plus a duration, saturating. */
[[nodiscard]] std::int64_t after(std::int64_t at, std::int64_t duration)
{
    std::int64_t sum {};
    if (__builtin_add_overflow(at, duration, &sum))
        return duration > 0 ? std::numeric_limits<std::int64_t>::max() :
                              std::numeric_limits<std::int64_t>::min();
    return sum;
}

} // namespace

Endpoint::Endpoint(std::unique_ptr<FixSource> source, Clocks clocks)
    : queue_(::kqueue())
    , clocks_(std::move(clocks))
    , source_(std::move(source))
{
    if (!clocks_.utcNs)
        clocks_.utcNs = systemUtcNs;
    if (!clocks_.monotonicNs)
        clocks_.monotonicNs = systemMonotonicNs;
    if (queue_.get() < 0)
        throw std::runtime_error("creating the Virtio GNSS event queue failed");
    struct kevent report {};
    EV_SET(
        &report, reportIdentifier, EVFILT_USER, EV_ADD | EV_CLEAR, 0, 0, nullptr);
    if (::kevent(queue_.get(), &report, 1, nullptr, 0, nullptr) != 0)
        throw std::runtime_error("registering the Virtio GNSS event failed");
}

Endpoint::~Endpoint() = default;

void Endpoint::poke() noexcept
{
    struct kevent report {};
    EV_SET(&report, reportIdentifier, EVFILT_USER, 0, NOTE_TRIGGER, 0, nullptr);
    /* Nothing to do about a failure: the next timer tick reports the fix. */
    (void)::kevent(queue_.get(), &report, 1, nullptr, 0, nullptr);
}

void Endpoint::report(const Fix& fix)
{
    const auto utc = clocks_.utcNs();
    const auto monotonic = clocks_.monotonicNs();
    {
        std::lock_guard lock(mutex_);
        if (source_ != nullptr)
            return;
        Reported reported {.fix = fix};
        // A measurement cannot lie in the future.
        reported.fix.utcNs = std::min(reported.fix.utcNs, utc);
        if (seen_ && sameMeasurement(seen_->fix, fix)) {
            // The same measurement offered again keeps its instant.
            reported.measuredNs = seen_->measuredNs;
        } else {
            reported.measuredNs =
                after(monotonic, -ageOf(reported.fix.utcNs, utc));
            seen_ = Seen {fix, reported.measuredNs};
        }
        reported_ = reported;
        ++generation_;
    }
    poke();
}

void Endpoint::clear()
{
    {
        std::lock_guard lock(mutex_);
        if (source_ != nullptr)
            return;
        reported_.reset();
        ++withdrawals_;
        ++generation_;
    }
    poke();
}

void Endpoint::setPowerObserver(PowerObserver observer)
{
    bool powered = false;
    PowerObserver notify;
    {
        std::lock_guard lock(mutex_);
        observer_ = std::move(observer);
        powered = powered_;
        notify = observer_;
    }
    if (notify && powered)
        notify(true);
}

void Endpoint::setWakeHook(WakeHook hook)
{
    std::lock_guard lock(mutex_);
    wakeHook_ = std::move(hook);
}

bool Endpoint::powered() const
{
    std::lock_guard lock(mutex_);
    return powered_;
}

bool Endpoint::drain()
{
    bool timerFired = false;
    constexpr timespec noWait {};
    std::array<struct kevent, 8> raw {};
    for (;;) {
        const int count = ::kevent(
            queue_.get(),
            nullptr,
            0,
            raw.data(),
            static_cast<int>(raw.size()),
            &noWait);
        if (count < 0) {
            if (errno == EINTR)
                continue;
            throw std::runtime_error("draining Virtio GNSS events failed");
        }
        for (int index = 0; index < count; ++index) {
            const auto& event = raw[static_cast<std::size_t>(index)];
            if ((event.flags & EV_ERROR) != 0)
                continue;
            if (event.filter == EVFILT_TIMER)
                timerFired = true;
        }
        if (count < static_cast<int>(raw.size()))
            return timerFired;
    }
}

void Endpoint::startTimer(std::chrono::milliseconds period)
{
    struct kevent timer {};
    // Adding the same identifier again restarts the period.
    EV_SET(
        &timer,
        timerIdentifier,
        EVFILT_TIMER,
        EV_ADD | EV_ENABLE,
        0,
        static_cast<intptr_t>(period.count()),
        nullptr);
    if (::kevent(queue_.get(), &timer, 1, nullptr, 0, nullptr) != 0)
        throw std::runtime_error("starting the Virtio GNSS timer failed");
}

void Endpoint::stopTimer() noexcept
{
    struct kevent timer {};
    EV_SET(&timer, timerIdentifier, EVFILT_TIMER, EV_DELETE, 0, 0, nullptr);
    /* ENOENT: the timer was not running. */
    (void)::kevent(queue_.get(), &timer, 1, nullptr, 0, nullptr);
}

std::uint64_t Endpoint::generation() const
{
    std::lock_guard lock(mutex_);
    return generation_;
}

std::int64_t Endpoint::monotonicNow() const
{
    return clocks_.monotonicNs();
}

Endpoint::Snapshot Endpoint::snapshot(std::int64_t nowUtcNs)
{
    const auto monotonic = clocks_.monotonicNs();
    std::lock_guard lock(mutex_);
    Snapshot snapshot {.withdrawals = withdrawals_, .monotonicNs = monotonic};
    if (source_ != nullptr) {
        if (auto fix = source_->latest(nowUtcNs)) {
            const auto age = ageOf(fix->utcNs, nowUtcNs);
            snapshot.held = Held {*fix, age, holdLimitNs(*fix) - age};
        }
        return snapshot;
    }
    if (!reported_)
        return snapshot;
    // How old it is, by a clock the wall clock's corrections do not reach.
    const auto age = std::max<std::int64_t>(0, monotonic - reported_->measuredNs);
    if (auto fix = heldFix(reported_->fix, age)) {
        snapshot.held = Held {*fix, age, holdLimitNs(reported_->fix) - age};
        return snapshot;
    }
    // Past its limit: retired until the host reports another.
    reported_.reset();
    return snapshot;
}

void Endpoint::setPowered(bool powered, std::int64_t nowUtcNs)
{
    PowerObserver notify;
    {
        std::lock_guard lock(mutex_);
        if (powered_ == powered)
            return;
        powered_ = powered;
        if (!powered && source_ == nullptr) {
            // The session is over, and what the host reported belongs to it:
            // a quick reopen must not be given the position again before the
            // host has said whether it still stands. A report made after this
            // is the next session's.
            reported_.reset();
            ++withdrawals_;
        }
        if (source_ != nullptr)
            source_->powerChanged(powered, nowUtcNs);
        notify = observer_;
    }
    if (notify)
        notify(powered);
}

void Endpoint::requestWake()
{
    WakeHook hook;
    {
        std::lock_guard lock(mutex_);
        hook = wakeHook_;
    }
    if (hook)
        hook();
}

} // namespace uml::gnss
