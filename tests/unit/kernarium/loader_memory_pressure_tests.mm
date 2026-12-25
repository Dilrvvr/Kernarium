// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * The last part of the generated source of kernarium-loader-memory-pressure:
 * the loader's file-local forwarders are exercised by compiling the loader's
 * own source into the same translation unit, between the head and this file
 * (cmake/concatenate_sources.cmake joins them; nothing includes an
 * implementation file). A fake runtime table stands in for the framework.
 *
 *   loader_memory_pressure_tests          what the loader delivers, and to whom
 *   loader_memory_pressure_tests --exit   a report or an audio event forwarded
 *                                         after exit() has destroyed ordinary
 *                                         statics reaches the handler that was
 *                                         set
 *   loader_memory_pressure_tests --table  which runtime tables the loader takes,
 *                                         and which framework each flavor names
 *   loader_memory_pressure_tests --settle what the settling calls report: the
 *                                         runtime's envelope and handle, and
 *                                         the loader's forwarding of them
 *   loader_memory_pressure_tests --audio  what the loader does with the audio
 *                                         activity events and the background
 *                                         mode: delivery on the main queue in
 *                                         order, the bound on what waits for
 *                                         it, and the mode's forwarding
 *   loader_memory_pressure_tests --publish a handler set while a runtime is
 *                                         being selected is registered with it
 *   loader_memory_pressure_tests --console restart boundaries and registration
 *                                         changes through the loader's setters
 *   loader_memory_pressure_tests --load NO_ENTRY API_LESS
 *                                         the step the loader names for a
 *                                         selection that failed; the arguments
 *                                         are the two stub runtimes
 */
#include "KernariumMemoryPressure.hpp"
#include "KernariumSettle.hpp"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <dispatch/dispatch.h>
#include <algorithm>
#include <mutex>
#include <pthread.h>
#include <spawn.h>
#include <sys/wait.h>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

kernarium::memory_pressure::Receiver receiver;
bool exitMode = false;
/* What the handler of the exit mode heard: atomics, which have no destructor
 * to run before the hook below. */
std::atomic<int> exitHeard {0};
std::atomic<int> exitLevel {-1};
std::atomic<int> exitResponse {-1};
std::atomic<int> exitAudioHeard {0};
std::atomic<int> exitAudioEvent {-1};
std::atomic<int> exitAudioDetail {-1};

void fakeSet(kernarium_runtime_memory_pressure_callback callback, void* context)
{
    receiver.set(callback, context);
}

[[noreturn]] void fail(const char* message)
{
    std::fprintf(stderr, "loader memory pressure test failed: %s\n", message);
    std::fflush(stderr);
    std::_Exit(1);
}

void check(bool condition, const char* message)
{
    if (!condition)
        fail(message);
}

/* The runtime's thread, as it makes the reports, while the main queue is
 * blocked by the caller: they queue. */
void publishFromRuntimeThread(int count, uml::runtime::PressureLevel level)
{
    std::thread runtime([count, level] {
        for (int index = 0; index < count; ++index)
            receiver.publish({level, uml::runtime::PressureReaction::responding});
    });
    runtime.join();
}

void deliveryTests()
{
    __block std::vector<std::pair<int, int>> heard;
    __block bool onMainQueue = true;
    kernarium_runtime_loader_set_memory_pressure_handler(^(int level, int response) {
        onMainQueue = onMainQueue && NSThread.isMainThread;
        heard.emplace_back(level, response);
    });

    /* The reports reach the handler on the main queue, in order, and none
     * before the queue runs. */
    receiver.publish({uml::runtime::PressureLevel::warn, uml::runtime::PressureReaction::none});
    receiver.publish({uml::runtime::PressureLevel::critical, uml::runtime::PressureReaction::responding});
    receiver.publish({uml::runtime::PressureLevel::critical, uml::runtime::PressureReaction::underway});
    receiver.publish({uml::runtime::PressureLevel::normal, uml::runtime::PressureReaction::none});
    check(heard.empty(), "a report reached the handler before the main queue ran");

    dispatch_async(dispatch_get_main_queue(), ^{
        const std::vector<std::pair<int, int>> expected {
            {KERNARIUM_RUNTIME_MEMORY_PRESSURE_WARNING, KERNARIUM_RUNTIME_MEMORY_RESPONSE_NONE},
            {KERNARIUM_RUNTIME_MEMORY_PRESSURE_CRITICAL, KERNARIUM_RUNTIME_MEMORY_RESPONSE_STARTED},
            {KERNARIUM_RUNTIME_MEMORY_PRESSURE_CRITICAL, KERNARIUM_RUNTIME_MEMORY_RESPONSE_UNDER_WAY},
            {KERNARIUM_RUNTIME_MEMORY_PRESSURE_NORMAL, KERNARIUM_RUNTIME_MEMORY_RESPONSE_NONE},
        };
        check(heard == expected, "the reports did not arrive in order, once each");
        check(onMainQueue, "a report reached the handler off the main queue");

        /* While the main queue is busy (here, this block), what waits is
         * bounded: of 999 reports and one more, the handler that is set when
         * the queue runs hears the newest 32, the latest one last. */
        __block int oldHeard = 0;
        __block std::vector<int> newHeard;
        kernarium_runtime_loader_set_memory_pressure_handler(^(int, int) { ++oldHeard; });
        publishFromRuntimeThread(999, uml::runtime::PressureLevel::warn);
        publishFromRuntimeThread(1, uml::runtime::PressureLevel::critical);
        kernarium_runtime_loader_set_memory_pressure_handler(^(int level, int) { newHeard.push_back(level); });
        dispatch_async(dispatch_get_main_queue(), ^{
            std::vector<int> expected(31, KERNARIUM_RUNTIME_MEMORY_PRESSURE_WARNING);
            expected.push_back(KERNARIUM_RUNTIME_MEMORY_PRESSURE_CRITICAL);
            check(oldHeard == 0, "a replaced handler heard a report");
            check(newHeard == expected, "the newest 32 reports did not arrive in order");
            publishFromRuntimeThread(5, uml::runtime::PressureLevel::critical);
            dispatch_async(dispatch_get_main_queue(), ^{
                check(newHeard.size() == 37U, "a report after a burst was lost or doubled");
                kernarium_runtime_loader_set_memory_pressure_handler(nil);
                receiver.publish({uml::runtime::PressureLevel::critical, uml::runtime::PressureReaction::responding});
                /* A report the runtime was already making when the handler was
                 * cleared is not kept for the next one. */
                forwardMemoryPressure(nullptr, KERNARIUM_RUNTIME_MEMORY_PRESSURE_CRITICAL,
                    KERNARIUM_RUNTIME_MEMORY_RESPONSE_NONE);
                kernarium_runtime_loader_set_memory_pressure_handler(
                    ^(int level, int) { newHeard.push_back(level); });
                dispatch_async(dispatch_get_main_queue(), ^{
                    check(newHeard.size() == 37U, "a report made with no handler reached the next one");
                    std::puts("loader memory pressure: delivery ok");
                    std::fflush(stdout);
                    std::_Exit(0);
                });
            });
        });
    });
}

void unusedEntry() {}

/* A table of the given version with every entry set. */
kernarium_runtime_api fullTable(uint32_t version)
{
    kernarium_runtime_api api {};
    api.abi_version = version;
    api.struct_size = sizeof(api);
    api.guest_page_size = 4096U;
    api.guest_flavor = KERNARIUM_RUNTIME_GUEST_LINUX;
    void (*entry)() = unusedEntry;
    constexpr std::size_t first = offsetof(kernarium_runtime_api, run);
    check((sizeof(api) - first) % sizeof(entry) == 0, "the table has an entry that is no function pointer");
    for (std::size_t offset = first; offset < sizeof(api); offset += sizeof(entry))
        std::memcpy(reinterpret_cast<unsigned char*>(&api) + offset, &entry, sizeof(entry));
    return api;
}

/* What the fake runtime was asked by the JIT query, and what it answers. */
struct FakeJitQuery {
    std::uint32_t memory = 0;
    std::uint32_t processors = 0;
    int calls = 0;
    int answer = 0;
} fakeJit;

int fakeJitMatchesPrepared(std::uint32_t memory, std::uint32_t processors)
{
    fakeJit.memory = memory;
    fakeJit.processors = processors;
    ++fakeJit.calls;
    return fakeJit.answer;
}

/* The loader's JIT query answers no with no runtime, and with one hands the
 * runtime's answer back for the memory and vCPU count it was asked about. */
void jitQueryTests()
{
    selectedApi.store(nullptr);
    check(kernarium_runtime_loader_jit_matches_prepared(2048U, 6U) == 0,
        "the JIT query said yes with no runtime");
    check(fakeJit.calls == 0, "the JIT query reached a runtime with none loaded");

    static kernarium_runtime_api table;
    table = fullTable(KERNARIUM_RUNTIME_API_VERSION);
    table.jit_matches_prepared = fakeJitMatchesPrepared;
    selectedApi.store(&table);
    fakeJit.answer = 1;
    check(kernarium_runtime_loader_jit_matches_prepared(2048U, 6U) == 1,
        "the runtime's yes did not reach the caller");
    check(fakeJit.calls == 1 && fakeJit.memory == 2048U && fakeJit.processors == 6U,
        "the runtime was not asked about the caller's guest");
    fakeJit.answer = 0;
    check(kernarium_runtime_loader_jit_matches_prepared(1024U, 2U) == 0,
        "the runtime's no did not reach the caller");
    check(fakeJit.calls == 2 && fakeJit.memory == 1024U && fakeJit.processors == 2U,
        "the second question was not forwarded as asked");
    selectedApi.store(nullptr);
}

/* What the fake runtime was asked by the GPU hold that waits for quiet. */
struct FakeGpuIdleHold {
    std::uint32_t quiet = 0;
    std::uint32_t limit = 0;
    int calls = 0;
    int answer = 0;
    std::uint32_t outcome = 0;
    std::uint32_t waited = 0;
} fakeIdleHold;

int fakeHoldGpuWhenIdle(std::uint32_t quiet, std::uint32_t limit, kernarium_runtime_gpu_idle_hold* report)
{
    fakeIdleHold.quiet = quiet;
    fakeIdleHold.limit = limit;
    ++fakeIdleHold.calls;
    if (report != nullptr) {
        report->outcome = fakeIdleHold.outcome;
        report->waited_ms = fakeIdleHold.waited;
    }
    return fakeIdleHold.answer;
}

/* The loader's hold that waits for quiet says no guest runs with no runtime
 * (and refuses a report that is too small, touching nothing), and with one forwards the times and
 * hands the answer and the report back. */
void gpuIdleHoldTests()
{
    selectedApi.store(nullptr);
    kernarium_runtime_gpu_idle_hold report {sizeof(report), 99U, 99U};
    check(kernarium_runtime_loader_hold_gpu_when_idle(200U, 1500U, &report) == -1,
        "the hold took effect with no runtime");
    check(report.outcome == KERNARIUM_RUNTIME_GPU_IDLE_NO_GUEST && report.waited_ms == 0U,
        "the report did not say that no guest runs");
    check(kernarium_runtime_loader_hold_gpu_when_idle(200U, 1500U, nullptr) == -1,
        "the hold with no report took effect with no runtime");
    kernarium_runtime_gpu_idle_hold tiny {4U, 99U, 99U};
    check(kernarium_runtime_loader_hold_gpu_when_idle(200U, 1500U, &tiny) == -EINVAL && tiny.outcome == 99U,
        "a report too small is refused with no runtime as the runtime refuses it, and is not written");
    check(fakeIdleHold.calls == 0, "the hold reached a runtime with none loaded");

    static kernarium_runtime_api table;
    table = fullTable(KERNARIUM_RUNTIME_API_VERSION);
    table.hold_gpu_when_idle = fakeHoldGpuWhenIdle;
    selectedApi.store(&table);
    fakeIdleHold.answer = 1;
    fakeIdleHold.outcome = KERNARIUM_RUNTIME_GPU_IDLE_QUIET;
    fakeIdleHold.waited = 230U;
    report = {sizeof(report), 0U, 0U};
    check(kernarium_runtime_loader_hold_gpu_when_idle(200U, 1500U, &report) == 1,
        "the runtime's answer did not reach the caller");
    check(fakeIdleHold.calls == 1 && fakeIdleHold.quiet == 200U && fakeIdleHold.limit == 1500U,
        "the times were not forwarded as asked");
    check(report.outcome == KERNARIUM_RUNTIME_GPU_IDLE_QUIET && report.waited_ms == 230U,
        "the runtime's report did not reach the caller");
    fakeIdleHold.answer = 0;
    fakeIdleHold.outcome = KERNARIUM_RUNTIME_GPU_IDLE_LIMIT;
    check(kernarium_runtime_loader_hold_gpu_when_idle(200U, 0U, nullptr) == 0 && fakeIdleHold.limit == 0U,
        "a hold with no report and no time was not forwarded");
    selectedApi.store(nullptr);
}

