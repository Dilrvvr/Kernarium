// SPDX-License-Identifier: Apache-2.0
//
// How a capture request's settings become the camera's V4L2 controls, and how
// the metadata of an exposure becomes the request's results. The planner keeps
// what it last wrote so that a request writes only what changed (the camera's
// controls apply as soon as the host can apply them, and the metadata record
// says what applied). Android's enumerations are written here as numbers; the
// HAL's glue checks each against the platform's header at compile time.
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

#include "camera_abi.hpp"
#include "camera_plan.hpp"

namespace andarium::camera {

namespace android_value {
// ANDROID_CONTROL_AE_MODE_*
constexpr std::uint8_t ae_off = 0, ae_on = 1, ae_on_auto_flash = 2, ae_on_always_flash = 3;
// ANDROID_CONTROL_AF_MODE_*
constexpr std::uint8_t af_off = 0, af_auto = 1, af_macro = 2, af_continuous_video = 3, af_continuous_picture = 4;
// ANDROID_CONTROL_AF_TRIGGER_*
constexpr std::uint8_t af_trigger_idle = 0, af_trigger_start = 1, af_trigger_cancel = 2;
// ANDROID_CONTROL_AE_PRECAPTURE_TRIGGER_*
constexpr std::uint8_t ae_trigger_idle = 0, ae_trigger_start = 1, ae_trigger_cancel = 2;
// ANDROID_CONTROL_AWB_MODE_*
constexpr std::uint8_t awb_off = 0, awb_auto = 1, awb_incandescent = 2, awb_fluorescent = 3, awb_warm_fluorescent = 4,
                       awb_daylight = 5, awb_cloudy_daylight = 6, awb_twilight = 7, awb_shade = 8;
// ANDROID_FLASH_MODE_*
constexpr std::uint8_t flash_off = 0, flash_single = 1, flash_torch = 2;
// ANDROID_SENSOR_TEST_PATTERN_MODE_*
constexpr std::uint8_t pattern_off = 0, pattern_solid_color = 1, pattern_black = 5;
// ANDROID_SCALER_ROTATE_AND_CROP_*
constexpr std::uint8_t rotate_none = 0, rotate_90 = 1, rotate_180 = 2, rotate_270 = 3, rotate_auto = 4;
// ANDROID_CONTROL_AE_STATE_*
constexpr std::uint32_t ae_state_inactive = 0, ae_state_searching = 1, ae_state_converged = 2, ae_state_locked = 3,
                        ae_state_flash_required = 4, ae_state_precapture = 5;
// ANDROID_CONTROL_AF_STATE_*
constexpr std::uint32_t af_state_inactive = 0, af_state_passive_scan = 1, af_state_passive_focused = 2,
                        af_state_active_scan = 3, af_state_focused_locked = 4, af_state_not_focused_locked = 5,
                        af_state_passive_unfocused = 6;
// ANDROID_CONTROL_AWB_STATE_*
constexpr std::uint32_t awb_state_inactive = 0, awb_state_searching = 1, awb_state_converged = 2, awb_state_locked = 3;
// ANDROID_FLASH_STATE_*
constexpr std::uint32_t flash_state_unavailable = 0, flash_state_ready = 2;
} // namespace android_value

// A region in the pixels of the active array and a weight, as Android states it.
struct Region {
    std::int32_t x_min = 0, y_min = 0, x_max = 0, y_max = 0, weight = 0;
    friend bool operator==(const Region&, const Region&) = default;
};

// The settings of one request that reach the camera.
struct Request {
    std::uint8_t ae_mode = android_value::ae_on;
    bool ae_lock = false;
    std::int32_t ae_compensation_steps = 0; // in units of the EV step
    std::int64_t exposure_ns = 0;
    std::int32_t sensitivity = 0;
    std::uint8_t ae_precapture_trigger = android_value::ae_trigger_idle;
    std::uint8_t af_mode = android_value::af_continuous_picture;
    std::uint8_t af_trigger = android_value::af_trigger_idle;
    float focus_distance = 0.0f; // dioptres
    std::uint8_t awb_mode = android_value::awb_auto;
    bool awb_lock = false;
    std::array<float, 4> wb_gains = {1.0f, 1.0f, 1.0f, 1.0f}; // red, green even, green odd, blue
    float zoom_ratio = 1.0f;
    std::uint8_t flash_mode = android_value::flash_off;
    std::uint8_t test_pattern = android_value::pattern_off;
    std::uint8_t rotate_and_crop = android_value::rotate_none;
    std::uint8_t jpeg_quality = 95;
    bool video_stabilization = false;
    Region ae_region;
    Region af_region;
};

// What the camera accepts (from its description).
struct Limits {
    std::uint32_t flags = 0;
    std::uint32_t array_width = 0;
    std::uint32_t array_height = 0;
    std::uint32_t max_wb_gain_q16 = 0;
    std::uint32_t min_focus_distance_mm = 0;
    std::uint32_t zoom_min_q16 = 0;
    std::uint32_t zoom_max_q16 = 0;
    std::uint64_t exposure_min_ns = 0;
    std::uint64_t exposure_max_ns = 0;
    std::uint32_t iso_min = 0;
    std::uint32_t iso_max = 0;
    bool manual_sensor = false;
    bool has_jpeg = true;

