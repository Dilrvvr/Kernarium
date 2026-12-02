// SPDX-License-Identifier: GPL-2.0-or-later

#include "audio_background.hpp"
#include "playback_rest.hpp"
#include "require.hpp"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <iterator>
#include <memory>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using uml::audio::AudioBackground;
using uml::audio::BackgroundMode;
using uml::audio::OutputRest;
using uml::testing::require;
using Verdict = OutputRest::Verdict;
using Clock = OutputRest::Clock;
using namespace std::chrono;

constexpr std::uint32_t sampleRate = 48000;
constexpr std::uint32_t periodFrames = 1024;
constexpr std::size_t periodBytes = periodFrames * 4;
constexpr std::size_t slots = 4;
const Clock::time_point origin {seconds(1000)};

/* One period of the guest's sound: digital silence, or a sound. */
std::vector<std::uint8_t> period(bool silent, std::size_t offset = 17)
{
    std::vector<std::uint8_t> pcm(periodBytes, 0);
    if (!silent)
        pcm[offset] = 1;
    return pcm;
}

const auto silence = period(true);
const auto sound = period(false);

/* The sink as the rest sees it: the periods it holds, the engine, and what
 * the rest asked of it. */
struct Sink final : OutputRest::Effects {
    OutputRest rest;
    Clock::time_point now = origin;
    std::deque<int> queue;
    std::vector<int> completed;
    int paused {};
    int resumed {};
    // How long the engine's start blocks the device thread (nothing since the
    // start is made off it: the rows that mean it say so).
    nanoseconds startBlock {};
    // The clock the rest handed over when it ended.
    uml::audio::MuteClock handed;
    // The periods the engine held when the rest began, and the time it was
    // started again, for what a row asks.
    std::size_t heldAtResume {};
    Clock::time_point resumedAt {};
    int next {};

    Sink() { rest.configure(sampleRate, periodFrames, slots); }

    void pause() override { ++paused; }
    void resume(const uml::audio::MuteClock& clock) override
    {
        ++resumed;
        heldAtResume = queue.size();
        now += startBlock;
        resumedAt = now;
        handed = clock;
    }
    [[nodiscard]] std::size_t held() const override { return queue.size(); }
    void complete() override
    {
        completed.push_back(queue.front());
        queue.pop_front();
    }
    // When the output last consumed a period: just now, unless a row says.
    std::optional<Clock::time_point> consumed;
    [[nodiscard]] Clock::time_point lastConsumed() const override
    {
        return consumed.value_or(now);
    }

    /* The guest gives a period; the sink holds it first, as it does. */
    Verdict give(bool armed, const std::vector<std::uint8_t>& pcm)
    {
        queue.push_back(next++);
        return rest.arrived(armed, pcm, queue.size() == 1, now, *this);
    }
};

/* Only the media mode with the application's word arms the rest. */
void onlyTheMediaModeWithTheSignalIsArmed()
{
    for (const auto mode : {BackgroundMode::front, BackgroundMode::paused,
             BackgroundMode::media}) {
        for (const bool signal : {false, true}) {
            require(OutputRest::armed(mode, signal) ==
                    (mode == BackgroundMode::media && signal),
                "armed is the media mode and the signal");
        }
    }
}

/* The hub's level: false until set, the output is woken by a change only. */
void theHubKeepsTheLevelAndWakesOnAChange()
{
    struct Waker final : uml::audio::Waker {
        void notify() const noexcept override { ++count; }
        mutable int count {};
    };
    auto waker = std::make_shared<Waker>();
    AudioBackground hub;
    hub.setWaker(waker);
    require(!hub.mediaPaused(), "the session is not said paused at first");
    hub.setMediaPaused(true);
    require(hub.mediaPaused() && waker->count == 1, "a change wakes the output");
    hub.setMediaPaused(true);
    require(waker->count == 1, "the same word wakes nothing");
    hub.setMediaPaused(false);
    require(!hub.mediaPaused() && waker->count == 2, "and so does the end");
    // The mode's own word is not touched by it.
    require(hub.modeWord().sets == 0 && hub.mode() == BackgroundMode::front,
        "the mode and its count stand");
}

