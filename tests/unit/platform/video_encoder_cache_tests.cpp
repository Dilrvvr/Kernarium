// SPDX-License-Identifier: GPL-2.0-or-later
#include "apple/video_encoder_internal.hpp"
#include "hardware_lock.hpp"
#include "require.hpp"
#include "scratch_directory.hpp"
#include "scripted_encoder_host.hpp"
#include "video_encoder.hpp"

#include <fcntl.h>
#include <mach-o/dyld.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

extern char** environ;

/* The encoder's capability cache, through the processes that use it.
 *
 * Discovery encodes for minutes and opens hundreds of hardware sessions, so a
 * process that finds a valid cache skips it, and a process that finds anything
 * else (nothing, a file of another host or revision, a file that is not what a
 * writer of this revision stores) discovers again and leaves a valid file
 * behind.
 *
 * The hardware runs once: a child process discovers on the host through
 * `videoEncodeCapabilities()` and leaves the file, which is what a hardware
 * discovery adds that nothing else does (the real answers, the file the
 * product writes from them, the floor on what the host lists). Every other case
 * runs in this process, on the product's service with the product's own reader
 * and writer of the file, over a scripted host in place of VideoToolbox, because
 * what a process makes of a file does not depend on who answered the probes:
 * the reader and writer never see a session. The file those cases start from is
 * the one the hardware wrote. */

namespace {
using namespace uml::platform;
using uml::testing::require;
namespace fs = std::filesystem;

const char* codecName(VideoCodec codec)
{
    switch (codec) {
    case VideoCodec::h264: return "h264";
    case VideoCodec::hevc: return "hevc";
    case VideoCodec::jpeg: return "jpeg";
    case VideoCodec::vp9: return "vp9";
    }
    return "?";
}

// Everything the capabilities state, as text. The measured frame rates are
// last on their own line: they are measurements, so two discoveries differ in
// them and a cache is the only thing that repeats them.
std::string describe(const std::vector<VideoEncodeCapability>& capabilities)
{
    std::ostringstream out;
    for (const auto& c : capabilities) {
        out << codecName(c.codec) << " size " << c.minimumWidth << "x" << c.minimumHeight << ".." << c.maximumWidth << "x" << c.maximumHeight
            << " align " << c.sizeAlignment << " bitrate " << c.maximumBitrate << " qp " << c.minimumQp << ".." << c.maximumQp
            << " b " << c.maximumBFrames << " layers " << c.maximumTemporalLayers << " entropy " << c.entropyModeSelectable
            << " hdr " << c.hdrStaticMetadata << " sessions " << c.concurrentSessions << " rc";
        for (const auto mode : c.rateControls) out << ' ' << int(mode);
        out << " profiles";
        for (const auto& p : c.profiles) {
            out << " [" << int(p.profile) << " level " << p.maximumLevel << (p.levelSelectable ? "s" : "f") << " in";
            for (const auto layout : p.inputs) out << ' ' << int(layout);
            out << ']';
        }
        out << '\n';
    }
    for (const auto& c : capabilities)
        out << codecName(c.codec) << " fps " << c.measuredFramesPerSecond720p << " " << c.measuredFramesPerSecond1080p << '\n';
    return out.str();
}

// ---- The child.

int child()
{
    const auto capabilities = videoEncodeCapabilities();
    std::fputs(describe(capabilities).c_str(), stdout);
    std::fflush(stdout);
    // The discovery of a process that finds nothing has ended with its answer; the wait makes
    // sure no session is left opening when the process exits.
    if (!apple_encoder::settleDiscovery(std::chrono::seconds(60))) {
        std::fprintf(stderr, "the discovery did not end within its bound\n");
        return 4;
    }
    return capabilities.empty() ? 3 : 0;
}

// ---- The parent.

std::string executablePath()
{
    std::uint32_t size = 0;
    (void)_NSGetExecutablePath(nullptr, &size);
    std::string path(size, '\0');
    require(_NSGetExecutablePath(path.data(), &size) == 0, "executable path");
    path.resize(std::strlen(path.c_str()));
    return fs::canonical(path).string();
}

struct Result {
    std::string output;
    int status {-1};
    double seconds {};
};

// Runs this binary as the child with the cache variable set (or unset when
// `cache` is null). Waits at most `bound` seconds and kills the child it
// started if the bound passes.
Result runChild(const char* cache, unsigned bound)
{
    static const std::string self = executablePath();
    std::vector<std::string> environment;
    for (char** entry = environ; entry && *entry; ++entry)
        if (std::strncmp(*entry, "UML_VIDEO_ENCODE_CACHE=", 23) != 0) environment.emplace_back(*entry);
    if (cache) environment.push_back(std::string("UML_VIDEO_ENCODE_CACHE=") + cache);
    std::vector<char*> envp;
    for (auto& entry : environment) envp.push_back(entry.data());
    envp.push_back(nullptr);

    int pipes[2];
    require(::pipe(pipes) == 0, "pipe");
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, pipes[1], STDOUT_FILENO);
    posix_spawn_file_actions_addclose(&actions, pipes[0]);
    posix_spawn_file_actions_addclose(&actions, pipes[1]);
    char* argv[] = {const_cast<char*>(self.c_str()), const_cast<char*>("--child"), nullptr};
    pid_t pid = 0;
    const auto start = std::chrono::steady_clock::now();
    require(posix_spawn(&pid, self.c_str(), &actions, nullptr, argv, envp.data()) == 0, "spawn");
    posix_spawn_file_actions_destroy(&actions);
    ::close(pipes[1]);

