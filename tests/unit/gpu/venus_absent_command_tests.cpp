// SPDX-License-Identifier: GPL-2.0-or-later

// A guest app must not be able to end the emulator. The renderer in the host
// process calls the host Vulkan driver through proc tables it fills when an
// object comes up, and a guest sends a command whether or not the host has it.
// A table entry that is NULL stands for a command the driver does not expose,
// and the renderer points it at a function that ends the guest's context, so
// that is the one context lost. Mesa's Vulkan runtime, which is the host
// driver, breaks that for the commands of a physical device: it answers a
// physical-device command of an extension with a forwarding entry point even
// when the device lacks the extension, so the entry was never NULL and calling
// it jumped to address zero, ending the host process. A guest app that asks
// vkGetPhysicalDeviceCooperativeMatrixPropertiesKHR or
// vkGetPhysicalDeviceFragmentShadingRatesKHR of a device without the
// extension, which an app does when it did not check the extension first,
// ended the whole emulator.
//
// Each row sends one such command straight to the renderer, as a guest does,
// with a second context that stays up beside the first. The renderer must not
// end the host:
//
//  - vkGetPhysicalDeviceCalibrateableTimeDomainsKHR,
//    vkGetPhysicalDeviceCooperativeMatrixPropertiesKHR and
//    vkGetPhysicalDeviceFragmentShadingRatesKHR, which count what the device
//    offers, answer VK_SUCCESS with a count of zero when the device was not
//    offered the extension (whatever count the guest sent), and the host
//    driver's own answer when it was;
//  - vkGetPhysicalDeviceMultisamplePropertiesEXT answers a grid of zero by
//    zero when the extension was not offered, and the driver's answer when it
//    was;
//  - vkGetPhysicalDeviceDescriptorSizeEXT has no empty answer, so it ends the
//    guest's context when the extension was not offered, and is answered when
//    it was;
//  - a device command the device did not enable (vkGetCalibratedTimestampsKHR)
//    and a command buffer command of an extension the device did not enable
//    (vkCmdSetDepthClampEnableEXT) end the guest's context;
//  - vkCmdDrawMeshTasksIndirect2EXT and vkCmdDrawMeshTasksIndirectCount2EXT,
//    which VK_KHR_device_address_commands defines and which also need
//    VK_EXT_mesh_shader, end the guest's context on a device that enabled only
//    the first. The host driver hands out an entry point for either one when
//    the first is enabled, and the entry forwards to a function the driver
//    does not have when it lacks the second, so the earlier fill of NULL
//    entries never saw it and the call jumped to address zero;
//  - vkCreateAccelerationStructure2KHR, which the same extension defines for
//    VK_KHR_acceleration_structure, ends the guest's context on a device that
//    enabled only VK_KHR_device_address_commands, which is every device that
//    was not offered ray tracing.
//
// The renderer offers the guest the extensions the host driver implements, so
// whether a row finds its extension offered depends on the host; the row reads
// the list the guest reads and expects the answer that goes with it, and the
// rows of the extensions that the host lacks are the ones that crashed. In
// every row the other context still answers a query afterwards, and a context
// that was not ended answers one too. The instance-level commands (destroying
// an instance and enumerating its physical devices and groups) are core
// Vulkan, which any host that created an instance serves, so no command of
// that level can be absent on a real host driver and no row exists for it.
//
// The test drives the real vkr renderer in-process against the real host
// Vulkan driver with hand-encoded Venus command streams. Each row runs in a
// child process under Guard Malloc, as venus_row_runner.hpp describes, so that
// a row that ends the host fails the row and not the test.

#include "require.hpp"
#include "venus_row_runner.hpp"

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
    instanceId = 1, physDevId = 2, deviceId = 3, poolId = 50, cmdBufId = 60,
};

// The contexts a row keeps beside the one the runner makes (context 1): one
// that must go on answering, and one that only reads the extension list.
constexpr std::uint32_t secondContext = 2;
constexpr std::uint32_t secondReplyResource = 901;
constexpr std::uint32_t listContext = 3;
constexpr std::uint32_t listReplyResource = 902;
// Each property is 268 bytes in the reply, and a device lists a hundred or more.
constexpr std::uint64_t listReplyBytes = 1 << 18;

