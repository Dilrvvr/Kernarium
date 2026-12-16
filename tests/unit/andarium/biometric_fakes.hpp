// SPDX-License-Identifier: GPL-2.0-or-later
//
// What the fingerprint sensor's tests stand in for the outside with: a file
// system that loses power at a chosen operation, timers on a clock that the
// test moves, and a random source that is deterministic and never zero.
#pragma once

#include <algorithm>
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "fp_store.hpp"
#include "sensor_core.hpp"

namespace andarium::biometric::testing {
using Bytes = std::vector<uint8_t>;

// Files in memory. Operation `cut_at` (counted from 1 over write_synced, rename,
// unlink and sync_dir) and every later one fail, as when the power goes: a write
// that is cut leaves half its bytes in the temporary file, and a directory sync
// that is cut loses the renames and unlinks made since the last sync when
// `lose_unsynced` is set.
class MemoryFiles final : public Files {
public:
    std::map<std::string, Bytes> files;
    bool directory_readable = true;
    bool lose_unsynced = false;
    int operations = 0;
    int cut_at = 0;

    MemoryFiles() {
        synced_ = files;
    }

    Presence read(const std::string& path, Bytes& out) override {
        if (!directory_readable)
            return Presence::unreadable;
        const auto found = files.find(path);
        if (found == files.end())
            return Presence::absent;
        out = found->second;
        return Presence::present;
    }
    bool write_synced(const std::string& path, std::span<const uint8_t> data) override {
        if (!step()) {
            files[path] = Bytes(data.begin(), data.begin() + data.size() / 2);
            return false;
        }
        files[path] = Bytes(data.begin(), data.end());
        return true;
    }
    bool rename(const std::string& from, const std::string& to) override {
        if (!step())
            return false;
        const auto found = files.find(from);
        if (found == files.end())
            return false;
        files[to] = std::move(found->second);
        files.erase(from);
        return true;
    }
    bool unlink(const std::string& path) override {
        if (!step())
            return false;
        files.erase(path);
        return true;
    }
    bool sync_dir(const std::string&) override {
        if (!step()) {
            if (lose_unsynced)
                files = synced_;
            return false;
        }
        synced_ = files;
        return true;
    }

    // The power goes at the `more`th operation from now.
    void cut_after(int more) {
        cut_at = operations + more;
    }

    // The power is back: the disk is what the cut left.
    void restore_power() {
        cut_at = 0;
        cut_ = false;
        operations = 0;
        synced_ = files;
    }

private:
    bool step() {
        if (cut_)
            return false;
        operations++;
        if (cut_at != 0 && operations == cut_at) {
            cut_ = true;
            return false;
        }
        return true;
    }

    bool cut_ = false;
    std::map<std::string, Bytes> synced_;
};

// Timers and the boot-time clock, moved by the test.
class FakeClock final : public Timers, public Clock {
public:
    int64_t now = 100000;

    uint64_t after(int64_t milliseconds, std::function<void()> task) override {
        const uint64_t id = ++last_;
        tasks_[id] = {now + std::max<int64_t>(milliseconds, 0), std::move(task)};
        return id;
    }
    void cancel(uint64_t id) override {
        tasks_.erase(id);
    }
    int64_t boottime_ms() override {
        return now;
    }

    std::size_t pending() const {
        return tasks_.size();
    }
    // The process that owned the timers is gone.
    void clear() {
        tasks_.clear();
    }

    // Runs the timers that fall due while the clock moves by `milliseconds`, in order.
    void advance(int64_t milliseconds) {
        const int64_t target = now + milliseconds;
        for (;;) {
            auto first = tasks_.end();
            for (auto it = tasks_.begin(); it != tasks_.end(); ++it) {
                if (it->second.first <= target &&
                    (first == tasks_.end() || it->second.first < first->second.first)) {
                    first = it;
                }
            }
            if (first == tasks_.end())
                break;
            now = std::max(now, first->second.first);
            auto task = std::move(first->second.second);
            tasks_.erase(first);
            task();
        }
        now = target;
    }

private:
    uint64_t last_ = 0;
    std::map<uint64_t, std::pair<int64_t, std::function<void()>>> tasks_;
};

// Never zero, never repeating within a test.
class FakeRandom final : public Random {
public:
    void fill(uint8_t* bytes, std::size_t size) override {
        for (std::size_t i = 0; i < size; i++) {
            state_ = state_ * 6364136223846793005ull + 1442695040888963407ull;
            bytes[i] = uint8_t(state_ >> 33) | 1;
        }
    }

private:
    uint64_t state_ = 12345;
};
}  // namespace andarium::biometric::testing
