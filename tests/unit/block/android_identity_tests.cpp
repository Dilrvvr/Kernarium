// SPDX-License-Identifier: GPL-2.0-or-later

/* What tells one installation of the Android guest from another: the serial
 * number and eth0's hardware address, the Bluetooth controller's address and
 * salt, their formats, the files that keep them beside the data disk (the
 * identity file, which every earlier build also reads and which a start never
 * changes for the Bluetooth values, and the Bluetooth file bound to it), and
 * when a start keeps, makes or replaces them. Every value here is synthetic; no
 * test states a value of a real installation. */

#include "android_boot.hpp"
#include "android_identity.hpp"
#include "require.hpp"
#include "scratch_directory.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <csignal>
#include <fcntl.h>
#include <functional>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {

namespace android = uml::android;
namespace fs = std::filesystem;
using uml::testing::require;
using uml::testing::requireThrows;

constexpr std::string_view goodContent{
	"{\n  \"ethernet_mac\": \"02:aa:bb:cc:dd:ee\",\n  \"schema\": 1,\n"
	"  \"serialno\": \"0123456789abcdef\"\n}\n"};

/* The two values of the Bluetooth identity the tests use, and the Bluetooth
 * file that holds them for the installation of goodContent. */
constexpr android::MacAddress goodBluetoothAddress{
	0x06, 0x11, 0x22, 0x33, 0x44, 0x55};
constexpr std::string_view goodSaltText{
	"00112233445566778899aabbccddeeff"
	"ffeeddccbbaa99887766554433221100"};
constexpr std::string_view goodBluetoothContent{
	"{\n  \"bluetooth_address\": \"06:11:22:33:44:55\",\n"
	"  \"bluetooth_salt\": "
	"\"00112233445566778899aabbccddeeffffeeddccbbaa99887766554433221100\",\n"
	"  \"schema\": 1,\n  \"serialno\": \"0123456789abcdef\"\n}\n"};

android::BluetoothIdentity goodBluetooth()
{
	return {goodBluetoothAddress, *android::parseBluetoothSalt(goodSaltText)};
}

void writeText(const fs::path &path, std::string_view text)
{
	std::FILE *file = std::fopen(path.c_str(), "wb");
	require(file != nullptr);
	require(std::fwrite(text.data(), 1, text.size(), file) == text.size());
	require(std::fclose(file) == 0);
}

std::string readText(const fs::path &path)
{
	std::FILE *file = std::fopen(path.c_str(), "rb");
	require(file != nullptr);
	std::string text(static_cast<std::size_t>(fs::file_size(path)), '\0');
	require(std::fread(text.data(), 1, text.size(), file) == text.size());
	require(std::fclose(file) == 0);
	return text;
}

/* A random source that returns what the test lists, then repeats the last
 * row. */
android::RandomFill scripted(std::vector<std::uint8_t> bytes)
{
	return [bytes = std::move(bytes),
		position = std::size_t{0}](std::span<std::uint8_t> out) mutable {
		for (auto &byte : out)
			byte = position < bytes.size() ? bytes[position++] :
							   bytes.back();
	};
}

/* resolveIdentity as a launcher calls it: with the installation's lock. */
android::ResolvedIdentity resolve(android::IdentityRequest request)
{
	auto held = [&]() {
		if (request.file.empty() || request.stated.serial ||
		    request.stated.ethernetMac)
			return std::optional<android::InstallationLock>{};
		return android::acquireInstallationLock(request.file);
	}();
	request.lock = held ? &*held : nullptr;
	return android::resolveIdentity(request);
}

bool isLowerHex(std::string_view text)
{
	return std::ranges::all_of(text, [](char c) {
		return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
	});
}

void testSerialFormat()
{
	for (const std::string_view good :
	     {"0123456789abcdef", "ABCDEF", "a1b2c3", "Z9Z9Z9Z9Z9Z9Z9Z9Z9Z9"})
		require(android::validSerial(good), "a serial is refused");
	for (const std::string_view bad : std::initializer_list<std::string_view>{
	      "", "abcde", "abcdefghij0123456789a" /* 21 */, "unknown", "UNKNOWN",
	      "Unknown", "umlandroid-17", "abc def", "abcdef\n",
	      std::string_view{"abc\0def", 7}})
		require(!android::validSerial(bad), "a serial is taken");
	require(android::validSerial("unknown1"));
}

void testMacFormat()
{
	using android::MacAddress;
	require(android::validEthernetMac(MacAddress{0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0xee}));
	require(android::validEthernetMac(MacAddress{0xfe, 0xff, 0xff, 0xff, 0xff, 0xff}));
	require(android::validEthernetMac(MacAddress{0x0a, 0, 0, 0, 0, 1}));
	/* Multicast, universally administered, the platform's "no address", the
	 * user network's default and the legacy Wi-Fi address. */
	require(!android::validEthernetMac(MacAddress{0x03, 0xaa, 0xbb, 0xcc, 0xdd, 0xee}));
	require(!android::validEthernetMac(MacAddress{0x00, 0xaa, 0xbb, 0xcc, 0xdd, 0xee}));
	require(!android::validEthernetMac(MacAddress{0x01, 0xaa, 0xbb, 0xcc, 0xdd, 0xee}));
	require(android::validEthernetMac(MacAddress{0x52, 0xaa, 0xbb, 0xcc, 0xdd, 0xee}));
	require(!android::validEthernetMac(MacAddress{0x02, 0, 0, 0, 0, 0}));
	require(!android::validEthernetMac(android::defaultEthernetMac));
	require(!android::validEthernetMac(android::legacyWifiMac));
	require(android::defaultEthernetMac ==
		MacAddress{0x52, 0x54, 0x00, 0x12, 0x34, 0x56});
	/* The addresses the user network's router and servers answer from. */
	for (const std::uint8_t last : {0x00, 0x02, 0x03, 0x0f, 0xff})
		require(!android::validEthernetMac(
				MacAddress{0x52, 0x55, 0x0a, 0x00, 0x02, last}),
			"an address of the router is taken");
	require(android::validEthernetMac(MacAddress{0x52, 0x55, 0x0a, 0x00, 0x03, 0x02}));
	require(android::validEthernetMac(MacAddress{0x52, 0x55, 0x0a, 0x01, 0x02, 0x02}));

	const MacAddress mac{0x02, 0xaa, 0x0b, 0xcc, 0x0d, 0xee};
	require(android::formatMac(mac) == "02:aa:0b:cc:0d:ee");
	require(android::parseMac("02:aa:0b:cc:0d:ee") == mac);
	require(android::parseMac("02:AA:0B:CC:0D:EE") == mac);
	for (const std::string_view bad :
	     {"", "02:aa:0b:cc:0d", "02:aa:0b:cc:0d:ee:ff", "02-aa-0b-cc-0d-ee",
	      "02:aa:0b:cc:0d:eg", "2:aa:0b:cc:0d:ee", "02:aa:0b:cc:0d:e",
	      "02aa0bcc0dee", "+2:aa:0b:cc:0d:ee", " 2:aa:0b:cc:0d:ee",
	      "02:aa:0b:cc:0d:ee "})
		require(!android::parseMac(bad), "a MAC address is taken");
}

/* A generated identity has the shape the brief fixes, and the bits come from
 * the source. */
void testGeneration()
{
	/* A scripted source: the serial from the first eight bytes, the address from
	 * the next six. 0xff everywhere gives 0xfe as the address's first octet
	 * (locally administered, unicast) and 46 bits of the source. */
	auto identity = android::generateIdentity(scripted({
		0x00, 0x11, 0x22, 0x33, 0xaa, 0xbb, 0xcc, 0xdd,
		0xff, 0x01, 0x02, 0x03, 0x04, 0x05}));
	require(identity.serial == "00112233aabbccdd");
	require((identity.ethernetMac == android::MacAddress{0xfe, 0x01, 0x02, 0x03, 0x04, 0x05}));

	/* The first octet's 6 free bits survive; its two low bits are set. */
	identity = android::generateIdentity(scripted({
		1, 2, 3, 4, 5, 6, 7, 8, 0xb4, 9, 9, 9, 9, 9}));
	require(identity.ethernetMac->at(0) == 0xb6);

	/* An address the platform treats as none, the default or the legacy Wi-Fi
	 * address is not accepted: the source is asked again. */
	identity = android::generateIdentity(scripted({
		1, 2, 3, 4, 5, 6, 7, 8, 0x02, 0, 0, 0, 0, 0,
		1, 2, 3, 4, 5, 6, 7, 8, 0x52, 0x54, 0x00, 0x12, 0x34, 0x56,
		1, 2, 3, 4, 5, 6, 7, 8, 0x02, 0x15, 0xb2, 0, 0, 0,
		1, 2, 3, 4, 5, 6, 7, 8, 0x52, 0x55, 0x0a, 0x00, 0x02, 0x02,
		9, 9, 9, 9, 9, 9, 9, 9, 0x06, 1, 2, 3, 4, 5}));
	require(identity.serial == "0909090909090909");
	require((identity.ethernetMac == android::MacAddress{0x06, 1, 2, 3, 4, 5}));
	/* A source that never gives one is an error, not a loop. */
	requireThrows<std::runtime_error>([] {
		(void)android::generateIdentity(scripted({0}));
	});

	/* With the system's source: every identity is well formed and no two of a
	 * thousand are alike (64 serial bits, 46 address bits). */
	std::set<std::string> serials;
	std::set<std::string> addresses;
	for (int index = 0; index < 1000; ++index) {
		const auto made = android::generateIdentity(android::systemRandom);
		require(made.serial && made.serial->size() == 16U &&
			isLowerHex(*made.serial));
		require(android::validSerial(*made.serial));
		require(made.ethernetMac &&
			android::validEthernetMac(*made.ethernetMac));
		require(((*made.ethernetMac)[0] & 0x03U) == 0x02U);
		serials.insert(*made.serial);
		addresses.insert(android::formatMac(*made.ethernetMac));
	}
	require(serials.size() == 1000U && addresses.size() == 1000U);
}

void testFileRoundTrip(const fs::path &directory)
{
	const auto file = directory / "identity.json";
	require(!android::readIdentityFile(file), "an absent file has no identity");
	require(android::identityFile("/instance/data.img") ==
		fs::path{"/instance/identity.json"});

	const android::InstallationIdentity identity{
		"0123456789abcdef", android::MacAddress{0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0xee}};
	android::writeIdentityFile(file, identity);
	require(readText(file) == goodContent);
	require(android::readIdentityFile(file) == identity);
	/* Mode 0600, and no temporary name is left beside it. */
	struct stat details {};
	require(stat(file.c_str(), &details) == 0);
	require((details.st_mode & 0777) == 0600);
	std::size_t entries = 0;
	for (const auto &entry : fs::directory_iterator(directory)) {
		(void)entry;
		++entries;
	}
	require(entries == 1U);

	/* A write replaces. */
	const android::InstallationIdentity other{
		"fedcba9876543210", android::MacAddress{0x06, 1, 2, 3, 4, 5}};
	android::writeIdentityFile(file, other);
	require(android::readIdentityFile(file) == other);

	/* A reader takes any whitespace and either case of the address. */
	writeText(file, "{\"serialno\":\"0123456789abcdef\",\r\n\t\"schema\" : 1 ,"
			"\"ethernet_mac\" : \"02:AA:BB:CC:DD:EE\"}");
	require(android::readIdentityFile(file) == identity);

	/* Values that are not an identity cannot be written. */
	requireThrows<std::invalid_argument>([&] {
		android::writeIdentityFile(file, {std::nullopt, identity.ethernetMac});
	});
	requireThrows<std::invalid_argument>([&] {
		android::writeIdentityFile(file, {"unknown", identity.ethernetMac});
	});
	requireThrows<std::invalid_argument>([&] {
		android::writeIdentityFile(
			file, {identity.serial, android::defaultEthernetMac});
	});
	/* A directory that is not there fails as a system error and leaves nothing. */
	requireThrows<std::system_error>([&] {
		android::writeIdentityFile(directory / "missing" / "identity.json",
					   identity);
	});
}