/* Not armed, whatever the guest writes and for however long: the sink plays
 * every period as it did, and the rest asks nothing of it. This is the game's
 * silence in a window (the media mode, no signal), a playing session's silent
 * passage, the front mode and the paused mode. */
void withoutTheSignalNothingChanges()
{
    Sink sink;
    for (int index = 0; index < 5000; ++index) {
        const bool silent = index % 7 != 0 || index > 100;
        require(sink.give(false, silent ? silence : sound) == Verdict::play,
            "an unarmed period is played");
        sink.queue.clear();
        require(!sink.rest.resting(), "no rest");
        sink.now += microseconds(21333);
    }
    require(sink.paused == 0 && sink.resumed == 0, "the engine is not asked");
}

/* The silence counts from the arming, for the bound and the whole buffer: 150
 * ms at 48 kHz is 7200 frames, eight periods of 1024. */
void restsAfterTheBoundOfSilence()
{
    Sink sink;
    for (int index = 0; index < 7; ++index)
        require(sink.give(true, silence) == Verdict::play,
            "a period short of the bound is played");
    require(sink.paused == 0 && !sink.rest.resting(), "no rest yet");
    require(sink.give(true, silence) == Verdict::held,
        "the period that completes the bound is the rest clock's");
    require(sink.paused == 1 && sink.rest.resting(), "the engine rests once");
    require(sink.give(true, silence) == Verdict::held,
        "the next silent period is held");
    require(sink.paused == 1, "and the engine is not paused again");
}

/* A buffer longer than the bound waits for the whole of it, so that no period
 * that is audible is still queued when the engine pauses. */
void aLongBufferIsWaitedForWhole()
{
    // 8 periods of 4096 frames (85 ms each): 32768 frames, far beyond 7200.
    Sink sink;
    sink.rest.configure(sampleRate, 4096, 8);
    const auto big = std::vector<std::uint8_t>(4096 * 4, 0);
    for (int index = 0; index < 7; ++index)
        require(sink.rest.arrived(true, big, true, sink.now, sink) ==
                Verdict::play,
            "seven of eight periods are not the whole buffer");
    require(sink.rest.arrived(true, big, true, sink.now, sink) == Verdict::held,
        "the eighth is");
}

/* A sound before the bound starts the count again, and so does a period that
 * is not armed. */
void aSoundOrADisarmedPeriodStartsTheCountAgain()
{
    Sink sink;
    for (int index = 0; index < 7; ++index)
        (void)sink.give(true, silence);
    require(sink.give(true, sound) == Verdict::play, "a sound is played");
    for (int index = 0; index < 7; ++index)
        require(sink.give(true, silence) == Verdict::play, "counting again");
    require(sink.paused == 0, "no rest yet");
    sink.rest.disarmed();
    for (int index = 0; index < 7; ++index)
        require(sink.give(true, silence) == Verdict::play,
            "counting again after a disarmed period");
    require(sink.paused == 0, "still none");
    require(sink.give(true, silence) == Verdict::held, "and then the rest");
}

/* The rest ends at the first period that is not silent: the clock completes
 * what is due, the engine restarts once, and the sound is the player's with
 * the periods that were held. */
void restartsAtTheFirstSound()
{
    Sink sink;
    for (int index = 0; index < 8; ++index)
        (void)sink.give(true, silence);
    require(sink.rest.resting(), "at rest");
    sink.now += milliseconds(100);
    for (int index = 0; index < 3; ++index)
        require(sink.give(true, silence) == Verdict::held, "silence is held");
    sink.now += milliseconds(10);
    const auto before = sink.queue.size();
    require(sink.give(true, sound) == Verdict::resumed,
        "a sound ends the rest");
    require(sink.resumed == 1 && !sink.rest.resting(), "the engine restarts once");
    // What fell due before the restart completed on the clock, and the sound
    // that ended the rest was left to the player, last.
    require(!sink.completed.empty(), "the due periods completed");
    require(sink.queue.back() == static_cast<int>(before),
        "the new period is held for the player, newest");
    require(std::is_sorted(sink.completed.begin(), sink.completed.end()),
        "completed in order");
    // A period that follows is played, and counts afresh.
    require(sink.give(true, silence) == Verdict::play, "then it plays");
}

