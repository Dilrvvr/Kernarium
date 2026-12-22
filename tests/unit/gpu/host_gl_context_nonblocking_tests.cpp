// SPDX-License-Identifier: GPL-2.0-or-later

// Each host GL context runs its calls on a driver thread of its own, which a
// compile can hold for a long time. What a caller asks of the context that is
// compiling and can get without waiting for it must come at once, and what it
// asks of it must still come in the end:
//
//  - a query result that is not ready is answered "not available", and the
//    query is made available later, with no flush and no sync from the
//    application, since the specification has it end in finite time;
//  - a query that is used again and again, with nothing between its runs, or
//    while the flush that covers its earlier run is queued behind a compile,
//    never reports an earlier run's result; and
//  - fences and flushes of the context that compiles, however many of them
//    come while it does, do not wait for its driver thread; a switch of context
//    does wait for it, once, and the turns after that are quick; and
//  - an image uploaded into a texture that a draw behind the compile renders
//    to does not wait for the compile either, and is in the texture, after
//    that draw, when the compile is over; and
//  - the same holds when the upload comes from the other context on a thread of
//    its own. On one thread the switch to the other context has already waited
//    for the compile.
//
// The contract under test is observed as time, as the epoch waits' is: a fresh
// fragment shader holds the driver thread for a hundred milliseconds or more.

#include "host_gl_context_rig.hpp"
#include "host_gl_test_support.hpp"
#include "require.hpp"
#include "watchdog.hpp"

#include <epoxy/egl.h>
#include <epoxy/gl.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>

namespace {

using namespace uml::gpu::testing::rig;
using uml::gpu::testing::compileShader;
using uml::gpu::testing::linkProgram;
using uml::gpu::testing::skip;
using uml::testing::require;

constexpr auto queryLimit = 5s;

/* Whether the result of `query` is available now, and how long asking took. */
struct Look {
    GLuint available {};
    Clock::duration took {};
};

[[nodiscard]] Look lookAt(GLuint query)
{
    Look look;
    const auto begin = Clock::now();
    glGetQueryObjectuiv(query, GL_QUERY_RESULT_AVAILABLE, &look.available);
    look.took = Clock::now() - begin;
    return look;
}

/* A query that brackets a draw behind a compile, asked for before the compile
 * is over, answers "not available" without waiting for it, and is available
 * once it is over. */
void aQueryIsNotWaitedFor(Rig& rig)
{
    rig.useFirst();
    SlowDraw draw;
    const auto compile = warmedCompile(draw);
    GLuint query = 0;
    glGenQueries(1, &query);
    glFinish();

    glBeginQuery(GL_ANY_SAMPLES_PASSED, query);
    draw.queue();
    glEndQuery(GL_ANY_SAMPLES_PASSED);
    const GLsync fence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    const auto begin = Clock::now();
    const auto first = lookAt(query);
    std::fprintf(stderr, "a query was asked for after %.0f ms and took %.0f ms of %.0f ms\n",
        milliseconds(Clock::now() - begin), milliseconds(first.took), milliseconds(compile));
    require(first.available == 0,
        "a query behind a compile was available before the compile was over");
    require(first.took < compile / 3,
        "asking for a query's result waited for the compile behind it");

    const auto limit = Clock::now() + queryLimit + compile;
    Look look = first;
    while (look.available == 0 && Clock::now() < limit) {
        std::this_thread::sleep_for(1ms);
        look = lookAt(query);
        require(look.took < compile / 3,
            "asking for a query's result waited for the compile behind it");
    }
    require(look.available == 1, "a query never became available");
    glDeleteSync(fence);
    glDeleteQueries(1, &query);
    glFinish();
}

/* A query that has ended, and that nothing flushes, becomes available. */
void aQueryWithNoFlushBecomesAvailable(Rig& rig)
{
    rig.useFirst();
    SlowDraw draw;
    const auto compile = warmedCompile(draw);
    GLuint query = 0;
    glGenQueries(1, &query);
    glFinish();

    glBeginQuery(GL_ANY_SAMPLES_PASSED, query);
    draw.queue();
    glEndQuery(GL_ANY_SAMPLES_PASSED);
    // Nothing flushes, fences or finishes from here: only the polling.
    const auto begin = Clock::now();
    const auto limit = begin + queryLimit + compile;
    GLuint available = 0;
    while (available == 0 && Clock::now() < limit) {
        available = lookAt(query).available;
        std::this_thread::sleep_for(1ms);
    }
    std::fprintf(stderr, "a query that nothing flushed was available after %.0f ms\n",
        milliseconds(Clock::now() - begin));
    require(available == 1,
        "a query that ended with no flush of the application's never became available");
    glDeleteQueries(1, &query);
    glFinish();
}

/* A draw that either covers its target or discards every fragment, so that a
 * query around it reports 1 or 0. Both are the same, already compiled program;
 * the draw's own program, target and vertex state are bound again by bind(). */
class CoverDraw final {
public:
    CoverDraw()
        : target_(uml::gpu::testing::colourTarget(side, side))
    {
        require(target_.complete, "the target is not complete");
        glGenVertexArrays(1, &array_);
        glBindVertexArray(array_);
        glViewport(0, 0, side, side);
        program_ = linkProgram({
            compileShader(
                GL_VERTEX_SHADER,
                "#version 460 core\n"
                "void main(void) {\n"
                "   vec2 p = vec2((gl_VertexID << 1) & 2, gl_VertexID & 2);\n"
                "   gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);\n"
                "}\n"),
            compileShader(
                GL_FRAGMENT_SHADER,
                "#version 460 core\n"
                "uniform int cover;\n"
                "out vec4 colour;\n"
                "void main(void) {\n"
                "   if (cover == 0)\n"
                "       discard;\n"
                "   colour = vec4(0.2, 0.4, 0.6, 1.0);\n"
                "}\n")});
        glBindFramebuffer(GL_FRAMEBUFFER, target_.framebuffer);
        glUseProgram(program_);
        cover_ = glGetUniformLocation(program_, "cover");
        require(cover_ >= 0, "the covering switch is not there");
        // The first draw is the one that compiles; nobody times it.
        draw(true);
        glFinish();
    }

