// SPDX-License-Identifier: GPL-2.0-or-later
// The exposure the Apple backend writes for a manual exposure the guest set, and the exposure it reports for the
// frames and the photos after a change (no camera is opened).
#include "exposure_control.hpp"
#include "require.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

using namespace uml::platform;
using uml::testing::require;

namespace {

constexpr ExposureDuration shortest {1, 8000}, longest {1, 3};
constexpr float lowestIso = 50.0f, highestIso = 1600.0f;

std::optional<ExposureWrite> within(std::uint64_t nanoseconds, float iso)
{
    return exposureWriteWithin(nanoseconds, iso, shortest, longest, lowestIso, highestIso);
}

double secondsOf(ExposureDuration duration)
{
    return double(duration.value) / double(duration.timescale);
}

bool same(ExposureDuration first, ExposureDuration second)
{
    return compareExposureDurations(first, second) == 0;
}

void aValueInRangeIsWrittenAsItIs()
{
    const auto exposure = within(10'000'000, 200.0f);
    require(exposure && std::abs(secondsOf(exposure->duration) - 0.01) < 1e-12 && exposure->iso == 200.0f, "an exposure inside the range is kept");
}

void aDurationOutsideTheFormatsRangeIsBroughtInside()
{
    const auto long30s = within(30'000'000'000ull, 100.0f);
    require(long30s && same(long30s->duration, longest), "a 30 s exposure is the longest the format takes");
    const auto zero = within(0, 100.0f);
    require(zero && same(zero->duration, shortest), "no duration is the shortest");
    const auto brief = within(1000, 100.0f);
    require(brief && same(brief->duration, shortest), "and so is one shorter than the format's");
    const auto huge = within(~0ull, 100.0f);
    require(huge && same(huge->duration, longest), "a duration no time can state is the longest");
}

// A device raises for a duration shorter than its shortest, and the shortest of a format is often not a whole number of
// nanoseconds: 1/30000 s is 33333.3 ns, which truncated to 33333 ns is under it.
void aDurationJustUnderAFormatsShortestIsTheShortest()
{
    for (const std::int32_t scale : {30000, 44000, 60000, 76923}) {
        const ExposureDuration least {1, scale};
        const std::uint64_t floor = exposureNanosecondsFloor(least);
        const std::uint64_t ceiling = exposureNanosecondsCeiling(least);
        require(ceiling == floor + 1, "the shortest is not a whole number of nanoseconds");
        for (const std::uint64_t wanted : {std::uint64_t(1), floor - 1, floor, ceiling - 1}) {
            const auto written = exposureWriteWithin(wanted, 100.0f, least, longest, lowestIso, highestIso);
            require(written && written->duration.value == 1 && written->duration.timescale == scale,
                    "a duration under the shortest is the shortest exactly as the device states it");
        }
        const auto atCeiling = exposureWriteWithin(ceiling, 100.0f, least, longest, lowestIso, highestIso);
        require(atCeiling && compareExposureDurations(atCeiling->duration, least) >= 0 && atCeiling->duration.timescale == 1'000'000'000,
                "a duration the device takes is written as asked, never shorter than the shortest");
        require(exposureNanosecondsCeiling(least) * 1.0 >= secondsOf(least) * 1e9, "the range stated to the guest starts at or above the device's");
    }
}

void theRangeStatedToTheGuestLiesInsideTheDevicesOwn()
{
    require(exposureNanosecondsCeiling({1, 30000}) == 33334, "1/30000 s, rounded up");
    require(exposureNanosecondsCeiling({1, 44000}) == 22728, "1/44000 s, rounded up");
    require(exposureNanosecondsCeiling({1, 76923}) == 13001, "1/76923 s, rounded up");
    require(exposureNanosecondsFloor({1, 3}) == 333'333'333, "1/3 s, rounded down");
    require(exposureNanosecondsFloor({1, 1000}) == exposureNanosecondsCeiling({1, 1000}), "a whole number is itself both ways");
    require(exposureNanosecondsCeiling({0, 1000}) == 0 && exposureNanosecondsFloor({1, 0}) == 0, "no duration, no nanoseconds");
}

// A longest exposure a hair over a whole frame rate's interval is stated as the interval, so that the slowest rate is the
// rate the format is for (a whole number of frames a second), and every other one is stated as the format has it.
void aLongestExposureJustOverAFrameIntervalIsStatedAsTheInterval()
{
    struct Row {
        std::uint64_t format, stated;
    };
    const Row rows[] = {
        {333'348'667, 333'333'333}, {500'020'000, 500'000'000}, {1'000'046'000, 1'000'000'000}, {66'667'000, 66'666'666},
        {333'666'666, 333'333'333}, {333'666'667, 333'666'667},  // a tenth of a percent over, and more
        {333'333'333, 333'333'333}, {400'000'000, 400'000'000}, {1'000'000'000, 1'000'000'000}, {2'000'000'000, 2'000'000'000},
        {0, 0},
    };
    for (const Row& row : rows) require(exposureLongestStated(row.format) == row.stated, "the longest exposure stated");
    require(1'000'000'000 / exposureLongestStated(333'348'667) == 3, "three frames a second where the format is for them");
}

void aSensitivityOutsideTheFormatsRangeIsBroughtInside()
{
    require(within(10'000'000, 25.0f)->iso == lowestIso, "a lower sensitivity is the lowest");
    require(within(10'000'000, 6400.0f)->iso == highestIso, "a higher one is the highest");
    require(within(10'000'000, std::numeric_limits<float>::quiet_NaN())->iso == lowestIso, "no number is the lowest");
}

void aFormatThatStatesNoRangeLeavesTheExposureUnwritten()
{
    require(!exposureWriteWithin(1, 100.0f, {0, 1}, {0, 1}, lowestIso, highestIso), "no durations");
    require(!exposureWriteWithin(1, 100.0f, longest, shortest, lowestIso, highestIso), "inverted durations");
    require(!exposureWriteWithin(1, 100.0f, shortest, longest, 0.0f, 0.0f), "no sensitivities");
    require(!exposureWriteWithin(1, 100.0f, {1, 0}, longest, lowestIso, highestIso), "a duration without a scale");
    require(!exposureWriteWithin(1, 100.0f, shortest, {-1, 3}, lowestIso, highestIso), "a duration that runs backwards");
}

void aWriteOfTheExposureIsMadeOnlyWhenTheExposureChanges()
{
    CameraSettings held;
    CameraSettings wanted = held;
    require(!exposureChanged(held, wanted, true, false), "the same settings leave the exposure alone");
    wanted.torch = true;
    wanted.zoomRatio = 2.0f;
    wanted.focusMode = CameraFocusMode::locked;
    wanted.whiteBalanceMode = CameraWhiteBalanceMode::locked;
    wanted.focusTriggerSerial = 7;
    require(!exposureChanged(held, wanted, true, false), "a change of the torch, the zoom, the focus or the white balance does too");
    require(exposureChanged(held, wanted, false, false), "a camera nothing was written to yet is written");
    require(exposureChanged(held, wanted, true, true), "and one the device's state of which is not known");
    for (int which = 0; which < 5; ++which) {
        CameraSettings other = held;
        switch (which) {
        case 0: other.exposureMode = CameraExposureMode::manual; break;
        case 1: other.exposureBiasStops = 1.0f; break;
        case 2: other.exposureNanoseconds = 5; break;
        case 3: other.iso = 400; break;
        default: other.aeRegion = CameraRegion {0.1f, 0.1f, 0.2f, 0.2f, 1}; break;
        }
        require(exposureChanged(held, other, true, false), "a change of the exposure's own settings is written");
    }
}


// A lock does not write the bias again, nor does a bias write the mode: the two are written apart.
void theModeAndTheBiasAreWrittenApart()
{
    const CameraSettings held;
    CameraSettings lock = held;
    lock.exposureMode = CameraExposureMode::locked;
    require(exposureModeChanged(held, lock, true, false) && !exposureBiasChanged(held, lock, true, false), "a lock is the mode's write alone");
    CameraSettings bias = held;
    bias.exposureBiasStops = -3.0f;
    require(!exposureModeChanged(held, bias, true, false) && exposureBiasChanged(held, bias, true, false), "a bias is the bias's write alone");
    require(exposureModeChanged(held, held, false, false) && exposureBiasChanged(held, held, false, false), "both are written to a camera written nothing yet");
    require(exposureModeChanged(held, held, true, true) && exposureBiasChanged(held, held, true, true), "and to one whose device state is not known");
    CameraSettings region = held;
    region.aeRegion = CameraRegion {0.1f, 0.1f, 0.2f, 0.2f, 1};
    require(exposureModeChanged(held, region, true, false) && !exposureBiasChanged(held, region, true, false), "the region goes with the mode");
}

void aTimeAgreesWithAFramesOwnStepOnlyWhereItIsTheSameStep()
{
    // 1/51 s in the attachment, the device's exact 19.747 ms: the same 1/N.
    require(exposureTimeAgrees(19'747'000, 19'607'843), "the exact time is the frame's step");
    // 40 ms is a 1/25 s; a device at 39.15 ms is a 1/26 s, which is another step.
    require(!exposureTimeAgrees(39'150'000, 40'000'000), "a neighbouring step is another exposure");
    require(exposureTimeAgrees(40'200'000, 40'000'000), "inside the step it is the same");
    // A time that is not a 1/N is the device's own whole nanoseconds.
    require(exposureTimeAgrees(23'001, 23'000) && exposureTimeAgrees(23'000, 23'001), "a nanosecond apart is the same");
    require(!exposureTimeAgrees(23'002, 23'000) && !exposureTimeAgrees(39'150'500, 39'150'000), "any other is another step");
    require(exposureTimeAgrees(666'991'000, 1'000'000'000), "the 1 s the attachment states is the device's 667 ms step");
    require(!exposureTimeAgrees(400'000'000, 1'000'000'000), "and a 2.5 s step is not");
    // From 250 ms on a time that is no 1/N, which the attachment states in decimals, is the device's within a percent.
    require(exposureTimeAgrees(299'980'000, 300'000'000) && exposureTimeAgrees(400'400'000, 400'000'000) &&
                exposureTimeAgrees(597'000'000, 600'000'000) && exposureTimeAgrees(807'000'000, 800'000'000),
            "a line time off a 0.3, 0.4, 0.6 or 0.8 s exposure is that exposure");
    require(!exposureTimeAgrees(304'000'000, 300'000'000) && !exposureTimeAgrees(500'000'000, 400'000'000), "more than a percent is another");
    require(!exposureTimeAgrees(249'000'000, 249'500'000), "and a shorter time that is no 1/N has to be the device's own");
    // A time over a second agrees within a percent.
    require(exposureTimeAgrees(1'505'000'000, 1'500'000'000) && !exposureTimeAgrees(1'530'000'000, 1'500'000'000), "over a second: a percent");
    require(!exposureTimeAgrees(0, 1000) && !exposureTimeAgrees(1000, 0), "no time agrees with nothing");
}

void aSensitivityAgreesWithinTheStepOfTheSeries()
{
    require(exposureSensitivityAgrees(56, 50) && exposureSensitivityAgrees(4654, 5000), "the exact sensitivity is the series' step");
    require(exposureSensitivityAgrees(50, 56) && exposureSensitivityAgrees(115, 100), "either way, up to the step");
    require(!exposureSensitivityAgrees(120, 100) && !exposureSensitivityAgrees(100, 120), "and not beyond it");
    require(!exposureSensitivityAgrees(100, 500) && !exposureSensitivityAgrees(0, 100) && !exposureSensitivityAgrees(100, 0), "another is not");
    require(exposureReadingStable({20'000'000, 100}, {20'200'000, 101}) && !exposureReadingStable({20'000'000, 100}, {20'800'000, 100}),
            "stable is within three percent in the time");
    require(!exposureReadingStable({20'000'000, 100}, {20'000'000, 104}), "and in the sensitivity");
    require(!exposureReadingStable({20'000'000, 100}, {20'400'000, 102}), "and in the two together, which a ramp that moves both moves by both");
    require(!exposureReadingStable({20'000'000, 100}, {20'800'000, 96}), "and in each, where one goes up as the other goes down");
    require(!exposureReadingStable({0, 100}, {0, 100}) && !exposureReadingStable({20'000'000, 0}, {20'000'000, 0}),
            "a reading not given is not a stable one");
}

void aReadingIsTheOneAskedWithinTheDevicesStep()
{
    require(exposureNearAsked(66'428'000, 65'000'000) && exposureNearAsked(65'000'000, 66'428'000), "a line time off the value written");
    require(exposureNearAsked(104, 100) && !exposureNearAsked(108, 100) && !exposureNearAsked(92, 100), "five percent, either way");
    require(!exposureNearAsked(0, 100) && !exposureNearAsked(100, 0), "none is no reading");
}

void aFrameStatesTheDevicesExactReadingWhereItAgreesWithItsOwnAttachment()
{
    // The attachment says 1/51 s at 500 (standard steps); the device is at 19.747 ms and 537.
    const auto shown = reconcileExposure({19'607'843, 500}, {19'747'000, 537});
    require(shown.nanoseconds == 19'747'000 && shown.iso == 537, "the exact reading replaces the standard step it rounds to");
    // A sensitivity of 56 is not stated as 50 and 4654 not as 5000.
    require(reconcileExposure({1'000'000, 50}, {1'000'000, 56}).iso == 56, "56 is stated as 56");
    require(reconcileExposure({1'000'000, 5000}, {1'000'000, 4654}).iso == 4654, "4654 is stated as 4654");
}

void aFrameThatTheDeviceHasLeftKeepsItsOwnAttachment()
{
    // The device has moved on to 66 ms and 100 since the frame (19.6 ms, 500) was taken.
    const auto shown = reconcileExposure({19'607'843, 500}, {66'428'000, 100});
    require(shown.nanoseconds == 19'607'843 && shown.iso == 500, "a reading that is not the frame's is not stated for it");
}

// One part of the reading that happens to agree is no reason to state the other from a later exposure.
void aPartThatAgreesDoesNotBorrowTheOneThatDoesNot()
{
    const auto time = reconcileExposure({19'607'843, 500}, {19'747'000, 200});
    require(time.nanoseconds == 19'607'843 && time.iso == 500, "the time agrees and the sensitivity does not: the attachment's both");
    const auto iso = reconcileExposure({19'607'843, 500}, {66'428'000, 500});
    require(iso.nanoseconds == 19'607'843 && iso.iso == 500, "the sensitivity agrees and the time does not: the attachment's both");
}

void aFrameWithNoAttachmentStatesTheDevicesReading()
{
    const auto shown = reconcileExposure({}, {20'000'000, 640});
    require(shown.nanoseconds == 20'000'000 && shown.iso == 640, "the device's reading is all there is");
    const auto half = reconcileExposure({19'607'843, 0}, {19'747'000, 537});
    require(half.nanoseconds == 19'747'000 && half.iso == 537, "a part not given is the device's, and the other follows where it agrees");
    const auto missing = reconcileExposure({0, 500}, {19'747'000, 537});
    require(missing.nanoseconds == 19'747'000 && missing.iso == 537, "the other way too");
    const auto left = reconcileExposure({19'607'843, 0}, {66'428'000, 100});
    require(left.nanoseconds == 19'607'843 && left.iso == 100, "a part not given is the device's even where the other is not");
    const auto time = reconcileExposure({0, 500}, {19'747'000, 200});
    require(time.nanoseconds == 19'747'000 && time.iso == 500, "and the time, where the sensitivity given is not the device's");
}

constexpr std::uint64_t second = 1'000'000'000ull;
constexpr std::uint64_t start = 10 * second;
constexpr std::uint64_t millisecond = 1'000'000ull;
// Readings 33 ms apart that make a run at rest (RestingRun: 100 ms of them).
constexpr unsigned restFrames = 4;

// A video frame whose attachment and the device's reading are the same, taken (and delivered) at `at`.
ExposureFrameInput frame(std::uint64_t at, ExposureReading reading, CameraExposureMode mode, bool adjusting = false,
                         std::uint64_t duration = 33'333'333)
{
    ExposureFrameInput in;
    in.captureNanoseconds = at;
    in.nowNanoseconds = at;
    in.attachment = in.device = reading;
    in.deviceMode = mode;
    in.deviceAdjusting = adjusting;
    in.frameDurationNanoseconds = duration;
    return in;
}

// A write of the exposure: the target begins and one call is made; the ticket of the call.
ExposureTracker::Ticket write(ExposureTracker& tracker, CameraExposureMode kind, std::uint64_t now,
                              std::optional<ExposureReading> asked = std::nullopt)
{
    tracker.begin(kind, now, asked);
    return tracker.call();
}

constexpr CameraExposureMode manual = CameraExposureMode::manual, locked = CameraExposureMode::locked, automatic = CameraExposureMode::continuousAuto;

void aCameraThatWroteNothingStatesTheDevice()
{
    ExposureTracker tracker;
    const ExposureReading reading {20'000'000, 640};
    auto shown = tracker.resolveFrame(frame(start, reading, automatic));
    require(shown.ae == CameraControlState::converged && shown.reading.nanoseconds == 20'000'000 && shown.reading.iso == 640, "nothing was written: nothing to wait for");
    require(tracker.resolveFrame(frame(start, reading, automatic, true)).ae == CameraControlState::searching, "a device adjusting is searching");
    require(tracker.resolveFrame(frame(start, reading, locked)).ae == CameraControlState::locked, "a device locked is locked");
    // A frame lasts as long as its exposure, and none of unknown length is given one.
    require(tracker.resolveFrame(frame(start, {66'428'000, 100}, automatic)).frameDurationNanoseconds == 66'428'000, "the frame lasts as long as its exposure");
    require(tracker.resolveFrame(frame(start, {10'000'000, 100}, automatic)).frameDurationNanoseconds == 33'333'333, "and no shorter than the rate it runs at");
    require(tracker.resolveFrame(frame(start, {10'000'000, 100}, automatic, false, 0)).frameDurationNanoseconds == 0, "a frame whose duration is unknown has none");
}

// Row 20: a manual exposure is the device's from the first frame at or after the sync time, and states the exposure asked.
void aManualExposureIsTheDevicesFromTheFrameItAppliesFrom()
{
    ExposureTracker tracker;
    const ExposureReading asked {65'000'000, 100}, before {19'607'843, 500};
    const auto ticket = write(tracker, manual, start, asked);
    auto shown = tracker.resolveFrame(frame(start + 10 * millisecond, before, manual));
    require(shown.ae == CameraControlState::searching && shown.reading.nanoseconds == 19'607'843 && shown.reading.iso == 500,
            "the call is not answered: the frame is of the old setting and states its own");
    // A part the old frame's attachment does not give is the device's.
    ExposureFrameInput partial = frame(start + 20 * millisecond, {20'000'000, 700}, manual);
    partial.attachment = {0, 500};
    shown = tracker.resolveFrame(partial);
    require(shown.reading.nanoseconds == 20'000'000 && shown.reading.iso == 500, "a part the attachment does not give is the device's");
    tracker.reached(ticket, start + 100 * millisecond);
    // A frame with no time cannot be placed against the sync time.
    ExposureFrameInput untimed = frame(start + 105 * millisecond, {66'428'000, 100}, manual);
    untimed.captureNanoseconds.reset();
    require(tracker.resolveFrame(untimed).ae == CameraControlState::searching, "a frame that cannot be placed is not converged");
    shown = tracker.resolveFrame(frame(start + 99 * millisecond, {66'428'000, 100}, manual));
    require(shown.ae == CameraControlState::searching && shown.reading.nanoseconds == 66'428'000,
            "a frame before the sync time is not stated as the exposure asked, whatever the device already says");
    shown = tracker.resolveFrame(frame(start + 100 * millisecond, {66'428'000, 100}, manual));
    require(shown.ae == CameraControlState::converged && shown.reading.nanoseconds == 65'000'000 && shown.reading.iso == 100,
            "the frame the change applies from is converged and states what the guest set");
    require(shown.frameDurationNanoseconds == 65'000'000, "a frame lasts as long as the exposure asked");
    shown = tracker.resolveFrame(frame(start + 133 * millisecond, {66'428'000, 100}, manual));
    require(shown.ae == CameraControlState::converged && shown.reading.nanoseconds == 65'000'000, "and so is every one after it");
    // The frames of a device that is not in the manual mode are its own.
    shown = tracker.resolveFrame(frame(start + 166 * millisecond, {66'428'000, 100}, automatic));
    require(shown.reading.nanoseconds == 66'428'000, "a device that is not holding the exposure states its own");
}

void aManualExposureIsStatedAsAskedWithinTheDevicesStep()
{
    ExposureTracker tracker;
    // 65 ms asked, the device's line times give 66.428 ms and its attachment 1/15 s; 56 asked, 56.2 held.
    const auto ticket = write(tracker, manual, start, ExposureReading {65'000'000, 56});
    tracker.reached(ticket, start + 50 * millisecond);
    ExposureFrameInput in = frame(start + 60 * millisecond, {66'428'000, 56}, manual);
    in.attachment = {66'666'666, 50};
    auto shown = tracker.resolveFrame(in);
    require(shown.reading.nanoseconds == 65'000'000 && shown.reading.iso == 56, "what the guest set is what it sees once the device holds it");
    // A frame still on its way (the device ramps through 39.5 ms) is stated as it was taken.
    in = frame(start + 70 * millisecond, {39'492'000, 278}, manual);
    in.attachment = {40'000'000, 250};
    shown = tracker.resolveFrame(in);
    require(shown.reading.nanoseconds == 39'492'000 && shown.reading.iso == 278, "a frame that has not reached the exposure is not stated as if it had");
    shown = tracker.resolveFrame(frame(start + 65 * millisecond, {66'428'000, 57}, manual));
    require(shown.reading.nanoseconds == 65'000'000 && shown.reading.iso == 56, "the sensitivity within the device's step is the one asked too");
    // Each part by itself: the time is there and the sensitivity is not yet.
    shown = tracker.resolveFrame(frame(start + 80 * millisecond, {66'428'000, 537}, manual));
    require(shown.reading.nanoseconds == 65'000'000 && shown.reading.iso == 537, "a part is stated as asked only when it is the one asked");
}

void everyCallOfATargetIsWaitedFor()
{
    ExposureTracker tracker;
    tracker.begin(manual, start, ExposureReading {20'000'000, 100});
    const auto first = tracker.call();
    const auto next = tracker.call();
    const ExposureReading reading {20'000'000, 100};
    tracker.reached(next, start + 200 * millisecond);
    require(tracker.resolveFrame(frame(start + 500 * millisecond, reading, manual)).ae == CameraControlState::searching, "one of two answered: still waiting");
    tracker.reached(first, start + 100 * millisecond);
    require(tracker.resolveFrame(frame(start + 150 * millisecond, reading, manual)).ae == CameraControlState::searching,
            "the later sync time counts, whichever answer came last");
    require(tracker.resolveFrame(frame(start + 200 * millisecond, reading, manual)).ae == CameraControlState::converged, "both answered");
}

void aRefusedCallWaitsForNothing()
{
    ExposureTracker tracker;
    const ExposureReading reading {20'000'000, 100};
    const auto ticket = write(tracker, manual, start, reading);
    tracker.reached(ticket, 0);
    auto shown = tracker.resolveFrame(frame(start + 1, {19'000'000, 90}, automatic));
    require(shown.ae == CameraControlState::converged && shown.reading.nanoseconds == 19'000'000, "a change the device refused leaves the frames the device's own");
    // One of two refused and the other answered: the answered one is the target's.
    tracker.begin(manual, start + second, reading);
    const auto refused = tracker.call(), answered = tracker.call();
    tracker.reached(refused, 0);
    require(tracker.resolveFrame(frame(start + second + 10 * millisecond, reading, manual)).ae == CameraControlState::searching, "the answered call is still waited for");
    tracker.reached(answered, start + second + 50 * millisecond);
    require(tracker.resolveFrame(frame(start + second + 40 * millisecond, reading, manual)).ae == CameraControlState::searching, "before its sync time");
    require(tracker.resolveFrame(frame(start + second + 50 * millisecond, reading, manual)).ae == CameraControlState::converged, "from it");
}

void anAnswerThatNoCallWaitsForCountsForNothing()
{
    ExposureTracker tracker;
    const ExposureReading reading {20'000'000, 100};
    tracker.begin(manual, start, reading);
    const auto first = tracker.call();
    const auto other = tracker.call();
    tracker.reached(first, start + 50 * millisecond);
    tracker.reached(first, start + 900 * millisecond);
    require(tracker.resolveFrame(frame(start + 700 * millisecond, reading, manual)).ae == CameraControlState::searching, "a second answer does not answer the other call");
    tracker.reached(other + 5, start + 900 * millisecond);
    require(tracker.resolveFrame(frame(start + 700 * millisecond, reading, manual)).ae == CameraControlState::searching, "nor does one for a call that was never made");
    tracker.reached(other, start + 60 * millisecond);
    require(tracker.resolveFrame(frame(start + 70 * millisecond, reading, manual)).ae == CameraControlState::converged, "the call's own does; nothing is left waiting");
    require(tracker.resolveFrame(frame(start + 40 * millisecond, reading, manual)).ae == CameraControlState::searching, "the earlier frames are the old setting's");
}

void everyWriteAnsweredLeavesNothingWaiting()
{
    ExposureTracker tracker;
    std::uint64_t now = start;
    const ExposureReading reading {20'000'000, 100};
    for (int pair = 0; pair < 1000; ++pair) {
        const auto ticket = write(tracker, manual, now, reading);
        require(tracker.resolveFrame(frame(now + 1, reading, manual)).ae == CameraControlState::searching, "a change written is waited for");
        tracker.reached(ticket, now + 20 * millisecond);
        require(tracker.resolveFrame(frame(now + 20 * millisecond, reading, manual)).ae == CameraControlState::converged, "and not once it is answered, however many came before");
        now += 50 * millisecond;
    }
}

void aHandlerThatNeverComesIsNotWaitedForBeyondTheBound()
{
    ExposureTracker tracker;
    const ExposureReading reading {20'000'000, 100};
    (void)write(tracker, manual, start, reading);
    const std::uint64_t wait = ExposureTracker::waitBound(reading.nanoseconds, 33'333'333);
    require(tracker.resolveFrame(frame(start + wait, reading, manual)).ae == CameraControlState::searching, "within the bound");
    require(tracker.resolveFrame(frame(start + wait + 1, reading, manual)).ae == CameraControlState::converged,
            "past it the frames are reported as they are");
}

void aWriteAfterAnUnansweredOneStartsAfresh()
{
    ExposureTracker tracker;
    const ExposureReading reading {20'000'000, 100};
    const auto lost = write(tracker, manual, start, reading);
    const std::uint64_t later = start + 5 * second;
    const auto next = write(tracker, manual, later, reading);
    require(tracker.resolveFrame(frame(later, reading, manual)).ae == CameraControlState::searching, "the new write is waited for");
    tracker.reached(next, later + 30 * millisecond);
    require(tracker.resolveFrame(frame(later + 30 * millisecond, reading, manual)).ae == CameraControlState::converged, "its own settles it, though the first was never answered");
    tracker.reached(lost, later + 900 * millisecond);
    require(tracker.resolveFrame(frame(later + 50 * millisecond, reading, manual)).ae == CameraControlState::converged,
            "the answer of the given-up write that comes late counts for nothing");
}

void whenAnOpenEndsNothingOfItIsWaitedForAndNoLateAnswerCounts()
{
    ExposureTracker tracker;
    const ExposureReading reading {20'000'000, 100};
    const auto ticket = write(tracker, manual, start, reading);
    tracker.reset();
    require(tracker.resolveFrame(frame(start, reading, automatic)).ae == CameraControlState::converged, "nothing is waited for after the reset");
    const auto again = write(tracker, manual, start + 100, reading);
    require(again != ticket, "the tickets go on counting");
    tracker.reached(ticket, start + 5 * second);
    require(tracker.resolveFrame(frame(start + 200, reading, manual)).ae == CameraControlState::searching, "the answer of the earlier open is not the new open's");
    tracker.reached(again, start + 200 * millisecond);
    require(tracker.resolveFrame(frame(start + 200 * millisecond, reading, manual)).ae == CameraControlState::converged, "its own is");

    // The same on a clock that has run less than the bound: the reset, not the age of the wait, ends the old one.
    ExposureTracker early;
    const auto before = write(early, manual, 100, reading);
    early.reset();
    const auto after = write(early, manual, 200, reading);
    early.reached(before, 1000);
    early.reached(after, 300);
    require(early.resolveFrame(frame(300, reading, manual)).ae == CameraControlState::converged,
            "an answer from before the reset does not wait for, or move, the new open's write");
}

void theThreadsOfTheFramesAndTheHandlerAgree()
{
    ExposureTracker tracker;
    constexpr int rounds = 2000;
    const ExposureReading reading {20'000'000, 100};
    std::mutex mutex;
    std::vector<ExposureTracker::Ticket> tickets;
    std::thread handler([&] {
        int answered = 0;
        while (answered < rounds) {
            ExposureTracker::Ticket ticket = 0;
            {
                std::lock_guard lock(mutex);
                if (!tickets.empty()) {
                    ticket = tickets.back();
                    tickets.pop_back();
                }
            }
            if (ticket == 0) continue;
            tracker.reached(ticket, start + std::uint64_t(answered));
            ++answered;
        }
    });
    for (int round = 0; round < rounds; ++round) {
        const auto ticket = write(tracker, manual, start, reading);
        {
            std::lock_guard lock(mutex);
            tickets.push_back(ticket);
        }
        (void)tracker.resolveFrame(frame(start + std::uint64_t(round), reading, manual));
        (void)tracker.resolvePhoto(frame(start + std::uint64_t(round), reading, manual));
    }
    handler.join();
    // Every write was answered once: nothing is left waiting, and a frame after the last sync time is settled.
    require(tracker.resolveFrame(frame(start + second, reading, manual)).ae == CameraControlState::converged, "the state is consistent after the threads end");
}

void anAutomaticExposureSettlesByStableFramesAfterTheChange()
{
    ExposureTracker tracker;
    const ExposureReading reading {20'000'000, 100};
    const auto ticket = write(tracker, automatic, start);
    tracker.reached(ticket, start + 100 * millisecond);
    require(tracker.resolveFrame(frame(start + 50 * millisecond, reading, automatic)).ae == CameraControlState::searching, "before the sync time");
    require(tracker.resolveFrame(frame(start + 100 * millisecond, reading, automatic, true)).ae == CameraControlState::searching, "adjusting");
    std::uint64_t at = start + 133 * millisecond;
    for (unsigned stable = 1; stable < restFrames; ++stable, at += 33 * millisecond)
        require(tracker.resolveFrame(frame(at, reading, automatic)).ae == CameraControlState::searching, "stable frames are counted");
    require(tracker.resolveFrame(frame(at, reading, automatic)).ae == CameraControlState::converged, "the run 100 ms long is converged");
    require(tracker.resolveFrame(frame(at + 33 * millisecond, reading, automatic)).ae == CameraControlState::converged, "and so is every one after it");
    require(tracker.resolveFrame(frame(at + 50 * millisecond, {20'000'000, 130}, automatic)).ae == CameraControlState::converged, "a step the device does not call an adjustment leaves it settled");
    // The device adjusting again is searching again, and settles again after as long a run.
    require(tracker.resolveFrame(frame(at + 66 * millisecond, reading, automatic, true)).ae == CameraControlState::searching, "adjusting again");
    require(tracker.resolveFrame(frame(at + 99 * millisecond, reading, automatic)).ae == CameraControlState::searching &&
                tracker.resolveFrame(frame(at + 132 * millisecond, reading, automatic)).ae == CameraControlState::searching &&
                tracker.resolveFrame(frame(at + 165 * millisecond, reading, automatic)).ae == CameraControlState::searching,
            "a shorter run is not enough");
    require(tracker.resolveFrame(frame(at + 198 * millisecond, reading, automatic)).ae == CameraControlState::converged, "the whole one is");
    // A reading that moves is not a settled one.
    ExposureTracker moving;
    const auto moved = write(moving, automatic, start);
    moving.reached(moved, start);
    for (int step = 0; step < 6; ++step)
        require(moving.resolveFrame(frame(start + std::uint64_t(step) * 33 * millisecond, {20'000'000, std::uint32_t(100 + 20 * step)}, automatic)).ae ==
                    CameraControlState::searching,
                "a reading that keeps moving is not settled");
}

void aWriteThatEndsTheBoundSettlesWhateverTheReadingsDo()
{
    ExposureTracker tracker;
    const auto ticket = write(tracker, automatic, start);
    tracker.reached(ticket, start + 10 * millisecond);
    for (int step = 0; step < 8; ++step)
        require(tracker.resolveFrame(frame(start + 20 * millisecond + std::uint64_t(step) * 33 * millisecond, {20'000'000, step % 2 ? 100u : 200u}, automatic)).ae ==
                    CameraControlState::searching,
                "a flickering scene is searching");
    const std::uint64_t wait = ExposureTracker::waitBound(0, 33'333'333);
    require(tracker.resolveFrame(frame(start + wait, {20'000'000, 100}, automatic)).ae == CameraControlState::searching, "it is waited for to the bound");
    require(tracker.resolveFrame(frame(start + wait + 1, {20'000'000, 100}, automatic)).ae == CameraControlState::converged,
            "and does not hold the state back for ever");
}

// R1: a frame from before the lock applies, or a photo, never seeds the exposure the lock holds.
void aLockLatchesTheFirstSettledFramesFromTheSyncTimeOn()
{
    ExposureTracker tracker;
    const auto ticket = write(tracker, locked, start);
    // The device's exact reading (10.04 ms at 207) of frames whose attachment states the series' steps (1/100 s at 200).
    const ExposureReading old {20'000'000, 400}, now {10'040'000, 207};
    const auto lockFrame = [&](std::uint64_t at) {
        ExposureFrameInput in = frame(at, now, locked);
        in.attachment = {10'000'000, 200};
        return in;
    };
    tracker.reached(ticket, start + 100 * millisecond);
    for (int step = 0; step < 5; ++step) {
        const auto shown = tracker.resolveFrame(frame(start + std::uint64_t(step) * 20 * millisecond, old, locked));
        require(shown.ae == CameraControlState::searching && shown.reading.iso == 400, "a frame of before the sync time is the old exposure's and latches nothing");
    }
    // A photo taken before the lock applies, or while it settles, latches nothing either.
    ExposureFrameInput photo = frame(start + 50 * millisecond, old, locked);
    require(tracker.resolvePhoto(photo).ae != CameraControlState::locked, "a photo from before the sync time is not the lock's");
    photo = lockFrame(start + 110 * millisecond);
    require(tracker.resolvePhoto(photo).ae == CameraControlState::searching, "nor one from while it settles");
    std::uint64_t at = start + 100 * millisecond;
    for (unsigned count = 1; count < restFrames; ++count, at += 33 * millisecond)
        require(tracker.resolveFrame(lockFrame(at)).ae == CameraControlState::searching, "a run of them 100 ms long latches it");
    const auto latched = tracker.resolveFrame(lockFrame(at));
    require(latched.ae == CameraControlState::locked && latched.reading.iso == 207 && latched.reading.nanoseconds == 10'040'000,
            "the device's exact exposure of the frames after the sync time");
    // The late photo of before the lock states what its own file says; one after it is the lock's.
    const auto late = tracker.resolvePhoto(frame(start + 50 * millisecond, old, locked));
    require(late.reading.iso == 400 && late.ae == CameraControlState::converged, "a photo taken before the lock applied states its own exposure");
    const auto after = tracker.resolvePhoto(frame(at + 33 * millisecond, {10'100'000, 230}, locked));
    require(after.ae == CameraControlState::locked && after.reading.iso == 207 && after.reading.nanoseconds == 10'040'000, "a photo after it is the held exposure");
}

// Row 21: a ramp that pauses for some frames is not a lock.
void aLockedRampWithShortPlateausIsNotLatchedUntilARunAgrees()
{
    ExposureTracker tracker;
    const auto ticket = write(tracker, locked, start);
    tracker.reached(ticket, start);
    std::uint64_t at = start;
    const std::uint32_t isos[] = {217, 217, 217, 99, 63, 63, 63};
    for (const auto iso : isos) {
        const auto shown = tracker.resolveFrame(frame(at += 33 * millisecond, {8'333'333, iso}, locked));
        require(shown.ae == CameraControlState::searching, "a plateau of three frames, under 100 ms of them, is not settled");
    }
    const auto settled = tracker.resolveFrame(frame(at += 33 * millisecond, {8'333'333, 63}, locked));
    require(settled.ae == CameraControlState::locked && settled.reading.iso == 63, "the fourth frame at the same exposure latches it");
}

void aLockedDeviceThatAdjustsStartsTheCountAgain()
{
    ExposureTracker tracker;
    const auto ticket = write(tracker, locked, start);
    tracker.reached(ticket, start);
    const ExposureReading reading {8'333'333, 100};
    std::uint64_t at = start;
    (void)tracker.resolveFrame(frame(at += 33 * millisecond, reading, locked));
    (void)tracker.resolveFrame(frame(at += 33 * millisecond, reading, locked));
    require(tracker.resolveFrame(frame(at += 33 * millisecond, reading, locked, true)).ae == CameraControlState::searching, "adjusting");
    require(tracker.resolveFrame(frame(at += 33 * millisecond, reading, locked)).ae == CameraControlState::searching, "one frame since");
    require(tracker.resolveFrame(frame(at += 33 * millisecond, reading, locked)).ae == CameraControlState::searching, "two frames since");
    require(tracker.resolveFrame(frame(at += 33 * millisecond, reading, locked)).ae == CameraControlState::searching, "three frames since");
    require(tracker.resolveFrame(frame(at += 33 * millisecond, reading, locked)).ae == CameraControlState::locked, "a run of 100 ms");
}

// Row 6: a lock once held stays for the life of its ticket.
void aLockOnceHeldStaysUntilTheNextWrite()
{
    ExposureTracker tracker;
    const auto ticket = write(tracker, locked, start);
    tracker.reached(ticket, start);
    std::uint64_t at = start;
    for (int step = 0; step < 4; ++step) (void)tracker.resolveFrame(frame(at += 33 * millisecond, {8'333'333, 100}, locked));
    auto held = tracker.resolveFrame(frame(at += 33 * millisecond, {8'333'333, 101}, locked));
    require(held.ae == CameraControlState::locked && held.reading.iso == 100, "the lock is held");
    // A dip of the device's reading (an output added, a sensor step) is the same lock's.
    held = tracker.resolveFrame(frame(at += 33 * millisecond, {8'333'333, 361}, locked));
    require(held.ae == CameraControlState::locked && held.reading.iso == 100, "a frame of a dip states the held exposure");
    held = tracker.resolveFrame(frame(at += 33 * millisecond, {8'333'333, 361}, locked, true));
    require(held.ae == CameraControlState::locked && held.reading.iso == 100, "and so does one while the device says it adjusts");
    require(tracker.resolvePhoto(frame(at += 33 * millisecond, {8'333'333, 361}, locked, true)).reading.iso == 100, "and a photo");
    // The next write of the exposure holds it afresh.
    const auto next = write(tracker, locked, at);
    tracker.reached(next, at + 10 * millisecond);
    at += 10 * millisecond;
    require(tracker.resolveFrame(frame(at, {8'333'333, 361}, locked)).ae == CameraControlState::searching, "a new lock is searching");
    for (int step = 0; step < 3; ++step) held = tracker.resolveFrame(frame(at += 33 * millisecond, {8'333'333, 361}, locked));
    require(held.ae == CameraControlState::locked && held.reading.iso == 361, "and holds what it settles at");
    // And the automatic mode again states the device's own.
    const auto automaticAgain = write(tracker, automatic, at);
    tracker.reached(automaticAgain, at + 10 * millisecond);
    at += 10 * millisecond;
    for (int step = 0; step < 10; ++step) held = tracker.resolveFrame(frame(at += 33 * millisecond, {8'333'333, 500}, automatic));
    require(held.ae == CameraControlState::converged && held.reading.iso == 500, "the lock does not outlive the write that ended it");
}

void aLockWhoseReadingNeverSettlesLatchesAtTheBound()
{
    ExposureTracker tracker;
    const auto ticket = write(tracker, locked, start);
    tracker.reached(ticket, start);
    for (int step = 0; step < 6; ++step)
        require(tracker.resolveFrame(frame(start + std::uint64_t(step) * 33 * millisecond, {8'333'333, step % 2 ? 100u : 300u}, locked)).ae == CameraControlState::searching,
                "a reading that flickers is searching");
    const std::uint64_t wait = ExposureTracker::waitBound(0, 33'333'333);
    require(tracker.resolveFrame(frame(start + wait, {8'333'333, 123}, locked)).ae == CameraControlState::searching, "within the bound");
    const auto held = tracker.resolveFrame(frame(start + wait + 1, {8'333'333, 123}, locked));
    require(held.ae == CameraControlState::locked && held.reading.iso == 123, "the bound ends the wait");
}

void aPhotoIsReadFromTheTargetItWasCapturedUnder()
{
    ExposureTracker tracker;
    const ExposureReading own {19'607'843, 500};
    // No target: the photo states its own exposure.
    require(tracker.resolvePhoto(frame(start, own, automatic)).reading.iso == 500, "no write: the photo's own");
    // The automatic exposure: the live reading is the preview's, not the photo's.
    auto ticket = write(tracker, automatic, start);
    tracker.reached(ticket, start + 10 * millisecond);
    ExposureFrameInput in = frame(start + 50 * millisecond, {66'428'000, 100}, automatic);
    in.attachment = own;
    require(tracker.resolvePhoto(in).ae == CameraControlState::searching, "the write is young, and no frame has settled it");
    in.nowNanoseconds = start + 3 * second;
    auto shown = tracker.resolvePhoto(in);
    require(shown.reading.nanoseconds == 19'607'843 && shown.reading.iso == 500 && shown.ae == CameraControlState::converged, "an automatic photo states its own exposure, not the preview's");
    in.deviceAdjusting = true;
    require(tracker.resolvePhoto(in).ae == CameraControlState::searching, "searching while the device adjusts");
    in.captureNanoseconds.reset();
    in.device = {19'747'000, 537};
    require(tracker.resolvePhoto(in).reading.nanoseconds == 19'607'843 && tracker.resolvePhoto(in).reading.iso == 500, "a photo with no time states its own");
    // A manual exposure: the device's exact reading where it still holds the exposure, the exposure asked within its step.
    ticket = write(tracker, manual, start + second, ExposureReading {65'000'000, 56});
    in = frame(start + second + 300 * millisecond, {66'428'000, 56}, manual);
    in.attachment = {66'666'666, 50};
    shown = tracker.resolvePhoto(in);
    require(shown.reading.nanoseconds == 66'666'666 && shown.reading.iso == 50, "a photo is the target's only once the write is answered in full");
    tracker.reached(ticket, start + second + 100 * millisecond);
    shown = tracker.resolvePhoto(in);
    require(shown.ae == CameraControlState::converged && shown.reading.nanoseconds == 65'000'000 && shown.reading.iso == 56, "the manual photo states what was asked");
    in.captureNanoseconds = start + second + 50 * millisecond;
    shown = tracker.resolvePhoto(in);
    require(shown.reading.nanoseconds == 66'666'666 && shown.reading.iso == 50, "a photo taken before the write applied is not the manual exposure's");
    // A write with a call still unanswered is no target of a photo yet.
    tracker.begin(manual, start + second + 400 * millisecond, ExposureReading {5'000'000, 100});
    const auto answered = tracker.call();
    (void)tracker.call();
    tracker.reached(answered, start + second + 410 * millisecond);
    in = frame(start + second + 500 * millisecond, {66'428'000, 56}, manual);
    in.attachment = {66'666'666, 50};
    shown = tracker.resolvePhoto(in);
    require(shown.reading.nanoseconds == 66'666'666 && shown.reading.iso == 50 && shown.ae == CameraControlState::converged,
            "a write answered in part is not the photo's, nor is the one before it: the photo states its own");
    tracker.reset();
    // The device has moved on to a later write: the photo keeps its own reading and snaps to what the target asked.
    ticket = write(tracker, manual, start + second, ExposureReading {65'000'000, 56});
    tracker.reached(ticket, start + second + 100 * millisecond);
    const auto later = write(tracker, manual, start + 2 * second, ExposureReading {10'000'000, 100});
    tracker.reached(later, start + 2 * second + 100 * millisecond);
    in = frame(start + second + 300 * millisecond, {66'428'000, 56}, manual);
    in.attachment = {66'666'666, 50};
    shown = tracker.resolvePhoto(in);
    require(shown.reading.nanoseconds == 65'000'000 && shown.reading.iso == 50, "the photo of the earlier write is of the earlier write, not of the device's reading now");
    // The device that no longer holds the manual exposure states nothing of it for the photo either.
    in = frame(start + 2 * second + 300 * millisecond, {10'040'000, 107}, automatic);
    in.attachment = {10'000'000, 100};
    shown = tracker.resolvePhoto(in);
    require(shown.reading.nanoseconds == 10'000'000 && shown.reading.iso == 100, "a device that left the manual mode states nothing for the photo");
}

// R3 of the review: an automatic JPEG of 40 ms at ISO 500, delivered while the preview is at 10 ms and ISO 550, is the
// JPEG's own exposure, with or without a write of the automatic mode before it.
void anAutomaticPhotoDuringAnotherPreviewKeepsItsOwnExposure()
{
    ExposureTracker tracker;
    ExposureFrameInput photo = frame(start + 500 * millisecond, {10'000'000, 550}, automatic);
    photo.attachment = {40'000'000, 500};
    auto shown = tracker.resolvePhoto(photo);
    require(shown.reading.nanoseconds == 40'000'000 && shown.reading.iso == 500, "no write: the JPEG's own");
    const auto ticket = write(tracker, automatic, start);
    tracker.reached(ticket, start + 10 * millisecond);
    shown = tracker.resolvePhoto(photo);
    require(shown.reading.nanoseconds == 40'000'000 && shown.reading.iso == 500, "an automatic write: the JPEG's own");
    // The same reading of a frame whose attachment is the JPEG's: the device agrees with neither part, so neither is borrowed.
    shown = tracker.resolveFrame(photo);
    require(shown.reading.nanoseconds == 40'000'000 && shown.reading.iso == 500, "and a frame with such an attachment keeps it");
    // One part that agrees (the sensitivity) does not borrow the other (the preview's 10 ms for the JPEG's 40 ms).
    photo.device = {10'000'000, 500};
    require(tracker.resolvePhoto(photo).reading.nanoseconds == 40'000'000 && tracker.resolveFrame(photo).reading.nanoseconds == 40'000'000,
            "a sensitivity that agrees does not carry the preview's time");
}

// R1 of the review: a sample queued from before the lock (10 ms at ISO 100), arriving after the lock was asked and while the
// device settles at 10.4 ms at ISO 100, is of the old setting. It seeds nothing, and when it arrives late it is still no part
// of what the lock holds.
void aSampleFromBeforeTheLockDoesNotSeedWhatTheLockHolds()
{
    ExposureTracker tracker;
    const auto ticket = write(tracker, locked, start);
    tracker.reached(ticket, start + 100 * millisecond);
    ExposureFrameInput queued = frame(start + 50 * millisecond, {10'400'000, 100}, locked);
    queued.attachment = {10'000'000, 100};
    std::uint64_t at = start + 100 * millisecond;
    ExposureDecision shown;
    for (unsigned count = 0; count < restFrames; ++count, at += 33 * millisecond) {
        // The queued sample comes first and again after each settled one: never settled, never the exposure the lock holds.
        shown = tracker.resolveFrame(queued);
        require(shown.ae == CameraControlState::searching && shown.reading.nanoseconds == 10'000'000,
                "the queued sample is of the old setting, with its own reading");
        ExposureFrameInput settled = frame(at, {10'400'000, 100}, locked);
        settled.attachment = {10'416'666, 100};  // 1/96 s, the step the device's 10.4 ms rounds to
        shown = tracker.resolveFrame(settled);
    }
    require(shown.ae == CameraControlState::locked && shown.reading.nanoseconds == 10'400'000, "the lock holds the exposure it settled at");
    shown = tracker.resolveFrame(queued);
    require(shown.ae == CameraControlState::searching && shown.reading.nanoseconds == 10'000'000, "a late queued sample is still no part of it");
    ExposureFrameInput later = frame(at, {10'400'000, 100}, locked);
    later.attachment = {10'416'666, 100};
    require(tracker.resolveFrame(later).reading.nanoseconds == 10'400'000, "and the next frame states what the lock holds");
}

void aPhotoLeavesTheSettleOfTheFramesAlone()
{
    ExposureTracker tracker;
    const auto ticket = write(tracker, locked, start);
    tracker.reached(ticket, start);
    const ExposureReading reading {8'333'333, 100};
    (void)tracker.resolveFrame(frame(start + 33 * millisecond, reading, locked));
    (void)tracker.resolveFrame(frame(start + 66 * millisecond, reading, locked));
    for (int photo = 0; photo < 20; ++photo) (void)tracker.resolvePhoto(frame(start + 70 * millisecond, {9'000'000, 300}, locked));
    (void)tracker.resolveFrame(frame(start + 99 * millisecond, reading, locked));
    const auto held = tracker.resolveFrame(frame(start + 132 * millisecond, reading, locked));
    require(held.ae == CameraControlState::locked && held.reading.iso == 100, "the photos seeded nothing and took no frame's place in the count");
}

// R5: a device whose frame duration is capped under the exposure asked holds a shorter exposure than the guest set.
void anExposureLongerThanTheFrameTheDeviceRunsIsNotStatedAsAsked()
{
    ExposureTracker tracker;
    const auto ticket = write(tracker, manual, start, ExposureReading {1'000'000'000, 100});
    tracker.reached(ticket, start);
    // The device holds the exposure asked within its steps: the guest sees the one it set.
    const auto before = tracker.resolveFrame(frame(start + 10, {1'010'000'000, 100}, manual));
    require(before.reading.nanoseconds == 1'000'000'000 && before.reading.iso == 100, "the exposure asked");
    tracker.frameDurationCapped(0);
    tracker.frameDurationCapped(2 * second);
    require(tracker.resolveFrame(frame(start + 20, {1'010'000'000, 100}, manual)).reading.nanoseconds == 1'000'000'000, "a cap that is no cap, or none given, changes nothing");
    tracker.frameDurationCapped(1'000'000'000);
    require(tracker.resolveFrame(frame(start + 25, {1'010'000'000, 100}, manual)).reading.nanoseconds == 1'000'000'000, "a frame as long as the exposure holds it");
    tracker.frameDurationCapped(66'666'666);
    const auto capped = tracker.resolveFrame(frame(start + 30, {66'428'000, 100}, manual));
    require(capped.reading.nanoseconds == 66'428'000 && capped.reading.iso == 100, "the time the device holds is stated, and the sensitivity is still the one asked");
    // The next write of the exposure is asked afresh.
    const auto next = write(tracker, manual, start + second, ExposureReading {10'000'000, 100});
    tracker.reached(next, start + second);
    require(tracker.resolveFrame(frame(start + second + 10, {10'100'000, 100}, manual)).reading.nanoseconds == 10'000'000, "the next write is asked afresh");
    // The automatic mode asked nothing.
    ExposureTracker idle;
    idle.frameDurationCapped(1);
    ExposureTracker automaticTarget;
    const auto auto_ = write(automaticTarget, automatic, start);
    automaticTarget.reached(auto_, start);
    automaticTarget.frameDurationCapped(1);
    require(automaticTarget.resolveFrame(frame(start + 10, {20'000'000, 100}, automatic)).reading.nanoseconds == 20'000'000, "no write of a manual exposure: nothing changes");
}

void aTargetThatIsNotTheLatestIsForgottenAfterTheOnesKept()
{
    ExposureTracker tracker;
    const ExposureReading reading {20'000'000, 100};
    std::vector<ExposureTracker::Ticket> tickets;
    for (std::size_t count = 0; count < 3 * ExposureTracker::targetsKept; ++count) tickets.push_back(write(tracker, manual, start + count, reading));
    for (const auto ticket : tickets) tracker.reached(ticket, start + 100 * millisecond);
    require(tracker.resolveFrame(frame(start + 100 * millisecond, reading, manual)).ae == CameraControlState::converged, "the latest target is answered whatever was forgotten");
}

// A frame taken at `capturedAt` and delivered at `deliveredAt`: the exposure's clock runs on while the frame is on its way.
ExposureFrameInput delivered(std::uint64_t capturedAt, std::uint64_t deliveredAt, ExposureReading reading, CameraExposureMode mode,
                             bool adjusting = false, std::uint64_t duration = 33'333'333)
{
    ExposureFrameInput in = frame(capturedAt, reading, mode, adjusting, duration);
    in.nowNanoseconds = deliveredAt;
    return in;
}

// M1 of the review of the exposure work: the wait for a write is one function of the exposure asked and the frame the device
// runs at, the same budget as the hold of the request that waits for the exposure.
void theWaitGrowsWithTheExposureAndTheFrameDuration()
{
    constexpr std::uint64_t bound = ExposureTracker::boundNanoseconds;
    require(ExposureTracker::waitBound(0, 0) == bound, "nothing to wait on: the bound");
    require(ExposureTracker::waitBound(second, 0) == bound + 2 * second, "a 1 s exposure: two more of its frames");
    require(ExposureTracker::waitBound(0, second) == bound + 2 * second, "a frame of 1 s: the same");
    require(ExposureTracker::waitBound(second, 500 * millisecond) == bound + 2 * second && ExposureTracker::waitBound(500 * millisecond, second) == bound + 2 * second,
            "the longer of the two");
    require(ExposureTracker::waitBound(0, 33'333'333) == bound + 66'666'666, "the frames of 30 fps");
    require(ExposureTracker::waitBound(10 * second, 0) == bound + 4 * second && ExposureTracker::waitBound(0, ~0ull) == bound + 4 * second,
            "no longer than two frames of two seconds, whatever is asked");
}

// The preview runs at 1 fps for a 1 s exposure, and the device applies the change two frames on, past the old bound of one
// second: a frame from before that sync time is of the old setting at any age, and is never stated as the exposure asked.
void aFrameFromBeforeTheSyncTimeIsNeverConvergedAtAnyAge()
{
    ExposureTracker tracker;
    const auto ticket = write(tracker, manual, start, ExposureReading {second, 104});
    tracker.reached(ticket, start + 2 * second);
    const ExposureReading old {second, 100};
    auto shown = tracker.resolveFrame(delivered(start + second, start + 1050 * millisecond, old, manual, false, second));
    require(shown.ae == CameraControlState::searching && shown.reading.nanoseconds == second && shown.reading.iso == 100,
            "a frame before the sync time, delivered after the old bound: still of the old setting, with its own reading");
    // However late it is delivered: beyond the whole wait the frame is still before the time the change applied.
    const std::uint64_t wait = ExposureTracker::waitBound(second, second);
    shown = tracker.resolveFrame(delivered(start + 1500 * millisecond, start + wait + 5 * second, old, manual, false, second));
    require(shown.ae == CameraControlState::searching && shown.reading.iso == 100, "and so is one that is delivered at any age");
    shown = tracker.resolveFrame(delivered(start + 2 * second - 1, start + wait + 6 * second, old, manual, false, second));
    require(shown.ae == CameraControlState::searching && shown.reading.iso == 100, "to the last nanosecond before it");
    // The frame the change applies from states what the guest set.
    shown = tracker.resolveFrame(delivered(start + 2 * second, start + 2050 * millisecond, old, manual, false, second));
    require(shown.ae == CameraControlState::converged && shown.reading.nanoseconds == second && shown.reading.iso == 104,
            "the frame at the sync time is converged and states the exposure asked");
    // The device's change was not answered yet at the old bound: the long exposure's write is still waited for.
    ExposureTracker pending;
    (void)write(pending, manual, start, ExposureReading {second, 104});
    shown = pending.resolveFrame(delivered(start + 50 * millisecond, start + 1060 * millisecond, {20'000'000, 500}, manual, false, second));
    require(shown.ae == CameraControlState::searching && shown.reading.nanoseconds == 20'000'000 && shown.reading.iso == 500,
            "a write not answered after a second is waited for while the exposure is a second long");
    shown = pending.resolveFrame(delivered(start + wait, start + wait, {second, 100}, manual, false, second));
    require(shown.ae == CameraControlState::searching, "to the end of its wait");
    shown = pending.resolveFrame(delivered(start + wait + 1, start + wait + 1, {second, 100}, manual, false, second));
    require(shown.ae == CameraControlState::converged && shown.reading.iso == 100, "and the device's reading after it: nothing was answered");
    // The wait is of the exposure asked even where the frames come at the rate of 30 fps.
    ExposureTracker brisk;
    (void)write(brisk, manual, start, ExposureReading {second, 104});
    require(brisk.resolveFrame(delivered(start + 2 * second, start + 2 * second, {20'000'000, 500}, manual)).ae == CameraControlState::searching,
            "a 1 s exposure is waited for for two of its seconds, whatever the frames' duration");
    require(brisk.resolveFrame(delivered(start + 3 * second + 1, start + 3 * second + 1, {20'000'000, 500}, manual)).ae == CameraControlState::converged,
            "and no longer");
}

void aLockDoesNotLatchAFrameFromBeforeItsSyncTimeAtAnyAge()
{
    ExposureTracker tracker;
    const auto ticket = write(tracker, locked, start);
    tracker.reached(ticket, start + 1500 * millisecond);
    // A frame taken at 0.5 s and delivered at 1.1 s, past the wait of 30 fps, is of the old setting: nothing is latched.
    auto shown = tracker.resolveFrame(delivered(start + 500 * millisecond, start + 1100 * millisecond, {10'000'000, 100}, locked));
    require(shown.ae == CameraControlState::searching && shown.reading.nanoseconds == 10'000'000 && shown.reading.iso == 100,
            "a frame before the sync time is searching, with its own reading");
    shown = tracker.resolveFrame(delivered(start + 1400 * millisecond, start + 6 * second, {10'000'000, 100}, locked));
    require(shown.ae == CameraControlState::searching, "and so is one delivered much later");
    // The first frame at the sync time on is the one the lock is latched from.
    shown = tracker.resolveFrame(delivered(start + 2 * second, start + 2010 * millisecond, {10'400'000, 200}, locked));
    require(shown.ae == CameraControlState::locked && shown.reading.nanoseconds == 10'400'000 && shown.reading.iso == 200,
            "the lock holds what the first frame from the sync time on shows, not the old frame");
    shown = tracker.resolveFrame(delivered(start + 2033 * millisecond, start + 2043 * millisecond, {12'000'000, 300}, locked));
    require(shown.ae == CameraControlState::locked && shown.reading.nanoseconds == 10'400'000 && shown.reading.iso == 200, "and holds it");
    // An automatic exposure is searching for a frame before its sync time at any age too.
    ExposureTracker idle;
    const auto next = write(idle, automatic, start);
    idle.reached(next, start + 3 * second);
    require(idle.resolveFrame(delivered(start + second, start + 9 * second, {20'000'000, 100}, automatic)).ae == CameraControlState::searching,
            "an automatic exposure the same");
}

// A write that is not answered at the end of its wait states what the device holds, not the exposure asked: nothing is
// known to have reached the device.
void aWaitThatEndsWithoutAnAnswerStatesNothingAsAsked()
{
    ExposureTracker tracker;
    (void)write(tracker, manual, start, ExposureReading {20'000'000, 104});
    const ExposureReading measured {20'000'000, 100};
    const std::uint64_t wait = ExposureTracker::waitBound(20'000'000, 33'333'333);
    require(tracker.resolveFrame(frame(start + wait, measured, manual)).ae == CameraControlState::searching, "within the wait");
    const auto shown = tracker.resolveFrame(frame(start + wait + 1, measured, manual));
    require(shown.ae == CameraControlState::converged && shown.reading.nanoseconds == 20'000'000 && shown.reading.iso == 100,
            "past it the frame is as the device holds it: the sensitivity asked was not written, as far as is known");
    // A write that was answered is the guest's, as the device's steps allow.
    ExposureTracker answered;
    const auto ticket = write(answered, manual, start, ExposureReading {20'000'000, 104});
    answered.reached(ticket, start + 10 * millisecond);
    require(answered.resolveFrame(frame(start + wait + 1, measured, manual)).reading.iso == 104, "an answered write states the exposure asked");
    // One of two calls that was answered and the other not is not answered in full.
    ExposureTracker partial;
    partial.begin(manual, start, ExposureReading {20'000'000, 104});
    const auto first = partial.call();
    (void)partial.call();
    partial.reached(first, start + 10 * millisecond);
    require(partial.resolveFrame(frame(start + wait + 1, measured, manual)).reading.iso == 100, "nor is a write answered in part");
    // Nor is one no call was made for: the device was told nothing of it, in the wait or past it.
    ExposureTracker untold;
    untold.begin(manual, start, ExposureReading {20'000'000, 104});
    require(untold.resolveFrame(frame(start + 10 * millisecond, measured, manual)).reading.iso == 100, "a write no call was made for states the device's");
    require(untold.resolveFrame(frame(start + wait + 1, measured, manual)).reading.iso == 100, "and so past the wait");
}

// M5 of the review: the photo of an exposure written after an earlier one that was locked never states the lock's values.
void aPhotoNeverTakesTheValuesOfAnOlderTargetOnceANewerOneWasWrittenBeforeIt()
{
    ExposureTracker tracker;
    const auto lock = write(tracker, locked, start);
    tracker.reached(lock, start + 100 * millisecond);
    for (unsigned count = 0; count < restFrames; ++count)
        (void)tracker.resolveFrame(frame(start + 100 * millisecond + count * 33 * millisecond, {20'000'000, 400}, locked));
    const auto lockedPhoto = [&](std::uint64_t at, ExposureReading own, ExposureReading device, CameraExposureMode mode) {
        ExposureFrameInput in = frame(at, device, mode);
        in.attachment = own;
        return tracker.resolvePhoto(in);
    };
    auto shown = lockedPhoto(start + 500 * millisecond, {20'416'666, 410}, {20'000'000, 400}, locked);
    require(shown.ae == CameraControlState::locked && shown.reading.nanoseconds == 20'000'000 && shown.reading.iso == 400, "the lock's photo is the lock's");
    // The lock is ended at 1 s, and the answer of the device never comes.
    (void)write(tracker, automatic, start + second);
    shown = lockedPhoto(start + 6 * second, {8'000'000, 100}, {8'000'000, 100}, automatic);
    require(shown.ae == CameraControlState::converged && shown.reading.nanoseconds == 8'000'000 && shown.reading.iso == 100,
            "five seconds after a write that was never answered the photo is the photo's own, not the old lock's");
    shown = lockedPhoto(start + second + 10 * millisecond, {8'000'000, 100}, {8'000'000, 100}, automatic);
    require(shown.ae == CameraControlState::searching && shown.reading.iso == 100, "and so is one just after the write, which is searching");
    // A manual exposure whose answer comes after the photo is delivered: the photo's own, not the lock's.
    (void)write(tracker, manual, start + 7 * second, ExposureReading {65'000'000, 56});
    shown = lockedPhoto(start + 7 * second + 200 * millisecond, {66'666'666, 50}, {66'428'000, 56}, manual);
    require(shown.ae == CameraControlState::converged && shown.reading.nanoseconds == 66'666'666 && shown.reading.iso == 50,
            "a photo taken after a manual write, before its answer, states its own exposure");
    // The photo taken after the write but before it applied is of the target in force (the lock), when the answer says so.
    ExposureTracker held;
    const auto first = write(held, locked, start);
    held.reached(first, start + 100 * millisecond);
    for (unsigned count = 0; count < restFrames; ++count)
        (void)held.resolveFrame(frame(start + 100 * millisecond + count * 33 * millisecond, {20'000'000, 400}, locked));
    const auto second_ = write(held, manual, start + second, ExposureReading {65'000'000, 56});
    held.reached(second_, start + 1500 * millisecond);
    ExposureFrameInput in = frame(start + 1200 * millisecond, {20'000'000, 400}, locked);
    in.attachment = {20'416'666, 410};
    shown = held.resolvePhoto(in);
    require(shown.ae == CameraControlState::locked && shown.reading.nanoseconds == 20'000'000 && shown.reading.iso == 400,
            "a write answered to apply after the photo was taken leaves the lock in force for it");
    in.captureNanoseconds = start + 1500 * millisecond;
    in.attachment = {66'666'666, 50};
    in.device = {66'428'000, 56};
    in.deviceMode = manual;
    shown = held.resolvePhoto(in);
    require(shown.reading.nanoseconds == 65'000'000 && shown.reading.iso == 56, "and the one taken at its sync time is the manual write's");
    // A write made after the photo was taken is no part of it, answered or not.
    const auto later = write(held, automatic, start + 3 * second);
    held.reached(later, start + 3 * second + 10 * millisecond);
    shown = held.resolvePhoto(in);
    require(shown.reading.nanoseconds == 65'000'000 && shown.reading.iso == 50, "a later write is no part of an earlier photo: the device's reading now is not its");
    (void)write(held, locked, start + 4 * second);
    shown = held.resolvePhoto(in);
    require(shown.reading.nanoseconds == 65'000'000 && shown.reading.iso == 50, "nor is one that was never answered");
}

// HM1 of the review: a time over a second agrees only within a percent, so that 2 s is not 1 s of a frame.
// An automatic exposure settled at 20 ms and ISO 400, and a write that locks it and moves it by `stops` (the lock and the bias
// are two calls of one target; the lock applies from `sync`, the bias at the first frame the device gives).
struct BiasedLock {
    ExposureTracker tracker;
    std::uint64_t at {start};
    ExposureReading settled {20'000'000, 400};
    std::uint64_t written {};

    // The preview has settled before the write: three frames of `settled` at the automatic mode.
    BiasedLock()
    {
        const auto ticket = write(tracker, automatic, start - 2 * second);
        tracker.reached(ticket, start - 2 * second + 10 * millisecond);
        for (int step = 0; step < 6; ++step) (void)tracker.resolveFrame(frame(start - second + std::uint64_t(step) * 33 * millisecond, settled, automatic));
    }

    void lock(double stops, std::uint64_t syncAfter = 100 * millisecond)
    {
        written = start;
        tracker.begin(locked, written);
        const auto mode = tracker.call(), bias = tracker.call();
        tracker.movesBy(stops);
        tracker.reached(mode, written + 10 * millisecond);
        tracker.reached(bias, written + syncAfter);
        at = written + syncAfter;
    }

    ExposureDecision next(ExposureReading reading)
    {
        const auto shown = tracker.resolveFrame(frame(at, reading, locked));
        at += 33 * millisecond;
        return shown;
    }
};

// A lock that comes with a bias is not latched at the exposure the preview had: the frames from the sync time on are still
// of it for a few frames, and the three that agree there are not a lock at the exposure the bias moves to.
void aLockWithABiasIsNotLatchedBeforeTheExposureHasMoved()
{
    BiasedLock lockedByBias;
    lockedByBias.lock(-1.0);
    for (int step = 0; step < 27; ++step)
        require(lockedByBias.next(lockedByBias.settled).ae == CameraControlState::searching, "frames still at the old exposure latch nothing");
    // The exposure goes down to half of it (one stop), as the device ramps; the ramp is not latched on its way.
    const std::uint32_t ramp[] = {380, 340, 300, 270, 240, 220};
    for (const auto iso : ramp)
        require(lockedByBias.next({20'000'000, iso}).ae == CameraControlState::searching, "a ramp on its way is searching");
    require(lockedByBias.next({20'000'000, 205}).ae == CameraControlState::searching, "the first frame at the exposure asked");
    require(lockedByBias.next({20'000'000, 202}).ae == CameraControlState::searching, "the second");
    require(lockedByBias.next({20'000'000, 201}).ae == CameraControlState::searching, "the third");
    const auto held = lockedByBias.next({20'000'000, 201});
    require(held.ae == CameraControlState::locked && held.reading.iso == 201, "100 ms of them latch the exposure the bias moved it to");
    require(lockedByBias.next({20'000'000, 400}).reading.iso == 201, "and the lock holds it");
}

// The device's own limits can leave the exposure short of where the bias moves it: readings that have stayed for a second
// are what the lock holds, and one that never stays is held at the end of the wait.
void aLockWhoseBiasTheDeviceCannotReachIsLatchedWhereItStays()
{
    // +2 stops of 20 ms and ISO 400, with a time and a sensitivity that stop at 33 ms and ISO 640 (1.4 stops).
    const ExposureReading limit {33'333'333, 640};
    BiasedLock stopped;
    stopped.lock(2.0);
    for (int step = 0; step < 31; ++step)
        require(stopped.next(limit).ae == CameraControlState::searching, "at the device's limit for less than a second, short of the exposure asked");
    const auto held = stopped.next(limit);
    require(held.ae == CameraControlState::locked && held.reading.iso == 640, "readings that have stayed a second latch");
    require(stopped.next({20'000'000, 400}).reading.iso == 640, "and the lock holds them");

    // A ramp that stops partway: the second is counted from where it stops.
    BiasedLock partway;
    partway.lock(2.0);
    for (const auto iso : {440u, 480u, 520u, 560u, 600u})
        require(partway.next({20'000'000, iso}).ae == CameraControlState::searching, "a ramp on its way");
    for (int step = 0; step < 31; ++step) require(partway.next(limit).ae == CameraControlState::searching, "stopped for less than a second");
    require(partway.next(limit).ae == CameraControlState::locked, "stopped for a second");

    // A device whose readings never stay is waited for longer than other writes: a phone ramps over seconds.
    BiasedLock wandering;
    wandering.lock(2.0);
    const std::uint64_t usual = ExposureTracker::waitBound(0, 33'333'333), wait = ExposureTracker::lockedMoveNanoseconds;
    require(wait == 3 * second && wait > usual, "longer than the wait of another write");
    const auto reads = [&](std::uint64_t at, std::uint32_t iso) {
        return wandering.tracker.resolveFrame(frame(wandering.written + at, {20'000'000, iso}, locked)).ae;
    };
    require(reads(100 * millisecond, 500) == CameraControlState::searching, "at the start");
    for (std::uint64_t at = 133 * millisecond; at <= wait; at += 33 * millisecond)
        require(reads(at, (at / (33 * millisecond)) % 2 != 0 ? 640 : 500) == CameraControlState::searching, "within the wait");
    require(reads(wait + 1, 640) == CameraControlState::locked, "the wait ends it, at what the device holds");
}

// A device that goes on adjusting ends the run of readings that stay short of the bias, as of those that are at rest: the
// second is counted again from where it stops.
void anAdjustingDeviceEndsTheRunOfReadingsThatStay()
{
    const ExposureReading limit {33'333'333, 640};
    BiasedLock late;
    late.lock(2.0);
    const auto reads = [&](bool adjusting) {
        const auto shown = late.tracker.resolveFrame(frame(late.at, limit, automatic, adjusting));
        late.at += 33 * millisecond;
        return shown.ae;
    };
    // The device has not taken the lock's mode yet: two frames begin a run, and then it adjusts for nearly a second.
    for (int step = 0; step < 2; ++step) require(reads(false) == CameraControlState::searching, "short of the exposure asked");
    for (int step = 0; step < 30; ++step) require(reads(true) == CameraControlState::searching, "adjusting");
    require(late.next(limit).ae == CameraControlState::searching, "the readings have not stayed a second since");
}

// What the bias moves from is the exposure of the last frames before the sync time, where the preview had not settled before
// the write, and none where nothing was seen: the lock is then latched as before.
void theExposureABiasMovesFromIsTheOneOfTheFramesBeforeTheSyncTime()
{
    ExposureTracker tracker;
    tracker.begin(locked, start);
    const auto ticket = tracker.call();
    tracker.movesBy(-1.0);
    tracker.reached(ticket, start + 200 * millisecond);
    // The frames of the preview from before the sync time: the exposure that moves.
    for (int step = 0; step < 4; ++step)
        require(tracker.resolveFrame(frame(start + std::uint64_t(step) * 40 * millisecond, {10'000'000, 800}, locked)).ae == CameraControlState::searching,
                "before the sync time");
    std::uint64_t at = start + 200 * millisecond;
    for (int step = 0; step < 3; ++step, at += 33 * millisecond)
        require(tracker.resolveFrame(frame(at, {10'000'000, 800}, locked)).ae == CameraControlState::searching, "at the exposure it moves from");
    for (int step = 0; step < 3; ++step, at += 33 * millisecond)
        require(tracker.resolveFrame(frame(at, {10'000'000, 400}, locked)).ae == CameraControlState::searching, "one stop on, three frames");
    const auto held = tracker.resolveFrame(frame(at, {10'000'000, 400}, locked));
    require(held.ae == CameraControlState::locked && held.reading.iso == 400, "100 ms there");
    // A bias with nothing seen before it has nothing to move from.
    ExposureTracker blind;
    blind.begin(locked, start);
    const auto call = blind.call();
    blind.movesBy(-1.0);
    blind.reached(call, start + 100 * millisecond);
    std::uint64_t later = start + 100 * millisecond;
    for (unsigned count = 1; count < restFrames; ++count, later += 33 * millisecond)
        require(blind.resolveFrame(frame(later, {10'000'000, 800}, locked)).ae == CameraControlState::searching, "counting");
    require(blind.resolveFrame(frame(later, {10'000'000, 800}, locked)).ae == CameraControlState::locked, "latched as a lock with no bias is");
}

// A bias too small to move the exposure, and a lock with none, wait for nothing but the frames.
void aBiasThatMovesNothingIsNotWaitedFor()
{
    BiasedLock small;
    small.lock(0.05);
    for (unsigned count = 1; count < restFrames; ++count)
        require(small.next(small.settled).ae == CameraControlState::searching, "counting");
    require(small.next(small.settled).ae == CameraControlState::locked, "latched by a run at the exposure that was");
    BiasedLock plain;
    plain.lock(0.0);
    for (unsigned count = 1; count < restFrames; ++count)
        require(plain.next(plain.settled).ae == CameraControlState::searching, "counting");
    require(plain.next(plain.settled).ae == CameraControlState::locked, "a lock without a bias is latched as it was");
    // Nor does the next lock of a bias that was written alone wait on the one before it.
    BiasedLock again;
    again.lock(-1.0);
    for (unsigned count = 0; count < 8; ++count) (void)again.next({20'000'000, 200});
    again.tracker.begin(locked, again.at);
    const auto ticket = again.tracker.call();
    again.tracker.reached(ticket, again.at + 10 * millisecond);
    again.at += 10 * millisecond;
    for (unsigned count = 1; count < restFrames; ++count)
        require(again.next({20'000'000, 200}).ae == CameraControlState::searching, "counting");
    require(again.next({20'000'000, 200}).ae == CameraControlState::locked, "a lock with no bias of its own is not held back by the earlier one");
}

// An automatic exposure that a bias moves is waited for by the device's own flag that it adjusts, as before: the readings
// that stay put for a run settle it.
void aBiasOfAnAutomaticExposureIsLeftToTheDevicesFlag()
{
    BiasedLock tracked;
    tracked.written = start;
    tracked.tracker.begin(automatic, start);
    const auto ticket = tracked.tracker.call();
    tracked.tracker.movesBy(-1.0);
    tracked.tracker.reached(ticket, start + 50 * millisecond);
    std::uint64_t at = start + 50 * millisecond;
    ExposureDecision shown;
    for (unsigned count = 0; count < restFrames + 7; ++count, at += 33 * millisecond)  // 200 ms are passed over
        shown = tracked.tracker.resolveFrame(frame(at, tracked.settled, automatic));
    require(shown.ae == CameraControlState::converged, "a run at rest settles it, as the device's flag stays out");
}

// What the backend does with the exposure for the settings the guest wrote, as the tracker sees it (the writes of
// apple/camera_capture.mm): the mode and the bias are written apart, a target begins for either, and the bias is answered later.
struct HostWrites {
    ExposureTracker tracker;
    CameraSettings held;
    ExposureTracker::Ticket bias {};
    bool begun {};  // the last apply began a target

    // How the preview was when the guest locked the exposure: it had settled at `reading` and the lock latched it, or it was
    // still adjusting (at `reading`) and nothing was latched or seen settled, or it had settled at another exposure long before.
    enum class Preview { settled, adjusting, stale };

    // A lock at `reading`, which the guest then moves by a bias.
    explicit HostWrites(ExposureReading reading, Preview preview = Preview::settled)
    {
        held.exposureMode = locked;
        if (preview == Preview::settled) {
            const auto ticket = write(tracker, locked, start);
            tracker.reached(ticket, start + 100 * millisecond);
            for (unsigned count = 0; count < 6; ++count)
                (void)tracker.resolveFrame(frame(start + 100 * millisecond + count * 33 * millisecond, reading, locked));
            return;
        }
        const auto ticket = write(tracker, automatic, start - 3 * second);
        tracker.reached(ticket, start - 3 * second + 10 * millisecond);
        if (preview == Preview::stale)
            for (unsigned count = 0; count < 6; ++count)
                (void)tracker.resolveFrame(frame(start - 2 * second + count * 33 * millisecond, {20'000'000, reading.iso * 2}, automatic));
        for (unsigned count = 0; count < 4; ++count)
            (void)tracker.resolveFrame(frame(start - second + count * 33 * millisecond, reading, automatic, true));
        const auto lock = write(tracker, locked, start - 100 * millisecond);
        tracker.reached(lock, start);
    }

    void apply(const CameraSettings& wanted, std::uint64_t now)
    {
        const bool mode = exposureModeChanged(held, wanted, true, false);
        const bool change = exposureBiasChanged(held, wanted, true, false);
        begun = mode || change;
        if (begun) tracker.begin(wanted.exposureMode, now);
        if (mode) tracker.reached(tracker.call(), now + 100 * millisecond);
        if (change) {
            tracker.movesBy(double(wanted.exposureBiasStops) - double(held.exposureBiasStops));
            bias = tracker.call();
        }
        held = wanted;
    }
};

// A region alone is where the device meters next, and a lock meters nothing: under a lock it is no write of the mode (which
// would begin a target afresh and lose the bias under way), and the settings the backend keeps hold it for the unlock.
void aRegionAloneUnderALockIsNoWriteAndIsKeptForTheUnlock()
{
    CameraSettings held;
    held.exposureMode = locked;
    CameraSettings region = held;
    region.aeRegion = CameraRegion {0.1f, 0.1f, 0.2f, 0.2f, 1};
    require(!exposureModeChanged(held, region, true, false) && !exposureBiasChanged(held, region, true, false) && !exposureChanged(held, region, true, false),
            "a region alone under a lock writes nothing");
    require(exposureModeChanged(held, region, false, false) && exposureModeChanged(held, region, true, true),
            "unless nothing was written yet, or the device's state is not known");
    CameraSettings moved = region;
    moved.aeRegion = CameraRegion {0.3f, 0.3f, 0.2f, 0.2f, 1};
    require(!exposureModeChanged(region, moved, true, false), "nor does a region that moves again");
    CameraSettings other = region;
    other.iso = 400;
    require(exposureModeChanged(region, other, true, false), "a value of the exposure that changes with it is written");
    CameraSettings unlocked = moved;
    unlocked.exposureMode = automatic;
    require(exposureModeChanged(moved, unlocked, true, false) && unlocked.aeRegion == moved.aeRegion, "the write that unlocks is of the mode, and carries the latest region");
    CameraSettings metering;
    CameraSettings meteringRegion = metering;
    meteringRegion.aeRegion = region.aeRegion;
    require(exposureModeChanged(metering, meteringRegion, true, false), "an automatic exposure takes a region as it did");
    metering.exposureMode = meteringRegion.exposureMode = manual;
    require(exposureModeChanged(metering, meteringRegion, true, false), "and a manual one");
}

// The planner sends the bias and then the region: the region does not begin a target that has no bias, and frames at the old
// exposure that come before the device's answer latch nothing.
void aRegionWrittenAfterABiasKeepsTheLockAndTheBias()
{
    HostWrites host({20'000'000, 400});
    const std::uint64_t at = start + second;
    CameraSettings biased = host.held;
    biased.exposureBiasStops = -1.0f;
    host.apply(biased, at);
    require(host.begun, "a bias is a target");
    CameraSettings tracked = biased;
    tracked.aeRegion = CameraRegion {0.25f, 0.25f, 0.5f, 0.5f, 500};
    host.apply(tracked, at + 3 * millisecond);
    require(!host.begun, "the region under the lock begins none");
    // The frames at the old exposure come before the device's answer (its sync time is at +250 ms): none of them is a lock.
    std::uint64_t when = at + 50 * millisecond;
    for (; when < at + 250 * millisecond; when += 33 * millisecond)
        require(host.tracker.resolveFrame(frame(when, {20'000'000, 400}, locked)).ae == CameraControlState::searching, "before the answer, at the old exposure");
    host.tracker.reached(host.bias, at + 250 * millisecond);
    for (unsigned count = 0; count < 3; ++count, when += 33 * millisecond)
        require(host.tracker.resolveFrame(frame(when, {20'000'000, 400}, locked)).ae == CameraControlState::searching, "after it, frames still at the old exposure");
    ExposureDecision shown;
    for (unsigned count = 0; count < restFrames; ++count, when += 33 * millisecond) {
        shown = host.tracker.resolveFrame(frame(when, {20'000'000, 200}, locked));
        require(count + 1 == restFrames || shown.ae == CameraControlState::searching, "moving to the exposure the bias asks");
    }
    require(shown.ae == CameraControlState::locked && shown.reading.iso == 200, "the lock is latched at the exposure of the bias");
    // A photo that was taken after the latch, with the file's own exposure, is the lock's.
    const auto photo = host.tracker.resolvePhoto(frame(when, {20'000'000, 200}, locked));
    require(photo.ae == CameraControlState::locked && photo.reading.iso == 200, "and so is a photo of it");
}

// Subject tracking moves the region at every other frame: the lock written with a bias is not written again by any of them, and
// the results reach LOCKED (an application that waits for it before it shoots does not wait for the tracking to end).
void aRegionThatMovesAtEveryOtherFrameDoesNotKeepTheLockSearching()
{
    HostWrites host({20'000'000, 400});
    const std::uint64_t at = start + second;
    CameraSettings biased = host.held;
    biased.exposureBiasStops = -1.0f;
    host.apply(biased, at);
    unsigned searching = 0, lockedFrames = 0;
    std::uint32_t last = 0;
    for (unsigned index = 0; index < 180; ++index) {
        const std::uint64_t when = at + 15 * millisecond + index * 33 * millisecond;
        if (index % 2 == 0) {
            CameraSettings tracked = host.held;
            tracked.aeRegion = CameraRegion {0.1f + 0.0005f * float(index), 0.25f, 0.5f, 0.5f, 500};
            host.apply(tracked, when - 12 * millisecond);
            require(!host.begun, "none of the region writes begins a target");
        }
        if (index == 7) host.tracker.reached(host.bias, at + 230 * millisecond);
        const auto shown = host.tracker.resolveFrame(frame(when, {20'000'000, when < at + 230 * millisecond ? 400u : 200u}, locked));
        if (shown.ae == CameraControlState::searching) ++searching;
        if (shown.ae == CameraControlState::locked) ++lockedFrames;
        last = shown.reading.iso;
        if (index >= 14) require(shown.ae == CameraControlState::locked && shown.reading.iso == 200, "latched, and held as the region goes on moving");
    }
    require(searching < 15 && lockedFrames > 165 && last == 200, "the results reach LOCKED while the region moves");
}

// The writes camera_capture.mm makes of an automatic exposure for the settings the guest wrote, and the preview's frames at
// 30 a second.
struct Metering {
    ExposureTracker tracker;
    CameraSettings held;
    bool applied {};
    std::uint64_t now {start};

    void apply(const CameraSettings& wanted)
    {
        const bool mode = exposureModeChanged(held, wanted, applied, false);
        const bool bias = exposureBiasChanged(held, wanted, applied, false);
        if ((mode || bias) && tracker.beginsSettling(held, wanted, applied, false, now)) {
            tracker.begin(wanted.exposureMode, now);
            tracker.reached(tracker.call(), now + 100 * millisecond);
        }
        held = wanted;
        applied = true;
    }

    void meter(float x)
    {
        CameraSettings wanted = held;
        wanted.aeRegion = CameraRegion {x, 0.4f, 0.2f, 0.2f, 500};
        apply(wanted);
    }

    bool converged(bool adjusting = false, ExposureReading reading = {10'000'000, 100})
    {
        const auto shown = tracker.resolveFrame(frame(now, reading, automatic, adjusting));
        now += 33 * millisecond;
        return shown.ae == CameraControlState::converged;
    }

    // How long the frames from here search, in milliseconds of frames.
    unsigned searchedFor()
    {
        unsigned taken = 0;
        while (taken < 5000 && !converged()) taken += 33;
        return taken;
    }

    // A camera whose exposure has been at rest at `x` for a while.
    explicit Metering(float x = 0.1f)
    {
        meter(x);
        for (unsigned count = 0; count < 60; ++count) (void)converged();
    }
};

// The time of one wait for a region: 100 ms until the device applies it, 200 ms passed over, 100 ms at rest.
constexpr unsigned oneWait = 429;

enum class Moves { jitter, jumps, drift };

struct Streamed {
    unsigned first {};  // milliseconds of frames searched before the first CONVERGED of the stream
    unsigned later {};  // the longest run of searching frames after it, in milliseconds
    unsigned waits {};  // the runs of searching frames
};

// Eight seconds of region writes, `interval` apart: a jitter of 2 % about one spot, jumps of 30 % between two, or a drift of
// 1 % a write (out and back).
Streamed stream(std::uint64_t interval, Moves moves)
{
    Metering metering;
    Streamed seen;
    std::uint64_t next = metering.now;
    const std::uint64_t end = metering.now + 8 * second;
    unsigned writes = 0, run = 0;
    bool converged = false;
    while (metering.now < end) {
        if (metering.now >= next) {
            ++writes;
            const unsigned step = writes % 120;
            metering.meter(moves == Moves::jitter  ? (writes % 2 ? 0.12f : 0.08f)
                           : moves == Moves::jumps ? (writes % 2 ? 0.4f : 0.1f)
                                                   : 0.1f + 0.01f * float(step <= 60 ? step : 120 - step));
            next += interval;
        }
        if (metering.converged()) {
            converged = true;
            run = 0;
        } else {
            if (run == 0) ++seen.waits;
            run += 33;
            if (converged) seen.later = std::max(seen.later, run);
            else seen.first += 33;
        }
    }
    require(converged, "the stream is seen CONVERGED");
    return seen;
}

// An application that follows a face or a subject writes its region many times a second. The exposure state is not held for
// as long as it goes on: the first two moves wait, and from then on one wait of the usual length begins every second and
// a half or so.
void regionsThatGoOnMovingDoNotKeepTheExposureSearching()
{
    for (const std::uint64_t interval : {400 * millisecond, 200 * millisecond, 66 * millisecond, 33 * millisecond})
        for (const Moves moves : {Moves::jitter, Moves::jumps, Moves::drift}) {
            const Streamed seen = stream(interval, moves);
            const unsigned gap = unsigned(interval / millisecond);
            require(seen.first >= oneWait && seen.first <= gap + oneWait + 33, "CONVERGED once the second move's wait is over");
            require(seen.later <= oneWait, "no later wait is longer than one");
            require(seen.waits >= 4 && seen.waits <= 8, "at most one wait a second and a half");
        }
}

// A device that goes on saying it adjusts, its readings at rest, and a scene that flickers, while the region goes on
// moving: the wait of the latest runs out, and the state says CONVERGED, as it does for a single write.
void aRunOfMovesDoesNotOutliveTheWait()
{
    for (const bool flicker : {false, true}) {
        Metering metering;
        std::uint64_t next = metering.now;
        const std::uint64_t end = metering.now + 8 * second;
        unsigned writes = 0, frames = 0, converged = 0;
        while (metering.now < end) {
            if (metering.now >= next) {
                metering.meter(++writes % 2 ? 0.12f : 0.08f);
                next += 200 * millisecond;
            }
            const ExposureReading reading {10'000'000, ++frames % 2 && flicker ? 400u : 100u};
            converged += metering.converged(!flicker, reading) ? 1 : 0;
        }
        require(converged >= 4, flicker ? "a flickering scene is seen CONVERGED" : "an adjusting device is seen CONVERGED");
    }
}

// Tap to focus is a region written on its own, after a pause: it waits, however near the last, and a second tap that comes at
// once waits too. A device that says it adjusts is searching whatever was written.
void aTapWaitsAsBefore()
{
    Metering metering;
    metering.meter(0.6f);
    require(metering.searchedFor() == oneWait, "a tap");
    const auto rest = [&] {
        for (unsigned count = 0; count < 30; ++count) (void)metering.converged();
    };
    rest();
    metering.meter(0.61f);
    require(metering.searchedFor() == oneWait, "a tap 1 % from the last");
    // The re-check's cases. A double tap far across the frame: the second is waited for, from its own write.
    rest();
    metering.meter(0.1f);
    for (unsigned count = 0; count < 10; ++count) require(!metering.converged(), "the first tap");
    metering.meter(0.8f);
    require(metering.searchedFor() == oneWait, "a second tap 330 ms after the first");
    // Two small moves, each after ten seconds of rest.
    for (const float x : {0.845f, 0.755f}) {
        for (unsigned count = 0; count < 300; ++count) (void)metering.converged();
        metering.meter(x);
        require(metering.searchedFor() == oneWait, "a small move after a rest");
    }
    // A bias written between two moves that follow at once: the move after it is waited for.
    rest();
    metering.meter(0.12f);
    for (unsigned count = 0; count < 4; ++count) (void)metering.converged();
    CameraSettings biased = metering.held;
    biased.exposureBiasStops = 1.0f;
    metering.apply(biased);
    for (unsigned count = 0; count < 3; ++count) (void)metering.converged();
    metering.meter(0.8f);
    require(metering.searchedFor() == oneWait, "a tap after a bias");
    // The third of a run begins no wait, and the device that adjusts for it is searching.
    rest();
    metering.meter(0.81f);
    for (unsigned count = 0; count < 3; ++count) (void)metering.converged();
    metering.meter(0.82f);
    require(metering.searchedFor() == oneWait, "the second of a run");
    metering.meter(0.83f);
    require(metering.converged(), "the third began no wait");
    for (unsigned count = 0; count < 15; ++count) require(!metering.converged(true), "the device adjusts for it: searching");
    require(metering.searchedFor() <= 132, "and CONVERGED once at rest, as after any adjustment of its own");
}

// Which region written alone begins no wait, at its limits: the third and later of a run, within a second and a half of
// the last wait.
void onlyALaterMoveOfARunBeginsNoWait()
{
    const auto at = [](float x) {
        CameraSettings settings;
        settings.aeRegion = CameraRegion {x, 0.3f, 0.2f, 0.2f, 500};
        return settings;
    };
    const CameraSettings there = at(0.3f), near = at(0.31f), far = at(0.7f);
    const auto region = [&](ExposureTracker& tracker, std::uint64_t when) { return tracker.beginsSettling(there, far, true, false, when); };
    ExposureTracker tracker;
    require(tracker.beginsSettling(CameraSettings {}, there, false, false, start), "the first write");
    const std::uint64_t when = start + 5 * second;
    require(region(tracker, when), "a move");
    require(region(tracker, when + 599 * millisecond), "a second that follows at once");
    require(!region(tracker, when + 1198 * millisecond), "the third, 599 ms after the second's wait");
    require(!region(tracker, when + 1598 * millisecond), "within the second and a half");
    require(!region(tracker, when + 2098 * millisecond), "a millisecond short of it");
    require(region(tracker, when + 2099 * millisecond), "a second and a half after the last wait");
    require(region(tracker, when + 2699 * millisecond), "600 ms of rest: a move of its own");
    require(region(tracker, when + 3298 * millisecond), "and the second of its run");
    require(!region(tracker, when + 3300 * millisecond), "and the third");
    require(!tracker.beginsSettling(there, near, true, false, when + 3301 * millisecond), "of any size");

    // Any other write of the exposure is waited for, and ends the run.
    const auto ends = [&](auto&& change, bool applied, bool force) {
        ExposureTracker run;
        require(run.beginsSettling(CameraSettings {}, there, false, false, start), "the first write");
        require(region(run, start + second) && region(run, start + second + millisecond), "two moves");
        require(!region(run, start + second + 2 * millisecond), "the third");
        CameraSettings wanted = near;
        change(wanted);
        require(run.beginsSettling(there, wanted, applied, force, start + second + 3 * millisecond), "waited for");
        require(region(run, start + second + 4 * millisecond) && region(run, start + second + 5 * millisecond), "two moves again");
        require(!region(run, start + second + 6 * millisecond), "and the third");
    };
    ends([](CameraSettings& wanted) { wanted.exposureBiasStops = 1.0f; }, true, false);
    ends([](CameraSettings& wanted) { wanted.exposureMode = locked; }, true, false);
    ends([](CameraSettings& wanted) { wanted.iso = 200; }, true, false);
    ends([](CameraSettings& wanted) { wanted.exposureNanoseconds = 1000; }, true, false);
    ends([](CameraSettings&) {}, true, true);
    ends([](CameraSettings&) {}, false, false);
    // A region under a manual exposure is no move of a run, and the unlock of a region held by a lock is a write of the mode.
    CameraSettings manualThere = there, manualFar = far;
    manualThere.exposureMode = manualFar.exposureMode = manual;
    CameraSettings lockedThere = there;
    lockedThere.exposureMode = locked;
    ExposureTracker other;
    require(other.beginsSettling(CameraSettings {}, there, false, false, start), "the first");
    require(region(other, start + second) && region(other, start + second + millisecond), "two moves");
    for (unsigned count = 2; count < 5; ++count)
        require(other.beginsSettling(manualThere, manualFar, true, false, start + second + count * millisecond), "a manual exposure");
    require(other.beginsSettling(lockedThere, far, true, false, start + second + 5 * millisecond), "the unlock");
    require(region(other, start + second + 6 * millisecond) && region(other, start + second + 7 * millisecond), "two moves after it");
    require(!region(other, start + second + 8 * millisecond), "and the third");
    other.reset();
    require(region(other, start + second + 9 * millisecond) && region(other, start + second + 10 * millisecond), "nothing outlives the open");
}

// A photo of an automatic exposure says SEARCHING while the preview does, and only then: the HAL ends a precapture on it.
void aPhotoSearchesWhileThePreviewDoes()
{
    const ExposureReading reading {10'000'000, 100};
    const auto photo = [&](const ExposureTracker& tracker, std::uint64_t now) {
        return tracker.resolvePhoto(frame(now, reading, automatic)).ae;
    };
    Metering still;
    require(photo(still.tracker, still.now) == CameraControlState::converged, "a preview at rest");
    still.meter(0.6f);
    require(photo(still.tracker, still.now) == CameraControlState::searching, "a tap, and a photo before the next frame");
    require(!still.converged(), "searching");
    require(photo(still.tracker, still.now) == CameraControlState::searching, "before the device applies the write");
    for (unsigned count = 0; count < 8; ++count) (void)still.converged();
    require(photo(still.tracker, still.now) == CameraControlState::searching, "applied, and not yet at rest");
    (void)still.searchedFor();
    require(photo(still.tracker, still.now) == CameraControlState::converged, "at rest again");
    for (unsigned count = 0; count < 30; ++count) (void)still.converged();
    still.meter(0.1f);
    for (unsigned count = 0; count < 60; ++count) (void)still.converged();
    (void)still.converged(true);
    const std::uint64_t last = still.now - 33 * millisecond;
    require(photo(still.tracker, last + second) == CameraControlState::searching, "the preview's word holds a second");
    require(photo(still.tracker, last + second + 1) == CameraControlState::converged, "a preview that stopped says nothing");
    still.tracker.videoStarts(start);
    require(photo(still.tracker, still.now) == CameraControlState::converged, "nor does the one before a new video");
    (void)still.converged(true);
    still.tracker.reset();
    require(photo(still.tracker, still.now) == CameraControlState::converged, "nor one of an open that ended");
    // With no frame at all (a camera with no video), an automatic exposure that was written is searching for as long as a
    // frame would wait for it.
    ExposureTracker alone;
    const auto written = write(alone, automatic, start, reading);
    require(photo(alone, start) == CameraControlState::searching, "written, and no frame");
    alone.reached(written, start + 100 * millisecond);
    const std::uint64_t bound = ExposureTracker::waitBound(0, 33'333'333);
    require(photo(alone, start + bound) == CameraControlState::searching, "to the wait's bound");
    require(photo(alone, start + bound + 1) == CameraControlState::converged, "and no longer");
    // A held frame is not the preview's word, and a manual exposure's photo is converged whatever the preview does.
    ExposureTracker tracker;
    const auto held = write(tracker, manual, start, reading);
    tracker.videoStarts(start);
    require(tracker.resolveFrame(frame(start, reading, automatic)).held, "held, unanswered");
    require(photo(tracker, start) == CameraControlState::converged, "nothing was shown");
    tracker.reached(held, start);
    (void)tracker.resolveFrame(frame(start + 33 * millisecond, reading, manual));
    const auto asked = tracker.resolvePhoto(frame(start + 66 * millisecond, reading, manual));
    require(asked.ae == CameraControlState::converged, "manual");
}

// What the bias moves from is the newest frame strictly before the sync time, whether the frames come before the device's
// answer, after it, or some of them on each side of it.
void framesBeforeTheBiasAnswerAreTheExposureItMovesFrom()
{
    // `framesBeforeAnswer`: how many of the frames after the sync time come before the answer.
    for (const auto preview : {HostWrites::Preview::settled, HostWrites::Preview::adjusting, HostWrites::Preview::stale})
    for (unsigned answerAfter : {0u, 1u, 2u, 12u}) {
        HostWrites host({20'000'000, 400}, preview);
        const std::uint64_t at = start + second;
        CameraSettings biased = host.held;
        biased.exposureBiasStops = -1.0f;
        host.apply(biased, at);
        const std::uint64_t sync = at + 250 * millisecond;
        std::uint64_t when = at + 50 * millisecond;
        // The frames before the sync time, with the answer coming first (`answerAfter` is 0 and the answer is at once) or later.
        if (answerAfter == 0) host.tracker.reached(host.bias, sync);
        for (; when < sync; when += 33 * millisecond)
            require(host.tracker.resolveFrame(frame(when, {20'000'000, 400}, locked)).ae == CameraControlState::searching, "before the sync time");
        // After it the device's exposure lags for two frames, which latch nothing (they are the exposure that it moves from).
        const std::uint32_t lag[] = {400, 400, 200, 200, 200, 200, 200, 200, 200, 200, 200, 200, 200, 200, 200, 200};
        ExposureDecision shown;
        unsigned lockedAt = 0;
        for (unsigned index = 0; index < std::size(lag); ++index, when += 33 * millisecond) {
            if (answerAfter != 0 && index == answerAfter) host.tracker.reached(host.bias, sync);
            shown = host.tracker.resolveFrame(frame(when, {20'000'000, lag[index]}, locked));
            if (shown.ae == CameraControlState::locked && lockedAt == 0) lockedAt = index + 1;
            if (index < 4) require(shown.ae == CameraControlState::searching, "the lag, the ramp: not a lock");
        }
        // With the answer after n frames the frames that came before it are not counted; the lock is latched by the run
        // at the exposure the bias moved it to once the answer is in, and never by the old exposure.
        const unsigned firstAnswered = std::max(2u, answerAfter);
        require(lockedAt == firstAnswered + restFrames && shown.ae == CameraControlState::locked && shown.reading.iso == 200,
                "the lock is at the exposure the bias moved it to, a run after the answer");
    }
}

// A frame that its own attachment states in a standard step (ISO 50 for the device's 56) does not replace the device's exact
// reading as the exposure the bias moves from: the frame's step is a sixth of a stop off, and the wait that follows from it
// is the whole bound.
void aStandardStepOfAFrameDoesNotReplaceAnExactBaseline()
{
    const auto taken = [](std::uint64_t at, std::uint64_t delivered, std::uint32_t attachmentIso, std::uint32_t deviceIso, CameraExposureMode mode,
                          bool adjusting = false) {
        ExposureFrameInput in;
        in.captureNanoseconds = start + at * millisecond;
        in.nowNanoseconds = start + delivered * millisecond;
        in.attachment = {20'000'000, attachmentIso};
        in.device = {20'000'000, deviceIso};
        in.deviceMode = mode;
        in.deviceAdjusting = adjusting;
        in.frameDurationNanoseconds = 33'333'333;
        return in;
    };
    // The frames before the sync time that were delivered before it state the device's exact reading; where none was (the
    // answer came first), the preview that settled before the write has it. Where neither, the attachment's step is all there is.
    for (const auto [exactFramesBefore, settledBefore] : {std::pair {true, true}, std::pair {false, true}, std::pair {true, false}}) {
        ExposureTracker tracker;
        // The preview is at ISO 56 (the attachments say 50), delivered 40 ms after they were taken: settled, or still adjusting.
        for (std::uint64_t at = 379; at <= 544; at += 33) (void)tracker.resolveFrame(taken(at, at + 40, 50, 56, automatic, !settledBefore));
        tracker.begin(locked, start + 600 * millisecond);
        const auto ticket = tracker.call();
        tracker.movesBy(1.0);
        // The device applies the bias from 709 ms: the frames taken before it carry the attachment of the old exposure, and
        // are delivered after the device has moved (the attachments are 50, the device 112, which are no one exposure).
        const std::uint64_t sync = 709;
        if (!exactFramesBefore) tracker.reached(ticket, start + sync * millisecond);
        for (std::uint64_t at = 577; at < sync; at += 33) {
            const std::uint64_t delivered = at + 40;
            const bool moved = !exactFramesBefore || delivered >= sync;
            (void)tracker.resolveFrame(taken(at, exactFramesBefore ? delivered : sync + 50, 50, moved ? 112 : 56, locked));
        }
        if (exactFramesBefore) tracker.reached(ticket, start + sync * millisecond);
        unsigned lockedAt = 0;
        ExposureDecision shown;
        for (std::uint64_t at = sync; at < sync + 33 * 12; at += 33) {
            shown = tracker.resolveFrame(taken(at, at + 40, 100, 112, locked));
            if (shown.ae == CameraControlState::locked) {
                lockedAt = unsigned(at + 40 - 600);
                break;
            }
        }
        require(lockedAt != 0 && lockedAt < 300 && shown.reading.iso == 112 && shown.reading.nanoseconds == 20'000'000,
                "the lock is latched a few frames after the sync time, at the exposure the bias moved it to, not at the bound");
    }
}

// A frame that was taken before the sync time but delivered after the device has moved carries the device's reading of the new
// exposure, and that reading (a few percent of the old one, where a bias is small) is not the exposure the bias moves from.
void aReadingTheDeviceTookAfterTheChangeIsNotWhatTheBiasMovesFrom()
{
    HostWrites host({20'000'000, 400});
    const std::uint64_t at = start + second;
    CameraSettings biased = host.held;
    biased.exposureBiasStops = -0.18f;  // ISO 400 to 353: within the step the device's reading agrees with the attachment's
    host.apply(biased, at);
    const std::uint64_t sync = at + 250 * millisecond;
    std::uint64_t when = at + 50 * millisecond;
    for (; when < sync - 33 * millisecond; when += 33 * millisecond)
        (void)host.tracker.resolveFrame(frame(when, {20'000'000, 400}, locked));
    host.tracker.reached(host.bias, sync);
    // The last frame before the sync time, delivered after it: its own attachment says 400, the device already says 353.
    ExposureFrameInput late = frame(when, {20'000'000, 400}, locked);
    late.nowNanoseconds = sync + 40 * millisecond;
    late.device = {20'000'000, 353};
    require(host.tracker.resolveFrame(late).ae == CameraControlState::searching, "a frame from before the sync time");
    when = sync;
    ExposureDecision shown;
    unsigned lockedAt = 0;
    for (unsigned index = 1; index <= 6; ++index, when += 33 * millisecond) {
        shown = host.tracker.resolveFrame(frame(when, {20'000'000, 353}, locked));
        if (shown.ae == CameraControlState::locked && lockedAt == 0) lockedAt = index;
    }
    require(lockedAt == restFrames && shown.reading.iso == 353, "the lock is latched from the exposure that moved, a run on");
}

// A frame from before the sync time that comes after the first of the frames from after it is no part of the choice of the
// exposure the bias moves from: that was made, and the frames go on from it.
void aFrameThatComesLateIsNoPartOfTheChoiceOfWhatTheBiasMovesFrom()
{
    HostWrites host({20'000'000, 400});
    const std::uint64_t at = start + second;
    CameraSettings biased = host.held;
    biased.exposureBiasStops = -1.0f;
    host.apply(biased, at);
    const std::uint64_t sync = at + 250 * millisecond;
    std::uint64_t when = at + 50 * millisecond;
    for (; when < sync; when += 33 * millisecond)
        (void)host.tracker.resolveFrame(frame(when, {20'000'000, 400}, locked));
    host.tracker.reached(host.bias, sync);
    require(host.tracker.resolveFrame(frame(when, {20'000'000, 400}, locked)).ae == CameraControlState::searching, "the first frame after the sync time");
    when += 33 * millisecond;
    require(host.tracker.resolveFrame(frame(sync - 10 * millisecond, {20'000'000, 100}, locked)).ae == CameraControlState::searching, "a late frame");
    ExposureDecision shown;
    for (unsigned count = 0; count < restFrames; ++count, when += 33 * millisecond)
        shown = host.tracker.resolveFrame(frame(when, {20'000'000, 200}, locked));
    require(shown.ae == CameraControlState::locked && shown.reading.iso == 200, "the lock is at the exposure the bias moved it to");
}

// The still of the compensation test is taken while the preview ramps: the lock is latched from frames taken after it, and a
// photo from before the latch that states another exposure is not stated as the held one.
void aPhotoTakenBeforeTheLockWasLatchedStatesItsOwnExposure()
{
    ExposureTracker tracker;
    const auto ticket = write(tracker, locked, start);
    tracker.reached(ticket, start + 100 * millisecond);
    const ExposureReading held {8'333'333, 100};
    for (unsigned count = 0; count < restFrames; ++count)
        (void)tracker.resolveFrame(frame(start + 100 * millisecond + count * 33 * millisecond, held, locked));
    const std::uint64_t latchedAt = start + 100 * millisecond + (restFrames - 1) * 33 * millisecond;
    // Taken after the sync time, before the latch, with an exposure that is not the held one.
    ExposureFrameInput photo = frame(start + 120 * millisecond, {8'333'333, 300}, locked);
    auto shown = tracker.resolvePhoto(photo);
    require(shown.ae == CameraControlState::searching && shown.reading.iso == 300 && shown.reading.nanoseconds == 8'333'333,
            "a photo from before the latch states its own exposure, searching");
    // The same photo whose own file states the exposure that is held: the held exposure, as the device states it.
    photo = frame(start + 120 * millisecond, {8'333'333, 103}, locked);
    photo.attachment = {8'333'333, 100};
    shown = tracker.resolvePhoto(photo);
    require(shown.ae == CameraControlState::locked && shown.reading.iso == 100, "where its own file agrees with it, it is the lock's");
    photo = frame(start + 120 * millisecond, {8'333'333, 100}, locked);
    photo.attachment = {8'333'333, 0};
    require(tracker.resolvePhoto(photo).ae == CameraControlState::locked, "a part the file does not state is not held against it");
    // Taken at the frame that latched it, or after it: the lock's, as the exposure the device holds.
    shown = tracker.resolvePhoto(frame(latchedAt, {8'333'333, 300}, locked));
    require(shown.ae == CameraControlState::locked && shown.reading.iso == 100, "a photo from the frame that latched it is the lock's");
    shown = tracker.resolvePhoto(frame(latchedAt + 33 * millisecond, {8'333'333, 300}, locked));
    require(shown.ae == CameraControlState::locked && shown.reading.iso == 100, "and so is one after it");
    // A photo from before the sync time is no part of it, as before.
    require(tracker.resolvePhoto(frame(start + 50 * millisecond, {8'333'333, 300}, locked)).ae != CameraControlState::locked, "one from before the sync time");
}

// A device that goes on saying it adjusts its exposure while nothing moves: searching to the end of the wait from where the
// run began, converged after it where the readings are at rest, and searching again where they are not.
void anExposureTheDeviceKeepsAdjustingSettlesAtTheBoundWhereTheReadingsAreAtRest()
{
    ExposureTracker tracker;
    const auto ticket = write(tracker, automatic, start);
    tracker.reached(ticket, start + 10 * millisecond);
    const std::uint64_t wait = ExposureTracker::waitBound(0, 33'333'333);
    std::uint64_t at = start + 20 * millisecond;
    const ExposureReading reading {20'000'000, 100};
    for (; at <= start + 20 * millisecond + wait; at += 33 * millisecond)
        require(tracker.resolveFrame(frame(at, reading, automatic, true)).ae == CameraControlState::searching, "adjusting within the wait");
    ExposureDecision shown;
    for (unsigned count = 0; count < restFrames; ++count, at += 33 * millisecond)
        shown = tracker.resolveFrame(frame(at, reading, automatic, true));
    require(shown.ae == CameraControlState::converged, "past it, with the readings at rest for a run");
    require(tracker.resolveFrame(frame(at, reading, automatic, true)).ae == CameraControlState::converged, "and so it stays");
    // A reading that moves is searching, whatever the wait.
    require(tracker.resolveFrame(frame(at + 33 * millisecond, {20'000'000, 160}, automatic, true)).ae == CameraControlState::searching, "a move");
    // The device ends its adjusting, and the next write's wait is counted from the write.
    require(tracker.resolveFrame(frame(at + 66 * millisecond, {20'000'000, 160}, automatic)).ae != CameraControlState::inactive, "the end of the run");
    ExposureTracker flicker;
    const auto next = write(flicker, automatic, start);
    flicker.reached(next, start);
    for (std::uint64_t when = start + 33 * millisecond; when < start + 3 * second; when += 33 * millisecond)
        require(flicker.resolveFrame(frame(when, {20'000'000, (when / (33 * millisecond)) % 2 ? 100u : 130u}, automatic, true)).ae == CameraControlState::searching,
                "a reading that never rests is searching for as long as the device adjusts");
}

// The run is the device's, counted from the first frame it said it adjusts: an exposure written long ago is not converged the
// moment the scene changes.
void aDeviceThatAdjustsLongAfterTheWriteIsSearchingForTheWait()
{
    ExposureTracker tracker;
    const auto ticket = write(tracker, automatic, start);
    tracker.reached(ticket, start + 10 * millisecond);
    const ExposureReading reading {20'000'000, 100};
    std::uint64_t at = start + 20 * millisecond;
    for (int step = 0; step < 4; ++step, at += 33 * millisecond) (void)tracker.resolveFrame(frame(at, reading, automatic));
    at = start + 20 * second;
    for (int step = 0; step < 6; ++step, at += 33 * millisecond)
        require(tracker.resolveFrame(frame(at, reading, automatic, true)).ae == CameraControlState::searching, "adjusting again, long after the write");
    // The same with no write at all: the device's flag is waited for to the bound, and no longer.
    ExposureTracker bare;
    std::uint64_t now = start;
    for (; now < start + ExposureTracker::waitBound(0, 33'333'333); now += 33 * millisecond)
        require(bare.resolveFrame(frame(now, reading, automatic, true)).ae == CameraControlState::searching, "no write: the device's flag");
    ExposureDecision shown;
    for (unsigned count = 0; count < restFrames; ++count, now += 33 * millisecond)
        shown = bare.resolveFrame(frame(now, reading, automatic, true));
    require(shown.ae == CameraControlState::converged, "and no longer than the bound");
    require(bare.resolveFrame(frame(now, reading, automatic)).ae == CameraControlState::converged, "and the end of the flag");
}

// The white balance the device reports follows the same rule: its flag is waited for to the bound, and it has converged
// past it where its gains stay put; a lock is a lock.
void aWhiteBalanceTheDeviceKeepsAdjustingSettlesAtTheBoundWhereTheGainsAreAtRest()
{
    WhiteBalanceWatch watch;
    const std::array<float, 3> gains {1.8f, 1.0f, 1.5f};
    constexpr std::uint64_t frameTime = 33'333'333;
    const std::uint64_t wait = ExposureTracker::waitBound(0, frameTime);
    require(watch.resolve(false, false, gains, start, frameTime) == CameraControlState::converged, "not adjusting");
    require(watch.resolve(false, true, gains, start, frameTime) == CameraControlState::locked, "a lock");
    std::uint64_t at = start;
    for (; at <= start + wait; at += 33 * millisecond)
        require(watch.resolve(true, false, gains, at, frameTime) == CameraControlState::searching, "adjusting within the wait");
    CameraControlState shown = CameraControlState::searching;
    for (unsigned count = 0; count < restFrames; ++count, at += 33 * millisecond)
        shown = watch.resolve(true, false, gains, at, frameTime);
    require(shown == CameraControlState::converged, "past it, with the gains at rest for a run");
    require(watch.resolve(true, false, {2.4f, 1.0f, 1.2f}, at, frameTime) == CameraControlState::searching, "gains that move are searching");
    require(watch.resolve(true, true, {2.4f, 1.0f, 1.2f}, at + 33 * millisecond, frameTime) == CameraControlState::searching, "and a lock does not hide it");
    for (unsigned count = 0; count < restFrames; ++count) shown = watch.resolve(true, true, {2.4f, 1.0f, 1.2f}, at + (66 + count * 33) * millisecond, frameTime);
    require(shown == CameraControlState::locked, "a locked white balance at rest past the bound is locked");
    // The flag going out ends the run: the next one is waited for again from where it begins.
    require(watch.resolve(false, false, gains, at + second, frameTime) == CameraControlState::converged, "the flag goes out");
    require(watch.resolve(true, false, gains, at + 2 * second, frameTime) == CameraControlState::searching, "and a new run is searching");
    watch.reset();
    require(watch.resolve(true, false, gains, at + 10 * second, frameTime) == CameraControlState::searching, "as is one after a reset");
}

void aTimeOverASecondAgreesWithAFrameOnlyWithinAPercent()
{
    require(!exposureTimeAgrees(2'000'000'000, second) && !exposureTimeAgrees(1'990'000'000, second) && !exposureTimeAgrees(1'500'000'000, second),
            "no time over a second is the 1/1 s of a frame");
    require(exposureTimeAgrees(1'005'000'000, second) && exposureTimeAgrees(second, second), "within a percent it is");
    require(!exposureTimeAgrees(1'020'000'000, second), "two percent over is not");
    require(!exposureTimeAgrees(1'500'000'000, 800'000'000) && !exposureTimeAgrees(2'000'000'000, 700'000'000), "nor is a time over a second a shorter step's");
    require(exposureTimeAgrees(666'666'667, second) && exposureTimeAgrees(800'000'000, second) && exposureTimeAgrees(second, second),
            "while a time of a second or less is the step the frame states");
    require(exposureTimeAgrees(2'010'000'000, 2'000'000'000) && !exposureTimeAgrees(2'100'000'000, 2'000'000'000), "and a frame over a second is the percent as before");
}

// HM2 of the review: a duration no 64-bit nanosecond count holds is the largest count, not a wrapped one.
void aDurationNoCountOfNanosecondsHoldsIsTheLargestCount()
{
    constexpr std::uint64_t most = ~0ull;
    require(exposureNanosecondsCeiling({INT64_MAX, 1}) == most && exposureNanosecondsFloor({INT64_MAX, 1}) == most, "9.2e18 seconds");
    require(exposureNanosecondsCeiling({INT64_MAX, 2}) == most && exposureNanosecondsFloor({INT64_MAX, 2}) == most, "and half of it");
    require(exposureNanosecondsCeiling({18'446'744'073, 1}) == 18'446'744'073'000'000'000ull, "the largest whole second a count holds is itself");
    require(exposureNanosecondsCeiling({18'446'744'074, 1}) == most && exposureNanosecondsFloor({18'446'744'074, 1}) == most, "and the next is the largest count");
    require(exposureNanosecondsFloor({INT64_MAX, INT32_MAX}) == 4'294'967'298'000'000'000ull && exposureNanosecondsCeiling({INT64_MAX, INT32_MAX}) == 4'294'967'298'000'000'001ull,
            "a scale that brings it back inside is exact");
    // NH1 of the second review: a count below nothing is none, not the largest count a wrap would make of it.
    require(nanosecondsHeld(-1) == 0 && nanosecondsHeld(0) == 0 && nanosecondsHeld(1) == 1, "minus one is none");
    require(nanosecondsHeld(-(__int128(1) << 100)) == 0 && nanosecondsHeld(-__int128(UINT64_MAX)) == 0, "and so is any count below it");
    require(nanosecondsHeld(__int128(UINT64_MAX)) == UINT64_MAX && nanosecondsHeld(__int128(UINT64_MAX) + 1) == UINT64_MAX, "while the largest stays");
}

// S2 of the review: a sensitivity the device states as a float is a whole number of the camera's, whatever the device says.
void aSensitivityTheDeviceStatesBecomesAWholeNumberOfTheCamera()
{
    require(exposureIsoNearest(54.999996f) == 55 && exposureIsoNearest(55.4f) == 55 && exposureIsoNearest(55.5f) == 56, "the nearest, not the truncated");
    require(exposureIsoNearest(0.4f) == 0 && exposureIsoNearest(0.5f) == 1 && exposureIsoNearest(1.0f) == 1, "none under one half");
    const float inf = std::numeric_limits<float>::infinity(), nan = std::numeric_limits<float>::quiet_NaN();
    for (const float bad : {inf, -inf, nan, -5.0f, -0.0f, 0.0f}) {
        require(exposureIsoNearest(bad) == 0 && exposureIsoCeiling(bad) == 0 && exposureIsoFloor(bad) == 0, "a value that is no sensitivity is none");
    }
    require(exposureIsoNearest(1e20f) == UINT32_MAX && exposureIsoCeiling(1e20f) == UINT32_MAX && exposureIsoFloor(1e20f) == UINT32_MAX,
            "a value past 32 bits is the largest number");
    require(exposureIsoCeiling(33.1f) == 34 && exposureIsoCeiling(34.0f) == 34 && exposureIsoCeiling(0.2f) == 1, "the lowest a format takes is rounded up");
    require(exposureIsoFloor(1600.9f) == 1600 && exposureIsoFloor(1600.0f) == 1600 && exposureIsoFloor(0.9f) == 0, "the highest rounded down");
}

// The ramps a phone's automatic exposure was seen to take (stops in seconds: two in 1.9, three and two in 2.65), one part
// moving or both, at 30 and 60 frames a second. None is taken for an exposure at rest on its way: neither by a device whose
// flag stays out past the wait, nor under a lock that a bias moves, whose flag never comes on.
void aRampOfAPhoneIsNotAtRestOnItsWay()
{
    struct Ramp {
        double stops, seconds;
    };
    for (const Ramp ramp : {Ramp {2, 1.9}, Ramp {3, 2.65}, Ramp {2, 2.65}})
        for (const std::uint64_t frameTime : {33'333'333ull, 16'666'667ull})
            for (const bool split : {false, true})
                for (const bool lockedByBias : {false, true}) {
                    ExposureTracker tracker;
                    const CameraExposureMode kind = lockedByBias ? locked : automatic;
                    const ExposureReading from {4'000'000, 100};
                    const auto at = [&](double seconds) {
                        const double done = std::min(seconds / ramp.seconds, 1.0) * ramp.stops;
                        const double time = split ? done / 2 : 0.0;
                        return ExposureReading {std::uint64_t(std::llround(double(from.nanoseconds) * std::exp2(time))),
                                                std::uint32_t(std::lround(double(from.iso) * std::exp2(done - time)))};
                    };
                    if (lockedByBias) {
                        // The exposure the bias moves from: a preview that had settled.
                        const auto before = write(tracker, automatic, start - 2 * second);
                        tracker.reached(before, start - 2 * second);
                        for (int step = 0; step < 6; ++step)
                            (void)tracker.resolveFrame(frame(start - second + std::uint64_t(step) * 33 * millisecond, from, automatic));
                    }
                    const auto ticket = tracker.beginCall(kind, start, std::nullopt, lockedByBias ? ramp.stops : 0.0);
                    tracker.reached(ticket, start);
                    std::optional<double> rested;
                    for (std::uint64_t taken = 0; taken <= 4 * second && !rested; taken += frameTime) {
                        const auto shown = tracker.resolveFrame(frame(start + taken, at(double(taken) / 1e9), kind, !lockedByBias, frameTime));
                        if (shown.ae != CameraControlState::searching) rested = double(taken) / 1e9;
                    }
                    require(rested && *rested >= ramp.seconds && *rested <= ramp.seconds + 0.2, "at rest where the ramp ends, not on its way");
                }
}

// A scene that stands still is at rest after 100 ms of frames, at any rate, and so is one whose readings wander by less
// than the few percent.
void aQuietSceneIsAtRestAfterItsRun()
{
    for (const auto [frameTime, readings] : {std::pair {33'333'333ull, 4u}, std::pair {16'666'667ull, 7u}, std::pair {66'666'667ull, 3u},
                                             std::pair {200'000'000ull, 3u}})
        for (const bool noisy : {false, true}) {
            ExposureTracker tracker;
            const auto ticket = write(tracker, automatic, start);
            tracker.reached(ticket, start);
            unsigned count = 0;
            ExposureDecision shown;
            do {
                const std::uint32_t iso = noisy ? 1000u + 7u * (count % 3) : 1000u;  // within 1.4 % of one another
                shown = tracker.resolveFrame(frame(start + count * frameTime, {noisy && count % 2 ? 10'040'000ull : 10'000'000ull, iso}, automatic,
                                                   false, frameTime));
                ++count;
            } while (shown.ae == CameraControlState::searching && count < 20);
            require(shown.ae == CameraControlState::converged && count == readings, "three frames and 100 ms of them");
        }
}

// Readings that are not given, or are no numbers, are never at rest, and no time near the end of the count ends a wait.
void aReadingThatIsNoneIsNeverAtRestAndNoBoundWraps()
{
    const float nan = std::numeric_limits<float>::quiet_NaN(), inf = std::numeric_limits<float>::infinity();
    for (const std::array<float, 3> gains : {std::array<float, 3> {nan, 1, 1}, std::array<float, 3> {1, inf, 1}, std::array<float, 3> {0, 0, 0},
                                             std::array<float, 3> {1, 1, -1}}) {
        WhiteBalanceWatch watch;
        for (std::uint64_t at = start; at < start + 3 * second; at += 33 * millisecond)
            require(watch.resolve(true, false, gains, at, 33'333'333) == CameraControlState::searching, "no gains are at rest");
    }
    ExposureTracker none;
    for (std::uint64_t at = start; at < start + 3 * second; at += 33 * millisecond)
        require(none.resolveFrame(frame(at, {0, 0}, automatic, true)).ae == CameraControlState::searching, "no exposure is at rest");
    // The end of the count of nanoseconds: a bound added to a time there would wrap to one long past.
    constexpr std::uint64_t late = ~0ull - 500'000'000;
    WhiteBalanceWatch watch;
    for (std::uint64_t at = late; at < late + 300 * millisecond; at += 33 * millisecond)
        require(watch.resolve(true, false, {1.8f, 1.0f, 1.5f}, at, 33'333'333) == CameraControlState::searching, "within the bound");
    ExposureTracker tracker;
    const auto ticket = write(tracker, locked, late);
    tracker.reached(ticket, late);
    for (int step = 0; step < 8; ++step)
        require(tracker.resolveFrame(frame(late + std::uint64_t(step) * 33 * millisecond, {8'333'333, step % 2 ? 100u : 300u}, locked)).ae ==
                    CameraControlState::searching,
                "and so is a write");
}

// After another write of the exposure (a manual one, a lock, a bias, a region) the device takes a moment to begin moving: its
// frames of the old exposure are not at rest. The first write of a camera has nothing to move from.
void anAutomaticExposureWrittenAfterAnotherIsNotAtRestAtOnce()
{
    const ExposureReading reading {10'000'000, 100};
    const auto convergedAfter = [&](ExposureTracker& tracker, std::uint64_t written) {
        const auto ticket = write(tracker, automatic, written);
        tracker.reached(ticket, written + 100 * millisecond);
        for (std::uint64_t taken = 100; taken < 1000; taken += 33)
            if (tracker.resolveFrame(frame(written + taken * millisecond, reading, automatic)).ae == CameraControlState::converged) return taken - 100;
        return std::uint64_t {0};
    };
    ExposureTracker fromManual;
    const auto manualTicket = write(fromManual, manual, start, reading);
    fromManual.reached(manualTicket, start);
    require(convergedAfter(fromManual, start + second) == 330, "200 ms passed over, then 100 ms at rest");
    ExposureTracker fromAutomatic;
    require(convergedAfter(fromAutomatic, start) == 99, "no wait after none");
    require(convergedAfter(fromAutomatic, start + 2 * second) == 330, "the same after a region's write, which moves it");
    // The unlock, and a compensation written alone.
    ExposureTracker fromLock;
    const auto held = write(fromLock, locked, start);
    fromLock.reached(held, start);
    require(convergedAfter(fromLock, start + second) == 330, "an unlock");
    ExposureTracker fromBias;
    const auto before = write(fromBias, automatic, start);
    fromBias.reached(before, start);
    const auto compensated = fromBias.beginCall(automatic, start + second, std::nullopt, 2.0);
    fromBias.reached(compensated, start + second + 100 * millisecond);
    std::uint64_t taken = 100;
    while (taken < 1000 && fromBias.resolveFrame(frame(start + second + taken * millisecond, reading, automatic)).ae == CameraControlState::searching)
        taken += 33;
    require(taken - 100 == 330, "a compensation");
    // A second write before the first has passed over is still of the change from manual.
    ExposureTracker twice;
    const auto first = write(twice, manual, start, reading);
    twice.reached(first, start);
    const auto again = write(twice, automatic, start + second);
    twice.reached(again, start + second);
    require(twice.resolveFrame(frame(start + second + 33 * millisecond, reading, automatic)).ae == CameraControlState::searching, "passing over");
    require(convergedAfter(twice, start + second + 40 * millisecond) == 330, "and so does the write after it");
}

// The 200 ms after a camera is opened or configured count from the first frame delivered: a session takes longer than that
// to start, and the writes that follow the configuration keep them.
void theTimeAfterAConfigurationCountsFromTheFirstFrame()
{
    const ExposureReading reading {10'000'000, 100};
    const auto convergedFromFirstFrame = [&](ExposureTracker& tracker, std::uint64_t first) {
        for (std::uint64_t taken = 0; taken < 1000; taken += 33)
            if (tracker.resolveFrame(frame(first + taken * millisecond, reading, automatic)).ae == CameraControlState::converged) return taken;
        return std::uint64_t {1000};
    };
    ExposureTracker late;
    const auto opening = write(late, automatic, start);
    late.reached(opening, start + 100 * millisecond);
    late.configured(start);
    require(convergedFromFirstFrame(late, start + 400 * millisecond) == 330, "200 ms from the first frame, then 100 ms at rest");
    // A write between the configuration and the first frame (the settings written once the video runs) goes on with it.
    ExposureTracker rewritten;
    const auto first = write(rewritten, automatic, start);
    rewritten.reached(first, start + 100 * millisecond);
    rewritten.configured(start);
    const auto again = write(rewritten, automatic, start + 5 * millisecond);
    rewritten.reached(again, start + 105 * millisecond);
    require(convergedFromFirstFrame(rewritten, start + 600 * millisecond) == 330, "and the write after it keeps the pass-over");
    // A write after a configuration that has settled does not start it again: only its own time from the sync.
    require(convergedFromFirstFrame(rewritten, start + 2 * second) == 0, "settled stays settled");
    const auto next = write(rewritten, automatic, start + 3 * second);
    rewritten.reached(next, start + 3 * second);
    require(convergedFromFirstFrame(rewritten, start + 3 * second) == 330, "its own");
    // A time near the end of the count is passed over as any other: no sum of it wraps.
    ExposureTracker end;
    const std::uint64_t last = ~0ull - 180 * millisecond;
    const auto last_write = write(end, automatic, last - second);
    end.reached(last_write, last - second);
    end.configured(last);
    for (std::uint64_t taken = 0; taken <= 165; taken += 33)
        require(end.resolveFrame(frame(last + taken * millisecond, reading, automatic)).ae == CameraControlState::searching,
                "no frame within 200 ms of the first is at rest");
}

// A held frame is not delivered, so it does not start the 200 ms that follow an open. An automatic exposure that the guest
// writes while its manual start still holds frames counts them from the first frame shown, though its own write's time has
// run by then.
void theTimeAfterAnOpenCountsFromTheFirstFrameThatIsShown()
{
    const ExposureReading asked {20'000'000, 200}, live {8'333'333, 100};
    ExposureTracker tracker;
    const auto held = write(tracker, manual, start, asked);
    tracker.reached(held, start + 100 * millisecond);
    tracker.videoStarts(start);
    tracker.configured(start);
    for (std::uint64_t at = start + 120 * millisecond; at < start + 300 * millisecond; at += 33 * millisecond)
        require(tracker.resolveFrame(frame(at, live, automatic)).held, "the manual exposure is not in the frames yet");
    const auto back = write(tracker, automatic, start + 310 * millisecond);
    tracker.reached(back, start + 310 * millisecond);
    const std::uint64_t first = start + 700 * millisecond;
    std::uint64_t taken = 0;
    for (; taken < 1000; taken += 33) {
        const auto shown = tracker.resolveFrame(frame(first + taken * millisecond, live, automatic));
        require(!shown.held, "an automatic exposure holds no frame");
        if (shown.ae == CameraControlState::converged) break;
    }
    require(taken == 330, "200 ms from the first frame shown, then 100 ms at rest");
    // The end of the open forgets it: the next one's first write has nothing to pass over.
    tracker.reset();
    const auto next = write(tracker, automatic, start + 5 * second);
    tracker.reached(next, start + 5 * second);
    tracker.configured(start + 5 * second);
    tracker.reset();
    const auto again = write(tracker, automatic, start + 6 * second);
    tracker.reached(again, start + 6 * second);
    for (taken = 0; taken < 1000; taken += 33)
        if (tracker.resolveFrame(frame(start + 6 * second + taken * millisecond, live, automatic)).ae == CameraControlState::converged) break;
    require(taken == 99, "nothing is left of the open before the reset");
}

// A frame that is held back is not what the guest was shown: a lock that comes with a bias does not move from its exposure.
void aHeldFrameIsNoExposureABiasMovesFrom()
{
    const ExposureReading asked {20'000'000, 400}, before {20'000'000, 100}, moved {20'000'000, 200};
    ExposureTracker tracker;
    const auto held = write(tracker, manual, start, asked);
    tracker.reached(held, start);
    tracker.videoStarts(start);
    // The manual exposure is not in this frame: it is held.
    require(tracker.resolveFrame(frame(start + 10 * millisecond, before, manual)).held, "held");
    const auto lock = tracker.beginCall(locked, start + 20 * millisecond, std::nullopt, -1.0);
    tracker.reached(lock, start + 20 * millisecond);
    ExposureDecision shown;
    for (unsigned count = 0; count < 8; ++count)
        shown = tracker.resolveFrame(frame(start + second / 10 + count * 33 * millisecond, moved, locked));
    require(shown.ae == CameraControlState::locked, "no exposure to move from: the lock is latched where it rests");
}

// The torch is no write of the exposure, but it changes the light on the scene: the backend starts the pass-over afresh.
void aSwitchedTorchIsPassedOver()
{
    CameraSettings off, on;
    on.torch = true;
    require(torchSwitched(off, on, true) && torchSwitched(on, off, true), "switched either way");
    require(!torchSwitched(off, off, true) && !torchSwitched(on, on, true), "as it was");
    require(!torchSwitched(off, on, false), "a camera with nothing applied is opening, which passes over anyway");
    require(!exposureChanged(off, on, true, false), "and it is no write of the exposure");
}

// The camera opened, or its streams configured anew: an automatic exposure that was at rest is waited for again.
void anExposureIsWaitedForAgainAfterTheCameraIsConfigured()
{
    const ExposureReading reading {10'000'000, 100};
    ExposureTracker tracker;
    const auto ticket = write(tracker, automatic, start);
    tracker.reached(ticket, start);
    for (std::uint64_t taken = 0; taken <= 132; taken += 33)
        (void)tracker.resolveFrame(frame(start + taken * millisecond, reading, automatic));
    require(tracker.resolveFrame(frame(start + 165 * millisecond, reading, automatic)).ae == CameraControlState::converged, "settled");
    // Long after the write, so that its own wait has run out.
    const std::uint64_t anew = start + 10 * second;
    tracker.configured(anew);
    std::uint64_t taken = 0;
    while (taken < 1000 && tracker.resolveFrame(frame(anew + taken * millisecond, reading, automatic)).ae == CameraControlState::searching) taken += 33;
    require(taken == 330, "200 ms passed over, then 100 ms at rest");
    // With no frame for a while after the configuration, the run of before it is not gone on with.
    tracker.configured(anew + 500 * millisecond);
    require(tracker.resolveFrame(frame(anew + 1400 * millisecond, reading, automatic)).ae == CameraControlState::searching, "a run of after it");
    // A device that says it adjusts, at rest past the bound, is waited for again too.
    std::uint64_t at = anew + second;
    for (; at < anew + 4 * second; at += 33 * millisecond) (void)tracker.resolveFrame(frame(at, reading, automatic, true));
    require(tracker.resolveFrame(frame(at, reading, automatic, true)).ae == CameraControlState::converged, "past the bound");
    tracker.configured(at);
    require(tracker.resolveFrame(frame(at + 33 * millisecond, reading, automatic, true)).ae == CameraControlState::searching, "from the configuration on");
    // A lock and a manual exposure are what they were.
    ExposureTracker held;
    const auto lock = write(held, locked, start);
    held.reached(lock, start);
    for (std::uint64_t each = 0; each <= 132; each += 33) (void)held.resolveFrame(frame(start + each * millisecond, reading, locked));
    held.configured(start + second);
    require(held.resolveFrame(frame(start + second, {10'000'000, 300}, locked)).ae == CameraControlState::locked, "a lock stays");
    ExposureTracker latching;
    const auto underWay = write(latching, locked, start);
    latching.reached(underWay, start);
    (void)latching.resolveFrame(frame(start, reading, locked));
    (void)latching.resolveFrame(frame(start + 33 * millisecond, reading, locked));
    latching.configured(start + 40 * millisecond);
    (void)latching.resolveFrame(frame(start + 66 * millisecond, reading, locked));
    require(latching.resolveFrame(frame(start + 99 * millisecond, reading, locked)).ae == CameraControlState::locked, "and one under way goes on");
    ExposureTracker set;
    const auto exposure = write(set, manual, start, reading);
    set.reached(exposure, start);
    set.configured(start + second);
    require(set.resolveFrame(frame(start + second, reading, manual)).ae == CameraControlState::converged, "a manual exposure is the device's");
    ExposureTracker bare;
    bare.configured(start);
    require(bare.resolveFrame(frame(start, reading, automatic)).ae == CameraControlState::converged, "nothing was written: nothing to wait for");
}

// A target and its first call are one step: no frame meets a target that waits for nothing and takes the old exposure for
// the new one's.
void aTargetBeginsWithItsCall()
{
    ExposureTracker tracker;
    const ExposureReading old {10'000'000, 100};
    const auto first = write(tracker, manual, start, old);
    tracker.reached(first, start);
    const auto again = tracker.beginCall(manual, start + second, ExposureReading {20'000'000, 200});
    require(tracker.resolveFrame(frame(start + second + millisecond, old, manual)).ae == CameraControlState::searching, "the call is waited for");
    tracker.reached(again, start + second + 50 * millisecond);
    require(tracker.resolveFrame(frame(start + second + 50 * millisecond, {20'000'000, 200}, manual)).ae == CameraControlState::converged, "until it is answered");
    // The stops a call moves the exposure by are the target's before the call is made.
    ExposureTracker moved;
    const auto preview = write(moved, automatic, start - second);
    moved.reached(preview, start - second);
    for (std::uint64_t taken = 0; taken <= 132; taken += 33) (void)moved.resolveFrame(frame(start - second + taken * millisecond, old, automatic));
    const auto mode = moved.beginCall(locked, start);
    moved.reached(mode, start);
    const auto bias = moved.call(1.0);
    moved.reached(bias, start);
    for (std::uint64_t taken = 0; taken <= 400; taken += 33)
        require(moved.resolveFrame(frame(start + taken * millisecond, old, locked)).ae == CameraControlState::searching, "short of the bias");
}

// The start of a video with a manual exposure, as one of the recorded sessions runs: 28 ms at ISO 204 asked, the automatic
// exposure (a third of a frame's time, ISO 5000 falling to 1250) in the frames before it is in.
constexpr ExposureReading askedAtStart {28'000'000, 204};

std::uint64_t frameAt(unsigned index) { return start + index * 33'333'333ull; }

void theFramesOfAStartAreHeldUntilTheManualExposureIsInThem()
{
    ExposureTracker tracker;
    const auto ticket = write(tracker, manual, start - 100 * millisecond, askedAtStart);
    tracker.videoStarts(start);
    // The device says it holds the manual mode at once, its frames still carry the automatic exposure: held.
    const ExposureReading automatic_ {33'333'333, 5000};
    for (unsigned index = 0; index < 4; ++index)
        require(tracker.resolveFrame(frame(frameAt(index), automatic_, manual)).held, "a frame before the call is answered is held");
    tracker.reached(ticket, frameAt(6));
    for (unsigned index = 4; index < 6; ++index)
        require(tracker.resolveFrame(frame(frameAt(index), {33'333'333, 1250}, manual)).held, "and one from before the sync time");
    // Even one at the sync time that reads another exposure.
    require(tracker.resolveFrame(frame(frameAt(6), {33'333'333, 1250}, manual)).held, "and one that reads the old exposure");
    const auto first = tracker.resolveFrame(frame(frameAt(7), {27'990'000, 200}, manual));
    require(!first.held && first.reading.nanoseconds == 28'000'000 && first.reading.iso == 204 &&
                first.ae == CameraControlState::converged,
            "the first frame shown states the exposure the guest set");
    // Nothing of a video that runs is held: a new exposure, unanswered, and a frame that reads the old one are shown.
    const auto next = write(tracker, manual, frameAt(8), ExposureReading {1'000'000, 800});
    for (unsigned index = 8; index < 12; ++index)
        require(!tracker.resolveFrame(frame(frameAt(index), askedAtStart, manual)).held, "a running video drops nothing");
    tracker.reached(next, frameAt(12));
    require(!tracker.resolveFrame(frame(frameAt(10), askedAtStart, manual)).held, "nor one from before the new sync time");
}

// A frame that is held changes nothing that is kept: it is not the exposure that a later bias moves from.
void aHeldFrameIsNoExposureToMoveFrom()
{
    ExposureTracker tracker;
    const auto asked = write(tracker, manual, start - 200 * millisecond, askedAtStart);
    tracker.reached(asked, start - 100 * millisecond);
    tracker.videoStarts(start);
    // The device holds the manual mode, and this frame still reads another exposure.
    const ExposureReading other {33'333'333, 1250};
    require(tracker.resolveFrame(frame(start + 33 * millisecond, other, manual)).held, "held");
    // The guest locks with a bias before a frame has been shown: there is no delivered exposure to move from, so the
    // readings at rest are the lock's.
    tracker.begin(locked, start + 40 * millisecond);
    const auto mode = tracker.call(), bias = tracker.call();
    tracker.movesBy(-1.0);
    tracker.reached(mode, start + 41 * millisecond);
    tracker.reached(bias, start + 42 * millisecond);
    ExposureDecision shown;
    for (std::uint64_t at = start + 66 * millisecond; at < start + 300 * millisecond; at += 33 * millisecond)
        shown = tracker.resolveFrame(frame(at, other, locked));
    require(!shown.held && shown.ae == CameraControlState::locked, "the lock is latched without waiting for the readings to move");
}

void theHoldOfAStartEndsAtTheWaitsBound()
{
    // waitBound: a second and two of the longer of the exposure and the frame duration, from the first frame held.
    const std::uint64_t bound = ExposureTracker::waitBound(askedAtStart.nanoseconds, 33'333'333);
    require(bound == second + 2 * 33'333'333ull, "the bound of a 28 ms exposure at 30 a second");
    ExposureTracker silent;
    (void)write(silent, manual, start - 100 * millisecond, askedAtStart);
    silent.videoStarts(start);
    // The handler never comes: the frames are held from the first one, which is not the time the video was armed.
    const std::uint64_t first = start + second;
    require(silent.resolveFrame(frame(first, {33'333'333, 5000}, manual)).held, "held");
    require(silent.resolveFrame(frame(first + bound - 1, {33'333'333, 5000}, manual)).held, "to the bound");
    require(!silent.resolveFrame(frame(first + bound, {33'333'333, 5000}, manual)).held, "then whatever is there is shown");
    require(!silent.resolveFrame(frame(first + bound + 1, {33'333'333, 5000}, manual)).held, "and what follows it");

    // A long exposure is waited for longer, and a device that reads another one too.
    ExposureTracker slow;
    const auto answered = write(slow, manual, start, ExposureReading {1'000'000'000, 100});
    slow.reached(answered, start);
    slow.videoStarts(start);
    require(slow.resolveFrame(frame(start, {33'333'333, 100}, manual)).held, "held");
    require(slow.resolveFrame(frame(start + 3 * second - 1, {33'333'333, 100}, manual)).held, "for a second and two exposures");
    require(!slow.resolveFrame(frame(start + 3 * second, {33'333'333, 100}, manual)).held, "and no longer");
}

// The guest gives black pictures from the start's limit: a held frame is shown once the frame after next would come past
// it, whatever is left of the wait.
void aStartHoldsNoFrameIntoTheGuestsBlackPictures()
{
    constexpr std::uint64_t frameTime = 33'333'333, limit = ExposureTracker::startFramelessNanoseconds;
    constexpr std::uint64_t delivery = ExposureTracker::startDeliveryNanoseconds;
    require(limit == 3 * second, "three seconds");
    require(ExposureTracker::startLimit(0) == limit && ExposureTracker::startLimit(second / 2 - 1) == limit &&
                ExposureTracker::startLimit(second / 2) == limit + second / 2 && ExposureTracker::startLimit(second) == limit + second &&
                ExposureTracker::startLimit(5 * second) == limit + 2 * second,
            "an exposure of half a second or more has its frame's time on top, to two seconds");
    const ExposureReading automatic_ {frameTime, 5000};
    // A session slow to start, or frames far apart: the wait from the first one held would still hold them.
    const auto releases = [&](ExposureReading asked, ExposureReading shown, std::uint64_t first, std::uint64_t duration,
                              std::uint64_t at, std::string_view what) {
        ExposureTracker tracker;
        (void)write(tracker, manual, start, asked);
        tracker.videoStarts(start);
        require(tracker.resolveFrame(frame(first, shown, manual, false, duration)).held &&
                    tracker.resolveFrame(frame(at - 1, shown, manual, false, duration)).held &&
                    !tracker.resolveFrame(frame(at, shown, manual, false, duration)).held,
                what);
    };
    releases({499'000'000, 100}, automatic_, start + 1500 * millisecond, frameTime, start + limit - 2 * frameTime - delivery,
             "just short of half a second at 30 a second");
    releases({500'000'000, 100}, automatic_, start + 1500 * millisecond, frameTime,
             start + limit + second / 2 - 2 * frameTime - delivery, "0.5 s at 30 a second");
    releases({second, 100}, automatic_, start + 2 * second, frameTime, start + limit + second - 2 * frameTime - delivery,
             "a second's exposure has a second more");
    releases({28'000'000, 204}, {second, 100}, start + 100 * millisecond, second, start + limit - 2 * second - delivery, "one frame a second");
    // The frames' own exposure counts where it is longer than the duration the device states.
    releases({28'000'000, 204}, {900'000'000, 100}, start + 100 * millisecond, frameTime, start + limit - 2 * 900'000'000ull - delivery,
             "frames of nine tenths of a second");

    // A long exposure whose frames are still short until the device takes it, at 2.8 s: held to that time, so that the
    // first frame shown has it and comes before the guest's black pictures.
    ExposureTracker late;
    const auto answer = write(late, manual, start, ExposureReading {800'000'000, 100});
    late.reached(answer, start + 2800 * millisecond);
    late.videoStarts(start);
    for (std::uint64_t at = start + 300 * millisecond; at < start + 2800 * millisecond; at += frameTime)
        require(late.resolveFrame(frame(at, automatic_, manual)).held, "0.8 s: no frame of the automatic exposure is shown");
    require(!late.resolveFrame(frame(start + 3600 * millisecond, {800'000'000, 100}, manual)).held, "0.8 s: the first manual frame");
    require(start + 3600 * millisecond + delivery < start + ExposureTracker::startLimit(800'000'000) - frameTime,
            "which comes before the black pictures");
    // At one frame a second nine tenths of a second are held until the frame that has them.
    ExposureTracker slow;
    const auto taken = write(slow, manual, start, ExposureReading {900'000'000, 100});
    slow.reached(taken, start + 100 * millisecond);
    slow.videoStarts(start);
    require(slow.resolveFrame(frame(start + 400 * millisecond, automatic_, manual, false, second)).held &&
                slow.resolveFrame(frame(start + 900 * millisecond, automatic_, manual, false, second)).held,
            "0.9 s at one frame a second");
}

// A video interrupted before it showed a frame holds its first ones back anew when the capture is put back.
void anInterruptedStartStartsItsTimeAgain()
{
    constexpr ExposureReading automatic_ {33'333'333, 5000};
    constexpr std::uint64_t back = start + 20 * second;
    // The manual exposure is still missing when the capture is back, long after the start.
    for (const bool resumed : {false, true}) {
        ExposureTracker tracker;
        const auto written = write(tracker, manual, start, askedAtStart);
        tracker.reached(written, start + 50 * millisecond);
        tracker.videoStarts(start);
        require(tracker.resolveFrame(frame(start + 100 * millisecond, automatic_, automatic)).held, "held before the interruption");
        if (resumed) tracker.videoResumes(back);
        require(tracker.resolveFrame(frame(back + 100 * millisecond, automatic_, automatic)).held == resumed,
                "a capture put back waits again; without that the start's limit has passed");
        if (!resumed) continue;
        const std::uint64_t bound = ExposureTracker::waitBound(askedAtStart.nanoseconds, 33'333'333);
        require(tracker.resolveFrame(frame(back + 100 * millisecond + bound - 1, automatic_, automatic)).held &&
                    !tracker.resolveFrame(frame(back + 100 * millisecond + bound, automatic_, automatic)).held,
                "from its first frame held, to the wait's bound");
    }
    // A frame that comes while the capture is interrupted, long after the start, ends no start: the one that comes with
    // the recovery is held for its manual exposure as if nothing had come before.
    ExposureTracker interrupted;
    interrupted.reached(write(interrupted, manual, start, askedAtStart), start + 50 * millisecond);
    interrupted.videoStarts(start);
    interrupted.videoInterrupted();
    require(interrupted.resolveFrame(frame(back, automatic_, automatic)).held, "a frame before the recovery ends no start");
    interrupted.videoResumes(back);
    require(interrupted.resolveFrame(frame(back + 100 * millisecond, automatic_, automatic)).held,
            "and the capture put back waits for the manual exposure");
    interrupted.videoStarts(back);
    interrupted.videoInterrupted();
    interrupted.videoStarts(back);
    require(!interrupted.resolveFrame(frame(back + 4 * second, automatic_, automatic)).held,
            "a video added since waits from its own start");
    // A video that has shown a frame, and a camera with none, are left as they are.
    ExposureTracker running;
    (void)write(running, manual, start, askedAtStart);
    running.videoResumes(start);
    require(!running.resolveFrame(frame(start, automatic_, automatic)).held, "no video started");
    ExposureTracker shown;
    const auto written = write(shown, manual, start, askedAtStart);
    shown.reached(written, start);
    shown.videoStarts(start);
    require(!shown.resolveFrame(frame(start + second, askedAtStart, manual)).held, "a frame with it is shown");
    shown.videoInterrupted();
    require(!shown.resolveFrame(frame(back, automatic_, automatic)).held, "an interruption holds no video that has shown one");
    shown.videoResumes(back);
    require(!shown.resolveFrame(frame(back, automatic_, automatic)).held, "and no later one is held");
}

void aStartWithNoManualExposureHoldsNothing()
{
    ExposureTracker nothing;
    nothing.videoStarts(start);
    require(!nothing.resolveFrame(frame(start, {33'333'333, 5000}, automatic)).held, "nothing was written");
    for (const CameraExposureMode kind : {automatic, locked}) {
        ExposureTracker tracker;
        (void)write(tracker, kind, start);
        tracker.videoStarts(start);
        require(!tracker.resolveFrame(frame(start, {33'333'333, 5000}, kind)).held, "an automatic or locked start is not held");
    }
    // A write the device refused wrote nothing to wait for.
    ExposureTracker refused;
    const auto call = write(refused, manual, start, askedAtStart);
    refused.reached(call, 0);
    refused.videoStarts(start);
    require(!refused.resolveFrame(frame(start, {33'333'333, 5000}, automatic)).held, "a refused write");
    // A manual exposure in the frames already, of a video started again, is not waited for.
    ExposureTracker settled;
    const auto exposure = write(settled, manual, start, askedAtStart);
    settled.reached(exposure, start);
    settled.videoStarts(start);
    require(!settled.resolveFrame(frame(start + second, askedAtStart, manual)).held, "it is in");
    // Without a video that starts nothing is held: a size or rate change, a recovery, a capture already running.
    ExposureTracker running;
    (void)write(running, manual, start, askedAtStart);
    require(!running.resolveFrame(frame(start, {33'333'333, 5000}, manual)).held, "no video started");
}

void aStartWaitsForEveryPartOfTheManualExposure()
{
    // A new write during the start is the one awaited.
    ExposureTracker tracker;
    const auto old = write(tracker, manual, start, ExposureReading {10'000'000, 100});
    tracker.reached(old, start);
    tracker.videoStarts(start);
    (void)write(tracker, manual, start + millisecond, askedAtStart);
    require(tracker.resolveFrame(frame(start + 2 * millisecond, {10'000'000, 100}, manual)).held, "the newest write is waited for");

    // A format change takes the device back to the automatic mode: not in, whatever the frame reads.
    ExposureTracker reverted;
    const auto answered = write(reverted, manual, start, askedAtStart);
    reverted.reached(answered, start);
    reverted.videoStarts(start);
    require(reverted.resolveFrame(frame(start, askedAtStart, automatic)).held, "the device holds another mode");
    require(!reverted.resolveFrame(frame(start + millisecond, askedAtStart, manual)).held, "until it holds the manual one");

    // Each part counts, and a time the frame duration let go of is not one.
    for (const ExposureReading wrong : {ExposureReading {20'000'000, 204}, ExposureReading {28'000'000, 400}}) {
        ExposureTracker part;
        const auto call = write(part, manual, start, askedAtStart);
        part.reached(call, start);
        part.videoStarts(start);
        require(part.resolveFrame(frame(start, wrong, manual)).held, "a part that is not the one asked");
    }
    ExposureTracker capped;
    const auto long_ = write(capped, manual, start, ExposureReading {100'000'000, 204});
    capped.reached(long_, start);
    capped.frameDurationCapped(66'666'666);
    capped.videoStarts(start);
    require(!capped.resolveFrame(frame(start, {66'666'666, 204}, manual)).held, "the time the device shortened is not compared");

    // A write of two calls, of which one is answered, is not in yet, whatever the frame reads.
    ExposureTracker halfway;
    const auto one = write(halfway, manual, start, askedAtStart);
    const auto other = halfway.call();
    halfway.reached(one, start);
    halfway.videoStarts(start);
    require(halfway.resolveFrame(frame(start + millisecond, askedAtStart, manual)).held, "a call not answered yet");
    halfway.reached(other, start);
    require(!halfway.resolveFrame(frame(start + 2 * millisecond, askedAtStart, manual)).held, "until it is");

    // A frame without a time cannot be placed.
    ExposureTracker untimed;
    const auto known = write(untimed, manual, start, askedAtStart);
    untimed.reached(known, start);
    untimed.videoStarts(start);
    ExposureFrameInput no = frame(start + millisecond, askedAtStart, manual);
    no.captureNanoseconds = std::nullopt;
    require(untimed.resolveFrame(no).held, "a frame with no time");

    // The end of the open ends the hold.
    ExposureTracker ended;
    (void)write(ended, manual, start, askedAtStart);
    ended.videoStarts(start);
    require(ended.resolveFrame(frame(start, {33'333'333, 5000}, manual)).held, "held");
    ended.reset();
    (void)write(ended, manual, start, askedAtStart);
    require(!ended.resolveFrame(frame(start + millisecond, {33'333'333, 5000}, manual)).held, "a new open holds nothing");

    // A second start holds again, with its own bound.
    ExposureTracker again;
    (void)write(again, manual, start, askedAtStart);
    again.videoStarts(start);
    const std::uint64_t bound = ExposureTracker::waitBound(askedAtStart.nanoseconds, 33'333'333);
    require(again.resolveFrame(frame(start, {33'333'333, 5000}, manual)).held, "held");
    require(!again.resolveFrame(frame(start + bound, {33'333'333, 5000}, manual)).held, "given up");
    again.videoStarts(start + 3 * second);
    require(again.resolveFrame(frame(start + 3 * second, {33'333'333, 5000}, manual)).held, "a new start waits anew");
    require(again.resolveFrame(frame(start + 3 * second + bound - 1, {33'333'333, 5000}, manual)).held, "for the whole bound");
}

// A device's format as a write of a lock's custom exposure reads it, and the exposure its automatic mode meters the
// scene at with no bias. Another make's limits are other rows.
struct PhoneFormat {
    ExposureDuration shortest {1, 30000}, longest {1, 3};
    float lowestIso {56.0f}, highestIso {5280.0f};
    ExposureDuration frame {1, 30};
};

// A phone's camera as the backend drives it (writeSettingsOnQueue): an automatic exposure meters the scene with the
// bias, a locked one holds what it has and takes a bias without moving, a custom one holds what was written. A change
// applies from the second frame after its write, and the device says so.
class PhoneCamera {
public:
    PhoneCamera(PhoneFormat takes, ExposureDuration sceneTime, float sceneIso, bool manualCamera = true)
        : format(takes), manualExposure(manualCamera), sceneDuration(sceneTime), sceneSensitivity(sceneIso), duration(sceneTime),
          iso(sceneIso), longestRun(takes.frame)
    {
    }

    PhoneFormat format;
    bool manualExposure;
    ExposureDuration sceneDuration;  // what the automatic mode meters the scene at, with no bias
    float sceneSensitivity;
    ExposureTracker tracker;
    ExposureLock lock;
    CameraExposureMode mode {automatic};  // what the device holds; a custom exposure is `manual`
    ExposureDuration duration;
    float iso;
    ExposureDuration longestRun;  // the longest frame the device runs at; the format's is the stream's
    float bias {};
    float metered {};  // the bias the automatic exposure meters with
    std::uint64_t at {start};
    unsigned writes {};  // custom exposures written
    unsigned retimed {};  // the device configured for a change of the frames
    bool delivers {true};  // the session delivers frames: before that the device states no exposure
    CameraSettings held;
    bool applied {};

    [[nodiscard]] ExposureLock::Device device() const
    {
        return {delivers ? duration : ExposureDuration {0, 1}, delivers ? iso : 0.0f, bias, mode == manual, format.shortest,
                format.longest, format.lowestIso, format.highestIso, format.frame};
    }

    [[nodiscard]] double light() const { return secondsOf(duration) * iso; }

    void apply(const CameraSettings& wanted, bool force = false)
    {
        const bool hostLock = wanted.exposureMode == locked && manualExposure;
        const bool leavesCustom = !hostLock && lock.release();
        const bool lockDue = lock.waits();
        const bool modeChanges = lockDue || exposureModeChanged(held, wanted, applied, force);
        const bool biasChanges = lockDue || leavesCustom || exposureBiasChanged(held, wanted, applied, force);
        if (modeChanges || biasChanges) {
            const float stops = wanted.exposureBiasStops;
            ExposureLock::Writes underLock;
            if (hostLock) underLock = lock.write(device(), stops, modeChanges, biasChanges, force);
            if (const auto restored = exposureFrameRestored(wanted.exposureMode, format.frame, longestRun)) longest(*restored);
            bool begun = false;
            const auto expect = [&](std::optional<ExposureReading> asked, double moves) {
                const auto ticket = begun ? tracker.call(moves) : tracker.beginCall(wanted.exposureMode, at, asked, moves);
                begun = true;
                return ticket;
            };
            if (modeChanges && !(wanted.exposureMode == locked && hostLock && !underLock.lock)) {
                tracker.reached(expect(std::nullopt, 0.0), at + 100 * millisecond);
                // As an iPhone: what was written under a custom exposure is not metered with after it.
                if (mode == manual && wanted.exposureMode == automatic) metered = 0.0f;
                mode = wanted.exposureMode;
            }
            if (underLock.custom) custom(*underLock.custom, expect(underLock.custom->asked, underLock.custom->stops));
            const std::optional<float> written = hostLock ? underLock.bias
                : biasChanges && wanted.exposureMode != manual ? std::optional(stops) : std::nullopt;
            if (written) {
                const double moves = hostLock ? 0.0 : double(*written) - double(bias);
                tracker.reached(expect(std::nullopt, moves), at + 66 * millisecond);
                bias = metered = *written;
            }
        }
        tracker.lockWaits(lock.waits());
        held = wanted;
        applied = true;
    }

    // The frames the device runs at change: it shortens an exposure longer than a frame, and the lock is retimed.
    void runsFrames(ExposureDuration frame)
    {
        format.frame = frame;
        longest(frame);
        if (!lock.holdsCustom()) return;
        ++retimed;
        if (const auto moved = lock.retime(device())) custom(*moved, tracker.beginCall(locked, at, moved->asked, moved->stops));
    }

    ExposureDecision next()
    {
        if (pending && at >= pendingFrom) {
            duration = pending->duration;
            iso = pending->iso;
            mode = manual;
            pending.reset();
        }
        if (mode == automatic) {
            duration = sceneDuration;
            iso = std::clamp(sceneSensitivity * std::exp2(metered), format.lowestIso, format.highestIso);
        }
        const ExposureReading reading {exposureNanosecondsFloor(duration), exposureIsoNearest(iso)};
        const auto shown = tracker.resolveFrame(frame(at, reading, mode));
        at += 33 * millisecond;
        // The backend writes a waiting lock on its queue (writeWaitingLock).
        if (shown.lockReadable && lock.waits()) apply(held);
        return shown;
    }

    // Runs until the state is `state`, at most `frames`: the frame it is at, or the last one.
    ExposureDecision until(CameraControlState state, unsigned frames = 12)
    {
        ExposureDecision shown = next();
        for (unsigned count = 1; count < frames && shown.ae != state; ++count) shown = next();
        return shown;
    }

    // The guest's two writes of a lock that comes with a bias: the lock, then the bias (as the HAL writes them).
    void lockWith(float stops)
    {
        CameraSettings wanted = held;
        wanted.exposureMode = locked;
        apply(wanted);
        biasTo(stops);
    }

    void biasTo(float stops)
    {
        CameraSettings wanted = held;
        wanted.exposureBiasStops = stops;
        apply(wanted);
    }

    void unlock()
    {
        CameraSettings wanted = held;
        wanted.exposureMode = automatic;
        apply(wanted);
    }

    // A manual exposure, which lengthens the longest frame where it is longer.
    void manualOf(ExposureDuration time, float sensitivity)
    {
        CameraSettings wanted = held;
        wanted.exposureMode = manual;
        wanted.exposureNanoseconds = exposureNanosecondsFloor(time);
        wanted.iso = std::uint32_t(sensitivity);
        apply(wanted);
        duration = time;
        iso = sensitivity;
        if (compareExposureDurations(time, longestRun) > 0) longestRun = time;
    }

    // The camera is left and opened again: the open ends, and the admission writes the settings it holds again.
    void reopen()
    {
        exposureOpenEnds(tracker, lock);
        pending.reset();
        apply(held, true);
        tracker.configured(at);
    }

private:
    // The longest frame is written: the device cuts an exposure that is longer.
    void longest(ExposureDuration frame)
    {
        longestRun = frame;
        if (compareExposureDurations(duration, frame) > 0) duration = frame;
    }

    void custom(const ExposureLock::Custom& written, ExposureTracker::Ticket ticket)
    {
        pending = written.write;
        pendingFrom = at + 66 * millisecond;
        tracker.reached(ticket, pendingFrom);
        ++writes;
    }

    std::optional<ExposureWrite> pending;
    std::uint64_t pendingFrom {};
};

double productOf(ExposureReading reading) { return double(reading.nanoseconds) * double(reading.iso); }

bool within1Percent(double value, double expected) { return std::abs(value / expected - 1.0) <= 0.01; }

// A settled preview of `camera`, then a lock: the exposure of the lock.
ExposureReading lockedPreview(PhoneCamera& camera)
{
    CameraSettings wanted;
    camera.apply(wanted);
    require(camera.until(CameraControlState::converged, 40).ae == CameraControlState::converged, "the preview settles");
    camera.lockWith(0.0f);
    const auto shown = camera.until(CameraControlState::locked);
    require(shown.ae == CameraControlState::locked && camera.mode == locked && camera.writes == 0, "a lock with no bias is the device's locked mode");
    return shown.reading;
}

// The brightness slider of a camera app under a locked exposure: the guest's bias moves the exposure by as many stops, the
// sensitivity first, and the state is locked again, with a photo stated as the preview is.
void aBiasUnderALockMovesTheExposureByIt()
{
    PhoneCamera camera({}, {1, 100}, 200.0f);
    const ExposureReading lockedAt = lockedPreview(camera);
    require(lockedAt.nanoseconds == 10'000'000 && lockedAt.iso == 200, "the exposure of the lock");
    for (const float stops : {2.0f, -2.0f, 1.0f}) {
        camera.biasTo(stops);
        require(camera.next().ae == CameraControlState::searching, "the frames before the change are searching");
        const auto shown = camera.until(CameraControlState::locked);
        require(shown.ae == CameraControlState::locked, "the lock is settled at the moved exposure");
        require(camera.mode == manual, "as a custom exposure");
        require(within1Percent(productOf(shown.reading), productOf(lockedAt) * std::exp2(stops)), "moved by the bias's stops");
        require(shown.reading.nanoseconds == 10'000'000 || stops == -2.0f, "the sensitivity takes the change first");
        const auto photo = camera.tracker.resolvePhoto(frame(camera.at, shown.reading, manual));
        require(photo.ae == CameraControlState::locked && photo.reading.iso == shown.reading.iso, "a photo states the lock's");
        for (int step = 0; step < 30; ++step) require(camera.next().ae == CameraControlState::locked, "and it stays locked");
    }
}

// The exposure of the lock is the one that every move starts from: a slider at a far end and back gives the lock's own.
void everyMoveOfTheBiasStartsFromTheExposureOfTheLock()
{
    PhoneCamera camera({}, {1, 100}, 200.0f);
    const ExposureReading lockedAt = lockedPreview(camera);
    for (const float stops : {1.0f, 2.0f, 8.0f, -8.0f, 3.0f}) {
        camera.biasTo(stops);
        const auto moved = camera.until(CameraControlState::locked);
        require(!within1Percent(productOf(moved.reading), productOf(lockedAt)), "each move moves the exposure");
    }
    camera.biasTo(0.0f);
    const auto back = camera.until(CameraControlState::locked);
    require(back.ae == CameraControlState::locked && back.reading.nanoseconds == lockedAt.nanoseconds && back.reading.iso == lockedAt.iso,
            "back at the lock's own bias it is the lock's exposure");
}

// Each format takes what it takes: a move past its limits, or past the frame, is as far as they let it go, and the lock is
// settled there at once, with no wait for an exposure that cannot be.
void aBiasPastTheLimitsIsSettledWhereTheyLeaveIt()
{
    struct Row {
        const char* what;
        PhoneFormat format;
        ExposureDuration sceneTime;
        float sceneIso, stops;
        std::uint64_t nanoseconds;
        std::uint32_t iso;
    };
    const PhoneFormat phone;
    const PhoneFormat other {{1, 8000}, {1, 2}, 100.0f, 800.0f, {1, 30}};
    const PhoneFormat fast {{1, 30000}, {1, 3}, 56.0f, 5280.0f, {1, 60}};
    const PhoneFormat shortFormat {{1, 30000}, {1, 100}, 56.0f, 5280.0f, {1, 30}};
    const Row rows[] = {
        {"up within the limits", phone, {1, 100}, 200.0f, 2.0f, 10'000'000, 800},
        {"down past the lowest sensitivity, the time shortens", phone, {1, 100}, 200.0f, -2.0f, 8'928'571, 56},
        {"up past the highest sensitivity, the time lengthens to the frame", other, {1, 60}, 400.0f, 2.0f, 33'333'333, 800},
        {"past the frame, the frame's", other, {1, 60}, 400.0f, 3.0f, 33'333'333, 800},
        {"a dim lock at the top stays", phone, {1, 30}, 5280.0f, 2.0f, 33'333'333, 5280},
        {"a bright lock at the bottom stays", phone, {1, 30000}, 56.0f, -2.0f, 33'333, 56},
        {"down past the shortest, the shortest", other, {1, 4000}, 100.0f, -3.0f, 125'000, 100},
        {"a faster frame cuts the time", fast, {1, 100}, 5280.0f, 2.0f, 16'666'666, 5280},
        {"a format shorter than the frame", shortFormat, {1, 200}, 5280.0f, 3.0f, 10'000'000, 5280},
    };
    for (const Row& row : rows) {
        PhoneCamera camera(row.format, row.sceneTime, row.sceneIso);
        (void)lockedPreview(camera);
        camera.biasTo(row.stops);
        const auto shown = camera.until(CameraControlState::locked);
        require(shown.ae == CameraControlState::locked, row.what);
        require(within1Percent(double(shown.reading.nanoseconds), double(row.nanoseconds)) && shown.reading.iso == row.iso, row.what);
        require(compareExposureDurations(camera.duration, row.format.longest) <= 0 && camera.iso >= row.format.lowestIso &&
                    camera.iso <= row.format.highestIso,
                row.what);
    }
}

// The unlock goes back to the automatic mode with the guest's bias, so the exposure does not jump, and a lock taken again
// at that bias holds it as it is.
void anUnlockKeepsTheBiasAndTheExposure()
{
    PhoneCamera camera({}, {1, 100}, 400.0f);
    (void)lockedPreview(camera);
    camera.biasTo(-2.0f);
    const auto under = camera.until(CameraControlState::locked);
    camera.unlock();
    const auto after = camera.until(CameraControlState::converged, 40);
    require(camera.mode == automatic && camera.metered == -2.0f, "the device is automatic and meters with the bias");
    require(after.ae == CameraControlState::converged && within1Percent(productOf(after.reading), productOf(under.reading)),
            "the exposure the lock held");
    camera.lockWith(-2.0f);
    const auto again = camera.until(CameraControlState::locked);
    require(again.ae == CameraControlState::locked && camera.mode == locked && within1Percent(productOf(again.reading), productOf(under.reading)),
            "a lock at that bias holds it, and does not apply the bias again");
    camera.biasTo(-1.0f);
    require(within1Percent(productOf(camera.until(CameraControlState::locked).reading), 2 * productOf(under.reading)),
            "a move from there is the difference");
}

// A lock and a bias in one write (the first of a camera) move the exposure the device held by the difference.
void aLockAndABiasInOneWriteMoveTheExposureTheDeviceHeld()
{
    PhoneCamera camera({}, {1, 100}, 200.0f);
    camera.apply(CameraSettings {});
    const auto preview = camera.until(CameraControlState::converged, 40);
    CameraSettings wanted = camera.held;
    wanted.exposureMode = locked;
    wanted.exposureBiasStops = 1.0f;
    camera.apply(wanted);
    const auto shown = camera.until(CameraControlState::locked);
    require(shown.ae == CameraControlState::locked && within1Percent(productOf(shown.reading), 2 * productOf(preview.reading)), "one stop up");
}

// A manual exposure that the guest locks: the bias it set while it was manual moved nothing, and the lock holds that exposure.
void aLockAfterAManualExposureDoesNotJump()
{
    PhoneCamera camera({}, {1, 100}, 200.0f);
    camera.apply(CameraSettings {});
    (void)camera.until(CameraControlState::converged, 40);
    CameraSettings wanted = camera.held;
    wanted.exposureMode = manual;
    camera.apply(wanted);
    camera.duration = {1, 50};
    camera.iso = 100.0f;
    (void)camera.next();
    wanted.exposureBiasStops = 2.0f;
    camera.apply(wanted);
    wanted.exposureMode = locked;
    camera.apply(wanted);
    const auto shown = camera.until(CameraControlState::locked);
    require(shown.ae == CameraControlState::locked && shown.reading.nanoseconds == 20'000'000 && shown.reading.iso == 100,
            "the manual exposure, and no bias on top of it");
}

// A bias set while the exposure is manual is written when the exposure is automatic again: the device never had it.
void aBiasSetUnderAManualExposureIsWrittenWhenTheExposureIsAutomaticAgain()
{
    PhoneCamera camera({}, {1, 100}, 200.0f);
    camera.apply(CameraSettings {});
    const auto preview = camera.until(CameraControlState::converged, 40);
    CameraSettings wanted = camera.held;
    wanted.exposureMode = manual;
    camera.apply(wanted);
    wanted.exposureBiasStops = 2.0f;
    camera.apply(wanted);
    require(camera.bias == 0.0f, "a manual exposure takes no bias");
    wanted.exposureMode = automatic;
    camera.apply(wanted);
    const auto shown = camera.until(CameraControlState::converged, 40);
    require(camera.bias == 2.0f && within1Percent(productOf(shown.reading), 4 * productOf(preview.reading)),
            "the automatic exposure meters with it");
}

// A rate that changes under a lock moves the frame the time must fit: the exposure stays as bright within it.
void aRateChangeKeepsTheBrightnessOfTheLock()
{
    PhoneCamera camera({}, {1, 30}, 400.0f);
    (void)lockedPreview(camera);
    camera.runsFrames({1, 60});
    require(camera.writes == 0, "a lock at its own bias writes nothing");
    camera.runsFrames({1, 30});
    camera.biasTo(1.0f);
    const auto before = camera.until(CameraControlState::locked);
    require(before.reading.nanoseconds == 33'333'333 && before.reading.iso == 800, "a stop up at thirty frames");
    camera.runsFrames({1, 60});
    const auto faster = camera.until(CameraControlState::locked);
    require(faster.ae == CameraControlState::locked && faster.reading.nanoseconds == 16'666'666 && faster.reading.iso == 1600,
            "the time the frame takes, and the rest in sensitivity");
    require(camera.writes == 2, "one write for the faster rate");
    camera.runsFrames({1, 30});
    const auto back = camera.until(CameraControlState::locked);
    require(back.reading.nanoseconds == 33'333'333 && back.reading.iso == 800 && camera.writes == 3, "and back");
    camera.runsFrames({1, 24});
    require(camera.writes == 3, "a frame the exposure fits writes nothing");
}

// A rewrite of settings that the device may have lost (a format or a rate, an interruption) puts the lock's exposure
// back, also where the device has gone automatic and at another one.
void aRewriteOfLostSettingsPutsTheLocksExposureBack()
{
    for (const float stops : {0.0f, 1.0f}) {
        PhoneCamera camera({}, {1, 100}, 200.0f);
        const auto lockedAt = lockedPreview(camera);
        camera.biasTo(stops);
        (void)camera.until(CameraControlState::locked);
        camera.mode = automatic;
        camera.sceneSensitivity = 1600.0f;
        (void)camera.next();
        camera.apply(camera.held, true);
        const auto shown = camera.until(CameraControlState::locked);
        require(shown.ae == CameraControlState::locked && within1Percent(productOf(shown.reading), productOf(lockedAt) * std::exp2(stops)),
                "the lock's exposure, moved by its bias");
    }
}

// Under a lock, a region alone is written to no exposure, and a camera without manual exposure keeps the locked mode, which a
// bias does not move.
void aRegionUnderALockAndACameraWithoutManualExposureWriteNoCustomExposure()
{
    PhoneCamera camera({}, {1, 100}, 200.0f);
    (void)lockedPreview(camera);
    camera.biasTo(1.0f);
    const auto held = camera.until(CameraControlState::locked);
    CameraSettings wanted = camera.held;
    wanted.aeRegion = CameraRegion {0.1f, 0.1f, 0.2f, 0.2f, 1};
    camera.apply(wanted);
    const auto after = camera.next();
    require(after.ae == CameraControlState::locked && after.reading.iso == held.reading.iso && camera.writes == 1, "a region alone is no write");

    PhoneCamera zoom({}, {1, 100}, 200.0f, false);
    const auto lockedAt = lockedPreview(zoom);
    zoom.biasTo(1.0f);
    const auto shown = zoom.until(CameraControlState::locked, 60);
    require(zoom.writes == 0 && zoom.mode == locked && shown.reading.iso == lockedAt.iso, "a locked mode that a bias does not move");
}

// A camera that is left and opened again keeps no lock's exposure: the lock its settings hold is taken from what the camera
// meters then, moved by the bias.
void aCameraOpenedAgainTakesItsLockAnew()
{
    PhoneCamera camera({}, {1, 100}, 200.0f);
    (void)lockedPreview(camera);
    camera.biasTo(1.0f);
    (void)camera.until(CameraControlState::locked);
    // Left, and pointed at a darker scene, which the device meters.
    camera.mode = automatic;
    camera.sceneSensitivity = 1600.0f;
    (void)camera.next();
    camera.reopen();
    const auto shown = camera.until(CameraControlState::locked);
    require(shown.ae == CameraControlState::locked && within1Percent(productOf(shown.reading), 2.0 * 1600.0 * 10'000'000),
            "the new scene, moved by the bias");
}

// A lock with a bias that is written before the session delivers, when the device states no exposure, is written once it
// does, with its bias, whether the guest wrote the two at once or one after the other; an unlock before that leaves nothing
// waiting.
void aLockBeforeTheSessionDeliversIsWrittenWhenItDoes()
{
    for (const bool twoWrites : {false, true}) {
        PhoneCamera camera({}, {1, 100}, 200.0f);
        camera.delivers = false;
        if (twoWrites) {
            camera.lockWith(1.0f);
        } else {
            CameraSettings wanted;
            wanted.exposureMode = locked;
            wanted.exposureBiasStops = 1.0f;
            camera.apply(wanted);
        }
        require(camera.mode == automatic && camera.writes == 0, "no lock of an exposure that no frame has shown");
        camera.delivers = true;
        require(camera.next().ae == CameraControlState::searching, "not locked yet");
        const auto shown = camera.until(CameraControlState::locked);
        require(shown.ae == CameraControlState::locked && camera.mode == locked &&
                    within1Percent(productOf(shown.reading), 2.0 * 200.0 * 10'000'000),
                "the lock, with its bias");
        camera.biasTo(0.0f);
        const auto back = camera.until(CameraControlState::locked);
        require(within1Percent(productOf(back.reading), 200.0 * 10'000'000), "and the slider moves from it");
    }
    PhoneCamera camera({}, {1, 100}, 200.0f);
    camera.delivers = false;
    camera.lockWith(1.0f);
    camera.unlock();
    camera.delivers = true;
    require(camera.until(CameraControlState::converged, 40).ae == CameraControlState::converged && camera.mode == automatic,
            "an unlock leaves nothing waiting");
}

// A manual exposure longer than a frame lengthens the frames, and they stay so: whatever is not manual runs at the stream's
// again, and a lock of that manual exposure keeps its brightness within it, also as the bias moves it up.
void aLockAfterALongManualExposureKeepsTheStreamsFrame()
{
    PhoneCamera camera({}, {1, 100}, 200.0f);
    camera.apply(CameraSettings {});
    (void)camera.until(CameraControlState::converged, 40);
    camera.manualOf({1, 5}, 100.0f);
    camera.lockWith(0.0f);
    const auto shown = camera.until(CameraControlState::locked);
    require(shown.ae == CameraControlState::locked && shown.reading.nanoseconds == 33'333'333 && shown.reading.iso == 600 &&
                compareExposureDurations(camera.longestRun, {1, 30}) == 0,
            "the manual exposure's brightness in the stream's frame");
    camera.biasTo(1.0f);
    const auto up = camera.until(CameraControlState::locked);
    require(up.reading.nanoseconds == 33'333'333 && up.reading.iso == 1200, "a stop up in the sensitivity alone");

    PhoneCamera automatics({}, {1, 100}, 200.0f);
    automatics.apply(CameraSettings {});
    automatics.manualOf({1, 5}, 100.0f);
    require(compareExposureDurations(automatics.longestRun, {1, 5}) == 0, "a long manual exposure lengthens the frames");
    automatics.unlock();
    require(compareExposureDurations(automatics.longestRun, {1, 30}) == 0, "which the automatic exposure does not keep");
}

// A change of the frames configures the device only for a lock's custom exposure: not for an automatic exposure, for a lock
// at its own bias or for a camera without manual exposure.
void aRateChangeConfiguresNothingWhereNothingIsWritten()
{
    PhoneCamera camera({}, {1, 100}, 200.0f);
    camera.apply(CameraSettings {});
    camera.runsFrames({1, 60});
    (void)lockedPreview(camera);
    camera.runsFrames({1, 30});
    require(camera.retimed == 0, "no custom exposure, nothing to configure");
    camera.biasTo(1.0f);
    camera.runsFrames({1, 60});
    require(camera.retimed == 1, "a custom one is worked out again");
    camera.unlock();
    camera.runsFrames({1, 30});
    require(camera.retimed == 1, "and none after the unlock");

    PhoneCamera zoom({}, {1, 100}, 200.0f, false);
    (void)lockedPreview(zoom);
    zoom.biasTo(1.0f);
    zoom.runsFrames({1, 60});
    require(zoom.retimed == 0, "nothing of a camera without manual exposure");
}

}  // namespace

int main()
{
    aValueInRangeIsWrittenAsItIs();
    aDurationOutsideTheFormatsRangeIsBroughtInside();
    aDurationJustUnderAFormatsShortestIsTheShortest();
    theRangeStatedToTheGuestLiesInsideTheDevicesOwn();
    aLongestExposureJustOverAFrameIntervalIsStatedAsTheInterval();
    aSensitivityOutsideTheFormatsRangeIsBroughtInside();
    aFormatThatStatesNoRangeLeavesTheExposureUnwritten();
    aWriteOfTheExposureIsMadeOnlyWhenTheExposureChanges();
    theModeAndTheBiasAreWrittenApart();
    aTimeAgreesWithAFramesOwnStepOnlyWhereItIsTheSameStep();
    aSensitivityAgreesWithinTheStepOfTheSeries();
    aReadingIsTheOneAskedWithinTheDevicesStep();
    aFrameStatesTheDevicesExactReadingWhereItAgreesWithItsOwnAttachment();
    aFrameThatTheDeviceHasLeftKeepsItsOwnAttachment();
    aPartThatAgreesDoesNotBorrowTheOneThatDoesNot();
    aFrameWithNoAttachmentStatesTheDevicesReading();
    aCameraThatWroteNothingStatesTheDevice();
    aManualExposureIsTheDevicesFromTheFrameItAppliesFrom();
    aManualExposureIsStatedAsAskedWithinTheDevicesStep();
    everyCallOfATargetIsWaitedFor();
    aRefusedCallWaitsForNothing();
    anAnswerThatNoCallWaitsForCountsForNothing();
    everyWriteAnsweredLeavesNothingWaiting();
    aHandlerThatNeverComesIsNotWaitedForBeyondTheBound();
    aWriteAfterAnUnansweredOneStartsAfresh();
    whenAnOpenEndsNothingOfItIsWaitedForAndNoLateAnswerCounts();
    theThreadsOfTheFramesAndTheHandlerAgree();
    anAutomaticExposureSettlesByStableFramesAfterTheChange();
    aWriteThatEndsTheBoundSettlesWhateverTheReadingsDo();
    aLockLatchesTheFirstSettledFramesFromTheSyncTimeOn();
    aLockedRampWithShortPlateausIsNotLatchedUntilARunAgrees();
    aLockedDeviceThatAdjustsStartsTheCountAgain();
    aLockOnceHeldStaysUntilTheNextWrite();
    aLockWhoseReadingNeverSettlesLatchesAtTheBound();
    aPhotoIsReadFromTheTargetItWasCapturedUnder();
    anAutomaticPhotoDuringAnotherPreviewKeepsItsOwnExposure();
    aSampleFromBeforeTheLockDoesNotSeedWhatTheLockHolds();
    aPhotoLeavesTheSettleOfTheFramesAlone();
    anExposureLongerThanTheFrameTheDeviceRunsIsNotStatedAsAsked();
    aTargetThatIsNotTheLatestIsForgottenAfterTheOnesKept();
    theWaitGrowsWithTheExposureAndTheFrameDuration();
    aFrameFromBeforeTheSyncTimeIsNeverConvergedAtAnyAge();
    aLockDoesNotLatchAFrameFromBeforeItsSyncTimeAtAnyAge();
    aWaitThatEndsWithoutAnAnswerStatesNothingAsAsked();
    aPhotoNeverTakesTheValuesOfAnOlderTargetOnceANewerOneWasWrittenBeforeIt();
    aLockWithABiasIsNotLatchedBeforeTheExposureHasMoved();
    aLockWhoseBiasTheDeviceCannotReachIsLatchedWhereItStays();
    anAdjustingDeviceEndsTheRunOfReadingsThatStay();
    theExposureABiasMovesFromIsTheOneOfTheFramesBeforeTheSyncTime();
    aBiasThatMovesNothingIsNotWaitedFor();
    aBiasOfAnAutomaticExposureIsLeftToTheDevicesFlag();
    aRegionAloneUnderALockIsNoWriteAndIsKeptForTheUnlock();
    aRegionWrittenAfterABiasKeepsTheLockAndTheBias();
    aRegionThatMovesAtEveryOtherFrameDoesNotKeepTheLockSearching();
    framesBeforeTheBiasAnswerAreTheExposureItMovesFrom();
    aStandardStepOfAFrameDoesNotReplaceAnExactBaseline();
    aReadingTheDeviceTookAfterTheChangeIsNotWhatTheBiasMovesFrom();
    aFrameThatComesLateIsNoPartOfTheChoiceOfWhatTheBiasMovesFrom();
    aPhotoTakenBeforeTheLockWasLatchedStatesItsOwnExposure();
    anExposureTheDeviceKeepsAdjustingSettlesAtTheBoundWhereTheReadingsAreAtRest();
    aDeviceThatAdjustsLongAfterTheWriteIsSearchingForTheWait();
    aWhiteBalanceTheDeviceKeepsAdjustingSettlesAtTheBoundWhereTheGainsAreAtRest();
    aTimeOverASecondAgreesWithAFrameOnlyWithinAPercent();
    aDurationNoCountOfNanosecondsHoldsIsTheLargestCount();
    aSensitivityTheDeviceStatesBecomesAWholeNumberOfTheCamera();
    aRampOfAPhoneIsNotAtRestOnItsWay();
    aQuietSceneIsAtRestAfterItsRun();
    aReadingThatIsNoneIsNeverAtRestAndNoBoundWraps();
    anAutomaticExposureWrittenAfterAnotherIsNotAtRestAtOnce();
    theTimeAfterAConfigurationCountsFromTheFirstFrame();
    regionsThatGoOnMovingDoNotKeepTheExposureSearching();
    aRunOfMovesDoesNotOutliveTheWait();
    aTapWaitsAsBefore();
    onlyALaterMoveOfARunBeginsNoWait();
    aPhotoSearchesWhileThePreviewDoes();
    theTimeAfterAnOpenCountsFromTheFirstFrameThatIsShown();
    aHeldFrameIsNoExposureABiasMovesFrom();
    aSwitchedTorchIsPassedOver();
    anExposureIsWaitedForAgainAfterTheCameraIsConfigured();
    aTargetBeginsWithItsCall();
    theFramesOfAStartAreHeldUntilTheManualExposureIsInThem();
    aHeldFrameIsNoExposureToMoveFrom();
    theHoldOfAStartEndsAtTheWaitsBound();
    aStartHoldsNoFrameIntoTheGuestsBlackPictures();
    anInterruptedStartStartsItsTimeAgain();
    aStartWithNoManualExposureHoldsNothing();
    aStartWaitsForEveryPartOfTheManualExposure();
    aBiasUnderALockMovesTheExposureByIt();
    everyMoveOfTheBiasStartsFromTheExposureOfTheLock();
    aBiasPastTheLimitsIsSettledWhereTheyLeaveIt();
    anUnlockKeepsTheBiasAndTheExposure();
    aLockAndABiasInOneWriteMoveTheExposureTheDeviceHeld();
    aLockAfterAManualExposureDoesNotJump();
    aBiasSetUnderAManualExposureIsWrittenWhenTheExposureIsAutomaticAgain();
    aRateChangeKeepsTheBrightnessOfTheLock();
    aRewriteOfLostSettingsPutsTheLocksExposureBack();
    aRegionUnderALockAndACameraWithoutManualExposureWriteNoCustomExposure();
    aCameraOpenedAgainTakesItsLockAnew();
    aLockBeforeTheSessionDeliversIsWrittenWhenItDoes();
    aLockAfterALongManualExposureKeepsTheStreamsFrame();
    aRateChangeConfiguresNothingWhereNothingIsWritten();
    return 0;
}