/* A silent period that comes when the signal is gone also ends the rest. */
void aPeriodWithoutTheSignalEndsTheRest()
{
    Sink sink;
    for (int index = 0; index < 8; ++index)
        (void)sink.give(true, silence);
    sink.now += milliseconds(30);
    require(sink.give(false, silence) == Verdict::resumed,
        "silence without the signal restarts the engine");
    require(sink.resumed == 1 && !sink.rest.resting(), "once");
}

/* A look that finds the rest no longer armed restarts the engine at once,
 * and a look that finds it armed does nothing. */
void aLookEndsTheRestWhenTheSignalGoes()
{
    Sink sink;
    for (int index = 0; index < 8; ++index)
        (void)sink.give(true, silence);
    sink.rest.look(true, sink.now, sink);
    require(sink.resumed == 0 && sink.rest.resting(), "still armed: at rest");
    sink.now += milliseconds(50);
    sink.rest.look(false, sink.now, sink);
    require(sink.resumed == 1 && !sink.rest.resting(), "restarted");
    require(!sink.completed.empty() && sink.completed.size() < 8,
        "the periods that were due completed first");
    sink.rest.look(false, sink.now, sink);
    require(sink.resumed == 1, "a second look restarts nothing");
}

/* The rest clock completes the periods one period duration apart, oldest
 * first, and no earlier. */
void theRestClockCompletesOnTheSchedule()
{
    Sink sink;
    for (int index = 0; index < 8; ++index)
        (void)sink.give(true, silence);
    require(sink.queue.size() == 8, "nothing completed yet");
    sink.rest.service(sink.now + microseconds(21332), sink);
    require(sink.completed.empty(), "none is due a hair early");
    sink.rest.service(sink.now + microseconds(21334), sink);
    require(sink.completed == std::vector<int> {0}, "the first is due");
    sink.rest.service(sink.now + milliseconds(70), sink);
    require(sink.completed == std::vector<int>({0, 1, 2}),
        "three are due by 70 ms, in order");
    require(sink.rest.deadline() ==
            sink.now + nanoseconds(4 * 21'333'333 + 1),
        "the next stays on the original schedule");
}

/* A stream that ends, a reset and a mute forget the rest without touching the
 * engine. */
void forgetEndsTheRestWithoutTheEngine()
{
    Sink sink;
    for (int index = 0; index < 8; ++index)
        (void)sink.give(true, silence);
    sink.rest.forget();
    require(!sink.rest.resting() && sink.resumed == 0, "no rest, no restart");
    // The count starts again.
    for (int index = 0; index < 7; ++index)
        require(sink.give(true, silence) == Verdict::play, "counting again");
}

/* The guest's side of a restart. The geometry is Andarium's Android: 48 kHz,
 * 256-frame periods (5.3 ms) and a ring of four, 21.3 ms in all; Linux fails a
 * write that waits for a free period longer than 100 ms. The guest keeps its
 * ring full: it gives a period whenever one has completed. The player
 * completes a period one period duration after the one before; the rest clock
 * completes at the same rate; the guest pauses its media (silence), and plays
 * again later. The output starts again off the device thread, as the sink does
 * it: the periods the sink holds complete on the clock the rest handed over
 * for `startTime` and the hardware's `firstCycle`, and go to the player when
 * the thread reports. Returns when each period completed. */
struct Guest final : OutputRest::Effects {
    static constexpr std::uint32_t frames = 256;
    static constexpr std::size_t ring = 4;
    static constexpr auto writeTimeout = milliseconds(100);

    OutputRest rest;
    Clock::time_point now = origin;
    nanoseconds startTime {};
    nanoseconds firstCycle {};
    // The control: the start blocks the device thread, as the first version
    // of the restart did, and nothing completes meanwhile.
    bool inlineStart {};
    struct Held {
        int id {};
        Clock::time_point due {}; // the player's completion time
    };
    std::deque<Held> queue;
    Clock::time_point playerClear = origin;
    Clock::time_point lastPlayed = origin;
    uml::audio::MuteClock muteClock;
    bool muted {};
    Clock::time_point readyAt {};
    std::vector<std::pair<int, Clock::time_point>> done;
    std::vector<std::uint8_t> silentPcm = std::vector<std::uint8_t>(frames * 4, 0);
    std::vector<std::uint8_t> soundPcm = std::vector<std::uint8_t>(frames * 4, 0);
    int next {};
    int restarted {};
    int handedBack {};
    nanoseconds duration() const
    {
        return nanoseconds(static_cast<std::int64_t>(frames) * 1'000'000'000 /
            sampleRate);
    }

