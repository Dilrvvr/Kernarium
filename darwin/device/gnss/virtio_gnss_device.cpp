// SPDX-License-Identifier: GPL-2.0-or-later

#include "virtio_gnss_device.hpp"

#include "nmea_writer.hpp"
#include "protocol.hpp"

#include <algorithm>
#include <limits>
#include <cstring>
#include <stdexcept>

namespace uml::gnss {

VirtioGnssDevice::VirtioGnssDevice(
    std::shared_ptr<Endpoint> endpoint,
    Options options)
    : endpoint_(std::move(endpoint))
    , period_(options.period)
    , clock_(std::move(options.clock))
{
    if (endpoint_ == nullptr)
        throw std::invalid_argument("Virtio GNSS endpoint is required");
    if (period_ <= std::chrono::milliseconds::zero())
        throw std::invalid_argument("Virtio GNSS epoch period must be positive");
    seenGeneration_ = endpoint_->generation();
}

VirtioGnssDevice::~VirtioGnssDevice()
{
    reset();
}

const char* VirtioGnssDevice::name() const noexcept
{
    return "Virtio Kernarium GNSS";
}

std::uint64_t VirtioGnssDevice::features() const noexcept
{
    return 0;
}

std::size_t VirtioGnssDevice::queueCount() const noexcept
{
    return protocol::queueCount;
}

std::vector<std::uint8_t> VirtioGnssDevice::configuration() const
{
    return {};
}

void VirtioGnssDevice::writeConfiguration(
    std::uint32_t,
    std::uint32_t,
    std::span<const std::uint8_t>)
{
}

int VirtioGnssDevice::eventDescriptor() const noexcept
{
    return endpoint_->eventDescriptor();
}

std::int64_t VirtioGnssDevice::now() const
{
    if (clock_)
        return clock_();
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

void VirtioGnssDevice::makeEpoch()
{
    const auto time = now();
    std::optional<Fix> fix;
    const auto snapshot = endpoint_->snapshot(time);
    if (const auto& held = snapshot.held) {
        fix = held->fix;
        // The guest reports each time once, and the wall clock may step back,
        // so the time an epoch carries is chosen by what was written before,
        // at the resolution of the stream: a fix keeps its own time only while
        // that is fresh and a step later than the last one written (a
        // measurement cannot lie in the future, so it is never later than the
        // epoch); every other epoch carries the epoch's time, as a receiver
        // that measured it again would, and never less than one step beyond
        // the last time written.
        const bool own = held->ageNs <= freshNs &&
            (!lastStep_ || nmeaTimeStep(fix->utcNs) > *lastStep_);
        auto stamp = own ? std::min(fix->utcNs, time) : time;
        if (lastStep_)
            stamp = std::max(stamp, (*lastStep_ + 1) * nmeaTimeStepNs);
        fix->utcNs = stamp;
        lastStep_ = nmeaTimeStep(stamp);
    }
    // The guest holds the front of an epoch it was cut off from, and its
    // parser ends an epoch at the next GGA or at a $PKRNF. The first thing it
    // is given is therefore a $PKRNF that says "no fix": the epoch it began
    // ends with no position, and what follows is a new one.
    static const std::string terminator = nmeaSentence("PKRNF,N,,,,");
    epoch_ = torn_ ? terminator : std::string();
    prefix_ = epoch_.size();
    epoch_ += nmeaEpoch(fix, time);
    delivered_ = 0;
    progress_ = 0;
    epochCarriesFix_ = fix.has_value();
    epochWithdrawals_ = snapshot.withdrawals;
    // The epoch's own position stops being current at this instant, whatever
    // the host reports in its place.
    if (snapshot.held) {
        const auto left = snapshot.held->expiresInNs;
        epochExpiresNs_ =
            snapshot.monotonicNs > std::numeric_limits<std::int64_t>::max() - left ?
            std::numeric_limits<std::int64_t>::max() :
            snapshot.monotonicNs + left;
    }
}

void VirtioGnssDevice::retireWithdrawnEpoch()
{
    if (!epochCarriesFix_ || epoch_.empty())
        return;
    const auto snapshot = endpoint_->snapshot(now());
    // The epoch's own position is judged, not the one that may have replaced
    // it since: it has expired when its own time is up.
    if (snapshot.held && snapshot.withdrawals == epochWithdrawals_ &&
        snapshot.monotonicNs <= epochExpiresNs_)
        return;
    // The position has been withdrawn or has expired since the epoch was made:
    // none of what the guest has not taken may reach it. What it has taken is
    // a front the next epoch closes.
    if (delivered_ > 0)
        torn_ = true;
    makeEpoch();
}

void VirtioGnssDevice::setPower(bool powered)
{
    if (powered == powered_)
        return;
    powered_ = powered;
    if (powered) {
        // A report that came while the receiver was off is already in the
        // epoch, so it needs no second one.
        seenGeneration_ = endpoint_->generation();
        lastStep_.reset();
        endpoint_->setPowered(true, now());
        makeEpoch();
        endpoint_->startTimer(period_);
        // The control queue's kick ran this, so the receive queue's waiting
        // buffers are not tried again unless the transport is told.
        endpoint_->poke();
    } else {
        endpoint_->stopTimer();
        // The guest's parser may go on with the same stream when it is next
        // powered, so an epoch it was cut off from is closed then.
        if (delivered_ > 0)
            torn_ = true;
        epoch_.clear();
        delivered_ = 0;
        progress_ = 0;
        epochCarriesFix_ = false;
        lastStep_.reset();
        endpoint_->setPowered(false, now());
    }
}

uml::virtio::VhostUserQueueResult VirtioGnssDevice::processQueue(
    std::uint32_t index,
    std::uint64_t,
    std::span<const std::uint8_t> request,
    std::size_t responseCapacity)
{
    const uml::virtio::VhostUserQueueResult complete {
        .action = uml::virtio::VhostUserQueueAction::complete,
        .response = {},
    };
    switch (index) {
    case protocol::receiveQueue: {
        // A buffer the device fills carries no request, and a buffer with no
        // room can never be filled; both are returned empty rather than kept.
        if (!request.empty() || responseCapacity == 0)
            return complete;
        if (!powered_)
            return {};
        // The guest's kick can be served before the event that told the device
        // the position is gone, so what is true is decided here, as the bytes
        // leave.
        retireWithdrawnEpoch();
        if (delivered_ >= epoch_.size())
            return {};
        const auto count = std::min(responseCapacity, epoch_.size() - delivered_);
        uml::virtio::VhostUserQueueResult result;
        result.action = uml::virtio::VhostUserQueueAction::complete;
        result.response.assign(
            reinterpret_cast<const std::uint8_t*>(epoch_.data()) + delivered_,
            reinterpret_cast<const std::uint8_t*>(epoch_.data()) + delivered_ +
                count);
        delivered_ += count;
        if (delivered_ >= prefix_)
            torn_ = false;
        if (delivered_ == epoch_.size()) {
            epoch_.clear();
            delivered_ = 0;
            progress_ = 0;
            prefix_ = 0;
            epochCarriesFix_ = false;
        }
        return result;
    }
    case protocol::controlQueue: {
        if (request.size() == sizeof(protocol::Control)) {
            const auto message =
                uml::virtio::fromBytes<protocol::Control>(request);
            if (message.version == protocol::version)
                setPower(message.power != 0);
        }
        return complete;
    }
    default:
        break;
    }
    throw std::runtime_error("invalid Virtio GNSS queue index");
}

void VirtioGnssDevice::reset() noexcept
{
    try {
        setPower(false);
    } catch (...) {
    }
}

void VirtioGnssDevice::drainEventSource()
{
    const bool timer = endpoint_->drain();
    if (!powered_)
        return;
    // A withdrawn position is replaced at once, whatever the guest has taken.
    // What the guest took of the epoch is judged before that.
    const bool stalled = !epoch_.empty() && delivered_ == progress_;
    retireWithdrawnEpoch();
    const auto generation = endpoint_->generation();
    const bool reported = generation != seenGeneration_;
    if (!timer && !reported)
        return;
    seenGeneration_ = generation;

    // An epoch of which the guest has taken nothing new for a whole period
    // means the guest is not reading: it suspended itself.
    // An epoch the guest has begun to take is finished before a new one.
    if (delivered_ == 0)
        makeEpoch();
    // A report restarts the period, so the epochs stay a period apart.
    if (reported && !timer)
        endpoint_->startTimer(period_);
    if (timer) {
        progress_ = delivered_;
        if (stalled)
            endpoint_->requestWake();
    }
}

} // namespace uml::gnss
