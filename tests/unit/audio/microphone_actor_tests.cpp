// SPDX-License-Identifier: GPL-2.0-or-later

// The microphone's actor over a fake system: a queue the test runs by hand, a session that counts its claims, and
// engines that hold the audio they capture until the test lets their relay deliver it. Nothing here opens an engine,
// a session or a microphone. Each test makes the events that the queue sees arrive in an order that real timing
// produces (every task waits behind the one before it, and a notification arrives whenever the system sends it), and
// then runs the queue.

#include "capture_delivery_gate.hpp"
#include "capture_ring.hpp"
#include "microphone_actor.hpp"
#include "require.hpp"
#include "wait_until.hpp"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace {

using uml::audio::CaptureDeliveryGate;
using uml::audio::CaptureRing;
using uml::audio::MicrophoneActor;
using uml::audio::MicrophoneSystem;
using uml::audio::session::Acquired;
using uml::audio::session::Guard;
using uml::testing::require;
using uml::testing::waitUntil;

/* What an engine did, kept by the test after the actor has dropped the engine. */
struct EngineRecord final {
    std::uint8_t channels{};
    bool started{};
    bool closed{};
    int observed{};
    std::function<void()> changed;
    std::shared_ptr<CaptureDeliveryGate> gate;
    // Audio the engine's relay holds: blocks the system delivered and the relay has not converted yet.
    std::vector<int> held;
};

struct World final {
    std::deque<std::function<void()>> queue;
    std::int64_t now{};
    bool otherAudio{};

    // The session: claims taken and given back, and whether the capture client needs it now.
    int acquires{};
    int releases{};
    bool needed{};
    Acquired answer{Acquired::activated};
    // Runs inside the session's call, before and after the guard is asked.
    std::function<void()> beforeGuard;
    std::function<void()> afterGuard;

    // Engines.
    std::vector<std::shared_ptr<EngineRecord>> engines;
    int builds{};
    int starts{};
    bool buildRefuses{};
    bool buildThrows{};
    bool startFails{};
    // What was closed and given back, in order: an engine is closed before the session it used is.
    std::vector<std::string> events;
    int otherAudioAsked{};
    // Runs inside the question whether another app plays, as the system takes its time to answer it.
    std::function<void()> inOtherAudio;
    std::function<void()> inBuild;
    std::function<void(EngineRecord&)> inStart;

    // What reached the ring, as the ids of the blocks.
    std::vector<int> delivered;
};

class FakeEngine final : public MicrophoneSystem::Engine {
public:
    explicit FakeEngine(World& world, std::shared_ptr<EngineRecord> record)
        : world_(world), record_(std::move(record)) {}

    ~FakeEngine() override {
        close();
    }

    void observeChanges(std::function<void()> changed) override {
        record_->changed = std::move(changed);
        ++record_->observed;
    }

    bool start() override {
        record_->started = true;
        ++world_.starts;
        if (world_.inStart)
            world_.inStart(*record_);
        return !world_.startFails;
    }

    void close() noexcept override {
        if (!record_->closed)
            world_.events.emplace_back("engine closed");
        record_->closed = true;
    }

private:
    World& world_;
    std::shared_ptr<EngineRecord> record_;
};

class FakeSystem final : public MicrophoneSystem {
public:
    explicit FakeSystem(World& world) : world_(world) {}

    void post(std::function<void()> task) override {
        world_.queue.push_back(std::move(task));
    }

    // The queue runs what is in front of the task first.
    void runAndWait(std::function<void()> task) override {
        while (!world_.queue.empty()) {
            auto next = std::move(world_.queue.front());
            world_.queue.pop_front();
            next();
        }
        task();
    }

    Acquired acquire(Guard guard) noexcept override {
        if (world_.beforeGuard)
            world_.beforeGuard();
        if (!guard())
            return Acquired::superseded;
        if (world_.afterGuard)
            world_.afterGuard();
        if (world_.answer != Acquired::activated)
            return world_.answer;
        ++world_.acquires;
        world_.needed = true;
        return Acquired::activated;
    }