void testInvalidFiles(const fs::path &directory)
{
	const auto file = directory / "identity.json";
	const auto mac = "\"ethernet_mac\": \"02:aa:bb:cc:dd:ee\"";
	const auto serial = "\"serialno\": \"0123456789abcdef\"";
	const std::vector<std::string> bad{
		"",
		"{}",
		"[]",
		"not json",
		std::string{"{"} + mac + ", \"schema\": 1}",
		std::string{"{"} + serial + ", \"schema\": 1}",
		std::string{"{"} + mac + "," + serial + "}",
		std::string{"{"} + mac + "," + serial + ", \"schema\": 2}",
		std::string{"{"} + mac + "," + serial + ", \"schema\": \"1\"}",
		std::string{"{"} + mac + "," + serial + ", \"schema\": 01}",
		std::string{"{"} + mac + "," + serial + ", \"schema\": 1, \"extra\": 1}",
		std::string{"{"} + mac + "," + serial + ", \"schema\": 1," + mac + "}",
		std::string{"{"} + mac + "," + serial + ", \"schema\": 1} trailing",
		std::string{"{"} + mac + "," + serial + ", \"schema\": 1,}",
		"{\"ethernet_mac\": \"02:aa:bb:cc:dd:ee\", \"serialno\": "
		"\"0123456789abcdef\", \"schema\": 1} {}",
		/* Values: a serial that is none, a multicast, universal, zero,
		 * default and legacy address, and a malformed one. */
		"{\"ethernet_mac\": \"02:aa:bb:cc:dd:ee\", \"schema\": 1, "
		"\"serialno\": \"unknown\"}",
		"{\"ethernet_mac\": \"02:aa:bb:cc:dd:ee\", \"schema\": 1, "
		"\"serialno\": \"abc\"}",
		"{\"ethernet_mac\": \"02:aa:bb:cc:dd:ee\", \"schema\": 1, "
		"\"serialno\": 5}",
		"{\"ethernet_mac\": \"03:aa:bb:cc:dd:ee\", \"schema\": 1, "
		"\"serialno\": \"0123456789abcdef\"}",
		"{\"ethernet_mac\": \"00:aa:bb:cc:dd:ee\", \"schema\": 1, "
		"\"serialno\": \"0123456789abcdef\"}",
		"{\"ethernet_mac\": \"02:00:00:00:00:00\", \"schema\": 1, "
		"\"serialno\": \"0123456789abcdef\"}",
		"{\"ethernet_mac\": \"52:54:00:12:34:56\", \"schema\": 1, "
		"\"serialno\": \"0123456789abcdef\"}",
		"{\"ethernet_mac\": \"02:15:b2:00:00:00\", \"schema\": 1, "
		"\"serialno\": \"0123456789abcdef\"}",
		"{\"ethernet_mac\": \"52:55:0a:00:02:02\", \"schema\": 1, "
		"\"serialno\": \"0123456789abcdef\"}",
		"{\"ethernet_mac\": \"02:aa:bb:cc:dd\", \"schema\": 1, "
		"\"serialno\": \"0123456789abcdef\"}",
		"{\"ethernet_mac\": 2, \"schema\": 1, "
		"\"serialno\": \"0123456789abcdef\"}",
		/* An escape in a string. */
		"{\"ethernet_mac\": \"02:aa:bb:cc:dd:ee\", \"schema\": 1, "
		"\"serialno\": \"0123456789abc\\u0064f\"}",
	};
	for (const auto &text : bad) {
		writeText(file, text);
		requireThrows<std::invalid_argument>(
			[&] { (void)android::readIdentityFile(file); },
			("an invalid file is taken: " + text).c_str());
	}
	/* Too large. */
	writeText(file, std::string(5000, ' '));
	requireThrows<std::invalid_argument>(
		[&] { (void)android::readIdentityFile(file); });
	fs::remove(file);
	/* Not a regular file: a link, even to a good file, and a directory. */
	writeText(directory / "good.json", goodContent);
	fs::create_symlink(directory / "good.json", file);
	requireThrows<std::invalid_argument>(
		[&] { (void)android::readIdentityFile(file); });
	fs::remove(file);
	fs::create_directory(file);
	requireThrows<std::invalid_argument>(
		[&] { (void)android::readIdentityFile(file); });
}

void testResolution(const fs::path &directory)
{
	const auto file = directory / "identity.json";

	/* Without a file and with nothing stated the guest keeps its fixed
	 * values. */
	auto resolved = android::resolveIdentity({});
	require(resolved.outcome == android::IdentityOutcome::fixed &&
		!resolved.identity.serial && !resolved.identity.ethernetMac);

	/* Stated values are used as given, alone or together, and neither read
	 * nor written: not a file that is there, not one that is not. */
	writeText(file, goodContent);
	for (const android::InstallationIdentity &stated :
	     {android::InstallationIdentity{"abcdef123456", std::nullopt},
	      android::InstallationIdentity{
		      std::nullopt, android::MacAddress{0x0a, 1, 2, 3, 4, 5}},
	      android::InstallationIdentity{
		      "abcdef123456", android::MacAddress{0x0a, 1, 2, 3, 4, 5}}}) {
		resolved = resolve(
			{.file = file, .diskCreated = true, .stated = stated});
		require(resolved.outcome == android::IdentityOutcome::stated &&
			resolved.identity == stated);
		require(readText(file) == goodContent, "a stated value touched the file");
	}
	const auto absent = directory / "absent.json";
	resolved = resolve(
		{.file = absent, .stated = {"abcdef123456", std::nullopt}});
	require(resolved.outcome == android::IdentityOutcome::stated);
	require(!fs::exists(absent), "a stated value made a file");

	/* An installation without a file gets one; the next start keeps it. */
	fs::remove(file);
	const auto made = resolve({.file = file});
	require(made.outcome == android::IdentityOutcome::created);
	require(made.identity.serial && made.identity.ethernetMac);
	require(android::readIdentityFile(file) == made.identity);
	const auto again = resolve({.file = file});
	require(again.outcome == android::IdentityOutcome::kept &&
		again.identity == made.identity);
	/* A start that made the data disk anew is a new installation: new values,
	 * written over the file. */
	const auto fresh = resolve({.file = file, .diskCreated = true});
	require(fresh.outcome == android::IdentityOutcome::created);
	require(fresh.identity.serial != made.identity.serial &&
		fresh.identity.ethernetMac != made.identity.ethernetMac);
	require(android::readIdentityFile(file) == fresh.identity);
	require(resolve({.file = file}).identity == fresh.identity);

	/* Two installations differ. */
	const auto second = directory / "second" / "identity.json";
	fs::create_directory(second.parent_path());
	const auto other = resolve({.file = second});
	require(other.identity.serial != fresh.identity.serial &&
		other.identity.ethernetMac != fresh.identity.ethernetMac);

	/* A file that is not an identity is replaced; one that cannot be read is
	 * left and the start takes values it will not keep. */
	writeText(file, "{\"schema\": 2}");
	auto replaced = resolve({.file = file});
	require(replaced.outcome == android::IdentityOutcome::replaced);
	require(android::readIdentityFile(file) == replaced.identity);
	require(chmod(file.c_str(), 0) == 0);
	const auto before = replaced.identity;
	const auto unread = resolve({.file = file});
	require(unread.outcome == android::IdentityOutcome::unsaved);
	require(unread.identity.serial && unread.identity != before);
	require(chmod(file.c_str(), 0600) == 0);
	require(android::readIdentityFile(file) == before, "an unreadable file was replaced");

	/* A file that cannot be written does not fail the start. */
	const auto nowhere = directory / "nowhere" / "identity.json";
	const auto unsaved = resolve({.file = nowhere});
	require(unsaved.outcome == android::IdentityOutcome::unsaved);
	require(unsaved.identity.serial && unsaved.identity.ethernetMac);
	require(!fs::exists(nowhere.parent_path()));

	/* The random source is the request's. */
	fs::remove(file);
	const auto scriptedIdentity = resolve(
		{.file = file,
		 .random = scripted({0xab, 0xcd, 0xef, 0x01, 0x23, 0x45, 0x67, 0x89,
				     0x12, 0x34, 0x56, 0x78, 0x9a, 0xbc})});
	require(scriptedIdentity.identity.serial == "abcdef0123456789");
	require((scriptedIdentity.identity.ethernetMac ==
		 android::MacAddress{0x12, 0x34, 0x56, 0x78, 0x9a, 0xbc}));
}


/* The file is opened once and everything after is about the opened file: a
 * name that is a link, a pipe or a directory is not an identity, a pipe with no
 * writer does not block, a file cut short or grown past the bound is not one
 * and is not a system error, and a read that fails is. */
void testReadSafety(const fs::path &directory)
{
	const auto file = directory / "identity.json";
	/* Pipes must not hang a start; the alarm turns a hang into a failure. */
	alarm(60);

	/* A link, even to a good file: not followed. */
	writeText(directory / "target.json", goodContent);
	fs::create_symlink(directory / "target.json", file);
	requireThrows<std::invalid_argument>(
		[&] { (void)android::readIdentityFile(file); },
		"a link to a good file was followed");
	/* A start replaces the link itself and leaves the target alone. */
	const auto replacedLink = resolve({.file = file});
	require(replacedLink.outcome == android::IdentityOutcome::replaced);
	require(!fs::is_symlink(file) && android::readIdentityFile(file) == replacedLink.identity);
	require(readText(directory / "target.json") == goodContent, "a link's target was written");
	fs::remove(file);

	/* A pipe with no writer: not read, and not waited for. */
	require(mkfifo(file.c_str(), 0600) == 0);
	requireThrows<std::invalid_argument>(
		[&] { (void)android::readIdentityFile(file); },
		"a pipe was read");
	const auto overPipe = resolve({.file = file});
	require(overPipe.outcome == android::IdentityOutcome::replaced ||
		overPipe.outcome == android::IdentityOutcome::unsaved);
	fs::remove(file);

	/* A directory. */
	fs::create_directory(file);
	requireThrows<std::invalid_argument>(
		[&] { (void)android::readIdentityFile(file); });
	fs::remove(file);

	/* The bound: a file of exactly 4096 bytes that is a good identity is read,
	 * one byte more is too large, and neither is a system error. */
	std::string padded{goodContent};
	padded.resize(4096, ' ');
	writeText(file, padded);
	require(android::readIdentityFile(file).has_value());
	padded.push_back(' ');
	writeText(file, padded);
	requireThrows<std::invalid_argument>(
		[&] { (void)android::readIdentityFile(file); });

	/* A file cut short is not an identity, whatever its length: no read error
	 * escapes, and a start replaces it. */
	for (const std::string_view part :
	     {"", "{", "{\"ethernet_mac\": \"02:aa:bb", "{\"ethernet_mac\": \"02:aa:bb:cc:dd:ee\","}) {
		writeText(file, part);
		requireThrows<std::invalid_argument>(
			[&] { (void)android::readIdentityFile(file); },
			("a short file is taken: " + std::string{part}).c_str());
	}
	writeText(file, goodContent.substr(0, 40));
	require(resolve({.file = file}).outcome == android::IdentityOutcome::replaced);

	/* What is read is the opened file: a name that is replaced after the open
	 * by a link to another good identity changes nothing. */
	fs::remove(file);
	writeText(file, goodContent);
	const int descriptor = open(file.c_str(), O_RDONLY | O_CLOEXEC);
	require(descriptor >= 0);
	std::string other{goodContent};
	other.replace(other.find("0123456789abcdef"), 16, "fedcba9876543210");
	writeText(directory / "other.json", other);
	fs::remove(file);
	fs::create_symlink(directory / "other.json", file);
	const auto opened = android::readIdentityDescriptor(descriptor, file);
	require(opened.serial == "0123456789abcdef",
		"the name's new target was read in place of the opened file");
	require(close(descriptor) == 0);
	fs::remove(file);

	/* A read that fails is the system's error, which a start answers with
	 * values it does not keep. */
	writeText(file, goodContent);
	const int writeOnly = open(file.c_str(), O_WRONLY | O_CLOEXEC);
	require(writeOnly >= 0);
	requireThrows<std::system_error>(
		[&] { (void)android::readIdentityDescriptor(writeOnly, file); },
		"a failed read was not the system's error");
	require(close(writeOnly) == 0);
	alarm(0);
}

