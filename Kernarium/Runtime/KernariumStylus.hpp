// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "KernariumRuntime.h"
#include "input/virtio/stylus.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>

namespace kernarium::stylus {

/* The guest's stylus (runtime API 58): whether a boot request asks for the
 * device, and how a sample of the host's stylus becomes the encoder's. */

/* What a request states before the word was added to it. */
inline constexpr std::size_t bootSizeBeforeStylus =
    offsetof(kernarium_runtime_boot, stylus);

/* Whether `boot` asks for the stylus device: its struct_size covers the word
 * and the word is not zero. An older caller, whose request ends before the
 * word, and one that states zero ask for nothing, and their guests get exactly
 * the devices they had before the word. */
[[nodiscard]] inline bool requested(
    const kernarium_runtime_boot& boot) noexcept
{
    return boot.struct_size >= bootSizeBeforeStylus + sizeof(boot.stylus) &&
           boot.stylus != 0U;
}

/* The encoder's sample for the caller's, or nothing for a null sample and for
 * one whose struct_size does not cover the structure (the bytes past a smaller
 * struct_size are not the caller's). The flags are decoded first, because the
 * contract leaves two fields unset: `force` unless the sample is a contact
 * that reports force, and `distance` unless the stylus hovers. They are not
 * read otherwise, and stay zero. */
[[nodiscard]] inline std::optional<uml::input::virtio::StylusSample> sampleOf(
    const kernarium_runtime_stylus_sample* sample) noexcept
{
    if (sample == nullptr || sample->struct_size < sizeof(*sample))
        return std::nullopt;
    const std::uint32_t flags = sample->flags;
    uml::input::virtio::StylusSample result;
    result.inRange = (flags & KERNARIUM_RUNTIME_STYLUS_IN_RANGE) != 0U;
    result.contact = (flags & KERNARIUM_RUNTIME_STYLUS_CONTACT) != 0U;
    result.eraser = (flags & KERNARIUM_RUNTIME_STYLUS_ERASER) != 0U;
    result.button = (flags & KERNARIUM_RUNTIME_STYLUS_BUTTON) != 0U;
    result.noForce = (flags & KERNARIUM_RUNTIME_STYLUS_NO_FORCE) != 0U;
    result.x = sample->x;
    result.y = sample->y;
    if (result.contact && !result.noForce)
        result.force = sample->force;
    result.altitude = sample->altitude;
    result.azimuthX = sample->azimuth_x;
    result.azimuthY = sample->azimuth_y;
    if (result.inRange && !result.contact)
        result.distance = sample->distance;
    return result;
}

} // namespace kernarium::stylus