    void release() noexcept override {
        ++world_.releases;
        world_.needed = false;
        world_.events.emplace_back("session released");
    }

    bool otherAudioPlaying() noexcept override {
        ++world_.otherAudioAsked;
        if (world_.inOtherAudio)
            world_.inOtherAudio();
        return world_.otherAudio;
    }

    std::int64_t steadyNanoseconds() noexcept override {
        return world_.now;
    }

    std::unique_ptr<MicrophoneSystem::Engine> build(std::uint8_t channels, CaptureRing&,
        const std::shared_ptr<CaptureDeliveryGate>& gate) override {
        ++world_.builds;
        if (world_.inBuild)
            world_.inBuild();
        if (world_.buildThrows)
            throw std::system_error(
                std::make_error_code(std::errc::resource_unavailable_try_again));
        if (world_.buildRefuses)
            return nullptr;
        auto record = std::make_shared<EngineRecord>();
        record->channels = channels;
        record->gate = gate;
        world_.engines.push_back(record);
        return std::make_unique<FakeEngine>(world_, record);
    }

private:
    World& world_;
};

struct Rig final {
    Rig() : actor(MicrophoneActor::make(std::make_unique<FakeSystem>(world))), ring(4096) {}

    /* The queue runs everything that was posted, and what that posts. */
    void drain() {
        while (!world.queue.empty()) {
            auto next = std::move(world.queue.front());
            world.queue.pop_front();
            next();
        }
    }

    void start(std::uint8_t channels = 1) {
        require(actor->start(channels, ring));
    }

    /* The system delivers a block to the engine, and its relay holds it. */
    void capture(const std::shared_ptr<EngineRecord>& engine, int id) {
        if (!engine->closed)
            engine->held.push_back(id);
    }

    /* The relay's thread runs: whatever it holds is converted, and written only if the gate is open. A closed
     * engine's relay has been joined, and delivers nothing. */
    void pump(const std::shared_ptr<EngineRecord>& engine) {
        if (engine->closed)
            return;
        for (const int id : engine->held)
            (void)engine->gate->deliver([&] { world.delivered.push_back(id); });
        engine->held.clear();
    }

    [[nodiscard]] bool delivered(int id) const {
        for (const int seen : world.delivered)
            if (seen == id)
                return true;
        return false;
    }

    [[nodiscard]] std::shared_ptr<EngineRecord> last() const {
        return world.engines.empty() ? nullptr : world.engines.back();
    }

    World world;
    std::shared_ptr<MicrophoneActor> actor;
    CaptureRing ring;
};

/* A start opens the microphone on the queue, not on the caller's thread, and a stop closes it. */
void startOpensOnTheQueueAndStopClosesIt() {
    Rig rig;
    rig.start(2);
    require(rig.world.builds == 0, "start must not open the microphone itself");
    require(!rig.actor->engineUp());
    rig.drain();
    require(rig.world.builds == 1 && rig.world.starts == 1);
    require(rig.actor->engineUp());
    require(rig.world.needed && rig.world.acquires == 1);
    const auto engine = rig.last();
    require(engine->channels == 2 && engine->started && !engine->closed);
    require(engine->observed == 1);

    rig.capture(engine, 1);
    rig.pump(engine);
    require(rig.delivered(1), "an open microphone reaches the ring");

    rig.actor->stop();
    rig.drain();
    require(engine->closed && !rig.actor->engineUp());
    require(!rig.world.needed && rig.world.releases == 1);
}

/* After stop() returns nothing reaches the ring, though the queue has not run. */
void nothingIsDeliveredOnceStopHasReturned() {
    Rig rig;
    rig.start();
    rig.drain();
    const auto engine = rig.last();
    rig.capture(engine, 1);
    rig.actor->stop();
    rig.pump(engine);
    require(!rig.delivered(1), "audio reached the ring after the stop");
    rig.drain();
}

/* R1. The microphone is switched off and on again while the queue is busy: both tasks find it wanted, and the
 * engine that was open is the one that was off in between. What it captured then is not the recording's. */
