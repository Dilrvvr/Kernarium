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
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <mach/mach.h>
#include <mutex>
#include <random>
#include <string_view>
#include <sys/mman.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

#define VIRGL_RENDERER_UNSTABLE_APIS
extern "C" {
#include <virgl/virglrenderer.h>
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

/* How long a held command stays before it gives up and fails the test: the
 * bound of every wait for the renderer. */
std::chrono::milliseconds holdLimit{20000};

/* The long command. */
std::atomic<bool> holdCommands{false};
std::atomic<bool> briefCommands{false};
std::atomic<int> commandsHeld{0};
std::atomic<int> commandsOver{0};
std::atomic<unsigned> releases{0};
std::atomic<bool> overran{false};

void releaseCommands() {
    ++releases;
}

VKAPI_ATTR VkResult VKAPI_CALL fakeEnumerateInstanceVersion(std::uint32_t* version) {
    if (holdCommands.load()) {
        const unsigned seen = releases.load();
        ++commandsHeld;
        const auto deadline = Clock::now() + holdLimit;
        while (releases.load() == seen) {
            if (Clock::now() > deadline) {
                overran = true;
                break;
            }
            (void)::usleep(1000);
        }
        --commandsHeld;
    } else if (briefCommands.load()) {
        thread_local std::minstd_rand random{std::random_device{}()};
        (void)::usleep(random() % 20000);
    }
    ++commandsOver;
    *version = VK_API_VERSION_1_3;
    return VK_SUCCESS;
}

/* The rest of the provider serves an instance, a device and allocations. */
int fakeObjects[4];
std::atomic<bool> memoryExhausted{false};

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
}

