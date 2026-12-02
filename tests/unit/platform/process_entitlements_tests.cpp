// SPDX-License-Identifier: GPL-2.0-or-later

#include "apple/os_process_entitlements.hpp"
#include "named_tests.hpp"
#include "require.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace {

using uml::testing::require;
namespace platform = uml::platform;
using platform::EntitlementKeyRead;
using platform::EntitlementPlatform;
using platform::EntitlementStatus;
using platform::ProcessEntitlementInputs;

constexpr std::uint64_t mib = std::uint64_t{1} << 20;
constexpr std::uint64_t gib = std::uint64_t{1} << 30;

constexpr auto present = EntitlementKeyRead::present;
constexpr auto absent = EntitlementKeyRead::absent;
constexpr auto unreadable = EntitlementKeyRead::unreadable;

/* The readings of an iOS application on a device: the memory, limit and
 * address space stated, both keys as stated, and the widest free run with the
 * largest guest its window holds (unmeasured where not stated). */
ProcessEntitlementInputs device(std::uint64_t physical, std::uint64_t limit,
	std::uint64_t max_address, EntitlementKeyRead iml, EntitlementKeyRead eva,
	std::optional<std::uint64_t> free_run = std::nullopt,
	std::optional<std::uint32_t> guest_mib = std::nullopt)
{
	ProcessEntitlementInputs in;
	in.platform = EntitlementPlatform::ios_device;
	in.physical_memory_bytes = physical;
	in.memory_limit_bytes = limit;
	in.max_address = max_address;
	in.largest_free_va_bytes = free_run;
	in.address_space_guest_mib = guest_mib;
	in.keys = {iml, eva};
	return in;
}

/* The two measured devices without Extended Virtual Addressing: the small
 * address space is one run of 6144 MiB above 448 GiB, which holds a guest of
 * up to 1984 MiB. The iPad mini 6 (limit 2867 MiB, memory under 4 GiB) has
 * neither key; the iPhone 15 Pro Max (limit 3376 MiB, 7768 MiB of memory) has
 * neither key either. */
ProcessEntitlementInputs ipad_mini_without_either_key()
{
	return device(3 * gib + 600 * mib, 2867 * mib, 454 * gib, absent,
		absent, 6144 * mib, 1984);
}

ProcessEntitlementInputs iphone_15_pro_max_without_either_key()
{
	return device(7 * gib + 600 * mib, 3376 * mib, 454 * gib, absent,
		absent, 6144 * mib, 1984);
}


void aProcessThatIsNotAnApplicationOnADeviceHasNothingToLack()
{
	for (const auto where : {EntitlementPlatform::ios_simulator,
		     EntitlementPlatform::macos, EntitlementPlatform::ios_app_on_mac}) {
		/* Readings that would say "missing" on a device. */
		auto in = device(8 * gib, 2 * gib, 454 * gib, absent, absent, 1 * mib, 0);
		in.platform = where;
		const auto result = platform::evaluate_process_entitlements(in);
		require(result.increased_memory_limit ==
				EntitlementStatus::not_applicable,
			"increased memory limit is not applicable off a device");
		require(result.extended_virtual_addressing ==
				EntitlementStatus::not_applicable,
			"extended virtual addressing is not applicable off a device");
		require(!result.any_missing());
	}
	/* The default readings are a macOS process's. */
	require(!platform::evaluate_process_entitlements({}).any_missing());
}

void aProcessThatMapsFiveHundredAndTwelveGibHasExtendedVirtualAddressing()
{
	for (const auto key : {present, absent, unreadable}) {
		const auto result = platform::evaluate_process_entitlements(
			device(8 * gib, 6 * gib, 512 * gib, present, key));
		require(result.extended_virtual_addressing ==
				EntitlementStatus::present,
			"the address space is the truth, whatever the key says");
	}
	require(platform::evaluate_process_entitlements(
			device(8 * gib, 6 * gib, 0x7ffffe000000ULL, present, absent))
			.extended_virtual_addressing == EntitlementStatus::present);
}