/* What the fake runtime was told of the screen's shape, and what it answers. */
struct FakeDisplayEdges {
    std::string value;
    bool isNull = false;
    int calls = 0;
    int answer = 0;
} fakeDisplayEdges;

int fakeSetAndroidDisplayEdges(const char* value)
{
    fakeDisplayEdges.isNull = value == nullptr;
    fakeDisplayEdges.value = value == nullptr ? "" : value;
    ++fakeDisplayEdges.calls;
    return fakeDisplayEdges.answer;
}

/* The loader's setter of the screen's shape says no runtime is loaded with none
 * (and does not ask a runtime that is not there), and with one forwards the text
 * as given, null included, and hands the answer back. */
void displayEdgesTests()
{
    selectedApi.store(nullptr);
    check(kernarium_runtime_loader_set_android_display_edges("1/804x1748/-/-/0/0/0") == -ENODEV,
        "the setter took effect with no runtime");
    check(kernarium_runtime_loader_set_android_display_edges(nullptr) == -ENODEV,
        "the setter with null took effect with no runtime");
    check(fakeDisplayEdges.calls == 0, "the setter reached a runtime with none loaded");

    static kernarium_runtime_api table;
    table = fullTable(KERNARIUM_RUNTIME_API_VERSION);
    table.set_android_display_edges = fakeSetAndroidDisplayEdges;
    selectedApi.store(&table);
    check(kernarium_runtime_loader_set_android_display_edges("1/804x1748/0,28,250,73/322,68/124/124/37") == 0,
        "the runtime's answer did not reach the caller");
    check(fakeDisplayEdges.calls == 1 && fakeDisplayEdges.value == "1/804x1748/0,28,250,73/322,68/124/124/37" &&
              !fakeDisplayEdges.isNull,
        "the value was not forwarded as given");
    fakeDisplayEdges.answer = -EINVAL;
    check(kernarium_runtime_loader_set_android_display_edges("off") == -EINVAL && fakeDisplayEdges.value == "off",
        "a refusal did not reach the caller, or the value was changed on the way");
    fakeDisplayEdges.answer = 0;
    check(kernarium_runtime_loader_set_android_display_edges(nullptr) == 0 && fakeDisplayEdges.isNull &&
              fakeDisplayEdges.calls == 3,
        "null was not forwarded as null");
    selectedApi.store(nullptr);
}

/* What the fake runtime was asked to do with the vCPU threads' quality of
 * service, and what it answers. */
struct FakeBackgroundQos {
    int raised = -1;
    int calls = 0;
    int answer = 0;
} fakeBackgroundQos;

int fakeSetBackgroundQos(int raised)
{
    fakeBackgroundQos.raised = raised;
    ++fakeBackgroundQos.calls;
    return fakeBackgroundQos.answer;
}

/* The loader's raise says -1 with no runtime (and asks none), and with one
 * forwards the request as given and hands the number of threads back. */
void backgroundQosTests()
{
    selectedApi.store(nullptr);
    check(kernarium_runtime_loader_set_background_qos(1) == -1, "the raise took effect with no runtime");
    check(fakeBackgroundQos.calls == 0, "the raise reached a runtime with none loaded");

    static kernarium_runtime_api table;
    table = fullTable(KERNARIUM_RUNTIME_API_VERSION);
    table.set_background_qos = fakeSetBackgroundQos;
    selectedApi.store(&table);
    fakeBackgroundQos.answer = 6;
    check(kernarium_runtime_loader_set_background_qos(1) == 6, "the number of threads did not reach the caller");
    check(fakeBackgroundQos.calls == 1 && fakeBackgroundQos.raised == 1, "the raise was not forwarded as asked");
    check(kernarium_runtime_loader_set_background_qos(0) == 6 && fakeBackgroundQos.calls == 2 &&
              fakeBackgroundQos.raised == 0,
        "the end of the raise was not forwarded as asked");
    selectedApi.store(nullptr);
}

/* What the fake runtime was asked for the guest processes that wait on the
 * held GPU, and what it answers. */
struct FakeGpuWaiters {
    int calls = 0;
    int answer = 0;
    std::uint32_t held = 0;
    std::uint32_t count = 0;
    std::uint32_t pid = 0;
} fakeWaiters;

int fakeReadGpuWaiters(kernarium_runtime_gpu_waiters* waiters)
{
    ++fakeWaiters.calls;
    waiters->held = fakeWaiters.held;
    waiters->count = fakeWaiters.count;
    waiters->waiters[0].pid = fakeWaiters.pid;
    return fakeWaiters.answer;
}

/* The loader's read of the waiters says no guest with no runtime (and asks
 * none), and with one hands the runtime's answer and the structure it filled
 * back. */
void gpuWaitersTests()
{
    selectedApi.store(nullptr);
    kernarium_runtime_gpu_waiters waiters {};
    waiters.struct_size = sizeof(waiters);
    check(kernarium_runtime_loader_read_gpu_waiters(&waiters) == -ENODEV,
        "the read of the waiters took effect with no runtime");
    check(fakeWaiters.calls == 0, "the read reached a runtime with none loaded");

    static kernarium_runtime_api table;
    table = fullTable(KERNARIUM_RUNTIME_API_VERSION);
    table.read_gpu_waiters = fakeReadGpuWaiters;
    selectedApi.store(&table);
    fakeWaiters = {.answer = 0, .held = 1, .count = 1, .pid = 4321};
    check(kernarium_runtime_loader_read_gpu_waiters(&waiters) == 0, "the runtime's answer did not reach the caller");
    check(fakeWaiters.calls == 1 && waiters.held == 1 && waiters.count == 1 && waiters.waiters[0].pid == 4321U,
        "the structure the runtime filled did not reach the caller");
    fakeWaiters.answer = -ENODEV;
    check(kernarium_runtime_loader_read_gpu_waiters(&waiters) == -ENODEV,
        "the runtime's refusal did not reach the caller");
    selectedApi.store(nullptr);
}

/* What the fake runtime was told about the media cushion. */
struct FakeCushion {
    std::uint32_t depth = 0;
    int command = 0;
    int calls = 0;
} fakeCushion;

int fakeSetAudioCushion(std::uint32_t milliseconds)
{
    if (milliseconds > KERNARIUM_RUNTIME_AUDIO_CUSHION_MAXIMUM_MS)
        return -EINVAL;
    fakeCushion.depth = milliseconds;
    return 0;
}

int fakeAudioCushionCommand(int command)
{
    if (command < KERNARIUM_RUNTIME_AUDIO_CUSHION_HOLD || command > KERNARIUM_RUNTIME_AUDIO_CUSHION_FLUSH)
        return -EINVAL;
    ++fakeCushion.calls;
    fakeCushion.command = command;
    return 0;
}

/* The loader's cushion calls say no guest with no runtime (and ask none), and
 * with one hand the depth and the commands over and the runtime's refusals
 * back. */
void audioCushionTests()
{
    selectedApi.store(nullptr);
    fakeCushion = {};
    check(kernarium_runtime_loader_set_audio_cushion(3000U) == -ENODEV && fakeCushion.depth == 0,
        "the cushion's depth took effect with no runtime");
    check(kernarium_runtime_loader_audio_cushion_command(KERNARIUM_RUNTIME_AUDIO_CUSHION_HOLD) == -ENODEV &&
            fakeCushion.calls == 0,
        "a cushion command reached a runtime with none loaded");

    static kernarium_runtime_api table;
    table = fullTable(KERNARIUM_RUNTIME_API_VERSION);
    table.set_audio_cushion = fakeSetAudioCushion;
    table.audio_cushion_command = fakeAudioCushionCommand;
    selectedApi.store(&table);
    check(kernarium_runtime_loader_set_audio_cushion(3000U) == 0 && fakeCushion.depth == 3000U,
        "the depth did not reach the runtime");
    check(kernarium_runtime_loader_set_audio_cushion(KERNARIUM_RUNTIME_AUDIO_CUSHION_MAXIMUM_MS + 1U) == -EINVAL &&
            fakeCushion.depth == 3000U,
        "a depth the runtime refuses was not reported or changed the setting");
    check(kernarium_runtime_loader_set_audio_cushion(0U) == 0 && fakeCushion.depth == 0,
        "no cushion did not reach the runtime");
    for (const int command : {KERNARIUM_RUNTIME_AUDIO_CUSHION_HOLD, KERNARIUM_RUNTIME_AUDIO_CUSHION_RESUME,
             KERNARIUM_RUNTIME_AUDIO_CUSHION_FLUSH}) {
        check(kernarium_runtime_loader_audio_cushion_command(command) == 0 && fakeCushion.command == command,
            "a cushion command did not reach the runtime as given");
    }
    check(kernarium_runtime_loader_audio_cushion_command(0) == -EINVAL && fakeCushion.calls == 3,
        "a command the runtime refuses was not reported");
    selectedApi.store(nullptr);
}

/* What the fake runtime was sent of the stylus. */
struct FakeStylus {
    int calls = 0;
    std::uint32_t flags = 0;
    double x = 0;
} fakeStylus;

void fakeSendStylus(const kernarium_runtime_stylus_sample* sample)
{
    ++fakeStylus.calls;
    fakeStylus.flags = sample->flags;
    fakeStylus.x = sample->x;
}

/* The loader's stylus call does nothing with no runtime, and with one hands the
 * sample over as it is. */
void stylusTests()
{
    selectedApi.store(nullptr);
    fakeStylus = {};
    kernarium_runtime_stylus_sample sample {};
    sample.struct_size = sizeof(sample);
    sample.flags = KERNARIUM_RUNTIME_STYLUS_IN_RANGE | KERNARIUM_RUNTIME_STYLUS_CONTACT;
    sample.x = 1234.5;
    kernarium_runtime_loader_send_stylus(&sample);
    check(fakeStylus.calls == 0, "a stylus sample reached a runtime with none loaded");

    static kernarium_runtime_api table;
    table = fullTable(KERNARIUM_RUNTIME_API_VERSION);
    table.send_stylus = fakeSendStylus;
    selectedApi.store(&table);
    kernarium_runtime_loader_send_stylus(&sample);
    check(fakeStylus.calls == 1 && fakeStylus.x == 1234.5 &&
            fakeStylus.flags == (KERNARIUM_RUNTIME_STYLUS_IN_RANGE | KERNARIUM_RUNTIME_STYLUS_CONTACT),
        "the stylus sample did not reach the runtime as given");
    selectedApi.store(nullptr);
}

void forwardCheckTests()
{
    static unsigned checks;
    static unsigned resumes;
    kernarium_runtime_api api {};
    api.check_port_forwards = [] {
        ++checks;
        return -EIO;
    };
    api.resume = [] { ++resumes; };
    selectedApi.store(nullptr);
    check(kernarium_runtime_loader_check_port_forwards() == -ENODEV,
        "an unloaded runtime accepted a forward check");
    selectedApi.store(&api);
    check(kernarium_runtime_loader_check_port_forwards() == -EIO &&
            checks == 1 && resumes == 0,
        "a return without a pause must send one check and report its result");
    kernarium_runtime_loader_resume();
    check(kernarium_runtime_loader_check_port_forwards() == -EIO &&
            checks == 2 && resumes == 1,
        "a return after resume must send one check and report its result");
    selectedApi.store(nullptr);
}

