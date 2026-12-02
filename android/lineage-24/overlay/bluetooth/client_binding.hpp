// SPDX-License-Identifier: Apache-2.0
//
// The stack that is opening or open, as the HAL's service object holds it: its
// callback, named by the client id the HAL gave its initialize. Everything the
// HAL does for a stack goes through the id it was queued with, so that a
// completion, an event or a death notice that arrives after that stack closed,
// or after another has been recorded, finds nothing (or the old callback, never
// the new one) and changes nothing. No Android dependency: the callback is any
// type held by a shared pointer.
#pragma once

#include <cstdint>
#include <memory>
#include <mutex>
#include <utility>

#include "hal_core.hpp"

namespace andarium::bluetooth {
template <typename Callback>
class ClientBinding {
public:
    // Records the stack `id` is opening; false (and nothing recorded) when one
    // is recorded.
    bool bind(ClientId id, std::shared_ptr<Callback> callback) {
        std::lock_guard lock(mutex_);
        if (callback_ != nullptr) return false;
        id_ = id;
        callback_ = std::move(callback);
        return true;
    }

    bool bound() const {
        std::lock_guard lock(mutex_);
        return callback_ != nullptr;
    }

    // The callback of the stack `id`, or none when that stack is not the one
    // recorded.
    std::shared_ptr<Callback> callback(ClientId id) const {
        std::lock_guard lock(mutex_);
        return callback_ != nullptr && id_ == id ? callback_ : nullptr;
    }

    // Forgets the stack `id` and returns its callback; none, and nothing
    // changed, when that stack is not the one recorded.
    std::shared_ptr<Callback> release(ClientId id) {
        std::lock_guard lock(mutex_);
        if (callback_ == nullptr || id_ != id) return nullptr;
        id_ = 0;
        return std::exchange(callback_, nullptr);
    }

    // Forgets whichever stack is recorded: the stack's own close.
    std::pair<ClientId, std::shared_ptr<Callback>> release_any() {
        std::lock_guard lock(mutex_);
        const ClientId id = std::exchange(id_, 0);
        return {id, std::exchange(callback_, nullptr)};
    }

private:
    mutable std::mutex mutex_;
    ClientId id_ = 0;
    std::shared_ptr<Callback> callback_;
};
}  // namespace andarium::bluetooth
