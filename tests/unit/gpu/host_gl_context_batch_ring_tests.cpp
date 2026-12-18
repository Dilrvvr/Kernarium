// SPDX-License-Identifier: GPL-2.0-or-later

// A context's threaded front end keeps its commands in a ring of batches, and
// the lists of the buffers they use in a ring of buffer lists. A context
// starts with ten batches and forty lists, as every Mesa has, and takes one
// more of either when it flushes and finds the next one still with the
// driver thread, which is where it would otherwise wait for the driver:
// that is how a context whose driver thread is compiling goes on queuing up
// to 24 batches, and a context that never has to wait keeps the memory of
// the small rings.
//
// Mesa prints what each context had in use when it was destroyed when it is
// run with GALLIUM_TC_STATS=true, so the count is taken in a child process
// that this one starts with the variable set and reads the standard error of.
// The child drives two contexts of a share group. One child never leaves a
// batch behind: every round is finished before the next. The other holds the
// first context's driver thread with fresh draws and queues far more rounds
// behind them than ten batches hold, so the ring grows while it is full,
// passes its end several times, and the rounds that its batches carried must
// still happen, each after the one before: a buffer takes a different value
// in each round and is copied out in it, and the copies must hold the values
// in turn.
//
// The same statistics say how many flushes a context skipped for having nothing
// to submit: one that fences, waits for its driver thread to run the fence and
// flushes again, many times over, skips those flushes, and the driver thread
// running a batch does not make the next flush look as if work had been queued.

#include "host_gl_context_rig.hpp"
#include "host_gl_test_support.hpp"
#include "require.hpp"
#include "watchdog.hpp"

#include <epoxy/egl.h>
#include <epoxy/gl.h>

#include <mach-o/dyld.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

extern char** environ;

namespace {

using namespace uml::gpu::testing::rig;
using uml::gpu::testing::colourTarget;
using uml::gpu::testing::TextureStorage;
using uml::testing::require;

constexpr const char* childArgument = "--child";
constexpr const char* quietMode = "quiet";
constexpr const char* heldMode = "held";
constexpr const char* bulkMode = "bulk";
constexpr const char* flushMode = "flushes";
constexpr unsigned initialBatches = 10;
constexpr unsigned maximumBatches = 24;
constexpr unsigned initialLists = 40;
constexpr unsigned maximumLists = 56;
// Rounds that take well over two full rings, so that the ring wraps while it
// is full and grown.
constexpr unsigned rounds = 150;
// Fresh draws that keep the driver thread busy while the rounds are queued.
constexpr unsigned holdingDraws = 4;
constexpr auto childTimeBudget = std::chrono::seconds {150};

/* One round of the ordered copies: the source takes this round's value, and
 * the destination takes it at this round's place. A batch that ran in another
 * place, or was overwritten before it ran, leaves a value out of turn. */
[[nodiscard]] std::uint32_t valueOf(unsigned round)
{
    return round * 2654435761U + 17U;
}

void orderedRounds(const bool finishEach)
{
    GLuint buffers[2] {};
    glGenBuffers(2, buffers);
    const std::vector<std::uint32_t> zeros(rounds, 0U);
    glBindBuffer(GL_COPY_READ_BUFFER, buffers[0]);
    glBufferData(GL_COPY_READ_BUFFER, sizeof(std::uint32_t), nullptr, GL_DYNAMIC_DRAW);
    glBindBuffer(GL_COPY_WRITE_BUFFER, buffers[1]);
    glBufferData(GL_COPY_WRITE_BUFFER, static_cast<GLsizeiptr>(rounds * sizeof(std::uint32_t)),
        zeros.data(), GL_DYNAMIC_DRAW);

    // A render pass in every round too: the batches carry render pass
    // information that a batch taken later has to have.
    const auto target = colourTarget(side, side, TextureStorage::immutable);
    require(target.complete, "the target is not complete");

    for (unsigned round = 0; round < rounds; ++round) {
        const std::uint32_t value = valueOf(round);
        glBufferSubData(GL_COPY_READ_BUFFER, 0, sizeof(value), &value);
        glCopyBufferSubData(GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER, 0,
            static_cast<GLintptr>(round * sizeof(value)), sizeof(value));
        glBindFramebuffer(GL_FRAMEBUFFER, target.framebuffer);
        glClearColor(static_cast<float>(round & 0xffU) / 255.0F, 0.25F, 0.5F, 1.0F);
        glClear(GL_COLOR_BUFFER_BIT);
        glFlush();
        if (finishEach)
            glFinish();
    }
    glFinish();
    require(glGetError() == GL_NO_ERROR, "a round raised a GL error");

    std::vector<std::uint32_t> copied(rounds);
    glGetBufferSubData(GL_COPY_WRITE_BUFFER, 0,
        static_cast<GLsizeiptr>(copied.size() * sizeof(std::uint32_t)), copied.data());
    for (unsigned round = 0; round < rounds; ++round) {
        if (copied[round] != valueOf(round)) {
            std::fprintf(stderr, "round %u copied %08x, wanted %08x\n", round,
                static_cast<unsigned>(copied[round]), static_cast<unsigned>(valueOf(round)));
            require(false, "a round ran out of turn or was lost");
        }
    }

    std::array<std::uint8_t, 4> pixel {};
    glBindFramebuffer(GL_FRAMEBUFFER, target.framebuffer);
    glReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel.data());
    const int wanted = static_cast<int>((rounds - 1) & 0xffU);
    require(std::abs(static_cast<int>(pixel[0]) - wanted) <= 1,
        "the last render pass did not leave its clear colour");
    glDeleteBuffers(2, buffers);
}

