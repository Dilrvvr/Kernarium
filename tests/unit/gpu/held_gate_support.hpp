// SPDX-License-Identifier: GPL-2.0-or-later
// What the tests of a closed request gate share: the production Virtio-GPU
// device behind the production transport, on a renderer whose calls a test
// counts, with the gate the runtime closes while the application is in the
// background and the guest keeps running (Andarium's Keep media playing), and
// the commands a guest sends.
#pragma once

#include "fence_holding_gpu.hpp"

#include "request_gate.hpp"
#include "virtio_gpu_uml.h"

#include <cstdio>
#include <functional>
#include <initializer_list>
#include <memory>
#include <string>
#include <vector>

#include <fcntl.h>
#include <unistd.h>

namespace uml::gpu::testing {

inline constexpr std::uint32_t heldContextId = 3;
inline constexpr std::uint64_t heldFenceId = 7;
inline constexpr std::chrono::milliseconds heldQuietTime {250};

/* A Virgl command's header word: the command in its low byte, the words that
 * follow it above bit 16. */
[[nodiscard]] constexpr std::uint32_t virglCommand(
    std::uint32_t command, std::uint32_t words) noexcept
{
    return (words << 16U) | command;
}

/* A submission of `words`, with the fence `fence` unless it is zero. */
[[nodiscard]] inline std::vector<std::uint8_t> submitOf(
    std::uint32_t context,
    std::uint64_t fence,
    std::span<const std::uint32_t> words)
{
    protocol::GpuSubmit3d submit {};
    submit.header.type = static_cast<std::uint32_t>(GpuCommand::submit3d);
    if (fence != 0) {
        submit.header.flags = protocol::gpuFlagFence;
        submit.header.fenceId = fence;
    }
    submit.header.contextId = context;
    submit.size = static_cast<std::uint32_t>(words.size() * sizeof(std::uint32_t));
    std::vector<std::uint8_t> bytes(sizeof(submit) + submit.size);
    std::memcpy(bytes.data(), &submit, sizeof(submit));
    std::memcpy(bytes.data() + sizeof(submit), words.data(), submit.size);
    return bytes;
}

[[nodiscard]] inline std::vector<std::uint8_t> submitOf(
    std::uint32_t context,
    std::uint64_t fence,
    std::initializer_list<std::uint32_t> words)
{
    return submitOf(context, fence, std::span<const std::uint32_t> {words.begin(), words.size()});
}

/* A submission whose header declares `declared` bytes of commands, whatever
 * `words` hold: a guest that lies about its size, or sends it truncated. */
[[nodiscard]] inline std::vector<std::uint8_t> submitDeclaring(
    std::uint32_t context,
    std::uint64_t fence,
    std::initializer_list<std::uint32_t> words,
    std::uint32_t declared)
{
    auto bytes = submitOf(context, fence, words);
    protocol::GpuSubmit3d submit {};
    std::memcpy(&submit, bytes.data(), sizeof(submit));
    submit.size = declared;
    std::memcpy(bytes.data(), &submit, sizeof(submit));
    return bytes;
}

/* A fenced submission with no command in it: what a guest sends to have the
 * host's fence for a context signalled once its earlier work is done (the
 * flush of glFinish on a context that has nothing pending). */
[[nodiscard]] inline std::vector<std::uint8_t> fencedEmptySubmit(
    std::uint32_t context, std::uint64_t fence)
{
    return submitOf(context, fence, std::span<const std::uint32_t> {});
}

/* A fenced submission of one Virgl DRAW_VBO command (command 8, twelve
 * words). The renderer here takes any words. */
[[nodiscard]] inline std::vector<std::uint8_t> fencedDraw(
    std::uint32_t context, std::uint64_t fence)
{
    std::vector<std::uint32_t> words(13, 0);
    words[0] = virglCommand(8, 12);
    return submitOf(context, fence, words);
}

/* The contexts other than the first that a row's guest makes, for the
 * commands of "another app". */
inline constexpr std::uint32_t otherContextA = 5;
inline constexpr std::uint32_t otherContextB = 6;

/* `request` with the fence `fence` asked for in its header. */
[[nodiscard]] inline std::vector<std::uint8_t> withFence(
    std::vector<std::uint8_t> request, std::uint64_t fence)
{
    protocol::GpuControlHeader header {};
    std::memcpy(&header, request.data(), sizeof(header));
    header.flags |= protocol::gpuFlagFence;
    header.fenceId = fence;
    std::memcpy(request.data(), &header, sizeof(header));
    return request;
}

/* What a render thread sends for glFinish on a context with nothing pending,
 * as the phone's host log showed it: a submission of the padding of
 * END_TRANSFERS (command 44) and SET_SUB_CTX (28), with the fence the thread
 * waits for. The phone's was 4104 bytes; a guest page here holds a few
 * requests, and the device looks at the commands, not the padding's length. */
[[nodiscard]] inline std::vector<std::uint8_t> glFinishSubmit(
    std::uint32_t context, std::uint64_t fence)
{
    std::vector<std::uint32_t> words(34, 0);
    words[0] = virglCommand(44, 31);
    words[32] = virglCommand(28, 1);
    return submitOf(context, fence, words);
}

/* A submission of the PIPE_RESOURCE_CREATE command (48) that makes the
 * resource a blob create names by `blobId`: the first thing a client's new
 * rendering context sends (the host log shows 48 bytes), with no fence. */
[[nodiscard]] inline std::vector<std::uint8_t> pipeResourceCreateSubmit(
    std::uint32_t context, std::uint32_t blobId = 1)
{
    std::vector<std::uint32_t> words(12, 0);
    words[0] = virglCommand(48, 11);
    words[11] = blobId;
    return submitOf(context, 0, words);
}

/* The bits of a Virgl resource's bind that put its storage in the guest's own
 * pages (VIRGL_BIND_CUSTOM, VIRGL_BIND_STAGING), and the target of a buffer
 * (PIPE_BUFFER) and of a texture (PIPE_TEXTURE_2D). */
inline constexpr std::uint32_t virglBindCustom = 1U << 17U;
inline constexpr std::uint32_t virglBindStaging = 1U << 19U;
inline constexpr std::uint32_t pipeBuffer = 0;
inline constexpr std::uint32_t pipeTexture2d = 2;

[[nodiscard]] inline std::vector<std::uint8_t> resourceCreate3d(
    std::uint32_t context,
    std::uint32_t resourceId,
    std::uint32_t target = pipeTexture2d,
    std::uint32_t bind = 2)
{
    protocol::GpuResourceCreate3d create {};
    create.header.type = static_cast<std::uint32_t>(GpuCommand::resourceCreate3d);
    create.header.contextId = context;
    create.resourceId = resourceId;
    create.target = target;
    create.format = 1;
    create.bind = bind;
    create.width = 16;
    create.height = 16;
    create.depth = 1;
    create.arraySize = 1;
    const auto bytes = bytesOf(create);
    return {bytes.begin(), bytes.end()};
}

[[nodiscard]] inline std::vector<std::uint8_t> resourceCommand(
    GpuCommand command, std::uint32_t resourceId)
{
    protocol::GpuResourceReference reference {};
    reference.header.type = static_cast<std::uint32_t>(command);
    reference.resourceId = resourceId;
    const auto bytes = bytesOf(reference);
    return {bytes.begin(), bytes.end()};
}

[[nodiscard]] inline std::vector<std::uint8_t> resourceUnref(std::uint32_t resourceId)
{
    return resourceCommand(GpuCommand::resourceUnref, resourceId);
}

[[nodiscard]] inline std::vector<std::uint8_t> resourceDetachBacking(std::uint32_t resourceId)
{
    return resourceCommand(GpuCommand::resourceDetachBacking, resourceId);
}

/* The attachment of one range of the guest's page as a resource's backing. */
[[nodiscard]] inline std::vector<std::uint8_t> resourceAttachBacking(std::uint32_t resourceId)
{
    protocol::GpuAttachBacking attach {};
    attach.header.type = static_cast<std::uint32_t>(GpuCommand::resourceAttachBacking);
    attach.resourceId = resourceId;
    attach.entryCount = 1;
    const protocol::GpuMemoryEntry entry {
        .address = SplitRing::guestBase + 0x300,
        .length = 0x80,
        .padding = 0,
    };
    std::vector<std::uint8_t> bytes(sizeof(attach) + sizeof(entry));
    std::memcpy(bytes.data(), &attach, sizeof(attach));
    std::memcpy(bytes.data() + sizeof(attach), &entry, sizeof(entry));
    return bytes;
}

/* An attachment of backing made of several pieces of the guest's page: each
 * entry is an offset into it and a length. */
[[nodiscard]] inline std::vector<std::uint8_t> resourceAttachBackingEntries(
    std::uint32_t resourceId,
    std::span<const std::pair<std::size_t, std::size_t>> entries)
{
    protocol::GpuAttachBacking attach {};
    attach.header.type = static_cast<std::uint32_t>(GpuCommand::resourceAttachBacking);
    attach.resourceId = resourceId;
    attach.entryCount = static_cast<std::uint32_t>(entries.size());
    std::vector<std::uint8_t> bytes(
        sizeof(attach) + entries.size() * sizeof(protocol::GpuMemoryEntry));
    std::memcpy(bytes.data(), &attach, sizeof(attach));
    for (std::size_t index = 0; index < entries.size(); ++index) {
        const protocol::GpuMemoryEntry entry {
            .address = SplitRing::guestBase + entries[index].first,
            .length = static_cast<std::uint32_t>(entries[index].second),
            .padding = 0,
        };
        std::memcpy(
            bytes.data() + sizeof(attach) + index * sizeof(entry), &entry, sizeof(entry));
    }
    return bytes;
}

[[nodiscard]] inline std::vector<std::uint8_t> contextResource(
    GpuCommand command, std::uint32_t context, std::uint32_t resourceId)
{
    protocol::GpuContextResource attachment {};
    attachment.header.type = static_cast<std::uint32_t>(command);
    attachment.header.contextId = context;
    attachment.resourceId = resourceId;
    const auto bytes = bytesOf(attachment);
    return {bytes.begin(), bytes.end()};
}

[[nodiscard]] inline std::vector<std::uint8_t> contextAttachResource(
    std::uint32_t context, std::uint32_t resourceId)
{
    return contextResource(GpuCommand::contextAttachResource, context, resourceId);
}

[[nodiscard]] inline std::vector<std::uint8_t> contextDetachResource(
    std::uint32_t context, std::uint32_t resourceId)
{
    return contextResource(GpuCommand::contextDetachResource, context, resourceId);
}

/* A transfer between a resource and the guest's memory, either way. */
[[nodiscard]] inline std::vector<std::uint8_t> transferHost3d(
    GpuCommand command, std::uint32_t context, std::uint32_t resourceId,
    std::uint64_t offset = 0)
{
    protocol::GpuTransferHost3d transfer {};
    transfer.header.type = static_cast<std::uint32_t>(command);
    transfer.header.contextId = context;
    transfer.offset = offset;
    transfer.box.width = 4;
    transfer.box.height = 4;
    transfer.box.depth = 1;
    transfer.resourceId = resourceId;
    const auto bytes = bytesOf(transfer);
    return {bytes.begin(), bytes.end()};
}

[[nodiscard]] inline std::vector<std::uint8_t> resourceMapBlob(std::uint32_t resourceId)
{
    protocol::GpuResourceMapBlob map {};
    map.header.type = static_cast<std::uint32_t>(GpuCommand::resourceMapBlob);
    map.resourceId = resourceId;
    const auto bytes = bytesOf(map);
    return {bytes.begin(), bytes.end()};
}

[[nodiscard]] inline std::vector<std::uint8_t> resourceCreateBlob(
    std::uint32_t context, std::uint32_t resourceId, std::uint64_t blobId = 0)
{
    protocol::GpuResourceCreateBlob create {};
    create.header.type = static_cast<std::uint32_t>(GpuCommand::resourceCreateBlob);
    create.header.contextId = context;
    create.resourceId = resourceId;
    create.blobId = blobId;
    create.memory = protocol::blobMemoryHost3d;
    create.flags = protocol::blobFlagMappable;
    create.size = 4096;
    const auto bytes = bytesOf(create);
    return {bytes.begin(), bytes.end()};
}

[[nodiscard]] inline std::vector<std::uint8_t> capsetInfoQuery(std::uint32_t index)
{
    protocol::GpuGetCapsetInfo query {};
    query.header.type = static_cast<std::uint32_t>(GpuCommand::getCapsetInfo);
    query.capsetIndex = index;
    const auto bytes = bytesOf(query);
    return {bytes.begin(), bytes.end()};
}

[[nodiscard]] inline std::vector<std::uint8_t> capsetQuery(std::uint32_t capsetId)
{
    protocol::GpuGetCapset query {};
    query.header.type = static_cast<std::uint32_t>(GpuCommand::getCapset);
    query.capsetId = capsetId;
    query.version = 1;
    const auto bytes = bytesOf(query);
    return {bytes.begin(), bytes.end()};
}

[[nodiscard]] inline std::vector<std::uint8_t> displayInfoQuery()
{
    protocol::GpuControlHeader header {};
    header.type = static_cast<std::uint32_t>(GpuCommand::getDisplayInfo);
    const auto bytes = bytesOf(header);
    return {bytes.begin(), bytes.end()};
}

[[nodiscard]] inline std::vector<std::uint8_t> memoryQuery()
{
    virtio_gpu_uml_get_memory wire {};
    wire.hdr.type = VIRTIO_GPU_CMD_UML_GET_MEMORY;
    wire.max_holders = 0;
    std::vector<std::uint8_t> bytes(sizeof(wire));
    std::memcpy(bytes.data(), &wire, sizeof(wire));
    return bytes;
}

[[nodiscard]] inline std::vector<std::uint8_t> cursorCommand()
{
    protocol::GpuControlHeader header {};
    header.type = static_cast<std::uint32_t>(GpuCommand::moveCursor);
    const auto bytes = bytesOf(header);
    return {bytes.begin(), bytes.end()};
}

/* What `body` writes to the process's standard output (or, given
 * STDERR_FILENO, its standard error). */
inline std::string captureOutput(int descriptor, const std::function<void()>& body)
{
    std::fflush(descriptor == STDOUT_FILENO ? stdout : stderr);
    char path[] = "/tmp/uml-held-gate-log.XXXXXX";
    const int file = ::mkstemp(path);
    require(file >= 0);
    const int saved = ::dup(descriptor);
    require(saved >= 0);
    require(::dup2(file, descriptor) >= 0);
    const auto restore = [&] {
        std::fflush(descriptor == STDOUT_FILENO ? stdout : stderr);
        (void)::dup2(saved, descriptor);
        (void)::close(saved);
    };
    try {
        body();
    } catch (...) {
        restore();
        (void)::close(file);
        (void)::unlink(path);
        throw;
    }
    restore();
    std::string text(65536, '\0');
    const auto size = ::pread(file, text.data(), text.size() - 1, 0);
    (void)::close(file);
    (void)::unlink(path);
    text.resize(size > 0 ? static_cast<std::size_t>(size) : 0U);
    return text;
}

inline std::string captureStdout(const std::function<void()>& body)
{
    auto text = captureOutput(STDOUT_FILENO, body);
    require(!text.empty(), "nothing was written");
    return text;
}

/* A connection whose guest created a context while the gate was open. */
struct OpenGate {
    FenceHoldingRenderer& renderer;
    GpuGuest& guest;
    RequestGate& gate;
    int socket;
};

/* What a row sets up before the connection starts, and after the context
 * exists and before the gate closes. */
struct HeldSetup {
    std::function<void(FenceHoldingRenderer&)> renderer;
    std::function<void(OpenGate&)> beforeHold;
};

/* Sends `request` to the open gate, waits for its answer and returns its
 * number. */
inline std::size_t sendOpen(
    OpenGate& open,
    std::span<const std::uint8_t> request,
    std::size_t responseLength = sizeof(protocol::GpuControlHeader))
{
    const auto before = open.guest.controlUsed();
    const auto number = open.guest.post(request, responseLength);
    open.guest.kickControl();
    awaitCondition([&] { return open.guest.controlUsed() == before + 1U; });
    return number;
}

inline void withOpenGate(
    const std::function<void(OpenGate&)>& body, const HeldSetup& setup = {})
{
    FenceHoldingRenderer renderer;
    if (setup.renderer)
        setup.renderer(renderer);
    auto server = makeGpuVhostUserServerOnDependencies(
        std::make_shared<PlainDisplay>(), renderer);
    const auto gate = std::make_shared<RequestGate>();
    server->setRequestGate(gate);
    withServerConnection(*server, [&](int socket) {
        GpuGuest guest(socket, true);
        const auto create = guest.post(contextCreate(heldContextId));
        guest.kickControl();
        awaitCondition([&] { return guest.controlUsed() == 1; });
        require(guest.responseType(create) == GpuResponse::okNoData);
        OpenGate open {renderer, guest, *gate, socket};
        body(open);
        /* The test ends with the gate open, so that the server stops. */
        gate->release();
    });
}

/* The gate is closed, with nothing running, and what the renderer had been
 * asked and the guest answered by then is recorded. */
struct Held {
    FenceHoldingRenderer& renderer;
    GpuGuest& guest;
    RequestGate& gate;
    int socket;
    std::size_t answeredAtHold {};
    unsigned callsAtHold {};
    std::size_t eventsAtHold {};

