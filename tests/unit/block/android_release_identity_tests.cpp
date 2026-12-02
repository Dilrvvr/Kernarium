// SPDX-License-Identifier: GPL-2.0-or-later

/* What a release says it is, as a launch states it to the emulator: the
 * manifest's ID (the top-level one, whatever the nested objects hold), the
 * SHA-256 of the manifest's bytes, the layout's digest of the system
 * partition and, for a staged unsigned proof, the digest of the manifest it
 * was staged from. The shared table of manifests that the tools' reader of the
 * same identity is tested against (tests/support/android/
 * release_identity_cases.txt) is read here too. Every value here is
 * synthetic. */

#include "android_boot.hpp"
#include "android_release_identity.hpp"
#include "require.hpp"
#include "scratch_directory.hpp"

#include <CommonCrypto/CommonDigest.h>

#include <cstdio>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

namespace android = uml::android;
namespace fs = std::filesystem;
using uml::testing::require;

constexpr std::string_view manifestText =
	"{\"release_id\": \"r-test.1\", \"producer\": {\"release_id\": "
	"\"decoy\", \"n\": [1, 2.5e3, null]}, \"ok\": true}\n";
/* sha256sum of manifestText. */
constexpr std::string_view manifestDigest =
	"36e2bad6e3d7b5ee6890f1c539fb31f9db3ae5c1ea6be3e600a93f7ddfde9f1f";

void write(const fs::path &path, std::string_view text)
{
	std::ofstream file(path, std::ios::binary | std::ios::trunc);
	file.write(text.data(), static_cast<std::streamsize>(text.size()));
}

void testTopLevelString()
{
	const auto member = [](std::string_view text, std::string_view key) {
		return android::topLevelString(text, key);
	};
	require(member(manifestText, "release_id") == "r-test.1",
		"the top-level member was not the one read");
	require(member("{\"a\": {\"k\": \"inner\"}, \"k\": \"outer\"}", "k") ==
			"outer",
		"a nested member was read for the top-level one");
	require(member("{\"a\": [{\"k\": \"inner\"}]}", "k") == std::nullopt,
		"a member of an array was read");
	require(member("{\"k\": 7}", "k") == std::nullopt,
		"a number was read as a string");
	require(member("{\"k\": \"a\\\"b\"}", "k") == std::nullopt,
		"a string with an escape was read");
	require(member("{\"k\": \"a\", \"k\": \"a\"}", "k") == std::nullopt,
		"a repeated member was read");
	require(member("{\"k\": 7, \"k\": \"a\"}", "k") == std::nullopt,
		"a member repeated with a number first was read");
	require(member("{\"k\": \"a\", \"k\": null}", "k") == std::nullopt,
		"a member repeated with a null last was read");
	require(member("{\"k\": \"a\", \"j\": 1, \"j\": 2}", "k") == "a",
		"a repeated member that is not the wanted one was refused");
	require(member("{\"k\": \"a\"} x", "k") == std::nullopt,
		"text after the document was read past");
	require(member("{\"k\": \"a\"", "k") == std::nullopt,
		"a document that ends early was read");
	require(member("{\"k\": \"a\", \"b\": [1, {\"c\": true}", "k") ==
			std::nullopt,
		"an unclosed nested value was read past");
	require(member("[\"k\"]", "k") == std::nullopt,
		"an array was read as an object");
	require(member("{}", "k") == std::nullopt, "an empty object had a member");
	require(member("{\"a\": \"x\\\\\", \"k\": \"b\"}", "k") == "b",
		"an escaped backslash ended a string early");
	require(member("{\"k\" : \"v\" , \"z\" : false }", "k") == "v",
		"spaces around the members were not skipped");
	/* An escaped spelling of the wanted key is the key repeated. */
	require(member("{\"k_x\": \"a\", \"k\\u005fx\": \"b\"}", "k_x") == std::nullopt,
		"an escaped duplicate of the key, after it, was read past");
	require(member("{\"k\\u005fx\": \"b\", \"k_x\": \"a\"}", "k_x") == std::nullopt,
		"an escaped duplicate of the key, before it, was read past");
	require(member("{\"k_x\": \"a\", \"k\\u005Fx\": 7}", "k_x") == std::nullopt,
		"an escaped duplicate with another value type was read past");
	require(member("{\"k_x\": \"a\", \"k\\u00e9x\": \"b\"}", "k_x") == "a",
		"an escape that is no ASCII was taken for the key");
	require(member("{\"k_x\": \"a\", \"k\\/x\": \"b\"}", "k_x") == "a",
		"an escaped slash was taken for the key's underscore");
	require(member("{\"k_x\": \"a\", \"k\\u00\": \"b\"}", "k_x") == "a",
		"an escape cut off by the key's end was taken for the key");
	require(member("{\"k_x\": \"a\", \"k\\u00zz\": \"b\"}", "k_x") == "a",
		"an escape with no hexadecimal digits was taken for the key");
}

