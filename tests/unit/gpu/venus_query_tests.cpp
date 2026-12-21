// SPDX-License-Identifier: GPL-2.0-or-later

// Physical device queries that name something the device does not have. An
// application may chain a query structure for a feature the device lacks, ask
// for an image format with an external handle type of none, and call a
// physical device entry point of an extension the device does not expose,
// which the loader hands out by name. The Venus guest driver answers all three
// and goes on serving the application: a structure it has nothing for is left
// alone, a handle type of none is no handle type, and an extension it does not
// expose has no properties. The renderer ends its context on a command its
// device does not expose, so a query that goes there ends the application. The
// answers a host driver gives are its own; it runs the first two as the
// control, and the third is asked of the Venus driver only.
//
// The same source is the host unit test and the guest probe of
// tests/integration/gpu/run_vulkan_probe.py: build it for the guest with
//   aarch64-linux-gnu-g++ -std=c++20 -O2 -Itests/unit/gpu -Itests/unit/require
//       -o PROBE tests/unit/gpu/venus_query_tests.cpp -lvulkan
// and name the result in UML_VENUS_QUERY_PROBE_BINARY.

#include "vulkan_draw_test.hpp"
#include "require.hpp"

#include <vulkan/vulkan_core.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace {

using uml::gpu::test::check;
using uml::gpu::test::instance_function;
using uml::gpu::test::structure;
using uml::testing::require;

class Device {
public:
    bool venus = false;
    bool requireVenus = false;

    Device() {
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
    }

    Device(const Device&) = delete;
    Device& operator=(const Device&) = delete;

    ~Device() {
        instance_function<PFN_vkDestroyInstance>(instance_, "vkDestroyInstance")(
            instance_, nullptr);
    }

    VkInstance instance() const {
        return instance_;
    }
    VkPhysicalDevice physical() const {
        return physical_;
    }

    bool lists(const char* extension) const {
        std::uint32_t count = 0;
        const auto enumerate = instance_function<PFN_vkEnumerateDeviceExtensionProperties>(
            instance_, "vkEnumerateDeviceExtensionProperties");
        check(enumerate(physical_, nullptr, &count, nullptr), "device extensions");
        std::vector<VkExtensionProperties> available(count);
        check(enumerate(physical_, nullptr, &count, available.data()), "device extensions");
        for (const auto& item : available) {
            if (std::strcmp(item.extensionName, extension) == 0)
                return true;
        }
        return false;
    }

private:
    VkInstance instance_{};
    VkPhysicalDevice physical_{};
};

// An image format asked about with an external handle type of none is asked
// about with none: the answer is the one the query gives without the
// structure, and the output structure for an external format is there to be
// filled in. Returns the queries made.
unsigned imageFormat(Device& device) {
    const auto query = instance_function<PFN_vkGetPhysicalDeviceImageFormatProperties2>(
        device.instance(), "vkGetPhysicalDeviceImageFormatProperties2");

    auto info = structure<VkPhysicalDeviceImageFormatInfo2>(
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2);
    info.format = VK_FORMAT_R8G8B8A8_UNORM;
    info.type = VK_IMAGE_TYPE_2D;
    info.tiling = VK_IMAGE_TILING_OPTIMAL;
    info.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
        VK_IMAGE_USAGE_TRANSFER_DST_BIT;

    auto plain = structure<VkImageFormatProperties2>(VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2);
    check(query(device.physical(), &info, &plain), "image format without an external handle type");

    auto external = structure<VkPhysicalDeviceExternalImageFormatInfo>(
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO);
    external.handleType = static_cast<VkExternalMemoryHandleTypeFlagBits>(0);
    info.pNext = &external;
    auto externalOut = structure<VkExternalImageFormatProperties>(
        VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES);
    auto none = structure<VkImageFormatProperties2>(VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2);
    none.pNext = &externalOut;
    check(query(device.physical(), &info, &none),
        "image format with an external handle type of none");
    require(
        none.imageFormatProperties.maxExtent.width == plain.imageFormatProperties.maxExtent.width &&
            none.imageFormatProperties.maxExtent.height ==
                plain.imageFormatProperties.maxExtent.height &&
            none.imageFormatProperties.maxMipLevels == plain.imageFormatProperties.maxMipLevels,
        "an external handle type of none changed the image format answer");

    // Without the output structure too, and again from what the driver kept.
    none.pNext = nullptr;
    check(query(device.physical(), &info, &none),
        "image format with a handle type of none, no output");
    return 3;
}

