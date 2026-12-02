// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "context_memory_ledger.hpp"
#include "request_gate.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

namespace uml::gpu {

/* The guest processes with a request waiting behind a closed request gate:
 * the owners, as the ledger has them, of the contexts the gate names
 * (RequestGate::waiters). A context the ledger does not know, or whose name
 * carries no process, names none, and a process with several contexts is named
 * once. Writes up to `out.size()` of them, in the order their contexts began
 * to wait, and returns how many; none while the gate is open. Allocates
 * nothing and waits for no request: a read of two small tables, for any
 * thread. */
[[nodiscard]] inline std::size_t heldWaiterProcesses(
    const RequestGate& gate,
    const ContextMemoryLedger& ledger,
    std::span<ProcessIdentity> out) noexcept
{
    std::array<std::uint32_t, RequestGate::maximumWaiters> contexts {};
    const auto count = gate.waiters(contexts);
    std::size_t written = 0;
    for (std::size_t index = 0; index < count && written < out.size(); ++index) {
        const auto identity = ledger.processIdentityOf(contexts[index]);
        if (!identity)
            continue;
        const auto named = out.begin() + static_cast<std::ptrdiff_t>(written);
        if (std::any_of(out.begin(), named, [&](const ProcessIdentity& other) {
                return other.pid == identity->pid;
            }))
            continue;
        out[written++] = *identity;
    }
    return written;
}

} // namespace uml::gpu
