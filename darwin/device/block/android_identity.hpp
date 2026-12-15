// SPDX-License-Identifier: GPL-2.0-or-later
#ifndef UML_DEVICE_BLOCK_ANDROID_IDENTITY_HPP
#define UML_DEVICE_BLOCK_ANDROID_IDENTITY_HPP

#include "android_data_disk.hpp"

#include <array>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

/* What tells one installation of the Android guest from another: the serial
 * number the guest reads as ro.serialno and the hardware address of its eth0.
 * Both are chosen at random once for an installation and kept beside the
 * instance's data disk, in a small file the host owns, so they follow the data
 * disk through an image update, a storage resize, a snapshot restore and the
 * guest's own factory reset, and go with it when the instance is erased.
 *
 * The host's own messages never contain the values, and they are not a tracked
 * fixture: a test makes its own. What the guest itself reports (an Android bug
 * report, the kernel's echo of its command line in the console) carries them as
 * on any Android device. They reach the guest as the kernel argument
 * `androidboot.serialno=` (readKernelCommandLine drops the release's own) and
 * as the hardware address the user network gives eth0. The guest's Wi-Fi
 * address is derived from the eth0 address by the guest's own network setup
 * tool and is not stored here.
 *
 * The installation also has the two values of its Bluetooth identity: the
 * controller's own address, and the salt its peers' addresses are derived
 * from. They are the application's controller's alone and reach the guest by no
 * argument. They are kept in a second file beside the first, which is bound to
 * the serial number it was made for (see BluetoothIdentity); the identity file
 * itself is the file every earlier build wrote and reads, and is never changed
 * for them. */
namespace uml::android {

using MacAddress = std::array<std::uint8_t, 6>;

/* The random bytes the Bluetooth peers' addresses are derived from, as the
 * Bluetooth file keeps them in 64 hexadecimal digits. */
using BluetoothSalt = std::array<std::uint8_t, 32>;

/* The identity file's name; it sits in the directory of the data disk. */
inline constexpr std::string_view identityFileName{"identity.json"};

/* What is appended to an identity file's name to name its Bluetooth file, which
 * sits beside it. The name starts with the identity file's, so that everything
 * that removes an installation's identity by that prefix (an erase, a new data
 * disk, the tools' reset) removes the Bluetooth file, and the leftover of a
 * write that was cut short, with it. The standard identity file's is
 * `identity.json.bluetooth`. */
inline constexpr std::string_view bluetoothFileSuffix{".bluetooth"};

/* The file that holds the identity of the installation whose data disk is
 * `dataDisk`. */
std::filesystem::path identityFile(const std::filesystem::path &dataDisk);

/* The Bluetooth file of the installation whose identity file is `identity`:
 * that path and `.bluetooth`, so that two identity files in one directory have
 * a Bluetooth file each. */
std::filesystem::path bluetoothFile(const std::filesystem::path &identity);

/* Whether the host may write the Bluetooth file at `file`: nothing is there, or
 * a regular file of at most 4096 bytes is (which is what the host itself
 * makes) that is not a valid identity file. A link, a directory, a pipe or any
 * other file that is not a regular one, a regular file past the bound, and the
 * identity file of another installation are what the person or another program
 * put at that name, and the host never replaces them. */
[[nodiscard]] bool bluetoothFileMayBeWritten(const std::filesystem::path &file);

/* The names of the guest's own record beside its data disk, and of the key
 * files of a guest locked with the host's keys (Andarium's key store): the
 * index `keystore.json` and every name that starts with `keystore-`, in any
 * letter case. */
inline constexpr std::string_view stateFileName{"instance.json"};
inline constexpr std::string_view keyStoreIndexFileName{"keystore.json"};
inline constexpr std::string_view keyStoreFilePrefix{"keystore-"};

/* What the folder of a data disk holds, as far as a launcher that is not
 * Andarium's must know to leave a guest that is Andarium's alone. Facts only:
 * which of them stops a start is the launcher's. Nothing is written, and no
 * file's content is read but the record's, up to 64 KiB. A folder that is not
 * there holds nothing; one that cannot be listed is std::system_error. */
struct GuestFolder {
	/* An entry named `keystore.json` or starting with `keystore-`, in any
	 * letter case. */
	bool keyStoreFile = false;