/* Extended Virtual Addressing is missing only where the limited space holds no
 * guest at all, which no device measured has: its run is 6144 MiB, and the
 * smallest guest's window needs about 3 GiB with the heap and the reserve. */
void aLimitedAddressSpaceThatHoldsNoGuestIsMissing()
{
	for (const auto key : {absent, unreadable}) {
		for (const std::uint64_t run : {1 * mib, 2 * gib, 3 * gib}) {
			const auto result = platform::evaluate_process_entitlements(
				device(8 * gib, 6 * gib, 454 * gib, present, key, run, 0));
			require(result.extended_virtual_addressing ==
					EntitlementStatus::missing,
				"no guest fits the limited space");
			require(result.any_missing());
		}
	}
	require(platform::evaluate_process_entitlements(
			device(8 * gib, 6 * gib, 511 * gib, present, absent, 1, 0))
			.extended_virtual_addressing == EntitlementStatus::missing);
}

/* The key is no part of the answer where a guest fits: the space decides. */
void aLimitedAddressSpaceThatHoldsAGuestIsNotApplicableWhateverTheKey()
{
	for (const auto key : {present, absent, unreadable}) {
		for (const std::uint32_t guest : {512u, 1984u, 4096u, 9152u}) {
			const auto result = platform::evaluate_process_entitlements(
				device(8 * gib, 6 * gib, 454 * gib, present, key, 6 * gib,
					guest));
			require(result.extended_virtual_addressing ==
					EntitlementStatus::not_applicable,
				"a guest fits the limited space");
			require(!result.any_missing());
		}
	}
	/* The edges of the limited space. */
	require(platform::evaluate_process_entitlements(
			device(8 * gib, 6 * gib, 511 * gib, present, absent, 6 * gib, 512))
			.extended_virtual_addressing == EntitlementStatus::not_applicable);
	require(platform::evaluate_process_entitlements(
			device(8 * gib, 6 * gib, 512 * gib - 1, present, absent, 6 * gib, 512))
			.extended_virtual_addressing == EntitlementStatus::not_applicable);
}

void aKeyThatIsPresentWithTheSmallSpanIsNeverClaimedMissing()
{
	const auto result = platform::evaluate_process_entitlements(
		device(8 * gib, 6 * gib, 454 * gib, present, present, 1 * mib, 0));
	require(result.extended_virtual_addressing == EntitlementStatus::unknown,
		"readings that disagree claim nothing");
	require(!result.any_missing());
}

void aLimitedAddressSpaceWhoseRunWasNotMeasuredIsUnknown()
{
	for (const auto key : {present, absent, unreadable}) {
		const auto result = platform::evaluate_process_entitlements(
			device(8 * gib, 6 * gib, 454 * gib, present, key));
		require(result.extended_virtual_addressing == EntitlementStatus::unknown,
			"an unmeasured run says nothing");
		require(!result.any_missing());
	}
}

/* The two measured devices, signed without either key. */
void theMeasuredDevicesWithoutEitherKeyLackOnlyWhatTheyLack()
{
	/* The iPad mini 6 has 4 GiB or less, so Increased Memory Limit changes
	 * nothing there, and its small space holds a guest of up to 1984 MiB. */
	const auto ipad =
		platform::evaluate_process_entitlements(ipad_mini_without_either_key());
	require(ipad.increased_memory_limit == EntitlementStatus::not_applicable);
	require(ipad.extended_virtual_addressing == EntitlementStatus::not_applicable);
	require(!ipad.any_missing(), "the iPad mini asks for nothing");
	/* The iPhone 15 Pro Max misses Increased Memory Limit, which also gives
	 * the address space; its small space still holds a guest. */
	const auto phone = platform::evaluate_process_entitlements(
		iphone_15_pro_max_without_either_key());
	require(phone.increased_memory_limit == EntitlementStatus::missing);
	require(phone.extended_virtual_addressing == EntitlementStatus::not_applicable);
	/* The phone signed with Increased Memory Limit alone has the large space. */
	const auto kept = platform::evaluate_process_entitlements(
		device(7 * gib + 600 * mib, 6 * gib, 512 * gib, present, absent));
	require(kept.increased_memory_limit == EntitlementStatus::present);
	require(kept.extended_virtual_addressing == EntitlementStatus::present);
	require(!kept.any_missing());
}

