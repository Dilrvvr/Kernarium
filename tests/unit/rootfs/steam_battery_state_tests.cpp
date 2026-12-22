// SPDX-License-Identifier: GPL-2.0-or-later
// The Deckarium image's battery service: the host's frames and the values its
// org.freedesktop.UPower objects answer. The frames' bytes are the ones the
// host's own tests expect (DeckariumCore's BatteryFeedTests).
#include "battery_state.hpp"
#include "require.hpp"

#include <array>
#include <cerrno>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

using namespace kernarium::battery;
using uml::testing::require;

namespace {
using Frame = std::array<std::uint8_t, frameSize>;

constexpr Frame charging80{0x4b, 0x42, 0x41, 0x54, 0x01, 0x50, 0x02, 0x00};
constexpr Frame discharging5{0x4b, 0x42, 0x41, 0x54, 0x01, 0x05, 0x01, 0x00};
constexpr Frame full100{0x4b, 0x42, 0x41, 0x54, 0x01, 0x64, 0x03, 0x00};
constexpr Frame discharging0{0x4b, 0x42, 0x41, 0x54, 0x01, 0x00, 0x01, 0x00};

void require_frames_decode() {
    require(decodeFrame(charging80) == Reading{80, Charge::charging}, "80 % charging");
    require(decodeFrame(discharging5) == Reading{5, Charge::discharging}, "5 % discharging");
    require(decodeFrame(full100) == Reading{100, Charge::full}, "full");
    require(decodeFrame(discharging0) == Reading{0, Charge::discharging}, "empty is a reading");
}

void require_wrong_frames_are_refused() {
    for (const std::size_t byte : {0u, 1u, 2u, 3u, 4u, 7u}) {
        Frame frame = charging80;
        frame[byte] ^= 0x20;
        require(!decodeFrame(frame), "a changed header or reserved byte is refused");
    }
    Frame frame = charging80;
    frame[5] = 101;
    require(!decodeFrame(frame), "more than 100 % is refused");
    for (const std::uint8_t charge : {0, 4, 255}) {
        frame = charging80;
        frame[6] = charge;
        require(!decodeFrame(frame), "an unknown charge is refused");
    }
}

void require_the_reader_cuts_the_stream() {
    std::optional<Reading> latest;
    FrameReader bytewise;
    for (std::size_t index = 0; index < frameSize; ++index) {
        require(bytewise.feed(std::span(charging80).subspan(index, 1), latest), "a part is kept");
        require(latest.has_value() == (index == frameSize - 1), "one frame, when whole");
    }
    require(latest == Reading{80, Charge::charging}, "the frame of the parts");

    std::vector<std::uint8_t> both(charging80.begin(), charging80.end());
    both.insert(both.end(), discharging5.begin(), discharging5.end());
    both.insert(both.end(), full100.begin(), full100.begin() + 3);
    FrameReader reader;
    latest.reset();
    require(reader.feed(both, latest), "two frames and a part");
    require(latest == Reading{5, Charge::discharging}, "the newest whole frame counts");
    require(reader.feed(std::span(full100).subspan(3), latest), "the rest of the third");
    require(latest == Reading{100, Charge::full}, "the third frame");

    FrameReader broken;
    latest.reset();
    std::vector<std::uint8_t> wrong(charging80.begin(), charging80.end());
    wrong.insert(wrong.end(), 8, 0);
    require(!broken.feed(wrong, latest), "a frame that is none ends the stream");
}

void require_the_upower_values() {
    const Reading discharging{50, Charge::discharging};
    require(deviceState(discharging) == stateDischarging, "discharging");
    require(deviceState({50, Charge::charging}) == stateCharging, "charging");
    require(deviceState({100, Charge::full}) == stateFullyCharged, "full");

    const auto warning = [](std::uint8_t percent, Charge charge = Charge::discharging) {
        return warningLevel({percent, charge});
    };
    require(warning(100) == levelNone && warning(21) == levelNone, "no warning above 20 %");
    require(warning(20) == levelLow && warning(6) == levelLow, "low from 20 %");
    require(warning(5) == levelCritical && warning(0) == levelCritical, "critical from 5 %");
    require(warning(3, Charge::charging) == levelNone, "no warning while charging");
    require(warning(3, Charge::full) == levelNone, "no warning while full");

    const auto icon = [](std::uint8_t percent, Charge charge = Charge::discharging) {
        return std::string_view(iconName(Reading{percent, charge}));
    };
    require(std::string_view(iconName(std::nullopt)) == "battery-missing-symbolic", "none");
    require(icon(9) == "battery-caution-symbolic" && icon(10) == "battery-low-symbolic", "10 %");
    require(icon(29) == "battery-low-symbolic" && icon(30) == "battery-good-symbolic", "30 %");
    require(icon(59) == "battery-good-symbolic" && icon(60) == "battery-full-symbolic", "60 %");
    require(icon(9, Charge::charging) == "battery-caution-charging-symbolic", "caution charging");
    require(icon(20, Charge::charging) == "battery-low-charging-symbolic", "low charging");
    require(icon(40, Charge::charging) == "battery-good-charging-symbolic", "good charging");
    require(icon(80, Charge::charging) == "battery-full-charging-symbolic", "full charging");
    require(icon(100, Charge::full) == "battery-full-charged-symbolic", "full");

    require(onBattery(discharging) && !externalPower(discharging), "on the battery");
    require(!onBattery(Reading{50, Charge::charging}), "charging is not on battery");
    require(externalPower(Reading{50, Charge::charging}), "charging has external power");
    require(externalPower(Reading{100, Charge::full}), "full has external power");
    require(!onBattery(std::nullopt) && !externalPower(std::nullopt), "no reading says neither");
}

template <typename Field>
Field field(Device device, std::string_view name, const std::optional<Reading>& reading) {
    return std::get<Field>(deviceProperty(device, name, reading, 7));
}

void require_the_properties_of_the_devices() {
    const std::optional<Reading> none;
    const std::optional<Reading> discharging = Reading{42, Charge::discharging};
    const std::optional<Reading> charging = Reading{42, Charge::charging};

    require(
        field<std::uint32_t>(Device::display, "Type", none) == kindUnknown, "no display battery");
    require(!field<bool>(Device::display, "IsPresent", none), "not present");
    require(field<double>(Device::display, "Percentage", none) == 0.0, "no percentage");
    require(field<std::uint32_t>(Device::display, "State", none) == stateUnknown, "no state");
    require(field<std::uint32_t>(Device::display, "WarningLevel", none) == levelNone, "no warning");
    require(
        field<std::string_view>(Device::display, "IconName", none) == "battery-missing-symbolic",
        "the missing icon");

    for (const Device device : {Device::display, Device::battery}) {
        require(field<std::uint32_t>(device, "Type", discharging) == kindBattery, "a battery");
        require(field<bool>(device, "IsPresent", discharging), "present");
        require(field<bool>(device, "PowerSupply", discharging), "supplies the device");
        require(field<bool>(device, "IsRechargeable", discharging), "rechargeable");
        require(field<double>(device, "Percentage", discharging) == 42.0, "42 %");
        require(field<std::uint32_t>(device, "State", discharging) == stateDischarging, "state");
        require(field<std::uint32_t>(device, "State", charging) == stateCharging, "charging");
        require(field<std::uint64_t>(device, "UpdateTime", discharging) == 7, "when");
        require(!field<bool>(device, "Online", charging), "a battery is not a line");
        require(!field<bool>(device, "ChargeThresholdSupported", charging), "no threshold");
        require(field<std::uint32_t>(device, "BatteryLevel", charging) == levelNone, "percent");
        // The host reports no estimate, so none is made up.
        require(field<std::int64_t>(device, "TimeToEmpty", discharging) == 0, "no time to empty");
        require(field<std::int64_t>(device, "TimeToFull", charging) == 0, "no time to full");
    }

    require(field<std::uint32_t>(Device::linePower, "Type", charging) == kindLinePower, "a line");
    require(field<bool>(Device::linePower, "Online", charging), "plugged in");
    require(!field<bool>(Device::linePower, "Online", discharging), "unplugged");
    require(!field<bool>(Device::linePower, "IsPresent", charging), "not a battery");
    require(field<double>(Device::linePower, "Percentage", charging) == 0.0, "no level");
    require(field<std::uint32_t>(Device::linePower, "State", charging) == stateUnknown, "no state");
    require(
        field<std::string_view>(Device::linePower, "IconName", charging) == "ac-adapter-symbolic",
        "the adapter icon");

    // Every property of the interface answers the signature it is declared with.
    const std::array<std::optional<Reading>, 2> readings{none, discharging};
    for (const Device device : {Device::display, Device::battery, Device::linePower}) {
        for (const auto& reading : readings) {
#define REQUIRE_SIGNATURE(name, signature) \
    require(signatureOf(deviceProperty(device, name, reading, 1)) == signature[0], name);
            KERNARIUM_UPOWER_DEVICE_PROPERTIES(REQUIRE_SIGNATURE)
#undef REQUIRE_SIGNATURE
        }
    }
}

// The warning levels as UPower numbers them (1 none, 3 low, 4 critical), so
// that a changed constant does not change what is asked for with it.
void require_the_numbers_upower_clients_read() {
    for (const Device device : {Device::display, Device::battery}) {
        const auto warning = [device](std::uint8_t percent) {
            return field<std::uint32_t>(
                device, "WarningLevel", Reading{percent, Charge::discharging});
        };
        require(warning(5) == 4, "critical at 5 %");
        require(warning(0) == 4, "critical at 0 %");
        require(warning(6) == 3, "low at 6 %");
        require(warning(21) == 1, "none at 21 %");
    }
}

// The daemon's event loop, as far as a failed export needs it.
struct Loop {
    std::vector<int> exits;
};

int sd_event_exit(Loop* loop, int code) {
    loop->exits.push_back(code);
    return 0;
}

void require_an_export_is_whole_or_ends_the_service() {
    const auto exported = [](int failing) {
        Loop loop;
        std::vector<int> objects;
        int first = 1;
        int second = 2;
        const int error = addBothOrExit(
            &loop, first, second,
            [&](int& object) {
                if (object == failing)
                    return -ENOMEM;
                objects.push_back(object);
                return 0;
            },
            [&](int& object) { std::erase(objects, object); });
        return std::tuple{error, objects, loop.exits};
    };
    const std::vector<int> none;
    const std::vector asked{-ENOMEM};
    require(exported(0) == std::tuple{0, std::vector{1, 2}, none}, "both, and the service goes on");
    require(exported(1) == std::tuple{-ENOMEM, none, asked}, "the first fails: none, and an exit");
    require(exported(2) == std::tuple{-ENOMEM, none, asked}, "the second fails: none, and an exit");
}

bool names(const std::vector<const char*>& changed, std::string_view name) {
    for (const char* entry : changed)
        if (entry == name)
            return true;
    return false;
}

void require_only_what_changed_is_announced() {
    const std::optional<Reading> before = Reading{80, Charge::discharging};
    require(
        changedDeviceProperties(Device::battery, before, before, 5, 5).empty(), "nothing changed");

    const auto level =
        changedDeviceProperties(Device::battery, before, Reading{75, Charge::discharging}, 5, 6);
    require(names(level, "Percentage") && names(level, "UpdateTime"), "the level");
    require(!names(level, "State") && !names(level, "IconName"), "same state and icon");

    const auto plugged =
        changedDeviceProperties(Device::battery, before, Reading{80, Charge::charging}, 5, 6);
    require(names(plugged, "State") && names(plugged, "IconName"), "plugged in");
    require(!names(plugged, "Percentage"), "same level");

    const auto line =
        changedDeviceProperties(Device::linePower, before, Reading{80, Charge::charging}, 5, 6);
    require(names(line, "Online"), "the line");

    const auto low = changedDeviceProperties(
        Device::battery, Reading{25, Charge::discharging}, Reading{20, Charge::discharging}, 5, 6);
    require(names(low, "WarningLevel"), "the warning");

    const auto first = changedDeviceProperties(Device::display, std::nullopt, before, 0, 6);
    require(names(first, "Type") && names(first, "IsPresent") && names(first, "Percentage") &&
            names(first, "State") && names(first, "IconName"),
        "a battery appears");
}
} // namespace

int main() {
    require_frames_decode();
    require_wrong_frames_are_refused();
    require_the_reader_cuts_the_stream();
    require_the_upower_values();
    require_the_properties_of_the_devices();
    require_only_what_changed_is_announced();
    require_the_numbers_upower_clients_read();
    require_an_export_is_whole_or_ends_the_service();
    return 0;
}
