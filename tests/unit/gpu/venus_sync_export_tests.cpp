// SPDX-License-Identifier: GPL-2.0-or-later

// An app may ask for a semaphore or a fence of a handle type the driver does
// not offer: gamescope asks for an exportable timeline semaphore, which a
// Venus guest cannot export. The driver answers VK_ERROR_INVALID_EXTERNAL_HANDLE
// and creates nothing. A semaphore created anyway is one the renderer refused,
// and the next command that names it ends the app; a descriptor asked of a
// semaphore that holds none overwrote the object's own state, and destroying it
// crashed. What the driver offers is not assumed. The capability queries say
// which requests are valid, so on a host driver that offers no handle type the
// same program is its own control, and a Venus guest run adds the descriptor
// commands. The valid uses it must not disturb are checked beside them: a sync
// file out of a binary semaphore or a fence and back into another, and a
// timeline semaphore that is never exported.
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
#include <unistd.h>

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

    bool semaphoreExportable(
        VkSemaphoreType type, VkExternalSemaphoreHandleTypeFlagBits handle) const {
        auto typeInfo =
            structure<VkSemaphoreTypeCreateInfo>(VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO);
        typeInfo.semaphoreType = type;
        auto info = structure<VkPhysicalDeviceExternalSemaphoreInfo>(
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_SEMAPHORE_INFO);
        info.pNext = &typeInfo;
        info.handleType = handle;
        auto properties = structure<VkExternalSemaphoreProperties>(
            VK_STRUCTURE_TYPE_EXTERNAL_SEMAPHORE_PROPERTIES);
        instance_function<PFN_vkGetPhysicalDeviceExternalSemaphoreProperties>(instance_,
            "vkGetPhysicalDeviceExternalSemaphoreProperties")(physical_, &info, &properties);
        return (properties.externalSemaphoreFeatures &
                   VK_EXTERNAL_SEMAPHORE_FEATURE_EXPORTABLE_BIT) != 0;
    }

    bool fenceExportable(VkExternalFenceHandleTypeFlagBits handle) const {
        auto info = structure<VkPhysicalDeviceExternalFenceInfo>(
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_FENCE_INFO);
        info.handleType = handle;
        auto properties =
            structure<VkExternalFenceProperties>(VK_STRUCTURE_TYPE_EXTERNAL_FENCE_PROPERTIES);
        instance_function<PFN_vkGetPhysicalDeviceExternalFenceProperties>(
            instance_, "vkGetPhysicalDeviceExternalFenceProperties")(physical_, &info, &properties);
        return (properties.externalFenceFeatures & VK_EXTERNAL_FENCE_FEATURE_EXPORTABLE_BIT) != 0;
    }

    // The semaphore starts as a handle no driver returns, so a refusal that
    // leaves it alone shows; a made semaphore is destroyed with the device
    // unless the test destroys it first.
    VkResult createSemaphore(
        VkSemaphoreType type, VkExternalSemaphoreHandleTypeFlags handles, VkSemaphore& semaphore) {
        auto exportInfo =
            structure<VkExportSemaphoreCreateInfo>(VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO);
        exportInfo.handleTypes = handles;
        auto typeInfo =
            structure<VkSemaphoreTypeCreateInfo>(VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO);
        typeInfo.semaphoreType = type;
        auto info = structure<VkSemaphoreCreateInfo>(VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO);
        const void* chain = nullptr;
        if (type == VK_SEMAPHORE_TYPE_TIMELINE) {
            typeInfo.pNext = chain;
            chain = &typeInfo;
        }
        if (handles != 0) {
            exportInfo.pNext = chain;
            chain = &exportInfo;
        }
        info.pNext = chain;
        semaphore = poisoned<VkSemaphore>();
        const VkResult result = CALL(CreateSemaphore, device_, &info, nullptr, &semaphore);
        if (result == VK_SUCCESS)
            semaphores_.insert(semaphore);
        return result;
    }

    VkSemaphore semaphore(VkSemaphoreType type, VkExternalSemaphoreHandleTypeFlags handles = 0) {
        VkSemaphore made = VK_NULL_HANDLE;
        require(createSemaphore(type, handles, made) == VK_SUCCESS,
            describe("create semaphore", type, handles));
        return made;
    }

    void destroy(VkSemaphore semaphore) {
        semaphores_.erase(semaphore);
        CALL(DestroySemaphore, device_, semaphore, nullptr);
    }

    VkResult createFence(VkExternalFenceHandleTypeFlags handles, VkFence& fence) {
        auto exportInfo =
            structure<VkExportFenceCreateInfo>(VK_STRUCTURE_TYPE_EXPORT_FENCE_CREATE_INFO);
        exportInfo.handleTypes = handles;
        auto info = structure<VkFenceCreateInfo>(VK_STRUCTURE_TYPE_FENCE_CREATE_INFO);
        if (handles != 0)
            info.pNext = &exportInfo;
        fence = poisoned<VkFence>();
        const VkResult result = CALL(CreateFence, device_, &info, nullptr, &fence);
        if (result == VK_SUCCESS)
            fences_.insert(fence);
        return result;
    }

    VkFence fence(VkExternalFenceHandleTypeFlags handles = 0) {
        VkFence made = VK_NULL_HANDLE;
        require(createFence(handles, made) == VK_SUCCESS, "create fence");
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

    VkResult getSemaphoreFd(
        VkSemaphore semaphore, VkExternalSemaphoreHandleTypeFlagBits handle, int& descriptor) {
        auto info = structure<VkSemaphoreGetFdInfoKHR>(VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR);
        info.semaphore = semaphore;
        info.handleType = handle;
        descriptor = untouched;
        return CALL(GetSemaphoreFdKHR, device_, &info, &descriptor);
    }

    VkResult importSemaphoreFd(
        VkSemaphore semaphore, VkExternalSemaphoreHandleTypeFlagBits handle, int descriptor) {
        auto info =
            structure<VkImportSemaphoreFdInfoKHR>(VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_FD_INFO_KHR);
        info.semaphore = semaphore;
        info.flags = VK_SEMAPHORE_IMPORT_TEMPORARY_BIT;
        info.handleType = handle;
        info.fd = descriptor;
        return CALL(ImportSemaphoreFdKHR, device_, &info);
    }

    VkResult getFenceFd(VkFence fence, VkExternalFenceHandleTypeFlagBits handle, int& descriptor) {
        auto info = structure<VkFenceGetFdInfoKHR>(VK_STRUCTURE_TYPE_FENCE_GET_FD_INFO_KHR);
        info.fence = fence;
        info.handleType = handle;
        descriptor = untouched;
        return CALL(GetFenceFdKHR, device_, &info, &descriptor);
    }

    VkResult importFenceFd(
        VkFence fence, VkExternalFenceHandleTypeFlagBits handle, int descriptor) {
        auto info = structure<VkImportFenceFdInfoKHR>(VK_STRUCTURE_TYPE_IMPORT_FENCE_FD_INFO_KHR);
        info.fence = fence;
        info.flags = VK_FENCE_IMPORT_TEMPORARY_BIT;
        info.handleType = handle;
        info.fd = descriptor;
        return CALL(ImportFenceFdKHR, device_, &info);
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
                require(result == VK_ERROR_INVALID_EXTERNAL_HANDLE,
                    describe("an unoffered handle type was not refused", type, handle));
                if (driver.venus)
                    require(made == VK_NULL_HANDLE, "a refused semaphore left a handle behind");
            }
            ++requests;
            // With one type offered, a request for it and another is refused.
            if (offered != 0 && (offered & handle) == 0) {
                const VkResult both = driver.createSemaphore(type, offered | handle, made);
                require(both == VK_ERROR_INVALID_EXTERNAL_HANDLE,
                    describe("an unoffered handle type beside an offered one was not refused", type,
                        offered | handle));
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
            require(result == VK_ERROR_INVALID_EXTERNAL_HANDLE,
                "an unoffered fence handle type was not refused");
            if (driver.venus)
                require(made == VK_NULL_HANDLE, "a refused fence left a handle behind");
        }
        ++requests;
        if (offeredFences != 0 && (offeredFences & handle) == 0) {
            const VkResult both = driver.createFence(offeredFences | handle, made);
            require(both == VK_ERROR_INVALID_EXTERNAL_HANDLE,
                "an unoffered fence handle type beside an offered one was not refused");
            ++requests;
        }
    }
    driver.destroy(driver.fence());

    // What follows the refusals is as usable as if they had not happened.
    driver.usable();
    return requests;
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
            for (const auto handle : {VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
                     VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT}) {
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

    if (!driver.semaphoreExportable(
            VK_SEMAPHORE_TYPE_BINARY, VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT))
        return commands;
    const VkSemaphore exported =
        driver.semaphore(VK_SEMAPHORE_TYPE_BINARY, VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT);
    driver.submit({}, std::span<const VkSemaphore>(&exported, 1));
    int syncFile = untouched;
    check(driver.getSemaphoreFd(exported, VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT, syncFile),
        "vkGetSemaphoreFdKHR of a sync file");
    require(syncFile >= noDescriptor, "no sync file, nor the value for a signaled one");
    ++commands;

    const VkSemaphore importer = driver.semaphore(VK_SEMAPHORE_TYPE_BINARY);
    if (driver.venus) {
        int other = untouched;
        require(driver.getSemaphoreFd(exported, VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT,
                    other) == VK_ERROR_INVALID_EXTERNAL_HANDLE,
            "an unoffered handle type of an exportable semaphore was given");
        require(other == noDescriptor, "a refused export left a descriptor behind");
        ++commands;

        // A timeline semaphore takes no sync file, from a descriptor that is
        // valid or a signaled one, and a refusal leaves the descriptor with its
        // owner.
        const VkSemaphore timeline = driver.semaphore(VK_SEMAPHORE_TYPE_TIMELINE);
        if (syncFile >= 0) {
            require(
                driver.importSemaphoreFd(importer, VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT,
                    syncFile) == VK_ERROR_INVALID_EXTERNAL_HANDLE,
                "a sync file was imported as the wrong handle type");
            require(descriptorOpen(syncFile), "a refused import closed the descriptor");
            require(
                driver.importSemaphoreFd(timeline, VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
                    syncFile) == VK_ERROR_INVALID_EXTERNAL_HANDLE,
                "a sync file was imported into a timeline semaphore");
            require(descriptorOpen(syncFile), "a refused import closed the descriptor");
            commands += 2;
        }
        require(driver.importSemaphoreFd(importer, VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT,
                    noDescriptor) == VK_ERROR_INVALID_EXTERNAL_HANDLE,
            "a signaled sync file was imported as the wrong handle type");
        require(driver.importSemaphoreFd(timeline, VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT,
                    noDescriptor) == VK_ERROR_INVALID_EXTERNAL_HANDLE,
            "a signaled sync file was imported into a timeline semaphore");
        commands += 2;
        driver.destroy(timeline);
    }

    // Both semaphores are still what they were: the sync file the exporter
    // gave goes into the binary one, which a batch then waits on.
    check(
        driver.importSemaphoreFd(importer, VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT, syncFile),
        "vkImportSemaphoreFdKHR of a sync file");
    const VkFence done = driver.fence();
    driver.submit(std::span<const VkSemaphore>(&importer, 1), {}, done);
    driver.waitFence(done);
    ++commands;
    driver.destroy(done);
    driver.destroy(importer);
    driver.destroy(exported);
    driver.usable();
    return commands;
}

