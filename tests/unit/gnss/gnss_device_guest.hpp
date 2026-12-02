// SPDX-License-Identifier: GPL-2.0-or-later
//
// The GNSS device behind a test clock and a power log, with a guest that plays
// the driver's two queues. Everything runs on the test's thread, as the
// transport's worker would. Test support only.
#pragma once

#include "in_process_service.hpp"
#include "protocol.hpp"
#include "require.hpp"
#include "virtio_gnss_device.hpp"
#include "wire_bytes.hpp"

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include <poll.h>

namespace gnssdevicetest {

namespace protocol = uml::gnss::protocol;
using namespace std::chrono_literals;
using uml::gnss::Endpoint;
using uml::gnss::VirtioGnssDevice;
using uml::testing::bytes;
using uml::testing::require;
using uml::virtio::VhostUserQueueAction;

// 2026-11-10 13:45:30 UTC.
constexpr std::int64_t second = 1'000'000'000;
constexpr std::int64_t start = 1'794'318'330 * second;
constexpr std::int64_t wireTick = 10'000'000;

bool readable(int descriptor, std::chrono::milliseconds timeout)
{
    pollfd entry {.fd = descriptor, .events = POLLIN, .revents = 0};
    return ::poll(&entry, 1, static_cast<int>(timeout.count())) == 1;
}

/* The device behind a test clock and a power log, with a guest that plays
 * the driver's two queues. Everything runs on the test's thread, as the
 * transport's worker would. */
struct Guest final {
    explicit Guest(
        std::unique_ptr<uml::gnss::FixSource> source = {},
        std::chrono::milliseconds period = 20ms)
        : endpoint(std::make_shared<Endpoint>(
              std::move(source),
              Endpoint::Clocks {
                  .utcNs = [this] { return now; },
                  .monotonicNs = [this] { return now + monotonicOffset; },
              }))
        , device(
              endpoint,
              VirtioGnssDevice::Options {
                  .period = period,
                  .clock = [this] { return now; },
              })
    {
        endpoint->setPowerObserver([this](bool on) { powerLog.push_back(on); });
        endpoint->setWakeHook([this] { ++wakes; });
    }

    void power(bool on)
    {
        const protocol::Control message {
            .version = protocol::version,
            .power = on ? 1U : 0U,
        };
        const auto result = device.processQueue(
            protocol::controlQueue, 1, bytes(message), 0);
        require(result.action == VhostUserQueueAction::complete);
        require(result.response.empty());
    }

    uml::virtio::VhostUserQueueResult receive(std::size_t capacity)
    {
        return device.processQueue(protocol::receiveQueue, 2, {}, capacity);
    }

    /* Fills buffers of `capacity` until the device has nothing more. */
    std::string takeAll(std::size_t capacity = 100)
    {
        std::string text;
        for (;;) {
            const auto result = receive(capacity);
            if (result.action == VhostUserQueueAction::retry) {
                require(result.response.empty());
                return text;
            }
            require(result.action == VhostUserQueueAction::complete);
            require(!result.response.empty() && result.response.size() <= capacity);
            text.append(result.response.begin(), result.response.end());
        }
    }

    /* Waits for an epoch the guest has not yet taken, running what the
     * transport would on the way. The device changes only inside these calls,
     * so the clock a test sets before one is the clock its epoch is made at. */
    std::string takeNext(std::chrono::milliseconds timeout = 2000ms)
    {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        for (;;) {
            auto text = takeAll();
            if (!text.empty())
                return text;
            const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
                deadline - std::chrono::steady_clock::now());
            require(left > 0ms, "an epoch arrives");
            serve(left);
        }
    }

    /* Waits for the transport to be told something, and runs what it does. */
    void serve(std::chrono::milliseconds timeout = 2000ms)
    {
        require(readable(device.eventDescriptor(), timeout), "the device is told");
        device.drainEventSource();
    }

    /* Runs what is pending, without waiting. */
    void settle()
    {
        while (readable(device.eventDescriptor(), 0ms))
            device.drainEventSource();
    }

    /* The wall clock is corrected without time passing: the monotonic clock,
     * which the endpoint ages a fix by, does not follow. */
    void stepClock(std::int64_t delta)
    {
        now += delta;
        monotonicOffset -= delta;
    }

    /* The host sleeps: time passes on the monotonic clock alone, and the wall
     * clock is set after the wake with stepClock. */
    void sleepFor(std::int64_t duration) { monotonicOffset += duration; }

    /* What the observers write to is declared before the device, so that it
     * outlives the device: destroying the device powers the receiver off, and
     * that reaches the observers. */
    std::int64_t now {start};
    std::int64_t monotonicOffset {};
    std::vector<bool> powerLog;
    int wakes {};
    std::shared_ptr<Endpoint> endpoint;
    VirtioGnssDevice device;
};

} // namespace gnssdevicetest
