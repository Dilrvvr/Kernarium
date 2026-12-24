// SPDX-License-Identifier: GPL-2.0-or-later
//
// How the camera HAL turns a request into the camera's controls and an
// exposure's metadata into the request's results, and how it edits a JPEG that
// the host encoded (android/lineage-24/overlay/camera/hal).
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <numbers>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

#include "camera_controls.hpp"
#include "camera_exif.hpp"
#include "require.hpp"

using namespace andarium::camera;
using uml::testing::require;
namespace av = android_value;

namespace {

using States = std::vector<std::uint32_t>; // the states of a series of results

Limits lens_limits()
{
    Limits limits;
    limits.flags = abi::feature::autofocus | abi::feature::flash | abi::feature::torch | abi::feature::zoom |
        abi::feature::manual_exposure | abi::feature::manual_focus | abi::feature::manual_white_balance;
    limits.array_width = 4000;
    limits.array_height = 3000;
    limits.max_wb_gain_q16 = to_q16(4.0);
    limits.min_focus_distance_mm = 100;
    limits.zoom_min_q16 = to_q16(1.0);
    limits.zoom_max_q16 = to_q16(10.0);
    limits.exposure_min_ns = 25'000;
    limits.exposure_max_ns = 1'000'000'000;
    limits.iso_min = 32;
    limits.iso_max = 3200;
    limits.manual_sensor = true;
    return limits;
}

const ControlWrite* find(const std::vector<ControlWrite>& writes, std::uint32_t id)
{
    for (const auto& write : writes)
        if (write.id == id) return &write;
    return nullptr;
}

// Where a control sits among a request's writes (the order the device applies them in), or -1.
int position(const std::vector<ControlWrite>& writes, std::uint32_t id)
{
    for (std::size_t index = 0; index < writes.size(); ++index)
        if (writes[index].id == id) return int(index);
    return -1;
}

// The camera accepted every write.
std::vector<ControlWrite> accepted(ControlPlanner& planner, std::vector<ControlWrite> writes)
{
    for (const auto& write : writes) planner.commit(write);
    return writes;
}

void check_automatic()
{
    ControlPlanner planner(lens_limits());
    Request request;
    auto writes = planner.plan(request);
    require(find(writes, abi::cid::exposure_auto)->value == abi::v4l2_value::exposure_auto &&
                abi::v4l2_value::exposure_auto == 0,
            "AE on is V4L2's automatic exposure, which the host offers");
    require(find(writes, abi::cid::iso_sensitivity_auto)->value == abi::v4l2_value::iso_automatic, "ISO automatic");
    require(find(writes, abi::cid::focus_auto)->value == 1, "continuous picture is continuous AF");
    require(find(writes, abi::cid::auto_white_balance)->value == 1, "AWB auto");
    require(find(writes, abi::cid::exposure_ns) == nullptr, "no manual exposure in AE");
    require(find(writes, abi::cid::lock_3a)->value == 0, "no locks");
    require(find(writes, abi::cid::zoom_q16)->value == std::int64_t(to_q16(1.0)), "zoom 1.0");
    require(find(writes, abi::cid::flash_led_mode)->value == abi::v4l2_value::flash_led_off, "torch off");
    require(find(writes, abi::cid::still_flash)->value == 0, "still flash off");
    require(find(writes, abi::cid::test_pattern)->value == 0, "no test pattern");

    // A write the camera has not accepted is planned again; one it accepted is not.
    require(planner.plan(request).size() == writes.size(), "nothing is remembered before it is committed");
    accepted(planner, writes);
    require(planner.plan(request).empty(), "an unchanged request writes nothing");
    // A refused value does not retire the control: a later request writes it again.
    planner.reset();
    writes = planner.plan(request);
    for (const auto& write : writes)
        if (write.id != abi::cid::exposure_auto) planner.commit(write);
    require(planner.plan(request).size() == 1 && planner.plan(request)[0].id == abi::cid::exposure_auto,
            "only the refused write is planned again");
    // A reset forgets.
    planner.reset();
    require(!planner.plan(request).empty(), "after a reset everything is written");
}

void check_manual()
{
    ControlPlanner planner(lens_limits());
    Request request;
    request.ae_mode = av::ae_off;
    request.exposure_ns = 8'333'333;
    request.sensitivity = 400;
    request.af_mode = av::af_off;
    request.focus_distance = 5.0f;
    request.awb_mode = av::awb_off;
    request.wb_gains = {2.0f, 1.0f, 1.0f, 1.5f};
    auto writes = planner.plan(request);
    require(find(writes, abi::cid::exposure_auto)->value == abi::v4l2_value::exposure_manual, "manual exposure");
    require(find(writes, abi::cid::iso_sensitivity_auto)->value == abi::v4l2_value::iso_manual, "manual ISO");
    require(find(writes, abi::cid::exposure_ns)->value == 8'333'333, "the exposure in nanoseconds");
    require(find(writes, abi::cid::iso)->value == 400, "the ISO");
    require(find(writes, abi::cid::auto_exposure_bias) == nullptr, "no bias in manual exposure");
    require(find(writes, abi::cid::focus_auto)->value == 0, "AF off");
    require(find(writes, abi::cid::focus_absolute)->value == 5000, "five dioptres in thousandths");
    require(find(writes, abi::cid::auto_white_balance)->value == 0, "manual white balance");
    require(find(writes, abi::cid::wb_gain_red)->value == std::int64_t(to_q16(2.0)), "red gain");
    require(find(writes, abi::cid::wb_gain_blue)->value == std::int64_t(to_q16(1.5)), "blue gain");

    // Out-of-range values are clamped to the camera's.
    request.exposure_ns = 10;
    request.sensitivity = 100000;
    request.focus_distance = 50.0f;
    request.wb_gains = {9.0f, 1.0f, 1.0f, 0.1f};
    writes = planner.plan(request);
    require(find(writes, abi::cid::exposure_ns)->value == 25'000, "exposure clamped up");
    require(find(writes, abi::cid::iso)->value == 3200, "ISO clamped down");
    require(find(writes, abi::cid::focus_absolute)->value == 10000, "focus clamped to the minimum distance");
    require(find(writes, abi::cid::wb_gain_red)->value == std::int64_t(to_q16(4.0)), "gain clamped to the maximum");
    require(find(writes, abi::cid::wb_gain_blue)->value == std::int64_t(to_q16(1.0)), "gain at least one");

    // A camera without manual sensor (the zoom camera) stays automatic.
    auto zoom = lens_limits();
    zoom.manual_sensor = false;
    ControlPlanner automatic(zoom);
    request.ae_mode = av::ae_off;
    writes = automatic.plan(request);
    require(find(writes, abi::cid::exposure_auto)->value == abi::v4l2_value::exposure_auto, "no manual exposure");
    require(find(writes, abi::cid::exposure_ns) == nullptr, "no exposure write");

    // The host's minimum is one: a description that says zero clamps to one, and a
    // maximum below the minimum does not invert the range.
    auto loose = lens_limits();
    loose.iso_min = 0;
    loose.exposure_min_ns = 0;
    ControlPlanner clamps(loose);
    require(clamps.clamp_iso(0) == 1 && clamps.clamp_exposure(0) == 1, "the minimum is one");
    loose.iso_min = 200;
    loose.iso_max = 100;
    require(ControlPlanner(loose).clamp_iso(5000) == 200, "an inverted range holds the minimum");
}

// The device applies each control as the message arrives, and a manual exposure is applied by the write of the manual mode with
// the time and the sensitivity it holds then.
void check_a_manual_exposure_is_applied_by_one_write()
{
    ControlPlanner planner(lens_limits());
    Request request;
    request.ae_mode = av::ae_off;
    request.exposure_ns = 8'333'333;
    request.sensitivity = 400;
    auto writes = planner.plan(request);
    const int mode = position(writes, abi::cid::exposure_auto);
    require(mode >= 0 && position(writes, abi::cid::exposure_ns) >= 0 && position(writes, abi::cid::iso) >= 0,
            "a manual exposure writes the mode and both values");
    require(position(writes, abi::cid::exposure_ns) < mode && position(writes, abi::cid::iso) < mode,
            "the values before the manual mode that applies them");
    require(position(writes, abi::cid::iso_sensitivity_auto) < mode, "the mode is the last write of the exposure");
    accepted(planner, writes);

    // A new value of a manual exposure is its own write, and nothing else is.
    request.exposure_ns = 16'666'666;
    writes = planner.plan(request);
    require(writes.size() == 1 && writes[0].id == abi::cid::exposure_ns && writes[0].value == 16'666'666,
            "a new time is one write");
    accepted(planner, writes);

    // Leaving it is one write of the mode, whichever the bias is.
    request.ae_mode = av::ae_on;
    writes = planner.plan(request);
    require(position(writes, abi::cid::exposure_auto) == 0 && writes[0].value == abi::v4l2_value::exposure_auto,
            "automatic exposure first");
    require(position(writes, abi::cid::exposure_ns) < 0 && position(writes, abi::cid::iso) < 0, "no values in automatic exposure");
}

// A request that locks the exposure and moves the bias (the compensation test of the camera tests, and an application that
// locks before it meters a different bias): the locked exposure moves by the bias, which the device does exactly; a bias
// the lock follows is a bias the lock takes back.
void check_the_lock_is_written_before_the_bias()
{
    ControlPlanner planner(lens_limits());
    Request request;
    request.ae_lock = true;
    request.ae_compensation_steps = -6;
    auto writes = planner.plan(request);
    require(position(writes, abi::cid::lock_3a) >= 0 && position(writes, abi::cid::auto_exposure_bias) >= 0 &&
                position(writes, abi::cid::lock_3a) < position(writes, abi::cid::auto_exposure_bias),
            "the lock before the bias");
    require(find(writes, abi::cid::auto_exposure_bias)->value == -2000, "two stops down");
    accepted(planner, writes);

    // The unlock that resets the bias: the lock is released, and then the bias moves the running exposure.
    request.ae_lock = false;
    request.ae_compensation_steps = 0;
    writes = planner.plan(request);
    require(writes.size() == 2 && writes[0].id == abi::cid::lock_3a && writes[1].id == abi::cid::auto_exposure_bias,
            "the unlock, then the reset bias");

    // A bias alone is its own write, and a lock alone leaves the bias be.
    accepted(planner, writes);
    request.ae_compensation_steps = 3;
    writes = planner.plan(request);
    require(writes.size() == 1 && writes[0].id == abi::cid::auto_exposure_bias, "a new bias is one write");
    accepted(planner, writes);
    request.ae_lock = true;
    writes = planner.plan(request);
    require(writes.size() == 1 && writes[0].id == abi::cid::lock_3a, "a new lock is one write");
}

// Only a request that changes a manual exposure is held, and only for as long as the host takes to apply it.
void check_only_a_changed_manual_exposure_is_held()
{
    const auto changes_manual_exposure = [](const std::vector<ControlWrite>& writes) {
        return std::any_of(writes.begin(), writes.end(), ExposureHold::is_manual_exposure_write);
    };

    // An application that never asks for a manual exposure: previews, bias, AE lock, zoom, torch, focus and stills over a thousand
    // requests. It is held for none of them.
    ControlPlanner planner(lens_limits());
    std::size_t held = 0, written = 0;
    for (int index = 0; index < 1000; ++index) {
        Request request;
        request.ae_compensation_steps = index % 7 - 3;
        request.ae_lock = index % 5 == 0;
        request.zoom_ratio = 1.0f + float(index % 10) / 10.0f;
        request.flash_mode = index % 11 == 0 ? av::flash_torch : av::flash_off;
        request.af_trigger = index % 13 == 0 ? av::af_trigger_start : av::af_trigger_idle;
        request.awb_lock = index % 3 == 0;
        request.jpeg_quality = std::uint8_t(90 + index % 5);
        const auto writes = accepted(planner, planner.plan(request));
        written += writes.size();
        held += changes_manual_exposure(writes) ? 1 : 0;
    }
    require(written > 1000, "the requests wrote controls");
    require(held == 0, "an application that never asks for a manual exposure is held for none of 1000 requests");

    // The manual exposure: the request that changes it is held; the ones that repeat it are not.
    const auto manual = [](std::int64_t exposure_ns, std::int32_t sensitivity) {
        Request request;
        request.ae_mode = av::ae_off;
        request.exposure_ns = exposure_ns;
        request.sensitivity = sensitivity;
        return request;
    };
    ControlPlanner manual_planner(lens_limits());
    require(changes_manual_exposure(accepted(manual_planner, manual_planner.plan(manual(8'333'333, 400)))),
            "the request that goes manual is held");
    held = 0;
    for (int index = 0; index < 100; ++index)
        held += changes_manual_exposure(accepted(manual_planner, manual_planner.plan(manual(8'333'333, 400)))) ? 1 : 0;
    require(held == 0, "a manual exposure that repeats is not held again");
    require(changes_manual_exposure(accepted(manual_planner, manual_planner.plan(manual(8'333'333, 800)))), "a new sensitivity is held");
    require(changes_manual_exposure(accepted(manual_planner, manual_planner.plan(manual(16'666'666, 800)))), "a new time is held");
    require(!changes_manual_exposure(accepted(manual_planner, manual_planner.plan(Request{}))), "back to automatic is not held");
    require(changes_manual_exposure(accepted(manual_planner, manual_planner.plan(manual(16'666'666, 800)))),
            "going manual again, with the values it held before, is held: the mode is a write");

    // A camera that has no manual sensor control never has one.
    auto limits = lens_limits();
    limits.manual_sensor = false;
    ControlPlanner fixed(limits);
    require(!changes_manual_exposure(accepted(fixed, fixed.plan(manual(8'333'333, 400)))), "no manual sensor: no hold");
}

abi::Meta record_of(std::uint64_t sequence, std::uint64_t exposure_ns, std::uint32_t iso, std::uint32_t ae_state,
                    std::uint32_t flags = 0)
{
    abi::Meta meta{};
    meta.sequence = sequence;
    meta.exposure_ns = exposure_ns;
    meta.iso = iso;
    meta.ae_state = ae_state;
    meta.flags = flags;
    return meta;
}

void check_the_hold_ends_by_the_records_of_the_host()
{
    ExposureHold hold;
    hold.begin(8'333'333, 400, 10);
    // The records the host made before the write, whatever they say.
    require(!hold.settled(record_of(9, 8'333'333, 400, av::ae_state_converged)) &&
                !hold.settled(record_of(10, 8'333'333, 400, av::ae_state_converged)),
            "a record from before the write ends nothing");
    // A frame the host exposed before it learned of the write: converged, on the old exposure.
    require(!hold.settled(record_of(11, 20'000'000, 100, av::ae_state_converged)), "an old frame ends nothing");
    // The host has the write: searching while the device reaches the exposure, converged when it has.
    require(!hold.settled(record_of(12, 20'000'000, 100, av::ae_state_searching)), "searching ends nothing");
    require(!hold.settled(record_of(13, 12'000'000, 250, av::ae_state_searching)), "searching, whatever it says");
    require(hold.settled(record_of(14, 8'333'333, 400, av::ae_state_converged)), "converged after searching ends it");

    // A host that states the exposure in its own steps (the exposure of an attachment) never agrees to the digit: its answer is
    // the same, searching and then converged.
    hold.begin(700'000'000, 330, 20);
    require(!hold.settled(record_of(21, 66'666'666, 100, av::ae_state_converged)), "an old frame");
    require(!hold.settled(record_of(22, 1'000'000'000, 320, av::ae_state_searching)), "searching");
    require(hold.settled(record_of(23, 1'000'000'000, 320, av::ae_state_converged)), "converged by the host's steps");

    // An exposure that is the one asked already (the device held it) needs no searching.
    hold.begin(8'333'333, 400, 30);
    require(hold.settled(record_of(31, 8'333'333, 400, av::ae_state_converged)), "the exposure asked ends it");
    hold.begin(8'333'333, 400, 30);
    require(hold.settled(record_of(31, 8'200'000, 410, av::ae_state_converged)), "within three percent");
    hold.begin(8'333'333, 400, 30);
    require(!hold.settled(record_of(31, 9'200'000, 440, av::ae_state_converged)), "not ten percent off");
    hold.begin(8'333'333, 400, 30);
    require(!hold.settled(record_of(31, 8'333'333, 800, av::ae_state_converged)), "not with another sensitivity");
    hold.begin(8'333'333, 400, 30);
    require(!hold.settled(record_of(31, 16'666'666, 400, av::ae_state_converged)), "not with another time");
    hold.begin(8'333'333, 400, 30);
    require(!hold.settled(record_of(31, 8'333'333, 400, av::ae_state_searching)), "not while the host says searching");
    require(!hold.settled(record_of(32, 9'000'000, 400, av::ae_state_converged)), "searching and then a record of another exposure");
    require(hold.settled(record_of(33, 8'400'000, 400, av::ae_state_converged)), "searching and then the exposure asked");

    // The host's camera is black (blocked, interrupted, resuming): there is nothing to wait for.
    for (const auto flag : {abi::frame_flag::black, abi::frame_flag::interrupted, abi::frame_flag::blocked, abi::frame_flag::resuming}) {
        hold.begin(8'333'333, 400, 40);
        require(hold.settled(record_of(41, 0, 0, av::ae_state_searching, flag)), "a camera the host made black ends the hold");
        hold.begin(8'333'333, 400, 40);
        require(!hold.settled(record_of(40, 0, 0, av::ae_state_searching, flag)), "though not with a record of before the write");
    }

    // The bound: the host's own limit, and two frames of a long exposure; never negative or unlimited.
    // Two frames are two intervals of the rate the camera runs at, which is longer than the exposure where the rate rounds
    // down: a 400 ms exposure runs at two frames a second, a 510 ms one at one.
    require(ExposureHold::bound_ns(0, 0) == 1'000'000'000, "a second");
    require(ExposureHold::bound_ns(8'333'333, 30) == 1'000'000'000 + 2 * std::int64_t(33'333'333), "two frames of the rate");
    require(ExposureHold::bound_ns(400'000'000, 2) == 2'000'000'000, "two frames of 500 ms");
    require(ExposureHold::bound_ns(510'000'000, 1) == 3'000'000'000, "two frames of a second");
    require(ExposureHold::bound_ns(667'000'000, 0) == 1'000'000'000 + 2 * std::int64_t(667'000'000), "no rate: the exposure's");
    require(ExposureHold::bound_ns(1'000'000'000, 2) == 3'000'000'000, "never shorter than the exposure");
    require(ExposureHold::bound_ns(-5, 0) == 1'000'000'000 &&
                ExposureHold::bound_ns(std::numeric_limits<std::int64_t>::max(), 1) == 5'000'000'000,
            "within limits");
}

// An old automatic frame is not the manual exposure: the host's records before it applies a write keep coming (the guest's reader
// is behind the host, and the write is four messages), and an automatic exposure that was still adjusting says SEARCHING and then
// CONVERGED, on its own values.
void check_an_old_automatic_record_does_not_end_the_hold()
{
    ExposureHold hold;
    hold.begin(666'675'000, 55, 100);
    require(!hold.settled(record_of(101, 20'000'000, 500, av::ae_state_searching)), "the automatic search");
    require(!hold.settled(record_of(102, 20'000'000, 500, av::ae_state_converged)), "converged on the automatic values: not the manual exposure");
    require(!hold.settled(record_of(103, 21'000'000, 480, av::ae_state_converged)), "and again");
    require(!hold.settled(record_of(104, 666'675'000, 500, av::ae_state_converged)), "the time alone is not the exposure");
    require(!hold.settled(record_of(105, 20'000'000, 55, av::ae_state_converged)), "nor is the sensitivity alone");
    require(!hold.settled(record_of(106, 700'000'000, 55, av::ae_state_searching)), "the host searches for the manual one");
    require(hold.settled(record_of(107, 666'675'000, 55, av::ae_state_converged)), "and has it");

    // The values as each host states them: the device's own (a duration within five percent), or the frame's attachment in its
    // steps (one in N seconds, a sensitivity of the third-stop series).
    struct Case {
        std::int64_t asked_ns;
        std::int64_t asked_iso;
        std::uint64_t reported_ns;
        std::uint32_t reported_iso;
    };
    const Case cases[] = {
        {666'675'000, 55, 666'675'000, 55},      // exact
        {666'675'000, 55, 1'000'000'000, 50},    // the attachment: 1/1 s, ISO 50 (the 1/N step of 1.5 is 1)
        {65'000'000, 56, 66'666'667, 50},        // 1/15 s, ISO 50
        {8'333'333, 400, 8'333'333, 400},        // exact
        {8'333'333, 330, 8'333'333, 320},        // the attachment's third-stop
        {23'000, 100, 23'000, 100},              // the shortest exposure
        {1'000'000'000, 5280, 1'000'000'000, 5280}, // the longest, the highest
    };
    for (const auto& value : cases) {
        hold.begin(value.asked_ns, value.asked_iso, 10);
        require(!hold.settled(record_of(11, 20'000'000, 500, av::ae_state_converged)), "an old frame ends nothing");
        require(!hold.settled(record_of(12, 20'000'000, 500, av::ae_state_searching)), "searching");
        require(hold.settled(record_of(13, value.reported_ns, value.reported_iso, av::ae_state_converged)),
                "the exposure asked, in either host's words, ends it");
    }
}

// What a record says for an exposure that was asked: the tolerance of the hold, in one place.
void check_what_a_record_says_of_an_exposure()
{
    // The time: the device's own step (five percent), or one in N seconds for the N that the exposure rounds to.
    require(exposure_time_is(8'333'333, 8'333'333), "the same");
    require(exposure_time_is(8'333'333, 8'700'000) && exposure_time_is(8'333'333, 7'950'000), "within five percent");
    require(!exposure_time_is(8'333'333, 9'000'000) && !exposure_time_is(8'333'333, 7'500'000), "not eight percent");
    require(exposure_time_is(666'675'000, 1'000'000'000) && exposure_time_is(700'000'000, 1'000'000'000), "1/1 s, as the attachment says it");
    require(exposure_time_is(66'666'667, 66'666'667) && exposure_time_is(65'000'000, 66'666'667), "1/15 s");
    require(exposure_time_is(23'000, 23'001), "a nanosecond");
    require(!exposure_time_is(700'000'000, 990'000'000) && !exposure_time_is(700'000'000, 333'333'333),
            "the step is the one in N seconds exactly, not near it, and one that the exposure cannot round to");
    require(!exposure_time_is(666'675'000, 20'000'000) && !exposure_time_is(20'000'000, 666'675'000), "unrelated");
    require(!exposure_time_is(1'000'000'000, 2'000'000'000) && !exposure_time_is(2'000'000'000, 1'000'000'000) &&
                !exposure_time_is(1'500'000'000, 1'000'000'000),
            "an exposure of over a second is not the 1/1 s that the attachment states of a shorter one");
    require(!exposure_time_is(0, 8'333'333) && !exposure_time_is(8'333'333, 0) && !exposure_time_is(-5, 5), "no time, no agreement");
    // The sensitivity: the third-stop series is at most 28 percent between two steps, so the nearest is within fifteen.
    require(sensitivity_is(400, 400) && sensitivity_is(56, 50) && sensitivity_is(330, 320) && sensitivity_is(1424, 1250), "near");
    require(!sensitivity_is(400, 320) && !sensitivity_is(400, 600) && !sensitivity_is(55, 500) && !sensitivity_is(500, 55),
            "not another step");
    require(!sensitivity_is(0, 400) && !sensitivity_is(400, 0) && !sensitivity_is(-4, 4), "no sensitivity, no agreement");
}

// The exposure as the frame's own attachment states it (the released host, and the first one): one in N seconds for the whole N
// that the time rounds to, and the sensitivity of the third-stop series.
std::uint64_t attachment_time(std::uint64_t actual_ns)
{
    if (actual_ns >= 1'000'000'000) return actual_ns;
    return std::uint64_t(1e9 / std::max(1.0, std::round(1e9 / double(actual_ns))));
}

std::uint32_t attachment_iso(std::uint32_t actual)
{
    constexpr std::array<std::uint32_t, 28> series = {25,  32,  40,  50,   64,   80,   100,  125,  160,  200,  250,  320,  400, 500,
                                                      640, 800, 1000, 1250, 1600, 2000, 2500, 3200, 4000, 5000, 6400, 8000, 10000, 12800};
    std::uint32_t nearest = series[0];
    for (const auto step : series)
        if (std::abs(std::log(double(actual) / double(step))) < std::abs(std::log(double(actual) / double(nearest)))) nearest = step;
    return nearest;
}

// The one-based place of the record that ends the hold among `records`, or 0 for none: the hold lasts to its bound.
unsigned ended_by(ExposureHold& hold, const std::vector<abi::Meta>& records)
{
    for (std::size_t at = 0; at < records.size(); ++at)
        if (hold.settled(records[at])) return unsigned(at + 1);
    return 0;
}

// The records of a host, in order from the sequence after `after`: `count` records of one state and one set of values.
void append(std::vector<abi::Meta>& records, std::uint64_t after, unsigned count, std::uint64_t exposure_ns, std::uint32_t iso,
            std::uint32_t ae_state)
{
    for (unsigned each = 0; each < count; ++each)
        records.push_back(record_of(after + records.size() + 1, exposure_ns, iso, ae_state));
}

// N1 of the confirmation of the exposure work: a camera that clamps or steps the values it was asked for states none that matches,
// and its hold does not last to the bound: a short run of one settled state ends it.
void check_a_camera_that_clamps_its_values_does_not_hold_every_request_to_the_bound()
{
    // A sensitivity past the format's highest (6400 asked, 5280 held, ISO 5000 in the attachment's series).
    ExposureHold hold;
    hold.begin(10'000'000, 6400, 100);
    std::vector<abi::Meta> records;
    append(records, 100, 2, 20'000'000, 100, av::ae_state_searching);
    append(records, 100, 5, 10'000'000, 5000, av::ae_state_converged);
    require(ended_by(hold, records) == 5, "searching, then the third record of the same values: three records after the search");

    // A shutter past the camera's shortest (15 us asked, 22.7 us held).
    hold.begin(15'000, 100, 10);
    records.clear();
    append(records, 10, 1, 10'000'000, 100, av::ae_state_searching);
    append(records, 10, 5, 22'727, 100, av::ae_state_converged);
    require(ended_by(hold, records) == 4, "a clamped shutter the same");

    // The run is of values that stay as they are (within three percent in both parts); a record that moves starts it again.
    hold.begin(15'000, 100, 10);
    records.clear();
    append(records, 10, 1, 10'000'000, 100, av::ae_state_searching);
    append(records, 10, 1, 22'727, 100, av::ae_state_converged);
    append(records, 10, 1, 22'900, 101, av::ae_state_converged);
    append(records, 10, 1, 30'000, 101, av::ae_state_converged);
    append(records, 10, 1, 30'100, 101, av::ae_state_converged);
    append(records, 10, 1, 30'200, 200, av::ae_state_converged);
    append(records, 10, 2, 30'200, 200, av::ae_state_converged);
    require(ended_by(hold, records) == 8, "a time that moved by a third, then a sensitivity that doubled, start it again");
    // Each record is compared with the one before it: a reading that moves by two percent a record is a run, one that moves by
    // five is none.
    hold.begin(15'000, 100, 10);
    records.clear();
    append(records, 10, 1, 10'000'000, 100, av::ae_state_searching);
    for (const std::uint64_t time : {20'000'000, 20'400'000, 20'800'000}) append(records, 10, 1, time, 100, av::ae_state_converged);
    require(ended_by(hold, records) == 4, "a reading that moves by two percent a record is a run");
    hold.begin(15'000, 100, 10);
    records.clear();
    append(records, 10, 1, 10'000'000, 100, av::ae_state_searching);
    for (const std::uint64_t time : {20'000'000, 21'000'000, 22'050'000, 23'152'500, 24'310'125, 25'525'631, 26'801'912, 28'142'007})
        append(records, 10, 1, time, 100, av::ae_state_converged);
    require(ended_by(hold, records) == 0, "a reading that moves by five percent a record is none");

    // A search that comes in the middle starts the run again: it is the host's own word that the values moved.
    hold.begin(10'000'000, 6400, 100);
    records.clear();
    append(records, 100, 2, 10'000'000, 5000, av::ae_state_converged);
    append(records, 100, 1, 10'000'000, 5000, av::ae_state_searching);
    append(records, 100, 3, 10'000'000, 5000, av::ae_state_converged);
    require(ended_by(hold, records) == 6, "converged twice, searching, then three converged: the search ends the run");

    // A record that carries no values is a state that stays too: a host that states none does not hold every request to the bound.
    hold.begin(10'000'000, 6400, 100);
    records.clear();
    append(records, 100, 1, 0, 0, av::ae_state_searching);
    append(records, 100, 3, 0, 0, av::ae_state_converged);
    require(ended_by(hold, records) == 4, "no values, the same run");

    // A record that states no values, among those that do, is not the same exposure as them.
    hold.begin(10'000'000, 6400, 100);
    records.clear();
    append(records, 100, 1, 10'000'000, 1000, av::ae_state_searching);
    for (unsigned each = 0; each < 4; ++each) {
        append(records, 100, 1, 10'000'000, 5000, av::ae_state_converged);
        append(records, 100, 1, 0, 0, av::ae_state_converged);
    }
    require(ended_by(hold, records) == 0, "a record of none between the records of one");

    // A hold that begins again starts from nothing: neither the run nor the search of the one before is kept.
    hold.begin(10'000'000, 6400, 100);
    records.clear();
    append(records, 100, 1, 10'000'000, 1000, av::ae_state_searching);
    append(records, 100, 2, 10'000'000, 5000, av::ae_state_converged);
    require(ended_by(hold, records) == 0, "two records of a run");
    hold.begin(10'000'000, 6400, 200);
    records.clear();
    append(records, 200, 5, 10'000'000, 5000, av::ae_state_converged);
    require(ended_by(hold, records) == 0, "the run of the hold before is not this one's, nor the search it saw: six records are the number without one");
    require(hold.settled(record_of(206, 10'000'000, 5000, av::ae_state_converged)), "the sixth ends it");

    // The run never ends a hold that a record of the exposure asked would not: records of other values, however alike, before
    // the host's search end nothing while a stale automatic record may sit between them (see the next test).
    hold.begin(10'000'000, 6400, 100);
    records.clear();
    append(records, 100, 1, 10'000'000, 5000, av::ae_state_converged);
    require(ended_by(hold, records) == 0, "one record is no run");
}

// An automatic record the host exposed before it learned of the write is not the manual exposure, whatever its state: the search that
// follows it is the manual one's, and starts the run again.
void check_a_stale_automatic_record_does_not_end_the_hold()
{
    ExposureHold hold;
    hold.begin(10'000'000, 6400, 100);
    std::vector<abi::Meta> records;
    // A scene so dark that the automatic exposure already sits where the camera clamps the manual one: the records before the
    // write and the ones after it state the same values.
    append(records, 100, 2, 10'000'000, 5000, av::ae_state_converged);
    append(records, 100, 1, 10'000'000, 1000, av::ae_state_searching);
    append(records, 100, 2, 10'000'000, 5000, av::ae_state_converged);
    require(ended_by(hold, records) == 0, "two stale records, the search, two records: no run of three");
    require(hold.settled(record_of(106, 10'000'000, 5000, av::ae_state_converged)), "the third record after the search ends it");

    // The one stale record of the review: automatic search, automatic converged, then the manual search and its values.
    hold.begin(666'675'000, 55, 100);
    records.clear();
    append(records, 100, 1, 20'000'000, 500, av::ae_state_searching);
    append(records, 100, 1, 20'000'000, 500, av::ae_state_converged);
    append(records, 100, 1, 300'000'000, 80, av::ae_state_searching);
    append(records, 100, 2, 666'675'000, 55, av::ae_state_converged);
    require(ended_by(hold, records) == 4, "the stale record ends nothing; the manual exposure ends it at once");
    hold.begin(666'675'000, 55, 100);
    records.clear();
    append(records, 100, 1, 20'000'000, 500, av::ae_state_searching);
    append(records, 100, 2, 20'000'000, 500, av::ae_state_converged);
    append(records, 100, 1, 300'000'000, 80, av::ae_state_searching);
    append(records, 100, 3, 700'000'000, 100, av::ae_state_converged);
    require(ended_by(hold, records) == 7, "two stale records are no run; the manual search starts it, and a camera that clamps ends it on its third");
}

// A host that never says searching in a manual exposure (the released host, whose device is not adjusting in the custom mode): its
// records state the exposure in the attachment's steps, and a camera that clamps is told by a longer run.
void check_a_host_that_never_says_searching_does_not_hold_every_request_to_the_bound()
{
    // The exposure asked, in the attachment's steps, ends the hold at the first record: no search is waited for.
    std::uint32_t at_once = 0, total = 0;
    for (std::uint32_t iso = 55; iso <= 5280; ++iso) {
        ExposureHold hold;
        hold.begin(10'000'000, iso, 10);
        ++total;
        if (hold.settled(record_of(11, attachment_time(10'000'000), attachment_iso(iso), av::ae_state_converged))) ++at_once;
    }
    require(at_once == total, "every sensitivity of the camera's range, in the attachment's series, at the first record");
    for (const std::uint32_t iso : {100u, 150u}) {
        for (std::int64_t ms = 10; ms <= 1000; ms += 10) {
            ExposureHold hold;
            hold.begin(ms * 1'000'000, iso, 10);
            require(hold.settled(record_of(11, attachment_time(std::uint64_t(ms) * 1'000'000), attachment_iso(iso), av::ae_state_converged)),
                    "every shutter of a slider, at the first record");
        }
    }
    // A camera that clamps: a run of six of the same values, past the frames of the old exposure that are still on their way.
    ExposureHold hold;
    hold.begin(10'000'000, 6400, 10);
    std::vector<abi::Meta> records;
    append(records, 10, 8, 10'000'000, 5000, av::ae_state_converged);
    require(ended_by(hold, records) == 6, "six records of one state");
    // The old exposure's frames before it, as many as the device takes to apply the new one: they are a run of their own values, and
    // the new values start another.
    hold.begin(10'000'000, 6400, 10);
    records.clear();
    append(records, 10, 5, 4'000'000, 800, av::ae_state_converged);
    append(records, 10, 8, 10'000'000, 5000, av::ae_state_converged);
    require(ended_by(hold, records) == 11, "five old frames, then six of the clamped values");
    hold.begin(10'000'000, 6400, 10);
    records.clear();
    append(records, 10, 5, 4'000'000, 800, av::ae_state_converged);
    require(ended_by(hold, records) == 0, "five old frames end nothing: a lone old exposure is neither the asked one nor a clamped one yet");
    // A search once seen is the host's, and its run is the shorter: the number is by what the host has said.
    hold.begin(10'000'000, 6400, 10);
    records.clear();
    append(records, 10, 1, 10'000'000, 1000, av::ae_state_searching);
    append(records, 10, 4, 10'000'000, 5000, av::ae_state_converged);
    require(ended_by(hold, records) == 4, "a host that has said searching: three");
}

// N2 of the confirmation: a time near the middle between two 1/N steps may be reported as either neighbour, for the device runs
// at its own line time, a little off the one written, and the attachment rounds that to a whole N.
void check_a_time_near_the_middle_of_two_steps_is_either_neighbour()
{
    struct Case {
        std::int64_t asked_ns;
        std::uint64_t actual_ns;
    };
    const Case cases[] = {
        {666'666'666, 666'991'000},  // 2/3 s runs at 666.991 ms: 1/1 s
        {666'000'000, 666'991'000},
        {667'000'000, 666'300'000},  // 667 ms runs at 666.3 ms: 1/2 s
        {400'000'000, 401'000'000},  // 1/2 s
        {285'000'000, 286'500'000},  // 1/3 s
        {180'000'000, 182'700'000},  // 1/5 s
    };
    for (const auto& value : cases) {
        const std::uint64_t reported = attachment_time(value.actual_ns);
        require(exposure_time_is(value.asked_ns, reported), "the step the device's time rounds to");
        require(exposure_time_is(value.asked_ns, attachment_time(std::uint64_t(value.asked_ns))), "and the one the time asked rounds to");
        ExposureHold hold;
        hold.begin(value.asked_ns, 100, 10);
        std::vector<abi::Meta> records;
        append(records, 10, 1, 20'000'000, 500, av::ae_state_converged);
        append(records, 10, 1, 20'000'000, 500, av::ae_state_searching);
        append(records, 10, 1, reported, 100, av::ae_state_converged);
        require(ended_by(hold, records) == 3, "the first record of the step the host states ends the hold");
    }
    // Both neighbours of 2/3 s, and no third.
    require(exposure_time_is(666'666'666, 1'000'000'000) && exposure_time_is(666'666'666, 500'000'000), "1/1 s and 1/2 s");
    require(!exposure_time_is(666'666'666, 333'333'333) && !exposure_time_is(666'666'666, 250'000'000), "no step further off");
    require(!exposure_time_is(666'666'666, 990'000'000) && !exposure_time_is(666'666'666, 510'000'000), "and no time that is no step");
    // The range of steps is the ones that the times within five percent round to (104.17 ms is 9.6 steps, and 109.4 ms rounds to 9).
    require(exposure_time_is(104'166'667, 111'111'111) && exposure_time_is(104'166'667, 100'000'000) && !exposure_time_is(104'166'667, 90'909'090) &&
                !exposure_time_is(104'166'667, 125'000'000),
            "1/9 s and 1/10 s, not 1/11 s or 1/8 s");
    // The range of steps is the ones that the times within five percent round to.
    require(exposure_time_is(100'000'000, 100'000'000) && exposure_time_is(100'000'000, 90'909'090) && !exposure_time_is(100'000'000, 111'111'111) &&
                !exposure_time_is(100'000'000, 83'333'333),
            "1/10 s and 1/11 s, not 1/9 s or 1/12 s");
    require(exposure_time_is(20'000'000, 20'833'333) && exposure_time_is(20'000'000, 18'867'924) && !exposure_time_is(20'000'000, 21'276'595) &&
                !exposure_time_is(20'000'000, 18'518'518),
            "1/48 s and 1/53 s, not 1/47 s or 1/54 s");
    // The longest step is a second, and a time over one has none.
    require(!exposure_time_is(1'200'000'000, 1'000'000'000) && !exposure_time_is(1'500'000'000, 1'000'000'000), "a time over a second is not a step");
    require(!exposure_time_is(700'000'000, 1'000'000'001) && exposure_time_is(700'000'000, 1'000'000'000), "and a step is not over a second by a nanosecond");
    require(exposure_time_is(950'000'000, 1'000'000'000) && exposure_time_is(1'000'000'000, 1'000'000'000) && !exposure_time_is(1'000'000'000, 500'000'000),
            "1/1 s, and a second is not a half");
}

// What a person sees who drags a shutter slider at a fixed sensitivity: each position is a request that changes the manual exposure
// and holds for it, on each host's records. No position holds to the bound, whatever the camera clamps.
void check_a_slider_drag_holds_no_position_to_the_bound()
{
    // The records a host makes after the write of one position, when the position before it was still the device's: the old
    // exposure's frames (`stale` of them), the host's search when it says one, then the exposure it holds, which a camera that
    // clamps changes. `attachment` hosts state the frame's own attachment in steps, the others the device's reading.
    struct Host {
        const char* name;
        unsigned stale;
        unsigned search;
        bool attachment;
    };
    const Host hosts[] = {{"the released host", 3, 0, true}, {"the first host", 2, 2, true}, {"the host with the tracker", 1, 2, false}};
    constexpr std::int64_t shortest = 22'727;  // a camera does not run a shorter exposure, and states its own for a shorter one asked
    for (const auto& host : hosts) {
        for (const std::uint32_t iso : {100u, 150u, 6400u}) {
            std::uint64_t held_before = 20'000'000;
            std::uint32_t held_iso_before = std::min<std::uint32_t>(iso, 5280);
            unsigned slowest = 0, slowest_taken = 0;
            // The slider runs from below the shortest the camera takes to a second, and back.
            for (std::int64_t step = 0; step < 200; ++step) {
                const std::int64_t position = step < 100 ? step : 199 - step;
                const std::int64_t asked = position == 0 ? 15'000 : position * 10'000'000;
                const std::uint64_t held = std::uint64_t(std::max(asked, shortest));
                const std::uint32_t held_iso = std::min<std::uint32_t>(iso, 5280);
                const auto state = [&](std::uint64_t exposure, std::uint32_t sensitivity) {
                    return std::pair<std::uint64_t, std::uint32_t>(host.attachment ? attachment_time(exposure) : exposure,
                                                                   host.attachment ? attachment_iso(sensitivity) : sensitivity);
                };
                ExposureHold hold;
                hold.begin(asked, iso, 10);
                std::vector<abi::Meta> records;
                const auto before = state(held_before, held_iso_before), now = state(held, held_iso);
                append(records, 10, host.stale, before.first, before.second, av::ae_state_converged);
                append(records, 10, host.search, before.first, before.second, av::ae_state_searching);
                append(records, 10, 12, now.first, now.second, av::ae_state_converged);
                const unsigned ended = ended_by(hold, records);
                require(ended != 0, host.name);
                slowest = std::max(slowest, ended);
                if (iso <= 5280 && position != 0) slowest_taken = std::max(slowest_taken, ended);
                held_before = held;
                held_iso_before = held_iso;
            }
            // A position the camera takes as asked ends at the first record that states it; one it clamps, by a run.
            const unsigned most = host.stale + host.search + (host.search != 0 ? 3 : 6);
            require(slowest <= most, host.name);
            if (iso <= 5280) require(slowest_taken <= host.stale + host.search + 1, "no position that the camera takes as asked waits for a run");
        }
    }
}

// A request that asks for more than the camera takes is held for what the planner wrote, which the camera has: a record of the
// camera's end of its range ends the hold, and a hold for the application's own value would last to its bound every time.
void check_the_hold_waits_for_what_the_planner_wrote()
{
    ControlPlanner planner(lens_limits());
    Request request;
    request.ae_mode = av::ae_off;
    request.exposure_ns = 5'000'000'000;
    request.sensitivity = 100'000;
    const auto writes = planner.plan(request);
    require(find(writes, abi::cid::exposure_ns)->value == 1'000'000'000 && find(writes, abi::cid::iso)->value == 3200, "the planner clamps");
    require(planner.manual_exposure_ns(request) == 1'000'000'000, "the exposure it holds the sensor for is the clamped one");

    ExposureHold hold;
    hold.begin(planner.manual_exposure_ns(request), planner.clamp_iso(request.sensitivity), 10);
    require(!hold.settled(record_of(11, 20'000'000, 500, av::ae_state_searching)), "searching");
    require(hold.settled(record_of(12, 1'000'000'000, 3200, av::ae_state_converged)), "the camera's longest and highest ends it");
    request.exposure_ns = 1;
    request.sensitivity = 1;
    require(planner.manual_exposure_ns(request) == 25'000, "the shortest, at the low end");
    hold.begin(planner.manual_exposure_ns(request), planner.clamp_iso(request.sensitivity), 20);
    require(!hold.settled(record_of(21, 20'000'000, 500, av::ae_state_searching)), "searching");
    require(hold.settled(record_of(22, 25'000, 32, av::ae_state_converged)), "and the shortest and lowest");
}

// A camera the host made black has no frames to wait for, and no record arrives while the hold queues no buffer.
void check_no_hold_for_a_camera_the_host_made_black()
{
    require(ExposureHold::needed(false, 0), "no record yet: the hold waits for the first");
    require(ExposureHold::needed(false, abi::frame_flag::black), "the flags of no record are none");
    require(ExposureHold::needed(true, 0) && ExposureHold::needed(true, abi::frame_flag::still), "a camera that makes frames");
    for (const auto flag : {abi::frame_flag::black, abi::frame_flag::interrupted, abi::frame_flag::blocked, abi::frame_flag::resuming}) {
        require(!ExposureHold::needed(true, flag), "the newest record says the camera is black: nothing to hold for");
        require(!ExposureHold::needed(true, flag | abi::frame_flag::still), "whatever else it says");
    }
    // The records that end a hold are the ones that it does not start for.
    ExposureHold hold;
    for (const auto flag : {abi::frame_flag::black, abi::frame_flag::interrupted, abi::frame_flag::blocked, abi::frame_flag::resuming}) {
        hold.begin(8'333'333, 400, 5);
        require(hold.settled(record_of(6, 0, 0, av::ae_state_searching, flag)) == !ExposureHold::needed(true, flag), "one list");
    }
}

// The clock of a request counts the exposure of a camera that can hold one.
void check_the_clock_counts_a_manual_exposure_only_where_there_is_one()
{
    Request request;
    request.ae_mode = av::ae_off;
    request.exposure_ns = 23'000'000'000;
    ControlPlanner planner(lens_limits());
    require(planner.manual_exposure_ns(request) == 1'000'000'000, "the longest the camera has, not the application's 23 s");
    request.exposure_ns = 667'000'000;
    require(planner.manual_exposure_ns(request) == 667'000'000, "a manual exposure");
    request.ae_mode = av::ae_on;
    require(planner.manual_exposure_ns(request) == 0, "an automatic request has none");

    auto limits = lens_limits();
    limits.manual_sensor = false;
    ControlPlanner fixed(limits);
    request.ae_mode = av::ae_off;
    request.exposure_ns = 23'000'000'000;
    require(!fixed.manual_exposure_of(request) && fixed.manual_exposure_ns(request) == 0,
            "a camera without the sensor controls takes AE_MODE_OFF and a long time and lengthens nothing");
}

void check_the_frame_rate_of_an_exposure()
{
    // An automatic request runs at the nearest whole rate of what it asks for, as it always did: nothing lower.
    for (int rate = 1; rate <= 240; ++rate)
        for (const double wobble : {-0.4, -0.1, 0.0, 0.1, 0.4})
            require(frame_rate_of(rate + wobble, false, 0) == std::uint32_t(std::clamp(std::llround(rate + wobble), 1ll, 240ll)),
                    "an automatic request keeps the nearest rate");
    require(frame_rate_of(29.97, false, 0) == 30 && frame_rate_of(1.5, false, 0) == 2, "nearest");
    require(frame_rate_of(30.0, false, 500'000'000) == 30, "the exposure of an automatic request is not a limit of its rate");
    require(frame_rate_of(0.0, false, 0) == 0 && frame_rate_of(-1.0, true, 0) == 0, "no rate asked, none set");
    require(frame_rate_of(1000.0, false, 0) == 240 && frame_rate_of(0.2, false, 0) == 1, "within the camera's");

    // A manual request rounds down: the interval is never shorter than the frame duration it asked.
    require(frame_rate_of(29.97, true, 0) == 29, "29.97 is 29");
    require(frame_rate_of(1e9 / 33'333'334.0, true, 0) == 30, "a duration that Android rounded up to the nanosecond is 30");
    require(frame_rate_of(1e9 / 33'333'333.0, true, 0) == 30, "and the one it rounded down");
    // A rate within five in ten thousand of a whole one is that one. The third step of an exposure range of 23 us to 1 s is
    // 333'348'667 ns, 2.99987 frames a second: at two the camera runs 500 ms frames and the hold is over before the exposure
    // is in. The device shortens such an exposure to the 333 ms of three frames, by less than 0.005 percent.
    require(frame_rate_of(30.0, true, 333'348'667) == 3, "a third step of the range is three");
    require(frame_rate_of(1e9 / 333'348'667.0, true, 333'348'667) == 3, "and with a frame duration of the exposure");
    // The third step of other ranges: their minimum over their maximum is the offset (2 min / max).
    for (const auto& [low, high] : {std::pair<std::int64_t, std::int64_t>{22'000, 333'333'333}, {100'000, 1'000'000'000},
                                    {30'000, 500'000'000}}) {
        for (std::int64_t step = 1; step <= 2; ++step) {
            const std::int64_t exposure = low + step * ((high - low) / 3);
            const double whole = 1e9 / double(step * high / 3);
            require(frame_rate_of(240.0, true, exposure) == std::uint32_t(std::max(1.0, std::floor(whole + 1e-9))),
                    "a third step runs at the whole rate of the step");
        }
    }
    // And never faster than the exposure: a 667 ms exposure on a 2 fps stream is shortened to 500 ms by the device.
    require(frame_rate_of(1e9 / 666'675'000.0, true, 666'675'000) == 1, "666 ms: one frame a second");
    require(frame_rate_of(30.0, true, 500'000'000) == 2, "500 ms: two a second");
    require(frame_rate_of(30.0, true, 1'000'000'000) == 1, "a second: one a second");
    require(frame_rate_of(30.0, true, 8'333'333) == 30, "a short exposure leaves the rate");
    require(frame_rate_of(30.0, true, 33'333'333) == 30, "an exposure of exactly a frame");
    require(frame_rate_of(30.0, true, 2'000'000'000) == 1, "never below one");

    // A value that is not a number of frames a second asks for no rate, and a huge one asks for the fastest.
    const double infinity = std::numeric_limits<double>::infinity(), nan = std::numeric_limits<double>::quiet_NaN();
    for (const bool manual : {false, true}) {
        require(frame_rate_of(infinity, manual, 0) == 0 && frame_rate_of(-infinity, manual, 0) == 0, "infinity");
        require(frame_rate_of(nan, manual, 0) == 0 && frame_rate_of(nan, manual, 8'333'333) == 0, "not a number");
        require(frame_rate_of(1e300, manual, 0) == 240 && frame_rate_of(1e19, manual, 0) == 240, "a huge rate is the fastest");
    }
    require(frame_rate_of(1e19, true, 8'333'333) == 120, "a huge rate of a manual exposure is the exposure's own");
}

void check_a_frame_lasts_as_long_as_its_exposure()
{
    abi::Meta meta{};
    meta.exposure_ns = 667'000'000;
    meta.frame_duration_ns = 33'333'333;
    meta.ae_state = av::ae_state_converged;
    Request request;
    request.ae_mode = av::ae_off;
    auto result = result_of(meta, request, false, false, false);
    require(result.exposure_ns == 667'000'000 && result.frame_duration_ns == 667'000'000,
            "a long exposure's frame is as long as the exposure");
    meta.exposure_ns = 8'333'333;
    require(result_of(meta, request, false, false, false).frame_duration_ns == 33'333'333, "a short exposure leaves the duration");
}

void check_focus_and_locks()
{
    ControlPlanner planner(lens_limits());
    Request request;
    request.af_mode = av::af_auto;
    request.af_trigger = av::af_trigger_start;
    auto writes = planner.plan(request);
    require(find(writes, abi::cid::focus_auto)->value == 0, "single AF is not continuous");
    require(find(writes, abi::cid::auto_focus_start) != nullptr, "the trigger starts a scan");

    require(planner.af_engaged(), "the trigger engages the scan");
    request.af_trigger = av::af_trigger_idle;
    writes = planner.plan(request);
    require(find(writes, abi::cid::auto_focus_start) == nullptr, "an idle trigger starts nothing");
    require(planner.af_engaged(), "the scan stays engaged");

    request.af_trigger = av::af_trigger_cancel;
    writes = planner.plan(request);
    require(find(writes, abi::cid::auto_focus_stop) != nullptr, "cancel stops it");
    require(!planner.af_engaged(), "and ends it");

    // A new mode starts over, and a manual lens is told where to be though a scan
    // may have moved it since the request last said so.
    request.af_mode = av::af_off;
    request.af_trigger = av::af_trigger_idle;
    request.focus_distance = 2.0f;
    accepted(planner, planner.plan(request));
    request.af_mode = av::af_auto;
    accepted(planner, planner.plan(request));
    request.af_trigger = av::af_trigger_start;
    accepted(planner, planner.plan(request));
    require(planner.af_engaged(), "engaged again");
    request.af_mode = av::af_off;
    request.af_trigger = av::af_trigger_idle;
    writes = planner.plan(request);
    require(!planner.af_engaged(), "a change of mode ends the scan");
    require(find(writes, abi::cid::focus_absolute) != nullptr && find(writes, abi::cid::focus_absolute)->value == 2000,
            "the manual lens is moved again after a scan");
    require(find(writes, abi::cid::auto_focus_start) == nullptr, "and nothing else is pressed");

    // The press and the cancel are the last write of the request: the scan runs after
    // the region, the locks, the white balance and the zoom that the same request states.
    for (const auto trigger : {av::af_trigger_start, av::af_trigger_cancel}) {
        ControlPlanner ordered(lens_limits());
        Request full;
        full.af_mode = av::af_auto;
        full.af_trigger = trigger;
        full.af_region = {1000, 750, 3000, 2250, 500};
        full.ae_region = {500, 500, 1500, 1500, 300};
        full.ae_lock = true;
        full.awb_lock = true;
        full.awb_mode = av::awb_daylight;
        full.zoom_ratio = 2.0f;
        full.flash_mode = av::flash_torch;
        full.video_stabilization = true;
        writes = ordered.plan(full);
        const auto scan = trigger == av::af_trigger_start ? abi::cid::auto_focus_start : abi::cid::auto_focus_stop;
        require(writes.size() > 8 && writes.back().id == scan, "the press or the cancel is written last");
        for (const auto id : {abi::cid::af_region, abi::cid::lock_3a, abi::cid::auto_n_preset_white_balance,
                              abi::cid::ae_region, abi::cid::zoom_q16, abi::cid::flash_led_mode,
                              abi::cid::image_stabilization})
            require(find(writes, id) != nullptr && find(writes, id) != &writes.back(),
                    "every other setting of the request is written before it");
        std::size_t scans = 0;
        for (const auto& write : writes) scans += write.id == scan ? 1 : 0;
        require(scans == 1, "and written once");
    }

    // In continuous AF a trigger locks focus until it is cancelled.
    ControlPlanner continuous(lens_limits());
    Request pic;
    pic.af_trigger = av::af_trigger_start;
    writes = accepted(continuous, continuous.plan(pic));
    require(find(writes, abi::cid::lock_3a)->value == abi::v4l2_value::lock_focus, "focus locked by the trigger");
    require(!continuous.af_engaged(), "the scanning flag is for the scanning modes");
    pic.af_trigger = av::af_trigger_idle;
    writes = accepted(continuous, continuous.plan(pic));
    require(find(writes, abi::cid::lock_3a) == nullptr, "the lock holds");
    pic.af_trigger = av::af_trigger_cancel;
    writes = continuous.plan(pic);
    require(find(writes, abi::cid::lock_3a)->value == 0, "cancel releases it");

    Request locked;
    locked.ae_lock = true;
    locked.awb_lock = true;
    ControlPlanner locks(lens_limits());
    require(find(locks.plan(locked), abi::cid::lock_3a)->value ==
                (abi::v4l2_value::lock_exposure | abi::v4l2_value::lock_white_balance),
            "exposure and white balance locks");

    // A fixed-focus camera writes no focus controls.
    auto fixed = lens_limits();
    fixed.flags &= ~abi::feature::autofocus;
    ControlPlanner nofocus(fixed);
    writes = nofocus.plan(Request{});
    require(find(writes, abi::cid::focus_auto) == nullptr && find(writes, abi::cid::af_region) == nullptr, "fixed focus");
}

void check_other_controls()
{
    ControlPlanner planner(lens_limits());
    Request request;
    request.ae_compensation_steps = 3;
    request.awb_mode = av::awb_daylight;
    request.zoom_ratio = 25.0f;
    request.flash_mode = av::flash_torch;
    request.ae_mode = av::ae_on;
    request.test_pattern = av::pattern_solid_color;
    request.rotate_and_crop = av::rotate_auto;
    request.jpeg_quality = 120;
    request.video_stabilization = true;
    auto writes = planner.plan(request);
    require(find(writes, abi::cid::auto_exposure_bias)->value == 1000, "three thirds of a stop is a thousand");
    require(find(writes, abi::cid::auto_white_balance)->value == 0 && find(writes, abi::cid::auto_n_preset_white_balance)->value == 6,
            "the daylight preset");
    require(find(writes, abi::cid::zoom_q16)->value == std::int64_t(to_q16(10.0)), "zoom clamped to the camera's");
    require(find(writes, abi::cid::flash_led_mode)->value == abi::v4l2_value::flash_led_torch, "torch");
    require(find(writes, abi::cid::still_flash)->value == 0, "no flash for the still without a request");
    require(find(writes, abi::cid::test_pattern)->value == 1, "a test pattern is black");
    require(find(writes, abi::cid::rotate_and_crop)->value == abi::v4l2_value::rotate_automatic, "automatic rotation");
    require(find(writes, abi::cid::image_stabilization)->value == 1, "stabilization");
    require(find(writes, abi::cid::jpeg_compression_quality)->value == 100, "quality clamped");

    request.ae_mode = av::ae_on_always_flash;
    request.flash_mode = av::flash_off;
    planner.reset();
    require(find(planner.plan(request), abi::cid::still_flash)->value == 2, "always flash");
    request.ae_mode = av::ae_on;
    request.flash_mode = av::flash_single;
    planner.reset();
    require(find(planner.plan(request), abi::cid::still_flash)->value == 2, "a single flash");
    request.ae_mode = av::ae_on_auto_flash;
    request.flash_mode = av::flash_off;
    planner.reset();
    require(find(planner.plan(request), abi::cid::still_flash)->value == 1, "automatic flash");

    // The presets the host offers (2, 3, 6, 8, 9); it skips the warm fluorescent and
    // the twilight ones.
    require(awb_preset(av::awb_incandescent) == 2 && awb_preset(av::awb_fluorescent) == 3 && awb_preset(av::awb_daylight) == 6 &&
                awb_preset(av::awb_cloudy_daylight) == 8 && awb_preset(av::awb_shade) == 9,
            "presets");
    require(!awb_preset(av::awb_warm_fluorescent) && !awb_preset(av::awb_twilight), "no preset the host skips");
    require(!awb_preset(av::awb_auto) && !awb_preset(av::awb_off), "auto and off are not presets");
    require(rotate_value(av::rotate_none) == 0 && rotate_value(av::rotate_90) == 1 && rotate_value(av::rotate_180) == 2 &&
                rotate_value(av::rotate_270) == 3,
            "rotation values");

    // A camera without manual white balance has no presets: the preset is automatic.
    auto zoom_camera = lens_limits();
    zoom_camera.flags &= ~abi::feature::manual_white_balance;
    ControlPlanner zoom_planner(zoom_camera);
    writes = zoom_planner.plan(request);
    require(find(writes, abi::cid::auto_white_balance)->value == 1 && find(writes, abi::cid::auto_n_preset_white_balance) == nullptr,
            "no presets without manual white balance");

    // A camera without a torch or flash writes no flash controls.
    auto plain = lens_limits();
    plain.flags &= ~(abi::feature::flash | abi::feature::torch | abi::feature::zoom);
    ControlPlanner without(plain);
    writes = without.plan(request);
    require(find(writes, abi::cid::flash_led_mode) == nullptr && find(writes, abi::cid::still_flash) == nullptr &&
                find(writes, abi::cid::zoom_q16) == nullptr,
            "no flash, no zoom");
}

// The flash mode of a request counts only under the AE modes OFF and ON; under an auto-flash or an
// always-flash AE mode the AE mode decides, and a torch or a single flash that the request also asks for
// is not lit (CTS asks for a torch under auto flash and expects the flash state ready, not fired).
void check_the_ae_mode_decides_the_flash()
{
    for (const auto ae : {av::ae_off, av::ae_on}) {
        ControlPlanner planner(lens_limits());
        Request request;
        request.ae_mode = ae;
        request.flash_mode = av::flash_torch;
        auto writes = planner.plan(request);
        require(find(writes, abi::cid::flash_led_mode)->value == abi::v4l2_value::flash_led_torch, "a torch under AE OFF or ON is lit");
        request.flash_mode = av::flash_single;
        planner.reset();
        writes = planner.plan(request);
        require(find(writes, abi::cid::flash_led_mode)->value == abi::v4l2_value::flash_led_off, "a single flash is no torch");
        require(find(writes, abi::cid::still_flash)->value == 2, "a single flash under AE OFF or ON fires for the still");
    }
    for (const auto ae : {av::ae_on_auto_flash, av::ae_on_always_flash}) {
        ControlPlanner planner(lens_limits());
        Request request;
        request.ae_mode = ae;
        request.flash_mode = av::flash_torch;
        auto writes = planner.plan(request);
        require(find(writes, abi::cid::flash_led_mode)->value == abi::v4l2_value::flash_led_off,
                "no torch under an auto-flash or always-flash AE mode");
        request.flash_mode = av::flash_single;
        planner.reset();
        writes = planner.plan(request);
        const auto still = find(writes, abi::cid::still_flash)->value;
        require(still == (ae == av::ae_on_always_flash ? 2 : 1),
                "the AE mode, not the flash mode, decides the flash of the still");
    }
}

void check_regions()
{
    ControlPlanner planner(lens_limits());
    Request request;
    request.ae_region = {1000, 750, 3000, 2250, 500};
    auto writes = planner.plan(request);
    const auto* region = find(writes, abi::cid::ae_region);
    require(region != nullptr && region->is_region, "an AE region");
    require(region->region[0] == to_q16(0.25) && region->region[1] == to_q16(0.25), "origin");
    require(region->region[2] == to_q16(0.5) && region->region[3] == to_q16(0.5), "size");
    require(region->region[4] == 500, "weight");
    require(find(planner.plan(request), abi::cid::ae_region) != nullptr, "a region the camera has not accepted is written again");
    accepted(planner, writes);
    require(find(planner.plan(request), abi::cid::ae_region) == nullptr, "unchanged");

    request.ae_region.weight = 0;
    region = find(planner.plan(request), abi::cid::ae_region);
    require(region != nullptr && region->region == std::array<std::uint32_t, abi::region_words>{}, "weight 0 clears");

    // Regions outside the array are clipped, and an empty one clears.
    const auto words = region_words({-100, -100, 8000, 6000, 1500}, lens_limits());
    require(words[0] == 0 && words[2] == to_q16(1.0) && words[3] == to_q16(1.0) && words[4] == 1000, "clipped");
    require(region_words({10, 10, 10, 50, 100}, lens_limits())[4] == 0, "an empty region is cleared");
}

void check_results()
{
    abi::Meta meta{};
    meta.exposure_ns = 10'000'000;
    meta.frame_duration_ns = 33'333'333;
    meta.iso = 125;
    meta.ae_state = av::ae_state_converged;
    meta.af_state = av::af_state_focused_locked;
    meta.awb_state = av::awb_state_converged;
    meta.lens_position_q16 = to_q16(2.5);
    meta.aperture_x100 = 180;
    meta.focal_length_um = 5100;
    meta.zoom_ratio_q16 = to_q16(1.5);
    meta.wb_gain_q16[0] = to_q16(1.8);
    meta.wb_gain_q16[1] = to_q16(1.0);
    meta.wb_gain_q16[2] = to_q16(1.4);
    meta.flash_state = 0;

    Request request;
    auto result = result_of(meta, request, true, false, true); // the HAL holds a lock, so the host's lock stands
    require(result.ae_state == av::ae_state_converged && result.af_state == av::af_state_focused_locked &&
                result.awb_state == av::awb_state_converged,
            "the host's states");
    require(result.exposure_ns == 10'000'000 && result.sensitivity == 125 && result.frame_duration_ns == 33'333'333, "what applied");
    require(result.focus_distance == 2.5f && result.aperture == 1.8f && result.focal_length_mm == 5.1f, "optics");
    require(result.zoom_ratio == 1.5f, "zoom");
    require(result.flash_state == av::flash_state_ready, "a flash that has no state is ready");

    request.ae_precapture_trigger = av::ae_trigger_start;
    require(result_of(meta, request, true, false, false).ae_state == av::ae_state_precapture, "a precapture trigger reports PRECAPTURE");
    request.ae_precapture_trigger = av::ae_trigger_idle;
    request.ae_mode = av::ae_off;
    request.af_mode = av::af_off;
    request.awb_mode = av::awb_off;
    result = result_of(meta, request, false, false, false);
    require(result.ae_state == av::ae_state_inactive && result.af_state == av::af_state_inactive &&
                result.awb_state == av::awb_state_inactive,
            "manual modes are inactive");
    require(result.flash_state == av::flash_state_unavailable, "no flash");
    meta.zoom_ratio_q16 = 0;
    require(result_of(meta, request, false, false, false).zoom_ratio == 1.0f, "a record without zoom says 1.0");

    // AF in the scanning modes: inactive until a trigger, ACTIVE_SCAN for the request
    // that triggers, the host's state while the scan is engaged, inactive again
    // after a cancel (not engaged); the continuous modes are the host's state.
    request = Request{};
    request.af_mode = av::af_auto;
    meta.af_state = av::af_state_focused_locked; // the host locks at once with FOCUS_AUTO off
    require(result_of(meta, request, true, false, false).af_state == av::af_state_inactive, "inactive before the first trigger");
    request.af_trigger = av::af_trigger_start;
    require(result_of(meta, request, true, true, false).af_state == av::af_state_active_scan, "the triggering request is scanning");
    request.af_trigger = av::af_trigger_idle;
    require(result_of(meta, request, true, true, false).af_state == av::af_state_focused_locked, "then the host's state");
    meta.af_state = av::af_state_not_focused_locked;
    require(result_of(meta, request, true, true, false).af_state == av::af_state_not_focused_locked, "including a failed scan");
    request.af_trigger = av::af_trigger_cancel;
    require(result_of(meta, request, true, false, false).af_state == av::af_state_inactive, "inactive after a cancel");
    request.af_mode = av::af_macro;
    request.af_trigger = av::af_trigger_idle;
    require(result_of(meta, request, true, false, false).af_state == av::af_state_inactive, "macro scans like auto");
    request.af_mode = av::af_continuous_picture;
    meta.af_state = av::af_state_passive_focused;
    require(result_of(meta, request, true, false, false).af_state == av::af_state_passive_focused, "continuous focus is the host's state");

    // A continuous mode says a lock only while the HAL's trigger holds one: after a
    // cancel the host's lens stays locked for some frames, and Android wants the
    // passive states then.
    meta.af_state = av::af_state_focused_locked;
    require(result_of(meta, request, true, false, true).af_state == av::af_state_focused_locked, "a held lock is reported");
    require(result_of(meta, request, true, false, false).af_state == av::af_state_passive_focused,
            "a lock the HAL does not hold is passive focus");
    meta.af_state = av::af_state_not_focused_locked;
    require(result_of(meta, request, true, false, true).af_state == av::af_state_not_focused_locked, "a held failed lock is reported");
    require(result_of(meta, request, true, false, false).af_state == av::af_state_passive_unfocused,
            "a failed lock the HAL does not hold is passive unfocus");
    request.af_mode = av::af_continuous_video;
    require(result_of(meta, request, true, false, false).af_state == av::af_state_passive_unfocused, "continuous video masks too");

    // No scan of a continuous mode is an ACTIVE_SCAN (Android's state table has none): the host's lens, held by a trigger
    // and scanning, or released by a cancel and scanning again, says PASSIVE_SCAN whatever it holds.
    meta.af_state = av::af_state_active_scan;
    for (const auto mode : {av::af_continuous_picture, av::af_continuous_video}) {
        request.af_mode = mode;
        require(result_of(meta, request, true, false, false).af_state == av::af_state_passive_scan, "a scan with no lock is passive");
        const auto locked = result_of(meta, request, true, false, true).af_state;
        require(locked != av::af_state_active_scan, "a scan under a trigger is never an active scan in a continuous mode");
    }
    meta.af_state = av::af_state_passive_scan;
    require(result_of(meta, request, true, false, false).af_state == av::af_state_passive_scan, "a passive scan stays one");
}

void check_a_trigger_of_a_continuous_mode_locks_as_android_says()
{
    const auto state_of = [](std::uint32_t mode, std::uint32_t host, bool locked) {
        abi::Meta meta{};
        meta.af_state = host;
        Request request;
        request.af_mode = mode;
        return result_of(meta, request, true, false, locked).af_state;
    };
    // CONTINUOUS_VIDEO locks at once: the very result of the trigger is a locked state, whatever the host's lens was doing.
    for (const auto host : {av::af_state_inactive, av::af_state_passive_scan, av::af_state_active_scan, av::af_state_passive_unfocused,
                            av::af_state_not_focused_locked})
        require(state_of(av::af_continuous_video, host, true) == av::af_state_not_focused_locked,
                "video: focus not found at the trigger is NOT_FOCUSED_LOCKED at once");
    for (const auto host : {av::af_state_passive_focused, av::af_state_focused_locked})
        require(state_of(av::af_continuous_video, host, true) == av::af_state_focused_locked, "video: focus found is FOCUSED_LOCKED at once");
    // CONTINUOUS_PICTURE locks at once for a focus found or lost; a scan under way is passive until it ends.
    require(state_of(av::af_continuous_picture, av::af_state_passive_focused, true) == av::af_state_focused_locked, "picture: found, locked");
    require(state_of(av::af_continuous_picture, av::af_state_passive_unfocused, true) == av::af_state_not_focused_locked, "picture: lost, locked");
    require(state_of(av::af_continuous_picture, av::af_state_active_scan, true) == av::af_state_passive_scan, "picture: a scan says passive scan");
    require(state_of(av::af_continuous_picture, av::af_state_passive_scan, true) == av::af_state_passive_scan, "until the host's lens ends it");
    require(state_of(av::af_continuous_picture, av::af_state_focused_locked, true) == av::af_state_focused_locked, "and then it is locked");
    require(state_of(av::af_continuous_picture, av::af_state_not_focused_locked, true) == av::af_state_not_focused_locked, "either way");
    // Without a lock the states are the passive ones.
    for (const auto mode : {av::af_continuous_picture, av::af_continuous_video}) {
        require(state_of(mode, av::af_state_focused_locked, false) == av::af_state_passive_focused, "no lock held: found is passive focus");
        require(state_of(mode, av::af_state_not_focused_locked, false) == av::af_state_passive_unfocused, "and lost passive unfocus");
        require(state_of(mode, av::af_state_active_scan, false) == av::af_state_passive_scan, "a scan is passive");
        require(state_of(mode, av::af_state_inactive, false) == av::af_state_inactive, "inactive stays inactive");
    }
}

void check_focus_lock_follows_the_trigger()
{
    // The planner holds the lock the mask asks about: a trigger of a continuous mode locks, a cancel
    // or a change of mode releases.
    ControlPlanner planner(lens_limits());
    Request request;
    request.af_mode = av::af_continuous_picture;
    planner.plan(request);
    require(!planner.focus_locked(), "no lock before a trigger");
    request.af_trigger = av::af_trigger_start;
    planner.plan(request);
    require(planner.focus_locked(), "the trigger locks");
    request.af_trigger = av::af_trigger_idle;
    planner.plan(request);
    require(planner.focus_locked(), "the lock holds");
    request.af_trigger = av::af_trigger_cancel;
    planner.plan(request);
    require(!planner.focus_locked(), "the cancel releases");
    request.af_trigger = av::af_trigger_start;
    planner.plan(request);
    request.af_trigger = av::af_trigger_idle;
    request.af_mode = av::af_continuous_video;
    planner.plan(request);
    require(!planner.focus_locked(), "a change of mode releases");
    planner.reset();
    require(!planner.focus_locked(), "a reset releases");
}

// A fake host's focus states, one result each, as V4l2FrameSource::FrameResult asks the planner.
struct AfRun {
    ControlPlanner planner;
    States states;
    explicit AfRun(const Limits& limits = lens_limits()) : planner(limits) {}

    std::uint32_t next(std::uint8_t mode, std::uint32_t host, std::uint8_t trigger = av::af_trigger_idle,
                       std::uint64_t frame_ns = 33'333'333)
    {
        abi::Meta meta{};
        meta.af_state = host;
        meta.frame_duration_ns = frame_ns;
        Request request;
        request.af_mode = mode;
        request.af_trigger = trigger;
        const auto state = result_of(meta, request, true, planner.af_engaged(), planner.focus_locked(), std::nullopt,
                                     planner.af_state_of(request, meta)).af_state;
        states.push_back(state);
        return state;
    }
    // A trigger and then an idle result for each of the host's states, the first of which is the trigger's.
    States triggered(std::uint8_t mode, const std::vector<std::uint32_t>& hosts, std::uint64_t frame_ns = 33'333'333)
    {
        states.clear();
        for (std::size_t index = 0; index < hosts.size(); ++index)
            next(mode, hosts[index], index == 0 ? av::af_trigger_start : av::af_trigger_idle, frame_ns);
        return states;
    }
    // The results from a trigger until the sequence ends (the trigger's own counted), the host saying `host` at each.
    unsigned results_to_lock(std::uint8_t mode, std::uint32_t host, std::uint64_t frame_ns, unsigned give_up = 200)
    {
        states.clear();
        for (unsigned index = 0; index < give_up; ++index) {
            const auto state = next(mode, host, index == 0 ? av::af_trigger_start : av::af_trigger_idle, frame_ns);
            if (state == av::af_state_focused_locked || state == av::af_state_not_focused_locked) return index + 1;
        }
        return 0;
    }
};

// The HAL's order for a frame: the request's writes, then the result for the host's state.
struct LensRun {
    ControlPlanner planner{lens_limits()};
    std::int64_t locks = 0; // lock_3a as the camera last took it

    std::uint32_t next(std::uint8_t mode, std::uint32_t host, std::uint8_t trigger = av::af_trigger_idle)
    {
        abi::Meta meta{};
        meta.af_state = host;
        meta.frame_duration_ns = 33'333'333;
        Request request;
        request.af_mode = mode;
        request.af_trigger = trigger;
        const auto writes = accepted(planner, planner.plan(request));
        if (const auto* write = find(writes, abi::cid::lock_3a)) locks = write->value;
        return planner.af_state_of(request, meta);
    }
    [[nodiscard]] bool lens_locked() const { return (locks & abi::v4l2_value::lock_focus) != 0; }

    // A request that fails after its writes: it has no result.
    void failed(std::uint8_t mode, std::uint8_t trigger)
    {
        Request request;
        request.af_mode = mode;
        request.af_trigger = trigger;
        const auto writes = accepted(planner, planner.plan(request));
        if (const auto* write = find(writes, abi::cid::lock_3a)) locks = write->value;
    }
};

// CTS's rule for the results from a trigger's own on (RobustnessTest#verifyAfSequence): the scanning modes say ACTIVE_SCAN
// until a locked state, CONTINUOUS_PICTURE PASSIVE_SCAN until one, CONTINUOUS_VIDEO a locked one at once, and nothing but a
// locked state follows one.
bool focus_sequence_is_legal(std::uint8_t mode, const States& states)
{
    const auto locked = [](std::uint32_t state) {
        return state == av::af_state_focused_locked || state == av::af_state_not_focused_locked;
    };
    bool complete = false;
    for (const auto state : states) {
        if (complete) {
            if (!locked(state)) return false;
            continue;
        }
        const auto scan = mode == av::af_continuous_picture ? av::af_state_passive_scan : av::af_state_active_scan;
        if (!locked(state) && (mode == av::af_continuous_video || state != scan)) return false;
        complete = locked(state);
    }
    return true;
}

void check_the_focus_waits_for_the_hosts_scan()
{
    constexpr auto inactive = av::af_state_inactive, passive_scan = av::af_state_passive_scan,
                   passive_focused = av::af_state_passive_focused, active_scan = av::af_state_active_scan,
                   focused = av::af_state_focused_locked, unfocused = av::af_state_not_focused_locked,
                   passive_unfocused = av::af_state_passive_unfocused;
    constexpr auto start = av::af_trigger_start, cancel = av::af_trigger_cancel;
    constexpr auto automatic = av::af_auto, picture = av::af_continuous_picture, video = av::af_continuous_video;

    for (const auto mode : {av::af_auto, av::af_macro}) {
        // The host rests for the frames it took before the scan began, scans, and locks.
        AfRun run;
        require(run.triggered(mode, {focused, focused, active_scan, focused, focused}) ==
                    States({active_scan, active_scan, active_scan, active_scan, focused}) && focus_sequence_is_legal(mode, run.states),
                "locked, locked, scanning, locked: a scan is under way until the host has locked after it");
        require(run.next(mode, active_scan) == focused && run.next(mode, focused) == focused, "and the lock is held");

        AfRun first;
        require(first.triggered(mode, {active_scan, active_scan, focused, focused}) ==
                    States({active_scan, active_scan, active_scan, focused}) && focus_sequence_is_legal(mode, first.states),
                "scanning first: two rests in a row end it");
        require(std::string_view{first.planner.focus_end()} == "after a scan" && first.planner.focus_results() == 3,
                "what the HAL logs: how it ended");
        require(first.next(mode, focused) == focused && first.planner.focus_end() == nullptr, "once");
        AfRun at_trigger;
        require(at_trigger.triggered(mode, {active_scan, focused, focused}) == States({active_scan, active_scan, focused}),
                "a scan under way at the trigger is one the host has said");
    }

    // A sharp scene: the host never scans. The lock is told after the frames in flight, not after the bound.
    AfRun sharp;
    require(sharp.results_to_lock(automatic, focused, 33'333'333) == ControlPlanner::af_no_scan_results + 1,
            "no scan: the host's rest is believed after the results in flight");
    require(sharp.states.back() == focused && focus_sequence_is_legal(automatic, sharp.states), "and is a focused lock");
    require(std::string_view{sharp.planner.focus_end()} == "no scan", "logged as a lens that did not scan");
    AfRun slow_sharp;
    require(slow_sharp.results_to_lock(automatic, focused, 200'000'000) == ControlPlanner::af_no_scan_results + 1,
            "the same at a slow rate (1.2 s of frames: under the bound)");

    // A host that does not rest: the bound ends it, unfocused, at 1.5 s of frames or 90 results.
    AfRun endless;
    require(endless.results_to_lock(automatic, active_scan, 100'000'000) == 16, "15 results of 100 ms after the trigger's");
    require(endless.states.back() == unfocused && focus_sequence_is_legal(automatic, endless.states), "unfocused");
    require(std::string_view{endless.planner.focus_end()} == "limit", "logged as ended by the bound");
    require(endless.next(automatic, focused) == unfocused && endless.next(automatic, active_scan) == unfocused,
            "and held, whatever the host does next");
    AfRun endless_fast;
    require(endless_fast.results_to_lock(automatic, active_scan, 4'000'000) == ControlPlanner::af_results_limit + 1,
            "at a high rate the number of the results ends it");
    AfRun endless_unknown;
    require(endless_unknown.results_to_lock(automatic, active_scan, 0) == 46, "an unknown time is a thirtieth of a second");

    // A flag that comes and goes: only two rests in a row end the scan. A failed scan is unfocused.
    AfRun flicker;
    require(flicker.triggered(automatic, {active_scan, focused, active_scan, focused, active_scan, focused, focused}) ==
                States({active_scan, active_scan, active_scan, active_scan, active_scan, active_scan, focused}),
            "one rest between scans is not the end");
    AfRun failed;
    require(failed.triggered(automatic, {active_scan, active_scan, unfocused, unfocused}) ==
                States({active_scan, active_scan, active_scan, unfocused}), "a scan that found nothing");
    AfRun restarted;
    require(restarted.triggered(automatic, {focused, inactive, inactive, inactive, inactive, inactive, inactive, focused}) ==
                States({active_scan, active_scan, active_scan, active_scan, active_scan, active_scan, active_scan, focused}),
            "a host with no state is no rest, and ends no wait");

    // The lock is held until a cancel or a change of mode; in the scanning modes a new trigger starts a new scan.
    AfRun held;
    held.triggered(automatic, {active_scan, focused, focused});
    require(held.next(automatic, focused, start) == active_scan, "a new trigger scans again");
    require(held.next(automatic, active_scan) == active_scan && held.next(automatic, focused) == active_scan &&
                held.next(automatic, focused) == focused,
            "with a wait of its own");
    require(held.next(automatic, focused, cancel) == inactive && held.next(automatic, focused) == inactive,
            "a cancel ends it, and no lock follows");
    held.triggered(automatic, {active_scan, focused, focused});
    require(held.next(av::af_macro, focused) == inactive, "a change of mode ends it");
    held.triggered(automatic, {active_scan, focused, focused});
    require(held.next(av::af_off, focused) == inactive && held.next(automatic, focused) == inactive, "and so does AF off and on");
    held.triggered(automatic, {active_scan, focused, focused});
    held.planner.reset();
    require(held.next(automatic, focused) == inactive, "a reset forgets it");

    // CONTINUOUS_PICTURE: a trigger that finds the host at rest locks the lens and has its answer at once, whatever the frames in flight
    // still say (focused at the trigger, one more scan frame before the lock: the order the failing tests met).
    AfRun still;
    require(still.next(picture, passive_focused) == passive_focused && still.next(picture, passive_scan) == passive_scan,
            "before a trigger, the host's state as passive focus");
    require(still.triggered(picture, {passive_focused, passive_focused, passive_scan, focused, focused}) ==
                States({focused, focused, focused, focused, focused}) && focus_sequence_is_legal(picture, still.states),
            "no lock is followed by a scan");
    require(still.next(picture, passive_scan, start) == focused && still.next(picture, active_scan) == focused,
            "a trigger while locked does nothing, and the lock is held");
    require(still.next(picture, focused, cancel) == passive_focused && still.next(picture, passive_unfocused) == passive_unfocused,
            "a cancel ends it, and the host's state is passive focus again");
    AfRun still_sharp;
    require(still_sharp.results_to_lock(picture, passive_focused, 33'333'333) == 1 && still_sharp.states.back() == focused &&
                std::string_view{still_sharp.planner.focus_end()} == "at the trigger" && still_sharp.planner.focus_results() == 0,
            "a sharp scene does not wait");
    AfRun still_blurred;
    require(still_blurred.results_to_lock(picture, passive_unfocused, 33'333'333) == 1 && still_blurred.states.back() == unfocused,
            "nor does a lens the host holds unfocused");
    AfRun under_way;
    require(under_way.triggered(picture, {passive_scan, focused, focused, passive_scan}) ==
                States({passive_scan, passive_scan, focused, focused}) && focus_sequence_is_legal(picture, under_way.states),
            "a scan under way at the trigger is waited for");
    AfRun again;
    again.triggered(picture, {active_scan});
    require(again.next(picture, active_scan, start) == passive_scan && again.next(picture, focused) == passive_scan &&
                again.next(picture, focused) == focused,
            "a trigger while it scans does not start it over");
    AfRun endless_picture;
    require(endless_picture.results_to_lock(picture, passive_scan, 100'000'000) == 16 &&
                endless_picture.states.back() == unfocused && focus_sequence_is_legal(picture, endless_picture.states),
            "a scan that does not end is ended by the bound");
    AfRun silent;
    require(silent.results_to_lock(picture, inactive, 0) == 46 && silent.states.back() == unfocused,
            "a host with no state is waited for, up to the bound");

    // CONTINUOUS_VIDEO locks at once, on the state of the triggering result, and holds it.
    for (const auto host : {passive_focused, focused}) {
        AfRun run;
        require(run.triggered(video, {host, passive_scan, passive_unfocused}) == States({focused, focused, focused}) &&
                    focus_sequence_is_legal(video, run.states),
                "video: found at the trigger, held");
        require(run.next(video, focused, cancel) == passive_focused, "and released by a cancel");
    }
    for (const auto host : {inactive, passive_scan, active_scan, passive_unfocused, unfocused}) {
        AfRun run;
        require(run.triggered(video, {host, passive_focused, focused}) == States({unfocused, unfocused, unfocused}) &&
                    focus_sequence_is_legal(video, run.states),
                "video: not found at the trigger, held as that");
    }

    // A lock stops the lens where it is: CONTINUOUS_PICTURE with the host scanning locks it when the scan has ended.
    LensRun moving;
    require(moving.next(picture, passive_scan) == passive_scan && !moving.lens_locked(), "no trigger, no lock");
    require(moving.next(picture, passive_scan, start) == passive_scan && !moving.lens_locked() && !moving.planner.focus_locked(),
            "a picture trigger in a scan leaves the lens to end it");
    require(moving.next(picture, passive_scan) == passive_scan && moving.next(picture, passive_focused) == passive_scan &&
                !moving.lens_locked(),
            "still on its way");
    require(moving.next(picture, passive_focused) == focused && moving.planner.focus_locked(), "the scan has ended");
    require(moving.next(picture, focused) == focused && moving.lens_locked(), "and the next request locks the lens");
    require(moving.next(picture, focused, cancel) == passive_focused && !moving.lens_locked(), "until a cancel");

    LensRun at_rest;
    at_rest.next(picture, passive_focused);
    require(at_rest.next(picture, passive_focused, start) == focused && at_rest.lens_locked(), "a lens at rest is locked with the trigger");
    at_rest.next(picture, passive_scan);
    at_rest.next(picture, passive_scan, start);
    require(at_rest.lens_locked(), "and a lock made is kept");

    LensRun arrived;
    arrived.next(picture, passive_scan);
    require(arrived.next(picture, passive_focused, start) == focused && !arrived.lens_locked(), "a scan that ends with the trigger's frame");
    require(arrived.next(picture, focused) == focused && arrived.lens_locked(), "is locked from the next request");

    LensRun restless;
    restless.next(picture, passive_scan);
    restless.next(picture, passive_scan, start);
    for (unsigned index = 0; index < 45; ++index) require(restless.next(picture, passive_scan) == passive_scan, "within the bound");
    require(restless.next(picture, passive_scan) == unfocused && restless.planner.focus_locked(), "the bound ends a scan without end");
    restless.next(picture, passive_scan);
    require(restless.lens_locked(), "and the lens is locked then");

    LensRun given_up;
    given_up.next(picture, passive_scan);
    given_up.next(picture, passive_scan, start);
    given_up.next(picture, passive_scan, cancel);
    for (unsigned index = 0; index < 4; ++index) given_up.next(picture, passive_focused);
    require(!given_up.lens_locked() && !given_up.planner.focus_locked(), "a cancel while it waits: no lock follows");

    LensRun other_mode;
    other_mode.next(picture, passive_scan);
    other_mode.next(picture, passive_scan, start);
    other_mode.next(video, passive_focused);
    for (unsigned index = 0; index < 4; ++index) other_mode.next(picture, passive_focused);
    require(!other_mode.lens_locked() && !other_mode.planner.focus_locked(), "a change of mode drops the lock that waited");

    LensRun to_automatic;
    to_automatic.next(picture, passive_scan);
    to_automatic.next(picture, passive_scan, start);
    to_automatic.next(automatic, focused, start);
    for (unsigned index = 0; index < 8; ++index) to_automatic.next(automatic, focused);
    require(!to_automatic.lens_locked(), "and the sequence of another mode does not make it");

    LensRun again_at_rest;
    again_at_rest.next(picture, passive_scan);
    again_at_rest.next(picture, passive_scan, start);
    again_at_rest.next(picture, passive_focused);
    again_at_rest.next(picture, passive_focused, start);
    require(again_at_rest.lens_locked(), "a second trigger that finds the lens at rest does not wait");

    LensRun film;
    film.next(video, passive_scan);
    film.next(video, passive_scan, start);
    require(film.lens_locked(), "a video trigger locks at once");

    LensRun reopened;
    reopened.next(picture, passive_scan);
    reopened.planner.reset();
    reopened.next(picture, passive_focused, start);
    require(reopened.lens_locked(), "a reset forgets the host's scan");

    // A cancel drops the lock that waits for a scan, even when its request fails before its result.
    LensRun dropped;
    dropped.next(picture, passive_scan);
    dropped.next(picture, passive_scan, start);
    dropped.failed(picture, cancel);
    for (unsigned index = 0; index < 5; ++index) dropped.next(picture, passive_focused);
    require(!dropped.lens_locked() && !dropped.planner.focus_locked(), "no lock follows a cancel whose request failed");

    // A lock that is held ends with its mode: a continuous mode that follows says the host's state, not the old lock.
    for (const auto mode : {picture, automatic}) {
        for (const auto next_mode : {video, picture}) {
            if (mode == next_mode) continue;
            AfRun changed;
            changed.triggered(mode, {mode == automatic ? active_scan : passive_focused, focused, focused, focused, focused, focused, focused});
            require(changed.states.back() == focused, "locked in the old mode");
            require(changed.next(next_mode, passive_focused) == passive_focused && changed.next(next_mode, passive_scan) == passive_scan,
                    "and not in the continuous mode that follows");
        }
    }

    // A long exposure is a long frame: its time counts, not the rate's interval, and its number of results is small.
    for (const std::uint64_t frame_ns : {0ULL, 33'333'333ULL}) {
        ControlPlanner slow(lens_limits());
        unsigned results = 0;
        for (std::uint32_t state = active_scan; state == active_scan && results < 100; ++results) {
            abi::Meta meta{};
            meta.af_state = active_scan;
            meta.frame_duration_ns = frame_ns;
            meta.exposure_ns = 500'000'000;
            Request request;
            request.af_mode = automatic;
            request.af_trigger = results == 0 ? start : av::af_trigger_idle;
            state = slow.af_state_of(request, meta);
        }
        require(results == 4, "three frames of 500 ms are the bound of the focus, the trigger's not counted");
    }

    // A camera that does not focus has no state and waits for nothing, and neither has a mode that does not focus.
    auto fixed_limits = lens_limits();
    fixed_limits.flags &= ~abi::feature::autofocus;
    AfRun fixed(fixed_limits);
    require(fixed.triggered(automatic, {inactive, inactive}) == States({inactive, inactive}) &&
                fixed.triggered(picture, {inactive, inactive}) == States({inactive, inactive}),
            "fixed focus: INACTIVE at once");
    AfRun off;
    require(off.next(av::af_off, focused, start) == inactive && off.next(5, focused, start) == inactive, "AF off and EDOF have none");
}

void check_exif()
{
    std::vector<std::uint8_t> jpeg(80'000, 0xAA);
    const std::uint32_t offset = 20;
    jpeg[offset - 4] = 0xFF;
    jpeg[offset - 3] = 0xE1;
    std::fill(jpeg.begin() + offset, jpeg.begin() + offset + abi::exif_gap_length, 0);
    const std::array<std::uint8_t, 8> exif = {'E', 'x', 'i', 'f', 0, 0, 'I', 'I'};
    require(place_exif(jpeg, offset, abi::exif_gap_length, exif), "the Exif data fits");
    require(std::memcmp(jpeg.data() + offset, exif.data(), exif.size()) == 0, "it is at the start of the gap");
    require(jpeg[offset + exif.size()] == 0 && jpeg[offset + abi::exif_gap_length - 1] == 0, "the rest is zero");
    require(jpeg[offset + abi::exif_gap_length] == 0xAA && jpeg[offset - 5] == 0xAA, "nothing outside the gap changes");

    // A shorter one over an older, longer one clears the remainder.
    std::fill(jpeg.begin() + offset, jpeg.begin() + offset + abi::exif_gap_length, 0x55);
    require(place_exif(jpeg, offset, abi::exif_gap_length, exif), "again");
    require(jpeg[offset + exif.size() + 100] == 0, "the old bytes are gone");

    std::vector<std::uint8_t> big(abi::exif_gap_length + 1, 1);
    auto copy = jpeg;
    require(!place_exif(copy, offset, abi::exif_gap_length, big) && copy == jpeg, "too much Exif data changes nothing");
    require(!place_exif(copy, offset, abi::exif_gap_length - 1, exif), "a gap of another length is not the device's");
    require(!place_exif(copy, 79'000, abi::exif_gap_length, exif), "a gap that overruns the buffer");
    require(!place_exif(copy, 2, abi::exif_gap_length, exif), "no room for the segment header");
    copy[offset - 3] = 0xE0;
    require(!place_exif(copy, offset, abi::exif_gap_length, exif), "the segment must be an APP1");
    require(place_exif(jpeg, offset, abi::exif_gap_length, {}), "an empty Exif clears the gap");

    std::vector<std::uint8_t> buffer(1000, 0);
    require(write_blob_header(buffer, 900), "the header fits");
    JpegBlobHeader header{};
    std::memcpy(&header, buffer.data() + buffer.size() - sizeof(header), sizeof(header));
    require(header.blob_id == 0x00FF && header.jpeg_size == 900, "the blob header");
    require(!write_blob_header(buffer, 993), "a picture that leaves no room for the header");
    require(write_blob_header(buffer, 992), "the largest picture");
    std::vector<std::uint8_t> tiny(4, 0);
    require(!write_blob_header(tiny, 0), "a buffer smaller than the header");
}

// The focal length in 35 mm film follows from the camera's stated focal length
// and physical sensor size: the pair that the field of view gives. The sizes in
// the tests are the ones the host states (darwin/device/camera/camera_description.cpp):
// the pixel array at a nominal pitch, and the focal length that gives the
// horizontal field of view the host reports for a sensor that wide. The value is
// then the field of view's own equivalent whatever the pitch; a camera that
// states no pair has no value, and the tag is left out (a 6.765 mm lens made
// 29272 from a size of zero).
abi::Desc host_description(std::uint32_t width_px, std::uint32_t height_px, double horizontal_fov_degrees,
                           double pitch_um = 1.2)
{
    abi::Desc desc{};
    desc.pixel_array_width = width_px;
    desc.pixel_array_height = height_px;
    const double width_um = width_px * pitch_um;
    const double height_um = height_px * pitch_um;
    desc.sensor_width_um = std::uint32_t(std::lround(width_um));
    desc.sensor_height_um = std::uint32_t(std::lround(height_um));
    desc.focal_length_um =
        std::uint32_t(std::lround((width_um / 2.0) / std::tan(horizontal_fov_degrees * std::numbers::pi / 360.0)));
    return desc;
}

// The 35 mm equivalent of a field of view, from the film's diagonal and the aspect ratio alone.
double equivalent_of_field_of_view(std::uint32_t width_px, std::uint32_t height_px, double horizontal_fov_degrees)
{
    const double half_width = std::tan(horizontal_fov_degrees * std::numbers::pi / 360.0);
    return 43.27 / (2.0 * half_width * std::hypot(1.0, double(height_px) / double(width_px)));
}

std::optional<std::uint16_t> tag_of(const abi::Desc& desc)
{
    const auto optics = stated_optics(desc);
    return focal_length_in_35mm_film(optics.focal_length_mm, optics.sensor_width_mm, optics.sensor_height_mm);
}

void check_focal_length_35mm()
{
    struct Camera {
        const char* name;
        std::uint32_t width, height;
        double fov;
    };
    // A wide back camera, a front one, an ultra wide and a telephoto, at the sizes of their pixel arrays.
    const Camera cameras[] = {{"main", 4032, 3024, 63.4}, {"front", 3088, 2316, 70.0}, {"ultra wide", 4032, 3024, 106.0},
                              {"telephoto", 4032, 3024, 25.0}, {"wide 16:9", 3840, 2160, 63.4}};
    for (const Camera& camera : cameras) {
        const double expected = equivalent_of_field_of_view(camera.width, camera.height, camera.fov);
        for (const double pitch : {0.8, 1.2, 2.3}) {
            const auto tag = tag_of(host_description(camera.width, camera.height, camera.fov, pitch));
            require(tag.has_value(), camera.name);
            require(std::abs(double(*tag) - expected) <= 1.0, "the tag is the field of view's own 35 mm equivalent");
        }
    }
    require(tag_of(host_description(4032, 3024, 63.4)) == std::optional<std::uint16_t>(28), "the main camera is a 28 mm one");
    require(tag_of(host_description(3088, 2316, 70.0)) == std::optional<std::uint16_t>(25), "the front camera is a 25 mm one");
    require(tag_of(host_description(4032, 3024, 106.0)) == std::optional<std::uint16_t>(13), "the ultra wide is a 13 mm one");

    // A description that states no pair states none: every member is zero, and there is no tag
    // (the lens's own focal length, 6.765 mm, on a size of zero used to make 29272).
    for (int missing = 0; missing < 3; ++missing) {
        abi::Desc desc = host_description(4032, 3024, 63.4);
        (missing == 0 ? desc.focal_length_um : missing == 1 ? desc.sensor_width_um : desc.sensor_height_um) = 0;
        const auto optics = stated_optics(desc);
        require(optics.focal_length_mm == 0.0f && optics.sensor_width_mm == 0.0f && optics.sensor_height_mm == 0.0f,
                "a pair with a member missing is no pair");
        require(!tag_of(desc), "no pair: no tag");
    }
    abi::Desc unstated = host_description(4032, 3024, 63.4);
    unstated.sensor_width_um = unstated.sensor_height_um = 0;
    unstated.focal_length_um = 6765;
    require(!tag_of(unstated), "a lens focal length with no sensor size: no tag (not 29272)");

    // The arithmetic itself: the 35 mm frame is the film, half the frame doubles the focal length.
    require(focal_length_in_35mm_film(50.0f, 36.0f, 24.0f) == std::optional<std::uint16_t>(50), "a 35 mm frame is the film itself");
    require(focal_length_in_35mm_film(25.0f, 18.0f, 12.0f) == std::optional<std::uint16_t>(50), "half the frame doubles the focal length");
    require(focal_length_in_35mm_film(1000.0f, 36.0f, 24.0f) == std::optional<std::uint16_t>(1000), "a long lens on film");

    // What the pair rules out.
    require(!focal_length_in_35mm_film(6.765f, 0.0f, 0.0f), "no sensor size: no tag");
    require(!focal_length_in_35mm_film(6.765f, 4.8f, 0.0f), "one side missing: no tag");
    require(!focal_length_in_35mm_film(6.765f, 0.0f, 3.6f), "the other side missing: no tag");
    require(!focal_length_in_35mm_film(6.765f, -4.8f, 3.6f), "a negative size: no tag");
    require(!focal_length_in_35mm_film(0.0f, 4.8f, 3.6f), "no focal length: no tag");
    require(!focal_length_in_35mm_film(-1.0f, 4.8f, 3.6f), "a negative focal length: no tag");
    const float nan = std::numeric_limits<float>::quiet_NaN();
    const float inf = std::numeric_limits<float>::infinity();
    require(!focal_length_in_35mm_film(nan, 4.8f, 3.6f) && !focal_length_in_35mm_film(6.765f, nan, 3.6f), "not a number: no tag");
    require(!focal_length_in_35mm_film(inf, 4.8f, 3.6f) && !focal_length_in_35mm_film(6.765f, 4.8f, inf), "infinite: no tag");
    // The tag is 16 bits: a result beyond it, or one that rounds to nothing, is no focal length either.
    require(!focal_length_in_35mm_film(100.0f, 0.001f, 0.001f), "a result beyond 65535: no tag");
    require(!focal_length_in_35mm_film(0.001f, 36.0f, 24.0f), "a result that rounds to zero: no tag");
}

// What a request of the AE state tests says and what the host reports for it.
struct AeStep {
    std::uint32_t host = av::ae_state_converged;
    std::uint8_t trigger = av::ae_trigger_idle;
    bool lock = false;
    std::uint8_t mode = av::ae_on;
    std::uint64_t frame_ns = 33'333'333;
    std::int32_t compensation = 0;
    // What the record reads: nothing for a host without readings. The sequence is 0 for a record with none.
    std::uint64_t exposure_ns = 0;
    std::uint32_t iso = 0;
    std::uint64_t sequence = 0;
    std::uint32_t flags = 0;
    int region = 0; // the metering region asked for (0: none)
    std::uint8_t flash = av::flash_off;
};

// Whether Android's CONTROL_AE_STATE table (CaptureResult) has the step from the state of one result to the next result's
// for the request of that result, the table's own steps and the ones a device may skip over: the host's own states (INACTIVE,
// SEARCHING, CONVERGED, FLASH_REQUIRED, LOCKED) follow each other as the host's exposure goes; the rows of the table that
// bind the HAL are these. PRECAPTURE follows any state but LOCKED (a trigger ignored when the AE is locked), and holds until
// the sequence is done, with CONVERGED, FLASH_REQUIRED, or LOCKED when the lock is on; a cancel and a change of the mode
// reset it to INACTIVE. A lock that is on and reached keeps LOCKED, unless the compensation was changed lately, which the
// device applies to a locked exposure (the model takes the results of the bound of the wait to be lately).
bool ae_step_is_legal(std::uint32_t before, std::uint32_t after, const AeStep& step, bool mode_changed, bool compensation_changed = false)
{
    constexpr auto inactive = av::ae_state_inactive, searching = av::ae_state_searching, locked = av::ae_state_locked,
                   precapture = av::ae_state_precapture;
    if (step.mode == av::ae_off) return after == inactive;
    if (before == locked && step.lock && !compensation_changed) return after == locked;
    if (after == precapture) {
        if (before == precapture) return !mode_changed || step.trigger == av::ae_trigger_start;
        return step.trigger == av::ae_trigger_start && !(before == locked && step.lock);
    }
    if (before == precapture) {
        if (after == searching) return false;
        if (after == inactive) return step.trigger == av::ae_trigger_cancel || mode_changed;
        if (after == locked) return step.lock;
        return !mode_changed && step.trigger != av::ae_trigger_cancel;
    }
    return true;
}

// The AE states of a series of results, each through result_of with the planner's state as V4l2FrameSource::FrameResult
// does it, and whether every step of them is one that the table has.
struct AeRun {
    ControlPlanner planner{lens_limits()};
    std::vector<std::uint32_t> reported;
    bool legal = true;
    std::optional<std::uint8_t> last_mode;
    std::optional<std::int32_t> last_compensation;
    unsigned since_change = 1000;

    // The camera has been open long enough for the records after an open to be gone (they have no readings here).
    explicit AeRun(bool just_opened = false)
    {
        if (just_opened) return;
        for (std::uint64_t passed = 0; passed < SteadyExposure::ns_after_a_write; passed += 33'333'334) next({});
        reported.clear();
    }

    std::uint32_t next(const AeStep& step)
    {
        abi::Meta meta{};
        meta.ae_state = step.host;
        meta.frame_duration_ns = step.frame_ns;
        meta.exposure_ns = step.exposure_ns;
        meta.iso = step.iso;
        meta.sequence = step.sequence;
        meta.flags = step.flags;
        Request request;
        request.ae_mode = step.mode;
        request.ae_lock = step.lock;
        request.ae_precapture_trigger = step.trigger;
        request.ae_compensation_steps = step.compensation;
        request.flash_mode = step.flash;
        if (step.region != 0) request.ae_region = {step.region, step.region, 2000, 2000, 500};
        const auto state = result_of(meta, request, true, false, false, planner.ae_state_of(request, meta)).ae_state;
        if (last_compensation && *last_compensation != step.compensation) since_change = 0;
        else ++since_change;
        if (!reported.empty() &&
            !ae_step_is_legal(reported.back(), state, step, last_mode && *last_mode != step.mode, since_change < ControlPlanner::compensation_results_limit))
            legal = false;
        last_mode = step.mode;
        last_compensation = step.compensation;
        reported.push_back(state);
        return state;
    }
    std::vector<std::uint32_t> run(const std::vector<AeStep>& steps)
    {
        for (const auto& step : steps) next(step);
        return reported;
    }
};

// The exposure of a fake host that says it searches: each result reads what `readings` says, in turn, then the last of them.
struct Reading {
    std::uint64_t exposure_ns;
    std::uint32_t iso;
};

// The results after the trigger's own (which reads the first reading) until the sequence ends, the trigger's counted: 1 is
// the trigger's result alone, 0 when it has not ended in `give_up` results.
unsigned precapture_results(const std::vector<Reading>& readings, bool lock = false, unsigned give_up = 100)
{
    AeRun run;
    std::uint64_t sequence = 0;
    for (unsigned index = 0; index < give_up; ++index) {
        const Reading reading = readings[std::min<std::size_t>(index, readings.size() - 1)];
        AeStep step{av::ae_state_searching, index == 0 ? av::ae_trigger_start : av::ae_trigger_idle, lock};
        step.exposure_ns = reading.exposure_ns;
        step.iso = reading.iso;
        step.sequence = ++sequence;
        const auto state = run.next(step);
        require(run.legal, "by the table");
        if (state != av::ae_state_precapture) {
            require(state == (lock ? av::ae_state_locked : av::ae_state_converged), "ended with CONVERGED, or LOCKED");
            require(run.next({av::ae_state_searching, av::ae_trigger_idle, lock}) != av::ae_state_precapture && run.legal,
                    "and no PRECAPTURE follows");
            return index + 1;
        }
    }
    return 0;
}

void check_the_precapture_ends_when_the_exposure_stops()
{
    constexpr auto searching = av::ae_state_searching, converged = av::ae_state_converged, locked = av::ae_state_locked,
                   precapture = av::ae_state_precapture;
    constexpr auto idle = av::ae_trigger_idle, start = av::ae_trigger_start;
    const Reading a{10'000'000, 100}, b{10'000'000, 140}, c{10'000'000, 200}, d{10'000'000, 400};
    const unsigned at_limit = 16; // 15 results after the trigger's make half a second of 33333333 ns frames

    require(precapture_results({a}) == 4, "a steady exposure: the trigger's result and three more, 100 ms of one reading");
    {
        AeRun run;
        const auto next = [&](std::uint32_t host, std::uint64_t sequence, std::uint8_t trigger = av::ae_trigger_idle) {
            AeStep step{host, trigger};
            step.exposure_ns = a.exposure_ns;
            step.iso = a.iso;
            step.sequence = sequence;
            run.next(step);
            return run.planner.precapture_end() == nullptr ? std::string_view{} : std::string_view{run.planner.precapture_end()};
        };
        require(next(searching, 1, start).empty() && next(searching, 2).empty(), "a sequence under way has not ended");
        require(next(searching, 3).empty() && next(searching, 4) == "steady" && run.planner.precapture_results() == 3,
                "what the HAL logs: how it ended");
        require(next(searching, 5).empty(), "with the result that ends it and no other");
        require(next(searching, 6, start).empty() && next(converged, 7) == "settled", "the host's own end");
        std::uint64_t sequence = 8;
        next(searching, sequence, start);
        std::string_view end;
        while (end.empty() && sequence < 100) {
            AeStep step{searching};
            step.sequence = ++sequence;
            run.next(step);
            if (run.planner.precapture_end() != nullptr) end = run.planner.precapture_end();
        }
        require(end == "limit", "no readings: the limit");
    }
    require(precapture_results({a, b, c, c, c, c}) == 6, "settles fast: 100 ms of one exposure ends it");
    require(precapture_results({a, b, c, d, a, b, c, d, d, d, d}) == 11, "settles slowly: it waits out every change");
    require(precapture_results({a, a, b, b, b}) == 6, "a jump during the hold: two alike, then the jump starts again");
    require(precapture_results({a, b, a, b, a, b, a, b, a, b, a, b, a, b, a, b, a, b, a, b}) == at_limit,
            "never settles: the limit ends it");
    // A ramp of two percent a record stays within three of the record before and not of the run's first.
    std::vector<Reading> creeping;
    for (unsigned index = 0; index < 40; ++index) creeping.push_back({10'000'000, std::uint32_t(100.0 * std::pow(1.02, index))});
    require(precapture_results(creeping) == at_limit, "a ramp that creeps along is not steady");
    std::vector<Reading> times;
    for (unsigned index = 0; index < 40; ++index) times.push_back({10'000'000 + index * 500'000ULL, 100});
    require(precapture_results(times) == at_limit, "nor is one of the time alone");
    require(precapture_results({{10'000'000, 100}, {10'100'000, 101}, {10'100'000, 99}}) == 4, "a reading that wanders a percent is the same");
    require(precapture_results({{0, 0}}) == at_limit, "a host without readings: the limit ends it");
    require(precapture_results({{0, 100}}) == at_limit && precapture_results({{10'000'000, 0}}) == at_limit,
            "and one that reads only a part");
    require(precapture_results({a, a, {0, 0}, a, a, a}) == 7, "a record without readings ends the run");

    // Under a lock the host's own LOCKED (or the limit) ends it, not the readings.
    require(precapture_results({a}, true) == at_limit, "a lock the host has not made is not stood for by the readings");
    AeRun host_locks;
    const auto reading = [](std::uint32_t host, bool lock, std::uint64_t sequence, std::uint8_t trigger = av::ae_trigger_idle) {
        AeStep step{host, trigger, lock};
        step.exposure_ns = 10'000'000;
        step.iso = 100;
        step.sequence = sequence;
        return step;
    };
    require(host_locks.run({reading(searching, true, 1, start), reading(searching, true, 2), reading(searching, true, 3),
                            reading(searching, true, 4), reading(locked, true, 5)}) ==
                States({precapture, precapture, precapture, precapture, locked}) && host_locks.legal,
            "an AE lock during the sequence waits for the host's LOCKED");

    // The records before the trigger are not the sequence's.
    AeRun before;
    before.run({reading(converged, false, 1), reading(converged, false, 2), reading(converged, false, 3)});
    require(before.next(reading(searching, false, 4, start)) == precapture && before.next(reading(searching, false, 5)) == precapture &&
                before.next(reading(searching, false, 6)) == precapture && before.next(reading(searching, false, 7)) == converged,
            "100 ms from the trigger on, whatever was read before it");

    // A record counts once, however many results it is of, and a still's record is of its own exposure.
    AeRun same;
    same.next(reading(searching, false, 1, start));
    for (int index = 0; index < 5; ++index) require(same.next(reading(searching, false, 1)) == precapture, "one record counts once");
    require(same.next(reading(searching, false, 2)) == precapture && same.next(reading(searching, false, 3)) == precapture &&
                same.next(reading(searching, false, 4)) == converged,
            "three more records end it, whose time is counted once each");
    AeRun still;
    still.next(reading(searching, false, 1, start));
    auto photo = reading(searching, false, 2);
    photo.exposure_ns = 40'000'000;
    photo.flags = abi::frame_flag::still;
    require(still.next(photo) == precapture, "a still's exposure is not the preview's");
    require(still.next(reading(searching, false, 3)) == precapture && still.next(reading(searching, false, 4)) == precapture &&
                still.next(reading(searching, false, 5)) == converged,
            "and does not end the run of the preview's records");
    // Nor does a still's LOCKED, perhaps of a lock of before, end a sequence that waits for the host's.
    AeRun held;
    held.next(reading(searching, true, 1, start));
    auto locked_shot = reading(locked, true, 2);
    locked_shot.flags = abi::frame_flag::still;
    require(held.next(locked_shot) == precapture, "a still's LOCKED is no answer");
    require(held.next(reading(locked, true, 3)) == locked && held.legal, "the preview's is");
    // A still's CONVERGED is no answer, and its record takes no place among the preview's: the preview record that
    // was passed over before it is still passed over when another result carries it.
    AeRun answered;
    for (std::uint64_t sequence = 1; sequence <= 3; ++sequence) answered.next(reading(converged, false, sequence));
    auto change = reading(converged, false, 4, start);
    change.compensation = 3;
    answered.next(change);
    for (std::uint64_t sequence = 5; sequence <= 9; ++sequence) {
        auto one = reading(converged, false, sequence);
        one.compensation = 3;
        require(answered.next(one) == precapture, "passed over for 200 ms");
    }
    auto shot = reading(converged, false, 10);
    shot.compensation = 3;
    shot.flags = abi::frame_flag::still;
    require(answered.next(shot) == precapture, "a still's state is no answer, after the 200 ms too");
    auto late = reading(converged, false, 9);
    late.compensation = 3;
    require(answered.next(late) == precapture, "and the record before it is still passed over");
    auto searched = reading(searching, false, 11);
    searched.compensation = 3;
    require(answered.next(searched) == precapture, "a preview record past the 200 ms, not converged");
    shot.sequence = 12;
    require(answered.next(shot) == precapture, "a still's CONVERGED does not answer for it");
    auto live = reading(converged, false, 13);
    live.compensation = 3;
    require(answered.next(live) == converged, "until a later preview record answers");

    // A write that moves the exposure: the records after it are of the old one, or of a device that has not begun to move.
    for (int write = 0; write < 3; ++write) {
        AeRun run;
        std::uint64_t sequence = 0;
        // Before the trigger: a lock on and held by the host for the release, an automatic exposure for the others.
        run.next(write == 2 ? reading(locked, true, ++sequence) : reading(converged, false, ++sequence));
        const auto changed = [&](std::uint8_t trigger) {
            auto one = reading(searching, false, ++sequence, trigger);
            if (write == 0) one.compensation = 3;
            if (write == 1) one.region = 100;
            return one;
        };
        unsigned results = 1;
        while (run.next(changed(results == 1 ? start : idle)) == precapture && results < 50) ++results;
        require(results == 6 + 4, "a change of the compensation, of the metering region or the release of a lock passes 200 ms over");
        require(run.legal, "by the table");
    }
}

// Android's AE state table has no way from PRECAPTURE to SEARCHING, INACTIVE or (the lock off) LOCKED, none from LOCKED to
// PRECAPTURE, and the host knows nothing of the trigger: the results keep saying PRECAPTURE until the host settles, and a
// trigger of an AE that is locked is ignored.
void check_the_ae_states_follow_the_table()
{
    constexpr auto inactive = av::ae_state_inactive, searching = av::ae_state_searching, converged = av::ae_state_converged,
                   locked = av::ae_state_locked, flash_required = av::ae_state_flash_required, precapture = av::ae_state_precapture;
    constexpr auto idle = av::ae_trigger_idle, start = av::ae_trigger_start, cancel = av::ae_trigger_cancel;
    {
        AeRun run;
        require(run.run({{converged}, {converged}, {converged, start}, {searching}, {searching}, {searching}, {converged}}) ==
                    States({converged, converged, precapture, precapture, precapture, precapture, converged}) && run.legal,
                "PRECAPTURE lasts as long as the host searches, then the host's state follows");
        AeRun plain;
        require(plain.run({{searching}, {searching}}) == States({searching, searching}), "no trigger leaves the host's SEARCHING its own");
    }
    for (const auto settled : {flash_required, converged}) {
        AeRun run;
        require(run.run({{searching, start}, {searching}, {settled}, {searching}}) == States({precapture, precapture, settled, searching}) && run.legal,
                "CONVERGED and FLASH_REQUIRED end PRECAPTURE, and the host's SEARCHING after them is its own");
    }
    {
        // The host's INACTIVE (a restarted stream, a record that says nothing) does not end a sequence.
        AeRun run;
        require(run.run({{converged, start}, {inactive}, {inactive}, {searching}, {converged}}) ==
                    States({precapture, precapture, precapture, precapture, converged}) && run.legal,
                "the host's INACTIVE ends nothing");
    }
    {
        // A trigger while a sequence runs goes on with it, and with a full wait of its own.
        AeRun run;
        run.run({{searching, start}, {searching}, {searching}, {searching, start}});
        require(run.reported == States({precapture, precapture, precapture, precapture}) && run.legal, "a trigger while PRECAPTURE stays PRECAPTURE");
        for (int index = 0; index < 8; ++index) run.next({searching});
        require(run.reported.back() == precapture, "and the wait starts over");
        run.next({searching, start});
        for (int index = 0; index < 10; ++index) run.next({searching});
        require(run.reported.back() == precapture, "with a full wait after each (11 results here, over the limit with the 12 before)");
    }
    {
        // A lock held: a trigger is ignored (LOCKED stays), whether the lock arrives with it or before.
        AeRun run;
        require(run.run({{searching}, {locked, idle, true}, {locked, start, true}, {searching, start, true}, {searching, idle, true}, {converged, idle, true}}) ==
                    States({searching, locked, locked, locked, locked, locked}) && run.legal,
                "START while the AE is locked stays LOCKED, whatever the host says of its lock");
        require(run.run({{searching, cancel, true}, {searching, idle, false}}) ==
                    States({searching, locked, locked, locked, locked, locked, locked, searching}) && run.legal,
                "a cancel while locked is ignored, and the unlock follows the host");
    }
    {
        // A compensation changed under a lock that holds moves the locked exposure: the results say what the host does (SEARCHING
        // while it moves) until the host has settled again, the third LOCKED in a row after a SEARCHING, and the lock that stays
        // is LOCKED from then on. A compensation that does not change leaves the lock alone.
        const auto under_lock = [](std::uint32_t host, std::int32_t compensation, std::uint64_t frame_ns = 33'333'333) {
            return AeStep{host, idle, true, av::ae_on, frame_ns, compensation};
        };
        AeRun run;
        require(run.run({{converged}, {locked, idle, true}, {searching, idle, true}, {locked, idle, true}}) ==
                    States({converged, locked, locked, locked}) && run.legal,
                "a lock that holds, with the same compensation, stays LOCKED");
        AeRun moved;
        require(moved.run({{converged}, {locked, idle, true}, under_lock(searching, 3), under_lock(searching, 3), under_lock(locked, 3), under_lock(locked, 3),
                           under_lock(locked, 3), under_lock(searching, 3), under_lock(locked, 3)}) ==
                    States({converged, locked, searching, searching, locked, locked, locked, locked, locked}) && moved.legal,
                "a compensation changed under the lock is SEARCHING until the host's exposure is settled, then LOCKED, which stays");
        AeRun again;
        again.run({{converged}, {locked, idle, true}, under_lock(searching, -3), under_lock(locked, -3), under_lock(locked, -3), under_lock(locked, -3)});
        require(again.next(under_lock(searching, -3)) == locked && again.next(under_lock(searching, -6)) == searching && again.legal,
                "and so is the next change");
        // The LOCKED of before the change is no confirmation of it: the results of frames that the host had not changed for, and a
        // still taken before it, say LOCKED, and the host's SEARCHING that follows is told.
        AeRun stale;
        require(stale.run({{converged}, {locked, idle, true}, under_lock(locked, 3), under_lock(locked, 3), under_lock(locked, 3), under_lock(searching, 3),
                           under_lock(searching, 3), under_lock(locked, 3), under_lock(searching, 3), under_lock(locked, 3), under_lock(locked, 3),
                           under_lock(locked, 3), under_lock(searching, 3)}) ==
                    States({converged, locked, locked, locked, locked, searching, searching, locked, searching, locked, locked, locked, locked}) &&
                    stale.legal,
                "a LOCKED of before the change, even three, or a lone one between SEARCHING results, does not hold the lock again");
        // Nor do stills' LOCKED, as many as confirm, after the host has searched.
        AeRun shots;
        auto shot = under_lock(locked, 3);
        shot.flags = abi::frame_flag::still;
        shots.run({{converged}, {locked, idle, true}, under_lock(searching, 3), shot, shot, shot});
        require(shots.next(under_lock(searching, 3)) == searching && shots.legal, "a still's LOCKED confirms no compensation");
        // They do not break a run of the preview's either.
        AeRun between;
        between.run({{converged}, {locked, idle, true}, under_lock(searching, 3), under_lock(locked, 3), under_lock(locked, 3), shot,
                     under_lock(locked, 3)});
        require(between.next(under_lock(searching, 3)) == locked && between.legal, "three of the preview's confirm it, a still among them");
        AeRun flicker;
        require(flicker.run({{converged}, {locked, idle, true}, under_lock(searching, 3), under_lock(locked, 3), under_lock(searching, 3), under_lock(locked, 3),
                             under_lock(searching, 3), under_lock(locked, 3), under_lock(searching, 3)}) ==
                    States({converged, locked, searching, locked, searching, locked, searching, locked, searching}) && flicker.legal,
                "LOCKED results that are not in a row confirm nothing");
        // A request that lets the lock go ends the wait: the lock asked for again is held as a lock is.
        AeRun released;
        require(released.run({{converged}, {locked, idle, true}, under_lock(searching, 3), {converged, idle, false, av::ae_on, 33'333'333, 3},
                              under_lock(locked, 3), under_lock(searching, 3)}) ==
                    States({converged, locked, searching, converged, locked, locked}) && released.legal,
                "a lock that was let go of is no wait for the compensation of before");
        const auto after_quiet_results = [&](unsigned results, std::uint64_t frame_ns) {
            AeRun quiet;
            quiet.run({{converged}, {locked, idle, true}});
            for (unsigned count = 0; count < results; ++count) (void)quiet.next(under_lock(locked, 3, frame_ns));
            const auto state = quiet.next(under_lock(searching, 3, frame_ns));
            return quiet.legal ? state : 0u;
        };
        // The bound of the results is their number at a high rate (10 ms frames) and the time of their frames at 30 a second (two
        // seconds: 61 results).
        require(after_quiet_results(ControlPlanner::compensation_results_limit - 2, 10'000'000) == searching,
                "a host that says LOCKED, and then SEARCHING, is believed within the bound of the results");
        require(after_quiet_results(ControlPlanner::compensation_results_limit, 10'000'000) == locked, "and after it the lock stays");
        require(after_quiet_results(59, 33'333'333) == searching, "and within the bound of the time");
        require(after_quiet_results(61, 33'333'333) == locked, "and after it the lock stays");
        // The result that crosses the bound says what the host does, not the LOCKED before it.
        require(after_quiet_results(60, 33'333'333) == searching, "the SEARCHING that ends the time is the host's own");
        require(after_quiet_results(ControlPlanner::compensation_results_limit - 1, 10'000'000) == searching,
                "and the one that ends the number of the results");
        AeRun crossing;
        require(crossing.run({{converged}, {locked, idle, true}, under_lock(locked, 3, 1'000'000'000), under_lock(searching, 3, 1'000'000'000),
                              under_lock(searching, 3, 1'000'000'000), under_lock(locked, 3, 1'000'000'000), under_lock(searching, 3, 1'000'000'000)}) ==
                    States({converged, locked, locked, searching, searching, locked, locked}) && crossing.legal,
                "a slow frame: the first SEARCHING reaches two seconds, and the host's states are told until it locks again");
        AeRun slow;
        require(slow.run({{converged}, {locked, idle, true}, under_lock(locked, 3, 1'000'000'000), under_lock(locked, 3, 1'000'000'000), under_lock(searching, 3)}) ==
                    States({converged, locked, locked, locked, locked}),
                "a few slow frames are the bound in time");
        AeRun host_stale;
        require(host_stale.run({{converged}, {locked, idle, true}, {locked, idle, true, av::ae_on, 33'333'333, 3}}) == States({converged, locked, locked}),
                "a host that says LOCKED for the change is believed");
        host_stale.planner.reset();
        require(host_stale.next({searching, idle, true, av::ae_on, 33'333'333, 6}) == searching, "a reset forgets the compensation of before");
        require(host_stale.next({locked, idle, true, av::ae_on, 33'333'333, 6}) == locked && host_stale.next({searching, idle, true, av::ae_on, 33'333'333, 6}) == locked,
                "and the wait for the host with it");
    }
    {
        // A lock that arrives during a sequence: the sequence is not left for SEARCHING; it ends with LOCKED.
        AeRun run;
        require(run.run({{searching, start}, {searching, idle, true}, {converged, idle, true}, {flash_required, idle, true}, {locked, idle, true},
                         {searching, idle, true}, {searching}}) ==
                    States({precapture, precapture, precapture, precapture, locked, locked, searching}) && run.legal,
                "an AE lock during PRECAPTURE waits for the host's LOCKED: a CONVERGED of a frame before the lock is no answer");
        AeRun host_locks;
        require(host_locks.run({{searching, start}, {searching, idle, true}, {locked, idle, true}, {locked, idle, true}}) ==
                    States({precapture, precapture, locked, locked}) && host_locks.legal,
                "a host that locks ends the sequence with LOCKED");
        // The lock the host still reports from before, with no lock asked for: the sequence waits for the host's unlock.
        AeRun stale;
        require(stale.run({{locked}, {locked, start}, {locked}, {converged}}) == States({locked, precapture, precapture, converged}) && stale.legal,
                "a stale host LOCKED with the lock off does not end a sequence");
    }
    {
        // A host that never settles and reads nothing: PRECAPTURE ends after the limit, with CONVERGED (LOCKED when the lock is
        // on), and SEARCHING may follow CONVERGED. The limit is half a second at any rate, and 90 results at a high one.
        for (const bool lock : {false, true}) {
            for (const std::uint64_t frame_ns : {100'000'000ULL, 33'333'333ULL, 66'666'667ULL, 11'111'111ULL, 4'000'000ULL}) {
                AeRun run;
                run.next({searching, start, lock, av::ae_on, frame_ns});
                std::uint64_t elapsed = 0;
                unsigned results = 1;
                while (run.reported.back() == precapture && results < 200) {
                    run.next({searching, idle, lock, av::ae_on, frame_ns});
                    elapsed += frame_ns;
                    ++results;
                }
                const bool by_results = results - 1 >= ControlPlanner::precapture_results_limit && elapsed < ControlPlanner::precapture_limit_ns;
                require(run.reported.back() == (lock ? locked : converged), "a host that never settles ends it with CONVERGED, or LOCKED");
                require(elapsed + SteadyExposure::rounding_ns >= ControlPlanner::precapture_limit_ns || by_results,
                        "not before the time limit, unless the results limit comes first");
                require(elapsed - frame_ns + SteadyExposure::rounding_ns < ControlPlanner::precapture_limit_ns,
                        "and at the first result that reaches it, in time and not in a number of frames");
                require(results - 1 <= ControlPlanner::precapture_results_limit, "and within the results CTS waits for");
                run.next({searching, idle, lock, av::ae_on, frame_ns});
                require(run.reported.back() == (lock ? locked : searching), "then the host's own state, but under a lock");
                require(run.legal, "all of it by the table");
            }
        }
        AeRun slow;
        slow.next({searching, start, false, av::ae_on, 100'000'000});
        for (int index = 0; index < 3; ++index) slow.next({searching, idle, false, av::ae_on, 100'000'000});
        require(slow.reported.back() == precapture, "at 10 a second the limit is 5 results, not 90");
        slow.next({searching, idle, false, av::ae_on, 100'000'000});
        require(slow.reported.back() == precapture, "4 later results");
        slow.next({searching, idle, false, av::ae_on, 100'000'000});
        require(slow.reported.back() == converged, "and the 5th ends it");
        AeRun unknown; // a frame whose time is not known counts as 30 a second
        unknown.next({searching, start, false, av::ae_on, 0});
        for (int index = 0; index < 14; ++index) unknown.next({searching, idle, false, av::ae_on, 0});
        require(unknown.reported.back() == precapture, "an unknown time is a thirtieth of a second (33333334 ns): 14 results are not 500 ms");
        unknown.next({searching, idle, false, av::ae_on, 0});
        require(unknown.reported.back() == converged, "15 are");
    }
    {
        // A cancel ends a sequence with INACTIVE, and what follows is the host's own.
        AeRun run;
        require(run.run({{searching, start}, {searching}, {searching, cancel}, {searching}, {converged}}) ==
                    States({precapture, precapture, inactive, searching, converged}) && run.legal,
                "a cancel ends it with INACTIVE and it stays ended");
        AeRun idle_cancel;
        require(idle_cancel.run({{converged}, {converged, cancel}}) == States({converged, converged}), "a cancel with no sequence is the host's own state");
    }
    {
        // A manual exposure has no state, and ends a sequence; a trigger with no automatic exposure starts none; enabling the
        // AE again starts from INACTIVE.
        AeRun run;
        require(run.run({{searching, start}, {searching, idle, false, av::ae_off}, {searching, idle, false, av::ae_on}, {converged}}) ==
                    States({precapture, inactive, searching, converged}) && run.legal,
                "a manual exposure ends it with INACTIVE and it does not resume");
        AeRun without;
        require(without.run({{searching, start, false, av::ae_off}, {searching, idle, false, av::ae_off}, {searching}}) ==
                    States({inactive, inactive, searching}) && without.legal,
                "a trigger with no automatic exposure starts none");
    }
    {
        // A change from one automatic AE mode to another resets the state, ending a sequence with INACTIVE.
        AeRun run;
        require(run.run({{searching, start}, {searching}, {searching, idle, false, av::ae_on_auto_flash}, {searching, idle, false, av::ae_on_auto_flash}, {converged}}) ==
                    States({precapture, precapture, inactive, searching, converged}) && run.legal,
                "a change of the AE mode ends a sequence with INACTIVE");
        AeRun steady;
        require(steady.run({{converged}, {converged, idle, false, av::ae_on_always_flash}, {searching, idle, false, av::ae_on}}) ==
                    States({converged, converged, searching}),
                "a change of the AE mode with no sequence is the host's own state");
        AeRun trigger;
        require(trigger.run({{searching, start}, {searching, start, false, av::ae_on_auto_flash}}) == States({precapture, precapture}) && trigger.legal,
                "a trigger that arrives with the change starts a sequence of the new mode");
    }
    {
        // A reset (the camera closed, the stream restarted) ends it and forgets the lock and the mode.
        AeRun run;
        run.run({{searching, start}, {searching, idle, true}, {locked, idle, true}});
        run.planner.reset();
        require(run.next({searching}) == searching, "a reset ends a sequence and forgets a lock");
    }
    {
        // Every step of every request any series of them can make is one the table has: a series of 20000 results of requests
        // that change one thing at a time (the host's state follows its own rules, which the tables allow in any order).
        std::uint32_t seed = 12345;
        const auto roll = [&seed](std::uint32_t range) {
            seed = seed * 1664525u + 1013904223u;
            return (seed >> 8) % range;
        };
        constexpr std::uint8_t modes[] = {av::ae_off, av::ae_on, av::ae_on_auto_flash, av::ae_on_always_flash};
        constexpr std::uint8_t triggers[] = {idle, idle, idle, start, cancel};
        constexpr std::uint32_t hosts[] = {inactive, searching, converged, locked};
        AeRun run;
        AeStep step;
        for (int index = 0; index < 20000; ++index) {
            if (roll(8) == 0) step.mode = modes[roll(4)];
            if (roll(6) == 0) step.lock = !step.lock;
            step.trigger = triggers[roll(5)];
            if (roll(3) == 0) step.host = hosts[roll(4)];
            step.frame_ns = roll(4) == 0 ? 0 : (10'000'000ULL + roll(90'000'000));
            run.next(step);
        }
        require(run.legal, "20000 results of requests that change, a step by a step: every step is in the table");
    }
}
// The values of one request are made once, however often the HAL asks: the Exif data of each JPEG and then the result.
void check_the_values_of_a_request_are_made_once()
{
    ControlPlanner planner(lens_limits());
    RequestValues values;
    unsigned made = 0;
    const auto ask = [&](const Request& request, const abi::Meta& meta) {
        const auto& one = values.of([&] {
            ++made;
            return result_of(meta, request, true, planner.af_engaged(), planner.focus_locked(), planner.ae_state_of(request, meta),
                             planner.af_state_of(request, meta));
        });
        return std::pair{one.ae_state, one.af_state};
    };
    const auto result = [&](const Request& request, const abi::Meta& meta) {
        values.begin();
        const auto first = ask(request, meta);
        const auto second = ask(request, meta); // the result, after the Exif data
        require(first == second, "the Exif data and the result say the same states");
        return first;
    };
    abi::Meta meta{};
    meta.ae_state = av::ae_state_searching;
    meta.frame_duration_ns = 33'333'333;
    meta.af_state = av::af_state_active_scan;
    Request request;
    request.af_mode = av::af_auto;
    // The camera has been open long enough for the records after an open to be gone.
    for (std::uint64_t sequence = 100; sequence < 106; ++sequence) {
        abi::Meta before = meta;
        before.sequence = sequence;
        (void)planner.ae_state_of(request, before);
    }
    request.af_trigger = av::af_trigger_start;
    request.ae_precapture_trigger = av::ae_trigger_start;
    meta.sequence = 1;
    require(result(request, meta) == std::pair{av::ae_state_precapture, av::af_state_active_scan}, "a trigger of both");
    request.af_trigger = av::af_trigger_idle;
    request.ae_precapture_trigger = av::ae_trigger_idle;
    meta.sequence = 2;
    meta.af_state = av::af_state_focused_locked;
    require(result(request, meta).second == av::af_state_active_scan, "one rest frame of a JPEG's request does not confirm the lock");
    meta.sequence = 3;
    require(result(request, meta).second == av::af_state_focused_locked, "two do");
    require(made == 3, "made once a request");
    // A precapture that ends on a JPEG's request says so in both, with no SEARCHING after the PRECAPTURE.
    meta.ae_state = av::ae_state_converged;
    meta.sequence = 4;
    request.ae_precapture_trigger = av::ae_trigger_start;
    require(result(request, meta).first == av::ae_state_precapture, "PRECAPTURE at the trigger");
    meta.sequence = 5;
    request.ae_precapture_trigger = av::ae_trigger_idle;
    require(result(request, meta).first == av::ae_state_converged, "and the end once");
}

// The ramps of the host's exposure that were recorded on a phone (2 to 3 stops in 1.90 and 2.65 s, at 30 and 60 frames a second),
// and what stays put: the rule waits out every ramp, ends a quiet scene and a little noise, and not a lot of noise.
void check_the_ramps_the_hosts_exposure_takes()
{
    struct Ramp {
        double stops, seconds;
    };
    for (const Ramp ramp : {Ramp{2.0, 1.90}, Ramp{3.0, 2.65}, Ramp{2.0, 2.65}}) {
        for (const unsigned fps : {30u, 60u}) {
            for (const bool split : {false, true}) {
                const std::uint64_t frame_ns = 1'000'000'000 / fps;
                const unsigned frames = unsigned(std::llround(ramp.seconds * fps));
                SteadyExposure steady;
                unsigned at = 0;
                for (unsigned index = 0; index <= frames + 2 * fps / 10 && !(index <= frames && steady.steady()); ++index, at = index) {
                    const double stops = ramp.stops * std::min(1.0, double(index) / double(frames));
                    abi::Meta meta{};
                    meta.sequence = index + 1;
                    meta.frame_duration_ns = frame_ns;
                    // One axis, or the two parts each at half the rate: each stays within the few percent longer than the two.
                    meta.exposure_ns = std::uint64_t(std::llround(10'000'000.0 * std::pow(2.0, split ? stops / 2 : 0.0)));
                    meta.iso = std::uint32_t(std::llround(100.0 * std::pow(2.0, split ? stops / 2 : stops)));
                    steady.note(meta);
                    if (steady.steady() && index > frames) break;
                }
                require(at > frames, "the ramp is waited out");
                require(steady.steady(), "and the exposure that follows it is steady");
            }
        }
    }
    // A creeping split ramp of 1.4 % a frame in each part is 2.8 % in the product: not one reading.
    SteadyExposure creeping;
    for (unsigned index = 0; index < 30; ++index) {
        abi::Meta meta{};
        meta.sequence = index + 1;
        meta.frame_duration_ns = 33'333'333;
        meta.exposure_ns = std::uint64_t(std::llround(10'000'000.0 * std::pow(1.014, index)));
        meta.iso = std::uint32_t(std::llround(1000.0 * std::pow(1.014, index)));
        creeping.note(meta);
        require(!creeping.steady(), "a ramp of both parts is not steady");
    }
    // The time, not the records: 100 ms are four records at 30 a second and seven at 60. At five a second one frame is longer
    // than that, and the run is still three records.
    for (const unsigned fps : {30u, 60u, 15u, 5u}) {
        SteadyExposure quiet;
        unsigned records = 0;
        while (!quiet.steady() && records < 50) {
            abi::Meta meta{};
            meta.sequence = ++records;
            meta.frame_duration_ns = 1'000'000'000 / fps;
            meta.exposure_ns = 10'000'000;
            meta.iso = 100;
            quiet.note(meta);
        }
        require(records == (fps == 60 ? 7 : fps == 30 ? 4 : 3), "a quiet scene is steady after 100 ms, and after three records");
    }
    // The time up and the sensitivity down by four percent leave their product where it was: not one reading.
    SteadyExposure traded;
    for (unsigned index = 0; index < 30; ++index) {
        abi::Meta meta{};
        meta.sequence = index + 1;
        meta.frame_duration_ns = 33'333'333;
        meta.exposure_ns = index % 2 ? 10'400'000 : 10'000'000;
        meta.iso = index % 2 ? 96 : 100;
        traded.note(meta);
        require(!traded.steady(), "each part is compared");
    }
    // One part five percent off and the other half that the other way: their product is within the few percent.
    for (const bool time_moves : {false, true}) {
        SteadyExposure part;
        for (unsigned index = 0; index < 30; ++index) {
            abi::Meta meta{};
            meta.sequence = index + 1;
            meta.frame_duration_ns = 33'333'333;
            meta.exposure_ns = index % 2 == 0 ? 10'000'000 : time_moves ? 10'500'000 : 9'750'000;
            meta.iso = index % 2 == 0 ? 1000 : time_moves ? 975 : 1050;
            part.note(meta);
            require(!part.steady(), time_moves ? "the time is compared" : "the sensitivity is compared");
        }
    }
    // Noise of less than a percent about the reading is the same exposure; a flicker of five percent is not.
    for (const bool flicker : {false, true}) {
        SteadyExposure jitter;
        std::uint32_t seed = 12345;
        const auto wander = [&](double value, unsigned index) {
            seed = seed * 1103515245 + 12345;
            const double share = flicker ? (index % 2 ? 0.05 : -0.05) : 0.007 * (double((seed >> 16) % 2001) / 1000.0 - 1.0);
            return value * (1.0 + share);
        };
        unsigned records = 0;
        while (!jitter.steady() && records < 100) {
            abi::Meta meta{};
            meta.sequence = ++records;
            meta.frame_duration_ns = 33'333'333;
            meta.exposure_ns = std::uint64_t(std::llround(wander(10'000'000.0, records)));
            meta.iso = std::uint32_t(std::llround(wander(1000.0, records)));
            jitter.note(meta);
        }
        require(flicker ? records == 100 : records == 4, "a little noise ends, a flicker does not");
    }
}

// What the frames do not have yet: the records of an open camera, and of a change from a manual to an automatic exposure.
void check_the_records_of_before_are_passed_over()
{
    constexpr auto precapture = av::ae_state_precapture, converged = av::ae_state_converged, searching = av::ae_state_searching;
    constexpr auto start = av::ae_trigger_start, idle = av::ae_trigger_idle;
    const auto step = [](std::uint64_t sequence, std::uint8_t trigger, std::uint64_t frame_ns = 33'333'333) {
        AeStep one{av::ae_state_searching, trigger};
        one.frame_ns = frame_ns;
        one.exposure_ns = 10'000'000;
        one.iso = 100;
        one.sequence = sequence;
        return one;
    };
    // The results from the trigger's own on until the sequence ends.
    const auto results = [&](AeRun& run, std::uint64_t& sequence, std::uint64_t frame_ns = 33'333'333) {
        unsigned count = 1;
        while (run.next(step(++sequence, count == 1 ? start : idle, frame_ns)) == precapture && count < 60) ++count;
        return count;
    };
    std::uint64_t sequence = 0;
    AeRun open(true);
    require(results(open, sequence) == 10, "after an open: 200 ms of records passed over, and 100 ms of the next ones");
    open.planner.reset();
    open.reported.clear();
    require(results(open, sequence) == 10, "and after a reset");

    AeRun manual;
    for (unsigned index = 0; index < 8; ++index) {
        auto one = step(++sequence, idle);
        one.mode = av::ae_off;
        manual.next(one);
    }
    manual.reported.clear();
    require(results(manual, sequence) == 10, "the manual exposure's records are no evidence of the automatic one");
    AeRun automatic;
    require(results(automatic, sequence) == 4, "a camera that was automatic waits for none of them");

    AeRun fast(true);
    require(results(fast, sequence, 16'666'667) == 19, "at 60 frames a second the 200 ms are twelve records");

    // The time, not a number of records: three at 15 a second, one at 5 and at 4, then the run of three.
    for (const unsigned fps : {30u, 15u, 5u, 4u}) {
        SteadyExposure slow;
        slow.pass_over();
        unsigned records = 0, passed = 0;
        while (!slow.steady() && records < 50) {
            abi::Meta meta{};
            meta.sequence = ++records;
            meta.frame_duration_ns = 1'000'000'000 / fps;
            meta.exposure_ns = 10'000'000;
            meta.iso = 100;
            passed += slow.note(meta) ? 1 : 0;
        }
        const unsigned over = fps == 30 ? 6 : fps == 15 ? 3 : 1;
        require(passed == over && records == over + (fps == 30 ? 4 : 3), "200 ms passed over, then a run of 100 ms and three records");
    }
    // A record that is counted once, and a still's, take none of the time.

    AeRun repeated(true);
    repeated.next(step(1, start));
    for (int index = 0; index < 3; ++index) repeated.next(step(1, idle)); // (the limit counts each of these results too)
    AeStep still = step(2, idle);
    still.flags = abi::frame_flag::still;
    repeated.next(still);
    repeated.next(step(3, idle));
    repeated.next(step(4, idle));
    repeated.next(step(5, idle));
    repeated.next(step(6, idle));
    repeated.next(step(7, idle));
    require(repeated.next(step(8, idle)) == precapture && repeated.next(step(9, idle)) == precapture,
            "the records 1 and 3 to 7 are the 200 ms, and 8 and 9 begin the run");
    require(repeated.next(step(10, idle)) == precapture && repeated.next(step(11, idle)) == converged, "which ends 100 ms later");

    // A second trigger counts its 100 ms from its own request.
    AeRun again;
    again.next(step(100, start));
    again.next(step(101, idle));
    again.next(step(102, idle));
    require(again.next(step(103, start)) == precapture && again.next(step(104, idle)) == precapture &&
                again.next(step(105, idle)) == precapture && again.next(step(106, idle)) == converged,
            "the run starts over with the trigger");
    require(searching != converged, "searching is the host's");

    // A long exposure is a long frame: it is the limit, in one result.
    for (const std::uint64_t frame_ns : {0ULL, 33'333'333ULL}) {
        AeRun slow;
        AeStep one{av::ae_state_searching, start};
        one.frame_ns = frame_ns;
        one.exposure_ns = 500'000'000;
        require(slow.next(one) == precapture, "at the trigger");
        one.trigger = idle;
        require(slow.next(one) == converged && std::string_view{slow.planner.precapture_end()} == "limit",
                "a frame of 500 ms ends the wait at once");
    }
}

// What the host says of a record of the old exposure says nothing: after a change the frames do not have yet, a precapture does
// not end on a CONVERGED or a FLASH_REQUIRED for 200 ms (from the change's own result on).
void check_a_change_is_not_answered_by_the_old_exposure()
{
    constexpr auto precapture = av::ae_state_precapture, converged = av::ae_state_converged,
                   flash_required = av::ae_state_flash_required;
    constexpr auto start = av::ae_trigger_start, idle = av::ae_trigger_idle;
    enum class Change { none, mode, compensation, region, release, torch_on, torch_off, open };
    // The results from the trigger's own on until the sequence ends, the change arriving with the trigger.
    const auto results = [&](Change change, std::uint32_t host, std::uint64_t frame_ns = 33'333'333) {
        AeRun run(change == Change::open);
        std::uint64_t sequence = 0;
        const auto step = [&](std::uint8_t trigger, bool after) {
            AeStep one{host, trigger};
            one.frame_ns = frame_ns;
            one.exposure_ns = 10'000'000;
            one.iso = 100;
            one.sequence = ++sequence;
            if (change == Change::mode && !after) one.mode = av::ae_off;
            if (change == Change::compensation && after) one.compensation = 3;
            if (change == Change::region && after) one.region = 100;
            if (change == Change::release && !after) {
                one.lock = true;
                one.host = av::ae_state_locked;
            }
            if (change == Change::torch_on) one.flash = after ? av::flash_torch : av::flash_off;
            if (change == Change::torch_off) one.flash = after ? av::flash_off : av::flash_torch;
            return one;
        };
        if (change != Change::open)
            for (int index = 0; index < 3; ++index) run.next(step(idle, false));
        unsigned count = 1;
        while (run.next(step(count == 1 ? start : idle, true)) == precapture && count < 60) ++count;
        require(run.legal, "by the table");
        require(std::string_view{run.planner.precapture_end()} == "settled", "the host's own end, when it may be one");
        return count;
    };
    require(results(Change::none, converged) == 2, "no change: the next result's CONVERGED ends it");
    require(results(Change::none, flash_required) == 2, "and FLASH_REQUIRED");
    for (const Change change : {Change::mode, Change::compensation, Change::region, Change::release, Change::torch_on,
                                Change::torch_off, Change::open})
        for (const std::uint32_t host : {converged, flash_required}) {
            require(results(change, host) == 7, "a change passes 200 ms over: the host's state of them is no answer");
            require(results(change, host, 100'000'000) == 3, "the same time at 10 a second");
        }

    // Under a lock the host's LOCKED is the answer and is not held back.
    AeRun locked_run;
    std::uint64_t sequence = 0;
    const auto locked = [&](std::uint8_t trigger, std::int32_t compensation) {
        AeStep one{av::ae_state_locked, trigger, true};
        one.sequence = ++sequence;
        one.compensation = compensation;
        return one;
    };
    locked_run.run({locked(idle, 0)});
    require(locked_run.next(locked(start, 3)) == av::ae_state_locked, "a locked host stays LOCKED through the change");

    // A lock asked with the trigger and the change, before the host has it.
    AeRun locking;
    AeStep lock{av::ae_state_searching, idle, true};
    lock.sequence = 1;
    locking.next(lock);
    lock.compensation = 3;
    lock.trigger = start;
    lock.sequence = 2;
    require(locking.next(lock) == precapture, "the lock is not held yet");
    lock.host = av::ae_state_locked;
    lock.trigger = idle;
    lock.sequence = 3;
    require(locking.next(lock) == av::ae_state_locked, "the host's LOCKED ends the wait at once");

    // A still's record among those passed over is one of them.
    AeRun still;
    AeStep shot{converged};
    shot.sequence = 1;
    still.next(shot);
    shot.compensation = 3;
    shot.trigger = start;
    shot.sequence = 2;
    still.next(shot);
    shot.trigger = idle;
    shot.sequence = 3;
    shot.flags = abi::frame_flag::still;
    require(still.next(shot) == precapture, "nor is a still's state an answer");

    // The record that serves two results is passed over in both: the change's own result may carry the record before it.
    AeRun same;
    AeStep one{converged};
    one.sequence = 1;
    same.next(one);
    one.compensation = 3;
    one.trigger = start;
    same.next(one);
    one.trigger = idle;
    require(same.next(one) == precapture && same.next(one) == precapture, "a record of before the change is no answer");

    // A torch the AE mode does not leave to the request is not lit, and switching it moves nothing.
    for (const std::uint8_t mode : {av::ae_on_auto_flash, av::ae_on_always_flash}) {
        AeRun run;
        AeStep torch{converged};
        torch.mode = mode;
        torch.sequence = 1;
        run.next(torch);
        torch.flash = av::flash_torch;
        torch.sequence = 2;
        torch.trigger = start;
        run.next(torch);
        torch.trigger = idle;
        torch.sequence = 3;
        require(run.next(torch) == converged, "an ignored torch passes nothing over");
    }
}

// The half second is of the wait: the first result at or past it ends it, at every rate, and never later than a frame past it.
void check_the_limit_ends_the_wait_at_the_first_result_at_or_past_it()
{
    constexpr auto precapture = av::ae_state_precapture;
    const auto after_trigger = [&](std::uint64_t frame_ns) {
        AeRun run;
        std::uint64_t sequence = 0;
        const auto step = [&](std::uint8_t trigger) {
            AeStep one{av::ae_state_searching, trigger};
            one.frame_ns = frame_ns;
            one.sequence = ++sequence;
            // A ramp that never rests, so that only the limit ends it.
            one.exposure_ns = 10'000'000;
            one.iso = std::uint32_t(100 + sequence * 50);
            return one;
        };
        require(run.next(step(av::ae_trigger_start)) == precapture, "at the trigger");
        unsigned results = 1;
        while (run.next(step(av::ae_trigger_idle)) == precapture && results < 100) ++results;
        require(std::string_view{run.planner.precapture_end()} == "limit" && run.legal, "by the limit");
        return results;
    };
    struct Rate {
        std::uint64_t frame_ns;
        unsigned results;
    };
    // 4, 5, 6, 10, 15, 30 and 60 frames a second, and frames of 251, 168, 167 and 67 ms.
    for (const Rate rate : {Rate{250'000'000, 2}, Rate{200'000'000, 3}, Rate{166'666'666, 3}, Rate{100'000'000, 5},
                            Rate{66'666'666, 8}, Rate{33'333'333, 15}, Rate{16'666'666, 30}, Rate{251'000'000, 2},
                            Rate{168'000'000, 3}, Rate{167'000'000, 3}, Rate{67'000'000, 8}}) {
        require(after_trigger(rate.frame_ns) == rate.results, "the first result at or past half a second");
        require(rate.results * rate.frame_ns + SteadyExposure::rounding_ns >= ControlPlanner::precapture_limit_ns &&
                    (rate.results - 1) * rate.frame_ns + SteadyExposure::rounding_ns < ControlPlanner::precapture_limit_ns,
                "and the table says so");
    }

    // A frame time near the end of the count ends the wait; the sums of it do not wrap.
    AeRun huge;
    AeStep one{av::ae_state_searching, av::ae_trigger_start};
    one.sequence = 1;
    huge.next(one);
    one.trigger = av::ae_trigger_idle;
    for (std::uint64_t sequence = 2; sequence < 8; ++sequence) {
        one.sequence = sequence;
        one.frame_ns = 33'333'333;
        require(huge.next(one) == precapture, "short frames");
    }
    one.sequence = 8;
    one.frame_ns = std::numeric_limits<std::uint64_t>::max() - 10;
    require(huge.next(one) == av::ae_state_converged && std::string_view{huge.planner.precapture_end()} == "limit",
            "a frame of nearly 2^64 ns is past the limit and not short of it");
}

} // namespace

// The video starts anew once a long exposure ends: at the first automatic request after it, not between two long ones, not
// for an exposure that the frames of the run bear, and not before a short manual one (which the hold waits for itself).
void check_the_changes_of_a_long_exposure()
{
    LongExposure run;
    require(!run.changes(0, 0), "no exposure before the first request");
    require(run.changes(666'674'334, 24), "a long exposure begins");
    require(!run.changes(666'674'334, 24), "the same again");
    require(run.changes(666'674'334, 1920), "another sensitivity under it");
    require(run.changes(333'348'667, 1920), "another long time");
    require(run.changes(0, 0), "the automatic request after it");
    require(!run.changes(0, 0) && !run.changes(0, 100), "an automatic one's sensitivity is not asked for");
    require(!run.changes(LongExposure::kLongNs, 24), "frames of an eighth of a second are borne");
    require(!run.changes(LongExposure::kLongNs, 1920) && !run.changes(23'000, 24), "and so are changes among short ones");
    require(run.changes(LongExposure::kLongNs + 1, 24), "a long one");
    require(run.changes(23'000, 24), "and a short manual one ends it too");
    require(!run.changes(0, 0), "once");
}

int main()
{
    check_automatic();
    check_manual();
    check_a_manual_exposure_is_applied_by_one_write();
    check_the_lock_is_written_before_the_bias();
    check_only_a_changed_manual_exposure_is_held();
    check_the_hold_ends_by_the_records_of_the_host();
    check_an_old_automatic_record_does_not_end_the_hold();
    check_what_a_record_says_of_an_exposure();
    check_a_camera_that_clamps_its_values_does_not_hold_every_request_to_the_bound();
    check_a_stale_automatic_record_does_not_end_the_hold();
    check_a_host_that_never_says_searching_does_not_hold_every_request_to_the_bound();
    check_a_time_near_the_middle_of_two_steps_is_either_neighbour();
    check_a_slider_drag_holds_no_position_to_the_bound();
    check_the_hold_waits_for_what_the_planner_wrote();
    check_no_hold_for_a_camera_the_host_made_black();
    check_the_clock_counts_a_manual_exposure_only_where_there_is_one();
    check_the_frame_rate_of_an_exposure();
    check_the_changes_of_a_long_exposure();
    check_a_frame_lasts_as_long_as_its_exposure();
    check_focus_and_locks();
    check_other_controls();
    check_the_ae_mode_decides_the_flash();
    check_a_trigger_of_a_continuous_mode_locks_as_android_says();
    check_focus_lock_follows_the_trigger();
    check_the_focus_waits_for_the_hosts_scan();
    check_the_ae_states_follow_the_table();
    check_the_precapture_ends_when_the_exposure_stops();
    check_the_values_of_a_request_are_made_once();
    check_the_ramps_the_hosts_exposure_takes();
    check_the_records_of_before_are_passed_over();
    check_a_change_is_not_answered_by_the_old_exposure();
    check_the_limit_ends_the_wait_at_the_first_result_at_or_past_it();
    check_regions();
    check_results();
    check_exif();
    check_focal_length_35mm();
    return 0;
}
