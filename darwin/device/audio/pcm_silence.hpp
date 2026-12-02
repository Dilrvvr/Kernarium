// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

namespace uml::audio {

/* Whether every sample of the period is zero. */
[[nodiscard]] inline bool digitalSilence(
    std::span<const std::uint8_t> pcm) noexcept
{
    std::size_t offset = 0;
    for (; offset + sizeof(std::uint64_t) <= pcm.size();
         offset += sizeof(std::uint64_t)) {
        std::uint64_t word {};
        std::memcpy(&word, pcm.data() + offset, sizeof(word));
        if (word != 0)
            return false;
    }
    for (; offset < pcm.size(); ++offset) {
        if (pcm[offset] != 0)
            return false;
    }
    return true;
}

} // namespace uml::audio