void audioCapturedWhileTheMicrophoneWasOffIsNeverDelivered() {
    Rig rig;
    rig.start();
    rig.drain();
    const auto before = rig.last();

    // A block the system delivers a moment before the stop, which the relay holds below its wake threshold.
    rig.capture(before, 7);
    rig.actor->stop();
    rig.capture(before, 8);
    rig.start();
    rig.drain();

    require(rig.world.builds == 2,
        "the engine that was open while the microphone was off is built again");
    require(before->closed);
    const auto after = rig.last();
    require(after != before && after->started && !after->closed);
    // The session was taken throughout: the category did not change under the output.
    require(rig.world.releases == 0 && rig.world.needed);

    rig.capture(after, 9);
    rig.pump(before);
    rig.pump(after);
    require(!rig.delivered(7) && !rig.delivered(8),
        "audio from the time the microphone was off was delivered");
    require(rig.delivered(9));
}

/* A start for other channels than the open microphone has opens it again. */
void aStartForOtherChannelsBuildsAgain() {
    Rig rig;
    rig.start(1);
    rig.drain();
    rig.actor->stop();
    rig.start(2);
    rig.drain();
    require(rig.world.builds == 2);
    require(rig.last()->channels == 2);
    require(rig.world.engines.front()->closed);
}

/* A start for other channels with no stop between builds again too: the start is a new version of its own. */
void aStartForOtherChannelsWithNoStopBetweenBuildsAgain() {
    Rig rig;
    rig.start(1);
    rig.drain();
    rig.start(2);
    rig.drain();
    require(rig.world.builds == 2 && rig.last()->channels == 2);
    require(rig.world.engines.front()->closed && rig.world.releases == 0);
}

/* A recording that begins after an interruption opens the microphone: the start is the guest's own. */
void aNewRecordingAfterAnInterruptionOpens() {
    Rig rig;
    rig.start();
    rig.drain();
    rig.actor->interrupt();
    rig.drain();
    rig.actor->stop();
    rig.start();
    rig.drain();
    require(rig.world.builds == 2 && rig.actor->engineUp());
}

/* One start for the engine that is open reuses it: the open engine of a camera in video mode. */
void queuedTasksForOneVersionDoNothingTwice() {
    Rig rig;
    rig.start();
    rig.actor->revive();
    rig.drain();
    rig.drain();
    require(rig.world.builds == 1 && rig.world.acquires == 1);
}

/* R4. The advice to resume that ended the first interruption is queued behind the work of closing for it, and a
 * second interruption begins before it runs: the advice is void, and the microphone stays closed. */
void anAdviceOvertakenByAnInterruptionIsVoid() {
    Rig rig;
    rig.start();
    rig.drain();
    const auto first = rig.last();

    rig.actor->interrupt();
    rig.drain();
    require(first->closed && !rig.world.needed && !rig.actor->engineUp());

    rig.actor->resume(true);
    rig.actor->interrupt();
    rig.drain();
    require(rig.world.builds == 1,
        "the first interruption's advice opened the microphone during the second");
    require(!rig.actor->engineUp() && !rig.world.needed);

    // The second interruption's own end opens it.
    rig.actor->resume(true);
    rig.drain();
    require(rig.world.builds == 2 && rig.actor->engineUp());
}

/* An advice with no interruption since it was given opens the microphone; with no advice, another app that plays
 * keeps the session. */
void aTimelyAdviceOpensAndNoAdviceYieldsToAnotherApp() {
    Rig rig;
    rig.start();
    rig.drain();
    rig.actor->interrupt();
    rig.drain();

    rig.world.otherAudio = true;
    rig.actor->resume(false);
    rig.drain();
    require(rig.world.builds == 1 && !rig.actor->engineUp(),
        "the microphone took the session from another app");

    rig.world.otherAudio = false;
    rig.actor->resume(false);
    rig.drain();
    require(rig.world.builds == 2 && rig.actor->engineUp());
}

