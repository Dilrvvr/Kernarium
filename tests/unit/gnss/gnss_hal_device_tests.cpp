// SPDX-License-Identifier: GPL-2.0-or-later
//
// What the guest GNSS HAL (the overlay's nmea.hpp parser and location_policy.hpp
// pacer) makes of the bytes the host device sends, read in the driver's own
// 256-byte buffers while the host withdraws a position: no position may reach
// Android once the host has withdrawn it, whatever the guest had begun to read.
// This test is GPL-2.0-or-later and includes the overlay's Apache-2.0 headers;
// the binary is built and run by the test suite only and is never distributed.

#include "gnss_device_guest.hpp"
#include "gnss_hal_reader.hpp"
#include "named_tests.hpp"
#include "nmea_writer.hpp"
#include "require.hpp"
#include "watchdog.hpp"

#include <cstdint>
#include <string>

namespace {

using namespace gnssdevicetest;
using uml::gnss::Fix;

constexpr double tokyo = 35.6895;
constexpr double osaka = 34.6937;

Fix fixAt(std::int64_t utcNs, double latitude = tokyo)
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

bool near(double a, double b)
{
    return a - b < 1e-6 && b - a < 1e-6;
}

/* A guest that has read the front of a fix's epoch and not the rest. */
void readsTheFrontOfAnEpoch(Guest& guest, Hal& hal)
{
    guest.endpoint->report(fixAt(start));
    guest.power(true);
    require(hal.read(guest));
    // The epoch is longer than a driver buffer: something is left.
    require(hal.reported.empty());
}

void aWithdrawalBetweenTwoReceivesGivesAndroidNoPosition()
{
    Guest guest;
    Hal hal;
    readsTheFrontOfAnEpoch(guest, hal);

    guest.endpoint->clear();
    hal.drain(guest);
    guest.serve();
    hal.drain(guest);
    require(hal.reported.empty());
    require(hal.positions.empty());
    // The epoch it began was ended with no fix, and what follows is read.
    require(hal.epochs >= 1);

    // A later report is the next fix, and is the only one the guest hears.
    guest.now = start + 5 * second;
    guest.endpoint->report(fixAt(guest.now, osaka));
    guest.serve();
    hal.drain(guest);
    require(hal.reported.size() == 1);
    require(near(hal.reported[0].latitude, osaka));
    require(hal.positions.size() == 1);
}

void aWithdrawalBeforeTheKickIsServedGivesAndroidNoPosition()
{
    Guest guest;
    Hal hal;
    guest.endpoint->report(fixAt(start));
    guest.power(true);

    // The transport serves the guest's kick before it drains the event that
    // tells the device the position is gone.
    guest.endpoint->clear();
    hal.drain(guest);
    guest.serve();
    hal.drain(guest);
    require(hal.reported.empty());
    require(hal.positions.empty());
    require(hal.epochs >= 1);
}

void anExpiryBetweenTwoReceivesGivesAndroidNoPosition()
{
    Guest guest;
    Hal hal;
    readsTheFrontOfAnEpoch(guest, hal);

    // The sample reaches its limit while the guest is not reading, which the
    // device finds when the guest comes back for the rest.
    guest.now = start + 21 * 60 * second;
    hal.drain(guest);
    require(hal.reported.empty());
    guest.serve();
    hal.drain(guest);
    require(hal.reported.empty());
    require(hal.positions.empty());
    require(hal.epochs >= 1);
}

void anEpochUntakenPastTheLimitGivesAndroidNoPosition()
{
    Guest guest;
    Hal hal;
    guest.endpoint->report(fixAt(start));
    guest.power(true);
    guest.now = start + 21 * 60 * second;
    hal.drain(guest);
    guest.serve();
    hal.drain(guest);
    require(hal.reported.empty());
    require(hal.positions.empty());
    require(hal.epochs >= 1);
}

void aGuestThatStopsMidEpochIsWokenEachPeriod()
{
    Guest guest;
    Hal hal;
    readsTheFrontOfAnEpoch(guest, hal);

    // It took part of the epoch and nothing since: it suspended itself, and
    // the host wakes it as it does a guest that takes nothing.
    while (guest.wakes < 2)
        guest.serve();
    require(guest.wakes == 2);

    // A guest that goes on reading is not woken.
    hal.drain(guest);
    require(hal.reported.size() == 1);
    const auto wakes = guest.wakes;
    guest.serve();
    require(guest.wakes == wakes);
}

void aPowerCycleMidEpochGivesAndroidOnlyTheNextSessionsPosition()
{
    Guest guest;
    Hal hal;
    readsTheFrontOfAnEpoch(guest, hal);

    guest.power(false);
    guest.now = start + 3 * second;
    guest.endpoint->report(fixAt(guest.now, osaka));
    guest.power(true);
    hal.drain(guest);
    guest.serve();
    hal.drain(guest);
    require(hal.reported.size() == 1);
    require(near(hal.reported[0].latitude, osaka));
    // The epoch it was cut off from completed with no position, not with the
    // old one's.
    require(hal.positions.size() == 1);
    require(near(hal.positions[0], osaka));
}

void aReplacementDoesNotRenewTheEpochInProgress()
{
    Guest guest;
    Hal hal;
    // A moving fix is current for ten seconds only, and this one is 9.999 s
    // old when the receiver is powered.
    Fix moving = fixAt(start);
    moving.speed = 2.0;
    guest.endpoint->report(moving);
    guest.now = start + 9'999'000'000;
    guest.power(true);
    require(hal.read(guest));
    require(hal.reported.empty());

    // Two milliseconds later, past its own limit, a new fix arrives. What the
    // guest has not taken of the old epoch must not be sent: it is the old
    // position, and no longer current, whatever replaced it.
    guest.now += 2'000'000;
    guest.endpoint->report(fixAt(guest.now, osaka));
    hal.drain(guest);
    require(hal.positions.size() == 1);
    require(near(hal.positions[0], osaka));
    require(hal.reported.size() == 1);
}

void aSampleOfferedAgainAfterTheClockMovedBackIsStillOld()
{
    Guest guest;
    Hal hal;
    guest.endpoint->report(fixAt(start));
    guest.power(true);
    hal.drain(guest);
    require(hal.reported.size() == 1);
    guest.now = start + 1201 * second;
    hal.next(guest);
    require(hal.reported.size() == 1);

    // The host clears it when Andarium leaves the front, the clock goes back
    // to five seconds after the measurement, and the cached sample is offered
    // again when Andarium returns: it is the same measurement, 1,206 s old.
    guest.endpoint->clear();
    guest.stepClock(-(guest.now - (start + 5 * second)));
    guest.endpoint->report(fixAt(start));
    hal.drain(guest);
    hal.next(guest);
    require(hal.reported.size() == 1);
    require(hal.positions.size() == 1);
}

void aClearedApproximateEpochGivesAListenerNothingOfItsPosition()
{
    Guest guest;
    Hal hal;
    Fix area = fixAt(start);
    area.approximate = true;
    area.horizontalAccuracy = 5000.0;
    area.speed = 2.0;
    area.course = 90.0;
    guest.endpoint->report(area);
    guest.power(true);
    require(hal.read(guest));

    guest.endpoint->clear();
    hal.drain(guest);
    guest.serve();
    hal.drain(guest);
    require(hal.positions.empty());
    // The listener heard the epochs that carry no position, and nothing of
    // the one that did: no altitude, no speed (3.89 knots), no course.
    require(!hal.listener.empty());
    for (const auto& sentence : hal.listener) {
        require(sentence.find(",40.0,M") == std::string::npos);
        require(sentence.find("3.89") == std::string::npos);
        require(sentence.find("3541.3700000") == std::string::npos);
    }
}

void aStepBackOfTheWallClockStillReachesAndroid()
{
    Guest guest;
    Hal hal;
    guest.endpoint->report(fixAt(start));
    guest.power(true);
    hal.drain(guest);
    require(hal.reported.size() == 1);

    // The host's clock is corrected back by a minute. The held position goes
    // on arriving, one report a second as before.
    guest.now = start + 30 * second;
    hal.next(guest);
    guest.stepClock(-60 * second);
    for (int i = 0; i < 5; ++i) {
        guest.now += second;
        hal.next(guest);
    }
    // The first, the one at 30 s, and one for each epoch after the step.
    require(hal.reported.size() == 7);
    for (std::size_t i = 1; i < hal.reported.size(); ++i)
        require(hal.reported[i].utcMs > hal.reported[i - 1].utcMs);
}

void twoMeasurementsAMillisecondApartAreTwoReportsToAndroid()
{
    Guest guest;
    Hal hal;
    guest.endpoint->report(fixAt(start));
    guest.power(true);
    hal.drain(guest);
    require(hal.reported.size() == 1);

    guest.now = start + second;
    guest.endpoint->report(fixAt(start + 1'000'000, osaka));
    hal.next(guest);
    require(hal.reported.size() == 2);
    require(near(hal.reported[1].latitude, osaka));
    require(hal.reported[1].utcMs > hal.reported[0].utcMs);
}

} // namespace

