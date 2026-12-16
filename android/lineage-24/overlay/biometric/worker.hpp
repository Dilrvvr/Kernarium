// SPDX-License-Identifier: Apache-2.0
//
// The thread that does everything the sensor decides: the framework's calls,
// the host's frames, the answers of KeyMint and the timers all become tasks
// here, one at a time, so the sensor's state needs no lock of its own and a
// callback to the framework is never made on a Binder thread. Timers run on the
// steady clock; a cancelled timer never runs. No Android dependency.
#pragma once

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <thread>
#include <utility>

namespace andarium::biometric {
class Worker {
public:
    using Task = std::function<void()>;

    Worker() : thread_([this] { run(); }) {}
    ~Worker() {
        {
            std::lock_guard lock(mutex_);
            quit_ = true;
        }
        wake_.notify_all();
        thread_.join();
    }
    Worker(const Worker&) = delete;
    Worker& operator=(const Worker&) = delete;

    void post(Task task) {
        {
            std::lock_guard lock(mutex_);
            tasks_.push_back(std::move(task));
        }
        wake_.notify_all();
    }

    // Runs the task after `milliseconds` (at least); the id cancels it.
    uint64_t after(int64_t milliseconds, Task task) {
        const auto due = std::chrono::steady_clock::now() + std::chrono::milliseconds(milliseconds < 0 ? 0 : milliseconds);
        uint64_t id;
        {
            std::lock_guard lock(mutex_);
            id = ++last_id_;
            timers_.emplace(Key{due, id}, std::move(task));
            ids_.emplace(id, due);
        }
        wake_.notify_all();
        return id;
    }

    void cancel(uint64_t id) {
        std::lock_guard lock(mutex_);
        const auto found = ids_.find(id);
        if (found == ids_.end()) return;
        timers_.erase(Key{found->second, id});
        ids_.erase(found);
    }

private:
    using Time = std::chrono::steady_clock::time_point;
    using Key = std::pair<Time, uint64_t>;

    void run() {
        std::unique_lock lock(mutex_);
        for (;;) {
            if (quit_) return;
            Task task;
            if (!tasks_.empty()) {
                task = std::move(tasks_.front());
                tasks_.pop_front();
            } else if (!timers_.empty() && timers_.begin()->first.first <= std::chrono::steady_clock::now()) {
                const auto first = timers_.begin();
                task = std::move(first->second);
                ids_.erase(first->first.second);
                timers_.erase(first);
            } else if (timers_.empty()) {
                wake_.wait(lock);
                continue;
            } else {
                wake_.wait_until(lock, timers_.begin()->first.first);
                continue;
            }
            lock.unlock();
            task();
            task = nullptr;
            lock.lock();
        }
    }

    std::mutex mutex_;
    std::condition_variable wake_;
    std::deque<Task> tasks_;
    std::map<Key, Task> timers_;
    std::map<uint64_t, Time> ids_;
    uint64_t last_id_ = 0;
    bool quit_ = false;
    std::thread thread_;
};
}  // namespace andarium::biometric
