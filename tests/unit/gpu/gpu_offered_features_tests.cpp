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

/* A product's device offers the features it offered before the 10-bit
 * scanout and no other: its own bits 0 to 23 (the 3D renderer, the blob
 * resources, the context-init flags, the context fence, the colour extension
 * and the memory report; the EDID too, for a display with a pixel density,
 * which this connection has not), none of them the 10-bit scanout, which only
 * the colour-test launcher's option offers. The set is spelled out, not
 * derived from the device.
 * Mutant: the 10-bit scanout is offered whatever the display says. */
void aProductOffersTheFeaturesItAlwaysDid()
{
    withBudgetedConnection([](FenceHoldingRenderer&, int socket) {
        const auto offered = getFeatures(socket);
        const std::uint64_t today = (1ULL << 0U) | (1ULL << 3U) |
            (1ULL << 4U) | (1ULL << 20U) | (1ULL << 22U) | (1ULL << 23U);
        constexpr std::uint64_t deviceBits = (1ULL << 24U) - 1U;
        require((offered & deviceBits) == today,
                "the device's own features are not those of before: " +
                    std::to_string(offered & deviceBits));
        require((offered & (1ULL << 21U)) == 0,
                "the 10-bit scanout is offered with no option");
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
        {"product-offers-todays-features", aProductOffersTheFeaturesItAlwaysDid},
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
