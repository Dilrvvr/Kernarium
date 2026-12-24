// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "pipeline_recording.hpp"

#include <condition_variable>
#include <cstddef>
#include <filesystem>
#include <functional>
#include <mutex>
#include <optional>
#include <string>

namespace uml::gpu {

/*
 * Prepares the graphics programs of the system before it draws them: replays
 * the pipeline recording of its release (pipeline_recording.hpp) on the
 * process's GL display, so that the shader compilers' caches hold them when the
 * guest asks. The guest's own drawing is not touched. Without a recording for
 * the release, and for a pipeline that fails, things are as they were without
 * the replay.
 */

/* Whether GPU work may be submitted. Closed while the application is not in
 * front, as iOS accepts none from the background. */
class PrewarmGate final {
public:
    explicit PrewarmGate(bool open) noexcept : open_(open) {}

    void set(bool open) noexcept;
    /* Returns once the gate is open. */
    void pass() noexcept;

private:
    std::mutex mutex_;
    std::condition_variable changed_;
    bool open_;
};

struct PrewarmCounts {
    std::size_t replayed{};
    std::size_t failed{};
};

/* Calls `replay` for every pipeline of `recording`, passing `gate` before
 * each one; `replay` says whether the pipeline was made. */
[[nodiscard]] PrewarmCounts replayPipelines(const PipelineRecording& recording, PrewarmGate& gate,
    const std::function<bool(const RecordedPipeline&)>& replay);

/* Replays `recording` on the calling thread, on a GL context of its own on the
 * process's display, passing `gate` before each pipeline and each draw. The
 * context is destroyed at the end, the driver's cached memory released and the
 * display left to the renderer. Nothing when no context can be made. */
[[nodiscard]] std::optional<PrewarmCounts> replayOnHostGl(
    const PipelineRecording& recording, PrewarmGate& gate) noexcept;

/* Once per process, and only with a hardware GL provider: replays the
 * recording at `path`, if it is the one of `releaseId`, on one background
 * thread, while the application is in front. Returns at once. */
void startPipelinePrewarm(std::filesystem::path path, std::string releaseId) noexcept;

} // namespace uml::gpu
