// SPDX-License-Identifier: GPL-2.0-or-later

#include "android_release_identity.hpp"

#include <CommonCrypto/CommonDigest.h>

#include <cctype>
#include <cstdio>
#include <cstdint>
#include <string_view>
#include <vector>

#include <sys/stat.h>

namespace uml::android {
namespace {

constexpr std::uint64_t maximumManifestBytes = 4U * mebibyte;
constexpr std::size_t maximumDepth = 64;
constexpr std::string_view manifestName{"release-manifest.json"};

/* Whether `name`, a raw key that holds an escape, spells `key` once decoded:
 * the key repeated in another spelling, which is no more usable than the key
 * repeated. Only an escape that decodes to an ASCII character can spell a
 * key; the tools' reader has the same function
 * (Andarium/scripts/runtime_release_identity.py). */
bool escapedSpellingOf(std::string_view name, std::string_view key)
{
	std::string decoded;
	for (std::size_t index = 0; index < name.size(); ++index) {
		if (name[index] != '\\') {
			decoded.push_back(name[index]);
			continue;
		}
		if (++index >= name.size())
			return false;
		const char escape = name[index];
		if (escape == '"' || escape == '\\' || escape == '/') {
			decoded.push_back(escape);
		} else if (escape == 'u') {
			if (index + 4 >= name.size())
				return false;
			unsigned value = 0;
			for (std::size_t digit = 1; digit <= 4; ++digit) {
				const char character = name[index + digit];
				unsigned nibble;
				if (character >= '0' && character <= '9')
					nibble = static_cast<unsigned>(character - '0');
				else if (character >= 'a' && character <= 'f')
					nibble = static_cast<unsigned>(character - 'a') + 10U;
				else if (character >= 'A' && character <= 'F')
					nibble = static_cast<unsigned>(character - 'A') + 10U;
				else
					return false;
				value = value * 16U + nibble;
			}
			if (value >= 0x80U)
				return false;
			decoded.push_back(static_cast<char>(value));
			index += 4;
		} else {
			return false;
		}
	}
	return decoded == key;
}

/* Walks a JSON document without keeping it: the members of the top-level
 * object are read one by one, the ones that are not wanted skipped by their
 * brackets and quotes alone. */
class Scanner final {
public:
	explicit Scanner(std::string_view text) : text_(text) {}

	std::optional<std::string> member(std::string_view key)
	{
		skipSpace();
		if (!take('{'))
			return std::nullopt;
		std::optional<std::string> found;
		/* A member that repeats, or whose string has an escape, is no
		 * member, whatever the values are. */
		bool seen = false;
		bool unusable = false;
		skipSpace();
		if (take('}'))
			return finish(found, unusable);
		for (;;) {
			skipSpace();
			std::string_view name;
			if (!string(name))
				return std::nullopt;
			skipSpace();
			if (!take(':'))
				return std::nullopt;
			skipSpace();
			if (name == key) {
				unusable = unusable || seen;
				seen = true;
			} else if (name.find('\\') != std::string_view::npos &&
				   escapedSpellingOf(name, key)) {
				unusable = true;
			}
			if (position_ < text_.size() && text_[position_] == '"') {
				std::string_view value;
				if (!string(value))
					return std::nullopt;
				if (name == key) {
					if (value.find('\\') != std::string_view::npos)
						unusable = true;
					found = std::string{value};
				}
			} else if (!skipValue(0)) {
				return std::nullopt;
			}
			skipSpace();
			if (take(','))
				continue;
			if (!take('}'))
				return std::nullopt;
			return finish(found, unusable);
		}
	}

	/* The raw text of the top-level member `key` when it is an object, braces
	 * included: empty when there is none, it is not an object, it repeats or
	 * the document is malformed. */
	std::optional<std::string_view> object(std::string_view key)
	{
		skipSpace();
		if (!take('{'))
			return std::nullopt;
		std::optional<std::string_view> found;
		bool repeated = false;
		skipSpace();
		if (take('}'))
			return finishObject(found, repeated);
		for (;;) {
			skipSpace();
			std::string_view name;
			if (!string(name))
				return std::nullopt;
			skipSpace();
			if (!take(':'))
				return std::nullopt;
			skipSpace();
			const auto begin = position_;
			if (!skipValue(0))
				return std::nullopt;
			if (name == key) {
				if (found || text_[begin] != '{')
					repeated = true;
				else
					found = text_.substr(begin, position_ - begin);
			} else if (name.find('\\') != std::string_view::npos &&
				   escapedSpellingOf(name, key)) {
				repeated = true;
			}
			skipSpace();
			if (take(','))
				continue;
			if (!take('}'))
				return std::nullopt;
			return finishObject(found, repeated);
		}
	}

private:
	std::optional<std::string_view> finishObject(
		std::optional<std::string_view> found, bool repeated)
	{
		skipSpace();
		if (position_ != text_.size() || repeated)
			return std::nullopt;
		return found;
	}