/* The capture entry (runtime API 66) is forwarded as given, and the loader
 * names an unloaded runtime without calling the callback. */
void captureTests()
{
    struct Seen {
        unsigned calls = 0;
        std::uint32_t geometry = 0;
        kernarium_runtime_capture_callback callback = nullptr;
        void* context = nullptr;
    };
    static Seen seen;
    static int token;
    static unsigned delivered;
    const auto delivery = [](void*, const kernarium_runtime_capture*) { ++delivered; };

    kernarium_runtime_api api {};
    api.capture_guest_frame = [](std::uint32_t geometry, kernarium_runtime_capture_callback callback, void* context) {
        ++seen.calls;
        seen.geometry = geometry;
        seen.callback = callback;
        seen.context = context;
        return callback == nullptr ? -EINVAL : 0;
    };
    selectedApi.store(nullptr);
    check(kernarium_runtime_loader_capture_guest_frame(KERNARIUM_RUNTIME_CAPTURE_PRESENTED, delivery, &token) == -ENODEV,
        "an unloaded runtime accepted a capture");
    check(seen.calls == 0 && delivered == 0, "an unloaded runtime was asked for a capture");
    selectedApi.store(&api);
    check(kernarium_runtime_loader_capture_guest_frame(KERNARIUM_RUNTIME_CAPTURE_PRESENTED, delivery, &token) == 0 &&
            seen.calls == 1 && seen.geometry == KERNARIUM_RUNTIME_CAPTURE_PRESENTED && seen.callback == delivery &&
            seen.context == &token,
        "a capture did not reach the runtime as given");
    check(kernarium_runtime_loader_capture_guest_frame(KERNARIUM_RUNTIME_CAPTURE_SCANOUT, delivery, nullptr) == 0 &&
            seen.calls == 2 && seen.geometry == KERNARIUM_RUNTIME_CAPTURE_SCANOUT && seen.context == nullptr,
        "a scanout capture did not reach the runtime as given");
    check(kernarium_runtime_loader_capture_guest_frame(KERNARIUM_RUNTIME_CAPTURE_SCANOUT, nullptr, nullptr) == -EINVAL &&
            seen.calls == 3 && seen.callback == nullptr,
        "the runtime's refusal of a capture was not reported");
    selectedApi.store(nullptr);
}

/* The loader hands the runtime the bound a termination settles in, and the
 * runtime's answer back; with no runtime loaded it answers -1 and asks nothing. */
void settleForTerminationTests()
{
    static int boundAsked;
    static unsigned calls;
    static int answer;
    kernarium_runtime_api api = fullTable(KERNARIUM_RUNTIME_API_VERSION);
    api.settle_for_termination = [](int bound) {
        boundAsked = bound;
        ++calls;
        return answer;
    };
    selectedApi.store(nullptr);
    check(kernarium_runtime_loader_settle_for_termination(1500) == -1 && calls == 0,
        "an unloaded runtime was asked to settle for the termination");
    selectedApi.store(&api);
    answer = 1;
    check(kernarium_runtime_loader_settle_for_termination(1500) == 1 && calls == 1 && boundAsked == 1500,
        "the settle for the termination did not reach the runtime as asked");
    answer = 0;
    check(kernarium_runtime_loader_settle_for_termination(250) == 0 && calls == 2 && boundAsked == 250,
        "the runtime's answer to the termination settle was not reported");
    selectedApi.store(nullptr);
}

/* The loader hands the runtime the service types Android finds devices by,
 * and the runtime's answer back; with no runtime loaded it answers -ENODEV and
 * asks nothing. */
void localDiscoveryTests()
{
    static std::string given;
    static unsigned calls;
    static int answer;
    calls = 0;
    answer = 0;
    given = "untouched";
    kernarium_runtime_api api = fullTable(KERNARIUM_RUNTIME_API_VERSION);
    api.set_local_discovery = [](const char* types) {
        given = types != nullptr ? types : "(null)";
        ++calls;
        return answer;
    };
    selectedApi.store(nullptr);
    check(kernarium_runtime_loader_set_local_discovery("_ipp._tcp") == -ENODEV && calls == 0,
        "an unloaded runtime was asked to find devices");
    selectedApi.store(&api);
    check(kernarium_runtime_loader_set_local_discovery("_ipp._tcp,_smb._tcp") == 0 && calls == 1 &&
            given == "_ipp._tcp,_smb._tcp",
        "the service types did not reach the runtime as given");
    check(kernarium_runtime_loader_set_local_discovery("") == 0 && calls == 2 && given.empty(),
        "the empty list, which switches the search off, did not reach the runtime");
    answer = -EINVAL;
    check(kernarium_runtime_loader_set_local_discovery("_nonsense") == -EINVAL && calls == 3,
        "the runtime's refusal of a list was not reported");
    selectedApi.store(nullptr);
}

/* The loader asks the runtime whether something was heard just now and hands
 * its answer back; with no runtime loaded it answers -ENODEV and asks
 * nothing. */
void audioHeardTests()
{
    static uint32_t asked;
    static unsigned calls;
    static int answer;
    calls = 0;
    answer = 1;
    asked = 0;
    kernarium_runtime_api api = fullTable(KERNARIUM_RUNTIME_API_VERSION);
    api.get_audio_heard = [](uint32_t milliseconds) {
        asked = milliseconds;
        ++calls;
        return answer;
    };
    selectedApi.store(nullptr);
    check(kernarium_runtime_loader_audio_heard(500) == -ENODEV && calls == 0,
        "an unloaded runtime was asked what was heard");
    selectedApi.store(&api);
    check(kernarium_runtime_loader_audio_heard(500) == 1 && calls == 1 && asked == 500,
        "the window did not reach the runtime as given");
    answer = 0;
    check(kernarium_runtime_loader_audio_heard(100) == 0 && calls == 2 && asked == 100,
        "the runtime's answer was not reported");
}

/* The loader hands the runtime the recording and the release id it is given,
 * as they are; with no runtime loaded it answers -1 and asks nothing. */
void prepareGraphicsProgramsTests()
{
    static const char* recordingAsked;
    static const char* releaseAsked;
    static unsigned calls;
    static const char recording[] = "/recording.jsonl";
    static const char release[] = "release";
    kernarium_runtime_api api = fullTable(KERNARIUM_RUNTIME_API_VERSION);
    api.prepare_graphics_programs = [](const char* path, const char* releaseId) {
        recordingAsked = path;
        releaseAsked = releaseId;
        ++calls;
    };
    selectedApi.store(nullptr);
    check(kernarium_runtime_loader_prepare_graphics_programs(recording, release) == -1 && calls == 0,
        "an unloaded runtime was asked to prepare graphics programs");
    selectedApi.store(&api);
    check(kernarium_runtime_loader_prepare_graphics_programs(recording, release) == 0 && calls == 1 &&
            recordingAsked == recording && releaseAsked == release,
        "the request to prepare graphics programs did not reach the runtime as asked");
    selectedApi.store(nullptr);
}

/* The loader takes the table of its own version and refuses one of any other,
 * a table too short for the entries it reads, and one that lacks an entry
 * added since version 39. Versions 49, 50, 51, 52, 53, 54, 55, 56, 57, 58 and 59 are
 * refused by name: 49 reads every nonzero use_jit as a JIT request, 50 is
 * another table's number, 51 has no hold that waits for quiet, 52 no way to
 * tell the guest the screen's shape, 53 no way to raise the vCPU threads'
 * quality of service, 54 no way to say that the media session is paused, 55 no
 * way to read the processes that wait on a held GPU, 56 no media cushion,
 * 57 no stylus, 58 no clipboard bit, 59 no x86-64 flavor, 60 no image
 * boot request, 61 no memory planning setter and 62 no port-forward
 * requests. */