    static Limits of(const abi::Desc& desc, const Capabilities& caps, const Size& array) noexcept
    {
        Limits limits;
        limits.flags = desc.flags;
        limits.array_width = array.width;
        limits.array_height = array.height;
        limits.max_wb_gain_q16 = desc.max_wb_gain_q16;
        limits.min_focus_distance_mm = desc.min_focus_distance_mm;
        limits.zoom_min_q16 = desc.zoom_min_q16;
        limits.zoom_max_q16 = desc.zoom_max_q16;
        limits.exposure_min_ns = desc.exposure_min_ns;
        limits.exposure_max_ns = desc.exposure_max_ns;
        limits.iso_min = desc.iso_min;
        limits.iso_max = desc.iso_max;
        limits.manual_sensor = caps.manual_sensor;
        return limits;
    }
};

// One control to write: a value, or the five words of a region.
struct ControlWrite {
    std::uint32_t id = 0;
    std::int64_t value = 0;
    std::array<std::uint32_t, abi::region_words> region{};
    bool is_region = false;
    friend bool operator==(const ControlWrite&, const ControlWrite&) = default;
};

// The V4L2 white-balance preset (V4L2_WHITE_BALANCE_*) of an Android AWB mode, or
// nothing for a mode that is not a preset the host offers (it has no warm
// fluorescent and no twilight).
inline std::optional<std::int64_t> awb_preset(std::uint8_t mode) noexcept
{
    switch (mode) {
    case android_value::awb_incandescent: return abi::v4l2_value::white_balance_incandescent;
    case android_value::awb_fluorescent: return abi::v4l2_value::white_balance_fluorescent;
    case android_value::awb_daylight: return abi::v4l2_value::white_balance_daylight;
    case android_value::awb_cloudy_daylight: return abi::v4l2_value::white_balance_cloudy;
    case android_value::awb_shade: return abi::v4l2_value::white_balance_shade;
    default: return std::nullopt;
    }
}

// The device's rotate-and-crop menu value of an Android mode.
inline std::int64_t rotate_value(std::uint8_t mode) noexcept
{
    switch (mode) {
    case android_value::rotate_90: return 1;
    case android_value::rotate_180: return 2;
    case android_value::rotate_270: return 3;
    case android_value::rotate_auto: return abi::v4l2_value::rotate_automatic;
    default: return 0;
    }
}

// An Android region (pixels of the active array) as the device's five words.
inline std::array<std::uint32_t, abi::region_words> region_words(const Region& region, const Limits& limits) noexcept
{
    std::array<std::uint32_t, abi::region_words> words{};
    if (region.weight <= 0 || limits.array_width == 0 || limits.array_height == 0) return words;
    const double width = limits.array_width, height = limits.array_height;
    const double x0 = std::clamp(double(region.x_min) / width, 0.0, 1.0);
    const double y0 = std::clamp(double(region.y_min) / height, 0.0, 1.0);
    const double x1 = std::clamp(double(region.x_max) / width, 0.0, 1.0);
    const double y1 = std::clamp(double(region.y_max) / height, 0.0, 1.0);
    if (x1 <= x0 || y1 <= y0) return words;
    words[0] = to_q16(x0);
    words[1] = to_q16(y0);
    words[2] = to_q16(x1 - x0);
    words[3] = to_q16(y1 - y0);
    words[4] = std::uint32_t(std::min(region.weight, 1000));
    return words;
}

// Two readings of one part of an exposure (its time, its sensitivity, or one asked) that state the same value: the second is
// within three percent of the first.
[[nodiscard]] inline bool reading_alike(double first, double now) noexcept
{
    return first > 0.0 && std::abs(now - first) <= 0.03 * first;
}

// The time of the frame a record is of, for the waits that are counted in the frames' time: a frame lasts as long as its exposure
// (the host states the rate's interval, which a long exposure outlasts), and one whose interval is not known is a 30th of a second.
// No longer than ten seconds, which is past every wait it is counted into: their sums do not wrap.
[[nodiscard]] inline std::uint64_t frame_time_ns(const abi::Meta& meta) noexcept
{
    constexpr std::uint64_t unknown_ns = 33'333'334, longest_ns = 10'000'000'000;
    return std::min(std::max(meta.frame_duration_ns != 0 ? meta.frame_duration_ns : unknown_ns, meta.exposure_ns), longest_ns);
}

// Whether the host's exposure has stopped changing, from what its records read, by the rule the host settles its own exposure with
// (exposure_control.hpp): a run of records whose time, sensitivity and product of the two are each within a few percent of the
// run's first (a ramp that creeps along by less than that a record does not stay within it, nor one that moves both parts a
// little), lasting `span_ns` of frames with `results` records at least. A record without readings (a host that has none, a camera
// that is black) says nothing, and ends the run; a still's record is of its own exposure, and its state is no answer.
class SteadyExposure {
public:
    // The records a run holds at least: iOS pauses two frames at a step on its way to a value.
    static constexpr unsigned results = 3;
    // The time of the frames from the run's first record to its newest: a time, since a ramping device moves as far in a tenth of
    // a second at any rate, and a number of records is a shorter time the faster the rate.
    static constexpr std::uint64_t span_ns = 100'000'000;
    // The time of the frames after the camera is opened, and after a write that moves the exposure, whose records are of the
    // old exposure or of the device not having begun to move (the frames in flight and the time it takes to react): as long as
    // the host's own settle passes over, so a time too.
    static constexpr std::uint64_t ns_after_a_write = 200'000'000;
    // A frame's duration is a whole number of nanoseconds, rounded down: three frames at 30 a second are 1 ns short of 100 ms.
    static constexpr std::uint64_t rounding_ns = 1'000'000;

    // The run starts over: a precapture trigger counts the records from its own request on.
    void restart() noexcept { run_ = 0; }

    // A write that the frames do not have yet, or an open of the camera.
    void pass_over() noexcept
    {
        skip_ns_ = ns_after_a_write;
        passed_ = true;
        run_ = 0;
    }

    // Counts a record. Whether it is passed over, one of the old exposure or a still's: its state says nothing of the new one.
    bool note(const abi::Meta& meta) noexcept
    {
        // A still's record counts for nothing, its sequence and its place among the records passed over included.
        if ((meta.flags & abi::frame_flag::still) != 0) return true;
        if (meta.sequence != 0 && meta.sequence == sequence_) return passed_; // a record that has been counted
        sequence_ = meta.sequence;
        passed_ = skip_ns_ > rounding_ns;
        const std::uint64_t frame_ns = frame_time_ns(meta);
        if (passed_) {
            skip_ns_ -= std::min(skip_ns_, frame_ns);
            return true;
        }
        if (meta.exposure_ns == 0 || meta.iso == 0) {
            run_ = 0;
            return false;
        }
        const double product = double(meta.exposure_ns) * double(meta.iso);
        if (run_ == 0 || !reading_alike(double(exposure_ns_), double(meta.exposure_ns)) ||
            !reading_alike(double(iso_), double(meta.iso)) || !reading_alike(double(exposure_ns_) * double(iso_), product)) {
            exposure_ns_ = meta.exposure_ns;
            iso_ = meta.iso;
            run_ = 1;
            run_ns_ = 0;
            return false;
        }
        ++run_;
        run_ns_ += frame_ns;
        return false;
    }

    [[nodiscard]] bool steady() const noexcept { return run_ >= results && run_ns_ + rounding_ns >= span_ns; }

    void reset() noexcept { *this = SteadyExposure{}; }

private:
    std::uint64_t exposure_ns_ = 0; // the first record of the run
    std::uint32_t iso_ = 0;
    std::uint64_t sequence_ = 0;
    unsigned run_ = 0;
    std::uint64_t run_ns_ = 0; // the time of the frames after the run's first
    std::uint64_t skip_ns_ = 0;
    bool passed_ = false; // the newest record, or the one before a write that no record has followed
};

// Plans the writes of each request.
class ControlPlanner {
public:
    // An open of the camera (and a new stream set of it) starts a planner, whose first records may be of the exposure before.
    explicit ControlPlanner(const Limits& limits, float ev_step = 1.0f / 3.0f) : limits_(limits), ev_step_(ev_step)
    {
        steady_.pass_over();
    }

