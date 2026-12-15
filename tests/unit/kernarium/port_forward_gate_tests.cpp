// SPDX-License-Identifier: GPL-2.0-or-later
#include "KernariumPortForwardGate.hpp"
#include "require.hpp"

#include <cerrno>
#include <cstdio>

namespace {

struct Link {
    bool eligible {};
    bool active {};
    bool listening {};
    bool retained {};
    std::uint64_t revision {};

    std::uint64_t publish(bool open, bool retain)
    {
        eligible = open;
        retained = retain;
        listening = active && eligible;
        return ++revision;
    }

    int open(int result)
    {
        active = result == 0;
        listening = active && eligible;
        return result;
    }
};

} // namespace

int main()
{
    using uml::testing::require;
    kernarium::PortForwardGate gate;
    Link link;
    const auto publish = [&](bool open, bool retain) { return link.publish(open, retain); };
    require(!gate.open(), "no boot holds the gate closed");
    require(gate.setBootEligible(true, publish) == 1 && gate.open() && !link.listening,
        "normal boot opens the gate before the link opens");
    require(link.open(0) == 0 && link.listening, "first open installs the saved forward");

    require(gate.pause(publish) == 2 && !link.listening && link.retained &&
            !gate.open() && !gate.waitingForResume(),
        "quiesce publishes a close with retained connections and returns its wait ticket");
    gate.resume(-ETIMEDOUT, publish);
    require(link.revision == 2 && !link.listening && gate.waitingForResume(),
        "an unanswered wake keeps the gate closed");
    gate.resume(0, publish);
    require(link.revision == 3 && link.listening && !gate.waitingForResume(),
        "an accepted wake opens the gate");

    require(gate.setBootEligible(false, publish) == 4 && !link.listening && !link.retained,
        "boot end closes the gate and retires connections before resetting the link");
    require(link.open(-EIO) == -EIO, "resetLink open failed");
    require(gate.setBootEligible(false, publish) == 5 && link.open(0) == 0 && !link.listening,
        "Recovery leaves an opened provider gated after a failed resetLink");
    gate.resume(0, publish);
    require(link.revision == 5 && !gate.open() && !gate.waitingForResume(),
        "a wake cannot make Recovery eligible");

    require(gate.pause(publish) == 6, "pause returned the provider acknowledgement ticket");
    require(gate.setBootEligible(true, publish) == 7 && !link.listening,
        "selecting a normal boot during a pause cannot open a listener");
    gate.resume(0, publish);
    require(link.revision == 8 && link.listening,
        "a resume with no suspended guest releases a held boot on the open provider");
    std::puts("PASS: the forward gate publishes first open, failed reopen, Recovery, pause and confirmed wake");
}
