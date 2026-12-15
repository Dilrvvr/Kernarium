// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "frame.hpp"

#include <charconv>
#include <optional>

#ifdef __ANDROID__
#include <private/android_filesystem_config.h>
#endif

namespace kernarium::relay {

inline constexpr uint32_t kSystemUid = 1000;
inline constexpr uint32_t kUserOffset = 100000;
inline constexpr uint32_t kAppStart = 10000;
inline constexpr uint32_t kAppEnd = 19999;

#ifdef __ANDROID__
static_assert(kSystemUid == AID_SYSTEM);
static_assert(kUserOffset == AID_USER_OFFSET);
static_assert(kAppStart == AID_APP_START);
static_assert(kAppEnd == AID_APP_END);
#endif

struct Options {
    std::string_view peerType;
    bool peerApp = false;
    bool peerUserZero = false;
    bool holdHost = false;
};

struct Arguments {
    Profile profile;
    const char* socketName;
    Options options;
};

inline bool parseUnsigned(std::string_view value, unsigned& result) {
    const auto end = value.data() + value.size();
    const auto parsed = std::from_chars(value.data(), end, result);
    return parsed.ec == std::errc{} && parsed.ptr == end;
}

inline std::optional<Arguments> parseArguments(int argc, const char* const* argv) {
    Arguments args{};
    auto& [port, magic, version, header, maximum] = args.profile;
    if (argc < 7 || argc > 11 || !parseUnsigned(argv[1], port)
            || !parseUnsigned(argv[4], version) || !parseUnsigned(argv[5], header)
            || !parseUnsigned(argv[6], maximum)) {
        return std::nullopt;
    }
    args.socketName = argv[2];
    magic = std::string_view(argv[3]) == "-" ? std::string_view{} : argv[3];
    // The init entry specifies the length-prefixed frame profile.
    if (port == 0 || port > 65535 || version > 255 || header < 5 + magic.size()
            || maximum < header || maximum > kMaxFrame) {
        return std::nullopt;
    }

    auto& options = args.options;
    constexpr std::string_view typePrefix = "--peer-type=";
    for (int index = 7; index < argc; ++index) {
        const std::string_view option = argv[index];
        if (option.starts_with(typePrefix) && options.peerType.empty()) {
            const auto type = option.substr(typePrefix.size());
            if (type.empty() || type.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789_")
                    != std::string_view::npos) {
                return std::nullopt;
            }
            options.peerType = type;
        } else if (option == "--peer-app" && !options.peerApp) {
            options.peerApp = true;
        } else if (option == "--peer-user-zero" && !options.peerUserZero) {
            options.peerUserZero = true;
        } else if (option == "--hold-host" && !options.holdHost) {
            options.holdHost = true;
        } else {
            return std::nullopt;
        }
    }
    if ((options.peerApp && options.peerType.empty()) || (options.peerUserZero && !options.peerApp)) {
        return std::nullopt;
    }
    return args;
}

inline bool acceptsUid(const Options& options, uint32_t uid) {
    if (!options.peerApp) {
        return uid == kSystemUid;
    }
    const auto appId = uid % kUserOffset;
    return appId >= kAppStart && appId <= kAppEnd && (!options.peerUserZero || uid < kUserOffset);
}

inline std::string_view contextType(std::string_view context) {
    // Skip the user and role. The rest after type is the MLS range, which can contain colons.
    for (int field = 0; field < 2; ++field) {
        const auto end = context.find(':');
        if (end == 0 || end == std::string_view::npos) {
            return {};
        }
        context.remove_prefix(end + 1);
    }
    const auto end = context.find(':');
    if (end == std::string_view::npos || end + 1 == context.size() || context[end + 1] == ':') {
        return {};
    }
    return context.substr(0, end);
}

inline bool acceptsPeer(const Options& options, uint32_t uid, std::string_view context) {
    return acceptsUid(options, uid)
            && (options.peerType.empty() ? context == "u:r:system_server:s0"
                                         : contextType(context) == options.peerType);
}

enum class HostArrival { drop, adopt, replaceHeld, resetAndHold, resetWithDeadline };

inline HostArrival hostArrival(const Options& options, bool guestConnected, bool hostConnected) {
    if (!guestConnected) {
        if (!options.holdHost) {
            return HostArrival::drop;
        }
        return hostConnected ? HostArrival::replaceHeld : HostArrival::adopt;
    }
    if (!hostConnected) {
        return HostArrival::adopt;
    }
    return options.holdHost ? HostArrival::resetAndHold : HostArrival::resetWithDeadline;
}

inline bool hostListenerFirst(const Options& options, bool guestConnected, bool hostConnected,
                              bool guestReady, bool hostReady) {
    if (guestConnected || !guestReady || !hostReady) {
        return false;
    }
    const auto arrival = hostArrival(options, false, hostConnected);
    return arrival == HostArrival::adopt || arrival == HostArrival::replaceHeld;
}

inline Clock::time_point hostReplacementDeadline(HostArrival arrival, Clock::time_point now) {
    return arrival == HostArrival::resetWithDeadline ? now + kDeadline : Clock::time_point::max();
}

}  // namespace kernarium::relay
