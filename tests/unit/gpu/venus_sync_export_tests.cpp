// SPDX-License-Identifier: GPL-2.0-or-later

// An app may ask for a semaphore or a fence of a handle type the driver does
// not offer: gamescope asks for an exportable timeline semaphore, which a
// Venus guest cannot export. The driver answers VK_ERROR_INVALID_EXTERNAL_HANDLE
// (Mesa's own code for it, though the specification lists it for the import
// commands only, so another driver is held to refusing, not to the code) and
// creates nothing. A semaphore created anyway is one the renderer refused,
// and the next command that names it ends the app; a descriptor asked of a
// semaphore or a fence that holds none overwrote the object's own state or went
// through a null function, and destroying it crashed. The commands that read,
// signal or wait on a counter end the ring when they are given a binary
// semaphore. What the driver offers is not assumed. The capability queries say
// which requests are valid, so on a host driver that offers no handle type the
// same program is its own control, and a Venus guest run adds the descriptor
// commands and the requests that only an invalid use makes. The valid uses it
// must not disturb are checked beside them: a sync file out of a binary
// semaphore or a fence, back into another and out again, an export structure
// that asks for nothing, a binary type named in the chain, a fence created
// signaled, waits on values of zero, and a timeline semaphore that is never
// exported. A Venus guest has to offer the sync file, or the run fails.
//
// The same source is the host unit test and the guest probe of
// tests/integration/gpu/run_vulkan_probe.py: build it for the guest with
//   aarch64-linux-gnu-g++ -std=c++20 -O2 -Itests/unit/gpu -Itests/unit/require
//       -o PROBE tests/unit/gpu/venus_sync_export_tests.cpp -lvulkan
// and name the result in UML_VENUS_SYNC_EXPORT_PROBE_BINARY.

#include "vulkan_draw_test.hpp"
#include "require.hpp"

#include <vulkan/vulkan_core.h>

#include <fcntl.h>
#include <poll.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace {

using uml::gpu::test::check;
using uml::gpu::test::instance_function;
using uml::gpu::test::structure;
using uml::testing::require;

constexpr std::uint64_t waitNanoseconds = 10'000'000'000;
constexpr int noDescriptor = -1;
// A value no command leaves in a descriptor it was handed.
constexpr int untouched = -2;

constexpr std::array<VkExternalSemaphoreHandleTypeFlagBits, 5> semaphoreHandles{
    VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT,
    VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_WIN32_BIT,
    VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_WIN32_KMT_BIT,
    VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_D3D12_FENCE_BIT,
    VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
};

constexpr std::array<VkExternalFenceHandleTypeFlagBits, 4> fenceHandles{
    VK_EXTERNAL_FENCE_HANDLE_TYPE_OPAQUE_FD_BIT,
    VK_EXTERNAL_FENCE_HANDLE_TYPE_OPAQUE_WIN32_BIT,
    VK_EXTERNAL_FENCE_HANDLE_TYPE_OPAQUE_WIN32_KMT_BIT,
    VK_EXTERNAL_FENCE_HANDLE_TYPE_SYNC_FD_BIT,
};

constexpr std::array<VkSemaphoreType, 2> semaphoreTypes{
    VK_SEMAPHORE_TYPE_BINARY, VK_SEMAPHORE_TYPE_TIMELINE};

// Handle types no core extension names, in both bits that sit outside the five
// of Vulkan 1.1: DRM syncobj and the highest bit.
constexpr std::array<std::uint32_t, 3> unknownHandles{0x40, 0x80, 0x80000000u};

constexpr std::uint32_t syncFileSemaphore = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;
constexpr std::uint32_t opaqueSemaphore = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT;
constexpr std::uint32_t syncFileFence = VK_EXTERNAL_FENCE_HANDLE_TYPE_SYNC_FD_BIT;
constexpr std::uint32_t opaqueFence = VK_EXTERNAL_FENCE_HANDLE_TYPE_OPAQUE_FD_BIT;

// A value of an enumeration outside its named values, which the compiler does
// not know how to cast.
template <typename Enum> Enum raw(std::uint32_t value) {
    static_assert(sizeof(Enum) == sizeof(value));
    Enum result;
    std::memcpy(&result, &value, sizeof(result));
    return result;
}

const char* typeName(VkSemaphoreType type) {
    return type == VK_SEMAPHORE_TYPE_TIMELINE ? "timeline" : "binary";
}

std::string describe(const char* what, VkSemaphoreType type, std::uint32_t handles) {
    char text[16];
    std::snprintf(text, sizeof(text), "%x", handles);
    return std::string(what) + " (" + typeName(type) + ", handle types 0x" + text + ")";
}

// A handle value no driver returns, for an output a refusal has to overwrite.
template <typename Handle> Handle poisoned() {
    return reinterpret_cast<Handle>(~std::uintptr_t{0} - 7);
}

bool descriptorOpen(int descriptor) {
    return fcntl(descriptor, F_GETFD) != -1;
}