    CoverDraw(const CoverDraw&) = delete;
    CoverDraw& operator=(const CoverDraw&) = delete;

    ~CoverDraw()
    {
        glDeleteProgram(program_);
        glDeleteVertexArrays(1, &array_);
        glFinish();
    }

    void bind() const
    {
        glBindVertexArray(array_);
        glViewport(0, 0, side, side);
        glBindFramebuffer(GL_FRAMEBUFFER, target_.framebuffer);
        glUseProgram(program_);
    }

    void draw(bool covers) const
    {
        glUniform1i(cover_, covers ? 1 : 0);
        glDrawArrays(GL_TRIANGLES, 0, 3);
    }

private:
    uml::gpu::testing::ColourTarget target_;
    GLuint array_ {};
    GLuint program_ {};
    GLint cover_ {};
};

/* Asks for a query's result until it is available, as a caller that polls
 * does; the result is read once it is. */
[[nodiscard]] GLuint resultOf(GLuint query)
{
    const auto limit = Clock::now() + queryLimit;
    GLuint available = 0;
    while (available == 0 && Clock::now() < limit)
        available = lookAt(query).available;
    require(available == 1, "a reused query never became available");
    GLuint result = 2;
    glGetQueryObjectuiv(query, GL_QUERY_RESULT, &result);
    return result;
}

/* One query object, reused 500 times with a draw that either covers the
 * target or discards every fragment, with nothing between the runs. A run that
 * discards everything must never report the covering run before it. The
 * Zink/KosmicKrisp driver reports a covering run as 0 whatever the queue does,
 * on a share of them that moves with the load on the GPU, so the covering runs
 * are checked only for a result at all: some of them see their own samples. */
void aReusedQueryNeverReportsAnEarlierRun(Rig& rig)
{
    rig.useFirst();
    CoverDraw scene;
    GLuint query = 0;
    glGenQueries(1, &query);

    constexpr unsigned runs = 500;
    unsigned seen = 0;
    for (unsigned run = 0; run < runs; ++run) {
        const bool covers = run % 2 == 0;
        glBeginQuery(GL_ANY_SAMPLES_PASSED, query);
        scene.draw(covers);
        glEndQuery(GL_ANY_SAMPLES_PASSED);
        const GLuint result = resultOf(query);
        if (covers) {
            seen += result == 1U ? 1U : 0U;
        } else if (result != 0U) {
            std::fprintf(stderr, "run %u of %u: the result was %u\n", run, runs, result);
            require(false, "a reused query reported another run's result");
        }
    }
    std::fprintf(stderr, "a reused query saw %u of %u covering runs\n", seen, runs / 2);
    require(seen > 0U, "a reused query never reported a covering run");
    glDeleteQueries(1, &query);
    glFinish();
}

/* The query is used again while the flush that covers its earlier run is
 * still queued behind a compile: when that flush runs it must not mark the
 * query's new run as flushed. The second run discards every fragment, so a
 * result of 1 is the first run's. */
void aQueryUsedAgainBehindACompileIsNotStale(Rig& rig)
{
    rig.useFirst();
    SlowDraw slow;
    const auto compile = warmedCompile(slow);
    CoverDraw scene;
    GLuint query = 0;
    glGenQueries(1, &query);

    constexpr unsigned rounds = 12;
    for (unsigned round = 0; round < rounds; ++round) {
        slow.queue();
        glFlush();
        scene.bind();
        glBeginQuery(GL_ANY_SAMPLES_PASSED, query);
        scene.draw(true);
        glEndQuery(GL_ANY_SAMPLES_PASSED);
        // One poll queues the flush that covers the first run.
        (void)lookAt(query);
        glBeginQuery(GL_ANY_SAMPLES_PASSED, query);
        scene.draw(false);
        glEndQuery(GL_ANY_SAMPLES_PASSED);
        const GLuint result = resultOf(query);
        if (result != 0U) {
            std::fprintf(stderr, "round %u of %u: the result was %u after a compile of %.0f ms\n",
                round, rounds, result, milliseconds(compile));
            require(false, "a query used again behind a compile reported its earlier run");
        }
        glFinish();
    }
    glDeleteQueries(1, &query);
    glFinish();
}

/* The first context holds its driver thread with several fresh draws. Its
 * fences and flushes after them are queued behind the compile and do not wait
 * for it, more of them than a queue of ten batches holds; the switch to the
 * second context does wait, for the driver thread of the context it leaves; and
 * the turns after that, with nothing queued behind a compile, are quick. */
void fencesDoNotWaitForTheCompileAndASwitchDoes(Rig& rig)
{
    rig.useFirst();
    SlowDraw draw;
    const auto compile = warmedCompile(draw);
    glFinish();

    constexpr unsigned draws = 4;
    // Each round queues one batch behind the compile: more than the eight a
    // queue of ten holds, fewer than the twenty-two a queue of 24 holds.
    constexpr unsigned rounds = 16;
    for (unsigned count = 0; count < draws; ++count)
        draw.queue();
    glFlush();

    const auto fenceAndFlush = [] {
        const GLsync fence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
        glFlush();
        glDeleteSync(fence);
    };
    // The first context's turn draws into its target; the second has none.
    const auto clearAndFence = [&fenceAndFlush] {
        glClearColor(0.1F, 0.2F, 0.3F, 1.0F);
        glClear(GL_COLOR_BUFFER_BIT);
        fenceAndFlush();
    };

    Clock::duration slowest {};
    const auto begin = Clock::now();
    for (unsigned round = 0; round < rounds; ++round) {
        const auto turn = Clock::now();
        clearAndFence();
        slowest = std::max(slowest, Clock::now() - turn);
    }
    const auto fenced = Clock::now() - begin;

    const auto leave = Clock::now();
    rig.useSecond();
    const auto left = Clock::now() - leave;

    Clock::duration slowestTurn {};
    for (unsigned round = 0; round < rounds; ++round) {
        const auto turn = Clock::now();
        rig.useFirst();
        clearAndFence();
        rig.useSecond();
        fenceAndFlush();
        slowestTurn = std::max(slowestTurn, Clock::now() - turn);
    }
    std::fprintf(stderr,
        "%u fences took %.0f ms, the slowest %.0f ms; the switch after them %.0f ms; the "
        "slowest turn after that %.0f ms; a compile %.0f ms\n",
        rounds, milliseconds(fenced), milliseconds(slowest), milliseconds(left),
        milliseconds(slowestTurn), milliseconds(compile));
    require(slowest < compile / 3,
        "a fence of the context that compiles waited for its driver thread");
    require(left >= compile / 3,
        "a switch of context did not wait for the driver thread of the context it left");
    require(slowestTurn < compile / 3,
        "a turn with nothing queued behind a compile waited as long as one");
    glFinish();
    rig.useFirst();
    glFinish();
}

/* The texture that a draw behind a compile renders to takes an upload of an
 * image that is too large to queue with the call. The upload is not waited
 * for, and, once the compile is over, the image is in the texture: it came
 * after the draw that the compile holds. */
void aBusyTextureUploadIsNotWaitedFor(Rig& rig)
{
    rig.useFirst();
    SlowDraw draw;
    const auto compile = warmedCompile(draw);
    glFinish();

    std::vector<std::uint8_t> image(static_cast<std::size_t>(side) * side * 4);
    for (std::size_t index = 0; index < image.size(); ++index)
        image[index] = static_cast<std::uint8_t>((index * 7 + index / 5 + 1) & 0xff);

    constexpr unsigned rounds = 4;
    for (unsigned round = 0; round < rounds; ++round) {
        draw.queue();
        glFlush();
        glBindTexture(GL_TEXTURE_2D, draw.texture());
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        const auto begin = Clock::now();
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, side, side, GL_RGBA, GL_UNSIGNED_BYTE, image.data());
        const auto took = Clock::now() - begin;
        require(glGetError() == GL_NO_ERROR, "the upload failed");
        std::fprintf(stderr, "round %u of %u: an upload took %.0f ms of a compile of %.0f ms\n",
            round, rounds, milliseconds(took), milliseconds(compile));
        require(took < compile / 3,
            "an upload into a texture behind a compile waited for the compile");

        std::vector<std::uint8_t> back(image.size());
        glFinish();
        glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, back.data());
        require(glGetError() == GL_NO_ERROR, "reading the texture back failed");
        require(back == image, "the texture does not hold the image that was uploaded after the draw");
        // The next round's image differs from this one's.
        for (auto& byte : image)
            byte = static_cast<std::uint8_t>(byte + 3U);
    }
}