/* R1 (second look). The end of the first interruption is being answered, the system is asked whether another app
 * plays, and a second interruption begins while it thinks. The answer, no, comes back after it and ends only the
 * interruption it was given for: the microphone stays closed, though both the version and the flag the second
 * interruption set are what the first one's task finds when it goes on. */
void anEndBeingAnsweredDoesNotEndASecondInterruption() {
    Rig rig;
    rig.start();
    rig.drain();
    rig.actor->interrupt();
    rig.drain();
    require(!rig.actor->engineUp() && rig.world.builds == 1);
    const int acquires = rig.world.acquires;

    rig.world.inOtherAudio = [&] { rig.actor->interrupt(); };
    rig.actor->resume(false);
    rig.drain();
    rig.world.inOtherAudio = nullptr;
    require(rig.world.otherAudioAsked == 1);
    require(rig.world.builds == 1 && rig.world.acquires == acquires && !rig.world.needed,
        "the first interruption's end opened the microphone during the second");
    require(!rig.actor->engineUp());

    // Nothing asks again before the second interruption ends.
    rig.world.now += 5'000'000'000;
    rig.actor->revive();
    rig.drain();
    require(rig.world.builds == 1, "revive opened the microphone during an interruption");

    rig.actor->resume(true);
    rig.drain();
    require(
        rig.world.builds == 2 && rig.actor->engineUp(), "the second interruption's end opens it");
}

/* A start with no stop before it ends the interruptions that began before it, though no advice came for them. */
void aStartEndsEveryInterruptionBeforeIt() {
    Rig rig;
    rig.start();
    rig.drain();
    rig.actor->interrupt();
    rig.actor->interrupt();
    rig.drain();
    require(!rig.actor->engineUp());
    rig.start();
    rig.drain();
    require(rig.actor->engineUp() && rig.world.builds == 2,
        "a new recording stayed closed behind interruptions that began before it");
}

/* An advice given before a start is answered after it: what the start ended stays ended, though the advice only
 * knew of the interruptions before its own. */
void anAdviceAnsweredAfterAStartDoesNotBringBackWhatTheStartEnded() {
    Rig rig;
    rig.start();
    rig.drain();
    rig.actor->interrupt();
    rig.drain();
    require(!rig.actor->engineUp());

    rig.actor->resume(true);
    rig.actor->interrupt();
    rig.start();
    rig.drain();
    require(rig.actor->engineUp() && rig.world.builds == 2,
        "an advice that came after a start brought an interruption back");
}

/* An interruption that nothing ends keeps the microphone closed against an ordinary revive, but not against a
 * recording that starts on the microphone: the guest's next clip is its own. */
void aRecordingStartedOnAnInterruptedMicrophoneOpensIt() {
    Rig rig;
    rig.start();
    rig.drain();
    rig.actor->interrupt();
    rig.drain();
    require(!rig.actor->engineUp() && rig.world.builds == 1);

    rig.world.now += 5'000'000'000;
    rig.actor->revive();
    rig.drain();
    require(rig.world.builds == 1, "revive opened the microphone during an interruption");

    rig.actor->recordingStarted();
    rig.drain();
    require(rig.world.builds == 2 && rig.actor->engineUp(),
        "a recording that started stayed closed behind an interruption that nothing ended");

    // An interruption that begins after the recording holds the microphone again, as any does.
    rig.actor->interrupt();
    rig.drain();
    require(!rig.actor->engineUp());
    rig.world.now += 5'000'000'000;
    rig.actor->revive();
    rig.drain();
    require(rig.world.builds == 2 && !rig.actor->engineUp(),
        "revive opened the microphone during the second");
    rig.actor->resume(true);
    rig.drain();
    require(rig.world.builds == 3 && rig.actor->engineUp(), "and its end opens it");
}

/* The recording starts while the close for the interruption is still queued: the engine of the interrupted time is not
 * the recording's. */
void aRecordingStartedBeforeTheCloseRunsBuildsAgain() {
    Rig rig;
    rig.start();
    rig.drain();
    const auto interrupted = rig.last();
    rig.actor->interrupt();
    rig.actor->recordingStarted();
    rig.drain();
    require(interrupted->closed && rig.world.builds == 2 && rig.actor->engineUp(),
        "the engine that was open across the interruption was kept for the recording");
    require(rig.last() != interrupted);
}

