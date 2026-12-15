// SPDX-License-Identifier: GPL-2.0-or-later

// A guest does not hold an application to the instance version it created:
// the Venus driver lets the application enable the features of a newer core
// version that the device supports, and forwards the commands they bring. An
// application that creates a 1.1 instance, enables synchronization2 through
// VkPhysicalDeviceVulkan13Features and calls vkQueueSubmit2 sends a command
// that the renderer used to hold as missing, because it created the host
// instance at the application's version and gated the host's core commands by
// it; a missing command ends the guest's context. The same holds one version
// up on a host whose instance level is below its device level, such as
// KosmicKrisp (instance 1.3, device 1.4): a host instance created at the
// library's instance version leaves the 1.4 core commands missing for a
// guest instance below 1.4.
//
// The renderer creates the host instance at the highest version it serves, or
// at the application's when that is higher; the device's own version bounds
// the commands the table holds. Each row brings a context up with an instance
// of the version it names and a device that enables one feature the way it
// names, then sends the core command that feature brings and requires an
// answer and a live context:
//
//  - on a 1.1 and on a 1.2 instance, synchronization2 enabled through the
//    Vulkan 1.3 feature structure, and vkQueueSubmit2 of a buffer with no
//    command;
//  - on a 1.3 instance, the same (the control that worked before);
//  - on a 1.1 instance, synchronization2 enabled through
//    VK_KHR_synchronization2 and its feature structure, whose
//    vkQueueSubmit2KHR is the same Venus command (the other control that
//    worked before); and
//  - on a 1.1 and on a 1.3 instance, maintenance5 enabled through the Vulkan
//    1.4 feature structure, and vkGetRenderingAreaGranularity, a command that
//    became core in 1.4; on a 1.4 instance, the same (the control that worked
//    before).
//
// A row runs only when the host advertises what it enables: the physical
// device's version, the feature (vkGetPhysicalDeviceFeatures2) and the
// extension (vkEnumerateDeviceExtensionProperties) are read apart, the way a
// guest reads them, and a row whose route the host does not advertise is
// skipped, with the reason. Once the host advertises a route, the renderer has
// to create a device that enables it: a refusal of an advertised feature or
// extension, a lost context, a reply to another command or any other device
// creation error is a failure.
//
// What the guest reads of the versions does not follow the version of the host
// instance: vkEnumerateInstanceVersion and the physical device's apiVersion
// answer the same for an instance created at 1.1 as for one created at 1.3.
//
// The test drives the real vkr renderer in-process against the real host Vulkan
// driver and submits hand-encoded Venus command streams, in the style of
// venus_bind_failure_tests.cpp. It is skipped (status 77) when the host offers
// none of the rows' prerequisites.

#include "require.hpp"
#include "venus_row_runner.hpp"

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {

using uml::testing::require;

using namespace uml::gpu::testing::venus;

// The object ids the guest assigns.
enum Id : std::uint64_t {
    instanceId = 1, physDevId = 2, deviceId = 3, queueId = 4, poolId = 50,
    cmdBufId = 60,
};

// VK_STRUCTURE_TYPE_DEVICE_QUEUE_TIMELINE_INFO_MESA, a structure of the Venus
// protocol that the Vulkan headers do not have, and a timeline of the queue
// that the renderer requires of a queue the guest retrieves.
constexpr std::uint32_t queueTimelineInfoType = 1000384005;
constexpr std::uint32_t queueRing = 1;

constexpr std::uint32_t skippedExitCode = 77;

// How the application turns a feature on, and the command that feature brings.
enum class Route {
    core13Feature,   // synchronization2 through VkPhysicalDeviceVulkan13Features; vkQueueSubmit2
    extension,       // synchronization2 through VK_KHR_synchronization2; vkQueueSubmit2KHR
    core14Feature,   // maintenance5 through VkPhysicalDeviceVulkan14Features;
                     // vkGetRenderingAreaGranularity
};

constexpr std::array<Route, 3> routes {
    Route::core13Feature, Route::extension, Route::core14Feature};

[[nodiscard]] DeviceExtras extrasFor(Route route)
{
    DeviceExtras extras;
    switch (route) {
    case Route::core13Feature:
        extras.vulkan13Synchronization2 = true;
        break;
    case Route::extension:
        extras.extensions = {VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME};
        extras.features = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES};
        break;
    case Route::core14Feature:
        extras.vulkan14Maintenance5 = true;
        break;
    }
    return extras;
}