void tableTests()
{
    kernarium_runtime_api api = fullTable(KERNARIUM_RUNTIME_API_VERSION);
    check(validApi(&api, KERNARIUM_RUNTIME_GUEST_LINUX), "the table of the loader's version was refused");
    check(!validApi(&api, KERNARIUM_RUNTIME_GUEST_ANDROID), "a table of another guest flavor was taken");
    check(!validApi(&api, KERNARIUM_RUNTIME_GUEST_LINUX_X86_64), "a Linux table was taken for the x86-64 flavor");
    check(!validApi(nullptr, KERNARIUM_RUNTIME_GUEST_LINUX), "a null table was taken");

    /* A table states its own flavor, and only a loader asking for that one
     * takes it. */
    for (const uint32_t flavor : {KERNARIUM_RUNTIME_GUEST_LINUX, KERNARIUM_RUNTIME_GUEST_ANDROID, KERNARIUM_RUNTIME_GUEST_LINUX_X86_64}) {
        api = fullTable(KERNARIUM_RUNTIME_API_VERSION);
        api.guest_flavor = flavor;
        for (const uint32_t asked : {KERNARIUM_RUNTIME_GUEST_LINUX, KERNARIUM_RUNTIME_GUEST_ANDROID, KERNARIUM_RUNTIME_GUEST_LINUX_X86_64})
            check(validApi(&api, asked) == (asked == flavor), "a table was taken for a flavor other than its own");
    }
    api = fullTable(KERNARIUM_RUNTIME_API_VERSION);

    for (const uint32_t version : {39U, 40U, 41U, 42U, 43U, 44U, 45U, 46U, 47U, 48U, 49U, 50U, 51U, 52U, 53U, 54U,
             55U, 56U, 57U, 58U, 59U, 60U, KERNARIUM_RUNTIME_API_VERSION - 1U, KERNARIUM_RUNTIME_API_VERSION + 1U}) {
        api = fullTable(version);
        check(!validApi(&api, KERNARIUM_RUNTIME_GUEST_LINUX), "a table of another version was taken");
    }

    api = fullTable(KERNARIUM_RUNTIME_API_VERSION);
    api.struct_size = offsetof(kernarium_runtime_api, set_memory_planning_limit);
    check(!validApi(&api, KERNARIUM_RUNTIME_GUEST_LINUX), "a table without the memory planning entry was taken");

    api = fullTable(KERNARIUM_RUNTIME_API_VERSION);
    api.struct_size = offsetof(kernarium_runtime_api, send_stylus);
    check(!validApi(&api, KERNARIUM_RUNTIME_GUEST_LINUX), "a table without the stylus entry was taken");

    api = fullTable(KERNARIUM_RUNTIME_API_VERSION);
    api.struct_size = offsetof(kernarium_runtime_api, audio_cushion_command);
    check(!validApi(&api, KERNARIUM_RUNTIME_GUEST_LINUX), "a table without the last two entries was taken");

    api = fullTable(KERNARIUM_RUNTIME_API_VERSION);
    api.struct_size = offsetof(kernarium_runtime_api, set_audio_cushion);
    check(!validApi(&api, KERNARIUM_RUNTIME_GUEST_LINUX), "a table without the cushion entries was taken");

    api = fullTable(KERNARIUM_RUNTIME_API_VERSION);
    api.struct_size = offsetof(kernarium_runtime_api, read_gpu_waiters);
    check(!validApi(&api, KERNARIUM_RUNTIME_GUEST_LINUX), "a table without the last three entries was taken");

    api = fullTable(KERNARIUM_RUNTIME_API_VERSION);
    api.struct_size = offsetof(kernarium_runtime_api, set_audio_media_paused);
    check(!validApi(&api, KERNARIUM_RUNTIME_GUEST_LINUX), "a table without the last four entries was taken");

    api = fullTable(KERNARIUM_RUNTIME_API_VERSION);
    api.struct_size = offsetof(kernarium_runtime_api, set_background_qos);
    check(!validApi(&api, KERNARIUM_RUNTIME_GUEST_LINUX), "a table without the last five entries was taken");

    api = fullTable(KERNARIUM_RUNTIME_API_VERSION);
    api.struct_size = offsetof(kernarium_runtime_api, set_android_display_edges);
    check(!validApi(&api, KERNARIUM_RUNTIME_GUEST_LINUX), "a table without the last two entries was taken");

    api = fullTable(KERNARIUM_RUNTIME_API_VERSION);
    api.struct_size = offsetof(kernarium_runtime_api, hold_gpu_when_idle);
    check(!validApi(&api, KERNARIUM_RUNTIME_GUEST_LINUX), "a table without the last two entries was taken");

    api = fullTable(KERNARIUM_RUNTIME_API_VERSION);
    api.struct_size = offsetof(kernarium_runtime_api, jit_matches_prepared);
    check(!validApi(&api, KERNARIUM_RUNTIME_GUEST_LINUX), "a table without the last two entries was taken");

    api = fullTable(KERNARIUM_RUNTIME_API_VERSION);
    api.struct_size = offsetof(kernarium_runtime_api, get_audio_activity);
    check(!validApi(&api, KERNARIUM_RUNTIME_GUEST_LINUX), "a table without the last three entries was taken");

    api = fullTable(KERNARIUM_RUNTIME_API_VERSION);
    api.struct_size = offsetof(kernarium_runtime_api, set_audio_activity_callback);
    check(!validApi(&api, KERNARIUM_RUNTIME_GUEST_LINUX), "a table without the audio entries was taken");

    api = fullTable(KERNARIUM_RUNTIME_API_VERSION);
    api.plan_camera_reserve = nullptr;
    check(!validApi(&api, KERNARIUM_RUNTIME_GUEST_LINUX), "a table without plan_camera_reserve was taken");

    api = fullTable(KERNARIUM_RUNTIME_API_VERSION);
    api.set_memory_pressure_callback = nullptr;
    check(!validApi(&api, KERNARIUM_RUNTIME_GUEST_LINUX), "a table without set_memory_pressure_callback was taken");

    api = fullTable(KERNARIUM_RUNTIME_API_VERSION);
    api.set_audio_activity_callback = nullptr;
    check(!validApi(&api, KERNARIUM_RUNTIME_GUEST_LINUX), "a table without set_audio_activity_callback was taken");

    api = fullTable(KERNARIUM_RUNTIME_API_VERSION);
    api.set_audio_background = nullptr;
    check(!validApi(&api, KERNARIUM_RUNTIME_GUEST_LINUX), "a table without set_audio_background was taken");

    /* A table of full size whose query pointer is null is refused, and the
     * same table with the pointer set is taken. */
    api = fullTable(KERNARIUM_RUNTIME_API_VERSION);
    api.get_audio_activity = nullptr;
    check(api.struct_size == sizeof(api), "the table with no query is not of full size");
    check(!validApi(&api, KERNARIUM_RUNTIME_GUEST_LINUX), "a full-size table without get_audio_activity was taken");
    api = fullTable(KERNARIUM_RUNTIME_API_VERSION);
    api.jit_matches_prepared = nullptr;
    check(api.struct_size == sizeof(api), "the table with no JIT query is not of full size");
    check(!validApi(&api, KERNARIUM_RUNTIME_GUEST_LINUX), "a full-size table without jit_matches_prepared was taken");
    api = fullTable(KERNARIUM_RUNTIME_API_VERSION);
    api.hold_gpu_when_idle = nullptr;
    check(api.struct_size == sizeof(api), "the table with no idle hold is not of full size");
    check(!validApi(&api, KERNARIUM_RUNTIME_GUEST_LINUX), "a full-size table without hold_gpu_when_idle was taken");
    api = fullTable(KERNARIUM_RUNTIME_API_VERSION);
    api.set_android_display_edges = nullptr;
    check(api.struct_size == sizeof(api), "the table with no display edges setter is not of full size");
    check(!validApi(&api, KERNARIUM_RUNTIME_GUEST_LINUX),
        "a full-size table without set_android_display_edges was taken");
    api = fullTable(KERNARIUM_RUNTIME_API_VERSION);
    api.set_background_qos = nullptr;
    check(api.struct_size == sizeof(api), "the table with no QoS raise is not of full size");
    check(!validApi(&api, KERNARIUM_RUNTIME_GUEST_LINUX), "a full-size table without set_background_qos was taken");
    api = fullTable(KERNARIUM_RUNTIME_API_VERSION);
    api.set_audio_media_paused = nullptr;
    check(api.struct_size == sizeof(api), "the table with no media paused setter is not of full size");
    check(!validApi(&api, KERNARIUM_RUNTIME_GUEST_LINUX),
        "a full-size table without set_audio_media_paused was taken");
    api = fullTable(KERNARIUM_RUNTIME_API_VERSION);
    api.read_gpu_waiters = nullptr;
    check(api.struct_size == sizeof(api), "the table with no waiters read is not of full size");
    check(!validApi(&api, KERNARIUM_RUNTIME_GUEST_LINUX),
        "a full-size table without read_gpu_waiters was taken");
    api = fullTable(KERNARIUM_RUNTIME_API_VERSION);
    api.set_audio_cushion = nullptr;
    check(api.struct_size == sizeof(api), "the table with no cushion depth is not of full size");
    check(!validApi(&api, KERNARIUM_RUNTIME_GUEST_LINUX), "a full-size table without set_audio_cushion was taken");
    api = fullTable(KERNARIUM_RUNTIME_API_VERSION);
    api.audio_cushion_command = nullptr;
    check(!validApi(&api, KERNARIUM_RUNTIME_GUEST_LINUX),
        "a full-size table without audio_cushion_command was taken");
    api = fullTable(KERNARIUM_RUNTIME_API_VERSION);
    api.send_stylus = nullptr;
    check(api.struct_size == sizeof(api), "the table with no stylus is not of full size");
    check(!validApi(&api, KERNARIUM_RUNTIME_GUEST_LINUX), "a full-size table without send_stylus was taken");
    api = fullTable(KERNARIUM_RUNTIME_API_VERSION);
    api.set_memory_planning_limit = nullptr;
    check(api.struct_size == sizeof(api), "the table with no memory planning setter is not of full size");
    check(!validApi(&api, KERNARIUM_RUNTIME_GUEST_LINUX),
        "a full-size table without set_memory_planning_limit was taken");
    api = fullTable(KERNARIUM_RUNTIME_API_VERSION);
    api.struct_size = offsetof(kernarium_runtime_api, check_port_forwards);
    check(!validApi(&api, KERNARIUM_RUNTIME_GUEST_LINUX),
        "a table truncated before the forward check was taken");
    api = fullTable(KERNARIUM_RUNTIME_API_VERSION);
    api.check_port_forwards = nullptr;
    check(!validApi(&api, KERNARIUM_RUNTIME_GUEST_LINUX),
        "a full-size table without a forward check was taken");
    api = fullTable(KERNARIUM_RUNTIME_API_VERSION);
    api.struct_size = offsetof(kernarium_runtime_api, capture_guest_frame);
    check(!validApi(&api, KERNARIUM_RUNTIME_GUEST_LINUX), "a table truncated before the capture entry was taken");
    api = fullTable(KERNARIUM_RUNTIME_API_VERSION);
    api.capture_guest_frame = nullptr;
    check(api.struct_size == sizeof(api), "the table with no capture entry is not of full size");
    check(!validApi(&api, KERNARIUM_RUNTIME_GUEST_LINUX), "a full-size table without a capture entry was taken");
    api = fullTable(KERNARIUM_RUNTIME_API_VERSION);
    api.struct_size = offsetof(kernarium_runtime_api, settle_for_termination);
    check(!validApi(&api, KERNARIUM_RUNTIME_GUEST_LINUX), "a table truncated before the termination entry was taken");
    api = fullTable(KERNARIUM_RUNTIME_API_VERSION);
    api.settle_for_termination = nullptr;
    check(api.struct_size == sizeof(api), "the table with no termination entry is not of full size");
    check(!validApi(&api, KERNARIUM_RUNTIME_GUEST_LINUX), "a full-size table without a termination entry was taken");
    api = fullTable(KERNARIUM_RUNTIME_API_VERSION);
    api.struct_size = offsetof(kernarium_runtime_api, set_local_discovery);
    check(!validApi(&api, KERNARIUM_RUNTIME_GUEST_LINUX),
        "a table truncated before the device search was taken");
    api = fullTable(KERNARIUM_RUNTIME_API_VERSION);
    api.set_local_discovery = nullptr;
    check(api.struct_size == sizeof(api),
        "the table with no device search entry is not of full size");
    check(!validApi(&api, KERNARIUM_RUNTIME_GUEST_LINUX),
        "a full-size table without a device search entry was taken");
    api = fullTable(KERNARIUM_RUNTIME_API_VERSION);
    api.struct_size = offsetof(kernarium_runtime_api, get_audio_heard);
    check(!validApi(&api, KERNARIUM_RUNTIME_GUEST_LINUX),
        "a table truncated before the heard question was taken");
    api = fullTable(KERNARIUM_RUNTIME_API_VERSION);
    api.get_audio_heard = nullptr;
    check(api.struct_size == sizeof(api),
        "the table with no heard question is not of full size");
    check(!validApi(&api, KERNARIUM_RUNTIME_GUEST_LINUX),
        "a full-size table without the heard question was taken");
    api = fullTable(KERNARIUM_RUNTIME_API_VERSION);
    api.struct_size = offsetof(kernarium_runtime_api, prepare_graphics_programs);
    check(!validApi(&api, KERNARIUM_RUNTIME_GUEST_LINUX),
        "a table truncated before the graphics programs entry was taken");
    api = fullTable(KERNARIUM_RUNTIME_API_VERSION);
    api.prepare_graphics_programs = nullptr;
    check(api.struct_size == sizeof(api), "the table with no graphics programs entry is not of full size");
    check(!validApi(&api, KERNARIUM_RUNTIME_GUEST_LINUX),
        "a full-size table without a graphics programs entry was taken");
    api = fullTable(KERNARIUM_RUNTIME_API_VERSION);
    api.struct_size = offsetof(kernarium_runtime_api, set_audio_output_mix);
    check(!validApi(&api, KERNARIUM_RUNTIME_GUEST_LINUX), "a table truncated before the output mix entry was taken");
    api = fullTable(KERNARIUM_RUNTIME_API_VERSION);
    api.set_audio_output_mix = nullptr;
    check(api.struct_size == sizeof(api), "the table with no output mix entry is not of full size");
    check(!validApi(&api, KERNARIUM_RUNTIME_GUEST_LINUX), "a full-size table without the output mix entry was taken");
    api = fullTable(KERNARIUM_RUNTIME_API_VERSION);
    check(validApi(&api, KERNARIUM_RUNTIME_GUEST_LINUX), "the table with every entry was refused");

    jitQueryTests();
    settleForTerminationTests();
    prepareGraphicsProgramsTests();
    gpuIdleHoldTests();
    displayEdgesTests();
    backgroundQosTests();
    gpuWaitersTests();
    audioCushionTests();
    stylusTests();
    forwardCheckTests();
    captureTests();
    localDiscoveryTests();
    audioHeardTests();

    std::puts("loader table: ok");
    std::fflush(stdout);
}

/* The flavor leads the framework name, and a name belongs to exactly one
 * flavor: the Linux prefix is the stem of the other two, so only a numeric
 * release after it makes a Linux runtime. */
