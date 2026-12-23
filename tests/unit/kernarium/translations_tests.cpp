// SPDX-License-Identifier: GPL-2.0-or-later

#include "KernariumTranslations.hpp"
#include "cpu/x86_64/jit/translated_code_files_config.hpp"
#include "named_tests.hpp"
#include "require.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

#include <fcntl.h>
#include <poll.h>
#include <sys/mman.h>
#include <unistd.h>

/* The file the JIT's writer makes is the one the request's documentation
 * names. */
static_assert(std::string_view {KERNARIUM_RUNTIME_TRANSLATION_OPENED_FILE} ==
    uml::cpu::x86_64::jit::translated_files_opened_name);

namespace {

using namespace kernarium::translations;
using uml::testing::require;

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
        std::string result;
        std::array<char, 512> buffer {};
        while (std::fgets(buffer.data(), static_cast<int>(buffer.size()), file_) != nullptr)
            result += buffer.data();
        std::fseek(file_, 0, SEEK_END);
        return result;
    }

private:
    std::FILE* file_;
};

/* A key of the test's own, made at run time. */
std::array<std::uint8_t, KERNARIUM_RUNTIME_TRANSLATION_KEY_BYTES> makeKey()
{
    std::array<std::uint8_t, KERNARIUM_RUNTIME_TRANSLATION_KEY_BYTES> key {};
    arc4random_buf(key.data(), key.size());
    return key;
}

kernarium_runtime_boot request(const char* directory, const std::uint8_t* key)
{
    kernarium_runtime_boot boot {};
    boot.struct_size = sizeof(boot);
    boot.x86_translation_directory = directory;
    boot.x86_translation_key = key;
    return boot;
}

constexpr std::size_t budget = 64U * 1024U * 1024U;

bool open_descriptor(int number) { return ::fcntl(number, F_GETFD) != -1; }

/* What a descriptor gives before its end, and whether it ends. */
std::vector<std::uint8_t> drain(int number)
{
    std::vector<std::uint8_t> bytes;
    for (;;) {
        struct pollfd wait {.fd = number, .events = POLLIN, .revents = 0};
        require(::poll(&wait, 1, 5000) == 1, "the key is there and its writing end is closed");
        std::array<std::uint8_t, 64> buffer {};
        const auto count = ::read(number, buffer.data(), buffer.size());
        require(count >= 0, "a read");
        if (count == 0)
            return bytes;
        bytes.insert(bytes.end(), buffer.begin(), buffer.begin() + count);
    }
}

void aStatedFolderAndKeyMakeAStore()
{
    Log log;
    const auto key = makeKey();
    const auto boot = request("/var/x/caches/code", key.data());
    auto store = open(boot, budget, log.file());
    require(store.has_value(), "a store");
    require(store->directory == "/var/x/caches/code", "the folder");
    require(store->number >= 3 && store->number == store->key.get(), "above the standard descriptors");
    require((::fcntl(store->number, F_GETFD) & FD_CLOEXEC) != 0, "closed in a program this one starts");
    const auto read = drain(store->number);
    require(read.size() == key.size() && std::memcmp(read.data(), key.data(), key.size()) == 0,
        "the pipe holds exactly the key and then ends");
    require(log.text().empty(), "no line");
}

void theArgumentsNameTheFolderAndTheNumber()
{
    Log log;
    const auto key = makeKey();
    const auto boot = request("/a", key.data());
    auto store = open(boot, budget, log.file());
    require(store.has_value(), "a store");
    const int number = store->number;
    std::vector<std::string> arguments {"first"};
    store->appendArguments(arguments);
    require(arguments.size() == 3 && arguments[0] == "first", "two more");
    require(arguments[1] == "--x86-code-cache=/a", "the folder");
    require(arguments[2] == "--x86-code-cache-key-fd=" + std::to_string(number), "the number");
    /* A later boot of the run names the same number, though the run has taken it. */
    store->handOver();
    std::vector<std::string> later;
    store->appendArguments(later);
    require(later.size() == 2 && later[1] == arguments[2], "the same arguments");
    ::close(number);
}

void theDescriptorIsClosedUnlessTheRunTookIt()
{
    Log log;
    const auto key = makeKey();
    const auto boot = request("/a", key.data());
    int number = -1;
    {
        auto store = open(boot, budget, log.file());
        require(store.has_value(), "a store");
        number = store->number;
        require(open_descriptor(number), "open");
    }
    require(!open_descriptor(number), "closed with the store");
    {
        auto store = open(boot, budget, log.file());
        require(store.has_value(), "a store");
        number = store->number;
        store->handOver();
    }
    require(open_descriptor(number), "the run's to close");
    ::close(number);
}

void theNumberIsNeverAStandardOne()
{
    const auto key = makeKey();
    const auto boot = request("/a", key.data());
    Log log;
    /* With all three standard descriptors closed the pipe's own ends take the
     * first two, so what is left below three is where a careless copy would go. */
    std::array<int, 3> saved {};
    for (int standard = 0; standard < 3; ++standard) {
        saved[static_cast<std::size_t>(standard)] = ::fcntl(standard, F_DUPFD_CLOEXEC, 100);
        require(saved[static_cast<std::size_t>(standard)] >= 100, "a copy of a standard descriptor");
    }
    for (int standard = 0; standard < 3; ++standard)
        ::close(standard);
    auto store = open(boot, budget, log.file());
    const int number = store ? store->number : -1;
    std::array<bool, 3> restored {};
    for (int standard = 0; standard < 3; ++standard) {
        restored[static_cast<std::size_t>(standard)] =
            ::dup2(saved[static_cast<std::size_t>(standard)], standard) == standard;
        ::close(saved[static_cast<std::size_t>(standard)]);
    }
    require(restored[0] && restored[1] && restored[2], "the standard descriptors again");
    require(number >= 3, "standard descriptors were free and stayed free");
}

