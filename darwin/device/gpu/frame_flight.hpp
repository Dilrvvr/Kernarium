// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <chrono>
#include <condition_variable>
#include <mutex>

namespace uml::gpu {

/* The one frame a presentation has on the host GPU at a time.
 *
 * A draw claims it before it asks the layer for a drawable and releases it in
 * the command buffer's completed handler, on a thread of Metal's. The
 * presentation's end waits for the release: a process that ends with the
 * buffer still queued leaves the host's kernel an open command queue to
 * finish, and a late draw after that would commit a new one. close() refuses
 * every claim from then on and waits, within a bound, for the frame that is
 * out; settle() waits without closing, for an exit that unwinds nothing.
 *
 * Thread-safe. Its lock is the innermost: a caller may hold its own while it
 * claims or releases, and nothing here calls out. */
class FrameFlight {
public:
    /* Takes the place; false when a frame has it or the flight is closed. */
    [[nodiscard]] bool claim() noexcept;
    /* Gives the place back and wakes a wait. */
    void release() noexcept;
    /* Whether claim() would succeed. */
    [[nodiscard]] bool available() const noexcept;
    /* Whether a frame is out. */
    [[nodiscard]] bool inFlight() const noexcept;
    /* Waits until no frame is out, or `timeout`; whether none is. */
    [[nodiscard]] bool settle(std::chrono::milliseconds timeout) noexcept;
    /* Refuses every later claim, then settle(). */
    [[nodiscard]] bool close(std::chrono::milliseconds timeout) noexcept;

private:
    mutable std::mutex mutex_;
    std::condition_variable released_;
    bool inFlight_ {};
    bool closed_ {};
};

} // namespace uml::gpu
