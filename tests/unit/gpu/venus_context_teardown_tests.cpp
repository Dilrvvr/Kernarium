// SPDX-License-Identifier: GPL-2.0-or-later

// Destroying a Venus context only asks the render server to end it: the
// worker's own teardown runs after the destroy has returned, and a device
// waits for its queues in it. The contract under test is the wait that makes
// the end of the teardown known, with the real render server:
//
//  - after the contexts are destroyed, the wait returns 0 once the render
//    server has ended them, well inside its bound;
//  - a renderer with no contexts destroyed waits for nothing;
//  - a wait that gave up (a zero timeout) leaves an answer behind that the
//    next context creation reads past, so the contexts that follow are
//    created and used as before; and
//  - the wait that follows the next destroy is answered by its own request,
//    not by one that was left over.
//
// The case runs in a child, because a renderer that does not answer would
// otherwise hold the test, and the host's own GPU is needed. A renderer that
// is not available here reports the test skipped.

#include "gpu_test_support.hpp"
#include "host_gl_test_support.hpp"
#include "protocol.hpp"
#include "require.hpp"
#include "venus_wire.hpp"
#include "virgl_renderer.hpp"

#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <string_view>

namespace {

using uml::gpu::VirglRenderer;
using uml::gpu::testing::launchChild;
using uml::gpu::testing::skipWithoutRenderer;
using uml::gpu::testing::waitForChild;
using uml::testing::require;

namespace protocol = uml::gpu::protocol;
namespace venus = uml::gpu::testing::venus;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

// A context with an instance and a device, and one fence that has signalled.
void createVenusContext(VirglRenderer& renderer, std::uint32_t contextId)
{
    require(renderer.createContext(contextId, protocol::venusCapsetId,
                "teardown-wait") == 0,
        "the Venus context could not be created");
    venus::Stream setup;
    venus::encodeInstanceAndDevice(setup, VK_API_VERSION_1_2, 1, 2, 3);
    require(renderer.submit(contextId, setup.bytes()) == 0,
        "the instance and device could not be created");
    (void)renderer.createFenceAndWait(contextId, 0, 1, nullptr);
}

void waitForTheTeardown()
{
    VirglRenderer renderer;

    const auto idle = Clock::now();
    require(renderer.waitContextTeardown(5s) == 0,
        "a renderer with no context destroyed waited");
    require(Clock::now() - idle < 2s, "a wait with nothing to wait for was slow");

    createVenusContext(renderer, 1);
    renderer.destroyContext(1);
    const auto begun = Clock::now();
    require(renderer.waitContextTeardown(10s) == 0,
        "the render server did not end the destroyed context in time");
    require(Clock::now() - begun < 8s,
        "the end of a context's teardown took as long as its bound");

    // An answer that was left behind by a wait that gave up.
    createVenusContext(renderer, 2);
    renderer.destroyContext(2);
    (void)renderer.waitContextTeardown(0ms);
    (void)renderer.waitContextTeardown(0ms);
    createVenusContext(renderer, 3);
    renderer.destroyContext(3);
    require(renderer.waitContextTeardown(10s) == 0,
        "the wait after waits that gave up was not answered");

    // And a wait that finds nothing outstanding after all of that.
    require(renderer.waitContextTeardown(5s) == 0,
        "a second wait with nothing left to wait for failed");
}

[[noreturn]] void runMode()
{
    try {
        waitForTheTeardown();
    } catch (const std::exception& error) {
        std::exit(skipWithoutRenderer(error));
    }
    std::fputs("ok\n", stderr);
    std::fflush(stderr);
    std::_Exit(0);
}

} // namespace

int main(int argc, char** argv)
{
    if (argc == 2 && std::string_view {argv[1]} == "wait")
        runMode();
    const pid_t child = launchChild(argv[0], "wait");
    const int status = waitForChild(child, 120s);
    if (WIFEXITED(status) && WEXITSTATUS(status) == 0)
        return 0;
    if (WIFEXITED(status) && WEXITSTATUS(status) == 77) {
        std::fputs("skipped, the renderer is unavailable here\n", stderr);
        return 77;
    }
    if (WIFSIGNALED(status)) {
        std::fprintf(stderr, "the host process was ended by signal %d (%s)\n",
            WTERMSIG(status), ::strsignal(WTERMSIG(status)));
    } else {
        std::fprintf(stderr, "the case exited with %d\n",
            WIFEXITED(status) ? WEXITSTATUS(status) : -1);
    }
    return 1;
}