    Guest()
    {
        soundPcm[17] = 1;
        rest.configure(sampleRate, frames, ring);
    }

    void pause() override {}
    void resume(const uml::audio::MuteClock& clock) override
    {
        ++restarted;
        if (inlineStart) {
            now += startTime + firstCycle;
            handBack();
            muted = false;
            return;
        }
        // The thread that starts the engine reports after the engine's start
        // and the first cycle; the periods are the mute clock's until then.
        muted = true;
        muteClock = clock;
        readyAt = now + startTime + firstCycle;
    }
    [[nodiscard]] std::size_t held() const override { return queue.size(); }
    void complete() override
    {
        done.emplace_back(queue.front().id, now);
        queue.pop_front();
    }
    [[nodiscard]] Clock::time_point lastConsumed() const override
    {
        return lastPlayed;
    }

    // The thread reported: the periods go to the player, which runs.
    void handBack()
    {
        muted = false;
        ++handedBack;
        playerClear = now;
        for (auto& period : queue) {
            playerClear += duration();
            period.due = playerClear;
        }
    }

    void give(bool armed, bool silent)
    {
        queue.push_back({next, now});
        const int id = next++;
        if (muted) {
            // The sink is muted: the clock completes it, and the rest sees
            // no period.
            rest.disarmed();
            if (queue.size() == 1)
                muteClock.restart(now);
            return;
        }
        const auto verdict = rest.arrived(
            armed, silent ? silentPcm : soundPcm, queue.size() == 1, now, *this);
        if (verdict == Verdict::play) {
            playerClear = std::max(playerClear, now) + duration();
            for (auto& period : queue) {
                if (period.id == id)
                    period.due = playerClear;
            }
        }
    }

    /* Runs the guest: `lead` audible periods, then `silent` periods of
     * silence with the signal, then sound again, `total` periods in all. The
     * guest gives one whenever its buffer has room. */
    void run(int lead, int silentPeriods, int total)
    {
        const auto silentAt = [&](int index) {
            return index >= lead && index < lead + silentPeriods;
        };
        for (int index = 0; index < static_cast<int>(ring); ++index)
            give(true, silentAt(index));
        while (next < total && !queue.empty()) {
            // The next event: a completion, or the thread's report.
            Clock::time_point at;
            if (rest.resting()) {
                at = rest.deadline();
            } else if (muted) {
                at = std::min(muteClock.deadline(), readyAt);
            } else {
                at = queue.front().due;
            }
            now = std::max(now, at);
            if (rest.resting()) {
                rest.service(now, *this);
            } else if (muted) {
                while (!queue.empty() && muteClock.take(now))
                    complete();
                if (now >= readyAt)
                    handBack();
            } else {
                done.emplace_back(queue.front().id, queue.front().due);
                lastPlayed = queue.front().due;
                queue.pop_front();
            }
            while (queue.size() < ring && next < total)
                give(true, silentAt(next));
        }
    }

    [[nodiscard]] nanoseconds longestGap() const
    {
        nanoseconds longest {};
        for (std::size_t index = 1; index < done.size(); ++index)
            longest = std::max(longest, done[index].second - done[index - 1].second);
        return longest;
    }
};

/* The restart takes the engine's start and the hardware's first cycle (about
 * 75 and 210 ms on an iPad mini 6) and the guest's ring is 21.3 ms: the guest's
 * periods still complete in order, one by one on the schedule the rest
 * kept, and no wait for a period reaches the 100 ms after which Linux fails
 * the write. */