/* Two starts of an installation with no identity file: the one that holds the
 * lock makes it, and the other reads what it made. */
void testTwoCreators(const fs::path &directory)
{
	const auto file = directory / "identity.json";
	std::atomic<bool> firstHolds{false};
	std::atomic<bool> secondTries{false};
	const auto scriptedBytes = [](std::uint8_t base) {
		return [base](std::span<std::uint8_t> out) {
			for (std::size_t index = 0; index < out.size(); ++index)
				out[index] = static_cast<std::uint8_t>(base + index);
		};
	};
	android::ResolvedIdentity first;
	android::ResolvedIdentity second;
	std::thread one{[&] {
		auto held = android::acquireInstallationLock(file);
		require(held.has_value());
		firstHolds = true;
		/* The first creator is slow: the second arrives while it works. */
		first = android::resolveIdentity(
			{.file = file,
			 .random = [&](std::span<std::uint8_t> out) {
				 while (!secondTries)
					 std::this_thread::yield();
				 std::this_thread::sleep_for(
					 std::chrono::milliseconds{300});
				 scriptedBytes(0x10)(out);
			 },
			 .lock = &*held});
	}};
	std::thread two{[&] {
		while (!firstHolds)
			std::this_thread::yield();
		secondTries = true;
		auto held = android::acquireInstallationLock(file);
		require(held.has_value());
		second = android::resolveIdentity(
			{.file = file, .random = scriptedBytes(0x80), .lock = &*held});
	}};
	one.join();
	two.join();
	require(first.outcome == android::IdentityOutcome::created,
		"the first creator did not make the identity");
	require(second.outcome == android::IdentityOutcome::kept,
		"the second creator made an identity of its own");
	require(first.identity == second.identity);
	require(android::readIdentityFile(file) == first.identity);

	/* The lock is waited for with a limit, and a lock of another installation
	 * is a defect. */
	{
		const auto held = android::acquireInstallationLock(file);
		require(held.has_value());
		try {
			(void)android::acquireInstallationLock(
				file, std::chrono::milliseconds{100});
			require(false, "a held installation was locked twice");
		} catch (const std::system_error &error) {
			require(error.code().value() == ETIMEDOUT);
		}
		const auto elsewhere = directory / "elsewhere";
		fs::create_directory(elsewhere);
		requireThrows<std::logic_error>([&] {
			(void)android::resolveIdentity(
				{.file = elsewhere / "identity.json", .lock = &*held});
		});
	}
	/* Released, it is free again; the file is never removed. */
	require(android::acquireInstallationLock(file).has_value());
	require(fs::exists(android::installationLockFile(file)));
	require(android::installationLockFile(file) == directory / "identity.lock");
}

/* Writers never share a temporary name, in one process or between processes:
 * nothing collides, nothing is left behind, and the file is always whole. */
void testWritersDoNotCollide(const fs::path &directory)
{
	const auto file = directory / "identity.json";
	std::atomic<bool> failed{false};
	const auto writer = [&](std::uint8_t base) {
		return [&, base] {
			for (int round = 0; round < 300 && !failed; ++round) {
				try {
					android::writeIdentityFile(
						file,
						{std::string{"serial"} + std::to_string(base) +
							 std::to_string(round % 10) + "xx",
						 android::MacAddress{0x02, base, 0, 0, 0,
								     static_cast<std::uint8_t>(round)}});
				} catch (...) {
					failed = true;
				}
			}
		};
	};
	std::thread one{writer(1)};
	std::thread two{writer(2)};
	one.join();
	two.join();
	require(!failed, "two writers collided");
	require(android::readIdentityFile(file).has_value());
	for (const auto &entry : fs::directory_iterator(directory))
		require(entry.path().filename() == "identity.json" ||
				entry.path().filename() == "identity.lock",
			"a writer left " + entry.path().filename().string());
}


/* A start's preparation of an installation: the lock is taken before the disk
 * is touched, the disk and the identity follow each other, and two starts of
 * one installation agree. */
void testPrepareInstallation(const fs::path &directory, const fs::path &fixture)
{
	const auto layout =
		android::readLayout(fixture / "release" / android::releaseLayout);
	const auto disk = directory / "data.img";
	const auto file = directory / "identity.json";

	/* A new installation: the disk and an identity. */
	auto first = android::prepareInstallation(layout, disk, 0, {.file = file});
	require(first.disk.change == android::DataDiskChange::created);
	require(first.identity.outcome == android::IdentityOutcome::created);
	require(fs::exists(disk) && android::readIdentityFile(file) == first.identity.identity);
	/* The next start finds both. */
	auto again = android::prepareInstallation(layout, disk, 0, {.file = file});
	require(again.disk.change == android::DataDiskChange::none);
	require(again.identity.outcome == android::IdentityOutcome::kept &&
		again.identity.identity == first.identity.identity);
	/* A larger disk keeps the identity. */
	const auto larger = layout.data.defaultGiB + 1U;
	require(larger <= layout.data.maximumGiB);
	auto grown = android::prepareInstallation(layout, disk, larger, {.file = file});
	require(grown.disk.change == android::DataDiskChange::grown &&
		grown.identity.outcome == android::IdentityOutcome::kept &&
		grown.identity.identity == first.identity.identity);
	/* An installation that has a disk and no file (one that predates the
	 * identity) gets one and keeps it. */
	fs::remove(file);
	auto lazily = android::prepareInstallation(layout, disk, 0, {.file = file});
	require(lazily.disk.change == android::DataDiskChange::none &&
		lazily.identity.outcome == android::IdentityOutcome::created);
	require(lazily.identity.identity != first.identity.identity);
	/* A disk made anew is a new installation, whatever file lies beside it. */
	fs::remove(disk);
	auto anew = android::prepareInstallation(layout, disk, 0, {.file = file});
	require(anew.disk.change == android::DataDiskChange::created &&
		anew.identity.outcome == android::IdentityOutcome::created &&
		anew.identity.identity != lazily.identity.identity);

	/* The lock comes before the disk: an installation that stays locked is
	 * refused before anything of its disk exists. */
	const auto busy = directory / "busy";
	fs::create_directory(busy);
	{
		const auto held = android::acquireInstallationLock(busy / "identity.json");
		require(held.has_value());
		try {
			(void)android::prepareInstallation(
				layout, busy / "data.img", 0,
				{.file = busy / "identity.json"},
				std::chrono::milliseconds{100});
			require(false, "a locked installation was prepared");
		} catch (const std::system_error &error) {
			require(error.code().value() == ETIMEDOUT);
		}
		require(!fs::exists(busy / "data.img"), "the disk was made before the lock was held");
		require(!fs::exists(busy / "identity.json"));
	}

	/* A start that states values has no file and takes no lock. */
	const auto stated = directory / "stated";
	fs::create_directory(stated);
	auto given = android::prepareInstallation(
		layout, stated / "data.img", 0,
		{.file = stated / "identity.json",
		 .stated = {"abcdef123456", std::nullopt}});
	require(given.disk.change == android::DataDiskChange::created &&
		given.identity.outcome == android::IdentityOutcome::stated);
	require(!fs::exists(stated / "identity.json") && !fs::exists(stated / "identity.lock"));
}

/* Two starts of one new installation at once: the disk is made once, and both
 * start with the identity that was made with it. */
void testTwoStartsOfOneInstallation(const fs::path &directory, const fs::path &fixture)
{
	const auto layout =
		android::readLayout(fixture / "release" / android::releaseLayout);
	for (int round = 0; round < 12; ++round) {
		const auto installation = directory / ("round-" + std::to_string(round));
		fs::create_directory(installation);
		android::PreparedInstallation one;
		android::PreparedInstallation two;
		std::atomic<bool> go{false};
		const auto start = [&](android::PreparedInstallation &result,
				       std::uint8_t base) {
			return [&, base] {
				while (!go)
					std::this_thread::yield();
				result = android::prepareInstallation(
					layout, installation / "data.img", 0,
					{.file = installation / "identity.json",
					 .random = [base](std::span<std::uint8_t> out) {
						 for (std::size_t index = 0; index < out.size(); ++index)
							 out[index] = static_cast<std::uint8_t>(base + index);
					 }});
			};
		};
		std::thread a{start(one, 0x10)};
		std::thread b{start(two, 0x80)};
		go = true;
		a.join();
		b.join();
		require(one.identity.identity == two.identity.identity,
			"two starts of one installation have different identities");
		require((one.disk.change == android::DataDiskChange::created) !=
				(two.disk.change == android::DataDiskChange::created),
			"the disk was not made exactly once");
		require(android::readIdentityFile(installation / "identity.json") ==
			one.identity.identity);
		require(one.identity.bluetooth && one.identity.bluetooth == two.identity.bluetooth,
			"two starts of one installation have different Bluetooth values");
		require(android::readBluetoothFile(installation / "identity.json.bluetooth",
						   *one.identity.identity.serial) ==
			one.identity.bluetooth);
	}
}

/* The names in `directory`, sorted. */
std::vector<std::string> namesIn(const fs::path &directory)
{
	std::vector<std::string> names;
	for (const auto &entry : fs::directory_iterator{directory})
		names.push_back(entry.path().filename().string());
	std::sort(names.begin(), names.end());
	return names;
}

/* The names in `directory` that belong to an installation's identity. */
std::vector<std::string> identityNamesIn(const fs::path &directory)
{
	auto names = namesIn(directory);
	std::erase_if(names, [](const std::string &name) { return !name.starts_with("identity"); });
	return names;
}

std::string replaced(std::string text, std::string_view from, std::string_view to)
{
	const auto at = text.find(from);
	require(at != std::string::npos, "the text to replace is not there");
	text.replace(at, from.size(), to);
	return text;
}

void testBluetoothFormat()
{
	using android::MacAddress;
	require(android::validBluetoothAddress(goodBluetoothAddress));
	require(android::validBluetoothAddress(MacAddress{0xfe, 0xff, 0xff, 0xff, 0xff, 0xff}));
	require(android::validBluetoothAddress(MacAddress{0x02, 0, 0, 0, 0, 1}));
	/* The user network's default and the router's addresses are no concern of
	 * a Bluetooth controller. */
	require(android::validBluetoothAddress(android::defaultEthernetMac));
	require(android::validBluetoothAddress(MacAddress{0x52, 0x55, 0x0a, 0x00, 0x02, 0x02}));
	require(!android::validBluetoothAddress(MacAddress{0x02, 0, 0, 0, 0, 0}));
	for (const std::uint8_t first : {0x00, 0x01, 0x03, 0x04, 0x07, 0xf1, 0xff})
		require(!android::validBluetoothAddress(MacAddress{first, 0xaa, 0xbb, 0xcc, 0xdd, 0xee}),
			"a Bluetooth address that is not locally administered unicast is taken");

	android::BluetoothSalt salt{};
	require(!android::validBluetoothSalt(salt), "an all-zero salt is taken");
	salt[31] = 1;
	require(android::validBluetoothSalt(salt));
	salt = {};
	salt[0] = 0x80;
	require(android::validBluetoothSalt(salt));

	const auto parsed = android::parseBluetoothSalt(goodSaltText);
	require(parsed && android::formatBluetoothSalt(*parsed) == goodSaltText);
	require((*parsed)[0] == 0x00 && (*parsed)[1] == 0x11 && (*parsed)[31] == 0x00 &&
		(*parsed)[16] == 0xff);
	std::string upper{goodSaltText};
	for (auto &character : upper)
		if (character >= 'a' && character <= 'f')
			character = static_cast<char>(character - 'a' + 'A');
	require(android::parseBluetoothSalt(upper) == parsed, "either case of the digits");
	for (const std::string &bad :
	     {std::string{}, std::string{goodSaltText.substr(1)},
	      std::string{goodSaltText} + "0", std::string{goodSaltText.substr(0, 32)},
	      std::string(64, 'g'), std::string(63, '0') + "x",
	      std::string{" "} + std::string{goodSaltText.substr(1)},
	      std::string{goodSaltText.substr(0, 62)} + "\n0"})
		require(!android::parseBluetoothSalt(bad), "a salt text is taken: " + bad);
	/* A valid text of zeros parses (it is a salt) and is then not valid. */
	const auto zero = android::parseBluetoothSalt(std::string(64, '0'));
	require(zero && !android::validBluetoothSalt(*zero));
}