    Result result;
    const auto deadline = start + std::chrono::seconds(bound);
    char buffer[4096];
    bool open = true;
    while (open && std::chrono::steady_clock::now() < deadline) {
        pollfd descriptor {pipes[0], POLLIN, 0};
        if (::poll(&descriptor, 1, 200) <= 0) continue;
        const auto got = ::read(pipes[0], buffer, sizeof buffer);
        if (got > 0) result.output.append(buffer, std::size_t(got));
        else open = false;
    }
    ::close(pipes[0]);
    if (open) {
        // The bound passed: the child is the one this test started.
        ::kill(pid, SIGKILL);
        (void)::waitpid(pid, &result.status, 0);
        require(false, "the child did not finish within its bound");
    }
    while (std::chrono::steady_clock::now() < deadline + std::chrono::seconds(10)) {
        const auto done = ::waitpid(pid, &result.status, WNOHANG);
        if (done == pid) break;
        usleep(20'000);
    }
    result.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    return result;
}

std::string slurp(const fs::path& path)
{
    std::ifstream file(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(file), {}};
}

void write(const fs::path& path, const std::string& text)
{
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    file << text;
    require(bool(file), "write the cache file");
}

// Replaces the first `from` after `after` with `to`.
std::string replaceFirst(std::string text, const std::string& from, const std::string& to, std::size_t after = 0)
{
    const auto at = text.find(from, after);
    require(at != std::string::npos, ("the cache has no " + from).c_str());
    text.replace(at, from.size(), to);
    return text;
}

// The text of the first h264 line with the maximum width replaced.
std::string withWidth(std::string text, const std::string& width)
{
    const auto at = text.find("h264 size ");
    require(at != std::string::npos, "an h264 line");
    const auto dots = text.find("..", at);
    const auto x = text.find('x', dots);
    text.replace(dots + 2, x - dots - 2, width);
    return text;
}

// The minimum width and height that the first line of `codec` reports.
std::pair<unsigned, unsigned> minimumOf(const std::string& text, const char* codec)
{
    const std::string prefix = std::string(codec) + " size ";
    const auto at = text.find(prefix);
    require(at != std::string::npos, "a line for the codec");
    unsigned width = 0, height = 0;
    require(std::sscanf(text.c_str() + at + prefix.size(), "%ux%u", &width, &height) == 2, "a size on the line");
    return {width, height};
}

// No video codec lists a picture below the floor.
void requireFloor(const std::string& text, const char* what)
{
    for (const char* codec : {"h264", "hevc"}) {
        if (text.find(std::string(codec) + " size ") == std::string::npos) continue;
        const auto [width, height] = minimumOf(text, codec);
        require(width >= kVideoEncodeMinimumSide && height >= kVideoEncodeMinimumSide, what);
    }
}

void requireValidCache(const fs::path& path)
{
    const auto text = slurp(path);
    require(!text.empty() && text.front() == '{', "the cache is a JSON object");
    require(text.find("\"revision\":") != std::string::npos && text.find("\"host\":\"") != std::string::npos &&
            text.find("\"codecs\":[") != std::string::npos, "with a revision, a host and codecs");
}

// What one process makes of the cache file, on the product's service with the product's reader and
// writer, over a scripted host: `sessions` is what the host gives a measurement of the concurrent
// sessions (a discovery needs some; a process that reads a file asks for none, so that it opens no
// session and rewrites nothing). The service's thread is joined before the process goes on.
struct StandIn {
    std::string output;
    std::size_t probes {};          // trial encodes the host answered
    unsigned discoveries {};        // discoveries started
    unsigned sessionCalls {};       // measurements of the concurrent sessions
    unsigned sessionsOpened {};     // what a real host would have opened for them
    unsigned noSession {};          // trial encodes the host gave no session to
};

StandIn standIn(unsigned sessions)
{
    uml::testing::Host host;
    host.sessions = sessions;
    host.waitMilliseconds = 30'000;
    // A host that is slow to open sessions: the measurement a hit makes afterwards ends after the
    // answer was first available, so an answer read before the thread ends is the file's count.
    host.onSessions = [] { std::this_thread::sleep_for(std::chrono::milliseconds(20)); };
    auto hooks = host.hooks();
    const auto product = apple_encoder::productionDiscoveryHooks();
    hooks.load = product.load;
    hooks.store = product.store;
    StandIn result;
    {
        const auto service = apple_encoder::makeDiscoveryService(std::move(hooks));
        // The first query starts the discovery and waits for its answer. A hit is answered with
        // the file's counts, and the sessions are measured afterwards on the thread that is joined
        // next, so the answer that is described is read once that thread has ended.
        (void)service->query();
        host.join();
        result.output = describe(service->query());
    }
    result.probes = host.asked.size();
    result.discoveries = host.discoveries;
    result.sessionCalls = host.sessionCalls;
    result.sessionsOpened = host.sessionsOpened;
    result.noSession = host.noSession;
    // The counter is the one the figures of the hardware are compared with: a session for every
    // trial encode that got one, and what each measurement held together.
    require(result.sessionsOpened == result.probes - result.noSession + sessions * result.sessionCalls,
            "the scripted host counts the sessions a real host would have opened");
    return result;
}

unsigned totalSessionsOpened = 0;
unsigned totalDiscoveries = 0;

StandIn discoveredBy(const char* what, const StandIn& result)
{
    require(result.discoveries == 1 && result.probes > 0, what);
    totalSessionsOpened += result.sessionsOpened;
    ++totalDiscoveries;
    return result;
}

// The text of the file with every session count replaced.
std::string withSessions(std::string text, unsigned count)
{
    const std::string key = "\"concurrentSessions\":";
    std::size_t at = 0;
    unsigned replaced = 0;
    while ((at = text.find(key, at)) != std::string::npos) {
        at += key.size();
        auto end = at;
        while (end < text.size() && std::isdigit(static_cast<unsigned char>(text[end]))) ++end;
        const auto number = std::to_string(count);
        text.replace(at, end - at, number);
        at += number.size();
        ++replaced;
    }
    require(replaced > 0, "the cache states session counts");
    return text;
}

// The text of describe() with every session count replaced.
std::string describeSessions(std::string text, unsigned count)
{
    const std::string key = " sessions ";
    std::size_t at = 0;
    while ((at = text.find(key, at)) != std::string::npos) {
        at += key.size();
        auto end = at;
        while (end < text.size() && std::isdigit(static_cast<unsigned char>(text[end]))) ++end;
        const auto number = std::to_string(count);
        text.replace(at, end - at, number);
        at += number.size();
    }
    return text;
}

// `hardware`: the first discovery is the host's, in a child process. Without it a scripted host
// makes that first file, which runs every other case on a machine that cannot give a session.
void run(const fs::path& directory, bool hardware)
{
    const auto cache = directory / "capabilities.json";
    const std::string cachePath = cache.string();
    constexpr unsigned kBound = 240;
    require(::setenv("UML_VIDEO_ENCODE_CACHE", cachePath.c_str(), 1) == 0, "the cache variable");

    // HARDWARE, the only discovery on the host. No file: the child discovers, answers, and leaves a
    // cache, and a process that finds no hardware encoder at all reports none and fails here.
    fs::remove(cache);
    Result fresh;
    if (hardware) {
        fresh = runChild(cachePath.c_str(), kBound);
        require(fresh.status == 0, "the first child succeeds");
        std::printf("discovery on the host: %.1f s\n", fresh.seconds);
        std::fflush(stdout);
    } else {
        fresh.status = 0;
        fresh.output = discoveredBy("a scripted host", standIn(8)).output;
    }
    require(!fresh.output.empty(), "and reports capabilities");
    requireValidCache(cache);
    requireFloor(fresh.output, "discovery lists a video picture below the floor");
    const auto stored = slurp(cache);

    // HARDWARE, a hit, which discovers nothing: a process of its own that finds the file answers
    // from it through the product's own service, and ends when the measurement of the sessions that
    // follows a hit has ended. This is the one case in which the process-wide service meets the
    // cache file, and the sessions it measures are real. The counts are left out of the comparison:
    // a hit may raise them, and the measurements that a discovery would have repeated are not.
    if (hardware) {
        const auto hit = runChild(cachePath.c_str(), kBound);
        require(hit.status == 0, "a child that finds the cache succeeds");
        require(describeSessions(hit.output, 0) == describeSessions(fresh.output, 0),
                "and reports what the file states, measurements included");
        require(withSessions(slurp(cache), 0) == withSessions(stored, 0), "and leaves the rest of the file");
        std::printf("a process that finds the cache: %.1f s\n", hit.seconds);
        std::fflush(stdout);
        write(cache, stored); // what the cases below start from
    }

    // A valid file: a process reports exactly what was stored, measurements included, without asking
    // the host anything, and does not rewrite the file. (A host that gives no more sessions than the
    // file states leaves it alone.)
    const auto reused = standIn(0);
    require(reused.discoveries == 0 && reused.probes == 0, "a valid cache is not discovered again");
    require(reused.output == fresh.output, "a valid cache is reused as it is, measurements included");
    require(slurp(cache) == stored, "and left alone");

    // What the file says is what a process reports: change a value and the change shows, which
    // proves the process read the file and did not rediscover.
    const auto digitsAt = stored.find("\"maximumWidth\":") + std::strlen("\"maximumWidth\":");
    auto digitsEnd = digitsAt;
    while (digitsEnd < stored.size() && std::isdigit(static_cast<unsigned char>(stored[digitsEnd]))) ++digitsEnd;
    auto edited = stored;
    edited.replace(digitsAt, digitsEnd - digitsAt, "1234");
    write(cache, edited);
    const auto followed = standIn(0);
    require(followed.discoveries == 0 && followed.probes == 0, "an edited valid cache is not discovered again");
    require(followed.output == withWidth(fresh.output, "1234"), "the process reports what the file says");
    require(slurp(cache) == edited, "and does not replace a valid file");

    // A count below what the host gives is measured once after a hit, and raises the published count
    // and the file's. It never lowers them, and a measurement that opens no session changes nothing.
    {
        const auto low = withSessions(stored, 1);
        write(cache, low);
        const auto none = standIn(0);
        require(none.discoveries == 0 && none.output == describeSessions(fresh.output, 1),
                "a measurement that opens no session leaves the counts");
        require(slurp(cache) == low, "and the file");
        const auto raised = standIn(5);
        require(raised.discoveries == 0 && raised.probes == 0 && raised.sessionCalls > 0, "a count below the limit is measured");
        require(raised.output == describeSessions(fresh.output, 5), "and the published count is raised");
        require(slurp(cache) == withSessions(stored, 5), "and so is the file's");
        const auto lowered = standIn(2);
        require(lowered.sessionCalls > 0 && lowered.output == describeSessions(fresh.output, 5), "a lower measurement lowers nothing");
        require(slurp(cache) == withSessions(stored, 5), "in the file either");
    }

    // Files that cannot be vouched for are not used, and are replaced.
    struct Case {
        const char* what;
        std::string text;
    };
    std::vector<Case> invalid;
    invalid.push_back({"not JSON", "this is not a capability cache\n"});
    invalid.push_back({"another host", replaceFirst(edited, "\"host\":\"", "\"host\":\"elsewhere/")});
    invalid.push_back({"another revision", replaceFirst(edited, "\"revision\":", "\"revision\":9")});
    {
        // Files of a released build, which may hold a result that lacked the answer of a probe,
        // carry revision 5; this build's carry 6.
        require(edited.find("\"revision\":6") != std::string::npos, "this build writes revision 6");
        invalid.push_back({"the revision before this one", replaceFirst(edited, "\"revision\":6", "\"revision\":5")});
    }
    invalid.push_back({"a value out of range", replaceFirst(edited, "\"minimumQp\":", "\"minimumQp\":9")});
    invalid.push_back({"a missing field", replaceFirst(edited, "\"sizeAlignment\":", "\"sizeAlignmentX\":")});
    {
        // A result that lists a video picture below the floor, as one written before the floor was.
        const auto key = std::string("\"minimumWidth\":");
        const auto at = edited.find(key) + key.size();
        auto end = at;
        while (end < edited.size() && std::isdigit(static_cast<unsigned char>(edited[end]))) ++end;
        auto small = edited;
        small.replace(at, end - at, "16");
        invalid.push_back({"a size below the floor", small});
    }
    for (const auto& c : invalid) {
        write(cache, c.text);
        const auto answered = discoveredBy(c.what, standIn(8));
        // Discovered, not read: the edited width is gone.
        require(answered.output.find("..1234x") == std::string::npos && answered.output.find("h264 size") == 0, "an unusable cache is ignored");
        requireFloor(answered.output, "a rediscovery lists a video picture below the floor");
        requireValidCache(cache);
        require(slurp(cache) != c.text, "and replaced");
        // What replaced it is what a later process reuses.
        const auto again = standIn(0);
        require(again.discoveries == 0 && again.probes == 0 && again.output == answered.output, "the replacement is a valid cache");
    }

    // An empty variable turns the cache off: nothing is read and nothing is written.
    fs::remove(cache);
    write(cache, edited);
    // The file a process uses when the variable is not set is in its temporary directory, which a
    // directory of this test stands in for, to see that nothing is read from it or written to it.
    const uml::testing::ScratchSubdirectory fallback("video-encoder-cache-fallback-XXXXXX");
    const std::string fallbackFile = (fallback.path() / "uml-video-encoder-capabilities.json").string();
    write(fallbackFile, edited);
    const char* temporary = std::getenv("TMPDIR");
    const std::string temporaryBefore = temporary ? temporary : "";
    require(::setenv("TMPDIR", (fallback.path().string() + "/").c_str(), 1) == 0, "the temporary directory");
    require(::setenv("UML_VIDEO_ENCODE_CACHE", "", 1) == 0, "the cache variable");
    const auto off = discoveredBy("a process with the cache off", standIn(8));
    if (temporary) ::setenv("TMPDIR", temporaryBefore.c_str(), 1);
    else ::unsetenv("TMPDIR");
    require(off.output.find("..1234x") == std::string::npos && off.output.find("h264 size") == 0, "does not read the file");
    require(slurp(cache) == edited, "and does not write it");
    require(slurp(fallbackFile) == edited, "nor does it read or write the file of the temporary directory");
    for (const auto& entry : fs::directory_iterator(directory))
        require(entry.path() == cache, "no stray file is left beside the cache");
    std::size_t inFallback = 0;
    for (const auto& entry : fs::directory_iterator(fallback.path())) {
        (void)entry;
        ++inFallback;
    }
    require(inFallback == 1, "and nothing else is left in the temporary directory");
    std::printf("stand-in: %u discoveries, %u sessions a real host would have opened\n", totalDiscoveries, totalSessionsOpened);
}
} // namespace

int main(int argc, char** argv)
{
    if (argc == 2 && std::strcmp(argv[1], "--child") == 0) return child();
    const bool standInOnly = argc == 2 && std::strcmp(argv[1], "--stand-in") == 0;
    if (argc != 1 && !standInOnly) {
        std::fprintf(stderr, "usage: uml_video_encoder_cache_tests [--stand-in]\n"
                             "  --stand-in: no hardware; a scripted host makes the first file\n");
        return 2;
    }
    // The host's own discovery takes the lock of the hardware video tests.
    std::optional<uml::testing::VideoHardwareLock> hardware;
    if (!standInOnly) hardware.emplace(uml::testing::takeVideoHardwareLock());
    try {
        const uml::testing::ScratchSubdirectory directory("video-encoder-cache-XXXXXX");
        run(directory.path(), !standInOnly);
    } catch (const std::exception& error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
    std::puts("video encoder cache ok");
    return 0;
}
