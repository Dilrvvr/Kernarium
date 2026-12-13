// SPDX-License-Identifier: Apache-2.0
/*
 * Copyright 2026 The Android Open Source Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

/*
 * Asks the platform Vulkan loader for the formats of a window surface the ways applications ask.
 *
 * The loader builds the list itself and, for the formats that depend on the buffer allocator, asks the driver about
 * an image of the format. An entry point the instance's version or extensions do not provide is a null pointer in the
 * loader's table of driver entry points, and a call through it ends the asking process. So each case runs in a
 * process of its own, and a case that dies is a failed check and not the end of the run.
 *
 * Every case creates an instance with the surface extensions alone, or with the version or extension it names, and a
 * window surface over an image reader's window. The reader takes its images to the GPU and the composer and never to
 * the CPU, as the consumer of an application's view does: the loader adds the consumer's usage to what it asks the
 * allocator, so a reader that reads its images on the CPU would ask about other buffers than an application's. It
 * then:
 *
 *  - lists the surface formats, the count and then the list, which must succeed and hold R8G8B8A8_UNORM;
 *  - creates a swapchain of every listed format and colour space, which must succeed: a format the loader offers is
 *    one the application may present.
 *
 * The cases: a Vulkan 1.0 instance ("api10"), one with no application information at all ("api10-no-app-info"), one
 * with VK_KHR_get_physical_device_properties2 ("api10-properties2"), one that asks through
 * vkGetPhysicalDeviceSurfaceFormats2KHR ("api10-formats2"), one with VK_EXT_swapchain_colorspace
 * ("api10-colorspace"), one that asks without a surface by VK_GOOGLE_surfaceless_query ("api10-surfaceless", which
 * creates no swapchain) and a Vulkan 1.1 instance as the control ("api11").
 *
 * The check "buffer-offered", after the cases, says whether the allocator offers a 24-bit RGB buffer of the usage the
 * loader asks about. Only then does the loader ask the driver about an image of that format, so without it the cases
 * prove nothing.
 *
 * The loader also answers vkGetInstanceProcAddr with functions of its own for the seven physical device queries that
 * Vulkan 1.1 took from VK_KHR_get_physical_device_properties2. A function it gives out must be callable: it may give
 * out none to a 1.0 instance without the extension ("api10-queries"), and it must give out all seven to the instances
 * that have them ("api10-properties2" and "api11", which call them before they list the formats).
 *
 * A last check, "same-formats", holds the four 1.0 cases that ask for the plain colour space to the list the 1.1
 * instance is given: the instance version must not change what a surface offers. A 1.0 instance without
 * VK_KHR_get_physical_device_properties2 has no query that says whether the driver renders into a 24-bit format, so
 * such a case may lack the two 24-bit formats and nothing else.
 *
 * Every check prints one line, "PASS name" or "FAIL name: why", and a line that starts with two spaces is a note of
 * the check below it. The last line is "PASS: N checks, M failed" or "FAIL: N checks, M failed". The exit status is 0
 * when every check passed and 1 otherwise.
 *
 * Usage: kernarium_vk_surface_formats
 */

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <android/hardware_buffer.h>
#include <media/NdkImageReader.h>
#include <vulkan/vulkan.h>
#include <vulkan/vulkan_android.h>

