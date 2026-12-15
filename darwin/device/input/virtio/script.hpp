// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "protocol.hpp"
#include "virtio_input_device.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace uml::input::virtio::script {

/* A scripted source of the guest's stylus and touchscreen, for the tests of
 * the real transport. A test launcher compiles it in (the macOS launcher's
 * --input-script=); no product launcher and no application links it.
 *
 * A script is text, one command a line, `#` to the end of the line a comment,
 * and the lines in time order. Every line begins with the time in
 * milliseconds from the start of the run (a decimal, "12.5"), and the
 * positions are in the touchscreen's range, 0 through 32767 on both axes:
 *
 *   T pen STATE X Y [force=F|none] [alt=DEG] [az=DEG] [dist=D] [eraser]
 *                   [button] [to=X,Y] [count=N] [hz=HZ]
 *       One stylus report, or N of them. STATE is `hover` (in range),
 *       `touch` (in contact) or `out` (out of range). `force` is the
 *       fraction of the stylus's maximum, 0 through 1, default 0.5, and `none`
 *       is a stylus that cannot tell. `alt` is the altitude in degrees, 0 flat
 *       through 90 upright, default 90; `az` is the direction from the tip
 *       toward the cap in degrees, 0 toward +x and 90 toward +y (down the
 *       display), default 0; `dist` is the hover distance, 0 through 1,
 *       default 0. With `count` the samples run from X,Y to `to` in equal
 *       steps; `hz` spaces them 1/HZ seconds apart, and without it they all
 *       fall at time T, as fast as the queue takes them.
 *   T finger SLOT down|move X Y
 *   T finger SLOT up [X Y]
 *   T finger SLOT cancel
 *       The touchscreen's contact in SLOT, 0 through 9.
 *   T mark TEXT
 *       Writes TEXT to the log when its time comes.
 *
 * compile() writes the whole run as reports at times, which a unit test reads
 * and play() sends. */

enum class Device : std::uint8_t {
    stylus,
    touchscreen,
};

struct Step final {
    /* Microseconds from the start of the run. */
    std::uint64_t atMicros {};
    Device device {Device::stylus};
    /* One whole report, ended by a SYN_REPORT; empty for a mark. */
    std::vector<protocol::InputEvent> events;
    /* A mark's text. */
    std::string mark;
};

struct Plan final {
    /* In time order; steps at one time keep the order of their lines. */
    std::vector<Step> steps;
};

/* The run `text` states, or nothing with `error` set to the line and the
 * reason. A script that asks for no more than the limits below compiles. */
inline constexpr std::size_t maximumSteps = 2'000'000;
inline constexpr double maximumMilliseconds = 3'600'000.0;
[[nodiscard]] std::optional<Plan> compile(
    std::string_view text,
    std::string& error);

/* What `play` sends to and says. */
using Send = std::function<void(Device, std::span<const protocol::InputEvent>)>;
using Log = std::function<void(std::string_view)>;

struct PlayResult final {
    std::size_t sent {};
    bool completed {};
    /* How late a step went out, from its time to the send, in microseconds. */
    std::uint64_t latenessP50Micros {};
    std::uint64_t latenessP99Micros {};
    std::uint64_t latenessMaxMicros {};
};

/* Sends the steps of `plan` at their times, counted from the call, and
 * returns when the last is out or `stop` is set. */
PlayResult play(
    const Plan& plan,
    const Send& send,
    const Log& log,
    const std::atomic<bool>& stop);

/* The devices a run feeds: the current boot's stylus and touchscreen. A guest
 * that restarts has new devices, so a run holds this and not the devices, and
 * a send after detach() goes nowhere. */
class Targets final {
public:
    void attach(
        std::shared_ptr<EventQueue> stylus,
        std::shared_ptr<EventQueue> touchscreen);
    void detach() noexcept;
    void send(Device device, std::span<const protocol::InputEvent> events);

private:
    std::mutex mutex_;
    std::shared_ptr<EventQueue> stylus_;
    std::shared_ptr<EventQueue> touchscreen_;
};

/* A thread that runs the script file `path` each time the file `path` + ".start"
 * appears: it removes that file, reads and compiles the script anew (a test
 * rewrites it between runs) and plays it into `targets`. It reports what it
 * does, and a script it cannot compile, to `log`. */
class Driver final {
public:
    Driver(
        std::filesystem::path path,
        std::shared_ptr<Targets> targets,
        Log log);
    ~Driver();

    Driver(const Driver&) = delete;
    Driver& operator=(const Driver&) = delete;

private:
    void run();

    const std::filesystem::path path_;
    const std::shared_ptr<Targets> targets_;
    const Log log_;
    std::atomic<bool> stop_ {false};
    std::mutex mutex_;
    std::condition_variable wake_;
    std::thread thread_;
};

} // namespace uml::input::virtio::script
