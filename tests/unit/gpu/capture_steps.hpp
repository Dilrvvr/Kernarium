// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

/* The capture steps a test watches (vnc_display_testing.hpp), and the one
 * thread it holds at a step until it lets it go. A held thread gives up by
 * itself and fails the run, so that a hang is a failure. */

#include "vnc_display_testing.hpp"

#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <mutex>

namespace uml::testing {

class CaptureSteps final {
public:
    using Step = uml::gpu::testing::CaptureStep;

    CaptureSteps() {
        uml::gpu::testing::setCaptureObserver([this](Step step) { taken(step); });
    }
    ~CaptureSteps() {
        uml::gpu::testing::setCaptureObserver({});
    }
    CaptureSteps(const CaptureSteps&) = delete;
    CaptureSteps& operator=(const CaptureSteps&) = delete;

    /* The next thread that takes `step` waits there. */
    void hold(Step step) {
        std::lock_guard lock(mutex_);
        held_ = step;
        holding_ = true;
        reached_ = false;
        released_ = false;
    }

    [[nodiscard]] bool waitReached() {
        std::unique_lock lock(mutex_);
        return changed_.wait_for(lock, limit, [this] { return reached_; });
    }

    void release() {
        {
            std::lock_guard lock(mutex_);
            released_ = true;
        }
        changed_.notify_all();
    }

    [[nodiscard]] unsigned count(Step step) {
        std::lock_guard lock(mutex_);
        return counts_[static_cast<std::size_t>(step)];
    }

private:
    static constexpr auto limit = std::chrono::seconds(20);

    void taken(Step step) {
        std::unique_lock lock(mutex_);
        ++counts_[static_cast<std::size_t>(step)];
        if (!holding_ || step != held_)
            return;
        holding_ = false;
        reached_ = true;
        changed_.notify_all();
        if (!changed_.wait_for(lock, limit, [this] { return released_; })) {
            std::fputs("capture steps: a held thread was never released\n", stderr);
            std::_Exit(1);
        }
    }

    std::mutex mutex_;
    std::condition_variable changed_;
    std::array<unsigned, 8> counts_{};
    Step held_{};
    bool holding_{};
    bool reached_{};
    bool released_{};
};

} // namespace uml::testing
