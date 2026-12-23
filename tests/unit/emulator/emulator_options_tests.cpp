/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "mach_vm_region_test_support.hpp"
#include "native_window_test_support.hpp"
#include "options.hpp"
#include "platform/host_environment.hpp"
#include "require.hpp"
#include "runtime/guest_memory_budget.hpp"
#include "runtime/native_kernel_layout.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/mman.h>
#include <sys/sysctl.h>
#include <unistd.h>
#include <vector>

namespace {

using uml::testing::require;

bool contains(const uml::emulator::EmulatorOptions &options,
		      std::string_view value)
{
	return std::ranges::any_of(options.arguments, [&](const auto &argument) {
		return argument == value;
	});
}

std::size_t count_prefixed(const uml::emulator::EmulatorOptions &options,
		      std::string_view prefix)
{
	return static_cast<std::size_t>(std::ranges::count_if(
		options.arguments, [&](const auto &argument) {
			return std::string_view{argument}.starts_with(prefix);
		}));
}

bool starts_with_any(const uml::emulator::EmulatorOptions &options,
		      std::string_view prefix)
{
	return count_prefixed(options, prefix) != 0U;
}

void test_defaults_and_engine_selection()
{
	const char *arguments[]{"uml-test", "--execution-engine=jit",
		"--guest-top-byte-ignore", "console=ttyS0"};
	const auto options = uml::emulator::prepare_emulator_options(
		4, arguments, "/tmp/rootfs.erofs");
	require(options.valid, "valid emulator options were rejected");
	require(options.engine == uml::runtime::ExecutionEngine::jit,
		"execution engine was not parsed");
	require(options.top_byte_ignore,
		"guest top-byte-ignore mode was not parsed");
	require(!contains(options, "--guest-top-byte-ignore"),
		"guest top-byte-ignore host option reached the kernel command line");
	require(contains(options, "console=ttyS0"), "kernel argument was lost");
	{
		/* The off switch is a host option as well: it turns the default
		 * off and never reaches the guest. */
		const char *off[]{"uml-test", "--guest-no-top-byte-ignore",
			"console=ttyS0"};
		const auto disabled = uml::emulator::prepare_emulator_options(
			3, off, "/tmp/rootfs.erofs");
		require(disabled.valid, "the top-byte-ignore off switch was rejected");
		require(!disabled.top_byte_ignore,
			"--guest-no-top-byte-ignore did not turn the ignore off");
		require(!contains(disabled, "--guest-no-top-byte-ignore"),
			"the off switch reached the kernel command line");
	}
	require(contains(options, "ubd0c=/tmp/rootfs.erofs"),
		"rootfs default was not added");
	require(contains(options, "root=/dev/ubda"), "root default was not added");
	require(contains(options, "rootfstype=erofs"),
		"EROFS root type was not added");
	/* The launcher owns the boot: an initramfs /init, or an init= it names
	 * itself. The library adds no init of its own. */
	require(!starts_with_any(options, "init="),
		"the library chose an init for the guest");
	require(contains(options, "mem=256M"), "memory default was not added");
	require(options.jit_cache_budget == 128U * 1024U * 1024U,
		"default memory did not produce the default half-memory JIT budget");
	require(options.guest_memory_bytes == 256U * 1024U * 1024U,
		"default guest memory was not retained for kernel placement");
	require(options.jit_executor_cache_budget == 256U * 1024U * 1024U,
		"default private JIT cache cap is not 256 MiB");
	/* No maintained kernel builds IP_PNP; guest userspace owns DHCP. */
	require(!starts_with_any(options, "ip="),
		"an inert kernel IP autoconfiguration argument was added");
	require(!contains(options, "--execution-engine=jit"),
		"host execution option leaked into the kernel command line");

	const char *default_arguments[]{"uml-test"};
	const auto defaults = uml::emulator::prepare_emulator_options(
		1, default_arguments, "/tmp/rootfs.erofs");
	require(contains(defaults, "console=tty0") &&
		contains(defaults, "console=ttyS0"),
		"framebuffer and host serial console defaults were not added");

	const char *disk_composed[]{"ubd0=/tmp/guest.img", "root=/dev/ram0"};
	const auto disk_options = uml::emulator::prepare_emulator_options(
		2, disk_composed, {});
	require(disk_options.valid,
		"rootfs-less disk-composed guest options were rejected");
	require(!starts_with_any(disk_options, "ip="),
		"rootfs-less guest inherited kernel DHCP configuration");
}

void test_explicit_defaults_are_preserved()
{
	const char *arguments[]{"console=ttyS0", "ubd0c=/custom/rootfs.erofs",
		"root=/dev/custom", "rootfstype=erofs", "init=/custom-init",
		"mem=512M", "ip=dhcp", "--execution-engine", "gadgets"};
	const auto options = uml::emulator::prepare_emulator_options(
		9, arguments, "/unused/rootfs");
	require(options.valid, "explicit emulator options were rejected");
	require(options.top_byte_ignore,
		"guest top-byte-ignore mode was not the default");
	require(options.engine == uml::runtime::ExecutionEngine::gadgets,
		"separate engine argument was not parsed");
	/* The seven explicit values, plus the management-console name and
	 * directory and the two write-back sysctls the guest needs and the
	 * caller did not supply. */
	require(options.arguments.size() == 11,
		"explicit kernel policy values were duplicated or a default was lost");
	require(starts_with_any(options, "umid=") &&
		starts_with_any(options, "uml_dir="),
		"the guest was left without a management-console location");
	require(options.host_console_directory,
		"the host's console directory was not left to the run");
	const char *named_console[]{"umid=chosen"};
	const auto named = uml::emulator::prepare_emulator_options(
		1, named_console, "/tmp/rootfs.erofs");
	require(contains(named, "umid=chosen") &&
		count_prefixed(named, "umid=") == 1,
		"a caller-supplied management-console name was replaced");
	/* The console's path does not use the umid when uml_dir= names a
	 * directory, so the host's directory still applies. */
	require(count_prefixed(named, "uml_dir=") == 1 &&
		named.host_console_directory,
		"a caller-supplied name displaced the host's console directory");
	const char *placed_console[]{"uml_dir=/chosen"};
	const auto placed = uml::emulator::prepare_emulator_options(
		1, placed_console, "/tmp/rootfs.erofs");
	require(contains(placed, "uml_dir=/chosen") &&
		count_prefixed(placed, "uml_dir=") == 1,
		"a caller-supplied management-console directory was replaced");
	require(!placed.host_console_directory,
		"the run would prepare a directory the guest does not use");
	const char *explicit_mapping[]{"ubd0c=/custom/rootfs.erofs"};
	require(uml::emulator::prepare_emulator_options(
			1, explicit_mapping, "/unused/rootfs.erofs")
			.valid,
		"explicit EROFS mapping was rejected");
	/* The rootfs is named in ubd0c=, which the kernel would split at the
	 * space or misread at the comma. */
	const char *plain[]{"uml-test"};
	require(!uml::emulator::prepare_emulator_options(
			1, plain, "/tmp/My Disk.erofs").valid &&
		!uml::emulator::prepare_emulator_options(
			1, plain, "/tmp/a,b.erofs").valid,
		"a rootfs path the UBD argument cannot carry was accepted");
}

void test_every_guest_writes_its_dirty_pages_back_soon()
{
	/* An abrupt end of the application takes the guest's page cache with
	 * it, so every guest kind boots with the two-second write-back. */
	constexpr std::string_view expire{
		"sysctl.vm.dirty_expire_centisecs=200"};
	constexpr std::string_view flusher{
		"sysctl.vm.dirty_writeback_centisecs=200"};
	const auto both = [&](const uml::emulator::EmulatorOptions &options) {
		return options.valid && contains(options, expire) &&
			contains(options, flusher) &&
			count_prefixed(options, "sysctl.vm.dirty_expire_centisecs=") ==
				1 &&
			count_prefixed(options,
				"sysctl.vm.dirty_writeback_centisecs=") == 1;
	};

	const char *linux_guest[]{"uml-test"};
	require(both(uml::emulator::prepare_emulator_options(
			1, linux_guest, "/tmp/rootfs.erofs")),
		"a rootfs guest booted with the kernel's slow write-back");

	/* The Android guest composes its own disks and has no rootfs. */
	const char *android_guest[]{"ubd0=/tmp/system.img", "root=/dev/ubda",
		"ubd1=/tmp/data.img", "ubd2=/tmp/cache.img", "androidboot.hardware=uml"};
	require(both(uml::emulator::prepare_emulator_options(
			5, android_guest, {})),
		"a disk-composed guest booted with the kernel's slow write-back");

	const char *explicit_values[]{"uml-test",
		"sysctl.vm.dirty_expire_centisecs=3000",
		"sysctl.vm.dirty_writeback_centisecs=500"};
	const auto explicit_options = uml::emulator::prepare_emulator_options(
		3, explicit_values, "/tmp/rootfs.erofs");
	require(contains(explicit_options,
			"sysctl.vm.dirty_expire_centisecs=3000") &&
		contains(explicit_options,
			"sysctl.vm.dirty_writeback_centisecs=500") &&
		count_prefixed(explicit_options, "sysctl.vm.dirty_") == 2,
		"a caller's own write-back value was replaced or duplicated");

	const char *one_value[]{"uml-test",
		"sysctl.vm.dirty_expire_centisecs=3000"};
	const auto one = uml::emulator::prepare_emulator_options(
		2, one_value, "/tmp/rootfs.erofs");
	require(contains(one, "sysctl.vm.dirty_expire_centisecs=3000") &&
		contains(one, flusher) &&
		count_prefixed(one, "sysctl.vm.dirty_expire_centisecs=") == 1,
		"naming one write-back value dropped the other's default");

	const char *help[]{"--help"};
	require(!starts_with_any(uml::emulator::prepare_emulator_options(
			1, help, {}), "sysctl."),
		"an informational invocation was given guest sysctls");
}

void test_the_callers_kernel_words_decide_the_write_back_defaults()
{
	/* The kernel reads the arguments as one line of words, so a caller names
	 * a key in a word, wherever it is, and the defaults go among the
	 * kernel's own words, ahead of a standalone `--`. */
	constexpr std::string_view expire{"sysctl.vm.dirty_expire_centisecs"};
	constexpr std::string_view flusher{"sysctl.vm.dirty_writeback_centisecs"};
	const auto occurrences = [](const uml::emulator::EmulatorOptions &options,
				     std::string_view text) {
		std::size_t found = 0;
		for (const auto &argument : options.arguments)
			for (auto at = argument.find(text); at != std::string::npos;
			     at = argument.find(text, at + 1U))
				++found;
		return found;
	};
	const auto index_of = [](const uml::emulator::EmulatorOptions &options,
				  std::string_view value) {
		const auto found = std::ranges::find(options.arguments, value);
		return static_cast<std::size_t>(found - options.arguments.begin());
	};
	const auto prepare = [](std::initializer_list<const char *> words) {
		std::vector<const char *> arguments{"uml-test"};
		arguments.insert(arguments.end(), words.begin(), words.end());
		return uml::emulator::prepare_emulator_options(
			static_cast<int>(arguments.size()), arguments.data(),
			"/tmp/rootfs.erofs");
	};

	/* One argument holding several words: its key is the caller's. */
	const auto quoted = prepare({"quiet sysctl.vm.dirty_expire_centisecs=3000"});
	require(quoted.valid && occurrences(quoted, expire) == 1 &&
		contains(quoted, "quiet sysctl.vm.dirty_expire_centisecs=3000") &&
		contains(quoted, "sysctl.vm.dirty_writeback_centisecs=200"),
		"a key in a multi-word argument was set a second time, or its "
		"neighbour's default was lost");

	/* A caller's words, quoted whole, are still the caller's. */
	const auto whole = prepare({"\"sysctl.vm.dirty_expire_centisecs=3000\""});
	require(occurrences(whole, expire) == 1 &&
		contains(whole, "sysctl.vm.dirty_writeback_centisecs=200"),
		"a quoted key was set a second time");

	/* The kernel sees a key inside another word's quotes as part of that
	 * word, which is not the caller naming it. */
	const auto inside = prepare({"foo=\"a sysctl.vm.dirty_expire_centisecs=5\""});
	require(contains(inside, "sysctl.vm.dirty_expire_centisecs=200"),
		"a key inside another word's quotes took the default away");

	/* A sysctl is named with either separator. */
	const auto slash = prepare({"sysctl.vm/dirty_expire_centisecs=3000"});
	require(occurrences(slash, "dirty_expire_centisecs") == 1,
		"a key written with a slash was set a second time");

	/* Ahead of the separator, whatever follows it being init's. */
	const auto separated = prepare({"quiet", "--", "/sbin/init", "single"});
	const auto separator = index_of(separated, "--");
	require(index_of(separated, "sysctl.vm.dirty_expire_centisecs=200") <
			separator &&
		index_of(separated, "sysctl.vm.dirty_writeback_centisecs=200") <
			separator &&
		index_of(separated, "/sbin/init") == separator + 1U &&
		index_of(separated, "single") == separator + 2U,
		"the write-back defaults were not put on the kernel's side of --");

	/* A key after the separator is init's, not the caller naming it. */
	const auto init_side = prepare(
		{"quiet", "--", "sysctl.vm.dirty_expire_centisecs=9"});
	const auto init_separator = index_of(init_side, "--");
	require(index_of(init_side, "sysctl.vm.dirty_expire_centisecs=200") <
			init_separator &&
		index_of(init_side, "sysctl.vm.dirty_expire_centisecs=9") ==
			init_separator + 1U,
		"an init argument was taken for the caller's write-back value");

	/* The separator inside a multi-word argument. */
	const auto folded = prepare({"quiet -- /sbin/init"});
	require(index_of(folded, "sysctl.vm.dirty_expire_centisecs=200") <
			index_of(folded, "quiet -- /sbin/init") &&
		index_of(folded, "sysctl.vm.dirty_writeback_centisecs=200") <
			index_of(folded, "quiet -- /sbin/init"),
		"the defaults followed a separator inside an argument");

	/* Naming one key leaves the other's default, on the kernel's side. */
	const auto one = prepare(
		{"sysctl.vm.dirty_writeback_centisecs=9", "--", "single"});
	require(occurrences(one, flusher) == 1 &&
		contains(one, "sysctl.vm.dirty_writeback_centisecs=9") &&
		index_of(one, "sysctl.vm.dirty_expire_centisecs=200") <
			index_of(one, "--"),
		"naming one write-back key lost the other's default");
}

void test_the_argument_count_guard_covers_every_appended_argument()
{
	/* The policy appends up to eleven arguments (ten with the write-back
	 * pair on arm64, one more on the macOS x86-64 slice), so a caller's
	 * count must leave room for eleven before the final count stops fitting
	 * the kernel entry's int. */
	constexpr int most = std::numeric_limits<int>::max();
	require(uml::emulator::maximum_appended_arguments() == 11,
		"the appended-argument allowance does not count the write-back pair");
	require(uml::emulator::argument_count_fits(most - 11),
		"the largest count that leaves room for every default was refused");
	require(!uml::emulator::argument_count_fits(most - 10),
		"a count that overflows once every default is appended was accepted");
	require(!uml::emulator::argument_count_fits(-1),
		"a negative argument count was accepted");

	/* What a bare launch really appends stays inside the allowance. */
	const char *bare[]{"uml-test"};
	const auto options = uml::emulator::prepare_emulator_options(
		1, bare, "/tmp/rootfs.erofs");
	require(options.valid &&
		static_cast<int>(options.arguments.size()) - 1 <=
			uml::emulator::maximum_appended_arguments(),
		"a bare launch appended more arguments than the guard allows for");
	require(static_cast<int>(options.arguments.size()) - 1 >= 9,
		"a bare launch appended fewer arguments than the guard assumes");
}

void test_x86_64_kernel_memory_accounting_policy()
{
#if DARWIN_UML_X86_64_USERSPACE_ONLY
	const char *defaults[]{"uml-test"};
	const auto options = uml::emulator::prepare_emulator_options(
		1, defaults, "/tmp/rootfs.erofs");
	require(contains(options, "cgroup.memory=nokmem"),
		"x86_64 userspace slice enabled kernel-object memory charging");

	const char *explicit_policy[]{"uml-test", "cgroup.memory=default"};
	const auto explicit_options = uml::emulator::prepare_emulator_options(
		2, explicit_policy, "/tmp/rootfs.erofs");
	require(contains(explicit_options, "cgroup.memory=default") &&
		count_prefixed(explicit_options, "cgroup.memory=") == 1,
		"explicit cgroup memory policy was replaced or duplicated");
#endif
}

void test_guest_memory_budget_matches_kernel_memparse()
{
	constexpr std::size_t kib = 1024U;
	constexpr std::size_t mib = kib * 1024U;
	constexpr std::size_t gib = mib * 1024U;
	struct Example final {
		const char *argument;
		std::size_t expected_budget;
	};
	constexpr std::array examples{
		Example{"mem=1K", kib / 2U},
		Example{"mem=2m", mib},
		Example{"mem=1G", gib / 2U},
		Example{"mem=1t", std::size_t{1} << 39U},
		Example{"mem=1P", std::size_t{1} << 49U},
		Example{"mem=1e", std::size_t{1} << 59U},
		Example{"mem=0x40000000", gib / 2U},
		Example{"mem=010000000000", gib / 2U},
		Example{"mem=1Gignored-by-uml-setup", gib / 2U},
		Example{"mem=1KB", kib / 2U},
	};
	for (const auto &example : examples) {
		const char *arguments[]{"uml-test", example.argument};
		const auto options = uml::emulator::prepare_emulator_options(
			2, arguments, "/tmp/rootfs.erofs");
		require(options.valid, "kernel-compatible mem= value was rejected");
		require(options.jit_cache_budget == example.expected_budget,
			"mem= value did not match kernel memparse semantics");
		require(options.guest_memory_bytes == example.expected_budget * 2U,
			"kernel placement memory did not match memparse semantics");
	}

	const char *repeated[]{"uml-test", "mem=1G", "mem=512M"};
	auto options = uml::emulator::prepare_emulator_options(
		3, repeated, "/tmp/rootfs.erofs");
	require(options.jit_cache_budget == 256U * mib,
		"the last repeated mem= value did not own the JIT budget");

	const char *last_malformed[]{"uml-test", "mem=1G", "mem=bogus"};
	options = uml::emulator::prepare_emulator_options(
		3, last_malformed, "/tmp/rootfs.erofs");
	require(options.jit_cache_budget == 0,
		"a final malformed mem= did not replace the earlier kernel value");

	const char *invalid_octal[]{"uml-test", "mem=09G"};
	options = uml::emulator::prepare_emulator_options(
		2, invalid_octal, "/tmp/rootfs.erofs");
	require(options.jit_cache_budget == 0,
		"base-zero octal parsing did not stop at the invalid digit");

	const char *strict_host_suffix[]{"uml-test", "--jit-cache-budget=1T"};
	require(!uml::emulator::prepare_emulator_options(
		2, strict_host_suffix, "/tmp/rootfs.erofs").valid,
		"host JIT budget unexpectedly inherited the guest's T suffix");
	const char *strict_host_trailing[]{"uml-test",
		"--jit-cache-budget=1Gignored"};
	require(!uml::emulator::prepare_emulator_options(
		2, strict_host_trailing, "/tmp/rootfs.erofs").valid,
		"host JIT budget unexpectedly ignored trailing text");

	const char *private_cap[]{"uml-test",
		"--jit-executor-cache-budget=32M"};
	options = uml::emulator::prepare_emulator_options(
		2, private_cap, "/tmp/rootfs.erofs");
	require(options.valid &&
		options.jit_executor_cache_budget == 32U * mib &&
		!contains(options, private_cap[1]),
		"private JIT cache cap was not consumed by the host");
	const char *maximum_private_cap[]{"uml-test",
		"--jit-executor-cache-budget=256M"};
	options = uml::emulator::prepare_emulator_options(
		2, maximum_private_cap, "/tmp/rootfs.erofs");
	require(options.valid &&
		options.jit_executor_cache_budget == 256U * mib,
		"maximum private JIT cache cap was rejected");
	const char *oversized_private_cap[]{"uml-test",
		"--jit-executor-cache-budget=257M"};
	require(!uml::emulator::prepare_emulator_options(
		2, oversized_private_cap, "/tmp/rootfs.erofs").valid,
		"private JIT cache cap above 256 MiB was accepted");
}

void test_gadget_cache_budget_option()
{
	const char *absent[]{"uml-test"};
	require(uml::emulator::prepare_emulator_options(
		1, absent, "/tmp/rootfs.erofs").gadget_cache_budget == 0,
		"the gadget cache budget was set without being asked for");
	const char *chosen[]{"uml-test", "--gadget-cache-budget=96M",
		"ip=dhcp"};
	auto options = uml::emulator::prepare_emulator_options(
		3, chosen, "/tmp/rootfs.erofs");
	require(options.valid &&
		options.gadget_cache_budget == 96U * 1024U * 1024U &&
		!contains(options, chosen[1]) && contains(options, "ip=dhcp"),
		"the gadget cache budget was not consumed by the host");
	const char *zero[]{"uml-test", "--gadget-cache-budget=0"};
	require(!uml::emulator::prepare_emulator_options(
		2, zero, "/tmp/rootfs.erofs").valid,
		"a zero gadget cache budget was accepted");
	const char *trailing[]{"uml-test", "--gadget-cache-budget=1Gignored"};
	require(!uml::emulator::prepare_emulator_options(
		2, trailing, "/tmp/rootfs.erofs").valid,
		"the gadget cache budget ignored trailing text");
}

void test_aot_option()
{
	using uml::runtime::AotSelection;
	const char *absent[]{"uml-test"};
	require(uml::emulator::prepare_emulator_options(
		1, absent, "/tmp/rootfs.erofs").aot == AotSelection::automatic,
		"ahead-of-time code was not left to the default");
	const char *bare[]{"uml-test", "--aot", "ip=dhcp"};
	auto options = uml::emulator::prepare_emulator_options(
		3, bare, "/tmp/rootfs.erofs");
	require(options.valid && options.aot == AotSelection::on &&
		!contains(options, "--aot") && contains(options, "ip=dhcp"),
		"--aot was not consumed as on");
	const char *off[]{"uml-test", "--aot=on", "--aot=off"};
	options = uml::emulator::prepare_emulator_options(
		3, off, "/tmp/rootfs.erofs");
	require(options.valid && options.aot == AotSelection::off &&
		!contains(options, "--aot=on") && !contains(options, "--aot=off"),
		"the last --aot= did not win");
	const char *automatic[]{"uml-test", "--aot=off", "--aot=auto"};
	require(uml::emulator::prepare_emulator_options(
		3, automatic, "/tmp/rootfs.erofs").aot == AotSelection::automatic,
		"--aot=auto did not restore the default");
	const char *unknown[]{"uml-test", "--aot=maybe"};
	require(!uml::emulator::prepare_emulator_options(
		2, unknown, "/tmp/rootfs.erofs").valid,
		"an unknown --aot value was accepted");
	const char *empty[]{"uml-test", "--aot="};
	require(!uml::emulator::prepare_emulator_options(
		2, empty, "/tmp/rootfs.erofs").valid,
		"an empty --aot value was accepted");
}

/* The release a launch boots, which the launcher states: the ID and the two
 * digests (--aot-release=), consumed by the options and never forwarded to the
 * kernel. A launch that states none boots no Android release. */
void test_aot_release_option()
{
	const std::string manifest(64, 'a');
	const std::string system(64, '0');
	const auto stated = uml::emulator::aot_release_argument(
		"20261115-los24-r28", manifest, system);
	require(stated == "--aot-release=20261115-los24-r28," + manifest + "," +
		system, "the stated release is not the argument's form");

	const char *absent[]{"uml-test", "ip=dhcp"};
	auto options = uml::emulator::prepare_emulator_options(
		2, absent, "/tmp/rootfs.erofs");
	require(options.valid && !options.aot_release_stated,
		"a release was stated without being asked for");

	const char *given[]{"uml-test", stated.c_str(), "ip=dhcp"};
	options = uml::emulator::prepare_emulator_options(
		3, given, "/tmp/rootfs.erofs");
	require(options.valid && options.aot_release_stated &&
		options.aot_release_id == "20261115-los24-r28" &&
		options.aot_manifest_sha256[0] == 0xaa &&
		options.aot_manifest_sha256[31] == 0xaa &&
		options.aot_system_sha256[0] == 0 &&
		options.aot_system_sha256[31] == 0 &&
		!contains(options, stated) && contains(options, "ip=dhcp"),
		"--aot-release= was not consumed as the release a launch boots");

	/* A staged unsigned proof states the digest of the manifest it was staged
	 * from as a fourth word, which a release that states none leaves out. */
	const std::string as_built(64, 'b');
	const auto staged = uml::emulator::aot_release_argument(
		"unsigned-proof-x1", manifest, system, as_built);
	require(staged == "--aot-release=unsigned-proof-x1," + manifest + "," +
		system + "," + as_built, "the staged release is not the argument's form");
	const char *staged_arguments[]{"uml-test", staged.c_str()};
	options = uml::emulator::prepare_emulator_options(
		2, staged_arguments, "/tmp/rootfs.erofs");
	require(options.valid && options.aot_release_stated &&
		options.aot_as_built_stated &&
		options.aot_manifest_sha256[0] == 0xaa &&
		options.aot_system_sha256[0] == 0 &&
		options.aot_as_built_manifest_sha256[0] == 0xbb &&
		options.aot_as_built_manifest_sha256[31] == 0xbb &&
		!contains(options, staged),
		"the staged-from digest was not consumed with the release");
	const char *plain[]{"uml-test", stated.c_str()};
	options = uml::emulator::prepare_emulator_options(
		2, plain, "/tmp/rootfs.erofs");
	require(options.valid && !options.aot_as_built_stated,
		"a release that states no staged-from digest stated one");

	const char *twice[]{"uml-test", stated.c_str(), stated.c_str()};
	require(!uml::emulator::prepare_emulator_options(
		3, twice, "/tmp/rootfs.erofs").valid,
		"two releases were accepted for one launch");

	/* What is not a release is not stated: no ID, a short digest, an upper
	 * case digest, a non-hex digest, a missing digest, text after them. */
	for (const std::string &bad : std::initializer_list<std::string>{
		std::string{"--aot-release="},
		"--aot-release=," + manifest + "," + system,
		"--aot-release=id," + manifest.substr(1) + "," + system,
		"--aot-release=id," + std::string(64, 'A') + "," + system,
		"--aot-release=id," + std::string(63, 'a') + "g," + system,
		"--aot-release=id," + manifest,
		"--aot-release=id," + manifest + "," + system + ",x",
		"--aot-release=id," + manifest + "," + system + "," + as_built.substr(1),
		"--aot-release=id," + manifest + "," + system + "," + std::string(64, 'B'),
		"--aot-release=id," + manifest + "," + system + "," + as_built + ",x",
		"--aot-release=id," + manifest + "," + system + ",",
		"--aot-release=" + std::string(65, 'x') + "," + manifest + "," + system}) {
		const char *arguments[]{"uml-test", bad.c_str()};
		require(!uml::emulator::prepare_emulator_options(
			2, arguments, "/tmp/rootfs.erofs").valid,
			"a malformed release was accepted");
	}
	require(uml::emulator::aot_release_argument("id", "ab", system).empty(),
		"a short digest made an argument");
	require(uml::emulator::aot_release_argument(
		"id", manifest, system, "ab").empty(),
		"a short staged-from digest made an argument");
}

void test_memory_limit_option()
{
	const char *absent[]{"uml-test"};
	require(uml::emulator::prepare_emulator_options(
		1, absent, "/tmp/rootfs.erofs").memory_limit_bytes == 0,
		"a memory limit was stated without being asked for");
	const char *chosen[]{"uml-test", "--memory-limit=2867M", "ip=dhcp"};
	auto options = uml::emulator::prepare_emulator_options(
		3, chosen, "/tmp/rootfs.erofs");
	require(options.valid &&
		options.memory_limit_bytes == 2867U * 1024U * 1024U &&
		!contains(options, chosen[1]) && contains(options, "ip=dhcp"),
		"the memory limit was not consumed by the host");
	for (const char *refused : {"--memory-limit=0", "--memory-limit=",
		     "--memory-limit=1Gignored", "--memory-limit=lots"}) {
		const char *arguments[]{"uml-test", refused};
		require(!uml::emulator::prepare_emulator_options(
			2, arguments, "/tmp/rootfs.erofs").valid, refused);
	}
}

/* The options a launch of `guest_mib` MiB and `cpus` vCPUs prepares, with a
 * --memory-limit= and a --jit-cache-budget= argument when given. */
uml::emulator::EmulatorOptions prepared_for(std::size_t guest_mib,
	unsigned cpus, const char *limit = nullptr,
	const char *budget = nullptr)
{
	const auto memory = "mem=" + std::to_string(guest_mib) + "M";
	const auto count = "ncpus=" + std::to_string(cpus);
	std::vector<const char *> arguments{
		"uml-test", memory.c_str(), count.c_str()};
	if (limit != nullptr)
		arguments.push_back(limit);
	if (budget != nullptr)
		arguments.push_back(budget);
	const auto options = uml::emulator::prepare_emulator_options(
		static_cast<int>(arguments.size()), arguments.data(),
		"/tmp/rootfs.erofs");
	require(options.valid && options.guest_cpus == cpus &&
		options.guest_memory_bytes == guest_mib * 1024U * 1024U,
		"the launch was not prepared as stated");
	return options;
}

/* The JIT cache budget a launch of `guest_mib` MiB and `cpus` vCPUs prepares
 * by default. */
std::size_t default_jit_budget(std::size_t guest_mib, unsigned cpus,
	const char *limit = nullptr)
{
	return prepared_for(guest_mib, cpus, limit).jit_cache_budget;
}

/* What the iOS runtime passes as the JIT's whole-process cache budget for the
 * same guest RAM, limit and vCPU count (KernariumRuntime's
 * readyJitCacheBudget): runtime::jit_cache_budget_for under the limit. */
std::size_t ios_jit_budget(
	std::size_t guest_mib, unsigned cpus, std::size_t limit_mib)
{
	constexpr std::size_t mib = 1024U * 1024U;
	uml::runtime::set_process_memory_limit(limit_mib * mib);
	const auto budget = uml::runtime::jit_cache_budget_for(
		guest_mib * mib, cpus);
	uml::runtime::set_process_memory_limit(0);
	return budget;
}

/* A launch that states no --jit-cache-budget= takes half of the guest's RAM
 * where no process limit applies, and under a limit (--memory-limit=, or
 * UML_MEMORY_LIMIT_MIB) what the iOS runtime passes for the same guest RAM,
 * limit and vCPU count, so that a Mac run holds the cache the GPU budget plan
 * counted. */
void test_default_jit_cache_budget_follows_the_memory_limit()
{
	namespace platform = uml::platform;
	constexpr std::size_t mib = 1024U * 1024U;
	::unsetenv(platform::memory_limit_variable);
	platform::set_configured_process_memory_limit(0);
	if (platform::process_memory_limit_bytes() != 0) {
		std::puts("unsupported: the host enforces its own limit");
		return;
	}
	struct Limit final {
		const char *option;
		std::size_t mib;
	};
	constexpr std::array limits{Limit{"--memory-limit=6144M", 6144},
		Limit{"--memory-limit=2867M", 2867},
		Limit{"--memory-limit=1024M", 1024}};
	for (const std::size_t guest : {std::size_t{4096}, std::size_t{1536}}) {
		for (const unsigned cpus : {1U, 6U, 8U}) {
			for (const auto &limit : limits)
				require(default_jit_budget(guest, cpus,
						limit.option) ==
						ios_jit_budget(guest, cpus,
							limit.mib),
					"under a limit the default JIT cache "
					"budget is not the iOS runtime's");
			require(default_jit_budget(guest, cpus) ==
					guest * mib / 2U,
				"with no limit the default JIT cache budget "
				"is not half of the guest's RAM");
		}
	}

	/* The figures themselves: the cap of the vCPU count, or an eighth of
	 * the limit where that is less. */
	struct Pinned final {
		std::size_t guest;
		unsigned cpus;
		const char *option;
		std::size_t budget;
	};
	for (const auto &row : {
		     Pinned{4096, 1, "--memory-limit=6144M", 160 * mib},
		     Pinned{4096, 6, "--memory-limit=6144M", 272 * mib},
		     Pinned{4096, 8, "--memory-limit=6144M", 304 * mib},
		     Pinned{1536, 1, "--memory-limit=2867M", 160 * mib},
		     Pinned{1536, 6, "--memory-limit=2867M", 272 * mib},
		     Pinned{1536, 8, "--memory-limit=2867M", 304 * mib},
		     Pinned{1536, 6, "--memory-limit=1024M", 128 * mib},
	     })
		require(default_jit_budget(row.guest, row.cpus, row.option) ==
				row.budget,
			"under a limit the default JIT cache budget is not "
			"the gadget cache's at that vCPU count");

	/* The budget the launch names is its own, with or without a limit. */
	require(prepared_for(4096, 6, "--memory-limit=6144M",
			"--jit-cache-budget=96M").jit_cache_budget ==
			96 * mib &&
		prepared_for(4096, 6, nullptr, "--jit-cache-budget=96M")
				.jit_cache_budget == 96 * mib,
		"an explicit JIT cache budget was overridden");

	/* The variable states the limit as well, and the option beats it. */
	require(::setenv(platform::memory_limit_variable, "6144", 1) == 0);
	require(default_jit_budget(1536, 6) == ios_jit_budget(1536, 6, 6144),
		"the variable's limit did not bound the default JIT cache "
		"budget");
	require(::setenv(platform::memory_limit_variable, "1024", 1) == 0);
	require(default_jit_budget(1536, 6, "--memory-limit=6144M") ==
			ios_jit_budget(1536, 6, 6144) &&
		default_jit_budget(1536, 6) == ios_jit_budget(1536, 6, 1024),
		"the option did not beat the variable for the default JIT "
		"cache budget");
	require(::setenv(platform::memory_limit_variable, "lots", 1) == 0);
	require(default_jit_budget(1536, 6) == 1536 * mib / 2U,
		"a malformed variable bounded the default JIT cache budget");
	::unsetenv(platform::memory_limit_variable);

	/* A limit an earlier run's option published does not outlive that run:
	 * this one states none. */
	platform::set_configured_process_memory_limit(2867 * mib);
	require(default_jit_budget(1536, 6) == 1536 * mib / 2U,
		"an earlier run's limit bounded this run's default JIT cache "
		"budget");
	platform::set_configured_process_memory_limit(0);
}

void test_guest_hibernation_option()
{
	using uml::runtime::HibernationMode;
	const char *absent[]{"uml-test"};
	require(uml::emulator::prepare_emulator_options(
		1, absent, "/tmp/rootfs.erofs").guest_hibernation ==
		HibernationMode::automatic,
		"hibernation did not default to the host's wiring");
	struct {
		const char *argument;
		HibernationMode mode;
	} const choices[]{{"--guest-hibernation=auto", HibernationMode::automatic},
		{"--guest-hibernation=off", HibernationMode::off},
		{"--guest-hibernation=on", HibernationMode::on}};
	for (const auto &choice : choices) {
		const char *argv[]{"uml-test", choice.argument, "ip=dhcp"};
		const auto options = uml::emulator::prepare_emulator_options(
			3, argv, "/tmp/rootfs.erofs");
		require(options.valid && options.guest_hibernation == choice.mode &&
			!contains(options, choice.argument) &&
			contains(options, "ip=dhcp"),
			"the hibernation mode was not consumed by the host");
	}
	const char *repeated[]{"uml-test", "--guest-hibernation=off",
		"--guest-hibernation=on"};
	require(uml::emulator::prepare_emulator_options(
		3, repeated, "/tmp/rootfs.erofs").guest_hibernation ==
		HibernationMode::on, "the last repeated hibernation mode did not win");
	for (const char *invalid : {"--guest-hibernation=", "--guest-hibernation=yes",
		     "--guest-hibernation=ON", "--guest-hibernation=off "}) {
		const char *argv[]{"uml-test", invalid};
		require(!uml::emulator::prepare_emulator_options(
			2, argv, "/tmp/rootfs.erofs").valid,
			"a malformed hibernation mode was accepted");
	}
}

void test_session_record_option()
{
	const char *absent[]{"uml-test"};
	require(uml::emulator::prepare_emulator_options(1, absent,
		"/tmp/rootfs.erofs").session_record_path.empty(),
		"a launch that names no record got one");
	const char *named[]{"uml-test", "--session-record=/tmp/end record",
		"ip=dhcp"};
	const auto options = uml::emulator::prepare_emulator_options(3, named,
		"/tmp/rootfs.erofs");
	require(options.valid &&
		options.session_record_path == "/tmp/end record" &&
		!contains(options, "--session-record=/tmp/end record") &&
		contains(options, "ip=dhcp"),
		"the session record was not consumed by the host");
	const char *empty[]{"uml-test", "--session-record="};
	require(!uml::emulator::prepare_emulator_options(2, empty,
		"/tmp/rootfs.erofs").valid, "an empty session record was accepted");
}

void test_x86_code_cache_options()
{
	const char *absent[]{"uml-test"};
	auto options = uml::emulator::prepare_emulator_options(1, absent,
		"/tmp/rootfs.erofs");
	require(options.x86_code_cache_path.empty() && options.x86_code_cache_key_fd == -1,
		"a launch that names no code cache got one");
	const char *named[]{"uml-test", "--x86-code-cache=/tmp/code cache",
		"--x86-code-cache-key-fd=7", "ip=dhcp"};
	options = uml::emulator::prepare_emulator_options(4, named,
		"/tmp/rootfs.erofs");
	require(options.valid && options.x86_code_cache_path == "/tmp/code cache" &&
		options.x86_code_cache_key_fd == 7 && !contains(options, named[1]) &&
		!contains(options, named[2]) && contains(options, "ip=dhcp"),
		"the code cache was not consumed by the host");
	for (const char *bad : {"--x86-code-cache=relative", "--x86-code-cache=",
		"--x86-code-cache-key-fd=2", "--x86-code-cache-key-fd=3x"}) {
		const char *arguments[]{"uml-test", "--x86-code-cache=/tmp/code",
			"--x86-code-cache-key-fd=3", bad};
		require(!uml::emulator::prepare_emulator_options(4, arguments,
			"/tmp/rootfs.erofs").valid, "a bad code cache option was accepted");
	}
	for (const char *alone : {"--x86-code-cache=/tmp/code", "--x86-code-cache-key-fd=3"}) {
		const char *arguments[]{"uml-test", alone};
		require(!uml::emulator::prepare_emulator_options(2, arguments,
			"/tmp/rootfs.erofs").valid,
			"a folder without a key, or a key without a folder, was accepted");
	}
}

void test_jit_tier_option()
{
	const char *absent[]{"uml-test"};
	require(uml::emulator::prepare_emulator_options(
		1, absent, "/tmp/rootfs.erofs").jit_tier_instructions == 0,
		"the JIT tier defaulted to something other than off");
	const char *tiered[]{"uml-test", "--jit-tier=200000000",
		"ip=dhcp"};
	auto options = uml::emulator::prepare_emulator_options(
		3, tiered, "/tmp/rootfs.erofs");
	require(options.valid && options.jit_tier_instructions == 200000000ULL &&
		!contains(options, tiered[1]) && contains(options, "ip=dhcp"),
		"the JIT tier was not consumed by the host");
	const char *zero[]{"uml-test", "--jit-tier=0"};
	options = uml::emulator::prepare_emulator_options(
		2, zero, "/tmp/rootfs.erofs");
	require(options.valid && options.jit_tier_instructions == 0,
		"a zero JIT tier was rejected");
	const char *repeated[]{"uml-test", "--jit-tier=5", "--jit-tier=7"};
	options = uml::emulator::prepare_emulator_options(
		3, repeated, "/tmp/rootfs.erofs");
	require(options.valid && options.jit_tier_instructions == 7,
		"the last repeated JIT tier did not win");
	for (const char *invalid : {"--jit-tier=", "--jit-tier=20M",
		"--jit-tier=-1", "--jit-tier=1 ", "--jit-tier=0x10",
		"--jit-tier=99999999999999999999"}) {
		const char *arguments[]{"uml-test", invalid};
		require(!uml::emulator::prepare_emulator_options(
			2, arguments, "/tmp/rootfs.erofs").valid,
			"a malformed JIT tier was accepted");
	}
}

void test_scalable_native_kernel_layout_geometry()
{
	constexpr std::uint64_t kib = 1024ULL;
	constexpr std::uint64_t mib = kib * 1024ULL;
	constexpr std::uint64_t gib = mib * 1024ULL;
	static_assert(DARWIN_UML_GUEST_ADDRESS_LIMIT == 128ULL * 1024ULL * gib);
	static_assert(DARWIN_UML_NATIVE_ADDRESS_START == 48ULL * gib);
	static_assert(DARWIN_UML_NATIVE_ADDRESS_END == 62ULL * gib);
	static_assert(DARWIN_UML_NATIVE_LINK_ADDRESS == 48ULL * gib);
	static_assert(DARWIN_UML_NATIVE_ADDRESS_CEILING == 62ULL * gib);
	static_assert(DARWIN_UML_MACOS_NATIVE_ADDRESS == 96ULL * 1024ULL * gib);
	static_assert(DARWIN_UML_NATIVE_AUXILIARY_MINIMUM == gib);
	static_assert(DARWIN_UML_NATIVE_AUXILIARY_MAXIMUM == 4ULL * gib);
	static_assert(DARWIN_UML_NATIVE_VHOST_USER_SHMEM_RESERVATION ==
		gib + 32ULL * kib);
	static_assert(DARWIN_UML_NATIVE_STUB_PAGES == 3);
	static_assert(DARWIN_UML_GUEST_PAGE_SIZE == 4ULL * kib);
	/* The kernel places its stub pages and the guarded shared-memory
	 * aperture above the RAM-scaled allowance, so the admitted window
	 * reserves the same span on top of it. */
	constexpr std::uint64_t product_reserved =
		DARWIN_UML_NATIVE_VHOST_USER_SHMEM_RESERVATION +
		DARWIN_UML_NATIVE_STUB_PAGES * DARWIN_UML_GUEST_PAGE_SIZE;
	using Device = uml::runtime::DeviceNativeKernelGeometry;
	/* Auxiliary tracks RAM one-for-one between the floor and the ceiling,
	 * because vmalloc must never be the binding constraint; its pages are
	 * already bounded by the guest page allocator. */
	const auto one_gib = Device::derive(gib);
	require(one_gib.valid &&
		one_gib.window_start ==
			62ULL * gib - 2ULL * gib - product_reserved &&
		one_gib.window_end == 62ULL * gib &&
		one_gib.load_bias == 12ULL * gib - product_reserved,
		"1 GiB RAM did not produce a 1 GiB auxiliary window");
	const auto two_gib = Device::derive(2ULL * gib);
	require(two_gib.valid &&
		two_gib.window_end - two_gib.window_start ==
			4ULL * gib + product_reserved,
		"2 GiB RAM did not track its auxiliary window one-for-one");
	const auto eight_gib = Device::derive(8ULL * gib);
	require(eight_gib.valid &&
		eight_gib.window_end - eight_gib.window_start ==
			12ULL * gib + product_reserved &&
		eight_gib.window_start == 50ULL * gib - product_reserved,
		"8 GiB RAM did not cap its auxiliary window at 4 GiB");
	const auto small = Device::derive(128ULL * mib);
	require(small.valid && small.window_end - small.window_start ==
		128ULL * mib + gib + product_reserved,
		"small guest did not retain the 1 GiB auxiliary floor");
	constexpr std::uint64_t envelope_fill =
		14ULL * gib - 4ULL * gib - product_reserved;
	const auto largest = Device::derive(envelope_fill);
	require(largest.valid &&
		largest.window_end - largest.window_start == 14ULL * gib &&
		largest.window_start == 48ULL * gib,
		"the largest guest did not exactly fill the signed envelope");
	require(!Device::derive(envelope_fill + 4ULL * kib).valid,
		"RAM and its capped auxiliary window exceeded the signed envelope");
	/* The most RAM an iOS device admits is the budget's named bound: one
	 * step more does not fit the envelope. */
	constexpr std::uint64_t device_maximum =
		std::uint64_t{uml::runtime::guest_memory::
				      device_window_guest_memory_maximum_mib} * mib;
	constexpr std::uint64_t step =
		std::uint64_t{uml::runtime::guest_memory::guest_memory_step_mib} *
		mib;
	require(Device::derive(device_maximum).valid &&
		!Device::derive(device_maximum + step).valid,
		"the budget's bound is not the largest RAM the device window admits");
	require(device_maximum <= envelope_fill &&
		device_maximum + step > envelope_fill,
		"the device bound is not the envelope's fill taken down to the steps");
	/* The budget keeps the window's arithmetic for the address space a process
	 * has (address_space_guest_memory_mib): it is the layout's, figure for
	 * figure and for every size a run starts. */
	namespace budget = uml::runtime::guest_memory;
	static_assert(budget::native_window_floor_bytes ==
		DARWIN_UML_NATIVE_LINK_ADDRESS);
	static_assert(budget::native_window_allowance_minimum_bytes ==
		DARWIN_UML_NATIVE_AUXILIARY_MINIMUM);
	static_assert(budget::native_window_allowance_maximum_bytes ==
		DARWIN_UML_NATIVE_AUXILIARY_MAXIMUM);
	static_assert(budget::native_window_fixed_bytes == product_reserved);
	for (std::uint64_t size = budget::guest_memory_minimum_mib;
	     size <= budget::device_window_guest_memory_maximum_mib;
	     size += budget::guest_memory_step_mib) {
		const auto window = Device::derive(size * mib);
		require(window.valid &&
			window.window_end - window.window_start ==
				budget::native_window_bytes(size * mib),
			"the budget's window length is not the layout's");
	}
	/* A macOS window sits in the 128 TiB range: the largest RAM any range
	 * holds fits there. */
	require(uml::runtime::MacosNativeKernelGeometry::derive_at(
			std::uint64_t{uml::runtime::guest_memory::
					      guest_memory_range_maximum_mib} * mib,
			96ULL * 1024ULL * gib).valid,
		"a macOS window does not admit the largest RAM of the range");
	const auto rounded = Device::derive(1);
	require(rounded.valid && rounded.window_end - rounded.window_start ==
		gib + 4ULL * kib + product_reserved,
		"native window did not page-round RAM or retain its floor");
	const auto both_rounded = Device::derive(gib + 1U);
	require(both_rounded.valid &&
		both_rounded.window_end - both_rounded.window_start ==
			2ULL * gib + 8ULL * kib + product_reserved,
		"the geometry did not independently round RAM and auxiliary space");
	const auto high = uml::runtime::MacosNativeKernelGeometry::derive_at(
		8ULL * gib, 96ULL * 1024ULL * gib);
	require(high.valid &&
		high.window_start == 96ULL * 1024ULL * gib &&
		high.window_end - high.window_start ==
			12ULL * gib + product_reserved &&
		high.load_bias == high.window_start - 48ULL * gib,
		"high native placement did not retain the scalable window");
	const auto placement = uml::runtime::native_kernel_placement(gib);
	const auto &product = placement.geometry;
#if DARWIN_UML_NATIVE_HIGH_PLACEMENT
	require(product.valid && !product.reserved &&
		placement.placement == uml::runtime::WindowPlacement::exact &&
		product.window_start == 96ULL * 1024ULL * gib &&
		product.window_end - product.window_start ==
			2ULL * gib + product_reserved &&
		product.load_bias == product.window_start - 48ULL * gib,
		"macOS did not select its high dynamic native window");
#else
	/* A physical device maps guest RAM over its window in place, so the
	 * window is always reserved: a failed reservation fails the run rather
	 * than fall back to the packed geometry. The host picks where it goes
	 * when it declines the packed address, as iOS 27 does. */
	require(product.valid && !product.reserved &&
		placement.placement == uml::runtime::WindowPlacement::anywhere &&
		product.window_end - product.window_start ==
			2ULL * gib + product_reserved &&
		product.load_bias ==
			product.window_start - DARWIN_UML_NATIVE_LINK_ADDRESS,
		"iOS did not derive its dynamic native window");
#endif
}

/* The process holds its native window as one reservation without a gap, for
 * as long as it lives. Darwin places its next unhinted allocation in a range
 * freed inside it, which the guest's next fixed mapping would then replace
 * without telling either owner. */
void test_process_native_window_is_one_reservation()
{
	constexpr std::uint64_t gib = 1024ULL * 1024ULL * 1024ULL;
	/* A macOS window at the start the test chose: the product's, or one a
	 * sanitizer leaves free. */
	constexpr std::uintptr_t start = uml::testing::native_test_window_start;
	using Macos = uml::runtime::MacosNativeKernelGeometry;
	const auto geometry = Macos::derive_at(2U * gib, start);
	require(geometry.valid, "the test window did not derive");
	const std::size_t length = geometry.window_end - geometry.window_start;
	require(uml::runtime::process_native_window().end == 0,
		"a window was reserved before the first guest asked for one");

	const auto window = uml::runtime::reserve_process_native_window(
		geometry, uml::runtime::WindowPlacement::exact);
	require(window.valid && window.reserved &&
		window.window_start == start &&
		window.window_end == start + length &&
		window.load_bias == start - DARWIN_UML_NATIVE_LINK_ADDRESS,
		"the native window was not reserved where the host offered it");
	/* The reservation is whole host pages. */
	const auto host_page = static_cast<std::uintptr_t>(getpagesize());
	const auto held = uml::runtime::process_native_window();
	require(held.begin == start && held.end >= start + length &&
		held.end - (start + length) < host_page,
		"the process does not report the window it holds");
	mach_vm_address_t cursor = window.window_start;
	while (cursor < window.window_end) {
		const auto query = uml::testing::query_vm_region(
			static_cast<std::uintptr_t>(cursor));
		require(query.status == KERN_SUCCESS &&
			query.region.start == cursor && query.region.size != 0,
			"the reserved native window has a gap");
		require(query.region.protection == VM_PROT_NONE,
			"the reserved native window is accessible");
		cursor = query.region.start + query.region.size;
	}

	/* A smaller guest takes the window it holds, a larger one extends it at
	 * the same address, and none of them gives anything back. */
	const auto again = uml::runtime::reserve_process_native_window(
		geometry, uml::runtime::WindowPlacement::exact);
	require(again.valid && again.window_start == start &&
		again.window_end == window.window_end,
		"a second guest did not get the window the process holds");
	const auto small = uml::runtime::reserve_process_native_window(
		Macos::derive_at(gib, start),
		uml::runtime::WindowPlacement::exact);
	require(small.valid && small.window_start == start &&
		small.window_end < window.window_end &&
		uml::runtime::process_native_window().end == held.end,
		"a smaller guest did not take part of the window");
	const auto larger_geometry = Macos::derive_at(4U * gib, start);
	const auto larger = uml::runtime::reserve_process_native_window(
		larger_geometry, uml::runtime::WindowPlacement::exact);
	require(larger.valid && larger.window_start == start &&
		larger.window_end == larger_geometry.window_end &&
		uml::runtime::process_native_window().begin == start &&
		uml::runtime::process_native_window().end >= larger.window_end &&
		uml::runtime::process_native_window().end - larger.window_end <
			host_page,
		"a larger guest did not extend the window in place");
	cursor = start;
	while (cursor < uml::runtime::process_native_window().end) {
		const auto query = uml::testing::query_vm_region(
			static_cast<std::uintptr_t>(cursor));
		require(query.status == KERN_SUCCESS &&
			query.region.start == cursor && query.region.size != 0 &&
			query.region.protection == VM_PROT_NONE,
			"the extended native window has a gap or is accessible");
		cursor = query.region.start + query.region.size;
	}
	require(!uml::runtime::reserve_native_kernel_window({}).valid,
		"an invalid geometry reserved a native window");
	require(!uml::runtime::reserve_process_native_window({},
			uml::runtime::WindowPlacement::exact).valid,
		"an invalid geometry took the process's window");
}

/* The check before the kernel starts maps the guest's RAM in the window as the
 * kernel does and gives it back: the window is whole and protectionless
 * afterwards, and a host that will not map the RAM is told so. */
void test_native_guest_memory_trial_leaves_the_window_whole()
{
	constexpr std::uint64_t gib = 1024ULL * 1024ULL * 1024ULL;
	constexpr std::uintptr_t start = uml::testing::native_test_window_start;
	using Macos = uml::runtime::MacosNativeKernelGeometry;
	const auto geometry = Macos::derive_at(2U * gib, start);
	require(geometry.valid, "the test window did not derive");
	const auto window = uml::runtime::reserve_process_native_window(
		geometry, uml::runtime::WindowPlacement::exact);
	require(window.valid && window.window_start == start,
		"the test window was not reserved");
	const auto whole = [&](const char *what) {
		mach_vm_address_t cursor = window.window_start;
		while (cursor < window.window_end) {
			const auto query = uml::testing::query_vm_region(
				static_cast<std::uintptr_t>(cursor));
			require(query.status == KERN_SUCCESS &&
				query.region.start == cursor &&
				query.region.size != 0 &&
				query.region.protection == VM_PROT_NONE, what);
			cursor = query.region.start + query.region.size;
		}
	};
	require(uml::runtime::native_guest_memory_mappable(window, 2U * gib),
		"a host that has the address space did not map a guest's RAM");
	whole("the trial left the window with a gap or an accessible range");
	require(uml::runtime::native_guest_memory_mappable(window, gib) &&
		uml::runtime::native_guest_memory_mappable(window, 512U << 20),
		"the trial refused a smaller guest in the same window");
	whole("the smaller trials left the window with a gap or an accessible "
		"range");

	/* RAM longer than the window, and nothing at all, have nothing to map. */
	require(!uml::runtime::native_guest_memory_mappable(window,
			window.window_end - window.window_start + 1U),
		"a guest larger than its window was mappable");
	require(!uml::runtime::native_guest_memory_mappable(window, 0),
		"a guest without RAM was mappable");
	require(!uml::runtime::native_guest_memory_mappable({}, gib),
		"an invalid layout was mappable");

	/* A window where the host has no address space maps nothing, and the
	 * trial leaves nothing behind there. */
	constexpr std::uintptr_t beyond = 1ULL << 48;
	const uml::runtime::NativeKernelLayout unreachable{
		.load_bias = beyond - DARWIN_UML_NATIVE_LINK_ADDRESS,
		.window_start = beyond,
		.window_end = beyond + 4U * gib,
		.valid = true,
		.reserved = true,
	};
	require(!uml::runtime::native_guest_memory_mappable(unreachable, 2U * gib),
		"a host without the address space mapped a guest's RAM");
	require(uml::testing::query_vm_region(beyond + gib).status !=
			KERN_SUCCESS,
		"the refused trial left a mapping behind");
}

/* A window the host places takes the host page at or below its geometry's
 * start, which on a device is only guest-page aligned: Darwin rounds a hint up
 * to the host page, so a hint of the start itself is never what it answers.
 * An exact window still takes that start or nothing. */
void test_placed_window_takes_the_host_page_at_its_start()
{
	constexpr std::uint64_t gib = 1024ULL * 1024ULL * 1024ULL;
	const auto host_page = static_cast<std::uintptr_t>(getpagesize());
	using Macos = uml::runtime::MacosNativeKernelGeometry;
	const auto packed = Macos::derive(gib);
	require(packed.valid, "the one-gibibyte window did not derive");
	const std::size_t length = packed.window_end - packed.window_start;
	const std::size_t reservation =
		(length + host_page - 1U) & ~(host_page - 1U);
	/* A span of the test band that is free now, whatever the tests above
	 * hold: found, then given back for the window to take. */
	const std::size_t span = reservation + host_page;
	const std::uintptr_t free_start =
		uml::testing::reserve_native_test_window(span);
	require(free_start != 0 && (free_start & (host_page - 1U)) == 0 &&
			uml::testing::release_native_test_window(free_start, span),
		"the test band has no free span for a placed window");
	const auto geometry =
		Macos::derive_at(gib, free_start + DARWIN_UML_GUEST_PAGE_SIZE);
	require(geometry.valid &&
			(geometry.window_start & (host_page - 1U)) != 0,
		"the guest-page aligned window did not derive");
	require(!uml::runtime::reserve_native_kernel_window(geometry,
			uml::runtime::WindowPlacement::exact).valid,
		"an exact window accepted a start off the host page");
	const std::uintptr_t expected = geometry.window_start & ~(host_page - 1U);
	const auto window = uml::runtime::reserve_native_kernel_window(geometry,
		uml::runtime::WindowPlacement::anywhere);
	require(window.valid && window.reserved &&
		window.window_start == expected &&
		window.window_end == expected + length &&
		window.load_bias == expected - DARWIN_UML_NATIVE_LINK_ADDRESS,
		"a placed window did not take the host page at its start");
	munmap(reinterpret_cast<void *>(window.window_start), reservation);
}

void test_guest_cpu_count_matches_kernel_policy()
{
	const auto online = sysconf(_SC_NPROCESSORS_ONLN);
	const auto expected_default = static_cast<unsigned>(std::clamp<long>(
		online > 0 ? online : 1, 1,
		static_cast<long>(
			uml::runtime::maximum_guest_cpu_count)));
	const char *defaults[]{"uml-test"};
	auto options = uml::emulator::prepare_emulator_options(
		1, defaults, "/tmp/rootfs.erofs");
	require(options.valid, "default CPU topology was rejected");
	require(options.guest_cpus == expected_default,
		"absent ncpus did not follow the kernel's online-CPU default");

	const char *explicit_count[]{"uml-test", "ncpus=10"};
	options = uml::emulator::prepare_emulator_options(
		2, explicit_count, "/tmp/rootfs.erofs");
	require(options.guest_cpus == 10,
		"ordinary ncpus value was not preserved");

	const char *clamped_high[]{"uml-test", "ncpus=1024"};
	options = uml::emulator::prepare_emulator_options(
		2, clamped_high, "/tmp/rootfs.erofs");
	require(options.guest_cpus ==
			uml::runtime::maximum_guest_cpu_count,
		"ncpus was not clamped to the kernel's CONFIG_NR_CPUS");

	const char *clamped_low[]{"uml-test", "ncpus=0"};
	options = uml::emulator::prepare_emulator_options(
		2, clamped_low, "/tmp/rootfs.erofs");
	require(options.guest_cpus == 1,
		"zero ncpus was not clamped like the kernel");
	const char *signed_counts[]{"uml-test", "ncpus=-2", "ncpus=+6"};
	options = uml::emulator::prepare_emulator_options(
		3, signed_counts, "/tmp/rootfs.erofs");
	require(options.guest_cpus == 6,
		"signed ncpus values did not follow kernel integer parsing");

	const char *malformed[]{"uml-test", "ncpus=10junk"};
	options = uml::emulator::prepare_emulator_options(
		2, malformed, "/tmp/rootfs.erofs");
	require(options.guest_cpus == expected_default,
		"malformed ncpus changed the kernel-compatible default");
	const char *terminal_newline[]{"uml-test", "ncpus=7\n"};
	options = uml::emulator::prepare_emulator_options(
		2, terminal_newline, "/tmp/rootfs.erofs");
	require(options.guest_cpus == 7,
		"terminal-newline ncpus did not match kstrtoint");
	const char *malformed_newline[]{"uml-test", "ncpus=7\n\n"};
	options = uml::emulator::prepare_emulator_options(
		2, malformed_newline, "/tmp/rootfs.erofs");
	require(options.guest_cpus == expected_default,
		"multiple terminal newlines were accepted");

	const char *repeated[]{"uml-test", "ncpus=4", "ncpus=bogus",
		"ncpus=7"};
	options = uml::emulator::prepare_emulator_options(
		4, repeated, "/tmp/rootfs.erofs");
	require(options.guest_cpus == 7,
		"later valid ncpus did not match kernel argument ordering");
}

/* A standalone launcher that is given no ncpus= states every physical core, at
 * most the eight the memory budget is measured for. The expected count comes
 * from the system itself, not from the platform function under test. */
void test_application_default_cpu_count_is_the_physical_cores_at_most_eight()
{
	int physical = 0;
	std::size_t size = sizeof(physical);
	require(sysctlbyname("hw.physicalcpu", &physical, &size, nullptr, 0) == 0 &&
			physical > 0,
		"the system did not report its physical cores");
	const unsigned expected = static_cast<unsigned>(std::clamp(physical, 1, 8));
	require(uml::emulator::default_application_guest_cpu_count() == expected,
		"the launcher default is not min(physical cores, 8)");

	/* An explicit count keeps the guest maximum, not the application limit,
	 * so a correctness boot at ten vCPUs is unchanged. */
	const char *ten[]{"uml-test", "ncpus=10"};
	require(uml::emulator::prepare_emulator_options(
			2, ten, "/tmp/rootfs.erofs").guest_cpus == 10,
		"an explicit ncpus=10 was limited to the application maximum");
	const char *twelve[]{"uml-test", "ncpus=12"};
	require(uml::emulator::prepare_emulator_options(
			2, twelve, "/tmp/rootfs.erofs").guest_cpus == 12,
		"an explicit ncpus=12 was limited to the application maximum");
}

/* A launcher sizes what depends on the vCPU count, such as the Android
 * timeout multiplier, from the count its boot ends with: the launcher's own
 * default when the command line states none, and the kernel's reading of
 * ncpus= when it does. */
void test_launch_guest_cpu_count_is_the_count_the_launch_boots_with()
{
	require(uml::emulator::launch_guest_cpu_count(
			{"uml-test", "mem=4G", "quiet"}) ==
			uml::emulator::default_application_guest_cpu_count(),
		"a launch with no ncpus= did not take the application default");
	require(uml::emulator::launch_guest_cpu_count(
			{"uml-test", "ncpus=4", "mem=4G"}) == 4,
		"an explicit ncpus=4 was not the launch count");
	require(uml::emulator::launch_guest_cpu_count(
			{"uml-test", "ncpus=4", "ncpus=bad"}) == 4,
		"a malformed later ncpus= replaced the valid one");
	require(uml::emulator::launch_guest_cpu_count(
			{"uml-test", "ncpus=bad"}) ==
			uml::runtime::default_guest_cpu_count(),
		"a malformed ncpus= did not leave the kernel default");
	require(uml::emulator::launch_guest_cpu_count(
			{"uml-test", "ncpus=100"}) ==
			uml::runtime::maximum_guest_cpu_count,
		"ncpus=100 was not clamped to the guest maximum");
	require(uml::emulator::launch_guest_cpu_count({}) ==
			uml::emulator::default_application_guest_cpu_count(),
		"an empty command line did not take the application default");
}

void test_invalid_and_informational_inputs()
{
	const char *invalid_engine[]{"--execution-engine=unknown"};
	require(!uml::emulator::prepare_emulator_options(
		1, invalid_engine, "/tmp/rootfs.erofs")
			.valid,
		"unknown execution engine was accepted");
	const char *missing_value[]{"--execution-engine"};
	require(!uml::emulator::prepare_emulator_options(
		1, missing_value, "/tmp/rootfs.erofs")
			.valid,
		"missing execution engine value was accepted");
	const char *removed_option[]{"--jit-gadget-fallback=off"};
	require(!uml::emulator::prepare_emulator_options(
		1, removed_option, "/tmp/rootfs.erofs")
			.valid,
		"removed fallback option was accepted");
	const char *help[]{"--help"};
	const auto informational = uml::emulator::prepare_emulator_options(
		1, help, {});
	require(informational.valid && informational.informational &&
		informational.arguments.size() == 1 &&
		informational.guest_memory_bytes == 64U * 1024U * 1024U,
		"informational invocation incorrectly required a rootfs");
	require(!uml::emulator::prepare_emulator_options(
			1, static_cast<const char *const *>(nullptr), {})
			.valid,
		"null argument vector was accepted");
	const char *placeholder[]{"unused"};
	require(!uml::emulator::prepare_emulator_options(
			std::numeric_limits<int>::max(), placeholder,
			"/tmp/rootfs.erofs").valid,
		"argument count that overflows the kernel-entry ABI was accepted");
}

} // namespace