	std::optional<std::string> finish(std::optional<std::string> found,
					  bool unusable)
	{
		skipSpace();
		if (position_ != text_.size() || unusable)
			return std::nullopt;
		return found;
	}

	void skipSpace()
	{
		while (position_ < text_.size() &&
		       (text_[position_] == ' ' || text_[position_] == '\n' ||
			text_[position_] == '\r' || text_[position_] == '\t'))
			++position_;
	}

	bool take(char character)
	{
		if (position_ < text_.size() && text_[position_] == character) {
			++position_;
			return true;
		}
		return false;
	}

	/* A string's raw text, quotes excluded; the escapes stay as written. */
	bool string(std::string_view &value)
	{
		if (!take('"'))
			return false;
		const auto begin = position_;
		while (position_ < text_.size()) {
			const char character = text_[position_];
			if (character == '"') {
				value = text_.substr(begin, position_ - begin);
				++position_;
				return true;
			}
			if (static_cast<unsigned char>(character) < 0x20U)
				return false;
			position_ += character == '\\' ? 2U : 1U;
		}
		return false;
	}

	bool skipValue(std::size_t depth)
	{
		if (depth > maximumDepth || position_ >= text_.size())
			return false;
		const char first = text_[position_];
		if (first == '"') {
			std::string_view ignored;
			return string(ignored);
		}
		if (first == '{' || first == '[') {
			const char close = first == '{' ? '}' : ']';
			++position_;
			skipSpace();
			if (take(close))
				return true;
			for (;;) {
				skipSpace();
				if (first == '{') {
					std::string_view ignored;
					if (!string(ignored))
						return false;
					skipSpace();
					if (!take(':'))
						return false;
					skipSpace();
				}
				if (!skipValue(depth + 1U))
					return false;
				skipSpace();
				if (take(','))
					continue;
				return take(close);
			}
		}
		/* A number, true, false or null: it runs to the next delimiter. */
		const auto begin = position_;
		while (position_ < text_.size() && text_[position_] != ',' &&
		       text_[position_] != '}' && text_[position_] != ']' &&
		       text_[position_] != ' ' && text_[position_] != '\n' &&
		       text_[position_] != '\r' && text_[position_] != '\t')
			++position_;
		return position_ != begin;
	}

