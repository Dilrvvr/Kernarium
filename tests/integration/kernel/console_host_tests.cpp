// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * The host's lifecycle calls against a real guest's management console.
 *
 * The host picks the console by what the kernel offers: the socket it passes
 * in (mconsole.fd=) or, for a kernel without that parameter, the socket the
 * kernel binds in its uml_dir. The test tells them apart by the parameter's
 * name in the kernel image, and requires the guest to say which one it took.
 *
 * Two guests run, each in a child process of this one, since a process boots
 * one guest. The host of each is the only client of its console.
 *
 *  - cycles: trimming on and off, a trim, a wake and the memory figures, then
 *    a quiesce, which must suspend the guest, and a resume, three times over.
 *  - held: the guest's freezer is held by a FUSE request that is never
 *    answered, so a quiesce must give up its suspend and abort it, leave a
 *    guest that still answers, and do the same again.
 *
 *   uml_console_host_tests KERNEL INIT SCRATCH
 */
#include "uml/emulator.h"

#include "boot_initramfs.hpp"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <iterator>
#include <pthread.h>
#include <spawn.h>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

extern char** environ;

namespace {

using namespace std::chrono_literals;

/* A boot and three short suspends, or a boot and two aborted ones of about
 * 14 s each: a guest that has not stopped by then is wedged. */
constexpr auto child_deadline = 120s;
constexpr auto boot_deadline = 60s;

/* A quiesce of a guest whose suspend cannot finish waits 10 s for it, then
 * up to 4 s for the abort. */
constexpr auto abort_earliest = 9s;
constexpr auto abort_latest = 30s;

constexpr std::string_view failures[]{"WARNING:", "BUG ", "Oops", "Call Trace:", "Kernel panic",
    "Darwin UML panic", "Kernel mode fault", "CONSOLE_HOST failed"};

constexpr std::string_view passed_pair{"initialized on the host's socket"};
constexpr std::string_view passed_path{"mconsole (version 2) initialized on "};
constexpr std::string_view pair_parameter{"mconsole.fd="};

/* The guest process, which a timed-out CTest's interrupt must not orphan. */
volatile sig_atomic_t guest_process = 0;

extern "C" void stop_guest(int signal) {
    if (guest_process > 0)
        ::kill(static_cast<pid_t>(guest_process), SIGKILL);
    ::_exit(128 + signal);
}

std::string read_file(const std::string& path) {
    std::ifstream file{path, std::ios::binary};
    if (!file)
        throw std::runtime_error{"cannot read " + path};
    std::stringstream contents;
    contents << file.rdbuf();
    return contents.str();
}

/* One whole line per write, so a line does not split one of the kernel's. */
void say(const std::string& line) {
    const std::string text = "console-host: " + line + "\n";
    (void)!::write(STDOUT_FILENO, text.data(), text.size());
}

/* The controller's view of one guest, and its verdict. */
class Guest final {
public:
    Guest(uml_emulator* emulator, std::string log) : emulator_{emulator}, log_{std::move(log)} {}

    bool expect(bool held, const std::string& what) {
        say(what + (held ? ": ok" : ": FAILED"));
        if (!held)
            failed_ = true;
        return held;
    }

    bool expect_result(int result, int wanted, const std::string& what) {
        return expect(result == wanted, what + " (" + std::to_string(result) + ")");
    }

    int memory() {
        uml_emulator_guest_memory figures{.struct_size = sizeof(figures)};
        const int result = uml_emulator_get_guest_memory(emulator_, &figures);
        if (result == UML_EMULATOR_OK &&
            (figures.available_bytes == 0 || figures.available_bytes >= figures.total_bytes))
            return -1000;
        return result;
    }

    /* The guest's init is up and the console answers. */
    bool boot(std::string_view line) {
        const auto deadline = std::chrono::steady_clock::now() + boot_deadline;
        while (std::chrono::steady_clock::now() < deadline) {
            if (read_file(log_).find(line) != std::string::npos && memory() == UML_EMULATOR_OK)
                return expect(true, "boot");
            std::this_thread::sleep_for(100ms);
        }
        return expect(false, "boot");
    }

    struct Settled {
        uml_emulator_settle report{};
        int result{};
        std::chrono::milliseconds took{};
    };

    Settled quiesce() {
        Settled settled;
        settled.report.struct_size = sizeof(settled.report);
        const auto start = std::chrono::steady_clock::now();
        settled.result = uml_emulator_quiesce(emulator_, &settled.report);
        settled.took = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - start);
        say("quiesce took " + std::to_string(settled.took.count()) + " ms, storage " +
            std::to_string(settled.report.guest_storage) + ", suspension " +
            std::to_string(settled.report.guest_suspension));
        return settled;
    }