/* A macOS run of the x86-64 JIT takes a device's cache budget by the rule the
 * application on that device follows: the named device's, else the stated
 * process limit's, else the default device's. */
void test_an_x86_64_jit_run_takes_a_devices_budget()
{
	namespace budget = uml::runtime::guest_memory;
	namespace x86_device = uml::runtime::x86_jit_device;
	constexpr std::size_t mib = 1024U * 1024U;
	const auto prepare = [](std::vector<std::string> arguments,
				 bool reproduces) {
		std::vector<const char *> pointers;
		for (const auto &argument : arguments)
			pointers.push_back(argument.c_str());
		return uml::emulator::prepare_emulator_options(
			static_cast<int>(pointers.size()), pointers.data(),
			"/tmp/rootfs.erofs", reproduces);
	};
	/* The device classes the memory table ships to, told as a limit. */
	struct Class {
		std::uint32_t limit_mib;
		unsigned vcpus;
		std::uint32_t guest_mib;
	};
	constexpr Class classes[] = {
		{2867, 6, 1536}, {4096, 6, 2560}, {4608, 6, 3072},
		{5632, 6, 3584}, {6144, 6, 4096}, {6144, 8, 4096},
		{8192, 6, 4096}, {8192, 8, 4096}, {12288, 8, 4096},
	};
	for (const auto &device : classes) {
		const auto limit = std::to_string(device.limit_mib);
		const auto options = prepare({"uml-test", "--execution-engine=jit",
			"--memory-limit=" + limit + "M",
			"ncpus=" + std::to_string(device.vcpus),
			"mem=" + std::to_string(device.guest_mib) + "M"}, true);
		require(options.valid && options.guest_cpus == device.vcpus &&
				options.jit_cache_budget ==
					budget::jit_cache_budget(device.guest_mib * mib,
						device.limit_mib * mib, device.vcpus, true),
			"a macOS run did not take the budget of the class of limit " +
				limit + " MiB");
	}
	/* Each named device and the default one, without a stated limit. */
	for (const auto &device : x86_device::devices) {
		const auto options = prepare({"uml-test", "--execution-engine=jit",
			"--jit-device=" + std::string{device.name},
			"ncpus=" + std::to_string(device.vcpus), "mem=4096M"}, true);
		require(options.valid && options.jit_device == &device &&
				options.jit_cache_budget ==
					budget::jit_cache_budget(4096 * mib,
						device.limit_mib * mib, device.vcpus, true),
			"a macOS run did not take the named device's budget");
		require(!starts_with_any(options, "--jit-device"),
			"the device option reached the kernel command line");
	}
	const auto unnamed = prepare({"uml-test", "--execution-engine=jit",
		"ncpus=6", "mem=4096M"}, true);
	require(unnamed.jit_device == nullptr &&
			unnamed.jit_cache_budget ==
				budget::jit_cache_budget(4096 * mib,
					x86_device::default_device.limit_mib * mib, 6, true),
		"a macOS run without a device did not take the default device's "
		"budget");
	/* A named device wins over a stated limit; a stated budget over both. */
	const auto named = prepare({"uml-test", "--execution-engine=jit",
		"--jit-device=ipad-mini-6", "--memory-limit=8192M", "ncpus=6",
		"mem=4096M"}, true);
	require(named.jit_cache_budget ==
			budget::jit_cache_budget(4096 * mib, 2867 * mib, 6, true),
		"a stated limit replaced the named device's");
	const auto stated = prepare({"uml-test", "--execution-engine=jit",
		"--jit-cache-budget=256M", "ncpus=6", "mem=4096M"}, true);
	require(stated.jit_cache_budget == 256 * mib,
		"the device replaced a stated budget");
	/* The gadget engine takes no device's JIT budget. */
	const auto gadgets = prepare({"uml-test", "--execution-engine=gadgets",
		"ncpus=6", "mem=4096M"}, true);
	require(gadgets.jit_cache_budget == 2048 * mib,
		"a gadget run took a device's JIT budget");
	require(!prepare({"uml-test", "--jit-device=ipad-mini-9"}, true).valid,
		"an unknown device was accepted");
	/* A launch without ncpus= takes the device's count, at most the
	 * host's. */
	const auto host = uml::emulator::default_application_guest_cpu_count();
	require(uml::emulator::launch_guest_cpu_count(
			{"--execution-engine=jit"}, true) ==
				std::min(x86_device::default_device.vcpus, host) &&
			uml::emulator::launch_guest_cpu_count(
				{"--execution-engine", "jit",
					"--jit-device=ipad-mini-6"},
				true) == std::min(6U, host) &&
			uml::emulator::launch_guest_cpu_count({"ncpus=2",
				"--execution-engine=jit"}, true) == 2 &&
			uml::emulator::launch_guest_cpu_count(
				{"--execution-engine=gadgets"}, true) == host &&
			uml::emulator::launch_guest_cpu_count(
				{"--execution-engine=jit"}, false) == host,
		"the launch vCPU count did not follow the device");
}

