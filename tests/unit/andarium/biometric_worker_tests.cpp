// SPDX-License-Identifier: GPL-2.0-or-later
//
// The fingerprint sensor's worker (overlay/biometric/worker.hpp): every task
// runs on its one thread and in order, a timer runs once and after its delay,
// a cancelled timer never runs, and a task may post and arm more.
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <thread>
#include <vector>

#include "require.hpp"
#include "worker.hpp"

using namespace andarium::biometric;
using uml::testing::require;
using namespace std::chrono_literals;

namespace {
// Waits for the worker to run everything posted so far.
void drain(Worker& worker) {
    std::mutex mutex;
    std::condition_variable done;
    bool reached = false;
    worker.post([&] {
        std::lock_guard lock(mutex);
        reached = true;
        done.notify_all();
    });
    std::unique_lock lock(mutex);
    require(done.wait_for(lock, 10s, [&] { return reached; }), "the worker runs its tasks");
}

void test_tasks_run_in_order_on_one_thread() {
    Worker worker;
    std::vector<int> order;
    std::vector<std::thread::id> threads;
    for (int i = 0; i < 100; i++) {
        worker.post([&, i] {
            order.push_back(i);
            threads.push_back(std::this_thread::get_id());
        });
    }
    drain(worker);
    require(order.size() == 100, "every task ran");
    for (int i = 0; i < 100; i++)
        require(order[i] == i, "in the order posted");
    for (const auto& id : threads)
        require(id == threads[0] && id != std::this_thread::get_id(), "on the worker's thread");
}

void test_timers() {
    Worker worker;
    std::mutex mutex;
    std::condition_variable fired;
    std::vector<int> order;
    const auto started = std::chrono::steady_clock::now();
    const auto note = [&](int value) {
        std::lock_guard lock(mutex);
        order.push_back(value);
        fired.notify_all();
    };
    worker.after(120, [&] { note(3); });
    worker.after(40, [&] { note(1); });
    const uint64_t cancelled = worker.after(80, [&] { note(99); });
    worker.after(80, [&] { note(2); });
    worker.cancel(cancelled);
    worker.cancel(cancelled);
    worker.cancel(123456);
    std::unique_lock lock(mutex);
    require(fired.wait_for(lock, 10s, [&] { return order.size() == 3; }), "three timers run");
    const auto elapsed = std::chrono::steady_clock::now() - started;
    require(order == std::vector<int>({1, 2, 3}),
        "in the order of their times, and the cancelled one never");
    require(elapsed >= 120ms, "no timer runs before its time");
    lock.unlock();
    std::this_thread::sleep_for(150ms);
    lock.lock();
    require(order.size() == 3, "nothing runs twice or late");
}

void test_tasks_that_post_and_arm() {
    Worker worker;
    std::atomic<int> ran{0};
    worker.post([&] {
        ran++;
        worker.post([&] { ran++; });
        worker.after(10, [&] { ran++; });
    });
    for (int waited = 0; ran < 3 && waited < 1000; waited++)
        std::this_thread::sleep_for(10ms);
    require(ran == 3, "a task may post and arm");
    // A timer cancelled by a task that runs before it.
    std::atomic<bool> late{false};
    const uint64_t id = worker.after(200, [&] { late = true; });
    worker.post([&worker, id] { worker.cancel(id); });
    std::this_thread::sleep_for(300ms);
    require(!late, "a timer cancelled from the worker never runs");
}

void test_destruction_with_pending_work() {
    std::atomic<int> ran{0};
    {
        Worker worker;
        worker.after(60000, [&] { ran++; });
        worker.post([&] { std::this_thread::sleep_for(50ms); });
        worker.post([&] { ran++; });
    }
    require(ran <= 1, "a timer that is minutes away does not delay the end of the worker");
}
}  // namespace

int main() {
    test_tasks_run_in_order_on_one_thread();
    test_timers();
    test_tasks_that_post_and_arm();
    test_destruction_with_pending_work();
    std::puts("biometric worker tests passed");
    return 0;
}