namespace {

constexpr uint32_t kMaxFormats = 128;
constexpr uint32_t kMaxExtensions = 4;
constexpr int32_t kWindowSize = 64;
// A case that neither answers nor dies in this long is a failure of its own.
constexpr unsigned kCaseSeconds = 120;

struct Case {
    const char* name;
    // 0 leaves VkInstanceCreateInfo::pApplicationInfo null.
    uint32_t apiVersion;
    const char* extension;  // beside the surface extensions, or null
    bool formats2;          // ask through vkGetPhysicalDeviceSurfaceFormats2KHR
    bool surfaceless;       // ask with no surface (VK_GOOGLE_surfaceless_query)
    bool plain;             // "same-formats" compares its list
    bool queries;           // the instance has the seven queries of VK_KHR_get_physical_device_properties2
    bool queriesOnly;       // ask for those queries and for nothing else
};

constexpr Case kCases[] = {
    {"api10", VK_API_VERSION_1_0, nullptr, false, false, true, false, false},
    {"api10-no-app-info", 0, nullptr, false, false, true, false, false},
    {"api10-properties2", VK_API_VERSION_1_0, VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME, false, false,
     true, true, false},
    {"api10-formats2", VK_API_VERSION_1_0, VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME, true, false, true, false,
     false},
    {"api10-colorspace", VK_API_VERSION_1_0, VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME, false, false, false, false,
     false},
    {"api10-surfaceless", VK_API_VERSION_1_0, VK_GOOGLE_SURFACELESS_QUERY_EXTENSION_NAME, false, true, false, false,
     false},
    {"api10-queries", VK_API_VERSION_1_0, nullptr, false, false, false, false, true},
    {"api11", VK_API_VERSION_1_1, nullptr, false, false, false, true, false},
};
constexpr uint32_t kCaseCount = sizeof(kCases) / sizeof(kCases[0]);
constexpr uint32_t kControl = kCaseCount - 1;

// What a case's process hands back beside its exit status.
struct Answer {
    uint32_t count;
    VkSurfaceFormatKHR formats[kMaxFormats];
};

struct Tally {
    int checks = 0;
    int failed = 0;
};
Tally gTally;

void verdict(bool ok, const char* name, const char* why) {
    gTally.checks++;
    if (ok) {
        printf("PASS %s\n", name);
    } else {
        gTally.failed++;
        printf("FAIL %s: %s\n", name, why);
    }
}

// A step of a case that failed: a note, and the case's process ends.
[[noreturn]] void give_up(const char* step, int result) {
    printf("  %s failed: %d\n", step, result);
    _exit(1);
}

void expect(VkResult result, const char* step) {
    if (result != VK_SUCCESS) {
        give_up(step, static_cast<int>(result));
    }
}

VkInstance create_instance(const Case& one) {
    const char* extensions[kMaxExtensions] = {VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_ANDROID_SURFACE_EXTENSION_NAME};
    uint32_t extensionCount = 2;
    if (one.extension != nullptr) {
        extensions[extensionCount++] = one.extension;
    }
    VkApplicationInfo application = {};
    application.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    application.pApplicationName = "kernarium_vk_surface_formats";
    application.apiVersion = one.apiVersion;
    VkInstanceCreateInfo info = {};
    info.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    info.pApplicationInfo = one.apiVersion != 0 ? &application : nullptr;
    info.enabledExtensionCount = extensionCount;
    info.ppEnabledExtensionNames = extensions;
    VkInstance instance = VK_NULL_HANDLE;
    expect(vkCreateInstance(&info, nullptr, &instance), "vkCreateInstance");
    return instance;
}

VkSurfaceKHR create_surface(VkInstance instance) {
    AImageReader* reader = nullptr;
    // The reader and its window live as long as the process.
    if (AImageReader_newWithUsage(kWindowSize, kWindowSize, AIMAGE_FORMAT_RGBA_8888,
                                  AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE | AHARDWAREBUFFER_USAGE_COMPOSER_OVERLAY, 3,
                                  &reader) != AMEDIA_OK) {
        give_up("AImageReader_newWithUsage", -1);
    }
    ANativeWindow* window = nullptr;
    if (AImageReader_getWindow(reader, &window) != AMEDIA_OK) {
        give_up("AImageReader_getWindow", -1);
    }
    VkAndroidSurfaceCreateInfoKHR info = {};
    info.sType = VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR;
    info.window = window;
    VkSurfaceKHR surface = VK_NULL_HANDLE;
    expect(vkCreateAndroidSurfaceKHR(instance, &info, nullptr, &surface), "vkCreateAndroidSurfaceKHR");
    return surface;
}

void list_formats(VkInstance instance, VkPhysicalDevice device, VkSurfaceKHR surface, const Case& one,
                  Answer* answer) {
    uint32_t count = 0;
    if (one.formats2) {
        auto formats2 = reinterpret_cast<PFN_vkGetPhysicalDeviceSurfaceFormats2KHR>(
                vkGetInstanceProcAddr(instance, "vkGetPhysicalDeviceSurfaceFormats2KHR"));
        if (formats2 == nullptr) {
            give_up("vkGetInstanceProcAddr(vkGetPhysicalDeviceSurfaceFormats2KHR)", 0);
        }
        VkPhysicalDeviceSurfaceInfo2KHR info = {};
        info.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SURFACE_INFO_2_KHR;
        info.surface = surface;
        expect(formats2(device, &info, &count, nullptr), "vkGetPhysicalDeviceSurfaceFormats2KHR(count)");
        if (count == 0 || count > kMaxFormats) {
            give_up("the number of formats", static_cast<int>(count));
        }
        VkSurfaceFormat2KHR listed[kMaxFormats] = {};
        for (uint32_t i = 0; i < count; ++i) {
            listed[i].sType = VK_STRUCTURE_TYPE_SURFACE_FORMAT_2_KHR;
        }
        expect(formats2(device, &info, &count, listed), "vkGetPhysicalDeviceSurfaceFormats2KHR(list)");
        for (uint32_t i = 0; i < count; ++i) {
            answer->formats[i] = listed[i].surfaceFormat;
        }
    } else {
        expect(vkGetPhysicalDeviceSurfaceFormatsKHR(device, surface, &count, nullptr),
               "vkGetPhysicalDeviceSurfaceFormatsKHR(count)");
        if (count == 0 || count > kMaxFormats) {
            give_up("the number of formats", static_cast<int>(count));
        }
        expect(vkGetPhysicalDeviceSurfaceFormatsKHR(device, surface, &count, answer->formats),
               "vkGetPhysicalDeviceSurfaceFormatsKHR(list)");
    }
    answer->count = count;
}

VkDevice create_device(VkPhysicalDevice physical, VkSurfaceKHR surface) {
    VkQueueFamilyProperties families[8] = {};
    uint32_t familyCount = 8;
    vkGetPhysicalDeviceQueueFamilyProperties(physical, &familyCount, families);
    uint32_t family = familyCount;
    for (uint32_t i = 0; i < familyCount; ++i) {
        VkBool32 supported = VK_FALSE;
        if (vkGetPhysicalDeviceSurfaceSupportKHR(physical, i, surface, &supported) == VK_SUCCESS &&
            supported == VK_TRUE && (families[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) != 0) {
            family = i;
            break;
        }
    }
    if (family == familyCount) {
        give_up("a queue family that presents", 0);
    }
    const float priority = 1.0f;
    VkDeviceQueueCreateInfo queue = {};
    queue.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    queue.queueFamilyIndex = family;
    queue.queueCount = 1;
    queue.pQueuePriorities = &priority;
    const char* extensions[] = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};
    VkDeviceCreateInfo info = {};
    info.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    info.queueCreateInfoCount = 1;
    info.pQueueCreateInfos = &queue;
    info.enabledExtensionCount = 1;
    info.ppEnabledExtensionNames = extensions;
    VkDevice device = VK_NULL_HANDLE;
    expect(vkCreateDevice(physical, &info, nullptr, &device), "vkCreateDevice");
    return device;
}

// The loader's function for `name`, or null where the instance is given none and need not be.
template <typename Query>
Query instance_query(VkInstance instance, const char* name, bool required, uint32_t* offered) {
    const auto query = reinterpret_cast<Query>(vkGetInstanceProcAddr(instance, name));
    if (query != nullptr) {
        // Before the call, so that a case that dies in it says which it was.
        printf("  calling %s\n", name);
        ++*offered;
    } else if (required) {
        give_up(name, 0);
    }
    return query;
}

// Calls every one of the seven queries the instance is given. `required`: it must be given all of them.
void ask_queries(VkInstance instance, VkPhysicalDevice physical, bool required) {
    uint32_t offered = 0;
    if (auto query = instance_query<PFN_vkGetPhysicalDeviceFeatures2>(instance, "vkGetPhysicalDeviceFeatures2",
                                                                      required, &offered)) {
        VkPhysicalDeviceFeatures2 features = {};
        features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
        query(physical, &features);
    }
    if (auto query = instance_query<PFN_vkGetPhysicalDeviceProperties2>(instance, "vkGetPhysicalDeviceProperties2",
                                                                        required, &offered)) {
        VkPhysicalDeviceProperties2 properties = {};
        properties.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
        query(physical, &properties);
    }
    if (auto query = instance_query<PFN_vkGetPhysicalDeviceFormatProperties2>(
                instance, "vkGetPhysicalDeviceFormatProperties2", required, &offered)) {
        VkFormatProperties2 properties = {};
        properties.sType = VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2;
        query(physical, VK_FORMAT_R8G8B8A8_UNORM, &properties);
    }
    if (auto query = instance_query<PFN_vkGetPhysicalDeviceImageFormatProperties2>(
                instance, "vkGetPhysicalDeviceImageFormatProperties2", required, &offered)) {
        VkPhysicalDeviceImageFormatInfo2 info = {};
        info.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2;
        info.format = VK_FORMAT_R8G8B8A8_UNORM;
        info.type = VK_IMAGE_TYPE_2D;
        info.tiling = VK_IMAGE_TILING_OPTIMAL;
        info.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        VkImageFormatProperties2 properties = {};
        properties.sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2;
        expect(query(physical, &info, &properties), "vkGetPhysicalDeviceImageFormatProperties2");
    }
    if (auto query = instance_query<PFN_vkGetPhysicalDeviceQueueFamilyProperties2>(
                instance, "vkGetPhysicalDeviceQueueFamilyProperties2", required, &offered)) {
        VkQueueFamilyProperties2 families[8] = {};
        for (VkQueueFamilyProperties2& family : families) {
            family.sType = VK_STRUCTURE_TYPE_QUEUE_FAMILY_PROPERTIES_2;
        }
        uint32_t count = 8;
        query(physical, &count, families);
    }
    if (auto query = instance_query<PFN_vkGetPhysicalDeviceMemoryProperties2>(
                instance, "vkGetPhysicalDeviceMemoryProperties2", required, &offered)) {
        VkPhysicalDeviceMemoryProperties2 properties = {};
        properties.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2;
        query(physical, &properties);
    }
    if (auto query = instance_query<PFN_vkGetPhysicalDeviceSparseImageFormatProperties2>(
                instance, "vkGetPhysicalDeviceSparseImageFormatProperties2", required, &offered)) {
        VkPhysicalDeviceSparseImageFormatInfo2 info = {};
        info.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SPARSE_IMAGE_FORMAT_INFO_2;
        info.format = VK_FORMAT_R8G8B8A8_UNORM;
        info.type = VK_IMAGE_TYPE_2D;
        info.samples = VK_SAMPLE_COUNT_1_BIT;
        info.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        info.tiling = VK_IMAGE_TILING_OPTIMAL;
        uint32_t count = 0;
        query(physical, &info, &count, nullptr);
    }
    printf("  %u of the seven queries offered\n", offered);
}

// A swapchain of every listed pair; each is destroyed before the next one, as the window takes one at a time.
void create_swapchains(VkPhysicalDevice physical, VkSurfaceKHR surface, const Answer& answer) {
    const VkDevice device = create_device(physical, surface);
    VkSurfaceCapabilitiesKHR capabilities = {};
    expect(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physical, surface, &capabilities),
           "vkGetPhysicalDeviceSurfaceCapabilitiesKHR");
    for (uint32_t i = 0; i < answer.count; ++i) {
        VkSwapchainCreateInfoKHR info = {};
        info.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
        info.surface = surface;
        info.minImageCount = capabilities.minImageCount < 3 ? 3 : capabilities.minImageCount;
        if (capabilities.maxImageCount != 0 && info.minImageCount > capabilities.maxImageCount) {
            info.minImageCount = capabilities.maxImageCount;
        }
        info.imageFormat = answer.formats[i].format;
        info.imageColorSpace = answer.formats[i].colorSpace;
        info.imageExtent = {static_cast<uint32_t>(kWindowSize), static_cast<uint32_t>(kWindowSize)};
        info.imageArrayLayers = 1;
        info.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        info.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
        info.preTransform = capabilities.currentTransform;
        info.compositeAlpha = VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
        info.presentMode = VK_PRESENT_MODE_FIFO_KHR;
        VkSwapchainKHR swapchain = VK_NULL_HANDLE;
        const VkResult result = vkCreateSwapchainKHR(device, &info, nullptr, &swapchain);
        if (result != VK_SUCCESS) {
            printf("  format %d, colour space %d: vkCreateSwapchainKHR failed: %d\n",
                   static_cast<int>(answer.formats[i].format), static_cast<int>(answer.formats[i].colorSpace),
                   static_cast<int>(result));
            _exit(1);
        }
        vkDestroySwapchainKHR(device, swapchain, nullptr);
    }
}