// Whether a sync file has signaled. The value -1 stands for one that has.
bool signaled(int descriptor) {
    if (descriptor == noDescriptor)
        return true;
    pollfd entry{descriptor, POLLIN, 0};
    return poll(&entry, 1, 10'000) == 1 && (entry.revents & POLLIN) != 0;
}

// What one semaphore creation asks. A request is the chain it builds: the type
// as a number, so a value outside the enumeration can be asked, whether the
// type structure is chained for a binary semaphore too, and one export
// structure for each entry of `exports`, in that order, an empty one included.
struct SemaphoreRequest {
    std::int32_t type = VK_SEMAPHORE_TYPE_BINARY;
    bool typeStructure = false;
    std::vector<std::uint32_t> exports;
};

struct FenceRequest {
    bool signaled = false;
    std::vector<std::uint32_t> exports;
};

#define CALL(name, ...) function<PFN_vk##name>("vk" #name)(__VA_ARGS__)

class Driver {
public:
    bool venus = false;
    bool requireVenus = false;
    bool semaphoreFd = false;
    bool fenceFd = false;

    Driver() {
        auto app = structure<VkApplicationInfo>(VK_STRUCTURE_TYPE_APPLICATION_INFO);
        app.apiVersion = VK_API_VERSION_1_3;
        auto info = structure<VkInstanceCreateInfo>(VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO);
        info.pApplicationInfo = &app;
        check(instance_function<PFN_vkCreateInstance>(nullptr, "vkCreateInstance")(
                  &info, nullptr, &instance_),
            "create instance");
        std::uint32_t count = 1;
        const VkResult enumerated = instance_function<PFN_vkEnumeratePhysicalDevices>(
            instance_, "vkEnumeratePhysicalDevices")(instance_, &count, &physical_);
        require(enumerated == VK_SUCCESS || enumerated == VK_INCOMPLETE, "physical device");
        require(count == 1, "no physical device");

        auto driver = structure<VkPhysicalDeviceDriverProperties>(
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES);
        auto properties =
            structure<VkPhysicalDeviceProperties2>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2);
        properties.pNext = &driver;
        instance_function<PFN_vkGetPhysicalDeviceProperties2>(
            instance_, "vkGetPhysicalDeviceProperties2")(physical_, &properties);
        venus = driver.driverID == VK_DRIVER_ID_MESA_VENUS;
        const char* asked = std::getenv("UML_VULKAN_REQUIRE_VENUS");
        requireVenus = asked != nullptr && std::string_view(asked) == "1";
        if (requireVenus) {
            require(venus, "guest probe did not select the Venus driver");
            std::puts("UML_VULKAN_PROBE_DEVICE: Venus");
            std::fflush(stdout);
        }

        createDevice();
    }

    Driver(const Driver&) = delete;
    Driver& operator=(const Driver&) = delete;

    ~Driver() {
        if (device_ == VK_NULL_HANDLE)
            return;
        CALL(DeviceWaitIdle, device_);
        for (const VkSemaphore semaphore : semaphores_)
            CALL(DestroySemaphore, device_, semaphore, nullptr);
        for (const VkFence fence : fences_)
            CALL(DestroyFence, device_, fence, nullptr);
        CALL(DestroyDevice, device_, nullptr);
        instance_function<PFN_vkDestroyInstance>(instance_, "vkDestroyInstance")(
            instance_, nullptr);
    }

    bool semaphoreExportable(std::int32_t type, std::uint32_t handle) const {
        auto typeInfo =
            structure<VkSemaphoreTypeCreateInfo>(VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO);
        typeInfo.semaphoreType = static_cast<VkSemaphoreType>(type);
        auto info = structure<VkPhysicalDeviceExternalSemaphoreInfo>(
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_SEMAPHORE_INFO);
        info.pNext = &typeInfo;
        info.handleType = raw<VkExternalSemaphoreHandleTypeFlagBits>(handle);
        auto properties = structure<VkExternalSemaphoreProperties>(
            VK_STRUCTURE_TYPE_EXTERNAL_SEMAPHORE_PROPERTIES);
        instance_function<PFN_vkGetPhysicalDeviceExternalSemaphoreProperties>(instance_,
            "vkGetPhysicalDeviceExternalSemaphoreProperties")(physical_, &info, &properties);
        return (properties.externalSemaphoreFeatures &
                   VK_EXTERNAL_SEMAPHORE_FEATURE_EXPORTABLE_BIT) != 0;
    }

    bool fenceExportable(std::uint32_t handle) const {
        auto info = structure<VkPhysicalDeviceExternalFenceInfo>(
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_FENCE_INFO);
        info.handleType = raw<VkExternalFenceHandleTypeFlagBits>(handle);
        auto properties =
            structure<VkExternalFenceProperties>(VK_STRUCTURE_TYPE_EXTERNAL_FENCE_PROPERTIES);
        instance_function<PFN_vkGetPhysicalDeviceExternalFenceProperties>(
            instance_, "vkGetPhysicalDeviceExternalFenceProperties")(physical_, &info, &properties);
        return (properties.externalFenceFeatures & VK_EXTERNAL_FENCE_FEATURE_EXPORTABLE_BIT) != 0;
    }

    // The semaphore starts as a handle no driver returns, so a refusal that
    // leaves it alone shows; a made semaphore is destroyed with the device
    // unless the test destroys it first.
    VkResult createSemaphore(const SemaphoreRequest& request, VkSemaphore& semaphore) {
        auto typeInfo =
            structure<VkSemaphoreTypeCreateInfo>(VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO);
        typeInfo.semaphoreType = static_cast<VkSemaphoreType>(request.type);
        std::vector<VkExportSemaphoreCreateInfo> exports;
        exports.reserve(request.exports.size());
        for (const std::uint32_t handles : request.exports) {
            auto& exportInfo = exports.emplace_back(structure<VkExportSemaphoreCreateInfo>(
                VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO));
            exportInfo.handleTypes = handles;
        }
        const void* chain = nullptr;
        for (auto it = exports.rbegin(); it != exports.rend(); ++it) {
            it->pNext = chain;
            chain = &*it;
        }
        if (request.typeStructure) {
            typeInfo.pNext = chain;
            chain = &typeInfo;
        }
        auto info = structure<VkSemaphoreCreateInfo>(VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO);
        info.pNext = chain;
        semaphore = poisoned<VkSemaphore>();
        const VkResult result = CALL(CreateSemaphore, device_, &info, nullptr, &semaphore);
        if (result == VK_SUCCESS)
            semaphores_.insert(semaphore);
        return result;
    }

    VkResult createSemaphore(VkSemaphoreType type, std::uint32_t handles, VkSemaphore& semaphore) {
        SemaphoreRequest request;
        request.type = type;
        request.typeStructure = type == VK_SEMAPHORE_TYPE_TIMELINE;
        if (handles != 0)
            request.exports.push_back(handles);
        return createSemaphore(request, semaphore);
    }

    VkSemaphore semaphore(VkSemaphoreType type, std::uint32_t handles = 0) {
        VkSemaphore made = VK_NULL_HANDLE;
        require(createSemaphore(type, handles, made) == VK_SUCCESS,
            describe("create semaphore", type, handles));
        return made;
    }

    void destroy(VkSemaphore semaphore) {
        semaphores_.erase(semaphore);
        CALL(DestroySemaphore, device_, semaphore, nullptr);
    }

    VkResult createFence(const FenceRequest& request, VkFence& fence) {
        std::vector<VkExportFenceCreateInfo> exports;
        exports.reserve(request.exports.size());
        for (const std::uint32_t handles : request.exports) {
            auto& exportInfo = exports.emplace_back(
                structure<VkExportFenceCreateInfo>(VK_STRUCTURE_TYPE_EXPORT_FENCE_CREATE_INFO));
            exportInfo.handleTypes = handles;
        }
        const void* chain = nullptr;
        for (auto it = exports.rbegin(); it != exports.rend(); ++it) {
            it->pNext = chain;
            chain = &*it;
        }
        auto info = structure<VkFenceCreateInfo>(VK_STRUCTURE_TYPE_FENCE_CREATE_INFO);
        info.pNext = chain;
        if (request.signaled)
            info.flags = VK_FENCE_CREATE_SIGNALED_BIT;
        fence = poisoned<VkFence>();
        const VkResult result = CALL(CreateFence, device_, &info, nullptr, &fence);
        if (result == VK_SUCCESS)
            fences_.insert(fence);
        return result;
    }

    VkResult createFence(std::uint32_t handles, VkFence& fence) {
        FenceRequest request;
        if (handles != 0)
            request.exports.push_back(handles);
        return createFence(request, fence);
    }

    VkFence fence(std::uint32_t handles = 0, bool signaled = false) {
        FenceRequest request;
        request.signaled = signaled;
        if (handles != 0)
            request.exports.push_back(handles);
        VkFence made = VK_NULL_HANDLE;
        require(createFence(request, made) == VK_SUCCESS, "create fence");
        return made;
    }

    void destroy(VkFence fence) {
        fences_.erase(fence);
        CALL(DestroyFence, device_, fence, nullptr);
    }

    // An empty batch: it waits on and signals binary semaphores, and signals a
    // fence, with nothing to run in between.
    void submit(std::span<const VkSemaphore> wait, std::span<const VkSemaphore> signal,
        VkFence fence = VK_NULL_HANDLE) {
        const std::vector<VkPipelineStageFlags> stages(
            wait.size(), VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
        auto info = structure<VkSubmitInfo>(VK_STRUCTURE_TYPE_SUBMIT_INFO);
        info.waitSemaphoreCount = static_cast<std::uint32_t>(wait.size());
        info.pWaitSemaphores = wait.data();
        info.pWaitDstStageMask = stages.data();
        info.signalSemaphoreCount = static_cast<std::uint32_t>(signal.size());
        info.pSignalSemaphores = signal.data();
        check(CALL(QueueSubmit, queue_, 1, &info, fence), "vkQueueSubmit");
    }

    void waitFence(VkFence fence) {
        check(CALL(WaitForFences, device_, 1, &fence, VK_TRUE, waitNanoseconds), "vkWaitForFences");
    }

    VkResult getSemaphoreFd(VkSemaphore semaphore, std::uint32_t handle, int& descriptor) {
        auto info = structure<VkSemaphoreGetFdInfoKHR>(VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR);
        info.semaphore = semaphore;
        info.handleType = raw<VkExternalSemaphoreHandleTypeFlagBits>(handle);
        descriptor = untouched;
        return CALL(GetSemaphoreFdKHR, device_, &info, &descriptor);
    }

    VkResult importSemaphoreFd(VkSemaphore semaphore, std::uint32_t handle, int descriptor) {
        auto info =
            structure<VkImportSemaphoreFdInfoKHR>(VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_FD_INFO_KHR);
        info.semaphore = semaphore;
        info.flags = VK_SEMAPHORE_IMPORT_TEMPORARY_BIT;
        info.handleType = raw<VkExternalSemaphoreHandleTypeFlagBits>(handle);
        info.fd = descriptor;
        return CALL(ImportSemaphoreFdKHR, device_, &info);
    }

    VkResult getFenceFd(VkFence fence, std::uint32_t handle, int& descriptor) {
        auto info = structure<VkFenceGetFdInfoKHR>(VK_STRUCTURE_TYPE_FENCE_GET_FD_INFO_KHR);
        info.fence = fence;
        info.handleType = raw<VkExternalFenceHandleTypeFlagBits>(handle);
        descriptor = untouched;
        return CALL(GetFenceFdKHR, device_, &info, &descriptor);
    }

    VkResult importFenceFd(VkFence fence, std::uint32_t handle, int descriptor) {
        auto info = structure<VkImportFenceFdInfoKHR>(VK_STRUCTURE_TYPE_IMPORT_FENCE_FD_INFO_KHR);
        info.fence = fence;
        info.flags = VK_FENCE_IMPORT_TEMPORARY_BIT;
        info.handleType = raw<VkExternalFenceHandleTypeFlagBits>(handle);
        info.fd = descriptor;
        return CALL(ImportFenceFdKHR, device_, &info);
    }

    VkResult fenceStatus(VkFence fence) {
        return CALL(GetFenceStatus, device_, fence);
    }

    VkResult signalSemaphore(VkSemaphore semaphore, std::uint64_t value) {
        auto info = structure<VkSemaphoreSignalInfo>(VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO);
        info.semaphore = semaphore;
        info.value = value;
        return CALL(SignalSemaphore, device_, &info);
    }

    VkResult counterValue(VkSemaphore semaphore, std::uint64_t& value) {
        value = 0;
        return CALL(GetSemaphoreCounterValue, device_, semaphore, &value);
    }

    VkResult waitSemaphores(
        std::span<const VkSemaphore> semaphores, std::span<const std::uint64_t> values, bool any) {
        auto info = structure<VkSemaphoreWaitInfo>(VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO);
        info.flags = any ? VK_SEMAPHORE_WAIT_ANY_BIT : 0;
        info.semaphoreCount = static_cast<std::uint32_t>(semaphores.size());
        info.pSemaphores = semaphores.data();
        info.pValues = values.data();
        return CALL(WaitSemaphores, device_, &info, waitNanoseconds);
    }

    // A timeline semaphore is signaled from the host, waited on by a batch that
    // signals it again, and read back: the commands a refused request left no
    // trace in still work, and the host side of the ring is still alive.
    void usable() {
        const VkSemaphore timeline = semaphore(VK_SEMAPHORE_TYPE_TIMELINE);
        auto signal = structure<VkSemaphoreSignalInfo>(VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO);
        signal.semaphore = timeline;
        signal.value = 1;
        check(CALL(SignalSemaphore, device_, &signal), "vkSignalSemaphore");

        std::uint64_t value = 0;
        check(CALL(GetSemaphoreCounterValue, device_, timeline, &value),
            "vkGetSemaphoreCounterValue");
        require(value == 1, "timeline semaphore did not hold the value signaled");

        const std::uint64_t waitValue = 1;
        const std::uint64_t signalValue = 2;
        auto values = structure<VkTimelineSemaphoreSubmitInfo>(
            VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO);
        values.waitSemaphoreValueCount = 1;
        values.pWaitSemaphoreValues = &waitValue;
        values.signalSemaphoreValueCount = 1;
        values.pSignalSemaphoreValues = &signalValue;
        const VkPipelineStageFlags stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        auto info = structure<VkSubmitInfo>(VK_STRUCTURE_TYPE_SUBMIT_INFO);
        info.pNext = &values;
        info.waitSemaphoreCount = 1;
        info.pWaitSemaphores = &timeline;
        info.pWaitDstStageMask = &stage;
        info.signalSemaphoreCount = 1;
        info.pSignalSemaphores = &timeline;
        check(CALL(QueueSubmit, queue_, 1, &info, VK_NULL_HANDLE), "vkQueueSubmit");

        auto wait = structure<VkSemaphoreWaitInfo>(VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO);
        wait.semaphoreCount = 1;
        wait.pSemaphores = &timeline;
        wait.pValues = &signalValue;
        check(CALL(WaitSemaphores, device_, &wait, waitNanoseconds), "vkWaitSemaphores");
        destroy(timeline);
    }

private:
    VkInstance instance_{};
    VkPhysicalDevice physical_{};
    VkDevice device_{};
    VkQueue queue_{};
    PFN_vkGetDeviceProcAddr getDevice_{};
    std::set<VkSemaphore> semaphores_;
    std::set<VkFence> fences_;

    template <typename T> T function(const char* name) const {
        const auto result = reinterpret_cast<T>(getDevice_(device_, name));
        require(result != nullptr, name);
        return result;
    }

    void createDevice() {
        auto timeline = structure<VkPhysicalDeviceTimelineSemaphoreFeatures>(
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES);
        auto features =
            structure<VkPhysicalDeviceFeatures2>(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2);
        features.pNext = &timeline;
        instance_function<PFN_vkGetPhysicalDeviceFeatures2>(
            instance_, "vkGetPhysicalDeviceFeatures2")(physical_, &features);
        require(timeline.timelineSemaphore == VK_TRUE, "no timeline semaphores");

        std::uint32_t extensionCount = 0;
        const auto enumerate = instance_function<PFN_vkEnumerateDeviceExtensionProperties>(
            instance_, "vkEnumerateDeviceExtensionProperties");
        check(enumerate(physical_, nullptr, &extensionCount, nullptr), "device extensions");
        std::vector<VkExtensionProperties> available(extensionCount);
        check(
            enumerate(physical_, nullptr, &extensionCount, available.data()), "device extensions");
        std::vector<const char*> enabled;
        for (const auto& extension : available) {
            if (std::strcmp(extension.extensionName, VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME) ==
                0) {
                semaphoreFd = true;
                enabled.push_back(VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME);
            }
            if (std::strcmp(extension.extensionName, VK_KHR_EXTERNAL_FENCE_FD_EXTENSION_NAME) ==
                0) {
                fenceFd = true;
                enabled.push_back(VK_KHR_EXTERNAL_FENCE_FD_EXTENSION_NAME);
            }
        }

        const float priority = 1.0f;
        auto queueInfo =
            structure<VkDeviceQueueCreateInfo>(VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO);
        queueInfo.queueFamilyIndex = 0;
        queueInfo.queueCount = 1;
        queueInfo.pQueuePriorities = &priority;
        auto info = structure<VkDeviceCreateInfo>(VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO);
        info.pNext = &features;
        info.queueCreateInfoCount = 1;
        info.pQueueCreateInfos = &queueInfo;
        info.enabledExtensionCount = static_cast<std::uint32_t>(enabled.size());
        info.ppEnabledExtensionNames = enabled.data();
        check(instance_function<PFN_vkCreateDevice>(instance_, "vkCreateDevice")(
                  physical_, &info, nullptr, &device_),
            "create device");
        getDevice_ = instance_function<PFN_vkGetDeviceProcAddr>(instance_, "vkGetDeviceProcAddr");
        CALL(GetDeviceQueue, device_, 0, 0, &queue_);
    }
};

#undef CALL

// The Venus driver answers VK_ERROR_INVALID_EXTERNAL_HANDLE, which is the code
// the common runtime of Mesa gives for the same requests; the specification
// lists it for the import commands only. Another driver is held to refusing.
bool refusal(const Driver& driver, VkResult result) {
    return driver.venus ? result == VK_ERROR_INVALID_EXTERNAL_HANDLE : result < VK_SUCCESS;
}

// Every handle type the driver does not report as exportable is refused at
// creation, for both semaphore types and for fences, alone and next to one it
// does offer; every one it does report is made. Returns the requests tried.
unsigned creation(Driver& driver) {
    unsigned requests = 0;
    for (const VkSemaphoreType type : semaphoreTypes) {
        std::uint32_t offered = 0;
        for (const auto handle : semaphoreHandles) {
            if (driver.semaphoreExportable(type, handle))
                offered |= handle;
        }
        for (const auto handle : semaphoreHandles) {
            VkSemaphore made = VK_NULL_HANDLE;
            const VkResult result = driver.createSemaphore(type, handle, made);
            if ((offered & handle) != 0) {
                require(result == VK_SUCCESS,
                    describe("an offered handle type was refused", type, handle));
                driver.destroy(made);
            } else {
                require(refusal(driver, result),
                    describe("an unoffered handle type was not refused", type, handle));
                if (driver.venus)
                    require(made == VK_NULL_HANDLE, "a refused semaphore left a handle behind");
            }
            ++requests;
            // With one type offered, a request for it and another is refused.
            if (offered != 0 && (offered & handle) == 0) {
                const VkResult both = driver.createSemaphore(type, offered | handle, made);
                require(refusal(driver, both),
                    describe("an unoffered handle type beside an offered one was not refused", type,
                        offered | handle));
                if (driver.venus)
                    require(made == VK_NULL_HANDLE, "a refused semaphore left a handle behind");
                ++requests;
            }
        }
        // No export request is no refusal.
        driver.destroy(driver.semaphore(type));
    }

    std::uint32_t offeredFences = 0;
    for (const auto handle : fenceHandles) {
        if (driver.fenceExportable(handle))
            offeredFences |= handle;
    }
    for (const auto handle : fenceHandles) {
        VkFence made = VK_NULL_HANDLE;
        const VkResult result = driver.createFence(handle, made);
        if ((offeredFences & handle) != 0) {
            require(result == VK_SUCCESS, "an offered fence handle type was refused");
            driver.destroy(made);
        } else {
            require(refusal(driver, result), "an unoffered fence handle type was not refused");
            if (driver.venus)
                require(made == VK_NULL_HANDLE, "a refused fence left a handle behind");
        }
        ++requests;
        if (offeredFences != 0 && (offeredFences & handle) == 0) {
            const VkResult both = driver.createFence(offeredFences | handle, made);
            require(refusal(driver, both),
                "an unoffered fence handle type beside an offered one was not refused");
            if (driver.venus)
                require(made == VK_NULL_HANDLE, "a refused fence left a handle behind");
            ++requests;
        }
    }
    driver.destroy(driver.fence());

    // What follows the refusals is as usable as if they had not happened.
    driver.usable();
    return requests;
}

// Requests that are valid and must be served whatever the driver offers: an
// export structure that asks for nothing, a binary type that is named, and a
// fence that starts signaled.
unsigned validForms(Driver& driver) {
    unsigned requests = 0;
    for (const VkSemaphoreType type : semaphoreTypes) {
        SemaphoreRequest request;
        request.type = type;
        request.typeStructure = true;
        VkSemaphore made = VK_NULL_HANDLE;
        require(driver.createSemaphore(request, made) == VK_SUCCESS,
            describe("a semaphore that names its type was refused", type, 0));
        driver.destroy(made);
        request.exports = {0};
        require(driver.createSemaphore(request, made) == VK_SUCCESS,
            describe("an export of no handle type was refused", type, 0));
        driver.destroy(made);
        request.exports = {0, 0};
        require(driver.createSemaphore(request, made) == VK_SUCCESS,
            describe("two exports of no handle type were refused", type, 0));
        driver.destroy(made);
        requests += 3;
    }

    // The type that is named, with the sync file the driver offers.
    if (driver.semaphoreExportable(VK_SEMAPHORE_TYPE_BINARY, syncFileSemaphore)) {
        SemaphoreRequest request;
        request.typeStructure = true;
        request.exports = {syncFileSemaphore};
        VkSemaphore made = VK_NULL_HANDLE;
        require(driver.createSemaphore(request, made) == VK_SUCCESS,
            "a binary semaphore that names its type was refused a sync file");
        driver.destroy(made);
        ++requests;
    }

    FenceRequest empty;
    empty.exports = {0};
    VkFence made = VK_NULL_HANDLE;
    require(driver.createFence(empty, made) == VK_SUCCESS, "an export of no fence handle type");
    driver.destroy(made);
    ++requests;

    // A fence created signaled is signaled, with or without a sync file.
    const VkFence signaledFence = driver.fence(0, true);
    require(driver.fenceStatus(signaledFence) == VK_SUCCESS, "a fence created signaled");
    driver.destroy(signaledFence);
    if (driver.fenceExportable(syncFileFence)) {
        const VkFence exported = driver.fence(syncFileFence, true);
        require(driver.fenceStatus(exported) == VK_SUCCESS,
            "a fence created signaled and for a sync file");
        driver.destroy(exported);
        ++requests;
    }
    ++requests;
    driver.usable();
    return requests;
}

// The requests that only an invalid use makes, which the Venus driver refuses
// before anything is made and which its capability query agrees with: a type
// no extension names, several types at once, a semaphore type that is neither
// binary nor timeline, and export structures that ask together what one of
// them would not.
unsigned creationEdges(Driver& driver) {
    unsigned requests = 0;
    const auto semaphoreRefused = [&](const SemaphoreRequest& request, const char* what) {
        VkSemaphore made = VK_NULL_HANDLE;
        const VkResult result = driver.createSemaphore(request, made);
        require(result < VK_SUCCESS, what);
        require(made == VK_NULL_HANDLE, "a refused semaphore left a handle behind");
        ++requests;
    };
    const auto fenceRefused = [&](const FenceRequest& request, const char* what) {
        VkFence made = VK_NULL_HANDLE;
        const VkResult result = driver.createFence(request, made);
        require(result == VK_ERROR_INVALID_EXTERNAL_HANDLE, what);
        require(made == VK_NULL_HANDLE, "a refused fence left a handle behind");
        ++requests;
    };

    std::vector<std::uint32_t> semaphoreRequests{syncFileSemaphore | opaqueSemaphore,
        syncFileSemaphore | opaqueSemaphore | VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_D3D12_FENCE_BIT};
    std::vector<std::uint32_t> fenceRequests{syncFileFence | opaqueFence};
    for (const std::uint32_t unknown : unknownHandles) {
        semaphoreRequests.push_back(unknown);
        semaphoreRequests.push_back(syncFileSemaphore | unknown);
        fenceRequests.push_back(unknown);
        fenceRequests.push_back(syncFileFence | unknown);
    }
    for (const VkSemaphoreType type : semaphoreTypes) {
        for (const std::uint32_t handles : semaphoreRequests) {
            SemaphoreRequest request;
            request.type = type;
            request.typeStructure = type == VK_SEMAPHORE_TYPE_TIMELINE;
            request.exports = {handles};
            VkSemaphore made = VK_NULL_HANDLE;
            const VkResult result = driver.createSemaphore(request, made);
            require(result == VK_ERROR_INVALID_EXTERNAL_HANDLE,
                describe(
                    "a request for handle types that are not offered was served", type, handles));
            require(made == VK_NULL_HANDLE, "a refused semaphore left a handle behind");
            // The capability query says the same.
            require(!driver.semaphoreExportable(type, handles),
                describe("the query offered what creation refused", type, handles));
            ++requests;
        }
    }
    for (const std::uint32_t handles : fenceRequests) {
        FenceRequest request;
        request.exports = {handles};
        fenceRefused(request, "a request for fence handle types that are not offered was served");
        require(!driver.fenceExportable(handles), "the query offered what creation refused");
    }

    // A semaphore type that is neither binary nor timeline is made as neither.
    for (const std::int32_t type : {2, -1}) {
        SemaphoreRequest request;
        request.type = type;
        request.typeStructure = true;
        semaphoreRefused(request, "a semaphore of a type no one defined was made");
        request.exports = {syncFileSemaphore};
        semaphoreRefused(request, "a semaphore of a type no one defined was made for a sync file");
        require(!driver.semaphoreExportable(type, syncFileSemaphore),
            "the query offered a sync file for a semaphore type no one defined");
    }

    // The renderer reads every export structure of the chain, and so does the
    // driver: an empty one first does not hide one that asks for more.
    for (const VkSemaphoreType type : semaphoreTypes) {
        for (const auto& exports : std::vector<std::vector<std::uint32_t>>{{0, opaqueSemaphore},
                 {opaqueSemaphore, 0}, {syncFileSemaphore, opaqueSemaphore},
                 {opaqueSemaphore, syncFileSemaphore}, {0, 0, opaqueSemaphore}, {0, 0x80000000u}}) {
            SemaphoreRequest request;
            request.type = type;
            request.typeStructure = type == VK_SEMAPHORE_TYPE_TIMELINE;
            request.exports = exports;
            semaphoreRefused(request, "export structures that ask together were served");
        }
    }
    for (const auto& exports : std::vector<std::vector<std::uint32_t>>{{0, opaqueFence},
             {opaqueFence, 0}, {syncFileFence, opaqueFence}, {opaqueFence, syncFileFence},
             {0, 0, opaqueFence}, {0, 0x80000000u}}) {
        FenceRequest request;
        request.exports = exports;
        fenceRefused(request, "fence export structures that ask together were served");
    }
    // A sync file for a timeline semaphore is refused whatever else is chained.
    {
        SemaphoreRequest request;
        request.type = VK_SEMAPHORE_TYPE_TIMELINE;
        request.typeStructure = true;
        request.exports = {0, syncFileSemaphore};
        semaphoreRefused(request, "a timeline semaphore was made for a sync file");
        request.exports = {syncFileSemaphore, syncFileSemaphore};
        semaphoreRefused(request, "a timeline semaphore was made for a sync file");
    }

    // The same structures that ask for what is offered are served, and the
    // semaphore or fence made is one a sync file can be taken from.
    if (driver.semaphoreExportable(VK_SEMAPHORE_TYPE_BINARY, syncFileSemaphore)) {
        for (const auto& exports : std::vector<std::vector<std::uint32_t>>{{0, syncFileSemaphore},
                 {syncFileSemaphore, 0}, {syncFileSemaphore, syncFileSemaphore}}) {
            SemaphoreRequest request;
            request.exports = exports;
            const VkSemaphore made = [&] {
                VkSemaphore handle = VK_NULL_HANDLE;
                require(driver.createSemaphore(request, handle) == VK_SUCCESS,
                    "export structures of an offered handle type were refused");
                return handle;
            }();
            driver.submit({}, std::span<const VkSemaphore>(&made, 1));
            int syncFile = untouched;
            check(driver.getSemaphoreFd(made, syncFileSemaphore, syncFile),
                "a sync file of a semaphore whose export structures ask together");
            require(signaled(syncFile), "the sync file did not signal");
            if (syncFile >= 0)
                close(syncFile);
            driver.destroy(made);
            ++requests;
        }
    }
    if (driver.fenceExportable(syncFileFence)) {
        for (const auto& exports : std::vector<std::vector<std::uint32_t>>{
                 {0, syncFileFence}, {syncFileFence, 0}, {syncFileFence, syncFileFence}}) {
            FenceRequest request;
            request.exports = exports;
            VkFence made = VK_NULL_HANDLE;
            require(driver.createFence(request, made) == VK_SUCCESS,
                "fence export structures of an offered handle type were refused");
            driver.submit({}, {}, made);
            int syncFile = untouched;
            check(driver.getFenceFd(made, syncFileFence, syncFile),
                "a sync file of a fence whose export structures ask together");
            require(signaled(syncFile), "the sync file did not signal");
            if (syncFile >= 0)
                close(syncFile);
            driver.destroy(made);
            ++requests;
        }
    }

    // Asked as a type to export, nothing and several at once have no answer.
    require(!driver.semaphoreExportable(VK_SEMAPHORE_TYPE_BINARY, 0),
        "the query offered no handle type");
    require(
        !driver.semaphoreExportable(VK_SEMAPHORE_TYPE_BINARY, syncFileSemaphore | opaqueSemaphore),
        "the query offered two handle types at once");
    require(!driver.fenceExportable(0), "the query offered no fence handle type");
    require(!driver.fenceExportable(syncFileFence | opaqueFence),
        "the query offered two fence handle types at once");
    driver.usable();
    return requests;
}

// A sync file out of a semaphore that has signaled, which a descriptor test
// takes ownership of.
int syncFileOfSemaphore(Driver& driver) {
    const VkSemaphore source = driver.semaphore(VK_SEMAPHORE_TYPE_BINARY, syncFileSemaphore);
    driver.submit({}, std::span<const VkSemaphore>(&source, 1));
    int syncFile = untouched;
    check(driver.getSemaphoreFd(source, syncFileSemaphore, syncFile), "vkGetSemaphoreFdKHR");
    require(syncFile >= noDescriptor, "no sync file, nor the value for a signaled one");
    driver.destroy(source);
    return syncFile;
}

int syncFileOfFence(Driver& driver) {
    const VkFence source = driver.fence(syncFileFence);
    driver.submit({}, {}, source);
    int syncFile = untouched;
    check(driver.getFenceFd(source, syncFileFence, syncFile), "vkGetFenceFdKHR");
    require(syncFile >= noDescriptor, "no sync file, nor the value for a signaled one");
    driver.destroy(source);
    return syncFile;
}

// A descriptor asked of a semaphore the driver gave none to, or in a handle
// type it does not offer, is an error that leaves no descriptor behind, and the
// semaphore is as it was. What a driver does with such a request is its own: a
// host driver may wait for a signal that never comes, so only the Venus guest
// driver, whose answer this is, is asked. The sync file round trip that follows
// is valid use and runs wherever sync files are offered.
unsigned semaphoreCommands(Driver& driver) {
    unsigned commands = 0;
    if (driver.venus) {
        for (const VkSemaphoreType type : semaphoreTypes) {
            // One made without an export request has no sync file to give.
            const VkSemaphore plain = driver.semaphore(type);
            for (const std::uint32_t handle : {syncFileSemaphore, opaqueSemaphore}) {
                int descriptor = untouched;
                require(driver.getSemaphoreFd(plain, handle, descriptor) ==
                        VK_ERROR_INVALID_EXTERNAL_HANDLE,
                    describe("a descriptor of an unexportable semaphore was given", type, handle));
                require(descriptor == noDescriptor, "a refused export left a descriptor behind");
                ++commands;
            }
            driver.destroy(plain);
            driver.usable();
        }
    }

    if (!driver.semaphoreExportable(VK_SEMAPHORE_TYPE_BINARY, syncFileSemaphore))
        return commands;
    const VkSemaphore exported = driver.semaphore(VK_SEMAPHORE_TYPE_BINARY, syncFileSemaphore);
    driver.submit({}, std::span<const VkSemaphore>(&exported, 1));
    if (driver.venus) {
        // What is refused is refused while the semaphore holds its signal, so
        // a refusal that took the signal would leave the export below with
        // none to give.
        for (const std::uint32_t handle :
            {opaqueSemaphore, std::uint32_t{0}, syncFileSemaphore | opaqueSemaphore}) {
            int other = untouched;
            require(
                driver.getSemaphoreFd(exported, handle, other) == VK_ERROR_INVALID_EXTERNAL_HANDLE,
                "an unoffered handle type of an exportable semaphore was given");
            require(other == noDescriptor, "a refused export left a descriptor behind");
            ++commands;
        }
    }
    int syncFile = untouched;
    check(driver.getSemaphoreFd(exported, syncFileSemaphore, syncFile),
        "vkGetSemaphoreFdKHR of a sync file");
    require(syncFile >= noDescriptor, "no sync file, nor the value for a signaled one");
    require(signaled(syncFile), "the sync file of a signaled semaphore did not signal");
    ++commands;

    const VkSemaphore importer = driver.semaphore(VK_SEMAPHORE_TYPE_BINARY);
    if (driver.venus) {
        // A timeline semaphore takes no sync file, from a descriptor that is
        // valid or a signaled one, and a refusal leaves the descriptor with its
        // owner.
        const VkSemaphore timeline = driver.semaphore(VK_SEMAPHORE_TYPE_TIMELINE);
        if (syncFile >= 0) {
            require(driver.importSemaphoreFd(importer, opaqueSemaphore, syncFile) ==
                    VK_ERROR_INVALID_EXTERNAL_HANDLE,
                "a sync file was imported as the wrong handle type");
            require(descriptorOpen(syncFile), "a refused import closed the descriptor");
            require(driver.importSemaphoreFd(timeline, syncFileSemaphore, syncFile) ==
                    VK_ERROR_INVALID_EXTERNAL_HANDLE,
                "a sync file was imported into a timeline semaphore");
            require(descriptorOpen(syncFile), "a refused import closed the descriptor");
            commands += 2;
        }
        require(driver.importSemaphoreFd(importer, opaqueSemaphore, noDescriptor) ==
                VK_ERROR_INVALID_EXTERNAL_HANDLE,
            "a signaled sync file was imported as the wrong handle type");
        require(driver.importSemaphoreFd(timeline, syncFileSemaphore, noDescriptor) ==
                VK_ERROR_INVALID_EXTERNAL_HANDLE,
            "a signaled sync file was imported into a timeline semaphore");
        commands += 2;
        driver.destroy(timeline);
    }

    // Both semaphores are still what they were: the sync file the exporter
    // gave goes into the binary one, which a batch then waits on.
    check(driver.importSemaphoreFd(importer, syncFileSemaphore, syncFile),
        "vkImportSemaphoreFdKHR of a sync file");
    const VkFence done = driver.fence();
    driver.submit(std::span<const VkSemaphore>(&importer, 1), {}, done);
    driver.waitFence(done);
    ++commands;
    driver.destroy(done);
    driver.destroy(importer);
    driver.destroy(exported);

    // What went in can come out again: the descriptor of a temporary import is
    // the semaphore's payload until something takes it, and it is the same
    // descriptor, handed over, or the signaled marker.
    const VkSemaphore holder = driver.semaphore(VK_SEMAPHORE_TYPE_BINARY, syncFileSemaphore);
    check(driver.importSemaphoreFd(holder, syncFileSemaphore, noDescriptor),
        "vkImportSemaphoreFdKHR of a signaled sync file");
    int again = untouched;
    check(driver.getSemaphoreFd(holder, syncFileSemaphore, again),
        "vkGetSemaphoreFdKHR of an imported signaled sync file");
    require(again == noDescriptor, "an imported signaled sync file did not come out as one");
    ++commands;
    int real = syncFileOfSemaphore(driver);
    check(driver.importSemaphoreFd(holder, syncFileSemaphore, real),
        "vkImportSemaphoreFdKHR of a sync file");
    check(driver.getSemaphoreFd(holder, syncFileSemaphore, again),
        "vkGetSemaphoreFdKHR of an imported sync file");
    if (driver.venus)
        require(again == real, "an imported sync file did not come out as it went in");
    require(signaled(again), "an imported sync file did not signal");
    if (again >= 0)
        close(again);
    ++commands;
    driver.destroy(holder);
    driver.usable();
    return commands;
}

// The swapchain's own use: a signaled sync file (-1) goes into a binary
// semaphore that was never made for export, and a batch waits on it.
unsigned acquireLikeImport(Driver& driver) {
    const VkSemaphore semaphore = driver.semaphore(VK_SEMAPHORE_TYPE_BINARY);
    check(driver.importSemaphoreFd(semaphore, syncFileSemaphore, noDescriptor),
        "vkImportSemaphoreFdKHR of a signaled sync file");
    const VkFence fence = driver.fence();
    driver.submit(std::span<const VkSemaphore>(&semaphore, 1), {}, fence);
    driver.waitFence(fence);
    driver.destroy(fence);
    driver.destroy(semaphore);
    return 1;
}

unsigned fenceCommands(Driver& driver) {
    unsigned commands = 0;
    if (!driver.fenceExportable(syncFileFence))
        return commands;

    if (driver.venus) {
        // A fence made without export has no sync file to give, signaled by
        // a batch or created so, and the refusal does not take its signal.
        const VkFence plain = driver.fence();
        driver.submit({}, {}, plain);
        int descriptor = untouched;
        require(
            driver.getFenceFd(plain, syncFileFence, descriptor) == VK_ERROR_INVALID_EXTERNAL_HANDLE,
            "a descriptor of an unexportable fence was given");
        require(descriptor == noDescriptor, "a refused export left a descriptor behind");
        driver.waitFence(plain);
        driver.destroy(plain);

        const VkFence born = driver.fence(0, true);
        require(
            driver.getFenceFd(born, syncFileFence, descriptor) == VK_ERROR_INVALID_EXTERNAL_HANDLE,
            "a descriptor of an unexportable signaled fence was given");
        require(descriptor == noDescriptor, "a refused export left a descriptor behind");
        require(driver.fenceStatus(born) == VK_SUCCESS, "a refused export reset the fence");
        driver.destroy(born);

        const VkFence empty = driver.fence(0);
        FenceRequest nothing;
        nothing.exports = {0};
        VkFence none = VK_NULL_HANDLE;
        check(driver.createFence(nothing, none), "an export of no fence handle type");
        require(
            driver.getFenceFd(none, syncFileFence, descriptor) == VK_ERROR_INVALID_EXTERNAL_HANDLE,
            "a descriptor of a fence made for no handle type was given");
        driver.destroy(none);
        driver.destroy(empty);
        commands += 4;
        driver.usable();
    }

    const VkFence exported = driver.fence(syncFileFence);
    driver.submit({}, {}, exported);
    if (driver.venus) {
        // Refused while the fence holds its signal, so that a refusal that
        // took it would leave the export below with none to give.
        for (const std::uint32_t handle :
            {opaqueFence, std::uint32_t{0}, syncFileFence | opaqueFence}) {
            int other = untouched;
            require(driver.getFenceFd(exported, handle, other) == VK_ERROR_INVALID_EXTERNAL_HANDLE,
                "an unoffered handle type of an exportable fence was given");
            require(other == noDescriptor, "a refused export left a descriptor behind");
            ++commands;
        }
    }
    int syncFile = untouched;
    check(driver.getFenceFd(exported, syncFileFence, syncFile), "vkGetFenceFdKHR of a sync file");
    require(syncFile >= noDescriptor, "no sync file, nor the value for a signaled one");
    require(signaled(syncFile), "the sync file of a signaled fence did not signal");
    ++commands;

    const VkFence importer = driver.fence();
    if (driver.venus) {
        if (syncFile >= 0) {
            require(driver.importFenceFd(importer, opaqueFence, syncFile) ==
                    VK_ERROR_INVALID_EXTERNAL_HANDLE,
                "a sync file was imported as the wrong handle type");
            require(descriptorOpen(syncFile), "a refused import closed the descriptor");
            ++commands;
        }
        require(driver.importFenceFd(importer, opaqueFence, noDescriptor) ==
                VK_ERROR_INVALID_EXTERNAL_HANDLE,
            "a signaled sync file was imported as the wrong handle type");
        ++commands;
    }
    check(driver.importFenceFd(importer, syncFileFence, syncFile),
        "vkImportFenceFdKHR of a sync file");
    driver.waitFence(importer);
    ++commands;
    driver.destroy(importer);
    driver.destroy(exported);

    // A fence created signaled gives a signaled sync file, and gives it up:
    // exporting resets it.
    const VkFence born = driver.fence(syncFileFence, true);
    int bornFile = untouched;
    check(driver.getFenceFd(born, syncFileFence, bornFile), "vkGetFenceFdKHR of a signaled fence");
    require(bornFile >= noDescriptor, "no sync file, nor the value for a signaled one");
    require(signaled(bornFile), "the sync file of a fence created signaled did not signal");
    if (bornFile >= 0)
        close(bornFile);
    require(driver.fenceStatus(born) == VK_NOT_READY, "an exported fence was not reset");
    driver.destroy(born);
    ++commands;

    // What went in can come out again, as it went in or as the signaled marker.
    const VkFence holder = driver.fence(syncFileFence);
    check(driver.importFenceFd(holder, syncFileFence, noDescriptor),
        "vkImportFenceFdKHR of a signaled sync file");
    int again = untouched;
    check(driver.getFenceFd(holder, syncFileFence, again),
        "vkGetFenceFdKHR of an imported signaled sync file");
    require(again == noDescriptor, "an imported signaled sync file did not come out as one");
    ++commands;
    const int real = syncFileOfFence(driver);
    check(driver.importFenceFd(holder, syncFileFence, real), "vkImportFenceFdKHR of a sync file");
    check(driver.getFenceFd(holder, syncFileFence, again),
        "vkGetFenceFdKHR of an imported sync file");
    if (driver.venus)
        require(again == real, "an imported sync file did not come out as it went in");
    require(signaled(again), "an imported sync file did not signal");
    if (again >= 0)
        close(again);
    ++commands;
    driver.destroy(holder);
    driver.usable();
    return commands;
}

// The commands that read, signal or wait on a counter are for timeline
// semaphores. A wait on values of zero is satisfied at once: valid use, served
// whatever the semaphores and in either mode. A binary semaphore, made for a
// sync file or not, has no counter, and the Venus driver refuses it before
// anything reaches the renderer, which would end the ring for one made for
// export, and read the syncs of a payload that has none for one made without.
unsigned counterCommands(Driver& driver) {
    unsigned commands = 0;
    const VkSemaphore first = driver.semaphore(VK_SEMAPHORE_TYPE_TIMELINE);
    const VkSemaphore second = driver.semaphore(VK_SEMAPHORE_TYPE_TIMELINE);
    const std::array<VkSemaphore, 2> both{first, second};
    const std::array<std::uint64_t, 2> zeros{0, 0};
    for (const bool any : {false, true}) {
        check(driver.waitSemaphores(std::span(both).first(1), std::span(zeros).first(1), any),
            "a wait on a value of zero");
        check(driver.waitSemaphores(both, zeros, any), "a wait on two values of zero");
        commands += 2;
    }
    check(driver.signalSemaphore(second, 1), "vkSignalSemaphore");
    // A value of zero is satisfied whatever else is waited on.
    const std::array<std::uint64_t, 2> mixed{0, 1};
    check(driver.waitSemaphores(both, mixed, false), "a wait on zero and a signaled value");
    const std::array<std::uint64_t, 2> pending{0, 5};
    check(driver.waitSemaphores(both, pending, true), "a wait for any on a value of zero");
    commands += 2;
    driver.destroy(first);
    driver.destroy(second);
    driver.usable();

    if (!driver.venus)
        return commands;
    const VkSemaphore timeline = driver.semaphore(VK_SEMAPHORE_TYPE_TIMELINE);
    std::vector<VkSemaphore> binaries{driver.semaphore(VK_SEMAPHORE_TYPE_BINARY)};
    if (driver.semaphoreExportable(VK_SEMAPHORE_TYPE_BINARY, syncFileSemaphore))
        binaries.push_back(driver.semaphore(VK_SEMAPHORE_TYPE_BINARY, syncFileSemaphore));
    for (const VkSemaphore binary : binaries) {
        std::uint64_t value = 7;
        require(driver.signalSemaphore(binary, 1) == VK_ERROR_VALIDATION_FAILED,
            "vkSignalSemaphore was served for a binary semaphore");
        require(driver.counterValue(binary, value) == VK_ERROR_VALIDATION_FAILED,
            "vkGetSemaphoreCounterValue was served for a binary semaphore");
        require(value == 0, "a refused counter read wrote a value");
        const std::array<std::uint64_t, 1> one{1};
        const std::array<VkSemaphore, 1> alone{binary};
        for (const bool any : {false, true}) {
            require(driver.waitSemaphores(alone, one, any) == VK_ERROR_VALIDATION_FAILED,
                "vkWaitSemaphores was served for a binary semaphore");
            // A value of zero is no excuse for a semaphore that has no counter.
            require(driver.waitSemaphores(alone, std::span(zeros).first(1), any) ==
                    VK_ERROR_VALIDATION_FAILED,
                "vkWaitSemaphores of zero was served for a binary semaphore");
            // Nor is a timeline semaphore beside it, first or last.
            const std::array<VkSemaphore, 2> before{timeline, binary};
            const std::array<VkSemaphore, 2> after{binary, timeline};
            const std::array<std::uint64_t, 2> values{0, 1};
            require(driver.waitSemaphores(before, values, any) == VK_ERROR_VALIDATION_FAILED,
                "vkWaitSemaphores was served for a binary semaphore after a timeline one");
            require(driver.waitSemaphores(after, values, any) == VK_ERROR_VALIDATION_FAILED,
                "vkWaitSemaphores was served for a binary semaphore before a timeline one");
            commands += 4;
        }
        commands += 2;
        // The ring is alive, and the semaphore is as it was.
        driver.usable();
    }
    for (const VkSemaphore binary : binaries)
        driver.destroy(binary);
    driver.destroy(timeline);
    return commands;
}

}  // namespace

