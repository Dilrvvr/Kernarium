// SPDX-License-Identifier: GPL-2.0-or-later

#include "KernariumHostFeatures.hpp"
#include "motion_protocol.hpp"
#include "android_boot.hpp"
#include "named_tests.hpp"
#include "require.hpp"
#include "scratch_directory.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <iterator>
#include <string>
#include <string_view>
#include <vector>

namespace {

using namespace kernarium::hostfeatures;
using uml::testing::require;
using uml::testing::requireThrows;

constexpr std::string_view bootDevices =
    "androidboot.boot_devices=uml-blkdev.0,uml-blkdev.1";

void writeText(const std::filesystem::path& path, const std::string& text)
{
    std::FILE* file = std::fopen(path.c_str(), "wb");
    require(file != nullptr);
    require(std::fwrite(text.data(), 1, text.size(), file) == text.size());
    require(std::fclose(file) == 0);
}

void everyBitIsOneBitOfItsOwn()
{
    require(distinctRows(features));
    std::uint32_t seen = 0;
    for (const Feature& feature : features) {
        require(singleBit(feature.bit), std::string {feature.name});
        require((seen & feature.bit) == 0, std::string {feature.name});
        seen |= feature.bit;
    }
    require(seen == knownBits());
    /* The enum of the public header is what the applications state. */
    require(KERNARIUM_RUNTIME_ANDROID_HOST_HAPTICS == 1U);
    require((knownBits() & KERNARIUM_RUNTIME_ANDROID_HOST_HAPTICS) != 0U);
    require(KERNARIUM_RUNTIME_ANDROID_HOST_ORIENTATION == 2U);
    require((knownBits() & KERNARIUM_RUNTIME_ANDROID_HOST_ORIENTATION) != 0U);
    require(KERNARIUM_RUNTIME_ANDROID_HOST_COMPASS == 4U);
    require((knownBits() & KERNARIUM_RUNTIME_ANDROID_HOST_COMPASS) != 0U);
    require(KERNARIUM_RUNTIME_ANDROID_HOST_HIGH_REFRESH == 8U);
    require((knownBits() & KERNARIUM_RUNTIME_ANDROID_HOST_HIGH_REFRESH) != 0U);
    require(KERNARIUM_RUNTIME_ANDROID_HOST_CLIPBOARD == 32U);
    require((knownBits() & KERNARIUM_RUNTIME_ANDROID_HOST_CLIPBOARD) != 0U);
    require(KERNARIUM_RUNTIME_ANDROID_HOST_BIOMETRIC == 64U);
    require((knownBits() & KERNARIUM_RUNTIME_ANDROID_HOST_BIOMETRIC) != 0U);
    require(KERNARIUM_RUNTIME_ANDROID_HOST_WIDE_COLOUR == 128U);
    require((knownBits() & KERNARIUM_RUNTIME_ANDROID_HOST_WIDE_COLOUR) != 0U);
    require(knownBits() == 239U);
}

void aCollisionBetweenTwoRowsIsDetected()
{
    const Feature first {"first", 1U << 0, "androidboot.first=", "on"};
    const Feature second {"second", 1U << 1, "androidboot.second=", "on"};
    require(distinctRows(std::array {first, second}));

    /* The same bit twice would turn one feature into the other. */
    Feature sameBit = second;
    sameBit.bit = first.bit;
    require(!distinctRows(std::array {first, sameBit}));
    /* So would the same name or the same argument. */
    Feature sameName = second;
    sameName.name = first.name;
    require(!distinctRows(std::array {first, sameName}));
    Feature samePrefix = second;
    samePrefix.argumentPrefix = first.argumentPrefix;
    require(!distinctRows(std::array {first, samePrefix}));

    /* A row is one bit, with an argument of the form name=value. */
    Feature noBit = second;
    noBit.bit = 0;
    require(!distinctRows(std::array {first, noBit}));
    Feature twoBits = second;
    twoBits.bit = 0b110;
    require(!distinctRows(std::array {first, twoBits}));
    Feature noEquals = second;
    noEquals.argumentPrefix = "androidboot.second";
    require(!distinctRows(std::array {first, noEquals}));
    Feature noValue = second;
    noValue.argumentValue = "";
    require(!distinctRows(std::array {first, noValue}));
    Feature noName = second;
    noName.name = "";
    require(!distinctRows(std::array {first, noName}));
}

void theHapticsBitBecomesTheSkuArgument()
{
    require(kernelArguments(KERNARIUM_RUNTIME_ANDROID_HOST_HAPTICS) ==
            std::vector<std::string> {
                "androidboot.product.hardware.sku=haptics"});
    /* A device without haptics passes nothing. */
    require(kernelArguments(0).empty());
}

void theOrientationBitBecomesTheArgumentTheSubHalReads()
{
    /* The guest's motion sub-HAL reads ro.boot.kernarium.orientation
     * (motion_protocol.hpp), which Android's init imports from this kernel
     * argument. */
    require(kernelArguments(KERNARIUM_RUNTIME_ANDROID_HOST_ORIENTATION) ==
            std::vector<std::string> {"androidboot.kernarium.orientation=1"});
    /* init makes "ro.boot.<name>" of "androidboot.<name>". */
    const std::string property {andarium::motion::orientation_property};
    require(property.starts_with("ro.boot."));
    require("androidboot." + property.substr(std::string_view {"ro.boot."}.size()) +
                "=" ==
            kernelArguments(KERNARIUM_RUNTIME_ANDROID_HOST_ORIENTATION).front().substr(
                0, std::string {"androidboot.kernarium.orientation="}.size()));
    require(kernelArguments(KERNARIUM_RUNTIME_ANDROID_HOST_ORIENTATION |
                            KERNARIUM_RUNTIME_ANDROID_HOST_HAPTICS) ==
            std::vector<std::string> {
                "androidboot.product.hardware.sku=haptics",
                "androidboot.kernarium.orientation=1"});
}

void theCompassBitBecomesTheArgumentTheSubHalWillRead()
{
    require(kernelArguments(KERNARIUM_RUNTIME_ANDROID_HOST_COMPASS) ==
            std::vector<std::string> {"androidboot.kernarium.compass=1"});
    /* init makes "ro.boot.kernarium.compass" of this argument, the property
     * the guest's sub-HAL and the compass feature are keyed by. */
    const std::string argument =
        kernelArguments(KERNARIUM_RUNTIME_ANDROID_HOST_COMPASS).front();
    require(argument.starts_with("androidboot."));
    const std::string name = argument.substr(
        std::string_view {"androidboot."}.size(),
        argument.find('=') - std::string_view {"androidboot."}.size());
    require("ro.boot." + name == "ro.boot.kernarium.compass");
    /* The three features are independent and come in table order. */
    require(kernelArguments(KERNARIUM_RUNTIME_ANDROID_HOST_COMPASS |
                            KERNARIUM_RUNTIME_ANDROID_HOST_ORIENTATION |
                            KERNARIUM_RUNTIME_ANDROID_HOST_HAPTICS) ==
            std::vector<std::string> {
                "androidboot.product.hardware.sku=haptics",
                "androidboot.kernarium.orientation=1",
                "androidboot.kernarium.compass=1"});
    require(kernelArguments(KERNARIUM_RUNTIME_ANDROID_HOST_COMPASS |
                            KERNARIUM_RUNTIME_ANDROID_HOST_ORIENTATION) ==
            std::vector<std::string> {"androidboot.kernarium.orientation=1",
                                      "androidboot.kernarium.compass=1"});
    /* Neither of the other bits makes the compass argument. */
    for (const std::uint32_t bit : {KERNARIUM_RUNTIME_ANDROID_HOST_HAPTICS,
                                    KERNARIUM_RUNTIME_ANDROID_HOST_ORIENTATION}) {
        for (const std::string& other : kernelArguments(bit))
            require(!other.starts_with("androidboot.kernarium.compass="));
    }
}

void theHighRefreshBitBecomesTheArgumentTheGuestsSchedulerWillRead()
{
    require(kernelArguments(KERNARIUM_RUNTIME_ANDROID_HOST_HIGH_REFRESH) ==
            std::vector<std::string> {"androidboot.kernarium.high_refresh=1"});
    /* init makes "ro.boot.kernarium.high_refresh" of this argument, the
     * property the guest's 120 Hz configuration is keyed by. */
    const std::string argument =
        kernelArguments(KERNARIUM_RUNTIME_ANDROID_HOST_HIGH_REFRESH).front();
    require(argument.starts_with("androidboot."));
    const std::string name = argument.substr(
        std::string_view {"androidboot."}.size(),
        argument.find('=') - std::string_view {"androidboot."}.size());
    require("ro.boot." + name == "ro.boot.kernarium.high_refresh");
    /* The other bits never make it, and without the bit no argument is
     * composed: a 60 Hz host's command line is what it was. */
    for (const std::uint32_t bit : {KERNARIUM_RUNTIME_ANDROID_HOST_HAPTICS,
                                    KERNARIUM_RUNTIME_ANDROID_HOST_ORIENTATION,
                                    KERNARIUM_RUNTIME_ANDROID_HOST_COMPASS}) {
        for (const std::string& other : kernelArguments(bit))
            require(!other.starts_with("androidboot.kernarium.high_refresh="));
    }
    require(kernelArguments(0).empty());
    require(kernelArguments(KERNARIUM_RUNTIME_ANDROID_HOST_HIGH_REFRESH |
                            KERNARIUM_RUNTIME_ANDROID_HOST_COMPASS) ==
            std::vector<std::string> {"androidboot.kernarium.compass=1",
                                      "androidboot.kernarium.high_refresh=1"});
}

void theClipboardBitBecomesTheArgumentTheImageStartsItsMonitorOn()
{
    require(kernelArguments(KERNARIUM_RUNTIME_ANDROID_HOST_CLIPBOARD) ==
            std::vector<std::string> {"androidboot.kernarium.clipboard=1"});
    /* init makes "ro.boot.kernarium.clipboard" of this argument, the property
     * the image's monitor and relay are started by. */
    const std::string argument =
        kernelArguments(KERNARIUM_RUNTIME_ANDROID_HOST_CLIPBOARD).front();
    require(argument.starts_with("androidboot."));
    const std::string name = argument.substr(
        std::string_view {"androidboot."}.size(),
        argument.find('=') - std::string_view {"androidboot."}.size());
    require("ro.boot." + name == "ro.boot.kernarium.clipboard");
    /* The other bits never make it, and without the bit no argument is
     * composed: a host that does not copy text leaves the guest's clipboard
     * where it is. */
    for (const std::uint32_t bit : {KERNARIUM_RUNTIME_ANDROID_HOST_HAPTICS,
                                    KERNARIUM_RUNTIME_ANDROID_HOST_ORIENTATION,
                                    KERNARIUM_RUNTIME_ANDROID_HOST_COMPASS,
                                    KERNARIUM_RUNTIME_ANDROID_HOST_HIGH_REFRESH}) {
        for (const std::string& other : kernelArguments(bit))
            require(!other.starts_with("androidboot.kernarium.clipboard="));
    }
    require(kernelArguments(0).empty());
    /* Whatever else the run states, the bit makes the same argument, in table
     * order. */
    require(kernelArguments(KERNARIUM_RUNTIME_ANDROID_HOST_CLIPBOARD |
                            KERNARIUM_RUNTIME_ANDROID_HOST_COMPASS) ==
            std::vector<std::string> {"androidboot.kernarium.compass=1",
                                      "androidboot.kernarium.clipboard=1"});
    /* A release's own command line cannot set it, and the launcher reserves it. */
    const auto prefixes = launcherPrefixes();
    require(std::find(prefixes.begin(), prefixes.end(),
                      std::string_view {"androidboot.kernarium.clipboard="}) !=
            prefixes.end());
}

void theWideColourBitBecomesTheArgumentTheComposerReads() {
    require(KERNARIUM_RUNTIME_API_VERSION >= 69U, "the API that added it");
    require(kernelArguments(KERNARIUM_RUNTIME_ANDROID_HOST_WIDE_COLOUR) ==
        std::vector<std::string>{"androidboot.kernarium.wide_colour=1"});
    /* init makes "ro.boot.kernarium.wide_colour" of this argument, the
     * property the vendor init turns the composer's colour policy on by. */
    const std::string argument =
        kernelArguments(KERNARIUM_RUNTIME_ANDROID_HOST_WIDE_COLOUR).front();
    require(argument.starts_with("androidboot."));
    const std::string name = argument.substr(std::string_view{"androidboot."}.size(),
        argument.find('=') - std::string_view{"androidboot."}.size());
    require("ro.boot." + name == "ro.boot.kernarium.wide_colour");
    /* It is the argument the lab's colour test launcher states too, which
     * every launcher reserves: one word for one property. */
    require(argument == std::string{uml::android::wideColourPrefix} + "1");
    /* The other bits never make it, and without the bit no argument is
     * composed: a host that was not granted wide colour leaves the guest's
     * display as it was. */
    for (const Feature& feature : features) {
        if (feature.bit == KERNARIUM_RUNTIME_ANDROID_HOST_WIDE_COLOUR)
            continue;
        for (const std::string& other : kernelArguments(feature.bit))
            require(!other.starts_with("androidboot.kernarium.wide_colour="));
    }
    require(kernelArguments(0).empty());
    require(kernelArguments(knownBits() & ~KERNARIUM_RUNTIME_ANDROID_HOST_WIDE_COLOUR).size() ==
        std::size(features) - 2);
    /* Whatever else the run states, the bit makes the same argument, in table
     * order, after the SKU's. */
    require(
        kernelArguments(KERNARIUM_RUNTIME_ANDROID_HOST_WIDE_COLOUR |
            KERNARIUM_RUNTIME_ANDROID_HOST_BIOMETRIC | KERNARIUM_RUNTIME_ANDROID_HOST_HAPTICS) ==
        std::vector<std::string>{"androidboot.product.hardware.sku=haptics_biometric",
            "androidboot.kernarium.wide_colour=1"});
    /* A release's own command line cannot set it, and the launcher reserves
     * it. */
    const auto prefixes = launcherPrefixes();
    require(std::find(prefixes.begin(), prefixes.end(),
                std::string_view{"androidboot.kernarium.wide_colour="}) != prefixes.end());
}

void theBiometricBitBecomesTheSkuTheImageHasASensorFor()
{
    require(kernelArguments(KERNARIUM_RUNTIME_ANDROID_HOST_BIOMETRIC) ==
            std::vector<std::string> {
                "androidboot.product.hardware.sku=biometric"});
    /* Haptics and a sensor are one SKU, which the image has a manifest for. */
    require(kernelArguments(KERNARIUM_RUNTIME_ANDROID_HOST_BIOMETRIC |
                            KERNARIUM_RUNTIME_ANDROID_HOST_HAPTICS) ==
            std::vector<std::string> {
                "androidboot.product.hardware.sku=haptics_biometric"});
    /* Whatever else the run states, there is one SKU argument, where the
     * first of its features stands, and the others keep their places. */
    require(kernelArguments(KERNARIUM_RUNTIME_ANDROID_HOST_BIOMETRIC |
                            KERNARIUM_RUNTIME_ANDROID_HOST_CLIPBOARD |
                            KERNARIUM_RUNTIME_ANDROID_HOST_COMPASS |
                            KERNARIUM_RUNTIME_ANDROID_HOST_HAPTICS) ==
            std::vector<std::string> {
                "androidboot.product.hardware.sku=haptics_biometric",
                "androidboot.kernarium.compass=1",
                "androidboot.kernarium.clipboard=1"});
    require(kernelArguments(KERNARIUM_RUNTIME_ANDROID_HOST_BIOMETRIC |
                            KERNARIUM_RUNTIME_ANDROID_HOST_ORIENTATION) ==
            std::vector<std::string> {
                "androidboot.kernarium.orientation=1",
                "androidboot.product.hardware.sku=biometric"});
    /* No other bit makes a sensor, and without the bit the SKU is what it
     * was: nothing, or haptics alone. */
    for (const std::uint32_t bit : {KERNARIUM_RUNTIME_ANDROID_HOST_ORIENTATION,
                                    KERNARIUM_RUNTIME_ANDROID_HOST_COMPASS,
                                    KERNARIUM_RUNTIME_ANDROID_HOST_HIGH_REFRESH,
                                    KERNARIUM_RUNTIME_ANDROID_HOST_CLIPBOARD}) {
        for (const std::string& other : kernelArguments(bit))
            require(other.find("biometric") == std::string::npos);
    }
    require(kernelArguments(knownBits() &
                            ~KERNARIUM_RUNTIME_ANDROID_HOST_BIOMETRIC)
                .front() == "androidboot.product.hardware.sku=haptics");
    /* The reserved prefix is the haptics feature's, once. */
    const auto prefixes = launcherPrefixes();
    require(std::count(prefixes.begin(), prefixes.end(), skuPrefix) == 1);
}

void aRecoveryBootCarriesNoSensorNorWideColourAndEveryOtherBootCarriesWhatTheRunAsked()
{
    constexpr std::uint32_t others = KERNARIUM_RUNTIME_ANDROID_HOST_HAPTICS |
        KERNARIUM_RUNTIME_ANDROID_HOST_CLIPBOARD;
    constexpr std::uint32_t asked =
        others | KERNARIUM_RUNTIME_ANDROID_HOST_BIOMETRIC;
    /* The run asked for the sensor once, whatever it starts in: Android's
     * recovery has none, and the normal boot after it has. */
    require(forBoot(asked, true) == others);
    require(forBoot(asked, false) == asked);
    require(forBoot(others, true) == others);
    require(forBoot(0U, true) == 0U && forBoot(0U, false) == 0U);
    /* Wide colour is granted to the run, and a recovery boot never has it: the
     * run that starts in recovery has it for the normal boot after, and
     * a recovery boot a normal run reboots into is not told it. */
    require(forBoot(KERNARIUM_RUNTIME_ANDROID_HOST_WIDE_COLOUR, true) == 0U);
    require(forBoot(KERNARIUM_RUNTIME_ANDROID_HOST_WIDE_COLOUR, false) ==
        KERNARIUM_RUNTIME_ANDROID_HOST_WIDE_COLOUR);
    require(forBoot(asked | KERNARIUM_RUNTIME_ANDROID_HOST_WIDE_COLOUR, true) == others);
    require(forBoot(knownBits(), true) == (knownBits() & ~notInRecovery));
    require(kernelArguments(forBoot(knownBits(), true)) ==
        kernelArguments(knownBits() & ~notInRecovery));
    require(kernelArguments(forBoot(KERNARIUM_RUNTIME_ANDROID_HOST_WIDE_COLOUR, true)).empty());
    require(kernelArguments(forBoot(asked, true)) ==
        std::vector<std::string> {
            "androidboot.product.hardware.sku=haptics",
            "androidboot.kernarium.clipboard=1"});
    /* Recovery does not end up on the sensor's SKU. */
    const auto recovery = kernelArguments(
        forBoot(KERNARIUM_RUNTIME_ANDROID_HOST_BIOMETRIC, true));
    require(recovery.empty());
}

/* The runtime asks the display once for the run, and the bits the run keeps
 * are the ones this function leaves: a run the display did not grant keeps
 * every other bit and loses the wide-colour one, and a run that did not ask
 * is the same granted or not. The recovery rule is `forBoot`'s alone, so the
 * grant never looks at the boot mode.
 * Mutants: a refusal that drops another bit; one that keeps the wide-colour
 * bit; a grant that adds the bit to a run that did not ask. */
void aRefusedWideColourLeavesTheRestOfTheRequest()
{
    constexpr std::uint32_t wide = KERNARIUM_RUNTIME_ANDROID_HOST_WIDE_COLOUR;
    constexpr std::uint32_t others = knownBits() & ~wide;
    require(afterWideColourGrant(others | wide, true) == (others | wide));
    require(afterWideColourGrant(others | wide, false) == others);
    require(afterWideColourGrant(others, true) == others);
    require(afterWideColourGrant(others, false) == others);
    require(afterWideColourGrant(wide, false) == 0U);
    require(afterWideColourGrant(0U, true) == 0U && afterWideColourGrant(0U, false) == 0U);
    /* What a refused run's boots carry: nothing for wide colour, in recovery
     * or out of it. */
    for (const bool recovery : {false, true}) {
        const auto refused = forBoot(afterWideColourGrant(others | wide, false), recovery);
        require((refused & wide) == 0U);
        const auto granted = forBoot(afterWideColourGrant(others | wide, true), recovery);
        require(((granted & wide) != 0U) == !recovery);
    }
}

void aRecoveryBootsCommandLineCarriesNoSensorNorWideColourWhateverTheRunPasses()
{
    /* A launcher forwards the run's SKU argument to every boot: the macOS
     * launcher's recovery boot is told what the iOS runtime's is. */
    const std::vector<std::string> run{"quiet",
        "androidboot.product.hardware.sku=haptics_biometric", "androidboot.kernarium.compass=1"};
    require(argumentsForBoot(run, false) == run);
    require(argumentsForBoot(run, true) ==
        std::vector<std::string>{"quiet", "androidboot.product.hardware.sku=haptics",
            "androidboot.kernarium.compass=1"});
    /* The order of the values is the run's own. */
    require(argumentsForBoot({"androidboot.product.hardware.sku=biometric_haptics"}, true) ==
        std::vector<std::string>{"androidboot.product.hardware.sku=haptics"});
    /* A SKU left with nothing is no argument at all, and recovery does not
     * end up on the sensor's SKU. */
    require(argumentsForBoot({"androidboot.product.hardware.sku=biometric"}, true).empty());
    require(argumentsForBoot({"androidboot.product.hardware.sku=biometric"}, false) ==
        std::vector<std::string>{"androidboot.product.hardware.sku=biometric"});
    /* A value no row names is the run's, and stays. */
    require(argumentsForBoot({"androidboot.product.hardware.sku=vendor_biometric"}, true) ==
        std::vector<std::string>{"androidboot.product.hardware.sku=vendor"});
    require(argumentsForBoot({"androidboot.product.hardware.sku=vendor"}, true) ==
        std::vector<std::string>{"androidboot.product.hardware.sku=vendor"});
    /* What the runtime composes from the bits is the same line, wide colour's
     * argument included: a recovery boot has none. */
    require(argumentsForBoot(kernelArguments(knownBits()), true) ==
        kernelArguments(forBoot(knownBits(), true)));
    const std::string wide = kernelArguments(KERNARIUM_RUNTIME_ANDROID_HOST_WIDE_COLOUR).front();
    require(argumentsForBoot({"quiet", wide, "androidboot.kernarium.compass=1"}, true) ==
        std::vector<std::string>{"quiet", "androidboot.kernarium.compass=1"});
    require(argumentsForBoot({"quiet", wide}, false) == std::vector<std::string>{"quiet", wide});
    require(argumentsForBoot({wide}, true).empty());
    require(argumentsForBoot({}, true).empty());
}

void rowsShareOnlyTheSkuArgumentAndItsValuesJoinCleanly()
{
    const Feature first {"first", 1U << 0, skuPrefix, "one"};
    const Feature second {"second", 1U << 1, skuPrefix, "two"};
    require(distinctRows(std::array {first, second}));
    require(kernelArguments(3U, std::array {first, second}) ==
            std::vector<std::string> {
                "androidboot.product.hardware.sku=one_two"});
    require(kernelArguments(2U, std::array {first, second}) ==
            std::vector<std::string> {"androidboot.product.hardware.sku=two"});
    /* No other argument is shared, and a value that would split the SKU is
     * refused. */
    Feature other = second;
    other.argumentPrefix = "androidboot.other=";
    Feature same = first;
    same.name = "third";
    same.bit = 1U << 2;
    same.argumentPrefix = "androidboot.other=";
    require(!distinctRows(std::array {other, same}));
    Feature joined = second;
    joined.argumentValue = "a_b";
    require(!distinctRows(std::array {first, joined}));
}

void everyKnownBitMakesOneArgumentInTableOrder()
{
    /* The SKU's two features make one argument. */
    const auto arguments = kernelArguments(knownBits());
    require(arguments.size() == std::size(features) - 1);
    std::size_t made = 0;
    for (const Feature& feature : features) {
        if (feature.argumentPrefix == skuPrefix) {
            require(arguments[0] ==
                    "androidboot.product.hardware.sku=haptics_biometric");
            continue;
        }
        ++made;
        require(arguments[made] ==
                std::string {feature.argumentPrefix} +
                    std::string {feature.argumentValue});
    }
    /* A bit alone makes its own argument and no other. */
    for (const Feature& feature : features) {
        const auto alone = kernelArguments(feature.bit);
        require(alone.size() == 1);
        require(alone.front().starts_with(feature.argumentPrefix));
    }
}

void bitsTheRuntimeHasNoRowForAreReportedAndMakeNothing()
{
    require(unknownBits(0) == 0);
    require(unknownBits(knownBits()) == 0);
    constexpr std::uint32_t beyond = 1U << 31;
    require(unknownBits(beyond | KERNARIUM_RUNTIME_ANDROID_HOST_HAPTICS) ==
            beyond);
    require(kernelArguments(beyond).empty());
    /* The unknown part does not change what the known part makes. */
    require(kernelArguments(beyond | KERNARIUM_RUNTIME_ANDROID_HOST_HAPTICS) ==
            kernelArguments(KERNARIUM_RUNTIME_ANDROID_HOST_HAPTICS));
    /* Bit 4 had a row once and has none now: it is reported and makes no
     * argument. */
    constexpr std::uint32_t retired = 1U << 4;
    require(unknownBits(retired) == retired);
    require(kernelArguments(retired).empty());
}

void aReleaseCommandLineCannotSetAFeatureArgument()
{
    const uml::testing::ScratchSubdirectory scratch {"host-features-XXXXXX"};
    const auto path = scratch.path() / "command-line.txt";
    const auto prefixes = launcherPrefixes();
    require(prefixes.size() == std::size(features) - 1);

    writeText(path, "quiet " + std::string {bootDevices} + "\n");
    require(uml::android::readKernelCommandLine(path, prefixes) ==
            std::vector<std::string> {"quiet", std::string {bootDevices}});
    for (const Feature& feature : features) {
        const std::array<std::string_view, 2> values {
            feature.argumentValue, "other"};
        for (const std::string_view value : values) {
            writeText(path, "quiet " + std::string {feature.argumentPrefix} +
                                std::string {value} + " " +
                                std::string {bootDevices} + "\n");
            requireThrows<std::exception>([&] {
                (void)uml::android::readKernelCommandLine(path, prefixes);
            });
        }
    }
}

void theSkuPrefixIsTheOneTheGuestImportsFromTheOdmAxis()
{
    /* Android reads ro.boot.product.hardware.sku for the ODM manifest of the
     * SKU, and Build.ODM_SKU shows the value to applications. */
    require(features[0].name == "haptics");
    require(features[0].argumentPrefix ==
            "androidboot.product.hardware.sku=");
    require(features[0].argumentValue == "haptics");
    require(skuPrefix == features[0].argumentPrefix);
}

} // namespace

