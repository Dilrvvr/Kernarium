// SPDX-License-Identifier: GPL-2.0-or-later
// When the transport asks the Virtio-GPU device which features it offers. The
// answer reads the host's graphics memory (the memory report is offered while
// the renderer has a budget), so only the two messages that need the offer,
// GET_FEATURES and SET_FEATURES, ask: not each of the messages a guest sends
// while it runs. The production device behind the production transport, on a
// renderer that counts its reads of the memory figures.
#include "fence_holding_gpu.hpp"

#include <cstdint>
#include <cstdio>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace uml::gpu::testing {
namespace {

constexpr std::uint64_t memoryReport = protocol::virtioGpuFeatureUmlMemoryReport;

/* Runs `body` on a connection to the device whose renderer has a budget. */
void withBudgetedConnection(
    const std::function<void(FenceHoldingRenderer&, int)>& body)
{
    FenceHoldingRenderer renderer;
    renderer.offerDeviceMemory(true);
    auto server = makeGpuVhostUserServerOnDependencies(
        std::make_shared<PlainDisplay>(), renderer);
    withServerConnection(*server, [&](int socket) { body(renderer, socket); });
}

/* A guest that sets its device up and then runs sends the device many
 * messages, none of which asks what it offers. Each of those reads the host's
 * memory figures when the offer is asked on every message.
 * Mutant: the transport asks the device for its features on every message,
 * as it did before. */
void onlyTheFeatureRequestsAskTheDevice()
{
    withBudgetedConnection([](FenceHoldingRenderer& renderer, int socket) {
        GpuGuest guest(socket, true);
        settle(socket);
        const auto asked = renderer.deviceMemoryReads();
        constexpr unsigned messages = 300;
        for (unsigned message = 0; message < messages; ++message)
            settle(socket);
        guest.kickControl();
        settle(socket);
        const auto extra = renderer.deviceMemoryReads() - asked;
        require(extra == 0,
                std::to_string(extra) +
                    " reads for messages that did not ask what the device "
                    "offers");
        (void)getFeatures(socket);
        require(renderer.deviceMemoryReads() == asked + 1,
                "GET_FEATURES did not ask the device once");
        sendDeviceFeatures(socket);
        settle(socket);
        require(renderer.deviceMemoryReads() == asked + 2,
                "SET_FEATURES did not ask the device once");
    });
}

/* The offer is the device's at the request: a renderer whose budget goes
 * after the guest asked, or comes later, changes the offer of the next
 * GET_FEATURES, and a guest that takes a feature the device no longer offers
 * loses the connection.
 * Mutant: the offer is kept from the first request on. */
void theReportIsOfferedWhileTheRendererHasABudget()
{
    withBudgetedConnection([](FenceHoldingRenderer& renderer, int socket) {
        require((getFeatures(socket) & memoryReport) != 0,
                "the memory report was not offered with a budget");
        renderer.offerDeviceMemory(false);
        require((getFeatures(socket) & memoryReport) == 0,
                "the memory report was offered without a budget");
        renderer.offerDeviceMemory(true);
        require((getFeatures(socket) & memoryReport) != 0,
                "the memory report was not offered again with a budget");
        renderer.offerDeviceMemory(false);
        sendRequest(socket, protocol::VhostRequest::setFeatures,
                    bytesOf(memoryReport), {}, false);
        waitForConnectionClose(socket);
    });
}

} // namespace
} // namespace uml::gpu::testing

int main(int argc, char** argv)
{
    using namespace uml::gpu::testing;
    struct Case {
        std::string name;
        std::function<void()> run;
    };
    const std::vector<Case> cases {
        {"only-feature-requests-ask", onlyTheFeatureRequestsAskTheDevice},
        {"report-follows-the-budget", theReportIsOfferedWhileTheRendererHasABudget},
    };
    try {
        for (const auto& test : cases) {
            if (argc > 1 && std::string {argv[1]} != test.name)
                continue;
            test.run();
        }
    } catch (const std::exception& error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
    std::puts("gpu offered features ok");
    return 0;
}
