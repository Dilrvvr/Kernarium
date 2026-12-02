// SPDX-License-Identifier: GPL-2.0-or-later
//
// The guest GNSS HAL as the engine runs it (the overlay's nmea.hpp parser and
// location_policy.hpp pacer and listener policy) reading what the host device
// sends in the driver's own 256-byte buffers. Test support only: it includes
// the overlay's Apache-2.0 headers, and the binaries that do are built and
// run by the test suite and never distributed.
#pragma once

#include "gnss_device_guest.hpp"
#include "location_policy.hpp"
#include "nmea.hpp"
#include "require.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace gnssdevicetest {

using andarium::gnss::ReportPacer;
using andarium::gnss::listener_sentences;
using andarium::gnss::make_location;
namespace nmea = andarium::gnss::nmea;

// What the driver hands the guest at a time.
constexpr std::size_t driverBuffer = 256;
/* The guest's HAL as the engine runs it: the parser over the stream, the
 * pacer over the epochs, and what the framework is finally given. */
struct Hal final {
    /* Reads one buffer; false when the device had nothing to give. */
    bool read(Guest& guest)
    {
        const auto result = guest.receive(driverBuffer);
        if (result.action == VhostUserQueueAction::retry)
            return false;
        require(!result.response.empty() && result.response.size() <= driverBuffer);
        feed(std::string_view(
                 reinterpret_cast<const char*>(result.response.data()), result.response.size()),
             guest.now);
        return true;
    }

    /* Reads until the device has nothing more. */
    void drain(Guest& guest)
    {
        while (read(guest)) {
        }
    }

    /* Waits for the device to have another epoch, and reads it. */
    void next(Guest& guest)
    {
        while (!read(guest))
            guest.serve();
        drain(guest);
    }

    void feed(std::string_view bytes, std::int64_t realtimeNs)
    {
        for (const nmea::Epoch& epoch : parser.feed(bytes)) {
            ++epochs;
            parsed.push_back(epoch);
            for (auto& sentence : listener_sentences(epoch))
                listener.push_back(std::move(sentence));
            if (epoch.position.fix_class == nmea::FixClass::none)
                continue;
            positions.push_back(epoch.position.latitude);
            boottime += 2 * second;
            if (!pacer.admit(epoch.position.utc_ms, boottime, 1000))
                continue;
            if (const auto location = make_location(epoch.position, realtimeNs, boottime))
                reported.push_back(Report {epoch.position.utc_ms, location->latitude});
        }
    }

    struct Report final {
        std::int64_t utcMs {};
        double latitude {};
    };
    nmea::Parser parser;
    ReportPacer pacer;
    std::int64_t boottime {};
    int epochs {};
    /* Every epoch the parser completed, as it completed it. */
    std::vector<nmea::Epoch> parsed;
    /* The latitude of every epoch the parser completed with a position,
     * whether or not it became a report. */
    std::vector<double> positions;
    /* Every sentence an NMEA listener of the framework would be given. */
    std::vector<std::string> listener;
    std::vector<Report> reported;
};

} // namespace gnssdevicetest