	enum class Record {
		/* There is no `instance.json`. */
		absent,
		/* A regular file whose top-level object has exactly one member
		 * `schema`, written as the integer 1 or 2: a record of the tools'
		 * own earlier schemas. */
		tools,
		/* Anything else: another schema or none, a number written another
		 * way (3.0, 3e0), a member name written with an escape, a text that
		 * is no object, a file past the bound, or one that is no regular
		 * file or cannot be read. */
		unrecognised,
	} record = Record::absent;
};

[[nodiscard]] GuestFolder inspectGuestFolder(
	const std::filesystem::path &dataDisk);

/* Throws std::invalid_argument when the identity file `identity`, or its
 * Bluetooth file, is any of `images` (the disks and boot images a start gives
 * the guest) or the installation's lock file, or when the two are one file
 * (names that differ, a link or a hard link included): a write of either would
 * destroy what the person selected. Names are compared where they lead: their
 * directories are resolved through links and `..` as the kernel does, so a
 * file that is not there yet is one name by any directory that leads to the
 * same place, and a `..` behind a link is not folded away. It also throws when
 * the identity file's own name ends in `.bluetooth`, which is how the Bluetooth
 * file of another installation is named. */
void rejectIdentityNameClash(const std::filesystem::path &identity,
			     std::span<const std::filesystem::path> images);

/* The hardware address the user network gives eth0 when nothing sets one, and
 * the fixed Wi-Fi address that earlier images gave wlan0 whatever eth0 had:
 * neither is ever generated. */
inline constexpr MacAddress defaultEthernetMac{
	0x52, 0x54, 0x00, 0x12, 0x34, 0x56};
inline constexpr MacAddress legacyWifiMac{0x02, 0x15, 0xb2, 0x00, 0x00, 0x00};

/* The first five bytes of the addresses the user network's own router and
 * servers answer from (52:55:0a:00:02:xx for 10.0.2.xx, the gateway and the
 * name server among them): a guest that had one would be told apart from them
 * by nothing. darwin/device/network/slirp/provider.hpp keeps the same prefix
 * for the provider's own refusal. */
inline constexpr std::array<std::uint8_t, 5> routerMacPrefix{
	0x52, 0x55, 0x0a, 0x00, 0x02};

/* What a launcher resolved for one run: the serial number for the kernel
 * command line and the address for eth0. A member that is empty leaves the
 * guest with what it has without one (the release's serial, the user
 * network's default address). */
struct InstallationIdentity {
	std::optional<std::string> serial;
	std::optional<MacAddress> ethernetMac;

	bool operator==(const InstallationIdentity &) const = default;
};

/* Whether `serial` can be a guest's serial number: 6 to 20 letters and digits
 * (the form the platform's own tests require of Build.SERIAL), and not
 * "unknown", the value an application that may not read it is given. */
[[nodiscard]] bool validSerial(std::string_view serial) noexcept;

/* Whether `mac` can be eth0's address: unicast, locally administered, and none
 * of 02:00:00:00:00:00 (the platform's "no address" value), the user network's
 * default, the legacy Wi-Fi address or an address of the user network's router
 * and servers (routerMacPrefix). */
[[nodiscard]] bool validEthernetMac(const MacAddress &mac) noexcept;

/* The two values of an installation's Bluetooth identity. They are chosen at
 * random once for an installation, like the others, and kept in the Bluetooth
 * file, which is bound to the serial number of the identity file it was made
 * beside: after an erase or a new data disk, or after an earlier build, which
 * never reads the file, replaced the identity, they are made again. */
struct BluetoothIdentity {
	MacAddress address{};
	BluetoothSalt salt{};