    // The writes this request needs, given what was written before it (what the
    // caller has committed). A trigger writes at every request that carries it.
    // The planner remembers nothing about a write until commit(): a write the
    // camera refused or never received is planned again.
    std::vector<ControlWrite> plan(const Request& request)
    {
        std::vector<ControlWrite> writes;
        const bool manual_exposure = manual_exposure_of(request);

        // The device applies each control as it arrives (one message each), and a manual exposure is applied with the time
        // and the sensitivity it holds then: the manual mode is the write that applies it, so it comes after the values, and
        // a request changes the exposure once, not once for the mode and again for each value. Leaving manual is one write.
        if (manual_exposure) {
            value(writes, abi::cid::exposure_ns, clamp_exposure(request.exposure_ns));
            value(writes, abi::cid::iso, clamp_iso(request.sensitivity));
            value(writes, abi::cid::iso_sensitivity_auto, abi::v4l2_value::iso_manual);
            value(writes, abi::cid::exposure_auto, abi::v4l2_value::exposure_manual);
        } else {
            value(writes, abi::cid::exposure_auto, abi::v4l2_value::exposure_auto);
            value(writes, abi::cid::iso_sensitivity_auto, abi::v4l2_value::iso_automatic);
        }

        const bool has_af = (limits_.flags & abi::feature::autofocus) != 0;
        const bool continuous = request.af_mode == android_value::af_continuous_picture ||
            request.af_mode == android_value::af_continuous_video;
        const bool scanning_mode = request.af_mode == android_value::af_auto || request.af_mode == android_value::af_macro;
        if (has_af && (!last_af_mode_ || *last_af_mode_ != request.af_mode)) {
            // A new mode starts over: the lock and the scan of the old one end, and a
            // manual lens goes where the request says, though a scan may have moved it.
            focus_locked_ = focus_lock_waits_ = false;
            af_engaged_ = false;
            if (!continuous && !scanning_mode) forget(abi::cid::focus_absolute);
            last_af_mode_ = request.af_mode;
        }

        std::int64_t locks = 0;
        if (request.ae_lock) locks |= abi::v4l2_value::lock_exposure;
        if (request.awb_lock) locks |= abi::v4l2_value::lock_white_balance;
        if (focus_locked_) locks |= abi::v4l2_value::lock_focus;

        // Focus. With FOCUS_AUTO off the host's lens holds, a press of the focus
        // button runs one scan and a written distance moves it. The press and the
        // cancel are the request's last write, so that the scan runs with the
        // region, locks, white balance and zoom the request states, and no later
        // write of this request disturbs it.
        std::optional<ControlWrite> scan;
        if (has_af) {
            value(writes, abi::cid::focus_auto, continuous ? 1 : 0);
            if (!continuous && !scanning_mode && (limits_.flags & abi::feature::manual_focus))
                value(writes, abi::cid::focus_absolute, focus_of(request.focus_distance));
            if (request.af_trigger == android_value::af_trigger_start) {
                if (continuous) {
                    // A lock stops the host's lens where it is: a picture trigger that finds it scanning is locked when
                    // the scan has ended (af_state_of), as Android's table has it. A video trigger locks at once. A scan
                    // that begins on the trigger's own frame is locked where it is: the trigger is planned before that frame.
                    if (!focus_locked_) {
                        focus_lock_waits_ = request.af_mode == android_value::af_continuous_picture && host_scanning_;
                        if (!focus_lock_waits_) {
                            focus_locked_ = true;
                            locks |= abi::v4l2_value::lock_focus;
                        }
                    }
                } else if (scanning_mode) {
                    scan = ControlWrite{abi::cid::auto_focus_start, 1, {}, false};
                    af_engaged_ = true;
                }
            } else if (request.af_trigger == android_value::af_trigger_cancel) {
                focus_locked_ = focus_lock_waits_ = false;
                locks &= ~abi::v4l2_value::lock_focus;
                if (scanning_mode) {
                    scan = ControlWrite{abi::cid::auto_focus_stop, 1, {}, false};
                    af_engaged_ = false;
                }
            }
            region(writes, abi::cid::af_region, request.af_region, last_af_words_);
        }
        value(writes, abi::cid::lock_3a, locks);
        // The bias after the lock: a request that locks and moves the bias in one (an application that locks the exposure and
        // reads the effect of a bias on it) has the device lock first and move the locked exposure by the bias, which it does
        // exactly; the bias first would be taken back by the lock that follows it.
        if (!manual_exposure) value(writes, abi::cid::auto_exposure_bias, bias_of(request.ae_compensation_steps));

        // White balance.
        const bool manual_white_balance =
            request.awb_mode == android_value::awb_off && (limits_.flags & abi::feature::manual_white_balance);
        if (manual_white_balance) {
            value(writes, abi::cid::auto_white_balance, 0);
            value(writes, abi::cid::wb_gain_red, gain_of(request.wb_gains[0]));
            value(writes, abi::cid::wb_gain_green, gain_of(0.5f * (request.wb_gains[1] + request.wb_gains[2])));
            value(writes, abi::cid::wb_gain_blue, gain_of(request.wb_gains[3]));
        } else if (const auto preset = awb_preset(request.awb_mode);
                   preset && (limits_.flags & abi::feature::manual_white_balance)) {
            value(writes, abi::cid::auto_white_balance, 0);
            value(writes, abi::cid::auto_n_preset_white_balance, *preset);
        } else {
            value(writes, abi::cid::auto_white_balance, 1);
        }

        region(writes, abi::cid::ae_region, request.ae_region, last_ae_words_);

        if (limits_.flags & abi::feature::zoom) value(writes, abi::cid::zoom_q16, zoom_of(request.zoom_ratio));

        // Flash: a torch lights the lens at once, a single flash is for the still. The request's flash mode counts only
        // when the AE mode leaves the flash to it (OFF or ON): under an auto-flash or always-flash AE mode the AE mode
        // decides and the flash mode is ignored, so a torch the application asks for there is not lit.
        const bool flash_mode_counts = flash_mode_counts_in(request.ae_mode);
        if (limits_.flags & abi::feature::torch)
            value(writes, abi::cid::flash_led_mode,
                  lights_torch(request) ? abi::v4l2_value::flash_led_torch : abi::v4l2_value::flash_led_off);
        if (limits_.flags & abi::feature::flash) {
            std::int64_t still = 0;
            if (request.ae_mode == android_value::ae_on_always_flash ||
                (flash_mode_counts && request.flash_mode == android_value::flash_single))
                still = 2;
            else if (request.ae_mode == android_value::ae_on_auto_flash)
                still = 1;
            value(writes, abi::cid::still_flash, still);
        }

        value(writes, abi::cid::test_pattern,
              request.test_pattern == android_value::pattern_off ? 0 : 1);
        value(writes, abi::cid::rotate_and_crop, rotate_value(request.rotate_and_crop));
        value(writes, abi::cid::image_stabilization, request.video_stabilization ? 1 : 0);
        if (limits_.has_jpeg)
            value(writes, abi::cid::jpeg_compression_quality, std::clamp<std::int64_t>(request.jpeg_quality, 1, 100));
        if (scan) writes.push_back(*scan);
        return writes;
    }

    // Records that the camera accepted a write, so that the next plan leaves it
    // out until the request changes it.
    void commit(const ControlWrite& write)
    {
        if (write.is_region) {
            if (write.id == abi::cid::ae_region) last_ae_words_ = write.region;
            else if (write.id == abi::cid::af_region) last_af_words_ = write.region;
            return;
        }
        for (auto& entry : last_)
            if (entry.first == write.id) {
                entry.second = write.value;
                return;
            }
        last_.emplace_back(write.id, write.value);
    }

    // Forgets what was written (the camera was closed or its stream restarted).
    void reset()
    {
        last_.clear();
        last_ae_words_ = last_af_words_ = {};
        focus_locked_ = focus_lock_waits_ = host_scanning_ = false;
        af_engaged_ = false;
        precapture_ = false;
        precapture_ns_ = 0;
        precapture_results_ = 0;
        last_ae_mode_.reset();
        last_ae_compensation_.reset();
        compensation_settling_ = false;
        reported_ae_ = android_value::ae_state_inactive;
        steady_.reset();
        steady_.pass_over();
        last_ae_lock_.reset();
        last_ae_region_.reset();
        last_torch_.reset();
        last_af_mode_.reset();
        af_phase_ = AfPhase::idle;
        last_result_af_mode_.reset();
        precapture_end_ = focus_end_ = nullptr;
    }