// The version a route's feature or command became core, which the host's
// physical device must reach for the route to apply.
[[nodiscard]] std::uint32_t deviceVersionFor(Route route)
{
    switch (route) {
    case Route::core13Feature: return VK_API_VERSION_1_3;
    case Route::extension: return VK_API_VERSION_1_1;
    case Route::core14Feature: return VK_API_VERSION_1_4;
    }
    return VK_API_VERSION_1_4;
}

// The instance version of the control that shows the host offers a route.
[[nodiscard]] std::uint32_t controlVersionFor(Route route)
{
    return route == Route::core14Feature ? VK_API_VERSION_1_4 : VK_API_VERSION_1_3;
}

// The queue the guest retrieves, and a command buffer with nothing recorded.
void encodeQueueAndCommandBuffer(Stream& s)
{
    s.command(getDeviceQueue2);
    s.u64(deviceId);
    s.ptr(true);
    s.u32(VK_STRUCTURE_TYPE_DEVICE_QUEUE_INFO_2);
    s.ptr(true); s.u32(queueTimelineInfoType); s.ptr(false); s.u32(queueRing);
    s.u32(0); s.u32(0); s.u32(0);   // flags, queue family, queue index
    s.ptr(true); s.u64(queueId);

    s.command(createCommandPool);
    s.u64(deviceId);
    s.ptr(true);
    s.u32(VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO); s.u64(0);
    s.u32(0); s.u32(0);
    s.ptr(false);
    s.ptr(true); s.u64(poolId);

    s.command(allocateCommandBuffers);
    s.u64(deviceId);
    s.ptr(true);
    s.u32(VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO); s.u64(0);
    s.u64(poolId); s.u32(VK_COMMAND_BUFFER_LEVEL_PRIMARY); s.u32(1);
    s.arraySize(1); s.u64(cmdBufId);

    s.command(beginCommandBuffer);
    s.u64(cmdBufId);
    s.ptr(true);
    s.u32(VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO); s.u64(0);
    s.u32(0); s.ptr(false);

    s.command(endCommandBuffer);
    s.u64(cmdBufId);
}

// vkQueueSubmit2 of one submission of the one command buffer, with no
// semaphore and no fence, asking for the reply.
void encodeSubmit2(Stream& s)
{
    s.command(queueSubmit2, true);
    s.u64(queueId);
    s.u32(1);                               // submitCount
    s.arraySize(1);
    s.u32(VK_STRUCTURE_TYPE_SUBMIT_INFO_2); s.ptr(false);
    s.u32(0);                               // flags
    s.u32(0); s.arraySize(0);               // wait semaphores
    s.u32(1); s.arraySize(1);               // command buffers
    s.u32(VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO); s.ptr(false);
    s.u64(cmdBufId); s.u32(0);              // the buffer, deviceMask
    s.u32(0); s.arraySize(0);               // signal semaphores
    s.u64(0);                               // fence
}

// vkGetRenderingAreaGranularity for one colour attachment, asking for the
// reply.
void encodeRenderingAreaQuery(Stream& s)
{
    s.command(getRenderingAreaGranularity, true);
    s.u64(deviceId);
    s.ptr(true);
    s.u32(VK_STRUCTURE_TYPE_RENDERING_AREA_INFO); s.ptr(false);
    s.u32(0);                               // viewMask
    s.u32(1); s.arraySize(1); s.u32(VK_FORMAT_R8G8B8A8_UNORM);
    s.u32(VK_FORMAT_UNDEFINED);             // depth
    s.u32(VK_FORMAT_UNDEFINED);             // stencil
    s.ptr(true);                            // pGranularity, an output
}

enum class Outcome {
    passed,
    failed,
    skipped,
};

struct Case {
    const char* name;
    std::uint32_t instanceVersion;
    Route route;
};