/* The first context's draw is queued behind a compile, and the second
 * context, current on a thread of its own, uploads an image into the texture
 * that draw renders to: an image small enough to be queued with the call, and
 * one that is not. The upload must not wait for the compile, which only the
 * first context's driver thread is held by, and the image must be in the
 * texture, after that draw, once the compile is over. */
void anUploadFromAnotherContextIsNotWaitedFor(Rig& rig)
{
    rig.useFirst();
    SlowDraw draw;
    const auto compile = warmedCompile(draw);
    glFinish();

    // 8 x 8 texels of four bytes are 256 bytes, which fit in a queued call.
    constexpr GLsizei shapes[] = {8, side};
    unsigned seed = 2;
    for (const GLsizei width : shapes) {
        std::vector<std::uint8_t> image(static_cast<std::size_t>(width) * width * 4);
        constexpr unsigned rounds = 3;
        for (unsigned round = 0; round < rounds; ++round, seed += 3) {
            for (std::size_t index = 0; index < image.size(); ++index)
                image[index] = static_cast<std::uint8_t>((index * 5 + index / 7 + seed) & 0xff);

            draw.queue();
            glFlush();

            onASecondThread(rig, [&] {
                glBindTexture(GL_TEXTURE_2D, draw.texture());
                glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
                const auto begin = Clock::now();
                glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, width, width, GL_RGBA, GL_UNSIGNED_BYTE,
                    image.data());
                const auto took = Clock::now() - begin;
                require(glGetError() == GL_NO_ERROR, "the upload from the second context failed");
                std::fprintf(stderr,
                    "%d x %d, round %u of %u: an upload from another context took %.0f ms of a "
                    "compile of %.0f ms\n",
                    width, width, round, rounds, milliseconds(took), milliseconds(compile));
                require(took < compile / 3,
                    "an upload from another context into a texture behind a compile waited for the "
                    "compile");

                std::vector<std::uint8_t> texture(static_cast<std::size_t>(side) * side * 4);
                glFinish();
                glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, texture.data());
                require(glGetError() == GL_NO_ERROR, "reading the texture back failed");
                bool same = true;
                for (GLsizei row = 0; row < width; ++row) {
                    same = same &&
                        std::equal(image.begin() + static_cast<std::ptrdiff_t>(row) * width * 4,
                            image.begin() + static_cast<std::ptrdiff_t>(row + 1) * width * 4,
                            texture.begin() + static_cast<std::ptrdiff_t>(row) * side * 4);
                }
                require(same,
                    "the texture does not hold the image that the other context uploaded after the "
                    "draw");
            });
        }
    }
    rig.useFirst();
    glFinish();
}

