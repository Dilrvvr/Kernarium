// SPDX-License-Identifier: GPL-2.0-or-later

#include "named_tests.hpp"
#include "require.hpp"
#include "test_source.hpp"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace {

using uml::gnss::FixSource;
using uml::testing::require;

constexpr std::int64_t second = 1'000'000'000;
constexpr std::int64_t start = 1'794'318'330 * second;

std::unique_ptr<FixSource> make(const std::string& specification)
{
    std::string error;
    auto source = uml::gnss::makeTestLocationSource(specification, error);
    require((source != nullptr) == error.empty());
    return source;
}

void silentReportsOnceAtPowerOnAndIsHeld()
{
    auto source = make("silent:35.5,139.5,10,6");
    // Nothing is reported before the guest powers its receiver.
    require(!source->latest(start));
    source->powerChanged(true, start);
    auto fix = source->latest(start + second);
    require(fix && !fix->approximate && fix->latitude == 35.5 && fix->longitude == 139.5);
    require(fix->utcNs == start && fix->altitude == 10.0 && fix->horizontalAccuracy == 6.0);
    // Held as any host fix is: its time stays, its accuracy grows after ten
    // seconds, and it goes after twenty minutes.
    fix = source->latest(start + 20 * second);
    require(fix && fix->utcNs == start && fix->horizontalAccuracy == 6.0 + 15.0);
    require(source->latest(start + 20 * 60 * second).has_value());
    require(!source->latest(start + 20 * 60 * second + 1));
    // A power-off forgets it, and a power-on reports it again, dated then.
    source->powerChanged(false, start + 30 * second);
    require(!source->latest(start + 31 * second));
    source->powerChanged(true, start + 40 * second);
    fix = source->latest(start + 41 * second);
    require(fix && fix->utcNs == start + 40 * second && fix->horizontalAccuracy == 6.0);
}

void takesTheProductFormsToo()
{
    auto source = make("fixed:35.5,139.5");
    const auto fix = source->latest(start);
    require(fix && fix->latitude == 35.5 && fix->utcNs == start);
    require(make("approximate:48.85,2.35")->latest(start)->approximate);
}

void refusesABadSilentForm()
{
    for (const char* bad : {
             "silent", "silent:", "silent:1", "silent:91,0", "silent:1,2,3,0",
             "silent:1,2,3,4,5", "silent:abc,1", "silent:1,nan", "silentfixed:1,2"}) {
        std::string error;
        require(uml::gnss::makeTestLocationSource(bad, error) == nullptr);
        require(!error.empty());
        // It names the form it was given.
        if (std::string(bad).starts_with("silent:"))
            require(error == "expected silent:LAT,LON[,ALT[,ACC]]");
    }
}

/* The interrupted source's queries, answered and recorded as the launcher's
 * runner reads them. */
struct Interrupted final {
    explicit Interrupted(unsigned cutGroup = 2)
        : source(uml::gnss::makeInterruptedSource(
              [] {
                  uml::gnss::Fix fix;
                  fix.latitude = 35.5;
                  fix.longitude = 139.5;
                  fix.approximate = true;
                  return fix;
              }(),
              cutGroup,
              [this](const std::string& line) { lines.push_back(line); }))
    {
    }

    /* A query `afterMs` after the one before; true when it was withdrawn. */
    bool ask(std::int64_t afterMs)
    {
        now += afterMs * 1'000'000;
        return !source->latest(now).has_value();
    }

    std::int64_t now {start};
    std::vector<std::string> lines;
    std::unique_ptr<FixSource> source;
};

void interruptedTakesTheFormAndReportsAnApproximateFixWithTheRest()
{
    auto source = make("interrupted:35.6895,139.6917,40,2,90");
    // Nothing before the guest powers its receiver.
    require(!source->latest(start));
    source->powerChanged(true, start);
    const auto fix = source->latest(start + second);
    require(fix && fix->approximate && fix->latitude == 35.6895 && fix->longitude == 139.6917);
    require(fix->altitude == 40.0 && fix->speed == 2.0 && fix->course == 90.0);
    require(fix->horizontalAccuracy == 5000.0);
    require(fix->utcNs == start + second);
    // The group is optional and counted from the first epoch, which is 0.
    require(make("interrupted:35.6895,139.6917,40,2,90,4") != nullptr);
}