// What the renderer said to the creation of a route's device.
enum class Creation {
    created,
    refused,     // VK_ERROR_FEATURE_NOT_PRESENT or VK_ERROR_EXTENSION_NOT_PRESENT
    failed,      // the context was lost, another command answered, or another error
};

// Brings a context up with an instance at `instanceVersion` and creates the
// device a route names on it.
[[nodiscard]] Creation createRouteDevice(
    Session& session, Route route, std::uint32_t instanceVersion)
{
    Stream device;
    encodeCreateDevice(device, physDevId, deviceId, extrasFor(route), true);
    const Answer created = session.ask(device);
    if (!created.submitted) {
        std::fprintf(stderr, "  the renderer lost the context creating the device"
            " (instance %u.%u)\n", VK_API_VERSION_MAJOR(instanceVersion),
            VK_API_VERSION_MINOR(instanceVersion));
        return Creation::failed;
    }
    if (created.command != static_cast<std::int32_t>(createDevice)) {
        std::fprintf(stderr, "  the reply to vkCreateDevice names command %d\n",
            created.command);
        return Creation::failed;
    }
    if (created.result == VK_SUCCESS)
        return Creation::created;
    if (created.result == VK_ERROR_FEATURE_NOT_PRESENT
        || created.result == VK_ERROR_EXTENSION_NOT_PRESENT) {
        std::fprintf(stderr, "  vkCreateDevice answered %d\n", created.result);
        return Creation::refused;
    }
    std::fprintf(stderr, "  vkCreateDevice answered %d, an error that is neither a "
        "missing feature nor a missing extension\n", created.result);
    return Creation::failed;
}

// What the host's physical device advertises of a route and the renderer does
// with it, once.
struct Availability {
    bool known = false;
    bool usable = false;      // advertised, and a device that enables it was created
    bool failed = false;      // the route could not be read, or the renderer refused it
    std::string reason;
};

// What a guest reads of the versions, before it creates a device.
struct Versions {
    std::uint32_t instance = 0;   // vkEnumerateInstanceVersion
    std::uint32_t device = 0;     // the physical device's apiVersion
};

// A context with an instance created at instanceVersion, and what its guest
// reads of the versions.
[[nodiscard]] Versions readVersions(std::uint32_t ctxId, std::uint32_t instanceVersion)
{
    Session session(ctxId, [&](Stream& s) {
        encodeInstance(s, instanceVersion, instanceId, physDevId);
    });

    // The reply to vkEnumerateInstanceVersion: command type, VkResult, the
    // pointer to the version, the version.
    Stream instanceQuery;
    instanceQuery.command(enumerateInstanceVersion, true);
    instanceQuery.ptr(true);
    const Answer instanceAnswer = session.ask(instanceQuery);
    require(instanceAnswer.submitted && instanceAnswer.result == VK_SUCCESS,
        "vkEnumerateInstanceVersion was not answered");

    // The reply to vkGetPhysicalDeviceProperties: command type, the pointer to
    // the properties, and the properties, which start with apiVersion.
    Stream deviceQuery;
    deviceQuery.command(getPhysicalDeviceProperties, true);
    deviceQuery.u64(physDevId);
    deviceQuery.ptr(true);
    const Answer deviceAnswer = session.ask(deviceQuery);
    require(deviceAnswer.submitted, "vkGetPhysicalDeviceProperties was not answered");

    Versions versions;
    std::memcpy(&versions.instance, instanceAnswer.raw.data() + 16, sizeof(std::uint32_t));
    std::memcpy(&versions.device, deviceAnswer.raw.data() + 12, sizeof(std::uint32_t));
    return versions;
}

[[nodiscard]] bool plausible(const Versions& versions)
{
    return VK_API_VERSION_MAJOR(versions.instance) == 1
        && VK_API_VERSION_MINOR(versions.instance) >= 1
        && VK_API_VERSION_MAJOR(versions.device) == 1
        && VK_API_VERSION_MINOR(versions.device) >= 1
        && VK_API_VERSION_MINOR(versions.device) <= 4;
}

