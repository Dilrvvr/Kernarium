// SPDX-License-Identifier: GPL-2.0-or-later

#include "gnss_device_guest.hpp"
#include "in_process_service.hpp"
#include "named_tests.hpp"
#include "nmea_writer.hpp"
#include "protocol.hpp"
#include "require.hpp"
#include "virtio_gnss_device.hpp"
#include "watchdog.hpp"
#include "wire_bytes.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <poll.h>

namespace {

using namespace gnssdevicetest;
using uml::gnss::Fix;

Fix fixAt(std::int64_t utcNs, double latitude = 35.6895)
{
    Fix fix;
    fix.utcNs = utcNs;
    fix.latitude = latitude;
    fix.longitude = 139.6917;
    fix.altitude = 40.0;
    fix.ellipsoidalAltitude = 80.5;
    fix.horizontalAccuracy = 8.0;
    return fix;
}

/* `fix` as the receiver writes it when the epoch at `utcNs` repeats it. */
Fix repeated(Fix fix, std::int64_t utcNs, double accuracy = 8.0)
{
    fix.utcNs = utcNs;
    fix.horizontalAccuracy = accuracy;
    return fix;
}

void describesTheDevice()
{
    Guest guest;
    require(guest.device.features() == 0);
    require(guest.device.queueCount() == 2);
    require(guest.device.configuration().empty());
    require(guest.device.keepsRequestsOnDisabledRing());
    require(guest.device.eventDescriptor() >= 0);
    require(protocol::deviceId == 65534);
}

void sendsNothingWhileTheReceiverIsOff()
{
    Guest guest;
    guest.endpoint->report(fixAt(start));
    guest.settle();
    require(guest.takeAll().empty());
    require(!guest.endpoint->powered() && guest.powerLog.empty());
    // Nor does the timer run.
    require(!readable(guest.device.eventDescriptor(), 100ms));
}

void deliversTheFirstEpochAtPowerOn()
{
    Guest guest;
    guest.endpoint->report(fixAt(start));
    guest.settle();
    guest.power(true);
    require(guest.endpoint->powered());
    require(guest.powerLog == std::vector<bool> {true});
    require(guest.takeAll() == uml::gnss::nmeaEpoch(fixAt(start), start));
    // The poke that has the transport try the receive queue again runs
    // nothing else: the epoch was taken, and no new one is due yet.
    guest.settle();
    require(guest.takeAll().empty());
}

void splitsAnEpochAcrossTheGuestsBuffers()
{
    Guest guest;
    guest.endpoint->report(fixAt(start));
    guest.power(true);
    const auto expected = uml::gnss::nmeaEpoch(fixAt(start), start);
    for (std::size_t offset = 0; offset < expected.size(); offset += 100) {
        const auto result = guest.receive(100);
        require(result.action == VhostUserQueueAction::complete);
        const auto size = std::min<std::size_t>(100, expected.size() - offset);
        require(result.response.size() == size);
        require(std::string(result.response.begin(), result.response.end()) ==
                expected.substr(offset, size));
    }
    require(guest.receive(100).action == VhostUserQueueAction::retry);
}

void repeatsTheFixEachPeriodWithTheEpochsTime()
{
    Guest guest;
    guest.endpoint->report(fixAt(start));
    guest.power(true);
    // The first epoch carries the fix's own time.
    require(guest.takeAll() == uml::gnss::nmeaEpoch(fixAt(start), start));

    // A repeat carries the epoch's time, so the guest, which reports each
    // time once, hears the fix again.
    guest.now = start + 2 * second;
    require(guest.takeNext() ==
            uml::gnss::nmeaEpoch(repeated(fixAt(start), start + 2 * second), guest.now));

    // Past ten seconds the stated accuracy grows by a walker's pace, and
    // the fix is still reported.
    guest.now = start + 11 * second;
    require(guest.takeNext() ==
            uml::gnss::nmeaEpoch(repeated(fixAt(start), guest.now, 9.5), guest.now));
}

void aStationaryFixIsReportedEachSecondForAMinute()
{
    Guest guest;
    guest.endpoint->report(fixAt(start));
    guest.power(true);
    require(guest.takeAll() == uml::gnss::nmeaEpoch(fixAt(start), start));
    std::string previous = uml::gnss::nmeaEpoch(fixAt(start), start);
    for (int elapsed = 1; elapsed <= 60; ++elapsed) {
        guest.now = start + elapsed * second;
        const double accuracy = 8.0 + 1.5 * std::max(0, elapsed - 10);
        const auto epoch = guest.takeNext();
        require(epoch ==
                uml::gnss::nmeaEpoch(repeated(fixAt(start), guest.now, accuracy), guest.now));
        // A fix, every time, and a time that is never the one before.
        require(epoch.find("$GNRMC,") != std::string::npos &&
                epoch.find(",A,3541.") != std::string::npos);
        require(epoch != previous);
        previous = epoch;
    }
}

void aMovingFixIsCurrentForTenSeconds()
{
    Fix fix = fixAt(start);
    fix.speed = 3.0;
    Guest guest;
    guest.endpoint->report(fix);
    guest.power(true);
    require(!guest.takeAll().empty());
    guest.now = start + 10 * second;
    require(guest.takeNext() ==
            uml::gnss::nmeaEpoch(repeated(fix, guest.now), guest.now));
    // A device that moves and lost its signal reports no fix.
    guest.now = start + 11 * second;
    require(guest.takeNext() == uml::gnss::nmeaEpoch(std::nullopt, guest.now));
}

void holdsAPreciseFixForTwentyMinutes()
{
    Guest guest;
    guest.endpoint->report(fixAt(start));
    guest.power(true);
    require(!guest.takeAll().empty());
    guest.now = start + 20 * 60 * second;
    require(guest.takeNext() ==
            uml::gnss::nmeaEpoch(repeated(fixAt(start), guest.now, 8.0 + 1.5 * 1190), guest.now));
    guest.now = start + 20 * 60 * second + 1;
    require(guest.takeNext() == uml::gnss::nmeaEpoch(std::nullopt, guest.now));
}

void holdsAnApproximateFixForTwentyMinutes()
{
    Fix fix = fixAt(start);
    fix.approximate = true;
    fix.horizontalAccuracy = 5000.0;
    Guest guest;
    guest.endpoint->report(fix);
    guest.power(true);
    require(!guest.takeAll().empty());
    // Its accuracy is already an area: it is repeated, not widened.
    guest.now = start + 19 * 60 * second;
    require(guest.takeNext() ==
            uml::gnss::nmeaEpoch(repeated(fix, guest.now, 5000.0), guest.now));
    guest.now = start + 21 * 60 * second;
    require(guest.takeNext() == uml::gnss::nmeaEpoch(std::nullopt, guest.now));
}

void aWallClockCorrectionNeverMakesASampleYounger()
{
    Guest guest;
    guest.endpoint->report(fixAt(start));
    guest.power(true);
    require(!guest.takeAll().empty());
    guest.now = start + 70 * second;
    require(guest.takeNext() ==
            uml::gnss::nmeaEpoch(repeated(fixAt(start), guest.now, 98.0), guest.now));

    // The wall clock is corrected back to five seconds after the measurement.
    // The receiver has held the sample 71 seconds, whatever UTC says now.
    // The guest has been told start + 70 s, so the epoch is a wire tick
    // beyond it, whatever the clock says.
    guest.stepClock(-(guest.now - (start + 5 * second)));
    guest.now += second;
    require(guest.takeNext() ==
            uml::gnss::nmeaEpoch(repeated(fixAt(start), start + 70 * second + wireTick, 99.5),
                                 guest.now));
}

void aBackwardClockStepKeepsTheTimesRising()
{
    Guest guest;
    guest.endpoint->report(fixAt(start));
    guest.power(true);
    require(guest.takeNext() == uml::gnss::nmeaEpoch(fixAt(start), start));
    guest.now = start + 30 * second;
    require(guest.takeNext() ==
            uml::gnss::nmeaEpoch(repeated(fixAt(start), guest.now, 38.0), guest.now));

    // The wall clock is stepped back a minute: the time the guest is told
    // goes on from the last one, one wire tick at a time.
    guest.stepClock(-60 * second);
    for (int i = 1; i <= 3; ++i) {
        guest.now += second;
        require(guest.takeNext() ==
                uml::gnss::nmeaEpoch(
                    repeated(fixAt(start), start + 30 * second + i * wireTick, 38.0 + 1.5 * i),
                    guest.now));
    }

    // Once the clock has passed the last time it is the epoch's time again.
    // The sample has been held 105 s by then: the step did not make it younger.
    guest.now = start + 45 * second;
    require(guest.takeNext() ==
            uml::gnss::nmeaEpoch(repeated(fixAt(start), guest.now, 8.0 + 1.5 * 95), guest.now));
}

void aMeasurementInTheSameWireTickIsNotTheSameTime()
{
    Guest guest;
    guest.endpoint->report(fixAt(start));
    guest.power(true);
    require(guest.takeNext() == uml::gnss::nmeaEpoch(fixAt(start), start));

    // A fix measured three milliseconds after the first is later by the
    // clock, and the same hundredth of a second to the guest: it is told the
    // epoch's time instead.
    guest.now = start + second;
    guest.endpoint->report(fixAt(start + 3'000'000, 36.0));
    require(guest.takeNext() == uml::gnss::nmeaEpoch(fixAt(guest.now, 36.0), guest.now));

    // One wire tick later is a time of its own.
    guest.now = start + 2 * second;
    guest.endpoint->report(fixAt(start + second + 3'000'000 + wireTick, 37.0));
    require(guest.takeNext() ==
            uml::gnss::nmeaEpoch(fixAt(start + second + 3'000'000 + wireTick, 37.0), guest.now));
}

void aMeasurementFromTheFutureDoesNotSetTheWatermark()
{
    Guest guest;
    guest.endpoint->report(fixAt(start + 100 * second));
    // The wall clock goes back before the first epoch is made.
    guest.stepClock(-60 * second);
    guest.power(true);
    require(guest.takeNext() == uml::gnss::nmeaEpoch(fixAt(guest.now), guest.now));
    guest.now += second;
    require(guest.takeNext() ==
            uml::gnss::nmeaEpoch(repeated(fixAt(guest.now - second), guest.now), guest.now));
}

void anExpiredSampleStaysRetiredUntilAnotherReport()
{
    Guest guest;
    guest.endpoint->report(fixAt(start));
    guest.power(true);
    require(!guest.takeAll().empty());
    guest.now = start + 1201 * second;
    require(guest.takeNext() == uml::gnss::nmeaEpoch(std::nullopt, guest.now));

    // The wall clock goes back to five seconds after the measurement: the
    // sample does not come back at its 8 m.
    guest.stepClock(-(guest.now - (start + 5 * second)));
    guest.now += second;
    require(guest.takeNext() == uml::gnss::nmeaEpoch(std::nullopt, guest.now));
    guest.now += second;
    require(guest.takeNext() == uml::gnss::nmeaEpoch(std::nullopt, guest.now));

    // Another report is the next fix.
    guest.endpoint->report(fixAt(guest.now, 36.0));
    require(guest.takeNext() == uml::gnss::nmeaEpoch(fixAt(guest.now, 36.0), guest.now));
}

void aClearMidEpochEndsTheEpochWithNoFix()
{
    Guest guest;
    guest.endpoint->report(fixAt(start));
    guest.power(true);
    const auto fix = uml::gnss::nmeaEpoch(fixAt(start), start);
    const auto first = guest.receive(100);
    require(first.response.size() == 100);

    // The host withdraws the position between two of the guest's buffers: the
    // rest of the epoch is not sent. The guest is given the sentence that
    // ends what it holds with no fix, and then an epoch of its own.
    guest.endpoint->clear();
    const auto none = uml::gnss::nmeaEpoch(std::nullopt, start);
    const auto ending = uml::gnss::nmeaSentence("PKRNF,N,,,,");
    require(guest.takeAll() == ending + none);
    // Nothing of the old epoch is left behind: the clear's own epoch follows.
    guest.settle();
    require(guest.takeAll() == none);
    require(std::string(first.response.begin(), first.response.end()) ==
            fix.substr(0, first.response.size()));
}

void anEpochNotTakenBeforeAClearIsNeverSent()
{
    Guest guest;
    guest.endpoint->report(fixAt(start));
    guest.power(true);
    // The kick is served before the event that tells the device.
    guest.endpoint->clear();
    require(guest.takeAll() == uml::gnss::nmeaEpoch(std::nullopt, start));
}

void anEpochHeldPastTheLimitIsNotFinished()
{
    Guest guest;
    guest.endpoint->report(fixAt(start));
    guest.power(true);
    const auto first = guest.receive(100);
    require(first.response.size() == 100);

    guest.now = start + 21 * 60 * second;
    require(guest.takeAll() ==
            uml::gnss::nmeaSentence("PKRNF,N,,,,") + uml::gnss::nmeaEpoch(std::nullopt, guest.now));
}

void aPowerCycleMidEpochEndsItAtTheNextPowerOn()
{
    Guest guest;
    guest.endpoint->report(fixAt(start));
    guest.power(true);
    require(guest.receive(100).response.size() == 100);

    guest.power(false);
    guest.now = start + second;
    guest.power(true);
    // No position survives the power-off: the epoch has none, and it is
    // ended first.
    require(guest.takeAll() ==
            uml::gnss::nmeaSentence("PKRNF,N,,,,") + uml::gnss::nmeaEpoch(std::nullopt, guest.now));

    // Once ended it is not repeated.
    guest.now = start + 2 * second;
    require(guest.takeNext() == uml::gnss::nmeaEpoch(std::nullopt, guest.now));
}

void aGuestThatStopsMidEpochIsWoken()
{
    Guest guest;
    guest.power(true);
    guest.endpoint->report(fixAt(start));
    guest.settle();
    require(guest.receive(100).response.size() == 100);

    // It took part of the epoch and nothing more for a period: woken.
    while (guest.wakes < 2)
        guest.serve();
    require(guest.wakes == 2);
}

void aReplacementDoesNotRenewTheEpochInProgress()
{
    Guest guest;
    Fix moving = fixAt(start);
    moving.speed = 2.0;
    guest.endpoint->report(moving);
    guest.now = start + 9'999'000'000;
    guest.power(true);
    require(guest.receive(100).response.size() == 100);

    // The moving fix was current for ten seconds: past that a replacement
    // arrives, and the rest of the old epoch is not sent. The guest is given
    // the sentence that ends what it holds, and the replacement's epoch.
    guest.now += 2'000'000;
    guest.endpoint->report(fixAt(guest.now, 36.0));
    require(guest.takeAll() ==
            uml::gnss::nmeaSentence("PKRNF,N,,,,") +
                uml::gnss::nmeaEpoch(fixAt(guest.now, 36.0), guest.now));
}

void aSampleOfferedAgainKeepsItsAge()
{
    Guest guest;
    guest.endpoint->report(fixAt(start));
    guest.power(true);
    require(!guest.takeAll().empty());
    guest.now = start + 1201 * second;
    require(guest.takeNext() == uml::gnss::nmeaEpoch(std::nullopt, guest.now));

    // The host clears it, the clock goes back to five seconds after the
    // measurement, and the same measurement is offered again: it was
    // measured 1,206 seconds ago, whatever the clock says.
    guest.endpoint->clear();
    guest.stepClock(-(guest.now - (start + 5 * second)));
    guest.endpoint->report(fixAt(start));
    require(guest.takeNext() == uml::gnss::nmeaEpoch(std::nullopt, guest.now));

    // A measurement of its own is a new sample, aged from when it was made.
    guest.endpoint->report(fixAt(guest.now, 36.0));
    require(guest.takeNext() == uml::gnss::nmeaEpoch(fixAt(guest.now, 36.0), guest.now));
}

void aSleepingHostStillAgesTheSample()
{
    Guest guest;
    guest.endpoint->report(fixAt(start));
    guest.power(true);
    require(!guest.takeAll().empty());
    // The host sleeps 25 minutes and wakes before anything has set its wall
    // clock, which has not moved: the monotonic clock counted the sleep, so
    // the sample is gone.
    guest.sleepFor(25 * 60 * second);
    require(guest.takeNext() == uml::gnss::nmeaEpoch(std::nullopt, guest.now));
}

void aReportedFixIsAgedByTheClocksOfTheHost()
{
    // The system clocks, with no test clock: a fix measured five seconds ago
    // is five seconds old, one measured 25 minutes ago is already gone, and
    // one measured in the future was measured now.
    const auto utc = std::chrono::duration_cast<std::chrono::nanoseconds>(
                         std::chrono::system_clock::now().time_since_epoch())
                         .count();
    Endpoint endpoint;
    endpoint.report(fixAt(utc - 5 * second));
    auto held = endpoint.snapshot(utc).held;
    require(held && held->ageNs >= 5 * second && held->ageNs < 5 * second + second);
    endpoint.report(fixAt(utc - 25 * 60 * second));
    require(!endpoint.snapshot(utc).held);
    endpoint.report(fixAt(utc + 100 * second));
    held = endpoint.snapshot(utc).held;
    require(held && held->ageNs < second && held->fix.utcNs <= utc + second);
}

void aTimeIsNeverWrittenTwice()
{
    Guest guest;
    guest.endpoint->report(fixAt(start));
    guest.power(true);
    require(guest.takeAll() == uml::gnss::nmeaEpoch(fixAt(start), start));
    guest.now = start + 2 * second;
    require(guest.takeNext() ==
            uml::gnss::nmeaEpoch(repeated(fixAt(start), guest.now), guest.now));

    // A new fix measured before the time the last epoch wrote is written with
    // the epoch's time, so the guest does not take it for an old one.
    guest.now = start + 3 * second;
    guest.endpoint->report(fixAt(start + second, 36.0));
    require(guest.takeNext() == uml::gnss::nmeaEpoch(fixAt(guest.now, 36.0), guest.now));

    // One measured after it keeps its own time.
    guest.now = start + 5 * second;
    const auto measured = start + 4 * second + second / 2;
    guest.endpoint->report(fixAt(measured, 37.0));
    require(guest.takeNext() == uml::gnss::nmeaEpoch(fixAt(measured, 37.0), guest.now));

    // A fix that was old when it came is written with the time it came.
    guest.now = start + 100 * second;
    guest.endpoint->report(fixAt(start + 50 * second, 38.0));
    require(guest.takeNext() ==
            uml::gnss::nmeaEpoch(
                repeated(fixAt(start + 50 * second, 38.0), guest.now, 8.0 + 1.5 * 40), guest.now));
}

void reportsANewFixAtOnce()
{
    // A period far longer than the test, so only the report can tell.
    Guest guest(nullptr, 60s);
    guest.endpoint->report(fixAt(start));
    guest.power(true);
    require(!guest.takeAll().empty());
    guest.settle();

    guest.now = start + second;
    guest.endpoint->report(fixAt(start + second, 36.0));
    guest.serve(1000ms);
    require(guest.takeAll() == uml::gnss::nmeaEpoch(fixAt(start + second, 36.0), start));
    require(guest.wakes == 0);
}

void clearingDropsTheHeldFix()
{
    Guest guest(nullptr, 60s);
    guest.endpoint->report(fixAt(start));
    guest.power(true);
    require(!guest.takeAll().empty());
    guest.settle();
    guest.endpoint->clear();
    guest.serve(1000ms);
    require(guest.takeAll() == uml::gnss::nmeaEpoch(std::nullopt, start));
}

void aClearEndsTheRepeatsAndANewFixResumesThem()
{
    Guest guest;
    guest.endpoint->report(fixAt(start));
    guest.power(true);
    require(!guest.takeAll().empty());
    guest.now = start + 30 * second;
    require(guest.takeNext() ==
            uml::gnss::nmeaEpoch(repeated(fixAt(start), guest.now, 38.0), guest.now));
    // The host withdrew it (the session stopped, the access went, a read
    // failed): no fix, however long the fix had been held, and no repeat.
    guest.now = start + 31 * second;
    guest.endpoint->clear();
    require(guest.takeNext() == uml::gnss::nmeaEpoch(std::nullopt, guest.now));
    guest.now = start + 32 * second;
    require(guest.takeNext() == uml::gnss::nmeaEpoch(std::nullopt, guest.now));
    // The next fix is the receiver's again, with its own time.
    guest.now = start + 33 * second;
    guest.endpoint->report(fixAt(start + 33 * second, 36.0));
    require(guest.takeNext() == uml::gnss::nmeaEpoch(fixAt(guest.now, 36.0), guest.now));
}

void stopsAtPowerOffAndStartsFreshAtTheNextPowerOn()
{
    Guest guest;
    guest.endpoint->report(fixAt(start));
    guest.power(true);
    require(!guest.takeAll().empty());
    guest.settle();

    guest.power(false);
    require(!guest.endpoint->powered());
    require(guest.takeAll().empty());
    guest.settle();
    // The timer is gone: nothing is told to the transport.
    require(!readable(guest.device.eventDescriptor(), 150ms));

    guest.now = start + second;
    guest.endpoint->report(fixAt(start + second, 36.0));
    guest.settle();
    guest.power(true);
    require(guest.takeAll() == uml::gnss::nmeaEpoch(fixAt(start + second, 36.0), start));
    require((guest.powerLog == std::vector<bool> {true, false, true}));
}

void aReopenedReceiverNeverReportsTheSessionBefore()
{
    Guest guest;
    guest.endpoint->report(fixAt(start));
    guest.power(true);
    require(guest.takeAll() == uml::gnss::nmeaEpoch(fixAt(start), start));
    guest.power(false);
    // The guest opens the node again a minute later, before the host has had
    // its say: the receiver has no position, not the last session's.
    guest.now = start + 60 * second;
    guest.power(true);
    require(guest.takeAll() == uml::gnss::nmeaEpoch(std::nullopt, guest.now));
    guest.now = start + 62 * second;
    require(guest.takeNext() == uml::gnss::nmeaEpoch(std::nullopt, guest.now));

    // What the host reports for the new session is reported.
    guest.endpoint->report(fixAt(guest.now, 36.0));
    require(guest.takeNext() == uml::gnss::nmeaEpoch(fixAt(guest.now, 36.0), guest.now));
}

void aReportMadeWhileTheReceiverIsOffIsTheNextSessions()
{
    Guest guest;
    guest.endpoint->report(fixAt(start));
    guest.power(true);
    require(!guest.takeAll().empty());
    guest.power(false);
    // The host's answer to the power-off arrives, and it has a position.
    guest.now = start + 30 * second;
    guest.endpoint->report(fixAt(start + 25 * second, 36.0));
    guest.power(true);
    // Reported as it is: measured five seconds before it was reported, and
    // five seconds old when the guest asked for it.
    require(guest.takeAll() ==
            uml::gnss::nmeaEpoch(fixAt(start + 25 * second, 36.0), guest.now));
}

void aGuestResetDropsTheHeldFixToo()
{
    Guest guest;
    guest.endpoint->report(fixAt(start));
    guest.power(true);
    require(!guest.takeAll().empty());
    guest.device.reset();
    guest.power(true);
    require(guest.takeAll() == uml::gnss::nmeaEpoch(std::nullopt, start));
}

void ignoresAPowerMessageItDoesNotUnderstand()
{
    Guest guest;
    const auto ignored = [&guest](std::vector<std::uint8_t> request) {
        const auto result = guest.device.processQueue(
            protocol::controlQueue, 1, request, 0);
        require(result.action == VhostUserQueueAction::complete);
        require(!guest.endpoint->powered());
    };
    ignored({});
    ignored({1, 0, 0, 0});
    ignored(bytes(protocol::Control {.version = 2, .power = 1}));
    ignored(bytes(protocol::Control {.version = 0, .power = 1}));
    ignored(bytes(protocol::Control {.version = 1, .power = 1}, std::uint8_t {0}));
    uml::testing::requireThrows(
        [&guest] { (void)guest.device.processQueue(2, 1, {}, 0); });
}

void returnsABufferItCannotFill()
{
    Guest guest;
    guest.power(true);
    const std::vector<std::uint8_t> payload {1, 2, 3};
    auto result = guest.device.processQueue(protocol::receiveQueue, 1, payload, 64);
    require(result.action == VhostUserQueueAction::complete && result.response.empty());
    result = guest.device.processQueue(protocol::receiveQueue, 1, {}, 0);
    require(result.action == VhostUserQueueAction::complete && result.response.empty());
    // The epoch is still there.
    require(!guest.takeAll().empty());
}

void aResetPowersTheReceiverOff()
{
    Guest guest;
    guest.power(true);
    guest.device.reset();
    require(!guest.endpoint->powered());
    require(guest.takeAll().empty());
    guest.device.reset();
    require((guest.powerLog == std::vector<bool> {true, false}));
}

void toldAnObserverSetLaterWhileTheReceiverIsOn()
{
    Guest guest;
    guest.power(true);
    std::vector<bool> later;
    guest.endpoint->setPowerObserver([&later](bool on) { later.push_back(on); });
    require(later == std::vector<bool> {true});
    guest.power(false);
    require((later == std::vector<bool> {true, false}));
    guest.endpoint->setPowerObserver({});
    guest.power(true);
    require(later.size() == 2);
}

void wakesAGuestThatTakesNothingOncePerPeriod()
{
    Guest guest;
    guest.power(true);
    // The guest is suspended: it takes nothing, so a period later it is woken.
    while (guest.wakes < 1)
        guest.serve();
    require(guest.wakes == 1);
    // The epoch was made again, not queued behind the one nobody took.
    const auto one = uml::gnss::nmeaEpoch(std::nullopt, start);
    require(guest.takeAll() == one);

    // The guest took it, so the next period needs no wake.
    require(guest.takeNext() == one);
    require(guest.wakes == 1);
    // And a guest that takes nothing again is woken again.
    while (guest.wakes < 2)
        guest.serve();
    require(guest.wakes == 2);
    require(guest.takeAll() == one);
}

void finishesAnEpochTheGuestHasBegun()
{
    Guest guest;
    guest.power(true);
    const auto expected = uml::gnss::nmeaEpoch(std::nullopt, start);
    const auto first = guest.receive(100);
    require(first.response.size() == 100);

    // The first drain is the one the power-on asked for; the second is a tick.
    guest.serve();
    guest.serve();
    // A guest that is reading is not woken and not given a new epoch inside
    // the old one.
    require(guest.wakes == 0);
    const auto rest = guest.takeAll();
    require(std::string(first.response.begin(), first.response.end()) + rest == expected);
}

void aSourceReplacesTheHostsReports()
{
    struct Source final : uml::gnss::FixSource {
        std::optional<Fix> latest(std::int64_t nowUtcNs) override
        {
            return fixAt(nowUtcNs, 12.5);
        }
        void powerChanged(bool on, std::int64_t) override { log.push_back(on); }
        std::vector<bool> log;
    };
    auto source = std::make_unique<Source>();
    const auto* observed = source.get();
    Guest guest(std::move(source));
    guest.endpoint->report(fixAt(start, 1.0));
    guest.power(true);
    require(guest.takeAll() == uml::gnss::nmeaEpoch(fixAt(start, 12.5), start));
    guest.power(false);
    require((observed->log == std::vector<bool> {true, false}));
}

void holdsFixesAsTheirClassAndSpeedSay()
{
    using uml::gnss::heldFix;
    const Fix precise = fixAt(start);
    const auto accuracyAt = [&](const Fix& fix, std::int64_t ageNs) {
        return heldFix(fix, ageNs).value().horizontalAccuracy;
    };
    // Within ten seconds a fix is reported as it was measured.
    require(accuracyAt(precise, 0) == 8.0);
    require(accuracyAt(precise, 10 * second) == 8.0);
    // After that the accuracy grows by 1.5 m for each further second.
    require(accuracyAt(precise, 11 * second) == 9.5);
    require(accuracyAt(precise, 70 * second) == 8.0 + 90.0);
    // Everything else about it is as the host reported it.
    auto held = heldFix(precise, 70 * second).value();
    held.horizontalAccuracy = precise.horizontalAccuracy;
    require(held.latitude == precise.latitude && held.longitude == precise.longitude &&
            held.utcNs == precise.utcNs && held.altitude == precise.altitude);
    // Twenty minutes, and then none.
    require(heldFix(precise, 20 * 60 * second).has_value());
    require(!heldFix(precise, 20 * 60 * second + 1).has_value());
    // A fix with no accuracy is not given one.
    Fix unknown = precise;
    unknown.horizontalAccuracy.reset();
    require(!heldFix(unknown, 70 * second).value().horizontalAccuracy);

    // A device known to move at a walking pace or faster is current for ten
    // seconds; a slower one is held.
    Fix walking = precise;
    walking.speed = uml::gnss::walkingSpeed;
    require(heldFix(walking, 10 * second).has_value());
    require(!heldFix(walking, 10 * second + 1).has_value());
    walking.speed = 1.49;
    require(heldFix(walking, 60 * second).has_value());
    walking.speed = 0.0;
    require(heldFix(walking, 60 * second).has_value());

    // An approximate fix is held for twenty minutes whatever it says of speed,
    // and is not widened.
    Fix approximate = precise;
    approximate.approximate = true;
    approximate.horizontalAccuracy = 5000.0;
    approximate.speed = 30.0;
    require(accuracyAt(approximate, 20 * 60 * second) == 5000.0);
    require(!heldFix(approximate, 20 * 60 * second + 1).has_value());
}

void agesAreNeverNegativeAndNeverOverflow()
{
    using uml::gnss::ageOf;
    require(ageOf(start, start + 5 * second) == 5 * second);
    // A measurement from the future is as old as nothing.
    require(ageOf(start + 5 * second, start) == 0);
    require(ageOf(start, start) == 0);
    constexpr auto lowest = std::numeric_limits<std::int64_t>::min();
    constexpr auto highest = std::numeric_limits<std::int64_t>::max();
    require(ageOf(lowest, start) == highest);
    require(ageOf(highest, lowest) == 0);
}

void theServiceStartsAndStops()
{
    auto started = uml::gnss::makeInProcessService();
    require(started.service != nullptr && started.endpoint != nullptr);
    require(!started.service->takeConnectionName().empty());
    started.endpoint->report(fixAt(start));
    started.service->stop();
    started.service->stop();
    require(!started.endpoint->powered());
}

} // namespace

