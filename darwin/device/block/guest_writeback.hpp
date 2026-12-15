// SPDX-License-Identifier: GPL-2.0-or-later
#ifndef UML_DEVICE_BLOCK_GUEST_WRITEBACK_HPP
#define UML_DEVICE_BLOCK_GUEST_WRITEBACK_HPP

#include <array>
#include <string_view>

namespace uml::block {

/* One kernel argument that sets a guest sysctl: `key` is the argument up to
 * and including its `=`, `value` what follows. */
struct GuestSysctlArgument final {
	std::string_view key;
	std::string_view value;
};

/* How long the guest kernel keeps written data in its page cache before it
 * writes it to a disk. A guest disk is a file of the application's own, and
 * the page cache is memory of the same process: when iOS ends the application
 * without warning (a memory kill, a crash), whatever the guest has not yet
 * written back is gone, and no host-side flush can reach it. Dirty pages are
 * written back once they are two seconds old, found by a flusher that looks
 * every two seconds, instead of the kernel's thirty and five. These are the
 * values AOSP sets for a device that loses power without warning
 * (`ro.config.batteryless` in init.rc), which is what an abrupt end of the
 * application is to the guest.
 *
 * They are kernel arguments, not guest configuration, so that they hold for
 * every guest from the first instruction of its boot and need no image or
 * kernel change; the kernel applies `sysctl.*` arguments before it runs init.
 * The journal's own five-second commit interval is a separate bound and is
 * left as it is. A caller that names one of these keys, in any word of the
 * kernel's command line ahead of a `--`, keeps its own value
 * (`uml::emulator::prepare_emulator_options`). */
inline constexpr std::array<GuestSysctlArgument, 2> guest_writeback_arguments{{
	{"sysctl.vm.dirty_expire_centisecs=", "200"},
	{"sysctl.vm.dirty_writeback_centisecs=", "200"},
}};

} // namespace uml::block

#endif