void interruptedRefusesABadForm()
{
    for (const char* bad : {
             "interrupted", "interrupted:", "interrupted:1,2,3,4", "interrupted:91,0,1,2,3",
             "interrupted:1,181,1,2,3", "interrupted:1,2,3,-1,5", "interrupted:1,2,3,4,360",
             "interrupted:1,2,3,4,5,0", "interrupted:1,2,3,4,5,61", "interrupted:1,2,3,4,5,x",
             "interrupted:1,2,3,4,5,6,7", "interrupted:1,2,nan,4,5", "interrupted:a,2,3,4,5"}) {
        std::string error;
        require(uml::gnss::makeTestLocationSource(bad, error) == nullptr);
        require(!error.empty());
        // It names the form it was given.
        if (std::string(bad).starts_with("interrupted:"))
            require(error == "expected interrupted:LAT,LON,ALT,SPEED,COURSE[,GROUP]");
    }
}

void interruptedWithdrawsTheThirdQueryOfTheChosenGroupOnce()
{
    Interrupted run(2);
    run.source->powerChanged(true, run.now);
    // Groups 0 and 1 are epochs of three queries each, a second apart.
    for (int group = 0; group < 2; ++group)
        for (int index = 0; index < 3; ++index)
            require(!run.ask(index == 0 ? 1000 : 2));
    // Group 2: the third query is the one that is answered with nothing; the
    // queries after it in the group, which the device makes for the epoch that
    // replaces it, are answered.
    require(!run.ask(1000));
    require(!run.ask(1));
    require(run.ask(1));
    require(!run.ask(1));
    require(!run.ask(1));
    // Once: the next epochs, and the same index of them, are answered.
    for (int group = 3; group < 8; ++group)
        for (int index = 0; index < 3; ++index)
            require(!run.ask(index == 0 ? 1000 : 2));
}

void interruptedDecidesByOrderWithinAGroupAndNotByTime()
{
    Interrupted run(1);
    run.source->powerChanged(true, run.now);
    require(!run.ask(0));
    require(!run.ask(1000));
    // Queries seconds apart in the host's time but less than the gap from each
    // other are one epoch's, whatever the device took between them: the third
    // is withdrawn.
    require(!run.ask(499));
    require(run.ask(499));
}

void interruptedStartsAGroupAtTheGapAndTheCountAgain()
{
    Interrupted run(1);
    run.source->powerChanged(true, run.now);
    require(!run.ask(0));
    require(!run.ask(1000));
    require(!run.ask(1));
    // A stall of the gap or more is a new group: the query that would have been
    // the third is the first of group 2, and nothing is withdrawn in group 1.
    require(!run.ask(500));
    require(!run.ask(1));
    require(!run.ask(1));
    require(!run.ask(1));
    for (const auto& line : run.lines)
        require(line.find("withdrawn") == std::string::npos);
}

void interruptedCutsOnceAgainAfterAPowerCycle()
{
    Interrupted run(1);
    run.source->powerChanged(true, run.now);
    require(!run.ask(0));
    require(!run.ask(1000));
    require(!run.ask(1));
    require(run.ask(1));
    run.source->powerChanged(false, run.now + 1);
    // Powered off, nothing is reported and nothing is recorded as a query.
    require(!run.source->latest(run.now + 2));
    run.now += 5 * second;
    run.source->powerChanged(true, run.now);
    require(!run.ask(0));
    require(!run.ask(1000));
    require(!run.ask(1));
    require(run.ask(1));
}

