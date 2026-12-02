// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstddef>

namespace uml::gpu {

/* The most a held request gate's spool keeps (VirtioGpuDevice::processHeld):
 * commands and bytes. A command that would pass either waits in its ring
 * instead. */
inline constexpr std::size_t heldSpoolMaximumEntries = 2048;
inline constexpr std::size_t heldSpoolMaximumBytes = 4U * 1024U * 1024U;

} // namespace uml::gpu