std::string sha256Hex(std::string_view text)
{
	unsigned char digest[CC_SHA256_DIGEST_LENGTH];
	CC_SHA256(text.data(), static_cast<CC_LONG>(text.size()), digest);
	static constexpr char digits[] = "0123456789abcdef";
	std::string hex;
	for (const unsigned char byte : digest) {
		hex.push_back(digits[byte >> 4U]);
		hex.push_back(digits[byte & 15U]);
	}
	return hex;
}

void testTopLevelObject()
{
	const auto object = [](std::string_view text, std::string_view key) {
		return android::topLevelObject(text, key);
	};
	require(object("{\"a\": 1, \"o\": {\"k\": \"v\", \"n\": [1, {}]}, \"z\": 2}",
		       "o") == std::string_view{"{\"k\": \"v\", \"n\": [1, {}]}"},
		"the object member was not read whole");
	require(object("{\"o\": {}}", "o") == std::string_view{"{}"},
		"an empty object member was not read");
	require(object("{\"a\": {\"o\": {\"k\": 1}}}", "o") == std::nullopt,
		"a nested object was read for the top-level member");
	require(object("{\"o\": \"text\"}", "o") == std::nullopt,
		"a string was read as an object");
	require(object("{\"o\": [{}]}", "o") == std::nullopt,
		"an array was read as an object");
	require(object("{\"o\": {}, \"o\": {}}", "o") == std::nullopt,
		"a repeated object member was read");
	require(object("{\"o\": {}} x", "o") == std::nullopt,
		"text after the document was read past");
	require(object("{\"o\": {\"k\": 1}", "o") == std::nullopt,
		"a document that ends early was read");
	require(object("{\"o\" : { \"k\" : 1 } , \"z\" : false }", "o") ==
			std::string_view{"{ \"k\" : 1 }"},
		"spaces around the members were not skipped");
	require(object("{}", "o") == std::nullopt, "an empty object had a member");
	require(object("{\"o_x\": {}, \"o\\u005fx\": {}}", "o_x") == std::nullopt,
		"an escaped duplicate of the object's key, after it, was read past");
	require(object("{\"o\\u005fx\": {}, \"o_x\": {}}", "o_x") == std::nullopt,
		"an escaped duplicate of the object's key, before it, was read past");
	require(object("{\"o_x\": {}, \"o\\u00e9x\": {}}", "o_x") == std::string_view{"{}"},
		"an escape that is no ASCII was taken for the object's key");
}

/* An unsigned proof that staging completed states the manifest it was staged
 * from, which is the file an artifact of the proof as built is made from, and
 * is also named by the staged file's own bytes; no other manifest can state
 * one. (The table below has every manifest that says otherwise.) */
void testStagedProofIdentity(const fs::path &directory, const android::Layout &layout)
{
	const std::string original = sha256Hex("the proof as built");
	/* Staged by staging's rule: the staged disk's digest, the proof's own and
	 * the layout's are one. */
	const std::string proof =
		"{\"acceptance\": \"unsigned-proof\", \"release_id\": "
		"\"unsigned-proof-x1\", \"producer\": {\"system_disk_sha256\": \"" +
		layout.systemDiskSha256 + "\"}, \"proof_staging\": {\"derived\": [], "
		"\"staged_disk_sha256\": \"" + layout.systemDiskSha256 +
		"\", \"original_manifest_sha256\": \"" + original + "\"}}\n";
	write(directory / "release-manifest.json", proof);
	auto result = android::readReleaseIdentity(directory, layout);
	require(result.has_value(), "a staged proof gave no identity");
	require(result->id == "unsigned-proof-x1", "the proof's ID was not read");
	require(result->manifestSha256 == sha256Hex(proof),
		"a staged proof was not named by its own bytes");
	require(result->asBuiltManifestSha256 == original,
		"a staged proof did not state the manifest it was staged from");

	/* An earlier revision's stager recorded the as-built digest with no disk
	 * check, and no record of it: its alternate digest is ignored. */
	const std::string legacy =
		"{\"acceptance\": \"unsigned-proof\", \"release_id\": "
		"\"unsigned-proof-x1\", \"proof_staging\": {\"derived\": [], "
		"\"original_manifest_sha256\": \"" + original + "\"}}\n";
	write(directory / "release-manifest.json", legacy);
	result = android::readReleaseIdentity(directory, layout);
	require(result && result->manifestSha256 == sha256Hex(legacy) &&
			result->asBuiltManifestSha256.empty(),
		"a staged proof with no disk record kept its alternate digest");

	/* A proof as built, with no staging, is its own bytes alone. */
	const std::string built =
		"{\"acceptance\": \"unsigned-proof\", \"release_id\": "
		"\"unsigned-proof-x1\"}\n";
	write(directory / "release-manifest.json", built);
	result = android::readReleaseIdentity(directory, layout);
	require(result && result->manifestSha256 == sha256Hex(built) &&
			result->asBuiltManifestSha256.empty(),
		"a proof as built was not named by its own bytes alone");
}

