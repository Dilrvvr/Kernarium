// SPDX-License-Identifier: GPL-2.0-or-later

#include "message_timeout.hpp"
#include "require.hpp"

#include <algorithm>
#include <cstdlib>
#include <string>
#include <vector>

namespace {

using uml::audio::appendMessageTimeout;
using uml::testing::require;

const std::string stated{uml::audio::messageTimeoutArgument};

std::size_t named(const std::vector<std::string>& arguments) {
    return static_cast<std::size_t>(
        std::count_if(arguments.begin(), arguments.end(), [](const std::string& argument) {
            return argument.find(uml::audio::messageTimeoutPrefix) != std::string::npos;
        }));
}

// A launcher states the value once, however often it looks again.
void aLaunchStatesTheValueOnce() {
    std::vector<std::string> arguments{"uml", "mem=4096M", "virtio_snd.pcm_buffer_ms=320"};
    appendMessageTimeout(arguments);
    appendMessageTimeout(arguments);
    require(named(arguments) == 1);
    require(arguments.back() == stated);
    require(arguments.size() == 4);
}

// A person's own value, or a release's, stays the only one.
void anOwnValueWins() {
    for (const char* own : {"virtio_snd.msg_timeout_ms=500", "quiet virtio_snd.msg_timeout_ms=500",
             "\"virtio_snd.msg_timeout_ms=20000\""}) {
        std::vector<std::string> arguments{"uml", own, "ncpus=2"};
        const auto before = arguments;
        appendMessageTimeout(arguments);
        require(arguments == before);
    }
}

} // namespace

int main() {
    aLaunchStatesTheValueOnce();
    anOwnValueWins();
    return EXIT_SUCCESS;
}
