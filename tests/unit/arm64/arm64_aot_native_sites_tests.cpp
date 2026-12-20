// SPDX-License-Identifier: GPL-2.0-or-later
/* Where rewritten code is when the host takes an illegal instruction: every
 * I8MM word the accepted blob carries as the host's own (the sites its
 * manifest lists) is found by its offset in the blob, with the guest offset
 * the generator recorded for it, and an offset that is not the last word of a
 * guest instruction is not found. argv[1] lists the sites (library, guest
 * offset, offset in the unit; tests/support/aot/aot_native_sites.py). */
#include "cpu/arm64/aot/aot_runtime.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>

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

} // namespace

int main(int argc, char **argv)
{
	if (argc != 2) {
		std::fprintf(stderr, "usage: %s <sites>\n", argv[0]);
		return 2;
	}
	if (!the_six_forms_are_the_native_forms() ||
	    !every_site_of_the_blob_is_found(argv[1]) ||
	    !other_offsets_are_not_found())
		return 1;
	std::puts("arm64 aot native sites tests passed");
	return 0;
}
