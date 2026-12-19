// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

/* The lock of the tests that open VideoToolbox sessions: one per user account on a host.
 *
 * The system limits the hardware encoder and decoder sessions of every
 * process on the host, and a test that opens many (the platform encoder test
 * opens all it can get) starves another test that runs at the same moment,
 * which then fails or discovers less than the host can do. CTest's
 * RESOURCE_LOCK serializes the tests of one `ctest` run only; gates of
 * different worktrees on one host run side by side. This lock is a file in
 * the user's temporary directory, taken with flock(2), so it is the same for
 * every worktree and every `ctest` of the user, and the kernel releases it
 * when its holder ends, however it ends: a holder that is killed leaves no
 * lock behind. The descriptor is close-on-exec, so a process the holder
 * starts does not keep the lock after the holder has gone.
 *
 * The file is private to the user (mode 0600, and never opened through a
 * symbolic link), so the accounts of a host that several people share each
 * have a lock of their own: the gates of the project's hosts run as one user,
 * and for accounts that must exclude each other UML_VIDEO_HARDWARE_LOCK_FILE
 * names one file they can all open.
 *
 * A test takes the lock at the top of its main(), before the first session or
 * capability query, and holds it until the process ends, which also covers a
 * session that a background thread of the process is still opening. The wait
 * is bounded (UML_VIDEO_HARDWARE_LOCK_WAIT_SECONDS, default
 * kDefaultVideoHardwareLockWaitSeconds): when it passes the test fails with a
 * message naming the holder; it does not wait on. UML_VIDEO_HARDWARE_LOCK_FILE
 * names another lock file, which the lock's own test uses. */

#include <fcntl.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <utility>

namespace uml::testing {

inline constexpr unsigned kDefaultVideoHardwareLockWaitSeconds = 1200;
// The line a test prints once it holds the lock, so that a log says when the wait ended.
inline constexpr const char* kVideoHardwareLockTakenLine = "video hardware lock taken";

struct VideoHardwareLockOptions {
    std::string path; // empty: the user's temporary directory
    std::chrono::milliseconds wait{std::chrono::seconds(kDefaultVideoHardwareLockWaitSeconds)};
    std::chrono::milliseconds poll{200}; // between two tries
    std::chrono::milliseconds report{std::chrono::seconds(30)}; // between two lines about the wait
    std::FILE* out{stdout}; // the lines about the wait and the take
};

// The lock file of the user's temporary directory: confstr's, which is the same for every process
// of the user, not $TMPDIR, which differs between the shells that start a gate.
[[nodiscard]] inline std::string defaultVideoHardwareLockPath() {
    char directory[1024];
    const std::size_t size = ::confstr(_CS_DARWIN_USER_TEMP_DIR, directory, sizeof directory);
    std::string path = size > 0 && size <= sizeof directory ? std::string(directory) : "/var/tmp";
    if (path.back() != '/')
        path += '/';
    return path + "uml-video-hardware.lock";
}

class VideoHardwareLock {
public:
    VideoHardwareLock() = default;
    VideoHardwareLock(const VideoHardwareLock&) = delete;
    VideoHardwareLock& operator=(const VideoHardwareLock&) = delete;
    VideoHardwareLock(VideoHardwareLock&& other) noexcept
        : descriptor_(std::exchange(other.descriptor_, -1)) {}
    VideoHardwareLock& operator=(VideoHardwareLock&& other) noexcept {
        if (this != &other) {
            release();
            descriptor_ = std::exchange(other.descriptor_, -1);
        }
        return *this;
    }
    ~VideoHardwareLock() {
        release();
    }

    [[nodiscard]] bool held() const noexcept {
        return descriptor_ >= 0;
    }