// What the renderer logs when a command reaches an entry point the device does
// not expose, which tells a context ended for that from one lost on a bad
// stream.
constexpr const char* missingEntryText = "does not expose";

// An instance, its one physical device, and a device with one queue that
// enables no extension.
void bringUp(Stream& s)
{
    encodeInstanceAndDevice(s, VK_API_VERSION_1_3, instanceId, physDevId, deviceId);
}

// The extensions the physical device lists to a guest, as the two calls of
// vkEnumerateDeviceExtensionProperties give them: the count, then that many
// properties. The reply holds the command, the VkResult, the pointer to the
// count, the count, the array's size, and each property as its name array's
// size, the 256 bytes of the name and its specVersion.
[[nodiscard]] std::vector<std::string> readExtensions(Session& session)
{
    Stream count;
    count.command(enumerateDeviceExtensionProperties, true);
    count.u64(physDevId);
    count.arraySize(0);                     // no layer
    count.ptr(true); count.u32(0);          // pPropertyCount
    count.arraySize(0);                     // no properties
    const Answer counted = session.ask(count);
    require(counted.submitted
            && counted.command == static_cast<std::int32_t>(enumerateDeviceExtensionProperties)
            && counted.result == VK_SUCCESS,
        "the count of the device's extensions was not answered");
    std::uint32_t number = 0;
    std::memcpy(&number, counted.raw.data() + 16, sizeof(number));

    Stream list;
    list.command(enumerateDeviceExtensionProperties, true);
    list.u64(physDevId);
    list.arraySize(0);
    list.ptr(true); list.u32(number);
    list.arraySize(number);
    const Answer listed = session.ask(list);
    require(listed.submitted
            && listed.command == static_cast<std::int32_t>(enumerateDeviceExtensionProperties)
            && listed.result == VK_SUCCESS,
        "the device's extensions were not answered");

    constexpr std::size_t firstProperty = 28;
    constexpr std::size_t propertySize = 8 + VK_MAX_EXTENSION_NAME_SIZE + 4;
    require(firstProperty + number * propertySize <= listReplyBytes,
        "the extension list does not fit the reply stream");
    const std::uint8_t* reply = session.replyData();
    std::vector<std::string> names;
    for (std::uint32_t i = 0; i < number; ++i) {
        const char* name = reinterpret_cast<const char*>(
            reply + firstProperty + i * propertySize + 8);
        require(std::memchr(name, 0, VK_MAX_EXTENSION_NAME_SIZE) != nullptr,
            "a property of the extension list is not laid out as the protocol says");
        names.emplace_back(name);
    }
    return names;
}

// Whether the host's device offers a guest any of these extensions.
[[nodiscard]] bool offersAny(const std::vector<const char*>& extensions)
{
    Session reader(listContext, bringUp, listReplyResource, listReplyBytes);
    const std::vector<std::string> names = readExtensions(reader);
    for (const char* extension : extensions) {
        for (const std::string& name : names) {
            if (name == extension)
                return true;
        }
    }
    return false;
}

// A query that a live context answers: vkGetPhysicalDeviceProperties, whose
// reply holds the command, the pointer to the properties, and the properties,
// which start with apiVersion.
void requireAnswers(Session& session, const std::string& what)
{
    Stream query;
    query.command(getPhysicalDeviceProperties, true);
    query.u64(physDevId);
    query.ptr(true);
    const Answer answer = session.ask(query);
    require(answer.submitted
            && answer.command == static_cast<std::int32_t>(getPhysicalDeviceProperties),
        std::string(what) + ": the context did not answer a query");
    std::uint32_t apiVersion = 0;
    std::memcpy(&apiVersion, answer.raw.data() + 12, sizeof(apiVersion));
    require(VK_API_VERSION_MAJOR(apiVersion) == 1,
        std::string(what) + ": the answer to the query is not a physical device's properties");
}