void flavorTests()
{
    NSString* const linux = @"KRuntime_6_18_4K.framework";
    NSString* const android = @"KRuntime_Android_6_18_4K.framework";
    NSString* const x86 = @"KRuntime_X86_64_6_18_4K.framework";
    const struct {
        uint32_t flavor;
        NSString* prefix;
        NSString* name;
    } flavors[] = {
        {KERNARIUM_RUNTIME_GUEST_LINUX, @"KRuntime_", linux},
        {KERNARIUM_RUNTIME_GUEST_ANDROID, @"KRuntime_Android_", android},
        {KERNARIUM_RUNTIME_GUEST_LINUX_X86_64, @"KRuntime_X86_64_", x86},
    };
    for (const auto& flavor : flavors) {
        NSString* prefix = flavorPrefix(flavor.flavor);
        check(prefix != nil && [prefix isEqualToString:flavor.prefix], "a flavor names the wrong framework prefix");
        for (const auto& named : flavors)
            check(matchesFlavor(named.name, prefix, flavor.flavor) == (named.flavor == flavor.flavor),
                "a framework name matched a flavor other than its own");
    }
    check(flavorPrefix(3U) == nil, "an unknown flavor named a framework");
    check(flavorPrefix(UINT32_MAX) == nil, "an unknown flavor named a framework");
    check(!matchesFlavor(@"KRuntime_.framework", @"KRuntime_", KERNARIUM_RUNTIME_GUEST_LINUX), "a Linux name without a release matched");
    check(!matchesFlavor(@"KRuntime_", @"KRuntime_", KERNARIUM_RUNTIME_GUEST_LINUX), "a bare Linux prefix matched");
    check(!matchesFlavor(@"Other_X86_64_6_18_4K.framework", @"KRuntime_X86_64_", KERNARIUM_RUNTIME_GUEST_LINUX_X86_64), "a name outside the prefix matched the x86-64 flavor");
    std::puts("loader flavors: ok");
    std::fflush(stdout);
}

/* ---- The audio activity events, the query and the background mode. ---- */

/* What the fake runtime holds of the application's registration and setting,
 * and the state its query answers. */
struct FakeAudioRuntime final {
    kernarium_runtime_audio_activity_callback callback {nullptr};
    void* context {nullptr};
    int registrations {0};
    int mode {-1};
    // What the loader's query said at the moment of the last registration.
    int queryDuringRegistration {0};
    int stream {KERNARIUM_RUNTIME_AUDIO_EVENT_RELEASED};
    int silence {KERNARIUM_RUNTIME_AUDIO_EVENT_SOUND};
};
FakeAudioRuntime fakeAudio;

void fakeSetAudioActivity(kernarium_runtime_audio_activity_callback callback, void* context)
{
    fakeAudio.callback = callback;
    fakeAudio.context = context;
    ++fakeAudio.registrations;
    int stream = 0;
    int silence = 0;
    fakeAudio.queryDuringRegistration = kernarium_runtime_loader_audio_activity(&stream, &silence);
}

int fakeGetAudioActivity(int* stream, int* silence)
{
    if (stream == nullptr || silence == nullptr)
        return -EINVAL;
    *stream = fakeAudio.stream;
    *silence = fakeAudio.silence;
    return 0;
}

int fakeSetAudioBackground(int mode)
{
    if (mode < KERNARIUM_RUNTIME_AUDIO_BACKGROUND_FRONT || mode > KERNARIUM_RUNTIME_AUDIO_BACKGROUND_MEDIA)
        return -EINVAL;
    fakeAudio.mode = mode;
    return 0;
}

/* What the fake runtime was told about the media session. */
int fakeMediaPaused = -1;

/* What the fake runtime was told about the output's mix. */
int fakeOutputMix = -1;

int fakeSetAudioOutputMix(int mix)
{
    if (mix < KERNARIUM_RUNTIME_AUDIO_MIX_OFF || mix > KERNARIUM_RUNTIME_AUDIO_MIX_OFF_NOW)
        return -EINVAL;
    fakeOutputMix = mix;
    return 0;
}

int fakeSetAudioMediaPaused(int paused)
{
    fakeMediaPaused = paused;
    return 0;
}

struct FakeConsoleRuntime final {
    kernarium_runtime_console_output_callback console {};
    void* consoleContext {};
    kernarium_runtime_restart_callback restart {};
    void* restartContext {};
    unsigned restartRegistrations {};
    bool publishedAtRegistration {};
    bool restartDuringRegistration {};

    void emit(char byte) const
    {
        if (console != nullptr)
            console(consoleContext, &byte, 1);
    }

    void report(uint32_t event, uint32_t count) const
    {
        if (restart != nullptr)
            restart(restartContext, event, count);
    }

    void emitAcrossRestart()
    {
        // All callbacks in the simulated restart finish before registration
        // resumes, so the test forces the live switch window without sleeps.
        std::thread producer([this] {
            emit('a');
            report(KERNARIUM_RUNTIME_RESTART_BEGAN, 1);
            emit('b');
        });
        producer.join();
    }

    void interleaveRegistration()
    {
        if (std::exchange(restartDuringRegistration, false))
            emitAcrossRestart();
    }
};
FakeConsoleRuntime fakeConsole;

void fakeSetConsole(kernarium_runtime_console_output_callback callback, void* context)
{
    fakeConsole.interleaveRegistration();
    fakeConsole.console = callback;
    fakeConsole.consoleContext = context;
}

void fakeSetRestart(kernarium_runtime_restart_callback callback, void* context)
{
    fakeConsole.interleaveRegistration();
    ++fakeConsole.restartRegistrations;
    fakeConsole.publishedAtRegistration = selectedApi.load() != nullptr;
    fakeConsole.restart = callback;
    fakeConsole.restartContext = context;
}
void fakeSetLocation(kernarium_runtime_location_receiver_callback, void*) { }
void fakeSetCameraState(kernarium_runtime_camera_state_callback, void*) { }
void fakeSetMemoryPressure(kernarium_runtime_memory_pressure_callback, void*) { }
void fakeSetInputStatusQuietly(kernarium_runtime_input_status_callback, void*) { }

void consoleTests()
{
    static kernarium_runtime_api table;
    table = fullTable(KERNARIUM_RUNTIME_API_VERSION);
    table.set_console_output_callback = fakeSetConsole;
    table.set_restart_callback = fakeSetRestart;
    table.set_location_receiver_callback = fakeSetLocation;
    table.set_camera_state_callback = fakeSetCameraState;
    table.set_memory_pressure_callback = fakeSetMemoryPressure;
    table.set_input_status_callback = fakeSetInputStatusQuietly;
    table.set_audio_activity_callback = fakeSetAudioActivity;

    __block std::vector<std::pair<char, uint64_t>> tapped;
    KernariumConsoleReadHandler tap = ^(const void* bytes, size_t size, uint64_t epoch) {
        check(!NSThread.isMainThread && size == 1, "the tap missed its borrowed console chunk");
        tapped.emplace_back(*static_cast<const char*>(bytes), epoch);
    };
    auto checkTwoEpochs = [](const auto& tapped) {
        check(tapped.size() == 2 && tapped[0].first == 'a' && tapped[1].first == 'b',
            "the tap missed a boot's chunk");
        check(tapped[0].second < tapped[1].second, "BEGAN did not separate the tap's boots");
    };

    __block std::vector<std::pair<char, uint64_t>> delivered;
    kernarium_runtime_loader_set_bounded_console_output_handler(tap,
        ^(NSData* data, uint64_t dropped, uint64_t epoch) {
            check(NSThread.isMainThread && data.length == 1 && dropped == 0,
                "each boot must deliver one intact byte on main");
            delivered.emplace_back(*static_cast<const char*>(data.bytes), epoch);
        });
    publishRuntime(&table);
    fakeConsole.emitAcrossRestart();
    checkTwoEpochs(tapped);
    check(fakeConsole.restart != nullptr && fakeConsole.restartRegistrations == 1 &&
          !fakeConsole.publishedAtRegistration, "the restart forwarder was not installed before publication");

    // The old boot's drain can queue the new boot's drain behind the first hop.
    __block bool drained = false;
    dispatch_async(dispatch_get_main_queue(), ^{
        dispatch_async(dispatch_get_main_queue(), ^{ drained = true; });
    });
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!drained && std::chrono::steady_clock::now() < deadline)
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.01, true);
    check(drained, "the main queue did not drain");
    check(delivered == tapped, "the loader did not deliver the old boot before the new one with their tap epochs");

    // The existing console callback remains callable throughout the switch.
    // With the former on-demand hook this interleaving lost BEGAN.
    kernarium_runtime_loader_set_console_output_handler(^(NSData*) {});
    tapped.clear();
    fakeConsole.restartDuringRegistration = true;
    kernarium_runtime_loader_set_bounded_console_output_handler(tap, nil);
    checkTwoEpochs(tapped);

    __block unsigned notices = 0;
    kernarium_runtime_loader_set_restart_handler(^(uint32_t event, uint32_t count) {
        check(NSThread.isMainThread && event == KERNARIUM_RUNTIME_RESTART_BOOTED && count == 1,
            "the application did not receive its restart notice on main");
        ++notices;
    });
    std::thread producer([] {
        fakeConsole.report(KERNARIUM_RUNTIME_RESTART_BOOTED, 1);
        fakeConsole.emit('c');
    });
    producer.join();
    check(tapped.size() == 3 && tapped.back().first == 'c' && tapped[1].second == tapped[2].second,
        "BOOTED changed the tap's epoch");
    kernarium_runtime_loader_set_restart_handler(nil);
    kernarium_runtime_loader_set_bounded_console_output_handler(nil, nil);
    check(fakeConsole.console == nullptr, "clearing bounded output kept its runtime console callback");
    check(fakeConsole.restart != nullptr && fakeConsole.restartRegistrations == 1,
        "handler changes touched the internal restart forwarder");
    check(notices == 0, "the restart handler ran before the main queue");
    std::thread afterClear([] { fakeConsole.report(KERNARIUM_RUNTIME_RESTART_BEGAN, 2); });
    afterClear.join();
    dispatch_async(dispatch_get_main_queue(), ^{
        check(notices == 1, "the application did not receive exactly its queued restart notice");
        std::puts("loader console: ok");
        std::exit(0);
    });
}

/* The threads that report events, which no block may be released on. */
std::mutex soundThreadsMutex;
std::vector<pthread_t> soundThreads;

/* A sound thread is listed for as long as it runs: a thread that has ended
 * leaves its identity free for any other. */
class SoundThreadScope final {
public:
    SoundThreadScope()
    {
        const std::lock_guard lock(soundThreadsMutex);
        soundThreads.push_back(pthread_self());
    }

    ~SoundThreadScope()
    {
        const std::lock_guard lock(soundThreadsMutex);
        soundThreads.erase(std::find_if(soundThreads.begin(), soundThreads.end(),
            [](pthread_t thread) { return pthread_equal(thread, pthread_self()); }));
    }

    SoundThreadScope(const SoundThreadScope&) = delete;
    SoundThreadScope& operator=(const SoundThreadScope&) = delete;
};

bool onASoundThread()
{
    const std::lock_guard lock(soundThreadsMutex);
    for (const pthread_t thread : soundThreads) {
        if (pthread_equal(thread, pthread_self()))
            return true;
    }
    return false;
}

/* The runtime's sound thread, as it reports the events, while the main queue
 * is blocked by the caller: they queue. */
void reportFromSoundThread(int count, int event, int detail)
{
    std::thread sound([count, event, detail] {
        const SoundThreadScope scope;
        for (int index = 0; index < count; ++index)
            fakeAudio.callback(fakeAudio.context, event, detail);
    });
    sound.join();
}

/* The same, numbering the events by their detail from `first`. */
void reportNumberedFromSoundThread(int count, int event, int first)
{
    std::thread sound([count, event, first] {
        const SoundThreadScope scope;
        for (int index = 0; index < count; ++index)
            fakeAudio.callback(fakeAudio.context, event, first + index);
    });
    sound.join();
}

/* How many handler blocks are alive, and where one was released: a block
 * holds a `Life`, which is copied with the block and counts it. */
std::atomic<int> blocksLive {0};
std::atomic<int> blocksReleasedOnASoundThread {0};
std::atomic<int> blocksReleased {0};

struct Life final {
    Life() { ++blocksLive; }
    Life(const Life&) { ++blocksLive; }
    Life& operator=(const Life&) = delete;
    ~Life()
    {
        --blocksLive;
        ++blocksReleased;
        if (onASoundThread())
            ++blocksReleasedOnASoundThread;
    }
};

KernariumAudioActivityHandler trackedHandler(void (^body)(int, int))
{
    const Life life;
    return ^(int event, int detail) {
        (void)life;
        body(event, detail);
    };
}

