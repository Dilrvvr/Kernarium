// SPDX-License-Identifier: GPL-2.0-or-later

// What the tests of the host GL contexts' driver threads share: two contexts of
// one share group that one thread drives in turn, and a draw whose fragment
// shader is new, which holds the context's driver thread for a compile.
#pragma once

#include "host_gl_test_support.hpp"
#include "require.hpp"

#include <epoxy/egl.h>
#include <epoxy/gl.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <string>
#include <thread>

namespace uml::gpu::testing::rig {

using Clock = std::chrono::steady_clock;
using uml::testing::require;
using namespace std::chrono_literals;

constexpr GLsizei side = 64;
// A draw that is the first use of its fragment shader must hold the driver
// thread this long, or the case would order nothing.
constexpr auto compileAtLeast = 40ms;
constexpr auto caseLimit = 90s;

[[nodiscard]] double milliseconds(Clock::duration span) noexcept
{
    return std::chrono::duration<double, std::milli>(span).count();
}

/* One context's way to occupy its driver thread: a draw with a fragment shader
 * that has never run. The program and the target are made in the context that
 * draws. */
class SlowDraw final {
public:
    explicit SlowDraw(GLsizei extent = side)
    {
        target_ = colourTarget(extent, extent, TextureStorage::immutable);
        require(target_.complete, "the target is not complete");
        glGenVertexArrays(1, &array_);
        glBindVertexArray(array_);
        glViewport(0, 0, extent, extent);
    }

    SlowDraw(const SlowDraw&) = delete;
    SlowDraw& operator=(const SlowDraw&) = delete;

    /* Queues the draw; what the driver thread does with it is its own. */
    void queue()
    {
        char constant[32];
        std::snprintf(constant, sizeof(constant), "%.7f", ++variant_ * 1.0e-6);
        // Long enough that the driver's compiler takes its time over it, and
        // different from every earlier one in a constant it cannot fold away.
        std::string body;
        for (unsigned step = 0; step < 240; ++step) {
            body += "   v = fract(sin(v * 12.9898 + " +
                std::to_string(step % 17) + ".37) * 43758.5453) + c;\n";
        }
        const std::string fragment =
            std::string("#version 460 core\n"
                        "out vec4 colour;\n"
                        "void main(void) {\n"
                        "   float c = ") +
            constant +
            ";\n   float v = gl_FragCoord.x * c;\n" + body +
            "   colour = vec4(v, 0.70, 0.15, 1.0);\n}\n";
        const GLuint program = linkProgram({
            compileShader(
                GL_VERTEX_SHADER,
                "#version 460 core\n"
                "void main(void) {\n"
                "   vec2 p = vec2((gl_VertexID << 1) & 2, gl_VertexID & 2);\n"
                "   gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);\n"
                "}\n"),
            compileShader(GL_FRAGMENT_SHADER, fragment.c_str())});
        glBindFramebuffer(GL_FRAMEBUFFER, target_.framebuffer);
        glUseProgram(program);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        require(glGetError() == GL_NO_ERROR, "the draw failed");
        glDeleteProgram(program);
    }

    /* Queues a draw with a program that has run before, so that the driver
     * thread has nothing to compile. The first call compiles the program: end
     * it with a glFinish. */
    void queueWarm()
    {
        if (warm_ == 0) {
            warm_ = linkProgram({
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
                    "out vec4 colour;\n"
                    "void main(void) {\n"
                    "   colour = vec4(gl_FragCoord.x / 64.0, 0.25, 0.5, 1.0);\n"
                    "}\n")});
        }
        glBindFramebuffer(GL_FRAMEBUFFER, target_.framebuffer);
        glUseProgram(warm_);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        require(glGetError() == GL_NO_ERROR, "the warm draw failed");
    }