// How a physical-device command is sent and what it answers.
enum class Shape {
    count,     // a count query: the result, a pointer, the count at byte 16
    grid,      // vkGetPhysicalDeviceMultisamplePropertiesEXT: a void command with a grid
    size,      // vkGetPhysicalDeviceDescriptorSizeEXT: a VkDeviceSize
};

struct Query {
    const char* name;
    Cmd command;
    Shape shape;
    std::vector<const char*> extensions;   // any of these makes the command offered
};

void encodeQuery(Stream& s, const Query& query)
{
    s.command(query.command, true);
    s.u64(physDevId);
    switch (query.shape) {
    case Shape::count:
        s.ptr(true); s.u32(7);              // the count, in, which the answer replaces
        s.arraySize(0);                     // no array
        break;
    case Shape::grid:
        s.u32(VK_SAMPLE_COUNT_4_BIT);
        s.ptr(true);
        s.u32(VK_STRUCTURE_TYPE_MULTISAMPLE_PROPERTIES_EXT); s.ptr(false);
        break;
    case Shape::size:
        s.u32(VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER);
        break;
    }
}

// Sends the query to the context the runner made, beside a second one, and
// checks the answer that goes with whether the extension was offered.
Row physicalDeviceRow(const Query& query)
{
    return {query.name, [query](Session& session) {
        const bool offered = offersAny(query.extensions);
        std::fprintf(stderr, "  the guest is offered the extension: %s\n", offered ? "yes" : "no");

        Session other(secondContext, bringUp, secondReplyResource);
        requireAnswers(other, "before the query, the second context");

        Stream stream;
        encodeQuery(stream, query);
        const Answer answer = session.ask(stream);
        const std::string what = std::string(query.name) + ": ";

        if (query.shape == Shape::size && !offered) {
            require(!answer.submitted,
                what + "a query that has no empty answer did not end the context");
            require(rendererSaid(missingEntryText),
                what + "the renderer did not say that it ended the context for a missing entry point");
        } else {
            require(answer.submitted, what + "the context was lost instead of the query being answered");
            require(answer.command == static_cast<std::int32_t>(query.command),
                what + "the reply names another command");
            if (query.shape == Shape::count) {
                require(answer.result == VK_SUCCESS, what + "the count query did not succeed");
                std::uint32_t count = 0;
                std::memcpy(&count, answer.raw.data() + 16, sizeof(count));
                std::fprintf(stderr, "  the query counted %u\n", count);
                // A device offered the extension lists at least one entry (a
                // time domain, a shading rate, a matrix size); one that was not
                // lists none, and not the count the guest sent.
                require(offered ? count > 0 : count == 0,
                    what + (offered ? "a device offered the extension lists nothing"
                                    : "a device not offered the extension listed something"));
            } else if (query.shape == Shape::grid) {
                // The reply: the command, a pointer, then the structure's type,
                // its chain pointer and the grid's width and height.
                std::uint32_t width = 0;
                std::uint32_t height = 0;
                std::memcpy(&width, answer.raw.data() + 24, sizeof(width));
                std::memcpy(&height, answer.raw.data() + 28, sizeof(height));
                std::fprintf(stderr, "  the grid is %u by %u\n", width, height);
                require(offered ? width > 0 && height > 0 : width == 0 && height == 0,
                    what + (offered ? "a device offered the extension has no sample location grid"
                                    : "a device not offered the extension has a sample location grid"));
            }
            requireAnswers(session, what + "the context that asked");
        }
        requireAnswers(other, what + "the second context");
    }};
}

// The commands a device did not enable, which the tables of the device and the
// command buffer leave NULL.
Row deviceCommandRow()
{
    return {"device-command-the-device-did-not-enable", [](Session& session) {
        Session other(secondContext, bringUp, secondReplyResource);
        requireAnswers(other, "before the command, the second context");

        // vkGetCalibratedTimestampsKHR of no timestamp.
        Stream stream;
        stream.command(getCalibratedTimestampsKHR, true);
        stream.u64(deviceId);
        stream.u32(0); stream.arraySize(0); stream.arraySize(0);
        stream.ptr(true);
        const Answer answer = session.ask(stream);
        require(!answer.submitted, "a device command of an extension the device did not enable "
            "did not end the context");
        require(rendererSaid(missingEntryText),
            "the renderer did not say that it ended the context for a missing entry point");
        requireAnswers(other, "the second context");
    }};
}

