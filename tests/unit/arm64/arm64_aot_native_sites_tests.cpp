// SPDX-License-Identifier: GPL-2.0-or-later
/* Where rewritten code is when the host takes an illegal instruction: every
 * I8MM word the accepted blob carries as the host's own (the sites its
 * manifest lists) is found by its offset in the blob, with the guest offset
 * the generator recorded for it, and an offset that is not the last word of a
 * guest instruction is not found. argv[1] lists the sites (library, guest
 * offset, offset in the unit; tests/support/aot/aot_native_sites.py). */
#include "cpu/arm64/aot/aot_runtime.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <set>
#include <vector>

extern "C" const std::uint8_t uml_aot_blob[];
extern "C" const std::uint8_t uml_aot_blob_end[];

namespace {

namespace aot = uml::cpu::arm64::aot;

#define require(condition) \
	do { \
		if (!(condition)) { \
			std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, \
				#condition); \
			return false; \
		} \
	} while (false)

/* The blob's header, as tools/aot/rewrite.py writes it: where the library
 * records are, and in each record where the unit and its table begin. */
constexpr std::size_t header_records = 20;
constexpr std::size_t header_library_count = 16;
constexpr std::size_t record_size = 256;
constexpr std::size_t record_table_offset = 168;
constexpr std::size_t record_unit_offset = 200;

std::uint32_t word_at(std::size_t offset)
{
	std::uint32_t value;
	std::memcpy(&value, uml_aot_blob + offset, sizeof(value));
	return value;
}

std::size_t blob_size()
{
	return static_cast<std::size_t>(uml_aot_blob_end - uml_aot_blob);
}

std::size_t record_of(std::uint32_t library)
{
	return word_at(header_records) + record_size * library;
}

bool the_six_forms_are_the_native_forms()
{
	/* One word of each form, and neighbours that are not: the other dot
	 * products and matrix multiplies, an instruction near each form's
	 * fixed bits, a no-operation and the all-zero word. */
	for (const std::uint32_t form : {0x0f00f000U, 0x0f80f000U, 0x4f00f000U,
		0x4f80f3ffU, 0x0e809c00U, 0x4e809c1fU, 0x4e80a400U, 0x6e80a7ffU,
		0x4e80ac00U, 0x4e80afffU})
		require(aot::is_native_i8mm_word(form));
	for (const std::uint32_t other : {0x00000000U, 0xd503201fU, 0x4e809400U,
		0x6e809400U, 0x4f00e000U, 0x6e40ec00U, 0x4ec0a400U, 0x6e80b400U,
		0x4e80b400U, 0x2e809c00U, 0x4ea0ac00U, 0x4f40f000U})
		require(!aot::is_native_i8mm_word(other));
	return true;
}

bool every_site_of_the_blob_is_found(const char *list)
{
	std::ifstream sites{list};
	require(sites.good());
	std::size_t checked = 0;
	std::uint32_t library;
	std::uint64_t source, code;
	while (sites >> std::dec >> library >> std::hex >> source >> code) {
		const auto unit = word_at(record_of(library) + record_unit_offset);
		const auto at = static_cast<std::size_t>(unit + code);
		aot::NativeSite site{};
		if (!aot::native_site(uml_aot_blob, blob_size(), at, site)) {
			std::fprintf(stderr, "no site at %#zx (library %u, guest %#llx)\n",
				at, library, static_cast<unsigned long long>(source));
			return false;
		}
		require(site.guest_offset == source && site.library == library &&
			site.unit_offset == unit);
		require(aot::is_native_i8mm_word(word_at(at)));
		++checked;
	}
	require(sites.eof() && checked > 0);
	std::printf("%zu native I8MM words of the blob found at their guest "
		"offsets\n", checked);
	return true;
}

bool other_offsets_are_not_found()
{
	const auto size = blob_size();
	const auto count = word_at(header_library_count);
	require(count > 0);
	aot::NativeSite site{};
	/* The header, the library records, past the end, and a word that is not
	 * on a word boundary. */
	require(!aot::native_site(uml_aot_blob, size, 0, site));
	require(!aot::native_site(uml_aot_blob, size, record_of(0), site));
	require(!aot::native_site(uml_aot_blob, size, size, site));
	require(!aot::native_site(uml_aot_blob, size, size - 2, site));
	require(!aot::native_site(uml_aot_blob, size, ~std::size_t{0} - 3, site));
	require(!aot::native_site(uml_aot_blob, 0, 0, site));
	require(!aot::native_site(uml_aot_blob, 16, 8, site));
	std::size_t refused = 0;
	for (std::uint32_t library = 0; library < count; ++library) {
		const auto unit = word_at(record_of(library) + record_unit_offset);
		const auto table = word_at(record_of(library) + record_table_offset);
		require(unit < table && table < size);
		/* The exits that begin a unit, before the code of any instruction,
		 * the entry table that follows the code, and what an offset past
		 * the table's start holds. */
		for (std::size_t at = unit; at < unit + 64; at += 4) {
			require(!aot::native_site(uml_aot_blob, size, at, site));
			++refused;
		}
		for (std::size_t at = table; at < table + 64 && at + 4 <= size;
		     at += 4) {
			require(!aot::native_site(uml_aot_blob, size, at, site));
			++refused;
		}
		require(!aot::native_site(uml_aot_blob, size, unit + 2, site));
	}
	/* A blob cut short stops being searched where it ends. */
	for (std::uint32_t library = 0; library < count; ++library) {
		const auto unit = word_at(record_of(library) + record_unit_offset);
		const auto table = word_at(record_of(library) + record_table_offset);
		require(!aot::native_site(uml_aot_blob, table, unit + 64, site));
	}
	std::printf("%zu offsets outside the code of an instruction refused\n",
		refused);
	return true;
}

/* The offsets in the blob of the sites a list names. */
std::set<std::size_t> listed_sites(const char *list)
{
	std::set<std::size_t> found;
	std::ifstream sites{list};
	std::uint32_t library;
	std::uint64_t source, code;
	while (sites >> std::dec >> library >> std::hex >> source >> code)
		found.insert(word_at(record_of(library) + record_unit_offset) +
			code);
	return found;
}

bool no_other_word_is_a_site(const char *list)
{
	const auto listed = listed_sites(list);
	const auto size = blob_size();
	const auto count = word_at(header_library_count);
	std::size_t forms = 0;
	aot::NativeSite site{};
	/* A word that has the bits of one of the six forms and is not the
	 * rewriter's own (an immediate that the rewriter kept in the code, a
	 * literal) is not taken for one. */
	for (std::uint32_t library = 0; library < count; ++library) {
		const auto unit =
			word_at(record_of(library) + record_unit_offset);
		const auto table =
			word_at(record_of(library) + record_table_offset);
		for (std::size_t at = unit; at + 4 <= table; at += 4) {
			if (!aot::is_native_i8mm_word(word_at(at)))
				continue;
			++forms;
			const bool accepted =
				aot::native_site(uml_aot_blob, size, at, site);
			require(accepted == (listed.count(at) != 0));
		}
	}
	require(forms >= listed.size());
	std::printf("%zu words of the blob with the bits of a native form: the "
		    "%zu sites are accepted, no other word\n",
		forms, listed.size());
	return true;
}

/* A word that has the bits of one of the six forms where the rewriter put no
 * instruction's own (a literal, an immediate it keeps in the code) is not a
 * site, whatever its bits say: the accepted blob has no such word, so the
 * forms are put into a copy of it, one at a time, at the words of an
 * instruction's expansion after its own word, up to where the next
 * instruction's own word and what it puts before it begin. */
bool a_form_literal_that_is_not_an_instructions_own_is_not_a_site()
{
	std::vector<std::uint8_t> copy(uml_aot_blob, uml_aot_blob_end);
	const auto size = copy.size();
	const auto count = word_at(header_library_count);
	constexpr std::uint32_t forms[] = {
		0x0f00f000U, 0x4f80f3ffU, 0x0e809c00U, 0x4e80a400U, 0x4e80afffU};
	/* The most a unit puts before an instruction's own word: the charge
	 * (three words) and the count (four). */
	constexpr std::size_t prefix_bytes = 28;
	constexpr std::size_t scanned_words = 20000;
	aot::NativeSite site{};
	std::size_t patched = 0;
	for (std::uint32_t library = 0; library < count; ++library) {
		const auto unit = word_at(record_of(library) + record_unit_offset);
		const auto table = word_at(record_of(library) + record_table_offset);
		const auto end = std::min<std::size_t>(table, unit + 4 * scanned_words);
		std::size_t own = 0;
		for (std::size_t at = unit; at + 4 <= end; at += 4) {
			if (!aot::native_site(copy.data(), size, at, site))
				continue;
			/* `own` and `at` are the own words of two instructions. */
			if (own != 0) {
				for (auto inner = own + 4; inner + prefix_bytes < at;
				     inner += 4) {
					std::uint32_t kept;
					std::memcpy(&kept, copy.data() + inner, sizeof(kept));
					for (const auto form : forms) {
						std::memcpy(copy.data() + inner, &form, sizeof(form));
						require(!aot::native_site(
							copy.data(), size, inner, site));
						++patched;
					}
					std::memcpy(copy.data() + inner, &kept, sizeof(kept));
				}
			}
			own = at;
		}
	}
	for (const auto form : forms)
		require(aot::is_native_i8mm_word(form));
	require(patched > 0);
	std::printf("%zu words with the bits of a native form put where no "
		    "instruction's own is: none is a site\n",
		patched);
	return true;
}

/* The words a unit puts before an instruction's own (the charge of the
 * budget, the count of retired instructions) are not it. */
bool the_words_before_a_site_are_not_a_site(const char *list)
{
	const auto listed = listed_sites(list);
	const auto size = blob_size();
	constexpr std::uint32_t count_words[] = {
		0xf9407ffcU, 0xf9008bfcU, 0x9100079cU, 0xf9007ffcU};
	aot::NativeSite site{};
	std::size_t refused = 0;
	for (const auto at : listed) {
		auto before = at;
		/* Back over the count, then over the charge. */
		bool counted = before >= 16;
		for (unsigned index = 0; counted && index < 4; ++index)
			counted = word_at(before - 16 + 4 * index) ==
				count_words[index];
		if (counted)
			before -= 16;
		std::size_t charged = 0;
		if (before >= 8 &&
			(word_at(before - 8) & 0xffc003ffU) == 0xd1000318U &&
			(word_at(before - 4) & 0xfff8001fU) == 0xb7f80018U)
			charged = 8;
		else if (before >= 12 &&
			(word_at(before - 12) & 0xffc003ffU) == 0xd1000318U &&
			word_at(before - 8) == 0xb6f80058U)
			charged = 12;
		const auto first = before - charged;
		for (auto prefix = first; prefix < at; prefix += 4) {
			require(!aot::native_site(
				uml_aot_blob, size, prefix, site));
			++refused;
		}
	}
	require(refused > 0);
	std::printf("%zu words before a site's own refused\n", refused);
	return true;
}

/* Around each site, a guest offset is the offset of one word and no more: the
 * words that follow the first of an instruction's own, which the rewriter
 * expands to several, are not taken for the start of a second. */
bool a_guest_offset_has_one_word(const char *list)
{
	const auto listed = listed_sites(list);
	const auto size = blob_size();
	const auto count = word_at(header_library_count);
	std::size_t windows = 0, accepted = 0;
	aot::NativeSite site{};
	for (const auto at : listed) {
		std::size_t unit = 0, table = 0;
		for (std::uint32_t library = 0; library < count; ++library) {
			unit = word_at(record_of(library) + record_unit_offset);
			table = word_at(
				record_of(library) + record_table_offset);
			if (at >= unit && at < table)
				break;
		}
		require(at >= unit && at < table);
		const auto first = at >= unit + 128 ? at - 128 : unit;
		const auto last = std::min<std::size_t>(table, at + 256);
		std::uint64_t previous = 0;
		bool any = false;
		for (auto position = first; position < last; position += 4) {
			if (!aot::native_site(
				    uml_aot_blob, size, position, site))
				continue;
			require(!any || site.guest_offset > previous);
			previous = site.guest_offset;
			any = true;
			++accepted;
		}
		++windows;
	}
	std::printf("%zu words around %zu sites, each of a different guest "
		    "offset\n",
		accepted, windows);
	return true;
}

} // namespace

int main(int argc, char **argv)
{
	if (argc != 2) {
		std::fprintf(stderr, "usage: %s <sites>\n", argv[0]);
		return 2;
	}
	if (!the_six_forms_are_the_native_forms() ||
		!every_site_of_the_blob_is_found(argv[1]) ||
		!no_other_word_is_a_site(argv[1]) ||
		!a_form_literal_that_is_not_an_instructions_own_is_not_a_site() ||
		!the_words_before_a_site_are_not_a_site(argv[1]) ||
		!a_guest_offset_has_one_word(argv[1]) ||
		!other_offsets_are_not_found())
		return 1;
	std::puts("arm64 aot native sites tests passed");
	return 0;
}