    // How the precapture sequence, and the focus sequence, that ended with the last result ended (nullptr: none did), and the
    // results after the trigger's it took: what the HAL logs, since an application sees only the states.
    [[nodiscard]] const char* precapture_end() const noexcept { return precapture_end_; }
    [[nodiscard]] unsigned precapture_results() const noexcept { return precapture_results_; }
    [[nodiscard]] const char* focus_end() const noexcept { return focus_end_; }
    [[nodiscard]] unsigned focus_results() const noexcept { return af_results_; }

    // A scan the request asked for (AF mode auto or macro, a trigger) is under way
    // or done, and no cancel or mode change has ended it.
    [[nodiscard]] bool af_engaged() const noexcept { return af_engaged_; }

    // The AE state a request's result reports for the host's own, the results taken in order, so that no result follows another
    // by a step that Android's CONTROL_AE_STATE table does not have. The host's, except in these cases:
    //  - A precapture trigger (START) of an automatic exposure that is not already locked starts a sequence (the AE state is
    //    PRECAPTURE from any state but LOCKED; with the lock on and the state LOCKED the trigger is ignored). The sequence
    //    reports PRECAPTURE for the request that triggers it and for every later result until the host's exposure is settled
    //    (CONVERGED, or FLASH_REQUIRED, with the lock off and of a record that is not passed over; LOCKED when the request holds
    //    it) or, with the lock off, has stopped changing (SteadyExposure: the host goes on saying it adjusts after its readings
    //    have stopped, and applications wait out the sequence before they take a picture): the table has no step from
    //    PRECAPTURE to SEARCHING, INACTIVE or (with the lock off) LOCKED. The result that ends it is LOCKED when the request
    //    holds the lock and otherwise the host's own state, or
    //    CONVERGED where the host still says it searches. A sequence that nothing ends stops at the first result at or past
    //    `precapture_limit_ns` of frames (a time: the number of frames is a different time at 10 and at 30 a second) or, at a
    //    high frame rate, `precapture_results_limit` results (CTS gives up waiting for an AE that is stable after 100), with
    //    CONVERGED, or LOCKED when the request holds the lock; SEARCHING may follow CONVERGED. An open of the camera, a change
    //    from a manual to an automatic exposure, a change of the compensation or of the metering region, a released lock and a
    //    switched torch are ones the frames do not have yet.
    //  - A cancel (CANCEL) ends a sequence under way with INACTIVE, and a change of the AE mode ends it the same way (a change
    //    of the mode resets the state to INACTIVE). Neither does anything to a lock that holds.
    //  - A lock that was reported (LOCKED) and is still asked for stays LOCKED, whatever the host's state says, except after a
    //    request that changes the compensation: the device moves a locked exposure by it (CONTROL_AE_LOCK), and the results say
    //    the host's state until its exposure has settled again. That is the third LOCKED in a row after a SEARCHING: the
    //    LOCKED of before the change (results of frames taken before the host had the change) is no confirmation of it,
    //    and a single one between SEARCHING results is not either. A host that says nothing but LOCKED has moved nothing,
    //    and the lock is held again after `compensation_limit_ns` (a time: the results are of frames) or
    //    `compensation_results_limit` results.
    //  - A still's state ends neither this wait nor a precapture that waits for LOCKED: it may be taken with the lock of
    //    before.
    //  - An AE mode that is off has no state: INACTIVE.
    // `meta` is the record the result is of: the host's state, its readings and the time of its frame (0 when unknown).
    [[nodiscard]] std::uint32_t ae_state_of(const Request& request, const abi::Meta& meta) noexcept
    {
        using namespace android_value;
        const std::uint32_t host_state = meta.ae_state;
        const std::uint64_t frame_ns = frame_time_ns(meta);
        precapture_end_ = nullptr;
        const bool released = last_ae_lock_.value_or(false) && !request.ae_lock;
        const bool region_moved = last_ae_region_ && !(*last_ae_region_ == request.ae_region);
        const bool torch = lights_torch(request);
        const bool torch_switched = last_torch_ && *last_torch_ != torch;
        last_ae_lock_ = request.ae_lock;
        last_ae_region_ = request.ae_region;
        last_torch_ = torch;
        const bool had_precapture = precapture_;
        const bool mode_changed = last_ae_mode_ && *last_ae_mode_ != request.ae_mode;
        const bool left_manual = mode_changed && *last_ae_mode_ == ae_off;
        last_ae_mode_ = request.ae_mode;
        const bool compensation_changed = last_ae_compensation_ && *last_ae_compensation_ != request.ae_compensation_steps;
        last_ae_compensation_ = request.ae_compensation_steps;
        if (compensation_changed) {
            compensation_settling_ = true;
            compensation_searched_ = false;
            compensation_locked_run_ = 0;
            compensation_ns_ = 0;
            compensation_results_ = 0;
        }
        if (compensation_changed || region_moved || released || left_manual || torch_switched) steady_.pass_over();
        if (request.ae_mode == ae_off) {
            steady_.restart();
            precapture_ = false;
            compensation_settling_ = false;
            return reported_ae_ = ae_state_inactive;
        }
        const bool lock_holds = request.ae_lock && (reported_ae_ == ae_state_locked || host_state == ae_state_locked);
        bool ended = mode_changed && had_precapture;
        if (mode_changed) precapture_ = false;
        if (request.ae_precapture_trigger == ae_trigger_cancel && !lock_holds) {
            ended = ended || precapture_;
            precapture_ = false;
        }
        bool triggered = false;
        if (request.ae_precapture_trigger == ae_trigger_start && (precapture_ || !lock_holds)) {
            precapture_ = true;
            precapture_ns_ = 0;
            precapture_results_ = 0;
            steady_.restart();
            triggered = true;
        }
        const bool passed_over = steady_.note(meta);
        // A still's state says nothing of a lock under way: it may be taken with the lock of before.
        const bool still = (meta.flags & abi::frame_flag::still) != 0;
        if (precapture_) {
            if (triggered) return reported_ae_ = ae_state_precapture;
            precapture_ns_ += frame_ns;
            ++precapture_results_;
            // A request that holds the lock waits for the host's LOCKED: a CONVERGED of a frame from before the host had it is
            // no answer. Without a lock, the same holds of a record that is passed over.
            const bool settled = request.ae_lock ? !still && host_state == ae_state_locked
                                                 : !passed_over && (host_state == ae_state_converged ||
                                                                    host_state == ae_state_flash_required);
            // A lock has an answer of the host's own (LOCKED), which the readings do not stand for.
            const bool steady = !request.ae_lock && steady_.steady();
            // The limit is of the wait: the first result at or past it ends it.
            const bool late = precapture_ns_ + SteadyExposure::rounding_ns >= precapture_limit_ns;
            if (settled || steady || late || precapture_results_ >= precapture_results_limit) {
                precapture_ = false;
                precapture_end_ = settled ? "settled" : steady ? "steady" : "limit";
                if (request.ae_lock) return reported_ae_ = ae_state_locked;
                return reported_ae_ = settled ? host_state : ae_state_converged;
            }
            return reported_ae_ = ae_state_precapture;
        }
        if (ended) return reported_ae_ = ae_state_inactive;
        if (!request.ae_lock) compensation_settling_ = false;
        if (compensation_settling_) {
            compensation_ns_ += frame_ns;
            ++compensation_results_;
            if (!still) {
                if (host_state == ae_state_searching) {
                    compensation_searched_ = true;
                    compensation_locked_run_ = 0;
                } else if (host_state == ae_state_locked && compensation_searched_) {
                    ++compensation_locked_run_;
                } else {
                    compensation_locked_run_ = 0;
                }
            }
            if (compensation_locked_run_ >= compensation_confirming_results || compensation_ns_ >= compensation_limit_ns ||
                compensation_results_ >= compensation_results_limit)
                compensation_settling_ = false;
            // This result too is the host's state: at a slow rate the result that ends the wait is the first SEARCHING.
            return reported_ae_ = host_state;
        }
        if (request.ae_lock && reported_ae_ == ae_state_locked) return ae_state_locked;
        return reported_ae_ = host_state;
    }
    // The results that confirm a changed compensation (LOCKED, in a row, after the host has searched), and the end of the wait for
    // them when the host does not search: the time of the frames the results are of and their number, as a precapture sequence's.
    static constexpr unsigned compensation_confirming_results = 3;
    static constexpr std::uint64_t compensation_limit_ns = 2'000'000'000;
    static constexpr unsigned compensation_results_limit = 90;
    // A precapture sequence that nothing ends stops after this long (the frames the results are of): an application waits it
    // out before it takes a picture, which is then of the exposure the host has at that moment.
    static constexpr std::uint64_t precapture_limit_ns = 500'000'000;
    static constexpr unsigned precapture_results_limit = 90;
    // A focus sequence: the results at rest in a row that end a scan the host has said, the results after a trigger before a
    // host that says no scan is believed to have none to make (the frames in flight, as ExposureHold passes over), and the
    // end of the wait for a host that does not rest.
    static constexpr unsigned af_confirming_results = 2;
    static constexpr unsigned af_no_scan_results = 6;
    static constexpr std::uint64_t af_limit_ns = 1'500'000'000;
    static constexpr unsigned af_results_limit = 90;

