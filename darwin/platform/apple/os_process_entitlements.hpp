// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "os_address_space.hpp"
#include "os_memory_limit.hpp"

#include <CoreFoundation/CoreFoundation.h>
#include <dlfcn.h>
#include <sys/sysctl.h>
#include <sys/types.h>
#include <unistd.h>

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <string>
#include <vector>

/* The code-signing query of this process: the one way to read what the kernel
 * validated of its entitlements. */
extern "C" int csops(pid_t pid, unsigned int operation, void *buffer,
	std::size_t size);

namespace uml::platform {

/* Whether an iOS application's signing gave it the two capabilities that let it
 * hold a virtual machine's memory: Increased Memory Limit (a higher jetsam
 * limit, which also gives the process the large address space on a device
 * where it takes effect) and Extended Virtual Addressing (a larger address
 * space). The measurements the system makes of the process are the truth; the
 * signed entitlement is read to explain them. A capability is `missing` only
 * where a rule below says so, and `unknown` wherever the readings leave
 * doubt. */
enum class EntitlementStatus : std::uint8_t {
	/* The process is not an iOS application on a device, or the capability
	 * changes nothing here: Increased Memory Limit on a device of 4 GiB or
	 * less, Extended Virtual Addressing where the address space is limited but
	 * holds a guest. */
	not_applicable = 0,
	present = 1,
	missing = 2,
	unknown = 3,
};

/* What the code-signing query says of one entitlement key. */
enum class EntitlementKeyRead : std::uint8_t {
	unreadable = 0,
	absent = 1,
	present = 2,
};

enum class EntitlementPlatform : std::uint8_t {
	ios_device = 0,
	ios_simulator = 1,
	macos = 2,
	ios_app_on_mac = 3,
};

inline constexpr const char *increased_memory_limit_key =
	"com.apple.developer.kernel.increased-memory-limit";
inline constexpr const char *extended_virtual_addressing_key =
	"com.apple.developer.kernel.extended-virtual-addressing";

/* A device with this much memory or less gets no higher limit from Increased
 * Memory Limit (measured: the same limit with and without it), so the
 * capability is of no account there. */
inline constexpr std::uint64_t no_increase_physical_memory_bytes =
	std::uint64_t{4} << 30;

/* An application whose limit is this share of the device's memory or more has
 * what the capability gives, whatever its signing says. */
inline constexpr std::uint64_t ample_memory_limit_percent = 75;

struct EntitlementKeyReads final {
	EntitlementKeyRead increased_memory_limit = EntitlementKeyRead::unreadable;
	EntitlementKeyRead extended_virtual_addressing =
		EntitlementKeyRead::unreadable;
};

/* Every reading the decision takes. Zero is "the system did not say". */
struct ProcessEntitlementInputs final {
	EntitlementPlatform platform = EntitlementPlatform::macos;
	/* hw.memsize. */
	std::uint64_t physical_memory_bytes = 0;
	/* The footprint plus what the system lets it grow by (os_memory_limit.hpp). */
	std::uint64_t memory_limit_bytes = 0;
	/* task_vm_info's highest address the process may map. */
	std::uint64_t max_address = 0;
	/* The widest run of address space free above where a native window may
	 * begin: measured only where the address space is limited. */
	std::optional<std::uint64_t> largest_free_va_bytes{};
	/* The largest guest RAM, in MiB, whose window that run holds
	 * (runtime/guest_memory_budget.hpp: address_space_guest_memory_mib); zero
	 * where it holds not even the smallest guest. Measured where
	 * `largest_free_va_bytes` is. */
	std::optional<std::uint32_t> address_space_guest_mib{};
	EntitlementKeyReads keys{};
};

struct ProcessEntitlementResult final {
	EntitlementStatus increased_memory_limit = EntitlementStatus::not_applicable;
	EntitlementStatus extended_virtual_addressing =
		EntitlementStatus::not_applicable;

