// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace uml::app {

enum class DisplayInput { mouse, touchscreen };

struct LaunchConfiguration {
	const char *rootfs_path {};
	/* The mem= argument a launch takes when it gives none and states no
	 * process memory limit; with a limit (--memory-limit= or
	 * UML_MEMORY_LIMIT_MIB) it takes the default guest RAM for that limit. */
	std::string_view default_guest_memory;
	bool top_byte_ignore{};
	DisplayInput input_mode{DisplayInput::mouse};
	/* Whether the guest's console says when its boot finishes (an Android
	 * guest; a Linux desktop guest's does not). The loop guard then counts a
	 * restart before that point as early however long the boot ran, once
	 * init's output was seen on the console. */
	bool console_reports_boot_completion{};
	/* A file or directory the launcher created for this run only, removed
	 * once the launch ends. */
	std::filesystem::path run_scratch;
	/* Whether this launcher states the release the guest boots to the
	 * emulator (--aot-release=, from that release's own files), which the
	 * ahead-of-time component trusts. Only a launcher that attaches an
	 * Android release's disks does; any other refuses the option, so a
	 * caller cannot name the release a guest runs. */
	bool states_aot_release{};
	/* Whether this launcher states the guest's wide-colour argument
	 * (wide_colour_argument, from its `--wide-colour-boot-arg`). Only the
	 * Android colour test launcher does; any other refuses every word that
	 * names the property. */
	bool states_wide_colour{};
	/* Whether the guest orders its graphics work across contexts with
	 * explicit fences (an Android guest's EGL native fences), so the GPU
	 * service may set aside the commands of a busy context
	 * (InProcessGpuOptions::parkBusyContexts). */
	bool explicit_graphics_sync{};
	/* Whether the selected Android ramdisk is eligible for app forwards. */
	std::function<bool()> normal_android_boot;
	/* The command line of the boot after the guest restarted itself, in the
	 * form of runEmbeddedKernel's `command_line`, or empty to boot the same
	 * command line again. It must ask for the host devices the first command
	 * line did: the display, the network and the forwards are created once,
	 * and only the kernel's arguments may differ. A throw ends the launch
	 * with status 1. */
	std::function<std::vector<std::string>()> restart_command_line;
};

/* The guest argument the Android side reads to select its wide-colour
 * configuration. It is the Android colour test launcher's own: that launcher
 * makes it from its `--wide-colour-boot-arg` (LaunchConfiguration::
 * states_wide_colour), and no other word names the property, in any form, on
 * any launcher's command line or in a release's. */
inline constexpr std::string_view wide_colour_property{
	"androidboot.kernarium.wide_colour"};
inline constexpr std::string_view wide_colour_prefix{
	"androidboot.kernarium.wide_colour="};
inline constexpr std::string_view wide_colour_argument{
	"androidboot.kernarium.wide_colour=1"};
static_assert(wide_colour_prefix.starts_with(wide_colour_property) &&
	      wide_colour_argument.starts_with(wide_colour_prefix));

/* Runs the embedded kernel with `command_line` (the program name first,
 * then the host device options and the kernel's arguments) and exits the
 * process with the guest's exit status, or returns a status of 1 when the
 * launch fails before the guest runs.
 *
 * A guest that restarts itself is booted again in the same process. The
 * emulator handle, the user network with its host forwards, and the display
 * are created once and kept; the Virtio services and the kernel's command
 * line are made for each boot, and the network link is reset between boots so
 * the old guest's connections end. A restart less than 15 s after its boot
 * started is early, as is one before the boot finished where the guest's
 * console says so (LaunchConfiguration::console_reports_boot_completion);
 * five in a row within that time, or eight early ones in a row, end the
 * launch with status 3
 * (emulator/src/restart_loop_guard.hpp). A power-off ends the launch as it
 * always did, and a kernel panic still ends the process. */
int runEmbeddedKernel(const std::vector<std::string> &command_line,
		      char *envp[], const LaunchConfiguration &configuration);

/* Whether one of argv[1..argc) is exactly `argument`. */
[[nodiscard]] bool has_argument(
	int argc, char *const argv[], std::string_view argument);
/* Recognize the bare flag and reject a valued spelling even during startup
 * checks that run before preparing the Android installation or Linux initrd. */
[[nodiscard]] bool parse_no_network_option(std::string_view argument);
/* Whether the run only prints information (--help, --version or
 * --showconfig) and boots no guest. */
[[nodiscard]] bool informational(int argc, char *const argv[]);

} // namespace uml::app