struct Case {
    const char* name;
    void (*run)(Rig&);
};

} // namespace

int main(int argc, char** argv)
{
    /* An optional argument keeps only the cases whose name contains it. */
    const char* only = argc > 1 ? argv[1] : nullptr;
    Rig rig;
    if (!rig.ready())
        return skip("no host GL contexts that share objects");
    const Case cases[] = {
        {"a query is not waited for", aQueryIsNotWaitedFor},
        {"a query with no flush becomes available", aQueryWithNoFlushBecomesAvailable},
        {"a reused query never reports an earlier run", aReusedQueryNeverReportsAnEarlierRun},
        {"a query used again behind a compile is not stale",
            aQueryUsedAgainBehindACompileIsNotStale},
        {"fences do not wait for the compile and a switch does",
            fencesDoNotWaitForTheCompileAndASwitchDoes},
        {"a busy texture takes an upload without waiting", aBusyTextureUploadIsNotWaitedFor},
        {"an upload from another context does not wait",
            anUploadFromAnotherContextIsNotWaitedFor},
    };
    for (const auto& test : cases) {
        if (only != nullptr && std::strstr(test.name, only) == nullptr)
            continue;
        uml::testing::Watchdog watchdog {test.name, caseLimit};
        test.run(rig);
        std::fprintf(stderr, "context nonblocking polls: %s: ok\n", test.name);
    }
    return 0;
}
