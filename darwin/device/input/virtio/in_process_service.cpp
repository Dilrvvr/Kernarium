// SPDX-License-Identifier: GPL-2.0-or-later

#include "in_process_service.hpp"

#include "stylus.hpp"
#include "vhost_user_server.hpp"

namespace uml::input::virtio {

namespace {

const char* threadName(DeviceKind kind) noexcept {
    switch (kind) {
    case DeviceKind::touchscreen:
        return "uml-touch";
    case DeviceKind::keyboard:
        return "uml-keyboard";
    case DeviceKind::hardwareKeyboard:
        return "uml-hwkeyboard";
    case DeviceKind::mouse:
        return "uml-mouse";
    case DeviceKind::pointer:
        return "uml-pointer";
    case DeviceKind::stylus:
        return "uml-stylus";
    }
    return "uml-input";
}

} // namespace

InProcessInputService::InProcessInputService(DeviceKind kind)
    /* Only the keyboard's first events are worth waiting for: the pointer
     * and the mouse would stand still meanwhile. */
    : events_(std::make_shared<EventQueue>(
          pluggable(kind) ? EventQueue::Attachment::pluggable : EventQueue::Attachment::fixed,
          kind == DeviceKind::hardwareKeyboard ? EventQueue::readerSettle
                                               : std::chrono::milliseconds::zero())),
      service_(std::make_unique<uml::gpu::InProcessVhostUserService>("virtio-input",
          threadName(kind),
          [kind, events = events_] { return std::make_unique<VirtioInputDevice>(kind, events); })) {
    /* The stylus's guest first reads the report that leaves it idle, as it
     * does again after every reset. */
    if (kind == DeviceKind::stylus)
        events_->setResetReport(stylusNeutralReport());
}

InProcessInputService::~InProcessInputService() = default;

uml::platform::UniqueDescriptor InProcessInputService::takeConnectionDescriptor() {
    return service_->takeConnectionDescriptor();
}

std::string InProcessInputService::takeConnectionName() {
    return service_->takeConnectionName();
}

void InProcessInputService::send(std::span<const protocol::InputEvent> events) noexcept {
    events_->enqueue(events);
}

void InProcessInputService::stop() noexcept {
    service_->stop();
}

void InProcessInputService::requestStop() noexcept {
    service_->requestStop();
}

bool InProcessInputService::joinBefore(std::chrono::steady_clock::time_point deadline) noexcept {
    return service_->joinBefore(deadline);
}

} // namespace uml::input::virtio