    void cycles() {
        if (!boot("CONSOLE_HOST ready"))
            return;
        for (int cycle = 1; cycle <= 3 && !failed_; ++cycle) {
            const std::string at = "cycle " + std::to_string(cycle) + ": ";
            expect_result(
                uml_emulator_set_page_cache_trimming(emulator_, 1), 0, at + "trimming on");
            expect_result(uml_emulator_trim_page_cache(emulator_), 0, at + "trim");
            expect_result(
                uml_emulator_set_page_cache_trimming(emulator_, 0), 0, at + "trimming off");
            uml_emulator_wake(emulator_);
            expect_result(memory(), 0, at + "memory while running");
            const Settled settled = quiesce();
            expect_result(settled.result, 0, at + "quiesce");
            expect(settled.report.guest_suspension == UML_EMULATOR_GUEST_SUSPENSION_SUSPENDED,
                at + "the guest suspended");
            expect(settled.report.guest_storage == UML_EMULATOR_GUEST_STORAGE_CONFIRMED,
                at + "the storage is confirmed");
            expect_result(
                memory(), -UML_EMULATOR_UNSUPPORTED, at + "no memory request while quiesced");
            expect_result(uml_emulator_resume(emulator_), 0, at + "resume");
            expect_result(memory(), 0, at + "memory after resume");
        }
        uml_emulator_settle synced{.struct_size = sizeof(synced)};
        expect_result(uml_emulator_sync(emulator_, &synced), 0, "sync");
        expect(
            synced.guest_storage == UML_EMULATOR_GUEST_STORAGE_CONFIRMED, "the sync is confirmed");
    }

    void held() {
        if (!boot("CONSOLE_HOST held"))
            return;
        for (int attempt = 1; attempt <= 2 && !failed_; ++attempt) {
            const std::string at = "attempt " + std::to_string(attempt) + ": ";
            const Settled settled = quiesce();
            expect_result(settled.result, 0, at + "quiesce");
            expect(settled.report.guest_suspension == UML_EMULATOR_GUEST_SUSPENSION_NOT_SUSPENDED,
                at + "the guest did not suspend");
            expect(settled.took >= abort_earliest && settled.took <= abort_latest,
                at + "the suspend was given up at its bound");
            expect_result(uml_emulator_resume(emulator_), 0, at + "resume");
            expect_result(memory(), 0, at + "memory after the abort");
        }
        expect_result(uml_emulator_trim_page_cache(emulator_), 0, "trim after the aborts");
    }

    [[nodiscard]] bool failed() const {
        return failed_;
    }

private:
    uml_emulator* const emulator_;
    const std::string log_;
    bool failed_{};
};

[[noreturn]] void run_child(const std::string& kernel_path, const std::string& init_path,
    const std::string& scratch, bool held) {
    const std::string kernel = read_file(kernel_path);
    const uml_emulator_config config{
        .abi_version = UML_EMULATOR_ABI_VERSION,
        .struct_size = sizeof(uml_emulator_config),
        .kernel_image = kernel.data(),
        .kernel_image_size = kernel.size(),
    };
    uml_emulator* created = nullptr;
    if (uml_emulator_create(&config, &created) != UML_EMULATOR_OK)
        std::_Exit(10);
    /* Like every embedder, keep the kernel's early SIGALRM off this
	 * process's own threads; the controller thread inherits the mask. */
    sigset_t timer;
    sigemptyset(&timer);
    sigaddset(&timer, SIGALRM);
    if (pthread_sigmask(SIG_BLOCK, &timer, nullptr) != 0)
        std::_Exit(10);

    const std::string initrd = scratch + "/initrd";
    const std::string disk = scratch + "/empty-disk.img";
    uml::boot::InitramfsArchive archive;
    archive.addHostFile("/init", init_path, 0755);
    (void)::unlink(initrd.c_str());
    uml::boot::writeNewFile(initrd, archive.serialize());
    const int descriptor = ::open(disk.c_str(), O_CREAT | O_TRUNC | O_WRONLY | O_CLOEXEC, 0600);
    if (descriptor < 0 || ::ftruncate(descriptor, 16 << 20) != 0)
        std::_Exit(10);
    ::close(descriptor);

    std::vector<std::string> command{
        "uml-console-host", "ubd0c=" + disk, "initrd=" + initrd, "mem=256M", "ncpus=2"};
    if (held)
        command.push_back("console_host.hold=1");
    std::vector<const char*> arguments;
    for (const auto& argument : command)
        arguments.push_back(argument.c_str());

    std::atomic_bool returned{};
    Guest guest{created, scratch + "/guest.log"};
    std::thread controller{[&] {
        try {
            if (held)
                guest.held();
            else
                guest.cycles();
        } catch (const std::exception& error) {
            guest.expect(false, error.what());
        }
        while (!returned.load(std::memory_order_acquire)) {
            uml_emulator_request_stop(created);
            std::this_thread::sleep_for(20ms);
        }
    }};
    const int result =
        uml_emulator_run(created, static_cast<int>(arguments.size()), arguments.data(), nullptr);
    returned.store(true, std::memory_order_release);
    controller.join();
    say("run returned " + std::to_string(result));
    std::_Exit(result == 0 && !guest.failed() ? 0 : 11);
}

