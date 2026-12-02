// SPDX-License-Identifier: GPL-2.0-or-later

#include "KernariumDisplayEdges.hpp"
#include "named_tests.hpp"
#include "require.hpp"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

using namespace kernarium::displayedges;
using uml::android::checkDisplayEdges;
using uml::android::DisplayEdgesVerdict;
using uml::android::displayEdgesArgument;
using uml::testing::require;

/* The golden vectors of the display edges protocol, which the host's and the
 * guest helper's own tests read too: the path is the test's argument. */
const char* goldenPath = nullptr;

struct Display {
    std::uint32_t width;
    std::uint32_t height;
};

struct BootRow {
    std::string name;
    std::string display;
    std::string value;
    std::string width;
    std::string height;
    std::string canonical;
    std::string verdict;
};

std::vector<std::string> split(const std::string& line)
{
    std::vector<std::string> fields;
    std::size_t start = 0;
    for (;;) {
        const auto tab = line.find('\t', start);
        if (tab == std::string::npos) {
            fields.push_back(line.substr(start));
            return fields;
        }
        fields.push_back(line.substr(start, tab - start));
        start = tab + 1U;
    }
}

struct Golden {
    std::map<std::string, Display> displays;
    std::vector<BootRow> rows;
};

Golden readGolden()
{
    std::ifstream file(goldenPath);
    require(file.is_open(), "the golden vectors could not be opened");
    Golden golden;
    std::string line;
    while (std::getline(file, line)) {
        if (line.empty() || line[0] == '#')
            continue;
        const auto fields = split(line);
        if (fields[0] == "display") {
            require(fields.size() == 5U, "a display row");
            golden.displays[fields[1]] = {
                static_cast<std::uint32_t>(std::stoul(fields[2])),
                static_cast<std::uint32_t>(std::stoul(fields[3]))};
        } else if (fields[0] == "boot") {
            require(fields.size() == 9U, "a boot row has nine fields: " + line);
            golden.rows.push_back(
                {fields[1], fields[2], fields[3] == "-" ? "" : fields[3],
                 fields[4], fields[5], fields[6], fields[8]});
        }
    }
    return golden;
}

/* A log that a test reads back. */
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

const std::string island = "1/804x1748/0,28,250,73/322,68/124/124/37";
const std::string longest =
    "1/16384x16384/r:-99999,99999,99999,99999/99999,99999/99999/99999/99999";
const std::string prefix {uml::android::displayEdgesPrefix};

/* The text the host makes from a canonical body and a size: "top=<top>
 * bottom=<bottom> rt=<rt> rb=<rb> pad=<pad>" becomes the fields after the size,
 * each as it is written there. */
std::string madeFrom(const std::string& canonical, const std::string& width, const std::string& height)
{
    std::string value = "1/" + width + "x" + height;
    std::size_t start = 0;
    while (start < canonical.size()) {
        auto end = canonical.find(' ', start);
        if (end == std::string::npos)
            end = canonical.size();
        const auto field = canonical.substr(start, end - start);
        value += "/" + field.substr(field.find('=') + 1U);
        start = end + 1U;
    }
    return value;
}

std::string verdictOf(const std::string& value)
{
    return std::string {
        uml::android::displayEdgesVerdictName(checkDisplayEdges(value).verdict)};
}

/* Every `boot` row of the golden file, as a reader of the boot form judges it:
 * the size, the grammar and the range of W and H are this reader's; whether the
 * body suits a display is the guest's, so a row that names a display and is
 * refused for its range may pass here, with the width and height it states. */
