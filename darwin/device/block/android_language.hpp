// SPDX-License-Identifier: GPL-2.0-or-later
#ifndef UML_DEVICE_BLOCK_ANDROID_LANGUAGE_HPP
#define UML_DEVICE_BLOCK_ANDROID_LANGUAGE_HPP

#include <cstddef>
#include <string>
#include <string_view>

namespace uml::android {

/* The kernel argument that gives a new Android guest the language its Setup
 * Wizard starts in: the tag Android itself stores when a person chooses the
 * language in the wizard (Andarium/AndariumCore's GuestLanguage maps the
 * host's language to it). Android init imports it as
 * ro.boot.kernarium.language, and the system image's language script fills the
 * guest's empty language setting from it before the framework starts;
 * android/lineage-24/README.md owns what the guest does with it. Every
 * launcher that offers it sets it itself, so a release's command line may not
 * carry it. */
inline constexpr std::string_view languagePrefix{
	"androidboot.kernarium.language="};

/* The longest tag of the form below: a script and a region after a three-letter
 * language (`yue-Hant-HK`) is 11 characters. */
inline constexpr std::size_t languageMaximumLength = 12;

/* Whether `tag` is a language tag in the form the argument carries: a language
 * of two or three lowercase letters, then optionally a script of four letters,
 * the first a capital, and a region of two capital letters or three digits,
 * each joined by one hyphen (`en-US`, `zh-Hans-CN`, `es-419`, `ja`), in 2 to
 * languageMaximumLength characters. Anything else, a space or a quotation mark
 * above all, could not be told apart from another kernel argument. The guest's
 * language script checks the same form, and Andarium's GuestLanguage.bootTag
 * the same vectors (tests/unit/kernarium/guest_language_tests.cpp). Whether
 * Android has the language is the guest's to decide. */
[[nodiscard]] constexpr bool validLanguageTag(std::string_view tag) noexcept
{
	if (tag.size() < 2U || tag.size() > languageMaximumLength)
		return false;
	const auto lower = [](char c) { return c >= 'a' && c <= 'z'; };
	const auto upper = [](char c) { return c >= 'A' && c <= 'Z'; };
	const auto digit = [](char c) { return c >= '0' && c <= '9'; };
	std::size_t at = 0;
	/* The language: two or three lowercase letters. */
	while (at < tag.size() && lower(tag[at]))
		++at;
	if (at < 2U || at > 3U)
		return false;
	if (at == tag.size())
		return true;
	/* Each of the others follows a hyphen and runs to the next one. */
	const auto subtag = [&]() -> std::string_view {
		if (at >= tag.size() || tag[at] != '-')
			return {};
		const std::size_t start = ++at;
		while (at < tag.size() && tag[at] != '-')
			++at;
		return tag.substr(start, at - start);
	};
	std::string_view next = subtag();
	if (next.size() == 4U && upper(next[0]) && lower(next[1]) &&
	    lower(next[2]) && lower(next[3])) {
		if (at == tag.size())
			return true;
		next = subtag();
	}
	if (next.empty())
		return false;
	const bool letters = next.size() == 2U && upper(next[0]) && upper(next[1]);
	const bool digits = next.size() == 3U && digit(next[0]) && digit(next[1]) &&
			    digit(next[2]);
	return (letters || digits) && at == tag.size();
}

/* The argument a boot carries for the language, or nothing: a tag that is not
 * valid is never carried, and a recovery boot (its own ramdisk, no Android
 * framework) carries none. `tag` is what the launcher or the application
 * states for the run, empty for nothing. */
[[nodiscard]] inline std::string languageArgument(std::string_view tag,
						  bool recovery)
{
	if (recovery || !validLanguageTag(tag))
		return {};
	return std::string{languagePrefix} + std::string{tag};
}

} // namespace uml::android

#endif
