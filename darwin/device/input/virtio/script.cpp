// SPDX-License-Identifier: GPL-2.0-or-later

#include "script.hpp"

#include "stylus.hpp"
#include "touchscreen.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <numbers>
#include <system_error>
#include <utility>

namespace uml::input::virtio::script {

namespace {

constexpr double positionMaximum = protocol::touchscreenAbsoluteMaximum;
constexpr double maximumRate = 100'000.0;

bool parseNumber(std::string_view text, double& value)
{
    if (text.empty())
        return false;
    const std::string copy(text);
    char* end = nullptr;
    errno = 0;
    const double parsed = std::strtod(copy.c_str(), &end);
    if (end != copy.c_str() + copy.size() || errno == ERANGE ||
        !std::isfinite(parsed))
        return false;
    value = parsed;
    return true;
}

bool parseCount(std::string_view text, std::size_t& value)
{
    std::size_t parsed {};
    const auto [end, error] =
        std::from_chars(text.data(), text.data() + text.size(), parsed);
    if (error != std::errc {} || end != text.data() + text.size())
        return false;
    value = parsed;
    return true;
}

std::vector<std::string_view> split(std::string_view line)
{
    std::vector<std::string_view> tokens;
    std::size_t index = 0;
    while (index < line.size()) {
        while (index < line.size() && (line[index] == ' ' || line[index] == '\t'))
            ++index;
        const std::size_t begin = index;
        while (index < line.size() && line[index] != ' ' && line[index] != '\t')
            ++index;
        if (index > begin)
            tokens.push_back(line.substr(begin, index - begin));
    }
    return tokens;
}

std::string_view trim(std::string_view text)
{
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t' ||
                             text.front() == '\r'))
        text.remove_prefix(1);
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t' ||
                             text.back() == '\r'))
        text.remove_suffix(1);
    return text;
}

/* The compiler's state: what the stateful touchscreen encoder holds, and the
 * slots a script has down. */
class Compiler final {
public:
    [[nodiscard]] bool line(std::string_view text, std::string& error);
    [[nodiscard]] Plan finish();

private:
    struct Pen final {
        enum class State { hover, touch, out } state {State::hover};
        double x {};
        double y {};
        double force {0.5};
        bool noForce {};
        double altitudeDegrees {90.0};
        double azimuthDegrees {};
        double distance {};
        bool eraser {};
        bool button {};
        bool hasTarget {};
        double toX {};
        double toY {};
        std::size_t count {1};
        double hertz {};
    };

    [[nodiscard]] bool pen(
        std::uint64_t at,
        const std::vector<std::string_view>& tokens,
        std::string& error);
    [[nodiscard]] bool finger(
        std::uint64_t at,
        const std::vector<std::string_view>& tokens,
        std::string& error);
    [[nodiscard]] bool add(Step step, std::string& error);

    Plan plan_;
    Touchscreen touchscreen_;
    std::array<bool, protocol::touchscreenContactCount> down_ {};
    std::array<std::pair<std::uint32_t, std::uint32_t>,
               protocol::touchscreenContactCount>
        last_ {};
    std::uint64_t previous_ {};
};

bool Compiler::add(Step step, std::string& error)
{
    if (plan_.steps.size() >= maximumSteps) {
        error = "the script holds more than the limit of steps";
        return false;
    }
    plan_.steps.push_back(std::move(step));
    return true;
}