// The work of one case, in its own process. Ends the process: 0 when every step worked.
[[noreturn]] void run_case(const Case& one, int answerFd) {
    alarm(kCaseSeconds);
    const VkInstance instance = create_instance(one);
    uint32_t devices = 1;
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    const VkResult enumerated = vkEnumeratePhysicalDevices(instance, &devices, &physical);
    if ((enumerated != VK_SUCCESS && enumerated != VK_INCOMPLETE) || devices == 0) {
        give_up("vkEnumeratePhysicalDevices", static_cast<int>(enumerated));
    }
    if (one.queries || one.queriesOnly) {
        ask_queries(instance, physical, one.queries);
    }
    if (one.queriesOnly) {
        _exit(0);
    }
    const VkSurfaceKHR surface = one.surfaceless ? VK_NULL_HANDLE : create_surface(instance);

    Answer answer = {};
    list_formats(instance, physical, surface, one, &answer);
    printf("  %u formats:", answer.count);
    bool rgba8 = false;
    for (uint32_t i = 0; i < answer.count; ++i) {
        printf(" %d/%d", static_cast<int>(answer.formats[i].format), static_cast<int>(answer.formats[i].colorSpace));
        rgba8 = rgba8 || answer.formats[i].format == VK_FORMAT_R8G8B8A8_UNORM;
    }
    printf("\n");
    if (!rgba8) {
        give_up("R8G8B8A8_UNORM in the list", 0);
    }
    if (write(answerFd, &answer, sizeof(answer)) != static_cast<ssize_t>(sizeof(answer))) {
        give_up("writing the answer", -1);
    }
    if (!one.surfaceless) {
        create_swapchains(physical, surface, answer);
    }
    _exit(0);
}