void everyGoldenValueIsJudgedAsTheFileSaysItIs()
{
    const auto golden = readGolden();
    std::map<std::string, int> verdicts;
    for (const auto& row : golden.rows) {
        const auto check = checkDisplayEdges(row.value);
        const std::string got {uml::android::displayEdgesVerdictName(check.verdict)};
        const bool atDisplay = row.display != "-";
        verdicts[row.verdict] += 1;
        if (row.verdict == "made" || row.verdict == "accepted") {
            require(check.verdict == DisplayEdgesVerdict::accepted, row.name + ": " + got);
            require(check.canonicalBody == row.canonical, row.name + ": the canonical body");
            require(std::to_string(check.width) == row.width, row.name + ": the width");
            require(std::to_string(check.height) == row.height, row.name + ": the height");
            if (atDisplay) {
                const auto& display = golden.displays.at(row.display);
                require(check.width == display.width && check.height == display.height,
                    row.name + ": a value accepted at a display states its size");
            }
            /* The host makes exactly these; the other form is the file's own. */
            require((row.verdict == "made") ==
                        (row.value == madeFrom(row.canonical, row.width, row.height)),
                row.name + ": made or accepted");
        } else if (row.verdict == "refused:size") {
            require(check.verdict == DisplayEdgesVerdict::size, row.name + ": " + got);
        } else if (row.verdict == "refused:syntax") {
            require(check.verdict == DisplayEdgesVerdict::syntax, row.name + ": " + got);
        } else {
            require(row.verdict == "refused:range", row.name + ": a verdict this test does not know");
            if (atDisplay) {
                /* This reader may accept what the guest refuses for the display; it
                 * never reads another size than the row states. */
                require(check.verdict == DisplayEdgesVerdict::accepted ||
                            check.verdict == DisplayEdgesVerdict::range,
                    row.name + ": " + got);
                require(check.canonicalBody == row.canonical, row.name + ": the canonical body");
                require(std::to_string(check.width) == row.width &&
                            std::to_string(check.height) == row.height,
                    row.name + ": the size the value states");
            } else {
                require(check.verdict == DisplayEdgesVerdict::range, row.name + ": " + got);
                require(check.canonicalBody == row.canonical, row.name + ": the canonical body");
            }
        }
    }
    require(golden.rows.size() >= 300U, "the golden file has too few boot rows");
    for (const char* verdict :
         {"made", "accepted", "refused:size", "refused:syntax", "refused:range"})
        require(verdicts[verdict] >= 5, std::string {"too few rows with the verdict "} + verdict);
}

/* What a file cannot hold: a byte that is not ASCII is not a digit, and the
 * length is counted in bytes. */
void bytesThatAreNotAsciiAreNotDigitsAndTheLengthIsInBytes()
{
    require(verdictOf("1/804x1748/-/-/\xd9\xa0/0/0") == "syntax", "an Arabic-Indic digit");
    require(verdictOf("1/\xd9\xa8\xd9\xa0\xd9\xa4x1748/-/-/0/0/0") == "syntax", "Arabic-Indic digits for W");
    require(verdictOf("1/804x1748/-/-/0/0/0\xc3\xa9") == "syntax", "a letter after the value");
    std::string two;
    for (int index = 0; index < 40; ++index)
        two += "\xc3\xa9";
    require(two.size() == 80U && verdictOf(two) == "syntax", "eighty bytes are read, and are no value");
    two += "\xc3\xa9";
    require(two.size() == 82U && verdictOf(two) == "size", "forty-one characters are eighty-two bytes");
    /* A NUL ends a C string and no value, but a view over one is judged as it is. */
    require(verdictOf(std::string {"1/804x1748/-/-/0/0/0\0", 21U}) == "syntax", "a NUL byte");
    require(verdictOf(std::string {"1/804x1748/-/-/0/0/\0", 20U}) == "syntax", "a NUL for a digit");
}

void theLongestValueIsSeventyBytesAndEightyAreRead()
{
    require(longest.size() == uml::android::displayEdgesLongestBytes, "the longest value");
    require(uml::android::displayEdgesMaximumBytes == 80U, "the longest that is read");
    require(checkDisplayEdges(longest).verdict == DisplayEdgesVerdict::accepted, "the longest value");
    /* No value of the grammar is longer: one more byte of any kind fails it. */
    require(verdictOf(longest + "9") == "syntax", "one byte over");
    require(verdictOf(longest + std::string(10, '/')) == "syntax", "eighty bytes");
    require(verdictOf(longest + std::string(11, '/')) == "size", "eighty-one bytes");
    require(verdictOf(std::string(4096, '1')) == "size", "a long string is refused for its size first");
    /* The argument that carries it is the prefix and the value. */
    require(displayEdgesArgument(longest, false).size() == prefix.size() + longest.size(), "the argument's length");
}

