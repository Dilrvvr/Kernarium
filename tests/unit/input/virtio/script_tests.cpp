// SPDX-License-Identifier: GPL-2.0-or-later

// The scripted stylus and touchscreen source of the test launchers: what a
// script compiles to (the encoders' own reports, at the times its lines give),
// what a line the compiler refuses names, how the player keeps time and stops,
// and the driver that runs a script file into the devices of a boot.

#include "named_tests.hpp"
#include "require.hpp"
#include "script.hpp"
#include "stylus.hpp"
#include "touchscreen.hpp"
#include "virtio_input_device.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <numbers>
#include <string>
#include <thread>
#include <vector>

#include <unistd.h>

namespace {

namespace script = uml::input::virtio::script;
namespace protocol = uml::input::virtio::protocol;
using uml::input::virtio::EventQueue;
using uml::input::virtio::StylusSample;
using uml::input::virtio::Touchscreen;
using uml::input::virtio::encodeStylus;
using uml::testing::require;

using Events = std::vector<protocol::InputEvent>;

bool same(const Events& a, const Events& b)
{
    if (a.size() != b.size())
        return false;
    for (std::size_t i = 0; i < a.size(); ++i)
        if (a[i].type != b[i].type || a[i].code != b[i].code ||
            a[i].value != b[i].value)
            return false;
    return true;
}

script::Plan compiled(const std::string& text)
{
    std::string error;
    auto plan = script::compile(text, error);
    if (!plan) {
        std::fprintf(stderr, "unexpected error: %s\n", error.c_str());
        require(false);
    }
    return std::move(*plan);
}

std::string refused(const std::string& text)
{
    std::string error;
    require(!script::compile(text, error).has_value());
    require(!error.empty());
    return error;
}

Events reportOf(const StylusSample& sample)
{
    const auto report = encodeStylus(sample);
    require(report.has_value());
    return Events(report->span().begin(), report->span().end());
}

void aPenLineIsTheEncodersReportAtItsTime()
{
    const auto plan = compiled(
        "# a stroke\n"
        "10 pen hover 1000 2000 dist=0.25 alt=45 az=90\n"
        "12.5 pen touch 1000 2000 force=0.5 alt=45 az=90 eraser button\n"
        "20 pen out 1000 2000\n");
    require(plan.steps.size() == 3);
    constexpr double pi = std::numbers::pi;

    StylusSample hover;
    hover.x = 1000;
    hover.y = 2000;
    hover.distance = 0.25;
    hover.altitude = pi / 4.0;
    hover.azimuthX = std::cos(pi / 2.0);
    hover.azimuthY = std::sin(pi / 2.0);
    hover.inRange = true;
    require(plan.steps[0].atMicros == 10'000);
    require(plan.steps[0].device == script::Device::stylus);
    require(same(plan.steps[0].events, reportOf(hover)));

    StylusSample touch = hover;
    touch.distance = 0.0;
    touch.force = 0.5;
    touch.contact = true;
    touch.eraser = true;
    touch.button = true;
    require(plan.steps[1].atMicros == 12'500);
    require(same(plan.steps[1].events, reportOf(touch)));

    StylusSample out;
    out.x = 1000;
    out.y = 2000;
    out.altitude = pi / 2.0;
    out.azimuthX = 1.0;
    require(plan.steps[2].atMicros == 20'000);
    require(same(plan.steps[2].events, reportOf(out)));
}

void aContactWithNoForceReportsTheMiddleOfTheRange()
{
    const auto plan = compiled("0 pen touch 5 6 force=none\n");
    require(plan.steps.size() == 1);
    bool found = false;
    for (const auto& event : plan.steps[0].events)
        if (event.type == protocol::eventAbsolute &&
            event.code == protocol::absolutePressure) {
            require(event.value == 2048);
            found = true;
        }
    require(found);
}

void aLineWithCountAndRateIsASweepAtThatRate()
{
    const auto plan = compiled(
        "100 pen touch 0 10000 to=32767,10000 count=241 hz=240 force=0.4\n");
    require(plan.steps.size() == 241);
    require(plan.steps.front().atMicros == 100'000);
    // 240 samples in a second: the last is a second after the first.
    require(plan.steps.back().atMicros == 1'100'000);
    require(plan.steps[1].atMicros == 100'000 + 4167);
    for (std::size_t i = 1; i < plan.steps.size(); ++i)
        require(plan.steps[i].atMicros >= plan.steps[i - 1].atMicros);
    // The positions run from the start to the target in equal steps.
    const auto xOf = [&](std::size_t index) {
        for (const auto& event : plan.steps[index].events)
            if (event.type == protocol::eventAbsolute &&
                event.code == protocol::absoluteX)
                return event.value;
        return -1;
    };
    require(xOf(0) == 0);
    require(xOf(240) == 32767);
    require(std::abs(xOf(120) - 16384) <= 1);
}

void aLineWithCountAndNoRateIsABurstAtOneTime()
{
    const auto plan = compiled("50 pen touch 100 100 count=500\n");
    require(plan.steps.size() == 500);
    for (const auto& step : plan.steps)
        require(step.atMicros == 50'000);
    // 500 reports of eleven events overflow the 4096 events a queue holds.
    require(500 * plan.steps[0].events.size() > 4096);
}

void aFingerLineIsTheTouchscreensReport()
{
    const auto plan = compiled(
        "0 finger 0 down 100 200\n"
        "5 finger 0 move 150 250\n"
        "10 finger 1 down 300 400\n"
        "15 finger 0 up\n"
        "20 finger 1 cancel\n");
    Touchscreen reference;
    const auto events = [](const uml::input::virtio::TouchscreenReport& report) {
        return Events(report.span().begin(), report.span().end());
    };
    require(plan.steps.size() == 5);
    require(same(plan.steps[0].events, events(reference.touch(0, 100, 200, true))));
    require(same(plan.steps[1].events, events(reference.touch(0, 150, 250, true))));
    require(same(plan.steps[2].events, events(reference.touch(1, 300, 400, true))));
    // A lift without a position ends the slot where it was.
    require(same(plan.steps[3].events, events(reference.touch(0, 150, 250, false))));
    require(same(plan.steps[4].events, events(reference.cancel(1))));
    for (const auto& step : plan.steps)
        require(step.device == script::Device::touchscreen);
}

void aMarkIsAStepWithTextAndNoEvents()
{
    const auto plan = compiled("7 mark phase one: hover   \n8 pen out 1 1\n");
    require(plan.steps.size() == 2);
    require(plan.steps[0].events.empty());
    require(plan.steps[0].mark == "phase one: hover");
    require(!plan.steps[1].events.empty());
}

void theCompilerNamesTheLineAndTheReasonOfWhatItRefuses()
{
    const std::array<std::pair<const char*, const char*>, 28> cases {{
        {"x pen hover 1 1", "line 1: a line begins with its time"},
        {"-1 pen hover 1 1", "line 1: a line begins with its time"},
        {"0", "line 1: a line begins with its time"},
        {"0 wave 1 1", "line 1: unknown command 'wave'"},
        {"0 pen", "line 1: pen needs a state"},
        {"0 pen floating 1 1", "line 1: the state of a pen"},
        {"0 pen hover 40000 1", "line 1: a position is a number"},
        {"0 pen hover 1 -1", "line 1: a position is a number"},
        {"0 pen hover nan 1", "line 1: a position is a number"},
        {"0 pen hover 1 1 force=2", "line 1: bad value in pen option 'force=2'"},
        {"0 pen hover 1 1 alt=91", "line 1: bad value in pen option 'alt=91'"},
        {"0 pen hover 1 1 dist=1.5", "line 1: bad value in pen option 'dist=1.5'"},
        {"0 pen hover 1 1 count=0", "line 1: bad value in pen option 'count=0'"},
        {"0 pen hover 1 1 hz=0", "line 1: bad value in pen option 'hz=0'"},
        {"0 pen hover 1 1 hz=240", "line 1: to and hz need a count"},
        {"0 pen hover 1 1 colour=red", "line 1: unknown pen option 'colour=red'"},
        {"0 finger 10 down 1 1", "line 1: finger needs a slot"},
        {"0 finger 0 tap 1 1", "line 1: the action of a finger"},
        {"0 finger 0 down", "line 1: down and move need a position"},
        {"0 finger 0 move 1 1", "line 1: the slot is not down"},
        {"0 finger 0 up", "line 1: the slot is not down"},
        {"0 finger 0 down 1 1\n1 finger 0 down 2 2", "line 2: the slot is down already"},
        {"5 pen hover 1 1\n4 pen hover 1 1", "line 2: the time goes backwards"},
        {"0 finger 0 down 1 99999", "line 1: a finger position"},
        // A rate so slow that the samples leave the script's hour, or the
        // count of microseconds, however few they are.
        {"0 pen hover 1 1 to=2,2 count=2 hz=0.000001",
         "line 1: the samples run past the limit"},
        {"0 pen hover 1 1 to=2,2 count=2 hz=1e-300",
         "line 1: the samples run past the limit"},
        {"3599999 pen hover 1 1 to=2,2 count=3 hz=1",
         "line 1: the samples run past the limit"},
        {"3599000 pen hover 1 1 to=2,2 count=3 hz=1e-5",
         "line 1: the samples run past the limit"},
    }};
    for (const auto& [text, expected] : cases) {
        const std::string error = refused(text);
        if (error.find(expected) == std::string::npos) {
            std::fprintf(stderr, "'%s' gave '%s', wanted '%s'\n", text,
                         error.c_str(), expected);
            require(false);
        }
    }
}

void blankLinesAndCommentsCompileToNothing()
{
    require(compiled("").steps.empty());
    require(compiled("\n# only a comment\n   \n\t# another\n").steps.empty());
    require(compiled("0 pen out 1 1 # trailing words\r\n").steps.size() == 1);
}

void theLimitOnStepsIsEnforced()
{
    std::string error;
    require(!script::compile("0 pen hover 1 1 count=2000001", error));
    require(error.find("bad value") != std::string::npos);
}

void thePlayerSendsEveryStepInOrderAtItsTime()
{
    const auto plan = compiled(
        "0 pen hover 1 1\n"
        "30 finger 0 down 5 5\n"
        "30 mark halfway\n"
        "60 pen out 2 2\n");
    std::vector<std::string> log;
    std::vector<std::pair<script::Device, std::int64_t>> sent;
    const auto start = std::chrono::steady_clock::now();
    std::atomic<bool> stop {false};
    const auto result = script::play(
        plan,
        [&](script::Device device, std::span<const protocol::InputEvent> events) {
            require(!events.empty());
            sent.emplace_back(
                device,
                std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::steady_clock::now() - start)
                    .count());
        },
        [&](std::string_view text) { log.emplace_back(text); },
        stop);
    require(result.completed);
    require(result.sent == 4);
    require(sent.size() == 3);
    require(sent[0].first == script::Device::stylus);
    require(sent[1].first == script::Device::touchscreen);
    require(sent[2].first == script::Device::stylus);
    // A step is never early, and the run takes as long as the script says.
    require(sent[1].second >= 30'000);
    require(sent[2].second >= 60'000);
    require(sent[2].second < 2'000'000);
    require(log.size() == 1);
    require(log[0].find("mark halfway") != std::string::npos);
    require(result.latenessMaxMicros >= result.latenessP99Micros);
    require(result.latenessP99Micros >= result.latenessP50Micros);
}

void thePlayerStopsWhenAskedAndSendsNoMore()
{
    const auto plan = compiled("0 pen out 1 1\n10000 pen out 2 2\n");
    std::atomic<bool> stop {false};
    std::size_t count = 0;
    std::thread stopper([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(60));
        stop.store(true);
    });
    const auto began = std::chrono::steady_clock::now();
    const auto result = script::play(
        plan,
        [&](script::Device, std::span<const protocol::InputEvent>) { ++count; },
        nullptr,
        stop);
    stopper.join();
    require(!result.completed);
    require(result.sent == 1);
    require(count == 1);
    require(std::chrono::steady_clock::now() - began <
            std::chrono::seconds(5));
}

std::size_t drain(EventQueue& queue, Events& out)
{
    protocol::InputEvent event {};
    std::size_t count = 0;
    while (queue.take(event)) {
        out.push_back(event);
        ++count;
    }
    return count;
}

void theDriverRunsTheFileWhenTheStartFileAppearsAndFeedsTheBootsDevices()
{
    namespace fs = std::filesystem;
    const fs::path directory = fs::temp_directory_path() /
                               ("script-tests-" + std::to_string(::getpid()));
    fs::create_directories(directory);
    const fs::path path = directory / "run.script";
    const auto write = [&](const char* text) {
        std::ofstream(path, std::ios::binary | std::ios::trunc) << text;
    };

    auto stylus = std::make_shared<EventQueue>();
    auto touchscreen = std::make_shared<EventQueue>();
    auto targets = std::make_shared<script::Targets>();
    targets->attach(stylus, touchscreen);
    std::mutex logMutex;
    std::vector<std::string> log;
    {
        script::Driver driver(path, targets, [&](std::string_view text) {
            const std::scoped_lock lock(logMutex);
            log.emplace_back(text);
        });
        const auto waitForLog = [&](const char* needle) {
            const auto deadline = std::chrono::steady_clock::now() +
                                  std::chrono::seconds(10);
            while (std::chrono::steady_clock::now() < deadline) {
                {
                    const std::scoped_lock lock(logMutex);
                    for (const auto& line : log)
                        if (line.find(needle) != std::string::npos)
                            return true;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            return false;
        };

        // A script that does not compile is reported and nothing is sent.
        write("0 pen bogus 1 1\n");
        std::ofstream(path.string() + ".start").put('\n');
        require(waitForLog("Input script: line 1"));
        require(!fs::exists(path.string() + ".start"));
        Events none;
        require(drain(*stylus, none) == 0);

        // A run sends into the boot's devices.
        write("0 pen hover 10 20\n5 finger 0 down 30 40\n");
        std::ofstream(path.string() + ".start").put('\n');
        require(waitForLog("run 2 done"));
        Events pen;
        Events touch;
        require(drain(*stylus, pen) == 11);
        require(drain(*touchscreen, touch) > 0);
        require(!fs::exists(path.string() + ".start"));

        // After detach() a run goes nowhere, and a new boot's devices get it.
        targets->detach();
        std::ofstream(path.string() + ".start").put('\n');
        require(waitForLog("run 3 done"));
        require(drain(*stylus, pen) == 0);
        auto next = std::make_shared<EventQueue>();
        targets->attach(next, touchscreen);
        std::ofstream(path.string() + ".start").put('\n');
        require(waitForLog("run 4 done"));
        Events second;
        require(drain(*next, second) == 11);
        require(drain(*stylus, pen) == 0);
    }
    std::error_code ignored;
    fs::remove_all(directory, ignored);
}

} // namespace

int main(int argc, char** argv)
{
    const std::array<uml::testing::NamedTest, 12> tests {{
        {"a-pen-line-is-the-encoders-report-at-its-time",
         aPenLineIsTheEncodersReportAtItsTime},
        {"a-contact-with-no-force-reports-the-middle-of-the-range",
         aContactWithNoForceReportsTheMiddleOfTheRange},
        {"a-line-with-count-and-rate-is-a-sweep-at-that-rate",
         aLineWithCountAndRateIsASweepAtThatRate},
        {"a-line-with-count-and-no-rate-is-a-burst-at-one-time",
         aLineWithCountAndNoRateIsABurstAtOneTime},
        {"a-finger-line-is-the-touchscreens-report",
         aFingerLineIsTheTouchscreensReport},
        {"a-mark-is-a-step-with-text-and-no-events",
         aMarkIsAStepWithTextAndNoEvents},
        {"the-compiler-names-the-line-and-the-reason-of-what-it-refuses",
         theCompilerNamesTheLineAndTheReasonOfWhatItRefuses},
        {"blank-lines-and-comments-compile-to-nothing",
         blankLinesAndCommentsCompileToNothing},
        {"the-limit-on-steps-is-enforced", theLimitOnStepsIsEnforced},
        {"the-player-sends-every-step-in-order-at-its-time",
         thePlayerSendsEveryStepInOrderAtItsTime},
        {"the-player-stops-when-asked-and-sends-no-more",
         thePlayerStopsWhenAskedAndSendsNoMore},
        {"the-driver-runs-the-file-when-the-start-file-appears-and-feeds-the-boots-devices",
         theDriverRunsTheFileWhenTheStartFileAppearsAndFeedsTheBootsDevices},
    }};
    if (argc > 1) {
        for (const auto& test : tests) {
            if (std::strcmp(test.name, argv[1]) == 0)
                return uml::testing::runNamedTests(
                    std::span<const uml::testing::NamedTest>(&test, 1));
        }
        std::fprintf(stderr, "no such case: %s\n", argv[1]);
        return EXIT_FAILURE;
    }
    return uml::testing::runNamedTests(tests);
}