bool is_24_bit(VkFormat format) {
    return format == VK_FORMAT_R8G8B8_UNORM || format == VK_FORMAT_R8G8B8_SRGB;
}

// Whether every pair of `one` is in `other`, in any order.
bool holds(const Answer& other, const Answer& one, bool without24Bit) {
    for (uint32_t i = 0; i < one.count; ++i) {
        if (without24Bit && is_24_bit(one.formats[i].format)) {
            continue;
        }
        bool found = false;
        for (uint32_t j = 0; j < other.count; ++j) {
            found = found || (one.formats[i].format == other.formats[j].format &&
                              one.formats[i].colorSpace == other.formats[j].colorSpace);
        }
        if (!found) {
            return false;
        }
    }
    return true;
}

// The loader asks about a 24-bit format only where this buffer is supported, with the usage it adds to the consumer's.
void check_buffer_offered() {
    AHardwareBuffer_Desc buffer = {};
    buffer.width = 1;
    buffer.height = 1;
    buffer.layers = 1;
    buffer.format = AHARDWAREBUFFER_FORMAT_R8G8B8_UNORM;
    buffer.usage = AHARDWAREBUFFER_USAGE_COMPOSER_OVERLAY | AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE |
                   AHARDWAREBUFFER_USAGE_GPU_FRAMEBUFFER;
    verdict(AHardwareBuffer_isSupported(&buffer) == 1, "buffer-offered",
            "no GPU-only R8G8B8_UNORM buffer is offered, so the loader asks the driver about no 24-bit image");
}

}  // namespace