/* Many small writes with no flush of their own: the batches fill and are
 * queued by size, and the driver flushes only every so many of them, so the
 * lists of the buffers they wrote stay in use for longer than the ring of
 * lists a context starts with is long. Each slot ends with the last value
 * written to it. */
void bulkRounds()
{
    constexpr unsigned slots = 4096;
    constexpr unsigned writes = 90000;
    GLuint buffer = 0;
    glGenBuffers(1, &buffer);
    glBindBuffer(GL_COPY_WRITE_BUFFER, buffer);
    const std::vector<std::uint32_t> zeros(slots, 0U);
    glBufferData(GL_COPY_WRITE_BUFFER, static_cast<GLsizeiptr>(slots * sizeof(std::uint32_t)),
        zeros.data(), GL_DYNAMIC_DRAW);
    for (unsigned write = 0; write < writes; ++write) {
        const std::uint32_t value = valueOf(write);
        glBufferSubData(GL_COPY_WRITE_BUFFER,
            static_cast<GLintptr>((write % slots) * sizeof(value)), sizeof(value), &value);
    }
    glFinish();
    require(glGetError() == GL_NO_ERROR, "a write raised a GL error");
    std::vector<std::uint32_t> stored(slots);
    glGetBufferSubData(GL_COPY_WRITE_BUFFER, 0,
        static_cast<GLsizeiptr>(stored.size() * sizeof(std::uint32_t)), stored.data());
    for (unsigned slot = 0; slot < slots; ++slot) {
        const unsigned last = slot + slots * ((writes - 1 - slot) / slots);
        require(stored[slot] == valueOf(last), "a write ran out of turn or was lost");
    }
    glDeleteBuffers(1, &buffer);
}

// Rounds of a fence and two flushes with nothing queued in between, each after
// the driver thread has had the time to run the fence.
constexpr unsigned emptyRounds = 200;

void emptyFlushes()
{
    for (unsigned round = 0; round < emptyRounds; ++round) {
        const GLsync fence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
        glFlush();
        std::this_thread::sleep_for(std::chrono::milliseconds {2});
        glFlush();
        glDeleteSync(fence);
        glFlush();
    }
    glFinish();
}

