// SPDX-License-Identifier: GPL-2.0-or-later

#import "KernariumRuntimeLoader.h"

#include "ConsoleOutputRelay.hpp"
#include "../../darwin/device/camera/camera_tiers.hpp"
#include "../../darwin/platform/apple/os_address_space.hpp"
#include "../../darwin/platform/apple/os_memory_limit.hpp"
#include "../../darwin/platform/apple/os_process_entitlements.hpp"
#include "../../darwin/runtime/guest_memory_budget.hpp"

#import <Foundation/Foundation.h>
#include <array>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <mutex>
#include <optional>
#include <pthread.h>
#include <signal.h>
#include <sys/proc.h>
#include <sys/sysctl.h>
#include <unistd.h>
#include <utility>

namespace {

std::mutex selectionMutex;
std::atomic<const kernarium_runtime_api*> selectedApi;
uint32_t selectedFlavor;
bool selectionAttempted;
std::atomic<uint32_t> loadFailure {KERNARIUM_RUNTIME_LOAD_OK};
/* The runtime relay can still call into the loader while exit() destroys
 * ordinary statics. Keep its lock and retained handlers alive together. */
guesthost::ConsoleOutputRelay& consoleOutput = *new guesthost::ConsoleOutputRelay(
    ^(dispatch_block_t block) { dispatch_async(dispatch_get_main_queue(), block); });
std::mutex consoleRegistrationMutex;
/* The restart forwarder, like the console relay, can run until process exit. */
struct RestartHandlerState final {
    std::mutex mutex;
    KernariumRestartHandler handler {nil};
};
RestartHandlerState& restart = *new RestartHandlerState;
/* Receiver-power delivery and runtime registration have separate locks. */
std::mutex locationHandlerMutex;
std::mutex locationRegistrationMutex;
KernariumLocationReceiverHandler locationHandler;
/* And for the camera state. */
std::mutex cameraStateHandlerMutex;
std::mutex cameraStateRegistrationMutex;
KernariumCameraStateHandler cameraStateHandler;
/* Reports of two numbers that wait for the main queue: the memory pressure's
 * and the audio activity's. With the console handler's lifetime, since a
 * runtime thread can still report while exit() destroys ordinary statics.
 *
 * What waits is bounded. The reports are kept in a ring of `pendingLimit`
 * plain entries, with no handler: the main queue calls the handler that is set
 * when it delivers each one. When the main queue is busy and the ring is full,
 * the reporting thread drops the oldest waiting report and goes on, so it never
 * waits, holds no block and the application's memory does not grow with a
 * storm of reports. What the application hears is therefore the reports in
 * order with a gap at the front of a burst, and the last one it hears is always
 * the latest one made, so what it knows ends on the current state. One block
 * drains the ring on the main queue at a time. */
template <typename Handler>
struct PendingReports final {
    static constexpr std::size_t pendingLimit = 32;
    struct Pending final {
        int first {};
        int second {};
    };
    std::mutex handlerMutex;
    std::mutex registrationMutex;
    Handler handler {nil};
    // Guarded by handlerMutex.
    std::array<Pending, pendingLimit> pending;
    std::size_t first {};
    std::size_t count {};
    bool drainQueued {};
};
PendingReports<KernariumMemoryPressureHandler>& memoryPressure =
    *new PendingReports<KernariumMemoryPressureHandler>;
PendingReports<KernariumAudioActivityHandler>& audioActivity =
    *new PendingReports<KernariumAudioActivityHandler>;
/* And for the input status. */
std::mutex inputStatusHandlerMutex;
std::mutex inputStatusRegistrationMutex;
KernariumInputStatusHandler inputStatusHandler;

void forwardConsoleOutput(
    void*,
    const void* buffer,
    std::size_t length)
{
    consoleOutput.forward(buffer, length);
}

void updateConsoleOutputForwarder(const kernarium_runtime_api* runtime)
{
    std::lock_guard registration(consoleRegistrationMutex);
    runtime->set_console_output_callback(
        consoleOutput.hasHandler() ? forwardConsoleOutput : nullptr, nullptr);
}

/* Observe the console boundary before forwarding the application's notice. */
void forwardRestart(
    void*,
    uint32_t event,
    uint32_t restartCount)
{
    // The runtime joins the old console relay before publishing BEGAN and
    // only starts the next relay after this call returns.
    if (event == KERNARIUM_RUNTIME_RESTART_BEGAN)
        consoleOutput.runtimeRestarted();
    KernariumRestartHandler handler;
    {
        std::lock_guard lock(restart.mutex);
        handler = restart.handler;
    }
    if (handler == nil)
        return;
    dispatch_async(dispatch_get_main_queue(), ^{
        handler(event, restartCount);
    });
}

/* Runs on a runtime thread, inside the runtime's call, so it only hands the
 * event to the main queue. */
void forwardLocationReceiver(void*, int powered)
{
    KernariumLocationReceiverHandler handler;
    {
        std::lock_guard lock(locationHandlerMutex);
        handler = locationHandler;
    }
    if (handler == nil)
        return;
    const BOOL on = powered != 0;
    dispatch_async(dispatch_get_main_queue(), ^{
        handler(on);
    });
}

void updateLocationReceiverForwarder(const kernarium_runtime_api* runtime)
{
    std::lock_guard registration(locationRegistrationMutex);
    bool wanted;
    {
        std::lock_guard lock(locationHandlerMutex);
        wanted = locationHandler != nil;
    }
    runtime->set_location_receiver_callback(
        wanted ? forwardLocationReceiver : nullptr, nullptr);
}

/* Runs on a runtime thread, inside the runtime's call, so it only hands the
 * state to the main queue. */
void forwardCameraState(void*, int state)
{
    KernariumCameraStateHandler handler;
    {
        std::lock_guard lock(cameraStateHandlerMutex);
        handler = cameraStateHandler;
    }
    if (handler == nil)
        return;
    dispatch_async(dispatch_get_main_queue(), ^{
        handler(state);
    });
}

void updateCameraStateForwarder(const kernarium_runtime_api* runtime)
{
    std::lock_guard registration(cameraStateRegistrationMutex);
    bool wanted;
    {
        std::lock_guard lock(cameraStateHandlerMutex);
        wanted = cameraStateHandler != nil;
    }
    runtime->set_camera_state_callback(
        wanted ? forwardCameraState : nullptr, nullptr);
}

/* Delivers what waits, on the main queue, in the order it came, to the handler
 * that is set at each call: the strong reference is taken under the mutex and
 * the call is made outside it, so that a handler may set another from inside
 * its call and is not released while it runs. A burst that is longer than one
 * block delivers is finished by the next one, so that the main queue is shared
 * with what else is queued on it. */
template <typename Handler>
void drainReports(PendingReports<Handler>& state)
{
    std::size_t due;
    {
        std::lock_guard lock(state.handlerMutex);
        due = state.count;
    }
    for (; due != 0U; --due) {
        typename PendingReports<Handler>::Pending item;
        Handler handler;
        {
            std::lock_guard lock(state.handlerMutex);
            if (state.count == 0U)
                break;
            item = state.pending[state.first];
            state.first = (state.first + 1U) % state.pendingLimit;
            --state.count;
            handler = state.handler;
        }
        if (handler != nil)
            handler(item.first, item.second);
    }
    bool more;
    {
        std::lock_guard lock(state.handlerMutex);
        more = state.count != 0U;
        state.drainQueued = more;
    }
    if (more)
        dispatch_async(dispatch_get_main_queue(), ^{
            drainReports(state);
        });
}

/* Runs on a runtime thread, inside the runtime's call, so it only queues the
 * report for the main queue, within the bound above, and holds no block. */
template <typename Handler>
void queueReport(PendingReports<Handler>& state, int first, int second)
{
    bool schedule = false;
    {
        std::lock_guard lock(state.handlerMutex);
        if (state.handler == nil)
            return;
        if (state.count == state.pendingLimit) {
            state.first = (state.first + 1U) % state.pendingLimit;
            --state.count;
        }
        const auto slot = (state.first + state.count) % state.pendingLimit;
        state.pending[slot] = {first, second};
        ++state.count;
        if (!state.drainQueued) {
            state.drainQueued = true;
            schedule = true;
        }
    }
    if (schedule)
        dispatch_async(dispatch_get_main_queue(), ^{
            drainReports(state);
        });
}

template <typename Handler>
void setReportHandler(PendingReports<Handler>& state, Handler handler)
{
    Handler replacement = [handler copy];
    __attribute__((objc_precise_lifetime)) Handler replaced;
    {
        std::lock_guard lock(state.handlerMutex);
        replaced = state.handler;
        state.handler = replacement;
    }
    // The replaced block is released at the end of this call, outside the
    // lock, by the thread that replaced it.
    (void)replaced;
}

void forwardMemoryPressure(void*, int level, int response)
{
    queueReport(memoryPressure, level, response);
}

void updateMemoryPressureForwarder(const kernarium_runtime_api* runtime)
{
    std::lock_guard registration(memoryPressure.registrationMutex);
    bool wanted;
    {
        std::lock_guard lock(memoryPressure.handlerMutex);
        wanted = memoryPressure.handler != nil;
    }
    runtime->set_memory_pressure_callback(
        wanted ? forwardMemoryPressure : nullptr, nullptr);
}

void forwardAudioActivity(void*, int event, int detail)
{
    queueReport(audioActivity, event, detail);
}

/* Runs on a runtime thread, inside the runtime's call, so it only hands the
 * event to the main queue. */
void forwardInputStatus(void*, int status, int on)
{
    KernariumInputStatusHandler handler;
    {
        std::lock_guard lock(inputStatusHandlerMutex);
        handler = inputStatusHandler;
    }
    if (handler == nil)
        return;
    const BOOL lit = on != 0;
    dispatch_async(dispatch_get_main_queue(), ^{
        handler(status, lit);
    });
}

void updateInputStatusForwarder(const kernarium_runtime_api* runtime)
{
    std::lock_guard registration(inputStatusRegistrationMutex);
    bool wanted;
    {
        std::lock_guard lock(inputStatusHandlerMutex);
        wanted = inputStatusHandler != nil;
    }
    runtime->set_input_status_callback(
        wanted ? forwardInputStatus : nullptr, nullptr);
}

void blockGuestTimer() noexcept
{
    sigset_t blocked;
    (void)sigemptyset(&blocked);
    (void)sigaddset(&blocked, SIGALRM);
    (void)::pthread_sigmask(SIG_BLOCK, &blocked, nullptr);
}

/*
 * The process-directed early ITIMER_REAL calibration must not land on a
 * UIKit or Swift worker. This hook stays in the always-linked application so
 * it runs before main even though the selected emulator framework is loaded
 * later. Only the kernel's vCPU0 carrier temporarily unmasks SIGALRM.
 */
__attribute__((constructor)) void isolateGuestTimerFromApplicationThreads()
{
    blockGuestTimer();
}

/* The flavour leads the framework name. Linux additionally requires a numeric
 * release after its prefix because the specialized names share its stem. */
[[nodiscard]] NSString* flavorPrefix(uint32_t guestFlavor)
{
    switch (guestFlavor) {
    case KERNARIUM_RUNTIME_GUEST_LINUX:
        return @"KRuntime_";
    case KERNARIUM_RUNTIME_GUEST_ANDROID:
        return @"KRuntime_Android_";
    case KERNARIUM_RUNTIME_GUEST_LINUX_X86_64:
        return @"KRuntime_X86_64_";
    default:
        return nil;
    }
}

[[nodiscard]] bool matchesFlavor(
    NSString* name,
    NSString* prefix,
    uint32_t guestFlavor)
{
    if (![name hasPrefix:prefix])
        return false;
    if (guestFlavor != KERNARIUM_RUNTIME_GUEST_LINUX)
        return true;

    NSUInteger releaseIndex = prefix.length;
    if (name.length <= releaseIndex)
        return false;
    unichar releaseFirst = [name characterAtIndex:releaseIndex];
    return releaseFirst >= '0' && releaseFirst <= '9';
}

[[nodiscard]] NSURL* findRuntimeFramework(
    NSString* prefix,
    uint32_t guestFlavor)
{
    NSURL* frameworks = NSBundle.mainBundle.privateFrameworksURL;
    if (frameworks == nil) {
        loadFailure.store(KERNARIUM_RUNTIME_LOAD_FRAMEWORKS_UNREADABLE);
        return nil;
    }

    NSError* error = nil;
    NSArray<NSURL*>* contents = [NSFileManager.defaultManager
        contentsOfDirectoryAtURL:frameworks
        includingPropertiesForKeys:@[NSURLIsDirectoryKey]
        options:NSDirectoryEnumerationSkipsHiddenFiles
        error:&error];
    if (contents == nil) {
        std::fprintf(
            stderr,
            "Kernarium: cannot inspect embedded frameworks: %s\n",
            error.localizedDescription.UTF8String ?: "unknown error");
        loadFailure.store(KERNARIUM_RUNTIME_LOAD_FRAMEWORKS_UNREADABLE);
        return nil;
    }

    NSMutableArray<NSURL*>* matches = [NSMutableArray array];
    for (NSURL* candidate in contents) {
        NSString* name = candidate.lastPathComponent;
        if (matchesFlavor(name, prefix, guestFlavor) &&
            [name hasSuffix:@"_4K.framework"])
            [matches addObject:candidate];
    }
    [matches sortUsingComparator:^NSComparisonResult(NSURL* first, NSURL* second) {
        return [first.lastPathComponent compare:second.lastPathComponent];
    }];
    if (matches.count != 1U) {
        std::fprintf(
            stderr,
            "Kernarium: expected one embedded %s4K runtime framework, "
            "found %lu\n",
            prefix.UTF8String,
            static_cast<unsigned long>(matches.count));
        loadFailure.store(KERNARIUM_RUNTIME_LOAD_FRAMEWORK_COUNT);
        return nil;
    }
    return matches.firstObject;
}

/* Every embedded runtime has 4 KiB guest pages; a framework that says
 * otherwise is stale. */
[[nodiscard]] bool validApi(
    const kernarium_runtime_api* api,
    uint32_t guestFlavor)
{
    if (api == nullptr ||
        api->abi_version != KERNARIUM_RUNTIME_API_VERSION ||
        api->struct_size < sizeof(kernarium_runtime_api) ||
        api->guest_page_size != 4096U ||
        api->guest_flavor != guestFlavor ||
        api->run == nullptr ||
        api->request_stop == nullptr ||
        api->sync == nullptr ||
        api->quiesce == nullptr ||
        api->resume == nullptr ||
        api->send_touch == nullptr ||
        api->send_key == nullptr ||
        api->set_console_output_callback == nullptr ||
        api->send_console_input == nullptr ||
        api->set_gpu_hold == nullptr ||
        api->set_frame_sink == nullptr ||
        api->set_background_throttle == nullptr ||
        api->set_page_cache_trimming == nullptr ||
        api->set_microphone == nullptr ||
        api->set_restart_callback == nullptr ||
        api->guest_display_active == nullptr ||
        api->plan_gpu_budget == nullptr ||
        api->connect_vsock == nullptr ||
        api->read_statistics == nullptr ||
        api->read_guest_memory == nullptr ||
        api->cancel_touch == nullptr ||
        api->quiesce_resident == nullptr ||
        api->read_graphics_memory == nullptr ||
        api->prepare_jit == nullptr ||
        api->set_location_receiver_callback == nullptr ||
        api->report_location == nullptr ||
        api->set_input_connected == nullptr ||
        api->send_keyboard_usage == nullptr ||
        api->send_pointer == nullptr ||
        api->send_mouse == nullptr ||
        api->set_input_status_callback == nullptr ||
        api->set_network_notice == nullptr ||
        api->set_camera_state_callback == nullptr ||
        api->set_camera_rotation == nullptr ||
        api->plan_camera_reserve == nullptr ||
        api->set_memory_pressure_callback == nullptr ||
        api->set_audio_activity_callback == nullptr ||
        api->set_audio_background == nullptr ||
        api->get_audio_activity == nullptr ||
        api->jit_matches_prepared == nullptr ||
        api->hold_gpu_when_idle == nullptr ||
        api->set_android_display_edges == nullptr ||
        api->set_background_qos == nullptr ||
        api->set_audio_media_paused == nullptr ||
        api->read_gpu_waiters == nullptr ||
        api->set_audio_cushion == nullptr ||
        api->audio_cushion_command == nullptr ||
        api->send_stylus == nullptr ||
        api->set_memory_planning_limit == nullptr ||
        api->set_port_forwards == nullptr ||
        api->enable_port_forwarding == nullptr ||
        api->port_forward_states == nullptr ||
        api->check_port_forwards == nullptr ||
        api->capture_guest_frame == nullptr ||
        api->settle_for_termination == nullptr ||
        api->set_local_discovery == nullptr ||
        api->get_audio_heard == nullptr ||
        api->prepare_graphics_programs == nullptr ||
        api->set_audio_output_mix == nullptr) {
        std::fputs("Kernarium: runtime API validation failed\n", stderr);
        return false;
    }
    return true;
}

/* Makes the runtime the selected one and gives it the handlers the application
 * has set. The restart and audio activity forwarders are registered once,
 * before publication, so the runtime always reports those events to the loader.
 * Application handlers can change without changing either forwarder. The rest
 * is published first: a setter that stores its handler after the registrations
 * below have read it finds the runtime published and registers it itself, and
 * one that finds none stored its handler before the publication, so the
 * registration here reads it. Either way the registration is not lost; the
 * registrations of one handler are serialized by its own registration mutex,
 * so a setter and this call cannot interleave them. */
void publishRuntime(const kernarium_runtime_api* api)
{
    api->set_audio_activity_callback(forwardAudioActivity, nullptr);
    api->set_restart_callback(forwardRestart, nullptr);
    selectedApi.store(api, std::memory_order_seq_cst);
    updateConsoleOutputForwarder(api);
    updateLocationReceiverForwarder(api);
    updateCameraStateForwarder(api);
    updateMemoryPressureForwarder(api);
    updateInputStatusForwarder(api);
}

/* `prefix` names the framework for `guestFlavor`; the caller has resolved it.
 * The handle stays loaded for the life of the process. */
[[nodiscard]] int loadRuntime(NSString* prefix, uint32_t guestFlavor)
{
    NSURL* framework = findRuntimeFramework(prefix, guestFlavor);
    NSBundle* bundle = framework == nil ? nil : [NSBundle bundleWithURL:framework];
    NSString* executable = bundle.executablePath;
    if (executable == nil) {
        std::fputs("Kernarium: selected runtime has no framework executable\n", stderr);
        if (framework != nil)
            loadFailure.store(KERNARIUM_RUNTIME_LOAD_NO_EXECUTABLE);
        return -1;
    }

    dlerror();
    void* handle = dlopen(executable.fileSystemRepresentation, RTLD_NOW | RTLD_GLOBAL);
    if (handle == nullptr) {
        const char* error = dlerror();
        std::fprintf(
            stderr,
            "Kernarium: cannot load selected runtime: %s\n",
            error == nullptr ? "unknown dlopen error" : error);
        loadFailure.store(KERNARIUM_RUNTIME_LOAD_NOT_OPENED);
        return -1;
    }

    dlerror();
    void* symbol = dlsym(handle, "kernarium_runtime_get_api_v28");
    const char* symbolError = dlerror();
    if (symbol == nullptr || symbolError != nullptr) {
        std::fprintf(
            stderr,
            "Kernarium: selected runtime lacks API v28: %s\n",
            symbolError == nullptr ? "symbol unavailable" : symbolError);
        (void)dlclose(handle);
        loadFailure.store(KERNARIUM_RUNTIME_LOAD_NO_ENTRY_POINT);
        return -1;
    }
    const auto getter = reinterpret_cast<
        const kernarium_runtime_api* (*)(void)>(symbol);
    const kernarium_runtime_api* api = getter();
    if (!validApi(api, guestFlavor)) {
        (void)dlclose(handle);
        loadFailure.store(KERNARIUM_RUNTIME_LOAD_API_REJECTED);
        return -1;
    }

    selectedFlavor = guestFlavor;
    publishRuntime(api);
    std::printf(
        "Kernarium: loaded runtime %s\n",
        framework.lastPathComponent.UTF8String);
    return 0;
}

[[nodiscard]] const kernarium_runtime_api* api() noexcept
{
    return selectedApi.load(std::memory_order_seq_cst);
}

} // namespace

