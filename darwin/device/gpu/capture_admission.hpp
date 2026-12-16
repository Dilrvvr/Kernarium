// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "capture_writer.hpp"
#include "../vhost_user/request_gate.hpp"

#include <memory>
#include <utility>

namespace uml::gpu {

/* The hold rule for a capture's GPU work, owned by the request gate: the
 * capture enters the gate as the device's own work (RequestGate::Activity::
 * timer) right before it begins GPU work, and leaves it once the work is
 * committed. A closed gate refuses the entry, so no GPU work begins after a
 * hold; a hold that closes the gate first waits, as for a request, for a
 * capture that entered before it. */
[[nodiscard]] inline CaptureAdmission gateAdmission(std::shared_ptr<RequestGate> gate) {
    return [gate = std::move(gate)]() -> std::shared_ptr<void> {
        struct Permission {
            std::shared_ptr<RequestGate> gate;
            RequestGate::Entry entry;
        };
        auto entry = gate->enter(RequestGate::Activity::timer);
        if (!entry)
            return nullptr;
        try {
            return std::make_shared<Permission>(Permission{gate, std::move(entry)});
        } catch (...) {
            return nullptr;
        }
    };
}

} // namespace uml::gpu