void aRestartThatTakesLongNeverStarvesTheGuest()
{
    constexpr int lead = 10;
    constexpr int silent = 400; // about 2 s of silence
    constexpr int total = 1200;
    Guest reference;
    reference.run(lead, silent, total);
    require(reference.restarted == 1 && reference.done.size() >= 1000,
        "the reference run rests once and restarts");
    for (const auto start : {milliseconds(0), milliseconds(20), milliseconds(40),
             milliseconds(75)}) {
        for (const auto cycle : {milliseconds(0), milliseconds(20),
                 milliseconds(60), milliseconds(210)}) {
            Guest guest;
            guest.startTime = start;
            guest.firstCycle = cycle;
            guest.run(lead, silent, total);
            require(guest.restarted == 1 && guest.handedBack == 1,
                "one restart and one hand-back");
            require(guest.done.size() == reference.done.size(),
                "the same periods completed");
            for (std::size_t index = 1; index < guest.done.size(); ++index) {
                require(guest.done[index].first > guest.done[index - 1].first,
                    "periods complete in the order the guest gave them");
                require(guest.done[index].second >= guest.done[index - 1].second,
                    "and their times do not go back");
            }
            const auto gap = guest.longestGap();
            std::printf("restart %lld + %lld ms: longest wait for a period "
                        "%.1f ms\n",
                static_cast<long long>(start.count()),
                static_cast<long long>(cycle.count()),
                duration<double, std::milli>(gap).count());
            require(gap < Guest::writeTimeout,
                "no period waits as long as the guest's write timeout");
            require(gap <= 2 * guest.duration() + milliseconds(1),
                "nor more than the hand-back's own step");
            nanoseconds worst {};
            for (std::size_t index = 0; index < guest.done.size(); ++index) {
                worst = std::max(worst,
                    guest.done[index].second - reference.done[index].second);
            }
            require(worst <= 2 * guest.duration() + milliseconds(1),
                "no period is later than the reference by more than the step");
        }
    }
}

/* The control for the row above: the same restart that blocks the device
 * thread for the start and the first cycle starves a guest whose ring is 21.3
 * ms, as the first version of the restart did. */
void aRestartThatBlocksTheDeviceThreadStarvesTheGuest()
{
    Guest guest;
    guest.inlineStart = true;
    guest.startTime = milliseconds(75);
    guest.firstCycle = milliseconds(210);
    guest.run(10, 400, 1200);
    require(guest.restarted == 1, "one restart");
    std::printf("blocked restart 75 + 210 ms: longest wait for a period %.1f ms\n",
        duration<double, std::milli>(guest.longestGap()).count());
    require(guest.longestGap() >= Guest::writeTimeout,
        "an inline start is longer than the guest's write timeout");
}

/* The rest clock starts from the output's own deadline: four 20 ms periods,
 * the output consumes one every 20 ms and the guest refills 19 ms after each
 * consumption. At 179 ms the rest begins with three periods still held, and
 * the next completion stays due at 180 ms, not 199. */
void theRestClockKeepsTheOutputsSchedule()
{
    Sink sink;
    sink.rest.configure(sampleRate, 960, 4);
    const auto base = std::vector<std::uint8_t>(960 * 4, 0);
    const Clock::time_point start {seconds(2000)};
    for (int index = 0; index < 4; ++index)
        sink.queue.push_back(sink.next++);
    for (int index = 1; index <= 8; ++index) {
        sink.queue.pop_front();
        sink.consumed = start + index * milliseconds(20);
        sink.now = start + index * milliseconds(20) + milliseconds(19);
        sink.queue.push_back(sink.next++);
        require(sink.rest.arrived(
                    true, base, sink.queue.size() == 1, sink.now, sink) ==
                (index < 8 ? Verdict::play : Verdict::held),
            "the eighth silent period begins the rest");
    }
    require(sink.rest.resting() && sink.queue.size() == 4, "at rest, four held");
    require(sink.rest.deadline() == start + milliseconds(180),
        "the next completion is due when the output would have consumed it");
    sink.rest.service(start + milliseconds(179), sink);
    require(sink.completed.empty(), "none a hair early");
    sink.rest.service(start + milliseconds(181), sink);
    require(sink.completed.size() == 1, "one at 180 ms");
    sink.rest.service(start + milliseconds(201), sink);
    require(sink.completed.size() == 2, "and one at 200 ms");
}

