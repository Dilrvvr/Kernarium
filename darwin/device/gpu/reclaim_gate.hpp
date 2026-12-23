// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>

namespace uml::gpu {

/* Keeps a reclaim of cached GPU memory out of the background: the hold waits
 * for a reclaim under way and none runs while it lasts. The end of a hold waits
 * for nothing, so a return to the application is not held by a reclaim. */
class ReclaimGate final {
public:
    void setHeld(bool held) noexcept {
        held_.store(held);
        if (held) {
            const std::lock_guard wait(mutex_);
        }
    }

    [[nodiscard]] bool held() const noexcept {
        return held_.load();
    }

    /* What `reclaim` freed, one reclaim at a time; 0, without running it, while
     * held. */
    template <class Reclaim> std::uint64_t run(Reclaim&& reclaim) noexcept {
        const std::lock_guard lock(mutex_);
        return held_.load() ? 0U : reclaim();
    }

    /* Runs `change` while no reclaim runs, for what a reclaim reads. */
    template <class Change> void between(Change&& change) noexcept {
        const std::lock_guard lock(mutex_);
        change();
    }

private:
    std::mutex mutex_;
    std::atomic<bool> held_{};
};

} // namespace uml::gpu