extern "C" int kernarium_runtime_loader_select(uint32_t guestFlavor)
{
    NSString* prefix = flavorPrefix(guestFlavor);
    if (prefix == nil) {
        std::fprintf(
            stderr,
            "Kernarium: unsupported guest flavour %u\n",
            guestFlavor);
        loadFailure.store(KERNARIUM_RUNTIME_LOAD_UNSUPPORTED_FLAVOR);
        return -1;
    }

    std::lock_guard lock(selectionMutex);
    if (api() != nullptr)
        return selectedFlavor == guestFlavor ? 0 : -1;
    if (selectionAttempted)
        return -1;
    selectionAttempted = true;
    return loadRuntime(prefix, guestFlavor);
}

extern "C" uint32_t kernarium_runtime_loader_load_failure(void)
{
    return loadFailure.load();
}

extern "C" int kernarium_runtime_loader_run(
    MTKView* view,
    const kernarium_runtime_boot* boot)
{
    const kernarium_runtime_api* runtime = api();
    if (runtime == nullptr) {
        std::fputs("Kernarium: no runtime framework is selected\n", stderr);
        return -1;
    }
    return runtime->run(view, boot);
}

extern "C" void kernarium_runtime_loader_request_stop(void)
{
    const kernarium_runtime_api* runtime = api();
    if (runtime != nullptr)
        runtime->request_stop();
}