    // The AF state a request's result reports for the host's own, the results taken in order:
    //  - A trigger (START) starts a sequence, which ends in FOCUSED_LOCKED or NOT_FOCUSED_LOCKED and holds that until a
    //    cancel or a change of mode. In the scanning modes a new trigger starts a new one; in the continuous modes a lock stays.
    //  - In the scanning modes the host's lens scans some frames after a trigger, and says it rests until it does, so a state
    //    read at the trigger can be followed by a scan: until the host has said it scans and then has rested
    //    (`af_confirming_results` in a row), the results say ACTIVE_SCAN. A host that says nothing but rest has no scan to make
    //    (a sharp scene): after `af_no_scan_results` results its rest is the answer.
    //  - In the continuous modes a host at rest at the trigger (and CONTINUOUS_VIDEO in any state, for which Android's table has
    //    no scan) has its answer at once, and a scan under way is waited for, as PASSIVE_SCAN; the lens is locked with the
    //    trigger, but in CONTINUOUS_PICTURE with a scan under way when that sequence has ended.
    //  - A host that does not come to rest ends a sequence after `af_limit_ns` of frames, or at a high rate `af_results_limit`
    //    results, unfocused.
    //  - With no sequence, the scanning modes are INACTIVE and the continuous modes say the host's state as passive focus
    //    (continuous_af_state).
    //  - A camera without autofocus, and a mode that does not focus, have no state: INACTIVE.
    [[nodiscard]] std::uint32_t af_state_of(const Request& request, const abi::Meta& meta) noexcept;

    // A trigger of a continuous AF mode has locked the focus, and no cancel or mode change has released it.
    [[nodiscard]] bool focus_locked() const noexcept { return focus_locked_; }

    // The request's exposure is manual (the camera has the sensor controls and the AE mode is off).
    [[nodiscard]] bool manual_exposure_of(const Request& request) const noexcept
    {
        return request.ae_mode == android_value::ae_off && limits_.manual_sensor;
    }

    // The exposure time that a request holds the sensor for when its exposure is manual, as the planner writes it (within the
    // camera's range), and 0 when it is not: an application that asks AE_MODE_OFF of a camera without the sensor controls, with
    // a long time, lengthens nothing.
    [[nodiscard]] std::int64_t manual_exposure_ns(const Request& request) const noexcept
    {
        return manual_exposure_of(request) ? clamp_exposure(request.exposure_ns) : 0;
    }

    // The host takes exposure times and sensitivities from 1 up (its ranges, not
    // below the description's minimum), and the HAL's range may be wider.
    [[nodiscard]] std::int64_t clamp_exposure(std::int64_t ns) const noexcept
    {
        const std::int64_t low = std::max<std::int64_t>(std::int64_t(limits_.exposure_min_ns), 1);
        if (limits_.exposure_max_ns == 0) return std::max(ns, low);
        return std::clamp<std::int64_t>(ns, low, std::max(low, std::int64_t(limits_.exposure_max_ns)));
    }
    [[nodiscard]] std::int64_t clamp_iso(std::int32_t iso) const noexcept
    {
        const std::int64_t low = std::max<std::int64_t>(std::int64_t(limits_.iso_min), 1);
        return std::clamp<std::int64_t>(iso, low, std::max(low, std::int64_t(limits_.iso_max)));
    }

private:
    // The request's flash mode counts only when the AE mode leaves the flash to it.
    [[nodiscard]] static bool flash_mode_counts_in(std::uint8_t ae_mode) noexcept
    {
        return ae_mode == android_value::ae_off || ae_mode == android_value::ae_on;
    }
    [[nodiscard]] bool lights_torch(const Request& request) const noexcept
    {
        return (limits_.flags & abi::feature::torch) != 0 && flash_mode_counts_in(request.ae_mode) &&
            request.flash_mode == android_value::flash_torch;
    }
    // Android states exposure compensation in steps of ev_step stops; the host
    // takes thousandths of a stop.
    [[nodiscard]] std::int64_t bias_of(std::int32_t steps) const noexcept
    {
        return std::clamp<std::int64_t>(std::llround(double(steps) * double(ev_step_) * 1000.0), -3000, 3000);
    }
    // The host's focus position is in thousandths of a dioptre; 0 is infinity.
    [[nodiscard]] std::int64_t focus_of(float dioptres) const noexcept
    {
        if (limits_.min_focus_distance_mm == 0) return 0;
        const double maximum = 1'000'000.0 / double(limits_.min_focus_distance_mm);
        return std::llround(std::clamp(double(dioptres) * 1000.0, 0.0, maximum));
    }
    [[nodiscard]] std::int64_t gain_of(float gain) const noexcept
    {
        const double maximum = limits_.max_wb_gain_q16 != 0 ? double(limits_.max_wb_gain_q16) / 65536.0 : 8.0;
        return std::int64_t(to_q16(std::clamp(double(gain), 1.0, maximum)));
    }
    [[nodiscard]] std::int64_t zoom_of(float ratio) const noexcept
    {
        const double low = limits_.zoom_min_q16 ? double(limits_.zoom_min_q16) / 65536.0 : 1.0;
        const double high = limits_.zoom_max_q16 ? double(limits_.zoom_max_q16) / 65536.0 : 1.0;
        return std::int64_t(to_q16(std::clamp(double(ratio), low, std::max(low, high))));
    }