struct SharedCase {
	std::string name;
	bool identity{true};
	bool link{};
	std::string id;
	std::string asBuilt;
	std::vector<std::pair<std::string, std::string>> replaces;
	std::string manifest;
};

std::string readText(const fs::path &path)
{
	std::ifstream file(path, std::ios::binary);
	return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

std::string fromHex(std::string_view hex)
{
	std::string bytes;
	for (std::size_t index = 0; index + 1 < hex.size(); index += 2)
		bytes.push_back(static_cast<char>(
			std::stoi(std::string{hex.substr(index, 2)}, nullptr, 16)));
	return bytes;
}

/* The table both readers of an identity are tested against, in the form its
 * own header describes. */
std::vector<SharedCase> readSharedCases(const fs::path &path)
{
	std::vector<std::string> lines;
	const auto text = readText(path);
	for (std::size_t begin = 0; begin <= text.size();) {
		auto end = text.find('\n', begin);
		if (end == std::string::npos)
			end = text.size();
		lines.push_back(text.substr(begin, end - begin));
		begin = end + 1;
	}
	std::vector<SharedCase> cases;
	for (std::size_t index = 0; index < lines.size(); ++index) {
		const auto &line = lines[index];
		if (line.starts_with("case ")) {
			cases.emplace_back().name = line.substr(5);
		} else if (line.starts_with("expect ")) {
			const auto words = line.substr(7);
			if (words == "none") {
				cases.back().identity = false;
			} else {
				const auto space = words.find(' ');
				cases.back().id = words.substr(0, space);
				const auto asBuilt = words.substr(space + 1);
				cases.back().asBuilt = asBuilt == "-" ? "" : asBuilt;
			}
		} else if (line.starts_with("replace ")) {
			const auto both = line.substr(8);
			const auto arrow = both.find(" ==> ");
			cases.back().replaces.emplace_back(
				both.substr(0, arrow), both.substr(arrow + 5));
		} else if (line == "layout-link") {
			cases.back().link = true;
		} else if (line.starts_with("manifest-hex ")) {
			cases.back().manifest = fromHex(line.substr(13));
		} else if (line == "manifest") {
			std::string body;
			bool first = true;
			for (++index; lines[index] != "end"; ++index) {
				if (!first)
					body += '\n';
				body += lines[index];
				first = false;
			}
			cases.back().manifest = body;
		}
	}
	return cases;
}

std::string replaceFirst(std::string text, std::string_view old,
			 std::string_view replacement)
{
	const auto at = text.find(old);
	require(at != std::string::npos, "a case edits text the layout does not have");
	return text.replace(at, old.size(), replacement);
}

void upper(std::string &text)
{
	for (auto &character : text)
		if (character >= 'a' && character <= 'f')
			character = static_cast<char>(character - 'a' + 'A');
}

/* The table's placeholders: the unedited layout's digests. */
void standIn(std::string &text, std::string_view system, std::string_view disk)
{
	auto systemUpper = std::string{system};
	auto diskUpper = std::string{disk};
	upper(systemUpper);
	upper(diskUpper);
	for (const auto &[mark, value] : {
		     std::pair<std::string_view, std::string_view>{"@SYSTEM_UPPER@", systemUpper},
		     std::pair<std::string_view, std::string_view>{"@SYSTEM@", system},
		     std::pair<std::string_view, std::string_view>{"@DISK_UPPER@", diskUpper},
		     std::pair<std::string_view, std::string_view>{"@DISK@", disk}}) {
		for (auto at = text.find(mark); at != std::string::npos;
		     at = text.find(mark))
			text.replace(at, mark.size(), value);
	}
}

/* Every manifest of the shared table has the identity it expects here, as the
 * tools' reader gives the same one (tests/tooling/andarium/
 * test_release_identity_readers.py). */
void testSharedCases(const fs::path &directory, const fs::path &fixtureRoot,
		     const fs::path &table)
{
	const auto layoutPath = fixtureRoot / "release" / android::releaseLayout;
	const auto layoutText = readText(layoutPath);
	const auto unedited = android::readLayout(layoutPath);
	const auto system = unedited.systemPartition("system").sha256;
	const auto disk = unedited.systemDiskSha256;

	const auto cases = readSharedCases(table);
	require(cases.size() > 50, "the shared table has too few cases");
	for (const auto &item : cases) {
		auto edited = layoutText;
		for (const auto &[old, replacement] : item.replaces) {
			auto from = old;
			auto to = replacement;
			standIn(from, system, disk);
			standIn(to, system, disk);
			edited = replaceFirst(edited, from, to);
		}
		auto manifest = item.manifest;
		standIn(manifest, system, disk);
		write(directory / "edited-layout.json", edited);
		write(directory / "release-manifest.json", manifest);
		auto layoutFile = directory / "edited-layout.json";
		if (item.link) {
			layoutFile = directory / "layout-link.json";
			fs::remove(layoutFile);
			fs::create_symlink("edited-layout.json", layoutFile);
		}
		std::optional<android::Layout> layout;
		try {
			layout = android::readLayout(layoutFile);
		} catch (const std::exception &) {
		}
		const auto identity = layout
			? android::readReleaseIdentity(directory, *layout)
			: std::nullopt;
		const auto where = std::string{"shared case "} + item.name + ": ";
		if (!item.identity) {
			require(!identity, where + "an identity was read");
			continue;
		}
		require(identity.has_value(), where + "no identity was read");
		require(identity->id == item.id, where + "the ID differs");
		require(identity->manifestSha256 == sha256Hex(manifest),
			where + "the manifest digest is not that of its bytes");
		require(identity->systemSha256 == system,
			where + "the system digest is not the layout's");
		require(identity->asBuiltManifestSha256 == item.asBuilt,
			where + "the staged-from digest differs");
	}
}

void testIdentity(const fs::path &directory, const fs::path &fixtureRoot,
		  const fs::path &table)
{
	const auto layout = android::readLayout(
		fixtureRoot / "release" / android::releaseLayout);
	const auto &system = layout.systemPartition("system");

	write(directory / "release-manifest.json", manifestText);
	const auto identity = android::readReleaseIdentity(directory, layout);
	require(identity.has_value(), "the identity of a release was not read");
	require(identity->id == "r-test.1", "the release's ID was not read");
	require(identity->manifestSha256 == manifestDigest,
		"the manifest's digest was not the SHA-256 of its bytes");
	require(identity->systemSha256 == system.sha256,
		"the system partition's digest was not the layout's");

	testStagedProofIdentity(directory, layout);
	write(directory / "release-manifest.json", manifestText);
	testSharedCases(directory, fixtureRoot, table);
	write(directory / "release-manifest.json", manifestText);

	/* A manifest with no valid ID states no identity. */
	for (const std::string_view bad : {
		     "{\"release_id\": \"UPPER\"}",
		     "{\"release_id\": \"\"}",
		     "{\"release_id\": \"-lead\"}",
		     "{\"release_id\": \"a b\"}",
		     "{\"id\": \"r-test.1\"}",
		     "{\"release_id\": 7}",
		     "not json"}) {
		write(directory / "release-manifest.json", bad);
		require(!android::readReleaseIdentity(directory, layout),
			"a manifest with no valid ID gave an identity");
	}
	fs::remove(directory / "release-manifest.json");
	require(!android::readReleaseIdentity(directory, layout),
		"a release with no manifest gave an identity");
	fs::create_directory(directory / "release-manifest.json");
	require(!android::readReleaseIdentity(directory, layout),
		"a directory gave an identity");
	fs::remove(directory / "release-manifest.json");
	write(directory / "release-manifest.json", "");
	require(!android::readReleaseIdentity(directory, layout),
		"an empty manifest gave an identity");
}

} // namespace

int main(int argc, char *argv[])
{
	if (argc != 3) {
		std::fprintf(stderr, "usage: %s FIXTURE_DIRECTORY CASES\n", argv[0]);
		return 2;
	}
	const uml::testing::ScratchSubdirectory scratch{
		"uml-android-release-identity.XXXXXX"};
	testTopLevelString();
	testTopLevelObject();
	testIdentity(scratch.path(), fs::path{argv[1]}, fs::path{argv[2]});
	return 0;
}