// The VkBool32 fields of one feature structure, and VkPhysicalDeviceFeatures'
// robustBufferAccess, which every conformant device supports.
struct FeatureRead {
    bool ok = false;
    std::vector<std::uint32_t> fields;
};

// vkGetPhysicalDeviceFeatures2 with the one structure of type `type` chained,
// whose `fieldCount` fields are all VkBool32. The reply holds the command, the
// pointer to the features, their type, the chained structure's pointer, type
// and own chain pointer, its fields, and VkPhysicalDeviceFeatures, which
// starts with robustBufferAccess.
[[nodiscard]] FeatureRead readFeatures(
    Session& session, std::uint32_t type, std::size_t fieldCount)
{
    Stream query;
    query.command(getPhysicalDeviceFeatures2, true);
    query.u64(physDevId);
    query.ptr(true);
    query.u32(VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2);
    query.ptr(true); query.u32(type); query.ptr(false);
    const Answer answer = session.ask(query);
    FeatureRead read;
    if (!answer.submitted
        || answer.command != static_cast<std::int32_t>(getPhysicalDeviceFeatures2)) {
        std::fprintf(stderr, "  vkGetPhysicalDeviceFeatures2 was not answered (submitted=%d"
            " command=%d)\n", answer.submitted ? 1 : 0, answer.command);
        return read;
    }
    const std::uint8_t* reply = session.replyData();
    const auto u32At = [&](std::size_t offset) {
        std::uint32_t value = 0;
        std::memcpy(&value, reply + offset, sizeof(value));
        return value;
    };
    const auto u64At = [&](std::size_t offset) {
        std::uint64_t value = 0;
        std::memcpy(&value, reply + offset, sizeof(value));
        return value;
    };
    if (u64At(4) == 0 || u32At(12) != VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2
        || u64At(16) == 0 || u32At(24) != type || u64At(28) != 0) {
        std::fprintf(stderr, "  the reply to vkGetPhysicalDeviceFeatures2 is not laid out as"
            " the protocol says\n");
        return read;
    }
    for (std::size_t i = 0; i < fieldCount; ++i)
        read.fields.push_back(u32At(36 + 4 * i));
    read.fields.push_back(u32At(36 + 4 * fieldCount));   // robustBufferAccess
    for (const std::uint32_t value : read.fields) {
        if (value > 1) {
            std::fprintf(stderr, "  a feature of the reply is %u, not a VkBool32\n", value);
            return read;
        }
    }
    if (read.fields.back() != 1) {
        std::fprintf(stderr, "  the reply does not report robustBufferAccess, so it was not"
            " decoded where the protocol puts the features\n");
        return read;
    }
    read.fields.pop_back();
    read.ok = true;
    return read;
}

// The reply stream's size for a context that lists a device's extensions: each
// property is 268 bytes in the reply, and a device lists a hundred or more.
constexpr std::uint64_t extensionReplyBytes = 1 << 18;