// The body of a child: runs in the child, whose standard error the parent reads.
int runChild(const char* mode)
{
    Rig rig;
    if (!rig.ready())
        return uml::gpu::testing::skip("no host GL contexts that share objects");

    rig.useFirst();
    if (std::strcmp(mode, heldMode) == 0) {
        SlowDraw draw;
        (void)warmedCompile(draw);
        glFinish();
        for (unsigned count = 0; count < holdingDraws; ++count)
            draw.queue();
        glFlush();
        // These rounds queue behind the compile; past the 22nd the caller has
        // to wait for it, which is the full ring and not a failure.
        orderedRounds(false);
        // The ring has all it grew to: more rounds, none left behind.
        orderedRounds(true);
    } else if (std::strcmp(mode, bulkMode) == 0) {
        bulkRounds();
    } else if (std::strcmp(mode, flushMode) == 0) {
        emptyFlushes();
    } else {
        orderedRounds(true);
        rig.useSecond();
        orderedRounds(true);
    }
    return 0;
}

[[nodiscard]] std::string executablePath()
{
    std::vector<char> path(4096);
    auto size = static_cast<std::uint32_t>(path.size());
    require(_NSGetExecutablePath(path.data(), &size) == 0, "the test's own path is too long");
    return path.data();
}

struct Use {
    unsigned batches {};
    unsigned lists {};
};

struct Result {
    int code {};
    std::vector<Use> contexts;
    // The most empty flushes any one context skipped.
    unsigned skippedFlushes {};
};

// Runs this binary as a child in `mode` with the statistics on, and returns
// what its log says each context used.
[[nodiscard]] Result runIn(const char* mode)
{
    std::vector<std::string> variables;
    for (char** entry = environ; *entry != nullptr; ++entry) {
        const std::string text = *entry;
        if (!text.starts_with("GALLIUM_TC_STATS="))
            variables.push_back(text);
    }
    variables.emplace_back("GALLIUM_TC_STATS=true");
    std::vector<char*> environment;
    for (std::string& text : variables)
        environment.push_back(text.data());
    environment.push_back(nullptr);

    FILE* const log = std::tmpfile();
    require(log != nullptr, "no file for the child's log");
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, fileno(log), STDERR_FILENO);

    const std::string path = executablePath();
    std::array<char*, 4> arguments {
        const_cast<char*>(path.c_str()),
        const_cast<char*>(childArgument),
        const_cast<char*>(mode),
        nullptr,
    };
    pid_t child = 0;
    const int spawned = posix_spawn(&child, path.c_str(), &actions, nullptr, arguments.data(),
        environment.data());
    posix_spawn_file_actions_destroy(&actions);
    require(spawned == 0, "the child could not be started");

    const auto deadline = std::chrono::steady_clock::now() + childTimeBudget;
    int status = 0;
    for (;;) {
        const pid_t waited = waitpid(child, &status, WNOHANG);
        if (waited == child)
            break;
        require(waited == 0, "waiting for the child failed");
        if (std::chrono::steady_clock::now() >= deadline) {
            ::kill(child, SIGKILL);
            (void)waitpid(child, &status, 0);
            uml::testing::fail("the child did not finish in time");
        }
        std::this_thread::sleep_for(std::chrono::milliseconds {50});
    }
    require(WIFEXITED(status), "the child did not exit");

    Result result;
    result.code = WEXITSTATUS(status);
    std::string text;
    std::rewind(log);
    std::array<char, 4096> chunk {};
    std::size_t count = 0;
    while ((count = std::fread(chunk.data(), 1, chunk.size(), log)) > 0)
        text.append(chunk.data(), count);
    std::fclose(log);
    if (result.code != 0)
        std::fputs(text.c_str(), stderr);

    std::size_t at = 0;
    while ((at = text.find("tc: ", at)) != std::string::npos) {
        unsigned skipped = 0;
        if (std::sscanf(text.c_str() + at, "tc: %u empty flushes skipped", &skipped) == 1)
            result.skippedFlushes = std::max(result.skippedFlushes, skipped);
        Use use;
        unsigned batchLimit = 0;
        unsigned listLimit = 0;
        if (std::sscanf(text.c_str() + at, "tc: %u of %u batches, %u of %u buffer lists",
                &use.batches, &batchLimit, &use.lists, &listLimit) == 4) {
            require(batchLimit == maximumBatches && listLimit == maximumLists,
                "the limits of the rings are not what this test was written for");
            result.contexts.push_back(use);
        }
        at += 4;
    }
    return result;
}