	[[nodiscard]] constexpr bool any_missing() const noexcept
	{
		return increased_memory_limit == EntitlementStatus::missing ||
		       extended_virtual_addressing == EntitlementStatus::missing;
	}
};

/* Extended Virtual Addressing. The address space is the truth: a process that
 * may map 512 GiB or more has it, whatever its signature. Below that the
 * address space is limited, and the capability is optional: it is `missing`
 * only where the space holds no guest at all, and `not_applicable` where it
 * holds one, whatever the signed key says. Where the key reads present the
 * readings disagree and nothing is claimed. A limited space whose run was not
 * measured is `unknown`. */
[[nodiscard]] constexpr EntitlementStatus evaluate_extended_virtual_addressing(
	const ProcessEntitlementInputs &in) noexcept
{
	if (in.max_address == 0)
		return EntitlementStatus::unknown;
	if (!address_space_is_limited(in.max_address))
		return EntitlementStatus::present;
	if (!in.address_space_guest_mib)
		return EntitlementStatus::unknown;
	if (*in.address_space_guest_mib != 0)
		return EntitlementStatus::not_applicable;
	return in.keys.extended_virtual_addressing == EntitlementKeyRead::present
		? EntitlementStatus::unknown
		: EntitlementStatus::missing;
}

/* Increased Memory Limit. A device with 4 GiB of memory or less is not
 * affected. Otherwise the signed key decides what a limit alone cannot (limits
 * differ by model and system version): present is present, an unreadable key
 * is unknown, and an absent one is missing unless the limit is already
 * ample. */
[[nodiscard]] constexpr EntitlementStatus evaluate_increased_memory_limit(
	const ProcessEntitlementInputs &in) noexcept
{
	if (in.physical_memory_bytes != 0 &&
	    in.physical_memory_bytes <= no_increase_physical_memory_bytes)
		return EntitlementStatus::not_applicable;
	if (in.memory_limit_bytes == 0)
		return EntitlementStatus::unknown;
	switch (in.keys.increased_memory_limit) {
	case EntitlementKeyRead::present:
		return EntitlementStatus::present;
	case EntitlementKeyRead::unreadable:
		return EntitlementStatus::unknown;
	case EntitlementKeyRead::absent:
		break;
	}
	if (in.physical_memory_bytes == 0)
		return EntitlementStatus::unknown;
	/* Memory is below 2^41 bytes, so neither product overflows. */
	if (in.memory_limit_bytes * 100 >=
	    in.physical_memory_bytes * ample_memory_limit_percent)
		return EntitlementStatus::present;
	return EntitlementStatus::missing;
}

/* The decision, a pure function of its readings. Only an iOS application on a
 * device can lack a capability: the Simulator, a macOS process and an iOS
 * application on a Mac have none to lack. */
[[nodiscard]] constexpr ProcessEntitlementResult evaluate_process_entitlements(
	const ProcessEntitlementInputs &in) noexcept
{
	if (in.platform != EntitlementPlatform::ios_device)
		return {};
	return {evaluate_increased_memory_limit(in),
		evaluate_extended_virtual_addressing(in)};
}

/* What the code-signing query hands back of the entitlements: a header of a
 * magic and the blob's length, both big-endian, then the XML property list. */
inline constexpr std::uint32_t entitlements_blob_magic = 0xfade7171U;
inline constexpr std::size_t entitlements_blob_header_bytes = 8;
inline constexpr std::size_t entitlements_blob_limit_bytes = 64 * 1024;

namespace detail {

struct CfRelease final {
	CFTypeRef reference;
	explicit CfRelease(CFTypeRef value) noexcept : reference(value) {}
	CfRelease(const CfRelease &) = delete;
	CfRelease &operator=(const CfRelease &) = delete;
	~CfRelease()
	{
		if (reference != nullptr)
			CFRelease(reference);
	}
};

[[nodiscard]] inline std::uint32_t big_endian_word(const std::uint8_t *bytes) noexcept
{
	return std::uint32_t{bytes[0]} << 24 | std::uint32_t{bytes[1]} << 16 |
	       std::uint32_t{bytes[2]} << 8 | std::uint32_t{bytes[3]};
}

/* A key of a signed entitlement dictionary: absent where the dictionary has no
 * such key or holds false, unreadable where it holds something that is not a
 * boolean. */
[[nodiscard]] inline EntitlementKeyRead read_dictionary_key(
	CFDictionaryRef dictionary, const char *key) noexcept
{
	CfRelease name(CFStringCreateWithCString(
		kCFAllocatorDefault, key, kCFStringEncodingUTF8));
	if (name.reference == nullptr)
		return EntitlementKeyRead::unreadable;
	const void *value = nullptr;
	if (!CFDictionaryGetValueIfPresent(
		    dictionary, static_cast<CFStringRef>(name.reference), &value))
		return EntitlementKeyRead::absent;
	if (value == nullptr ||
	    CFGetTypeID(static_cast<CFTypeRef>(value)) != CFBooleanGetTypeID())
		return EntitlementKeyRead::unreadable;
	return CFBooleanGetValue(static_cast<CFBooleanRef>(value))
		? EntitlementKeyRead::present
		: EntitlementKeyRead::absent;
}

} // namespace detail

/* The two keys in an entitlements blob as the code-signing query returns it.
 * Both are unreadable for a blob that is empty, shorter than its header, of
 * another magic, longer than the bytes held, or whose property list does not
 * parse to a dictionary. */
[[nodiscard]] inline EntitlementKeyReads parse_entitlements_blob(
	const std::uint8_t *blob, std::size_t size) noexcept
{
	if (blob == nullptr || size < entitlements_blob_header_bytes ||
	    size > entitlements_blob_limit_bytes)
		return {};
	if (detail::big_endian_word(blob) != entitlements_blob_magic)
		return {};
	const std::size_t length = detail::big_endian_word(blob + 4);
	if (length <= entitlements_blob_header_bytes || length > size)
		return {};
	detail::CfRelease data(CFDataCreateWithBytesNoCopy(kCFAllocatorDefault,
		blob + entitlements_blob_header_bytes,
		static_cast<CFIndex>(length - entitlements_blob_header_bytes),
		kCFAllocatorNull));
	if (data.reference == nullptr)
		return {};
	detail::CfRelease plist(CFPropertyListCreateWithData(kCFAllocatorDefault,
		static_cast<CFDataRef>(data.reference), kCFPropertyListImmutable,
		nullptr, nullptr));
	if (plist.reference == nullptr ||
	    CFGetTypeID(plist.reference) != CFDictionaryGetTypeID())
		return {};
	const auto dictionary = static_cast<CFDictionaryRef>(plist.reference);
	return {detail::read_dictionary_key(dictionary, increased_memory_limit_key),
		detail::read_dictionary_key(
			dictionary, extended_virtual_addressing_key)};
}

/* The keys the primary reading could not read, taken from the fallback. */
[[nodiscard]] constexpr EntitlementKeyReads merge_key_reads(
	EntitlementKeyReads primary, EntitlementKeyReads fallback) noexcept
{
	if (primary.increased_memory_limit == EntitlementKeyRead::unreadable)
		primary.increased_memory_limit = fallback.increased_memory_limit;
	if (primary.extended_virtual_addressing == EntitlementKeyRead::unreadable)
		primary.extended_virtual_addressing =
			fallback.extended_virtual_addressing;
	return primary;
}

/* The code-signing query for this process's own entitlements (operation 7): a
 * first call with room for the header answers how long the blob is, a second
 * reads it. Unreadable where the system refuses either, or answers nothing the
 * parser takes. */
[[nodiscard]] inline EntitlementKeyReads os_read_entitlement_keys_from_signature() noexcept
{
	constexpr unsigned int entitlements_blob_operation = 7;
	std::uint8_t header[entitlements_blob_header_bytes] = {};
	(void)csops(getpid(), entitlements_blob_operation, header, sizeof header);
	if (detail::big_endian_word(header) != entitlements_blob_magic)
		return {};
	const std::size_t length = detail::big_endian_word(header + 4);
	if (length <= entitlements_blob_header_bytes ||
	    length > entitlements_blob_limit_bytes)
		return {};
	std::vector<std::uint8_t> blob(length);
	if (csops(getpid(), entitlements_blob_operation, blob.data(),
		    blob.size()) != 0)
		return {};
	return parse_entitlements_blob(blob.data(), blob.size());
}

/* The same keys through the security framework's own query, resolved when it
 * runs: used for a key the signature query could not read (a binary signed
 * with the newer, DER-only entitlements). Unreadable where a symbol is
 * missing or the framework reports an error. */
[[nodiscard]] inline EntitlementKeyReads os_read_entitlement_keys_from_security() noexcept
{
	using CreateFromSelf = void *(*)(CFAllocatorRef);
	using CopyValue = CFTypeRef (*)(void *, CFStringRef, CFErrorRef *);
	void *library = dlopen(
		"/System/Library/Frameworks/Security.framework/Security",
		RTLD_LAZY | RTLD_NOLOAD);
	if (library == nullptr)
		library = dlopen(
			"/System/Library/Frameworks/Security.framework/Security",
			RTLD_LAZY);
	if (library == nullptr)
		return {};
	const auto create = reinterpret_cast<CreateFromSelf>(
		dlsym(library, "SecTaskCreateFromSelf"));
	const auto copy = reinterpret_cast<CopyValue>(
		dlsym(library, "SecTaskCopyValueForEntitlement"));
	if (create == nullptr || copy == nullptr)
		return {};
	detail::CfRelease task(static_cast<CFTypeRef>(create(kCFAllocatorDefault)));
	if (task.reference == nullptr)
		return {};
	const auto read = [&](const char *key) {
		detail::CfRelease name(CFStringCreateWithCString(
			kCFAllocatorDefault, key, kCFStringEncodingUTF8));
		if (name.reference == nullptr)
			return EntitlementKeyRead::unreadable;
		CFErrorRef error = nullptr;
		detail::CfRelease value(copy(const_cast<void *>(task.reference),
			static_cast<CFStringRef>(name.reference), &error));
		detail::CfRelease failure(error);
		if (failure.reference != nullptr)
			return EntitlementKeyRead::unreadable;
		if (value.reference == nullptr)
			return EntitlementKeyRead::absent;
		if (CFGetTypeID(value.reference) != CFBooleanGetTypeID())
			return EntitlementKeyRead::unreadable;
		return CFBooleanGetValue(static_cast<CFBooleanRef>(value.reference))
			? EntitlementKeyRead::present
			: EntitlementKeyRead::absent;
	};
	return {read(increased_memory_limit_key),
		read(extended_virtual_addressing_key)};
}

/* This process's two keys: the signature's, and the security framework's for
 * whichever the signature could not read. */
[[nodiscard]] inline EntitlementKeyReads os_read_entitlement_keys() noexcept
{
	const EntitlementKeyReads signature = os_read_entitlement_keys_from_signature();
	if (signature.increased_memory_limit != EntitlementKeyRead::unreadable &&
	    signature.extended_virtual_addressing != EntitlementKeyRead::unreadable)
		return signature;
	return merge_key_reads(signature, os_read_entitlement_keys_from_security());
}

/* The device's physical memory (hw.memsize), or zero where the system does not
 * say. */
[[nodiscard]] inline std::uint64_t os_physical_memory_bytes() noexcept
{
	std::uint64_t bytes = 0;
	std::size_t size = sizeof bytes;
	if (sysctlbyname("hw.memsize", &bytes, &size, nullptr, 0) != 0 ||
	    size != sizeof bytes)
		return 0;
	return bytes;
}

/* What was read of a process and what that decides. */
struct ProcessEntitlementReading final {
	ProcessEntitlementInputs inputs{};
	ProcessEntitlementResult result{};
};

/* Reads this process once and decides. Only an iOS application on a device is
 * read: the others are answered at once, as not applicable, with no query.
 * `largest_free_va_bytes` is the widest free run of address space the caller
 * measured (os_limited_free_address_run, which answers only for a limited
 * process); it is read as given, so the caller shares one walk of the map.
 * `address_space_guest_mib` is what that run holds a guest of, which the
 * caller states because the figure is the runtime's (it is unmeasured where
 * the run is).
 *
 * Header-only and free of the rest of the platform, so the application, which
 * does not link the runtime, reads what the runtime does. */
[[nodiscard]] inline ProcessEntitlementReading os_read_process_entitlements(
	EntitlementPlatform platform,
	std::optional<std::uint64_t> largest_free_va_bytes,
	std::optional<std::uint32_t> address_space_guest_mib) noexcept
{
	ProcessEntitlementReading reading;
	reading.inputs.platform = platform;
	if (platform == EntitlementPlatform::ios_device) {
		reading.inputs.physical_memory_bytes = os_physical_memory_bytes();
		reading.inputs.memory_limit_bytes = os_memory_limit_bytes();
		reading.inputs.max_address = os_max_address();
		reading.inputs.largest_free_va_bytes = largest_free_va_bytes;
		reading.inputs.address_space_guest_mib = address_space_guest_mib;
		reading.inputs.keys = os_read_entitlement_keys();
	}
	reading.result = evaluate_process_entitlements(reading.inputs);
	return reading;
}

[[nodiscard]] constexpr const char *entitlement_status_name(
	EntitlementStatus status) noexcept
{
	switch (status) {
	case EntitlementStatus::not_applicable:
		return "not-applicable";
	case EntitlementStatus::present:
		return "present";
	case EntitlementStatus::missing:
		return "missing";
	case EntitlementStatus::unknown:
		return "unknown";
	}
	return "unknown";
}

[[nodiscard]] constexpr const char *entitlement_key_read_name(
	EntitlementKeyRead read) noexcept
{
	switch (read) {
	case EntitlementKeyRead::unreadable:
		return "unreadable";
	case EntitlementKeyRead::absent:
		return "absent";
	case EntitlementKeyRead::present:
		return "present";
	}
	return "unreadable";
}

/* One line of the readings and the decision, for a log and the session record:
 * stable key=value words, no identifier of the device. `free_run_guest_mib` is
 * the largest guest the free run holds, 0 for none. */
[[nodiscard]] inline std::string describe_process_entitlements(
	const ProcessEntitlementReading &reading)
{
	constexpr std::uint64_t mib = std::uint64_t{1} << 20;
	constexpr std::uint64_t gib = std::uint64_t{1} << 30;
	char free_run[32] = "none";
	if (reading.inputs.largest_free_va_bytes)
		std::snprintf(free_run, sizeof free_run, "%llu",
			static_cast<unsigned long long>(
				*reading.inputs.largest_free_va_bytes / mib));
	char guest[32] = "none";
	if (reading.inputs.address_space_guest_mib)
		std::snprintf(guest, sizeof guest, "%u",
			static_cast<unsigned>(*reading.inputs.address_space_guest_mib));
	char line[320];
	std::snprintf(line, sizeof line,
		"iml=%s eva=%s iml_key=%s eva_key=%s limit_mib=%llu memory_mib=%llu "
		"max_address_gib=%llu free_run_mib=%s free_run_guest_mib=%s",
		entitlement_status_name(reading.result.increased_memory_limit),
		entitlement_status_name(reading.result.extended_virtual_addressing),
		entitlement_key_read_name(reading.inputs.keys.increased_memory_limit),
		entitlement_key_read_name(
			reading.inputs.keys.extended_virtual_addressing),
		static_cast<unsigned long long>(reading.inputs.memory_limit_bytes / mib),
		static_cast<unsigned long long>(
			reading.inputs.physical_memory_bytes / mib),
		static_cast<unsigned long long>(reading.inputs.max_address / gib),
		free_run, guest);
	return line;
}

} // namespace uml::platform