/* With no runtime loaded there is no guest, so nothing to settle: a report that
 * fits says NO_GUEST, and one that does not is refused as the runtime refuses
 * it. */
static int noRuntime(kernarium_runtime_settle* settle)
{
    if (settle != nullptr) {
        if (settle->struct_size < sizeof(*settle))
            return -EINVAL;
        settle->reserved = 0U;
        settle->guest_storage = KERNARIUM_RUNTIME_GUEST_STORAGE_NO_GUEST;
        settle->guest_suspension = KERNARIUM_RUNTIME_GUEST_SUSPENSION_NOT_ASKED;
    }
    return -1;
}

extern "C" int kernarium_runtime_loader_sync(kernarium_runtime_settle* settle)
{
    const kernarium_runtime_api* runtime = api();
    return runtime == nullptr ? noRuntime(settle) : runtime->sync(settle);
}

extern "C" int kernarium_runtime_loader_quiesce(kernarium_runtime_settle* settle)
{
    const kernarium_runtime_api* runtime = api();
    return runtime == nullptr ? noRuntime(settle) : runtime->quiesce(settle);
}

extern "C" int kernarium_runtime_loader_quiesce_resident(kernarium_runtime_settle* settle)
{
    const kernarium_runtime_api* runtime = api();
    return runtime == nullptr ? noRuntime(settle) : runtime->quiesce_resident(settle);
}

