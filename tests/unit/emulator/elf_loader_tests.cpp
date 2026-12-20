// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * A kernel image the loader refuses says why. The reason is kept for the
 * record of the run that the refusal ends (`end failed`, status 126), whose
 * reader has nothing else to say why the kernel never ran: each refusal is
 * the loader's own, said in the real entry, and a later refusal replaces an
 * earlier reason.
 */
#include "elf_loader.h"
#include "require.hpp"
#include "session_record.hpp"
#include "uml_elf64.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <string>
#include <string_view>

namespace {

using uml::testing::require;

constexpr int refused = 126;

int run(const void *image, std::size_t size)
{
	return uml_elf_run(image, size, 0, 0, 0, 0, nullptr, nullptr, nullptr,
		nullptr);
}

/* A header that the loader accepts, with `phnum` program headers after it. */
void fill_header(uml_elf64_ehdr &header, std::uint16_t phnum)
{
	std::memset(&header, 0, sizeof(header));
	header.ident[0] = UML_ELFMAG0;
	header.ident[1] = UML_ELFMAG1;
	header.ident[2] = UML_ELFMAG2;
	header.ident[3] = UML_ELFMAG3;
	header.ident[4] = UML_ELFCLASS64;
	header.ident[5] = UML_ELFDATA2LSB;
	header.type = UML_ET_DYN;
	header.machine = UML_EM_AARCH64;
	header.phoff = sizeof(header);
	header.phentsize = sizeof(uml_elf64_phdr);
	header.phnum = phnum;
}

void test_an_image_with_no_header_is_refused_and_says_so()
{
	alignas(16) unsigned char image[8]{};
	require(run(image, sizeof(image)) == refused);
	require(::uml::runtime::loader_failure_message() ==
			"UML ELF: invalid AArch64 ET_DYN image",
		"the reason of a buffer too short for a header was not kept");
	require(run(nullptr, 0) == refused);
	require(::uml::runtime::loader_failure_message() ==
			"UML ELF: invalid AArch64 ET_DYN image");
}

void test_an_image_that_is_not_an_elf_is_refused_and_says_so()
{
	alignas(16) unsigned char image[256]{};
	::uml::runtime::note_loader_failure("an earlier reason\n");
	require(run(image, sizeof(image)) == refused);
	require(::uml::runtime::loader_failure_message() ==
			"UML ELF: invalid AArch64 ET_DYN image",
		"the loader kept none, or an earlier reason's, for a bad image");
}

void test_a_load_segment_that_cannot_be_loaded_is_refused_and_says_so()
{
	struct alignas(16) Image {
		uml_elf64_ehdr header;
		uml_elf64_phdr program;
	} image{};
	fill_header(image.header, 1);
	image.program.type = UML_PT_LOAD;
	image.program.flags = UML_PF_R | UML_PF_X;
	/* More bytes in the file than the segment holds in memory. */
	image.program.filesz = 0x2000;
	image.program.memsz = 0x1000;
	::uml::runtime::note_loader_failure("the reason of the image before\n");
	require(run(&image, sizeof(image)) == refused);
	require(::uml::runtime::loader_failure_message() ==
			"UML ELF: invalid load segment",
		"the reason of a segment the loader refused was not kept");
}

} // namespace

int main()
{
	try {
		test_an_image_with_no_header_is_refused_and_says_so();
		test_an_image_that_is_not_an_elf_is_refused_and_says_so();
		test_a_load_segment_that_cannot_be_loaded_is_refused_and_says_so();
	} catch (const std::exception &error) {
		std::fprintf(stderr, "elf loader test failed: %s\n", error.what());
		return EXIT_FAILURE;
	}
	return EXIT_SUCCESS;
}
