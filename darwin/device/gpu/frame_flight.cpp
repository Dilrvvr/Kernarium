// SPDX-License-Identifier: GPL-2.0-or-later

#include "frame_flight.hpp"

namespace uml::gpu {

bool FrameFlight::claim() noexcept
{
    std::lock_guard lock(mutex_);
    if (inFlight_ || closed_)
        return false;
    inFlight_ = true;
    return true;
}

void FrameFlight::release() noexcept
{
    {
        std::lock_guard lock(mutex_);
        inFlight_ = false;
    }
    released_.notify_all();
}

bool FrameFlight::available() const noexcept
{
    std::lock_guard lock(mutex_);
    return !inFlight_ && !closed_;
}

bool FrameFlight::inFlight() const noexcept
{
    std::lock_guard lock(mutex_);
    return inFlight_;
}

bool FrameFlight::settle(std::chrono::milliseconds timeout) noexcept
{
    std::unique_lock lock(mutex_);
    return released_.wait_for(lock, timeout, [this] { return !inFlight_; });
}

bool FrameFlight::close(std::chrono::milliseconds timeout) noexcept
{
    {
        std::lock_guard lock(mutex_);
        closed_ = true;
    }
    return settle(timeout);
}

} // namespace uml::gpu