// A command pool and one primary command buffer from it, begun.
void recordCommandBuffer(Session& session)
{
    Stream record;
    record.command(createCommandPool);
    record.u64(deviceId);
    record.ptr(true);
    record.u32(VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO); record.u64(0);
    record.u32(0); record.u32(0);
    record.ptr(false);
    record.ptr(true); record.u64(poolId);

    record.command(allocateCommandBuffers);
    record.u64(deviceId);
    record.ptr(true);
    record.u32(VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO); record.u64(0);
    record.u64(poolId); record.u32(VK_COMMAND_BUFFER_LEVEL_PRIMARY); record.u32(1);
    record.arraySize(1); record.u64(cmdBufId);

    record.command(beginCommandBuffer);
    record.u64(cmdBufId);
    record.ptr(true);
    record.u32(VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO); record.u64(0);
    record.u32(0); record.ptr(false);
    require(session.send(record), "a command buffer could not be recorded");
}

Row commandBufferCommandRow()
{
    return {"command-buffer-command-the-device-did-not-enable", [](Session& session) {
        Session other(secondContext, bringUp, secondReplyResource);
        requireAnswers(other, "before the command, the second context");
        recordCommandBuffer(session);

        // vkCmdSetDepthClampEnableEXT, of VK_EXT_extended_dynamic_state3.
        Stream stream;
        stream.command(cmdSetDepthClampEnableEXT);
        stream.u64(cmdBufId);
        stream.u32(VK_TRUE);
        require(!session.send(stream), "a command buffer command of an extension the device "
            "did not enable did not end the context");
        require(rendererSaid(missingEntryText),
            "the renderer did not say that it ended the context for a missing entry point");
        requireAnswers(other, "the second context");
    }};
}

// A device that enables VK_KHR_device_address_commands and its feature, and
// nothing else.
void addressCommandsDevice(Stream& s)
{
    DeviceExtras extras;
    extras.extensions = {VK_KHR_DEVICE_ADDRESS_COMMANDS_EXTENSION_NAME};
    extras.features = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DEVICE_ADDRESS_COMMANDS_FEATURES_KHR};
    encodeInstanceAndDevice(s, VK_API_VERSION_1_3, instanceId, physDevId, deviceId, extras);
}

// A command that the registry defines under a second extension as well as
// under the one the device enabled: vkCmdDrawMeshTasksIndirect2EXT and
// vkCmdDrawMeshTasksIndirectCount2EXT belong to VK_KHR_device_address_commands
// and need VK_EXT_mesh_shader too. The host driver hands out an entry point for
// either whenever the device enabled the first, though it has no entry behind
// it when it lacks the second, so the entry was neither NULL nor callable.
Row meshTasksRow(const char* name, Cmd command, bool withCount)
{
    return {name, [command, withCount](Session& session) {
        Session other(secondContext, bringUp, secondReplyResource);
        requireAnswers(other, "before the command, the second context");
        recordCommandBuffer(session);

        // vkCmdDrawMeshTasksIndirect2EXT sends a VkDrawIndirect2InfoKHR, and the
        // count command a VkDrawIndirectCount2InfoKHR, which adds the range that
        // holds the count and the most draws: the type, no chain, the strided
        // address range, its flags, and the rest.
        Stream stream;
        stream.command(command);
        stream.u64(cmdBufId);
        stream.ptr(true);
        stream.u32(withCount ? VK_STRUCTURE_TYPE_DRAW_INDIRECT_COUNT_2_INFO_KHR
                             : VK_STRUCTURE_TYPE_DRAW_INDIRECT_2_INFO_KHR);
        stream.u64(0);
        stream.u64(0x1000); stream.u64(64); stream.u64(16);   // address, size, stride
        stream.u32(0);                                        // addressFlags
        if (withCount) {
            stream.u64(0x2000); stream.u64(4);                // the count's address and size
            stream.u32(0);                                    // countAddressFlags
            stream.u32(1);                                    // maxDrawCount
        } else {
            stream.u32(1);                                    // drawCount
        }
        require(!session.send(stream), "a mesh draw of a device that did not enable "
            "VK_EXT_mesh_shader did not end the context");
        require(rendererSaid(missingEntryText),
            "the renderer did not say that it ended the context for a missing entry point");
        requireAnswers(other, "the second context");
    }, false, addressCommandsDevice};
}