/* With no interruption standing, a recording that starts on an open microphone changes nothing, and with nothing wanted
 * it asks nothing of the system. */
void aRecordingStartedOnAnOpenOrUnwantedMicrophoneDoesNothing() {
    Rig rig;
    rig.actor->recordingStarted();
    rig.drain();
    require(rig.world.builds == 0 && rig.world.acquires == 0,
        "nothing is wanted, so nothing is opened");

    rig.start();
    rig.drain();
    rig.actor->recordingStarted();
    require(rig.world.queue.empty(), "an open microphone has nothing to settle");
    rig.drain();
    require(rig.world.builds == 1 && rig.world.acquires == 1);

    rig.actor->stop();
    rig.drain();
    rig.actor->recordingStarted();
    rig.drain();
    require(
        rig.world.builds == 1 && !rig.actor->engineUp(), "a microphone that was stopped stays so");
}

/* The system posts the end of an interruption while the begin still waits for the relay's conversion, so the end's
 * task reaches the queue before the close the begin posts. The end is for the interruption it was given for, and the
 * close that follows does not leave the microphone closed behind it. */
void anEndPostedBeforeTheCloseOfItsBeginIsNotLost() {
    using namespace std::chrono_literals;
    Rig rig;
    rig.start();
    rig.drain();
    const auto engine = rig.last();
    const std::uint64_t built = engine->gate->version();

    // A conversion under way holds the gate, and the begin waits for it.
    std::atomic<bool> converting{false};
    std::atomic<bool> finished{false};
    std::thread relay([&] {
        (void)engine->gate->deliver([&] {
            converting.store(true);
            (void)waitUntil(
                [&] { return finished.load(); }, 10s, std::chrono::steady_clock::duration::zero());
        });
    });
    require(waitUntil([&] { return converting.load(); }, 10s), "the conversion never began");
    std::thread begin([&] { rig.actor->interrupt(); });
    // The begin has counted itself and moved the version on, and cannot return before the conversion does.
    const bool counted = waitUntil([&] { return engine->gate->version() != built; }, 10s);
    rig.actor->resume(true);
    finished.store(true);
    relay.join();
    begin.join();
    require(counted, "the interruption never began");

    rig.drain();
    require(rig.world.builds == 2 && rig.actor->engineUp(),
        "the end of an interruption was lost to the close of its own begin");
}

/* An advice with nothing wanted does nothing. */
void anAdviceForAMicrophoneThatIsNotWantedDoesNothing() {
    Rig rig;
    rig.actor->resume(false);
    rig.drain();
    require(rig.world.builds == 0 && rig.world.acquires == 0 && rig.world.otherAudioAsked == 0,
        "nothing is wanted, so nothing is asked of the system");
}

/* An engine that does not start is closed, and before the session it used is given back. */
void anEngineThatDoesNotStartIsClosedBeforeTheSessionIsGivenBack() {
    Rig rig;
    rig.world.startFails = true;
    rig.start();
    rig.drain();
    require(!rig.actor->engineUp() && rig.world.builds == 1 && rig.world.starts == 1);
    require(rig.world.events == (std::vector<std::string>{"engine closed", "session released"}),
        "the engine is closed, then the session given back");
    require(!rig.world.needed);
}

/* R4. An interruption begins while the session is being taken: the open is abandoned at its next step and the
 * session goes back, though the notification is only a flag the queue has not looked at. */
void anInterruptionDuringTheSessionCallAbandonsTheOpen() {
    Rig rig;
    rig.world.afterGuard = [&] { rig.actor->interrupt(); };
    rig.start();
    rig.drain();
    require(rig.world.builds == 0, "an engine was built during an interruption");
    require(rig.world.starts == 0 && !rig.actor->engineUp());
    require(!rig.world.needed && rig.world.releases == 1);
}

