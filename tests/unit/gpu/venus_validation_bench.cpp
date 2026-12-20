// SPDX-License-Identifier: GPL-2.0-or-later

// What the renderer's input checks cost a recording command. A guest records
// tight batches of the commands that carry a check on their valid path (the
// viewport, the scissor, the vertex buffer bind and the push constants) into
// one command buffer that is never submitted, and the program prints the median
// time the renderer takes per command. The same program is linked against the
// renderer of two builds, with and without the checks, and the two are run in
// alternating blocks (A B B A), as tests/perf/README.md describes for a paired
// measurement; the difference of the two medians is what a valid call pays.
//
// Run with no option it is a smoke test: a hundred iterations of each batch,
// one sample, and the number is not a measurement. A measurement names its own
// size: --iterations 10000 --warmups 2 --samples 7.
//
// The renderer runs in this process, with the host's own Vulkan driver, as it
// does in the product. Nothing is submitted, so no GPU work is made.

#include "require.hpp"
#include "venus_validation_objects.hpp"
#include "venus_validation_wire.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <string>
#include <vector>

namespace {

using uml::testing::require;
using namespace uml::gpu::testing::venus;

struct Options {
    std::uint32_t iterations = 100;
    std::uint32_t warmups = 0;
    std::uint32_t samples = 1;
    std::string scenario;                       // one scenario, or all
};

struct Scenario {
    const char* name;
    std::uint32_t commandsPerIteration;
    std::function<void(Stream&)> record;
};

std::uint32_t number(const char* text, const char* name)
{
    char* end = nullptr;
    const unsigned long value = std::strtoul(text, &end, 10);
    if (end == text || *end != '\0' || value == 0 || value > 1000000UL) {
        std::fprintf(stderr, "%s wants a number from 1 to 1000000, not '%s'\n", name, text);
        std::exit(2);
    }
    return static_cast<std::uint32_t>(value);
}

Options parse(int argc, char** argv)
{
    Options options;
    for (int i = 1; i < argc; ++i) {
        const std::string flag = argv[i];
        const bool hasValue = i + 1 < argc;
        if (flag == "--iterations" && hasValue)
            options.iterations = number(argv[++i], "--iterations");
        else if (flag == "--warmups" && hasValue)
            options.warmups = number(argv[++i], "--warmups");
        else if (flag == "--samples" && hasValue)
            options.samples = number(argv[++i], "--samples");
        else if (flag == "--scenario" && hasValue)
            options.scenario = argv[++i];
        else {
            std::fprintf(stderr,
                "usage: %s [--iterations N] [--warmups N] [--samples N] [--scenario NAME]\n", argv[0]);
            std::exit(2);
        }
    }
    return options;
}

// The commands one iteration records.
std::vector<Scenario> scenarios()
{
    const auto viewport = [](Stream& s) { encodeSetViewports(s, commandBufferId, false, 0, 1); };
    const auto scissor = [](Stream& s) { encodeSetScissors(s, commandBufferId, false, 0, 1); };
    const auto vertexBuffer = [](Stream& s) { encodeBindVertexBuffers(s, commandBufferId, 1, 0, 1, bufferId); };
    const auto pushConstants = [](Stream& s) {
        encodePushConstants(s, commandBufferId, false, layoutId, VK_SHADER_STAGE_VERTEX_BIT, 0, 16);
    };
    return {
        {"set-viewport", 1, viewport},
        {"set-scissor", 1, scissor},
        {"bind-vertex-buffers", 1, vertexBuffer},
        {"push-constants", 1, pushConstants},
        {"mixed", 4, [=](Stream& s) { viewport(s); scissor(s); vertexBuffer(s); pushConstants(s); }},
    };
}

// The command buffer back in the recording state.
void restartRecording(Session& session)
{
    send(session, [](Stream& s) {
        s.command(resetCommandPool);
        s.u64(deviceId); s.u64(poolId); s.u32(0);
        s.command(beginCommandBuffer);
        s.u64(commandBufferId);
        s.ptr(true);
        s.u32(VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO); s.u64(0);
        s.u32(0); s.ptr(false);
    });
}

// The time the renderer takes to record one batch, in nanoseconds per command.
double sample(Session& session, const Scenario& scenario, std::uint32_t iterations)
{
    Stream batch;
    for (std::uint32_t i = 0; i < iterations; ++i)
        scenario.record(batch);
    const auto start = std::chrono::steady_clock::now();
    const bool served = session.send(batch);
    const auto end = std::chrono::steady_clock::now();
    require(served, "the renderer lost the context while recording a batch");
    restartRecording(session);
    const double nanoseconds = static_cast<double>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(end - start).count());
    return nanoseconds / (static_cast<double>(iterations) * scenario.commandsPerIteration);
}

void bringUp(Session& session)
{
    send(session, [](Stream& s) {
        encodePool(s);
        encodeRecordingCommandBuffer(s);
        encodeCreateDescriptorSetLayout(s, deviceId, {}, setLayoutId);
        encodePipelineLayout(s, deviceId, {{setLayoutId}, {{VK_SHADER_STAGE_VERTEX_BIT, 0, 128}}}, layoutId);
        encodeBuffer(s, bufferId, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT);
    });
    const std::uint32_t type = memoryTypeOf(session, getBufferMemoryRequirements, bufferId);
    send(session, [type](Stream& s) {
        encodeMemory(s, bufferMemoryId, type);
        s.command(bindBufferMemory);
        s.u64(deviceId); s.u64(bufferId); s.u64(bufferMemoryId); s.u64(0);
    });
}

} // namespace

int main(int argc, char** argv)
{
    const Options options = parse(argc, argv);
    const vkr_renderer_callbacks callbacks {
        .debug_logger = logRenderer,
        .retire_fence = retireFence,
        .context_fatal = contextFatal,
    };
    require(vkr_renderer_init(vkrRendererThreadSync | vkrRendererAsyncFenceCb, &callbacks),
        "the Venus renderer could not be initialised");
    {
        const DeviceExtras device;
        Session session(1,
            [&device](Stream& s) {
                encodeInstanceAndDevice(s, VK_API_VERSION_1_3, instanceId, physDevId, deviceId, device);
            },
            replyResourceId, replySize, true);
        bringUp(session);
        bool ran = false;
        for (const Scenario& scenario : scenarios()) {
            if (!options.scenario.empty() && options.scenario != scenario.name)
                continue;
            ran = true;
            for (std::uint32_t i = 0; i < options.warmups; ++i)
                sample(session, scenario, options.iterations);
            std::vector<double> times;
            for (std::uint32_t i = 0; i < options.samples; ++i)
                times.push_back(sample(session, scenario, options.iterations));
            std::sort(times.begin(), times.end());
            std::printf("venus-bench %s iterations=%u samples=%u median_ns_per_command=%.2f min=%.2f max=%.2f\n",
                scenario.name, options.iterations, options.samples, times[times.size() / 2], times.front(),
                times.back());
            std::fflush(stdout);
        }
        require(ran, "no scenario has the name given");
    }
    vkr_renderer_fini();
    return 0;
}