// The extensions the physical device lists to a guest, as the two calls of
// vkEnumerateDeviceExtensionProperties give them: the count, then that many
// properties. The reply holds the command, the VkResult, the pointer to the
// count, the count, the array's size, and each property as its name array's
// size, the 256 bytes of the name and its specVersion.
[[nodiscard]] bool readExtensions(Session& session, std::vector<std::string>& names)
{
    Stream count;
    count.command(enumerateDeviceExtensionProperties, true);
    count.u64(physDevId);
    count.arraySize(0);                     // no layer
    count.ptr(true); count.u32(0);          // pPropertyCount
    count.arraySize(0);                     // no properties
    const Answer counted = session.ask(count);
    if (!counted.submitted
        || counted.command != static_cast<std::int32_t>(enumerateDeviceExtensionProperties)
        || counted.result != VK_SUCCESS) {
        std::fprintf(stderr, "  the count of the device's extensions was not answered\n");
        return false;
    }
    std::uint32_t number = 0;
    std::memcpy(&number, counted.raw.data() + 16, sizeof(number));

    Stream list;
    list.command(enumerateDeviceExtensionProperties, true);
    list.u64(physDevId);
    list.arraySize(0);
    list.ptr(true); list.u32(number);
    list.arraySize(number);
    const Answer listed = session.ask(list);
    if (!listed.submitted
        || listed.command != static_cast<std::int32_t>(enumerateDeviceExtensionProperties)
        || listed.result != VK_SUCCESS) {
        std::fprintf(stderr, "  the device's extensions were not answered\n");
        return false;
    }
    constexpr std::size_t firstProperty = 28;
    constexpr std::size_t propertySize = 8 + VK_MAX_EXTENSION_NAME_SIZE + 4;
    const std::uint8_t* reply = session.replyData();
    std::uint64_t listedNumber = 0;
    std::memcpy(&listedNumber, reply + 20, sizeof(listedNumber));
    if (listedNumber != number || firstProperty + number * propertySize > extensionReplyBytes) {
        std::fprintf(stderr, "  the reply to vkEnumerateDeviceExtensionProperties lists %llu"
            " properties, not the %u counted\n",
            static_cast<unsigned long long>(listedNumber), number);
        return false;
    }
    for (std::uint32_t i = 0; i < number; ++i) {
        const std::uint8_t* property = reply + firstProperty + i * propertySize;
        std::uint64_t size = 0;
        std::memcpy(&size, property, sizeof(size));
        const char* name = reinterpret_cast<const char*>(property + 8);
        if (size != VK_MAX_EXTENSION_NAME_SIZE
            || std::memchr(name, 0, VK_MAX_EXTENSION_NAME_SIZE) == nullptr) {
            std::fprintf(stderr, "  property %u of the extension list is not laid out as the"
                " protocol says\n", i);
            return false;
        }
        names.emplace_back(name);
    }
    return true;
}

// Whether the host's device advertises what a route enables, read on a context
// whose instance is the control's. `reason` says what is missing, or what could
// not be read.
enum class Advertised {
    yes,
    no,
    unreadable,
};

[[nodiscard]] Advertised advertisedByHost(Session& session, Route route, std::string& reason)
{
    switch (route) {
    case Route::core13Feature: {
        // robustImageAccess to maintenance4; synchronization2 is the tenth.
        const FeatureRead read =
            readFeatures(session, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, 15);
        if (!read.ok) {
            reason = "the Vulkan 1.3 features could not be read";
            return Advertised::unreadable;
        }
        if (read.fields[9] != VK_TRUE) {
            reason = "the host does not advertise synchronization2 in the Vulkan 1.3 features";
            return Advertised::no;
        }
        return Advertised::yes;
    }
    case Route::core14Feature: {
        // globalPriorityQuery to pushDescriptor; maintenance5 is the sixteenth.
        const FeatureRead read =
            readFeatures(session, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_4_FEATURES, 21);
        if (!read.ok) {
            reason = "the Vulkan 1.4 features could not be read";
            return Advertised::unreadable;
        }
        if (read.fields[15] != VK_TRUE) {
            reason = "the host does not advertise maintenance5 in the Vulkan 1.4 features";
            return Advertised::no;
        }
        return Advertised::yes;
    }
    case Route::extension: {
        std::vector<std::string> names;
        if (!readExtensions(session, names)) {
            reason = "the device's extensions could not be read";
            return Advertised::unreadable;
        }
        bool listed = false;
        for (const std::string& name : names)
            listed = listed || name == VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME;
        if (!listed) {
            reason = "the host does not list VK_KHR_synchronization2";
            return Advertised::no;
        }
        const FeatureRead read =
            readFeatures(session, VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES, 1);
        if (!read.ok) {
            reason = "the synchronization2 features could not be read";
            return Advertised::unreadable;
        }
        if (read.fields[0] != VK_TRUE) {
            reason = "the host does not advertise the synchronization2 feature";
            return Advertised::no;
        }
        return Advertised::yes;
    }
    }
    return Advertised::unreadable;
}

