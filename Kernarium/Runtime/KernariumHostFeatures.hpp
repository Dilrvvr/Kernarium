// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "KernariumRuntime.h"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace kernarium::hostfeatures {

/* What an Android guest is told about the host at boot: the bits of the boot
 * request's android_host_features (the KERNARIUM_RUNTIME_ANDROID_HOST_ enum of
 * KernariumRuntime.h) and the kernel argument each becomes. Android's init
 * imports an androidboot. argument as a ro.boot property. The launcher owns
 * the arguments: a release's command-line file cannot set one (each prefix is a
 * launcher prefix). android/lineage-24/README.md owns what the guest does with
 * them.
 *
 * This table is the one place a feature's argument is composed, and a feature
 * is added by adding a row here and a bit to the enum. */
struct Feature {
    std::string_view name;
    std::uint32_t bit;
    /* Through the '='. */
    std::string_view argumentPrefix;
    std::string_view argumentValue;
};

/* Android reads one hardware SKU, so the features that select a SKU share the
 * one argument: its value is their values in table order joined by '_'
 * ("haptics", "biometric", "haptics_biometric"), and the ODM axis of the image
 * has a manifest for each. Every other argument belongs to one feature. */
inline constexpr std::string_view skuPrefix =
    "androidboot.product.hardware.sku=";

inline constexpr Feature features[] = {
    /* Android's per-SKU manifest of the ODM axis declares the vibrator HAL
     * only for this SKU, so a device without haptics runs no HAL and finds no
     * vibrator. */
    {"haptics", KERNARIUM_RUNTIME_ANDROID_HOST_HAPTICS, skuPrefix, "haptics"},
    /* The guest's motion sub-HAL lists its device-orientation sensor only when
     * ro.boot.kernarium.orientation is true, because Android's window manager
     * follows such a sensor instead of judging the accelerometer and so must
     * not find one that nothing feeds. */
    {"orientation", KERNARIUM_RUNTIME_ANDROID_HOST_ORIENTATION,
     "androidboot.kernarium.orientation=", "1"},
    /* The guest's motion sub-HAL lists a magnetometer, and the compass feature
     * is declared, only when ro.boot.kernarium.compass is true: Android's
     * features must match its sensors, and a host that has no magnetometer
     * (a Mac, the Simulator) must not offer one that nothing feeds. */
    {"compass", KERNARIUM_RUNTIME_ANDROID_HOST_COMPASS,
     "androidboot.kernarium.compass=", "1"},
    /* The display is a 120 Hz one (the EDID's one mode), so the guest's frame
     * scheduler should treat it as such: ro.boot.kernarium.high_refresh is
     * true only on a host that advertises it, and a 60 Hz host has no such
     * property and runs as it always has. */
    {"high-refresh", KERNARIUM_RUNTIME_ANDROID_HOST_HIGH_REFRESH,
     "androidboot.kernarium.high_refresh=", "1"},
    /* The application copies text between the guest's clipboard and the
     * device's: the guest's image starts its clipboard monitor and relay only
     * when ro.boot.kernarium.clipboard is true, so a host that does not (the
     * bit unset) runs an Android that opens no clipboard connection. */
    {"clipboard", KERNARIUM_RUNTIME_ANDROID_HOST_CLIPBOARD,
     "androidboot.kernarium.clipboard=", "1"},
    /* The guest's fingerprint sensor (its HAL, its KeyMint service and the
     * fingerprint settings) exists only for a SKU with "biometric" in it, and
     * the sensor asks the application's own Face ID or Touch ID over vsock
     * port 706 for every enrolment and scan. */
    {"biometric", KERNARIUM_RUNTIME_ANDROID_HOST_BIOMETRIC, skuPrefix,
     "biometric"},
    /* The display is a wide-colour one at ten bits: the guest's composer turns
     * its colour policy on, asks for a 10-bit client target and shows each
     * frame in the Display P3 colour space only when
     * ro.boot.kernarium.wide_colour is true, and the display tells it the
     * gamut and offers it the formats. A run the host did not grant it has no
     * such property and runs as it always has. */
    {"wide-colour", KERNARIUM_RUNTIME_ANDROID_HOST_WIDE_COLOUR,
     "androidboot.kernarium.wide_colour=", "1"},
};

[[nodiscard]] constexpr bool singleBit(std::uint32_t value) noexcept
{
    return value != 0 && (value & (value - 1U)) == 0;
}

/* Whether every row of `table` has a bit of its own, exactly one bit wide, and
 * a name and a kernel argument prefix no other row has (but for the SKU's,
 * which rows share and the arguments compose): a bit shared by two features
 * would turn one into the other, and one argument written twice would leave the
 * guest the last. A value that joins into the SKU has no '_' of its own. */
[[nodiscard]] constexpr bool distinctRows(std::span<const Feature> table) noexcept
{
    for (std::size_t row = 0; row < table.size(); ++row) {
        const Feature& feature = table[row];
        if (!singleBit(feature.bit) || feature.name.empty() ||
            !feature.argumentPrefix.ends_with('=') ||
            feature.argumentValue.empty())
            return false;
        if (feature.argumentPrefix == skuPrefix &&
            feature.argumentValue.find('_') != std::string_view::npos)
            return false;
        for (std::size_t earlier = 0; earlier < row; ++earlier) {
            if (table[earlier].bit == feature.bit ||
                table[earlier].name == feature.name ||
                (table[earlier].argumentPrefix == feature.argumentPrefix &&
                 feature.argumentPrefix != skuPrefix))
                return false;
        }
    }
    return true;
}

