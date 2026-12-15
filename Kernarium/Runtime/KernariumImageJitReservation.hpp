// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <algorithm>
#include <cstddef>
#include <mutex>

namespace kernarium::imagejit {

/* The x86-64 image run fixes its GPU budget even if the debugger is still
 * working. The short lock orders entry into preparation and fixing the
 * budget; the debugger call never holds it. */
class Reservation final {
public:
    [[nodiscard]] bool beginPreparation(std::size_t bytes)
    {
        std::lock_guard lock(mutex_);
        if (gadgets_ || pending_ != 0 || bytes == 0)
            return false;
        pending_ = bytes;
        return true;
    }

    void endPreparation(bool mayRemainMapped)
    {
        std::lock_guard lock(mutex_);
        if (mayRemainMapped)
            retained_ = std::max(retained_, pending_);
        pending_ = 0;
    }

    class GadgetRun final {
    public:
        explicit GadgetRun(Reservation& owner) : owner_(owner)
        {
            std::lock_guard lock(owner_.mutex_);
            owner_.gadgets_ = true;
            bytes_ = std::max(owner_.pending_, owner_.retained_);
        }

        ~GadgetRun()
        {
            std::lock_guard lock(owner_.mutex_);
            owner_.gadgets_ = false;
        }

        GadgetRun(const GadgetRun&) = delete;
        GadgetRun& operator=(const GadgetRun&) = delete;

        [[nodiscard]] std::size_t bytes() const { return bytes_; }

    private:
        Reservation& owner_;
        std::size_t bytes_;
    };

private:
    std::mutex mutex_;
    std::size_t pending_ {};
    std::size_t retained_ {};
    bool gadgets_ {};
};

[[nodiscard]] constexpr std::size_t charge(
    std::size_t prepared, std::size_t reserved)
{
    // The reservation and the prepared byte count can name the same region.
    return std::max(prepared, reserved);
}

} // namespace kernarium::imagejit