/* Generated Bluetooth values have the shape the design fixes, and the bits
 * come from the source. */
void testBluetoothGeneration()
{
	/* The address from the first six bytes (the two low bits of the first are
	 * set: locally administered, unicast), the salt from the next 32. */
	std::vector<std::uint8_t> bytes{0xf1, 0xa1, 0xa2, 0xa3, 0xa4, 0xa5};
	for (std::uint8_t index = 0; index < 32; ++index)
		bytes.push_back(static_cast<std::uint8_t>(0x40 + index));
	auto made = android::generateBluetoothIdentity(scripted(bytes));
	require((made.address == android::MacAddress{0xf2, 0xa1, 0xa2, 0xa3, 0xa4, 0xa5}));
	require(made.salt[0] == 0x40 && made.salt[31] == 0x5f);

	/* An address of the platform's "no address" is asked for again, and so is
	 * a salt of zeros. */
	std::vector<std::uint8_t> again{0x02, 0, 0, 0, 0, 0, 0x0a, 9, 9, 9, 9, 9};
	for (int index = 0; index < 32; ++index)
		again.push_back(0);
	for (std::uint8_t index = 0; index < 32; ++index)
		again.push_back(static_cast<std::uint8_t>(index + 1));
	made = android::generateBluetoothIdentity(scripted(again));
	require((made.address == android::MacAddress{0x0a, 9, 9, 9, 9, 9}));
	require(made.salt[0] == 1 && made.salt[31] == 32);

	/* A source that never gives a usable address, or only zeros for the salt,
	 * is an error, not a loop. */
	requireThrows<std::runtime_error>([] {
		(void)android::generateBluetoothIdentity(scripted({0}));
	});
	auto onlyZeroSalt = [calls = 0](std::span<std::uint8_t> out) mutable {
		const bool salt = out.size() == 32U;
		for (std::size_t index = 0; index < out.size(); ++index)
			out[index] = salt ? 0 : static_cast<std::uint8_t>(index + 1 + calls);
		if (!salt)
			++calls;
	};
	requireThrows<std::runtime_error>(
		[&] { (void)android::generateBluetoothIdentity(onlyZeroSalt); });

	/* generateIdentity stays what it was: the serial number and the address of
	 * eth0, with no Bluetooth value among them. */
	const auto identity = android::generateIdentity(scripted({
		0x00, 0x11, 0x22, 0x33, 0xaa, 0xbb, 0xcc, 0xdd,
		0xff, 0x01, 0x02, 0x03, 0x04, 0x05}));
	require(identity.serial == "00112233aabbccdd");
	require((identity.ethernetMac == android::MacAddress{0xfe, 0x01, 0x02, 0x03, 0x04, 0x05}));

	/* With the system's source every value is well formed and no two of a
	 * thousand are alike (46 address bits, 256 salt bits). */
	std::set<std::string> addresses;
	std::set<std::string> salts;
	for (int index = 0; index < 1000; ++index) {
		const auto values = android::generateBluetoothIdentity(android::systemRandom);
		require(android::validBluetoothAddress(values.address));
		require((values.address[0] & 0x03U) == 0x02U);
		require(android::validBluetoothSalt(values.salt));
		addresses.insert(android::formatMac(values.address));
		salts.insert(android::formatBluetoothSalt(values.salt));
	}
	require(addresses.size() == 1000U && salts.size() == 1000U);
}

/* The Bluetooth file: its layout, and that anything that is not a valid file
 * made for the installation's serial number is absent, never an error. */
void testBluetoothFile(const fs::path &directory)
{
	const auto file = directory / "identity.json.bluetooth";
	const std::string serial{"0123456789abcdef"};
	require(android::bluetoothFile(directory / "identity.json") == file);
	/* The path comes from the identity file's own: another name has a Bluetooth
	 * file of its own beside it, and none is another's. */
	require(android::bluetoothFile(directory / "A.json") == directory / "A.json.bluetooth");
	require(android::bluetoothFile(directory / "B.json") == directory / "B.json.bluetooth");
	require(android::bluetoothFile(directory / "identity.json.bluetooth") ==
		directory / "identity.json.bluetooth.bluetooth");
	/* It starts with the identity file's name: what removes the identity by
	 * that prefix removes it. */
	require(file.filename().string().starts_with(android::identityFileName));
	require(!android::readBluetoothFile(file, serial));

	android::writeBluetoothFile(file, serial, goodBluetooth());
	require(readText(file) == goodBluetoothContent);
	struct stat details {};
	require(stat(file.c_str(), &details) == 0 && (details.st_mode & 0777U) == 0600U);
	require(android::readBluetoothFile(file, serial) == goodBluetooth());
	require(namesIn(directory) == std::vector<std::string>{"identity.json.bluetooth"},
		"a write left a file behind");
	/* Made for one serial number, absent for any other, exactly. */
	for (const std::string_view other :
	     {"fedcba9876543210", "0123456789ABCDEF", "0123456789abcde", "0123456789abcdef0", ""})
		require(!android::readBluetoothFile(file, other), "another serial number's file is used");

	/* Written again over itself, with the values and the serial it is given. */
	const android::BluetoothIdentity other{
		android::MacAddress{0x0e, 1, 2, 3, 4, 5},
		*android::parseBluetoothSalt(std::string(63, '0') + "1")};
	android::writeBluetoothFile(file, "fedcba9876543210", other);
	require(android::readBluetoothFile(file, "fedcba9876543210") == other);
	require(!android::readBluetoothFile(file, serial));
	android::writeBluetoothFile(file, serial, goodBluetooth());

	/* Values and a serial number that are no values are refused, and the file
	 * is not touched. */
	const auto zeroSalt = android::BluetoothIdentity{goodBluetoothAddress, {}};
	const auto noAddress = android::BluetoothIdentity{
		android::MacAddress{0x02, 0, 0, 0, 0, 0}, goodBluetooth().salt};
	const auto multicast = android::BluetoothIdentity{
		android::MacAddress{0x07, 1, 2, 3, 4, 5}, goodBluetooth().salt};
	for (const auto &values : {zeroSalt, noAddress, multicast})
		requireThrows<std::invalid_argument>(
			[&] { android::writeBluetoothFile(file, serial, values); });
	for (const std::string_view bad : {"", "unknown", "abc def", "abcde"})
		requireThrows<std::invalid_argument>(
			[&] { android::writeBluetoothFile(file, bad, goodBluetooth()); });
	require(readText(file) == goodBluetoothContent);
	require(namesIn(directory) == std::vector<std::string>{"identity.json.bluetooth"});

	/* Another order of the members and other spacing are read. */
	writeText(file,
		  "{\"serialno\":\"0123456789abcdef\",\"bluetooth_salt\":\"" +
			  std::string{goodSaltText} +
			  "\",\"schema\":1,\"bluetooth_address\":\"06:11:22:33:44:55\"}");
	require(android::readBluetoothFile(file, serial) == goodBluetooth());
	/* Either case of the digits. */
	writeText(file, replaced(replaced(std::string{goodBluetoothContent}, "06:11:22:33:44:55",
					  "06:11:22:33:44:5A"), "aabbcc", "AABBCC"));
	const auto uppercased = android::readBluetoothFile(file, serial);
	require(uppercased && uppercased->address[5] == 0x5a && uppercased->salt[10] == 0xaa && uppercased->salt[11] == 0xbb);

	/* Anything else is absent: damaged, of another schema or shape, or with
	 * values that are none. */
	const std::string good{goodBluetoothContent};
	const std::string zeros(64, '0');
	const std::vector<std::string> damaged{
		"", "{", "[]", "null", good.substr(0, good.size() - 3), good + "{}",
		good.substr(0, good.find('}')) + ",\n  \"extra\": 1\n}\n",
		replaced(good, "\"schema\": 1", "\"schema\": 2"),
		replaced(good, "\"schema\": 1", "\"schema\": 0"),
		replaced(good, "\"schema\": 1", "\"schema\": \"1\""),
		replaced(good, "  \"schema\": 1,\n", ""),
		replaced(good, "  \"bluetooth_salt\": \"" + std::string{goodSaltText} + "\",\n", ""),
		replaced(good, "\"bluetooth_address\"", "\"bluetooth_salt\""),
		replaced(good, "\"serialno\": \"0123456789abcdef\"", "\"serialno\": 123456"),
		replaced(good, "\"06:11:22:33:44:55\"", "5"),
		replaced(good, "06:11:22:33:44:55", "02:00:00:00:00:00"),
		replaced(good, "06:11:22:33:44:55", "07:11:22:33:44:55"),
		replaced(good, "06:11:22:33:44:55", "06:11:22:33:44"),
		replaced(good, "06:11:22:33:44:55", "06-11-22-33-44-55"),
		replaced(good, goodSaltText, zeros),
		replaced(good, goodSaltText, zeros.substr(1)),
		replaced(good, goodSaltText, std::string{goodSaltText} + "0"),
		replaced(good, goodSaltText, std::string(64, 'g')),
		replaced(good, "\"0011", "\"\\u0011"),
		good + std::string(5000, ' ')};
	for (const auto &text : damaged) {
		writeText(file, text);
		require(!android::readBluetoothFile(file, serial),
			"a file that is not a valid one was used: " + text.substr(0, 60));
	}

	/* A link, a directory and a pipe are not read through, and a pipe with no
	 * writer does not block. */
	fs::remove(file);
	writeText(directory / "target", good);
	fs::create_symlink(directory / "target", file);
	require(!android::readBluetoothFile(file, serial), "a link was read through");
	fs::remove(file);
	fs::create_directory(file);
	require(!android::readBluetoothFile(file, serial));
	fs::remove(file);
	require(mkfifo(file.c_str(), 0600) == 0);
	require(!android::readBluetoothFile(file, serial));
	fs::remove(file);

	/* A file that exists and cannot be read is the system's error: it is not
	 * a file to replace. */
	writeText(file, good);
	require(chmod(file.c_str(), 0) == 0);
	if (geteuid() != 0)
		requireThrows<std::system_error>(
			[&] { (void)android::readBluetoothFile(file, serial); });
	require(chmod(file.c_str(), 0600) == 0);
	require(android::readBluetoothFile(file, serial) == goodBluetooth());

	/* A write that cannot happen is the system's error and leaves nothing. */
	requireThrows<std::system_error>([&] {
		android::writeBluetoothFile(directory / "nowhere" / "identity.json.bluetooth",
					    serial, goodBluetooth());
	});
	require(namesIn(directory) ==
		(std::vector<std::string>{"identity.json.bluetooth", "target"}));
}

/* What a start does with the Bluetooth values, and that none of it changes the
 * identity file or the serial number and the address of eth0. */