/* The same for one that begins while the engine is made. */
void anInterruptionWhileTheEngineIsMadeKeepsItFromStarting() {
    Rig rig;
    rig.world.inBuild = [&] { rig.actor->interrupt(); };
    rig.start();
    rig.drain();
    require(
        rig.world.builds == 1 && rig.world.starts == 0, "an engine started during an interruption");
    require(rig.world.engines.front()->closed && !rig.actor->engineUp());
    require(!rig.world.needed);
}

/* The session's guard is asked about the version, so that a stop made before its call refuses the call. */
void theSessionGuardRefusesAnOpenThatHasBeenOvertaken() {
    Rig rig;
    rig.world.beforeGuard = [&] { rig.actor->stop(); };
    rig.start();
    rig.drain();
    require(
        rig.world.acquires == 0, "the session was taken for a microphone that had been stopped");
    require(rig.world.builds == 0 && !rig.actor->engineUp());
}

/* A start that overtakes an open keeps the session the open took: the next task builds on it. */
void aStartDuringTheOpenKeepsTheSessionForTheNextTask() {
    Rig rig;
    bool once = false;
    rig.world.afterGuard = [&] {
        if (!std::exchange(once, true)) {
            rig.actor->stop();
            rig.start();
        }
    };
    rig.start();
    rig.drain();
    require(rig.world.releases == 0, "the session was given back and taken again");
    require(rig.actor->engineUp() && rig.world.builds == 1);
}

/* R5. The system stops the engine for a change of route or format while it starts: the change is seen, because the
 * observer was installed before the start, and the engine is built again. */
void aChangeReportedAsTheEngineStartsIsNotLost() {
    Rig rig;
    bool once = false;
    rig.world.inStart = [&](EngineRecord& engine) {
        if (!std::exchange(once, true) && engine.changed)
            engine.changed();
    };
    rig.start();
    rig.drain();
    require(rig.world.builds == 2, "a change that came as the engine started was missed");
    require(rig.world.engines.front()->closed);
    require(rig.actor->engineUp() && !rig.last()->closed);
    require(rig.world.releases == 0, "the session stays taken through a change");
}

/* A change of the open engine builds another and keeps the session; one reported for an engine that was replaced
 * since is not taken for the current engine's. */
void aChangeForAnEngineThatWasReplacedIsIgnored() {
    Rig rig;
    rig.start();
    rig.drain();
    const auto first = rig.last();

    first->changed();
    rig.drain();
    require(rig.world.builds == 2 && rig.world.releases == 0);
    const auto second = rig.last();
    require(first->closed && !second->closed);

    // The first engine's notification comes again, late.
    first->changed();
    rig.drain();
    require(rig.world.builds == 2, "a change reported for the replaced engine built another");
    require(!second->closed && rig.actor->engineUp());
}

/* R2. The system cannot make an engine (no thread for the relay): the open fails as any open does, the session goes
 * back, and revive() asks again. */
void anEngineThatCannotBeMadeIsAFailedOpen() {
    Rig rig;
    rig.world.buildThrows = true;
    rig.start();
    rig.drain();
    require(rig.world.builds == 1 && !rig.actor->engineUp());
    require(!rig.world.needed && rig.world.releases == 1,
        "the session was kept for an engine that was not made");

    // The microphone is asked for again once the interval has passed.
    rig.actor->revive();
    require(rig.world.queue.empty(), "revive() asked again at once");
    rig.world.buildThrows = false;
    rig.world.now += std::chrono::nanoseconds(MicrophoneActor::reviveInterval).count() + 1;
    rig.actor->revive();
    rig.drain();
    require(rig.world.builds == 2 && rig.actor->engineUp());
}

/* An engine the system refuses (null) is the same, and revive() asks about once a second, not on every call. */
void reviveAsksAboutOnceASecond() {
    Rig rig;
    rig.world.buildRefuses = true;
    rig.start();
    rig.drain();
    require(rig.world.builds == 1 && !rig.actor->engineUp() && !rig.world.needed);

    const std::int64_t second = std::chrono::nanoseconds(MicrophoneActor::reviveInterval).count();
    rig.world.now += second / 2;
    rig.actor->revive();
    require(rig.world.queue.empty());
    rig.world.now += second;
    rig.actor->revive();
    rig.actor->revive();
    require(rig.world.queue.size() == 1, "revive() queues one task for each interval");
    rig.drain();
    require(rig.world.builds == 2);
}