int main()
{
    static constexpr uml::testing::NamedTest tests[] = {
        {"every-bit-is-one-bit-of-its-own", everyBitIsOneBitOfItsOwn},
        {"a-collision-between-two-rows-is-detected",
         aCollisionBetweenTwoRowsIsDetected},
        {"the-haptics-bit-becomes-the-sku-argument",
         theHapticsBitBecomesTheSkuArgument},
        {"the-orientation-bit-becomes-the-argument-the-sub-hal-reads",
         theOrientationBitBecomesTheArgumentTheSubHalReads},
        {"the-compass-bit-becomes-the-argument-the-sub-hal-will-read",
         theCompassBitBecomesTheArgumentTheSubHalWillRead},
        {"the-high-refresh-bit-becomes-the-argument-the-guests-scheduler-will-read",
         theHighRefreshBitBecomesTheArgumentTheGuestsSchedulerWillRead},
        {"the-clipboard-bit-becomes-the-argument-the-image-starts-its-monitor-on",
         theClipboardBitBecomesTheArgumentTheImageStartsItsMonitorOn},
        {"the-wide-colour-bit-becomes-the-argument-the-composer-reads",
         theWideColourBitBecomesTheArgumentTheComposerReads},
        {"the-biometric-bit-becomes-the-sku-the-image-has-a-sensor-for",
         theBiometricBitBecomesTheSkuTheImageHasASensorFor},
        {"a-recovery-boot-carries-no-sensor-nor-wide-colour-and-every-other-boot-carries-what-the-run-asked",
         aRecoveryBootCarriesNoSensorNorWideColourAndEveryOtherBootCarriesWhatTheRunAsked},
        {"a-refused-wide-colour-leaves-the-rest-of-the-request",
         aRefusedWideColourLeavesTheRestOfTheRequest},
        {"a-recovery-boots-command-line-carries-no-sensor-nor-wide-colour-whatever-the-run-passes",
         aRecoveryBootsCommandLineCarriesNoSensorNorWideColourWhateverTheRunPasses},
        {"rows-share-only-the-sku-argument-and-its-values-join-cleanly",
         rowsShareOnlyTheSkuArgumentAndItsValuesJoinCleanly},
        {"every-known-bit-makes-one-argument-in-table-order",
         everyKnownBitMakesOneArgumentInTableOrder},
        {"bits-the-runtime-has-no-row-for-are-reported-and-make-nothing",
         bitsTheRuntimeHasNoRowForAreReportedAndMakeNothing},
        {"a-release-command-line-cannot-set-a-feature-argument",
         aReleaseCommandLineCannotSetAFeatureArgument},
        {"the-sku-prefix-is-the-one-the-guest-imports-from-the-odm-axis",
         theSkuPrefixIsTheOneTheGuestImportsFromTheOdmAxis},
    };
    return uml::testing::runNamedTests(tests);
}