// Probes one route: the physical device reaches the version the route needs,
// the host advertises the route's feature and extension, and then the renderer
// creates a device that enables them on the control's instance. A route the
// host does not advertise is not usable; one it advertises and the renderer
// refuses is a failure.
[[nodiscard]] Availability probeRoute(
    std::uint32_t ctxId, Route route, std::uint32_t hostDeviceVersion)
{
    Availability availability;
    availability.known = true;
    if (hostDeviceVersion < deviceVersionFor(route)) {
        availability.reason = "the physical device is below Vulkan "
            + std::to_string(VK_API_VERSION_MAJOR(deviceVersionFor(route))) + "."
            + std::to_string(VK_API_VERSION_MINOR(deviceVersionFor(route)));
        return availability;
    }
    const std::uint32_t version = controlVersionFor(route);
    Session session(ctxId, [&](Stream& s) {
        encodeInstance(s, version, instanceId, physDevId);
    }, replyResourceId, extensionReplyBytes);
    switch (advertisedByHost(session, route, availability.reason)) {
    case Advertised::yes:
        break;
    case Advertised::no:
        return availability;
    case Advertised::unreadable:
        availability.failed = true;
        return availability;
    }
    switch (createRouteDevice(session, route, version)) {
    case Creation::created:
        availability.usable = true;
        break;
    case Creation::refused:
        availability.failed = true;
        availability.reason = "the host advertises the route, and the renderer refused to "
            "create a device that enables it";
        break;
    case Creation::failed:
        availability.failed = true;
        availability.reason = "the device of an advertised route could not be created";
        break;
    }
    return availability;
}

// Brings a context up with an instance at the row's version, a device that
// enables the route's feature, sends the command the route names, and returns
// whether it was answered and the context stayed live.
[[nodiscard]] Outcome runCase(std::uint32_t ctxId, const Case& row)
{
    Session session(ctxId, [&](Stream& s) {
        encodeInstance(s, row.instanceVersion, instanceId, physDevId);
    });

    // The host advertised this device and the control created it, so a refusal
    // now is the renderer's.
    if (createRouteDevice(session, row.route, row.instanceVersion) != Creation::created)
        return Outcome::failed;

    if (row.route == Route::core14Feature) {
        Stream query;
        encodeRenderingAreaQuery(query);
        const Answer answer = session.ask(query);
        // The reply: command type, the pointer to the granularity, the width
        // and the height.
        std::uint32_t granularity[2] {};
        std::memcpy(granularity, answer.raw.data() + 12, sizeof(granularity));
        std::fprintf(stderr,
            "  vkGetRenderingAreaGranularity: submitted=%d command=%d granularity=%ux%u\n",
            answer.submitted ? 1 : 0, answer.command, granularity[0], granularity[1]);
        if (!answer.submitted) {
            std::fprintf(stderr,
                "  the renderer lost the context at vkGetRenderingAreaGranularity\n");
            return Outcome::failed;
        }
        return answer.command == static_cast<std::int32_t>(getRenderingAreaGranularity)
                && granularity[0] != 0 && granularity[1] != 0
            ? Outcome::passed
            : Outcome::failed;
    }

    Stream prepare;
    encodeQueueAndCommandBuffer(prepare);
    if (!session.send(prepare)) {
        std::fprintf(stderr, "  the context was lost preparing the queue and the buffer\n");
        return Outcome::failed;
    }

    Stream submit;
    encodeSubmit2(submit);
    const Answer answer = session.ask(submit);
    std::fprintf(stderr, "  vkQueueSubmit2: submitted=%d command=%d result=%d\n",
        answer.submitted ? 1 : 0, answer.command, answer.result);
    if (!answer.submitted) {
        std::fprintf(stderr, "  the renderer lost the context at vkQueueSubmit2\n");
        return Outcome::failed;
    }
    return answer.command == static_cast<std::int32_t>(queueSubmit2)
            && answer.result == VK_SUCCESS
        ? Outcome::passed
        : Outcome::failed;
}