    /* Queues a draw whose every fragment runs `rounds` rounds of arithmetic:
     * the program is compiled once, and the GPU takes the time, in proportion
     * to `rounds`, not the driver's compiler. The first call compiles the
     * program: end it with a glFinish. */
    void queueHeavy(int rounds)
    {
        if (heavy_ == 0) {
            heavy_ = linkProgram({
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
                    "uniform int rounds;\n"
                    "out vec4 colour;\n"
                    "void main(void) {\n"
                    "   float v = gl_FragCoord.x * 0.001;\n"
                    "   for (int round = 0; round < rounds; ++round)\n"
                    "      v = fract(sin(v * 12.9898 + 0.37) * 43758.5453) + 0.0001;\n"
                    "   colour = vec4(v, 0.70, 0.15, 1.0);\n"
                    "}\n")});
            rounds_ = glGetUniformLocation(heavy_, "rounds");
        }
        glBindFramebuffer(GL_FRAMEBUFFER, target_.framebuffer);
        glUseProgram(heavy_);
        glUniform1i(rounds_, rounds);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        require(glGetError() == GL_NO_ERROR, "the heavy draw failed");
    }

    /* Queues a draw that stores `shade` in the red channel of every pixel, after
     * `rounds` rounds of arithmetic that change it by less than a quantum of
     * eight bits: a picture that holds one shade is whole, and the shade
     * names the draw it came from. The first call compiles the program: end it
     * with a glFinish. */
    void queueShaded(int rounds, float shade)
    {
        if (shaded_ == 0) {
            shaded_ = linkProgram({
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
                    "uniform int rounds;\n"
                    "uniform float shade;\n"
                    "out vec4 colour;\n"
                    "void main(void) {\n"
                    "   float v = gl_FragCoord.x * 0.001;\n"
                    "   for (int round = 0; round < rounds; ++round)\n"
                    "      v = fract(sin(v * 12.9898 + 0.37) * 43758.5453) + 0.0001;\n"
                    "   colour = vec4(shade + v * 1.0e-6, 0.25, 0.5, 1.0);\n"
                    "}\n")});
            shadedRounds_ = glGetUniformLocation(shaded_, "rounds");
            shadedShade_ = glGetUniformLocation(shaded_, "shade");
        }
        glBindFramebuffer(GL_FRAMEBUFFER, target_.framebuffer);
        glUseProgram(shaded_);
        glUniform1i(shadedRounds_, rounds);
        glUniform1f(shadedShade_, shade);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        require(glGetError() == GL_NO_ERROR, "the shaded draw failed");
    }

    /* The texture the draws render into. */
    [[nodiscard]] GLuint texture() const noexcept { return target_.texture; }

    /* How long the driver thread takes over a fresh draw. */
    [[nodiscard]] Clock::duration compile()
    {
        queue();
        const auto begin = Clock::now();
        glFinish();
        return Clock::now() - begin;
    }

private:
    static inline unsigned variant_ {};
    uml::gpu::testing::ColourTarget target_;
    GLuint array_ {};
    GLuint warm_ {};
    GLuint heavy_ {};
    GLint rounds_ {};
    GLuint shaded_ {};
    GLint shadedRounds_ {};
    GLint shadedShade_ {};
};

/* Two contexts of one share group, driven by this thread one at a time. */
class Rig final {
public:
    Rig()
    {
        if (provider_.display() == nullptr)
            return;
        auto parameters = glContextParameters(4, 6);
        first_ = provider_.createContext(parameters);
        parameters.shared = true;
        second_ = first_ != nullptr ? provider_.createContext(parameters) : nullptr;
    }

    ~Rig()
    {
        (void)provider_.makeCurrent(nullptr);
        if (second_ != nullptr)
            provider_.destroyContext(second_);
        if (first_ != nullptr)
            provider_.destroyContext(first_);
    }

    Rig(const Rig&) = delete;
    Rig& operator=(const Rig&) = delete;

    [[nodiscard]] bool ready() const noexcept { return second_ != nullptr; }
    [[nodiscard]] uml::gpu::HostGlProvider& provider() noexcept { return provider_; }
    [[nodiscard]] void* display() noexcept { return provider_.display(); }

    void useFirst() { require(provider_.makeCurrent(first_) == 0, "no first context"); }
    void useSecond() { require(provider_.makeCurrent(second_) == 0, "no second context"); }

private:
    uml::gpu::HostGlProvider provider_;
    void* first_ {};
    void* second_ {};
};

/* Runs `body` with the second context current on a thread of its own, while the
 * first stays current on this one, as an application that has a context on each
 * of two threads: nothing switches away from the first context, so what it
 * queued is still on its driver thread when `body` starts. The first context is
 * current here and the second is not. */
template <typename Body>
void onASecondThread(Rig& rig, Body&& body)
{
    // The first context's last calls may still be on its GL thread, where no
    // other context can see them: the query has them run, and waits for no
    // driver thread.
    require(glGetError() == GL_NO_ERROR, "the first context raised a GL error");
    std::thread thread {[&] {
        rig.useSecond();
        body();
        (void)rig.provider().makeCurrent(nullptr);
    }};
    thread.join();
}

/* The shader the first draw compiles is the slowest, so the case begins with
 * one nobody times. Returns what a fresh draw costs this driver thread. */
[[nodiscard]] Clock::duration warmedCompile(SlowDraw& draw)
{
    (void)draw.compile();
    auto best = draw.compile();
    best = std::min(best, draw.compile());
    std::fprintf(stderr, "a fresh draw holds the driver thread for %.0f ms\n",
        milliseconds(best));
    require(best >= compileAtLeast,
        "a fresh draw was too quick for the case to order anything");
    return best;
}

/* The number of rounds of arithmetic per fragment of a draw of `draw` that
 * takes the GPU at least `atLeast`, found by doubling, and the time it takes.
 * The draw is the first context's, which is current. */
[[nodiscard]] inline bool heavyRoundsFor(
    SlowDraw& draw, Clock::duration atLeast, int& rounds, Clock::duration& gpu)
{
    draw.queueHeavy(1);
    glFinish();
    for (rounds = 1;; rounds *= 2) {
        draw.queueHeavy(rounds);
        const auto begin = Clock::now();
        glFinish();
        gpu = Clock::now() - begin;
        if (gpu >= atLeast)
            return true;
        if (rounds >= (1 << 22))
            return false;
    }
}

} // namespace uml::gpu::testing::rig