/* A microphone that is interrupted waits for the system's advice, and is not revived. */
void anInterruptedMicrophoneIsNotRevived() {
    Rig rig;
    rig.start();
    rig.drain();
    rig.actor->interrupt();
    rig.drain();
    rig.world.now += std::chrono::nanoseconds(MicrophoneActor::reviveInterval).count() * 3;
    rig.actor->revive();
    require(rig.world.queue.empty());
}

/* An interruption of a microphone nobody asked for is not one. */
void anInterruptionWithNothingWantedDoesNothing() {
    Rig rig;
    rig.actor->interrupt();
    require(rig.world.queue.empty());
}

/* shutdown() closes everything before it returns, whatever is queued, and nothing is delivered after it. */
void shutdownClosesEverything() {
    Rig rig;
    rig.start();
    rig.drain();
    const auto engine = rig.last();
    rig.capture(engine, 1);
    rig.actor->shutdown();
    require(engine->closed && !rig.world.needed && !rig.actor->engineUp());
    rig.pump(engine);
    require(!rig.delivered(1));
}

/* Tasks that were queued before the shutdown find nothing wanted. */
void shutdownOvertakesWhatWasQueued() {
    Rig rig;
    rig.start();
    rig.drain();
    const auto engine = rig.last();
    rig.actor->stop();
    rig.start();
    rig.actor->shutdown();
    require(engine->closed && !rig.world.needed && !rig.actor->engineUp());
    rig.drain();
    require(rig.world.builds == 1 && !rig.actor->engineUp() && !rig.world.needed);
}

} // namespace

int main() {
    startOpensOnTheQueueAndStopClosesIt();
    nothingIsDeliveredOnceStopHasReturned();
    audioCapturedWhileTheMicrophoneWasOffIsNeverDelivered();
    aStartForOtherChannelsBuildsAgain();
    aStartForOtherChannelsWithNoStopBetweenBuildsAgain();
    aNewRecordingAfterAnInterruptionOpens();
    queuedTasksForOneVersionDoNothingTwice();
    anAdviceOvertakenByAnInterruptionIsVoid();
    aTimelyAdviceOpensAndNoAdviceYieldsToAnotherApp();
    anEndBeingAnsweredDoesNotEndASecondInterruption();
    aStartEndsEveryInterruptionBeforeIt();
    anAdviceAnsweredAfterAStartDoesNotBringBackWhatTheStartEnded();
    aRecordingStartedOnAnInterruptedMicrophoneOpensIt();
    aRecordingStartedBeforeTheCloseRunsBuildsAgain();
    aRecordingStartedOnAnOpenOrUnwantedMicrophoneDoesNothing();
    anEndPostedBeforeTheCloseOfItsBeginIsNotLost();
    anAdviceForAMicrophoneThatIsNotWantedDoesNothing();
    anEngineThatDoesNotStartIsClosedBeforeTheSessionIsGivenBack();
    anInterruptionDuringTheSessionCallAbandonsTheOpen();
    anInterruptionWhileTheEngineIsMadeKeepsItFromStarting();
    theSessionGuardRefusesAnOpenThatHasBeenOvertaken();
    aStartDuringTheOpenKeepsTheSessionForTheNextTask();
    aChangeReportedAsTheEngineStartsIsNotLost();
    aChangeForAnEngineThatWasReplacedIsIgnored();
    anEngineThatCannotBeMadeIsAFailedOpen();
    reviveAsksAboutOnceASecond();
    anInterruptedMicrophoneIsNotRevived();
    anInterruptionWithNothingWantedDoesNothing();
    shutdownClosesEverything();
    shutdownOvertakesWhatWasQueued();
    return EXIT_SUCCESS;
}
