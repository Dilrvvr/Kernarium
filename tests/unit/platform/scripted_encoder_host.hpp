// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "apple/video_encoder_internal.hpp"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

/* A scripted host that stands in for VideoToolbox in the encoder's discovery.
 *
 * It answers every trial encode with a stream that states what was asked for, refuses what the
 * script refuses, and can be busy, which is a probe that gets no session (the status a size past the
 * host's ceiling gets as well). `hooks()` is what `makeDiscoveryService()` and `runDiscovery()` take.
 * A test that needs the product's own cache file replaces `load` and `store` with the ones of
 * `productionDiscoveryHooks()`. No hardware is used, and `sessionsOpened` states what the same
 * discovery would have cost a real host, the figure a run on hardware is compared with. */

namespace uml::testing {
using namespace uml::platform;
using namespace uml::platform::apple_encoder;

enum class Answer {
    healthy,    // an encode that finishes and states what was asked
    busy,       // no session: the status of a busy host, and of a size beyond the ceiling
    refused,    // the configuration is refused as it stands
};

struct Host {
    std::vector<Probe> asked;
    std::atomic<unsigned> pauses{};
    std::atomic<unsigned> discoveries{};      // started, whether or not the list call answered
    std::atomic<unsigned> listedQueries{}; // one per discovery that got an answer to its list call
    std::atomic<std::uint64_t> clock{1'000'000};
    std::vector<Discovery> stored;
    std::optional<Discovery> cache;
    // The ceilings of this host: a larger picture or bitrate gets no session.
    std::uint64_t largestSamples{4096ull * 2304ull};
    std::uint64_t largestBitrate{100'000'000ull};
    std::atomic<unsigned> sessions{8};
    // The sessions a real host would have opened for the answers given: one for each trial encode that
    // got a session, and the sessions each measurement of the concurrent sessions held together.
    std::atomic<unsigned> sessionsOpened{};
    std::atomic<unsigned> noSession{}; // trial encodes the host gave no session to
    std::atomic<unsigned> loads{};
    std::atomic<unsigned> sessionCalls{}; // measurements of the concurrent sessions
    std::function<void()> onSessions; // runs when sessions are measured
    std::function<void()> onLoad; // runs when the cache file is read
    std::atomic<bool> listFails{}; // the call that lists the encoders fails
    std::atomic<bool> spawnFails{}; // no thread can be created for a discovery
    std::atomic<unsigned> spawnAttempts{};
    bool hasEncoder{true}; // the list names an H.264 encoder
    std::function<void()> onListed; // runs when a discovery asks for the list
    unsigned waitMilliseconds{300'000};
    std::function<Answer(const Probe&, std::size_t call)> answer = [](const Probe&, std::size_t) {
        return Answer::healthy;
    };

    static bool is(const Probe& probe, VideoEncodeProfile profile, RawVideoLayout input) {
        return probe.settings.profile == profile && probe.settings.input == input &&
            probe.settings.width == 128 && probe.settings.height == 96 && probe.frames == 2;
    }
    // The call index of the first probe of this kind, or none yet.
    [[nodiscard]] bool askedBefore(const Probe& probe) const {
        return std::any_of(asked.begin(), asked.end(), [&](const Probe& earlier) {
            return earlier.settings.profile == probe.settings.profile &&
                earlier.settings.input == probe.settings.input &&
                earlier.settings.width == probe.settings.width &&
                earlier.settings.height == probe.settings.height &&
                earlier.frames == probe.frames &&
                earlier.settings.rateControl == probe.settings.rateControl;
        });
    }

    static unsigned profileIdc(VideoEncodeProfile profile, unsigned& constraints) {
        constraints = 0;
        switch (profile) {
        case VideoEncodeProfile::h264Baseline:
            return 66;
        case VideoEncodeProfile::h264ConstrainedBaseline:
            constraints = 0x40;
            return 66;
        case VideoEncodeProfile::h264Main:
            return 77;
        case VideoEncodeProfile::h264High:
            return 100;
        case VideoEncodeProfile::h264ConstrainedHigh:
            constraints = 0x0c;
            return 100;
        case VideoEncodeProfile::h264High422:
            return 122;
        case VideoEncodeProfile::h264High444Predictive:
            return 244;
        default:
            return 0;
        }
    }

    // What the hardware writes: pictures whose first one carries an SPS that
    // states the profile and the level, and whose size follows the rate control
    // parameter the way a mode that works does.
    [[nodiscard]] static Stream healthyStream(const Probe& probe) {
        const auto& s = probe.settings;
        Stream out;
        out.status = VideoEncodeStatus::ok;
        out.encoded = true;
        out.seconds = 0.01 + 0.001 * probe.frames;
        unsigned constraints = 0;
        const unsigned idc = profileIdc(s.profile, constraints);
        std::size_t payload = 400;
        switch (s.rateControl) {
        case VideoRateControl::constantBitrate:
            payload += s.bitrate / 2000;
            break;
        case VideoRateControl::constantQuality:
            payload += s.quality * 20;
            break;
        case VideoRateControl::constantQp:
            payload += (60 - s.frameQp[1]) * 50;
            break;
        case VideoRateControl::variableBitrate:
            break;
        }
        for (unsigned i = 0; i < probe.frames; ++i) {
            EncodedVideoFrame frame;
            frame.kind = EncodedVideoFrameKind::frame;
            frame.type = i == 0 ? VideoFrameType::key : VideoFrameType::predicted;
            frame.timestamp = i;
            if (i == 0) {
                const std::uint8_t sps[] = {0, 0, 0, 1, 0x67, std::uint8_t(idc),
                    std::uint8_t(constraints), std::uint8_t(s.level ? s.level : 31)};
                frame.bytes.assign(std::begin(sps), std::end(sps));
            }
            frame.bytes.resize(frame.bytes.size() + payload, 0xab);
            out.frames.push_back(std::move(frame));
        }
        return out;
    }

    [[nodiscard]] DiscoveryHooks hooks() {
        DiscoveryHooks h;
        h.run = [this](const Probe& probe) {
            const auto call = asked.size();
            auto what = answer(probe, call);
            // The ceilings are the host's own, whatever the script says.
            if (what == Answer::healthy &&
                (std::uint64_t(probe.settings.width) * probe.settings.height > largestSamples ||
                    probe.settings.bitrate > largestBitrate))
                what = Answer::busy;
            asked.push_back(probe);
            if (what != Answer::busy)
                ++sessionsOpened;
            else
                ++noSession;
            Stream stream;
            switch (what) {
            case Answer::healthy:
                return healthyStream(probe);
            case Answer::busy:
                stream.status = VideoEncodeStatus::exhausted;
                stream.diagnostic = "VTCompressionSessionCreate -12903";
                return stream;
            case Answer::refused:
                stream.status = VideoEncodeStatus::unsupported;
                stream.diagnostic = "cannot set ProfileLevel";
                return stream;
            }
            return stream;
        };
        h.countSessions = [this](const VideoEncodeSettings&) {
            ++sessionCalls;
            if (onSessions)
                onSessions();
            sessionsOpened += sessions.load();
            return sessions.load();
        };
        h.hardwareListed = [this](VideoCodec codec) -> std::optional<bool> {
            if (codec == VideoCodec::h264) {
                ++discoveries;
                if (onListed)
                    onListed();
            }
            if (listFails)
                return std::nullopt;
            if (codec == VideoCodec::h264)
                ++listedQueries;
            return codec == VideoCodec::h264 && hasEncoder;
        };
        h.listedProfiles = [](VideoCodec) { return std::set<std::string>{}; };
        h.pause = [this](unsigned milliseconds) {
            ++pauses;
            clock += milliseconds;
        };
        h.now = [this] { return clock.load(); };
        h.waitMilliseconds = waitMilliseconds;
        h.spawn = [this](std::function<void()> task) {
            ++spawnAttempts;
            if (spawnFails)
                throw std::system_error(
                    std::make_error_code(std::errc::resource_unavailable_try_again));
            std::lock_guard lock(threadsMutex_);
            threads_.emplace_back(std::move(task));
        };
        h.load = [this]() -> std::optional<Discovery> {
            ++loads;
            if (onLoad)
                onLoad();
            return cache;
        };
        h.store = [this](const Discovery& discovery) { stored.push_back(discovery); };
        return h;
    }

    [[nodiscard]] bool askedFor(RawVideoLayout layout) const {
        return std::any_of(asked.begin(), asked.end(),
            [&](const Probe& probe) { return probe.settings.input == layout; });
    }

    // Waits for every discovery thread started so far, and for the ones they start.
    void join() {
        for (;;) {
            std::thread thread;
            {
                std::lock_guard lock(threadsMutex_);
                if (threads_.empty())
                    return;
                thread = std::move(threads_.back());
                threads_.pop_back();
            }
            thread.join();
        }
    }

    Host() = default;
    Host(const Host&) = delete;
    ~Host() {
        join();
    }

private:
    std::mutex threadsMutex_;
    std::vector<std::thread> threads_;
};

} // namespace uml::testing
