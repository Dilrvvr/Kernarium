// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

// What the Apple backend writes for a camera's exposure and when the exposure
// it reports is settled, as pure code: the backend (apple/camera_capture.mm)
// calls it and the tests call the same.

#include "camera.hpp"

#include <algorithm>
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

// The duration in whole nanoseconds that is never shorter than `duration` (its ceiling) and the one never longer (its
// floor): the range a camera states to the guest is the one its device takes, not a nanosecond outside it.
[[nodiscard]] inline std::uint64_t exposureNanosecondsCeiling(ExposureDuration duration) noexcept
{
    if (!exposureDurationUsable(duration)) return 0;
    const __int128 scaled = __int128(duration.value) * 1'000'000'000 + duration.timescale - 1;
    return std::uint64_t(scaled / duration.timescale);
}

[[nodiscard]] inline std::uint64_t exposureNanosecondsFloor(ExposureDuration duration) noexcept
{
    if (!exposureDurationUsable(duration)) return 0;
    return std::uint64_t(__int128(duration.value) * 1'000'000'000 / duration.timescale);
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
[[nodiscard]] inline bool exposureModeChanged(const CameraSettings& held, const CameraSettings& wanted, bool applied, bool force) noexcept
{
    return force || !applied || wanted.exposureMode != held.exposureMode || wanted.exposureNanoseconds != held.exposureNanoseconds ||
        wanted.iso != held.iso || wanted.aeRegion != held.aeRegion;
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
// second within one percent.
[[nodiscard]] inline bool exposureTimeAgrees(std::uint64_t deviceNanoseconds, std::uint64_t frameNanoseconds) noexcept
{
    if (deviceNanoseconds == 0 || frameNanoseconds == 0) return false;
    const double device = double(deviceNanoseconds), frame = double(frameNanoseconds);
    if (std::abs(device - frame) <= 1.0) return true;
    if (frame > 1e9) return std::abs(device - frame) <= 0.01 * frame + 1.0;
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

// The exposure a frame (or a photo) states from its own attachment and the device's exact reading. The device's reading
// replaces the attachment's standard step (a sensitivity of 56 is not stated as 50, nor 19.7 ms as 19.6) only when both
// parts that the attachment gives agree with it: a device that has moved on since the frame was taken (it ramps over some
// frames) agrees with neither, and one part that happens to agree is no reason to state the other from a later exposure.
// A part the attachment does not give is the device's.
[[nodiscard]] inline ExposureReading reconcileExposure(ExposureReading attachment, ExposureReading device) noexcept
{
    const bool timeOk = attachment.nanoseconds == 0 || exposureTimeAgrees(device.nanoseconds, attachment.nanoseconds);
    const bool isoOk = attachment.iso == 0 || exposureSensitivityAgrees(device.iso, attachment.iso);
    const bool borrow = timeOk && isoOk;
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
//     within a few percent for three frames after the sync time. Until then it is searching and nothing is latched. A lock
//     latches the exposure at the first settled frame and holds it for the life of the target: a frame taken while an
//     output is added, or a sensor step of a few percent, is the same lock's.
//   - A photo reads the target in force at its own capture time and changes nothing of it.
// A write is answered by the ticket the call gave: an answer that no call waits for (a second one, one for a target
// given up, one from before a reset) counts for nothing. Frames and the handlers are on different threads. A handler that
// never comes (a device that went away) lets go of the wait after a bound, and a target written after that starts afresh.
class ExposureTracker {
public:
    static constexpr std::uint64_t boundNanoseconds = 1'000'000'000;
    static constexpr unsigned stableFrames = 3;
    static constexpr std::size_t targetsKept = 8;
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
        targets_.push_back(std::move(target));
        while (targets_.size() > targetsKept) targets_.pop_front();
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

    // The open of the camera ends: nothing is waited for, and no answer of before counts afterwards. The tickets go on
    // counting, so that a handler of before cannot meet one of after.
    void reset()
    {
        std::lock_guard lock(mutex_);
        targets_.clear();
    }

    // The exposure of a video frame, and whether it is converged, locked or still searching. Settles the target.
    [[nodiscard]] ExposureDecision resolveFrame(const ExposureFrameInput& in)
    {
        std::lock_guard lock(mutex_);
        const ExposureReading current = reconcileExposure(in.attachment, in.device);
        if (targets_.empty()) return decided(in, current, in.deviceAdjusting ? CameraControlState::searching
                                                          : (in.deviceMode == CameraExposureMode::locked ? CameraControlState::locked
                                                                                                         : CameraControlState::converged));
        Target& latest = targets_.back();
        const bool given_up = in.nowNanoseconds > latest.writtenAt + boundNanoseconds;
        // Frames the target has not reached are of the old setting: nothing of the target is stated for them, and they
        // settle nothing, whatever the device already says. A frame without a time cannot be placed.
        if (!given_up &&
            (!latest.pending.empty() || !in.captureNanoseconds || (latest.answered > 0 && *in.captureNanoseconds < latest.sync)))
            return decided(in, preserved(in), CameraControlState::searching);
        if (latest.kind == CameraExposureMode::manual && in.deviceMode == CameraExposureMode::manual)
            return decided(in, askedWithin(latest, current), CameraControlState::converged);
        if (latest.kind == CameraExposureMode::locked && in.deviceMode == CameraExposureMode::locked) {
            if (latest.held) return decided(in, *latest.held, CameraControlState::locked);
            if (in.deviceAdjusting) {
                latest.stable = 0;
                return decided(in, current, CameraControlState::searching);
            }
            if (!settle(latest, current, given_up)) return decided(in, current, CameraControlState::searching);
            latest.held = current;
            return decided(in, current, CameraControlState::locked);
        }
        if (in.deviceAdjusting) {
            latest.stable = 0;
            latest.settled = false;
            return decided(in, current, CameraControlState::searching);
        }
        if (!latest.settled) latest.settled = settle(latest, current, given_up);
        return decided(in, current, latest.settled ? CameraControlState::converged : CameraControlState::searching);
    }

    // The exposure of a photo: read from the target in force when it was captured, and changing nothing. A photo the
    // device exposed for itself states its own exposure as its file does (the live reading is the preview's, not its).
    [[nodiscard]] ExposureDecision resolvePhoto(const ExposureFrameInput& in) const
    {
        std::lock_guard lock(mutex_);
        const CameraControlState idle = in.deviceAdjusting ? CameraControlState::searching : CameraControlState::converged;
        if (!in.captureNanoseconds) return decided(in, in.attachment, idle);
        // The latest target that was answered in full by the time of the capture.
        const Target* target = nullptr;
        for (auto found = targets_.rbegin(); found != targets_.rend(); ++found)
            if (found->pending.empty() && found->answered > 0 && found->sync <= *in.captureNanoseconds) {
                target = &*found;
                break;
            }
        if (target == nullptr || target->kind == CameraExposureMode::continuousAuto) return decided(in, in.attachment, idle);
        if (target->kind == CameraExposureMode::locked) {
            if (target->held) return decided(in, *target->held, CameraControlState::locked);
            return decided(in, in.attachment, CameraControlState::searching);
        }
        // A manual exposure: the device's exact reading is the photo's where the device still holds that exposure.
        const bool current = target == &targets_.back() && in.deviceMode == CameraExposureMode::manual;
        const ExposureReading base = current ? reconcileExposure(in.attachment, in.device) : in.attachment;
        return decided(in, askedWithin(*target, base), CameraControlState::converged);
    }

private:
    struct Target {
        CameraExposureMode kind {CameraExposureMode::continuousAuto};
        std::uint64_t writtenAt {};
        std::vector<Ticket> pending;  // the calls not answered
        unsigned answered {};         // the calls answered with a sync time
        std::uint64_t sync {};        // the latest of their sync times
        std::optional<ExposureReading> asked;
        std::optional<ExposureReading> held;
        ExposureReading candidate;
        unsigned stable {};
        bool settled {};
    };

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
};

}  // namespace uml::platform