// A queue family asked about with a structure for a feature the device lacks.
// Each of the three below belongs to a feature of its own, which the renderer's
// device may have or not; the driver holds the properties of the ones it has,
// and answers the rest without them. Returns the families asked.
unsigned queueFamilies(Device& device) {
    const auto count = instance_function<PFN_vkGetPhysicalDeviceQueueFamilyProperties2>(
        device.instance(), "vkGetPhysicalDeviceQueueFamilyProperties2");
    std::uint32_t families = 0;
    count(device.physical(), &families, nullptr);
    require(families != 0, "no queue family");

    std::vector<VkQueueFamilyProperties2> properties(families);
    std::vector<VkQueueFamilyGlobalPriorityProperties> priorities(families);
    std::vector<VkQueueFamilyOwnershipTransferPropertiesKHR> ownership(families);
    std::vector<VkQueueFamilyOptimalImageTransferGranularityPropertiesKHR> granularity(families);
    for (std::uint32_t family = 0; family < families; ++family) {
        properties[family] =
            structure<VkQueueFamilyProperties2>(VK_STRUCTURE_TYPE_QUEUE_FAMILY_PROPERTIES_2);
        priorities[family] = structure<VkQueueFamilyGlobalPriorityProperties>(
            VK_STRUCTURE_TYPE_QUEUE_FAMILY_GLOBAL_PRIORITY_PROPERTIES);
        ownership[family] = structure<VkQueueFamilyOwnershipTransferPropertiesKHR>(
            VK_STRUCTURE_TYPE_QUEUE_FAMILY_OWNERSHIP_TRANSFER_PROPERTIES_KHR);
        granularity[family] = structure<VkQueueFamilyOptimalImageTransferGranularityPropertiesKHR>(
            VK_STRUCTURE_TYPE_QUEUE_FAMILY_OPTIMAL_IMAGE_TRANSFER_GRANULARITY_PROPERTIES_KHR);
        properties[family].pNext = &priorities[family];
        priorities[family].pNext = &ownership[family];
        ownership[family].pNext = &granularity[family];
    }
    count(device.physical(), &families, properties.data());
    for (std::uint32_t family = 0; family < families; ++family) {
        require(properties[family].queueFamilyProperties.queueCount != 0,
            "a queue family has no queue");
        require(properties[family].queueFamilyProperties.queueFlags != 0,
            "a queue family has no flags");
    }

    // Each structure alone too: the three do not guard one another.
    for (int which = 0; which < 3; ++which) {
        std::vector<VkQueueFamilyProperties2> alone(families);
        for (std::uint32_t family = 0; family < families; ++family) {
            alone[family] =
                structure<VkQueueFamilyProperties2>(VK_STRUCTURE_TYPE_QUEUE_FAMILY_PROPERTIES_2);
            priorities[family].pNext = nullptr;
            ownership[family].pNext = nullptr;
            granularity[family].pNext = nullptr;
            alone[family].pNext = which == 0 ? static_cast<void*>(&priorities[family])
                : which == 1                 ? static_cast<void*>(&ownership[family])
                                             : static_cast<void*>(&granularity[family]);
        }
        std::uint32_t asked = families;
        count(device.physical(), &asked, alone.data());
        require(asked == families, "the queue family count changed");
        for (std::uint32_t family = 0; family < families; ++family)
            require(
                alone[family].queueFamilyProperties.queueCount != 0, "a queue family has no queue");
    }
    return families;
}

struct ExtensionQueries {
    unsigned made = 0;
    unsigned unrouted = 0;
};

// The physical device commands of an extension are found by name from the
// instance. One the device does not expose has no properties to give, and
// asking for them does not reach the renderer, where a command for an
// extension its device lacks has no function behind it. Each returns whether
// the loader routes the command. The Venus driver is asked only: what a
// driver does with an extension it does not expose is its own.
PFN_vkVoidFunction find(Device& device, const char* name) {
    return vkGetInstanceProcAddr(device.instance(), name);
}

bool cooperativeMatrix(Device& device) {
    const auto query = reinterpret_cast<PFN_vkGetPhysicalDeviceCooperativeMatrixPropertiesKHR>(
        find(device, "vkGetPhysicalDeviceCooperativeMatrixPropertiesKHR"));
    if (query == nullptr)
        return false;
    std::uint32_t count = 99;
    require(
        query(device.physical(), &count, nullptr) == VK_SUCCESS, "cooperative matrix properties");
    std::printf("venus query: cooperative matrix is %s\n",
        device.lists(VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME) ? "exposed" : "not exposed");
    if (!device.lists(VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME))
        require(count == 0, "properties of an extension the device does not expose");
    return true;
}