static_assert(distinctRows(features),
    "two host features share a bit, a name or a kernel argument");

/* The bits `table` names. */
[[nodiscard]] constexpr std::uint32_t knownBits(
    std::span<const Feature> table = features) noexcept
{
    std::uint32_t known = 0;
    for (const Feature& feature : table)
        known |= feature.bit;
    return known;
}

/* The bits of `requested` the runtime has no row for. */
[[nodiscard]] constexpr std::uint32_t unknownBits(
    std::uint32_t requested, std::span<const Feature> table = features) noexcept
{
    return requested & ~knownBits(table);
}

/* The kernel arguments for the bits of `requested` that `table` names, in
 * table order; the SKU's is one argument, where the first of its features
 * stands, with the values of all of them. */
[[nodiscard]] inline std::vector<std::string> kernelArguments(
    std::uint32_t requested, std::span<const Feature> table = features)
{
    std::vector<std::string> arguments;
    std::size_t skuAt = arguments.max_size();
    for (const Feature& feature : table) {
        if ((requested & feature.bit) == 0)
            continue;
        if (feature.argumentPrefix == skuPrefix) {
            if (skuAt == arguments.max_size()) {
                skuAt = arguments.size();
                arguments.push_back(
                    std::string {skuPrefix} +
                    std::string {feature.argumentValue});
            } else {
                arguments[skuAt] += '_';
                arguments[skuAt] += feature.argumentValue;
            }
            continue;
        }
        arguments.push_back(
            std::string {feature.argumentPrefix} +
            std::string {feature.argumentValue});
    }
    return arguments;
}

/* The bits that mark a boot as having a feature of the run, which a recovery
 * boot never has: Android's recovery has no fingerprint sensor and draws no
 * wide colour. */
inline constexpr std::uint32_t notInRecovery =
    KERNARIUM_RUNTIME_ANDROID_HOST_BIOMETRIC |
    KERNARIUM_RUNTIME_ANDROID_HOST_WIDE_COLOUR;

/* The bits a boot carries, of the bits the run requested. A run asks for a
 * feature once and every boot of it is told what that boot actually has: a
 * recovery boot has neither the sensor nor wide colour, and the normal boot a
 * person reboots into from it has what the run was granted. */
[[nodiscard]] constexpr std::uint32_t forBoot(
    std::uint32_t requested, bool recovery) noexcept
{
    return recovery ? requested & ~notInRecovery : requested;
}

/* The bits a run keeps once the display answered the request for wide colour:
 * all of them when the display granted it (`NativeDisplay::grantedWideColour`)
 * or the run did not ask, and without the wide-colour bit when it did not, so
 * that no boot's command line carries a mark for a display the run did not
 * get. */
[[nodiscard]] constexpr std::uint32_t afterWideColourGrant(
    std::uint32_t requested, bool granted) noexcept
{
    return granted ? requested
                   : requested & ~KERNARIUM_RUNTIME_ANDROID_HOST_WIDE_COLOUR;
}

/* The command line of a boot, for a launcher that forwards the arguments as
 * its run was given them (the macOS launcher): the SKU carries only the
 * features `forBoot` leaves the boot, and an argument of a row `forBoot`
 * takes from the boot is dropped, so a recovery boot is never told the sensor
 * or wide colour whatever the run's arguments say. A SKU left with no value
 * is no argument, and a value that no row names stays. */
[[nodiscard]] inline std::vector<std::string> argumentsForBoot(
    std::vector<std::string> arguments, bool recovery, std::span<const Feature> table = features) {
    const std::uint32_t carried = forBoot(knownBits(table), recovery);
    std::vector<std::string> command;
    for (std::string& argument : arguments) {
        if (!argument.starts_with(skuPrefix)) {
            bool leftOut = false;
            for (const Feature& feature : table)
                leftOut = leftOut ||
                    (feature.argumentPrefix != skuPrefix &&
                     (carried & feature.bit) == 0 &&
                     argument.starts_with(feature.argumentPrefix));
            if (!leftOut)
                command.push_back(std::move(argument));
            continue;
        }
        std::string kept;
        std::string_view values = std::string_view{argument}.substr(skuPrefix.size());
        for (bool more = true; more;) {
            const std::size_t end = values.find('_');
            more = end != std::string_view::npos;
            const std::string_view value = values.substr(0, end);
            bool left = false;
            for (const Feature& feature : table)
                left = left ||
                    (feature.argumentPrefix == skuPrefix && feature.argumentValue == value &&
                        (carried & feature.bit) == 0);
            if (!left) {
                if (!kept.empty())
                    kept += '_';
                kept += value;
            }
            if (more)
                values.remove_prefix(end + 1);
        }
        if (!kept.empty())
            command.push_back(std::string{skuPrefix} + kept);
    }
    return command;
}

/* Every prefix the table's arguments start with, each once: the launcher
 * prefixes a release's command-line file may not carry. */
[[nodiscard]] inline std::vector<std::string_view> launcherPrefixes(
    std::span<const Feature> table = features)
{
    std::vector<std::string_view> prefixes;
    for (const Feature& feature : table) {
        bool seen = false;
        for (const std::string_view prefix : prefixes)
            seen = seen || prefix == feature.argumentPrefix;
        if (!seen)
            prefixes.push_back(feature.argumentPrefix);
    }
    return prefixes;
}

} // namespace kernarium::hostfeatures