void interruptedRecordsEveryQueryAndPowerChangeAsTheRunnerReadsThem()
{
    Interrupted run(1);
    run.source->powerChanged(true, start);
    const auto ms = start / 1'000'000;
    require(!run.ask(0));
    require(!run.ask(1000));
    require(!run.ask(3));
    require(run.ask(3));
    run.source->powerChanged(false, start + 2 * second);
    require(run.lines.size() == 6);
    require(run.lines[0] == "GNSS test source: power on at " + std::to_string(ms) + " ms");
    require(run.lines[1] ==
            "GNSS test source: query 0 group 0 index 0 at " + std::to_string(ms) +
                " ms gap -1 ms: fix");
    require(run.lines[2] ==
            "GNSS test source: query 1 group 1 index 0 at " + std::to_string(ms + 1000) +
                " ms gap 1000 ms: fix");
    require(run.lines[3] ==
            "GNSS test source: query 2 group 1 index 1 at " + std::to_string(ms + 1003) +
                " ms gap 3 ms: fix");
    require(run.lines[4] ==
            "GNSS test source: query 3 group 1 index 2 at " + std::to_string(ms + 1006) +
                " ms gap 3 ms: withdrawn");
    require(run.lines[5] == "GNSS test source: power off at " + std::to_string(ms + 2000) + " ms");
    // The literals the runner's own test reads.
    require(uml::gnss::recordLine(7, 2, 1, 1794318331000, 4, false) ==
            "GNSS test source: query 7 group 2 index 1 at 1794318331000 ms gap 4 ms: fix");
    require(uml::gnss::recordLine(9, 4, 2, 1794318335006, 3, true) ==
            "GNSS test source: query 9 group 4 index 2 at 1794318335006 ms gap 3 ms: withdrawn");
    require(uml::gnss::recordPowerLine(true, 1794318330000) ==
            "GNSS test source: power on at 1794318330000 ms");
}

void interruptedForwardsTheGroupOfTheForm()
{
    // GROUP names the epoch whose second buffer is withdrawn; without it, the default.
    struct Case final {
        const char* form;
        unsigned group;
    };
    for (const Case& test : {
             Case {"interrupted:35.5,139.5,40,2,90,1", 1},
             Case {"interrupted:35.5,139.5,40,2,90,2", 2},
             Case {"interrupted:35.5,139.5,40,2,90,7", 7},
             Case {"interrupted:35.5,139.5,40,2,90", uml::gnss::defaultCutGroup}}) {
        auto source = make(test.form);
        source->powerChanged(true, start);
        std::int64_t now = start;
        std::vector<unsigned> withdrawn;
        for (unsigned group = 0; group < 9; ++group) {
            for (unsigned index = 0; index < 3; ++index) {
                now += index == 0 ? 1000 * 1'000'000LL : 2'000'000LL;
                if (!source->latest(now).has_value()) {
                    withdrawn.push_back(group);
                    require(index == 2);
                }
            }
        }
        require(withdrawn == std::vector<unsigned> {test.group});
    }
}

} // namespace

int main()
{
    static constexpr uml::testing::NamedTest tests[] = {
        {"silent-reports-once-at-power-on-and-is-held", silentReportsOnceAtPowerOnAndIsHeld},
        {"takes-the-product-forms-too", takesTheProductFormsToo},
        {"refuses-a-bad-silent-form", refusesABadSilentForm},
        {"interrupted-takes-the-form-and-reports-an-approximate-fix",
         interruptedTakesTheFormAndReportsAnApproximateFixWithTheRest},
        {"interrupted-refuses-a-bad-form", interruptedRefusesABadForm},
        {"interrupted-withdraws-the-third-query-of-the-chosen-group-once",
         interruptedWithdrawsTheThirdQueryOfTheChosenGroupOnce},
        {"interrupted-decides-by-order-within-a-group-and-not-by-time",
         interruptedDecidesByOrderWithinAGroupAndNotByTime},
        {"interrupted-starts-a-group-at-the-gap", interruptedStartsAGroupAtTheGapAndTheCountAgain},
        {"interrupted-cuts-once-more-after-a-power-cycle", interruptedCutsOnceAgainAfterAPowerCycle},
        {"interrupted-forwards-the-group-of-the-form", interruptedForwardsTheGroupOfTheForm},
        {"interrupted-records-every-query-and-power-change",
         interruptedRecordsEveryQueryAndPowerChangeAsTheRunnerReadsThem},
    };
    return uml::testing::runNamedTests(tests);
}
