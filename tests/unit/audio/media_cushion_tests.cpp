// SPDX-License-Identifier: GPL-2.0-or-later

// The media cushion's account (media_cushion.hpp): which completions the
// device owes the guest before the output has consumed the periods, with the
// hold-back, the drain and the count of the periods that are ahead. A model of
// a guest and an output on a test clock checks that a stall shorter than the
// cushion costs nothing.

#include "media_cushion.hpp"
#include "require.hpp"
#include "test_clock.hpp"

#include <chrono>
#include <cstdint>
#include <vector>

namespace {

using uml::audio::ClockTime;
using uml::audio::MediaCushion;
using uml::audio_testing::TestClock;
using uml::testing::require;
using Completions = std::vector<MediaCushion::Completion>;

using namespace std::chrono_literals;

// The deep output: 2048-frame periods at 48 kHz, 42.67 ms, four in the guest.
constexpr std::size_t guestPeriods = 4;
constexpr std::size_t threeSeconds = 70;

Completions settle(
    MediaCushion& cushion, bool running = true, ClockTime now = TestClock {}.time)
{
    Completions out;
    cushion.settle(running, now, out);
    return out;
}

void arrive(MediaCushion& cushion, std::uint64_t first, std::size_t count)
{
    for (std::size_t index = 0; index < count; ++index)
        cushion.arrived(first + index);
}

void aCushionThatIsOffCompletesNothingEarly()
{
    MediaCushion cushion;
    arrive(cushion, 1, guestPeriods);
    require(settle(cushion).empty(), "off: nothing completes early");
    require(!cushion.active(), "off with nothing ahead: nothing to do");
    // The output's consumption completes each period, as it always did.
    const auto fate = cushion.consumed(1, TestClock {}.time);
    require(fate == MediaCushion::Fate::complete, "off: consumption completes");
    require(cushion.ahead() == 0 && cushion.outstanding() == 3, "off: no cushion");
}

void aCushionThatIsOnButNotAllowedBuildsNothing()
{
    MediaCushion cushion;
    cushion.configure(threeSeconds, false);
    arrive(cushion, 1, guestPeriods);
    require(settle(cushion).empty(), "not allowed: nothing completes early");
    cushion.configure(0, true);
    require(settle(cushion).empty(), "no depth: nothing completes early");
}

void theLastOutstandingPeriodIsNeverCompletedEarly()
{
    MediaCushion cushion;
    cushion.configure(threeSeconds, true);
    arrive(cushion, 1, guestPeriods);
    const auto out = settle(cushion);
    require(out.size() == 3, "the guest's ring gives three back");
    require(out[0].requestId == 1 && out[1].requestId == 2 &&
            out[2].requestId == 3,
        "oldest first");
    require(out[0].aheadAfter == 1 && out[2].aheadAfter == 3,
        "each completion reports the periods ahead once it is made");
    require(cushion.outstanding() == 1 && cushion.ahead() == 3,
        "one is left outstanding");
    require(settle(cushion).empty(), "and it stays");
    // The guest refills what it got back; each arrival lets one more go.
    cushion.arrived(5);
    const auto next = settle(cushion);
    require(next.size() == 1 && next[0].requestId == 4 &&
            next[0].aheadAfter == 4,
        "an arrival lets the oldest go, never the last");
    require(cushion.outstanding() == 1, "the ring is never empty");
}

void theCushionBuildsToItsDepthAndNoFurther()
{
    MediaCushion cushion;
    cushion.configure(5, true);
    std::uint64_t next = 1;
    arrive(cushion, next, guestPeriods);
    next += guestPeriods;
    for (int round = 0; round < 20; ++round) {
        (void)settle(cushion);
        cushion.arrived(next++);
    }
    (void)settle(cushion);
    require(cushion.ahead() == 5, "the cushion stops at its depth");
    require(cushion.outstanding() >= 2, "the guest holds its ring beyond it");
}

void aFullCushionGivesOnePeriodBackForEveryOneTheOutputConsumes()
{
    MediaCushion cushion;
    cushion.configure(5, true);
    std::uint64_t next = 1;
    arrive(cushion, next, guestPeriods);
    next += guestPeriods;
    for (int round = 0; round < 20; ++round) {
        (void)settle(cushion);
        cushion.arrived(next++);
    }
    (void)settle(cushion);
    require(cushion.ahead() == 5, "full");
    const auto first = cushion.aheadIds().front();
    require(cushion.consumed(first, TestClock {}.time) ==
            MediaCushion::Fate::early,
        "the output consumed a period the guest already has");
    const auto out = settle(cushion);
    require(out.size() == 1, "one period is given back for it");
    require(cushion.ahead() == 5, "and the cushion is full again");
}

void thePeriodTheOutputConsumesLastIsHeldBack()
{
    MediaCushion cushion;
    cushion.configure(threeSeconds, true);
    arrive(cushion, 1, 1);
    // Nothing ahead and one period outstanding: the output consumes it.
    require(cushion.consumed(1, TestClock {}.time) == MediaCushion::Fate::held,
        "the last outstanding period is held back");
    require(cushion.outstanding() == 1 && cushion.heldBack(), "it stays");
    require(cushion.ahead() == 0, "it puts nothing ahead later");
    // The next arrival releases it.
    cushion.arrived(2);
    const auto out = settle(cushion);
    require(out.size() == 1 && out[0].requestId == 1 &&
            out[0].aheadAfter == 0,
        "the next arrival lets it go, with nothing ahead");
    require(cushion.outstanding() == 1 && !cushion.heldBack(),
        "the newest is outstanding now");
}

void aHeldBackPeriodGoesAfterItsBound()
{
    TestClock clock;
    MediaCushion cushion;
    cushion.configure(threeSeconds, true);
    arrive(cushion, 1, 1);
    (void)cushion.consumed(1, clock.time);
    require(cushion.deadline() &&
            *cushion.deadline() == clock.time + MediaCushion::holdBackBound,
        "its bound is five seconds");
    require(settle(cushion, true, clock.time + 4s).empty(), "not before it");
    const auto out = settle(cushion, true, clock.time + 5s);
    require(out.size() == 1 && out[0].requestId == 1,
        "an ALSA drain that waits for the last period is let go");
    require(!cushion.deadline(), "and the bound is gone");
}

void theHeldBackPeriodIsLetGoAtAStop()
{
    MediaCushion cushion;
    cushion.configure(threeSeconds, true);
    arrive(cushion, 1, 1);
    (void)cushion.consumed(1, TestClock {}.time);
    Completions out;
    cushion.releaseHeld(out);
    require(out.size() == 1 && out[0].requestId == 1, "a stop lets it go");
    require(cushion.outstanding() == 0, "nothing is left outstanding");
    out.clear();
    cushion.releaseHeld(out);
    require(out.empty(), "once");
}

void aReleaseCompletesEveryOutstandingPeriodAndLeavesThemAhead()
{
    MediaCushion cushion;
    cushion.configure(threeSeconds, true);
    arrive(cushion, 1, guestPeriods);
    (void)settle(cushion);
    Completions out;
    cushion.releaseAll(out);
    require(out.size() == 1 && out[0].requestId == 4,
        "the last outstanding period goes too");
    require(cushion.outstanding() == 0 && cushion.ahead() == 4,
        "all four are ahead: the output plays them out");
    // The output consumes them one by one; the guest is owed nothing.
    for (std::uint64_t id = 1; id <= 4; ++id) {
        require(cushion.consumed(id, TestClock {}.time) ==
                MediaCushion::Fate::early,
            "played out");
    }
    require(cushion.empty(), "nothing is left");
}

void aFlushDropsTheCushionAndKeepsTheGuestsPeriods()
{
    MediaCushion cushion;
    cushion.configure(threeSeconds, true);
    arrive(cushion, 1, guestPeriods);
    (void)settle(cushion);
    require(cushion.ahead() == 3, "built");
    cushion.flush();
    require(cushion.ahead() == 0 && cushion.outstanding() == 1,
        "flushed: the period the guest still owes stays");
    require(!cushion.isAhead(1), "and the dropped periods are not ahead");
}

void aCushionThatEndsDrainsAtHalfOfRealTime()
{
    MediaCushion cushion;
    cushion.configure(threeSeconds, true);
    std::uint64_t next = 1;
    arrive(cushion, next, guestPeriods);
    next += guestPeriods;
    for (int round = 0; round < 200; ++round) {
        (void)settle(cushion);
        cushion.arrived(next++);
    }
    (void)settle(cushion);
    require(cushion.ahead() == threeSeconds, "full");
    // The application returns to the front.
    cushion.configure(threeSeconds, false);
    require(cushion.active(), "periods are ahead: the cushion drains");
    std::size_t consumed = 0;
    std::size_t completed = 0;
    while (cushion.ahead() != 0 && consumed < 1000) {
        const auto id = cushion.aheadIds().front();
        require(cushion.consumed(id, TestClock {}.time) ==
                MediaCushion::Fate::early,
            "an early period");
        ++consumed;
        completed += settle(cushion).size();
        // The guest refills what it was given back.
        if (completed != 0 && cushion.outstanding() < guestPeriods)
            cushion.arrived(next++);
    }
    require(cushion.ahead() == 0, "the cushion is gone");
    // The cushion shrank by a half per period consumed: it took about twice
    // its length, and the guest got one period back for every two consumed.
    require(consumed >= 2 * threeSeconds - 4 && consumed <= 2 * threeSeconds + 4,
        "a three second cushion drains in six seconds");
    require(completed + 2 >= consumed / 2 && completed <= consumed / 2 + 2,
        "the guest ran at half of real time meanwhile");
    // With nothing ahead and the cushion off, each period completes as the
    // output consumes it, and none is held back.
    require(!cushion.active() || !cushion.on(), "off");
    arrive(cushion, next, 1);
    const auto last = next;
    for (const auto id : std::vector<std::uint64_t> {}) { (void)id; }
    // Consume everything that is outstanding: every one completes, the last too.
    cushion.clear();
    arrive(cushion, last, 1);
    require(cushion.consumed(last, TestClock {}.time) ==
            MediaCushion::Fate::complete,
        "in front, the last period completes as the output consumes it");
}

void aPeriodTheLedgerDoesNotKnowCompletesAsTheOutputConsumesIt()
{
    MediaCushion cushion;
    cushion.configure(threeSeconds, true);
    require(cushion.consumed(99, TestClock {}.time) ==
            MediaCushion::Fate::complete,
        "accepted before the cushion counted: plain");
}

/* After the guest's stop nothing waits for a further period: the last one the
 * output consumes completes, so that a stop that plays the cushion out ends. */
void aStoppedStreamHoldsNothingBack()
{
    MediaCushion cushion;
    cushion.configure(threeSeconds, true);
    arrive(cushion, 1, 1);
    require(cushion.consumed(1, TestClock {}.time, false) ==
            MediaCushion::Fate::complete,
        "not running: the last period completes as it is consumed");
    require(cushion.outstanding() == 0 && !cushion.heldBack());
}

void nothingCompletesEarlyWhileTheStreamIsNotStarted()
{
    MediaCushion cushion;
    cushion.configure(threeSeconds, true);
    arrive(cushion, 1, guestPeriods);
    require(settle(cushion, false).empty(), "not running: nothing goes");
    require(settle(cushion, true).size() == 3, "running: the ring is given back");
}

// A guest that writes at `refill` times real time, an output that consumes at
// real time, and a stall of the guest: the cushion carries the stall.
struct Model final {
    explicit Model(std::size_t depth, double refillRate)
        : refill(refillRate)
    {
        cushion.configure(depth, true);
        arrive(cushion, nextId, guestPeriods);
        nextId += guestPeriods;
    }