    void value(std::vector<ControlWrite>& writes, std::uint32_t id, std::int64_t v) const
    {
        for (const auto& entry : last_)
            if (entry.first == id && entry.second == v) return;
        writes.push_back({id, v, {}, false});
    }
    void region(std::vector<ControlWrite>& writes, std::uint32_t id, const Region& wanted,
                const std::array<std::uint32_t, abi::region_words>& last) const
    {
        const auto words = region_words(wanted, limits_);
        if (words == last) return;
        ControlWrite write;
        write.id = id;
        write.is_region = true;
        write.region = words;
        writes.push_back(write);
    }
    void forget(std::uint32_t id)
    {
        last_.erase(std::remove_if(last_.begin(), last_.end(), [id](const auto& entry) { return entry.first == id; }),
                    last_.end());
    }

    Limits limits_;
    float ev_step_;
    std::vector<std::pair<std::uint32_t, std::int64_t>> last_; // what the camera accepted
    std::array<std::uint32_t, abi::region_words> last_ae_words_{}, last_af_words_{};
    std::optional<std::uint8_t> last_af_mode_;
    std::optional<bool> last_torch_; // what the last result's request lit
    bool focus_locked_ = false;
    bool focus_lock_waits_ = false; // for the end of the scan a picture trigger found
    bool host_scanning_ = false;    // at the last result
    bool af_engaged_ = false;
    enum class AfPhase : std::uint8_t { idle, scanning, held };
    AfPhase af_phase_ = AfPhase::idle;                  // the sequence a trigger started, as the results state it
    std::optional<std::uint8_t> last_result_af_mode_;   // the AF mode of the last result
    std::uint32_t af_held_ = 0;                         // the locked state a held sequence says
    bool af_scanned_ = false;                           // the host has said it scans since the trigger
    unsigned af_rest_run_ = 0;                          // the results in a row, to the newest, at rest
    std::uint64_t af_ns_ = 0;
    unsigned af_results_ = 0;
    const char* precapture_end_ = nullptr;
    const char* focus_end_ = nullptr;
    bool precapture_ = false;
    std::uint64_t precapture_ns_ = 0;
    unsigned precapture_results_ = 0;
    std::optional<std::uint8_t> last_ae_mode_;
    std::optional<std::int32_t> last_ae_compensation_;
    bool compensation_settling_ = false;       // the compensation changed, and the host's exposure has not settled again
    bool compensation_searched_ = false;       // the host has said SEARCHING since
    unsigned compensation_locked_run_ = 0;     // the LOCKED results in a row since (after the host searched)
    std::uint64_t compensation_ns_ = 0;
    unsigned compensation_results_ = 0;
    std::uint32_t reported_ae_ = android_value::ae_state_inactive;
    SteadyExposure steady_;
    std::optional<bool> last_ae_lock_;
    std::optional<Region> last_ae_region_;
};

// The frame rate (whole frames a second) that a request runs the camera at, from the rate it asks for (frame_rate of an
// automatic request is the top of its range, the manual request's is its frame duration's), or 0 when it asks for none. The
// camera takes whole rates. An automatic request gets the nearest, as always. A manual exposure runs no faster than its frame
// duration and no faster than its exposure (the device shortens an exposure that its frame interval is too short for), so the
// rate rounds down, except that a rate within five in ten thousand under a whole one is that one. A third step of an
// exposure range is that far over an interval by two minimum exposures in a maximum (333'348'667 ns in 23 us to 1 s), and
// Android and the device round a duration by less; 29.97 frames a second is twice as far from 30 and stays 29. The device
// shortens such an exposure by no more than that, where an exposure counts as the one asked within five percent
// (exposure_time_is).
[[nodiscard]] inline std::uint32_t frame_rate_of(double wanted, bool manual, std::int64_t exposure_ns) noexcept
{
    constexpr std::int64_t slowest = 1, fastest = 240;
    // A rate that is not a number, or not a finite one, asks for none; a huge one is the fastest (brought in range before it
    // is a whole number, which no integer holds beyond its own).
    if (!std::isfinite(wanted) || !(wanted > 0.0)) return 0;
    wanted = std::min(wanted, double(fastest));
    if (!manual) return std::uint32_t(std::clamp<std::int64_t>(std::llround(wanted), slowest, fastest));
    constexpr double slack = 1.0 + 5e-4;
    std::int64_t rate = std::clamp<std::int64_t>(std::int64_t(std::floor(wanted * slack)), slowest, fastest);
    if (exposure_ns > 0) {
        const auto outlasts = std::int64_t(std::floor(1e9 / double(exposure_ns) * slack));
        rate = std::clamp<std::int64_t>(std::min(rate, outlasts), slowest, fastest);
    }
    return std::uint32_t(rate);
}

// An iPhone takes some frames (four or five, seen on an iPhone 15 Pro Max) before a new frame time or a new long exposure
// applies to a running video. The frames of the requests behind a long exposure still take that long and are queued ahead of
// the next capture, and the front camera's frames of a long exposure just written still have the old one after the hold's
// bound. Opening the video anew drops what the device had on the way, and the host applies the settings before the first frame.
// A change among short exposures asks for none of it: the hold waits for that one.
class LongExposure {
public:
    // Frames longer than this are not borne for the few that are on the way: an eighth of a second.
    static constexpr std::int64_t kLongNs = 125'000'000;

    // A request's manual exposure, 0 for an automatic one (whose sensitivity is not asked for), and its sensitivity: true when
    // it changes from the request before, from a long exposure or to one.
    [[nodiscard]] bool changes(std::int64_t manual_exposure_ns, std::int64_t sensitivity) noexcept
    {
        const std::int64_t iso = manual_exposure_ns != 0 ? sensitivity : 0;
        const bool changes = (manual_exposure_ns != exposure_ns_ || iso != sensitivity_) &&
                             (manual_exposure_ns > kLongNs || exposure_ns_ > kLongNs);
        exposure_ns_ = manual_exposure_ns;
        sensitivity_ = iso;
        return changes;
    }

private:
    std::int64_t exposure_ns_ = 0;
    std::int64_t sensitivity_ = 0;
};

// Whether a record states the exposure time that a request wrote (`asked_ns`), as either host states it: the device's own reading
// (it takes a duration at the nearest of its own line times, a few percent off the one written: five), or the frame's own
// attachment, which the first host stated and the newer states where the device's reading does not agree: a time as one in N
// seconds, for the whole N that the exposure's reciprocal rounds to. The device runs at its own line time, so the reciprocal
// of a time near the middle between two steps (a 667 ms exposure runs at 666.3 ms) rounds to either neighbour: any N that a time
// within the five percent rounds to is the step of this one. A time of over a second has no such step.
[[nodiscard]] inline bool exposure_time_is(std::int64_t asked_ns, std::uint64_t reported_ns) noexcept
{
    if (asked_ns <= 0 || reported_ns == 0) return false;
    const double asked = double(asked_ns), reported = double(reported_ns);
    if (std::abs(reported - asked) <= 0.05 * asked) return true;
    if (asked > 1e9 || reported > 1e9) return false;
    const double steps = std::round(1e9 / reported);
    if (std::abs(reported - 1e9 / steps) > 2.0) return false;
    return steps >= std::round(1e9 / (1.05 * asked)) && steps <= std::round(1e9 / (0.95 * asked));
}

// The same for the sensitivity: the frame's attachment states the series of third-stops (adjacent steps are at most 28 percent
// apart, so the nearest is within fifteen of the value asked).
[[nodiscard]] inline bool sensitivity_is(std::int64_t asked, std::uint32_t reported) noexcept
{
    if (asked <= 0 || reported == 0) return false;
    const double ratio = double(reported) / double(asked);
    return ratio >= 1.0 / 1.15 && ratio <= 1.15;
}

// A manual exposure that a request changes is not in the frames until the host has applied it: iOS reaches a custom exposure
// some frames after the write and says SEARCHING until it has. The application that takes one manual capture between the
// frames of its repeating automatic request (the camera tests do) would otherwise be given an old frame for the manual
// request, and the automatic request behind it writes the automatic mode back before a single frame had the exposure. The HAL
// therefore holds the buffers of a request that changes the manual exposure until the host's records say the exposure is in.
// An application that never asks for one (no manual exposure write is ever planned) is never held.
class ExposureHold {
public:
    // A write that changes the manual exposure: the mode, or a value of it. The planner leaves out a write that changes
    // nothing, so a request that repeats the manual exposure it has already written has none.
    [[nodiscard]] static bool is_manual_exposure_write(const ControlWrite& write) noexcept
    {
        if (write.is_region) return false;
        switch (write.id) {
        case abi::cid::exposure_ns:
        case abi::cid::iso: return true;
        case abi::cid::exposure_auto: return write.value == abi::v4l2_value::exposure_manual;
        default: return false;
        }
    }