void aProcessThatCannotSayItsAddressSpaceIsUnknown()
{
	for (const auto key : {present, absent, unreadable}) {
		const auto result = platform::evaluate_process_entitlements(
			device(8 * gib, 6 * gib, 0, present, key, 1 * mib, 0));
		require(result.extended_virtual_addressing == EntitlementStatus::unknown);
	}
}

void aDeviceWithFourGibOrLessIsNotAffectedByIncreasedMemoryLimit()
{
	/* The iPad mini 6 reports less than its 4 GiB; the key says nothing there. */
	for (const std::uint64_t memory :
		{3 * gib + 600 * mib, 4 * gib - 1, 4 * gib}) {
		for (const auto key : {present, absent, unreadable}) {
			for (const std::uint64_t limit : {std::uint64_t{0}, 2867 * mib}) {
				const auto result = platform::evaluate_process_entitlements(
					device(memory, limit, 454 * gib, key, absent, 6 * gib, 1984));
				require(result.increased_memory_limit ==
						EntitlementStatus::not_applicable,
					"4 GiB of memory or less has no use of the capability");
			}
		}
	}
	/* Its address space is still judged. */
	require(platform::evaluate_process_entitlements(
			device(4 * gib, 2867 * mib, 454 * gib, absent, absent, 1 * mib, 0))
			.extended_virtual_addressing == EntitlementStatus::missing);
	require(platform::evaluate_process_entitlements(
			device(4 * gib, 2867 * mib, 454 * gib, absent, absent, 6 * gib, 1984))
			.extended_virtual_addressing == EntitlementStatus::not_applicable);
	/* Just above 4 GiB it is judged. */
	require(platform::evaluate_process_entitlements(
			device(4 * gib + 1, 2867 * mib, 512 * gib, absent, present))
			.increased_memory_limit == EntitlementStatus::missing);
}

void anAbsentKeyWithALimitBelowThreeQuartersOfTheMemoryIsMissing()
{
	/* An 8 GiB phone, a limit of 3 GiB. */
	require(platform::evaluate_process_entitlements(
			device(8 * gib, 3 * gib, 512 * gib, absent, present))
			.increased_memory_limit == EntitlementStatus::missing);
	/* 6 GiB of 8 is exactly three quarters: ample. */
	require(platform::evaluate_process_entitlements(
			device(8 * gib, 6 * gib, 512 * gib, absent, present))
			.increased_memory_limit == EntitlementStatus::present);
	require(platform::evaluate_process_entitlements(
			device(8 * gib, 6 * gib - 1, 512 * gib, absent, present))
			.increased_memory_limit == EntitlementStatus::missing);
	require(platform::evaluate_process_entitlements(
			device(6 * gib, 3 * gib, 512 * gib, absent, present))
			.increased_memory_limit == EntitlementStatus::missing);
}

void aKeyThatIsPresentIsPresentWhateverTheLimit()
{
	for (const std::uint64_t limit : {1 * gib, 3 * gib, 7 * gib})
		require(platform::evaluate_process_entitlements(
				device(8 * gib, limit, 512 * gib, present, present))
				.increased_memory_limit == EntitlementStatus::present);
}

void anUnreadableKeyIsUnknownWhateverTheLimit()
{
	/* No inference from the limit alone. */
	for (const std::uint64_t limit : {1 * gib, 3 * gib, 7 * gib})
		require(platform::evaluate_process_entitlements(
				device(8 * gib, limit, 512 * gib, unreadable, present))
				.increased_memory_limit == EntitlementStatus::unknown);
}