void finishAudioTests()
{
    kernarium_runtime_loader_set_audio_activity_handler(nil);
    /* A straggler after the clearing is dropped. */
    forwardAudioActivity(nullptr, KERNARIUM_RUNTIME_AUDIO_EVENT_STOPPED, 0);
    dispatch_async(dispatch_get_main_queue(), ^{
        std::puts("loader audio activity: ok");
        std::fflush(stdout);
        std::_Exit(0);
    });
}

/* T7.3 Ten thousand replacements while the main queue is blocked and the
 * sound thread reports events meanwhile: at most two handler blocks are alive
 * at any time, none is released on the sound thread, and what waits reaches
 * the handler that is set when the queue runs. */
void replacementStormTests()
{
    __block int heardByLast = 0;
    const int onSound = blocksReleasedOnASoundThread.load();
    /* Events wait only while a handler is set, whichever row ran before this one. */
    kernarium_runtime_loader_set_audio_activity_handler(^(int, int) {});
    std::atomic<bool> replacing {true};
    std::mutex reportedMutex;
    std::condition_variable reportedChanged;
    bool reported = false;
    std::thread sound([&] {
        const SoundThreadScope scope;
        int detail = 0;
        while (replacing.load()) {
            fakeAudio.callback(fakeAudio.context, KERNARIUM_RUNTIME_AUDIO_EVENT_SOUND, detail++);
            if (detail == 1) {
                {
                    const std::lock_guard lock(reportedMutex);
                    reported = true;
                }
                reportedChanged.notify_all();
            }
        }
    });
    /* The replacements begin once the sound thread has reported: a thread that the host starts after them would leave
     * nothing waiting for the last handler. */
    {
        std::unique_lock lock(reportedMutex);
        check(reportedChanged.wait_for(lock, std::chrono::seconds(10), [&] { return reported; }),
            "the sound thread never reported");
    }
    int mostLive = 0;
    constexpr int replacements = 10000;
    for (int index = 0; index < replacements; ++index) {
        KernariumAudioActivityHandler handler = trackedHandler(^(int, int) { ++heardByLast; });
        mostLive = std::max(mostLive, blocksLive.load());
        kernarium_runtime_loader_set_audio_activity_handler(handler);
    }
    replacing = false;
    sound.join();
    check(mostLive <= 2, "more than two handler blocks were alive during the replacements");
    check(blocksLive.load() == 1, "a replaced handler block was never released");
    check(blocksReleasedOnASoundThread.load() == onSound, "a handler block was released on the sound thread");
    dispatch_async(dispatch_get_main_queue(), ^{
        check(heardByLast >= 1 && heardByLast <= 32, "what waited did not reach the handler set when the queue ran");
        finishAudioTests();
    });
}

/* T7.4 A burst that arrives while a delivery runs is finished by the next
 * block, not left to wait for another event: the handler's own call is the
 * moment the sound thread reports three more. */
void burstDuringDeliveryTests()
{
    __block std::vector<int> heardDetails;
    kernarium_runtime_loader_set_audio_activity_handler(nil);
    kernarium_runtime_loader_set_audio_activity_handler(^(int, int detail) {
        heardDetails.push_back(detail);
        if (detail == 0)
            reportNumberedFromSoundThread(3, KERNARIUM_RUNTIME_AUDIO_EVENT_SOUND, 1);
    });
    reportNumberedFromSoundThread(1, KERNARIUM_RUNTIME_AUDIO_EVENT_SOUND, 0);
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 200 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
        check(heardDetails == std::vector<int>({0, 1, 2, 3}),
            "a burst that arrived during a delivery was not finished by the next block");
        replacementStormTests();
    });
}

/* T7.2 A handler that replaces itself from inside its call is not released
 * while it runs, and what still waits reaches the handler it set. */
void replacementInsideACallTests()
{
    __block int aHeard = 0;
    __block int bHeard = 0;
    __block int releasedWhileRunning = -1;
    __block int releasedBefore = 0;
    kernarium_runtime_loader_set_audio_activity_handler(nil);
    dispatch_async(dispatch_get_main_queue(), ^{
        __block KernariumAudioActivityHandler replacement = trackedHandler(^(int, int) { ++bHeard; });
        kernarium_runtime_loader_set_audio_activity_handler(trackedHandler(^(int, int) {
            ++aHeard;
            /* The handler's own block is the only reference left but the one
             * the drain holds for this call. */
            kernarium_runtime_loader_set_audio_activity_handler(replacement);
            replacement = nil;
            releasedWhileRunning = blocksReleased.load() - releasedBefore;
        }));
        releasedBefore = blocksReleased.load();
        reportFromSoundThread(5, KERNARIUM_RUNTIME_AUDIO_EVENT_SOUND, 0);
        dispatch_async(dispatch_get_main_queue(), ^{
            check(aHeard == 1, "the handler that replaced itself heard more than the one event");
            check(bHeard == 4, "what still waited did not reach the replacement");
            check(releasedWhileRunning == 0, "a handler block was released while it ran");
            burstDuringDeliveryTests();
        });
    });
}

void audioTests()
{
    static kernarium_runtime_api table;
    table = fullTable(KERNARIUM_RUNTIME_API_VERSION);
    table.set_console_output_callback = fakeSetConsole;
    table.set_restart_callback = fakeSetRestart;
    table.set_location_receiver_callback = fakeSetLocation;
    table.set_camera_state_callback = fakeSetCameraState;
    table.set_memory_pressure_callback = fakeSetMemoryPressure;
    table.set_input_status_callback = fakeSetInputStatusQuietly;
    table.set_audio_activity_callback = fakeSetAudioActivity;
    table.set_audio_background = fakeSetAudioBackground;
    table.set_audio_media_paused = fakeSetAudioMediaPaused;
    table.set_audio_output_mix = fakeSetAudioOutputMix;
    table.get_audio_activity = fakeGetAudioActivity;

    /* No runtime: the mode has nowhere to go, the query has nothing to read
     * and a handler waits. */
    check(kernarium_runtime_loader_set_audio_background(KERNARIUM_RUNTIME_AUDIO_BACKGROUND_PAUSED) == -ENODEV,
        "a mode was accepted with no runtime");
    check(kernarium_runtime_loader_set_audio_media_paused(1) == -ENODEV && fakeMediaPaused == -1,
        "the media session's state was accepted with no runtime");
    check(kernarium_runtime_loader_set_audio_output_mix(KERNARIUM_RUNTIME_AUDIO_MIX_ON) == -ENODEV &&
            fakeOutputMix == -1,
        "the output's mix was accepted with no runtime");
    int stream = -1;
    int silence = -1;
    check(kernarium_runtime_loader_audio_activity(&stream, &silence) == -ENODEV,
        "the query answered with no runtime");
    __block std::vector<std::pair<int, int>> heard;
    __block bool onMainQueue = true;
    __block std::pair<int, int> stateAtTheHint {-1, -1};
    kernarium_runtime_loader_set_audio_activity_handler(^(int event, int detail) {
        onMainQueue = onMainQueue && NSThread.isMainThread;
        heard.emplace_back(event, detail);
        int streamNow = -1;
        int silenceNow = -1;
        if (kernarium_runtime_loader_audio_activity(&streamNow, &silenceNow) == 0)
            stateAtTheHint = {streamNow, silenceNow};
    });
    check(fakeAudio.registrations == 0, "a handler set with no runtime reached a runtime");

    /* T7.5 Selecting the runtime registers the forwarder once, while the
     * loader's query still answers -ENODEV, so the registration preceded the
     * publication. A handler set afterwards never calls the runtime. */
    fakeAudio.stream = KERNARIUM_RUNTIME_AUDIO_EVENT_RELEASED;
    fakeAudio.silence = KERNARIUM_RUNTIME_AUDIO_EVENT_SILENT;
    selectedApi.store(nullptr);
    publishRuntime(&table);
    check(fakeAudio.callback != nullptr && fakeAudio.registrations == 1,
        "the loaded runtime was not given the forwarder once");
    check(fakeAudio.queryDuringRegistration == -ENODEV,
        "the forwarder was registered after the runtime was published");
    kernarium_runtime_loader_set_audio_activity_handler(nil);
    kernarium_runtime_loader_set_audio_activity_handler(^(int event, int detail) {
        onMainQueue = onMainQueue && NSThread.isMainThread;
        heard.emplace_back(event, detail);
        int streamNow = -1;
        int silenceNow = -1;
        if (kernarium_runtime_loader_audio_activity(&streamNow, &silenceNow) == 0)
            stateAtTheHint = {streamNow, silenceNow};
    });
    check(fakeAudio.registrations == 1, "setting a handler called the runtime");

    /* T7.1 The sound was silent before the handler: the query at its
     * installation says so, and a later hint finds the state it left. The
     * control, a sounding runtime, answers SOUND, so the query reads the
     * runtime's state and not a default. */
    check(kernarium_runtime_loader_audio_activity(&stream, &silence) == 0 &&
            stream == KERNARIUM_RUNTIME_AUDIO_EVENT_RELEASED && silence == KERNARIUM_RUNTIME_AUDIO_EVENT_SILENT,
        "the query at installation did not say silent");
    fakeAudio.stream = KERNARIUM_RUNTIME_AUDIO_EVENT_STARTED;
    fakeAudio.silence = KERNARIUM_RUNTIME_AUDIO_EVENT_SOUND;
    check(kernarium_runtime_loader_audio_activity(&stream, &silence) == 0 &&
            stream == KERNARIUM_RUNTIME_AUDIO_EVENT_STARTED && silence == KERNARIUM_RUNTIME_AUDIO_EVENT_SOUND,
        "the control that sounds did not answer sound");
    check(kernarium_runtime_loader_audio_activity(nullptr, &silence) == -EINVAL,
        "the query took a null pointer");
    fakeAudio.stream = KERNARIUM_RUNTIME_AUDIO_EVENT_RELEASED;
    fakeAudio.silence = KERNARIUM_RUNTIME_AUDIO_EVENT_SILENT;

    /* The mode reaches the runtime as the caller gave it, and the runtime's
     * refusal comes back. */
    check(kernarium_runtime_loader_set_audio_background(KERNARIUM_RUNTIME_AUDIO_BACKGROUND_MEDIA) == 0 &&
            fakeAudio.mode == KERNARIUM_RUNTIME_AUDIO_BACKGROUND_MEDIA,
        "the media mode did not reach the runtime");
    check(kernarium_runtime_loader_set_audio_background(KERNARIUM_RUNTIME_AUDIO_BACKGROUND_PAUSED) == 0 &&
            fakeAudio.mode == KERNARIUM_RUNTIME_AUDIO_BACKGROUND_PAUSED,
        "the paused mode did not reach the runtime");
    check(kernarium_runtime_loader_set_audio_background(9) == -EINVAL &&
            fakeAudio.mode == KERNARIUM_RUNTIME_AUDIO_BACKGROUND_PAUSED,
        "a mode the runtime refuses was not reported or changed the setting");

    /* The output's mix reaches the runtime as the caller gave it, and the
     * runtime's refusal comes back. */
    for (const int mix : {KERNARIUM_RUNTIME_AUDIO_MIX_ON, KERNARIUM_RUNTIME_AUDIO_MIX_OFF_NOW,
             KERNARIUM_RUNTIME_AUDIO_MIX_OFF}) {
        check(kernarium_runtime_loader_set_audio_output_mix(mix) == 0 && fakeOutputMix == mix,
            "the output's mix did not reach the runtime");
    }
    check(kernarium_runtime_loader_set_audio_output_mix(3) == -EINVAL &&
            fakeOutputMix == KERNARIUM_RUNTIME_AUDIO_MIX_OFF,
        "a mix the runtime refuses was not reported or changed the setting");

    /* The media session's state reaches the runtime as the caller gave it. */
    check(kernarium_runtime_loader_set_audio_media_paused(1) == 0 && fakeMediaPaused == 1,
        "the media session's pause did not reach the runtime");
    check(kernarium_runtime_loader_set_audio_media_paused(0) == 0 && fakeMediaPaused == 0,
        "the media session's end of pause did not reach the runtime");

    /* The events reach the handler on the main queue, in order, and none
     * before the queue runs. */
    static const std::vector<std::pair<int, int>> events = {
        {KERNARIUM_RUNTIME_AUDIO_EVENT_STARTED, 0},
        {KERNARIUM_RUNTIME_AUDIO_EVENT_SILENT, 0},
        {KERNARIUM_RUNTIME_AUDIO_EVENT_SOUND, 0},
        {KERNARIUM_RUNTIME_AUDIO_EVENT_STOPPED, 0},
        {KERNARIUM_RUNTIME_AUDIO_EVENT_RELEASED, 0},
    };
    fakeAudio.stream = KERNARIUM_RUNTIME_AUDIO_EVENT_STARTED;
    fakeAudio.silence = KERNARIUM_RUNTIME_AUDIO_EVENT_SOUND;
    std::thread sound([] {
        const SoundThreadScope scope;
        for (const auto& [event, detail] : events)
            fakeAudio.callback(fakeAudio.context, event, detail);
    });
    sound.join();
    check(heard.empty(), "an event reached the handler before the main queue ran");

    dispatch_async(dispatch_get_main_queue(), ^{
        check(heard == events, "the events did not arrive in order, once each");
        check(onMainQueue, "an event reached the handler off the main queue");
        check(stateAtTheHint == std::make_pair(KERNARIUM_RUNTIME_AUDIO_EVENT_STARTED, KERNARIUM_RUNTIME_AUDIO_EVENT_SOUND),
            "the query inside the handler did not give the state at the hint");

        /* T7.4 What waits for a busy main queue is bounded: the sound thread
         * returns from every call, the oldest waiting events are dropped, and
         * the handler hears the whole suffix, the newest 32, in order and ends
         * on the latest. Replacing the handler does not cancel what waits: it
         * reaches the handler that is set when the queue runs. */
        __block int oldHeard = 0;
        __block std::vector<int> newHeard;
        kernarium_runtime_loader_set_audio_activity_handler(^(int, int) { ++oldHeard; });
        constexpr int queued = 1000;
        constexpr int bound = 32;
        reportNumberedFromSoundThread(queued, KERNARIUM_RUNTIME_AUDIO_EVENT_SOUND, 0);
        kernarium_runtime_loader_set_audio_activity_handler(nil);
        check(fakeAudio.registrations == 1, "clearing the handler touched the runtime's registration");
        kernarium_runtime_loader_set_audio_activity_handler(^(int, int detail) { newHeard.push_back(detail); });
        check(fakeAudio.registrations == 1, "setting a handler again touched the runtime's registration");
        check(oldHeard == 0 && newHeard.empty(), "a queued event ran while the main queue was busy");
        dispatch_async(dispatch_get_main_queue(), ^{
            std::vector<int> expected;
            for (int index = queued - bound; index < queued; ++index)
                expected.push_back(index);
            check(newHeard == expected, "the handler did not hear the newest 32 events, in order, and no others");
            check(oldHeard == 0, "an event queued while the old handler was set reached it after its replacement");
            reportFromSoundThread(5, KERNARIUM_RUNTIME_AUDIO_EVENT_STARTED, 0);
            dispatch_async(dispatch_get_main_queue(), ^{
                check(newHeard.size() == static_cast<std::size_t>(bound) + 5, "an event after the replacement missed the new handler");
                check(oldHeard == 0, "an event after the replacement reached the old handler");
                replacementInsideACallTests();
            });
        });
    });
}

