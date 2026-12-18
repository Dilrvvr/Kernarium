// SPDX-License-Identifier: GPL-2.0-or-later

// What a test of Mesa's threaded front end needs from a process of its own:
// Mesa prints what each context used when it was destroyed, when it is run with
// GALLIUM_TC_STATS=true, so the test starts itself as a child with the variable
// set and reads the child's standard error.
#pragma once

#include "require.hpp"

#include <mach-o/dyld.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <array>
#include <chrono>
#include <cstdio>
#include <string>
#include <thread>
#include <vector>

extern char** environ;

namespace uml::gpu::testing {

struct ChildRun {
    int code {};
    std::string log;
};

/* Runs this binary again with `arguments` and with `extra` variables of
 * its environment, the statistics on and the child's standard error captured,
 * and waits at most `budget`. */
[[nodiscard]] inline ChildRun runChildWithStatistics(
    const std::vector<std::string>& arguments,
    const std::vector<std::string>& extra,
    std::chrono::seconds budget)
{
    std::vector<std::string> variables;
    for (char** entry = environ; *entry != nullptr; ++entry) {
        const std::string text = *entry;
        if (!text.starts_with("GALLIUM_TC_STATS="))
            variables.push_back(text);
    }
    variables.emplace_back("GALLIUM_TC_STATS=true");
    variables.insert(variables.end(), extra.begin(), extra.end());
    std::vector<char*> environment;
    for (std::string& text : variables)
        environment.push_back(text.data());
    environment.push_back(nullptr);

    FILE* const log = std::tmpfile();
    uml::testing::require(log != nullptr, "no file for the child's log");
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, fileno(log), STDERR_FILENO);

    std::vector<char> own(4096);
    auto size = static_cast<std::uint32_t>(own.size());
    uml::testing::require(
        _NSGetExecutablePath(own.data(), &size) == 0, "the test's own path is too long");
    const std::string path = own.data();
    std::vector<std::string> words {path};
    words.insert(words.end(), arguments.begin(), arguments.end());
    std::vector<char*> argv;
    for (std::string& word : words)
        argv.push_back(word.data());
    argv.push_back(nullptr);
    pid_t child = 0;
    const int spawned = posix_spawn(
        &child, path.c_str(), &actions, nullptr, argv.data(), environment.data());
    posix_spawn_file_actions_destroy(&actions);
    uml::testing::require(spawned == 0, "the child could not be started");

    const auto deadline = std::chrono::steady_clock::now() + budget;
    int status = 0;
    for (;;) {
        const pid_t waited = waitpid(child, &status, WNOHANG);
        if (waited == child)
            break;
        uml::testing::require(waited == 0, "waiting for the child failed");
        if (std::chrono::steady_clock::now() >= deadline) {
            ::kill(child, SIGKILL);
            (void)waitpid(child, &status, 0);
            uml::testing::fail("the child did not finish in time");
        }
        std::this_thread::sleep_for(std::chrono::milliseconds {50});
    }
    ChildRun result;
    result.code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
    std::rewind(log);
    std::array<char, 4096> chunk {};
    std::size_t count = 0;
    while ((count = std::fread(chunk.data(), 1, chunk.size(), log)) > 0)
        result.log.append(chunk.data(), count);
    std::fclose(log);
    if (result.code != 0)
        std::fputs(result.log.c_str(), stderr);
    uml::testing::require(
        WIFEXITED(status), "the child was ended by a signal");
    return result;
}

/* The test that starts itself with `argument` and then `mode`. */
[[nodiscard]] inline ChildRun runChildWithStatistics(
    const char* argument,
    const char* mode,
    std::chrono::seconds budget)
{
    return runChildWithStatistics(
        std::vector<std::string> {argument, mode}, std::vector<std::string> {}, budget);
}

} // namespace uml::gpu::testing