/* A period that begins the rest at an idle sink, or after the output stalled,
 * is due one period duration from now, as the mute clock's is: no credit. */
void anIdleOrStalledSinkBuildsNoCredit()
{
    Sink sink;
    for (int index = 0; index < 7; ++index)
        (void)sink.give(true, silence);
    sink.queue.clear();
    sink.now += seconds(1);
    require(sink.give(true, silence) == Verdict::held, "the rest begins");
    require(sink.rest.deadline() == sink.now + nanoseconds(21'333'333),
        "an idle sink's period is due a period duration from now");
    // The output's last consumption was long ago: the schedule is not older
    // than one period.
    Sink stalled;
    for (int index = 0; index < 7; ++index)
        (void)stalled.give(true, silence);
    stalled.consumed = origin - seconds(30);
    stalled.now += seconds(1);
    require(stalled.give(true, silence) == Verdict::held, "the rest begins");
    require(stalled.rest.deadline() == stalled.now,
        "a stale consumption is no schedule: the oldest is due now");
}

/* The clock the rest hands to the sink is the rest's own, taken periods and
 * all, and a period that ends the rest at an idle sink is due a period from
 * its arrival like any other. */
void theClockPassesToTheSinkWhereItStands()
{
    Sink sink;
    for (int index = 0; index < 8; ++index)
        (void)sink.give(true, silence);
    sink.now += milliseconds(50);
    const auto deadlineBefore = sink.rest.deadline();
    sink.rest.look(false, sink.now, sink);
    require(sink.resumed == 1, "the rest ended");
    // Two periods fell due and completed (at 21.3 and 42.7 ms): the next is
    // the third.
    require(sink.completed.size() == 2, "two completed");
    require(sink.handed.deadline() > deadlineBefore &&
            sink.handed.deadline() == origin + nanoseconds(3 * 21'333'333 + 1),
        "the sink's clock is the rest's, on its schedule");
    // At an idle sink the period that ends the rest starts a stretch of its own.
    Sink idle;
    for (int index = 0; index < 8; ++index)
        (void)idle.give(true, silence);
    idle.queue.clear();
    idle.now += seconds(2);
    require(idle.give(true, sound) == Verdict::resumed, "a sound ends it");
    require(idle.handed.deadline() == idle.now + nanoseconds(21'333'333),
        "due a period duration after it arrived, not at once");
    require(idle.completed.empty() && idle.queue.size() == 1,
        "and held, not completed");
}

/* A paused session that clicks every 200 ms rests once, not at every click:
 * after a rest ended the silence counts for a second. */
void aClickEveryTwoHundredMillisecondsRestsOnce()
{
    Guest guest;
    const auto periodsPerClick = 38; // 202.7 ms
    int pauses = 0;
    // Count rests by the verdicts: the first silent period held after a play.
    bool resting = false;
    for (int index = 0; index < 10 * 188; ++index) {
        const bool click = index % periodsPerClick == 0 && index > 0;
        const auto verdict = guest.rest.arrived(true,
            click ? guest.soundPcm : guest.silentPcm, true, guest.now, guest);
        if (verdict == Verdict::held && !resting)
            ++pauses;
        resting = guest.rest.resting();
        guest.now += guest.duration();
        guest.queue.clear();
        if (verdict == Verdict::resumed)
            resting = false;
    }
    std::printf("a click every 200 ms for 10 s: %d rests\n", pauses);
    require(pauses == 1, "one rest, and no more for the clicks");
    // A second of silence rests again: 188 periods of 256 frames reach
    // 48000 frames, 187 do not.
    Guest quiet;
    quiet.rest.configure(sampleRate, Guest::frames, Guest::ring);
    for (int index = 0; index < 40; ++index)
        (void)quiet.rest.arrived(true, quiet.silentPcm, true, quiet.now, quiet);
    require(quiet.rest.resting(), "the first rest comes after the bound");
    (void)quiet.rest.arrived(true, quiet.soundPcm, true, quiet.now, quiet);
    require(!quiet.rest.resting(), "a sound ends it");
    for (int index = 0; index < 187; ++index)
        require(quiet.rest.arrived(true, quiet.silentPcm, true, quiet.now,
                    quiet) == Verdict::play,
            "a second of silence is not over yet");
    require(quiet.rest.arrived(true, quiet.silentPcm, true, quiet.now, quiet) ==
            Verdict::held,
        "a second of silence rests again");
}