// A command of the same kind that is not a draw: vkCreateAccelerationStructure2KHR
// belongs to VK_KHR_device_address_commands and needs VK_KHR_acceleration_structure
// too, which a host that does not allow ray tracing does not offer. A guest that
// enables the first alone and creates a structure with a range no structure
// can have must end its own context, and the host driver must not be asked.
Row structureCreateRow()
{
    return {"device-structure-create-without-acceleration-structure", [](Session& session) {
        Session other(secondContext, bringUp, secondReplyResource);
        requireAnswers(other, "before the command, the second context");

        // An address of one and a size that ends just below the top of the
        // address space: a range no structure has, which a driver that did not
        // refuse the command would take for one.
        Stream stream;
        stream.command(createAccelerationStructure2);
        stream.u64(deviceId);
        stream.ptr(true);
        stream.u32(VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_2_KHR);
        stream.u64(0);                                        // no chain
        stream.u32(0);                                        // createFlags
        stream.u64(1); stream.u64(0xffffffffffffff01ull);     // addressRange
        stream.u32(0);                                        // addressFlags
        stream.u32(VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR);
        stream.ptr(false);                                    // pAllocator
        stream.ptr(true); stream.u64(0x2f00);                 // pAccelerationStructure
        require(!session.send(stream), "creating a structure on a device that did not enable "
            "VK_KHR_acceleration_structure did not end the context");
        require(rendererSaid(missingEntryText),
            "the renderer did not say that it ended the context for a missing entry point");
        requireAnswers(other, "the second context");
    }, false, addressCommandsDevice};
}

const std::vector<Row>& rows()
{
    static const std::vector<Row> all = {
        // The physical device: the commands of an extension that the runtime
        // forwards even when the device has no entry for them.
        physicalDeviceRow({"physical-device-cooperative-matrix-properties",
            getPhysicalDeviceCooperativeMatrixPropertiesKHR, Shape::count,
            {VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME}}),
        physicalDeviceRow({"physical-device-fragment-shading-rates",
            getPhysicalDeviceFragmentShadingRatesKHR, Shape::count,
            {VK_KHR_FRAGMENT_SHADING_RATE_EXTENSION_NAME}}),
        physicalDeviceRow({"physical-device-calibrateable-time-domains",
            getPhysicalDeviceCalibrateableTimeDomainsKHR, Shape::count,
            {VK_KHR_CALIBRATED_TIMESTAMPS_EXTENSION_NAME,
                VK_EXT_CALIBRATED_TIMESTAMPS_EXTENSION_NAME}}),
        physicalDeviceRow({"physical-device-multisample-properties",
            getPhysicalDeviceMultisamplePropertiesEXT, Shape::grid,
            {VK_EXT_SAMPLE_LOCATIONS_EXTENSION_NAME}}),
        physicalDeviceRow({"physical-device-descriptor-size",
            getPhysicalDeviceDescriptorSizeEXT, Shape::size,
            {VK_EXT_DESCRIPTOR_HEAP_EXTENSION_NAME}}),

        // The device and the command buffer: a table entry the driver left
        // NULL.
        deviceCommandRow(),
        commandBufferCommandRow(),
        meshTasksRow("command-buffer-mesh-draw-without-mesh-shaders",
            cmdDrawMeshTasksIndirect2EXT, false),
        meshTasksRow("command-buffer-mesh-draw-count-without-mesh-shaders",
            cmdDrawMeshTasksIndirectCount2EXT, true),
        structureCreateRow(),
    };
    return all;
}

} // namespace

int main(int argc, char** argv)
{
    const row_runner::Suite suite {rows(), bringUp, "absent command"};
    return row_runner::main(argc, argv, suite);
}
