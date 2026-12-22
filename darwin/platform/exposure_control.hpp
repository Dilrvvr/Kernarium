// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

// What the Apple backend writes for a camera's exposure and when the exposure
// it reports is settled, as pure code: the backend (apple/camera_capture.mm)
// calls it and the tests call the same.

#include "camera.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <deque>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>

namespace uml::platform {

// A duration as the device states it (a CMTime): `value` / `timescale` seconds. The device's own units are kept because
// it raises for a duration just under its shortest, and a duration in nanoseconds cannot say 1/30000 s.
struct ExposureDuration {
    std::int64_t value {};
    std::int32_t timescale {};
};

[[nodiscard]] inline bool exposureDurationUsable(ExposureDuration duration) noexcept
{
    return duration.value > 0 && duration.timescale > 0;
}

// -1, 0 or 1 as `first` is shorter than, as long as or longer than `second`; both are usable.
[[nodiscard]] inline int compareExposureDurations(ExposureDuration first, ExposureDuration second) noexcept
{
    const __int128 left = __int128(first.value) * second.timescale;
    const __int128 right = __int128(second.value) * first.timescale;
    return left < right ? -1 : (left > right ? 1 : 0);
}

// A count of nanoseconds as 64 bits hold it: one that is more (a duration of centuries) is the largest count, not a wrapped one,
// and one below nothing is none.
[[nodiscard]] constexpr std::uint64_t nanosecondsHeld(__int128 nanoseconds) noexcept
{
    if (nanoseconds <= 0) return 0;
    return nanoseconds > __int128(UINT64_MAX) ? UINT64_MAX : std::uint64_t(nanoseconds);
}

// The duration in whole nanoseconds that is never shorter than `duration` (its ceiling) and the one never longer (its
// floor): the range a camera states to the guest is the one its device takes, not a nanosecond outside it.
[[nodiscard]] inline std::uint64_t exposureNanosecondsCeiling(ExposureDuration duration) noexcept
{
    if (!exposureDurationUsable(duration)) return 0;
    const __int128 scaled = __int128(duration.value) * 1'000'000'000 + duration.timescale - 1;
    return nanosecondsHeld(scaled / duration.timescale);
}

[[nodiscard]] inline std::uint64_t exposureNanosecondsFloor(ExposureDuration duration) noexcept
{
    if (!exposureDurationUsable(duration)) return 0;
    return nanosecondsHeld(__int128(duration.value) * 1'000'000'000 / duration.timescale);
}

// A sensitivity a device states as a float, as the whole number the camera states: the nearest (a device's 54.999996 is
// the 55 that was asked), the ceiling for the lowest a format takes and the floor for its highest, so that a range stays
// inside the device's. Zero is no sensitivity: a value that is not finite or is not above zero (below one for the floor, and
// below one half for the nearest). A value past what 32 bits hold is the largest number.
[[nodiscard]] inline std::uint32_t exposureIsoNearest(float iso) noexcept
{
    if (!std::isfinite(iso) || iso < 0.5f) return 0;
    const double rounded = std::round(double(iso));
    return rounded >= double(UINT32_MAX) ? UINT32_MAX : std::uint32_t(rounded);
}

[[nodiscard]] inline std::uint32_t exposureIsoCeiling(float iso) noexcept
{
    if (!std::isfinite(iso) || iso <= 0.0f) return 0;
    const double rounded = std::ceil(double(iso));
    return rounded >= double(UINT32_MAX) ? UINT32_MAX : std::uint32_t(rounded);
}

[[nodiscard]] inline std::uint32_t exposureIsoFloor(float iso) noexcept
{
    if (!std::isfinite(iso) || iso < 1.0f) return 0;
    const double rounded = std::floor(double(iso));
    return rounded >= double(UINT32_MAX) ? UINT32_MAX : std::uint32_t(rounded);
}

struct ExposureWrite {
    ExposureDuration duration;
    float iso {};
};

// The exposure to write for the one the guest set, within what the device's running format takes. The device raises an
// exception for a duration or sensitivity outside its format's range, and one raised value must not cost the guest the
// rest of its settings (the backend writes each setting alone), so the guest's value is brought into range first. A
// duration that falls outside is the format's own bound, exactly as the device states it: its shortest is often not a
// whole number of nanoseconds (1/30000 s), and a value truncated to nanoseconds is shorter than it. A format that states
// no usable range (a zero or inverted one) leaves the exposure unwritten.
[[nodiscard]] inline std::optional<ExposureWrite> exposureWriteWithin(std::uint64_t wantedNanoseconds, float wantedIso,
                                                                        ExposureDuration shortest, ExposureDuration longest,
                                                                        float lowestIso, float highestIso) noexcept
{
    if (!exposureDurationUsable(shortest) || !exposureDurationUsable(longest) || compareExposureDurations(longest, shortest) < 0)
        return std::nullopt;
    if (!std::isfinite(lowestIso) || !std::isfinite(highestIso) || lowestIso <= 0.0f || highestIso < lowestIso) return std::nullopt;
    // Nanoseconds that do not fit the device's own 32-bit scale and 63-bit value are no exposure the device takes.
    constexpr std::uint64_t scale = 1'000'000'000;
    const std::uint64_t capped = std::min<std::uint64_t>(wantedNanoseconds, std::uint64_t(INT64_MAX));
    ExposureDuration duration {std::int64_t(capped), std::int32_t(scale)};
    if (!exposureDurationUsable(duration) || compareExposureDurations(duration, shortest) < 0) duration = shortest;
    else if (compareExposureDurations(duration, longest) > 0) duration = longest;
    const float sensitivity = std::isfinite(wantedIso) ? wantedIso : lowestIso;
    return ExposureWrite {duration, std::clamp(sensitivity, lowestIso, highestIso)};
}

// Whether a write of the guest's settings changes the exposure the device holds, so that the backend writes it (and
// waits for it to settle) only then: a setting of the focus, the zoom or the torch alone leaves the exposure alone.
// `applied` says that the camera's settings were written before; `force` that the device's state is not known. The mode
// (with the manual values and the region) and the bias are written apart: a lock does not write the bias again, nor does a
// bias write the mode, so that a lock that comes with a bias is not undone by the one write and the other is not repeated.
// A region alone is where the device meters next, which a lock does not do: under a lock it is no write (a write of the
// lock again is a new target, which has lost the bias that is under way), and the settings the backend keeps hold it for the
// write of the mode that unlocks.
[[nodiscard]] inline bool exposureModeChanged(const CameraSettings& held, const CameraSettings& wanted, bool applied, bool force) noexcept
{
    if (force || !applied || wanted.exposureMode != held.exposureMode || wanted.exposureNanoseconds != held.exposureNanoseconds ||
        wanted.iso != held.iso)
        return true;
    return wanted.aeRegion != held.aeRegion && wanted.exposureMode != CameraExposureMode::locked;
}

[[nodiscard]] inline bool exposureBiasChanged(const CameraSettings& held, const CameraSettings& wanted, bool applied, bool force) noexcept
{
    return force || !applied || wanted.exposureBiasStops != held.exposureBiasStops;
}

[[nodiscard]] inline bool exposureChanged(const CameraSettings& held, const CameraSettings& wanted, bool applied, bool force) noexcept
{
    return exposureModeChanged(held, wanted, applied, force) || exposureBiasChanged(held, wanted, applied, force);
}

// What a frame was exposed with: a time in nanoseconds and a sensitivity. Zero is a reading not given.
struct ExposureReading {
    std::uint64_t nanoseconds {};
    std::uint32_t iso {};
};

// A frame's own attachment states the exposure of that frame in the camera's standard steps (a time as 1/N of a second
// for a whole N, a sensitivity on the series of third-stops), and the device's own reading, taken a moment later, is
// exact. They state the same exposure when the device's reading is the frame's own 1/N: the reciprocals round to the
// same whole N (a time of 39.15 ms is a 1/26 s, not the 1/25 s that a 40 ms frame states). A time that is not a 1/N
// (the frame's attachment in whole nanoseconds, as the device states it) agrees within a nanosecond, and a time of over a
// second, of the device or of the frame, within one percent: no 1/N is longer than a second, so a device of 2 s is not the
// 1/1 s of a frame.
[[nodiscard]] inline bool exposureTimeAgrees(std::uint64_t deviceNanoseconds, std::uint64_t frameNanoseconds) noexcept
{
    if (deviceNanoseconds == 0 || frameNanoseconds == 0) return false;
    const double device = double(deviceNanoseconds), frame = double(frameNanoseconds);
    if (std::abs(device - frame) <= 1.0) return true;
    if (frame > 1e9 || device > 1e9) return std::abs(device - frame) <= 0.01 * frame + 1.0;
    const double steps = std::round(1e9 / frame);
    if (steps < 1.0 || std::abs(frame - 1e9 / steps) > 2.0) return false;
    return std::round(1e9 / device) == steps;
}

// Adjacent standard sensitivities are at most 28 % apart (the third-stop series is rounded to 1250, 1600, 2000, 2500 ...).
[[nodiscard]] inline bool exposureSensitivityAgrees(std::uint32_t deviceIso, std::uint32_t frameIso) noexcept
{
    if (deviceIso == 0 || frameIso == 0) return false;
    const double ratio = double(deviceIso) / double(frameIso);
    return ratio >= 1.0 / 1.15 && ratio <= 1.15;
}

// Whether a reading is the one asked, to the step the device's exposure comes in: it takes a duration at the nearest
// of its own line times and a sensitivity at the nearest of its own gains, a few percent off the value written.
[[nodiscard]] inline bool exposureNearAsked(std::uint64_t reading, std::uint64_t asked) noexcept
{
    if (reading == 0 || asked == 0) return false;
    const double ratio = double(reading) / double(asked);
    return ratio >= 1.0 / 1.05 && ratio <= 1.05;
}

// Two readings of a device that holds its exposure state the same exposure: both parts within the few percent that a
// locked device's reading wanders (and a ramping one's does not stay within for three frames).
[[nodiscard]] inline bool exposureReadingStable(ExposureReading first, ExposureReading second) noexcept
{
    const auto within = [](double a, double b) {
        if (a <= 0.0 || b <= 0.0) return false;
        const double ratio = a / b;
        return ratio >= 1.0 / 1.03 && ratio <= 1.03;
    };
    return within(double(first.nanoseconds), double(second.nanoseconds)) && within(double(first.iso), double(second.iso));
}

// A device's flag that it is adjusting (its exposure, its white balance) is a run of frames. The flag is waited for to a bound
// from where the run began; a device that goes on saying it adjusts past the bound while the values it reads stay within the
// few percent of the frame before for three frames has converged: its flag no longer says it is searching for something.
class AdjustmentRun {
public:
    static constexpr unsigned stableFrames = 3;
    using Values = std::array<double, 3>;

    // The device says it adjusts at a frame taken now, which reads `values` (a reading of fewer parts leaves the rest zero).
    // Whether the run is past the bound with its values at rest.
    [[nodiscard]] bool pastBound(std::uint64_t nowNanoseconds, std::uint64_t boundNanoseconds, const Values& values) noexcept
    {
        if (!since_) since_ = nowNanoseconds;
        stable_ = seen_ && near(values, last_) ? stable_ + 1 : 1;
        seen_ = true;
        last_ = values;
        return nowNanoseconds > *since_ + boundNanoseconds && stable_ >= stableFrames;
    }

    // The device says it does not adjust: the run is over.
    void end() noexcept
    {
        since_.reset();
        seen_ = false;
        stable_ = 0;
    }

private:
    [[nodiscard]] static bool near(const Values& first, const Values& second) noexcept
    {
        for (std::size_t part = 0; part < first.size(); ++part) {
            if (first[part] <= 0.0 || second[part] <= 0.0) {
                if (first[part] != second[part]) return false;
                continue;
            }
            const double ratio = first[part] / second[part];
            if (ratio < 1.0 / 1.03 || ratio > 1.03) return false;
        }
        return true;
    }

    std::optional<std::uint64_t> since_;
    Values last_ {};
    bool seen_ {};
    unsigned stable_ {};
};

// Whether a part the attachment states is the one that the device's exact reading has, within the device's steps (a part the
// attachment does not give agrees).
[[nodiscard]] inline bool exposureAgreesWithAttachment(ExposureReading device, ExposureReading attachment) noexcept
{
    return (attachment.nanoseconds == 0 || exposureTimeAgrees(device.nanoseconds, attachment.nanoseconds)) &&
           (attachment.iso == 0 || exposureSensitivityAgrees(device.iso, attachment.iso));
}

// The exposure a frame (or a photo) states from its own attachment and the device's exact reading. The device's reading
// replaces the attachment's standard step (a sensitivity of 56 is not stated as 50, nor 19.7 ms as 19.6) only when both
// parts that the attachment gives agree with it: a device that has moved on since the frame was taken (it ramps over some
// frames) agrees with neither, and one part that happens to agree is no reason to state the other from a later exposure.
// A part the attachment does not give is the device's.
[[nodiscard]] inline ExposureReading reconcileExposure(ExposureReading attachment, ExposureReading device) noexcept
{
    const bool borrow = exposureAgreesWithAttachment(device, attachment);
    ExposureReading shown = attachment;
    if (shown.nanoseconds == 0 || borrow) shown.nanoseconds = device.nanoseconds != 0 ? device.nanoseconds : shown.nanoseconds;
    if (shown.iso == 0 || borrow) shown.iso = device.iso != 0 ? device.iso : shown.iso;
    return shown;
}

// What a frame or a photo is stated from: its own timestamp on the capture's clock (the one the device's sync times are
// on), the clock now, its attachment (a part it does not give is zero), the device's exact reading as it is delivered and
// the mode the device holds, whether it is adjusting, and the time a frame takes at the rate the device runs.
struct ExposureFrameInput {
    std::optional<std::uint64_t> captureNanoseconds;
    std::uint64_t nowNanoseconds {};
    ExposureReading attachment;
    ExposureReading device;
    CameraExposureMode deviceMode {CameraExposureMode::continuousAuto};
    bool deviceAdjusting {};
    std::uint64_t frameDurationNanoseconds {};
};

struct ExposureDecision {
    ExposureReading reading;
    CameraControlState ae {CameraControlState::inactive};
    // Never shorter than the exposure the reading states: a frame lasts as long as its exposure.
    std::uint64_t frameDurationNanoseconds {};
};

// What the guest is told of a camera's exposure, from its own writes and what the device and its frames say: one model
// for the video frames, the photos and the sensitivity and time they state, kept per open of the camera.
//
// The guest's writes of the exposure are targets. A target is one apply of the exposure (a manual exposure, a lock with
// its bias, the automatic mode with its bias) and is made of the device calls it takes. A device takes a change at a frame
// of its own choosing and says which (the completion handler's sync time), and the frames before it are of the old
// setting: they are not reported converged, and their readings are not substituted. All times are on one clock, the
// capture's: the one the frames' timestamps are on.
//   - A manual exposure is the device's from the first frame at or after the sync time on: its frames state the exposure
//     asked wherever they agree with it within the device's steps.
//   - A locked or an automatic exposure is settled when the device has stopped adjusting and its readings have stayed
//     within a few percent for three frames after the sync time. Until then it is searching and nothing is latched. A device
//     that goes on saying it adjusts past the wait, with its readings at rest, has settled too. A lock latches the exposure
//     at the first settled frame and holds it for the life of the target: a frame taken while an output is added, or a
//     sensor step of a few percent, is the same lock's. A lock that comes with a bias moves the locked exposure by it (the
//     device does not say it adjusts under a lock): it is settled only where the readings have reached the exposure the bias
//     moves to, or the wait has run out. The exposure it moves from is the newest frame strictly before the sync time, which
//     is kept while the answer is awaited (the frames come on their own thread, and may come first), by the device's exact
//     reading where it was read before the change applied, and not by the standard step of a frame's attachment.
//   - A photo reads the target in force at its own capture time and changes nothing of it. A photo taken before the lock
//     was latched states its own exposure unless that is the one the lock holds.
// A write is answered by the ticket the call gave: an answer that no call waits for (a second one, one for a target
// given up, one from before a reset) counts for nothing. Frames and the handlers are on different threads. A handler that
// never comes (a device that went away) lets go of the wait after a bound, and a target written after that starts afresh.
class ExposureTracker {
public:
    static constexpr std::uint64_t boundNanoseconds = 1'000'000'000;
    static constexpr std::uint64_t slowestNanoseconds = 2'000'000'000;
    static constexpr unsigned stableFrames = AdjustmentRun::stableFrames;
    static constexpr std::size_t targetsKept = 8;
    // A bias of less than this many stops moves nothing worth waiting for; a locked exposure has reached the one a bias moves
    // it to when its product of time and sensitivity is within this many stops of it.
    static constexpr double leastMoveStops = 0.1;
    static constexpr double reachedWithinStops = 0.15;
    // The frames of a target with a bias kept for the exposure it moves from: two seconds of them at 30 a second.
    static constexpr std::size_t samplesKept = 64;
    using Ticket = std::uint64_t;

    // The guest's exposure is about to be written anew: a target of `kind` begins (before the first call, so that no
    // handler comes first). `asked` is the manual exposure that the device is told to hold.
    void begin(CameraExposureMode kind, std::uint64_t nowNanoseconds, std::optional<ExposureReading> asked = std::nullopt)
    {
        std::lock_guard lock(mutex_);
        Target target;
        target.kind = kind;
        target.writtenAt = nowNanoseconds;
        target.asked = asked;
        // The exposure the device held settled before this write: what a bias that comes with it moves from.
        target.baseline = lastSettled_;
        targets_.push_back(std::move(target));
        while (targets_.size() > targetsKept) targets_.pop_front();
        adjusting_.end();
    }

    // The target that has begun moves the exposure it holds by `stops` (the bias that comes with it): the exposure of a locked
    // target is not settled before the readings have moved by as many stops from the exposure it moves from, the one of the
    // newest frame before the target's sync time, or else the one the device held when the target was written.
    void movesBy(double stops)
    {
        std::lock_guard lock(mutex_);
        if (!targets_.empty() && std::abs(stops) >= leastMoveStops) targets_.back().moveStops = stops;
    }

    // A device call of the target that has begun is about to be made; the ticket its answer carries.
    [[nodiscard]] Ticket call()
    {
        std::lock_guard lock(mutex_);
        const Ticket ticket = ++last_;
        if (!targets_.empty()) targets_.back().pending.push_back(ticket);
        return ticket;
    }

    // The call was applied from the frame at `syncNanoseconds` on (zero: the call was refused, so no frame waits for it).
    void reached(Ticket ticket, std::uint64_t syncNanoseconds)
    {
        std::lock_guard lock(mutex_);
        for (auto target = targets_.begin(); target != targets_.end(); ++target) {
            const auto found = std::find(target->pending.begin(), target->pending.end(), ticket);
            if (found == target->pending.end()) continue;
            target->pending.erase(found);
            if (syncNanoseconds != 0) {
                ++target->answered;
                target->sync = std::max(target->sync, syncNanoseconds);
            } else if (target->pending.empty() && target->answered == 0) {
                // Every call of it was refused: nothing was written, and nothing is waited for.
                targets_.erase(target);
            }
            return;
        }
    }

    // A frame duration the device runs at (its longest) is no longer than the manual exposure asked: the device shortens
    // the exposure to it, and the exposure asked is not the one it holds. The time asked is let go of until the guest writes
    // an exposure again; the sensitivity is not touched.
    void frameDurationCapped(std::uint64_t maximumNanoseconds)
    {
        std::lock_guard lock(mutex_);
        if (targets_.empty() || maximumNanoseconds == 0) return;
        Target& latest = targets_.back();
        if (latest.kind == CameraExposureMode::manual && latest.asked && latest.asked->nanoseconds > maximumNanoseconds)
            latest.asked->nanoseconds = 0;
    }

    // How long a write of the exposure is waited for, from the time it was written: the bound, and two frames of the time a
    // frame takes at the exposure asked and the rate the device runs at (the longer of the two, to two seconds): a device
    // takes a change at a frame of its own choosing, and a long exposure or a slow rate puts its sync time that far on. The
    // one function of the wait; the same budget as the hold of a request that waits for the exposure.
    [[nodiscard]] static constexpr std::uint64_t waitBound(std::uint64_t exposureNanoseconds, std::uint64_t frameNanoseconds) noexcept
    {
        return boundNanoseconds + 2 * std::min(std::max(exposureNanoseconds, frameNanoseconds), slowestNanoseconds);
    }

    // The open of the camera ends: nothing is waited for, and no answer of before counts afterwards. The tickets go on
    // counting, so that a handler of before cannot meet one of after.
    void reset()
    {
        std::lock_guard lock(mutex_);
        targets_.clear();
        lastSettled_.reset();
        adjusting_.end();
    }

    // The exposure of a video frame, and whether it is converged, locked or still searching. Settles the target.
    [[nodiscard]] ExposureDecision resolveFrame(const ExposureFrameInput& in)
    {
        std::lock_guard lock(mutex_);
        const ExposureDecision decision = decideFrame(in);
        if (in.captureNanoseconds && (decision.ae == CameraControlState::converged || decision.ae == CameraControlState::locked))
            lastSettled_ = Seen {reconcileExposure(in.attachment, in.device), exposureAgreesWithAttachment(in.device, in.attachment)};
        return decision;
    }

    // The exposure of a photo: read from the target in force when it was captured, and changing nothing. A photo the
    // device exposed for itself states its own exposure as its file does (the live reading is the preview's, not its).
    [[nodiscard]] ExposureDecision resolvePhoto(const ExposureFrameInput& in) const
    {
        std::lock_guard lock(mutex_);
        const CameraControlState idle = in.deviceAdjusting ? CameraControlState::searching : CameraControlState::converged;
        if (!in.captureNanoseconds) return decided(in, in.attachment, idle);
        // The target in force at the capture: the latest written by then whose change had applied, and no older one once a
        // newer one was written before the photo and is not known to have applied after it (it is unanswered, or answered
        // in part): then the photo states its own.
        const Target* target = nullptr;
        for (auto found = targets_.rbegin(); found != targets_.rend(); ++found) {
            if (found->writtenAt > *in.captureNanoseconds) continue;
            if (found->pending.empty() && found->answered > 0) {
                if (found->sync > *in.captureNanoseconds) continue;
                target = &*found;
            }
            break;
        }
        if (target == nullptr || target->kind == CameraExposureMode::continuousAuto) return decided(in, in.attachment, idle);
        if (target->kind == CameraExposureMode::locked) {
            if (!target->held) return decided(in, in.attachment, CameraControlState::searching);
            // A photo taken before the lock was latched is of the exposure the device had then, which the lock holds only
            // where that is the one the photo's own file states.
            if (target->heldAt && *in.captureNanoseconds < *target->heldAt && !exposureAgreesWithAttachment(*target->held, in.attachment))
                return decided(in, in.attachment, CameraControlState::searching);
            return decided(in, *target->held, CameraControlState::locked);
        }
        // A manual exposure: the device's exact reading is the photo's where the device still holds that exposure.
        const bool current = target == &targets_.back() && in.deviceMode == CameraExposureMode::manual;
        const ExposureReading base = current ? reconcileExposure(in.attachment, in.device) : in.attachment;
        return decided(in, askedWithin(*target, base), CameraControlState::converged);
    }

private:
    // The exposure a bias moves from. `exact` says that it is the device's own reading, which agreed with the frame's attachment
    // and was read before the change applied, and not the standard step that an attachment states (up to a sixth of a stop off).
    struct Seen {
        ExposureReading reading;
        bool exact {};
    };

    // A frame of a target with a bias that was taken before the change was known to apply, to be placed against the sync time
    // once that is known.
    struct Sample {
        std::uint64_t at {};           // the capture time of the frame
        std::uint64_t deliveredAt {};  // the clock when the frame and the device's reading reached the tracker
        ExposureReading attachment;    // what the frame's own attachment states (the device's reading for a part it does not)
        ExposureReading device;        // the device's reading, reconciled with the attachment
        bool agrees {};                // the device's reading agrees with the attachment
    };

    struct Target {
        CameraExposureMode kind {CameraExposureMode::continuousAuto};
        std::uint64_t writtenAt {};
        std::vector<Ticket> pending;  // the calls not answered
        unsigned answered {};         // the calls answered with a sync time
        std::uint64_t sync {};        // the latest of their sync times
        std::optional<ExposureReading> asked;
        std::optional<ExposureReading> held;
        std::optional<std::uint64_t> heldAt;  // the capture time of the frame the lock was latched at
        std::optional<Seen> baseline;         // the exposure the target moves from, when a bias comes with it
        std::deque<Sample> before;            // the frames taken before the target's change applied (to `samplesKept`)
        bool placed {};                       // the exposure the bias moves from is chosen: no frame of before is kept after it
        double moveStops {};                  // the stops the bias moves it by
        ExposureReading candidate;
        unsigned stable {};
        bool settled {};
    };

    ExposureDecision decideFrame(const ExposureFrameInput& in)
    {
        const ExposureReading current = reconcileExposure(in.attachment, in.device);
        if (!in.deviceAdjusting) adjusting_.end();
        if (targets_.empty()) {
            const CameraControlState rest =
                in.deviceMode == CameraExposureMode::locked ? CameraControlState::locked : CameraControlState::converged;
            return decided(in, current, in.deviceAdjusting && !adjustingPastBound(in, current) ? CameraControlState::searching : rest);
        }
        Target& latest = targets_.back();
        // Frames the target has not reached are of the old setting: nothing of the target is stated for them, and they
        // settle nothing, whatever the device already says. A frame before the sync time that the device gave is of the
        // old setting at any age: the wait ends for a call that is not answered, never for a frame it is answered ahead of.
        if (latest.answered > 0 && in.captureNanoseconds && *in.captureNanoseconds < latest.sync) {
            keepForBias(latest, in);
            return decided(in, preserved(in), CameraControlState::searching);
        }
        const bool given_up = in.nowNanoseconds > latest.writtenAt + waitBound(latest.asked ? latest.asked->nanoseconds : 0, in.frameDurationNanoseconds);
        // A frame without a time cannot be placed.
        if (!given_up && (!latest.pending.empty() || !in.captureNanoseconds)) {
            // Where the answer has not come, the frame is kept as well: it may be of the exposure the bias moves from.
            keepForBias(latest, in);
            return decided(in, preserved(in), CameraControlState::searching);
        }
        if (latest.kind == CameraExposureMode::manual && in.deviceMode == CameraExposureMode::manual)
            // What was asked is stated only where the device was told: a write answered in full. One the wait gave up on
            // is the device's reading.
            return decided(in, latest.pending.empty() && latest.answered > 0 ? askedWithin(latest, current) : current,
                           CameraControlState::converged);
        if (latest.kind == CameraExposureMode::locked && in.deviceMode == CameraExposureMode::locked) {
            if (latest.held) return decided(in, *latest.held, CameraControlState::locked);
            if (in.deviceAdjusting) {
                latest.stable = 0;
                return decided(in, current, CameraControlState::searching);
            }
            movedFrom(latest);
            if (!settle(latest, current, given_up)) return decided(in, current, CameraControlState::searching);
            latest.held = current;
            latest.heldAt = in.captureNanoseconds;
            return decided(in, current, CameraControlState::locked);
        }
        if (in.deviceAdjusting) {
            // A device that goes on adjusting with nothing moving has settled, once the wait for it has run out.
            if (!adjustingPastBound(in, current)) {
                latest.stable = 0;
                latest.settled = false;
                return decided(in, current, CameraControlState::searching);
            }
            latest.settled = true;
            return decided(in, current, CameraControlState::converged);
        }
        if (!latest.settled) latest.settled = settle(latest, current, given_up);
        return decided(in, current, latest.settled ? CameraControlState::converged : CameraControlState::searching);
    }

    // A frame that the change of a locked target with a bias has not reached, or may not have (its answer is awaited): kept to the
    // bound, with what the device read, to place against the sync time when the answer is in. A frame that is of the target
    // after the lock was latched, or a target with no bias, is none of it.
    static void keepForBias(Target& target, const ExposureFrameInput& in)
    {
        if (target.kind != CameraExposureMode::locked || target.moveStops == 0.0 || target.placed || target.held || !in.captureNanoseconds)
            return;
        target.before.push_back(Sample {*in.captureNanoseconds, in.nowNanoseconds, preserved(in), reconcileExposure(in.attachment, in.device),
                                        exposureAgreesWithAttachment(in.device, in.attachment)});
        while (target.before.size() > samplesKept) target.before.pop_front();
    }

    // Chooses the exposure that the bias of a target moves from, once every call of it is answered: the newest of the frames
    // strictly before the sync time. A frame states the device's exact reading only where that agreed with its attachment and
    // was read before the sync time (after it, the device has begun to move); a frame that has only the attachment's standard
    // step does not replace an exact reading of the same step, which an earlier frame (or the exposure the target began from)
    // has. None before the sync time leaves the exposure the target began from.
    static void movedFrom(Target& target) noexcept
    {
        if (target.placed || !target.pending.empty() || target.answered == 0) return;
        target.placed = true;
        const auto exactBeforeSync = [&](const Sample& sample) { return sample.agrees && sample.deliveredAt < target.sync; };
        const auto newest = std::find_if(target.before.rbegin(), target.before.rend(), [&](const Sample& sample) { return sample.at < target.sync; });
        if (newest != target.before.rend()) {
            if (exactBeforeSync(*newest)) {
                target.baseline = Seen {newest->device, true};
            } else {
                const auto earlier = std::find_if(newest + 1, target.before.rend(), [&](const Sample& sample) {
                    return sample.at < target.sync && exactBeforeSync(sample) && exposureAgreesWithAttachment(sample.device, newest->attachment);
                });
                if (earlier != target.before.rend())
                    target.baseline = Seen {earlier->device, true};
                else if (!target.baseline || !target.baseline->exact || !exposureAgreesWithAttachment(target.baseline->reading, newest->attachment))
                    target.baseline = Seen {newest->attachment, false};
            }
        }
        target.before.clear();
    }

    // Whether the device that says it adjusts at this frame has done so for longer than the wait, its readings at rest.
    bool adjustingPastBound(const ExposureFrameInput& in, ExposureReading current) noexcept
    {
        return adjusting_.pastBound(in.nowNanoseconds, waitBound(0, in.frameDurationNanoseconds),
                                    {double(current.nanoseconds), double(current.iso), 0.0});
    }

    // Whether a locked target that a bias moves has moved to the exposure it moves to: the product of time and sensitivity
    // is the baseline's moved by the stops of the bias. A target with no bias, or no exposure to move from, has; an automatic
    // one is waited for by the device's own flag that it adjusts, which a lock does not have.
    static bool movedTo(const Target& target, ExposureReading current) noexcept
    {
        if (target.kind != CameraExposureMode::locked || target.moveStops == 0.0 || !target.baseline) return true;
        const double from = double(target.baseline->reading.nanoseconds) * double(target.baseline->reading.iso);
        const double now = double(current.nanoseconds) * double(current.iso);
        if (from <= 0.0 || now <= 0.0) return true;
        return std::abs(std::log2(now / from) - target.moveStops) <= reachedWithinStops;
    }

    // A frame the target has not reached keeps what its own attachment states, and the device's reading only for a part
    // it does not give.
    static ExposureReading preserved(const ExposureFrameInput& in) noexcept
    {
        ExposureReading shown = in.attachment;
        if (shown.nanoseconds == 0) shown.nanoseconds = in.device.nanoseconds;
        if (shown.iso == 0) shown.iso = in.device.iso;
        return shown;
    }

    // A part that is the one asked, within the device's steps, is stated as asked: the guest sees the value it set. A
    // frame that is on its way to it (the device ramps to a new exposure over some frames) states what it was taken with.
    static ExposureReading askedWithin(const Target& target, ExposureReading reading) noexcept
    {
        if (target.asked) {
            if (exposureNearAsked(reading.nanoseconds, target.asked->nanoseconds)) reading.nanoseconds = target.asked->nanoseconds;
            if (exposureNearAsked(reading.iso, target.asked->iso)) reading.iso = target.asked->iso;
        }
        return reading;
    }

    // Counts a reading that stays within the few percent of the one before; whether enough frames have, or the wait has
    // run out (a scene that flickers does not hold the state back for ever).
    static bool settle(Target& target, ExposureReading current, bool givenUp) noexcept
    {
        if (!movedTo(target, current)) {
            // Still short of the exposure the bias moves to: the readings are not at rest there.
            target.stable = 0;
            target.candidate = {};
            return givenUp;
        }
        if (exposureReadingStable(current, target.candidate)) ++target.stable;
        else target.stable = 1;
        target.candidate = current;
        return target.stable >= stableFrames || givenUp;
    }

    static ExposureDecision decided(const ExposureFrameInput& in, ExposureReading reading, CameraControlState ae) noexcept
    {
        ExposureDecision decision;
        decision.reading = reading;
        decision.ae = ae;
        decision.frameDurationNanoseconds =
            in.frameDurationNanoseconds == 0 ? 0 : std::max(in.frameDurationNanoseconds, reading.nanoseconds);
        return decision;
    }

    mutable std::mutex mutex_;
    std::deque<Target> targets_;
    Ticket last_ {};
    std::optional<Seen> lastSettled_;  // the latest frame stated converged or locked
    AdjustmentRun adjusting_;          // the device's flag that it adjusts its exposure, for a frame no target waits on
};

// The white balance a camera states: a device that says it adjusts it is searching for the wait of a write, and has
// converged past it where its gains stay at rest (a flag that never goes out would hold the guest's state searching for
// ever). Kept per open of the camera.
class WhiteBalanceWatch {
public:
    // The state of a frame taken now: the device's flag that it adjusts, whether it holds the white balance locked, and the
    // gains it reads; `frameDurationNanoseconds` is the time a frame takes at the rate the device runs.
    [[nodiscard]] CameraControlState resolve(bool adjusting, bool locked, const std::array<float, 3>& gains, std::uint64_t nowNanoseconds,
                                             std::uint64_t frameDurationNanoseconds)
    {
        std::lock_guard lock(mutex_);
        const CameraControlState rest = locked ? CameraControlState::locked : CameraControlState::converged;
        if (!adjusting) {
            run_.end();
            return rest;
        }
        const bool settled = run_.pastBound(nowNanoseconds, ExposureTracker::waitBound(0, frameDurationNanoseconds),
                                            {double(gains[0]), double(gains[1]), double(gains[2])});
        return settled ? rest : CameraControlState::searching;
    }

    // The open of the camera ends.
    void reset()
    {
        std::lock_guard lock(mutex_);
        run_.end();
    }

private:
    std::mutex mutex_;
    AdjustmentRun run_;
};

// A photo's exposure as the guest sees it: `exposure` holds what the photo's own metadata states (its time and sensitivity,
// zero for one it did not give) and the device's state as read at delivery; the camera's tracker states the time and the
// sensitivity, the frame duration and the state of the exposure, for the target in force when the photo was captured, and
// changes nothing of it. `capturedAt` is the photo's own timestamp on the capture's clock.
[[nodiscard]] inline CameraExposure stillStatedBy(const ExposureTracker& tracker, CameraExposure exposure,
                                                  std::optional<std::int64_t> capturedAt, std::uint64_t nowNanoseconds,
                                                  ExposureReading device, CameraExposureMode deviceMode, bool deviceAdjusting)
{
    ExposureFrameInput input;
    if (capturedAt && *capturedAt >= 0) input.captureNanoseconds = std::uint64_t(*capturedAt);
    input.nowNanoseconds = nowNanoseconds;
    input.attachment = {exposure.exposureNanoseconds, exposure.iso};
    input.device = device;
    input.deviceMode = deviceMode;
    input.deviceAdjusting = deviceAdjusting;
    input.frameDurationNanoseconds = exposure.frameDurationNanoseconds;
    const ExposureDecision decision = tracker.resolvePhoto(input);
    exposure.exposureNanoseconds = decision.reading.nanoseconds;
    exposure.iso = decision.reading.iso;
    exposure.ae = decision.ae;
    exposure.frameDurationNanoseconds = decision.frameDurationNanoseconds;
    return exposure;
}

}  // namespace uml::platform