/* The output's own latency is waited for besides the bound: a wireless route
 * plays the last audible period that long after the player consumed it. */
void theOutputsLatencyIsAddedToTheBound()
{
    Guest guest;
    guest.rest.latency(4800); // 100 ms
    // 7200 + 4800 frames: 46.9 periods of 256.
    for (int index = 0; index < 46; ++index)
        require(guest.rest.arrived(true, guest.silentPcm, true, guest.now,
                    guest) == Verdict::play,
            "the bound and the latency are not over yet");
    require(guest.rest.arrived(true, guest.silentPcm, true, guest.now, guest) ==
            Verdict::held,
        "the 47th period begins the rest");
}

/* The sink holds sound the guest was told is played (the media cushion): the
 * rest waits for the silence to outlast all of it, so that no audible period
 * is still queued when the engine pauses. */
void theBoundCoversTheSoundTheSinkHolds()
{
    Sink sink;
    const std::size_t cushion = 70;
    for (std::size_t index = 0; index < cushion; ++index)
        require(sink.rest.arrived(true, silence, true, sink.now, sink,
                    cushion) == Verdict::play,
            "the silence has not outlasted the sound the sink holds");
    require(sink.rest.arrived(true, silence, true, sink.now, sink, cushion) ==
            Verdict::held,
        "once it has, the rest begins");
    // Without the sound held, the bound is the usual one.
    Sink plain;
    for (int index = 0; index < 7; ++index)
        require(plain.rest.arrived(true, silence, true, plain.now, plain, 0) ==
                Verdict::play);
    require(plain.rest.arrived(true, silence, true, plain.now, plain, 0) ==
            Verdict::held, "as before");
}

/* The restart is reported once, with the time to the engine running and to
 * the first period the output consumed; a stop of the stream during the
 * restart retires it, so that the recovery that follows an interruption is
 * not timed as the restart; a restart that gave no output says so once. */
void aRestartIsReportedOnceAndEndsWithTheStream()
{
    using uml::audio::RestartWatch;
    const auto at = [](int milliseconds) {
        return origin + std::chrono::milliseconds(milliseconds);
    };
    RestartWatch watch;
    require(!watch.active() && !watch.consumed(at(10)) && !watch.failed(at(10)),
        "nothing to report before a restart");
    watch.begin(at(100));
    require(watch.active() && !watch.running(), "under way, not running");
    require(!watch.consumed(at(150)), "a period before the start is not it");
    watch.started(at(190));
    const auto report = watch.consumed(at(350));
    require(report && report->running == milliseconds(90) &&
            report->consumed == milliseconds(250),
        "the engine ran after 90 ms and the first period was consumed after 250");
    require(!watch.active() && !watch.consumed(at(400)), "said once");

    // A stop during the restart retires it: the interruption's recovery that
    // follows starts the engine and the player consumes, and nothing is said.
    watch.begin(at(1000));
    watch.retire();
    watch.started(at(1500));
    require(!watch.active() && !watch.running(),
        "a recovery that follows a stop is not the restart");
    require(!watch.consumed(at(1700)) && !watch.failed(at(1700)),
        "and it reports nothing, neither a time nor a failure");

    // A restart that gave no output says so once.
    watch.begin(at(2000));
    const auto took = watch.failed(at(2300));
    require(took && *took == milliseconds(300), "the failure took 300 ms");
    require(!watch.failed(at(2400)) && !watch.consumed(at(2400)), "once");
}

/* A rest in force that ends without its own restart says so once, with the
 * path that ended it as the cause (the sink prints it); a rest that was not in
 * force, or that ended with its restart, says nothing. */