std::string describe(int status) {
    if (WIFEXITED(status))
        return "exit " + std::to_string(WEXITSTATUS(status));
    if (WIFSIGNALED(status))
        return std::string{"signal "} + strsignal(WTERMSIG(status));
    return "status " + std::to_string(status);
}

bool run_guest(const char* self, const std::string& kernel_path, const std::string& init_path,
    const std::string& scratch, const std::string& mode, bool pair) {
    if (::mkdir(scratch.c_str(), 0700) != 0 && errno != EEXIST)
        throw std::runtime_error{"cannot create " + scratch};
    const std::string log_path = scratch + "/guest.log";
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_addopen(
        &actions, STDOUT_FILENO, log_path.c_str(), O_CREAT | O_TRUNC | O_WRONLY | O_APPEND, 0600);
    posix_spawn_file_actions_adddup2(&actions, STDOUT_FILENO, STDERR_FILENO);
    const char* child_arguments[]{self, "--child", kernel_path.c_str(), init_path.c_str(),
        scratch.c_str(), mode.c_str(), nullptr};
    pid_t child = 0;
    const int spawned = posix_spawn(
        &child, self, &actions, nullptr, const_cast<char* const*>(child_arguments), environ);
    posix_spawn_file_actions_destroy(&actions);
    if (spawned != 0)
        throw std::runtime_error{"cannot start the guest process"};
    guest_process = child;

    int status = 0;
    const auto deadline = std::chrono::steady_clock::now() + child_deadline;
    bool timed_out = false;
    while (::waitpid(child, &status, WNOHANG) == 0) {
        if (std::chrono::steady_clock::now() > deadline) {
            timed_out = true;
            ::kill(child, SIGKILL);
            ::waitpid(child, &status, 0);
            break;
        }
        std::this_thread::sleep_for(100ms);
    }
    guest_process = 0;

    const std::string log = read_file(log_path);
    std::vector<std::string> problems;
    if (timed_out)
        problems.push_back(
            "the guest did not stop within " + std::to_string(child_deadline.count()) + " s");
    else if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
        problems.push_back("the guest process ended with " + describe(status));
    for (const auto failure : failures)
        if (log.find(failure) != std::string::npos)
            problems.push_back("the guest printed \"" + std::string{failure} + "\"");
    const auto expected = pair ? passed_pair : passed_path;
    if (log.find(expected) == std::string::npos)
        problems.push_back("missing \"" + std::string{expected} + "\"");
    if (problems.empty()) {
        std::printf("guest-console-host: %s passed on %s\n", mode.c_str(),
            pair ? "the host's socket" : "the kernel's socket");
        std::fflush(stdout);
        return true;
    }
    for (const auto& problem : problems)
        std::fprintf(stderr, "guest-console-host: %s: %s\n", mode.c_str(), problem.c_str());
    std::fprintf(stderr, "--- %s ---\n%s\n", log_path.c_str(),
        log.size() > 20000 ? log.substr(log.size() - 20000).c_str() : log.c_str());
    return false;
}

int run_driver(const char* self, const std::string& kernel_path, const std::string& init_path,
    const std::string& scratch) {
    if (::mkdir(scratch.c_str(), 0700) != 0 && errno != EEXIST)
        throw std::runtime_error{"cannot create " + scratch};
    const bool pair = read_file(kernel_path).find(pair_parameter) != std::string::npos;
    std::signal(SIGINT, stop_guest);
    std::signal(SIGTERM, stop_guest);
    bool passed = true;
    for (const char* mode : {"cycles", "held"})
        passed =
            run_guest(self, kernel_path, init_path, scratch + "/" + mode, mode, pair) && passed;
    return passed ? 0 : 1;
}

} // namespace

int main(int argc, char** argv) {
    try {
        if (argc == 6 && std::string_view{argv[1]} == "--child")
            run_child(argv[2], argv[3], argv[4], std::string_view{argv[5]} == "held");
        if (argc != 4) {
            std::fprintf(stderr, "usage: %s KERNEL INIT SCRATCH\n", argv[0]);
            return 2;
        }
        return run_driver(argv[0], argv[1], argv[2], argv[3]);
    } catch (const std::exception& error) {
        std::fprintf(stderr, "guest-console-host: %s\n", error.what());
        return 1;
    }
}