bool Compiler::pen(
    std::uint64_t at,
    const std::vector<std::string_view>& tokens,
    std::string& error)
{
    if (tokens.size() < 5) {
        error = "pen needs a state and a position";
        return false;
    }
    Pen pen;
    if (tokens[2] == "hover")
        pen.state = Pen::State::hover;
    else if (tokens[2] == "touch")
        pen.state = Pen::State::touch;
    else if (tokens[2] == "out")
        pen.state = Pen::State::out;
    else {
        error = "the state of a pen is hover, touch or out";
        return false;
    }
    if (!parseNumber(tokens[3], pen.x) || !parseNumber(tokens[4], pen.y) ||
        pen.x < 0.0 || pen.x > positionMaximum || pen.y < 0.0 ||
        pen.y > positionMaximum) {
        error = "a position is a number from 0 through 32767";
        return false;
    }
    for (std::size_t index = 5; index < tokens.size(); ++index) {
        const std::string_view option = tokens[index];
        const std::size_t equals = option.find('=');
        const std::string_view name = option.substr(0, equals);
        const std::string_view value =
            equals == std::string_view::npos ? std::string_view {} :
                                               option.substr(equals + 1);
        bool good = true;
        if (name == "eraser" && equals == std::string_view::npos) {
            pen.eraser = true;
        } else if (name == "button" && equals == std::string_view::npos) {
            pen.button = true;
        } else if (name == "force") {
            if (value == "none") {
                pen.noForce = true;
            } else {
                good = parseNumber(value, pen.force) && pen.force >= 0.0 &&
                       pen.force <= 1.0;
            }
        } else if (name == "alt") {
            good = parseNumber(value, pen.altitudeDegrees) &&
                   pen.altitudeDegrees >= 0.0 && pen.altitudeDegrees <= 90.0;
        } else if (name == "az") {
            good = parseNumber(value, pen.azimuthDegrees);
        } else if (name == "dist") {
            good = parseNumber(value, pen.distance) && pen.distance >= 0.0 &&
                   pen.distance <= 1.0;
        } else if (name == "to") {
            const std::size_t comma = value.find(',');
            good = comma != std::string_view::npos &&
                   parseNumber(value.substr(0, comma), pen.toX) &&
                   parseNumber(value.substr(comma + 1), pen.toY) &&
                   pen.toX >= 0.0 && pen.toX <= positionMaximum &&
                   pen.toY >= 0.0 && pen.toY <= positionMaximum;
            pen.hasTarget = good;
        } else if (name == "count") {
            good = parseCount(value, pen.count) && pen.count >= 1 &&
                   pen.count <= maximumSteps;
        } else if (name == "hz") {
            good = parseNumber(value, pen.hertz) && pen.hertz > 0.0 &&
                   pen.hertz <= maximumRate;
        } else {
            error = "unknown pen option '" + std::string(option) + "'";
            return false;
        }
        if (!good) {
            error = "bad value in pen option '" + std::string(option) + "'";
            return false;
        }
    }
    if ((pen.hasTarget || pen.hertz > 0.0) && pen.count < 2) {
        error = "to and hz need a count of 2 or more";
        return false;
    }
    if (plan_.steps.size() + pen.count > maximumSteps) {
        error = "the script holds more than the limit of steps";
        return false;
    }
    /* The last sample's time, before it is rounded or added to the line's: a
     * rate this slow puts it past what a 64-bit count of microseconds holds. */
    if (pen.hertz > 0.0) {
        const double endMilliseconds = static_cast<double>(at) / 1000.0 +
            static_cast<double>(pen.count - 1) * 1000.0 / pen.hertz;
        if (!(endMilliseconds <= maximumMilliseconds)) {
            error = "the samples run past the limit of the script's time";
            return false;
        }
    }
    const double toX = pen.hasTarget ? pen.toX : pen.x;
    const double toY = pen.hasTarget ? pen.toY : pen.y;
    for (std::size_t index = 0; index < pen.count; ++index) {
        const double fraction = pen.count > 1 ?
            static_cast<double>(index) / static_cast<double>(pen.count - 1) :
            0.0;
        StylusSample sample;
        sample.x = pen.x + (toX - pen.x) * fraction;
        sample.y = pen.y + (toY - pen.y) * fraction;
        sample.force = pen.force;
        sample.noForce = pen.noForce;
        sample.altitude = pen.altitudeDegrees * std::numbers::pi / 180.0;
        const double azimuth = pen.azimuthDegrees * std::numbers::pi / 180.0;
        sample.azimuthX = std::cos(azimuth);
        sample.azimuthY = std::sin(azimuth);
        sample.distance = pen.distance;
        sample.inRange = pen.state != Pen::State::out;
        sample.contact = pen.state == Pen::State::touch;
        sample.eraser = pen.eraser;
        sample.button = pen.button;
        const auto report = encodeStylus(sample);
        if (!report) {
            error = "the encoder refused a sample";
            return false;
        }
        Step step;
        step.atMicros = at;
        if (pen.hertz > 0.0)
            step.atMicros += static_cast<std::uint64_t>(std::llround(
                static_cast<double>(index) * 1'000'000.0 / pen.hertz));
        step.device = Device::stylus;
        step.events.assign(report->span().begin(), report->span().end());
        if (!add(std::move(step), error))
            return false;
    }
    return true;
}