void aProcessThatCannotSayItsLimitOrMemoryIsUnknown()
{
	require(platform::evaluate_process_entitlements(
			device(8 * gib, 0, 512 * gib, absent, present))
			.increased_memory_limit == EntitlementStatus::unknown,
		"no limit");
	require(platform::evaluate_process_entitlements(
			device(0, 3 * gib, 512 * gib, absent, present))
			.increased_memory_limit == EntitlementStatus::unknown,
		"no memory to compare the limit with");
	require(platform::evaluate_process_entitlements(
			device(0, 3 * gib, 512 * gib, present, present))
			.increased_memory_limit == EntitlementStatus::present,
		"a key that is present needs no comparison");
}

/* Every combination of the readings answers by the rules and by no other. */
void everyCombinationOfReadingsFollowsTheRules()
{
	const std::array<std::uint64_t, 6> memories = {0, 3 * gib + 600 * mib,
		4 * gib, 4 * gib + 1, 5 * gib + 700 * mib, 7 * gib + 600 * mib};
	const std::array<std::uint64_t, 6> limits = {0, 1 * gib, 2867 * mib,
		4 * gib, 6 * gib, 12 * gib};
	const std::array<std::uint64_t, 6> spans = {0, 454 * gib, 511 * gib,
		512 * gib, 513 * gib, 128 * 1024 * gib};
	const std::array<EntitlementKeyRead, 3> keys = {unreadable, absent, present};
	/* The widest free run and the largest guest it holds: unmeasured, a run
	 * of none, the iPad's 6144 MiB and a run of 9152 MiB's worth. */
	struct Run {
		std::optional<std::uint64_t> bytes;
		std::optional<std::uint32_t> guest;
	};
	const std::array<Run, 5> runs = {Run{std::nullopt, std::nullopt},
		Run{1, 0}, Run{6 * gib, 1984}, Run{2 * gib, 0}, Run{64 * gib, 9152}};
	std::size_t checked = 0;
	std::size_t claimed_missing = 0;
	for (const auto memory : memories)
	for (const auto limit : limits)
	for (const auto span : spans)
	for (const auto iml : keys)
	for (const auto eva : keys)
	for (const auto run : runs) {
		const auto in = device(memory, limit, span, iml, eva, run.bytes, run.guest);
		const auto result = platform::evaluate_process_entitlements(in);
		++checked;
		/* The address space. */
		if (span >= 512 * gib)
			require(result.extended_virtual_addressing ==
				EntitlementStatus::present, "full space is present");
		if (span == 0)
			require(result.extended_virtual_addressing ==
				EntitlementStatus::unknown, "no space is unknown");
		if (span != 0 && span < 512 * gib) {
			/* A limited space: the run decides, and a key that is present
			 * is never claimed missing. */
			if (!run.guest)
				require(result.extended_virtual_addressing ==
					EntitlementStatus::unknown, "unmeasured is unknown");
			else if (*run.guest != 0)
				require(result.extended_virtual_addressing ==
					EntitlementStatus::not_applicable,
					"a space that holds a guest asks for nothing");
			else if (eva == present)
				require(result.extended_virtual_addressing ==
					EntitlementStatus::unknown, "the key disagrees");
			else
				require(result.extended_virtual_addressing ==
					EntitlementStatus::missing, "no guest fits");
		} else {
			require(result.extended_virtual_addressing !=
				EntitlementStatus::not_applicable);
			require(result.extended_virtual_addressing !=
				EntitlementStatus::missing);
		}
		/* The limit. */
		if (memory != 0 && memory <= 4 * gib) {
			require(result.increased_memory_limit ==
				EntitlementStatus::not_applicable, "4 GiB or less");
		} else {
			require(result.increased_memory_limit !=
				EntitlementStatus::not_applicable);
			if (limit == 0)
				require(result.increased_memory_limit ==
					EntitlementStatus::unknown, "no limit is unknown");
			if (iml == unreadable)
				require(result.increased_memory_limit ==
					EntitlementStatus::unknown, "unreadable key is unknown");
			if (iml == present && limit != 0)
				require(result.increased_memory_limit ==
					EntitlementStatus::present, "present key is present");
			if (result.increased_memory_limit == EntitlementStatus::missing) {
				require(iml == absent && limit != 0 && memory != 0 &&
					limit * 100 < memory * 75,
					"missing needs the key absent and a limit below 75%");
			}
		}
		claimed_missing += result.any_missing() ? 1 : 0;
	}
	require(checked == memories.size() * limits.size() * spans.size() *
			keys.size() * keys.size() * runs.size());
	require(claimed_missing > 0 && claimed_missing < checked,
		"the table has both missing and not-missing rows");
}