bool fragmentShadingRates(Device& device) {
    const auto query = reinterpret_cast<PFN_vkGetPhysicalDeviceFragmentShadingRatesKHR>(
        find(device, "vkGetPhysicalDeviceFragmentShadingRatesKHR"));
    if (query == nullptr)
        return false;
    std::uint32_t count = 99;
    require(query(device.physical(), &count, nullptr) == VK_SUCCESS, "fragment shading rates");
    std::printf("venus query: fragment shading rate is %s\n",
        device.lists(VK_KHR_FRAGMENT_SHADING_RATE_EXTENSION_NAME) ? "exposed" : "not exposed");
    if (!device.lists(VK_KHR_FRAGMENT_SHADING_RATE_EXTENSION_NAME))
        require(count == 0, "shading rates of an extension the device does not expose");
    return true;
}

bool multisampleProperties(Device& device) {
    const auto query = reinterpret_cast<PFN_vkGetPhysicalDeviceMultisamplePropertiesEXT>(
        find(device, "vkGetPhysicalDeviceMultisamplePropertiesEXT"));
    if (query == nullptr)
        return false;
    auto properties =
        structure<VkMultisamplePropertiesEXT>(VK_STRUCTURE_TYPE_MULTISAMPLE_PROPERTIES_EXT);
    properties.maxSampleLocationGridSize = {99, 99};
    query(device.physical(), VK_SAMPLE_COUNT_4_BIT, &properties);
    std::printf("venus query: sample locations is %s\n",
        device.lists(VK_EXT_SAMPLE_LOCATIONS_EXTENSION_NAME) ? "exposed" : "not exposed");
    if (!device.lists(VK_EXT_SAMPLE_LOCATIONS_EXTENSION_NAME))
        require(properties.maxSampleLocationGridSize.width == 0 &&
                properties.maxSampleLocationGridSize.height == 0,
            "a sample location grid of an extension the device does not expose");
    return true;
}

bool descriptorSize(Device& device) {
    const auto query = reinterpret_cast<PFN_vkGetPhysicalDeviceDescriptorSizeEXT>(
        find(device, "vkGetPhysicalDeviceDescriptorSizeEXT"));
    if (query == nullptr)
        return false;
    const VkDeviceSize bytes = query(device.physical(), VK_DESCRIPTOR_TYPE_SAMPLER);
    std::printf("venus query: descriptor heap is %s\n",
        device.lists(VK_EXT_DESCRIPTOR_HEAP_EXTENSION_NAME) ? "exposed" : "not exposed");
    if (!device.lists(VK_EXT_DESCRIPTOR_HEAP_EXTENSION_NAME))
        require(bytes == 0, "a descriptor size of an extension the device does not expose");
    return true;
}

}  // namespace

// A section named on the command line runs alone, which tells the sections
// apart when a driver fails more than one: image, queue, or extension, which is
// the four commands cooperative, shading, multisample and descriptor. A driver
// that sends one of them to the renderer ends the host process, so a run that
// names them separately finds which.
int main(int argc, char** argv) {
    try {
        const std::vector<std::string_view> chosen(argv + 1, argv + argc);
        const std::set<std::string_view> known{
            "image", "queue", "extension", "cooperative", "shading", "multisample", "descriptor"};
        for (const auto name : chosen)
            require(known.contains(name), "an unknown section: " + std::string(name));
        const auto wanted = [&](std::string_view name) {
            return chosen.empty() || std::ranges::find(chosen, name) != chosen.end();
        };

        Device device;
        unsigned formats = 0;
        unsigned families = 0;
        ExtensionQueries extensions;
        if (wanted("image"))
            formats = imageFormat(device);
        if (wanted("queue"))
            families = queueFamilies(device);
        if (device.venus) {
            const auto ask = [&](std::string_view name, bool (*query)(Device&)) {
                if (!wanted(name) && !wanted("extension"))
                    return;
                if (query(device))
                    ++extensions.made;
                else
                    ++extensions.unrouted;
            };
            ask("cooperative", cooperativeMatrix);
            ask("shading", fragmentShadingRates);
            ask("multisample", multisampleProperties);
            ask("descriptor", descriptorSize);
        }
        std::printf("PASS venus query: %u image format queries, %u queue families, "
                    "%u extension queries (%u not routed by the loader)\n",
            formats, families, extensions.made, extensions.unrouted);
        if (device.requireVenus && chosen.empty())
            require(extensions.made != 0, "the loader routes none of the extension queries");
        return 0;
    } catch (const std::exception& error) {
        std::printf("FAIL venus query: %s\n", error.what());
        return 1;
    }
}
