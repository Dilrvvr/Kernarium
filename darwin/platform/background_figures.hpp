// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>

namespace uml::platform {

/* How long the application held the guest's vCPU threads down and how long it
 * raised them, for the session record's checkpoint (runtime/session_record.hpp)
 * to write per row, so that a report says whether a guest's sound ran with its
 * vCPUs lifted: the background throttle the application applies to a guest
 * that runs unseen (the system's background policy), and the raise of its
 * quality of service for a sound behind the screen (an override of the carriers').
 * Each is a total since the process began, counting the stretch in progress,
 * in nanoseconds on one steady clock; the record differences two readings.
 *
 * The runtime notes a change where it applies it, after the threads have
 * changed: a throttle or a raise is in force while at least one thread holds
 * it. The notes are rare (a few a minute at most); the reader takes no lock
 * and waits for nothing. One copy per image, and the application's runtime and
 * the record share an image. */
struct BackgroundFigures final {
    std::uint64_t throttle_ns {};
    std::uint64_t raise_ns {};
};

namespace detail {

/* Nanoseconds on the steady clock, never 0. */
[[nodiscard]] inline std::uint64_t backgroundNanoseconds() noexcept
{
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count()) + 1U;
}

/* The time one condition has been in force, in one word: its low 63 bits hold
 * the time it was in force before its present stretch (when it is not in
 * force), or that time minus the moment the present stretch began (when it is),
 * modulo 2^63, and the top bit says which. A writer changes the word with one
 * compare-and-swap and a reader loads it once, so a reader can never meet a
 * writer in the middle of a change: it reads the state before or after, and
 * the total at a later moment is the word's value plus that moment while the
 * stretch lasts. Neither side waits for the other, and the totals only grow. */
class Meter final {
public:
    /* One reading of the word, projected to a moment that the reader took
     * BEFORE `load()`. A writer that changed the word since that moment makes
     * the reading a late one, never an early one: a stretch that ended counts
     * whole, and one that began counts nothing yet. A reading therefore never
     * passes the total the meter ends with, and a later reading is never below
     * it. */
    class Word final {
    public:
        constexpr Word() noexcept = default;
        [[nodiscard]] std::uint64_t at(std::uint64_t nowNs) const noexcept
        {
            const std::uint64_t value = packed_ >> 1;
            if ((packed_ & inForce) == 0)
                return value;
            /* A stretch that began after `nowNs` takes the sum below the total
             * before it, and below zero (modulo 2^63) when that total is
             * small. A true total is far below 2^62 ns (146 years), so a sum
             * in the upper half is one such, and counts nothing. */
            const std::uint64_t sum = (value + nowNs) & mask;
            return sum >= negative ? 0 : sum;
        }

    private:
        friend class Meter;
        explicit constexpr Word(std::uint64_t packed) noexcept : packed_(packed) {}
        std::uint64_t packed_ {};
    };

    /* The condition is in force from `nowNs` on (true), or is not any more
     * (false). A call that changes nothing changes nothing. */
    void note(bool force, std::uint64_t nowNs) noexcept
    {
        change(force, [nowNs] { return nowNs; });
    }

    /* The same at the moment of the change itself: the clock is read just
     * before each attempt to publish, so that a writer that was preempted
     * does not publish a moment that has long passed. */
    void note(bool force) noexcept
    {
        change(force, [] { return backgroundNanoseconds(); });
    }

    [[nodiscard]] Word load() const noexcept
    {
        return Word {word_.load(std::memory_order_acquire)};
    }

    /* Forgets everything: for a test of the figure itself. */
    void clear() noexcept { word_.store(0, std::memory_order_release); }

private:
    template <typename Now>
    void change(bool force, Now&& now) noexcept
    {
        auto word = word_.load(std::memory_order_relaxed);
        for (;;) {
            if (((word & inForce) != 0) == force)
                return;
            const std::uint64_t nowNs = now();
            const std::uint64_t value = word >> 1;
            const std::uint64_t next = force ? value - nowNs : value + nowNs;
            const std::uint64_t packed = ((next & mask) << 1) | (force ? inForce : 0U);
            if (word_.compare_exchange_weak(
                    word, packed, std::memory_order_release, std::memory_order_relaxed))
                return;
        }
    }

    static constexpr std::uint64_t inForce = 1U;
    static constexpr std::uint64_t mask = ~std::uint64_t {0} >> 1;
    static constexpr std::uint64_t negative = std::uint64_t {1} << 62;
    std::atomic<std::uint64_t> word_ {0};
};

inline Meter throttleMeter;
inline Meter raiseMeter;

} // namespace detail

/* The throttle is in force (some thread is held down), or is not. */
inline void noteBackgroundThrottle(bool inForce) noexcept
{
    detail::throttleMeter.note(inForce);
}

/* The same at `nowNs`, a test's own clock. */
inline void noteBackgroundThrottle(bool inForce, std::uint64_t nowNs) noexcept
{
    detail::throttleMeter.note(inForce, nowNs);
}

/* The raise is in force (some thread is raised), or is not. */
inline void noteBackgroundRaise(bool inForce) noexcept
{
    detail::raiseMeter.note(inForce);
}

inline void noteBackgroundRaise(bool inForce, std::uint64_t nowNs) noexcept
{
    detail::raiseMeter.note(inForce, nowNs);
}

/* The figures at `nowNs`, a test's own clock. */
[[nodiscard]] inline BackgroundFigures backgroundFigures(std::uint64_t nowNs) noexcept
{
    return {detail::throttleMeter.load().at(nowNs), detail::raiseMeter.load().at(nowNs)};
}

/* The figures now: the clock is read before the words, so no reading is from
 * a moment later than the words it counts, and a writer that finishes in
 * between makes the reading a total that the meter keeps. */
[[nodiscard]] inline BackgroundFigures backgroundFigures() noexcept
{
    const auto nowNs = detail::backgroundNanoseconds();
    return {detail::throttleMeter.load().at(nowNs), detail::raiseMeter.load().at(nowNs)};
}

/* For a test of the figures: nothing was ever in force. */
inline void forgetBackgroundFigures() noexcept
{
    detail::throttleMeter.clear();
    detail::raiseMeter.clear();
}

} // namespace uml::platform
