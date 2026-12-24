// SPDX-License-Identifier: GPL-2.0-or-later

// The replay of a release's pipeline recording: what it reads and what it
// leaves out, that it submits nothing while its gate is closed, that it draws
// on the process's GL display, and that the display it used stays for the
// renderer.

#include "host_gl_provider.hpp"
#include "pipeline_prewarm.hpp"
#include "require.hpp"
#include "scratch_directory.hpp"

#include <epoxy/egl.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>

namespace {

using uml::gpu::HostGlProvider;
using uml::gpu::parsePipelineRecording;
using uml::gpu::PrewarmGate;
using uml::testing::require;
using namespace std::chrono_literals;

constexpr const char* release = "20261223-los24-r43";

std::string header(int format = uml::gpu::kPipelineRecordingFormat, const char* name = release) {
    return "{\"H\":" + std::to_string(format) + ",\"release\":\"" + name + "\"}\n";
}

std::string shader(const char* hash, const char* stage, const std::string& glsl) {
    return std::string("{\"S\":\"") + hash + "\",\"stage\":\"" + stage +
        "\",\"glsl\":\"#version 140\\n" + glsl + "\"}\n";
}

const std::string vertex = shader("v0", "v", "in vec4 in_0;\\nvoid main() { gl_Position = in_0; }");
const std::string fragment =
    shader("f0", "f", "out vec4 fsout_c0;\\nvoid main() { fsout_c0 = vec4(1.0); }");
const std::string broken = shader("f1", "f", "void main() { syntax");

struct Line {
    std::string key;
    std::string fragmentHash = "f0";
    int separable = 0;
    std::string stencil = "null";
    std::string draw = "36064,0,0,0,0,0,0,0";
    int mode = 5;
    int offset = 0;
};

std::string pipeline(const Line& line) {
    std::string blend;
    for (int i = 0; i < 8; ++i)
        blend += std::string(i ? "," : "") + "[0,1,0,1,0,32774,32774,15]";
    return "{\"P\":\"" + line.key + "\",\"sep\":" + std::to_string(line.separable) +
        ",\"stages\":{\"v\":\"v0\",\"f\":\"" + line.fragmentHash +
        "\"},\"vattr\":1,\"dual\":0,\"nout\":1,\"fsout\":[0],\"mode\":" +
        std::to_string(line.mode) + ",\"ppv\":0,\"srgb\":0,\"draw\":[" + line.draw +
        "],\"color\":[{\"fmt\":32856,\"smp\":0,\"tgt\":3553,\"lvl\":0,"
        "\"layer\":0},null,null,null,null,null,null,null],\"zs\":{\"d\":null,"
        "\"s\":" +
        line.stencil + "},\"blend\":[" + blend +
        "],\"caps\":\"000000000000000000100000000000\",\"rs\":[1029,2305,6914,"
        "6914,36430,36001,37726,5379,0,0,1,1],\"ds\":[513,1,519,0,-1,7680,"
        "7680,7680,255,519,0,255,7680,7680,7680,255],\"va\":[[0,4,5126,0,0," +
        std::to_string(line.offset) + ",0]],\"vb\":[[0,16,0]]}\n";
}

const std::string stencilAttachment =
    "{\"fmt\":36168,\"smp\":0,\"tgt\":3553,\"lvl\":0,\"layer\":0}";

std::string recording() {
    return header() + vertex + fragment + broken + pipeline({.key = "a"}) +
        pipeline({.key = "b", .separable = 1, .stencil = stencilAttachment}) +
        pipeline({.key = "c", .fragmentHash = "f1"});
}

void reads() {
    const auto parsed = parsePipelineRecording(recording(), release);
    require(parsed.has_value());
    require(parsed->damagedLines == 0);
    require(parsed->sources.size() == 3);
    require(parsed->pipelines.size() == 3);
    require(parsed->pipelines[1].separable);
    require(parsed->pipelines[1].stencil.has_value());
    require(!parsed->pipelines[1].depth.has_value());
    require(parsed->pipelines[0].front.valueMask == 0xffffffffU);
}

void refusesOtherRecordings() {
    const std::string body = vertex + fragment + pipeline({.key = "a"});
    require(parsePipelineRecording(header() + body, release).has_value());
    require(!parsePipelineRecording(header() + body, "20261221-los24-r41"));
    require(!parsePipelineRecording(header() + body, ""));
    require(!parsePipelineRecording(header(2) + body, release));
    require(!parsePipelineRecording(body, release));
    require(!parsePipelineRecording("", release));
    require(!parsePipelineRecording("garbage\n" + body, release));
}

void leavesOutDamagedLines() {
    std::string seven = "36064,0,0,0,0,0,0";
    const std::string text = header() + vertex + fragment +
        "not json\n"
        "{\"P\":\"short\"}\n"
        "{\"S\":\"s\",\"stage\":\"q\",\"glsl\":\"x\"}\n" +
        pipeline({.key = "missing", .fragmentHash = "f9"}) +
        pipeline({.key = "wrong-stage", .fragmentHash = "v0"}) +
        pipeline({.key = "draw", .draw = seven}) + pipeline({.key = "mode", .mode = 99}) +
        pipeline({.key = "offset", .offset = 1 << 20}) + pipeline({.key = "kept"}) +
        pipeline({.key = "kept"}) + "{\"P\":\"cu";
    const auto parsed = parsePipelineRecording(text, release);
    require(parsed.has_value());
    require(parsed->pipelines.size() == 1);
    require(parsed->pipelines[0].key == "kept");
    require(parsed->damagedLines == 9);
}

/* Waits, for at most two seconds, until `count` reaches `value`. */
bool reaches(const std::atomic<int>& count, int value) {
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (count.load() < value) {
        if (std::chrono::steady_clock::now() > deadline)
            return false;
        std::this_thread::sleep_for(1ms);
    }
    return true;
}

void stopsBeforeEveryPipelineWhileClosed() {
    uml::gpu::PipelineRecording three;
    three.pipelines.resize(3);
    PrewarmGate gate(false);
    std::atomic<int> started{0};
    uml::gpu::PrewarmCounts counts;
    std::thread worker([&] {
        counts = uml::gpu::replayPipelines(three, gate, [&](const uml::gpu::RecordedPipeline&) {
            const int number = ++started;
            if (number == 1)
                gate.set(false);
            return number != 3;
        });
    });
    std::this_thread::sleep_for(100ms);
    require(started.load() == 0, "a pipeline was made with the gate closed");
    gate.set(true);
    require(reaches(started, 1));
    std::this_thread::sleep_for(100ms);
    require(started.load() == 1, "the replay went on past a closed gate");
    gate.set(true);
    worker.join();
    require(counts.replayed == 3);
    require(counts.failed == 1);
}

bool initialized(void* display) {
    return eglQueryString(static_cast<EGLDisplay>(display), EGL_VERSION) != nullptr;
}

void sharesTheDisplay() {
    void* display = nullptr;
    {
        HostGlProvider renderer;
        display = renderer.display();
        require(display != nullptr, "no host GL display");
        {
            HostGlProvider other;
            require(other.display() == display);
        }
        require(initialized(display), "another user ended the display");
    }
    require(!initialized(display));

    /* Left for the next user, which then ends it. */
    {
        HostGlProvider replay;
        require(replay.display() == display);
        replay.leaveDisplayToNextUser();
    }
    require(initialized(display), "the display was not left");
    {
        HostGlProvider renderer;
        require(renderer.display() == display);
    }
    require(!initialized(display), "the display outlived its last user");

    /* Leaving while the renderer has it leaves nothing behind. */
    {
        HostGlProvider renderer;
        HostGlProvider replay;
        require(renderer.display() == replay.display());
        replay.leaveDisplayToNextUser();
        require(initialized(display));
    }
    require(!initialized(display), "a use was left behind");
}

void replaysOnTheHost() {
    void* display = nullptr;
    {
        HostGlProvider probe;
        display = probe.display();
    }
    const auto parsed = parsePipelineRecording(recording(), release);
    require(parsed.has_value());
    PrewarmGate gate(true);
    const auto counts = uml::gpu::replayOnHostGl(*parsed, gate);
    require(counts.has_value(), "no context to replay on");
    require(counts->replayed == 3);
    require(counts->failed == 1, "the pipelines that should be made were not");
    require(initialized(display), "the replay ended the display");
    {
        HostGlProvider renderer;
        require(renderer.display() == display);
    }
    require(!initialized(display));
}

} // namespace

int main() {
    /* The driver's disk cache of the test's own, not the user's. */
    const auto cache = uml::testing::scratch_directory() / "mesa";
    require(::setenv("MESA_SHADER_CACHE_DIR", cache.c_str(), 1) == 0);
    reads();
    refusesOtherRecordings();
    leavesOutDamagedLines();
    stopsBeforeEveryPipelineWhileClosed();
    sharesTheDisplay();
    replaysOnTheHost();
    std::puts("gpu-pipeline-prewarm: passed");
    return 0;
}
