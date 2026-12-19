// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "platform/descriptor.hpp"
#include "protocol.hpp"
#include "virtio_input_device.hpp"

#include <chrono>
#include <cstdint>
#include <memory>
#include <span>
#include <string>

namespace uml::gpu {
class InProcessVhostUserService;
}

namespace uml::input::virtio {

class InProcessInputService final {
public:
    explicit InProcessInputService(DeviceKind kind);
    ~InProcessInputService();

    InProcessInputService(const InProcessInputService&) = delete;
    InProcessInputService& operator=(const InProcessInputService&) = delete;

    [[nodiscard]] uml::platform::UniqueDescriptor takeConnectionDescriptor();
    [[nodiscard]] std::string takeConnectionName();
    void send(std::span<const protocol::InputEvent> events) noexcept;
    /* States the device's one switch before the guest probes it
     * (EventQueue::setSwitch). */
    void setSwitch(EventQueue::Switch state) noexcept { events_->setSwitch(state); }
    /* The host's side of the device, for what a plain send does not cover:
     * plugging, the status sink and the registration (EventQueue). */
    [[nodiscard]] const std::shared_ptr<EventQueue>& events() const noexcept
    {
        return events_;
    }
    void stop() noexcept;
    /* The two halves of the service's stop() for the end of a process, as
     * InProcessVhostUserService gives them. */
    void requestStop() noexcept;
    [[nodiscard]] bool joinBefore(std::chrono::steady_clock::time_point deadline) noexcept;

private:
    std::shared_ptr<EventQueue> events_;
    std::unique_ptr<uml::gpu::InProcessVhostUserService> service_;
};

} // namespace uml::input::virtio