void testBluetoothResolution(const fs::path &directory)
{
	using android::BluetoothOutcome;
	using android::IdentityOutcome;
	const auto file = directory / "identity.json";
	const auto sibling = directory / "identity.json.bluetooth";
	const android::InstallationIdentity existing{
		"0123456789abcdef", android::MacAddress{0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0xee}};
	const auto lockless = [&] {
		return std::vector<std::string>{"identity.json", "identity.json.bluetooth",
						"identity.lock"};
	};

	/* An installation of the build before: its identity file stays as it is,
	 * byte for byte, and the Bluetooth values come in a file of their own. */
	writeText(file, goodContent);
	const auto first = resolve({.file = file});
	require(first.outcome == IdentityOutcome::kept && first.identity == existing,
		"the identity of an existing installation changed");
	require(first.bluetoothOutcome == BluetoothOutcome::created && first.bluetooth);
	require(android::validBluetoothAddress(first.bluetooth->address) &&
		android::validBluetoothSalt(first.bluetooth->salt));
	require(readText(file) == goodContent, "the identity file was rewritten");
	require(android::readBluetoothFile(sibling, "0123456789abcdef") == first.bluetooth);
	require(identityNamesIn(directory) == lockless());
	struct stat details {};
	require(stat(sibling.c_str(), &details) == 0 && (details.st_mode & 0777U) == 0600U);

	/* The next starts keep both, and write neither. */
	const auto siblingBytes = readText(sibling);
	for (int index = 0; index < 3; ++index) {
		const auto again = resolve({.file = file});
		require(again.outcome == IdentityOutcome::kept && again.identity == existing);
		require(again.bluetoothOutcome == BluetoothOutcome::kept &&
			again.bluetooth == first.bluetooth);
		require(readText(file) == goodContent && readText(sibling) == siblingBytes);
	}

	/* A Bluetooth file made for another serial number, a damaged one and an
	 * absent one are made again; the identity is the file's all the same. */
	const std::vector<std::function<void()>> losses{
		[&] { writeText(sibling, replaced(std::string{goodBluetoothContent},
						 "0123456789abcdef", "fedcba9876543210")); },
		[&] { writeText(sibling, "{"); },
		[&] { fs::remove(sibling); },
		[&] { fs::remove(sibling); fs::create_directory(sibling); fs::remove(sibling); }};
	android::BluetoothIdentity previous = *first.bluetooth;
	for (const auto &lose : losses) {
		lose();
		const auto made = resolve({.file = file});
		require(made.outcome == IdentityOutcome::kept && made.identity == existing);
		require(made.bluetoothOutcome == BluetoothOutcome::created && made.bluetooth &&
			*made.bluetooth != previous);
		require(readText(file) == goodContent);
		require(android::readBluetoothFile(sibling, "0123456789abcdef") == made.bluetooth);
		require(identityNamesIn(directory) == lockless());
		previous = *made.bluetooth;
	}

	/* A start that states values touches neither file and has no Bluetooth
	 * values; a start with no file has none either. */
	fs::remove(sibling);
	const auto stated = resolve({.file = file, .stated = {"abcdef123456", std::nullopt}});
	require(stated.outcome == IdentityOutcome::stated && !stated.bluetooth &&
		stated.bluetoothOutcome == BluetoothOutcome::none);
	require(!fs::exists(sibling) && readText(file) == goodContent);
	const auto fixed = android::resolveIdentity({});
	require(fixed.outcome == IdentityOutcome::fixed && !fixed.bluetooth &&
		fixed.bluetoothOutcome == BluetoothOutcome::none);

	/* A new identity, whether the file is absent, is not valid or the data disk
	 * is new, has Bluetooth values of its own, written for it: those of the
	 * identity before are not carried over. */
	android::BluetoothIdentity before = previous;
	std::string identityBefore = goodContent.data();
	for (int how = 0; how < 3; ++how) {
		android::writeBluetoothFile(sibling, "0123456789abcdef", before);
		android::IdentityRequest request{.file = file};
		if (how == 0)
			fs::remove(file);
		else if (how == 1)
			writeText(file, "{\"schema\": 2}");
		else
			request.diskCreated = true;
		const auto made = resolve(request);
		require(made.outcome == (how == 1 ? IdentityOutcome::replaced : IdentityOutcome::created));
		require(made.identity.serial != "0123456789abcdef" && made.identity.serial &&
			made.identity.ethernetMac);
		require(android::readIdentityFile(file) == made.identity);
		require(made.bluetoothOutcome == BluetoothOutcome::created && made.bluetooth &&
			*made.bluetooth != before);
		require(android::readBluetoothFile(sibling, *made.identity.serial) == made.bluetooth);
		require(!android::readBluetoothFile(sibling, "0123456789abcdef"));
		/* The next start keeps what was made. */
		const auto next = resolve({.file = file});
		require(next.outcome == IdentityOutcome::kept && next.identity == made.identity &&
			next.bluetoothOutcome == BluetoothOutcome::kept &&
			next.bluetooth == made.bluetooth);
		before = *made.bluetooth;
		writeText(file, goodContent);
	}

	/* A random source that gives no Bluetooth values leaves the start without
	 * them, and the identity as it is. */
	fs::remove(sibling);
	const auto none = resolve({.file = file, .random = scripted({0})});
	require(none.outcome == IdentityOutcome::kept && none.identity == existing);
	require(none.bluetoothOutcome == BluetoothOutcome::none && !none.bluetooth);
	require(readText(file) == goodContent && !fs::exists(sibling));

	/* A Bluetooth file that cannot be written does not fail the start, and
	 * never touches the identity: this start has values it does not keep. */
	if (geteuid() != 0) {
		const auto locked = directory / "locked";
		fs::create_directory(locked);
		writeText(locked / "identity.json", goodContent);
		{
			const auto held = android::acquireInstallationLock(locked / "identity.json");
			require(held.has_value());
		}
		require(chmod(locked.c_str(), 0555) == 0);
		const auto unsaved = resolve({.file = locked / "identity.json"});
		require(chmod(locked.c_str(), 0755) == 0);
		require(unsaved.outcome == IdentityOutcome::kept && unsaved.identity == existing,
			"an unwritable Bluetooth file changed the identity");
		require(unsaved.bluetoothOutcome == BluetoothOutcome::unsaved && unsaved.bluetooth &&
			android::validBluetoothAddress(unsaved.bluetooth->address));
		require(readText(locked / "identity.json") == goodContent);
		require(namesIn(locked) ==
			(std::vector<std::string>{"identity.json", "identity.lock"}));
	}
	/* The same where the name is taken by a directory: the rename fails after
	 * the temporary file was written, and nothing is left. */
	fs::remove(sibling);
	fs::create_directory(sibling);
	const auto taken = resolve({.file = file});
	require(taken.outcome == IdentityOutcome::kept && taken.identity == existing &&
		taken.bluetoothOutcome == BluetoothOutcome::unsaved && taken.bluetooth);
	require(readText(file) == goodContent);
	require(identityNamesIn(directory) == lockless() && fs::is_directory(sibling));
	fs::remove(sibling);

	/* A Bluetooth file that exists and cannot be read is not replaced. */
	if (geteuid() != 0) {
		android::writeBluetoothFile(sibling, "0123456789abcdef", goodBluetooth());
		require(chmod(sibling.c_str(), 0) == 0);
		const auto unread = resolve({.file = file});
		require(chmod(sibling.c_str(), 0600) == 0);
		require(unread.outcome == IdentityOutcome::kept && unread.identity == existing &&
			unread.bluetoothOutcome == BluetoothOutcome::unsaved && unread.bluetooth &&
			*unread.bluetooth != goodBluetooth());
		require(readText(sibling) == goodBluetoothContent, "an unreadable file was replaced");
	}

	/* An identity that is not kept has no installation to bind values to: the
	 * start takes values it does not keep, and writes no Bluetooth file. */
	const auto nowhere = directory / "nowhere" / "identity.json";
	const auto nowhereStart = resolve({.file = nowhere});
	require(nowhereStart.outcome == IdentityOutcome::unsaved && nowhereStart.bluetooth &&
		nowhereStart.bluetoothOutcome == BluetoothOutcome::unsaved);
	require(!fs::exists(nowhere.parent_path()));
	const auto unlocked = directory / "unlocked";
	fs::create_directory(unlocked);
	writeText(unlocked / "identity.json", goodContent);
	const auto withoutLock = android::resolveIdentity({.file = unlocked / "identity.json"});
	require(withoutLock.outcome == IdentityOutcome::unsaved &&
		withoutLock.bluetoothOutcome == BluetoothOutcome::unsaved && withoutLock.bluetooth);
	require(namesIn(unlocked) == std::vector<std::string>{"identity.json"});
	writeText(file, goodContent);
	fs::remove(sibling);
	require(chmod(file.c_str(), 0) == 0);
	const auto unreadIdentity = resolve({.file = file});
	require(chmod(file.c_str(), 0600) == 0);
	require(unreadIdentity.outcome == IdentityOutcome::unsaved &&
		unreadIdentity.bluetoothOutcome == BluetoothOutcome::unsaved && unreadIdentity.bluetooth);
	require(!fs::exists(sibling) && readText(file) == goodContent);
}

/* A name at the Bluetooth file's path that the host did not make is not the
 * host's to replace: a link, a directory, a pipe, a file past the bound. The
 * start has values it does not keep, and the thing at the name, the identity
 * file and the directory are as they were. */
void testBluetoothNameThatIsNotTheHostsToReplace(const fs::path &directory)
{
	using android::BluetoothOutcome;
	using android::IdentityOutcome;
	const auto file = directory / "identity.json";
	const auto sibling = directory / "identity.json.bluetooth";
	const auto outside = directory / "outside.img";
	const std::string pattern(8192, 'x');

	/* The rule itself. */
	require(android::bluetoothFileMayBeWritten(sibling), "an absent name is the host's");
	writeText(sibling, std::string(4096, ' '));
	require(android::bluetoothFileMayBeWritten(sibling), "a file at the bound is the host's");
	writeText(sibling, std::string(4097, ' '));
	require(!android::bluetoothFileMayBeWritten(sibling), "a file past the bound is not");
	fs::remove(sibling);
	writeText(outside, "target");
	fs::create_symlink(outside, sibling);
	require(!android::bluetoothFileMayBeWritten(sibling), "a link is not");
	fs::remove(sibling);
	fs::create_symlink(directory / "nowhere", sibling);
	require(!android::bluetoothFileMayBeWritten(sibling), "a dangling link is not");
	fs::remove(sibling);
	fs::create_directory(sibling);
	require(!android::bluetoothFileMayBeWritten(sibling), "a directory is not");
	fs::remove(sibling);
	require(mkfifo(sibling.c_str(), 0600) == 0);
	require(!android::bluetoothFileMayBeWritten(sibling), "a pipe is not");
	fs::remove(sibling);

	/* A start that finds each of them. */
	const std::vector<std::pair<std::string, std::function<void()>>> cases{
		{"a valid file past the bound",
		 [&] { writeText(sibling, std::string{goodBluetoothContent} + std::string(5000, ' ')); }},
		{"a large disk image",
		 [&] {
			 writeText(sibling, "disk");
			 require(truncate(sibling.c_str(), 64 * 1024 * 1024) == 0);
		 }},
		{"a link to a file of the person's", [&] { fs::create_symlink(outside, sibling); }},
		{"a link to a valid Bluetooth file",
		 [&] {
			 writeText(outside, goodBluetoothContent);
			 fs::create_symlink(outside, sibling);
		 }},
		{"a dangling link", [&] { fs::create_symlink(directory / "nowhere", sibling); }},
		{"a directory", [&] { fs::create_directory(sibling); }},
		{"a pipe with no writer", [&] { require(mkfifo(sibling.c_str(), 0600) == 0); }},
	};
	for (const auto &[name, make] : cases) {
		std::error_code ignored;
		fs::remove_all(sibling, ignored);
		writeText(file, goodContent);
		const android::InstallationIdentity existing{
			"0123456789abcdef",
			android::MacAddress{0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0xee}};
		writeText(outside, "target");
		make();
		const auto type = fs::symlink_status(sibling).type();
		const bool regular = type == fs::file_type::regular;
		const auto size = regular ? fs::file_size(sibling) : std::uintmax_t{0};
		const auto bytes = regular && size <= 8192 ? readText(sibling) : std::string{};
		const auto target = fs::is_symlink(sibling) ? fs::read_symlink(sibling) : fs::path{};
		const auto outsideBefore = readText(outside);
		for (int start = 0; start < 2; ++start) {
			const auto resolved = resolve({.file = file});
			require(resolved.outcome == IdentityOutcome::kept && resolved.identity == existing,
				name + ": the identity changed");
			require(resolved.bluetoothOutcome == BluetoothOutcome::unsaved && resolved.bluetooth &&
					android::validBluetoothAddress(resolved.bluetooth->address) &&
					android::validBluetoothSalt(resolved.bluetooth->salt),
				name + ": the start has no usable values of its own");
			require(readText(file) == goodContent, name + ": the identity file changed");
			require(fs::symlink_status(sibling).type() == type, name + ": the name was replaced");
			if (regular) {
				require(fs::file_size(sibling) == size, name + ": the file changed size");
				require(size > 8192 || readText(sibling) == bytes, name + ": the file changed");
			}
			if (!target.empty())
				require(fs::read_symlink(sibling) == target, name + ": the link changed");
			require(readText(outside) == outsideBefore, name + ": a file behind the link was written");
			for (const auto &entry : fs::directory_iterator{directory})
				require(entry.path().filename().string().find(".tmp-") == std::string::npos,
					name + ": a temporary file was left");
		}
	}
}