    /* The answers since the gate closed. */
    [[nodiscard]] std::size_t answered() const
    {
        return guest.controlUsed() - answeredAtHold;
    }
    /* What the renderer did since the gate closed. */
    [[nodiscard]] std::vector<std::string> events() const
    {
        const auto all = renderer.events();
        return {all.begin() + static_cast<std::ptrdiff_t>(eventsAtHold), all.end()};
    }
    [[nodiscard]] unsigned calls() const { return renderer.rendererCalls() - callsAtHold; }
};

inline void withClosedGate(
    const std::function<void(Held&)>& body, const HeldSetup& setup = {})
{
    withOpenGate(
        [&](OpenGate& open) {
            if (setup.beforeHold)
                setup.beforeHold(open);
            settle(open.socket);
            require(open.gate.hold(std::chrono::milliseconds {500}), "the gate did not close");
            open.guest.takeCalls();
            Held held {
                open.renderer,
                open.guest,
                open.gate,
                open.socket,
                open.guest.controlUsed(),
                open.renderer.rendererCalls(),
                open.renderer.events().size(),
            };
            body(held);
        },
        setup);
}

/* Sends `request` to the closed gate and returns its number. */
inline std::size_t send(
    Held& held,
    std::span<const std::uint8_t> request,
    std::size_t responseLength = sizeof(protocol::GpuControlHeader))
{
    return held.guest.post(request, responseLength);
}

/* The server has taken what the guest sent, and has answered none of it: the
 * gate kept it in the ring. */
inline void requireNoAnswer(const Held& held, const char* what)
{
    held.guest.kickControl();
    settle(held.socket);
    require(!held.guest.called(heldQuietTime.count()), what);
    require(held.answered() == 0, what);
    require(held.calls() == 0, what);
}

/* The server answers `count` requests while the gate is closed, and the
 * renderer is asked nothing. */
inline void requireAnsweredWithoutTheGpu(const Held& held, std::size_t count, const char* what)
{
    held.guest.kickControl();
    awaitCondition([&] { return held.answered() >= count; });
    settle(held.socket);
    require(held.answered() == count, what);
    require(held.calls() == 0, what);
}

/* The head the used ring returned for each answer since the gate closed:
 * twice the number of the request. */
inline void requireAnswersInOrder(const Held& held, const std::vector<std::size_t>& numbers)
{
    for (std::size_t position = 0; position < numbers.size(); ++position) {
        require(
            held.guest.controlUsedHead(held.answeredAtHold + position) == 2U * numbers[position],
            "the requests were answered in another order");
    }
}

/* The gate opens, the requests that waited run, and every one has been
 * answered once, in the order the guest sent them. The fences retire as the
 * renderer is told. */
inline void releaseAndRequireAnswersInOrder(Held& held, const std::vector<std::size_t>& numbers)
{
    held.renderer.retireFences();
    held.gate.release();
    awaitCondition([&] { return held.answered() == numbers.size(); });
    requireAnswersInOrder(held, numbers);
    settle(held.socket);
    require(held.answered() == numbers.size(), "a request was answered twice");
}

} // namespace uml::gpu::testing