extern "C" void kernarium_runtime_loader_resume(void)
{
    const kernarium_runtime_api* runtime = api();
    if (runtime != nullptr)
        runtime->resume();
}

extern "C" int kernarium_runtime_loader_set_gpu_hold(int held)
{
    const kernarium_runtime_api* runtime = api();
    return runtime == nullptr ? -1 : runtime->set_gpu_hold(held);
}

extern "C" int kernarium_runtime_loader_settle_for_termination(int boundMs)
{
    const kernarium_runtime_api* runtime = api();
    return runtime == nullptr ? -1 : runtime->settle_for_termination(boundMs);
}

extern "C" int kernarium_runtime_loader_prepare_graphics_programs(
    const char* recordingPath, const char* releaseId)
{
    const kernarium_runtime_api* runtime = api();
    if (runtime == nullptr)
        return -1;
    runtime->prepare_graphics_programs(recordingPath, releaseId);
    return 0;
}

extern "C" int kernarium_runtime_loader_hold_gpu_when_idle(
    uint32_t quietMs,
    uint32_t limitMs,
    kernarium_runtime_gpu_idle_hold* report)
{
    const kernarium_runtime_api* runtime = api();
    if (runtime == nullptr) {
        /* No guest, so nothing was waited for; a report too small is refused
         * as the runtime refuses it. */
        if (report != nullptr) {
            if (report->struct_size < sizeof(*report))
                return -EINVAL;
            report->outcome = KERNARIUM_RUNTIME_GPU_IDLE_NO_GUEST;
            report->waited_ms = 0;
        }
        return -1;
    }
    return runtime->hold_gpu_when_idle(quietMs, limitMs, report);
}

extern "C" int kernarium_runtime_loader_set_background_throttle(int enabled)
{
    const kernarium_runtime_api* runtime = api();
    return runtime == nullptr ? -1 : runtime->set_background_throttle(enabled);
}

extern "C" int kernarium_runtime_loader_set_background_qos(int raised)
{
    const kernarium_runtime_api* runtime = api();
    return runtime == nullptr ? -1 : runtime->set_background_qos(raised);
}

extern "C" int kernarium_runtime_loader_set_frame_sink(
    kernarium_runtime_frame_sink sink,
    void* context,
    uint32_t maximumWidth,
    uint32_t framesPerSecond)
{
    const kernarium_runtime_api* runtime = api();
    return runtime == nullptr ?
        -1 :
        runtime->set_frame_sink(sink, context, maximumWidth, framesPerSecond);
}

extern "C" int kernarium_runtime_loader_set_page_cache_trimming(int enabled)
{
    const kernarium_runtime_api* runtime = api();
    return runtime == nullptr ? -1 : runtime->set_page_cache_trimming(enabled);
}

extern "C" int kernarium_runtime_loader_plan_gpu_budget(
    uint32_t guestMemoryMiB,
    uint32_t guestProcessorCount,
    uint32_t applicationMiB,
    uint32_t engineMiB,
    uint32_t headroomMiB,
    kernarium_runtime_gpu_budget* plan)
{
    const kernarium_runtime_api* runtime = api();
    return runtime == nullptr ?
        -1 :
        runtime->plan_gpu_budget(
            guestMemoryMiB,
            guestProcessorCount,
            applicationMiB,
            engineMiB,
            headroomMiB,
            plan);
}

