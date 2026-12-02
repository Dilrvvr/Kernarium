// SPDX-License-Identifier: GPL-2.0-or-later

// The installation identity an Android guest is given: how a boot request
// states values it must have, and how the runtime resolves the rest from the
// file beside the data disk. Every value here is synthetic.

#include "KernariumIdentity.hpp"
#include "named_tests.hpp"
#include "require.hpp"
#include "scratch_directory.hpp"

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <string>
#include <string_view>

namespace {

using namespace kernarium::identity;
namespace android = uml::android;
namespace fs = std::filesystem;
using uml::testing::require;

kernarium_runtime_boot fullBoot()
{
    kernarium_runtime_boot boot {};
    boot.struct_size = sizeof(boot);
    return boot;
}

void aRequestThatStatesNothingStatesNoValue()
{
    auto boot = fullBoot();
    auto request = readRequest(boot);
    require(!request.stated.serial && !request.stated.ethernetMac && !request.invalid);

    // An application built before the fields states nothing, whatever follows
    // its struct in memory.
    static const char serial[] = "TESTSERIAL01";
    static const char mac[] = "02:aa:bb:cc:dd:ee";
    boot.android_serial_number = serial;
    boot.android_ethernet_mac = mac;
    boot.struct_size = bootSizeBeforeSerial;
    request = readRequest(boot);
    require(!request.stated.serial && !request.stated.ethernetMac && !request.invalid);
    boot.struct_size = bootSizeBeforeEthernetMac;
    request = readRequest(boot);
    require(request.stated.serial == "TESTSERIAL01", "the serial alone");
    require(!request.stated.ethernetMac && !request.invalid, "and not the address");
    boot.struct_size = sizeof(boot);
    request = readRequest(boot);
    require(request.stated.serial == "TESTSERIAL01");
    require((request.stated.ethernetMac
             == android::MacAddress { 0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0xee }));
    require(!request.invalid);
}

void aValueThatIsNotOneIsInvalidAndNeverGuessed()
{
    for (const char* bad : { "", "abc", "unknown", "UNKNOWN", "abc def1",
             "abcdefghij0123456789a", "umlandroid-17" }) {
        auto boot = fullBoot();
        boot.android_serial_number = bad;
        const auto request = readRequest(boot);
        require(request.invalid && !request.stated.serial, bad);
    }
    for (const char* bad : { "", "02:aa:bb:cc:dd", "02-aa-bb-cc-dd-ee",
             "03:aa:bb:cc:dd:ee", "00:aa:bb:cc:dd:ee", "02:00:00:00:00:00",
             "52:54:00:12:34:56", "02:15:b2:00:00:00", "zz:aa:bb:cc:dd:ee",
             "02:aa:bb:cc:dd:ee:ff" }) {
        auto boot = fullBoot();
        boot.android_ethernet_mac = bad;
        const auto request = readRequest(boot);
        require(request.invalid && !request.stated.ethernetMac, bad);
    }
    // A string the caller did not end is never read past its longest value.
    const std::string unterminated(4096, 'a');
    auto boot = fullBoot();
    boot.android_serial_number = unterminated.c_str();
    require(readRequest(boot).invalid);
    boot = fullBoot();
    boot.android_ethernet_mac = unterminated.c_str();
    require(readRequest(boot).invalid);
}

/* A run as the runtime makes it (prepareInstallation without the disk, whose
 * layout this test has none of): the lock first, then the resolution of the
 * request identityRequest makes. */
uml::android::ResolvedIdentity resolveLocked(
    const Request& request, const fs::path& dataDisk, bool created)
{
    auto asked = identityRequest(request, dataDisk);
    asked.diskCreated = created;
    const auto held = request.stated.serial || request.stated.ethernetMac
        ? std::optional<android::InstallationLock> {}
        : android::acquireInstallationLock(asked.file);
    asked.lock = held ? &*held : nullptr;
    return android::resolveIdentity(asked);
}

void theFileBesideTheDataDiskIsTheInstallationsIdentity()
{
    const uml::testing::ScratchSubdirectory scratch { "uml-kernarium-identity.XXXXXX" };
    const auto first = scratch.path() / "first";
    const auto second = scratch.path() / "second";
    fs::create_directory(first);
    fs::create_directory(second);
    const Request nothing;

    // The first start of an installation makes the file and the next keeps it.
    const auto made = resolveLocked(nothing, first / "data.img", true);
    require(made.outcome == android::IdentityOutcome::created);
    require(made.identity.serial && made.identity.ethernetMac);
    require(fs::exists(first / "identity.json"));
    const auto kept = resolveLocked(nothing, first / "data.img", false);
    require(kept.outcome == android::IdentityOutcome::kept && kept.identity == made.identity);

    // An installation that has none (one that predates the identity) gets one
    // on its first start after the update, and keeps it.
    const auto lazily = resolveLocked(nothing, second / "data.img", false);
    require(lazily.outcome == android::IdentityOutcome::created);
    require(resolveLocked(nothing, second / "data.img", false).identity == lazily.identity);
    // Two installations differ.
    require(lazily.identity.serial != made.identity.serial);
    require(lazily.identity.ethernetMac != made.identity.ethernetMac);

    // A data disk this start made is a new installation.
    const auto anew = resolveLocked(nothing, first / "data.img", true);
    require(anew.identity.serial != made.identity.serial);
    require(resolveLocked(nothing, first / "data.img", false).identity == anew.identity);

    // What a request states is used as given and leaves the file alone.
    Request stated;
    stated.stated.serial = "TESTSERIAL01";
    const auto given = resolveLocked(stated, first / "data.img", true);
    require(given.outcome == android::IdentityOutcome::stated);
    require(given.identity.serial == "TESTSERIAL01" && !given.identity.ethernetMac);
    require(resolveLocked(nothing, first / "data.img", false).identity == anew.identity);
    fs::remove(first / "identity.json");
    require(resolveLocked(stated, first / "data.img", false).outcome == android::IdentityOutcome::stated);
    require(!fs::exists(first / "identity.json"), "a stated value made a file");
    // The request names the file beside the data disk and carries what it states.
    const auto asked = identityRequest(stated, first / "data.img");
    require(asked.file == first / "identity.json" && asked.stated.serial == stated.stated.serial);
    require(identityRequest(nothing, first / "data.img").stated == android::InstallationIdentity {});

    // A run that could not take the lock reads and writes nothing: values it
    // does not keep.
    auto direct = identityRequest(nothing, first / "data.img");
    require(android::resolveIdentity(direct).outcome == android::IdentityOutcome::unsaved);
    require(!fs::exists(first / "identity.json"), "an unlocked run made the file");
    const auto missing = scratch.path() / "missing" / "data.img";
    require(!android::acquireInstallationLock(identityRequest(nothing, missing).file),
            "a lock was taken in a directory that is not there");
}

std::string readText(const fs::path& path)
{
    std::FILE* file = std::fopen(path.c_str(), "rb");
    require(file != nullptr);
    std::string text(static_cast<std::size_t>(fs::file_size(path)), '\0');
    require(std::fread(text.data(), 1, text.size(), file) == text.size());
    require(std::fclose(file) == 0);
    return text;
}

/* The identity file an earlier version wrote, and still the one this version
 * keeps: synthetic values. */
constexpr std::string_view earlierContent {
    "{\n  \"ethernet_mac\": \"02:aa:bb:cc:dd:ee\",\n  \"schema\": 1,\n"
    "  \"serialno\": \"0123456789abcdef\"\n}\n"
};

void anExistingInstallationGainsBluetoothValuesInAFileOfTheirOwn()
{
    const uml::testing::ScratchSubdirectory scratch { "uml-kernarium-identity.XXXXXX" };
    const auto directory = scratch.path() / "earlier";
    fs::create_directory(directory);
    const auto file = directory / "identity.json";
    const auto sibling = directory / "identity.json.bluetooth";
    const auto write = [&] {
        std::FILE* out = std::fopen(file.c_str(), "wb");
        require(out != nullptr);
        require(std::fwrite(earlierContent.data(), 1, earlierContent.size(), out)
                == earlierContent.size());
        require(std::fclose(out) == 0);
    };
    const Request nothing;
    const android::MacAddress earlierMac { 0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0xee };

    // A request never states a Bluetooth value: its only values are the two the
    // guest is given.
    auto boot = fullBoot();
    static const char serial[] = "TESTSERIAL01";
    static const char mac[] = "02:11:22:33:44:55";
    boot.android_serial_number = serial;
    boot.android_ethernet_mac = mac;
    const auto stated = readRequest(boot);
    require(stated.stated.serial && stated.stated.ethernetMac);

    // A run that states values neither reads nor writes either file and has no
    // Bluetooth values.
    write();
    const auto given = resolveLocked(stated, directory / "data.img", false);
    require(given.outcome == android::IdentityOutcome::stated);
    require(!given.bluetooth && given.bluetoothOutcome == android::BluetoothOutcome::none);
    require(readText(file) == earlierContent && !fs::exists(sibling),
            "a stated run changed a file");

    // The first start that reads the file keeps it byte for byte, with its
    // serial number and eth0 address, and makes the Bluetooth file.
    const auto first = resolveLocked(nothing, directory / "data.img", false);
    require(first.outcome == android::IdentityOutcome::kept);
    require(first.identity.serial == "0123456789abcdef"
            && first.identity.ethernetMac == earlierMac);
    require(first.bluetoothOutcome == android::BluetoothOutcome::created && first.bluetooth);
    require(android::validBluetoothAddress(first.bluetooth->address));
    require(android::validBluetoothSalt(first.bluetooth->salt));
    require(readText(file) == earlierContent, "the identity file was rewritten");
    require(android::readBluetoothFile(sibling, "0123456789abcdef") == first.bluetooth);

    // The next starts keep everything, and a data disk this start made is a new
    // installation with values of its own throughout.
    const auto kept = resolveLocked(nothing, directory / "data.img", false);
    require(kept.outcome == android::IdentityOutcome::kept && kept.identity == first.identity);
    require(kept.bluetoothOutcome == android::BluetoothOutcome::kept
            && kept.bluetooth == first.bluetooth);
    const auto anew = resolveLocked(nothing, directory / "data.img", true);
    require(anew.outcome == android::IdentityOutcome::created);
    require(anew.identity.serial != first.identity.serial
            && anew.identity.ethernetMac != first.identity.ethernetMac);
    require(anew.bluetooth && anew.bluetooth != first.bluetooth
            && anew.bluetoothOutcome == android::BluetoothOutcome::created);
    require(android::readBluetoothFile(sibling, *anew.identity.serial) == anew.bluetooth);

    // What the identity request asks for is the file beside the disk and the
    // stated values only.
    require(identityRequest(nothing, directory / "data.img").stated
            == android::InstallationIdentity {});
}

/* What the runtime hands to a guest of what the installation resolved is the
 * serial number and the address of eth0: with Bluetooth values in the resolved
 * identity, nothing the guest is given (the request's identity, the kernel
 * argument, the address the user network gives eth0) carries either. */
void theGuestIsGivenOnlyTheSerialNumberAndTheAddressOfEth0()
{
    android::ResolvedIdentity resolved;
    resolved.identity = { "0123456789abcdef",
        android::MacAddress { 0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0xee } };
    resolved.outcome = android::IdentityOutcome::kept;
    const android::MacAddress bluetooth { 0x0a, 0x51, 0x62, 0x73, 0x84, 0x95 };
    const auto salt = android::parseBluetoothSalt(
        "3b9f0a41c67d52e8a1904cf7be2358d6f01a7c34e9b8d5026ac1f7e38b4d9065");
    require(salt.has_value());
    resolved.bluetooth = android::BluetoothIdentity { bluetooth, *salt };
    resolved.bluetoothOutcome = android::BluetoothOutcome::created;

    const auto given = guestIdentity(resolved);
    require(given == (android::InstallationIdentity { resolved.identity.serial,
                resolved.identity.ethernetMac }),
            "the guest is given more than the serial number and the address of eth0");

    // Everything the guest is handed, as text.
    const std::string handed = android::serialArgument(*given.serial) + ' '
        + android::formatMac(*given.ethernetMac);
    require(handed.find("0123456789abcdef") != std::string::npos);
    std::string spellings[] = {
        android::formatMac(bluetooth), "0a-51-62-73-84-95", "0a5162738495",
        android::formatBluetoothSalt(*salt)
    };
    for (auto& text : spellings) {
        require(handed.find(text) == std::string::npos, "the guest is handed a Bluetooth value");
        for (auto& character : text)
            if (character >= 'a' && character <= 'f')
                character = static_cast<char>(character - 'a' + 'A');
        require(handed.find(text) == std::string::npos, "the guest is handed a Bluetooth value");
    }

    // A resolved identity without Bluetooth values gives the same.
    resolved.bluetooth.reset();
    resolved.bluetoothOutcome = android::BluetoothOutcome::none;
    require(guestIdentity(resolved) == given);
}

} // namespace

int main()
{
    static constexpr uml::testing::NamedTest tests[] = {
        { "a-request-that-states-nothing-states-no-value", aRequestThatStatesNothingStatesNoValue },
        { "a-value-that-is-not-one-is-invalid-and-never-guessed", aValueThatIsNotOneIsInvalidAndNeverGuessed },
        { "the-file-beside-the-data-disk-is-the-installations-identity", theFileBesideTheDataDiskIsTheInstallationsIdentity },
        { "an-existing-installation-gains-bluetooth-values-in-a-file-of-their-own",
          anExistingInstallationGainsBluetoothValuesInAFileOfTheirOwn },
        { "the-guest-is-given-only-the-serial-number-and-the-address-of-eth0",
          theGuestIsGivenOnlyTheSerialNumberAndTheAddressOfEth0 },
    };
    return uml::testing::runNamedTests(tests);
}