void aRestInForceThatEndsWithoutItsRestartIsToldOnce()
{
    using uml::audio::RestEnd;
    using uml::audio::restEndCause;
    Sink sink;
    require(!sink.rest.forget(), "no rest was in force before one began");
    for (int index = 0; index < 8; ++index)
        (void)sink.give(true, silence);
    require(sink.rest.resting(), "at rest");
    require(sink.rest.forget(), "a rest in force is told");
    require(!sink.rest.resting() && sink.resumed == 0,
        "and ends without the engine");
    require(!sink.rest.forget(), "once: the next path finds none in force");

    // A rest that ended with its restart is not one in force.
    Sink restarted;
    for (int index = 0; index < 8; ++index)
        (void)restarted.give(true, silence);
    require(restarted.give(true, sound) == Verdict::resumed, "restarted");
    require(!restarted.rest.forget(),
        "a rest that ended with its restart says nothing");

    // The cause is the calling path, one for each.
    const std::pair<RestEnd, std::string_view> causes[] = {
        {RestEnd::interruption, "interruption"},
        {RestEnd::route, "route"},
        {RestEnd::session, "session"},
        {RestEnd::guestStop, "guest stop"},
        {RestEnd::guestStart, "guest start"},
        {RestEnd::release, "release"},
        {RestEnd::configure, "configure"},
        {RestEnd::silence, "silence"},
        {RestEnd::reset, "reset"},
    };
    for (const auto& [cause, name] : causes)
        require(name == restEndCause(cause), "the cause names its path");
    for (std::size_t first = 0; first < std::size(causes); ++first)
        for (std::size_t second = first + 1; second < std::size(causes);
             ++second)
            require(causes[first].second != causes[second].second,
                "no two paths share a cause");
}

/* The flap suppression is for the interruption lines: a mute within the
 * interval of a recovery says nothing, and the restart from a rest is not a
 * recovery, so it does not hide the lines of an interruption that follows. */
void aRestartFromTheRestDoesNotArmTheFlapSuppression()
{
    using uml::audio::FlapGuard;
    const auto at = [](int milliseconds) {
        return origin + std::chrono::milliseconds(milliseconds);
    };
    FlapGuard guard {seconds(10)};
    require(!guard.flapping(at(0)), "no recovery, no flap");

    // A restart from the rest, then an interruption's mute 3 s later: its
    // lines are said.
    guard.resumed(at(1000), true);
    require(!guard.flapping(at(1000)) && !guard.flapping(at(4000)),
        "a restart from the rest arms nothing");

    // An interruption's recovery arms it for the interval, and not longer.
    guard.resumed(at(20000), false);
    require(guard.flapping(at(20000)) && guard.flapping(at(25000)) &&
            guard.flapping(at(30000)),
        "a recovery silences the mute that follows within the interval");
    require(!guard.flapping(at(30001)), "and not after it");

    // A restart from the rest inside the window does not extend it.
    guard.resumed(at(28000), true);
    require(!guard.flapping(at(30001)), "the rest's restart does not extend it");
}

} // namespace

int main()
{
    onlyTheMediaModeWithTheSignalIsArmed();
    theHubKeepsTheLevelAndWakesOnAChange();
    withoutTheSignalNothingChanges();
    restsAfterTheBoundOfSilence();
    aLongBufferIsWaitedForWhole();
    aSoundOrADisarmedPeriodStartsTheCountAgain();
    restartsAtTheFirstSound();
    aPeriodWithoutTheSignalEndsTheRest();
    aLookEndsTheRestWhenTheSignalGoes();
    theRestClockCompletesOnTheSchedule();
    forgetEndsTheRestWithoutTheEngine();
    aRestartThatTakesLongNeverStarvesTheGuest();
    aRestartThatBlocksTheDeviceThreadStarvesTheGuest();
    theRestClockKeepsTheOutputsSchedule();
    anIdleOrStalledSinkBuildsNoCredit();
    theClockPassesToTheSinkWhereItStands();
    aClickEveryTwoHundredMillisecondsRestsOnce();
    theOutputsLatencyIsAddedToTheBound();
    theBoundCoversTheSoundTheSinkHolds();
    aRestartIsReportedOnceAndEndsWithTheStream();
    aRestInForceThatEndsWithoutItsRestartIsToldOnce();
    aRestartFromTheRestDoesNotArmTheFlapSuppression();
    return 0;
}