void show(const char* mode, const Result& result)
{
    std::fprintf(stderr, "%s:", mode);
    for (const Use& use : result.contexts)
        std::fprintf(stderr, " [%u batches, %u lists]", use.batches, use.lists);
    std::fprintf(stderr, "\n");
}

} // namespace

int main(int argc, char** argv)
{
    if (argc > 2 && std::strcmp(argv[1], childArgument) == 0) {
        uml::testing::Watchdog watchdog {argv[2], caseLimit};
        return runChild(argv[2]);
    }

    const Result quiet = runIn(quietMode);
    if (quiet.code == uml::gpu::testing::skippedExitCode)
        return quiet.code;
    require(quiet.code == 0, "the child that never waits failed");
    show(quietMode, quiet);
    require(quiet.contexts.size() >= 2, "the child's contexts did not report their rings");
    // A context that never finds its next batch busy takes no more than the
    // ring it started with.
    for (const Use& use : quiet.contexts) {
        require(use.batches == initialBatches,
            "a context that never waited took more batches than it started with");
        require(use.lists == initialLists,
            "a context that never waited took more buffer lists than it started with");
    }

    const Result held = runIn(heldMode);
    require(held.code == 0, "the child that fills its ring failed");
    show(heldMode, held);
    require(held.contexts.size() == quiet.contexts.size(),
        "the child's contexts did not report their rings");
    // The context behind a compile reaches the 24 it may have; the other
    // context, which only waits, stays where it started.
    const auto full = std::count_if(held.contexts.begin(), held.contexts.end(),
        [](const Use& use) { return use.batches == maximumBatches; });
    require(full == 1, "exactly the context behind the compile must reach 24 batches");
    for (const Use& use : held.contexts) {
        require(use.batches == maximumBatches || use.batches == initialBatches,
            "a context has a ring that is neither the one it starts with nor the full one");
        require(use.lists >= initialLists && use.lists <= maximumLists,
            "a context has a number of buffer lists out of range");
        if (use.batches == initialBatches)
            require(use.lists == initialLists,
                "the context that stayed with ten batches took more buffer lists");
    }

    // A fence, the time for the driver thread to run it, and a flush of
    // nothing: the flush is skipped, whatever the driver thread has run.
    const Result flushes = runIn(flushMode);
    require(flushes.code == 0, "the child that flushes nothing failed");
    std::fprintf(stderr, "%s: %u empty flushes skipped of %u rounds\n", flushMode,
        flushes.skippedFlushes, emptyRounds);
    require(flushes.skippedFlushes >= emptyRounds,
        "the flushes that had nothing to submit were not skipped");

    // Writes that fill batch after batch: the rings take what they need, no
    // more than they may have, and every write lands.
    const Result bulk = runIn(bulkMode);
    require(bulk.code == 0, "the child that writes in bulk failed");
    show(bulkMode, bulk);
    require(!bulk.contexts.empty(), "the child's contexts did not report their rings");
    for (const Use& use : bulk.contexts) {
        require(use.batches >= initialBatches && use.batches <= maximumBatches,
            "a context has a number of batches out of range");
        require(use.lists >= initialLists && use.lists <= maximumLists,
            "a context has a number of buffer lists out of range");
    }
    return 0;
}
