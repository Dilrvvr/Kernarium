// SPDX-License-Identifier: GPL-2.0-or-later
// The battery the host reports, and what org.freedesktop.UPower says about it.
// No D-Bus and no sockets here, so that any host can test it.
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <variant>
#include <vector>

namespace kernarium::battery {

// The vsock port the service listens on; the host connects to it.
inline constexpr std::uint32_t vsockPort = 5559;

enum class Charge : std::uint8_t { discharging = 1, charging = 2, full = 3 };

struct Reading {
    std::uint8_t percent{};
    Charge charge{Charge::discharging};
    [[nodiscard]] bool operator==(const Reading&) const = default;
};

// "KBAT", version 1, percent (0-100), charge, 0. The host sends one for every
// change and after each connection; it sends none while it has no reading.
inline constexpr std::size_t frameSize = 8;
inline constexpr std::array<std::uint8_t, 5> frameHeader{'K', 'B', 'A', 'T', 1};

[[nodiscard]] inline std::optional<Reading> decodeFrame(
    std::span<const std::uint8_t, frameSize> frame) {
    if (!std::equal(frameHeader.begin(), frameHeader.end(), frame.begin()) || frame[5] > 100 ||
        frame[6] < 1 || frame[6] > 3 || frame[7] != 0)
        return std::nullopt;
    return Reading{frame[5], static_cast<Charge>(frame[6])};
}

// Cuts the stream into frames.
class FrameReader {
public:
    // The newest reading in the bytes so far goes to `latest`, which stays as
    // it was while no frame is complete. False: the stream is not this
    // protocol's, and the connection is to be closed.
    [[nodiscard]] bool feed(std::span<const std::uint8_t> bytes, std::optional<Reading>& latest) {
        for (const std::uint8_t byte : bytes) {
            buffer_[filled_++] = byte;
            if (filled_ < frameSize)
                continue;
            filled_ = 0;
            const std::optional<Reading> reading = decodeFrame(buffer_);
            if (!reading)
                return false;
            latest = reading;
        }
        return true;
    }

private:
    std::array<std::uint8_t, frameSize> buffer_{};
    std::size_t filled_{};
};

// The objects under /org/freedesktop/UPower/devices. The display device is
// always there; the battery and the line power only while there is a reading.
enum class Device { display, battery, linePower };

[[nodiscard]] constexpr const char* devicePath(Device device) {
    switch (device) {
    case Device::display:
        return "/org/freedesktop/UPower/devices/DisplayDevice";
    case Device::battery:
        return "/org/freedesktop/UPower/devices/battery_host";
    case Device::linePower:
        return "/org/freedesktop/UPower/devices/line_power_ac";
    }
    return "";
}

// UpDeviceKind, UpDeviceState and UpDeviceLevel of UPower's interface.
inline constexpr std::uint32_t kindUnknown = 0;
inline constexpr std::uint32_t kindLinePower = 1;
inline constexpr std::uint32_t kindBattery = 2;
inline constexpr std::uint32_t stateUnknown = 0;
inline constexpr std::uint32_t stateCharging = 1;
inline constexpr std::uint32_t stateDischarging = 2;
inline constexpr std::uint32_t stateFullyCharged = 4;
inline constexpr std::uint32_t levelNone = 1;
inline constexpr std::uint32_t levelLow = 3;
inline constexpr std::uint32_t levelCritical = 4;

[[nodiscard]] constexpr std::uint32_t deviceState(const Reading& reading) {
    switch (reading.charge) {
    case Charge::charging:
        return stateCharging;
    case Charge::full:
        return stateFullyCharged;
    case Charge::discharging:
        break;
    }
    return stateDischarging;
}

// Low at 20 % and critical at 5 %, only while running on the battery. Never
// "action": the guest must not decide to shut down, the device does that.
[[nodiscard]] constexpr std::uint32_t warningLevel(const Reading& reading) {
    if (reading.charge != Charge::discharging)
        return levelNone;
    if (reading.percent <= 5)
        return levelCritical;
    return reading.percent <= 20 ? levelLow : levelNone;
}

// The freedesktop icon names upowerd gives its devices.
[[nodiscard]] constexpr const char* iconName(const std::optional<Reading>& reading) {
    if (!reading)
        return "battery-missing-symbolic";
    if (reading->charge == Charge::full)
        return "battery-full-charged-symbolic";
    const bool charging = reading->charge == Charge::charging;
    if (reading->percent < 10)
        return charging ? "battery-caution-charging-symbolic" : "battery-caution-symbolic";
    if (reading->percent < 30)
        return charging ? "battery-low-charging-symbolic" : "battery-low-symbolic";
    if (reading->percent < 60)
        return charging ? "battery-good-charging-symbolic" : "battery-good-symbolic";
    return charging ? "battery-full-charging-symbolic" : "battery-full-symbolic";
}

[[nodiscard]] constexpr bool onBattery(const std::optional<Reading>& reading) {
    return reading && reading->charge == Charge::discharging;
}

[[nodiscard]] constexpr bool externalPower(const std::optional<Reading>& reading) {
    return reading && reading->charge != Charge::discharging;
}

// What a property of a device holds; the D-Bus type follows the alternative.
using Value = std::variant<bool, std::int32_t, std::uint32_t, std::int64_t, std::uint64_t, double,
    std::string_view>;

// Every property of org.freedesktop.UPower.Device, with its signature.
#define KERNARIUM_UPOWER_DEVICE_PROPERTIES(X) \
    X("NativePath", "s") \
    X("Vendor", "s") \
    X("Model", "s") \
    X("Serial", "s") \
    X("UpdateTime", "t") \
    X("Type", "u") \
    X("PowerSupply", "b") \
    X("HasHistory", "b") \
    X("HasStatistics", "b") \
    X("Online", "b") \
    X("Energy", "d") \
    X("EnergyEmpty", "d") \
    X("EnergyFull", "d") \
    X("EnergyFullDesign", "d") \
    X("EnergyRate", "d") \
    X("Voltage", "d") \
    X("ChargeCycles", "i") \
    X("Luminosity", "d") \
    X("TimeToEmpty", "x") \
    X("TimeToFull", "x") \
    X("Percentage", "d") \
    X("Temperature", "d") \
    X("IsPresent", "b") \
    X("State", "u") \
    X("IsRechargeable", "b") \
    X("Capacity", "d") \
    X("Technology", "u") \
    X("WarningLevel", "u") \
    X("BatteryLevel", "u") \
    X("IconName", "s") \
    X("ChargeStartThreshold", "u") \
    X("ChargeEndThreshold", "u") \
    X("ChargeThresholdEnabled", "b") \
    X("ChargeThresholdSupported", "b") \
    X("ChargeThresholdSettingsSupported", "u")

// The D-Bus signature of a value.
[[nodiscard]] constexpr char signatureOf(const Value& value) {
    constexpr std::array<char, 7> signatures{'b', 'i', 'u', 'x', 't', 'd', 's'};
    return signatures[value.index()];
}

// A device's property. `updated` is the time of the newest reading.
[[nodiscard]] inline Value deviceProperty(Device device, std::string_view name,
    const std::optional<Reading>& reading, std::uint64_t updated) {
    const bool battery = device != Device::linePower;
    const bool present = reading.has_value();
    if (name == "Type") {
        if (device == Device::linePower)
            return kindLinePower;
        return present ? kindBattery : kindUnknown;
    }
    if (name == "PowerSupply")
        return true;
    if (name == "UpdateTime")
        return updated;
    if (name == "Online")
        return device == Device::linePower && externalPower(reading);
    if (name == "IsPresent")
        return battery && present;
    if (name == "IsRechargeable")
        return battery && present;
    if (name == "Percentage")
        return battery && present ? static_cast<double>(reading->percent) : 0.0;
    if (name == "State")
        return battery && present ? deviceState(*reading) : stateUnknown;
    if (name == "WarningLevel")
        return battery && present ? warningLevel(*reading) : levelNone;
    if (name == "BatteryLevel")
        return levelNone; // the percentage is the level
    if (name == "IconName")
        return std::string_view(
            device == Device::linePower ? "ac-adapter-symbolic" : iconName(reading));
    if (name == "ChargeCycles")
        return std::int32_t{-1};
    if (name == "TimeToEmpty" || name == "TimeToFull")
        return std::int64_t{0};
    if (name == "Technology" || name == "ChargeStartThreshold" || name == "ChargeEndThreshold" ||
        name == "ChargeThresholdSettingsSupported")
        return std::uint32_t{0};
    if (name == "HasHistory" || name == "HasStatistics" || name == "ChargeThresholdEnabled" ||
        name == "ChargeThresholdSupported")
        return false;
    if (name == "NativePath" || name == "Vendor" || name == "Model" || name == "Serial")
        return std::string_view("");
    return 0.0; // the energies, voltage, temperature, capacity and luminosity
}

// The names of the device's properties whose value differs between two
// readings, for PropertiesChanged.
[[nodiscard]] inline std::vector<const char*> changedDeviceProperties(Device device,
    const std::optional<Reading>& before, const std::optional<Reading>& after,
    std::uint64_t updatedBefore, std::uint64_t updatedAfter) {
    std::vector<const char*> changed;
#define KERNARIUM_UPOWER_CHANGED(name, signature) \
    if (deviceProperty(device, name, before, updatedBefore) != \
        deviceProperty(device, name, after, updatedAfter)) \
        changed.push_back(name);
    KERNARIUM_UPOWER_DEVICE_PROPERTIES(KERNARIUM_UPOWER_CHANGED)
#undef KERNARIUM_UPOWER_CHANGED
    return changed;
}

// Both of the battery's objects, or neither. A failed export ends the service:
// what was added is removed again and the event loop is asked to exit with the
// error. sd_event_exit is found by the type of `event`, so that this header
// needs no systemd and the host test can stand in for the loop.
template <typename Event, typename Object, typename Add, typename Remove>
[[nodiscard]] int addBothOrExit(
    Event* event, Object& first, Object& second, Add add, Remove remove) {
    int error = add(first);
    if (error >= 0) {
        error = add(second);
        if (error < 0)
            remove(first);
    }
    if (error < 0) {
        sd_event_exit(event, error);
        return error;
    }
    return 0;
}

} // namespace kernarium::battery