/* ---- The calls that write the guest's storage back. ---- */

/* A handle the fake library is given and never dereferences. */
uml_emulator* fakeHandle()
{
    return reinterpret_cast<uml_emulator*>(static_cast<std::uintptr_t>(0x1000));
}

constexpr uint32_t untouched = 0xdeadU;

kernarium_runtime_settle blankReport()
{
    return {
        .struct_size = sizeof(kernarium_runtime_settle),
        .reserved = untouched,
        .guest_storage = 99U,
        .guest_suspension = 99U,
    };
}

bool reportIsUntouched(const kernarium_runtime_settle& report)
{
    return report.struct_size == sizeof(kernarium_runtime_settle) && report.reserved == untouched &&
        report.guest_storage == 99U && report.guest_suspension == 99U;
}

bool reportIsNoGuest(const kernarium_runtime_settle& report)
{
    return report.reserved == 0U && report.guest_storage == KERNARIUM_RUNTIME_GUEST_STORAGE_NO_GUEST &&
        report.guest_suspension == KERNARIUM_RUNTIME_GUEST_SUSPENSION_NOT_ASKED;
}

void envelopeTests()
{
    using namespace kernarium::settle;

    /* The report is usable when none is asked for, or when it is large enough
     * for what the runtime writes. */
    auto report = blankReport();
    check(usable(nullptr), "no report was refused");
    check(usable(&report), "a report of the structure's size was refused");
    report.struct_size = sizeof(report) + 8U;
    check(usable(&report), "a larger report was refused");
    report.struct_size = sizeof(report) - 1U;
    check(!usable(&report), "a smaller report was taken");

    /* No guest: the report says so, and nothing is called. */
    int calls = 0;
    const auto library = [&](uml_emulator*, uml_emulator_settle*) {
        ++calls;
        return 0;
    };
    report = blankReport();
    check(run(&report, nullptr, library) == 0, "no guest did not return 0");
    check(reportIsNoGuest(report) && calls == 0, "no guest was not reported as such, or the library was called");
    check(run(nullptr, nullptr, library) == 0 && calls == 0, "no guest and no report failed");

    /* A report too small is refused and left alone, and nothing is called. */
    report = blankReport();
    report.struct_size = sizeof(report) - 1U;
    check(run(&report, fakeHandle(), library) == -EINVAL, "a report too small was not refused");
    check(run(&report, nullptr, library) == -EINVAL, "a report too small was taken with no guest");
    check(calls == 0 && report.reserved == untouched && report.guest_storage == 99U,
        "a refused call called the library or wrote its report");

    /* The library is given a report of its own structure's size, and what it
     * does not write is nothing, never a confirmation. */
    uint32_t sizeSeen = 0U;
    uint32_t storageSeen = 99U;
    report = blankReport();
    check(run(&report, fakeHandle(),
              [&](uml_emulator* emulator, uml_emulator_settle* given) {
                  check(emulator == fakeHandle(), "the library was given another handle");
                  sizeSeen = given->struct_size;
                  storageSeen = static_cast<uint32_t>(given->guest_storage);
                  return 0;
              }) == 0,
        "a call that wrote nothing failed");
    check(sizeSeen == sizeof(uml_emulator_settle), "the library's report was not its structure's size");
    check(storageSeen == UML_EMULATOR_GUEST_STORAGE_NOT_REPORTED, "the library's report did not start as not reported");
    check(report.guest_storage == KERNARIUM_RUNTIME_GUEST_STORAGE_NOT_REPORTED &&
            report.guest_suspension == KERNARIUM_RUNTIME_GUEST_SUSPENSION_NOT_ASKED && report.reserved == 0U,
        "a report the library never wrote claimed something");

    /* What the library reports is copied word for word, with its count. */
    report = blankReport();
    check(run(&report, fakeHandle(),
              [](uml_emulator*, uml_emulator_settle* given) {
                  given->guest_storage = UML_EMULATOR_GUEST_STORAGE_UNCONFIRMED;
                  given->guest_suspension = UML_EMULATOR_GUEST_SUSPENSION_NOT_SUSPENDED;
                  return 3;
              }) == 3,
        "the library's count was not returned");
    check(report.guest_storage == KERNARIUM_RUNTIME_GUEST_STORAGE_UNCONFIRMED &&
            report.guest_suspension == KERNARIUM_RUNTIME_GUEST_SUSPENSION_NOT_SUSPENDED && report.reserved == 0U,
        "the library's report was not copied");

    /* A failure writes nothing, whatever the library left in its report. */
    report = blankReport();
    check(run(&report, fakeHandle(),
              [](uml_emulator*, uml_emulator_settle* given) {
                  given->guest_storage = UML_EMULATOR_GUEST_STORAGE_CONFIRMED;
                  return -UML_EMULATOR_INVALID_ARGUMENT;
              }) == -UML_EMULATOR_INVALID_ARGUMENT,
        "a failure was not returned");
    check(reportIsUntouched(report), "a failed call wrote the report");

    /* No report asked for: the library is still called. */
    calls = 0;
    check(run(nullptr, fakeHandle(), library) == 0 && calls == 1, "a call without a report did not reach the library");
}

