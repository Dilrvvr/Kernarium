// SPDX-License-Identifier: GPL-2.0-or-later

#include "android_identity.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <stdexcept>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

namespace uml::android {
namespace {

constexpr std::string_view hexDigits{"0123456789abcdef"};
constexpr unsigned int identitySchema = 1;
/* The Bluetooth file has a schema of its own. */
constexpr unsigned int bluetoothSchema = 1;
/* No identity file is larger than this; a file that is, is not one. */
constexpr std::size_t maximumFileSize = 4096;
constexpr unsigned int generationAttempts = 64;

[[noreturn]] void failWith(int error, const std::string &what)
{
	throw std::system_error(error, std::generic_category(), what);
}

[[noreturn]] void invalid(const std::filesystem::path &file,
			  const char *reason)
{
	throw std::invalid_argument("the identity file " + file.string() +
				    " is not valid: " + reason);
}

int hexValue(char digit) noexcept
{
	if (digit >= '0' && digit <= '9')
		return digit - '0';
	if (digit >= 'a' && digit <= 'f')
		return digit - 'a' + 10;
	if (digit >= 'A' && digit <= 'F')
		return digit - 'A' + 10;
	return -1;
}

/* One member of the file's object: a string or a non-negative integer. */
struct Member {
	std::string key;
	bool isNumber = false;
	std::string text;
	unsigned long number = 0;
};

/* The JSON the identity file uses: one object of strings and non-negative
 * integers. Strings carry no escape and no control character. Anything else is
 * not an identity file. */
class FlatObjectParser final {
public:
	FlatObjectParser(std::string_view text, const std::filesystem::path &file)
		: text_(text), file_(file)
	{
	}

	std::vector<Member> parse()
	{
		std::vector<Member> members;
		skipSpace();
		expect('{');
		skipSpace();
		if (peek() == '}') {
			++cursor_;
		} else {
			for (;;) {
				Member member;
				skipSpace();
				member.key = parseString();
				skipSpace();
				expect(':');
				skipSpace();
				if (peek() == '"') {
					member.text = parseString();
				} else {
					member.isNumber = true;
					member.number = parseNumber();
				}
				members.push_back(std::move(member));
				skipSpace();
				if (peek() == ',') {
					++cursor_;
					continue;
				}
				expect('}');
				break;
			}
		}
		skipSpace();
		if (cursor_ != text_.size())
			invalid(file_, "it has content after the object");
		return members;
	}

private:
	char peek() const noexcept
	{
		return cursor_ < text_.size() ? text_[cursor_] : '\0';
	}

	void skipSpace() noexcept
	{
		while (cursor_ < text_.size() &&
		       (text_[cursor_] == ' ' || text_[cursor_] == '\n' ||
			text_[cursor_] == '\t' || text_[cursor_] == '\r'))
			++cursor_;
	}

	void expect(char token)
	{
		if (peek() != token)
			invalid(file_, "it is not the expected JSON object");
		++cursor_;
	}

	std::string parseString()
	{
		expect('"');
		std::string value;
		while (cursor_ < text_.size() && text_[cursor_] != '"') {
			const unsigned char character =
				static_cast<unsigned char>(text_[cursor_++]);
			if (character < 0x20 || character == '\\' ||
			    character >= 0x7f)
				invalid(file_, "a string holds an escape or a "
					       "character it never does");
			value.push_back(static_cast<char>(character));
		}
		expect('"');
		return value;
	}

	unsigned long parseNumber()
	{
		const auto begin = cursor_;
		while (cursor_ < text_.size() && text_[cursor_] >= '0' &&
		       text_[cursor_] <= '9')
			++cursor_;
		const auto digits = text_.substr(begin, cursor_ - begin);
		if (digits.empty() || digits.size() > 9 ||
		    (digits.size() > 1 && digits.front() == '0'))
			invalid(file_, "a number is not a plain integer");
		return std::strtoul(std::string{digits}.c_str(), nullptr, 10);
	}

