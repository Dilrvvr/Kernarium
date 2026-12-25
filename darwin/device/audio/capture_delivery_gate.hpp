// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <atomic>
#include <cstdint>
#include <thread>

namespace uml::audio {

/* Whether the audio a microphone has converted may still be written to the
 * capture ring it was started for.
 *
 * The microphone opens and closes on a thread of its own, so that the guest's
 * transport thread never waits for the system, and the ring belongs to the
 * capture source, which may be gone the moment the transport thread has
 * stopped the microphone. The gate is what makes that stop final without
 * waiting for the system: next() closes the gate and returns once no
 * delivery is under way, and nothing delivers after it returns, whatever the
 * microphone's thread does later.
 *
 * Each start and stop of the microphone is a new version. The thread that
 * opens the microphone reads the version it opens for and opens the gate for
 * that version when the microphone runs; if the transport thread stopped or
 * started it meanwhile, the version has moved on and the gate stays closed. */
class CaptureDeliveryGate final {
public:
    /* A new start or stop: closes the gate, waits for a delivery that is under way (the conversion and write of one
     * buffer), and returns the version the microphone must now be opened for. */
    std::uint64_t next() noexcept {
        std::uint64_t seen = state_.load(std::memory_order_seq_cst);
        std::uint64_t moved{};
        do {
            moved = ((seen >> 1) + 1) << 1;
        } while (!state_.compare_exchange_weak(seen, moved, std::memory_order_seq_cst));
        while (busy_.load(std::memory_order_seq_cst))
            std::this_thread::yield();
        return moved >> 1;
    }

    [[nodiscard]] std::uint64_t version() const noexcept {
        return state_.load(std::memory_order_acquire) >> 1;
    }

    /* Opens the gate for `version`; false, and still closed, if a later start or stop has been made. */
    bool open(std::uint64_t version) noexcept {
        std::uint64_t seen = state_.load(std::memory_order_seq_cst);
        do {
            if ((seen >> 1) != version)
                return false;
        } while (
            !state_.compare_exchange_weak(seen, (version << 1) | 1U, std::memory_order_seq_cst));
        return true;
    }

    /* Runs `write` if the gate is open. Called by the thread that delivers, which holds no other claim on the ring. */
    template <typename Write> bool deliver(Write&& write) noexcept(noexcept(write())) {
        // Sequentially consistent: either this sees the gate closed, or next() sees this delivery under way.
        busy_.store(true, std::memory_order_seq_cst);
        const bool open = (state_.load(std::memory_order_seq_cst) & 1U) != 0;
        if (open)
            write();
        busy_.store(false, std::memory_order_release);
        return open;
    }

private:
    // The version in the upper bits, the open bit in the lowest.
    std::atomic<std::uint64_t> state_{};
    std::atomic<bool> busy_{};
};

} // namespace uml::audio