void gateTests()
{
    using namespace kernarium::settle;
    Gate gate;
    int calls = 0;
    uml_emulator* handleSeen = nullptr;
    const auto library = [&](uml_emulator* emulator, uml_emulator_settle* given) {
        ++calls;
        handleSeen = emulator;
        given->guest_storage = UML_EMULATOR_GUEST_STORAGE_CONFIRMED;
        return 0;
    };

    /* Nothing runs: no guest. */
    auto report = blankReport();
    check(sync(gate, &report, library) == 0 && reportIsNoGuest(report) && calls == 0, "a gate with no emulator was not no guest");

    /* The emulator that runs is the one the call reaches. */
    gate.open(fakeHandle());
    report = blankReport();
    check(sync(gate, &report, library) == 0 && calls == 1 && handleSeen == fakeHandle(), "the call did not reach the emulator");
    check(report.guest_storage == KERNARIUM_RUNTIME_GUEST_STORAGE_CONFIRMED, "the call's report was lost");
    report.struct_size = sizeof(report) - 1U;
    check(sync(gate, &report, library) == -EINVAL && calls == 1, "a report too small reached the library");

    /* A sync in flight keeps the handle: the registration that ends the guest
     * waits for it, and a call that comes meanwhile finds no guest. */
    std::mutex mutex;
    std::condition_variable changed;
    bool inside = false;
    bool leave = false;
    std::atomic<bool> closed {false};
    std::thread syncing([&] {
        auto own = blankReport();
        (void)sync(gate, &own, [&](uml_emulator*, uml_emulator_settle*) {
            std::unique_lock lock(mutex);
            inside = true;
            changed.notify_all();
            changed.wait(lock, [&] { return leave; });
            return 0;
        });
    });
    {
        std::unique_lock lock(mutex);
        check(changed.wait_for(lock, std::chrono::seconds(10), [&] { return inside; }), "the sync never started");
    }
    std::thread closing([&] {
        gate.close();
        closed.store(true);
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    check(!closed.load(), "the guest ended while a sync still used its handle");
    report = blankReport();
    int before = calls;
    check(sync(gate, &report, library) == 0 && reportIsNoGuest(report) && calls == before,
        "a sync that came while the guest was ending reached the library");
    {
        const std::lock_guard lock(mutex);
        leave = true;
    }
    changed.notify_all();
    syncing.join();
    closing.join();
    check(closed.load(), "the guest never ended once the sync returned");

    /* A guest that runs after another has ended is a new registration. */
    gate.open(fakeHandle());
    report = blankReport();
    check(sync(gate, &report, library) == 0 && calls == before + 1, "a new registration was not reached");
    gate.close();
}

void settleTests()
{
    envelopeTests();
    gateTests();

    /* The loader, with no runtime loaded: no guest to settle, so a report that
     * fits says so and the call returns -1; one that does not fit is refused as
     * the runtime refuses it, untouched; none asked for is fine. */
    selectedApi.store(nullptr);
    using Call = int (*)(kernarium_runtime_settle*);
    const std::pair<const char*, Call> loaderCalls[] = {
        {"sync", kernarium_runtime_loader_sync},
        {"quiesce", kernarium_runtime_loader_quiesce},
        {"quiesce_resident", kernarium_runtime_loader_quiesce_resident},
    };
    for (const auto& [name, call] : loaderCalls) {
        auto report = blankReport();
        check(call(&report) == -1 && reportIsNoGuest(report), name);
        report = blankReport();
        report.struct_size = sizeof(report) + 4U;
        check(call(&report) == -1 && report.guest_storage == KERNARIUM_RUNTIME_GUEST_STORAGE_NO_GUEST, name);
        report = blankReport();
        report.struct_size = sizeof(report) - 1U;
        check(call(&report) == -EINVAL, name);
        check(report.reserved == untouched && report.guest_storage == 99U && report.guest_suspension == 99U,
            "a report too small was written by the loader");
        check(call(nullptr) == -1, name);
    }

    /* With a table: each call reaches its own entry, with the caller's pointer
     * and the entry's answer. */
    static kernarium_runtime_settle* seenBySync;
    static kernarium_runtime_settle* seenByQuiesce;
    static kernarium_runtime_settle* seenByResident;
    static kernarium_runtime_api table;
    table = fullTable(KERNARIUM_RUNTIME_API_VERSION);
    table.sync = [](kernarium_runtime_settle* settle) {
        seenBySync = settle;
        return 7;
    };
    table.quiesce = [](kernarium_runtime_settle* settle) {
        seenByQuiesce = settle;
        return 8;
    };
    table.quiesce_resident = [](kernarium_runtime_settle* settle) {
        seenByResident = settle;
        return 9;
    };
    selectedApi.store(&table);
    auto report = blankReport();
    check(kernarium_runtime_loader_sync(&report) == 7 && seenBySync == &report, "the table's sync did not get the caller's report");
    check(kernarium_runtime_loader_quiesce(&report) == 8 && seenByQuiesce == &report, "the table's quiesce did not get the caller's report");
    check(kernarium_runtime_loader_quiesce_resident(&report) == 9 && seenByResident == &report,
        "the table's quiesce_resident did not get the caller's report");
    check(reportIsUntouched(report), "the loader wrote a report that the runtime owns");
    check(kernarium_runtime_loader_sync(nullptr) == 7 && seenBySync == nullptr, "no report was not forwarded as none");
    selectedApi.store(nullptr);

    std::puts("settle plumbing: ok");
    std::fflush(stdout);
}

/* ---- A handler set while a runtime is being selected. ---- */

/* The last registration the selection makes. The application sets its audio
 * activity handler here, from another thread, as the runtime is being given
 * the handlers it already has. */
void fakeSetInputStatus(kernarium_runtime_input_status_callback, void*)
{
    std::thread application([] {
        kernarium_runtime_loader_set_audio_activity_handler(^(int, int) { });
    });
    application.join();
}

void publishTests()
{
    static kernarium_runtime_api table;
    table = fullTable(KERNARIUM_RUNTIME_API_VERSION);
    table.set_console_output_callback = fakeSetConsole;
    table.set_restart_callback = fakeSetRestart;
    table.set_location_receiver_callback = fakeSetLocation;
    table.set_camera_state_callback = fakeSetCameraState;
    table.set_memory_pressure_callback = fakeSetMemoryPressure;
    table.set_audio_activity_callback = fakeSetAudioActivity;
    table.get_audio_activity = fakeGetAudioActivity;
    table.set_input_status_callback = fakeSetInputStatus;
    selectedApi.store(nullptr);

    /* A handler set while the selection runs finds the forwarder registered:
     * it was registered once, before the runtime was published, and the
     * setter registers nothing. */
    publishRuntime(&table);
    check(selectedApi.load() == &table, "the runtime was not published");
    check(fakeAudio.callback != nullptr && fakeAudio.registrations == 1,
        "the forwarder was not registered once with the runtime");
    check(fakeAudio.queryDuringRegistration == -ENODEV,
        "the forwarder was registered after the runtime was published");
    std::puts("loader publish: ok");
    std::fflush(stdout);
}

} // namespace

/* Registered first by the head: runs after the loader's statics were
 * destroyed, when the pressure queue may still call into the loader. The
 * report must still reach the handler the application set, so the hook
 * serves the main queue (this is the main thread) until the handler has run:
 * a handler or a lock that the loader kept in an ordinary global is gone by
 * now, and nothing runs. */
extern "C" void loaderTestAfterStaticDestruction(void)
{
    if (!exitMode)
        return;
    std::fputs("forwarding a report after static destruction\n", stdout);
    std::fflush(stdout);
    forwardMemoryPressure(
        nullptr,
        KERNARIUM_RUNTIME_MEMORY_PRESSURE_WARNING,
        KERNARIUM_RUNTIME_MEMORY_RESPONSE_STARTED);
    forwardAudioActivity(
        nullptr,
        KERNARIUM_RUNTIME_AUDIO_EVENT_SILENT,
        0);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while ((exitHeard.load() == 0 || exitAudioHeard.load() == 0) &&
           std::chrono::steady_clock::now() < deadline)
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.05, true);
    if (exitHeard.load() != 1 ||
        exitLevel.load() != KERNARIUM_RUNTIME_MEMORY_PRESSURE_WARNING ||
        exitResponse.load() != KERNARIUM_RUNTIME_MEMORY_RESPONSE_STARTED) {
        std::fputs("loader memory pressure test failed: the handler did not hear the report after static destruction\n", stderr);
        std::fflush(stderr);
        std::_Exit(3);
    }
    if (exitAudioHeard.load() != 1 ||
        exitAudioEvent.load() != KERNARIUM_RUNTIME_AUDIO_EVENT_SILENT ||
        exitAudioDetail.load() != 0) {
        std::fputs("loader memory pressure test failed: the audio handler did not hear the event after static destruction\n", stderr);
        std::fflush(stderr);
        std::_Exit(4);
    }
    std::fputs("loader memory pressure: exit ok\n", stdout);
    std::fflush(stdout);
    std::_Exit(0);
}

/* One selection in a process of its own, which the application's Frameworks
 * directory beside the executable decides: the loader names `expected`. */
void loadStageTest(uint32_t expected)
{
    check(kernarium_runtime_loader_load_failure() == KERNARIUM_RUNTIME_LOAD_OK,
          "a failure was named before any selection");
    check(kernarium_runtime_loader_select(KERNARIUM_RUNTIME_GUEST_LINUX_X86_64) == -1,
          "a runtime that cannot load was selected");
    check(kernarium_runtime_loader_load_failure() == expected, "the wrong step was named");
    check(kernarium_runtime_loader_select(KERNARIUM_RUNTIME_GUEST_LINUX_X86_64) == -1,
          "a second selection succeeded");
    check(kernarium_runtime_loader_load_failure() == expected,
          "a second selection renamed the step");
}

/* Every step of a selection that can fail: a selection is once per process, so
 * the test copies itself into a directory with each layout and runs there. */
void loadFailureTests(NSString* noEntry, NSString* noTable)
{
    check(kernarium_runtime_loader_select(99) == -1, "an unknown flavor was selected");
    check(kernarium_runtime_loader_load_failure() == KERNARIUM_RUNTIME_LOAD_UNSUPPORTED_FLAVOR,
          "an unknown flavor was not named");

    NSFileManager* const files = NSFileManager.defaultManager;
    /* The test's own scratch directory, which CTest names. */
    const char* const scratch = std::getenv("TMPDIR");
    NSString* const root = [(scratch == nullptr ? NSTemporaryDirectory() : @(scratch))
        stringByAppendingPathComponent:NSUUID.UUID.UUIDString];
    NSString* const framework = @"Frameworks/KRuntime_X86_64_0_4K.framework";
    const struct {
        uint32_t expected;
        NSString* directory;
        NSString* library;
    } layouts[] = {
        {KERNARIUM_RUNTIME_LOAD_FRAMEWORKS_UNREADABLE, nil, nil},
        {KERNARIUM_RUNTIME_LOAD_FRAMEWORK_COUNT, @"Frameworks", nil},
        {KERNARIUM_RUNTIME_LOAD_NO_EXECUTABLE, framework, nil},
        {KERNARIUM_RUNTIME_LOAD_NOT_OPENED, framework, @""},
        {KERNARIUM_RUNTIME_LOAD_NO_ENTRY_POINT, framework, noEntry},
        {KERNARIUM_RUNTIME_LOAD_API_REJECTED, framework, noTable},
    };
    for (const auto& layout : layouts) {
        NSString* const directory = [root
            stringByAppendingPathComponent:[NSString stringWithFormat:@"%u", layout.expected]];
        NSString* const program = [directory stringByAppendingPathComponent:@"loader"];
        NSString* const inner = layout.directory == nil ?
            directory : [directory stringByAppendingPathComponent:layout.directory];
        check([files createDirectoryAtPath:inner withIntermediateDirectories:YES
                                attributes:nil error:nil],
              "cannot make a layout");
        check([files copyItemAtPath:NSBundle.mainBundle.executablePath toPath:program error:nil],
              "cannot copy the test");
        if (layout.library != nil) {
            NSString* const runtime = [inner stringByAppendingPathComponent:@"Runtime"];
            check([@{@"CFBundleExecutable" : @"Runtime"}
                      writeToFile:[inner stringByAppendingPathComponent:@"Info.plist"]
                       atomically:NO],
                  "cannot describe a runtime");
            check(layout.library.length == 0 ?
                      [@"no program" writeToFile:runtime atomically:NO
                                        encoding:NSUTF8StringEncoding error:nil] :
                      [files copyItemAtPath:layout.library toPath:runtime error:nil],
                  "cannot place a runtime");
        }
        const std::string path = program.fileSystemRepresentation;
        const std::string stage = std::to_string(layout.expected);
        char* const arguments[] = {
            const_cast<char*>(path.c_str()), const_cast<char*>("--load-stage"),
            const_cast<char*>(stage.c_str()), nullptr};
        char* const environment[] = {nullptr};
        pid_t child = 0;
        check(posix_spawn(&child, path.c_str(), nullptr, nullptr, arguments, environment) == 0,
              "cannot start the copy");
        int status = 0;
        check(waitpid(child, &status, 0) == child, "lost the copy");
        if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
            std::fprintf(stderr, "step %s ended with status %#x\n", stage.c_str(), status);
            fail("a step was named wrong");
        }
    }
    check([files removeItemAtPath:root error:nil], "cannot remove the layouts");
}

int main(int argc, char** argv)
{
    @autoreleasepool {
        if (argc > 1 && std::strcmp(argv[1], "--table") == 0) {
            tableTests();
            flavorTests();
            return 0;
        }
        if (argc > 1 && std::strcmp(argv[1], "--settle") == 0) {
            settleTests();
            return 0;
        }
        if (argc > 1 && std::strcmp(argv[1], "--publish") == 0) {
            publishTests();
            return 0;
        }
        if (argc > 1 && std::strcmp(argv[1], "--audio") == 0) {
            audioTests();
            dispatch_main();
        }
        if (argc > 1 && std::strcmp(argv[1], "--console") == 0) {
            consoleTests();
            dispatch_main();
        }
        if (argc > 3 && std::strcmp(argv[1], "--load") == 0) {
            loadFailureTests(@(argv[2]), @(argv[3]));
            return 0;
        }
        if (argc > 2 && std::strcmp(argv[1], "--load-stage") == 0) {
            loadStageTest(static_cast<uint32_t>(std::strtoul(argv[2], nullptr, 10)));
            return 0;
        }
        static kernarium_runtime_api api {};
        api.set_memory_pressure_callback = fakeSet;
        selectedApi.store(&api);
        if (argc > 1 && std::strcmp(argv[1], "--exit") == 0) {
            exitMode = true;
            int captured = 42;
            kernarium_runtime_loader_set_memory_pressure_handler(^(int level, int response) {
                (void)captured;
                exitLevel.store(level);
                exitResponse.store(response);
                exitHeard.fetch_add(1);
            });
            kernarium_runtime_loader_set_audio_activity_handler(^(int event, int detail) {
                (void)captured;
                exitAudioEvent.store(event);
                exitAudioDetail.store(detail);
                exitAudioHeard.fetch_add(1);
            });
            /* Exits with the handlers set: the status is the hook's, 0 when the
             * handlers heard the report and the event, 3 when the first did
             * not, 4 when the second did not, and 2 if the hook never ran. */
            std::exit(2);
        }
        deliveryTests();
    }
    dispatch_main();
}
