// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "request_gate.hpp"
#include "unique_descriptor.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <thread>

namespace uml::virtio {
class SharedMemoryRegions;
class VhostUserDevice;
} // namespace uml::virtio

namespace uml::gpu {

class VhostUserServer;

/* Serves one vhost-user device, on a thread of its own, to the guest of this
 * process. The guest's virtio_uml transport takes one end of a socketpair by
 * its connection name; the service answers on the other end until stop().
 * Every in-process device service is one of these around its own device.
 *
 * The thread blocks while it is idle: it wakes for a message from the guest,
 * for the device's event descriptor (`VhostUserDevice::eventDescriptor()`),
 * for the request gate and for stop(), and for nothing else but the 100 ms
 * retry of a config change the device holds back (the complete list is at
 * `VhostUserServer::setStopShutsDownConnection()`). A device that has work no
 * guest message starts must therefore signal its event descriptor. */
class InProcessVhostUserService final {
public:
    using DeviceFactory =
        std::function<std::unique_ptr<uml::virtio::VhostUserDevice>()>;
    using ServerFactory = std::function<std::unique_ptr<VhostUserServer>()>;

    /* Starts the service thread with the guest timer blocked, creates the
     * device on it, and returns once the server is ready. An exception the
     * thread raised before then is rethrown here. `label` names the device
     * in error messages, `threadName` names the thread, a non-null
     * `sharedMemoryRegions` is given to the server before it runs, and so is
     * a non-null `requestGate`, through which the caller holds the device's
     * requests back. */
    InProcessVhostUserService(
        std::string label,
        std::string threadName,
        DeviceFactory makeDevice,
        std::shared_ptr<uml::virtio::SharedMemoryRegions>
            sharedMemoryRegions = {},
        std::shared_ptr<RequestGate> requestGate = {});
    /* The same, for a device whose server needs more than the device, such
     * as the GPU's display: `makeServer` builds the whole server on the
     * service thread. */
    InProcessVhostUserService(
        std::string label,
        std::string threadName,
        ServerFactory makeServer,
        std::shared_ptr<uml::virtio::SharedMemoryRegions>
            sharedMemoryRegions = {},
        std::shared_ptr<RequestGate> requestGate = {});
    ~InProcessVhostUserService();

    InProcessVhostUserService(const InProcessVhostUserService&) = delete;
    InProcessVhostUserService& operator=(
        const InProcessVhostUserService&) = delete;

    /* Transfers the guest end once, retaining the server end. */
    [[nodiscard]] UniqueDescriptor takeConnectionDescriptor();
    /* For callers managing the named descriptor themselves. */
    [[nodiscard]] std::string takeConnectionName();
    /* Stops serving and joins the thread; later calls do nothing. It wakes the
     * thread by shutting the connection down, which the idle thread waits on. */
    void stop() noexcept;

    /* stop() in two halves, for the end of a process that stops many services:
     * requestStop() only asks, so every thread winds down at once, and
     * joinBefore() waits for this one until `deadline` and says whether it
     * ended. A thread that has not ended by then (its device is stuck in a
     * call that does not return) is detached, and later calls to stop() and
     * the destructor do not wait for it. Its device keeps running on it until
     * the process ends, so only a process that is ending calls this; a caller
     * that goes on uses stop(). */
    void requestStop() noexcept;
    [[nodiscard]] bool joinBefore(std::chrono::steady_clock::time_point deadline) noexcept;

    /* The service thread, as pthread_self() gives it (the exit drain's
     * exit_drain_caller() is one), or zero before it runs. An exit that began
     * on that thread, a fault in the device, finds it in its handler: nothing
     * the device would have run for the drain will run. */
    [[nodiscard]] std::uintptr_t threadToken() const noexcept;

private:
    /* What the thread uses, owned by the thread as much as by this object: a
     * thread detached at the end of a process keeps it alive. */
    struct ThreadState;
    static void run(const std::shared_ptr<ThreadState>& state) noexcept;

    std::string label_;
    std::shared_ptr<ThreadState> state_;
    std::array<UniqueDescriptor, 2> descriptors_;
    UniqueDescriptor stopDescriptor_;
    std::string connectionName_;
    std::thread thread_;
};

/* The guest kernel argument that hands the virtio_uml transport the endpoint
 * named `connection` as a device of type `deviceId`. */
[[nodiscard]] inline std::string virtioDeviceArgument(
    const std::string& connection,
    std::uint32_t deviceId)
{
    return "virtio_uml.device=" + connection + ":" + std::to_string(deviceId);
}

} // namespace uml::gpu