namespace {

kernarium_launch_memory_set launchMemorySet(
    const uml::runtime::guest_memory::LaunchMemorySet& set)
{
    namespace budget = uml::runtime::guest_memory;
    return {
        .application_mib =
            static_cast<uint32_t>(set.application / budget::mebibyte),
        .engine_mib =
            static_cast<uint32_t>(set.engine_rest / budget::mebibyte),
        .headroom_mib =
            static_cast<uint32_t>(set.headroom / budget::mebibyte),
    };
}

uml::runtime::guest_memory::LaunchMemorySet launchMemorySet(
    kernarium_launch_memory_set parameters)
{
    return uml::runtime::guest_memory::launch_memory_mib(
        parameters.application_mib,
        parameters.engine_mib,
        parameters.headroom_mib);
}

/* Whether the process is a macOS process (a Mac application, or an iOS
 * application on a Mac): the runtime puts the kernel in the macOS window. */
bool processIsMacosWindow()
{
#if TARGET_OS_OSX
    return true;
#else
    return NSProcessInfo.processInfo.isiOSAppOnMac;
#endif
}

/* The widest run of address space free above the lowest address a native
 * window may begin at, for an application the system limits to a small span
 * (signed without Extended Virtual Addressing); nothing for every other
 * process. One walk of the map, at the first answer, before any run of the
 * process has reserved a window of its own, shared by the memory ceiling and
 * the reading of the entitlements, and a run of none is a byte, so a measured
 * run is never taken for an unmeasured one. */
std::optional<uint64_t> limitedAddressRun()
{
    static const std::optional<uint64_t> run = [] () -> std::optional<uint64_t> {
        if (processIsMacosWindow())
            return std::nullopt;
        const auto measured = uml::platform::os_limited_free_address_run(
            uml::runtime::guest_memory::native_window_floor_bytes);
        if (!measured)
            return std::nullopt;
        return *measured > 0 ? *measured : uint64_t{1};
    }();
    return run;
}

/* C of runtime/guest_memory_budget.hpp for this process: the window the
 * runtime puts the kernel in (a macOS process, and an iOS application on a Mac,
 * get the macOS window; a device and the Simulator get the signed iOS
 * envelope), the RAM of the host and, for an application the system limits to
 * a small span of address space (signed without Extended Virtual Addressing),
 * that span: the widest run of it free above the lowest address a window may
 * begin at. Every other process, the Simulator and an entitled application
 * included, is answered as it was before the span was measured. It is measured
 * once, at the first answer, before any run of the process has reserved a
 * window of its own, so every size, default and bound the settings show, and
 * the check before a start, follow the process's own address space and stay as
 * they were while a guest runs. The ceiling is zero where the span holds no
 * window of even the smallest guest: no size is admitted, offered or
 * defaulted, and a start is refused. The runtime's run admits the sizes of the
 * ceiling without the address space: its reservation of the window is the
 * check there. */
uint32_t guestMemoryCeilingMiB()
{
    static const uint32_t ceiling = [] {
        NSProcessInfo* info = NSProcessInfo.processInfo;
        const bool macosWindow = processIsMacosWindow();
        const uint64_t addressSpace = limitedAddressRun().value_or(0);
        const uint32_t answer =
            uml::runtime::guest_memory::process_guest_memory_ceiling_mib(
                macosWindow, info.physicalMemory, addressSpace);
        if (addressSpace != 0)
            std::fprintf(stderr,
                "Kernarium: the process has a run of %llu MiB of address "
                "space; %s%u MiB\n",
                static_cast<unsigned long long>(addressSpace >> 20),
                answer == 0 ? "no guest fits it, a guest may have up to " :
                              "a guest may have up to ",
                answer);
        return answer;
    }();
    return ceiling;
}

/* The kind of process this is, for the reading of the entitlements. */
uml::platform::EntitlementPlatform entitlementPlatform()
{
#if TARGET_OS_OSX
    return uml::platform::EntitlementPlatform::macos;
#elif TARGET_OS_SIMULATOR
    return uml::platform::EntitlementPlatform::ios_simulator;
#else
    return NSProcessInfo.processInfo.isiOSAppOnMac
        ? uml::platform::EntitlementPlatform::ios_app_on_mac
        : uml::platform::EntitlementPlatform::ios_device;
#endif
}

/* The process's two capabilities, read once at the first answer. A device's
 * reading is the one line of the log that says what the decision was made
 * from. */
const uml::platform::ProcessEntitlementReading& processEntitlements()
{
    static const uml::platform::ProcessEntitlementReading reading = [] {
        const auto platform = entitlementPlatform();
        const auto read = uml::platform::os_read_process_entitlements(
            platform, limitedAddressRun(),
            uml::runtime::guest_memory::measured_address_space_guest_memory_mib(
                limitedAddressRun()));
        if (platform == uml::platform::EntitlementPlatform::ios_device)
            std::fprintf(stderr, "Kernarium: entitlements: %s\n",
                uml::platform::describe_process_entitlements(read).c_str());
        return read;
    }();
    return reading;
}

} // namespace

extern "C" kernarium_launch_memory_set
kernarium_runtime_loader_launch_memory_set(void)
{
    return kernarium_runtime_loader_launch_memory_set_for_limit(
        uml::platform::os_memory_limit_bytes());
}

extern "C" kernarium_launch_memory_set
kernarium_runtime_loader_launch_memory_set_for_limit(uint64_t limitBytes)
{
    namespace budget = uml::runtime::guest_memory;
    static_assert(
        budget::launch_memory_set.application % budget::mebibyte == 0 &&
            budget::launch_memory_set.engine_rest % budget::mebibyte == 0 &&
            budget::launch_memory_set.headroom % budget::mebibyte == 0,
        "the launch set is whole mebibytes");
    /* The x86-64 runtime carries a JIT whose code cache takes a step beyond
     * the gadget cache's budget under a memory limit. The set an application
     * takes from here goes into the runtime's boot (the GPU plan) and into the
     * default and conservative sizes, so it is answered for the runtime the
     * application has selected, and the application never works the step out
     * for itself. The Simulator and a Mac state no limit, which has no step. */
    const bool x86Runtime = api() != nullptr &&
        selectedFlavor == KERNARIUM_RUNTIME_GUEST_LINUX_X86_64;
    return launchMemorySet(
        budget::runtime_launch_memory_set(x86Runtime, limitBytes));
}

extern "C" kernarium_launch_memory_set
kernarium_runtime_loader_maximum_memory_set(void)
{
    return launchMemorySet(
        uml::runtime::guest_memory::maximum_memory_set);
}

extern "C" uint32_t kernarium_runtime_loader_application_vcpu_limit(
    uint32_t physicalProcessorCount)
{
    return uml::runtime::guest_memory::application_vcpu_limit(
        physicalProcessorCount);
}