void aRunWithoutTheJitKeepsNoneAndReadsNoKey()
{
    Log log;
    /* A page that cannot be read: reading the key would end the test. */
    void* page = ::mmap(nullptr, 16384, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
    require(page != MAP_FAILED, "a page");
    const auto boot = request("/a", static_cast<const std::uint8_t*>(page));
    require(!open(boot, 0, log.file()).has_value(), "none");
    require(log.text().empty(), "no line: the runtime says why it is on the gadgets");
    ::munmap(page, 16384);
}

void aRequestThatStatesNothingTellsNothing()
{
    Log log;
    require(!open(request(nullptr, nullptr), budget, log.file()).has_value(), "both null");
    kernarium_runtime_boot zeroed {};
    require(!open(zeroed, budget, log.file()).has_value(), "a zeroed request");
    require(log.text().empty(), "no line");
}

void oneWithoutTheOtherIsDroppedWithALine()
{
    const auto key = makeKey();
    Log folder;
    require(!open(request("/a", nullptr), budget, folder.file()).has_value(), "a folder alone");
    require(folder.text().find("stated together") != std::string::npos, "a line");
    Log alone;
    require(!open(request(nullptr, key.data()), budget, alone.file()).has_value(), "a key alone");
    require(alone.text().find("stated together") != std::string::npos, "a line");
}

void aFolderThatIsNotAnAbsolutePathIsDroppedWithALine()
{
    const auto key = makeKey();
    for (const char* directory : {"", "code", "./code", "~/code"}) {
        Log log;
        require(!open(request(directory, key.data()), budget, log.file()).has_value(), directory);
        require(log.text().find("not an absolute path") != std::string::npos, directory);
    }
    /* A string with no end is read no further than the longest path. */
    std::vector<char> endless(PATH_MAX, 'a');
    endless[0] = '/';
    Log log;
    require(!open(request(endless.data(), key.data()), budget, log.file()).has_value(), "no end");
    require(log.text().find("not an absolute path") != std::string::npos, "a line");
    /* One byte shorter is a path. */
    std::vector<char> longest(PATH_MAX, 'a');
    longest[0] = '/';
    longest[PATH_MAX - 1] = '\0';
    Log quiet;
    require(open(request(longest.data(), key.data()), budget, quiet.file()).has_value(), "the longest path");
}

void aRequestThatEndsBeforeTheFieldsNeverStatesThem()
{
    const auto key = makeKey();
    Log log;
    auto boot = request("/a", key.data());
    boot.struct_size = static_cast<std::uint32_t>(bootSizeBeforeTranslations);
    require(!open(boot, budget, log.file()).has_value(), "a request of API 70");
    boot.struct_size = static_cast<std::uint32_t>(sizeof(boot) - 1U);
    require(!open(boot, budget, log.file()).has_value(), "one byte short");
    boot.struct_size = static_cast<std::uint32_t>(sizeof(boot));
    require(open(boot, budget, log.file()).has_value(), "a request that covers both");
    require(log.text().empty(), "not read, so not reported");
}

void theFieldsAreTheLastOfTheRequestAndTheApiIsTheOneThatAddedThem()
{
    require(bootSizeBeforeTranslations >=
            offsetof(kernarium_runtime_boot, android_language) + sizeof(const char*),
        "they follow the language");
    require(bootSizeBeforeTranslations + sizeof(const char*) + sizeof(const std::uint8_t*) ==
            sizeof(kernarium_runtime_boot),
        "they end the request");
    require(KERNARIUM_RUNTIME_API_VERSION >= 71U, "the API that added them");
}

} // namespace

int main()
{
    static constexpr uml::testing::NamedTest tests[] = {
        {"a-stated-folder-and-key-make-a-store", aStatedFolderAndKeyMakeAStore},
        {"the-arguments-name-the-folder-and-the-number", theArgumentsNameTheFolderAndTheNumber},
        {"the-descriptor-is-closed-unless-the-run-took-it", theDescriptorIsClosedUnlessTheRunTookIt},
        {"the-number-is-never-a-standard-one", theNumberIsNeverAStandardOne},
        {"a-run-without-the-jit-keeps-none-and-reads-no-key", aRunWithoutTheJitKeepsNoneAndReadsNoKey},
        {"a-request-that-states-nothing-tells-nothing", aRequestThatStatesNothingTellsNothing},
        {"one-without-the-other-is-dropped-with-a-line", oneWithoutTheOtherIsDroppedWithALine},
        {"a-folder-that-is-not-an-absolute-path-is-dropped-with-a-line",
         aFolderThatIsNotAnAbsolutePathIsDroppedWithALine},
        {"a-request-that-ends-before-the-fields-never-states-them",
         aRequestThatEndsBeforeTheFieldsNeverStatesThem},
        {"the-fields-are-the-last-of-the-request-and-the-api-is-the-one-that-added-them",
         theFieldsAreTheLastOfTheRequestAndTheApiIsTheOneThatAddedThem},
    };
    return uml::testing::runNamedTests(tests);
}