	std::string_view text_;
	const std::filesystem::path &file_;
	std::size_t cursor_ = 0;
};

class Descriptor final {
public:
	/* Takes an open descriptor. */
	explicit Descriptor(int descriptor) noexcept : descriptor_(descriptor) {}
	Descriptor(const std::filesystem::path &path, int flags, mode_t mode = 0)
		: descriptor_(open(path.c_str(), flags | O_CLOEXEC, mode))
	{
		if (descriptor_ < 0)
			failWith(errno, "cannot open " + path.string());
	}
	~Descriptor()
	{
		if (descriptor_ >= 0)
			(void)close(descriptor_);
	}
	Descriptor(const Descriptor &) = delete;
	Descriptor &operator=(const Descriptor &) = delete;

	int get() const noexcept { return descriptor_; }

	void closeChecked(const std::string &what)
	{
		const int result = close(descriptor_);
		descriptor_ = -1;
		if (result != 0)
			failWith(errno, what);
	}

private:
	int descriptor_;
};

std::string serialFrom(std::span<const std::uint8_t> bytes)
{
	std::string serial;
	serial.reserve(bytes.size() * 2U);
	for (const auto byte : bytes) {
		serial.push_back(hexDigits[byte >> 4]);
		serial.push_back(hexDigits[byte & 0x0fU]);
	}
	return serial;
}

/* What the open file holds, read to the end, a byte past the bound: a file
 * that is not a regular file or is too large (also one that grew since fstat)
 * is not an identity file, one that was cut short is read as far as it goes
 * and is then not one either, and a read that fails is the system's error. */
std::string readBoundedFile(int descriptor, const std::filesystem::path &file)
{
	struct stat details {};
	if (fstat(descriptor, &details) != 0)
		failWith(errno, "cannot examine " + file.string());
	if (!S_ISREG(details.st_mode))
		invalid(file, "it is not a regular file");
	if (details.st_size < 0 ||
	    static_cast<std::uint64_t>(details.st_size) > maximumFileSize)
		invalid(file, "it is too large");
	std::string text;
	std::array<char, 512> chunk{};
	for (;;) {
		const auto count = read(descriptor, chunk.data(), chunk.size());
		if (count < 0 && errno == EINTR)
			continue;
		if (count < 0)
			failWith(errno, "cannot read " + file.string());
		if (count == 0)
			break;
		text.append(chunk.data(), static_cast<std::size_t>(count));
		if (text.size() > maximumFileSize)
			invalid(file, "it is too large");
	}
	return text;
}

/* `content` as the file `file`, in a name of its own beside it: written,
 * flushed, closed and renamed over it, so the file is the old content or the
 * new and never a part of either. A name that is left behind by a crash still
 * starts with the file's name. */
void replaceFile(const std::filesystem::path &file, const std::string &content)
{
	/* A name of its own: no other writer, in this process or another, shares
	 * it, and a leftover of a crash still starts with the file's name. */
	std::array<std::uint8_t, 4> unique{};
	systemRandom(unique);
	const auto temporary = file.parent_path() /
		(file.filename().string() + ".tmp-" + std::to_string(getpid()) +
		 "-" + serialFrom(unique));
	try {
		Descriptor descriptor{temporary, O_WRONLY | O_CREAT | O_EXCL,
				      0600};
		std::size_t done = 0;
		while (done < content.size()) {
			const auto count = write(descriptor.get(),
						 content.data() + done,
						 content.size() - done);
			if (count < 0 && errno == EINTR)
				continue;
			if (count <= 0)
				failWith(count < 0 ? errno : EIO,
					 "cannot write " + temporary.string());
			done += static_cast<std::size_t>(count);
		}
		if (fsync(descriptor.get()) != 0)
			failWith(errno, "cannot flush " + temporary.string());
		descriptor.closeChecked("cannot close " + temporary.string());
		if (rename(temporary.c_str(), file.c_str()) != 0)
			failWith(errno, "cannot replace " + file.string());
	} catch (...) {
		(void)unlink(temporary.c_str());
		throw;
	}
}

std::string render(const InstallationIdentity &identity)
{
	return "{\n  \"ethernet_mac\": \"" + formatMac(*identity.ethernetMac) +
	       "\",\n  \"schema\": " + std::to_string(identitySchema) +
	       ",\n  \"serialno\": \"" + *identity.serial + "\"\n}\n";
}

std::string renderBluetooth(std::string_view serial,
			    const BluetoothIdentity &values)
{
	return "{\n  \"bluetooth_address\": \"" + formatMac(values.address) +
	       "\",\n  \"bluetooth_salt\": \"" +
	       formatBluetoothSalt(values.salt) + "\",\n  \"schema\": " +
	       std::to_string(bluetoothSchema) + ",\n  \"serialno\": \"" +
	       std::string{serial} + "\"\n}\n";
}

} // namespace

std::filesystem::path identityFile(const std::filesystem::path &dataDisk)
{
	return dataDisk.parent_path() / identityFileName;
}

std::filesystem::path bluetoothFile(const std::filesystem::path &identity)
{
	return identity.parent_path() /
	       (identity.filename().string() + std::string{bluetoothFileSuffix});
}

bool bluetoothFileMayBeWritten(const std::filesystem::path &file)
{
	struct stat details {};
	if (lstat(file.c_str(), &details) != 0)
		return errno == ENOENT;
	if (!S_ISREG(details.st_mode) || details.st_size < 0 ||
	    static_cast<std::uint64_t>(details.st_size) > maximumFileSize)
		return false;
	/* A valid identity file is another installation's primary, which the name
	 * of this one's Bluetooth file happens to be. */
	try {
		return !readIdentityFile(file).has_value();
	} catch (const std::invalid_argument &) {
		return true;
	} catch (const std::system_error &) {
		return false;
	}
}

namespace {

/* No record of the tools is larger than this; a larger file is not looked at. */
constexpr std::size_t maximumStateSize = 64U * 1024U;

bool isKeyStoreName(std::string_view name)
{
	std::string lowered{name};
	std::transform(lowered.begin(), lowered.end(), lowered.begin(),
		       [](char letter) {
			       return letter >= 'A' && letter <= 'Z' ?
					      static_cast<char>(letter + ('a' - 'A')) :
					      letter;
		       });
	return lowered == keyStoreIndexFileName ||
	       lowered.starts_with(keyStoreFilePrefix);
}

bool isJsonSpace(char letter) noexcept
{
	return letter == ' ' || letter == '\t' || letter == '\n' ||
	       letter == '\r';
}

/* Whether the JSON object `text` has exactly one top-level member `schema`,
 * whose value is written as the integer 1 or 2. This is a scan, not a parser,
 * and it errs towards no: the text must be one object followed by nothing but
 * space, a member name is compared as it is written, so a name with an escape
 * is doubtful, and so is a second `schema`. Strings and nested values are
 * walked past. */
bool declaresToolsSchema(std::string_view text) noexcept
{
	std::size_t at = 0;
	while (at < text.size() && isJsonSpace(text[at]))
		++at;
	if (at >= text.size() || text[at] != '{')
		return false;
	int depth = 0;
	bool found = false;
	for (; at < text.size(); ++at) {
		const char letter = text[at];
		if (letter == '{' || letter == '[') {
			++depth;
			continue;
		}
		if (letter == '}' || letter == ']') {
			if (--depth > 0)
				continue;
			for (++at; at < text.size(); ++at)
				if (!isJsonSpace(text[at]))
					return false;
			return found;
		}
		if (letter != '"')
			continue;
		const std::size_t begin = ++at;
		bool escaped = false;
		while (at < text.size() && text[at] != '"') {
			escaped = escaped || text[at] == '\\';
			at += text[at] == '\\' ? 2U : 1U;
		}
		if (at >= text.size())
			return false;
		/* A member name is the only string that a colon follows. */
		std::size_t after = at + 1U;
		while (after < text.size() && isJsonSpace(text[after]))
			++after;
		if (depth != 1 || after >= text.size() || text[after] != ':')
			continue;
		if (escaped)
			return false;
		if (text.substr(begin, at - begin) != "schema")
			continue;
		if (found)
			return false;
		++after;
		while (after < text.size() && isJsonSpace(text[after]))
			++after;
		const std::size_t token = after;
		while (after < text.size() && !isJsonSpace(text[after]) &&
		       text[after] != ',' && text[after] != '}')
			++after;
		const auto value = text.substr(token, after - token);
		if (value != "1" && value != "2")
			return false;
		found = true;
		at = after - 1U;
	}
	return false;
}

/* What the tools' record beside the disk is: nothing when there is no entry
 * for it, and nothing known when it is there and is too large, is no regular
 * file, leads nowhere or cannot be read. */
GuestFolder::Record readRecord(const std::filesystem::path &file)
{
	/* A pipe with no writer does not block (O_NONBLOCK) and is no regular
	 * file; a link is followed, as the tools follow it. */
	const int descriptor =
		open(file.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
	if (descriptor < 0) {
		/* A name that leads nowhere is absent only where there is no
		 * entry for it: a link to nothing is an entry whose record is
		 * somewhere that cannot be looked at. */
		struct stat entry {};
		if (lstat(file.c_str(), &entry) == 0)
			return GuestFolder::Record::unrecognised;
		return errno == ENOENT || errno == ENOTDIR ?
			       GuestFolder::Record::absent :
			       GuestFolder::Record::unrecognised;
	}
	Descriptor guard{descriptor};
	struct stat details {};
	if (fstat(descriptor, &details) != 0 || !S_ISREG(details.st_mode))
		return GuestFolder::Record::unrecognised;
	std::string text;
	std::array<char, 512> chunk{};
	for (;;) {
		const auto count = read(descriptor, chunk.data(), chunk.size());
		if (count < 0 && errno == EINTR)
			continue;
		if (count < 0)
			return GuestFolder::Record::unrecognised;
		if (count == 0)
			return declaresToolsSchema(text) ?
				       GuestFolder::Record::tools :
				       GuestFolder::Record::unrecognised;
		text.append(chunk.data(), static_cast<std::size_t>(count));
		if (text.size() > maximumStateSize)
			return GuestFolder::Record::unrecognised;
	}
}

} // namespace

GuestFolder inspectGuestFolder(const std::filesystem::path &dataDisk)
{
	const auto folder = dataDisk.has_parent_path() ?
				    dataDisk.parent_path() :
				    std::filesystem::path{"."};
	std::error_code error;
	std::filesystem::directory_iterator entry{folder, error};
	const std::filesystem::directory_iterator end;
	if (error == std::errc::no_such_file_or_directory ||
	    error == std::errc::not_a_directory)
		return {};
	GuestFolder result;
	/* A listing that fails, at the first entry or later, ends the loop with
	 * its error. */
	for (; entry != end; entry.increment(error))
		result.keyStoreFile =
			result.keyStoreFile ||
			isKeyStoreName(entry->path().filename().string());
	if (error)
		failWith(error.value(), "cannot list " + folder.string());
	result.record = readRecord(folder / stateFileName);
	return result;
}

namespace {

/* Where `name` leads as the kernel resolves it now: its directory through
 * links and `..` (a part of the path that does not exist yet stays as it is),
 * then its own name. Two names of a file that is not there yet are one name
 * when their directories are one, and a `..` behind a link is not folded away
 * before the link is followed. */
std::filesystem::path resolvedLocation(const std::filesystem::path &name)
{
	std::error_code error;
	const auto absolute = std::filesystem::absolute(name, error);
	if (error)
		return name.lexically_normal();
	const auto leaf = absolute.filename();
	const bool named = !leaf.empty() && leaf != "." && leaf != "..";
	const auto directory = std::filesystem::weakly_canonical(
		named ? absolute.parent_path() : absolute, error);
	if (error)
		return absolute.lexically_normal();
	return named ? directory / leaf : directory;
}

/* Whether two names are one file: they lead to the same place, or reach the
 * same file now (a link or a hard link to it). */
bool sameFile(const std::filesystem::path &left,
	      const std::filesystem::path &right)
{
	if (resolvedLocation(left) == resolvedLocation(right))
		return true;
	std::error_code error;
	const bool same = std::filesystem::equivalent(left, right, error);
	return !error && same;
}

} // namespace

void rejectIdentityNameClash(const std::filesystem::path &identity,
			     std::span<const std::filesystem::path> images)
{
	/* The Bluetooth file of one installation is the name of no other's
	 * identity file. */
	if (identity.filename().string().ends_with(bluetoothFileSuffix))
		throw std::invalid_argument(
			"an identity file's name may not end in " +
			std::string{bluetoothFileSuffix} +
			", which names a Bluetooth file");
	const auto sibling = bluetoothFile(identity);
	const auto lock = installationLockFile(identity);
	const auto refuse = [] {
		throw std::invalid_argument(
			"the identity file and its Bluetooth file may be none of "
			"the disks and boot images of the start, and not one "
			"another or the installation's lock file");
	};
	if (sameFile(identity, sibling) || sameFile(identity, lock) ||
	    sameFile(sibling, lock))
		refuse();
	for (const auto &image : images)
		if (!image.empty() &&
		    (sameFile(identity, image) || sameFile(sibling, image)))
			refuse();
}

bool validSerial(std::string_view serial) noexcept
{
	if (serial.size() < 6U || serial.size() > 20U)
		return false;
	for (const char character : serial) {
		const bool digit = character >= '0' && character <= '9';
		const bool letter = (character >= 'a' && character <= 'z') ||
				    (character >= 'A' && character <= 'Z');
		if (!digit && !letter)
			return false;
	}
	constexpr std::string_view none{"unknown"};
	return !std::ranges::equal(serial, none, [](char left, char right) {
		return (left >= 'A' && left <= 'Z' ? left - 'A' + 'a' : left) ==
		       right;
	});
}

bool validEthernetMac(const MacAddress &mac) noexcept
{
	constexpr MacAddress none{0x02, 0x00, 0x00, 0x00, 0x00, 0x00};
	return (mac[0] & 0x03U) == 0x02U && mac != none &&
	       mac != defaultEthernetMac && mac != legacyWifiMac &&
	       !std::equal(routerMacPrefix.begin(), routerMacPrefix.end(),
			   mac.begin());
}

bool validBluetoothAddress(const MacAddress &mac) noexcept
{
	constexpr MacAddress none{0x02, 0x00, 0x00, 0x00, 0x00, 0x00};
	return (mac[0] & 0x03U) == 0x02U && mac != none;
}

bool validBluetoothSalt(const BluetoothSalt &salt) noexcept
{
	return std::ranges::any_of(salt,
				   [](std::uint8_t byte) { return byte != 0; });
}

std::string formatBluetoothSalt(const BluetoothSalt &salt)
{
	return serialFrom(salt);
}

std::optional<BluetoothSalt> parseBluetoothSalt(std::string_view text) noexcept
{
	BluetoothSalt salt{};
	if (text.size() != salt.size() * 2U)
		return std::nullopt;
	for (std::size_t index = 0; index < salt.size(); ++index) {
		const int high = hexValue(text[index * 2U]);
		const int low = hexValue(text[index * 2U + 1U]);
		if (high < 0 || low < 0)
			return std::nullopt;
		salt[index] = static_cast<std::uint8_t>(high << 4 | low);
	}
	return salt;
}

std::string formatMac(const MacAddress &mac)
{
	std::string text;
	text.reserve(17);
	for (std::size_t index = 0; index < mac.size(); ++index) {
		if (index != 0)
			text.push_back(':');
		text.push_back(hexDigits[mac[index] >> 4]);
		text.push_back(hexDigits[mac[index] & 0x0fU]);
	}
	return text;
}

std::optional<MacAddress> parseMac(std::string_view text) noexcept
{
	if (text.size() != 17U)
		return std::nullopt;
	MacAddress mac{};
	for (std::size_t index = 0; index < mac.size(); ++index) {
		const auto offset = index * 3U;
		if (index != 0 && text[offset - 1U] != ':')
			return std::nullopt;
		const int high = hexValue(text[offset]);
		const int low = hexValue(text[offset + 1U]);
		if (high < 0 || low < 0)
			return std::nullopt;
		mac[index] = static_cast<std::uint8_t>(high << 4 | low);
	}
	return mac;
}

void systemRandom(std::span<std::uint8_t> bytes)
{
	arc4random_buf(bytes.data(), bytes.size());
}

InstallationIdentity generateIdentity(const RandomFill &random)
{
	for (unsigned int attempt = 0; attempt < generationAttempts; ++attempt) {
		std::array<std::uint8_t, 8> serial{};
		MacAddress mac{};
		random(serial);
		random(mac);
		/* Locally administered, unicast: the other 46 bits are random. */
		mac[0] = static_cast<std::uint8_t>((mac[0] & 0xfcU) | 0x02U);
		if (validEthernetMac(mac))
			return {serialFrom(serial), mac};
	}
	throw std::runtime_error(
		"the random source gave no usable installation identity");
}

BluetoothIdentity generateBluetoothIdentity(const RandomFill &random)
{
	for (unsigned int attempt = 0; attempt < generationAttempts; ++attempt) {
		MacAddress address{};
		random(address);
		/* Locally administered, unicast: the other 46 bits are random. */
		address[0] = static_cast<std::uint8_t>((address[0] & 0xfcU) | 0x02U);
		if (!validBluetoothAddress(address))
			continue;
		for (unsigned int again = 0; again < generationAttempts; ++again) {
			BluetoothSalt salt{};
			random(salt);
			if (validBluetoothSalt(salt))
				return {address, salt};
		}
		break;
	}
	throw std::runtime_error(
		"the random source gave no usable Bluetooth identity");
}

std::optional<InstallationIdentity> readIdentityFile(
	const std::filesystem::path &file)
{
	/* One open, and everything after it is about that open file: a name that
	 * is replaced by a link or a pipe between a check and the read is never
	 * looked through (O_NOFOLLOW), and a pipe with no writer does not block
	 * (O_NONBLOCK). */
	const int descriptor = open(
		file.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
	if (descriptor < 0) {
		if (errno == ENOENT)
			return std::nullopt;
		if (errno == ELOOP)
			invalid(file, "it is a symbolic link");
		failWith(errno, "cannot open " + file.string());
	}
	Descriptor guard{descriptor};
	return readIdentityDescriptor(descriptor, file);
}

InstallationIdentity readIdentityDescriptor(
	int descriptor, const std::filesystem::path &file)
{
	const auto text = readBoundedFile(descriptor, file);
	const auto members = FlatObjectParser{text, file}.parse();
	if (members.size() != 3U)
		invalid(file, "it has other members than schema, serialno and "
			      "ethernet_mac");
	const Member *schema = nullptr;
	const Member *serial = nullptr;
	const Member *mac = nullptr;
	for (const auto &member : members) {
		const Member **slot = member.key == "schema" ? &schema :
				      member.key == "serialno" ? &serial :
				      member.key == "ethernet_mac" ? &mac :
								     nullptr;
		if (slot == nullptr || *slot != nullptr)
			invalid(file, "it has an unknown or repeated member");
		*slot = &member;
	}
	if (schema == nullptr || !schema->isNumber ||
	    schema->number != identitySchema)
		invalid(file, "its schema is not 1");
	if (serial == nullptr || serial->isNumber || !validSerial(serial->text))
		invalid(file, "its serial number is not valid");
	std::optional<MacAddress> address;
	if (mac != nullptr && !mac->isNumber)
		address = parseMac(mac->text);
	if (!address || !validEthernetMac(*address))
		invalid(file, "its ethernet address is not valid");
	return InstallationIdentity{serial->text, *address};
}

void writeIdentityFile(const std::filesystem::path &file,
		       const InstallationIdentity &identity)
{
	if (!identity.serial || !validSerial(*identity.serial) ||
	    !identity.ethernetMac || !validEthernetMac(*identity.ethernetMac))
		throw std::invalid_argument(
			"an identity file holds a valid serial number and "
			"ethernet address");
	replaceFile(file, render(identity));
}

std::optional<BluetoothIdentity> readBluetoothFile(
	const std::filesystem::path &file, std::string_view serial)
{
	const int descriptor = open(
		file.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
	if (descriptor < 0) {
		/* A link is not followed, so a name that is one is not a file of
		 * ours: it is replaced like any damaged file. */
		if (errno == ENOENT || errno == ELOOP)
			return std::nullopt;
		failWith(errno, "cannot open " + file.string());
	}
	Descriptor guard{descriptor};
	std::vector<Member> members;
	try {
		const auto text = readBoundedFile(descriptor, file);
		members = FlatObjectParser{text, file}.parse();
	} catch (const std::invalid_argument &) {
		return std::nullopt;
	}
	const Member *schema = nullptr;
	const Member *owner = nullptr;
	const Member *address = nullptr;
	const Member *salt = nullptr;
	for (const auto &member : members) {
		const Member **slot =
			member.key == "schema" ? &schema :
			member.key == "serialno" ? &owner :
			member.key == "bluetooth_address" ? &address :
			member.key == "bluetooth_salt" ? &salt :
							 nullptr;
		if (slot == nullptr || *slot != nullptr)
			return std::nullopt;
		*slot = &member;
	}
	if (members.size() != 4U || schema == nullptr || !schema->isNumber ||
	    schema->number != bluetoothSchema || owner == nullptr ||
	    owner->isNumber || owner->text != serial || address == nullptr ||
	    address->isNumber || salt == nullptr || salt->isNumber)
		return std::nullopt;
	const auto parsedAddress = parseMac(address->text);
	const auto parsedSalt = parseBluetoothSalt(salt->text);
	if (!parsedAddress || !validBluetoothAddress(*parsedAddress) ||
	    !parsedSalt || !validBluetoothSalt(*parsedSalt))
		return std::nullopt;
	return BluetoothIdentity{*parsedAddress, *parsedSalt};
}

void writeBluetoothFile(const std::filesystem::path &file,
			std::string_view serial, const BluetoothIdentity &values)
{
	if (!validSerial(serial) || !validBluetoothAddress(values.address) ||
	    !validBluetoothSalt(values.salt))
		throw std::invalid_argument(
			"a Bluetooth file holds a valid serial number and a "
			"valid Bluetooth address and salt");
	replaceFile(file, renderBluetooth(serial, values));
}

namespace {

/* The identity of the start, from the identity file alone. */
ResolvedIdentity resolveIdentityFile(const IdentityRequest &request)
{
	if (request.stated.serial || request.stated.ethernetMac)
		return {request.stated, IdentityOutcome::stated};
	if (request.file.empty())
		return {};
	if (request.lock == nullptr)
		return {generateIdentity(request.random),
			IdentityOutcome::unsaved};
	if (request.lock->file() != installationLockFile(request.file))
		throw std::logic_error(
			"the lock held is another installation's");

	auto outcome = IdentityOutcome::created;
	if (!request.diskCreated) {
		try {
			if (auto kept = readIdentityFile(request.file))
				return {*kept, IdentityOutcome::kept};
		} catch (const std::invalid_argument &) {
			outcome = IdentityOutcome::replaced;
		} catch (const std::system_error &) {
			/* A file that exists and cannot be read is not replaced:
			 * this start takes new values and the file keeps its. */
			return {generateIdentity(request.random),
				IdentityOutcome::unsaved};
		}
	}
	auto fresh = generateIdentity(request.random);
	try {
		writeIdentityFile(request.file, fresh);
	} catch (const std::system_error &) {
		outcome = IdentityOutcome::unsaved;
	}
	return {std::move(fresh), outcome};
}

/* `resolved` with the Bluetooth values of its installation. The identity is
 * settled, and nothing here changes it or its file: only the Bluetooth file is
 * read, and written when it holds nothing to use. */
ResolvedIdentity withBluetooth(const IdentityRequest &request,
			       ResolvedIdentity resolved)
{
	/* Values are the installation's only when the identity file holds the
	 * identity they are bound to. */
	bool saved = resolved.outcome == IdentityOutcome::kept ||
		     resolved.outcome == IdentityOutcome::created ||
		     resolved.outcome == IdentityOutcome::replaced;
	const auto file = bluetoothFile(request.file);
	if (saved) {
		try {
			if (auto found = readBluetoothFile(
				    file, *resolved.identity.serial)) {
				resolved.bluetooth = *found;
				resolved.bluetoothOutcome = BluetoothOutcome::kept;
				return resolved;
			}
		} catch (const std::system_error &) {
			/* A file that exists and cannot be read is not replaced:
			 * this start takes new values and the file keeps its. */
			saved = false;
		}
		/* Nor is what the person or another program put at the name: a
		 * link, a directory, a pipe, a file past the bound. */
		if (saved && !bluetoothFileMayBeWritten(file))
			saved = false;
	}
	try {
		resolved.bluetooth = generateBluetoothIdentity(request.random);
	} catch (const std::runtime_error &) {
		return resolved;
	}
	resolved.bluetoothOutcome = BluetoothOutcome::unsaved;
	if (saved) {
		try {
			writeBluetoothFile(file, *resolved.identity.serial,
					   *resolved.bluetooth);
			resolved.bluetoothOutcome = BluetoothOutcome::created;
		} catch (const std::system_error &) {
		}
	}
	return resolved;
}

} // namespace

ResolvedIdentity resolveIdentity(const IdentityRequest &request)
{
	auto resolved = resolveIdentityFile(request);
	if (resolved.outcome == IdentityOutcome::fixed ||
	    resolved.outcome == IdentityOutcome::stated)
		return resolved;
	return withBluetooth(request, std::move(resolved));
}

std::filesystem::path installationLockFile(
	const std::filesystem::path &identity)
{
	return identity.parent_path() / lockFileName;
}

InstallationLock::InstallationLock(const std::filesystem::path &identity,
				   std::chrono::milliseconds limit)
	: file_(installationLockFile(identity))
{
	descriptor_ = open(file_.c_str(),
			   O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
	if (descriptor_ < 0)
		failWith(errno, "cannot open " + file_.string());
	const auto deadline = std::chrono::steady_clock::now() + limit;
	for (;;) {
		if (flock(descriptor_, LOCK_EX | LOCK_NB) == 0)
			return;
		const int error = errno;
		if (error != EWOULDBLOCK && error != EINTR) {
			(void)close(descriptor_);
			descriptor_ = -1;
			failWith(error, "cannot lock " + file_.string());
		}
		if (std::chrono::steady_clock::now() >= deadline) {
			(void)close(descriptor_);
			descriptor_ = -1;
			failWith(ETIMEDOUT,
				 "the installation stayed locked: " +
					 file_.string());
		}
		std::this_thread::sleep_for(std::chrono::milliseconds{20});
	}
}

std::optional<InstallationLock> acquireInstallationLock(
	const std::filesystem::path &identity, std::chrono::milliseconds limit)
{
	try {
		return std::optional<InstallationLock>{std::in_place, identity,
						       limit};
	} catch (const std::system_error &error) {
		if (error.code().value() == ETIMEDOUT)
			throw;
		return std::nullopt;
	}
}

InstallationLock::~InstallationLock()
{
	if (descriptor_ >= 0) {
		(void)flock(descriptor_, LOCK_UN);
		(void)close(descriptor_);
	}
}

PreparedInstallation prepareInstallation(
	const Layout &layout, const std::filesystem::path &dataDisk,
	std::uint32_t gib, IdentityRequest request,
	std::chrono::milliseconds lockLimit)
{
	/* A request that states values has no file and takes no lock. */
	const bool usesFile = !request.file.empty() && !request.stated.serial &&
			      !request.stated.ethernetMac;
	/* Before the lock and the disk: a start whose identity or Bluetooth file
	 * is a disk of the start is refused, and nothing is touched. */
	if (usesFile) {
		auto images = request.images;
		images.push_back(dataDisk);
		rejectIdentityNameClash(request.file, images);
	}
	auto held = [&]() {
		if (!usesFile)
			return std::optional<InstallationLock>{};
		return acquireInstallationLock(request.file, lockLimit);
	}();
	const auto disk = prepareDataDisk(layout, dataDisk, gib);
	request.diskCreated = disk.change == DataDiskChange::created;
	request.lock = held ? &*held : nullptr;
	return {disk, resolveIdentity(request)};
}

std::string serialArgument(std::string_view serial)
{
	return std::string{serialPrefix} + std::string{serial};
}

} // namespace uml::android
