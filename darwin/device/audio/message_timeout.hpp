// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <string>
#include <string_view>
#include <vector>

namespace uml::audio {

/* How long the guest's driver waits for the answer to a control message, for
 * every launcher that attaches the sound device. The driver's own second is
 * less than a host may need for the first output of a process, and Android
 * keeps an output whose set-up failed in error until it restarts. */
inline constexpr std::string_view messageTimeoutPrefix{"virtio_snd.msg_timeout_ms="};
inline constexpr std::string_view messageTimeoutArgument{"virtio_snd.msg_timeout_ms=10000"};

/* Adds the argument to a launch's arguments, unless one of them already names
 * the parameter: a person's own value, or a release's, wins. */
inline void appendMessageTimeout(std::vector<std::string>& arguments) {
    for (const auto& argument : arguments)
        if (argument.find(messageTimeoutPrefix) != std::string::npos)
            return;
    arguments.emplace_back(messageTimeoutArgument);
}

} // namespace uml::audio