int main()
{
	try {
		/* The default budgets below are those of a launch that states
		 * no process limit, whatever the caller's environment says. */
		::unsetenv(uml::platform::memory_limit_variable);
		test_defaults_and_engine_selection();
		test_explicit_defaults_are_preserved();
		test_every_guest_writes_its_dirty_pages_back_soon();
		test_the_callers_kernel_words_decide_the_write_back_defaults();
		test_the_argument_count_guard_covers_every_appended_argument();
		test_x86_64_kernel_memory_accounting_policy();
		test_guest_memory_budget_matches_kernel_memparse();
		test_gadget_cache_budget_option();
		test_aot_option();
		test_aot_release_option();
		test_memory_limit_option();
		test_default_jit_cache_budget_follows_the_memory_limit();
		test_an_x86_64_jit_run_takes_a_devices_budget();
		test_jit_tier_option();
		test_guest_hibernation_option();
		test_session_record_option();
		test_x86_code_cache_options();
		test_scalable_native_kernel_layout_geometry();
		test_process_native_window_is_one_reservation();
		test_native_guest_memory_trial_leaves_the_window_whole();
		test_placed_window_takes_the_host_page_at_its_start();
		test_guest_cpu_count_matches_kernel_policy();
		test_application_default_cpu_count_is_the_physical_cores_at_most_eight();
		test_launch_guest_cpu_count_is_the_count_the_launch_boots_with();
		test_invalid_and_informational_inputs();
		return EXIT_SUCCESS;
	} catch (const std::exception &error) {
		return std::fprintf(stderr, "emulator options test failed: %s\n",
			error.what()), EXIT_FAILURE;
	}
}