	bool operator==(const BluetoothIdentity &) const = default;
};

/* Whether `mac` can be the Bluetooth controller's address: unicast, locally
 * administered, and not 02:00:00:00:00:00 (the platform's "no address"
 * value). */
[[nodiscard]] bool validBluetoothAddress(const MacAddress &mac) noexcept;

/* Whether `salt` can be the Bluetooth salt: not all zero. */
[[nodiscard]] bool validBluetoothSalt(const BluetoothSalt &salt) noexcept;

/* The salt as the Bluetooth file spells it (64 digits `0-9a-f`), and the salt
 * in such a text (either case), or empty when the text is anything else. */
[[nodiscard]] std::string formatBluetoothSalt(const BluetoothSalt &salt);
[[nodiscard]] std::optional<BluetoothSalt> parseBluetoothSalt(
	std::string_view text) noexcept;

/* `aa:bb:cc:dd:ee:ff`, lower case. */
[[nodiscard]] std::string formatMac(const MacAddress &mac);

/* The address in the text of `aa:bb:cc:dd:ee:ff` (either case), or empty when
 * the text is anything else. */
[[nodiscard]] std::optional<MacAddress> parseMac(std::string_view text) noexcept;

/* Fills the span with random bytes. */
using RandomFill = std::function<void(std::span<std::uint8_t>)>;

/* The system's secure random source. */
void systemRandom(std::span<std::uint8_t> bytes);

/* A new identity: a serial number of 16 digits `0-9a-f` (64 random bits) and a
 * locally administered unicast address of 46 random bits that validEthernetMac
 * accepts. */
[[nodiscard]] InstallationIdentity generateIdentity(const RandomFill &random);

/* New Bluetooth values: a locally administered unicast address of 46 random
 * bits that validBluetoothAddress accepts, and a salt of 256 random bits that
 * is not all zero. Throws std::runtime_error when the source gives none. */
[[nodiscard]] BluetoothIdentity generateBluetoothIdentity(
	const RandomFill &random);

/* The identity file's content, or empty when `file` does not exist. The file
 * is opened once, without following a link and without waiting for a writer,
 * and what is read is the opened file: a name that is replaced meanwhile is
 * not read through. Throws std::invalid_argument for a file that is not a
 * valid identity (a regular file of at most 4096 bytes, schema 1, exactly the
 * three members, valid values; a link, a pipe, a directory and a file cut
 * short are not) and std::system_error when it cannot be read. */
[[nodiscard]] std::optional<InstallationIdentity> readIdentityFile(
	const std::filesystem::path &file);

/* readIdentityFile's reading of a descriptor that is already open, which
 * `name` only names in messages. */
[[nodiscard]] InstallationIdentity readIdentityDescriptor(
	int descriptor, const std::filesystem::path &name);

/* Replaces `file` with `identity`, which must hold both members valid: the
 * new content is written beside it under a name of its own, flushed and
 * renamed over it. Throws std::system_error. */
void writeIdentityFile(const std::filesystem::path &file,
		       const InstallationIdentity &identity);

/* The values the Bluetooth file `file` holds for the installation whose serial
 * number is `serial`, or empty when there are none to use: the file is absent,
 * is not a valid Bluetooth file (a regular file of at most 4096 bytes, schema 1,
 * exactly the four members, valid values; a link, a pipe, a directory and a
 * file cut short are not), or was made for another serial number. It is
 * opened as readIdentityFile opens its file. Throws std::system_error when the
 * file cannot be read. */
[[nodiscard]] std::optional<BluetoothIdentity> readBluetoothFile(
	const std::filesystem::path &file, std::string_view serial);

/* Replaces `file` with `values`, made for the installation whose serial number
 * is `serial` (which must be valid): written as writeIdentityFile writes its
 * file. The identity file is not touched. Throws std::invalid_argument for
 * values that are not valid, and std::system_error. */
void writeBluetoothFile(const std::filesystem::path &file,
			std::string_view serial, const BluetoothIdentity &values);

/* The identity file's directory holds `identity.lock`, which serializes what
 * changes an installation's identity: a start's preparation of the data disk
 * and of its identity (the macOS launcher, the Kernarium runtime), and the
 * tools' reset, restore and create. It is an exclusive flock that is waited for
 * up to `limit`, and the file is never removed or replaced. Whoever holds it
 * sees the installation as no other process changes it, so the start that
 * reads an absent identity file is the only one that makes it, and the others
 * read what it made. std::system_error (ETIMEDOUT) when the limit passes. */
inline constexpr std::string_view lockFileName{"identity.lock"};

/* The lock file of the installation whose identity file is `identity`. */
std::filesystem::path installationLockFile(
	const std::filesystem::path &identity);

class InstallationLock final {
public:
	explicit InstallationLock(
		const std::filesystem::path &identity,
		std::chrono::milliseconds limit = std::chrono::seconds{60});
	~InstallationLock();
	InstallationLock(const InstallationLock &) = delete;
	InstallationLock &operator=(const InstallationLock &) = delete;