void theArgumentIsThePrefixAndTheValue()
{
    require(prefix == "androidboot.kernarium.edges=", "the prefix");
    require(displayEdgesArgument(island, false) == prefix + island, "the island");
    /* Recovery has its own ramdisk and no framework to tell. */
    require(displayEdgesArgument(island, true).empty(), "recovery carries none");
    /* Nothing and what is not a value are never carried. */
    require(displayEdgesArgument("", false).empty(), "an empty value");
    for (const char* bad : {"off", "1/804x1748/off", "1/804x1748/-/-/0/0", "1/0x1748/-/-/0/0/0",
             "1/804x1748/-/-/0/0/0 ", " 1/804x1748/-/-/0/0/0", "1/804x1748/top=-/-/0/0/0"})
        require(displayEdgesArgument(bad, false).empty(), bad);
    /* The argument has no space and no `=` past its own: init splits on both. */
    const auto argument = displayEdgesArgument(island, false);
    require(argument.find(' ') == std::string::npos, "no space");
    require(argument.find('=') == prefix.size() - 1U, "one `=`");
}

kernarium_runtime_boot request(const char* value)
{
    kernarium_runtime_boot boot {};
    boot.struct_size = static_cast<std::uint32_t>(sizeof(boot));
    boot.android_display_edges = value;
    return boot;
}

void aRequestThatStatesNothingTellsNothing()
{
    Log log;
    require(requestedValue(request(nullptr), log.file()).empty(), "null");
    require(requestedValue(request(""), log.file()).empty(), "an empty string");
    kernarium_runtime_boot zeroed {};
    zeroed.struct_size = static_cast<std::uint32_t>(sizeof(zeroed));
    require(requestedValue(zeroed, log.file()).empty(), "a zeroed request");
    require(log.text().empty(), "a request that states nothing says nothing");
}

void aValidValueIsTheFirstBootsAndSaysNothing()
{
    Log log;
    require(requestedValue(request(island.c_str()), log.file()) == island, "the island");
    require(requestedValue(request(longest.c_str()), log.file()) == longest, "the longest value");
    require(log.text().empty(), "a valid value says nothing");
}

/* A feature never fails a boot: what is not a value is dropped with a line,
 * and the request goes on as if it had stated nothing. */
void anInvalidValueIsDroppedWithALineAndNeverFailsABoot()
{
    for (const auto& [value, verdict] : std::vector<std::pair<std::string, std::string>> {
             {"off", "syntax"},
             {"1/804x1748/-/-/0/0", "syntax"},
             {"1/804x1748/-/-/0/0/0 ", "syntax"},
             {"1/0x1748/-/-/0/0/0", "range"},
             {"1/16385x1748/-/-/0/0/0", "range"},
             {std::string(81, 'a'), "size"},
             {std::string(5000, '1'), "size"}}) {
        Log log;
        require(requestedValue(request(value.c_str()), log.file()).empty(), value);
        require(log.text() ==
                    "Kernarium: ignoring an invalid display edges value (" + verdict + ")\n",
            log.text());
        /* The value is never in the line: the line is for the log of a run. */
        require(log.text().find(value) == std::string::npos || value.size() < 8U, "the line holds the value");
    }
}

/* The string is the caller's: nothing past the longest value, and one byte
 * more, is read, so a string with no end inside the limit is refused for its
 * size and the read stays inside a buffer of exactly that many bytes. */
void aStringWithNoEndIsReadNoFurtherThanOneByteOverTheLimit()
{
    char buffer[uml::android::displayEdgesMaximumBytes + 1U];
    std::memset(buffer, '1', sizeof(buffer));
    Log log;
    require(requestedValue(request(buffer), log.file()).empty(), "no end");
    require(log.text() == "Kernarium: ignoring an invalid display edges value (size)\n", log.text());
    NextBoot next;
    require(next.set(buffer, log.file()) == -EINVAL, "no end, by the setter");
}

void aRequestThatEndsBeforeTheFieldNeverStatesIt()
{
    Log log;
    auto boot = request(island.c_str());
    /* An older application's request ends at the safe word; the bytes past its
     * struct_size are not its own, and whatever they hold is not read. */
    boot.struct_size = static_cast<std::uint32_t>(bootSizeBeforeDisplayEdges);
    require(requestedValue(boot, log.file()).empty(), "a request of API 52");
    boot.struct_size = static_cast<std::uint32_t>(
        bootSizeBeforeDisplayEdges + sizeof(boot.android_display_edges) - 1U);
    require(requestedValue(boot, log.file()).empty(), "a request one byte short");
    boot.struct_size = static_cast<std::uint32_t>(
        bootSizeBeforeDisplayEdges + sizeof(boot.android_display_edges));
    require(requestedValue(boot, log.file()) == island, "a request that covers it");
    /* An invalid value in a request that does not cover the field is not read,
     * and so is not reported. */
    boot = request("off");
    boot.struct_size = static_cast<std::uint32_t>(bootSizeBeforeDisplayEdges);
    require(requestedValue(boot, log.file()).empty() && log.text().empty(), "not read");
}

