// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "graphics_wait_record.hpp"

#include <cstdint>
#include <functional>
#include <memory>
#include <string_view>

namespace uml::runtime {

/* The name of the watch's thread. */
inline constexpr char graphics_wait_thread_name[] = "uml-gpu-watch";

/*
 * The watch that records long waits of the guest on the host's graphics side.
 *
 * A thread of the process, `uml-gpu-watch`, looks every 250 ms at what the GPU
 * published (platform/graphics_wait_figures.hpp) and at the guest's control
 * ring, and writes the graphics slot of the session record
 * (session_record.hpp) when the record changes (graphics_wait_record.hpp). It
 * sleeps, with no wake-up of its own, after it has found nothing to wait for
 * for two seconds; a kick, a service call or a change of the request gate
 * wakes it, and so does a kick the service thread has not read.
 *
 * It waits in a kevent and calls no framework, so that a fence that holds the
 * kernel's threads (thread_fence.hpp) holds it where no lock is held. To name
 * where the service thread waits it holds that thread for the time of one
 * walk of its frame pointers.
 *
 * While there is a Vulkan context, each look also reads the CPU time of the
 * renderer's ring threads, by their ports; it searches the process's threads
 * for them only after they may have changed. One that has used no CPU time for
 * a second while it waited is held for one walk, and not again until it has
 * run. A ring thread that has run since the look before keeps the watch
 * looking, and one that waits for its next command does not: a command reaches
 * it through the guest's kick, which wakes the watch.
 */
class GraphicsWaitWatch final {
public:
	/* Where the record goes: the slot's whole text, at the slot's size. */
	using Writer = std::function<void(std::string_view)>;

	/* Starts the thread. `probe`, when given, replaces the host's, and
	 * outlives the watch. */
	GraphicsWaitWatch(::uml::platform::GraphicsWaitFigures &figures,
		Writer writer, graphics_wait::Probe *probe = nullptr);
	/* Ends the thread, after a last look that records an open stall. */
	~GraphicsWaitWatch();

	GraphicsWaitWatch(const GraphicsWaitWatch &) = delete;
	GraphicsWaitWatch &operator=(const GraphicsWaitWatch &) = delete;

private:
	struct State;
	std::unique_ptr<State> state_;
};

/* The host's own probe: the kick descriptor, the published memory pressure and
 * a thread's stack. */
[[nodiscard]] graphics_wait::Probe &host_graphics_probe() noexcept;

/* Starts the watch of the session that is open on a record file
 * (session_record_open); null when none is, or when it cannot start. */
[[nodiscard]] std::unique_ptr<GraphicsWaitWatch>
start_graphics_wait_watch() noexcept;

} // namespace uml::runtime
