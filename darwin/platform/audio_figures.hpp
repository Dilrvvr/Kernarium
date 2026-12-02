// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <atomic>
#include <cstdint>

namespace uml::platform {

/* What the host's sound output says about how the guest's sound went, for a
 * reader that must not wait on the audio device: the session record's
 * checkpoint (runtime/session_record.hpp) writes how many underruns the host
 * output, either of the guest's playback streams, had since the checkpoint
 * before. An underrun is the output running out of the guest's sound while the
 * guest played: the output had played
 * everything the guest had handed it, and the next period reached it later
 * than the output's own cycle, so the output played silence in between. The
 * output notes one with one counter increment: no lock, no thread and no
 * timer. One copy per image, and the runtime and the audio device share an
 * image. */
struct AudioFigures final {
    /* Host-side playback underruns since the process began. */
    std::uint64_t underruns {};
};

namespace detail {
inline std::atomic<std::uint64_t> audioUnderruns {0};
} // namespace detail

inline void noteAudioUnderrun() noexcept
{
    detail::audioUnderruns.fetch_add(1, std::memory_order_relaxed);
}

[[nodiscard]] inline AudioFigures audioFigures() noexcept
{
    return {detail::audioUnderruns.load(std::memory_order_relaxed)};
}

} // namespace uml::platform
