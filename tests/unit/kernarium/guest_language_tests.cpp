// SPDX-License-Identifier: GPL-2.0-or-later

#include "KernariumGuestLanguage.hpp"
#include "named_tests.hpp"
#include "require.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

namespace {

using namespace kernarium::language;
using uml::android::languageArgument;
using uml::android::languageMaximumLength;
using uml::android::languagePrefix;
using uml::android::validLanguageTag;
using uml::testing::require;

/* The golden tags of the language contract, which Andarium's GuestLanguage
 * tests and the guest script's test read too: the path is the argument. */
const char* goldenPath = nullptr;

struct Golden {
    bool valid;
    std::string tag;
};

std::vector<Golden> golden()
{
    std::ifstream file(goldenPath);
    require(file.is_open(), "the golden tags can be read");
    std::vector<Golden> rows;
    std::string line;
    while (std::getline(file, line)) {
        if (line.empty() || line.front() == '#')
            continue;
        const auto tab = line.find('\t');
        require(tab != std::string::npos, line);
        const std::string kind = line.substr(0, tab);
        require(kind == "valid" || kind == "invalid", line);
        rows.push_back({kind == "valid", line.substr(tab + 1U)});
    }
    return rows;
}

class Log final {
public:
    Log() : file_(std::tmpfile()) { require(file_ != nullptr, "a scratch stream"); }
    ~Log() { std::fclose(file_); }
    Log(const Log&) = delete;
    Log& operator=(const Log&) = delete;

    std::FILE* file() { return file_; }

    std::string text()
    {
        std::fflush(file_);
        std::rewind(file_);
        std::string said;
        for (int c = std::fgetc(file_); c != EOF; c = std::fgetc(file_))
            said.push_back(static_cast<char>(c));
        return said;
    }

private:
    std::FILE* file_;
};

kernarium_runtime_boot request(const char* tag)
{
    kernarium_runtime_boot boot {};
    boot.struct_size = static_cast<std::uint32_t>(sizeof(boot));
    boot.android_language = tag;
    return boot;
}

void everyGoldenTagIsJudgedAsTheFileSaysItIs()
{
    const auto rows = golden();
    std::size_t valid = 0;
    std::size_t invalid = 0;
    for (const auto& row : rows) {
        require(validLanguageTag(row.tag) == row.valid, row.tag);
        (row.valid ? valid : invalid)++;
    }
    require(valid >= 12U && invalid >= 40U, "the file holds both kinds of case");
}

void whatCouldBeAnotherKernelArgumentOrNotTextIsRefused()
{
    for (const std::string_view tag : {
             std::string_view("en-US\n"), std::string_view("en-US\0", 6), std::string_view("en\0US", 5),
             std::string_view("\0", 1), std::string_view("en-US\t"), std::string_view("en-US\r"),
             std::string_view("\xC3\xA9n-US"), std::string_view("en-U\xC3\x9C"),
             std::string_view("ja\xE2\x80\x8B"), std::string_view("e\xFFn"), std::string_view("")})
        require(!validLanguageTag(tag), tag);
}

void theLengthIsInBytesAndTwelveIsTheLongestTag()
{
    require(languageMaximumLength == 12U, "the bound");
    require(validLanguageTag("yue-Hant-HK") && std::string_view("yue-Hant-HK").size() == 11U, "the longest tag Android lists");
    require(!validLanguageTag("aaa-Bbbb-123456"), "a region of six digits");
    require(!validLanguageTag("aaa-Bbbb-CC-"), "a hyphen at the end");
    require(!validLanguageTag(std::string(13, 'a')) && !validLanguageTag(std::string(64, 'a')) &&
                !validLanguageTag(std::string(5000, 'a')),
        "too long");
    require(!validLanguageTag("a") && !validLanguageTag("") && !validLanguageTag("abcd"), "too short or too long a language");
}

void theArgumentIsThePrefixAndTheTag()
{
    require(languagePrefix == "androidboot.kernarium.language=", "the prefix");
    require(languagePrefix.ends_with('=') && languagePrefix.starts_with("androidboot.kernarium."), "its form");
    require(languageArgument("ja", false) == "androidboot.kernarium.language=ja", "ja");
    require(languageArgument("zh-Hans-CN", false) == "androidboot.kernarium.language=zh-Hans-CN", "zh-Hans-CN");
    require(languageArgument("es-419", false) == "androidboot.kernarium.language=es-419", "es-419");
}

void aTagThatIsNotValidAndARecoveryBootCarryNothing()
{
    require(languageArgument("ja", true).empty() && languageArgument("zh-Hans-CN", true).empty(), "recovery");
    require(languageArgument("", false).empty(), "empty");
    for (const auto& row : golden())
        if (!row.valid)
            require(languageArgument(row.tag, false).empty(), row.tag);
    require(languageArgument(std::string_view("ja\0", 3), false).empty(), "a NUL");
}

void aRequestThatStatesNothingTellsNothing()
{
    Log log;
    require(requestedTag(request(nullptr), log.file()).empty(), "null");
    require(requestedTag(request(""), log.file()).empty(), "an empty string");
    kernarium_runtime_boot zeroed {};
    zeroed.struct_size = static_cast<std::uint32_t>(sizeof(zeroed));
    require(requestedTag(zeroed, log.file()).empty(), "a zeroed request");
    require(log.text().empty(), "a request that states nothing says nothing");
}

void aValidTagIsTheRunsAndSaysNothing()
{
    Log log;
    for (const auto& row : golden())
        if (row.valid)
            require(requestedTag(request(row.tag.c_str()), log.file()) == row.tag, row.tag);
    require(log.text().empty(), "a valid tag says nothing");
}

/* A language never fails a boot: what is not a tag is dropped with a line, and
 * the request goes on as if it had stated nothing. */
void anInvalidTagIsDroppedWithALineAndNeverFailsABoot()
{
    for (const std::string tag : {"EN-US", "en_US", "english", "en-US,ja-JP", "$(id)", "e", "en-US-x-a"}) {
        Log log;
        require(requestedTag(request(tag.c_str()), log.file()).empty(), tag);
        require(log.text() == "Kernarium: ignoring an invalid language tag\n", log.text());
        /* The tag is never in the line: the line is for the log of a run. */
        require(tag.size() < 5U || log.text().find(tag) == std::string::npos, "the line holds the tag");
    }
}

/* The string is the caller's: nothing past the longest tag, and one byte more,
 * is read, so a string with no end inside the limit is refused for its length
 * and the read stays inside a buffer of exactly that many bytes. */
void aStringWithNoEndIsReadNoFurtherThanOneByteOverTheLimit()
{
    char buffer[languageMaximumLength + 1U];
    std::memset(buffer, 'a', sizeof(buffer));
    Log log;
    require(requestedTag(request(buffer), log.file()).empty(), "no end");
    require(log.text() == "Kernarium: ignoring an invalid language tag\n", log.text());
}

void aRequestThatEndsBeforeTheFieldNeverStatesIt()
{
    Log log;
    auto boot = request("ja");
    /* An older application's request ends at the data layout (padded to the
     * next word); the bytes past its struct_size are not its own, and whatever
     * they hold is not read. */
    boot.struct_size = static_cast<std::uint32_t>(bootSizeBeforeLanguage);
    require(requestedTag(boot, log.file()).empty(), "a request of API 66 or 67");
    boot.struct_size = static_cast<std::uint32_t>(bootSizeBeforeLanguage + sizeof(boot.android_language) - 1U);
    require(requestedTag(boot, log.file()).empty(), "a request one byte short");
    boot.struct_size = static_cast<std::uint32_t>(bootSizeBeforeLanguage + sizeof(boot.android_language));
    require(requestedTag(boot, log.file()) == "ja", "a request that covers it");
    /* An invalid tag in a request that does not cover the field is not read,
     * and so is not reported. */
    boot = request("EN-US");
    boot.struct_size = static_cast<std::uint32_t>(bootSizeBeforeLanguage);
    require(requestedTag(boot, log.file()).empty() && log.text().empty(), "not read");
}

void theFieldIsPlacedAndTheApiIsTheOneThatAddedIt()
{
    require(bootSizeBeforeLanguage >= offsetof(kernarium_runtime_boot, data_layout) + sizeof(std::uint32_t),
        "the field follows the data layout");
    require(bootSizeBeforeLanguage + sizeof(const char*) ==
            offsetof(kernarium_runtime_boot, x86_translation_directory),
        "the next fields of the request follow it");
    require(KERNARIUM_RUNTIME_API_VERSION >= 68U, "the API that added it");
}

} // namespace

