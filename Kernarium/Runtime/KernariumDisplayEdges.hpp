// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "KernariumRuntime.h"
#include "block/android_display_edges.hpp"

#include <cerrno>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>

namespace kernarium::displayedges {

/* The shape of the screen's edges an Android guest is told at boot (runtime API
 * 53): the text of the kernel argument androidboot.kernarium.edges, which the
 * release's command-line file cannot set. The grammar and its length are
 * uml::android's (android_display_edges.hpp, which the macOS launcher shares).
 * A value is never a reason to fail a boot: one that is not valid is dropped
 * with a line, and the boot carries no argument. */

/* What a request states before the value was added to it. */
inline constexpr std::size_t bootSizeBeforeDisplayEdges =
    offsetof(kernarium_runtime_boot, android_display_edges);

/* The value in `text`, which is the caller's string: empty for none, for a
 * value that is not valid (the verdict goes to `log` in one line) and for one
 * longer than the longest value, of which no more than one byte past the
 * limit is read. */
[[nodiscard]] inline std::string readValue(const char* text, std::FILE* log)
{
    if (text == nullptr || text[0] == '\0')
        return {};
    const std::size_t length =
        ::strnlen(text, uml::android::displayEdgesMaximumBytes + 1U);
    const std::string_view value {text, length};
    const auto verdict = uml::android::checkDisplayEdges(value).verdict;
    if (verdict == uml::android::DisplayEdgesVerdict::accepted)
        return std::string {value};
    std::fprintf(
        log,
        "Kernarium: ignoring an invalid display edges value (%.*s)\n",
        static_cast<int>(uml::android::displayEdgesVerdictName(verdict).size()),
        uml::android::displayEdgesVerdictName(verdict).data());
    return {};
}

/* What `boot` states for the run's first boot: the value when its struct_size
 * covers the field and the text is valid, and none otherwise. An older caller,
 * whose request ends before the field, states none. */
[[nodiscard]] inline std::string requestedValue(
    const kernarium_runtime_boot& boot, std::FILE* log)
{
    if (boot.struct_size <
        bootSizeBeforeDisplayEdges + sizeof(boot.android_display_edges))
        return {};
    return readValue(boot.android_display_edges, log);
}

/* The value each boot of the run carries. A run begins with what its request
 * states, which the run's first boot always carries: a call that comes while the
 * run is still being set up does not change it. set_android_display_edges
 * replaces what the restarts carry, and the application keeps that current.
 * Each boot composes its argument from what is held at that moment, so a call
 * that races a restart is answered by one boot or the next: the guest's own
 * check after boot covers either. */
class NextBoot final {
public:
    /* A run begins: its request's value is the first boot's, and what the
     * restarts carry until the application says otherwise. */
    void begin(std::string value)
    {
        std::lock_guard lock {mutex_};
        first_ = value;
        value_ = std::move(value);
    }

    /* The application's value for the restarts: 0 for a valid one, which
     * replaces the last, or for none (null or empty), which clears it;
     * -EINVAL for one that is not valid, which clears it too, with a line on
     * `log`: the guest then boots as if told nothing. */
    int set(const char* text, std::FILE* log)
    {
        const bool states = text != nullptr && text[0] != '\0';
        std::string value = readValue(text, log);
        const bool invalid = states && value.empty();
        std::lock_guard lock {mutex_};
        value_ = std::move(value);
        return invalid ? -EINVAL : 0;
    }

    /* What the restarts carry. */
    [[nodiscard]] std::string current() const
    {
        std::lock_guard lock {mutex_};
        return value_;
    }

    /* What the run's first boot carries: its request's value. */
    [[nodiscard]] std::string requested() const
    {
        std::lock_guard lock {mutex_};
        return first_;
    }

    /* The argument a boot carries, or empty: none for a recovery boot. */
    [[nodiscard]] std::string argument(bool recovery, bool firstBoot) const
    {
        return uml::android::displayEdgesArgument(
            firstBoot ? requested() : current(), recovery);
    }

private:
    mutable std::mutex mutex_;
    std::string first_;
    std::string value_;
};

} // namespace kernarium::displayedges