int main()
{
    uml::testing::Watchdog watchdog("the GNSS HAL over the device tests", 120s);
    static constexpr uml::testing::NamedTest tests[] = {
        {"a-withdrawal-between-two-receives", aWithdrawalBetweenTwoReceivesGivesAndroidNoPosition},
        {"a-withdrawal-before-the-kick-is-served",
         aWithdrawalBeforeTheKickIsServedGivesAndroidNoPosition},
        {"an-expiry-between-two-receives", anExpiryBetweenTwoReceivesGivesAndroidNoPosition},
        {"an-epoch-untaken-past-the-limit", anEpochUntakenPastTheLimitGivesAndroidNoPosition},
        {"a-guest-that-stops-mid-epoch-is-woken", aGuestThatStopsMidEpochIsWokenEachPeriod},
        {"a-power-cycle-mid-epoch", aPowerCycleMidEpochGivesAndroidOnlyTheNextSessionsPosition},
        {"a-replacement-does-not-renew-the-epoch-in-progress", aReplacementDoesNotRenewTheEpochInProgress},
        {"a-sample-offered-again-after-the-clock-moved-back", aSampleOfferedAgainAfterTheClockMovedBackIsStillOld},
        {"a-cleared-approximate-epoch-gives-a-listener-nothing",
         aClearedApproximateEpochGivesAListenerNothingOfItsPosition},
        {"a-step-back-of-the-wall-clock", aStepBackOfTheWallClockStillReachesAndroid},
        {"two-measurements-a-millisecond-apart", twoMeasurementsAMillisecondApartAreTwoReportsToAndroid},
    };
    return uml::testing::runNamedTests(tests);
}
