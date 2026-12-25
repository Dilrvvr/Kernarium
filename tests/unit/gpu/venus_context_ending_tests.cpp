// SPDX-License-Identifier: GPL-2.0-or-later

/*
 * A Venus context can end while one of its ring threads is inside a command
 * that takes seconds, a shader compile for one.  The renderer's other contexts
 * go on while the ended one waits for it, its number is free at once, and
 * nothing of it is left once its command is over.
 *
 * The renderer links this test's own Vulkan provider, whose instance version
 * query stands for the long command: it returns when the test lets it.  No GPU
 * is used.  Each case can be named on the command line.
 */

#include "require.hpp"
#include "venus_wire.hpp"

#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <climits>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <mach/mach.h>
#include <mutex>
#include <random>
#include <string>
#include <string_view>
#include <sys/mman.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

#define VIRGL_RENDERER_UNSTABLE_APIS
extern "C" {
#include <virgl/virglrenderer.h>

// vkr_renderer.h's, beside those venus_wire.hpp declares.
void vkr_renderer_set_context_client_id(std::uint32_t ctxId, std::uint32_t clientId);
void vkr_renderer_open_context_key(std::uint32_t key);
void vkr_renderer_close_context_key(std::uint32_t key);
}

namespace {

using uml::testing::require;
using namespace uml::gpu::testing::venus;
using Clock = std::chrono::steady_clock;

constexpr std::size_t ringBufferBytes = 128 * 1024;
constexpr std::size_t ringBlobBytes = 144 * 1024;
constexpr std::uint32_t bystander = 100;
constexpr std::uint64_t ringId = 1;
constexpr std::int64_t allocationBytes = 1 << 20;
/* How often the guest's driver asks to be told that a ring is alive. */
constexpr std::uint32_t monitorPeriodUs = 1000;

/* How long a held command stays before it gives up and fails the test: the
 * bound of every wait for the renderer. */
std::chrono::milliseconds holdLimit{20000};

/* The long command. */
std::atomic<bool> holdCommands{false};
std::atomic<bool> briefCommands{false};
std::atomic<int> commandsHeld{0};
std::atomic<int> commandsOver{0};
/* How many calls have been held, and how many of them, the oldest first, are
 * let go. */
std::atomic<unsigned> held{0};
std::atomic<unsigned> released{0};
std::atomic<bool> overran{false};

void releaseCommands() {
    released = held.load();
}

/* Lets go the oldest call that is held, and no other. */
void releaseOldestCommand() {
    ++released;
}

/* A call of the provider's that returns when the test lets it. */
void holdCall() {
    const unsigned ticket = held++;
    ++commandsHeld;
    const auto deadline = Clock::now() + holdLimit;
    while (released.load() <= ticket) {
        if (Clock::now() > deadline) {
            overran = true;
            break;
        }
        (void)::usleep(1000);
    }
    --commandsHeld;
}

VKAPI_ATTR VkResult VKAPI_CALL fakeEnumerateInstanceVersion(std::uint32_t* version) {
    if (holdCommands.load()) {
        holdCall();
    } else if (briefCommands.load()) {
        thread_local std::minstd_rand random{std::random_device{}()};
        (void)::usleep(random() % 20000);
    }
    ++commandsOver;
    *version = VK_API_VERSION_1_3;
    return VK_SUCCESS;
}

/* The rest of the provider serves an instance, a device, allocations and
 * waits. */
int fakeObjects[4];
std::atomic<bool> holdDeviceIdle{false};
std::atomic<bool> holdAllocations{false};
std::atomic<bool> holdHostWaits{false};
/* How many allocations there can be at once, and how many there are. */
std::atomic<int> allocationLimit{INT_MAX};
std::atomic<int> allocationsLive{0};
/* How often the driver has been asked for memory. */
std::atomic<int> allocationCalls{0};
/* The provider imports the renderer's memory, which the renderer charges. */
std::atomic<bool> externalHostMemory{false};
std::atomic<bool> reserveRefused{false};
std::atomic<bool> reserveRefusedWhileEnding{false};
/* Whether what a wait waits for has happened, and every wait's time limit. */
std::atomic<bool> waitsSignalled{true};
std::atomic<bool> waitsLost{false};
std::mutex waitMutex;
std::vector<std::uint64_t> waitLimits;

template <typename Handle> Handle fakeHandle(int object) {
    return reinterpret_cast<Handle>(&fakeObjects[object]);
}

VKAPI_ATTR VkResult VKAPI_CALL fakeSucceed() {
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL fakeInstanceExtensions(
    const char*, std::uint32_t* count, VkExtensionProperties*) {
    *count = 0;
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL fakeCreateInstance(
    const VkInstanceCreateInfo*, const VkAllocationCallbacks*, VkInstance* instance) {
    *instance = fakeHandle<VkInstance>(0);
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL fakePhysicalDevices(
    VkInstance, std::uint32_t* count, VkPhysicalDevice* devices) {
    if (devices != nullptr && *count > 0)
        devices[0] = fakeHandle<VkPhysicalDevice>(1);
    *count = 1;
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL fakeProperties(
    VkPhysicalDevice, VkPhysicalDeviceProperties* properties) {
    *properties = {};
    properties->apiVersion = VK_API_VERSION_1_3;
}

VKAPI_ATTR void VKAPI_CALL fakeProperties2(
    VkPhysicalDevice device, VkPhysicalDeviceProperties2* properties) {
    fakeProperties(device, &properties->properties);
    for (auto* next = static_cast<VkBaseOutStructure*>(properties->pNext); next != nullptr;
         next = next->pNext) {
        if (next->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_MEMORY_HOST_PROPERTIES_EXT)
            reinterpret_cast<VkPhysicalDeviceExternalMemoryHostPropertiesEXT*>(next)
                ->minImportedHostPointerAlignment = 16384;
    }
}

VKAPI_ATTR void VKAPI_CALL fakeMemoryProperties(
    VkPhysicalDevice, VkPhysicalDeviceMemoryProperties* memory) {
    *memory = {};
    memory->memoryTypeCount = 1;
    memory->memoryTypes[0].propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    if (externalHostMemory.load())
        memory->memoryTypes[0].propertyFlags |=
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    memory->memoryHeapCount = 1;
    memory->memoryHeaps[0] = {1ULL << 30, VK_MEMORY_HEAP_DEVICE_LOCAL_BIT};
}

VKAPI_ATTR void VKAPI_CALL fakeMemoryProperties2(
    VkPhysicalDevice device, VkPhysicalDeviceMemoryProperties2* memory) {
    fakeMemoryProperties(device, &memory->memoryProperties);
}

VKAPI_ATTR void VKAPI_CALL fakeQueueFamilies(
    VkPhysicalDevice, std::uint32_t* count, VkQueueFamilyProperties* families) {
    if (families != nullptr && *count > 0) {
        families[0] = {};
        families[0].queueFlags = VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT;
        families[0].queueCount = 1;
    }
    *count = 1;
}

VKAPI_ATTR void VKAPI_CALL fakeQueueFamilies2(
    VkPhysicalDevice device, std::uint32_t* count, VkQueueFamilyProperties2* families) {
    fakeQueueFamilies(
        device, count, families == nullptr ? nullptr : &families->queueFamilyProperties);
}

VKAPI_ATTR VkResult VKAPI_CALL fakeDeviceExtensions(
    VkPhysicalDevice, const char*, std::uint32_t* count, VkExtensionProperties* extensions) {
    const bool external = externalHostMemory.load();
    if (external && extensions != nullptr && *count > 0) {
        extensions[0] = {};
        std::strncpy(extensions[0].extensionName, VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME,
            sizeof(extensions[0].extensionName) - 1);
        extensions[0].specVersion = 1;
    }
    *count = external ? 1 : 0;
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL fakeCreateDevice(
    VkPhysicalDevice, const VkDeviceCreateInfo*, const VkAllocationCallbacks*, VkDevice* device) {
    *device = fakeHandle<VkDevice>(2);
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL fakeQueue(VkDevice, std::uint32_t, std::uint32_t, VkQueue* queue) {
    *queue = fakeHandle<VkQueue>(3);
}

VKAPI_ATTR void VKAPI_CALL fakeQueue2(VkDevice, const VkDeviceQueueInfo2*, VkQueue* queue) {
    *queue = fakeHandle<VkQueue>(3);
}

VKAPI_ATTR VkResult VKAPI_CALL fakeAllocate(
    VkDevice, const VkMemoryAllocateInfo*, const VkAllocationCallbacks*, VkDeviceMemory* memory) {
    if (holdAllocations.load())
        holdCall();
    ++allocationCalls;
    if (allocationsLive.load() >= allocationLimit.load())
        return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    ++allocationsLive;
    static std::atomic<std::uint64_t> last{0};
    *memory = reinterpret_cast<VkDeviceMemory>(++last);
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL fakeFree(VkDevice, VkDeviceMemory, const VkAllocationCallbacks*) {
    --allocationsLive;
}

VKAPI_ATTR VkResult VKAPI_CALL fakeDeviceWaitIdle(VkDevice) {
    if (holdDeviceIdle.load())
        holdCall();
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL fakeCreateFence(
    VkDevice, const VkFenceCreateInfo*, const VkAllocationCallbacks*, VkFence* fence) {
    *fence = reinterpret_cast<VkFence>(&fakeObjects[0]);
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL fakeCreateSemaphore(
    VkDevice, const VkSemaphoreCreateInfo*, const VkAllocationCallbacks*, VkSemaphore* semaphore) {
    *semaphore = reinterpret_cast<VkSemaphore>(&fakeObjects[1]);
    return VK_SUCCESS;
}

VkResult fakeWait(std::uint64_t limit) {
    {
        const std::lock_guard lock{waitMutex};
        waitLimits.push_back(limit);
    }
    if (waitsLost.load()) {
        (void)::usleep(1000);
        return VK_ERROR_DEVICE_LOST;
    }
    const auto start = Clock::now();
    while (!waitsSignalled.load()) {
        const auto waited = Clock::now() - start;
        if (static_cast<std::uint64_t>(std::chrono::nanoseconds{waited}.count()) >= limit)
            return VK_TIMEOUT;
        if (waited > holdLimit) {
            overran = true;
            return VK_ERROR_DEVICE_LOST;
        }
        (void)::usleep(1000);
    }
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL fakeWaitForFences(
    VkDevice, std::uint32_t, const VkFence*, VkBool32, std::uint64_t limit) {
    return fakeWait(limit);
}

VKAPI_ATTR VkResult VKAPI_CALL fakeWaitSemaphores(
    VkDevice, const VkSemaphoreWaitInfo*, std::uint64_t limit) {
    return fakeWait(limit);
}

PFN_vkVoidFunction fakeFunction(const char* name);

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL fakeDeviceProcAddr(VkDevice, const char* name) {
    return fakeFunction(name);
}

PFN_vkVoidFunction fakeFunction(const char* name) {
#define FAKE(api, function) \
    if (std::strcmp(name, api) == 0) \
    return reinterpret_cast<PFN_vkVoidFunction>(&function)
    FAKE("vkEnumerateInstanceVersion", fakeEnumerateInstanceVersion);
    FAKE("vkEnumerateInstanceExtensionProperties", fakeInstanceExtensions);
    FAKE("vkCreateInstance", fakeCreateInstance);
    FAKE("vkEnumeratePhysicalDevices", fakePhysicalDevices);
    FAKE("vkGetPhysicalDeviceProperties", fakeProperties);
    FAKE("vkGetPhysicalDeviceProperties2", fakeProperties2);
    FAKE("vkGetPhysicalDeviceMemoryProperties", fakeMemoryProperties);
    FAKE("vkGetPhysicalDeviceMemoryProperties2", fakeMemoryProperties2);
    FAKE("vkGetPhysicalDeviceQueueFamilyProperties", fakeQueueFamilies);
    FAKE("vkGetPhysicalDeviceQueueFamilyProperties2", fakeQueueFamilies2);
    FAKE("vkEnumerateDeviceExtensionProperties", fakeDeviceExtensions);
    FAKE("vkCreateDevice", fakeCreateDevice);
    FAKE("vkGetDeviceProcAddr", fakeDeviceProcAddr);
    FAKE("vkGetDeviceQueue", fakeQueue);
    FAKE("vkGetDeviceQueue2", fakeQueue2);
    FAKE("vkAllocateMemory", fakeAllocate);
    FAKE("vkFreeMemory", fakeFree);
    FAKE("vkDeviceWaitIdle", fakeDeviceWaitIdle);
    FAKE("vkCreateFence", fakeCreateFence);
    FAKE("vkCreateSemaphore", fakeCreateSemaphore);
    FAKE("vkWaitForFences", fakeWaitForFences);
    FAKE("vkWaitSemaphores", fakeWaitSemaphores);
#undef FAKE
    /* every other command succeeds and writes nothing */
    return reinterpret_cast<PFN_vkVoidFunction>(&fakeSucceed);
}

/* What the renderer tells the host of each context's device memory. */
std::mutex accountMutex;
std::vector<std::pair<std::uint32_t, std::int64_t>> accounts;

std::uint64_t poolUsage(void*) {
    return 0;
}
bool poolReserve(void*, std::uint64_t) {
    if (reserveRefusedWhileEnding.load() && virgl_renderer_get_venus_ending_contexts() != 0)
        return false;
    return !reserveRefused.load();
}
void poolRelease(void*, std::uint64_t) {}
void poolAccount(void*, std::uint32_t context, std::int64_t delta) {
    const std::lock_guard lock{accountMutex};
    accounts.emplace_back(context, delta);
}
std::atomic<std::uint32_t> waitedFor{0};
/* how often the host has been asked to wait for room */
std::atomic<int> hostWaits{0};
/* whom the renderer told that its wait for room is over */
std::atomic<std::uint32_t> waitOverFor{0};
bool poolWait(void*, std::uint32_t context, std::uint64_t, std::uint32_t attempt) {
    waitedFor = context;
    ++hostWaits;
    if (holdHostWaits.load())
        holdCall();
    /* room is tried for once more, so that the renderer says how the wait went */
    return attempt == 0;
}
void poolWaited(void*, std::uint32_t context, bool) {
    waitOverFor = context;
}

double millisecondsSince(Clock::time_point start) {
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

template <typename Condition> [[nodiscard]] bool waitFor(Condition condition) {
    const auto deadline = Clock::now() + holdLimit;
    while (!condition()) {
        if (Clock::now() > deadline)
            return false;
        (void)::usleep(1000);
    }
    return true;
}

void createContext(std::uint32_t context) {
    static constexpr char name[] = "context-ending";
    require(virgl_renderer_context_create_with_flags(
                context, virtgpuDrmCapsetVenus, sizeof(name) - 1, name) == 0,
        "a context was not created");
}

[[nodiscard]] int createRingBlob(std::uint32_t context, std::uint32_t resource) {
    virgl_renderer_resource_create_blob_args arguments{};
    arguments.res_handle = resource;
    arguments.ctx_id = context;
    arguments.blob_mem = VIRGL_RENDERER_BLOB_MEM_HOST3D;
    arguments.blob_flags = VIRGL_RENDERER_BLOB_FLAG_USE_MAPPABLE;
    arguments.size = ringBlobBytes;
    return virgl_renderer_resource_create_blob(&arguments);
}

void submit(std::uint32_t context, Stream& stream) {
    require(virgl_renderer_submit_cmd(stream.bytes().data(), static_cast<int>(context),
                static_cast<int>(stream.size() / 4)) == 0,
        "a command was not submitted");
}

struct RingSetup {
    std::uint64_t id = ringId;
    /* none when zero */
    std::uint32_t monitorPeriodUs = 0;
};

[[nodiscard]] Stream longCommand() {
    Stream command;
    command.command(enumerateInstanceVersion);
    command.ptr(true);
    return command;
}

/* A ring of `context` in the blob `resource`, which the context may use, with
 * `command` waiting in it `commands` times; the returned mapping is the
 * caller's. */
[[nodiscard]] std::uint8_t* startRingOn(std::uint32_t context, std::uint32_t resource,
    Stream command, std::uint32_t commands = 1, RingSetup setup = {}) {
    virgl_renderer_ctx_attach_resource(static_cast<int>(context), static_cast<int>(resource));
    std::uint32_t type = 0;
    int descriptor = -1;
    require(virgl_renderer_resource_export_blob(resource, &type, &descriptor) == 0,
        "the ring's memory was not exported");
    auto* memory = static_cast<std::uint8_t*>(
        ::mmap(nullptr, ringBlobBytes, PROT_READ | PROT_WRITE, MAP_SHARED, descriptor, 0));
    require(memory != MAP_FAILED, "the ring's memory was not mapped");
    require(::close(descriptor) == 0, "the ring's descriptor did not close");

    constexpr std::size_t headOffset = 0, tailOffset = 64, statusOffset = 128, bufferOffset = 192;
    for (std::uint32_t i = 0; i < commands; ++i)
        std::memcpy(
            memory + bufferOffset + i * command.size(), command.bytes().data(), command.size());

    Stream ring;
    ring.command(createRing);
    ring.u64(setup.id);
    ring.ptr(true);
    ring.u32(1000384000); // VK_STRUCTURE_TYPE_RING_CREATE_INFO_MESA
    ring.ptr(setup.monitorPeriodUs != 0);
    if (setup.monitorPeriodUs != 0) {
        ring.u32(1000384006); // VK_STRUCTURE_TYPE_RING_MONITOR_INFO_MESA
        ring.ptr(false);
        ring.u32(setup.monitorPeriodUs);
    }
    ring.u32(0); // flags
    ring.u32(resource);
    ring.u64(0);
    ring.u64(ringBlobBytes);
    ring.u64(50'000'000); // idle timeout, ns
    ring.u64(headOffset);
    ring.u64(tailOffset);
    ring.u64(statusOffset);
    ring.u64(bufferOffset);
    ring.u64(ringBufferBytes);
    ring.u64(bufferOffset + ringBufferBytes);
    ring.u64(4);
    submit(context, ring);
    __atomic_store_n(reinterpret_cast<std::uint32_t*>(memory + tailOffset),
        commands * command.size(), __ATOMIC_SEQ_CST);
    return memory;
}

/* The same in a blob of the context's own, with the long command. */
[[nodiscard]] std::uint8_t* startRing(std::uint32_t context, std::uint32_t resource,
    std::uint32_t commands = 1, RingSetup setup = {}) {
    require(createRingBlob(context, resource) == 0, "the ring got no memory");
    return startRingOn(context, resource, longCommand(), commands, setup);
}

/* A context whose ring thread is inside the long command when this returns. */
void startCompile(std::uint32_t context, std::uint32_t resource, bool create = true,
    std::uint32_t commands = 1, RingSetup setup = {}) {
    if (create)
        createContext(context);
    const int before = commandsHeld.load();
    holdCommands = true;
    (void)startRing(context, resource, commands, setup);
    require(waitFor([&] { return commandsHeld.load() == before + 1; }),
        "the ring thread did not reach the long command");
    holdCommands = false;
}

/* Time for the renderer's own thread to reach its wait for the ring: nothing
 * outside it says when it has. */
void letTheWaitBegin() {
    (void)::usleep(100'000);
}

/* What a context that has nothing to do with the long command asks for is
 * answered while the command still runs. */
void requireOthersGoOn(const char* when, std::uint32_t context, std::uint32_t resource, int held) {
    const auto start = Clock::now();
    require(createRingBlob(bystander, resource) == 0, "another context got no resource");
    createContext(context);
    require(commandsHeld.load() == held && !overran.load(),
        "another context waited for the long command");
    std::printf("  %s: answered in %.1f ms\n", when, millisecondsSince(start));
}

[[nodiscard]] std::uint32_t ending() {
    return virgl_renderer_get_venus_ending_contexts();
}

void requireAllEnded() {
    require(virgl_renderer_wait_context_teardown(10000) == 0, "an ended context did not end");
    require(ending() == 0, "an ended context is still counted");
}

[[nodiscard]] std::vector<std::uint32_t> ringContexts() {
    std::array<virgl_venus_ring_figures, VIRGL_VENUS_RING_FIGURES_MAX> figures{};
    const std::uint32_t count =
        virgl_renderer_get_venus_ring_figures(figures.data(), figures.size());
    std::vector<std::uint32_t> contexts;
    for (std::uint32_t i = 0; i < count; ++i)
        contexts.push_back(figures[i].ctx_id);
    return contexts;
}

[[nodiscard]] int liveThreads() {
    thread_act_array_t threads = nullptr;
    mach_msg_type_number_t count = 0;
    require(task_threads(mach_task_self(), &threads, &count) == KERN_SUCCESS, "no thread list");
    for (mach_msg_type_number_t i = 0; i < count; ++i)
        (void)mach_port_deallocate(mach_task_self(), threads[i]);
    (void)vm_deallocate(
        mach_task_self(), reinterpret_cast<vm_address_t>(threads), count * sizeof(thread_act_t));
    return static_cast<int>(count);
}

[[nodiscard]] int openDescriptors() {
    int open = 0;
    for (int descriptor = 0; descriptor < 4096; ++descriptor)
        open += ::fcntl(descriptor, F_GETFD) != -1 ? 1 : 0;
    return open;
}

/* The newest fence the renderer retired, as the context and the fence. */
std::atomic<std::uint32_t> retiredContext{0};
std::atomic<std::uint64_t> retiredFence{0};

void ignoreFence(void*, std::uint32_t) {}
void recordContextFence(void*, std::uint32_t context, std::uint32_t, std::uint64_t fence) {
    retiredContext = context;
    retiredFence = fence;
}

/* A fence of the CPU timeline, which the renderer retires at once. */
void requireFenceRetired(std::uint32_t context, std::uint64_t fence) {
    require(virgl_renderer_context_create_fence(
                context, VIRGL_RENDERER_FENCE_FLAG_MERGEABLE, 0, fence) == 0,
        "a fence was not taken");
    require(waitFor([&] {
        virgl_renderer_context_poll(context);
        return retiredFence.load() == fence && retiredContext.load() == context;
    }),
        "a fence was not retired");
}

using Told = std::vector<std::pair<std::uint32_t, std::int64_t>>;

[[nodiscard]] Told told() {
    const std::lock_guard lock{accountMutex};
    return accounts;
}

/* The ids of a context's objects, which each context chooses for itself. */
constexpr std::uint64_t instance = 10, physicalDevice = 11, device = 12, allocated = 13,
                        fence = 14, semaphore = 15;

/* Returns when the context's own thread has run what was submitted to it. */
void drain(std::uint32_t context) {
    static std::uint32_t resource = 100000;
    require(createRingBlob(context, ++resource) == 0, "the context did not go on");
    virgl_renderer_resource_unref(resource);
}

/* An instance and a device in `context`, made when this returns. */
void createDeviceOf(std::uint32_t context) {
    Stream stream;
    encodeInstanceAndDevice(stream, VK_API_VERSION_1_3, instance, physicalDevice, device);
    submit(context, stream);
    drain(context);
}

[[nodiscard]] Stream allocation(std::uint32_t memoryType = 0) {
    Stream stream;
    stream.command(allocateMemory);
    stream.u64(device);
    stream.ptr(true);
    stream.u32(VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO);
    stream.u64(0);
    stream.u64(allocationBytes);
    stream.u32(memoryType);
    stream.ptr(false);
    stream.ptr(true);
    stream.u64(allocated);
    return stream;
}

/* A fence, and a timeline semaphore, to wait for. */
void createWaitables(std::uint32_t context) {
    Stream stream;
    stream.command(createFence);
    stream.u64(device);
    stream.ptr(true);
    stream.u32(VK_STRUCTURE_TYPE_FENCE_CREATE_INFO);
    stream.u64(0);
    stream.u32(0);
    stream.ptr(false);
    stream.ptr(true);
    stream.u64(fence);

    stream.command(createSemaphore);
    stream.u64(device);
    stream.ptr(true);
    stream.u32(VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO);
    stream.ptr(true);
    stream.u32(VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO);
    stream.ptr(false);
    stream.u32(VK_SEMAPHORE_TYPE_TIMELINE);
    stream.u64(0);
    stream.u32(0);
    stream.ptr(false);
    stream.ptr(true);
    stream.u64(semaphore);
    submit(context, stream);
}

[[nodiscard]] Stream fenceWait(std::uint64_t limit) {
    Stream stream;
    stream.command(waitForFences);
    stream.u64(device);
    stream.u32(1);
    stream.arraySize(1);
    stream.u64(fence);
    stream.u32(VK_TRUE);
    stream.u64(limit);
    return stream;
}

[[nodiscard]] Stream semaphoreWait(std::uint64_t limit) {
    Stream stream;
    stream.command(waitSemaphores);
    stream.u64(device);
    stream.ptr(true);
    stream.u32(VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO);
    stream.u64(0);
    stream.u32(0);
    stream.u32(1);
    stream.arraySize(1);
    stream.u64(semaphore);
    stream.arraySize(1);
    stream.u64(1);
    stream.u64(limit);
    return stream;
}

[[nodiscard]] std::vector<std::uint64_t> limitsSoFar() {
    const std::lock_guard lock{waitMutex};
    return waitLimits;
}

void forgetLimits() {
    const std::lock_guard lock{waitMutex};
    waitLimits.clear();
}

/* Whether the ring has run the `bytes` of commands it was given. */
[[nodiscard]] bool ringAt(const std::uint8_t* memory, std::uint32_t bytes) {
    return __atomic_load_n(reinterpret_cast<const std::uint32_t*>(memory), __ATOMIC_SEQ_CST) ==
        bytes;
}

[[nodiscard]] bool ringFailed(const std::uint8_t* memory) {
    constexpr std::uint32_t fatalStatus = 2; // VK_RING_STATUS_FATAL_BIT_MESA
    return (__atomic_load_n(reinterpret_cast<const std::uint32_t*>(memory + 128), __ATOMIC_SEQ_CST) &
               fatalStatus) != 0;
}

int rendererCookie = 0;
bool rendererUp = false;

void setPool() {
    virgl_renderer_device_memory_pool pool{};
    pool.limit = 1ULL << 30;
    pool.usage = &poolUsage;
    pool.reserve = &poolReserve;
    pool.release = &poolRelease;
    pool.account = &poolAccount;
    pool.wait = &poolWait;
    pool.waited = &poolWaited;
    virgl_renderer_set_device_memory_pool(&pool);
}

void startRenderer() {
    /* The callbacks outlive the renderer, which keeps their address. */
    static virgl_renderer_callbacks callbacks{};
    callbacks.version = VIRGL_RENDERER_CALLBACKS_VERSION;
    callbacks.write_fence = &ignoreFence;
    callbacks.write_context_fence = &recordContextFence;
    setPool();
    require(virgl_renderer_init(&rendererCookie,
                VIRGL_RENDERER_VENUS | VIRGL_RENDERER_RENDER_SERVER | VIRGL_RENDERER_NO_VIRGL,
                &callbacks) == 0,
        "the renderer did not start");
    rendererUp = true;
    createContext(bystander);
}

void stopRenderer() {
    virgl_renderer_cleanup(&rendererCookie);
    virgl_renderer_set_device_memory_pool(nullptr);
    rendererUp = false;
}

/* A context destroyed while its ring compiles: the others go on, its ring
 * figures name it by the client's number, and the server takes it away when
 * the command in hand is over, with nothing asked of it and without running the
 * ones that wait behind it. */
void destroyedWhileCompiling() {
    startCompile(1, 1, true, 3);
    require(ringContexts() == std::vector<std::uint32_t>{1}, "the ring names another context");
    virgl_renderer_context_destroy(1);
    letTheWaitBegin();
    requireOthersGoOn("after the destroy", 101, 101, 1);
    require(ending() == 1, "the ending context is not counted");
    const int over = commandsOver.load();
    releaseCommands();
    require(
        waitFor([] { return ending() == 0; }), "the server did not take the ended context away");
    require(commandsOver.load() == over + 1, "a command ran after the context had ended");
}

/* The number of an ending context is free at once, and what ends is the old
 * context, not the new one that has its number. */
void sameNumberWhileEnding() {
    startCompile(1, 1);
    virgl_renderer_context_destroy(1);
    letTheWaitBegin();
    createContext(1);
    require(commandsHeld.load() == 1 && !overran.load(), "the number waited for its old context");
    require(createRingBlob(1, 11) == 0, "the new context got no resource");
    requireFenceRetired(1, 1);
    startCompile(1, 12, false);
    require(commandsHeld.load() == 2, "the new context's ring did not run");
    require(ringContexts() == std::vector<std::uint32_t>{1, 1}, "a ring names another context");
    releaseCommands();
    requireAllEnded();
    require(createRingBlob(1, 13) == 0, "the old context's end took the new one");
    requireFenceRetired(1, 2);
    virgl_renderer_context_destroy(1);
    requireAllEnded();
}

/* A context that fails ends by itself, and ends again when its client
 * destroys it. */
void failedThenDestroyed() {
    Stream unknown;
    unknown.u32(0xfffff);
    unknown.u32(0);

    createContext(2);
    submit(2, unknown);
    virgl_renderer_context_destroy(2);
    createContext(2);
    require(createRingBlob(2, 21) == 0, "the failed context's number is not usable");

    /* One that fails while its ring compiles waits for the command by itself. */
    startCompile(3, 31);
    submit(3, unknown);
    letTheWaitBegin();
    requireOthersGoOn("after the failure", 101, 101, 1);
    virgl_renderer_context_destroy(3);
    letTheWaitBegin();
    createContext(3);
    requireOthersGoOn("after its destroy", 102, 102, 1);
    releaseCommands();
    requireAllEnded();
    require(createRingBlob(3, 32) == 0, "the number's new context is gone");
}

/* The ring's memory is released while the ring compiles. */
void ringMemoryReleased() {
    startCompile(1, 1);
    virgl_renderer_resource_unref(1);
    letTheWaitBegin();
    requireOthersGoOn("after the release", 101, 101, 1);
    releaseCommands();
    require(createRingBlob(1, 11) == 0, "the context did not go on after its ring");
    require(ringContexts().empty(), "the released memory's ring is still there");
}

/* A ring on another context's memory, which reaches its context as an import;
 * the server numbers the contexts otherwise than their client does. */
void ringOnImportedMemory() {
    createContext(50);
    require(createRingBlob(50, 500) == 0, "the memory was not made");
    createContext(1);
    holdCommands = true;
    (void)startRingOn(1, 500, longCommand());
    require(waitFor([] { return commandsHeld.load() == 1; }),
        "the ring thread did not reach the long command");
    holdCommands = false;
    require(ringContexts() == std::vector<std::uint32_t>{1}, "the ring names another context");
    virgl_renderer_ctx_detach_resource(1, 500);
    letTheWaitBegin();
    requireOthersGoOn("after the detach", 101, 101, 1);
    releaseCommands();
    require(createRingBlob(1, 11) == 0, "the context did not go on after its ring");
    require(ringContexts().empty(), "the detached memory's ring is still there");
}

/* The guest waits for its ring on the virtqueue. */
void guestWaitsForItsRing() {
    createContext(1);
    createDeviceOf(1);
    startCompile(1, 1, false);
    accounts.clear();
    Stream wait;
    wait.command(waitRingSeqno);
    wait.u64(ringId);
    wait.u64(16); // the long command's end
    submit(1, wait);
    Stream after = allocation();
    submit(1, after);
    letTheWaitBegin();
    requireOthersGoOn("during the guest's wait", 101, 101, 1);
    require(told().empty(), "the context did not wait for its ring");
    releaseCommands();
    require(createRingBlob(1, 11) == 0, "the waiting context did not go on");
    require(told() == Told{{1, allocationBytes}}, "what followed the wait did not run");
}

/* The guest destroys the ring that compiles. */
void guestDestroysItsRing() {
    startCompile(1, 1);
    Stream destroy;
    destroy.command(destroyRing);
    destroy.u64(ringId);
    submit(1, destroy);
    letTheWaitBegin();
    requireOthersGoOn("during the ring's destroy", 101, 101, 1);
    releaseCommands();
    require(createRingBlob(1, 11) == 0, "the context did not go on after its ring");
}

/* Contexts made, set to work and destroyed from four threads, on numbers that
 * come back at once; no thread and no descriptor is left. */
void manyRounds() {
    constexpr int threadCount = 4;
    constexpr int roundsPerThread = 50;
    std::mutex host; // the renderer's calls are one thread's at a time
    std::array<bool, 16> taken{};
    std::uint32_t resources = 1000;
    briefCommands = true;

    const auto round = [&](std::minstd_rand& random) {
        std::uint32_t context = 1;
        std::uint32_t resource = 0;
        std::uint8_t* memory = nullptr;
        {
            const std::lock_guard lock{host};
            while (taken.at(context))
                ++context;
            taken.at(context) = true;
            resource = ++resources;
            createContext(context);
            memory = startRing(context, resource);
        }
        (void)::usleep(random() % 20000);
        {
            const std::lock_guard lock{host};
            const bool resourceFirst = (random() & 1U) != 0;
            if (resourceFirst)
                virgl_renderer_resource_unref(resource);
            virgl_renderer_context_destroy(context);
            if (!resourceFirst)
                virgl_renderer_resource_unref(resource);
            taken.at(context) = false;
        }
        require(::munmap(memory, ringBlobBytes) == 0, "the ring's mapping did not go");
    };

    std::minstd_rand warmup{1};
    round(warmup);
    requireAllEnded();
    /* A joined thread can stay listed for a moment. */
    (void)::usleep(100'000);
    const int threadsBefore = liveThreads();
    const int descriptorsBefore = openDescriptors();

    std::vector<std::thread> threads;
    for (int t = 0; t < threadCount; ++t) {
        threads.emplace_back([&, t] {
            std::minstd_rand random{static_cast<unsigned>(t + 2)};
            for (int i = 0; i < roundsPerThread; ++i)
                round(random);
        });
    }
    for (std::thread& thread : threads)
        thread.join();
    requireAllEnded();
    briefCommands = false;

    (void)waitFor([&] { return liveThreads() <= threadsBefore; });
    const int threadsAfter = liveThreads();
    const int descriptorsAfter = openDescriptors();
    std::printf("  %d rounds: threads %d -> %d, descriptors %d -> %d\n",
        threadCount * roundsPerThread, threadsBefore, threadsAfter, descriptorsBefore,
        descriptorsAfter);
    require(threadsAfter <= threadsBefore, "a thread is left");
    require(descriptorsAfter == descriptorsBefore, "a descriptor is left");
}

/* The renderer ends while two contexts are ending: it ends after them. */
void rendererEndsWithContextsEnding() {
    /* what a renderer that ends with nothing ending leaves open */
    stopRenderer();
    const int descriptorsBefore = openDescriptors();
    startRenderer();
    startCompile(1, 1);
    startCompile(2, 2);
    virgl_renderer_context_destroy(1);
    virgl_renderer_context_destroy(2);
    createContext(3);
    require(ending() == 2, "the two ending contexts are not counted");
    const int over = commandsOver.load();
    std::atomic<bool> released{false};
    std::thread releaser{[&] {
        (void)::usleep(300'000);
        released = true;
        releaseCommands();
    }};
    stopRenderer();
    require(released.load() && commandsOver.load() == over + 2 && !overran.load(),
        "the renderer ended before its contexts");
    releaser.join();
    require(ending() == 0, "the ended contexts are still counted");
    require(openDescriptors() == descriptorsBefore, "the renderer left a descriptor");
}

/* However many contexts are ending, the server waits for none of them. */
void manyContextsEnding() {
    constexpr std::uint32_t contexts = 9;
    for (std::uint32_t context = 1; context <= contexts; ++context)
        startCompile(context, context);
    createContext(20); // idle
    for (std::uint32_t context = 1; context < contexts; ++context)
        virgl_renderer_context_destroy(context);
    letTheWaitBegin();
    virgl_renderer_context_destroy(20);
    requireOthersGoOn("with eight ending", 101, 101, contexts);
    virgl_renderer_context_destroy(contexts);
    requireOthersGoOn("with a ninth ending", 102, 102, contexts);
    require(waitFor([] { return ending() == contexts; }), "the ending contexts are not counted");
    releaseCommands();
    requireAllEnded();
}

/* A wait for the ended contexts waits for one that compiles, and a wait that
 * runs out leaves the server free. */
void waitForTeardown() {
    startCompile(1, 1);
    virgl_renderer_context_destroy(1);
    for (int i = 0; i < 2; ++i)
        require(virgl_renderer_wait_context_teardown(100) == ETIMEDOUT && commandsHeld.load() == 1,
            "the wait did not wait for the ending context");
    requireOthersGoOn("after two waits that ran out", 101, 101, 1);
    releaseCommands();
    require(virgl_renderer_wait_context_teardown(10000) == 0 && commandsHeld.load() == 0,
        "the ending context did not end");
    require(ending() == 0, "the ended context is still counted");
    createContext(102);
    requireFenceRetired(102, 1);

    /* an answer that comes after its wait has run out is read past */
    startCompile(2, 2);
    virgl_renderer_context_destroy(2);
    require(virgl_renderer_wait_context_teardown(100) == ETIMEDOUT, "the wait did not wait");
    releaseCommands();
    require(waitFor([] { return ending() == 0; }), "the ending context did not end");
    letTheWaitBegin();
    createContext(103);
    requireFenceRetired(103, 1);
    requireAllEnded();
}

/* A context goes through vkDeviceWaitIdle, which takes as long as its GPU work
 * does. */
void destroyedWhileTheDeviceDrains() {
    createContext(1);
    createDeviceOf(1);
    require(createRingBlob(1, 1) == 0, "the context did not go on");
    holdDeviceIdle = true;
    virgl_renderer_context_destroy(1);
    require(waitFor([] { return commandsHeld.load() == 1; }), "the device was not waited for");
    holdDeviceIdle = false;
    requireOthersGoOn("during the device's drain", 101, 101, 1);
    releaseCommands();
    requireAllEnded();
}

/* Contexts whose rings are watched by a thread that says each is alive, which
 * walks them every `periodUs`, destroyed while the first ring compiles. */
void destroyWatched(
    std::uint32_t periodUs, std::uint32_t rings, std::uint32_t rounds, std::uint32_t resource) {
    for (std::uint32_t round = 0; round < rounds; ++round, resource += rings + 1) {
        startCompile(1, resource, true, 1, {.id = ringId, .monitorPeriodUs = periodUs});
        std::vector<std::uint8_t*> idle;
        for (std::uint32_t i = 1; i < rings; ++i)
            idle.push_back(
                startRing(1, resource + i, 0, {.id = ringId + i, .monitorPeriodUs = periodUs}));
        require(createRingBlob(1, resource + rings) == 0, "a ring was not made");
        virgl_renderer_context_destroy(1);
        letTheWaitBegin();
        releaseCommands();
        requireAllEnded();
        for (std::uint32_t i = 0; i <= rings; ++i)
            virgl_renderer_resource_unref(resource + i);
        for (std::uint8_t* memory : idle)
            require(::munmap(memory, ringBlobBytes) == 0, "a ring's mapping did not go");
    }
}

/* Mesa asks for that thread, so it goes before the rings it walks: at a period
 * it may ask for, and at one that keeps it walking. */
void destroyedUnderTheMonitor() {
    destroyWatched(monitorPeriodUs, 4, 5, 1000);
    destroyWatched(1, 24, 10, 2000);
}

/* A guest's wait without a time limit ends when its ring is to stop. */
void endlessWaits() {
    createContext(1);
    createDeviceOf(1);
    createWaitables(1);
    waitsSignalled = false;
    forgetLimits();
    require(createRingBlob(1, 1) == 0 && createRingBlob(1, 2) == 0, "a ring got no memory");
    (void)startRingOn(1, 1, fenceWait(UINT64_MAX), 1, {.id = 1});
    (void)startRingOn(1, 2, semaphoreWait(UINT64_MAX), 1, {.id = 2});
    require(waitFor([] { return limitsSoFar().size() >= 2; }), "the rings did not wait");
    virgl_renderer_context_destroy(1);
    require(virgl_renderer_wait_context_teardown(5000) == 0,
        "a wait without a limit did not end with its ring");
    waitsSignalled = true;
}

/* While the context lives, a wait in a ring lasts as long as it was asked to,
 * and reaches the driver as it was asked when it is a second or less. */
void longWaits() {
    createContext(1);
    createDeviceOf(1);
    createWaitables(1);
    constexpr std::uint64_t second = 1'000'000'000;

    /* on the context's own thread, one call */
    forgetLimits();
    Stream direct = fenceWait(7 * second);
    submit(1, direct);
    require(createRingBlob(1, 1) == 0, "the context did not go on");
    require(limitsSoFar() == std::vector<std::uint64_t>{7 * second},
        "a wait on the context's thread was not one call");

    waitsSignalled = false;
    const auto run = [](std::uint32_t resource, Stream command) {
        forgetLimits();
        require(createRingBlob(1, resource) == 0, "a ring got no memory");
        std::uint8_t* memory =
            startRingOn(1, resource, command, 1, {.id = static_cast<std::uint64_t>(resource)});
        return std::pair{memory, command.size()};
    };

    auto [shortMemory, shortBytes] = run(2, fenceWait(5'000'000));
    require(waitFor([&] { return ringAt(shortMemory, shortBytes); }), "a short wait did not end");
    require(limitsSoFar() == std::vector<std::uint64_t>{5'000'000},
        "a short wait was not one call");

    const auto start = Clock::now();
    auto [timedMemory, timedBytes] = run(3, semaphoreWait(3 * second / 2));
    require(waitFor([&] { return ringAt(timedMemory, timedBytes); }), "a wait did not run out");
    require(millisecondsSince(start) >= 1500.0, "a wait ran out early");
    require(limitsSoFar() == std::vector<std::uint64_t>{second, second / 2},
        "a wait of a second and a half was not two calls");

    const auto endless = Clock::now();
    auto [longMemory, longBytes] = run(4, fenceWait(UINT64_MAX));
    (void)::usleep(2'500'000);
    require(waitFor([] { return limitsSoFar().size() >= 3; }), "an endless wait stopped asking");
    require(!ringAt(longMemory, longBytes), "an endless wait ended by itself");
    const auto limits = limitsSoFar();
    const double elapsed = millisecondsSince(endless);
    std::printf("  an endless wait of %.0f ms: %zu calls\n", elapsed, limits.size());
    require(limits == std::vector<std::uint64_t>(limits.size(), second) &&
            limits.size() <= static_cast<std::size_t>(elapsed / 1000.0) + 1,
        "an endless wait was not a call a second");
    waitsSignalled = true;
    require(waitFor([&] { return ringAt(longMemory, longBytes); }),
        "the wait did not see what it waited for");
    require(ringContexts().size() == 3, "a ring of the context's is gone");
}

/* What an ending context frees is its client's number's only until it has been
 * destroyed, and so is what it allocates. */
void memoryOfAnEndedContext() {
    const auto allocate = [&](std::uint32_t context, std::uint32_t resource) {
        createContext(context);
        createDeviceOf(context);
        Stream stream = allocation();
        submit(context, stream);
        require(createRingBlob(context, resource) == 0, "the context did not go on");
    };

    accounts.clear();
    allocate(1, 1);
    require(told() == Told{{1, allocationBytes}}, "the allocation was not told of context 1");
    startCompile(1, 2, false);
    virgl_renderer_context_destroy(1);
    createContext(1);
    require(commandsHeld.load() == 1 && !overran.load(), "the number waited for its old context");
    releaseCommands();
    requireAllEnded();
    require(told() == Told{{1, allocationBytes}, {0, -allocationBytes}},
        "the old context's memory was taken from the new one");

    /* two old contexts of one number */
    accounts.clear();
    for (std::uint32_t round = 0; round < 2; ++round) {
        allocate(6, 60 + 2 * round);
        startCompile(6, 61 + 2 * round, false);
        virgl_renderer_context_destroy(6);
    }
    createContext(6);
    releaseCommands();
    requireAllEnded();
    require(told() ==
            Told{{6, allocationBytes}, {6, allocationBytes}, {0, -allocationBytes},
                {0, -allocationBytes}},
        "an old context's memory was taken from the new one");

    /* an allocation that ends after its context was destroyed, without and with
     * a new context of its number */
    for (const bool reused : {false, true}) {
        const std::uint32_t context = reused ? 9 : 8;
        createContext(context);
        createDeviceOf(context);
        require(createRingBlob(context, 80 + context) == 0, "a ring got no memory");
        accounts.clear();
        holdAllocations = true;
        (void)startRingOn(context, 80 + context, allocation());
        require(waitFor([] { return commandsHeld.load() == 1; }), "the allocation did not start");
        holdAllocations = false;
        virgl_renderer_context_destroy(context);
        if (reused)
            createContext(context);
        releaseCommands();
        requireAllEnded();
        require(told() == Told{{0, allocationBytes}, {0, -allocationBytes}},
            "a destroyed context's allocation was told of its number");
    }

    accounts.clear();
    waitedFor = 0;
    allocationLimit = 0;
    allocate(7, 4);
    allocationLimit = INT_MAX;
    require(waitedFor.load() == 7 && waitOverFor.load() == 7 && told().empty(),
        "the wait for memory was not context 7's");

    accounts.clear();
    allocate(2, 3);
    virgl_renderer_context_destroy(2);
    requireAllEnded();
    require(told() == Told{{2, allocationBytes}, {0, -allocationBytes}},
        "the ended context's memory was not told as nobody's");
}

/* A context that holds an allocation and has been destroyed while its ring
 * compiles. */
void startEndingContext(std::uint32_t context, std::uint32_t resource) {
    createContext(context);
    createDeviceOf(context);
    Stream stream = allocation();
    submit(context, stream);
    drain(context);
    startCompile(context, resource, false);
    virgl_renderer_context_destroy(context);
}

/* The same for memory the renderer makes for the driver to import, which it
 * charges before the driver sees it. */
void hostMemoryWaitIsTheContexts() {
    externalHostMemory = true;
    reserveRefused = true;
    waitedFor = 0;
    createContext(7);
    createDeviceOf(7);
    Stream stream = allocation(1); // the type the processor sees
    submit(7, stream);
    require(createRingBlob(7, 70) == 0, "the context did not go on");
    reserveRefused = false;
    require(waitedFor.load() == 7 && waitOverFor.load() == 7,
        "the wait for host memory was not context 7's");

    /* room that an ending context holds is waited for before the host is */
    startEndingContext(8, 81);
    createContext(9);
    createDeviceOf(9);
    require(createRingBlob(9, 90) == 0, "a ring got no memory");
    waitedFor = 0;
    reserveRefusedWhileEnding = true;
    Stream imported = allocation(1);
    const std::uint32_t bytes = imported.size();
    const std::uint8_t* memory = startRingOn(9, 90, imported);
    letTheWaitBegin();
    require(waitedFor.load() == 0 && !ringAt(memory, bytes),
        "the host was asked while a context ends");
    releaseCommands();
    require(waitFor([&] { return ringAt(memory, bytes); }), "the allocation did not end");
    require(waitedFor.load() == 0, "the host was asked for room an ending context held");
    reserveRefusedWhileEnding = false;
    externalHostMemory = false;
    requireAllEnded();
}

/* A program starts again while its old context is still in a command and holds
 * its memory: the new one's allocation waits for it rather than being refused,
 * for a bounded time, and not when its own ring is to stop. */
void allocationWaitsForEndingContexts() {
    const auto startNew = [](std::uint32_t context, std::uint32_t resource) {
        createContext(context);
        createDeviceOf(context);
        require(createRingBlob(context, resource) == 0, "a ring got no memory");
        accounts.clear();
        waitedFor = 0;
        return startRingOn(context, resource, allocation());
    };
    const std::uint32_t bytes = allocation().size();
    allocationLimit = 1;

    /* on the context's own thread the host is asked at once */
    startEndingContext(6, 6);
    createContext(7);
    createDeviceOf(7);
    waitedFor = 0;
    const auto asked = Clock::now();
    Stream direct = allocation();
    submit(7, direct);
    drain(7);
    require(waitedFor.load() == 7 && ending() == 1 && millisecondsSince(asked) < 5000.0,
        "the context's thread waited for the ending one");
    releaseCommands();
    requireAllEnded();

    startEndingContext(1, 1);
    std::uint8_t* memory = startNew(2, 2);
    letTheWaitBegin();
    require(waitedFor.load() == 0 && told().empty(), "the host was asked while a context ends");
    releaseCommands();
    require(waitFor([&] { return ringAt(memory, bytes); }), "the allocation did not end");
    require(waitedFor.load() == 0, "the host was asked for memory an ending context held");
    require(told() == Told{{0, -allocationBytes}, {2, allocationBytes}},
        "the allocation that waited was not made");
    virgl_renderer_context_destroy(2);
    requireAllEnded();

    /* an old context that stays: the host is asked after the bound, which
     * outlasts the time a held command is given here */
    const auto usualHoldLimit = holdLimit;
    holdLimit = std::chrono::seconds{45};
    startEndingContext(3, 3);
    const auto start = Clock::now();
    memory = startNew(4, 4);
    require(waitFor([] { return waitedFor.load() == 4; }), "the wait had no bound");
    const double waited = millisecondsSince(start);
    std::printf("  the host was asked after %.0f ms\n", waited);
    require(waited >= 24500.0 && waited < 31000.0, "the wait's bound is not 25 seconds");

    /* and one whose ring is to stop while it waits */
    memory = startNew(5, 5);
    letTheWaitBegin();
    virgl_renderer_context_destroy(5);
    virgl_renderer_context_destroy(4);
    require(virgl_renderer_wait_context_teardown(3000) == ETIMEDOUT, "the old context ended");
    require(ending() == 1, "a ring that was to stop went on waiting");
    releaseCommands();
    requireAllEnded();
    holdLimit = usualHoldLimit;
    allocationLimit = INT_MAX;
}

/* A creation that fails after the server has made the context's worker takes
 * the worker away. */
void failedCreation() {
    const char* directory = std::getenv("TMPDIR");
    const std::string saved = directory == nullptr ? "" : directory;
    require(::setenv("VIRGL_ANON_FILE_UNLINKED", "1", 1) == 0 &&
            ::setenv("TMPDIR", "/nonexistent/context-ending", 1) == 0,
        "the environment was not set");
    static constexpr char name[] = "context-ending";
    const int result = virgl_renderer_context_create_with_flags(
        5, virtgpuDrmCapsetVenus, sizeof(name) - 1, name);
    require(::unsetenv("VIRGL_ANON_FILE_UNLINKED") == 0 &&
            (directory == nullptr ? ::unsetenv("TMPDIR")
                                  : ::setenv("TMPDIR", saved.c_str(), 1)) == 0,
        "the environment was not restored");
    require(result != 0, "a context was made without its shared memory");

    startCompile(5, 51);
    virgl_renderer_context_destroy(5);
    require(virgl_renderer_wait_context_teardown(100) == ETIMEDOUT && ending() == 1,
        "the failed creation's worker was taken for the context's");
    releaseCommands();
    requireAllEnded();
}

/* Every context, living or ending, has a worker of the server's, which has a
 * fixed number of them; one more is refused and the server goes on. */
void oneContextTooMany() {
    static constexpr char name[] = "context-ending";
    constexpr std::uint32_t first = 1000;
    std::uint32_t made = 0;
    while (made < 300 &&
        virgl_renderer_context_create_with_flags(
            first + made, virtgpuDrmCapsetVenus, sizeof(name) - 1, name) == 0)
        ++made;
    std::printf("  %u contexts beside the first\n", made);
    require(made >= 200 && made < 300, "the server's workers have no bound");
    virgl_renderer_context_destroy(first);
    requireAllEnded();
    createContext(first);
    require(createRingBlob(bystander, 1) == 0, "the server did not go on");
    for (std::uint32_t i = 0; i < made; ++i)
        virgl_renderer_context_destroy(first + i);
    requireAllEnded();
}

/* The server's thread numbers the contexts in the order of its client's
 * requests, and their own threads can make them in the other order: an older
 * context never takes a newer one's memory, nor the newer the older's. */
void contextsMadeOutOfOrder() {
    stopRenderer();
    setPool();
    const vkr_renderer_callbacks callbacks{};
    require(vkr_renderer_init(vkrRendererThreadSync | vkrRendererAsyncFenceCb, &callbacks),
        "the renderer did not start");

    vkr_renderer_open_context_key(1);
    vkr_renderer_close_context_key(1); // the client destroys the first
    vkr_renderer_open_context_key(2);
    const auto make = [](std::uint32_t key) {
        require(vkr_renderer_create_context(key, virtgpuDrmCapsetVenus, 3, "old"),
            "a context was not created");
        vkr_renderer_set_context_client_id(key, 7);
    };
    const auto allocate = [](std::uint32_t key) {
        accounts.clear();
        Stream stream;
        encodeInstanceAndDevice(stream, VK_API_VERSION_1_3, instance, physicalDevice, device);
        Stream more = allocation();
        stream.bytes().insert(stream.bytes().end(), more.bytes().begin(), more.bytes().end());
        require(vkr_renderer_submit_cmd(key, stream.bytes().data(), stream.size()),
            "a command was not submitted");
    };
    make(2);
    make(1);
    allocate(2);
    require(told() == Told{{7, allocationBytes}}, "the new context's memory is not its number's");
    allocate(1);
    require(told() == Told{{0, allocationBytes}}, "the old context's memory is its number's");
    accounts.clear();
    vkr_renderer_destroy_context(1);
    require(told() == Told{{0, -allocationBytes}}, "the old context freed its number's memory");
    accounts.clear();
    vkr_renderer_destroy_context(2);
    require(told() == Told{{7, -allocationBytes}}, "the new context's memory is not its own");
    vkr_renderer_close_context_key(2);
    vkr_renderer_fini();
    virgl_renderer_set_device_memory_pool(nullptr);
}

/* A wait on the virtqueue for the ring to have run `bytes` of its commands. */
void waitForRing(std::uint32_t context, std::uint32_t bytes) {
    Stream wait;
    wait.command(waitRingSeqno);
    wait.u64(ringId);
    wait.u64(bytes);
    submit(context, wait);
}

/* The guest waits for a ring that waits for a fence, or for a semaphore,
 * without a limit, and its program ends. */
void waitedRingInAnEndlessWait() {
    waitsSignalled = false;
    std::uint32_t context = 0;
    for (const bool semaphores : {false, true}) {
        ++context;
        createContext(context);
        createDeviceOf(context);
        createWaitables(context);
        require(createRingBlob(context, context) == 0, "a ring got no memory");
        forgetLimits();
        const Stream command = semaphores ? semaphoreWait(UINT64_MAX) : fenceWait(UINT64_MAX);
        (void)startRingOn(context, context, command);
        require(waitFor([] { return !limitsSoFar().empty(); }), "the ring did not wait");
        waitForRing(context, command.size());
        letTheWaitBegin();
        virgl_renderer_context_destroy(context);
        require(virgl_renderer_wait_context_teardown(5000) == 0,
            "a context whose ring is waited for did not end");
    }
    waitsSignalled = true;
}

/* The same while the ring's allocation is refused: the only context that is
 * ending is its own, and nobody waits for what it allocates. */
void waitedRingRefusedMemory() {
    createContext(1);
    createDeviceOf(1);
    require(createRingBlob(1, 1) == 0, "a ring got no memory");
    const Stream command = allocation();
    allocationCalls = 0;
    hostWaits = 0;
    holdAllocations = true;
    (void)startRingOn(1, 1, command);
    require(waitFor([] { return commandsHeld.load() == 1; }), "the allocation did not start");
    holdAllocations = false;
    waitForRing(1, command.size());
    letTheWaitBegin();
    allocationLimit = 0;
    virgl_renderer_context_destroy(1);
    letTheWaitBegin();
    require(ending() == 1, "the ending context is not counted");
    releaseCommands();
    require(virgl_renderer_wait_context_teardown(5000) == 0, "the context waited for itself");
    require(allocationCalls.load() == 1 && hostWaits.load() == 0,
        "memory was asked for after the context had been destroyed");
    allocationLimit = INT_MAX;
}

/* A ring that waits for an ending context's memory, as its own context is
 * destroyed, asks neither for it again nor the host for room. */
void stoppingRingAsksNothing() {
    allocationLimit = 1;
    startEndingContext(1, 1);
    createContext(2);
    createDeviceOf(2);
    require(createRingBlob(2, 2) == 0, "a ring got no memory");
    allocationCalls = 0;
    hostWaits = 0;
    (void)startRingOn(2, 2, allocation());
    require(waitFor([] { return allocationCalls.load() == 1; }), "the ring did not allocate");
    letTheWaitBegin();
    virgl_renderer_context_destroy(2);
    require(virgl_renderer_wait_context_teardown(3000) == ETIMEDOUT && ending() == 1,
        "the ring went on waiting");
    require(allocationCalls.load() == 1 && hostWaits.load() == 0,
        "a ring that was to stop asked again");
    releaseCommands();
    requireAllEnded();

    /* and one whose context is destroyed while the host makes room */
    allocationLimit = 0;
    createContext(3);
    createDeviceOf(3);
    require(createRingBlob(3, 3) == 0, "a ring got no memory");
    allocationCalls = 0;
    holdHostWaits = true;
    (void)startRingOn(3, 3, allocation());
    require(waitFor([] { return commandsHeld.load() == 1; }), "the host was not asked");
    holdHostWaits = false;
    virgl_renderer_context_destroy(3);
    letTheWaitBegin();
    releaseCommands();
    requireAllEnded();
    require(allocationCalls.load() == 1 && hostWaits.load() == 1,
        "a ring that was to stop asked again after the host's wait");
    allocationLimit = INT_MAX;
}

/* A refused allocation is tried again as soon as one of the ending contexts is
 * gone, not only once the last is. */
void allocationRetriesAsContextsEnd() {
    allocationLimit = 1;
    startEndingContext(1, 1); // holds the only allocation
    startCompile(3, 3);       // ends later, holds nothing
    virgl_renderer_context_destroy(3);
    createContext(2);
    createDeviceOf(2);
    require(createRingBlob(2, 2) == 0, "a ring got no memory");
    hostWaits = 0;
    const Stream command = allocation();
    const std::uint8_t* memory = startRingOn(2, 2, command);
    letTheWaitBegin();
    require(ending() == 2 && !ringAt(memory, command.size()), "the allocation did not wait");
    /* one more begins to end, so that as many are left as there were */
    startCompile(4, 4);
    virgl_renderer_context_destroy(4);
    require(waitFor([] { return ending() == 3; }), "the third context is not ending");
    letTheWaitBegin();
    const auto freed = Clock::now();
    releaseOldestCommand();
    require(waitFor([&] { return ringAt(memory, command.size()); }), "the allocation did not end");
    require(millisecondsSince(freed) < 3000.0 && commandsHeld.load() == 2 && hostWaits.load() == 0,
        "the allocation waited for a context that holds nothing");
    releaseCommands();
    requireAllEnded();

    /* with none ending a ring asks the host at once */
    allocationLimit = 0;
    require(createRingBlob(2, 22) == 0, "a ring got no memory");
    const auto asked = Clock::now();
    (void)startRingOn(2, 22, allocation(), 1, {.id = 22});
    require(waitFor([] { return hostWaits.load() == 2; }) && millisecondsSince(asked) < 3000.0,
        "the host was not asked at once");
    allocationLimit = INT_MAX;
}

/* Every ring of an ended context is told to stop before any is waited for,
 * whichever of them is the one that compiles. */
void everyRingIsToldToStop() {
    std::uint32_t resource = 0;
    for (const std::uint64_t compiling : {1, 2}) {
        createContext(1);
        for (const std::uint64_t id : {1, 2}) {
            ++resource;
            if (id == compiling)
                startCompile(1, resource, false, 1, {.id = id});
            else
                (void)startRing(1, resource, 0, {.id = id});
        }
        (void)::usleep(200'000);
        const int before = liveThreads();
        const auto asked = Clock::now();
        virgl_renderer_context_destroy(1);
        require(waitFor([&] { return liveThreads() < before; }) && millisecondsSince(asked) < 2000.0 &&
                commandsHeld.load() == 1,
            "an idle ring waited for the compiling one");
        releaseCommands();
        requireAllEnded();
    }
}

/* A wait that the driver ends with a lost device is over, however long it was
 * asked to last: the context fails, which its ring's status says. */
void lostDeviceEndsAnEndlessWait() {
    waitsLost = true;
    std::uint32_t context = 0;
    for (const bool semaphores : {false, true}) {
        ++context;
        createContext(context);
        createDeviceOf(context);
        createWaitables(context);
        require(createRingBlob(context, context) == 0, "a ring got no memory");
        forgetLimits();
        const std::uint8_t* memory = startRingOn(
            context, context, semaphores ? semaphoreWait(UINT64_MAX) : fenceWait(UINT64_MAX));
        require(waitFor([&] { return ringFailed(memory); }), "a lost wait did not end");
        require(limitsSoFar().size() == 1, "a lost wait was asked again");
        virgl_renderer_context_destroy(context);
        requireAllEnded();
    }
    waitsLost = false;
}

/* A second wait for the ended contexts is not answered by the end of the ones
 * the first waited for while a later one still compiles. */
void secondWaitForTheTeardown() {
    startCompile(1, 1);
    virgl_renderer_context_destroy(1);
    require(virgl_renderer_wait_context_teardown(50) == ETIMEDOUT, "the wait did not wait");
    startCompile(2, 2);
    virgl_renderer_context_destroy(2);
    releaseOldestCommand();
    require(waitFor([] { return ending() == 1; }), "the older context did not end");
    require(virgl_renderer_wait_context_teardown(200) == ETIMEDOUT && commandsHeld.load() == 1,
        "the second wait was answered by the older context's end");
    releaseCommands();
    requireAllEnded();
}

struct Case {
    const char* name;
    void (*run)();
};

constexpr Case cases[] = {
    {"destroy", &destroyedWhileCompiling},
    {"same-number", &sameNumberWhileEnding},
    {"failed", &failedThenDestroyed},
    {"ring-memory", &ringMemoryReleased},
    {"ring-wait", &guestWaitsForItsRing},
    {"ring-destroy", &guestDestroysItsRing},
    {"imported", &ringOnImportedMemory},
    {"monitor", &destroyedUnderTheMonitor},
    {"device-drain", &destroyedWhileTheDeviceDrains},
    {"endless-wait", &endlessWaits},
    {"long-waits", &longWaits},
    {"rounds", &manyRounds},
    {"server-end", &rendererEndsWithContextsEnding},
    {"many-ending", &manyContextsEnding},
    {"teardown-wait", &waitForTeardown},
    {"memory", &memoryOfAnEndedContext},
    {"host-memory", &hostMemoryWaitIsTheContexts},
    {"memory-room", &allocationWaitsForEndingContexts},
    {"order", &contextsMadeOutOfOrder},
    {"failed-creation", &failedCreation},
    {"worker-limit", &oneContextTooMany},
    {"waited-ring-wait", &waitedRingInAnEndlessWait},
    {"waited-ring-memory", &waitedRingRefusedMemory},
    {"stopping-memory", &stoppingRingAsksNothing},
    {"memory-fall", &allocationRetriesAsContextsEnd},
    {"ring-stop-all", &everyRingIsToldToStop},
    {"lost-wait", &lostDeviceEndsAnEndlessWait},
    {"second-sync", &secondWaitForTheTeardown},
};

} // namespace

extern "C" VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetInstanceProcAddr(
    VkInstance, const char* name) {
    return fakeFunction(name);
}

int main(int argc, char** argv) {
    (void)std::setvbuf(stdout, nullptr, _IOLBF, 0);
    (void)::alarm(200);
    std::vector<std::string_view> named;
    for (int i = 1; i < argc; ++i) {
        constexpr std::string_view hold = "--hold-ms=";
        const std::string_view argument{argv[i]};
        if (argument.starts_with(hold))
            holdLimit = std::chrono::milliseconds{std::atoi(argv[i] + hold.size())};
        else
            named.push_back(argument);
    }

    int ran = 0;
    for (const Case& test : cases) {
        bool wanted = named.empty();
        for (const std::string_view name : named)
            wanted = wanted || name == test.name;
        if (!wanted)
            continue;
        std::printf("%s\n", test.name);
        startRenderer();
        test.run();
        if (rendererUp)
            stopRenderer();
        require(commandsHeld.load() == 0 && !overran.load(), "a long command was left held");
        ++ran;
    }
    require(ran > 0, "no such case");
    return EXIT_SUCCESS;
}
