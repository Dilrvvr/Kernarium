// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "fix.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace uml::gnss {

/* The finest step of the time an epoch carries: a hundredth of a second,
 * truncated. Two times in the same step are the same time to the guest. */
inline constexpr std::int64_t nmeaTimeStepNs = 10'000'000;

/* The step of the stream's clock that `utcNs` falls in. */
[[nodiscard]] constexpr std::int64_t nmeaTimeStep(std::int64_t utcNs) noexcept
{
    auto step = utcNs / nmeaTimeStepNs;
    if (utcNs % nmeaTimeStepNs != 0 && utcNs < 0)
        --step;
    return step;
}

/* The XOR of the characters between '$' and '*', which `body` is. */
[[nodiscard]] std::uint8_t nmeaChecksum(std::string_view body) noexcept;

/* "$" body "*HH\r\n". */
[[nodiscard]] std::string nmeaSentence(std::string_view body);

/* One epoch of the receiver: GGA, RMC, GSA, GST and VTG of talker GN, then
 * $PKRNF, each sentence ended by CR LF. Without a fix every sentence says so
 * and carries the time of `nowUtcNs`; with one they carry the fix's own UTC
 * time (the device gives a repeat of a held fix the epoch's time, so each
 * epoch's is later). The README has the forms. */
[[nodiscard]] std::string nmeaEpoch(
    const std::optional<Fix>& fix,
    std::int64_t nowUtcNs);

} // namespace uml::gnss