bool Compiler::finger(
    std::uint64_t at,
    const std::vector<std::string_view>& tokens,
    std::string& error)
{
    std::size_t slot {};
    if (tokens.size() < 4 || !parseCount(tokens[2], slot) ||
        slot >= protocol::touchscreenContactCount) {
        error = "finger needs a slot from 0 through 9 and an action";
        return false;
    }
    const std::string_view action = tokens[3];
    const bool needsPosition = action == "down" || action == "move";
    if (!needsPosition && action != "up" && action != "cancel") {
        error = "the action of a finger is down, move, up or cancel";
        return false;
    }
    auto [x, y] = last_[slot];
    const std::size_t given = tokens.size() - 4;
    if (given != 0) {
        double px {};
        double py {};
        if (given != 2 || action == "cancel" || !parseNumber(tokens[4], px) ||
            !parseNumber(tokens[5], py) || px < 0.0 || px > positionMaximum ||
            py < 0.0 || py > positionMaximum) {
            error = "a finger position is two numbers from 0 through 32767";
            return false;
        }
        x = static_cast<std::uint32_t>(std::llround(px));
        y = static_cast<std::uint32_t>(std::llround(py));
    } else if (needsPosition) {
        error = "down and move need a position";
        return false;
    }
    TouchscreenReport report;
    if (action == "down") {
        if (down_[slot]) {
            error = "the slot is down already";
            return false;
        }
        report = touchscreen_.touch(static_cast<std::uint32_t>(slot), x, y, true);
        down_[slot] = true;
    } else if (action == "move") {
        if (!down_[slot]) {
            error = "the slot is not down";
            return false;
        }
        report = touchscreen_.touch(static_cast<std::uint32_t>(slot), x, y, true);
    } else {
        if (!down_[slot]) {
            error = "the slot is not down";
            return false;
        }
        report = action == "up" ?
            touchscreen_.touch(static_cast<std::uint32_t>(slot), x, y, false) :
            touchscreen_.cancel(static_cast<std::uint32_t>(slot));
        down_[slot] = false;
    }
    last_[slot] = {x, y};
    Step step;
    step.atMicros = at;
    step.device = Device::touchscreen;
    step.events.assign(report.span().begin(), report.span().end());
    return add(std::move(step), error);
}

bool Compiler::line(std::string_view text, std::string& error)
{
    const std::size_t comment = text.find('#');
    if (comment != std::string_view::npos)
        text = text.substr(0, comment);
    text = trim(text);
    if (text.empty())
        return true;
    const auto tokens = split(text);
    double milliseconds {};
    if (tokens.size() < 2 || !parseNumber(tokens[0], milliseconds) ||
        milliseconds < 0.0 || milliseconds > maximumMilliseconds) {
        error = "a line begins with its time in milliseconds";
        return false;
    }
    const auto at = static_cast<std::uint64_t>(std::llround(milliseconds * 1000.0));
    if (at < previous_) {
        error = "the time goes backwards";
        return false;
    }
    previous_ = at;
    if (tokens[1] == "pen")
        return pen(at, tokens, error);
    if (tokens[1] == "finger")
        return finger(at, tokens, error);
    if (tokens[1] == "mark") {
        Step step;
        step.atMicros = at;
        const std::size_t word = text.find("mark");
        step.mark = std::string(trim(text.substr(word + 4)));
        return add(std::move(step), error);
    }
    error = "unknown command '" + std::string(tokens[1]) + "'";
    return false;
}

Plan Compiler::finish()
{
    std::stable_sort(
        plan_.steps.begin(),
        plan_.steps.end(),
        [](const Step& a, const Step& b) { return a.atMicros < b.atMicros; });
    return std::move(plan_);
}

std::string number(double value)
{
    char buffer[32];
    std::snprintf(buffer, sizeof(buffer), "%.3f", value);
    return buffer;
}

} // namespace

std::optional<Plan> compile(std::string_view text, std::string& error)
{
    Compiler compiler;
    std::size_t lineNumber = 0;
    std::size_t begin = 0;
    while (begin <= text.size()) {
        std::size_t end = text.find('\n', begin);
        if (end == std::string_view::npos)
            end = text.size();
        ++lineNumber;
        std::string reason;
        if (!compiler.line(text.substr(begin, end - begin), reason)) {
            error = "line " + std::to_string(lineNumber) + ": " + reason;
            return std::nullopt;
        }
        begin = end + 1;
    }
    return compiler.finish();
}

