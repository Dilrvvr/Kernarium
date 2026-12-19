// SPDX-License-Identifier: GPL-2.0-or-later
#include "hardware_lock.hpp"
#include "require.hpp"
#include "scratch_directory.hpp"

#include <fcntl.h>
#include <mach-o/dyld.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>
#include <utility>
#include <vector>

extern char** environ;

/* The lock of the hardware video tests (tests/support/video/hardware_lock.hpp): that a lock
 * another process holds is respected, that every wait for it ends within its bound with the holder
 * named, that a holder that is gone, however it went, leaves nothing that blocks, and that the file
 * is private to the user and never reached through a link. The holders are processes of this
 * binary. No hardware is used. */

namespace {
using namespace uml::testing;
using Clock = std::chrono::steady_clock;
namespace fs = std::filesystem;

std::string selfPath() {
    std::uint32_t size = 0;
    (void)_NSGetExecutablePath(nullptr, &size);
    std::string path(size, '\0');
    require(_NSGetExecutablePath(path.data(), &size) == 0);
    path.resize(std::strlen(path.c_str()));
    return fs::canonical(path).string();
}

double secondsSince(Clock::time_point start) {
    return std::chrono::duration<double>(Clock::now() - start).count();
}

// ---- The processes that hold the lock.

// Holds the lock until its standard input ends (or a minute passes), then ends.
int holder(const std::string& path, bool startGrandchild) {
    VideoHardwareLockOptions options;
    options.path = path;
    options.out = nullptr;
    options.wait = std::chrono::seconds(10);
    std::string why;
    const auto lock = VideoHardwareLock::take(options, why);
    if (!lock.held()) {
        std::printf("failed: %s\n", why.c_str());
        return 1;
    }
    if (startGrandchild) {
        // A process the holder starts must not keep the lock when the holder is gone.
        const std::string self = selfPath();
        posix_spawn_file_actions_t actions;
        posix_spawn_file_actions_init(&actions);
        for (int descriptor = 0; descriptor < 3; ++descriptor)
            posix_spawn_file_actions_addopen(&actions, descriptor, "/dev/null", O_RDWR, 0);
        char* argv[] = {const_cast<char*>(self.c_str()), const_cast<char*>("--sleep"), nullptr};
        pid_t pid = 0;
        require(posix_spawn(&pid, self.c_str(), &actions, nullptr, argv, environ) == 0);
        posix_spawn_file_actions_destroy(&actions);
        std::printf("grandchild %d\n", int(pid));
    }
    std::puts("held");
    std::fflush(stdout);
    const auto deadline = Clock::now() + std::chrono::seconds(60);
    while (Clock::now() < deadline) {
        pollfd input{STDIN_FILENO, POLLIN, 0};
        if (::poll(&input, 1, 200) > 0) {
            char byte;
            if (::read(STDIN_FILENO, &byte, 1) <= 0)
                break;
        }
    }
    return 0;
}

// Waits a little, then ends: the process a holder starts.
int sleeper() {
    std::this_thread::sleep_for(std::chrono::seconds(30));
    return 0;
}

// What a test's main() does with the lock, ended by the environment.
int environmentChild() {
    const auto lock = takeVideoHardwareLock();
    std::puts("main goes on");
    return lock.held() ? 0 : 4;
}

struct Child {
    Child() = default;
    Child(const Child&) = delete;
    Child& operator=(const Child&) = delete;
    Child(Child&& other) noexcept
        : pid(std::exchange(other.pid, -1)), input(std::exchange(other.input, -1)),
          output(std::exchange(other.output, -1)), text(std::move(other.text)),
          status(other.status), reaped(other.reaped) {}
    pid_t pid{-1};
    int input{-1}; // the child's standard input; closing it ends a holder
    int output{-1}; // the child's standard output
    std::string text; // what has been read from it
    int status{-1};
    bool reaped{};

