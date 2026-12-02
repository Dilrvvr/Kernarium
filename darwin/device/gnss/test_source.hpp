// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "fix.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>

namespace uml::gnss {

/* The `--location` values of the test launchers (`uml-darwin-gnss-test` for a
 * Linux guest, `uml-darwin-android17-gnss-test` for an Android one), which no
 * product launcher links: everything makeSyntheticSource names, and
 *   silent:LAT,LON[,ALT[,ACC]]  the `fixed:` fix, reported once at the
 *                               guest's power-on and then held as a host
 *                               that stands still holds it (fix.hpp)
 *   interrupted:LAT,LON,ALT,SPEED,COURSE[,GROUP]
 *                               an approximate fix that carries an altitude,
 *                               a speed and a course (as iOS gives one),
 *                               withdrawn once per power-on in the middle of
 *                               an epoch: see InterruptedSource below
 * A power-off forgets `silent:`'s fix, and the next power-on reports it again,
 * dated then. Returns null and sets `error` for any other value. */
[[nodiscard]] std::unique_ptr<FixSource> makeTestLocationSource(
    std::string_view specification,
    std::string& error);

/* A host that withdraws a position while the guest holds the front of its
 * epoch, with nothing but the answers of `latest()`.
 *
 * The device asks its source once when it makes an epoch and once for each
 * receive buffer it serves (VirtioGnssDevice::retireWithdrawnEpoch), and an
 * approximate epoch with an altitude, a speed and a course is 303 bytes, so it
 * is two 256-byte buffers: make, buffer 1, buffer 2. An epoch is made at the
 * epoch timer, a second after the one before, and its buffers are served at
 * once; so the queries of one epoch lie close together and those of the next
 * lie a second later. The source groups the queries by that: a query that comes
 * `groupGapNs` or more after the one before starts a group, and the group is
 * the epoch. It answers the third query of group `cutGroup` (the second
 * buffer, after the first was served) with no fix, once per power-on. The
 * device then ends the epoch it holds with no fix, makes a new one (a fourth
 * query) and serves its first buffer unasked; the guest's next buffer is the
 * fifth query. The guest has been given the front of an approximate epoch,
 * with its altitude, speed and course, and the no-fix sentence that closes it.
 *
 * The decision counts queries within a group and takes no time but the gap that
 * separates two epochs, so a slow host cannot move the cut within an epoch.
 * What a stall can do is split a group, or add a query to it, or merge the
 * queries of two epoch timers into one group (a timer that runs 500 ms late
 * lands within the gap of the next one); the cut then does not land in the
 * second buffer of an epoch the guest has begun to read, and the record shows
 * it: every query is recorded with its group, its index, its time and its
 * answer, one line each (recordLine). Whoever reads the record judges that the
 * groups before the cut hold three queries each, the cut group five (fix, fix,
 * withdrawn, fix, fix) and that every group begins within a fraction of the
 * gap of its period after the power-on. The first group of a power-on holds
 * three or four, depending on the order of the transport's first events. */
inline constexpr std::int64_t groupGapNs = 500'000'000;
inline constexpr unsigned defaultCutGroup = 4;

/* One line of the record: the Nth query since power-on, its group, its index
 * in the group, the host clock in milliseconds, the time since the query before
 * (-1 for the first of a power-on) and the answer. */
[[nodiscard]] std::string recordLine(
    unsigned query,
    unsigned group,
    unsigned index,
    std::int64_t utcMs,
    std::int64_t gapMs,
    bool withdrawn);
/* The lines for a power-on and a power-off. */
[[nodiscard]] std::string recordPowerLine(bool powered, std::int64_t utcMs);

using RecordSink = std::function<void(const std::string& line)>;

/* The source of `interrupted:`, with the record written to `record`. */
[[nodiscard]] std::unique_ptr<FixSource> makeInterruptedSource(
    Fix fix,
    unsigned cutGroup,
    RecordSink record);

} // namespace uml::gnss