    // Whether a request that changes the manual exposure waits for it, given the host's newest record (`has_record`): not while
    // the record says the camera is black. A camera that is blocked, interrupted or starting again sends no record while the
    // hold queues no buffer, so there would be none to end the wait and every request would last to the bound.
    [[nodiscard]] static constexpr bool needed(bool has_record, std::uint32_t newest_flags) noexcept
    {
        return !(has_record && (newest_flags & unavailable) != 0);
    }

    // The longest the hold lasts: the host's own limit for a write to take effect, and two frames (the one under way and the
    // next, which has it). A frame lasts the interval of the rate the camera runs at (`fps`, 0 for unknown), which is longer
    // than the exposure where the rate rounds down. The hold is cut short by a flush or a close (the caller's cancel).
    [[nodiscard]] static constexpr std::int64_t bound_ns(std::int64_t exposure_ns, std::uint32_t fps) noexcept
    {
        const std::int64_t interval_ns = fps != 0 ? 1'000'000'000 / std::int64_t(fps) : 0;
        return 1'000'000'000 + 2 * std::clamp<std::int64_t>(std::max(exposure_ns, interval_ns), 0, 2'000'000'000);
    }

    // Starts holding for the exposure the request wrote. `newest` is the sequence of the newest record when the write was
    // made (0 when there is none): a record that old or older was exposed before the write.
    void begin(std::int64_t exposure_ns, std::int64_t sensitivity, std::uint64_t newest) noexcept
    {
        exposure_ns_ = exposure_ns;
        sensitivity_ = sensitivity;
        newest_ = newest;
        saw_searching_ = false;
        run_ = 0;
    }

    // Whether a record ends the hold; the records are offered in sequence order. A record that states the exposure asked ends it
    // (agrees, exposure_time_is with sensitivity_is), whatever the host said before: a record before the host learned of the
    // write is the old exposure's, which states another one, and the host's own SEARCHING for the write is no condition of it (the
    // released host says none). A record the host made black (blocked, interrupted, resuming) ends it, for there is nothing to
    // wait for. A camera that does not reach the exposure (it clamps the sensitivity or the time, a range the planner did not
    // know) states another one for good, and a short run of records that state one and the same ends the hold: the host has
    // settled. SEARCHING is the host's word that the values move, so the run starts again after it.
    [[nodiscard]] bool settled(const abi::Meta& meta) noexcept
    {
        if (meta.sequence <= newest_) return false;
        if ((meta.flags & unavailable) != 0) return true;
        if (meta.ae_state == android_value::ae_state_searching) {
            saw_searching_ = true;
            run_ = 0;
            return false;
        }
        if (agrees(meta) || (exposure_time_is(exposure_ns_, meta.exposure_ns) && sensitivity_is(sensitivity_, meta.iso))) {
            return true;
        }
        const bool same = alike(last_exposure_, meta.exposure_ns) && alike(last_sensitivity_, meta.iso);
        run_ = same ? run_ + 1 : 1;
        last_exposure_ = meta.exposure_ns;
        last_sensitivity_ = meta.iso;
        return run_ >= (saw_searching_ ? run_after_search : run_without_search);
    }

private:
    // The records of a camera the host made black (blocked, interrupted, resuming): there is nothing to wait for.
    static constexpr std::uint32_t unavailable = abi::frame_flag::black | abi::frame_flag::interrupted |
        abi::frame_flag::blocked | abi::frame_flag::resuming;

    // The records that end the hold when they state one and the same exposure and none states the one asked. Three after a
    // SEARCHING, for iOS pauses two frames at a step on its way to a value, and the one or two records the host exposed before it
    // learned of the write come before the SEARCHING of the write and are lost to its reset. Six for a host that never says
    // SEARCHING (200 ms at 30 frames a second), past the frames in which iOS takes up a custom exposure, which state the old one.
    static constexpr unsigned run_after_search = 3;
    static constexpr unsigned run_without_search = 6;

    [[nodiscard]] bool agrees(const abi::Meta& meta) const noexcept
    {
        return reading_alike(double(exposure_ns_), double(meta.exposure_ns)) && reading_alike(double(sensitivity_), double(meta.iso));
    }

    // Two readings of the same exposure: each part within three percent of the one before, or none stated in both.
    [[nodiscard]] static bool alike(std::uint64_t before, std::uint64_t now) noexcept
    {
        return before == 0 || now == 0 ? before == now : reading_alike(double(before), double(now));
    }

    std::int64_t exposure_ns_ = 0;
    std::int64_t sensitivity_ = 0;
    std::uint64_t newest_ = 0;
    bool saw_searching_ = false;
    unsigned run_ = 0;
    std::uint64_t last_exposure_ = 0;
    std::uint64_t last_sensitivity_ = 0;
};

// What the result of a request says, from the exposure's metadata record.
struct ResultValues {
    std::uint32_t ae_state = 0;
    std::uint32_t af_state = 0;
    std::uint32_t awb_state = 0;
    std::int64_t exposure_ns = 0;
    std::int64_t frame_duration_ns = 0;
    std::int32_t sensitivity = 0;
    float focus_distance = 0.0f;
    float aperture = 0.0f;
    float focal_length_mm = 0.0f;
    float zoom_ratio = 1.0f;
    std::uint32_t flash_state = 0;
};

// A request's result values, made once. The HAL asks for them when it makes the Exif data of each JPEG and again for the result,
// and the states among them step once per request (ControlPlanner::ae_state_of, af_state_of): to make them again would step them
// again.
class RequestValues {
public:
    // A request begins: none of its values is made.
    void begin() noexcept { values_.reset(); }

    template <typename Make>
    [[nodiscard]] const ResultValues& of(Make&& make)
    {
        if (!values_) values_.emplace(make());
        return *values_;
    }

private:
    std::optional<ResultValues> values_;
};