    // Reads until `what` has come, bounded.
    void expect(const char* what, unsigned seconds = 10) {
        const auto deadline = Clock::now() + std::chrono::seconds(seconds);
        while (text.find(what) == std::string::npos) {
            const auto left =
                std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now())
                    .count();
            require(left > 0);
            pollfd readable{output, POLLIN, 0};
            if (::poll(&readable, 1, int(std::min<long long>(left, 200))) <= 0)
                continue;
            char buffer[512];
            const auto got = ::read(output, buffer, sizeof buffer);
            require(got > 0);
            text.append(buffer, std::size_t(got));
        }
    }
    // Everything the child still writes, until it ends; bounded.
    void drain(unsigned seconds = 10) {
        const auto deadline = Clock::now() + std::chrono::seconds(seconds);
        while (Clock::now() < deadline) {
            pollfd readable{output, POLLIN, 0};
            if (::poll(&readable, 1, 100) <= 0)
                continue;
            char buffer[512];
            const auto got = ::read(output, buffer, sizeof buffer);
            if (got <= 0)
                return;
            text.append(buffer, std::size_t(got));
        }
    }
    void closeInput() {
        if (input >= 0)
            ::close(input);
        input = -1;
    }
    // Waits for the child to end, bounded; a child that does not is killed (it is this test's own).
    void wait(unsigned seconds = 10) {
        if (reaped)
            return;
        const auto deadline = Clock::now() + std::chrono::seconds(seconds);
        for (;;) {
            if (::waitpid(pid, &status, WNOHANG) == pid)
                break;
            if (Clock::now() >= deadline) {
                ::kill(pid, SIGKILL);
                (void)::waitpid(pid, &status, 0);
                require(false);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        reaped = true;
    }
    void kill9() {
        ::kill(pid, SIGKILL);
        (void)::waitpid(pid, &status, 0);
        reaped = true;
    }
    ~Child() {
        closeInput();
        if (output >= 0)
            ::close(output);
        if (!reaped && pid > 0) {
            ::kill(pid, SIGKILL);
            (void)::waitpid(pid, &status, 0);
        }
    }
};

Child spawn(const std::vector<std::string>& arguments,
    const std::vector<std::string>& environmentAdditions = {}) {
    static const std::string self = selfPath();
    int toChild[2], fromChild[2];
    require(::pipe(toChild) == 0 && ::pipe(fromChild) == 0);
    ::fcntl(toChild[1], F_SETFD, FD_CLOEXEC);
    ::fcntl(fromChild[0], F_SETFD, FD_CLOEXEC);
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, toChild[0], STDIN_FILENO);
    posix_spawn_file_actions_adddup2(&actions, fromChild[1], STDOUT_FILENO);
    posix_spawn_file_actions_adddup2(&actions, fromChild[1], STDERR_FILENO);
    posix_spawn_file_actions_addclose(&actions, toChild[0]);
    posix_spawn_file_actions_addclose(&actions, fromChild[1]);
    std::vector<std::string> environment;
    for (char** entry = environ; entry && *entry; ++entry)
        if (std::strncmp(*entry, "UML_VIDEO_HARDWARE_LOCK_", 24) != 0)
            environment.emplace_back(*entry);
    for (const auto& added : environmentAdditions)
        environment.push_back(added);
    std::vector<char*> envp;
    for (auto& entry : environment)
        envp.push_back(entry.data());
    envp.push_back(nullptr);
    std::vector<std::string> words{self};
    words.insert(words.end(), arguments.begin(), arguments.end());
    std::vector<char*> argv;
    for (auto& word : words)
        argv.push_back(word.data());
    argv.push_back(nullptr);
    Child child;
    require(
        posix_spawn(&child.pid, self.c_str(), &actions, nullptr, argv.data(), envp.data()) == 0);
    posix_spawn_file_actions_destroy(&actions);
    ::close(toChild[0]);
    ::close(fromChild[1]);
    child.input = toChild[1];
    child.output = fromChild[0];
    return child;
}

Child startHolder(const fs::path& path, bool grandchild = false) {
    std::vector<std::string> arguments{"--hold", path.string()};
    if (grandchild)
        arguments.push_back("--grandchild");
    auto child = spawn(arguments);
    child.expect("held");
    return child;
}

VideoHardwareLockOptions optionsFor(const fs::path& path, std::chrono::milliseconds wait) {
    VideoHardwareLockOptions options;
    options.path = path.string();
    options.wait = wait;
    options.poll = std::chrono::milliseconds(20);
    options.out = nullptr;
    return options;
}

std::string slurp(const fs::path& path) {
    std::ifstream file(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(file), {}};
}

// ---- The cases.

void aFreeLockIsTakenAndGivenBack(const fs::path& directory) {
    const auto path = directory / "free.lock";
    std::string why;
    {
        auto lock = VideoHardwareLock::take(optionsFor(path, std::chrono::seconds(5)), why);
        require(lock.held());
        const auto text = slurp(path);
        require(text.find("pid " + std::to_string(::getpid()) + " ") == 0); // it says who holds it
        // A second try of this process does not get in: the lock is a lock, not a counter.
        std::string other;
        const auto second =
            VideoHardwareLock::take(optionsFor(path, std::chrono::milliseconds(0)), other);
        require(!second.held());
    }
    require(slurp(path).empty()); // given back: the file names no holder
    const auto again = VideoHardwareLock::take(optionsFor(path, std::chrono::milliseconds(0)), why);
    require(again.held());
}

void aLockAnotherProcessHoldsIsRespected(const fs::path& directory) {
    const auto path = directory / "held.lock";
    auto holding = startHolder(path);
    std::string why;
    const auto start = Clock::now();
    const auto lock =
        VideoHardwareLock::take(optionsFor(path, std::chrono::milliseconds(1500)), why);
    const double waited = secondsSince(start);
    require(!lock.held());
    // The wait ends at its bound, not before and not long after.
    require(waited >= 1.4 && waited < 6.0);
    // The message names the lock, the bound passed, and the holder.
    require(why.find(path.string()) != std::string::npos);
    require(why.find("stayed held") != std::string::npos);
    require(why.find("pid " + std::to_string(holding.pid) + " ") != std::string::npos);
    require(why.find("running") != std::string::npos);
    // A wait of no time is one try.
    const auto quick = Clock::now();
    const auto none = VideoHardwareLock::take(optionsFor(path, std::chrono::milliseconds(0)), why);
    require(!none.held() && secondsSince(quick) < 1.0);
    holding.closeInput();
    holding.wait();
}

void aWaiterGetsInWhenTheHolderEnds(const fs::path& directory) {
    const auto path = directory / "handover.lock";
    auto holding = startHolder(path);
    // The clock starts before the thread that ends the hold, so the wait can be no shorter than
    // that thread's sleep.
    const auto start = Clock::now();
    std::thread ender([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(600));
        holding.closeInput();
    });
    std::string why;
    const auto lock = VideoHardwareLock::take(optionsFor(path, std::chrono::seconds(20)), why);
    const double waited = secondsSince(start);
    ender.join();
    require(lock.held());
    require(waited >= 0.6 && waited < 15.0);
    holding.wait();
}