int main() {
    Answer answers[kCaseCount] = {};
    bool answered[kCaseCount] = {};
    for (uint32_t i = 0; i < kCaseCount; ++i) {
        int ends[2] = {-1, -1};
        if (pipe(ends) != 0) {
            verdict(false, kCases[i].name, "no pipe");
            continue;
        }
        fflush(stdout);
        const pid_t child = fork();
        if (child == 0) {
            close(ends[0]);
            // Unbuffered, so that a case that dies leaves the notes it had printed.
            setvbuf(stdout, nullptr, _IONBF, 0);
            run_case(kCases[i], ends[1]);
        }
        close(ends[1]);
        // The answer is smaller than a pipe's buffer, so the case never waits for this read.
        ssize_t got = -1;
        if (child > 0) {
            do {
                got = read(ends[0], &answers[i], sizeof(Answer));
            } while (got < 0 && errno == EINTR);
        }
        answered[i] = got == static_cast<ssize_t>(sizeof(Answer));
        close(ends[0]);
        int status = 0;
        pid_t waited = -1;
        if (child > 0) {
            do {
                waited = waitpid(child, &status, 0);
            } while (waited < 0 && errno == EINTR);
        }
        char why[64] = {};
        if (child <= 0 || waited != child) {
            snprintf(why, sizeof(why), "the case's process could not be run");
        } else if (WIFSIGNALED(status)) {
            snprintf(why, sizeof(why), "the process died on signal %d", WTERMSIG(status));
        } else if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
            snprintf(why, sizeof(why), "a step failed");
        }
        verdict(why[0] == '\0', kCases[i].name, why);
    }

    // After the cases: a process that has asked the allocator holds a Binder state no child of it may use.
    check_buffer_offered();

    const char* why = "";
    if (!answered[kControl]) {
        why = "the control gave no list";
    }
    for (uint32_t i = 0; i < kCaseCount && why[0] == '\0'; ++i) {
        if (!kCases[i].plain) {
            continue;
        }
        if (!answered[i]) {
            why = "a 1.0 case gave no list";
        } else if (!holds(answers[kControl], answers[i], false) ||
                   !holds(answers[i], answers[kControl], !kCases[i].queries)) {
            printf("  %s differs from the control\n", kCases[i].name);
            why = "a 1.0 instance is not offered what a 1.1 instance is";
        }
    }
    verdict(why[0] == '\0', "same-formats", why);

    printf("%s: %d checks, %d failed\n", gTally.failed == 0 ? "PASS" : "FAIL", gTally.checks, gTally.failed);
    return gTally.failed == 0 ? 0 : 1;
}