int main()
{
    uml::testing::Watchdog watchdog("the GNSS device tests", 120s);
    static constexpr uml::testing::NamedTest tests[] = {
        {"describes-the-device", describesTheDevice},
        {"sends-nothing-while-the-receiver-is-off", sendsNothingWhileTheReceiverIsOff},
        {"delivers-the-first-epoch-at-power-on", deliversTheFirstEpochAtPowerOn},
        {"splits-an-epoch-across-the-guests-buffers", splitsAnEpochAcrossTheGuestsBuffers},
        {"repeats-the-fix-each-period-with-the-epochs-time",
         repeatsTheFixEachPeriodWithTheEpochsTime},
        {"a-stationary-fix-is-reported-each-second-for-a-minute",
         aStationaryFixIsReportedEachSecondForAMinute},
        {"a-moving-fix-is-current-for-ten-seconds", aMovingFixIsCurrentForTenSeconds},
        {"holds-a-precise-fix-for-twenty-minutes", holdsAPreciseFixForTwentyMinutes},
        {"holds-an-approximate-fix-for-twenty-minutes", holdsAnApproximateFixForTwentyMinutes},
        {"a-wall-clock-correction-never-makes-a-sample-younger",
         aWallClockCorrectionNeverMakesASampleYounger},
        {"a-backward-clock-step-keeps-the-times-rising", aBackwardClockStepKeepsTheTimesRising},
        {"a-measurement-in-the-same-wire-tick-is-not-the-same-time",
         aMeasurementInTheSameWireTickIsNotTheSameTime},
        {"a-measurement-from-the-future-does-not-set-the-watermark",
         aMeasurementFromTheFutureDoesNotSetTheWatermark},
        {"an-expired-sample-stays-retired", anExpiredSampleStaysRetiredUntilAnotherReport},
        {"a-clear-mid-epoch-ends-the-epoch-with-no-fix", aClearMidEpochEndsTheEpochWithNoFix},
        {"an-epoch-not-taken-before-a-clear-is-never-sent", anEpochNotTakenBeforeAClearIsNeverSent},
        {"an-epoch-held-past-the-limit-is-not-finished", anEpochHeldPastTheLimitIsNotFinished},
        {"a-power-cycle-mid-epoch-ends-it-at-the-next-power-on",
         aPowerCycleMidEpochEndsItAtTheNextPowerOn},
        {"a-guest-that-stops-mid-epoch-is-woken", aGuestThatStopsMidEpochIsWoken},
        {"a-replacement-does-not-renew-the-epoch-in-progress", aReplacementDoesNotRenewTheEpochInProgress},
        {"a-sample-offered-again-keeps-its-age", aSampleOfferedAgainKeepsItsAge},
        {"a-sleeping-host-still-ages-the-sample", aSleepingHostStillAgesTheSample},
        {"a-reported-fix-is-aged-by-the-clocks-of-the-host", aReportedFixIsAgedByTheClocksOfTheHost},
        {"a-time-is-never-written-twice", aTimeIsNeverWrittenTwice},
        {"reports-a-new-fix-at-once", reportsANewFixAtOnce},
        {"clearing-drops-the-held-fix", clearingDropsTheHeldFix},
        {"a-clear-ends-the-repeats-and-a-new-fix-resumes-them", aClearEndsTheRepeatsAndANewFixResumesThem},
        {"stops-at-power-off-and-starts-fresh", stopsAtPowerOffAndStartsFreshAtTheNextPowerOn},
        {"a-reopened-receiver-never-reports-the-session-before", aReopenedReceiverNeverReportsTheSessionBefore},
        {"a-report-made-while-off-is-the-next-sessions", aReportMadeWhileTheReceiverIsOffIsTheNextSessions},
        {"a-guest-reset-drops-the-held-fix-too", aGuestResetDropsTheHeldFixToo},
        {"ignores-a-power-message-it-does-not-understand", ignoresAPowerMessageItDoesNotUnderstand},
        {"returns-a-buffer-it-cannot-fill", returnsABufferItCannotFill},
        {"a-reset-powers-the-receiver-off", aResetPowersTheReceiverOff},
        {"tells-an-observer-set-later", toldAnObserverSetLaterWhileTheReceiverIsOn},
        {"wakes-a-guest-that-takes-nothing", wakesAGuestThatTakesNothingOncePerPeriod},
        {"finishes-an-epoch-the-guest-has-begun", finishesAnEpochTheGuestHasBegun},
        {"a-source-replaces-the-hosts-reports", aSourceReplacesTheHostsReports},
        {"holds-fixes-as-their-class-and-speed-say", holdsFixesAsTheirClassAndSpeedSay},
        {"ages-are-never-negative-and-never-overflow", agesAreNeverNegativeAndNeverOverflow},
        {"the-service-starts-and-stops", theServiceStartsAndStops},
    };
    return uml::testing::runNamedTests(tests);
}