// The sections that follow the offer check, by the names a command line
// argument selects them with. With none named, all run; named ones run alone,
// which tells the sections apart when a driver fails more than one.
int main(int argc, char** argv) {
    try {
        const std::vector<std::string_view> chosen(argv + 1, argv + argc);
        const std::set<std::string_view> known{
            "creation", "forms", "edges", "counters", "semaphore", "fence"};
        for (const auto name : chosen)
            require(known.contains(name), "an unknown section: " + std::string(name));
        const auto wanted = [&](std::string_view name) {
            return chosen.empty() || std::ranges::find(chosen, name) != chosen.end();
        };

        Driver driver;
        if (driver.requireVenus) {
            // A guest that stops offering the sync file for both would pass
            // every check that reads the offer from the driver itself.
            require(driver.semaphoreExportable(VK_SEMAPHORE_TYPE_BINARY, syncFileSemaphore),
                "a Venus guest offers a sync file for a binary semaphore");
            require(driver.fenceExportable(syncFileFence),
                "a Venus guest offers a sync file for a fence");
            require(!driver.semaphoreExportable(VK_SEMAPHORE_TYPE_TIMELINE, syncFileSemaphore),
                "a Venus guest offers a sync file for a timeline semaphore");
        }
        unsigned requests = 0;
        unsigned commands = 0;
        unsigned descriptorCommands = 0;
        if (wanted("creation"))
            requests += creation(driver);
        if (wanted("forms"))
            requests += validForms(driver);
        if (wanted("edges") && driver.venus)
            requests += creationEdges(driver);
        if (wanted("counters"))
            commands += counterCommands(driver);
        if (wanted("semaphore") && driver.semaphoreFd) {
            descriptorCommands += semaphoreCommands(driver);
            if (driver.semaphoreExportable(VK_SEMAPHORE_TYPE_BINARY, syncFileSemaphore))
                descriptorCommands += acquireLikeImport(driver);
        }
        if (wanted("fence") && driver.fenceFd)
            descriptorCommands += fenceCommands(driver);
        std::printf("PASS venus sync export: %u creation requests, %u counter commands, "
                    "%u descriptor commands%s\n",
            requests, commands, descriptorCommands,
            driver.semaphoreFd || driver.fenceFd ? "" : " (no descriptor extensions)");
        if (driver.requireVenus) {
            require(driver.semaphoreFd && driver.fenceFd,
                "a Venus guest has the descriptor extensions");
            require(!chosen.empty() || descriptorCommands != 0,
                "a Venus guest runs the descriptor commands");
        }
        return 0;
    } catch (const std::exception& error) {
        std::printf("FAIL venus sync export: %s\n", error.what());
        return 1;
    }
}