// The swapchain's own use: a signaled sync file (-1) goes into a binary
// semaphore that was never made for export, and a batch waits on it.
unsigned acquireLikeImport(Driver& driver) {
    const VkSemaphore semaphore = driver.semaphore(VK_SEMAPHORE_TYPE_BINARY);
    check(driver.importSemaphoreFd(
              semaphore, VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT, noDescriptor),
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
    if (!driver.fenceExportable(VK_EXTERNAL_FENCE_HANDLE_TYPE_SYNC_FD_BIT))
        return commands;
    const VkFence exported = driver.fence(VK_EXTERNAL_FENCE_HANDLE_TYPE_SYNC_FD_BIT);
    driver.submit({}, {}, exported);
    int syncFile = untouched;
    check(driver.getFenceFd(exported, VK_EXTERNAL_FENCE_HANDLE_TYPE_SYNC_FD_BIT, syncFile),
        "vkGetFenceFdKHR of a sync file");
    require(syncFile >= noDescriptor, "no sync file, nor the value for a signaled one");
    ++commands;

    const VkFence importer = driver.fence();
    if (driver.venus) {
        int other = untouched;
        require(driver.getFenceFd(exported, VK_EXTERNAL_FENCE_HANDLE_TYPE_OPAQUE_FD_BIT, other) ==
                VK_ERROR_INVALID_EXTERNAL_HANDLE,
            "an unoffered handle type of an exportable fence was given");
        require(other == noDescriptor, "a refused export left a descriptor behind");
        ++commands;
        if (syncFile >= 0) {
            require(driver.importFenceFd(importer, VK_EXTERNAL_FENCE_HANDLE_TYPE_OPAQUE_FD_BIT,
                        syncFile) == VK_ERROR_INVALID_EXTERNAL_HANDLE,
                "a sync file was imported as the wrong handle type");
            require(descriptorOpen(syncFile), "a refused import closed the descriptor");
            ++commands;
        }
        require(driver.importFenceFd(importer, VK_EXTERNAL_FENCE_HANDLE_TYPE_OPAQUE_FD_BIT,
                    noDescriptor) == VK_ERROR_INVALID_EXTERNAL_HANDLE,
            "a signaled sync file was imported as the wrong handle type");
        ++commands;
    }
    check(driver.importFenceFd(importer, VK_EXTERNAL_FENCE_HANDLE_TYPE_SYNC_FD_BIT, syncFile),
        "vkImportFenceFdKHR of a sync file");
    driver.waitFence(importer);
    ++commands;
    driver.destroy(importer);
    driver.destroy(exported);
    driver.usable();
    return commands;
}

}  // namespace

int main() {
    try {
        Driver driver;
        const unsigned requests = creation(driver);
        unsigned commands = 0;
        if (driver.semaphoreFd) {
            commands += semaphoreCommands(driver);
            if (driver.semaphoreExportable(
                    VK_SEMAPHORE_TYPE_BINARY, VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT))
                commands += acquireLikeImport(driver);
        }
        if (driver.fenceFd)
            commands += fenceCommands(driver);
        std::printf("PASS venus sync export: %u creation requests, %u descriptor commands%s\n",
            requests, commands,
            driver.semaphoreFd || driver.fenceFd ? "" : " (no descriptor extensions)");
        if (driver.requireVenus)
            require(commands != 0, "a Venus guest has the descriptor extensions");
        return 0;
    } catch (const std::exception& error) {
        std::printf("FAIL venus sync export: %s\n", error.what());
        return 1;
    }
}
