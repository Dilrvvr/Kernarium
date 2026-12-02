// SPDX-License-Identifier: GPL-2.0-or-later

#include "test_source.hpp"

#include "synthetic_source.hpp"

#include <charconv>
#include <cmath>
#include <cstdio>
#include <optional>
#include <utility>
#include <vector>

namespace uml::gnss {
namespace {

class SilentSource final : public FixSource {
public:
    explicit SilentSource(std::unique_ptr<FixSource> reported)
        : reported_(std::move(reported))
    {
    }

    std::optional<Fix> latest(std::int64_t nowUtcNs) override
    {
        return fix_ ? heldFix(*fix_, ageOf(fix_->utcNs, nowUtcNs)) :
                      std::nullopt;
    }

    void powerChanged(bool powered, std::int64_t nowUtcNs) override
    {
        // The one report is dated at the power-on.
        fix_ = powered ? reported_->latest(nowUtcNs) : std::nullopt;
    }

private:
    std::unique_ptr<FixSource> reported_;
    std::optional<Fix> fix_;
};

/* The approximate fix of the `interrupted:` form, withdrawn once per power-on
 * (test_source.hpp). */
class InterruptedSource final : public FixSource {
public:
    InterruptedSource(Fix fix, unsigned cutGroup, RecordSink record)
        : fix_(fix)
        , cutGroup_(cutGroup)
        , record_(std::move(record))
    {
    }

    std::optional<Fix> latest(std::int64_t nowUtcNs) override
    {
        if (!powered_)
            return std::nullopt;
        std::int64_t gapNs = -1;
        bool newGroup = true;
        if (last_) {
            gapNs = nowUtcNs - *last_;
            newGroup = gapNs >= groupGapNs;
        }
        last_ = nowUtcNs;
        if (newGroup) {
            ++group_;
            index_ = 0;
        } else {
            ++index_;
        }
        // The second buffer's query: the third of the epoch.
        const bool withdraw = !cut_ && group_ == static_cast<int>(cutGroup_) &&
            index_ == 2;
        cut_ |= withdraw;
        record_(recordLine(
            query_++,
            static_cast<unsigned>(group_),
            index_,
            nowUtcNs / 1'000'000,
            gapNs < 0 ? -1 : gapNs / 1'000'000,
            withdraw));
        if (withdraw)
            return std::nullopt;
        auto fix = fix_;
        fix.utcNs = nowUtcNs;
        return fix;
    }

    void powerChanged(bool powered, std::int64_t nowUtcNs) override
    {
        powered_ = powered;
        // Every power-on is a new run of epochs and cuts once.
        last_.reset();
        group_ = -1;
        index_ = 0;
        query_ = 0;
        cut_ = false;
        record_(recordPowerLine(powered, nowUtcNs / 1'000'000));
    }

private:
    Fix fix_;
    unsigned cutGroup_;
    RecordSink record_;
    bool powered_ {};
    std::optional<std::int64_t> last_;
    int group_ = -1;
    unsigned index_ {};
    unsigned query_ {};
    bool cut_ {};
};

[[nodiscard]] bool parseNumber(std::string_view text, double& value)
{
    if (text.empty())
        return false;
    const auto [end, error] =
        std::from_chars(text.data(), text.data() + text.size(), value);
    return error == std::errc {} && end == text.data() + text.size() &&
        std::isfinite(value);
}

/* LAT,LON,ALT,SPEED,COURSE[,GROUP] of `interrupted:`. */
[[nodiscard]] std::unique_ptr<FixSource> makeInterrupted(
    std::string_view fields,
    std::string& error)
{
    std::vector<std::string_view> parts;
    for (;;) {
        const auto at = fields.find(',');
        parts.push_back(fields.substr(0, at));
        if (at == std::string_view::npos)
            break;
        fields.remove_prefix(at + 1);
    }
    Fix fix;
    double altitude {};
    double speed {};
    double course {};
    unsigned group = defaultCutGroup;
    bool valid = (parts.size() == 5 || parts.size() == 6) &&
        parseNumber(parts[0], fix.latitude) &&
        parseNumber(parts[1], fix.longitude) && fix.latitude >= -90.0 &&
        fix.latitude <= 90.0 && fix.longitude >= -180.0 &&
        fix.longitude <= 180.0 && parseNumber(parts[2], altitude) &&
        parseNumber(parts[3], speed) && speed >= 0.0 &&
        parseNumber(parts[4], course) && course >= 0.0 && course < 360.0;
    if (valid && parts.size() == 6) {
        const auto text = parts[5];
        const auto [end, code] =
            std::from_chars(text.data(), text.data() + text.size(), group);
        // Group 0 is the first epoch, whose queries differ in number.
        valid = code == std::errc {} && end == text.data() + text.size() &&
            group >= 1 && group <= 60;
    }
    if (!valid) {
        error = "expected interrupted:LAT,LON,ALT,SPEED,COURSE[,GROUP]";
        return nullptr;
    }
    // What iOS gives with its reduced accuracy: the circle, and the rest of
    // a reading all the same.
    fix.approximate = true;
    fix.altitude = altitude;
    fix.ellipsoidalAltitude = altitude;
    fix.horizontalAccuracy = 5000.0;
    fix.verticalAccuracy = 10.0;
    fix.speed = speed;
    fix.course = course;
    return makeInterruptedSource(fix, group, [](const std::string& line) {
        std::fprintf(stderr, "%s\n", line.c_str());
    });
}

constexpr std::string_view silentPrefix = "silent:";
constexpr std::string_view fixedPrefix = "fixed:";
constexpr std::string_view interruptedPrefix = "interrupted:";

} // namespace

std::string recordLine(
    unsigned query,
    unsigned group,
    unsigned index,
    std::int64_t utcMs,
    std::int64_t gapMs,
    bool withdrawn)
{
    return "GNSS test source: query " + std::to_string(query) + " group " +
        std::to_string(group) + " index " + std::to_string(index) + " at " +
        std::to_string(utcMs) + " ms gap " + std::to_string(gapMs) + " ms: " +
        (withdrawn ? "withdrawn" : "fix");
}

std::string recordPowerLine(bool powered, std::int64_t utcMs)
{
    return std::string("GNSS test source: power ") + (powered ? "on" : "off") +
        " at " + std::to_string(utcMs) + " ms";
}

std::unique_ptr<FixSource> makeInterruptedSource(
    Fix fix,
    unsigned cutGroup,
    RecordSink record)
{
    return std::make_unique<InterruptedSource>(
        fix, cutGroup, std::move(record));
}

std::unique_ptr<FixSource> makeTestLocationSource(
    std::string_view specification,
    std::string& error)
{
    if (specification.starts_with(interruptedPrefix))
        return makeInterrupted(
            specification.substr(interruptedPrefix.size()), error);
    if (!specification.starts_with(silentPrefix))
        return makeSyntheticSource(specification, error);
    std::string fixed(fixedPrefix);
    fixed += specification.substr(silentPrefix.size());
    auto reported = makeSyntheticSource(fixed, error);
    if (reported == nullptr) {
        // The error names the form that was parsed.
        if (const auto at = error.find(fixedPrefix); at != std::string::npos)
            error.replace(at, fixedPrefix.size(), silentPrefix);
        return nullptr;
    }
    return std::make_unique<SilentSource>(std::move(reported));
}

} // namespace uml::gnss