void aHolderThatIsKilledLeavesNothingThatBlocks(const fs::path& directory) {
    const auto path = directory / "killed.lock";
    auto holding = startHolder(path);
    require(slurp(path).find("pid " + std::to_string(holding.pid) + " ") == 0);
    holding.kill9(); // no release, no cleanup: the file still names the dead holder
    require(slurp(path).find("pid " + std::to_string(holding.pid) + " ") == 0);
    std::string why;
    const auto start = Clock::now();
    const auto lock = VideoHardwareLock::take(optionsFor(path, std::chrono::seconds(5)), why);
    require(lock.held());
    require(secondsSince(start) < 3.0);
    require(slurp(path).find("pid " + std::to_string(::getpid()) + " ") == 0);
}

void aNameLeftByADeadProcessBlocksNobody(const fs::path& directory) {
    const auto path = directory / "ghost.lock";
    {
        std::ofstream ghost(path, std::ios::binary | std::ios::trunc);
        ghost << "pid 2147483646 ghost\n";
    }
    std::string why;
    const auto lock =
        VideoHardwareLock::take(optionsFor(path, std::chrono::milliseconds(500)), why);
    require(lock.held());
}

void aProcessTheHolderStartedDoesNotKeepTheLock(const fs::path& directory) {
    const auto path = directory / "inherit.lock";
    auto holding = startHolder(path, true);
    const auto at = holding.text.find("grandchild ");
    require(at != std::string::npos);
    const pid_t grandchild =
        pid_t(std::atoi(holding.text.c_str() + at + std::strlen("grandchild ")));
    require(grandchild > 1);
    holding.kill9();
    // The grandchild runs on; the lock was the holder's alone.
    require(::kill(grandchild, 0) == 0);
    std::string why;
    const auto lock = VideoHardwareLock::take(optionsFor(path, std::chrono::seconds(3)), why);
    // The grandchild is this test's own process, started above, and is ended before anything can
    // fail. Its parent is gone, so it is not ours to wait for: it is gone when no such process is.
    ::kill(grandchild, SIGKILL);
    for (unsigned tries = 0; tries < 100 && ::kill(grandchild, 0) == 0; ++tries)
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    require(lock.held());
}

void theLockFileIsPrivateToTheUser(const fs::path& directory) {
    const auto path = directory / "private.lock";
    std::string why;
    // With no umask, so that the mode is the one the lock asks for and not what a umask leaves.
    const mode_t previous = ::umask(0);
    const auto lock = VideoHardwareLock::take(optionsFor(path, std::chrono::seconds(5)), why);
    ::umask(previous);
    require(lock.held());
    struct stat status{};
    require(::stat(path.c_str(), &status) == 0 && S_ISREG(status.st_mode));
    // No group or other access: one lock per account, which the header says.
    require((status.st_mode & 077) == 0);
}

