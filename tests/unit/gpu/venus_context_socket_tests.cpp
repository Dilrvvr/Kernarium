// SPDX-License-Identifier: GPL-2.0-or-later

/*
 * The render server sends each new context's socket to the renderer in a
 * control message. Darwin's socket garbage collector can shut down the receive
 * half of a socket that only such a message holds, so a context whose socket
 * arrives that way is created and then fails the first blob resource it is
 * asked for, which is the first thing vkCreateInstance does in a guest.
 *
 * The collector runs when a socket closes while one is in flight. This test
 * holds back the renderer's receive of each control message, closes a socket
 * of its own so that the collector runs, and then makes the blob a Venus
 * instance starts with.
 */

#include "require.hpp"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <dlfcn.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

extern "C" {
#include <virgl/virglrenderer.h>
}

namespace {

using uml::testing::require;

/* Closes sockets of the test's own, which starts the collector as any close
 * of one does while another is in flight. */
void runSocketCollector() {
    int pair[2];
    if (::socketpair(AF_UNIX, SOCK_STREAM, 0, pair) != 0)
        return;
    (void)::close(pair[0]);
    (void)::close(pair[1]);
}

/* The contexts made, and how long each control message stays in flight once it
 * has arrived. */
constexpr std::uint32_t contexts = 128;
constexpr useconds_t inFlightMicroseconds = 2000;

std::atomic<std::uint32_t> delayedReceives{};

} // namespace

/* The renderer and its render server link into this binary, so their receives
 * of a control message come here. The wait starts when the message is there:
 * its descriptors are in flight until it is received. */
extern "C" ssize_t recvmsg(int descriptor, struct msghdr* message, int flags) {
    using Receive = ssize_t (*)(int, struct msghdr*, int);
    static const auto receive = reinterpret_cast<Receive>(::dlsym(RTLD_NEXT, "recvmsg"));
    if (message != nullptr && message->msg_controllen > 0) {
        pollfd arrival{descriptor, POLLIN, 0};
        (void)::poll(&arrival, 1, -1);
        delayedReceives.fetch_add(1, std::memory_order_relaxed);
        runSocketCollector();
        (void)::usleep(inFlightMicroseconds);
    }
    return receive(descriptor, message, flags);
}

namespace {

void ignoreFence(void*, std::uint32_t) {}
void ignoreContextFence(void*, std::uint32_t, std::uint32_t, std::uint64_t) {}

/* The capset a context names to be served by Venus. */
constexpr std::uint32_t venusCapset = 4;

/* The shared memory of a Venus command ring, the blob the guest driver asks
 * for first, which names no device memory. */
[[nodiscard]] int createRingBlob(std::uint32_t context, std::uint32_t resource) {
    virgl_renderer_resource_create_blob_args arguments{};
    arguments.res_handle = resource;
    arguments.ctx_id = context;
    arguments.blob_mem = VIRGL_RENDERER_BLOB_MEM_HOST3D;
    arguments.blob_flags = VIRGL_RENDERER_BLOB_FLAG_USE_MAPPABLE;
    arguments.blob_id = 0;
    arguments.size = 144 * 1024;
    return virgl_renderer_resource_create_blob(&arguments);
}

} // namespace

int main() {
    /* The callbacks outlive the renderer, which keeps their address. */
    static virgl_renderer_callbacks callbacks{};
    callbacks.version = VIRGL_RENDERER_CALLBACKS_VERSION;
    callbacks.write_fence = &ignoreFence;
    callbacks.write_context_fence = &ignoreContextFence;
    static int cookie = 0;
    require(virgl_renderer_init(&cookie,
                VIRGL_RENDERER_VENUS | VIRGL_RENDERER_RENDER_SERVER | VIRGL_RENDERER_NO_VIRGL,
                &callbacks) == 0,
        "the renderer did not start");

    static constexpr char name[] = "socket-handoff";
    std::uint32_t failures = 0;
    for (std::uint32_t id = 1; id <= contexts; ++id) {
        require(
            virgl_renderer_context_create_with_flags(id, venusCapset, sizeof(name) - 1, name) == 0,
            "a context was not created");
        const int created = createRingBlob(id, id);
        if (created != 0) {
            std::fprintf(stderr, "context %u: its first blob resource failed, %d\n", id, created);
            ++failures;
        } else {
            virgl_renderer_resource_unref(id);
        }
        virgl_renderer_context_destroy(id);
    }
    virgl_renderer_cleanup(&cookie);

    std::printf("%u contexts, %u without their first blob, %u control "
                "messages held\n",
        contexts, failures, delayedReceives.load());
    require(delayedReceives.load() >= contexts,
        "the renderer's receives were not held back, so nothing was tested");
    require(failures == 0, "a context lost the receive half of its socket");
    return EXIT_SUCCESS;
}
