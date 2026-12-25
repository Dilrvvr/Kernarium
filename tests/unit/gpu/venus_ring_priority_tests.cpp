// SPDX-License-Identifier: GPL-2.0-or-later

// A guest's Vulkan driver gives each of its rings the nice value of the thread
// that made it, and the renderer's ring thread used to apply it with
// setpriority(PRIO_PROCESS, 0, ...). On Linux that is the ring thread's own
// nice value. On Darwin it is the whole process's, and there is no nice value
// for one thread: a guest thread's nice value became the host application's
// for good. The ring thread must leave the process's nice value alone.
//
// This test creates a ring that asks for a nice value above the process's, as
// the guest's driver does, lets its thread run a command, and checks the
// process's nice value did not move. A ring with no priority is the control.
// Raising a process's nice value is allowed to anyone and lowering it is not,
// so a renderer that applies the request leaves this process niced.
//
// The ring commands need no Vulkan device.

#include "require.hpp"
#include "venus_ring.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdio>

#include <sys/resource.h>

namespace {

using uml::testing::require;
using namespace uml::gpu::testing::venus;

int processNice()
{
    errno = 0;
    const int nice = getpriority(PRIO_PROCESS, 0);
    require(errno == 0);
    return nice;
}

void logRenderer(int, const char* message, void*)
{
    std::fprintf(stderr, "  renderer: %s", message);
}
void retireFence(std::uint32_t, std::uint32_t, std::uint64_t) {}
void contextFatal(std::uint32_t) {}

// A ring made with `priority` runs a command, and the process's nice value is
// what it was.
void check(std::uint32_t ctxId, int priority, int before, const char* what)
{
    require(vkr_renderer_create_context(ctxId, virtgpuDrmCapsetVenus, 4, "ring"));
    {
        Ring::Region region(ctxId, 100 + ctxId, 1);
        Ring ring(ctxId, region, 0, 1, priority);

        Stream commands;
        Ring::shortCommand(commands);
        ring.submit(commands);
        require(ring.drained());
        const int after = processNice();
        if (after != before) {
            std::fprintf(stderr,
                "%s: the process's nice value went from %d to %d\n", what, before, after);
            require(false);
        }
    }
    vkr_renderer_destroy_context(ctxId);
}

} // namespace

int main()
{
    const int before = processNice();
    if (before >= 19) {
        std::fprintf(stderr, "the process is at the highest nice value, so a request to raise it shows nothing\n");
        return 77;
    }

    const vkr_renderer_callbacks callbacks {
        .debug_logger = logRenderer,
        .retire_fence = retireFence,
        .context_fatal = contextFatal,
    };
    require(vkr_renderer_init(vkrRendererThreadSync | vkrRendererAsyncFenceCb, &callbacks));

    check(1, Ring::noPriority, before, "a ring with no priority");
    check(2, std::min(before + 5, 19), before, "a ring that asks for a higher nice value");
    // A request below the process's: setpriority would be refused unprivileged,
    // and the nice value stays too.
    check(3, std::max(before - 5, -20), before, "a ring that asks for a lower nice value");

    vkr_renderer_fini();
    return 0;
}
