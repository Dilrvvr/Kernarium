// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstdint>

namespace kernarium {

/* The runtime serializes these transitions with the corresponding provider
 * gate write. A close may be acknowledged after the runtime releases its
 * lock, so forwarding requests can still commit revocations during a pause. */
class PortForwardGate final {
public:
    [[nodiscard]] std::uint64_t setBootEligible(bool eligible, auto&& publish)
    {
        eligible_ = eligible;
        return publish(open(), eligible);
    }

    [[nodiscard]] std::uint64_t pause(auto&& publish)
    {
        paused_ = true;
        return publish(false, true);
    }

    void resume(int result, auto&& publish)
    {
        waitingForResume_ = result != 0 && paused_;
        if (result != 0)
            return;
        paused_ = false;
        if (open())
            (void)publish(true, true);
    }

    void unpublish() noexcept { eligible_ = false; }

    [[nodiscard]] bool open() const noexcept { return eligible_ && !paused_; }
    [[nodiscard]] bool waitingForResume() const noexcept { return waitingForResume_; }

private:
    bool eligible_ {};
    bool paused_ {};
    bool waitingForResume_ {};
};

} // namespace kernarium