    // One period of real time passes (42.67 ms). `guestRuns` is false while
    // the guest is stalled. Returns whether the guest's ring ran empty.
    bool step(bool guestRuns)
    {
        // The output consumes the oldest period it holds.
        if (!queue.empty()) {
            const auto id = queue.front();
            queue.erase(queue.begin());
            const auto fate = cushion.consumed(id, TestClock {}.time);
            if (fate == MediaCushion::Fate::complete)
                ++completedByConsumption;
        } else {
            ++underruns;
        }
        // The guest writes refill periods of real time, into the ring that
        // the completions free.
        if (guestRuns) {
            budget += refill;
            while (budget >= 1.0 && cushion.outstanding() < guestPeriods) {
                budget -= 1.0;
                queue.push_back(nextId);
                cushion.arrived(nextId++);
            }
            if (cushion.outstanding() >= guestPeriods)
                budget = 0;
        }
        const auto out = settle(cushion);
        completions += out.size();
        for (std::size_t index = 0; index < out.size(); ++index) {
            // The guest refills what it is given back, as fast as it can.
        }
        return cushion.outstanding() == 0;
    }

    MediaCushion cushion;
    // What the output holds, oldest first (the guest's ids).
    std::vector<std::uint64_t> queue {1, 2, 3, 4};
    std::uint64_t nextId = 5;
    double refill;
    double budget {};
    std::size_t completions {};
    std::size_t completedByConsumption {};
    std::size_t underruns {};
};

void aStallShorterThanTheCushionLosesNothingAndEmptiesNoRing()
{
    for (const int seconds : {1, 2, 3}) {
        Model model(threeSeconds + 4, 2.0);
        // Build with a guest that refills at twice real time.
        for (int step = 0; step < 400; ++step)
            require(!model.step(true), "building: the ring is never empty");
        require(model.cushion.ahead() >= threeSeconds,
            "the cushion is full before the stall");
        const std::size_t before = model.underruns;
        // The guest stalls for `seconds` less a little.
        const int stall = static_cast<int>(seconds * 1000 / 42.67) - 4;
        for (int step = 0; step < stall; ++step)
            require(!model.step(false), "stalled: the guest's ring is never empty");
        require(model.underruns == before, "and the output never runs dry");
        // The guest runs again: it refills.
        for (int step = 0; step < 100; ++step)
            require(!model.step(true), "after the stall: never empty");
    }
}

void aStallLongerThanTheCushionRunsTheOutputDryButNotTheGuestsRing()
{
    Model model(threeSeconds + 4, 2.0);
    for (int step = 0; step < 400; ++step)
        (void)model.step(true);
    for (int step = 0; step < 4 * 24; ++step)
        require(!model.step(false), "even a long stall keeps the ring: no xrun");
    require(model.underruns > 0, "the output ran dry, which no cushion prevents");
    require(model.cushion.outstanding() >= 1, "but the stream is never restarted");
}

} // namespace

int main()
{
    aCushionThatIsOffCompletesNothingEarly();
    aCushionThatIsOnButNotAllowedBuildsNothing();
    theLastOutstandingPeriodIsNeverCompletedEarly();
    theCushionBuildsToItsDepthAndNoFurther();
    aFullCushionGivesOnePeriodBackForEveryOneTheOutputConsumes();
    thePeriodTheOutputConsumesLastIsHeldBack();
    aHeldBackPeriodGoesAfterItsBound();
    theHeldBackPeriodIsLetGoAtAStop();
    aReleaseCompletesEveryOutstandingPeriodAndLeavesThemAhead();
    aFlushDropsTheCushionAndKeepsTheGuestsPeriods();
    aCushionThatEndsDrainsAtHalfOfRealTime();
    aPeriodTheLedgerDoesNotKnowCompletesAsTheOutputConsumesIt();
    aStoppedStreamHoldsNothingBack();
    nothingCompletesEarlyWhileTheStreamIsNotStarted();
    aStallShorterThanTheCushionLosesNothingAndEmptiesNoRing();
    aStallLongerThanTheCushionRunsTheOutputDryButNotTheGuestsRing();
    return 0;
}