/* An entitlements blob as the code-signing query returns it. */
std::vector<std::uint8_t> blob(const std::string &payload,
	std::uint32_t magic = platform::entitlements_blob_magic,
	std::optional<std::uint32_t> length = std::nullopt)
{
	const std::uint32_t total = length.value_or(
		static_cast<std::uint32_t>(8 + payload.size()));
	std::vector<std::uint8_t> bytes = {
		static_cast<std::uint8_t>(magic >> 24),
		static_cast<std::uint8_t>(magic >> 16),
		static_cast<std::uint8_t>(magic >> 8), static_cast<std::uint8_t>(magic),
		static_cast<std::uint8_t>(total >> 24),
		static_cast<std::uint8_t>(total >> 16),
		static_cast<std::uint8_t>(total >> 8), static_cast<std::uint8_t>(total)};
	bytes.insert(bytes.end(), payload.begin(), payload.end());
	return bytes;
}

std::string plist(const std::string &entries)
{
	return "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
	       "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
	       "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
	       "<plist version=\"1.0\"><dict>" + entries + "</dict></plist>\n";
}

const std::string iml_true =
	"<key>com.apple.developer.kernel.increased-memory-limit</key><true/>";
const std::string eva_true =
	"<key>com.apple.developer.kernel.extended-virtual-addressing</key><true/>";

platform::EntitlementKeyReads parse(const std::vector<std::uint8_t> &bytes)
{
	return platform::parse_entitlements_blob(bytes.data(), bytes.size());
}

void aWellFormedBlobGivesBothKeys()
{
	const auto both = parse(blob(plist(iml_true + eva_true)));
	require(both.increased_memory_limit == present);
	require(both.extended_virtual_addressing == present);
	const auto only_memory = parse(blob(plist(
		"<key>application-identifier</key><string>x.y</string>" + iml_true +
		"<key>get-task-allow</key><true/>")));
	require(only_memory.increased_memory_limit == present);
	require(only_memory.extended_virtual_addressing == absent,
		"a key the blob lacks is absent");
	const auto only_space = parse(blob(plist(eva_true)));
	require(only_space.increased_memory_limit == absent);
	require(only_space.extended_virtual_addressing == present);
	const auto neither = parse(blob(plist(
		"<key>get-task-allow</key><true/>")));
	require(neither.increased_memory_limit == absent);
	require(neither.extended_virtual_addressing == absent);
	const auto none = parse(blob(plist("")));
	require(none.increased_memory_limit == absent &&
		none.extended_virtual_addressing == absent, "an empty dictionary");
}

void aKeyThatIsFalseIsAbsentAndOneThatIsNotABooleanIsUnreadable()
{
	const auto off = parse(blob(plist(
		"<key>com.apple.developer.kernel.increased-memory-limit</key><false/>" +
		eva_true)));
	require(off.increased_memory_limit == absent, "false grants nothing");
	require(off.extended_virtual_addressing == present);
	const auto odd = parse(blob(plist(
		"<key>com.apple.developer.kernel.increased-memory-limit</key>"
		"<string>yes</string>" + eva_true)));
	require(odd.increased_memory_limit == unreadable,
		"a value of another kind is not judged");
	require(odd.extended_virtual_addressing == present,
		"the other key is still read");
}

