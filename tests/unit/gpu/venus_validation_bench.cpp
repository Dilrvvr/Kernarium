// SPDX-License-Identifier: GPL-2.0-or-later

// What the renderer's input checks cost a recording command. A guest records
// tight batches of the commands that carry a check on their valid path (the
// viewport, the scissor, the vertex buffer bind, the push constants, the
// descriptor set bind with its dynamic offsets and the push of four writes,
// the commands of a query, and a render pass of two subpasses) into one command
// buffer that is never submitted, and of the descriptor update that needs no
// command buffer, and the program prints the median time the renderer takes
// per command. The same program is linked against the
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

// The objects of the descriptor scenarios.
constexpr std::uint64_t dynamicSetLayout = 300;
constexpr std::uint64_t pushSetLayout = 301;
constexpr std::uint64_t plainSetLayout = 302;
constexpr std::uint64_t bindLayout = 303;
constexpr std::uint64_t pushLayout = 304;
constexpr std::uint64_t dynamicPool = 305;
constexpr std::uint64_t plainPool = 306;
constexpr std::uint64_t firstDynamicSet = 310;   // four sets of the dynamic layout
constexpr std::uint64_t plainSet = 320;
constexpr std::uint32_t dynamicOffsetsOfFourSets = 8;

// The objects of the query and render pass scenarios: a pool of four occlusion queries, one of four timestamps, and a
// render pass of two subpasses and no attachments with its framebuffer.
constexpr std::uint64_t occlusionPool = 330;
constexpr std::uint64_t timestampPool = 331;
constexpr std::uint64_t benchRenderPass = 340;
constexpr std::uint64_t benchFramebuffer = 341;

// Four writes of buffers to bindings 0 to 3.
std::vector<WriteSpec> fourWrites(std::uint64_t set)
{
    std::vector<WriteSpec> writes;
    for (std::uint32_t binding = 0; binding < 4; ++binding) {
        WriteSpec write;
        write.set = set;
        write.binding = binding;
        write.object = bufferId;
        writes.push_back(write);
    }
    return writes;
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
        {"bind-descriptor-sets", 1, [](Stream& s) {
            encodeBindDescriptorSets(s, commandBufferId, false, bindLayout, 0,
                {firstDynamicSet, firstDynamicSet + 1, firstDynamicSet + 2, firstDynamicSet + 3},
                dynamicOffsetsOfFourSets);
        }},
        {"push-descriptor-set", 1, [](Stream& s) {
            encodePushDescriptorWrites(s, commandBufferId, false, pushLayout, 0, fourWrites(0));
        }},
        {"update-descriptor-sets", 1, [](Stream& s) { encodeUpdateDescriptorSets(s, deviceId, fourWrites(plainSet)); }},
        {"begin-end-query", 2, [](Stream& s) {
            encodeBeginQuery(s, commandBufferId, occlusionPool, 2);
            encodeEndQuery(s, commandBufferId, occlusionPool, 2);
        }},
        {"write-timestamp", 1, [](Stream& s) { encodeWriteTimestamp(s, commandBufferId, false, timestampPool, 3); }},
        {"reset-query-pool", 1, [](Stream& s) { encodeResetQueries(s, commandBufferId, occlusionPool, 0, 4); }},
        {"copy-query-pool-results", 1, [](Stream& s) {
            encodeCopyQueryPoolResults(s, commandBufferId, occlusionPool, 0, 4, bufferId, 0, 4, 0);
        }},
        {"render-pass-of-two-subpasses", 3, [](Stream& s) {
            encodeBeginPass(s, commandBufferId, false, benchRenderPass, benchFramebuffer);
            encodeNextSubpass(s, commandBufferId, false);
            encodeEndRenderPass(s, commandBufferId, false);
        }},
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
        encodeBuffer(s, bufferId,
            VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT);
        encodeCreateQueryPool(s, deviceId, {VK_QUERY_TYPE_OCCLUSION, 4, 0}, occlusionPool);
        encodeCreateQueryPool(s, deviceId, {VK_QUERY_TYPE_TIMESTAMP, 4, 0}, timestampPool);
        RenderPassSpec twoSubpasses;
        twoSubpasses.attachments = 0;
        SubpassSpec none;
        none.colors = {};
        twoSubpasses.subpasses = {none, none};
        encodeCreateRenderPass(s, deviceId, twoSubpasses, false, benchRenderPass);
        s.command(createFramebuffer);
        s.u64(deviceId);
        s.ptr(true);
        s.u32(VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO); s.u64(0);
        s.u32(0); s.u64(benchRenderPass);
        s.u32(0); s.arraySize(0);
        s.u32(16); s.u32(16); s.u32(1);
        s.ptr(false);
        s.ptr(true); s.u64(benchFramebuffer);
        // Four sets that take one dynamic uniform and one dynamic storage buffer each, the layout that
        // binds them, a push descriptor layout of four uniform buffers, and a set of four uniform buffers
        // to update.
        DescriptorSetLayoutSpec dynamic;
        dynamic.bindings = {{0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1, VK_SHADER_STAGE_ALL},
            {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, 1, VK_SHADER_STAGE_ALL}};
        DescriptorSetLayoutSpec uniforms;
        for (std::uint32_t binding = 0; binding < 4; ++binding)
            uniforms.bindings.push_back({binding, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_ALL});
        DescriptorSetLayoutSpec push = uniforms;
        push.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT;
        encodeCreateDescriptorSetLayout(s, deviceId, dynamic, dynamicSetLayout);
        encodeCreateDescriptorSetLayout(s, deviceId, push, pushSetLayout);
        encodeCreateDescriptorSetLayout(s, deviceId, uniforms, plainSetLayout);
        encodePipelineLayout(s, deviceId,
            {{dynamicSetLayout, dynamicSetLayout, dynamicSetLayout, dynamicSetLayout}, {}}, bindLayout);
        encodePipelineLayout(s, deviceId, {{pushSetLayout}, {}}, pushLayout);
        encodeCreateDescriptorPool(s, deviceId,
            {4, {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 4}, {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC, 4}},
                std::nullopt, false, std::nullopt}, dynamicPool);
        encodeCreateDescriptorPool(s, deviceId,
            {1, {{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 4}}, std::nullopt, false, std::nullopt}, plainPool);
        encodeAllocateDescriptorSets(s, deviceId, {dynamicPool, {dynamicSetLayout, dynamicSetLayout}, std::nullopt},
            firstDynamicSet);
        encodeAllocateDescriptorSets(s, deviceId, {dynamicPool, {dynamicSetLayout, dynamicSetLayout}, std::nullopt},
            firstDynamicSet + 2);
        encodeAllocateDescriptorSets(s, deviceId, {plainPool, {plainSetLayout}, std::nullopt}, plainSet);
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
        DeviceExtras device;
        device.extensions = {VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME};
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