VKAPI_ATTR void VKAPI_CALL fakeMemoryProperties(
    VkPhysicalDevice, VkPhysicalDeviceMemoryProperties* memory) {
    *memory = {};
    memory->memoryTypeCount = 1;
    memory->memoryTypes[0].propertyFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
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
    VkPhysicalDevice, const char*, std::uint32_t* count, VkExtensionProperties*) {
    *count = 0;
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
    if (memoryExhausted.load())
        return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    static std::atomic<std::uint64_t> last{0};
    *memory = reinterpret_cast<VkDeviceMemory>(++last);
    return VK_SUCCESS;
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
    return true;
}
void poolRelease(void*, std::uint64_t) {}
void poolAccount(void*, std::uint32_t context, std::int64_t delta) {
    const std::lock_guard lock{accountMutex};
    accounts.emplace_back(context, delta);
}
std::atomic<std::uint32_t> waitedFor{0};
bool poolWait(void*, std::uint32_t context, std::uint64_t, std::uint32_t) {
    waitedFor = context;
    return false;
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

/* A ring of `context` in the blob `resource`, with the long command waiting in
 * it `commands` times; the returned mapping is the caller's. */
[[nodiscard]] std::uint8_t* startRing(
    std::uint32_t context, std::uint32_t resource, std::uint32_t commands = 1) {
    require(createRingBlob(context, resource) == 0, "the ring got no memory");
    virgl_renderer_ctx_attach_resource(static_cast<int>(context), static_cast<int>(resource));
    std::uint32_t type = 0;
    int descriptor = -1;
    require(virgl_renderer_resource_export_blob(resource, &type, &descriptor) == 0,
        "the ring's memory was not exported");
    auto* memory = static_cast<std::uint8_t*>(
        ::mmap(nullptr, ringBlobBytes, PROT_READ | PROT_WRITE, MAP_SHARED, descriptor, 0));
    require(memory != MAP_FAILED, "the ring's memory was not mapped");
    require(::close(descriptor) == 0, "the ring's descriptor did not close");

    Stream command;
    command.command(enumerateInstanceVersion);
    command.ptr(true);
    constexpr std::size_t headOffset = 0, tailOffset = 64, statusOffset = 128, bufferOffset = 192;
    for (std::uint32_t i = 0; i < commands; ++i)
        std::memcpy(
            memory + bufferOffset + i * command.size(), command.bytes().data(), command.size());

    Stream ring;
    ring.command(createRing);
    ring.u64(ringId);
    ring.ptr(true);
    ring.u32(1000384000); // VK_STRUCTURE_TYPE_RING_CREATE_INFO_MESA
    ring.u64(0); // pNext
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

/* A context whose ring thread is inside the long command when this returns. */
void startCompile(
    std::uint32_t context, std::uint32_t resource, bool create = true, std::uint32_t commands = 1) {
    if (create)
        createContext(context);
    const int before = commandsHeld.load();
    holdCommands = true;
    (void)startRing(context, resource, commands);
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

int rendererCookie = 0;
bool rendererUp = false;

void startRenderer() {
    /* The callbacks outlive the renderer, which keeps their address. */
    static virgl_renderer_callbacks callbacks{};
    callbacks.version = VIRGL_RENDERER_CALLBACKS_VERSION;
    callbacks.write_fence = &ignoreFence;
    callbacks.write_context_fence = &recordContextFence;
    virgl_renderer_device_memory_pool pool{};
    pool.limit = 1ULL << 30;
    pool.usage = &poolUsage;
    pool.reserve = &poolReserve;
    pool.release = &poolRelease;
    pool.account = &poolAccount;
    pool.wait = &poolWait;
    virgl_renderer_set_device_memory_pool(&pool);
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
}

/* The guest waits for its ring on the virtqueue. */
void guestWaitsForItsRing() {
    startCompile(1, 1);
    Stream wait;
    wait.command(waitRingSeqno);
    wait.u64(ringId);
    wait.u64(16); // the long command's end
    submit(1, wait);
    letTheWaitBegin();
    requireOthersGoOn("during the guest's wait", 101, 101, 1);
    releaseCommands();
    require(createRingBlob(1, 11) == 0, "the waiting context did not go on");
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
}

/* A ninth context that still ends is waited for, as each one was before, so
 * what a client that keeps ending contexts can leave behind is bounded. */
void manyContextsEnding() {
    constexpr std::uint32_t contexts = 9;
    for (std::uint32_t context = 1; context <= contexts; ++context)
        startCompile(context, context);
    for (std::uint32_t context = 1; context < contexts; ++context)
        virgl_renderer_context_destroy(context);
    letTheWaitBegin();
    createContext(101);
    require(commandsHeld.load() == static_cast<int>(contexts) && !overran.load(),
        "eight ending contexts were waited for");
    require(ending() == contexts - 1, "the ending contexts are not counted");

    virgl_renderer_context_destroy(contexts);
    std::atomic<bool> released{false};
    std::thread releaser{[&] {
        (void)::usleep(500'000);
        released = true;
        releaseCommands();
    }};
    createContext(102);
    require(released.load(), "a ninth ending context was not waited for");
    releaser.join();
    requireAllEnded();
}

/* A wait for the ended contexts still waits for one that compiles. */
void waitForTeardown() {
    startCompile(1, 1);
    virgl_renderer_context_destroy(1);
    require(virgl_renderer_wait_context_teardown(100) == ETIMEDOUT && commandsHeld.load() == 1,
        "the wait did not wait for the ending context");
    releaseCommands();
    require(virgl_renderer_wait_context_teardown(10000) == 0 && commandsHeld.load() == 0,
        "the ending context did not end");
    require(ending() == 0, "the ended context is still counted");
}

/* What an ending context frees is its client's number's only until a new
 * context has that number. */
void memoryOfAnEndedContext() {
    constexpr std::uint64_t instance = 10, physicalDevice = 11, device = 12, memory = 13;
    const auto allocate = [&](std::uint32_t context, std::uint32_t resource) {
        createContext(context);
        Stream stream;
        encodeInstanceAndDevice(stream, VK_API_VERSION_1_3, instance, physicalDevice, device);
        stream.command(allocateMemory);
        stream.u64(device);
        stream.ptr(true);
        stream.u32(VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO);
        stream.u64(0);
        stream.u64(allocationBytes);
        stream.u32(0);
        stream.ptr(false);
        stream.ptr(true);
        stream.u64(memory);
        submit(context, stream);
        require(createRingBlob(context, resource) == 0, "the context did not go on");
    };
    const auto told = [] {
        const std::lock_guard lock{accountMutex};
        return accounts;
    };
    using Told = std::vector<std::pair<std::uint32_t, std::int64_t>>;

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

    accounts.clear();
    memoryExhausted = true;
    allocate(7, 4);
    memoryExhausted = false;
    require(waitedFor.load() == 7 && told().empty(), "the wait for memory was not context 7's");

    accounts.clear();
    allocate(2, 3);
    virgl_renderer_context_destroy(2);
    requireAllEnded();
    require(told() == Told{{2, allocationBytes}, {2, -allocationBytes}},
        "the ended context's memory was not told of it");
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
    {"rounds", &manyRounds},
    {"server-end", &rendererEndsWithContextsEnding},
    {"many-ending", &manyContextsEnding},
    {"teardown-wait", &waitForTeardown},
    {"memory", &memoryOfAnEndedContext},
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