/* The identity file and its Bluetooth file are never a disk of the start, and
 * two identity files in one directory have a Bluetooth file each. */
void testIdentityNamesNeverClashWithDisks(const fs::path &directory, const fs::path &fixture)
{
	const auto layout =
		android::readLayout(fixture / "release" / android::releaseLayout);
	const auto file = directory / "identity.json";
	const auto sibling = directory / "identity.json.bluetooth";

	/* The rule. */
	const std::vector<fs::path> nothing;
	android::rejectIdentityNameClash(file, nothing);
	android::rejectIdentityNameClash(file, std::vector<fs::path>{directory / "data.img", fs::path{}});
	fs::create_directory(directory / "sub");
	for (const fs::path &disk : {sibling, file, directory / "." / "identity.json.bluetooth",
				     directory / "sub" / ".." / "identity.json"}) {
		requireThrows<std::invalid_argument>([&] {
			android::rejectIdentityNameClash(file, std::vector<fs::path>{disk});
		});
	}
	/* A primary named as the lock, or as a disk. */
	requireThrows<std::invalid_argument>([&] {
		android::rejectIdentityNameClash(directory / "identity.lock", nothing);
	});
	/* A link or a hard link to a disk is the disk. */
	writeText(directory / "disk.img", "disk image");
	fs::create_symlink(directory / "disk.img", sibling);
	requireThrows<std::invalid_argument>([&] {
		android::rejectIdentityNameClash(file, std::vector<fs::path>{directory / "disk.img"});
	});
	fs::remove(sibling);
	fs::create_hard_link(directory / "disk.img", sibling);
	requireThrows<std::invalid_argument>([&] {
		android::rejectIdentityNameClash(file, std::vector<fs::path>{directory / "disk.img"});
	});
	fs::remove(sibling);
	fs::create_hard_link(directory / "disk.img", file);
	requireThrows<std::invalid_argument>([&] {
		android::rejectIdentityNameClash(file, std::vector<fs::path>{directory / "disk.img"});
	});
	fs::remove(file);

	/* A data disk named as the Bluetooth file is refused before anything is
	 * touched: a disk the person selected, 8 MiB here, keeps its size and
	 * content, and no lock, identity or Bluetooth file is made. */
	const auto chosen = directory / "chosen";
	fs::create_directory(chosen);
	const auto disk = chosen / "identity.json.bluetooth";
	writeText(disk, "a disk the person selected");
	require(truncate(disk.c_str(), 8 * 1024 * 1024) == 0);
	const auto diskBytes = readText(disk);
	requireThrows<std::invalid_argument>([&] {
		(void)android::prepareInstallation(layout, disk, 0, {.file = chosen / "identity.json"});
	});
	require(readText(disk) == diskBytes && fs::file_size(disk) == 8U * 1024U * 1024U,
		"a disk selected by name was replaced");
	require(namesIn(chosen) == std::vector<std::string>{"identity.json.bluetooth"},
		"a refused start left a file");
	/* The same for the data disk named as the identity file, for a system disk
	 * or root image named as either file, and for a primary named as the lock. */
	const auto asIdentity = directory / "as-identity";
	fs::create_directory(asIdentity);
	writeText(asIdentity / "identity.json", "a disk");
	requireThrows<std::invalid_argument>([&] {
		(void)android::prepareInstallation(layout, asIdentity / "identity.json", 0,
						   {.file = asIdentity / "identity.json"});
	});
	require(readText(asIdentity / "identity.json") == "a disk");
	const auto images = directory / "images";
	fs::create_directory(images);
	for (const char *name : {"identity.json", "identity.json.bluetooth"}) {
		writeText(images / name, "an image");
		requireThrows<std::invalid_argument>([&] {
			(void)android::prepareInstallation(
				layout, images / "data.img", 0,
				{.file = images / "identity.json", .images = {images / name}});
		});
		require(readText(images / name) == "an image" && !fs::exists(images / "data.img") &&
				!fs::exists(images / "identity.lock"),
			"a refused start touched the directory");
		fs::remove(images / name);
	}
	/* A start that states values has no file and so no name to clash. */
	const auto statedDirectory = directory / "stated";
	fs::create_directory(statedDirectory);
	const auto statedDisk = android::prepareInstallation(
		layout, statedDirectory / "identity.json.bluetooth", 0,
		{.file = statedDirectory / "identity.json", .stated = {"abcdef123456", std::nullopt}});
	require(statedDisk.identity.outcome == android::IdentityOutcome::stated);

	/* Two identity files in one directory: each has its own Bluetooth file, and
	 * starting A, B and A again leaves each as it was. */
	const auto pair = directory / "pair";
	fs::create_directory(pair);
	const auto startOf = [&](const char *name) {
		return resolve({.file = pair / name});
	};
	const auto a1 = startOf("A.json");
	const auto b1 = startOf("B.json");
	const auto a2 = startOf("A.json");
	const auto b2 = startOf("B.json");
	require(a1.bluetooth && b1.bluetooth && a1.bluetooth != b1.bluetooth && a1.identity != b1.identity);
	require(a2.bluetooth == a1.bluetooth && b2.bluetooth == b1.bluetooth &&
		a2.bluetoothOutcome == android::BluetoothOutcome::kept &&
		b2.bluetoothOutcome == android::BluetoothOutcome::kept,
		"two identity files in a directory rotate each other's Bluetooth values");
	require(android::readBluetoothFile(pair / "A.json.bluetooth", *a1.identity.serial) == a1.bluetooth);
	require(android::readBluetoothFile(pair / "B.json.bluetooth", *b1.identity.serial) == b1.bluetooth);
}

/* A valid primary identity file that stands at an installation's Bluetooth
 * file's name (another installation's, made by a start that the next rule now
 * refuses) is never replaced: the start has values it does not keep. */
void testAnotherInstallationsPrimaryIsNotReplaced(const fs::path &directory,
						  const fs::path &fixture)
{
	const auto layout =
		android::readLayout(fixture / "release" / android::releaseLayout);
	const android::InstallationIdentity other{
		"0123456789abcdef", android::MacAddress{0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0xee}};

	/* B's primary is A's Bluetooth file's name; A starts, in either state. */
	const auto standing = directory / "standing";
	fs::create_directory(standing);
	writeText(standing / "A.json.bluetooth", goodContent);
	require(android::readIdentityFile(standing / "A.json.bluetooth") == other);
	require(!android::bluetoothFileMayBeWritten(standing / "A.json.bluetooth"),
		"another installation's primary is the host's to replace");
	writeText(directory / "not-an-identity", "[1, 2]");
	require(android::bluetoothFileMayBeWritten(directory / "not-an-identity"),
		"a file that is no identity file is not the host's to replace");
	fs::remove(directory / "not-an-identity");
	for (const bool aExists : {false, true}) {
		if (aExists)
			require(fs::exists(standing / "A.json"));
		for (int start = 0; start < 2; ++start) {
			const auto a = android::prepareInstallation(
				layout, standing / "a-data.img", 0, {.file = standing / "A.json"});
			require(a.identity.bluetooth &&
					a.identity.bluetoothOutcome == android::BluetoothOutcome::unsaved,
				"A kept values at the name of another installation's primary");
			require(readText(standing / "A.json.bluetooth") == goodContent,
				"another installation's primary was replaced");
			require(android::readIdentityFile(standing / "A.json.bluetooth") == other);
		}
	}
	require(namesIn(standing) == std::vector<std::string>{"A.json", "A.json.bluetooth", "a-data.img",
							      "identity.lock"},
		"a start left or removed a file");

}

/* The primary of an installation is never named as a Bluetooth file: a start
 * whose identity file's name ends in `.bluetooth` is refused before anything is
 * touched, in either order of two installations that share a directory. */
void testAPrimaryNamedAsABluetoothFileIsRefused(const fs::path &directory, const fs::path &fixture)
{
	const auto layout =
		android::readLayout(fixture / "release" / android::releaseLayout);
	const std::vector<fs::path> nothing;
	for (const char *name : {"A.json.bluetooth", "identity.json.bluetooth", "x.bluetooth.bluetooth"}) {
		requireThrows<std::invalid_argument>([&] {
			android::rejectIdentityNameClash(directory / name, nothing);
		});
	}
	android::rejectIdentityNameClash(directory / "bluetooth", nothing);
	android::rejectIdentityNameClash(directory / "A.bluetooth.json", nothing);
	const auto refused = directory / "refused";
	fs::create_directory(refused);
	requireThrows<std::invalid_argument>([&] {
		(void)android::prepareInstallation(layout, refused / "data.img", 0,
						   {.file = refused / "A.json.bluetooth"});
	});
	require(namesIn(refused).empty(), "a refused start touched the directory");

	/* The other order: A has started, and B's primary is A's Bluetooth file. */
	const auto ordered = directory / "ordered";
	fs::create_directory(ordered);
	const auto a = android::prepareInstallation(layout, ordered / "a-data.img", 0,
						    {.file = ordered / "A.json"});
	require(a.identity.bluetoothOutcome == android::BluetoothOutcome::created);
	const auto bluetoothBytes = readText(ordered / "A.json.bluetooth");
	requireThrows<std::invalid_argument>([&] {
		(void)android::prepareInstallation(layout, ordered / "b-data.img", 0,
						   {.file = ordered / "A.json.bluetooth"});
	});
	require(readText(ordered / "A.json.bluetooth") == bluetoothBytes &&
			!fs::exists(ordered / "b-data.img"),
		"B's refused start changed A's Bluetooth file");
	const auto again = android::prepareInstallation(layout, ordered / "a-data.img", 0,
							{.file = ordered / "A.json"});
	require(again.identity.bluetoothOutcome == android::BluetoothOutcome::kept &&
		again.identity.bluetooth == a.identity.bluetooth);
}

/* Two names are one name when they lead to one place, whether or not the file
 * exists: a file that is not there yet reached through a link to its directory
 * is the same file as the one reached through the directory itself. */
void testAnAbsentFileThroughTwoDirectoryNames(const fs::path &directory, const fs::path &fixture)
{
	const auto layout =
		android::readLayout(fixture / "release" / android::releaseLayout);
	const auto real = directory / "real";
	const auto alias = directory / "alias";
	fs::create_directory(real);
	fs::create_directory_symlink(real, alias);

	/* The start: the data disk is the absent real/identity.json, the primary
	 * alias/identity.json. Nothing is made before the refusal. */
	requireThrows<std::invalid_argument>([&] {
		(void)android::prepareInstallation(layout, real / "identity.json", 0,
						   {.file = alias / "identity.json"});
	});
	require(namesIn(real).empty(), "a refused start made a disk or a file");
	/* The data disk through the alias, the primary through the directory. */
	requireThrows<std::invalid_argument>([&] {
		(void)android::prepareInstallation(layout, alias / "identity.json", 0,
						   {.file = real / "identity.json"});
	});
	require(namesIn(real).empty(), "a refused start made a disk or a file");

	/* The rule, for the identity file, its Bluetooth file and the images. */
	fs::create_directory(real / "sub");
	for (const auto &[file, image] : std::vector<std::pair<fs::path, fs::path>>{
		     {alias / "identity.json", real / "identity.json"},
		     {real / "identity.json", alias / "identity.json"},
		     {alias / "identity.json", real / "identity.json.bluetooth"},
		     {real / "identity.json", alias / "identity.json.bluetooth"},
		     {alias / "x.json", real / "x.json.bluetooth"},
		     {directory / "alias" / "sub" / ".." / "identity.json", real / "identity.json"},
		     {alias / "identity.json", directory / "real" / "." / "identity.json"}}) {
		requireThrows<std::invalid_argument>([&] {
			android::rejectIdentityNameClash(file, std::vector<fs::path>{image});
		});
	}
	/* The lock is a name too. */
	requireThrows<std::invalid_argument>([&] {
		android::rejectIdentityNameClash(alias / "identity.lock",
						 std::vector<fs::path>{real / "disk.img"});
	});

	/* Different files in the two directories stay different. */
	const auto elsewhere = directory / "elsewhere";
	fs::create_directory(elsewhere);
	android::rejectIdentityNameClash(alias / "identity.json",
					 std::vector<fs::path>{elsewhere / "identity.json", real / "data.img"});
	const auto started = android::prepareInstallation(layout, elsewhere / "data.img", 0,
							  {.file = alias / "identity.json"});
	require(started.identity.outcome == android::IdentityOutcome::created);
	require(fs::exists(real / "identity.json") && fs::exists(real / "identity.json.bluetooth") &&
		!fs::exists(elsewhere / "identity.json"));
}