void theFieldIsTheLastMemberAndTheApiIsTheOneThatAddedIt()
{
    /* Nothing may follow the field unnoticed: a request that ends before a later
     * field would state it too. */
    require(bootSizeBeforeDisplayEdges + sizeof(void*) == sizeof(kernarium_runtime_boot),
        "the field is the last member");
    require(KERNARIUM_RUNTIME_API_VERSION >= 53U, "the API that added it");
}

void aRunBeginsWithItsRequestsValue()
{
    NextBoot next;
    require(next.current().empty() && next.argument(false, true).empty() && next.argument(false, false).empty(),
        "nothing before a run");
    next.begin(island);
    require(next.current() == island && next.requested() == island, "the request's value");
    require(next.argument(false, true) == prefix + island, "the first boot's argument");
    require(next.argument(false, false) == prefix + island, "and what a restart carries until the setter is called");
    require(next.argument(true, true).empty() && next.argument(true, false).empty(), "none for recovery");
    next.begin({});
    require(next.argument(false, true).empty() && next.argument(false, false).empty(), "a request that states nothing");
}

/* The request states the first boot's value: a call that arrives while the run
 * is still being set up, before that boot composes, gives the restarts theirs
 * and leaves the first boot alone. */
void aCallDuringSetupLeavesTheFirstBootWithTheRequestsValue()
{
    Log log;
    const std::string other = "1/932x1356/r:0,57,135,78/372,68/118/118/35";
    NextBoot next;
    next.begin(island);
    require(next.set(other.c_str(), log.file()) == 0, "a valid value, during setup");
    require(next.argument(false, true) == prefix + island, "the first boot carries the request's value");
    require(next.argument(false, false) == prefix + other, "the restart carries the value set");
    /* Nor does clearing, or a value that is not valid, reach the first boot. */
    require(next.set(nullptr, log.file()) == 0, "cleared");
    require(next.argument(false, true) == prefix + island && next.argument(false, false).empty(), "cleared for restarts");
    require(next.set("1/804x1748/-/-/0/0", log.file()) == -EINVAL, "refused");
    require(next.argument(false, true) == prefix + island && next.argument(false, false).empty(), "refused for restarts");
    /* The next run's request replaces both. */
    next.begin(other);
    require(next.argument(false, true) == prefix + other && next.argument(false, false) == prefix + other, "a new run");
    /* A request that states nothing keeps the first boot without, whatever is set. */
    next.begin({});
    require(next.set(island.c_str(), log.file()) == 0, "set during setup");
    require(next.argument(false, true).empty() && next.argument(false, false) == prefix + island, "none, then the value");
}

/* The application keeps the value current: each restart composes its argument
 * from the value held then, and the last call before it wins. */
void theSetterGivesEveryLaterBootItsValue()
{
    Log log;
    NextBoot next;
    next.begin(island);
    const std::string other = "1/932x1356/r:0,57,135,78/372,68/118/118/35";
    require(next.set(other.c_str(), log.file()) == 0, "a valid value");
    require(next.argument(false, false) == prefix + other, "the boot after it");
    require(next.argument(false, false) == prefix + other, "and the boot after that: it stays until the next call");
    require(next.set(island.c_str(), log.file()) == 0 && next.argument(false, false) == prefix + island, "replaced");
    /* Null and the empty string say none. */
    require(next.set(nullptr, log.file()) == 0 && next.argument(false, false).empty(), "null says none");
    require(next.set(island.c_str(), log.file()) == 0, "set again");
    require(next.set("", log.file()) == 0 && next.argument(false, false).empty(), "an empty string says none");
    /* A recovery boot carries none, and the value is still held for the boots after it. */
    require(next.set(island.c_str(), log.file()) == 0, "set once more");
    require(next.argument(true, false).empty(), "recovery");
    require(next.argument(false, false) == prefix + island, "and the boot after recovery");
    require(log.text().empty(), "a valid value says nothing");
}

/* A value that is not valid is refused and dropped with a line, and the next
 * boot is told nothing: a stale shape would be worse than none. */
