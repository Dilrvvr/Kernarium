// SPDX-License-Identifier: GPL-2.0-or-later
#include "x86_64_cpuid_cases.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdio>
#include <fstream>
#include <regex>

namespace {

int check_kernel_words(const char *patch_path)
{
	using uml::cpu::x86_64::CpuidResult;
	struct Word {
		std::string_view name;
		unsigned index;
		std::uint32_t leaf;
		std::uint32_t subleaf;
		std::uint32_t CpuidResult::*field;
		unsigned definitions{};
		unsigned assignments{};
	};
	std::array words{
		Word{"1_EDX", 0, 1, 0, &CpuidResult::edx},
		Word{"8000_0001_EDX", 1, 0x8000'0001, 0, &CpuidResult::edx},
		Word{"1_ECX", 4, 1, 0, &CpuidResult::ecx},
		Word{"8000_0001_ECX", 6, 0x8000'0001, 0, &CpuidResult::ecx},
		Word{"7_0_EBX", 9, 7, 0, &CpuidResult::ebx},
		Word{"0D_1_EAX", 10, 13, 1, &CpuidResult::eax},
		Word{"7_1_EAX", 12, 7, 1, &CpuidResult::eax},
		Word{"7_ECX", 16, 7, 0, &CpuidResult::ecx},
		Word{"7_EDX", 18, 7, 0, &CpuidResult::edx},
	};
	const std::regex define{R"(\+#define UML_X86_CAPABILITY_(\w+)\s+([0-9]+))"};
	const std::regex assignment{R"(\+\s+capability\[UML_X86_CAPABILITY_(\w+)\] = 0x([[:xdigit:]]+);)"};
	std::ifstream patch{patch_path};
	unsigned failures{};
	for (std::string line; std::getline(patch, line);) {
		std::smatch match;
		const bool definition = std::regex_match(line, match, define);
		if (!definition && !std::regex_match(line, match, assignment))
			continue;
		const auto word = std::ranges::find(words, match[1].str(), &Word::name);
		if (word == words.end()) {
			std::printf("FAIL unknown kernel capability word %s\n", match[1].str().c_str());
			++failures;
			continue;
		}
		++(definition ? word->definitions : word->assignments);
		const auto value_text = match[2].str();
		std::uint32_t value{};
		const auto parsed = std::from_chars(value_text.data(),
			value_text.data() + value_text.size(), value, definition ? 10 : 16);
		const auto expected = definition ? word->index :
			uml::cpu::x86_64::cpuid(word->leaf, word->subleaf).*word->field;
		if (parsed.ec != std::errc{} || value != expected) {
			std::printf("FAIL kernel capability %s %s %08x, expected %08x\n",
				word->name.data(), definition ? "index" : "word", value, expected);
			++failures;
		}
	}
	for (const auto &word : words) {
		if (word.definitions == 1 && word.assignments == 1)
			continue;
		std::printf("FAIL kernel capability %s found %u definitions and %u assignments\n",
			word.name.data(), word.definitions, word.assignments);
		++failures;
	}
	std::printf("Kernel CPUID capability words: %zu, failures: %u\n", words.size(), failures);
	return failures == 0 ? 0 : 1;
}

} // namespace

int main(int argc, char **argv)
{
	if (argc == 2)
		return check_kernel_words(argv[1]);
	namespace probe = uml::test::x86_64_cpuid;
	unsigned failures = 0;
	probe::for_each_query([&](std::uint32_t leaf, std::uint32_t subleaf) {
		if (uml::cpu::x86_64::cpuid(leaf, subleaf) != probe::baseline(leaf, subleaf)) {
			std::printf("FAIL installable archive CPUID leaf %08x subleaf %08x\n",
				leaf, subleaf);
			++failures;
		}
	});
	std::printf("Installable archive CPUID baseline failures: %u\n", failures);
	return failures == 0 ? 0 : 1;
}