void aLinkAtTheLocksNameIsNotFollowed(const fs::path& directory) {
    const auto target = directory / "link-target.txt";
    {
        std::ofstream file(target, std::ios::binary | std::ios::trunc);
        file << "untouched\n";
    }
    const auto path = directory / "linked.lock";
    fs::create_symlink(target, path);
    std::string why;
    const auto lock = VideoHardwareLock::take(optionsFor(path, std::chrono::seconds(5)), why);
    require(!lock.held());
    require(why.find("cannot open the lock file " + path.string()) != std::string::npos);
    require(why.find(std::strerror(ELOOP)) != std::string::npos);
    require(slurp(target) == "untouched\n"); // nothing was written through the link
}

void aTestsMainEndsWithTheReasonWhenTheBoundPasses(const fs::path& directory) {
    const auto path = directory / "main.lock";
    const std::string file = "UML_VIDEO_HARDWARE_LOCK_FILE=" + path.string();
    {
        auto holding = startHolder(path);
        auto child = spawn({"--environment"}, {file, "UML_VIDEO_HARDWARE_LOCK_WAIT_SECONDS=1"});
        child.wait(20);
        child.drain(1);
        require(WIFEXITED(child.status) && WEXITSTATUS(child.status) == 1);
        require(child.text.find("stayed held") != std::string::npos &&
            child.text.find("not run") != std::string::npos);
        require(child.text.find("main goes on") == std::string::npos);
        holding.closeInput();
        holding.wait();
    }
    // Free again, the same main takes it, says so, and goes on.
    auto free = spawn({"--environment"}, {file, "UML_VIDEO_HARDWARE_LOCK_WAIT_SECONDS=1"});
    free.wait(20);
    free.drain(1);
    require(WIFEXITED(free.status) && WEXITSTATUS(free.status) == 0);
    require(free.text.find(kVideoHardwareLockTakenLine) != std::string::npos &&
        free.text.find("main goes on") != std::string::npos);
    // A bound that is not a number is refused.
    auto bad = spawn({"--environment"}, {file, "UML_VIDEO_HARDWARE_LOCK_WAIT_SECONDS=soon"});
    bad.wait(20);
    bad.drain(1);
    require(WIFEXITED(bad.status) && WEXITSTATUS(bad.status) == 2);
}

void theDefaultLockIsTheUsersTemporaryDirectorys(const fs::path& directory) {
    const fs::path path = defaultVideoHardwareLockPath();
    require(path.is_absolute() && path.filename() == "uml-video-hardware.lock");
    require(fs::is_directory(path.parent_path()));
    // Not the environment's: every shell of the user must reach the same file, whatever its own variable says.
    const char* before = std::getenv("TMPDIR");
    const std::string saved = before ? before : "";
    require(::setenv("TMPDIR", directory.c_str(), 1) == 0);
    const bool same = fs::path(defaultVideoHardwareLockPath()) == path;
    if (before)
        ::setenv("TMPDIR", saved.c_str(), 1);
    else
        ::unsetenv("TMPDIR");
    require(same);
}
} // namespace

int main(int argc, char** argv) {
    if (argc >= 3 && std::strcmp(argv[1], "--hold") == 0)
        return holder(argv[2], argc >= 4 && std::strcmp(argv[3], "--grandchild") == 0);
    if (argc == 2 && std::strcmp(argv[1], "--sleep") == 0)
        return sleeper();
    if (argc == 2 && std::strcmp(argv[1], "--environment") == 0)
        return environmentChild();
    if (argc != 1) {
        std::fprintf(stderr, "usage: uml_video_hardware_lock_tests\n");
        return 2;
    }
    // Every case ends within a bound of its own; this one ends the binary if a mistake makes one wait on.
    std::thread([] {
        std::this_thread::sleep_for(std::chrono::seconds(100));
        std::fputs("the lock test outlasted its bound\n", stderr);
        std::_Exit(3);
    }).detach();
    const ScratchSubdirectory directory("video-hardware-lock-XXXXXX");
    aFreeLockIsTakenAndGivenBack(directory.path());
    aLockAnotherProcessHoldsIsRespected(directory.path());
    aWaiterGetsInWhenTheHolderEnds(directory.path());
    aHolderThatIsKilledLeavesNothingThatBlocks(directory.path());
    aNameLeftByADeadProcessBlocksNobody(directory.path());
    theLockFileIsPrivateToTheUser(directory.path());
    aLinkAtTheLocksNameIsNotFollowed(directory.path());
    aProcessTheHolderStartedDoesNotKeepTheLock(directory.path());
    aTestsMainEndsWithTheReasonWhenTheBoundPasses(directory.path());
    theDefaultLockIsTheUsersTemporaryDirectorys(directory.path());
    std::puts("video hardware lock ok");
    return 0;
}
