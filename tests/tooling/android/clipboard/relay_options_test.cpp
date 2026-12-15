// SPDX-License-Identifier: GPL-2.0-or-later

#include "options.hpp"

#include <array>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>
#include <limits>

using namespace kernarium::relay;

namespace {

void require(bool condition, const char* message) {
    if (!condition) {
        std::fprintf(stderr, "FAIL clipboard relay options: %s\n", message);
        std::exit(1);
    }
}

std::optional<Arguments> parse(std::initializer_list<const char*> options) {
    std::array<const char*, 12> argv{"relay", "5562", "kernarium_clipboard", "-", "1", "44", "393264"};
    std::copy(options.begin(), options.end(), argv.begin() + 7);
    return parseArguments(static_cast<int>(7 + options.size()), argv.data());
}

void checkArguments() {
    const auto defaults = parse({});
    require(defaults && defaults->options.peerType.empty() && !defaults->options.peerApp
                && !defaults->options.holdHost, "six arguments select the clipboard defaults");
    const auto& profile = defaults->profile;
    require(profile.port == 5562 && profile.magic.empty() && profile.version == 1
                && profile.header == 44 && profile.maximum == 393264
                && std::string_view(defaults->socketName) == "kernarium_clipboard",
            "the clipboard profile and socket name are preserved");

    constexpr const char* type = "--peer-type=example_0";
    constexpr const char* app = "--peer-app";
    constexpr const char* hold = "--hold-host";
    const auto typed = parse({type});
    require(typed && typed->options.peerType == "example_0" && !typed->options.peerApp
                && !typed->options.holdHost, "type alone");
    const auto held = parse({hold});
    require(held && held->options.peerType.empty() && !held->options.peerApp
                && held->options.holdHost, "hold alone");
    const auto typedApp = parse({app, type});
    require(typedApp && typedApp->options.peerType == "example_0" && typedApp->options.peerApp
                && !typedApp->options.holdHost, "app and type");
    const auto typedHeld = parse({hold, type});
    require(typedHeld && typedHeld->options.peerType == "example_0" && !typedHeld->options.peerApp
                && typedHeld->options.holdHost, "hold and type");
    for (const auto order : {std::array{type, app, hold}, std::array{type, hold, app},
                             std::array{app, type, hold}, std::array{app, hold, type},
                             std::array{hold, type, app}, std::array{hold, app, type}}) {
        const auto args = parse({order[0], order[1], order[2]});
        require(args && args->options.peerType == "example_0" && args->options.peerApp
                    && args->options.holdHost, "options in any order");
    }

    constexpr const char* owner = "--peer-user-zero";
    const auto ownerApp = parse({type, app, owner, hold});
    require(ownerApp && ownerApp->options.peerUserZero && ownerApp->options.peerApp
                && ownerApp->options.holdHost && ownerApp->options.peerType == "example_0",
            "owner app profile takes four options");
    require(!parse({app}) && !parse({app, hold}), "app requires a type");
    require(!parse({owner}) && !parse({type, owner}) && !parse({app, owner}), "owner requires a typed app");
    require(!parse({type, app, owner, owner}), "repeated owner restriction");
    require(!parse({type, "--peer-type=other"}), "repeated type");
    require(!parse({type, app, app}), "repeated app");
    require(!parse({hold, hold}), "repeated hold");
    require(!parse({type, app, owner, hold, "--extra"}), "too many arguments");
    for (const auto* bad : {"", "--unknown", "--peer-type", "--peer-type=", "--peer-type=A",
                            "--peer-type=a-b", "--peer-type=a:b", "--peer-type=a b",
                            "--peer-app=true", "--hold-host=true"}) {
        require(!parse({bad}), "unknown or malformed option");
    }
    const std::array badProfile{"relay", "5562x", "relay_socket", "-", "1", "44", "393264"};
    require(!parseArguments(6, badProfile.data()), "missing positional argument");
    require(!parseArguments(7, badProfile.data()), "malformed port");
    const std::array earlyOption{"relay", hold, "5562", "relay_socket", "-", "1", "44", "393264"};
    require(!parseArguments(8, earlyOption.data()), "an option cannot precede the positionals");
    auto positional = badProfile;
    for (const auto* port : {"0", "65536"}) {
        positional[1] = port;
        require(!parseArguments(7, positional.data()), "port bounds");
    }
    positional[1] = "5562";
    positional[4] = "256";
    require(!parseArguments(7, positional.data()), "version bound");
    positional[4] = "1";
    positional[3] = "AB";
    positional[5] = "6";
    require(!parseArguments(7, positional.data()), "header must hold length, magic, and version");
    positional[5] = "44";
    for (const auto* maximum : {"43", "393265"}) {
        positional[6] = maximum;
        require(!parseArguments(7, positional.data()), "frame size bounds");
    }
}

void checkPeers() {
    constexpr std::string_view system = "u:r:system_server:s0";
    constexpr std::string_view app = "u:r:example_0:s0:c1,c256,c512,c768";
    const auto defaults = parse({})->options;
    require(acceptsPeer(defaults, 1000, system), "default system_server");
    require(!acceptsPeer(defaults, 1000, "u:r:system_server:s0:c1")
                && !acceptsPeer(defaults, 1000, "u:r:system_server:s1"),
            "the default requires the exact SELinux context");
    require(!acceptsPeer(defaults, 1000, app) && !acceptsPeer(defaults, 10000, system),
            "the default checks UID and context");
    const auto held = parse({"--hold-host"})->options;
    require(acceptsPeer(held, 1000, system) && !acceptsPeer(held, 10000, system)
                && !acceptsPeer(held, 1000, "u:r:system_server:s0:c1"),
            "hold alone keeps the exact default peer predicate");

    const auto typed = parse({"--peer-type=example_0"})->options;
    require(acceptsPeer(typed, 1000, app) && acceptsPeer(typed, 1000, "u:r:example_0:s1-s2:c0.c4"),
            "type matching accepts MLS levels and categories");
    require(!acceptsPeer(typed, 10000, app) && !acceptsPeer(typed, 101000, app)
                && !acceptsPeer(typed, 1000, system),
            "type alone still requires UID 1000 and the requested type");
    for (const auto* bad : {"", "example_0", "u:r:example_0", "u:r:example_0:", "u:r:example_0::c1",
                            ":r:example_0:s0", "u::example_0:s0", "u:r::s0", "u:r:example_00:s0",
                            "u:r:example:s0", "u:r:my_example_0:s0",
                            "example_0:r:wrong:s0", "u:r:wrong:s0:example_0"}) {
        require(!acceptsPeer(typed, 1000, bad), "malformed context or wrong type");
    }

    const auto apps = parse({"--peer-type=example_0", "--peer-app"})->options;
    for (const auto uid : {10000, 19999, 110001}) {
        require(acceptsPeer(apps, uid, app), "application UID at the boundary or in another user");
    }
    for (const auto uid : {9999, 20000, 29999, 90000, 99999, 0, 1000, 109999, 120000}) {
        require(!acceptsPeer(apps, uid, app), "UID outside the application range");
    }
    const auto owner = parse({"--peer-type=example_0", "--peer-app", "--peer-user-zero"})->options;
    require(acceptsPeer(owner, 10000, app) && acceptsPeer(owner, 19999, app),
            "user-zero speech admits the requested type in user zero");
    require(!acceptsPeer(owner, 110000, app) && !acceptsPeer(owner, 1019999, app)
                && !acceptsPeer(owner, 10000, system),
            "user-zero speech denies other users and other domains");
    require(!acceptsPeer(apps, 10000, system), "an application UID must match the requested type");
    require(!acceptsPeer(apps, std::numeric_limits<uint32_t>::max(), app), "maximum UID is outside the app range");
}

void checkHostArrivals() {
    using enum HostArrival;
    struct Case {
        bool guestConnected;
        bool hostConnected;
        HostArrival normal;
        HostArrival holding;
    };
    const auto defaults = parse({})->options;
    const auto held = parse({"--hold-host"})->options;
    const Clock::time_point now{std::chrono::seconds(10)};
    for (const Case test : {Case{false, false, drop, adopt}, Case{false, true, drop, replaceHeld},
                            Case{true, false, adopt, adopt}, Case{true, true, resetWithDeadline, resetAndHold}}) {
        const auto normal = hostArrival(defaults, test.guestConnected, test.hostConnected);
        const auto holding = hostArrival(held, test.guestConnected, test.hostConnected);
        require(normal == test.normal, "ordinary host arrival");
        require(holding == test.holding, "host arrival with hold enabled");
        const auto expected = test.guestConnected && test.hostConnected
                ? now + std::chrono::seconds(2) : Clock::time_point::max();
        require(hostReplacementDeadline(normal, now) == expected,
                "only an ordinary pair replacement starts the 2 s deadline");
        require(hostReplacementDeadline(holding, now) == Clock::time_point::max(),
                "a held host has no replacement deadline");
    }
    // Hosts A and B and guest G are already queued. G stays queued while both hosts are serviced.
    require(hostListenerFirst(held, false, false, true, true)
                && hostArrival(held, false, false) == adopt,
            "adopt the first queued host before accepting the guest");
    require(hostListenerFirst(held, false, true, true, true)
                && hostArrival(held, false, true) == replaceHeld,
            "replace the first host with the second before accepting the guest");
    require(!hostListenerFirst(held, false, true, true, false),
            "accept the queued guest once the newest host is held");
    require(!hostListenerFirst(defaults, false, false, true, true),
            "ordinary listener order stays guest first from an empty state");
    require(!hostListenerFirst(defaults, false, true, true, true),
            "ordinary listener order stays guest first");
    require(!hostListenerFirst(held, true, true, true, true)
                && !hostListenerFirst(held, false, true, false, true),
            "host priority requires simultaneous readiness and no accepted guest");
}

}  // namespace

int main() {
    checkArguments();
    checkPeers();
    checkHostArrivals();
    std::puts("PASS clipboard relay options, peer checks, and host arrivals");
}
