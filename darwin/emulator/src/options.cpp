/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "options.hpp"
#include "guest_memory_argument.hpp"
#include "platform/host_environment.hpp"
#include "platform/host_topology.hpp"
#include "runtime/guest_memory_budget.hpp"
#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstdint>
#include <limits>
#include <optional>
#include <string_view>
#include <utility>

#include "guest_console.hpp"
#include "guest_writeback.hpp"
#include "ubd_path.hpp"

namespace uml::emulator {

constexpr std::string_view jit_cache_budget_prefix{"--jit-cache-budget="};
constexpr std::string_view jit_executor_cache_budget_prefix{
	"--jit-executor-cache-budget="};
constexpr std::string_view jit_tier_prefix{"--jit-tier="};
constexpr std::string_view gadget_cache_budget_prefix{
	"--gadget-cache-budget="};
constexpr std::string_view guest_hibernation_prefix{"--guest-hibernation="};
constexpr std::string_view memory_limit_prefix{"--memory-limit="};
constexpr std::string_view session_record_prefix{"--session-record="};
constexpr std::string_view x86_code_cache_prefix{"--x86-code-cache="};
constexpr std::string_view x86_code_cache_key_prefix{"--x86-code-cache-key-fd="};
constexpr std::string_view jit_device_prefix{"--jit-device="};
constexpr std::string_view execution_engine_prefix{"--execution-engine="};
namespace {

[[nodiscard]] bool has_argument(
	const std::vector<std::string> &arguments, std::string_view value)
{
	return std::ranges::any_of(arguments, [&](const auto &argument) {
		return argument == value;
	});
}

[[nodiscard]] bool has_prefix(
	const std::vector<std::string> &arguments, std::string_view prefix)
{
	return std::ranges::any_of(arguments, [&](const auto &argument) {
		return argument.starts_with(prefix);
	});
}

/* The descriptor a key option names, above the standard streams, or -1. */
[[nodiscard]] int key_descriptor(std::string_view argument) noexcept
{
	const auto text = argument.substr(x86_code_cache_key_prefix.size());
	const auto *end = text.data() + text.size();
	int result{-1};
	const auto parsed = std::from_chars(text.data(), end, result);
	return parsed.ec == std::errc{} && parsed.ptr == end && result >= 3 ?
		result : -1;
}

/* What the kernel will make of the command line these arguments become. UML
 * joins them with single spaces, and the kernel reads that line in words
 * (next_arg in kernel/params.c): a word ends at a space outside double
 * quotes, a leading quote opens a quoted word, and a word that is exactly
 * `--` ends the kernel's own arguments, the rest being init's. An argument
 * may therefore hold several words, a word may span arguments, and the words
 * after `--` are not the kernel's. The first argument is the program name. */
struct KernelCommandLine final {
	/* The names of the kernel's words, quotes removed, each with `/`
	 * written as `.` since a sysctl is named with either. */
	std::vector<std::string> names;
	/* The argument the standalone `--` word starts in, when there is one. */
	std::optional<std::size_t> separator;
};

[[nodiscard]] KernelCommandLine read_kernel_command_line(
	const std::vector<std::string> &arguments)
{
	KernelCommandLine kernel;
	std::string line;
	std::vector<std::size_t> starts;
	for (std::size_t index = 1; index < arguments.size(); ++index) {
		if (index != 1)
			line.push_back(' ');
		starts.push_back(line.size());
		line += arguments[index];
	}
	const auto is_space = [](char character) {
		return std::isspace(static_cast<unsigned char>(character)) != 0;
	};
	std::size_t at = 0;
	while (at < line.size()) {
		if (is_space(line[at])) {
			++at;
			continue;
		}
		const std::size_t word = at;
		bool in_quote = false;
		bool quoted = false;
		if (line[at] == '"') {
			++at;
			in_quote = true;
			quoted = true;
		}
		const std::size_t begin = at;
		std::size_t equals = std::string::npos;
		for (; at < line.size(); ++at) {
			if (is_space(line[at]) && !in_quote)
				break;
			if (equals == std::string::npos && at != begin &&
			    line[at] == '=')
				equals = at;
			if (line[at] == '"')
				in_quote = !in_quote;
		}
		std::size_t end = equals == std::string::npos ? at : equals;
		if (equals == std::string::npos && quoted && end > begin &&
		    line[end - 1] == '"')
			--end;
		std::string name = line.substr(begin, end - begin);
		if (equals == std::string::npos && name == "--") {
			const auto element = std::upper_bound(
				starts.begin(), starts.end(), word) - starts.begin();
			kernel.separator = static_cast<std::size_t>(element);
			return kernel;
		}
		std::ranges::replace(name, '/', '.');
		kernel.names.push_back(std::move(name));
	}
	return kernel;
}

/* The guest's own memory size and CPU count, read from the kernel arguments
 * the host is about to pass it. Both keep their kernel meaning; the host only
 * reads them to decide how much it may spend on translated-code caches.
 */
[[nodiscard]] unsigned memory_digit(char character) noexcept
{
	if (character >= '0' && character <= '9')
		return static_cast<unsigned>(character - '0');
	if (character >= 'a' && character <= 'f')
		return static_cast<unsigned>(character - 'a') + 10U;
	if (character >= 'A' && character <= 'F')
		return static_cast<unsigned>(character - 'A') + 10U;
	return 16U;
}

/* Linux memparse() uses simple_strtoull(..., base 0), then applies one
 * case-insensitive K/M/G/T/P/E suffix and leaves any following text to its
 * caller. UML's mem= setup ignores that end pointer, so the host must do the
 * same when deriving the budget: base prefixes, unsigned wrap, suffixes and
 * trailing text are all guest-visible kernel behavior here.
 */
[[nodiscard]] std::size_t parse_guest_memory_quantity(
	std::string_view text) noexcept
{
	if (text.empty())
		return 0;
	unsigned base = 10;
	std::size_t cursor = 0;
	if (text.front() == '0') {
		base = 8;
		if (text.size() >= 3 && (text[1] == 'x' || text[1] == 'X') &&
		    memory_digit(text[2]) < 16U) {
			base = 16;
			cursor = 2;
		}
	}
	std::uint64_t value = 0;
	while (cursor < text.size()) {
		const auto digit = memory_digit(text[cursor]);
		if (digit >= base)
			break;
		value = value * base + digit;
		++cursor;
	}
	unsigned shifts = 0;
	if (cursor < text.size()) {
		switch (text[cursor]) {
		case 'K': case 'k': shifts = 1; break;
		case 'M': case 'm': shifts = 2; break;
		case 'G': case 'g': shifts = 3; break;
		case 'T': case 't': shifts = 4; break;
		case 'P': case 'p': shifts = 5; break;
		case 'E': case 'e': shifts = 6; break;
		default: break;
		}
	}
	while (shifts-- != 0)
		value <<= 10U;
	return static_cast<std::size_t>(value);
}

[[nodiscard]] bool parse_guest_hibernation(std::string_view text,
	::uml::runtime::HibernationMode &mode) noexcept
{
	using ::uml::runtime::HibernationMode;
	if (text == "auto")
		mode = HibernationMode::automatic;
	else if (text == "off")
		mode = HibernationMode::off;
	else if (text == "on")
		mode = HibernationMode::on;
	else
		return false;
	return true;
}

[[nodiscard]] std::optional<int> parse_guest_cpu_count(
	std::string_view text) noexcept
{
	/* kstrtoint() accepts one terminal newline and rejects every other
	 * trailing byte. Kernel command-line arguments do not ordinarily carry
	 * one, but matching it here keeps the cache-budget divisor exact for
	 * embedding callers too.
	 */
	if (!text.empty() && text.back() == '\n')
		text.remove_suffix(1);
	if (text.empty())
		return std::nullopt;
	if (text.front() == '+') {
		text.remove_prefix(1);
		if (text.empty() || text.front() == '+' || text.front() == '-')
			return std::nullopt;
	}
	int parsed = 0;
	const auto result = std::from_chars(
		text.data(), text.data() + text.size(), parsed, 10);
	if (result.ec != std::errc{} ||
	    result.ptr != text.data() + text.size())
		return std::nullopt;
	return parsed;
}

[[nodiscard]] unsigned guest_cpu_count(
	const std::vector<std::string> &arguments) noexcept
{
	std::optional<unsigned> explicit_count;
	for (const auto &argument : arguments) {
		constexpr std::string_view prefix{"ncpus="};
		if (!argument.starts_with(prefix))
			continue;
		const auto parsed = parse_guest_cpu_count(
			std::string_view{argument}.substr(prefix.size()));
		/* The kernel consumes a malformed value but leaves the preceding
		 * valid value (or its automatic default) unchanged.
		 */
		if (!parsed)
			continue;
		explicit_count = static_cast<unsigned>(std::clamp(
			*parsed, 1,
			static_cast<int>(
				::uml::runtime::maximum_guest_cpu_count)));
	}
	return explicit_count ? *explicit_count :
		::uml::runtime::default_guest_cpu_count();
}

[[nodiscard]] bool informational(
	const std::vector<std::string> &arguments)
{
	return has_argument(arguments, "--help") ||
		has_argument(arguments, "--version") ||
		has_argument(arguments, "--showconfig");
}

[[nodiscard]] bool parse_execution_engine(
	std::string_view value, ::uml::runtime::ExecutionEngine &engine)
{
	if (value == "auto")
		engine = ::uml::runtime::ExecutionEngine::automatic;
	else if (value == "jit")
		engine = ::uml::runtime::ExecutionEngine::jit;
	else if (value == "gadgets")
		engine = ::uml::runtime::ExecutionEngine::gadgets;
	else
		return false;
	return true;
}

[[nodiscard]] bool parse_aot_selection(
	std::string_view value, ::uml::runtime::AotSelection &selection)
{
	if (value == "auto")
		selection = ::uml::runtime::AotSelection::automatic;
	else if (value == "on")
		selection = ::uml::runtime::AotSelection::on;
	else if (value == "off")
		selection = ::uml::runtime::AotSelection::off;
	else
		return false;
	return true;
}

[[nodiscard]] bool parse_sha256(std::string_view text,
	std::array<std::uint8_t, 32> &digest)
{
	if (text.size() != 2 * digest.size())
		return false;
	for (std::size_t index = 0; index < digest.size(); ++index) {
		std::uint8_t byte = 0;
		for (std::size_t half = 0; half < 2; ++half) {
			const char character = text[2 * index + half];
			unsigned nibble;
			if (character >= '0' && character <= '9')
				nibble = static_cast<unsigned>(character - '0');
			else if (character >= 'a' && character <= 'f')
				nibble = static_cast<unsigned>(character - 'a') + 10U;
			else
				return false;
			byte = static_cast<std::uint8_t>(byte << 4U | nibble);
		}
		digest[index] = byte;
	}
	return true;
}

/* "ID,MANIFEST,SYSTEM[,AS_BUILT]": the ID is what the release's manifest
 * names, at most 64 characters with no comma, and each digest 64 lowercase
 * hex digits. */
[[nodiscard]] bool parse_aot_release(std::string_view value,
	EmulatorOptions &prepared)
{
	const auto first = value.find(',');
	if (first == std::string_view::npos || first == 0 || first > 64)
		return false;
	const auto second = value.find(',', first + 1);
	if (second == std::string_view::npos)
		return false;
	const auto third = value.find(',', second + 1);
	const auto system_end =
		third == std::string_view::npos ? value.size() : third;
	if (!parse_sha256(value.substr(first + 1, second - first - 1),
		    prepared.aot_manifest_sha256) ||
	    !parse_sha256(value.substr(second + 1, system_end - second - 1),
		    prepared.aot_system_sha256))
		return false;
	if (third != std::string_view::npos) {
		if (!parse_sha256(value.substr(third + 1),
			    prepared.aot_as_built_manifest_sha256))
			return false;
		prepared.aot_as_built_stated = true;
	}
	prepared.aot_release_id = std::string{value.substr(0, first)};
	prepared.aot_release_stated = true;
	return true;
}

} // namespace

std::string aot_release_argument(std::string_view id,
	std::string_view manifest_sha256, std::string_view system_sha256,
	std::string_view as_built_sha256)
{
	EmulatorOptions probe;
	std::string argument{aot_release_prefix};
	argument.append(id).append(",").append(manifest_sha256).append(",")
		.append(system_sha256);
	if (!as_built_sha256.empty())
		argument.append(",").append(as_built_sha256);
	if (!parse_aot_release(
		    std::string_view{argument}.substr(aot_release_prefix.size()),
		    probe))
		return {};
	return argument;
}

unsigned configured_guest_cpu_count(
	const std::vector<std::string> &arguments) noexcept
{
	return guest_cpu_count(arguments);
}

unsigned default_application_guest_cpu_count() noexcept
{
	return ::uml::runtime::guest_memory::application_vcpu_limit(
		::uml::platform::physical_processor_count());
}

unsigned launch_guest_cpu_count(
	const std::vector<std::string> &arguments,
	bool reproduces_a_device) noexcept
{
	for (const auto &argument : arguments)
		if (argument.starts_with("ncpus="))
			return guest_cpu_count(arguments);
	const auto host = default_application_guest_cpu_count();
	if (!reproduces_a_device)
		return host;
	/* The engine and the device the last statement of each names; the
	 * x86-64 product's engine is the gadgets unless stated. */
	std::string_view engine;
	const auto *device = &::uml::runtime::x86_jit_device::default_device;
	for (std::size_t index = 0; index < arguments.size(); ++index) {
		const std::string_view argument{arguments[index]};
		if (argument.starts_with(execution_engine_prefix))
			engine = argument.substr(execution_engine_prefix.size());
		else if (argument == "--execution-engine" &&
			 index + 1 < arguments.size())
			engine = arguments[++index];
		else if (argument.starts_with(jit_device_prefix))
			if (const auto *named = ::uml::runtime::x86_jit_device::find(
				    argument.substr(jit_device_prefix.size())))
				device = named;
	}
	return engine == "jit" ? std::min(device->vcpus, host) : host;
}

std::size_t configured_guest_memory_bytes(
	const std::vector<std::string> &arguments)
{
	std::size_t bytes = 0;
	for (const auto &argument : arguments)
		if (argument.starts_with("mem="))
			bytes = parse_guest_memory_quantity(
				std::string_view{argument}.substr(4));
	return bytes;
}

int maximum_appended_arguments() noexcept
{
	/* ubd0c, root, rootfstype, two consoles, mem, umid, uml_dir and, on the
	 * macOS x86-64 slice, cgroup.memory, plus the write-back policy's. */
	constexpr int fixed = 9;
	return fixed +
		static_cast<int>(::uml::block::guest_writeback_arguments.size());
}

bool argument_count_fits(int argc) noexcept
{
	return argc >= 0 &&
		argc <= std::numeric_limits<int>::max() - maximum_appended_arguments();
}

EmulatorOptions prepare_emulator_options(
	int argc, const char *const argv[], std::string_view rootfs,
	bool reproduces_a_device)
{
	EmulatorOptions prepared;
	/* Keep the final argc representable by the fixed-width kernel entry ABI
	 * before allocating or inspecting a caller-supplied vector. */
	if (!argument_count_fits(argc) || (argc != 0 && argv == nullptr)) {
		prepared.valid = false;
		return prepared;
	}
	prepared.arguments.reserve(static_cast<std::size_t>(argc) +
		static_cast<std::size_t>(maximum_appended_arguments()));
	for (int index = 0; index < argc; ++index) {
		if (argv[index] == nullptr) {
			prepared.valid = false;
			return prepared;
		}
		const std::string_view argument{argv[index]};
		constexpr std::string_view prefix{"--execution-engine="};
		if (argument.starts_with(prefix)) {
			if (!parse_execution_engine(
					argument.substr(prefix.size()), prepared.engine)) {
				prepared.valid = false;
				return prepared;
			}
			continue;
		}
		if (argument == "--execution-engine") {
			if (++index >= argc || argv[index] == nullptr ||
				!parse_execution_engine(argv[index], prepared.engine)) {
				prepared.valid = false;
				return prepared;
			}
			continue;
		}
		if (argument == "--aot") {
			prepared.aot = ::uml::runtime::AotSelection::on;
			continue;
		}
		if (argument.starts_with("--aot=")) {
			if (!parse_aot_selection(
					argument.substr(6), prepared.aot)) {
				prepared.valid = false;
				return prepared;
			}
			continue;
		}
		if (argument.starts_with(aot_release_prefix)) {
			if (prepared.aot_release_stated ||
			    !parse_aot_release(
				    argument.substr(aot_release_prefix.size()), prepared)) {
				prepared.valid = false;
				return prepared;
			}
			continue;
		}
		if (argument == "--guest-top-byte-ignore") {
			prepared.top_byte_ignore = true;
			continue;
		}
		if (argument == "--guest-no-top-byte-ignore") {
			prepared.top_byte_ignore = false;
			continue;
		}
		if (argument.starts_with("--jit-gadget-fallback")) {
			prepared.valid = false;
			return prepared;
		}
		if (argument.starts_with(jit_cache_budget_prefix)) {
			/* Host-only, so it is consumed rather than handed to the
			 * guest kernel.
			 */
			const std::string quantity{argument.substr(
				jit_cache_budget_prefix.size())};
			prepared.jit_cache_budget =
				::uml::runtime::parse_translation_cache_quantity(
					quantity.c_str());
			if (prepared.jit_cache_budget == 0) {
				prepared.valid = false;
				return prepared;
			}
			continue;
		}
		if (argument.starts_with(gadget_cache_budget_prefix)) {
			const std::string quantity{argument.substr(
				gadget_cache_budget_prefix.size())};
			prepared.gadget_cache_budget =
				::uml::runtime::parse_translation_cache_quantity(
					quantity.c_str());
			if (prepared.gadget_cache_budget == 0) {
				prepared.valid = false;
				return prepared;
			}
			continue;
		}
		if (argument.starts_with(jit_device_prefix)) {
			prepared.jit_device = ::uml::runtime::x86_jit_device::find(
				argument.substr(jit_device_prefix.size()));
			if (prepared.jit_device == nullptr) {
				prepared.valid = false;
				return prepared;
			}
			continue;
		}
		if (argument.starts_with(memory_limit_prefix)) {
			const std::string quantity{argument.substr(
				memory_limit_prefix.size())};
			prepared.memory_limit_bytes =
				::uml::runtime::parse_translation_cache_quantity(
					quantity.c_str());
			if (prepared.memory_limit_bytes == 0) {
				prepared.valid = false;
				return prepared;
			}
			continue;
		}
		if (argument.starts_with(session_record_prefix)) {
			prepared.session_record_path =
				argument.substr(session_record_prefix.size());
			if (prepared.session_record_path.empty()) {
				prepared.valid = false;
				return prepared;
			}
			continue;
		}
		if (argument.starts_with(x86_code_cache_prefix)) {
			prepared.x86_code_cache_path =
				argument.substr(x86_code_cache_prefix.size());
			if (!prepared.x86_code_cache_path.starts_with('/')) {
				prepared.valid = false;
				return prepared;
			}
			continue;
		}
		if (argument.starts_with(x86_code_cache_key_prefix)) {
			prepared.x86_code_cache_key_fd =
				key_descriptor(std::string_view{argument});
			if (prepared.x86_code_cache_key_fd < 0) {
				prepared.valid = false;
				return prepared;
			}
			continue;
		}
		if (argument.starts_with(guest_hibernation_prefix)) {
			if (!parse_guest_hibernation(
					argument.substr(guest_hibernation_prefix.size()),
					prepared.guest_hibernation)) {
				prepared.valid = false;
				return prepared;
			}
			continue;
		}
		if (argument.starts_with(jit_tier_prefix)) {
			/* A plain count of instructions; zero keeps the JIT on from
			 * the first. */
			const auto count = argument.substr(jit_tier_prefix.size());
			const auto *end = count.data() + count.size();
			const auto parsed = std::from_chars(count.data(), end,
				prepared.jit_tier_instructions);
			if (count.empty() || parsed.ec != std::errc{} ||
			    parsed.ptr != end) {
				prepared.valid = false;
				return prepared;
			}
			continue;
		}
		if (argument.starts_with(jit_executor_cache_budget_prefix)) {
			const std::string quantity{argument.substr(
				jit_executor_cache_budget_prefix.size())};
			prepared.jit_executor_cache_budget =
				::uml::runtime::parse_translation_cache_quantity(
					quantity.c_str());
			if (prepared.jit_executor_cache_budget == 0 ||
			    prepared.jit_executor_cache_budget >
				    maximum_jit_executor_cache_budget) {
				prepared.valid = false;
				return prepared;
			}
			continue;
		}
		prepared.arguments.emplace_back(argument);
	}
	if (prepared.x86_code_cache_path.empty() != (prepared.x86_code_cache_key_fd < 0)) {
		prepared.valid = false;
		return prepared;
	}
	if (prepared.arguments.empty())
		prepared.arguments.emplace_back("uml-darwin");
	if (informational(prepared.arguments)) {
		prepared.guest_memory_bytes = has_prefix(prepared.arguments, "mem=") ?
			configured_guest_memory_bytes(prepared.arguments) :
			64U * 1024U * 1024U;
		prepared.informational = true;
		return prepared;
	}
	// The unified rootfs is a raw EROFS image. The UBD `c` flag suppresses its
	// host-file lock so parallel guests can share the image; EROFS supplies the
	// read-only filesystem contract.
	if (!has_prefix(prepared.arguments, "ubd0")) {
		if (!::uml::block::usable_ubd_path(rootfs)) {
			prepared.valid = false;
			return prepared;
		}
		prepared.arguments.emplace_back("ubd0c=" + std::string(rootfs));
	}
	if (!has_prefix(prepared.arguments, "root="))
		prepared.arguments.emplace_back("root=/dev/ubda");
	if (!has_prefix(prepared.arguments, "rootfstype="))
		prepared.arguments.emplace_back("rootfstype=erofs");
	if (!has_prefix(prepared.arguments, "console=")) {
		prepared.arguments.emplace_back("console=tty0");
		prepared.arguments.emplace_back("console=ttyS0");
	}
	if (!has_prefix(prepared.arguments, "mem="))
		prepared.arguments.emplace_back("mem=256M");
	// Place the guest's management console where the host looks for it.
	for (auto &argument :
	     ::uml::device::guest_management_console_arguments()) {
		const auto name = argument.substr(0, argument.find('=') + 1U);
		if (has_prefix(prepared.arguments, name))
			continue;
		if (name == "uml_dir=")
			prepared.host_console_directory = true;
		prepared.arguments.push_back(std::move(argument));
	}
	// Every guest writes its dirty pages back soon, since an abrupt end of the
	// application loses what is still in the page cache (guest_writeback.hpp).
	// A caller names a key in the kernel's words, not in whole arguments, and
	// the default goes among the kernel's own words, ahead of a `--`.
	for (const auto &argument : ::uml::block::guest_writeback_arguments) {
		std::string name{argument.key.substr(0, argument.key.size() - 1U)};
		std::ranges::replace(name, '/', '.');
		const auto kernel = read_kernel_command_line(prepared.arguments);
		if (std::ranges::find(kernel.names, name) != kernel.names.end())
			continue;
		const auto place = kernel.separator.value_or(prepared.arguments.size());
		prepared.arguments.insert(
			prepared.arguments.begin() + static_cast<std::ptrdiff_t>(place),
			std::string{argument.key} + std::string{argument.value});
	}
#if DARWIN_UML_X86_64_USERSPACE_ONLY
	/* The compatibility slice does not support object-cgroup charging of
	 * kernel allocations. Keep ordinary userspace memory accounting enabled,
	 * and let an explicit kernel command-line policy take precedence. */
	if (!has_prefix(prepared.arguments, "cgroup.memory="))
		prepared.arguments.emplace_back("cgroup.memory=nokmem");
#endif
	prepared.guest_cpus = guest_cpu_count(prepared.arguments);
	prepared.guest_memory_bytes =
		configured_guest_memory_bytes(prepared.arguments);
	if (prepared.jit_cache_budget == 0) {
		/* Under a process limit (--memory-limit=, the variable or the
		 * host's own) the JIT's cache is the gadget cache's budget, the
		 * one the GPU budget counts and the iOS runtime passes
		 * (runtime::jit_cache_budget_for), and the x86-64 runtime's own
		 * step above it. The limit is read as the run will see it: the
		 * run publishes the option after this. */
		const auto limit = static_cast<std::size_t>(
			::uml::platform::prospective_process_memory_limit_bytes(
				prepared.memory_limit_bytes));
		if (prepared.jit_device != nullptr ||
		    (reproduces_a_device &&
			    prepared.engine == ::uml::runtime::ExecutionEngine::jit)) {
			prepared.jit_cache_budget =
				::uml::runtime::x86_jit_device::cache_budget(
					prepared.guest_memory_bytes,
					prepared.jit_device, limit,
					prepared.guest_cpus);
		} else {
			prepared.jit_cache_budget = limit == 0 ?
				prepared.guest_memory_bytes / 2U :
				::uml::runtime::guest_memory::jit_cache_budget(
					prepared.guest_memory_bytes, limit,
					prepared.guest_cpus,
					DARWIN_UML_X86_64_USERSPACE_ONLY != 0 &&
						DARWIN_UML_X86_64_JIT != 0);
		}
	}
	return prepared;
}

int x86_code_cache_key_descriptor(int argc, const char *const argv[]) noexcept
{
	int result{-1};
	for (int index = 0; index < argc; ++index) {
		const std::string_view argument{
			argv[index] == nullptr ? "" : argv[index]};
		if (argument.starts_with(x86_code_cache_key_prefix))
			result = key_descriptor(argument);
	}
	return result;
}

} // namespace uml::emulator