int main(int argc, char* argv[])
{
    require(argc == 2, "the golden tags' path is the argument");
    goldenPath = argv[1];
    static constexpr uml::testing::NamedTest tests[] = {
        {"every-golden-tag-is-judged-as-the-file-says-it-is", everyGoldenTagIsJudgedAsTheFileSaysItIs},
        {"what-could-be-another-kernel-argument-or-not-text-is-refused",
         whatCouldBeAnotherKernelArgumentOrNotTextIsRefused},
        {"the-length-is-in-bytes-and-twelve-is-the-longest-tag", theLengthIsInBytesAndTwelveIsTheLongestTag},
        {"the-argument-is-the-prefix-and-the-tag", theArgumentIsThePrefixAndTheTag},
        {"a-tag-that-is-not-valid-and-a-recovery-boot-carry-nothing", aTagThatIsNotValidAndARecoveryBootCarryNothing},
        {"a-request-that-states-nothing-tells-nothing", aRequestThatStatesNothingTellsNothing},
        {"a-valid-tag-is-the-runs-and-says-nothing", aValidTagIsTheRunsAndSaysNothing},
        {"an-invalid-tag-is-dropped-with-a-line-and-never-fails-a-boot",
         anInvalidTagIsDroppedWithALineAndNeverFailsABoot},
        {"a-string-with-no-end-is-read-no-further-than-one-byte-over-the-limit",
         aStringWithNoEndIsReadNoFurtherThanOneByteOverTheLimit},
        {"a-request-that-ends-before-the-field-never-states-it", aRequestThatEndsBeforeTheFieldNeverStatesIt},
        {"the-field-is-placed-and-the-api-is-the-one-that-added-it",
         theFieldIsPlacedAndTheApiIsTheOneThatAddedIt},
    };
    return uml::testing::runNamedTests(tests);
}