extern "C" uint32_t kernarium_runtime_loader_maximum_guest_memory_mib_for_limit(
    uint64_t limitBytes,
    uint32_t guestProcessorCount,
    kernarium_launch_memory_set parameters)
{
    return uml::runtime::guest_memory::maximum_guest_memory_mib(
        limitBytes,
        guestProcessorCount,
        launchMemorySet(parameters),
        guestMemoryCeilingMiB());
}

extern "C" kernarium_memory_entitlements
kernarium_runtime_loader_memory_entitlements(void)
{
    const auto& reading = processEntitlements();
    return {
        .increased_memory_limit =
            static_cast<uint8_t>(reading.result.increased_memory_limit),
        .extended_virtual_addressing =
            static_cast<uint8_t>(reading.result.extended_virtual_addressing),
        .increased_memory_limit_key =
            static_cast<uint8_t>(reading.inputs.keys.increased_memory_limit),
        .extended_virtual_addressing_key = static_cast<uint8_t>(
            reading.inputs.keys.extended_virtual_addressing),
        .largest_free_address_known =
            static_cast<uint8_t>(reading.inputs.largest_free_va_bytes ? 1 : 0),
        .physical_memory_bytes = reading.inputs.physical_memory_bytes,
        .memory_limit_bytes = reading.inputs.memory_limit_bytes,
        .max_address_bytes = reading.inputs.max_address,
        .largest_free_address_bytes =
            reading.inputs.largest_free_va_bytes.value_or(0),
    };
}

extern "C" uint32_t kernarium_runtime_loader_guest_memory_ceiling_mib(void)
{
    return guestMemoryCeilingMiB();
}

extern "C" uint32_t kernarium_runtime_loader_guest_memory_admitted(
    uint32_t memoryMiB)
{
    return uml::runtime::guest_memory::guest_memory_admitted(
               memoryMiB, guestMemoryCeilingMiB())
        ? 1
        : 0;
}

extern "C" kernarium_guest_memory_range
kernarium_runtime_loader_guest_memory_range(void)
{
    namespace budget = uml::runtime::guest_memory;
    return {
        .minimum_mib = budget::guest_memory_minimum_mib,
        .step_mib = budget::guest_memory_step_mib,
        .largest_mib = budget::guest_memory_range_maximum_mib,
    };
}

extern "C" uint32_t kernarium_runtime_loader_maximum_guest_memory_mib(
    uint32_t guestProcessorCount,
    kernarium_launch_memory_set parameters)
{
    return kernarium_runtime_loader_maximum_guest_memory_mib_for_limit(
        uml::platform::os_memory_limit_bytes(),
        guestProcessorCount,
        parameters);
}

extern "C" uint32_t kernarium_runtime_loader_default_guest_memory_mib_for_limit(
    uint64_t limitBytes,
    uint32_t guestProcessorCount,
    kernarium_launch_memory_set parameters)
{
    return uml::runtime::guest_memory::default_guest_memory_mib(
        limitBytes,
        guestProcessorCount,
        launchMemorySet(parameters),
        guestMemoryCeilingMiB());
}

extern "C" uint32_t kernarium_runtime_loader_default_guest_memory_mib(
    uint32_t guestProcessorCount,
    kernarium_launch_memory_set parameters)
{
    return kernarium_runtime_loader_default_guest_memory_mib_for_limit(
        uml::platform::os_memory_limit_bytes(),
        guestProcessorCount,
        parameters);
}

extern "C" uint32_t
kernarium_runtime_loader_default_guest_memory_holds_gpu_budget_for_limit(
    uint64_t limitBytes,
    uint32_t guestProcessorCount,
    kernarium_launch_memory_set parameters)
{
    return uml::runtime::guest_memory::default_guest_memory(
               limitBytes,
               guestProcessorCount,
               launchMemorySet(parameters),
               guestMemoryCeilingMiB())
                   .holds_gpu_budget
        ? 1
        : 0;
}

extern "C" uint32_t
kernarium_runtime_loader_default_guest_memory_holds_gpu_budget(
    uint32_t guestProcessorCount,
    kernarium_launch_memory_set parameters)
{
    return kernarium_runtime_loader_default_guest_memory_holds_gpu_budget_for_limit(
        uml::platform::os_memory_limit_bytes(),
        guestProcessorCount,
        parameters);
}

extern "C" uint32_t
kernarium_runtime_loader_conservative_guest_memory_mib_for_limit(
    uint64_t limitBytes,
    uint32_t guestProcessorCount,
    kernarium_launch_memory_set parameters)
{
    return uml::runtime::guest_memory::conservative_guest_memory_mib(
        limitBytes,
        guestProcessorCount,
        launchMemorySet(parameters),
        guestMemoryCeilingMiB());
}

extern "C" uint32_t kernarium_runtime_loader_conservative_guest_memory_mib(
    uint32_t guestProcessorCount,
    kernarium_launch_memory_set parameters)
{
    return kernarium_runtime_loader_conservative_guest_memory_mib_for_limit(
        uml::platform::os_memory_limit_bytes(),
        guestProcessorCount,
        parameters);
}

extern "C" uint32_t kernarium_runtime_loader_gpu_budget_mib_for_limit(
    uint64_t limitBytes,
    uint32_t guestMemoryMiB,
    uint32_t guestProcessorCount,
    kernarium_launch_memory_set parameters)
{
    namespace budget = uml::runtime::guest_memory;
    return static_cast<uint32_t>(
        budget::gpu_budget(
            limitBytes,
            guestMemoryMiB,
            guestProcessorCount,
            launchMemorySet(parameters))
            .bytes /
        budget::mebibyte);
}

extern "C" uint32_t kernarium_runtime_loader_gpu_budget_mib(
    uint32_t guestMemoryMiB,
    uint32_t guestProcessorCount,
    kernarium_launch_memory_set parameters)
{
    return kernarium_runtime_loader_gpu_budget_mib_for_limit(
        uml::platform::os_memory_limit_bytes(),
        guestMemoryMiB,
        guestProcessorCount,
        parameters);
}

extern "C" uint32_t kernarium_runtime_loader_camera_reserve_mib(
    uint32_t gpuBudgetMiB)
{
    return static_cast<uint32_t>(uml::camera::cameraHostMemoryReserveMiB(
        uml::camera::cameraTierForBudget(
            static_cast<uint64_t>(gpuBudgetMiB) << 20)));
}