void aBlobThatIsEmptyOrTooShortReadsNothing()
{
	const auto none = platform::parse_entitlements_blob(nullptr, 0);
	require(none.increased_memory_limit == unreadable &&
		none.extended_virtual_addressing == unreadable);
	const std::uint8_t one = 0;
	const auto zero = platform::parse_entitlements_blob(&one, 0);
	require(zero.increased_memory_limit == unreadable);
	const auto cut = platform::parse_entitlements_blob(blob("").data(), 5);
	require(cut.increased_memory_limit == unreadable &&
		cut.extended_virtual_addressing == unreadable, "less than a header");
	/* A header and no payload, as the system answers a process with none. */
	const auto header_only = parse(blob(""));
	require(header_only.increased_memory_limit == unreadable &&
		header_only.extended_virtual_addressing == unreadable);
	/* The system's own "nothing here" is a header of zeros. */
	const std::vector<std::uint8_t> zeros(8, 0);
	require(parse(zeros).increased_memory_limit == unreadable);
}

void aBlobOfAnotherMagicOrLengthReadsNothing()
{
	const auto payload = plist(iml_true + eva_true);
	const auto der = parse(blob(payload, 0xfade7172U));
	require(der.increased_memory_limit == unreadable &&
		der.extended_virtual_addressing == unreadable, "a DER blob is not XML");
	const auto foreign = parse(blob(payload, 0x12345678U));
	require(foreign.increased_memory_limit == unreadable);
	/* The blob claims more bytes than were read. */
	const auto truncated = parse(blob(payload, platform::entitlements_blob_magic,
		static_cast<std::uint32_t>(8 + payload.size() + 1)));
	require(truncated.increased_memory_limit == unreadable &&
		truncated.extended_virtual_addressing == unreadable);
	/* A length that does not cover the header. */
	const auto too_small = parse(blob(payload, platform::entitlements_blob_magic, 4));
	require(too_small.increased_memory_limit == unreadable);
	const auto header_length = parse(blob(payload, platform::entitlements_blob_magic, 8));
	require(header_length.increased_memory_limit == unreadable);
	/* Bytes after the blob's own length are not read. */
	auto trailing = blob(plist(iml_true));
	trailing.insert(trailing.end(), {'x', 'y', 'z'});
	const auto read = parse(trailing);
	require(read.increased_memory_limit == present &&
		read.extended_virtual_addressing == absent);
	/* A blob over the limit the reader allows. */
	std::string big = plist(iml_true);
	big.append(platform::entitlements_blob_limit_bytes, ' ');
	require(parse(blob(big)).increased_memory_limit == unreadable);
}

void aBlobWhosePayloadIsNotADictionaryReadsNothing()
{
	const auto garbage = parse(blob("not a property list at all"));
	require(garbage.increased_memory_limit == unreadable &&
		garbage.extended_virtual_addressing == unreadable);
	const auto array = parse(blob(
		"<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
		"<plist version=\"1.0\"><array><true/></array></plist>"));
	require(array.increased_memory_limit == unreadable &&
		array.extended_virtual_addressing == unreadable);
	const auto cut = parse(blob(
		"<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
		"<plist version=\"1.0\"><dict><key>com.apple.developer.kernel."
		"increased-memory-limit</key><true/>"));
	require(cut.increased_memory_limit == unreadable &&
		cut.extended_virtual_addressing == unreadable,
		"a property list cut short is not read");
	const auto binary = parse(blob(std::string("\x00\x01\x02\x03\xff", 5)));
	require(binary.increased_memory_limit == unreadable);
}