    // Takes the lock, waiting at most `options.wait`. On failure the lock is not held and `why`
    // says what stopped it, naming the holder when the file knows one.
    [[nodiscard]] static VideoHardwareLock take(
        const VideoHardwareLockOptions& options, std::string& why) {
        using Clock = std::chrono::steady_clock;
        const std::string path =
            options.path.empty() ? defaultVideoHardwareLockPath() : options.path;
        VideoHardwareLock lock;
        // Never through a link: the lock is the file itself, and a link planted at its name would
        // make this test lock, and write its pid into, another file.
        int descriptor;
        do
            descriptor = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
        while (descriptor < 0 && errno == EINTR);
        if (descriptor < 0) {
            why = "cannot open the lock file " + path + ": " + std::strerror(errno);
            return lock;
        }
        const auto start = Clock::now();
        const auto deadline = start + options.wait;
        auto nextReport = start;
        for (;;) {
            if (::flock(descriptor, LOCK_EX | LOCK_NB) == 0) {
                lock.descriptor_ = descriptor;
                lock.describeHolder();
                const double seconds = std::chrono::duration<double>(Clock::now() - start).count();
                if (options.out) {
                    std::fprintf(
                        options.out, "%s (%.1f s)\n", kVideoHardwareLockTakenLine, seconds);
                    std::fflush(options.out);
                }
                return lock;
            }
            if (errno == EINTR)
                continue; // a signal, not the lock being held: try again at once
            if (errno != EWOULDBLOCK) {
                why = "cannot lock " + path + ": " + std::strerror(errno);
                ::close(descriptor);
                return lock;
            }
            const auto now = Clock::now();
            if (now >= deadline) {
                const auto waited =
                    std::chrono::duration_cast<std::chrono::seconds>(now - start).count();
                why = "the video hardware lock " + path + " stayed held for " +
                    std::to_string(waited) + " s by " + holderText(descriptor) +
                    ": another test run on this host is using the hardware video encoder or decoder. This test was not run";
                ::close(descriptor);
                return lock;
            }
            if (options.out && now >= nextReport) {
                std::fprintf(options.out,
                    "waiting for the video hardware lock, held by %s (at most %lld s more)\n",
                    holderText(descriptor).c_str(),
                    static_cast<long long>(
                        std::chrono::duration_cast<std::chrono::seconds>(deadline - now).count()));
                std::fflush(options.out);
                nextReport = now + options.report;
            }
            std::this_thread::sleep_for(std::min<std::chrono::milliseconds>(options.poll,
                std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now)));
        }
    }

    // Ends the hold; the file stays for the next holder.
    void release() noexcept {
        if (descriptor_ < 0)
            return;
        (void)::ftruncate(descriptor_, 0);
        (void)::flock(descriptor_, LOCK_UN);
        ::close(descriptor_);
        descriptor_ = -1;
    }

private:
    // The holder writes its pid and program name, so that a waiter can say who it waits for. The
    // lock is the flock, not this text: a text a dead holder left behind blocks nobody.
    void describeHolder() const {
        char text[160];
        const int length = std::snprintf(
            text, sizeof text, "pid %d %s\n", static_cast<int>(::getpid()), ::getprogname());
        if (length <= 0)
            return;
        (void)::ftruncate(descriptor_, 0);
        (void)::pwrite(descriptor_, text,
            static_cast<std::size_t>(std::min<int>(length, int(sizeof text) - 1)), 0);
    }

    static std::string holderText(int descriptor) {
        char text[160] = {};
        const auto got = ::pread(descriptor, text, sizeof text - 1, 0);
        int pid = 0;
        char name[100] = {};
        if (got <= 0 || std::sscanf(text, "pid %d %99s", &pid, name) != 2 || pid <= 0)
            return "a holder that has not said who it is";
        const bool running = ::kill(pid, 0) == 0 || errno == EPERM;
        return std::string("pid ") + std::to_string(pid) + " (" + name +
            (running ? ", running)" : ", not running; a process it started still holds the lock)");
    }

    int descriptor_{-1};
};

// For a test's main(): the options from the environment, the lock taken, and the test ended with
// the reason (status 1) when the bound passes. Keep the result alive until the process ends.
[[nodiscard]] inline VideoHardwareLock takeVideoHardwareLock() {
    VideoHardwareLockOptions options;
    if (const char* file = std::getenv("UML_VIDEO_HARDWARE_LOCK_FILE"))
        options.path = file;
    if (const char* seconds = std::getenv("UML_VIDEO_HARDWARE_LOCK_WAIT_SECONDS")) {
        char* end = nullptr;
        const long value = std::strtol(seconds, &end, 10);
        if (!*seconds || *end || value < 0 || value > 86'400) {
            std::fprintf(stderr,
                "UML_VIDEO_HARDWARE_LOCK_WAIT_SECONDS is not a number of seconds up to 86400: %s\n",
                seconds);
            std::exit(2);
        }
        options.wait = std::chrono::seconds(value);
    }
    std::string why;
    auto lock = VideoHardwareLock::take(options, why);
    if (!lock.held()) {
        std::fprintf(stderr, "%s\n", why.c_str());
        std::fflush(stderr);
        std::exit(1);
    }
    return lock;
}

} // namespace uml::testing