extern "C" uint32_t kernarium_runtime_loader_plan_camera_reserve_mib(
    uint32_t gpuBudgetMiB,
    const char* calibrationPath,
    uint32_t rediscover,
    uint32_t* exact)
{
    const auto ceiling = [&]() -> uint32_t {
        if (exact != nullptr)
            *exact = 0;
        return kernarium_runtime_loader_camera_reserve_mib(gpuBudgetMiB);
    };
    const kernarium_runtime_api* runtime = api();
    if (runtime == nullptr)
        return ceiling();
    kernarium_runtime_camera_reserve plan {};
    plan.struct_size = sizeof(plan);
    if (rediscover != 0)
        plan.flags = KERNARIUM_RUNTIME_CAMERA_PLAN_DISCOVER_AGAIN;
    if (runtime->plan_camera_reserve(gpuBudgetMiB, calibrationPath, &plan) != 0 ||
        plan.basis != KERNARIUM_RUNTIME_CAMERA_RESERVE_EXACT)
        return ceiling();
    if (exact != nullptr)
        *exact = 1;
    return plan.reserve_mib;
}

extern "C" int kernarium_runtime_loader_set_microphone(int enabled)
{
    const kernarium_runtime_api* runtime = api();
    return runtime == nullptr ? -1 : runtime->set_microphone(enabled);
}

extern "C" void kernarium_runtime_loader_send_touch(
    uint32_t slot,
    uint32_t x,
    uint32_t y,
    int pressed)
{
    const kernarium_runtime_api* runtime = api();
    if (runtime != nullptr)
        runtime->send_touch(slot, x, y, pressed);
}

extern "C" void kernarium_runtime_loader_cancel_touch(uint32_t slot)
{
    const kernarium_runtime_api* runtime = api();
    if (runtime != nullptr)
        runtime->cancel_touch(slot);
}

extern "C" void kernarium_runtime_loader_send_stylus(
    const kernarium_runtime_stylus_sample* sample)
{
    const kernarium_runtime_api* runtime = api();
    if (runtime != nullptr)
        runtime->send_stylus(sample);
}

extern "C" int kernarium_runtime_loader_set_port_forwards(
    const kernarium_runtime_port_forward* before,
    const kernarium_runtime_port_forward* after,
    kernarium_runtime_port_forward_state* detail)
{
    const auto* runtime = api();
    return runtime != nullptr ? runtime->set_port_forwards(before, after, detail) : -ENODEV;
}

extern "C" int kernarium_runtime_loader_enable_port_forwarding(int enabled)
{
    const auto* runtime = api();
    return runtime != nullptr ? runtime->enable_port_forwarding(enabled) : -ENODEV;
}

extern "C" int kernarium_runtime_loader_port_forward_states(
    kernarium_runtime_port_forward_state* states, size_t capacity)
{
    const auto* runtime = api();
    return runtime != nullptr ? runtime->port_forward_states(states, capacity) : -ENODEV;
}

extern "C" int kernarium_runtime_loader_check_port_forwards(void)
{
    const auto* runtime = api();
    return runtime != nullptr ? runtime->check_port_forwards() : -ENODEV;
}

extern "C" int kernarium_runtime_loader_set_local_discovery(const char* types)
{
    const auto* runtime = api();
    return runtime != nullptr ? runtime->set_local_discovery(types) : -ENODEV;
}

extern "C" int kernarium_runtime_loader_capture_guest_frame(
    uint32_t geometry,
    kernarium_runtime_capture_callback callback,
    void* context)
{
    const auto* runtime = api();
    return runtime != nullptr ?
        runtime->capture_guest_frame(geometry, callback, context) :
        -ENODEV;
}

extern "C" void kernarium_runtime_loader_send_key(uint16_t code, int pressed)
{
    const kernarium_runtime_api* runtime = api();
    if (runtime != nullptr)
        runtime->send_key(code, pressed);
}

extern "C" void kernarium_runtime_loader_set_console_output_handler(
    KernariumConsoleOutputHandler handler)
{
    consoleOutput.replace(handler);
    if (const auto* runtime = api())
        updateConsoleOutputForwarder(runtime);
}

extern "C" void kernarium_runtime_loader_set_bounded_console_output_handler(
    KernariumConsoleReadHandler read,
    KernariumBoundedConsoleOutputHandler deliver)
{
    consoleOutput.replace(nil, read, deliver);
    if (const auto* runtime = api())
        updateConsoleOutputForwarder(runtime);
}

extern "C" void kernarium_runtime_loader_mark_console_boundary(void)
{
    consoleOutput.markBoundary();
}

extern "C" void kernarium_runtime_loader_set_restart_handler(
    KernariumRestartHandler handler)
{
    KernariumRestartHandler next = [handler copy];
    std::lock_guard lock(restart.mutex);
    std::swap(restart.handler, next);
}

extern "C" void kernarium_runtime_loader_set_location_receiver_handler(
    KernariumLocationReceiverHandler handler)
{
    {
        std::lock_guard lock(locationHandlerMutex);
        locationHandler = [handler copy];
    }
    const kernarium_runtime_api* runtime = api();
    if (runtime != nullptr)
        updateLocationReceiverForwarder(runtime);
}

extern "C" void kernarium_runtime_loader_set_camera_state_handler(
    KernariumCameraStateHandler handler)
{
    {
        std::lock_guard lock(cameraStateHandlerMutex);
        cameraStateHandler = [handler copy];
    }
    const kernarium_runtime_api* runtime = api();
    if (runtime != nullptr)
        updateCameraStateForwarder(runtime);
}

extern "C" void kernarium_runtime_loader_set_memory_pressure_handler(
    KernariumMemoryPressureHandler handler)
{
    setReportHandler(memoryPressure, handler);
    const kernarium_runtime_api* runtime = api();
    if (runtime != nullptr)
        updateMemoryPressureForwarder(runtime);
}

extern "C" void kernarium_runtime_loader_set_audio_activity_handler(
    KernariumAudioActivityHandler handler)
{
    setReportHandler(audioActivity, handler);
}

extern "C" int kernarium_runtime_loader_audio_activity(int* _Nullable stream, int* _Nullable silence)
{
    const kernarium_runtime_api* runtime = api();
    return runtime == nullptr ? -ENODEV : runtime->get_audio_activity(stream, silence);
}

extern "C" int kernarium_runtime_loader_audio_heard(uint32_t milliseconds)
{
    const kernarium_runtime_api* runtime = api();
    return runtime == nullptr ? -ENODEV : runtime->get_audio_heard(milliseconds);
}

extern "C" int kernarium_runtime_loader_set_audio_background(int mode)
{
    const kernarium_runtime_api* runtime = api();
    return runtime == nullptr ? -ENODEV : runtime->set_audio_background(mode);
}

extern "C" int kernarium_runtime_loader_set_audio_media_paused(int paused)
{
    const kernarium_runtime_api* runtime = api();
    return runtime == nullptr ? -ENODEV : runtime->set_audio_media_paused(paused);
}

extern "C" int kernarium_runtime_loader_set_audio_output_mix(int mix)
{
    const kernarium_runtime_api* runtime = api();
    return runtime == nullptr ? -ENODEV : runtime->set_audio_output_mix(mix);
}