void aFallbackFillsOnlyTheKeysThePrimaryCouldNotRead()
{
	constexpr platform::EntitlementKeyReads unread{};
	constexpr platform::EntitlementKeyReads signature{present, unreadable};
	constexpr platform::EntitlementKeyReads framework{absent, absent};
	constexpr auto merged = platform::merge_key_reads(signature, framework);
	static_assert(merged.increased_memory_limit == present,
		"a key the signature read is kept");
	static_assert(merged.extended_virtual_addressing == absent,
		"a key it could not read comes from the fallback");
	constexpr auto both = platform::merge_key_reads(unread, framework);
	static_assert(both.increased_memory_limit == absent &&
		both.extended_virtual_addressing == absent);
	constexpr auto neither = platform::merge_key_reads(unread, unread);
	static_assert(neither.increased_memory_limit == unreadable &&
		neither.extended_virtual_addressing == unreadable);
	require(merged.increased_memory_limit == present);
}

void theLineNamesTheReadingsAndTheDecision()
{
	platform::ProcessEntitlementReading reading;
	/* A phone without either key: the small space holds a guest of 1984 MiB. */
	reading.inputs = iphone_15_pro_max_without_either_key();
	reading.inputs.keys.extended_virtual_addressing = unreadable;
	reading.result = platform::evaluate_process_entitlements(reading.inputs);
	require(platform::describe_process_entitlements(reading) ==
		"iml=missing eva=not-applicable iml_key=absent eva_key=unreadable "
		"limit_mib=3376 memory_mib=7768 max_address_gib=454 free_run_mib=6144 "
		"free_run_guest_mib=1984");
	/* A space that holds none. */
	reading.inputs = device(7 * gib + 600 * mib, 3 * gib, 454 * gib, absent,
		unreadable, 1 * mib, 0);
	reading.result = platform::evaluate_process_entitlements(reading.inputs);
	require(platform::describe_process_entitlements(reading) ==
		"iml=missing eva=missing iml_key=absent eva_key=unreadable "
		"limit_mib=3072 memory_mib=7768 max_address_gib=454 free_run_mib=1 "
		"free_run_guest_mib=0");
	/* An unmeasured run. */
	reading.inputs = device(4 * gib, 2867 * mib, 454 * gib, present, present);
	reading.result = platform::evaluate_process_entitlements(reading.inputs);
	require(platform::describe_process_entitlements(reading) ==
		"iml=not-applicable eva=unknown iml_key=present eva_key=present "
		"limit_mib=2867 memory_mib=4096 max_address_gib=454 free_run_mib=none "
		"free_run_guest_mib=none");
}

/* The system's own answers, in a process that is a macOS test and no
 * application on a device. */
void theRealQueriesAnswerWithoutHarm()
{
	/* A process that is not on a device is answered with no query at all. */
	const auto mac = platform::os_read_process_entitlements(
		EntitlementPlatform::macos, 6 * gib, 1984);
	require(mac.inputs.physical_memory_bytes == 0 &&
		mac.inputs.max_address == 0 && !mac.inputs.largest_free_va_bytes &&
		!mac.inputs.address_space_guest_mib,
		"nothing is read off a device");
	require(!mac.result.any_missing());
	require(mac.result.increased_memory_limit ==
		EntitlementStatus::not_applicable);
	/* Read as if on a device, this process has the address space a Mac has,
	 * and no limit to judge. */
	const auto read = platform::os_read_process_entitlements(
		EntitlementPlatform::ios_device, std::nullopt, std::nullopt);
	require(read.inputs.physical_memory_bytes > 4 * gib);
	require(read.inputs.max_address > 512 * gib);
	require(read.result.extended_virtual_addressing == EntitlementStatus::present);
	/* The caller's two figures of the free run are the reading's. */
	const auto stated = platform::os_read_process_entitlements(
		EntitlementPlatform::ios_device, 6 * gib, 1984);
	require(stated.inputs.largest_free_va_bytes == 6 * gib &&
		stated.inputs.address_space_guest_mib == 1984u,
		"the run and what it holds are carried into the reading");
	/* A test binary holds neither key. */
	require(read.inputs.keys.increased_memory_limit != present);
	require(read.inputs.keys.extended_virtual_addressing != present);
	require(!platform::describe_process_entitlements(read).empty());
	/* The keys alone, from each query. */
	const auto signature = platform::os_read_entitlement_keys_from_signature();
	const auto security = platform::os_read_entitlement_keys_from_security();
	require(signature.increased_memory_limit != present &&
		signature.extended_virtual_addressing != present);
	require(security.increased_memory_limit != present &&
		security.extended_virtual_addressing != present);
}

} // namespace