	std::string_view text_;
	std::size_t position_{};
};

std::string hex(const unsigned char *bytes, std::size_t count)
{
	static constexpr char digits[] = "0123456789abcdef";
	std::string text;
	text.reserve(2 * count);
	for (std::size_t index = 0; index < count; ++index) {
		text.push_back(digits[bytes[index] >> 4U]);
		text.push_back(digits[bytes[index] & 15U]);
	}
	return text;
}

/* A release ID as tools/aot/release_artifact.py takes one. */
bool validId(std::string_view id)
{
	if (id.empty() || id.size() > 64)
		return false;
	for (std::size_t index = 0; index < id.size(); ++index) {
		const char character = id[index];
		const bool lower = character >= 'a' && character <= 'z';
		const bool digit = character >= '0' && character <= '9';
		const bool inner = character == '.' || character == '_' ||
			character == '-';
		if (!(lower || digit || (index != 0 && inner)))
			return false;
	}
	return true;
}

bool validDigest(std::string_view digest)
{
	if (digest.size() != 2 * CC_SHA256_DIGEST_LENGTH)
		return false;
	for (const char character : digest)
		if (!((character >= '0' && character <= '9') ||
		      (character >= 'a' && character <= 'f')))
			return false;
	return true;
}

/* What a staged unsigned proof's manifest says of the manifest it was staged
 * from (Andarium/scripts/stage-system-image.py: proof_staging). Only a
 * manifest that says it is an unsigned proof, under an ID that is a proof's,
 * can state one; any other manifest's own bytes are its identity. And only a
 * statement made under staging's rule counts: staging verified the disk it
 * staged and recorded that disk's digest (`staged_disk_sha256`) beside the
 * as-built manifest's, so the statement counts when that digest, the proof's
 * own `producer.system_disk_sha256` and the layout's system disk digest are
 * one. A directory staged without the rule (an earlier revision's stager
 * recorded the as-built digest with no disk check) has no such record, and
 * its alternate digest is ignored.
 *
 * A staged proof that records a whole-disk digest (the producer's or
 * staging's) that the layout's contradicts is not the system it was staged
 * with (guest/ was refreshed with another disk afterwards): it has no
 * identity, neither the alternate digest nor its own bytes, so no artifact
 * matches it. Nothing hashes the disk at launch. */
struct StagedProofDigest {
	bool contradicted{};
	bool present{};
	std::string digest;
};

StagedProofDigest stagedProofDigest(std::string_view text, std::string_view id,
				    std::string_view layoutDisk)
{
	constexpr std::string_view proofIdPrefix{"unsigned-proof-"};
	const auto acceptance = Scanner{text}.member("acceptance");
	if (!acceptance || *acceptance != "unsigned-proof" ||
	    !id.starts_with(proofIdPrefix))
		return {};
	const auto staging = Scanner{text}.object("proof_staging");
	if (!staging)
		return {};
	const auto producer = Scanner{text}.object("producer");
	const auto stagedDisk = Scanner{*staging}.member("staged_disk_sha256");
	const auto producerDisk =
		producer ? Scanner{*producer}.member("system_disk_sha256")
			 : std::nullopt;
	if ((stagedDisk && *stagedDisk != layoutDisk) ||
	    (producerDisk && *producerDisk != layoutDisk))
		return {true, false, {}};
	if (!producer || !stagedDisk || *stagedDisk != producerDisk ||
	    *stagedDisk != layoutDisk)
		return {};
	auto digest = Scanner{*staging}.member("original_manifest_sha256");
	if (!digest)
		return {};
	return {false, true, std::move(*digest)};
}

} // namespace

std::optional<std::string> topLevelString(std::string_view text,
					  std::string_view key) noexcept
{
	try {
		return Scanner{text}.member(key);
	} catch (...) {
		return std::nullopt;
	}
}

std::optional<std::string_view> topLevelObject(std::string_view text,
					       std::string_view key) noexcept
{
	try {
		return Scanner{text}.object(key);
	} catch (...) {
		return std::nullopt;
	}
}

std::optional<ReleaseIdentity> readReleaseIdentity(
	const std::filesystem::path &release, const Layout &layout) noexcept
{
	try {
		const auto path = release / manifestName;
		struct stat details {};
		if (lstat(path.c_str(), &details) != 0 || !S_ISREG(details.st_mode) ||
		    details.st_size <= 0 ||
		    static_cast<std::uint64_t>(details.st_size) > maximumManifestBytes)
			return std::nullopt;
		std::vector<char> bytes(static_cast<std::size_t>(details.st_size));
		std::FILE *file = std::fopen(path.c_str(), "rb");
		if (file == nullptr)
			return std::nullopt;
		const auto count = std::fread(bytes.data(), 1, bytes.size(), file);
		const int closed = std::fclose(file);
		if (count != bytes.size() || closed != 0)
			return std::nullopt;
		auto id = topLevelString(
			std::string_view{bytes.data(), bytes.size()}, "release_id");
		if (!id || !validId(*id))
			return std::nullopt;
		unsigned char digest[CC_SHA256_DIGEST_LENGTH];
		CC_SHA256(bytes.data(), static_cast<CC_LONG>(bytes.size()), digest);
		auto manifestDigest = hex(digest, sizeof(digest));
		/* An unsigned proof staged for the application is not the file the
		 * proof was built as (staging completes the manifest), and an
		 * artifact of the proof is made from the file as built: staging
		 * records that file's digest, and the proof is then named by it as
		 * well as by the staged file. */
		const auto stated = stagedProofDigest(
			std::string_view{bytes.data(), bytes.size()}, *id,
			layout.systemDiskSha256);
		if (stated.contradicted ||
		    (stated.present && !validDigest(stated.digest)))
			return std::nullopt;
		const auto &system = layout.systemPartition("system");
		if (!validDigest(system.sha256))
			return std::nullopt;
		return ReleaseIdentity{std::move(*id), std::move(manifestDigest),
				       system.sha256,
				       stated.present ? stated.digest : std::string{}};
	} catch (...) {
		return std::nullopt;
	}
}

} // namespace uml::android