/* A `..` behind a link is followed where the link leads, not folded away in the
 * name: with `plain/link` leading to `other/child`, `plain/link/../usable.img`
 * is `other/usable.img`, a file of its own beside `plain/usable.img`. */
void testADotDotBehindALinkIsNotFolded(const fs::path &directory, const fs::path &fixture)
{
	const auto layout =
		android::readLayout(fixture / "release" / android::releaseLayout);
	const auto plain = directory / "plain";
	const auto other = directory / "other";
	fs::create_directory(plain);
	fs::create_directories(other / "child");
	fs::create_directory_symlink(other / "child", plain / "link");
	const auto spelled = plain / "link" / ".." / "usable.img";
	const auto disk = plain / "usable.img";

	/* Distinct files: the rule accepts, and a start makes the disk where it
	 * stands and the identity where the kernel puts it. */
	android::rejectIdentityNameClash(spelled, std::vector<fs::path>{disk});
	android::rejectIdentityNameClash(disk, std::vector<fs::path>{spelled});
	android::rejectIdentityNameClash(spelled, std::vector<fs::path>{plain / "usable.img.bluetooth"});
	const auto started = android::prepareInstallation(layout, disk, 0, {.file = spelled});
	require(started.identity.outcome == android::IdentityOutcome::created &&
		started.identity.bluetoothOutcome == android::BluetoothOutcome::created);
	require(fs::exists(disk) && !fs::exists(plain / "usable.img.bluetooth") &&
			!fs::exists(plain / "identity.lock"),
		"the start wrote beside the disk");
	require(android::readIdentityFile(other / "usable.img") == started.identity.identity);
	require(fs::exists(other / "usable.img.bluetooth") && fs::exists(other / "identity.lock"));

	/* The same file reached the same way is still the same file. */
	requireThrows<std::invalid_argument>([&] {
		android::rejectIdentityNameClash(spelled, std::vector<fs::path>{other / "usable.img"});
	});
	requireThrows<std::invalid_argument>([&] {
		android::rejectIdentityNameClash(other / "usable.img", std::vector<fs::path>{spelled});
	});
	requireThrows<std::invalid_argument>([&] {
		android::rejectIdentityNameClash(spelled, std::vector<fs::path>{
								  other / "usable.img.bluetooth"});
	});
}

/* The reader of the build before the Bluetooth values, reduced to its rules:
 * the identity file holds exactly three members, a schema of 1, a serial
 * number and an address of eth0, all valid. The build never opens another file
 * of the installation. */
std::optional<android::InstallationIdentity> earlierBuildReads(const fs::path &file)
{
	if (!fs::exists(file))
		return std::nullopt;
	const auto text = readText(file);
	std::size_t members = 0;
	for (auto at = text.find("\":"); at != std::string::npos; at = text.find("\":", at + 1))
		++members;
	const auto valueOf = [&](std::string_view key) -> std::optional<std::string> {
		const auto at = text.find("\"" + std::string{key} + "\": ");
		if (at == std::string::npos)
			return std::nullopt;
		const auto begin = at + key.size() + 4U;
		if (text[begin] == '"')
			return text.substr(begin + 1U, text.find('"', begin + 1U) - begin - 1U);
		return text.substr(begin, text.find_first_of(",\n}", begin) - begin);
	};
	const auto schema = valueOf("schema");
	const auto serial = valueOf("serialno");
	const auto mac = valueOf("ethernet_mac");
	if (members != 3U || !schema || *schema != "1" || !serial || !mac)
		return std::nullopt;
	const auto address = android::parseMac(*mac);
	if (!android::validSerial(*serial) || !address || !android::validEthernetMac(*address))
		return std::nullopt;
	return android::InstallationIdentity{*serial, *address};
}

/* What the build before did at a start: it kept the identity it read, and
 * for a file it did not read it made a new identity over it. */
android::InstallationIdentity earlierBuildStarts(const fs::path &file)
{
	if (auto kept = earlierBuildReads(file))
		return *kept;
	const auto fresh = android::generateIdentity(android::systemRandom);
	android::writeIdentityFile(file, fresh);
	return fresh;
}

/* An installation that this build starts, the build before starts, and this
 * build starts again keeps its serial number and the address of eth0 (and its
 * Bluetooth values, which the earlier build does not know). */
void testEarlierBuildsInTheMiddle(const fs::path &directory)
{
	using android::BluetoothOutcome;
	using android::IdentityOutcome;
	const auto file = directory / "identity.json";
	const auto sibling = directory / "identity.json.bluetooth";

	/* The model of the earlier build reads what it wrote, and refuses a file
	 * with more members, as it did. */
	writeText(file, goodContent);
	require(earlierBuildReads(file) ==
		(android::InstallationIdentity{"0123456789abcdef",
					       android::MacAddress{0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0xee}}));
	writeText(file, replaced(replaced(std::string{goodContent}, "\"schema\": 1,", "\"schema\": 2,"),
				 "\"ethernet_mac\"",
				 "\"bluetooth_address\": \"06:11:22:33:44:55\",\n  \"ethernet_mac\""));
	require(!earlierBuildReads(file));
	fs::remove(file);

	/* New installation: this build, the earlier one, this one. */
	const auto made = resolve({.file = file});
	require(made.outcome == IdentityOutcome::created && made.bluetooth);
	const auto bytes = readText(file);
	require(earlierBuildReads(file) == made.identity,
		"the earlier build does not read the file this build wrote");
	require(earlierBuildStarts(file) == made.identity && readText(file) == bytes);
	const auto siblingBytes = readText(sibling);
	const auto later = resolve({.file = file});
	require(later.outcome == IdentityOutcome::kept && later.identity == made.identity);
	require(later.bluetoothOutcome == BluetoothOutcome::kept &&
		later.bluetooth == made.bluetooth);
	require(readText(file) == bytes && readText(sibling) == siblingBytes);

	/* An installation of the earlier build: this one, then the earlier one
	 * again, then this one. */
	writeText(file, goodContent);
	fs::remove(sibling);
	const auto upgraded = resolve({.file = file});
	require(upgraded.outcome == IdentityOutcome::kept && upgraded.bluetooth);
	const auto serial = *upgraded.identity.serial;
	require(earlierBuildStarts(file) == upgraded.identity && readText(file) == goodContent);
	const auto third = resolve({.file = file});
	require(third.identity == upgraded.identity && third.bluetooth == upgraded.bluetooth &&
		third.bluetoothOutcome == BluetoothOutcome::kept);

	/* An earlier build that makes a new identity over the file (it does for one
	 * it cannot read) ends the installation the Bluetooth file was made for:
	 * this build keeps the new identity and makes Bluetooth values for it. */
	android::writeIdentityFile(file, android::generateIdentity(android::systemRandom));
	const auto replacedByEarlier = android::readIdentityFile(file);
	require(replacedByEarlier && replacedByEarlier->serial != serial);
	const auto fourth = resolve({.file = file});
	require(fourth.outcome == IdentityOutcome::kept && fourth.identity == *replacedByEarlier);
	require(fourth.bluetoothOutcome == BluetoothOutcome::created && fourth.bluetooth &&
		fourth.bluetooth != third.bluetooth);
	require(android::readBluetoothFile(sibling, *fourth.identity.serial) == fourth.bluetooth);
}

/* Runs `body` in a child process that may write no file of more than `limit`
 * bytes (a write past it is cut short and then fails with EFBIG), and returns
 * the child's exit status. */
int inChildWithFileLimit(rlim_t limit, const std::function<int()> &body)
{
	const pid_t child = fork();
	require(child >= 0, "cannot fork");
	if (child == 0) {
		std::signal(SIGXFSZ, SIG_IGN);
		const rlimit bound{limit, limit};
		int status = 90;
		if (setrlimit(RLIMIT_FSIZE, &bound) == 0) {
			try {
				status = body();
			} catch (...) {
				status = 91;
			}
		}
		_exit(status);
	}
	int status = 0;
	require(waitpid(child, &status, 0) == child);
	require(WIFEXITED(status));
	return WEXITSTATUS(status);
}

/* A write of the Bluetooth file that is cut short part way leaves the identity
 * file byte for byte as it was, and the start usable. */
void testBluetoothWriteCutShort(const fs::path &directory)
{
	using android::BluetoothOutcome;
	using android::IdentityOutcome;
	const auto file = directory / "identity.json";
	writeText(file, goodContent);
	{
		/* The lock file exists, so the child's limit does not matter to it. */
		const auto held = android::acquireInstallationLock(file);
		require(held.has_value());
	}
	const auto status = inChildWithFileLimit(64, [&]() -> int {
		const auto held = android::acquireInstallationLock(file);
		if (!held)
			return 1;
		const auto resolved = android::resolveIdentity({.file = file, .lock = &*held});
		if (resolved.outcome != IdentityOutcome::kept ||
		    resolved.identity.serial != "0123456789abcdef")
			return 2;
		if (resolved.bluetoothOutcome != BluetoothOutcome::unsaved || !resolved.bluetooth ||
		    !android::validBluetoothAddress(resolved.bluetooth->address) ||
		    !android::validBluetoothSalt(resolved.bluetooth->salt))
			return 3;
		return 0;
	});
	require(status == 0, "the start did not go on after a cut-short write: " + std::to_string(status));
	require(readText(file) == goodContent, "a cut-short write changed the identity file");
	require(namesIn(directory) == (std::vector<std::string>{"identity.json", "identity.lock"}),
		"a cut-short write left a file behind");

	/* The same start without the limit makes the Bluetooth file. */
	const auto made = resolve({.file = file});
	require(made.outcome == IdentityOutcome::kept && made.bluetoothOutcome == BluetoothOutcome::created);
	require(readText(file) == goodContent);

	/* A limit that cuts the new identity's own write short is the existing
	 * case (an identity that is not kept), and no Bluetooth value is kept for
	 * it either. */
	fs::remove(file);
	fs::remove(directory / "identity.json.bluetooth");
	const auto cut = inChildWithFileLimit(64, [&]() -> int {
		const auto held = android::acquireInstallationLock(file);
		if (!held)
			return 1;
		const auto resolved = android::resolveIdentity({.file = file, .lock = &*held});
		return resolved.outcome == IdentityOutcome::unsaved &&
				       resolved.bluetoothOutcome == BluetoothOutcome::unsaved &&
				       resolved.bluetooth ? 0 : 2;
	});
	require(cut == 0);
	require(namesIn(directory) == std::vector<std::string>{"identity.lock"});
}