extern "C" int kernarium_runtime_loader_set_audio_cushion(uint32_t milliseconds)
{
    const kernarium_runtime_api* runtime = api();
    return runtime == nullptr ? -ENODEV : runtime->set_audio_cushion(milliseconds);
}

extern "C" int kernarium_runtime_loader_audio_cushion_command(int command)
{
    const kernarium_runtime_api* runtime = api();
    return runtime == nullptr ? -ENODEV : runtime->audio_cushion_command(command);
}

extern "C" int kernarium_runtime_loader_set_android_display_edges(const char* _Nullable value)
{
    const kernarium_runtime_api* runtime = api();
    return runtime == nullptr ? -ENODEV : runtime->set_android_display_edges(value);
}

extern "C" int kernarium_runtime_loader_set_camera_rotation(uint32_t degrees)
{
    const kernarium_runtime_api* runtime = api();
    return runtime == nullptr ? -ENODEV : runtime->set_camera_rotation(degrees);
}

extern "C" void kernarium_runtime_loader_set_input_status_handler(
    KernariumInputStatusHandler handler)
{
    {
        std::lock_guard lock(inputStatusHandlerMutex);
        inputStatusHandler = [handler copy];
    }
    const kernarium_runtime_api* runtime = api();
    if (runtime != nullptr)
        updateInputStatusForwarder(runtime);
}

extern "C" int kernarium_runtime_loader_set_input_connected(
    int device,
    BOOL connected)
{
    const kernarium_runtime_api* runtime = api();
    return runtime == nullptr ?
        -ENODEV : runtime->set_input_connected(device, connected ? 1 : 0);
}

extern "C" int kernarium_runtime_loader_send_keyboard_usage(
    uint32_t usage,
    BOOL pressed)
{
    const kernarium_runtime_api* runtime = api();
    return runtime == nullptr ?
        -ENODEV : runtime->send_keyboard_usage(usage, pressed ? 1 : 0);
}

extern "C" int kernarium_runtime_loader_send_pointer(
    uint32_t x,
    uint32_t y,
    uint32_t buttons,
    BOOL inRange)
{
    const kernarium_runtime_api* runtime = api();
    return runtime == nullptr ?
        -ENODEV : runtime->send_pointer(x, y, buttons, inRange ? 1 : 0);
}

extern "C" int kernarium_runtime_loader_send_mouse(
    int32_t dx,
    int32_t dy,
    uint32_t buttons,
    int32_t wheel,
    int32_t horizontalWheel)
{
    const kernarium_runtime_api* runtime = api();
    return runtime == nullptr ?
        -ENODEV :
        runtime->send_mouse(dx, dy, buttons, wheel, horizontalWheel);
}

extern "C" int kernarium_runtime_loader_report_location(
    const kernarium_runtime_location_fix* fix)
{
    const kernarium_runtime_api* runtime = api();
    return runtime == nullptr ? -ENODEV : runtime->report_location(fix);
}

extern "C" void kernarium_runtime_loader_wake_for_input(void)
{
    /* Optional: the wake is a convenience, and a table without the entry still
     * runs the guest. */
    const kernarium_runtime_api* runtime = api();
    if (runtime != nullptr && runtime->wake_for_input != nullptr)
        runtime->wake_for_input();
}

extern "C" int kernarium_runtime_loader_set_network_notice(int notice)
{
    const kernarium_runtime_api* runtime = api();
    return runtime == nullptr ? -ENODEV : runtime->set_network_notice(notice);
}

extern "C" int kernarium_runtime_loader_connect_vsock(
    uint32_t port,
    uint32_t timeoutMilliseconds)
{
    const kernarium_runtime_api* runtime = api();
    return runtime == nullptr ?
        -ENODEV :
        runtime->connect_vsock(port, timeoutMilliseconds);
}

extern "C" int kernarium_runtime_loader_prepare_jit(
    int enable,
    uint32_t guestMemoryMiB,
    uint32_t guestProcessorCount)
{
    const kernarium_runtime_api* runtime = api();
    return runtime == nullptr
        ? KERNARIUM_RUNTIME_JIT_UNSUPPORTED
        : runtime->prepare_jit(enable, guestMemoryMiB, guestProcessorCount);
}

extern "C" void kernarium_runtime_loader_set_memory_planning_limit(uint64_t bytes)
{
    if (const auto* runtime = api())
        runtime->set_memory_planning_limit(bytes);
}

extern "C" uint64_t kernarium_runtime_loader_live_memory_limit(void)
{
    return uml::platform::os_memory_limit_bytes();
}

extern "C" int kernarium_runtime_loader_jit_matches_prepared(
    uint32_t guestMemoryMiB,
    uint32_t guestProcessorCount)
{
    const kernarium_runtime_api* runtime = api();
    return runtime == nullptr
        ? 0
        : runtime->jit_matches_prepared(guestMemoryMiB, guestProcessorCount);
}

extern "C" int kernarium_runtime_loader_debugger_attached(void)
{
    struct kinfo_proc information {};
    std::size_t length = sizeof(information);
    int name[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, getpid()};
    if (sysctl(name, 4, &information, &length, nullptr, 0) != 0)
        return 0;
    return (information.kp_proc.p_flag & P_TRACED) != 0 ? 1 : 0;
}

extern "C" int kernarium_runtime_loader_guest_display_active(void)
{
    const kernarium_runtime_api* runtime = api();
    return runtime == nullptr ? -1 : runtime->guest_display_active();
}

extern "C" int kernarium_runtime_loader_read_statistics(
    kernarium_runtime_statistics* statistics)
{
    const kernarium_runtime_api* runtime = api();
    return runtime == nullptr ? -ENODEV : runtime->read_statistics(statistics);
}

extern "C" int kernarium_runtime_loader_read_graphics_memory(
    kernarium_runtime_graphics_memory* memory)
{
    const kernarium_runtime_api* runtime = api();
    return runtime == nullptr ? -ENODEV : runtime->read_graphics_memory(memory);
}

extern "C" int kernarium_runtime_loader_read_gpu_waiters(
    kernarium_runtime_gpu_waiters* waiters)
{
    const kernarium_runtime_api* runtime = api();
    return runtime == nullptr ? -ENODEV : runtime->read_gpu_waiters(waiters);
}

extern "C" int kernarium_runtime_loader_read_guest_memory(
    kernarium_runtime_guest_memory* memory)
{
    const kernarium_runtime_api* runtime = api();
    return runtime == nullptr ? -ENODEV : runtime->read_guest_memory(memory);
}

extern "C" int kernarium_runtime_loader_send_console_input(
    const void* buffer,
    std::size_t length)
{
    const kernarium_runtime_api* runtime = api();
    if (runtime == nullptr)
        return -1;
    return runtime->send_console_input(buffer, length);
}