PlayResult play(
    const Plan& plan,
    const Send& send,
    const Log& log,
    const std::atomic<bool>& stop)
{
    using Clock = std::chrono::steady_clock;
    constexpr auto slice = std::chrono::milliseconds(20);
    PlayResult result;
    std::vector<std::uint64_t> lateness;
    lateness.reserve(plan.steps.size());
    const auto start = Clock::now();
    for (const Step& step : plan.steps) {
        const auto deadline = start + std::chrono::microseconds(step.atMicros);
        while (!stop.load()) {
            const auto now = Clock::now();
            if (now >= deadline)
                break;
            std::this_thread::sleep_until(std::min(deadline, now + slice));
        }
        if (stop.load())
            break;
        const auto late = std::chrono::duration_cast<std::chrono::microseconds>(
                              Clock::now() - deadline)
                              .count();
        lateness.push_back(late > 0 ? static_cast<std::uint64_t>(late) : 0U);
        if (step.events.empty()) {
            if (log)
                log("Input script: mark " + step.mark + " at " +
                    number(static_cast<double>(step.atMicros) / 1000.0) + " ms");
        } else if (send) {
            send(step.device, step.events);
        }
        ++result.sent;
    }
    result.completed = result.sent == plan.steps.size();
    if (!lateness.empty()) {
        std::sort(lateness.begin(), lateness.end());
        result.latenessP50Micros = lateness[lateness.size() / 2];
        result.latenessP99Micros =
            lateness[std::min(lateness.size() - 1, lateness.size() * 99 / 100)];
        result.latenessMaxMicros = lateness.back();
    }
    return result;
}

void Targets::attach(
    std::shared_ptr<EventQueue> stylus,
    std::shared_ptr<EventQueue> touchscreen)
{
    const std::scoped_lock lock(mutex_);
    stylus_ = std::move(stylus);
    touchscreen_ = std::move(touchscreen);
}

void Targets::detach() noexcept
{
    const std::scoped_lock lock(mutex_);
    stylus_.reset();
    touchscreen_.reset();
}

void Targets::send(Device device, std::span<const protocol::InputEvent> events)
{
    const std::scoped_lock lock(mutex_);
    const auto& queue = device == Device::stylus ? stylus_ : touchscreen_;
    if (queue)
        static_cast<void>(queue->enqueue(events));
}

Driver::Driver(
    std::filesystem::path path,
    std::shared_ptr<Targets> targets,
    Log log)
    : path_(std::move(path))
    , targets_(std::move(targets))
    , log_(std::move(log))
    , thread_([this] { run(); })
{
}

Driver::~Driver()
{
    stop_.store(true);
    {
        const std::scoped_lock lock(mutex_);
    }
    wake_.notify_all();
    thread_.join();
}

void Driver::run()
{
    const std::filesystem::path trigger = path_.string() + ".start";
    std::size_t runs = 0;
    const auto say = [this](const std::string& text) {
        if (log_)
            log_(text);
    };
    while (!stop_.load()) {
        std::error_code code;
        if (std::filesystem::exists(trigger, code)) {
            std::filesystem::remove(trigger, code);
            ++runs;
            std::ifstream file(path_, std::ios::binary);
            const std::string text(
                (std::istreambuf_iterator<char>(file)),
                std::istreambuf_iterator<char>());
            std::string error;
            if (!file) {
                say("Input script: cannot read " + path_.string());
            } else if (const auto plan = compile(text, error)) {
                say("Input script: run " + std::to_string(runs) +
                    " started, " + std::to_string(plan->steps.size()) +
                    " steps");
                const PlayResult result = play(
                    *plan,
                    [this](Device device,
                           std::span<const protocol::InputEvent> events) {
                        targets_->send(device, events);
                    },
                    log_,
                    stop_);
                say("Input script: run " + std::to_string(runs) +
                    (result.completed ? " done" : " stopped") + ", sent " +
                    std::to_string(result.sent) + ", late p50 " +
                    std::to_string(result.latenessP50Micros) + " us p99 " +
                    std::to_string(result.latenessP99Micros) + " us max " +
                    std::to_string(result.latenessMaxMicros) + " us");
            } else {
                say("Input script: " + error);
            }
            continue;
        }
        std::unique_lock lock(mutex_);
        wake_.wait_for(lock, std::chrono::milliseconds(20), [this] {
            return stop_.load();
        });
    }
}

} // namespace uml::input::virtio::script