/* Two starts of one installation at once converge on one Bluetooth file. */
void testTwoStartsOfOneBluetoothFile(const fs::path &directory)
{
	using android::BluetoothOutcome;
	for (int round = 0; round < 12; ++round) {
		const auto installation = directory / ("round-" + std::to_string(round));
		fs::create_directory(installation);
		const auto file = installation / "identity.json";
		if (round % 2 == 0)
			writeText(file, goodContent);
		android::ResolvedIdentity one;
		android::ResolvedIdentity two;
		std::atomic<bool> go{false};
		const auto start = [&](android::ResolvedIdentity &result, std::uint8_t base) {
			return [&, base] {
				while (!go)
					std::this_thread::yield();
				auto held = android::acquireInstallationLock(file);
				require(held.has_value());
				result = android::resolveIdentity(
					{.file = file,
					 .random = [base](std::span<std::uint8_t> out) {
						 for (std::size_t index = 0; index < out.size(); ++index)
							 out[index] = static_cast<std::uint8_t>(base + index * 3U);
					 },
					 .lock = &*held});
			};
		};
		std::thread a{start(one, 0x10)};
		std::thread b{start(two, 0x80)};
		go = true;
		a.join();
		b.join();
		require(one.identity == two.identity, "two starts have different identities");
		require(one.bluetooth && one.bluetooth == two.bluetooth,
			"two starts have different Bluetooth values");
		require((one.bluetoothOutcome == BluetoothOutcome::created) !=
				(two.bluetoothOutcome == BluetoothOutcome::created),
			"the Bluetooth file was not made exactly once");
		require(one.bluetoothOutcome != BluetoothOutcome::unsaved &&
			two.bluetoothOutcome != BluetoothOutcome::unsaved);
		require(android::readBluetoothFile(android::bluetoothFile(file),
						   *one.identity.serial) == one.bluetooth);
		if (round % 2 == 0)
			require(readText(file) == goodContent);
		require(namesIn(installation) == (std::vector<std::string>{
							  "identity.json", "identity.json.bluetooth",
							  "identity.lock"}));
	}
}

/* One line of the cases that the tools' reader of a guest folder is tested
 * against too (tests/support/android/key_store_refusal_cases.txt). */
struct FolderCases {
	std::vector<std::pair<std::string, bool>> names;
	struct Record {
		std::string name;
		std::string bytes;
		bool recognised;
		/* A name beside the record that instance.json is a link to, with
		 * `bytes` in it when `hasTarget`; empty when instance.json is the
		 * record itself. */
		std::string linkTarget;
		bool hasTarget;
	};
	std::vector<Record> records;
};

std::string bytesOf(std::string_view text)
{
	if (!text.starts_with("hex:"))
		return std::string{text};
	text.remove_prefix(4);
	std::string bytes;
	for (std::size_t index = 0; index + 1U < text.size(); index += 2U)
		bytes.push_back(static_cast<char>(
			std::stoi(std::string{text.substr(index, 2U)}, nullptr, 16)));
	return bytes;
}

FolderCases readFolderCases(const fs::path &file)
{
	std::ifstream input(file, std::ios::binary);
	require(input.good());
	FolderCases cases;
	std::string line;
	while (std::getline(input, line)) {
		if (line.empty() || line.front() == '#')
			continue;
		const auto word = [&](std::size_t &at) {
			const auto end = line.find(' ', at);
			const auto text = line.substr(
				at, end == std::string::npos ? end : end - at);
			at = end == std::string::npos ? line.size() : end + 1U;
			return text;
		};
		std::size_t at = 0;
		const auto kind = word(at);
		if (kind == "name") {
			const auto name = word(at);
			const auto locked = word(at);
			require(locked == "yes" || locked == "no");
			cases.names.emplace_back(name, locked == "yes");
		} else if (kind == "record") {
			const auto name = word(at);
			(void)word(at);
			const auto launcher = word(at);
			require(launcher == "tools" || launcher == "unrecognised");
			cases.records.push_back({name, bytesOf(line.substr(at)),
						 launcher == "tools", {}, false});
		} else if (kind == "link") {
			const auto name = word(at);
			(void)word(at);
			const auto launcher = word(at);
			require(launcher == "tools" || launcher == "unrecognised");
			const auto target = word(at);
			require(!target.empty());
			cases.records.push_back({name, bytesOf(line.substr(at)),
						 launcher == "tools", target,
						 at < line.size()});
		} else {
			require(false);
		}
	}
	require(cases.names.size() > 5 && cases.records.size() > 20);
	return cases;
}

/* What a data disk's folder holds is told as facts: key store files by name
 * in any letter case, and the record as absent, of the tools' schemas, or
 * anything else. Nothing is written. */
void testGuestFolder(const fs::path &directory, const fs::path &casesFile)
{
	using Record = android::GuestFolder::Record;
	const auto folder = [&](const char *name,
				std::initializer_list<
					std::pair<std::string_view, std::string_view>> files) {
		const auto path = directory / name;
		fs::create_directory(path);
		for (const auto &[file, content] : files)
			writeText(path / file, content);
		return path / "data.img";
	};
	const auto listing = [](const fs::path &disk) {
		std::set<std::string> names;
		for (const auto &entry : fs::directory_iterator{disk.parent_path()})
			names.insert(entry.path().filename().string() + ":" +
				     std::to_string(entry.is_regular_file() ?
							    fs::file_size(entry.path()) :
							    0U));
		return names;
	};
	const auto cases = readFolderCases(casesFile);

	/* Not there, empty, and a guest of the tools: nothing is held. */
	{
		const auto absent = android::inspectGuestFolder(directory / "absent" / "data.img");
		require(!absent.keyStoreFile && absent.record == Record::absent);
		const auto empty = android::inspectGuestFolder(folder("empty", {}));
		require(!empty.keyStoreFile && empty.record == Record::absent);
		const auto tools = android::inspectGuestFolder(folder(
			"tools",
			{{"data.img", "x"},
			 {"identity.json", goodContent},
			 {"identity.json.bluetooth", goodBluetoothContent},
			 {"instance.json", "{\"schema\": 2, \"build\": 7}"},
			 {"snapshot-1.img", "x"}}));
		require(!tools.keyStoreFile && tools.record == Record::tools);
	}

	/* A file name is a key store file by the cases' own account, and nothing
	 * is written for the asking. */
	std::size_t index = 0;
	for (const auto &[name, locked] : cases.names) {
		const auto disk = folder(
			("named-" + std::to_string(index++)).c_str(),
			{{"data.img", "x"}, {name, "{}"}});
		const auto before = listing(disk);
		const auto held = android::inspectGuestFolder(disk);
		require(held.keyStoreFile == locked);
		require(held.record == Record::absent);
		require(listing(disk) == before);
	}
	/* Only that name, with nothing else beside it. */
	require(android::inspectGuestFolder(folder(
					    "only-tries", {{"keystore-tries.json", "{\"schema\": 1}"}}))
			.keyStoreFile);

	/* The record, by the cases' own account. */
	for (const auto &record : cases.records) {
		const auto disk = record.linkTarget.empty() ?
					  folder(("record-" + std::to_string(index++)).c_str(),
						 {{"data.img", "x"},
						  {"instance.json", record.bytes}}) :
					  folder(("link-" + std::to_string(index++)).c_str(),
						 {{"data.img", "x"}});
		if (!record.linkTarget.empty()) {
			if (record.hasTarget)
				writeText(disk.parent_path() / record.linkTarget,
					  record.bytes);
			fs::create_symlink(record.linkTarget,
					   disk.parent_path() / "instance.json");
		}
		const auto held = android::inspectGuestFolder(disk);
		require(!held.keyStoreFile);
		require(held.record ==
			(record.recognised ? Record::tools : Record::unrecognised));
	}

	/* A record past the bound, a directory and a pipe are no record of the
	 * tools, and nothing is made of what lies in them. */
	{
		std::string large = "{\"schema\": 1, \"pad\": \"";
		large.append(70U * 1024U, 'x');
		large += "\"}";
		require(android::inspectGuestFolder(
				folder("large", {{"instance.json", large}}))
				.record == Record::unrecognised);
		std::string bounded = "{\"schema\": 1, \"pad\": \"";
		bounded.append(60U * 1024U, 'x');
		bounded += "\"}";
		require(android::inspectGuestFolder(
				folder("bounded", {{"instance.json", bounded}}))
				.record == Record::tools);
		const auto disk = folder("directory", {});
		fs::create_directory(disk.parent_path() / "instance.json");
		require(android::inspectGuestFolder(disk).record == Record::unrecognised);
		const auto piped = folder("pipe", {});
		require(mkfifo((piped.parent_path() / "instance.json").c_str(), 0600) == 0);
		require(android::inspectGuestFolder(piped).record == Record::unrecognised);
		/* Even one that has a record in it for the reader. */
		const int writer = open((piped.parent_path() / "instance.json").c_str(),
					O_RDWR | O_NONBLOCK);
		require(writer >= 0);
		constexpr std::string_view record{"{\"schema\": 1}"};
		require(write(writer, record.data(), record.size()) ==
			static_cast<ssize_t>(record.size()));
		const auto held = android::inspectGuestFolder(piped).record;
		close(writer);
		require(held == Record::unrecognised);
	}
	/* A record that a link leads to is read as the tools read it (the cases'
	 * links). A link to nothing is an entry, so it is no absent record, and
	 * the one name that is not there at all is. */
	{
		const auto dangling = folder("dangling", {});
		fs::create_symlink("nowhere.json", dangling.parent_path() / "instance.json");
		require(android::inspectGuestFolder(dangling).record == Record::unrecognised);
		require(android::inspectGuestFolder(folder("no-entry", {{"data.img", "x"}})).record ==
			Record::absent);
	}
	/* A record that cannot be read is not one of the tools'. */
	{
		const auto disk = folder("unreadable-record", {{"instance.json", "{\"schema\": 1}"}});
		require(chmod((disk.parent_path() / "instance.json").c_str(), 0) == 0);
		const auto held = android::inspectGuestFolder(disk);
		require(chmod((disk.parent_path() / "instance.json").c_str(), 0600) == 0);
		if (geteuid() != 0)
			require(held.record == Record::unrecognised);
	}
	/* A folder that cannot be listed is an error, not a start. */
	{
		const auto disk = folder("unreadable", {});
		require(chmod(disk.parent_path().c_str(), 0) == 0);
		bool threw = false;
		try {
			(void)android::inspectGuestFolder(disk);
		} catch (const std::system_error &) {
			threw = true;
		}
		require(chmod(disk.parent_path().c_str(), 0700) == 0);
		require(threw);
	}
}

} // namespace

int main(int argc, char *argv[])
{
	if (argc != 3) {
		std::fprintf(stderr, "usage: %s FIXTURE_DIRECTORY FOLDER_CASES\n",
			     argv[0]);
		return 2;
	}
	const fs::path fixtureRoot{argv[1]};
	const uml::testing::ScratchSubdirectory scratch{
		"uml-android-identity-tests.XXXXXX"};
	const auto fresh = [&](const char *name) {
		const auto path = scratch.path() / name;
		fs::create_directory(path);
		return path;
	};
	testSerialFormat();
	testMacFormat();
	testGeneration();
	testFileRoundTrip(fresh("round-trip"));
	testInvalidFiles(fresh("invalid"));
	testResolution(fresh("resolution"));
	testReadSafety(fresh("read-safety"));
	testTwoCreators(fresh("two-creators"));
	testWritersDoNotCollide(fresh("writers"));
	testBluetoothFormat();
	testBluetoothGeneration();
	testBluetoothFile(fresh("bluetooth-file"));
	testBluetoothResolution(fresh("bluetooth-resolution"));
	testBluetoothNameThatIsNotTheHostsToReplace(fresh("bluetooth-foreign-name"));
	testIdentityNamesNeverClashWithDisks(fresh("identity-names"), fixtureRoot);
	testAnotherInstallationsPrimaryIsNotReplaced(fresh("identity-of-another"), fixtureRoot);
	testAPrimaryNamedAsABluetoothFileIsRefused(fresh("identity-bluetooth-name"), fixtureRoot);
	testAnAbsentFileThroughTwoDirectoryNames(fresh("identity-aliases"), fixtureRoot);
	testADotDotBehindALinkIsNotFolded(fresh("identity-dot-dot"), fixtureRoot);
	testEarlierBuildsInTheMiddle(fresh("earlier-builds"));
	testBluetoothWriteCutShort(fresh("bluetooth-cut-short"));
	testTwoStartsOfOneBluetoothFile(fresh("bluetooth-two-starts"));
	testPrepareInstallation(fresh("prepare"), fixtureRoot);
	testTwoStartsOfOneInstallation(fresh("two-starts"), fixtureRoot);
	testGuestFolder(fresh("guest-folder"), fs::path{argv[2]});
	return 0;
}