constexpr Case cases[] = {
    // The defects: a feature of core 1.3 on an instance of an earlier version,
    // and one of core 1.4 on an instance below 1.4.
    {"core-feature-on-1-1-instance", VK_API_VERSION_1_1, Route::core13Feature},
    {"core-feature-on-1-2-instance", VK_API_VERSION_1_2, Route::core13Feature},
    {"core-14-feature-on-1-1-instance", VK_API_VERSION_1_1, Route::core14Feature},
    {"core-14-feature-on-1-3-instance", VK_API_VERSION_1_3, Route::core14Feature},
    // Controls that worked before: the host instance was at the version the
    // command needs.
    {"core-feature-on-1-3-instance", VK_API_VERSION_1_3, Route::core13Feature},
    {"core-14-feature-on-1-4-instance", VK_API_VERSION_1_4, Route::core14Feature},
    {"extension-on-1-1-instance", VK_API_VERSION_1_1, Route::extension},
};

} // namespace

// With no argument every row runs; with a row's name, that row alone, and
// with "versions", the row for what the guest reads.
int main(int argc, char** argv)
{
    const vkr_renderer_callbacks callbacks {
        .debug_logger = logRenderer,
        .retire_fence = retireFence,
        .context_fatal = contextFatal,
    };
    require(vkr_renderer_init(
                vkrRendererThreadSync | vkrRendererAsyncFenceCb, &callbacks),
        "the Venus renderer could not be initialised");

    std::uint32_t ctxId = 1;
    std::uint32_t failures = 0;
    std::uint32_t rowsRun = 0;
    std::uint32_t rowsSkipped = 0;
    bool ran = false;

    // What a guest reads, from an instance created at each of two versions.
    const Versions fromOld = readVersions(ctxId++, VK_API_VERSION_1_1);
    const Versions fromNew = readVersions(ctxId++, VK_API_VERSION_1_3);

    std::array<Availability, routes.size()> availability {};

    for (const Case& row : cases) {
        if (argc > 1 && std::strcmp(argv[1], row.name) != 0)
            continue;
        ran = true;
        std::fprintf(stderr, "row: %s\n", row.name);

        Availability& route = availability[static_cast<std::size_t>(row.route)];
        if (!route.known)
            route = probeRoute(ctxId++, row.route, fromNew.device);
        if (route.failed) {
            std::fprintf(stderr, "  FAILED: %s\n", route.reason.c_str());
            ++failures;
            continue;
        }
        if (!route.usable) {
            std::fprintf(stderr, "  skipped: %s\n", route.reason.c_str());
            ++rowsSkipped;
            continue;
        }

        ++rowsRun;
        const Outcome outcome = runCase(ctxId++, row);
        std::fprintf(stderr, "  %s\n", outcome == Outcome::passed ? "passed" : "FAILED");
        if (outcome != Outcome::passed)
            ++failures;
    }

    if (argc <= 1 || std::strcmp(argv[1], "versions") == 0) {
        ran = true;
        std::fprintf(stderr, "row: versions\n");
        std::fprintf(stderr,
            "  guest reads, instance created at 1.1: instance %u.%u device %u.%u\n",
            VK_API_VERSION_MAJOR(fromOld.instance), VK_API_VERSION_MINOR(fromOld.instance),
            VK_API_VERSION_MAJOR(fromOld.device), VK_API_VERSION_MINOR(fromOld.device));
        std::fprintf(stderr,
            "  guest reads, instance created at 1.3: instance %u.%u device %u.%u\n",
            VK_API_VERSION_MAJOR(fromNew.instance), VK_API_VERSION_MINOR(fromNew.instance),
            VK_API_VERSION_MAJOR(fromNew.device), VK_API_VERSION_MINOR(fromNew.device));
        const bool same = fromOld.instance == fromNew.instance
            && fromOld.device == fromNew.device;
        const bool sane = plausible(fromOld) && plausible(fromNew);
        std::fprintf(stderr, "  %s\n", same && sane ? "passed" : "FAILED");
        if (!same || !sane)
            ++failures;
    }

    require(ran, "no row has the name given");
    std::fprintf(stderr, "rows: %u run, %u skipped, %u failed\n", rowsRun, rowsSkipped,
        failures);
    vkr_renderer_fini();
    require(failures == 0, "a core command that the host supports was refused, or "
        "the versions a guest reads depend on the instance it created");
    if (rowsRun == 0 && rowsSkipped > 0) {
        std::fprintf(stderr, "the host offers no row's prerequisite; skipping\n");
        return skippedExitCode;
    }
    return 0;
}