int main()
{
	static constexpr uml::testing::NamedTest tests[] {
		{"a-process-that-is-not-an-application-on-a-device-has-nothing-to-lack",
			aProcessThatIsNotAnApplicationOnADeviceHasNothingToLack},
		{"a-process-that-maps-512-gib-has-extended-virtual-addressing",
			aProcessThatMapsFiveHundredAndTwelveGibHasExtendedVirtualAddressing},
		{"a-limited-address-space-that-holds-no-guest-is-missing",
			aLimitedAddressSpaceThatHoldsNoGuestIsMissing},
		{"a-limited-address-space-that-holds-a-guest-is-not-applicable-whatever-the-key",
			aLimitedAddressSpaceThatHoldsAGuestIsNotApplicableWhateverTheKey},
		{"a-key-that-is-present-with-the-small-span-is-never-claimed-missing",
			aKeyThatIsPresentWithTheSmallSpanIsNeverClaimedMissing},
		{"a-limited-address-space-whose-run-was-not-measured-is-unknown",
			aLimitedAddressSpaceWhoseRunWasNotMeasuredIsUnknown},
		{"the-measured-devices-without-either-key-lack-only-what-they-lack",
			theMeasuredDevicesWithoutEitherKeyLackOnlyWhatTheyLack},
		{"a-process-that-cannot-say-its-address-space-is-unknown",
			aProcessThatCannotSayItsAddressSpaceIsUnknown},
		{"a-device-with-4-gib-or-less-is-not-affected-by-increased-memory-limit",
			aDeviceWithFourGibOrLessIsNotAffectedByIncreasedMemoryLimit},
		{"an-absent-key-with-a-limit-below-three-quarters-of-memory-is-missing",
			anAbsentKeyWithALimitBelowThreeQuartersOfTheMemoryIsMissing},
		{"a-key-that-is-present-is-present-whatever-the-limit",
			aKeyThatIsPresentIsPresentWhateverTheLimit},
		{"an-unreadable-key-is-unknown-whatever-the-limit",
			anUnreadableKeyIsUnknownWhateverTheLimit},
		{"a-process-that-cannot-say-its-limit-or-memory-is-unknown",
			aProcessThatCannotSayItsLimitOrMemoryIsUnknown},
		{"every-combination-of-readings-follows-the-rules",
			everyCombinationOfReadingsFollowsTheRules},
		{"a-well-formed-blob-gives-both-keys", aWellFormedBlobGivesBothKeys},
		{"a-key-that-is-false-is-absent-and-one-that-is-not-a-boolean-is-unreadable",
			aKeyThatIsFalseIsAbsentAndOneThatIsNotABooleanIsUnreadable},
		{"a-blob-that-is-empty-or-too-short-reads-nothing",
			aBlobThatIsEmptyOrTooShortReadsNothing},
		{"a-blob-of-another-magic-or-length-reads-nothing",
			aBlobOfAnotherMagicOrLengthReadsNothing},
		{"a-blob-whose-payload-is-not-a-dictionary-reads-nothing",
			aBlobWhosePayloadIsNotADictionaryReadsNothing},
		{"a-fallback-fills-only-the-keys-the-primary-could-not-read",
			aFallbackFillsOnlyTheKeysThePrimaryCouldNotRead},
		{"the-line-names-the-readings-and-the-decision",
			theLineNamesTheReadingsAndTheDecision},
		{"the-real-queries-answer-without-harm", theRealQueriesAnswerWithoutHarm},
	};
	return uml::testing::runNamedTests(tests);
}