void anInvalidSetterValueClearsWhatWasHeldAndIsRefused()
{
    Log log;
    NextBoot next;
    next.begin(island);
    require(next.set("1/804x1748/-/-/0/0", log.file()) == -EINVAL, "refused");
    require(next.current().empty() && next.argument(false, false).empty(), "nothing is carried");
    require(log.text() == "Kernarium: ignoring an invalid display edges value (syntax)\n", log.text());
    require(next.set(island.c_str(), log.file()) == 0 && next.argument(false, false) == prefix + island, "and valid again");
    require(next.set("1/0x1748/-/-/0/0/0", log.file()) == -EINVAL && next.argument(false, false).empty(), "a range");
    require(next.set(std::string(200, '/').c_str(), log.file()) == -EINVAL, "a size");
}

/* The application calls the setter from its own threads while a restart
 * composes: every answer is one of the values set, whole. The writer starts
 * only after the reader has answered once, and the reader answers until the
 * writer is done, so the test cannot pass on no answer at all. */
void aCallThatRacesAComposeIsAnsweredWholeByOneBootOrTheNext()
{
    NextBoot next;
    const std::vector<std::string> values {island, longest,
        "1/932x1356/r:0,57,135,78/372,68/118/118/35", ""};
    next.begin(island);
    std::atomic<bool> stop {false};
    std::atomic<bool> answered {false};
    std::thread writer([&] {
        Log log;
        /* A bound on the wait: the reader answers at once or the test fails. */
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
        while (!answered.load() && std::chrono::steady_clock::now() < deadline)
            std::this_thread::yield();
        require(answered.load(), "the reader answered");
        for (int round = 0; round < 20000; ++round)
            require(next.set(values[static_cast<std::size_t>(round) % values.size()].c_str(), log.file()) == 0,
                "a valid value");
        stop = true;
    });
    std::set<std::string> allowed;
    for (const auto& value : values)
        allowed.insert(value.empty() ? std::string {} : prefix + value);
    do {
        const auto argument = next.argument(false, false);
        require(allowed.contains(argument), "a torn argument: " + argument);
        answered = true;
    } while (!stop.load());
    writer.join();
}

} // namespace

int main(int argc, char* argv[])
{
    require(argc == 2, "the golden vectors' path is the argument");
    goldenPath = argv[1];
    static constexpr uml::testing::NamedTest tests[] = {
        {"every-golden-value-is-judged-as-the-file-says-it-is",
         everyGoldenValueIsJudgedAsTheFileSaysItIs},
        {"bytes-that-are-not-ascii-are-not-digits-and-the-length-is-in-bytes",
         bytesThatAreNotAsciiAreNotDigitsAndTheLengthIsInBytes},
        {"the-longest-value-is-seventy-bytes-and-eighty-are-read",
         theLongestValueIsSeventyBytesAndEightyAreRead},
        {"the-argument-is-the-prefix-and-the-value", theArgumentIsThePrefixAndTheValue},
        {"a-request-that-states-nothing-tells-nothing", aRequestThatStatesNothingTellsNothing},
        {"a-valid-value-is-the-first-boots-and-says-nothing",
         aValidValueIsTheFirstBootsAndSaysNothing},
        {"an-invalid-value-is-dropped-with-a-line-and-never-fails-a-boot",
         anInvalidValueIsDroppedWithALineAndNeverFailsABoot},
        {"a-string-with-no-end-is-read-no-further-than-one-byte-over-the-limit",
         aStringWithNoEndIsReadNoFurtherThanOneByteOverTheLimit},
        {"a-request-that-ends-before-the-field-never-states-it",
         aRequestThatEndsBeforeTheFieldNeverStatesIt},
        {"the-field-is-the-last-member-and-the-api-is-the-one-that-added-it",
         theFieldIsTheLastMemberAndTheApiIsTheOneThatAddedIt},
        {"a-run-begins-with-its-requests-value", aRunBeginsWithItsRequestsValue},
        {"a-call-during-setup-leaves-the-first-boot-with-the-requests-value",
         aCallDuringSetupLeavesTheFirstBootWithTheRequestsValue},
        {"the-setter-gives-every-later-boot-its-value", theSetterGivesEveryLaterBootItsValue},
        {"an-invalid-setter-value-clears-what-was-held-and-is-refused",
         anInvalidSetterValueClearsWhatWasHeldAndIsRefused},
        {"a-call-that-races-a-compose-is-answered-whole-by-one-boot-or-the-next",
         aCallThatRacesAComposeIsAnsweredWholeByOneBootOrTheNext},
    };
    return uml::testing::runNamedTests(tests);
}