// The state a continuous focus mode (video or picture) reports for the host's, which says ACTIVE_SCAN for a scan and a lock
// for the lens the host locked: Android's state table for the continuous modes has no ACTIVE_SCAN (a scan is a PASSIVE_SCAN
// whether or not a trigger is waiting for it), and a lock only while the HAL's trigger holds one (`locked`): the host's lens
// stays locked for some frames after a cancel, and the modes then say passive focus. While the trigger holds a lock the
// state is a locked one: CONTINUOUS_VIDEO locks at once (the lens, scanning or not, is locked where it is, and a scan that
// had not found focus is NOT_FOCUSED_LOCKED); CONTINUOUS_PICTURE locks at once for a focus found or lost, and a scan under
// way says PASSIVE_SCAN until it ends. A mode that had no state yet (INACTIVE) locks as unfocused.
[[nodiscard]] constexpr std::uint32_t continuous_af_state(std::uint32_t host, bool locked, bool video) noexcept
{
    using namespace android_value;
    if (!locked) {
        switch (host) {
        case af_state_focused_locked: return af_state_passive_focused;
        case af_state_not_focused_locked: return af_state_passive_unfocused;
        case af_state_active_scan: return af_state_passive_scan;
        default: return host;
        }
    }
    switch (host) {
    case af_state_passive_focused:
    case af_state_focused_locked: return af_state_focused_locked;
    case af_state_passive_scan:
    case af_state_active_scan: return video ? af_state_not_focused_locked : af_state_passive_scan;
    default: return af_state_not_focused_locked;
    }
}

inline std::uint32_t ControlPlanner::af_state_of(const Request& request, const abi::Meta& meta) noexcept
{
    using namespace android_value;
    focus_end_ = nullptr;
    host_scanning_ = meta.af_state == af_state_passive_scan || meta.af_state == af_state_active_scan;
    const bool video = request.af_mode == af_continuous_video;
    const bool continuous = video || request.af_mode == af_continuous_picture;
    const bool scanning_mode = request.af_mode == af_auto || request.af_mode == af_macro;
    if (last_result_af_mode_ && *last_result_af_mode_ != request.af_mode) af_phase_ = AfPhase::idle;
    last_result_af_mode_ = request.af_mode;
    if ((limits_.flags & abi::feature::autofocus) == 0 || (!continuous && !scanning_mode)) return af_state_inactive;

    const std::uint32_t host = meta.af_state;
    const bool scanning = host_scanning_;
    const bool focused = host == af_state_passive_focused || host == af_state_focused_locked;
    const bool unfocused = host == af_state_passive_unfocused || host == af_state_not_focused_locked;
    const std::uint32_t verdict = focused ? af_state_focused_locked : af_state_not_focused_locked;
    const std::uint32_t scan = continuous ? af_state_passive_scan : af_state_active_scan;

    if (request.af_trigger == af_trigger_cancel) {
        af_phase_ = AfPhase::idle;
        focus_lock_waits_ = false;
    } else if (request.af_trigger == af_trigger_start && (scanning_mode || af_phase_ == AfPhase::idle)) {
        if (video || (continuous && (focused || unfocused))) {
            af_phase_ = AfPhase::held;
            af_results_ = 0;
            focus_end_ = "at the trigger";
            focus_locked_ = std::exchange(focus_lock_waits_, false) || focus_locked_;
            return af_held_ = verdict;
        }
        af_phase_ = AfPhase::scanning;
        af_scanned_ = scanning;
        af_rest_run_ = 0;
        af_ns_ = 0;
        af_results_ = 0;
        return scan;
    }

    if (af_phase_ == AfPhase::held) return af_held_;
    if (af_phase_ == AfPhase::idle)
        return continuous ? continuous_af_state(host, false, video) : af_state_inactive;

    af_ns_ += frame_time_ns(meta);
    ++af_results_;
    if (scanning) af_scanned_ = true;
    af_rest_run_ = focused || unfocused ? af_rest_run_ + 1 : 0;
    const bool ended = af_scanned_ ? af_rest_run_ >= af_confirming_results
                                   : af_rest_run_ > 0 && af_results_ >= af_no_scan_results;
    if (!ended && af_ns_ < af_limit_ns && af_results_ < af_results_limit) return scan;
    af_phase_ = AfPhase::held;
    focus_locked_ = std::exchange(focus_lock_waits_, false) || focus_locked_;
    focus_end_ = !ended ? "limit" : af_scanned_ ? "after a scan" : "no scan";
    return af_held_ = verdict;
}

// The AE state is the one supplied (ControlPlanner::ae_state_of, which follows a precapture sequence and the table of Android's
// states), or, with none, the host's own, PRECAPTURE for the exposure that a precapture trigger arrives with (not one that holds
// a lock the host has made). An AE mode that is off has none. AF reports
// inactive when focus is off; in the scanning modes (auto, macro) it is inactive
// until a trigger and after a cancel or a change of mode (`af_engaged`), ACTIVE_SCAN
// for the request that triggers, and the host's state after that; in the continuous
// modes it is the host's state as continuous_af_state() puts it. The AF state supplied (ControlPlanner::af_state_of, which
// holds the lock of a trigger) replaces all of that.
inline ResultValues result_of(const abi::Meta& meta, const Request& request, bool flash_available,
                              bool af_engaged, bool focus_locked,
                              std::optional<std::uint32_t> ae_state = std::nullopt,
                              std::optional<std::uint32_t> af_state = std::nullopt) noexcept
{
    ResultValues result;
    const bool triggered = request.ae_precapture_trigger == android_value::ae_trigger_start &&
        !(request.ae_lock && meta.ae_state == android_value::ae_state_locked);
    result.ae_state = ae_state.value_or(triggered ? android_value::ae_state_precapture : meta.ae_state);
    if (request.ae_mode == android_value::ae_off) result.ae_state = android_value::ae_state_inactive;
    result.af_state = meta.af_state;
    if (request.af_mode == android_value::af_off) {
        result.af_state = android_value::af_state_inactive;
    } else if (request.af_mode == android_value::af_auto || request.af_mode == android_value::af_macro) {
        if (request.af_trigger == android_value::af_trigger_start)
            result.af_state = android_value::af_state_active_scan;
        else if (!af_engaged)
            result.af_state = android_value::af_state_inactive;
    } else {
        // A continuous mode (video or picture): no scan of it is an ACTIVE_SCAN, and a lock is the HAL's.
        result.af_state = continuous_af_state(meta.af_state, focus_locked, request.af_mode == android_value::af_continuous_video);
    }
    if (af_state) result.af_state = *af_state;
    result.awb_state = request.awb_mode == android_value::awb_off ? android_value::awb_state_inactive : meta.awb_state;
    result.exposure_ns = std::int64_t(meta.exposure_ns);
    // A frame is never shorter than its exposure (the host reports the rate's interval, which a long manual exposure
    // outlasts).
    result.frame_duration_ns = std::int64_t(std::max(meta.frame_duration_ns, meta.exposure_ns));
    result.sensitivity = std::int32_t(meta.iso);
    result.focus_distance = from_q16(meta.lens_position_q16);
    result.aperture = float(meta.aperture_x100) / 100.0f;
    result.focal_length_mm = float(meta.focal_length_um) / 1000.0f;
    result.zoom_ratio = meta.zoom_ratio_q16 ? from_q16(meta.zoom_ratio_q16) : 1.0f;
    result.flash_state = flash_available ? (meta.flash_state != 0 ? meta.flash_state : android_value::flash_state_ready)
                                         : android_value::flash_state_unavailable;
    return result;
}

} // namespace andarium::camera