	const std::filesystem::path &file() const noexcept { return file_; }

private:
	std::filesystem::path file_;
	int descriptor_ = -1;
};

/* The installation's lock, or empty when it cannot be taken at all (the
 * directory is read-only or missing): the start then takes values it does not
 * keep, as it does for a file it cannot write. Throws std::system_error
 * (ETIMEDOUT) when another process holds it past `limit`, which refuses the
 * start. */
[[nodiscard]] std::optional<InstallationLock> acquireInstallationLock(
	const std::filesystem::path &identity,
	std::chrono::milliseconds limit = std::chrono::seconds{60});

/* What a launcher states about the identity. A value in `stated` is used as
 * given and nothing is read or written; the other member then stays unset. */
struct IdentityRequest {
	/* The identity file, or empty for none: the launcher then keeps the
	 * guest's fixed values unless a value is stated. */
	std::filesystem::path file;
	/* The data disk was created by this start, so no earlier identity
	 * belongs to it. */
	bool diskCreated = false;
	InstallationIdentity stated;
	RandomFill random = systemRandom;
	/* The lock of `file`'s installation, which the caller took before it
	 * prepared the data disk and holds until the identity is resolved. A
	 * request with a file and no lock (acquireInstallationLock gave none)
	 * reads and writes nothing and takes values it does not keep; a lock
	 * that is another installation's throws std::logic_error. */
	const InstallationLock *lock = nullptr;
	/* The files the start gives the guest as disks and boot images besides
	 * the data disk, which prepareInstallation adds: prepareInstallation
	 * refuses a start whose identity file or Bluetooth file is one of them
	 * (rejectIdentityNameClash). */
	std::vector<std::filesystem::path> images = {};
};

enum class IdentityOutcome {
	/* Nothing to resolve: no file and no stated value. */
	fixed,
	/* The stated values, used as they are. */
	stated,
	/* The file's identity. */
	kept,
	/* A new identity, written: no file, or a new data disk. */
	created,
	/* A new identity, written over a file that was not a valid one. */
	replaced,
	/* A new identity that could not be written, used for this start only. */
	unsaved,
};

enum class BluetoothOutcome {
	/* No Bluetooth values: the start states values, or has no file, or the
	 * random source gave none. */
	none,
	/* The Bluetooth file's values. */
	kept,
	/* New values, written: there was no Bluetooth file, or it was not valid,
	 * or was made for another serial number. */
	created,
	/* New values that could not be written (or a file that could not be
	 * read, or a name that holds a link, a directory, a pipe or a file
	 * past the bound, which are not replaced), or that belong to an
	 * identity that is not kept: used for this start only. */
	unsaved,
};

struct ResolvedIdentity {
	InstallationIdentity identity;
	IdentityOutcome outcome = IdentityOutcome::fixed;
	/* The installation's Bluetooth values for the application's controller;
	 * the launchers give them to no guest argument. Whatever happens to
	 * them, the serial number and the address of eth0 are those of
	 * `identity`. */
	std::optional<BluetoothIdentity> bluetooth = std::nullopt;
	BluetoothOutcome bluetoothOutcome = BluetoothOutcome::none;
};

/* The identity this start gives the guest. A stated value wins and touches no
 * file. Otherwise the file decides: its identity is kept, and a new one is
 * written when the file is absent or invalid, or the data disk is new. Under
 * the installation's lock the first start to find no identity makes it and
 * every other start reads that one. A file that cannot be written, or a lock
 * that was not taken, never fails the start: the new identity is used and the
 * outcome says so.
 *
 * The Bluetooth values come from the Bluetooth file once the identity is
 * settled, under the same lock, and never change the identity: absent, damaged
 * or another installation's, the file is written again with new values, and a
 * file that cannot be written leaves this start with new values it does not
 * keep (the controller then has an address, only not one it keeps). A start
 * whose own identity is not kept has no installation to bind values to and
 * takes values it does not keep as well. */
[[nodiscard]] ResolvedIdentity resolveIdentity(const IdentityRequest &request);

/* A start's preparation of one installation, which is what both launchers do
 * before the guest's disks are attached: the installation is locked (unless the
 * request states values and has no file), the data disk is created, grown or
 * left (prepareDataDisk), and the identity is resolved for it, with `diskCreated`
 * and `lock` filled in. The lock is released when the call returns. Another
 * start of the installation, or the tools' reset, waits for it up to `lockLimit`;
 * a start that cannot lock the installation fails with std::system_error
 * (ETIMEDOUT) before it touches the disk. */
struct PreparedInstallation {
	PreparedDataDisk disk;
	ResolvedIdentity identity;
};

[[nodiscard]] PreparedInstallation prepareInstallation(
	const Layout &layout, const std::filesystem::path &dataDisk,
	std::uint32_t gib, IdentityRequest request,
	std::chrono::milliseconds lockLimit = std::chrono::seconds{60});

/* The kernel argument that gives the guest its serial number. Android init
 * imports it as ro.boot.serialno and ro.serialno, so a launcher that resolved
 * a serial sets it, and a release's command line may carry only the legacy
 * argument below, which readKernelCommandLine() then drops. */
inline constexpr std::string_view serialPrefix{"androidboot.serialno="};

/* The argument every release published before the launchers set the serial
 * carries. */
inline constexpr std::string_view legacySerialArgument{
	"androidboot.serialno=umlandroid17"};

/* `androidboot.serialno=` followed by `serial`. */
[[nodiscard]] std::string serialArgument(std::string_view serial);

} // namespace uml::android

#endif
